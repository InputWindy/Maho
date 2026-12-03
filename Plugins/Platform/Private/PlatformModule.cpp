/// @file
/// @brief Optional `Platform` anonymous DLL plugin implementing `Maho::IPlatform`.
///
/// Architectural invariants:
///   - ONE dedicated Win32 affinity thread owns the window's message queue, because `PeekMessageW` only
///     ever sees the CALLING thread's queue: `CreateWindowExW`, `DestroyWindowW`, `SetWindowTextW` and
///     `WndProc` all run there, and nothing else touches the `HWND`.
///   - That thread runs a CONTINUOUS pump (`MsgWaitForMultipleObjectsEx` on a wake event + `QS_ALLINPUT`),
///     not a "pump one batch, then block on a work queue" loop. The difference is the whole point of this
///     file: `WM_NCLBUTTONDOWN` on a window border makes `DefWindowProcW` run Win32's MODAL move/size loop
///     (`WM_ENTERSIZEMOVE` .. `WM_EXITSIZEMOVE`) *inside* `DispatchMessageW`, for as long as the user holds
///     the mouse button. A pump whose liveness depended on the engine asking it to pump would freeze the
///     whole process for the duration of the drag — and, worse, it would deadlock the video driver, which
///     `SendMessage`s the `HWND` from inside `vkCreateSwapchainKHR`.
///   - `PollEvents(FrameNumber)` NEVER blocks on that thread: it takes the short state lock, swaps the
///     events accumulated so far out, and publishes ONE frame-tagged slot (microseconds, drag or not).
///     The engine's frame loop therefore keeps ticking at full speed while the user drags, and the
///     swapchain follows the window live.
///   - Consecutive `WM_SIZE` messages are COALESCED in place (a border drag emits one per pixel), so a
///     frame publishes at most one `WindowResize` and the consumer rebuilds its swapchain once per frame
///     instead of once per pixel.
///   - `WM_ENTERSIZEMOVE` / `WM_EXITSIZEMOVE` are recorded in `bInSizeMove` and logged: they are the
///     observable proof that the modal loop lives on the pump thread while the frame loop keeps running.
///   - Immediate atomic published state (`CachedHwnd`, `CachedHInstance`, `CachedWidth`, `CachedHeight`,
///     `bCachedHeadless`, `bCachedHasWindow`, `bCachedShouldClose`) so all getters are lock-free and safe
///     from any thread immediately after `CreateWindow` returns.
///   - Frame-tagged 16-slot `FInputFrame` ring buffer so multiple independent consumers (Game, Editor)
///     read every frame in order using their own cursors without stealing events.
///   - Headless mode (`Desc.bHeadless == true`) starts NO thread at all: windowless contexts do not have a
///     message queue to own, so the plugin stays a pure state publisher there.

#include <Core/Module/Module.h>
#include <Core/Task/EventChannel.h>
#include <Log/ILog.h>
#include <Platform/IPlatform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#	include <shellapi.h>
#	ifdef CreateWindow
#		undef CreateWindow
#	endif
#endif

namespace
{

constexpr std::size_t KInputRingCapacity = 16;

#if defined(_WIN32)
constexpr wchar_t KWindowClassName[] = L"MahoPlatformWindowClass";

/// @brief How long the pump may sit on `MsgWaitForMultipleObjectsEx` before re-checking its own stop
///        flag. `MWMO_INPUTAVAILABLE` makes the wait return immediately for messages that were already
///        queued, so this is a stop-latency bound only, not a frame-rate tick.
constexpr DWORD KPumpWaitMilliseconds = 50;

[[nodiscard]] std::wstring Utf8ToWide(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const int Required = ::MultiByteToWideChar(
		CP_UTF8,
		0,
		Utf8.data(),
		static_cast<int>(Utf8.size()),
		nullptr,
		0);
	if (Required <= 0)
	{
		return {};
	}
	std::wstring Wide(static_cast<std::size_t>(Required), L'\0');
	(void)::MultiByteToWideChar(
		CP_UTF8,
		0,
		Utf8.data(),
		static_cast<int>(Utf8.size()),
		Wide.data(),
		Required);
	return Wide;
}

[[nodiscard]] std::string WideToUtf8(std::wstring_view Wide)
{
	if (Wide.empty())
	{
		return {};
	}
	const int Required = ::WideCharToMultiByte(
		CP_UTF8,
		0,
		Wide.data(),
		static_cast<int>(Wide.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (Required <= 0)
	{
		return {};
	}
	std::string Utf8(static_cast<std::size_t>(Required), '\0');
	(void)::WideCharToMultiByte(
		CP_UTF8,
		0,
		Wide.data(),
		static_cast<int>(Wide.size()),
		Utf8.data(),
		Required,
		nullptr,
		nullptr);
	return Utf8;
}

[[nodiscard]] float ExtractMouseX(LPARAM LParam) noexcept
{
	const auto Raw = static_cast<std::uint16_t>(static_cast<std::uintptr_t>(LParam) & 0xFFFFu);
	return static_cast<float>(static_cast<std::int16_t>(Raw));
}

[[nodiscard]] float ExtractMouseY(LPARAM LParam) noexcept
{
	const auto Raw = static_cast<std::uint16_t>((static_cast<std::uintptr_t>(LParam) >> 16) & 0xFFFFu);
	return static_cast<float>(static_cast<std::int16_t>(Raw));
}

void SetAffinityThreadName(const char* Name) noexcept
{
	std::wstring Wide;
	for (const char* Cursor = Name; Cursor != nullptr && *Cursor != '\0'; ++Cursor)
	{
		Wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*Cursor)));
	}
	(void)::SetThreadDescription(::GetCurrentThread(), Wide.c_str());
}
#endif

struct FInputRingSlot
{
	bool              bValid = false;
	Maho::FInputFrame Frame;
};

class FPlatformModule final
	: public Maho::IModule
	, public Maho::IPlatform
{
public:
	~FPlatformModule() override
	{
		if (PumpThread.joinable())
		{
			DestroyWindow();
			StopPumpThread();
		}
	}

	// ---- Maho::IModule ----

	[[nodiscard]] bool Startup(Maho::FModuleContext& Context) override
	{
		// Deliberately NO thread here: a CLI / headless process installs `Platform` for its published
		// dimension queries only, and must not pay for a Win32 message pump it can never have.
		if (!Context.Services.Register<Maho::IPlatform>(this))
		{
			MAHO_LOG_ERROR("Platform", "Failed to register IPlatform service");
			return false;
		}

		MAHO_LOG_INFO("Platform", "Platform plugin started (no thread until a real window is requested)");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IPlatform>(this);
		DestroyWindow();
		StopPumpThread();
		MAHO_LOG_INFO("Platform", "Platform plugin shut down");
	}

	// ---- Maho::IPlatform ----

	bool CreateWindow(const Maho::FWindowDesc& Desc) override
	{
#if defined(_WIN32)
		// A REAL window needs the affinity pump; a pure headless context needs nothing at all.
		if (!Desc.bHeadless || PumpThread.joinable())
		{
			if (!EnsurePumpThread())
			{
				MAHO_LOG_ERROR("Platform", "Failed to start the Platform affinity pump thread");
				return false;
			}

			FPumpCommand Command;
			Command.Type = EPumpCommandType::CreateWindow;
			Command.Desc = Desc;
			return RunCommand(std::move(Command));
		}
#else
		(void)Desc;
#endif
		CreateHeadlessWindowOnCallerThread(Desc);
		return true;
	}

	void DestroyWindow() override
	{
		if (PumpThread.joinable())
		{
			// Best effort: if the user is HOLDING a border, the pump thread is inside the modal move/size
			// loop and would only pick the lifecycle command up after the mouse release. `WM_CANCELMODE`
			// is the documented way to break such an internal mode, so shutdown cannot be wedged by it —
			// and `bInSizeMove` (recorded from WM_ENTERSIZEMOVE / WM_EXITSIZEMOVE) keeps it from touching
			// a menu or any other internal mode while no drag is running.
#if defined(_WIN32)
			if (bInSizeMove.load(std::memory_order_acquire))
			{
				if (void* Raw = CachedHwnd.load(std::memory_order_acquire); Raw != nullptr)
				{
					(void)::PostMessageW(static_cast<HWND>(Raw), WM_CANCELMODE, 0, 0);
				}
			}
#endif
			FPumpCommand Command;
			Command.Type = EPumpCommandType::DestroyWindow;
			(void)RunCommand(std::move(Command));
			return;
		}

		PublishNoWindowState();
		ClearPendingInput();
		bCursorLocked.store(false, std::memory_order_release);
	}

	void PollEvents(std::uint64_t FrameNumber) override
	{
		// NEVER crosses a thread boundary: the pump publishes its events under `StateMutex` and this call
		// only swaps them out. That is what keeps the frame loop running while the user drags a border
		// (the modal loop holding `DispatchMessageW` on the pump thread cannot block this).
		Maho::FInputFrame Snapshot;
		Snapshot.FrameNumber  = FrameNumber;
		Snapshot.WindowWidth  = CachedWidth.load(std::memory_order_acquire);
		Snapshot.WindowHeight = CachedHeight.load(std::memory_order_acquire);
		const bool bLocked    = bCursorLocked.load(std::memory_order_acquire);
		Snapshot.bCursorLocked = bLocked;
		{
			std::lock_guard Lock(StateMutex);
			Snapshot.MouseX = LastMouseX;
			Snapshot.MouseY = LastMouseY;

			// Relative motion is taken from the RAW device deltas while the cursor is locked (the pointer
			// is re-centred every pump, so an absolute delta would be 0 or a wrap-around spike) and from
			// the client-area move delta otherwise. Either way the accumulator is CONSUMED here, so one
			// pump's motion is delivered to exactly one published frame.
			Snapshot.MouseDeltaX = bLocked ? PendingRawDeltaX : PendingMoveDeltaX;
			Snapshot.MouseDeltaY = bLocked ? PendingRawDeltaY : PendingMoveDeltaY;
			PendingRawDeltaX     = 0.0f;
			PendingRawDeltaY     = 0.0f;
			PendingMoveDeltaX    = 0.0f;
			PendingMoveDeltaY    = 0.0f;

			Snapshot.Events.swap(PendingEvents);
		}

		{
			std::lock_guard Lock(InputRingMutex);
			FInputRingSlot& Slot = InputRing[InputRingWriteIndex];
			Slot.Frame  = std::move(Snapshot);
			Slot.bValid = true;
			InputRingWriteIndex = (InputRingWriteIndex + 1U) % KInputRingCapacity;
		}
	}

	void ReadInputFrames(std::uint64_t& InOutCursor, std::vector<Maho::FInputFrame>& OutFrames) const override
	{
		OutFrames.clear();
		{
			std::lock_guard Lock(InputRingMutex);
			for (const FInputRingSlot& Slot : InputRing)
			{
				if (Slot.bValid && Slot.Frame.FrameNumber > InOutCursor)
				{
					OutFrames.push_back(Slot.Frame);
				}
			}
		}

		if (OutFrames.empty())
		{
			return;
		}

		std::sort(OutFrames.begin(), OutFrames.end(),
			[](const Maho::FInputFrame& A, const Maho::FInputFrame& B) noexcept
			{
				return A.FrameNumber < B.FrameNumber;
			});

		InOutCursor = OutFrames.back().FrameNumber;
	}

	void DrainDroppedFiles(std::vector<std::string>& OutPaths) override
	{
		OutPaths.clear();
		DroppedFiles.Drain(OutPaths);
	}

	void SetCursorLocked(bool bLocked) override
	{
		// The published flag is what every reader (and a headless test) observes, so it is stored FIRST.
		// The Win32 side is only the visual half of the contract.
		bCursorLocked.store(bLocked, std::memory_order_release);

		if (!PumpThread.joinable())
		{
			// Headless: no window, no cursor, no Win32 call — the flag IS the whole implementation.
			return;
		}
		if (bCachedHeadless.load(std::memory_order_acquire))
		{
			return;
		}
		if (IsPumpThread())
		{
			// Already on the thread that owns the cursor: applying directly is both legal and deadlock
			// free (marshalling from the pump thread would wait for the pump thread itself).
			ApplyCursorLockOnPumpThread();
			return;
		}

		FPumpCommand Command;
		Command.Type   = EPumpCommandType::SetCursorLocked;
		Command.bLocked = bLocked;
		(void)RunCommand(std::move(Command));
	}

	[[nodiscard]] bool IsCursorLocked() const noexcept override
	{
		return bCursorLocked.load(std::memory_order_acquire);
	}

	[[nodiscard]] void* GetNativeWindowHandle() const noexcept override
	{
		return CachedHwnd.load(std::memory_order_acquire);
	}

	[[nodiscard]] void* GetNativeInstanceHandle() const noexcept override
	{
		return CachedHInstance.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::uint32_t GetWidth() const noexcept override
	{
		return CachedWidth.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::uint32_t GetHeight() const noexcept override
	{
		return CachedHeight.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool IsHeadless() const noexcept override
	{
		return bCachedHeadless.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool HasWindow() const noexcept override
	{
		return bCachedHasWindow.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool ShouldClose() const noexcept override
	{
		return bCachedShouldClose.load(std::memory_order_acquire);
	}

	void RequestClose() noexcept override
	{
		bCachedShouldClose.store(true, std::memory_order_release);
	}

	void SetTitle(std::string_view NewTitle) override
	{
		if (!PumpThread.joinable())
		{
			return;
		}
		FPumpCommand Command;
		Command.Type  = EPumpCommandType::SetTitle;
		Command.Title = std::string(NewTitle);
		(void)RunCommand(std::move(Command));
	}

private:
	/// @brief The lifecycle operations that MUST run on the window's own thread.
	enum class EPumpCommandType : std::uint8_t
	{
		CreateWindow = 0,
		DestroyWindow,
		SetTitle,
		/// @brief `ShowCursor` / `ClipCursor` / `SetCursorPos`: all thread-scoped to the window's thread.
		SetCursorLocked,
	};

	struct FPumpCommand
	{
		EPumpCommandType  Type = EPumpCommandType::DestroyWindow;
		Maho::FWindowDesc Desc;
		std::string       Title;
		bool              bLocked = false;
	};

	// ── Affinity-thread lifecycle ─────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsPumpThread() const noexcept
	{
		std::lock_guard Lock(PumpMutex);
		return PumpThreadId != std::thread::id{} && PumpThreadId == std::this_thread::get_id();
	}

	bool EnsurePumpThread()
	{
#if defined(_WIN32)
		if (PumpThread.joinable())
		{
			return true;
		}

		PumpWakeEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (PumpWakeEvent == nullptr)
		{
			return false;
		}

		{
			std::unique_lock Lock(PumpMutex);
			bPumpStopping = false;
			bPumpReady    = false;
			PumpPending   = 0;
			PumpQueue.clear();
			PumpThread = std::thread([this]() { PumpThreadMain(); });
			PumpCv.wait(Lock, [this]() { return bPumpReady; });
		}

		MAHO_LOG_INFO("Platform",
			"Platform affinity pump thread started (continuous Win32 pump; PollEvents never waits on it)");
		return true;
#else
		return false;
#endif
	}

	void StopPumpThread()
	{
		if (!PumpThread.joinable())
		{
			return;
		}

		{
			std::lock_guard Lock(PumpMutex);
			bPumpStopping = true;
		}
		PumpCv.notify_all();
#if defined(_WIN32)
		if (PumpWakeEvent != nullptr)
		{
			(void)::SetEvent(PumpWakeEvent);
		}
#endif
		PumpThread.join();

#if defined(_WIN32)
		if (PumpWakeEvent != nullptr)
		{
			(void)::CloseHandle(PumpWakeEvent);
			PumpWakeEvent = nullptr;
		}
#endif
		std::lock_guard Lock(PumpMutex);
		bPumpStopping = false;
		bPumpReady    = false;
	}

	/// @brief Enqueues one lifecycle command and waits until the pump thread has executed it.
	///
	/// Called from the OWNER thread only (never from the pump thread). `LifecycleMutex` serialises the
	/// producers, so "the queue is empty" is exactly "my command ran" and `bLastResult` belongs to it.
	bool RunCommand(FPumpCommand Command)
	{
		if (!PumpThread.joinable())
		{
			return false;
		}
		if (IsPumpThread())
		{
			MAHO_LOG_ERROR("Platform", "lifecycle command issued FROM the Platform pump thread; refused");
			return false;
		}

		std::lock_guard LifecycleLock(LifecycleMutex);
		{
			std::lock_guard Lock(PumpMutex);
			PumpQueue.push_back(std::move(Command));
			++PumpPending;
		}

#if defined(_WIN32)
		if (PumpWakeEvent != nullptr)
		{
			(void)::SetEvent(PumpWakeEvent);
		}
#endif

		std::unique_lock Lock(PumpMutex);
		PumpCv.wait(Lock, [this]() { return PumpPending == 0; });
		return bLastResult;
	}

	void ExecuteQueuedCommands()
	{
		for (;;)
		{
			FPumpCommand Command;
			{
				std::lock_guard Lock(PumpMutex);
				if (PumpQueue.empty())
				{
					return;
				}
				Command = std::move(PumpQueue.front());
				PumpQueue.pop_front();
			}

			bool bResult = false;
			switch (Command.Type)
			{
			case EPumpCommandType::CreateWindow:
				bResult = CreateWindowOnPumpThread(Command.Desc);
				break;
			case EPumpCommandType::SetTitle:
				SetTitleOnPumpThread(Command.Title);
				bResult = true;
				break;
			case EPumpCommandType::SetCursorLocked:
				ApplyCursorLockOnPumpThread();
				bResult = true;
				break;
			case EPumpCommandType::DestroyWindow:
			default:
				DestroyWindowOnPumpThread();
				bResult = true;
				break;
			}

			std::lock_guard Lock(PumpMutex);
			bLastResult = bResult;
			--PumpPending;
			if (PumpPending == 0)
			{
				PumpCv.notify_all();
			}
		}
	}

#if defined(_WIN32)
	void PumpThreadMain()
	{
		SetAffinityThreadName("Platform");
		{
			std::lock_guard Lock(PumpMutex);
			PumpThreadId = std::this_thread::get_id();
			bPumpReady   = true;
		}
		PumpCv.notify_all();

		for (;;)
		{
			ExecuteQueuedCommands();

			{
				std::lock_guard Lock(PumpMutex);
				if (bPumpStopping)
				{
					break;
				}
			}

			// Wait for EITHER a queued lifecycle command OR any Win32 input for this thread's queue.
			// `MWMO_INPUTAVAILABLE` also reports messages that were already queued before the call, so
			// nothing can be left behind between two iterations.
			const HANDLE WaitHandles[1] = { PumpWakeEvent };
			(void)::MsgWaitForMultipleObjectsEx(1, WaitHandles, KPumpWaitMilliseconds, QS_ALLINPUT,
				MWMO_INPUTAVAILABLE);

			PumpWin32Messages();
		}

		{
			std::lock_guard Lock(PumpMutex);
			PumpThreadId = std::thread::id{};
			PumpQueue.clear();
			PumpPending = 0;
		}
		PumpCv.notify_all();
	}
#endif

	/// @brief Drains the window's message queue. `DispatchMessageW` may legitimately NOT return for the
	///        whole duration of a user drag: `WM_NCLBUTTONDOWN` makes `DefWindowProcW` run the modal
	///        move/size loop, which is Win32's own nested pump. That is exactly why this runs on its own
	///        thread and why `PollEvents` never waits for it.
	void PumpWin32Messages()
	{
#if defined(_WIN32)
		MSG Msg{};
		while (::PeekMessageW(&Msg, nullptr, 0, 0, PM_REMOVE) != FALSE)
		{
			if (Msg.message == WM_QUIT)
			{
				bCachedShouldClose.store(true, std::memory_order_release);
				continue;
			}
			(void)::TranslateMessage(&Msg);
			(void)::DispatchMessageW(&Msg);
		}
#endif
	}

	// ── Affinity-thread-only window operations ────────────────────────────────────────────────────

	bool CreateWindowOnPumpThread(const Maho::FWindowDesc& Desc)
	{
		// Clean up any previous window before creating a new one.
		DestroyWindowOnPumpThread();

		ClearPendingInput();

#if defined(_WIN32)
		if (Desc.bHeadless)
		{
			PublishHeadlessState(Desc.Width, Desc.Height);
			MAHO_LOG_INFO("Platform", "Created headless platform context ({}x{})", Desc.Width, Desc.Height);
			return true;
		}

		HINSTANCE Instance = ::GetModuleHandleW(nullptr);
		WNDCLASSEXW WindowClass{};
		WindowClass.cbSize        = sizeof(WNDCLASSEXW);
		WindowClass.style         = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
		WindowClass.lpfnWndProc   = &FPlatformModule::StaticWndProc;
		WindowClass.hInstance     = Instance;
		WindowClass.hCursor       = ::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
		WindowClass.lpszClassName = KWindowClassName;

		if (::RegisterClassExW(&WindowClass) == 0)
		{
			if (::GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
			{
				MAHO_LOG_ERROR("Platform", "RegisterClassExW failed");
				return false;
			}
		}
		bClassRegistered = true;
		InstanceHandle   = Instance;

		const DWORD Style = Desc.bResizable
			? WS_OVERLAPPEDWINDOW
			: (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
		constexpr DWORD ExStyle = WS_EX_APPWINDOW;

		RECT WindowRect{ 0, 0, static_cast<LONG>(Desc.Width), static_cast<LONG>(Desc.Height) };
		(void)::AdjustWindowRectEx(&WindowRect, Style, FALSE, ExStyle);

		const int OuterWidth  = static_cast<int>(WindowRect.right - WindowRect.left);
		const int OuterHeight = static_cast<int>(WindowRect.bottom - WindowRect.top);
		const std::wstring WideTitle = Utf8ToWide(Desc.Title);

		HWND Hwnd = ::CreateWindowExW(
			ExStyle,
			KWindowClassName,
			WideTitle.c_str(),
			Style,
			CW_USEDEFAULT,
			CW_USEDEFAULT,
			OuterWidth,
			OuterHeight,
			nullptr,
			nullptr,
			Instance,
			this);

		if (Hwnd == nullptr)
		{
			MAHO_LOG_ERROR("Platform", "CreateWindowExW failed");
			if (bClassRegistered)
			{
				(void)::UnregisterClassW(KWindowClassName, InstanceHandle);
				bClassRegistered = false;
			}
			InstanceHandle = nullptr;
			return false;
		}

		WindowHandle         = Hwnd;
		MouseButtonDownMask  = 0;
		PendingHighSurrogate = 0;
		bInSizeMove.store(false, std::memory_order_release);

		// RAW INPUT (mouse): the ONLY source of unaccelerated relative motion. `WM_MOUSEMOVE` carries
		// absolute client coordinates, which are useless while the pointer is re-centred every pump,
		// which is exactly what an FPS camera does.
		RAWINPUTDEVICE RawMouse{};
		RawMouse.usUsagePage = 0x01; // Generic Desktop Controls
		RawMouse.usUsage     = 0x02; // Mouse
		RawMouse.dwFlags     = 0;    // deliver to the foreground window only (this one)
		RawMouse.hwndTarget  = Hwnd;
		bRawInputRegistered  = (::RegisterRawInputDevices(&RawMouse, 1, sizeof(RAWINPUTDEVICE)) != FALSE);
		if (!bRawInputRegistered)
		{
			MAHO_LOG_WARN("Platform",
				"RegisterRawInputDevices failed; relative mouse deltas fall back to WM_MOUSEMOVE");
		}

		::DragAcceptFiles(Hwnd, TRUE);
		(void)::ShowWindow(Hwnd, SW_SHOW);
		(void)::UpdateWindow(Hwnd);

		// Published BEFORE the first pump so the focus-driven cursor lock starts from a true state.
		bWindowFocused = (::GetFocus() == Hwnd);
		ApplyCursorLockOnPumpThread();

		std::uint32_t ClientWidth  = Desc.Width;
		std::uint32_t ClientHeight = Desc.Height;
		RECT ClientRect{};
		if (::GetClientRect(Hwnd, &ClientRect) != FALSE)
		{
			ClientWidth = static_cast<std::uint32_t>(
				(ClientRect.right > ClientRect.left) ? (ClientRect.right - ClientRect.left) : 0);
			ClientHeight = static_cast<std::uint32_t>(
				(ClientRect.bottom > ClientRect.top) ? (ClientRect.bottom - ClientRect.top) : 0);
		}

		// Immediately publish atomic window state before CreateWindow returns.
		CachedHInstance.store(static_cast<void*>(Instance), std::memory_order_release);
		CachedHwnd.store(static_cast<void*>(Hwnd), std::memory_order_release);
		CachedWidth.store(ClientWidth, std::memory_order_release);
		CachedHeight.store(ClientHeight, std::memory_order_release);
		bCachedHeadless.store(false, std::memory_order_release);
		bCachedShouldClose.store(false, std::memory_order_release);
		bCachedHasWindow.store(true, std::memory_order_release);

		MAHO_LOG_INFO("Platform", "Created Win32 window '{}' ({}x{})", Desc.Title, ClientWidth, ClientHeight);
		return true;
#else
		PublishHeadlessState(Desc.Width, Desc.Height);
		MAHO_LOG_INFO("Platform", "Created headless platform context ({}x{})", Desc.Width, Desc.Height);
		return true;
#endif
	}

	/// @brief Headless path with NO pump thread: the caller's thread is the only one that ever touches the
	///        published state, so there is nothing to serialise against.
	void CreateHeadlessWindowOnCallerThread(const Maho::FWindowDesc& Desc)
	{
		ClearPendingInput();
		PublishHeadlessState(Desc.Width, Desc.Height);
		MAHO_LOG_INFO("Platform", "Created headless platform context ({}x{})", Desc.Width, Desc.Height);
	}

	void PublishHeadlessState(std::uint32_t Width, std::uint32_t Height) noexcept
	{
		CachedHwnd.store(nullptr, std::memory_order_release);
		CachedHInstance.store(nullptr, std::memory_order_release);
		CachedWidth.store(Width, std::memory_order_release);
		CachedHeight.store(Height, std::memory_order_release);
		bCachedHeadless.store(true, std::memory_order_release);
		bCachedHasWindow.store(false, std::memory_order_release);
		bCachedShouldClose.store(false, std::memory_order_release);
	}

	void PublishNoWindowState() noexcept
	{
		bCachedHasWindow.store(false, std::memory_order_release);
		CachedHwnd.store(nullptr, std::memory_order_release);
		CachedHInstance.store(nullptr, std::memory_order_release);
		CachedWidth.store(0, std::memory_order_release);
		CachedHeight.store(0, std::memory_order_release);
		bCachedHeadless.store(false, std::memory_order_release);
	}

	void ClearPendingInput()
	{
		std::lock_guard Lock(StateMutex);
		PendingEvents.clear();
		LastMouseX      = 0.0f;
		LastMouseY      = 0.0f;
		PendingRawDeltaX  = 0.0f;
		PendingRawDeltaY  = 0.0f;
		PendingMoveDeltaX = 0.0f;
		PendingMoveDeltaY = 0.0f;
	}

	void DestroyWindowOnPumpThread()
	{
#if defined(_WIN32)
		// Release the cursor BEFORE the HWND dies: `ClipCursor` clips to a rectangle, so destroying the
		// window without dropping it first leaves the user's mouse trapped in a region of a window that
		// no longer exists.
		ResetCursorStateOnPumpThread();

		if (bRawInputRegistered)
		{
			RAWINPUTDEVICE RemoveMouse{};
			RemoveMouse.usUsagePage = 0x01;
			RemoveMouse.usUsage     = 0x02;
			RemoveMouse.dwFlags     = RIDEV_REMOVE;
			RemoveMouse.hwndTarget  = nullptr;
			(void)::RegisterRawInputDevices(&RemoveMouse, 1, sizeof(RAWINPUTDEVICE));
			bRawInputRegistered = false;
		}

		if (WindowHandle != nullptr)
		{
			HWND Hwnd    = WindowHandle;
			WindowHandle = nullptr;
			::SetWindowLongPtrW(Hwnd, GWLP_USERDATA, 0);
			(void)::DestroyWindow(Hwnd);
		}

		if (bClassRegistered)
		{
			(void)::UnregisterClassW(KWindowClassName, InstanceHandle);
			bClassRegistered = false;
		}

		InstanceHandle       = nullptr;
		MouseButtonDownMask  = 0;
		PendingHighSurrogate = 0;
		bInSizeMove.store(false, std::memory_order_release);
#endif
		ClearPendingInput();
		PublishNoWindowState();
		// A destroyed window cannot hold a lock: clearing the REQUEST (not just the OS state) keeps
		// `IsCursorLocked()` honest for the next `CreateWindow` and for any headless assertion.
		bCursorLocked.store(false, std::memory_order_release);
	}

	void SetTitleOnPumpThread(const std::string& NewTitle)
	{
#if defined(_WIN32)
		if (WindowHandle != nullptr)
		{
			const std::wstring WideTitle = Utf8ToWide(NewTitle);
			(void)::SetWindowTextW(WindowHandle, WideTitle.c_str());
		}
#else
		(void)NewTitle;
#endif
	}

	// ── FPS cursor lock (pump thread only) ────────────────────────────────────────────────────────

	/// @brief Re-centres the OS pointer at the client area's centre (pump thread only).
	void CenterCursorOnPumpThread()
	{
#if defined(_WIN32)
		if (WindowHandle == nullptr)
		{
			return;
		}
		RECT ClientRect{};
		if (::GetClientRect(WindowHandle, &ClientRect) == FALSE)
		{
			return;
		}
		POINT Center{ (ClientRect.left + ClientRect.right) / 2,
			(ClientRect.top + ClientRect.bottom) / 2 };
		if (::ClientToScreen(WindowHandle, &Center) != FALSE)
		{
			(void)::SetCursorPos(Center.x, Center.y);
		}
#endif
	}

	/// @brief Hides the cursor EXACTLY once (the `ShowCursor` counter is a process-wide integer).
	void HideCursorOnPumpThread()
	{
#if defined(_WIN32)
		if (bCursorHidden)
		{
			return;
		}
		// `ShowCursor` returns the new counter. It starts at 0, so one call normally returns -1 and the
		// loop exits; the loop exists for the case where something else hid it further, so the counter
		// is always driven to "hidden" and a later show can restore it to exactly 0.
		while (::ShowCursor(FALSE) >= 0)
		{
		}
		bCursorHidden = true;
#endif
	}

	/// @brief Restores cursor visibility exactly as much as `HideCursorOnPumpThread` removed.
	void ShowCursorOnPumpThread()
	{
#if defined(_WIN32)
		if (!bCursorHidden)
		{
			return;
		}
		while (::ShowCursor(TRUE) < 0)
		{
		}
		bCursorHidden = false;
#endif
	}

	/// @brief Applies the CURRENT (request, focus) pair to the OS — the single guard for the cursor lock.
	///
	/// This is the only function that touches `ClipCursor` / `ShowCursor` / `SetCursorPos`, so "released
	/// because of focus loss, re-applied when focus returns, never left trapping the user" is ONE piece
	/// of state instead of four call sites that must agree.
	void ApplyCursorLockOnPumpThread()
	{
#if defined(_WIN32)
		if (WindowHandle == nullptr)
		{
			// No window: make sure nothing is left clipped or hidden from a previous one.
			(void)::ClipCursor(nullptr);
			ShowCursorOnPumpThread();
			return;
		}

		const bool bWantLock = bCursorLocked.load(std::memory_order_acquire) && bWindowFocused;
		if (!bWantLock)
		{
			// Unlock, focus loss, and shutdown all land here: the user's mouse must never stay trapped.
			(void)::ClipCursor(nullptr);
			ShowCursorOnPumpThread();
			return;
		}

		HideCursorOnPumpThread();

		RECT ClientRect{};
		if (::GetClientRect(WindowHandle, &ClientRect) == FALSE)
		{
			return;
		}
		POINT TopLeft{ ClientRect.left, ClientRect.top };
		POINT BottomRight{ ClientRect.right, ClientRect.bottom };
		if (::ClientToScreen(WindowHandle, &TopLeft) == FALSE
			|| ::ClientToScreen(WindowHandle, &BottomRight) == FALSE)
		{
			return;
		}
		const RECT ClipRect{ TopLeft.x, TopLeft.y, BottomRight.x, BottomRight.y };
		(void)::ClipCursor(&ClipRect);
		CenterCursorOnPumpThread();
#endif
	}

	/// @brief Restores the cursor and drops the clip unconditionally (destroy / shutdown path).
	void ResetCursorStateOnPumpThread()
	{
#if defined(_WIN32)
		(void)::ClipCursor(nullptr);
		ShowCursorOnPumpThread();
#endif
		bWindowFocused = false;
	}

#if defined(_WIN32)
	static LRESULT CALLBACK StaticWndProc(HWND Hwnd, UINT Msg, WPARAM WParam, LPARAM LParam)
	{
		FPlatformModule* Self = nullptr;
		if (Msg == WM_NCCREATE)
		{
			const auto* CreateStruct = reinterpret_cast<const CREATESTRUCTW*>(LParam);
			Self = static_cast<FPlatformModule*>(CreateStruct->lpCreateParams);
			::SetWindowLongPtrW(Hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(Self));
		}
		else
		{
			Self = reinterpret_cast<FPlatformModule*>(::GetWindowLongPtrW(Hwnd, GWLP_USERDATA));
		}

		if (Self != nullptr)
		{
			return Self->HandleMessage(Hwnd, Msg, WParam, LParam);
		}
		return ::DefWindowProcW(Hwnd, Msg, WParam, LParam);
	}

	/// @brief Appends one event to the accumulator shared with `PollEvents`.
	///
	/// The lock is held for the push only (microseconds); the pump thread never waits for anything the
	/// caller thread does with it.
	void PushEvent(const Maho::FInputEvent& Event)
	{
		std::lock_guard Lock(StateMutex);
		PendingEvents.push_back(Event);
	}

	void RecordMouseButton(HWND Hwnd, std::uint8_t Button, bool bDown, LPARAM LParam)
	{
		const float MouseX = ExtractMouseX(LParam);
		const float MouseY = ExtractMouseY(LParam);

		const std::uint8_t Bit = static_cast<std::uint8_t>(1u << Button);
		if (bDown)
		{
			if (MouseButtonDownMask == 0)
			{
				(void)::SetCapture(Hwnd);
			}
			MouseButtonDownMask = static_cast<std::uint8_t>(MouseButtonDownMask | Bit);
		}
		else
		{
			MouseButtonDownMask = static_cast<std::uint8_t>(MouseButtonDownMask & static_cast<std::uint8_t>(~Bit));
			if (MouseButtonDownMask == 0 && ::GetCapture() == Hwnd)
			{
				(void)::ReleaseCapture();
			}
		}

		Maho::FInputEvent Event;
		Event.Type   = bDown ? Maho::EInputEventType::MouseButtonDown : Maho::EInputEventType::MouseButtonUp;
		Event.Button = Button;
		Event.X      = MouseX;
		Event.Y      = MouseY;

		std::lock_guard Lock(StateMutex);
		LastMouseX = MouseX;
		LastMouseY = MouseY;
		PendingEvents.push_back(Event);
	}

	LRESULT HandleMessage(HWND Hwnd, UINT Msg, WPARAM WParam, LPARAM LParam)
	{
		switch (Msg)
		{
		case WM_CLOSE:
			bCachedShouldClose.store(true, std::memory_order_release);
			return 0;

		case WM_DESTROY:
			bCachedShouldClose.store(true, std::memory_order_release);
			bCachedHasWindow.store(false, std::memory_order_release);
			CachedHwnd.store(nullptr, std::memory_order_release);
			WindowHandle = nullptr;
			return 0;

		case WM_ENTERSIZEMOVE:
			// Win32 is about to run its MODAL move/size loop inside the `DispatchMessageW` below this
			// window procedure. The frame loop is unaffected (it never waits for this thread), so this is
			// a diagnostic marker, not a state the rest of the engine has to work around.
			bInSizeMove.store(true, std::memory_order_release);
			MAHO_LOG_INFO("Platform",
				"WM_ENTERSIZEMOVE: the user is dragging the border; the modal loop runs on the Platform "
				"pump thread while the frame loop keeps rendering");
			return 0;

		case WM_EXITSIZEMOVE:
			bInSizeMove.store(false, std::memory_order_release);
			MAHO_LOG_INFO("Platform", "WM_EXITSIZEMOVE: the border drag finished");
			return 0;

		case WM_KEYDOWN:
		case WM_SYSKEYDOWN:
		{
			Maho::FInputEvent Event;
			Event.Type    = Maho::EInputEventType::KeyDown;
			Event.KeyCode = static_cast<std::uint32_t>(WParam);
			Event.bRepeat = ((static_cast<std::uintptr_t>(LParam) & (static_cast<std::uintptr_t>(1u) << 30)) != 0);
			PushEvent(Event);
			if (Msg == WM_KEYDOWN)
			{
				return 0;
			}
			break;
		}

		case WM_KEYUP:
		case WM_SYSKEYUP:
		{
			Maho::FInputEvent Event;
			Event.Type    = Maho::EInputEventType::KeyUp;
			Event.KeyCode = static_cast<std::uint32_t>(WParam);
			PushEvent(Event);
			if (Msg == WM_KEYUP)
			{
				return 0;
			}
			break;
		}

		case WM_CHAR:
		{
			const auto Unit = static_cast<std::uint32_t>(WParam);
			if (Unit >= 0xD800u && Unit <= 0xDBFFu)
			{
				PendingHighSurrogate = static_cast<std::uint16_t>(Unit);
				return 0;
			}

			std::uint32_t Codepoint = 0;
			if (Unit >= 0xDC00u && Unit <= 0xDFFFu)
			{
				if (PendingHighSurrogate != 0)
				{
					const std::uint32_t High = static_cast<std::uint32_t>(PendingHighSurrogate - 0xD800u);
					const std::uint32_t Low  = static_cast<std::uint32_t>(Unit - 0xDC00u);
					Codepoint = 0x10000u + ((High << 10) | Low);
				}
				PendingHighSurrogate = 0;
			}
			else
			{
				PendingHighSurrogate = 0;
				Codepoint            = Unit;
			}

			if (Codepoint != 0)
			{
				Maho::FInputEvent Event;
				Event.Type      = Maho::EInputEventType::CharInput;
				Event.Codepoint = Codepoint;
				PushEvent(Event);
			}
			return 0;
		}

		case WM_MOUSEMOVE:
		{
			const float MouseX = ExtractMouseX(LParam);
			const float MouseY = ExtractMouseY(LParam);

			Maho::FInputEvent Event;
			Event.Type = Maho::EInputEventType::MouseMove;
			Event.X    = MouseX;
			Event.Y    = MouseY;

			std::lock_guard Lock(StateMutex);
			// The UNLOCKED relative delta. While the cursor is locked this accumulator is ignored (the
			// pointer is re-centred, so it would be meaningless); `PollEvents` picks the raw one then.
			PendingMoveDeltaX += MouseX - LastMouseX;
			PendingMoveDeltaY += MouseY - LastMouseY;
			LastMouseX = MouseX;
			LastMouseY = MouseY;
			PendingEvents.push_back(Event);
			return 0;
		}

		case WM_INPUT:
		{
			// Raw device motion (FPS camera). Only RELATIVE reports are usable: a remote-desktop / tablet
			// mouse reports `MOUSE_MOVE_ABSOLUTE`, whose `lLastX/Y` are 0..65535 SCREEN coordinates, not
			// deltas — feeding those to a camera makes it snap to a corner.
			UINT Size = 0;
			if (::GetRawInputData(reinterpret_cast<HRAWINPUT>(LParam), RID_INPUT, nullptr, &Size,
					sizeof(RAWINPUTHEADER))
				!= 0)
			{
				break;
			}
			if (Size == 0 || Size > sizeof(RAWINPUT))
			{
				break;
			}

			RAWINPUT Raw{};
			Size = sizeof(RAWINPUT);
			// The return value is the byte COUNT copied (never compare it to `sizeof(RAWINPUT)`: a
			// two-button mouse reports a shorter packet); only `(UINT)-1` means failure.
			const UINT Copied = ::GetRawInputData(reinterpret_cast<HRAWINPUT>(LParam), RID_INPUT, &Raw,
				&Size, sizeof(RAWINPUTHEADER));
			if (Copied == static_cast<UINT>(-1) || Copied < sizeof(RAWINPUTHEADER))
			{
				break;
			}
			if (Raw.header.dwType != RIM_TYPEMOUSE
				|| (Raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0)
			{
				break;
			}

			const LONG DeltaX = Raw.data.mouse.lLastX;
			const LONG DeltaY = Raw.data.mouse.lLastY;
			if (DeltaX == 0 && DeltaY == 0)
			{
				return 0; // a zero-motion report is common; it must not publish an event or a delta
			}

			std::lock_guard Lock(StateMutex);
			PendingRawDeltaX += static_cast<float>(DeltaX);
			PendingRawDeltaY += static_cast<float>(DeltaY);

			// While locked the motion is ALSO published as a `MouseMove`, because that is what every
			// existing consumer (and ImGui) listens to. Its X/Y stay at the last absolute position so a
			// consumer that reads coordinates is not handed a bogus value.
			if (bCursorLocked.load(std::memory_order_acquire))
			{
				Maho::FInputEvent Event;
				Event.Type = Maho::EInputEventType::MouseMove;
				Event.X    = LastMouseX;
				Event.Y    = LastMouseY;
				PendingEvents.push_back(Event);
			}
			return 0;
		}

		case WM_LBUTTONDOWN:
			RecordMouseButton(Hwnd, 0, true, LParam);
			return 0;

		case WM_LBUTTONUP:
			RecordMouseButton(Hwnd, 0, false, LParam);
			return 0;

		case WM_RBUTTONDOWN:
			RecordMouseButton(Hwnd, 1, true, LParam);
			return 0;

		case WM_RBUTTONUP:
			RecordMouseButton(Hwnd, 1, false, LParam);
			return 0;

		case WM_MBUTTONDOWN:
			RecordMouseButton(Hwnd, 2, true, LParam);
			return 0;

		case WM_MBUTTONUP:
			RecordMouseButton(Hwnd, 2, false, LParam);
			return 0;

		case WM_CAPTURECHANGED:
			MouseButtonDownMask = 0;
			return 0;

		case WM_MOUSEWHEEL:
		{
			POINT ScreenPt{
				static_cast<LONG>(static_cast<std::int16_t>(static_cast<std::uint16_t>(static_cast<std::uintptr_t>(LParam) & 0xFFFFu))),
				static_cast<LONG>(static_cast<std::int16_t>(static_cast<std::uint16_t>((static_cast<std::uintptr_t>(LParam) >> 16) & 0xFFFFu)))
			};
			float MouseX = 0.0f;
			float MouseY = 0.0f;
			{
				std::lock_guard Lock(StateMutex);
				if (::ScreenToClient(Hwnd, &ScreenPt) != FALSE)
				{
					LastMouseX = static_cast<float>(ScreenPt.x);
					LastMouseY = static_cast<float>(ScreenPt.y);
				}
				MouseX = LastMouseX;
				MouseY = LastMouseY;
			}

			const auto RawDelta = static_cast<std::int16_t>(
				static_cast<std::uint16_t>((static_cast<std::uintptr_t>(WParam) >> 16) & 0xFFFFu));

			Maho::FInputEvent Event;
			Event.Type       = Maho::EInputEventType::MouseWheel;
			Event.X          = MouseX;
			Event.Y          = MouseY;
			Event.WheelDelta = static_cast<float>(RawDelta) / static_cast<float>(WHEEL_DELTA);
			PushEvent(Event);
			return 0;
		}

		case WM_SIZE:
		{
			const auto NewWidth  = static_cast<std::uint32_t>(static_cast<std::uintptr_t>(LParam) & 0xFFFFu);
			const auto NewHeight = static_cast<std::uint32_t>((static_cast<std::uintptr_t>(LParam) >> 16) & 0xFFFFu);
			CachedWidth.store(NewWidth, std::memory_order_release);
			CachedHeight.store(NewHeight, std::memory_order_release);

			Maho::FInputEvent Event;
			Event.Type = Maho::EInputEventType::WindowResize;
			Event.X    = static_cast<float>(NewWidth);
			Event.Y    = static_cast<float>(NewHeight);

			std::lock_guard Lock(StateMutex);
			// COALESCE: a border drag emits one WM_SIZE per pixel (hundreds per second). Overwriting the
			// tail resize in place keeps a published frame at ONE `WindowResize` — the newest one — so the
			// consumer rebuilds its swapchain at most once per frame instead of once per pixel (each
			// rebuild is a `vkDeviceWaitIdle` plus a full teardown/recreate of the swapchain).
			if (!PendingEvents.empty()
				&& PendingEvents.back().Type == Maho::EInputEventType::WindowResize)
			{
				PendingEvents.back().X = Event.X;
				PendingEvents.back().Y = Event.Y;
			}
			else
			{
				PendingEvents.push_back(Event);
			}
			return 0;
		}

		case WM_SETFOCUS:
		case WM_KILLFOCUS:
		{
			const bool bFocused = (Msg == WM_SETFOCUS);
			bWindowFocused = bFocused;
			if (!bFocused)
			{
				MouseButtonDownMask  = 0;
				PendingHighSurrogate = 0;
			}
			// A locked cursor MUST be released on focus loss (otherwise the user cannot reach another
			// window to click it) and re-applied on focus return — that transition is this one call.
			ApplyCursorLockOnPumpThread();

			Maho::FInputEvent Event;
			Event.Type     = Maho::EInputEventType::WindowFocus;
			Event.bFocused = bFocused;
			PushEvent(Event);
			return 0;
		}

		case WM_ACTIVATE:
		{
			// `WM_ACTIVATE` also fires for the inactive-click case that never sends WM_KILLFOCUS; both
			// paths funnel through the same apply function, which is idempotent.
			if (LOWORD(WParam) == WA_INACTIVE)
			{
				bWindowFocused = false;
				ApplyCursorLockOnPumpThread();
			}
			else
			{
				bWindowFocused = true;
				ApplyCursorLockOnPumpThread();
			}
			return 0;
		}

		case WM_DROPFILES:
		{
			auto Drop = reinterpret_cast<HDROP>(WParam);
			const UINT FileCount = ::DragQueryFileW(Drop, 0xFFFFFFFFu, nullptr, 0);
			for (UINT Index = 0; Index < FileCount; ++Index)
			{
				const UINT CharCount = ::DragQueryFileW(Drop, Index, nullptr, 0);
				if (CharCount == 0)
				{
					continue;
				}
				std::wstring WidePath(static_cast<std::size_t>(CharCount) + 1u, L'\0');
				const UINT Written = ::DragQueryFileW(Drop, Index, WidePath.data(), CharCount + 1u);
				WidePath.resize(static_cast<std::size_t>(Written));
				std::string Utf8Path = WideToUtf8(WidePath);
				if (!Utf8Path.empty())
				{
					DroppedFiles.Push(std::move(Utf8Path));
				}
			}
			::DragFinish(Drop);
			return 0;
		}

		default:
			break;
		}

		return ::DefWindowProcW(Hwnd, Msg, WParam, LParam);
	}
#endif

	// ── Published lock-free window state ──────────────────────────────────────────────────────────

	// Refreshed by the pump thread on create / resize / destroy; read lock-free from any thread.
	std::atomic<void*>         CachedHwnd{ nullptr };
	std::atomic<void*>         CachedHInstance{ nullptr };
	std::atomic<std::uint32_t> CachedWidth{ 0 };
	std::atomic<std::uint32_t> CachedHeight{ 0 };
	std::atomic<bool>          bCachedHeadless{ false };
	std::atomic<bool>          bCachedHasWindow{ false };
	std::atomic<bool>          bCachedShouldClose{ false };
	std::atomic<bool>          bInSizeMove{ false };

	// ── Dedicated Win32 affinity thread (created on demand, only for a real window) ───────────────

	std::thread                      PumpThread;
	mutable std::mutex               PumpMutex;
	mutable std::mutex               LifecycleMutex; // serialises the OWNER thread's synchronous commands
	std::condition_variable          PumpCv;
	std::deque<FPumpCommand>         PumpQueue;
	std::uint64_t                    PumpPending = 0;
	std::thread::id                  PumpThreadId{};
	bool                             bPumpStopping = false;
	bool                             bPumpReady    = false;
	bool                             bLastResult   = false;
#if defined(_WIN32)
	HANDLE                           PumpWakeEvent = nullptr;
#endif

	// ── Shared input accumulator (pump thread WRITES under `StateMutex`, `PollEvents` SWAPS out) ──

	mutable std::mutex             StateMutex;
	std::vector<Maho::FInputEvent> PendingEvents;
	float                          LastMouseX = 0.0f;
	float                          LastMouseY = 0.0f;

	/// @brief Frame-accumulated relative motion, consumed by `PollEvents` (under `StateMutex`).
	///
	/// Two accumulators on purpose: `Raw*` is the unaccelerated device motion (`WM_INPUT`, used while the
	/// cursor is locked) and `Move*` is the client-area position delta (`WM_MOUSEMOVE`, used when it is
	/// not). `PollEvents` picks one, publishes it, and zeroes BOTH so one pump's motion lands in exactly
	/// one published frame.
	float                          PendingRawDeltaX  = 0.0f;
	float                          PendingRawDeltaY  = 0.0f;
	float                          PendingMoveDeltaX = 0.0f;
	float                          PendingMoveDeltaY = 0.0f;

	/// @brief The published cursor-lock REQUEST (read from any thread, written by `SetCursorLocked`).
	std::atomic<bool>              bCursorLocked{ false };

	// ── Pump-thread-only cursor/window state (never touched outside the affinity thread) ─────────

	/// @brief The window currently has keyboard focus (a locked cursor is released while it does not).
	bool                           bWindowFocused    = false;
	/// @brief Whether THIS module is the one that hid the cursor (so exactly one show restores it).
	bool                           bCursorHidden     = false;
	/// @brief Whether raw mouse input is registered (and therefore needs a `RIDEV_REMOVE` on destroy).
	bool                           bRawInputRegistered = false;

	// ── Pump-thread-only window state (never touched outside the affinity thread) ────────────────

#if defined(_WIN32)
	HWND          WindowHandle         = nullptr;
	HINSTANCE     InstanceHandle       = nullptr;
	bool          bClassRegistered     = false;
	std::uint8_t  MouseButtonDownMask  = 0;
	std::uint16_t PendingHighSurrogate = 0;
#endif

	// ── Thread-safe frame-tagged input ring (16 slots) and OS drag-and-drop mailbox ───────────────

	mutable std::mutex                             InputRingMutex;
	std::array<FInputRingSlot, KInputRingCapacity> InputRing{};
	std::size_t                                    InputRingWriteIndex = 0;
	Maho::TMailbox<std::string>                    DroppedFiles;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FPlatformModule, "Platform", nullptr)
