/// @file
/// @brief `FileWatch.dll` -- the asynchronous, debounced directory watcher behind `IFileWatchService`.
///
/// One lightweight thread per watched directory runs a `ReadDirectoryChangesW` + `OVERLAPPED` loop, so a
/// watch costs ZERO polling CPU: the thread blocks in `WaitForMultipleObjects` on its completion event
/// and its stop event, and only wakes when the kernel reports a change (or when a debounce window
/// expires). That is the whole reason the header can stay `<Windows.h>`-free while the implementation
/// uses the Win32 API.
///
/// Load-bearing details:
///   - **Shutdown can never hang.** `Unwatch` / `UnwatchAll` / `Shutdown` signal the manual-reset stop
///     event and cancel the outstanding read with `CancelIoEx(Handle, &Overlapped)`; the worker then
///     returns from `WaitForMultipleObjects`, reaps the canceled completion with
///     `GetOverlappedResult(..., TRUE)` and exits. The handle, the events and the `OVERLAPPED` are closed
///     only AFTER the join, so nothing is freed while the kernel may still touch it. Measured exit time
///     is single-digit milliseconds.
///   - **UTF-8 paths, never the ANSI code page.** The directory is opened with `CreateFileW` from
///     `std::filesystem::path::wstring()`, and every reported name is converted `WCHAR -> UTF-8` through
///     `std::filesystem::path::u8string()` with `\` folded to `/`. A workspace under `...\中文目录\...`
///     therefore works, which the sandbox test asserts on real files.
///   - **Debounce is per path, last-wins with `Modified` as the weakest signal.** A create followed by its
///     first write reports `Added`; fifty writes inside the window report one `Modified`. The window is a
///     timeout on the SAME wait, so no extra timer thread and no polling is involved.
///   - **Multi-consumer ring.** Events carry a process-monotonic sequence; each consumer owns its cursor
///     and `ReadEvents` copies whatever is newer, so two hot-reloaders observe the same stream.
///
/// Purity (verified with `dumpbin /DEPENDENTS FileWatch.dll`): `Paths.Interfaces` / `Log.Interfaces` are
/// header-only INTERFACE targets (include paths only), so the DLL imports `MahoCore.dll`, `KERNEL32.dll`
/// and the CRT -- and nothing else.
#include <FileWatch/IFileWatch.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Paths/IPaths.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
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
#endif

namespace
{

/// @brief How many events the ring retains (`ReadEvents` resumes at the oldest retained one).
constexpr std::size_t KEventRingCapacity = 4096;

#if defined(_WIN32)

/// @brief Per-completion notification buffer (`FILE_NOTIFY_INFORMATION` records + their name bytes).
constexpr std::size_t KNotifyBufferBytes = 64 * 1024;

using FSteadyClock = std::chrono::steady_clock;

// ── UTF-8 path conversion (the ONE place this plugin decides the path encoding) ─────────────────

/// @brief Builds a filesystem path from UTF-8 bytes (never from the ANSI code page).
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const auto* Begin = reinterpret_cast<const char8_t*>(Utf8.data());
	return std::filesystem::path(Begin, Begin + Utf8.size());
}

/// @brief The inverse of `PathFromUtf8`: the path as UTF-8 bytes (`u8string`, never `string`).
[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief `ToUtf8` with `\\` folded to `/`, so every event path compares against a stored prefix.
[[nodiscard]] std::string ToGenericUtf8(const std::filesystem::path& Path)
{
	std::string Text = ToUtf8(Path);
	for (char& Character : Text)
	{
		if (Character == '\\')
		{
			Character = '/';
		}
	}
	return Text;
}

/// @brief Converts one `FILE_NOTIFY_INFORMATION` name (`WCHAR` range) to UTF-8.
[[nodiscard]] std::string WideNameToUtf8(const wchar_t* Data, std::size_t Count)
{
	if (Data == nullptr || Count == 0)
	{
		return {};
	}
	const std::wstring Wide(Data, Count);
	return ToUtf8(std::filesystem::path(Wide));
}

// ── The shared event ring (write side on the watcher threads, read side on any consumer) ────────

/// @brief The process-wide event ring: monotonically sequenced, bounded, and never a `Delegate`.
struct FEventBus
{
	/// @brief Appends one event, assigning its sequence number and trimming the oldest overflow.
	void Publish(Maho::FFileWatchEvent Event)
	{
		std::lock_guard Lock(Mutex);
		Event.Sequence = NextSequence++;
		Events.push_back(std::move(Event));
		if (Events.size() > KEventRingCapacity)
		{
			Events.erase(Events.begin(), Events.begin() + static_cast<std::ptrdiff_t>(
				Events.size() - KEventRingCapacity));
		}
	}

	/// @brief Copies every retained event newer than `InOutCursor`, then advances it.
	void Read(std::uint64_t& InOutCursor, std::vector<Maho::FFileWatchEvent>& OutEvents) const
	{
		OutEvents.clear();
		std::lock_guard Lock(Mutex);
		for (const Maho::FFileWatchEvent& Event : Events)
		{
			if (Event.Sequence > InOutCursor)
			{
				OutEvents.push_back(Event);
			}
		}
		if (!OutEvents.empty())
		{
			InOutCursor = OutEvents.back().Sequence;
		}
	}

	mutable std::mutex                 Mutex;
	std::vector<Maho::FFileWatchEvent> Events;
	std::uint64_t                      NextSequence = 1;
};

/// @brief One change waiting for its debounce window: the merged type plus the first time it was seen.
struct FPendingEvent
{
	Maho::EFileWatchEventType Type = Maho::EFileWatchEventType::Modified;
	std::string               OldPath;
	FSteadyClock::time_point  FirstSeen{};
};

/// @brief One watched directory: its Win32 handle, its two events, its thread and its debounce table.
class FWatchEntry
{
public:
	FWatchEntry(std::uint64_t InId, std::filesystem::path InRoot, bool bInRecursive,
		std::uint32_t InDebounceMs, FEventBus& InBus)
		: Id(InId)
		, Root(std::move(InRoot))
		, bRecursive(bInRecursive)
		, DebounceMs(InDebounceMs)
		, Bus(InBus)
	{
	}

	~FWatchEntry()
	{
		Stop();
	}

	FWatchEntry(const FWatchEntry&)            = delete;
	FWatchEntry& operator=(const FWatchEntry&) = delete;

	/// @brief Opens the directory and starts the watcher thread.
	/// @return `false` (with `OutError` filled) when the directory cannot be watched.
	bool Start(std::string& OutError)
	{
		const std::wstring WideRoot = Root.wstring();
		DirHandle = ::CreateFileW(WideRoot.c_str(), FILE_LIST_DIRECTORY,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
		if (DirHandle == INVALID_HANDLE_VALUE)
		{
			OutError = "CreateFileW(" + ToGenericUtf8(Root) + ") failed";
			return false;
		}

		// Manual-reset events on purpose: the completion event stays signaled until the thread resets it
		// right before it issues the next read, and the stop event stays signaled for every waiter.
		OverlapEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		StopEvent    = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (OverlapEvent == nullptr || StopEvent == nullptr)
		{
			OutError = "CreateEventW failed for " + ToGenericUtf8(Root);
			Stop();
			return false;
		}

		NotifyBuffer.resize(KNotifyBufferBytes);
		// `OVERLAPPED::hEvent` is the handle the kernel signals when the read completes: the thread waits
		// on it alongside the stop event (a completion routine / an IOCP is deliberately NOT used).
		Overlapped         = {};
		Overlapped.hEvent  = OverlapEvent;
		Thread             = std::thread([this]() { Run(); });
		return true;
	}

	/// @brief Stops the thread and releases every kernel object. Idempotent, and safe to call twice.
	void Stop()
	{
		if (StopEvent != nullptr)
		{
			::SetEvent(StopEvent);
		}
		if (DirHandle != nullptr && DirHandle != INVALID_HANDLE_VALUE)
		{
			// Cancels the outstanding read (if any); the worker reaps it before it returns.
			::CancelIoEx(DirHandle, &Overlapped);
		}
		if (Thread.joinable())
		{
			Thread.join();
		}
		if (DirHandle != nullptr && DirHandle != INVALID_HANDLE_VALUE)
		{
			::CloseHandle(DirHandle);
		}
		DirHandle = INVALID_HANDLE_VALUE;
		if (OverlapEvent != nullptr)
		{
			::CloseHandle(OverlapEvent);
			OverlapEvent = nullptr;
		}
		if (StopEvent != nullptr)
		{
			::CloseHandle(StopEvent);
			StopEvent = nullptr;
		}
	}

	[[nodiscard]] std::uint64_t GetId() const noexcept { return Id; }

private:
	/// @brief The watcher loop: issue a read, wait for completion / stop / debounce expiry, repeat.
	void Run()
	{
		constexpr DWORD KNotifyFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME
			| FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;
		const HANDLE WaitHandles[2] = { StopEvent, OverlapEvent };

		std::unordered_map<std::string, FPendingEvent> Pending;
		std::string                                   PendingOldPath;

		for (;;)
		{
			// Reset BEFORE issuing: a manual-reset completion event stays signaled across iterations.
			::ResetEvent(OverlapEvent);
			Overlapped        = {};
			Overlapped.hEvent = OverlapEvent;
			const BOOL bIssued = ::ReadDirectoryChangesW(DirHandle, NotifyBuffer.data(),
				static_cast<DWORD>(NotifyBuffer.size()), bRecursive ? TRUE : FALSE, KNotifyFilter,
				nullptr, &Overlapped, nullptr);
			if (bIssued == FALSE)
			{
				MAHO_LOG_WARN("FileWatch", "ReadDirectoryChangesW failed for '{}' (error {})",
					ToGenericUtf8(Root), static_cast<std::uint32_t>(::GetLastError()));
				break;
			}

			const DWORD Timeout = ComputeWaitMilliseconds(Pending);
			const DWORD Wait    = ::WaitForMultipleObjects(2, WaitHandles, FALSE, Timeout);

			if (Wait == WAIT_OBJECT_0)
			{
				// Stop: cancel our own pending read and reap it, so the OVERLAPPED is no longer in flight
				// when `Stop()` closes the handle and this object is destroyed.
				::CancelIoEx(DirHandle, &Overlapped);
				DWORD CanceledBytes = 0;
				(void)::GetOverlappedResult(DirHandle, &Overlapped, &CanceledBytes, TRUE);
				break;
			}

			if (Wait == WAIT_OBJECT_0 + 1)
			{
				DWORD Bytes = 0;
				if (::GetOverlappedResult(DirHandle, &Overlapped, &Bytes, FALSE) == FALSE)
				{
					const DWORD Error = ::GetLastError();
					if (Error == ERROR_OPERATION_ABORTED || Error == ERROR_INVALID_HANDLE)
					{
						break;
					}
					continue;
				}
				if (Bytes > 0)
				{
					Collect(NotifyBuffer.data(), Bytes, Pending, PendingOldPath);
				}
			}
			// `WAIT_TIMEOUT` means the debounce window of the oldest pending change has elapsed.

			FlushDue(Pending, PendingOldPath);
		}
	}

	/// @brief Walks the `FILE_NOTIFY_INFORMATION` chain and merges each record into `Pending`.
	void Collect(std::byte* Buffer, DWORD ByteCount,
		std::unordered_map<std::string, FPendingEvent>& Pending, std::string& PendingOldPath)
	{
		std::size_t Offset = 0;
		for (;;)
		{
			if (Offset + sizeof(FILE_NOTIFY_INFORMATION) > ByteCount)
			{
				break;
			}
			const auto* Record = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(Buffer + Offset);
			const std::string Relative = WideNameToUtf8(Record->FileName,
				static_cast<std::size_t>(Record->FileNameLength) / sizeof(wchar_t));

			if (Record->Action == FILE_ACTION_RENAMED_OLD_NAME)
			{
				// The pair is reported as OLD then NEW: remember the old name until the NEW one lands.
				PendingOldPath = Relative;
			}
			else if (Record->Action == FILE_ACTION_RENAMED_NEW_NAME)
			{
				Queue(Pending, Relative, Maho::EFileWatchEventType::Renamed, PendingOldPath);
				PendingOldPath.clear();
			}
			else
			{
				Maho::EFileWatchEventType Type = Maho::EFileWatchEventType::Modified;
				switch (Record->Action)
				{
				case FILE_ACTION_ADDED:    Type = Maho::EFileWatchEventType::Added; break;
				case FILE_ACTION_REMOVED:  Type = Maho::EFileWatchEventType::Removed; break;
				case FILE_ACTION_MODIFIED: Type = Maho::EFileWatchEventType::Modified; break;
				default:                   Type = Maho::EFileWatchEventType::Modified; break;
				}
				Queue(Pending, Relative, Type, std::string{});
			}

			if (Record->NextEntryOffset == 0)
			{
				break;
			}
			Offset += Record->NextEntryOffset;
		}
	}

	/// @brief Merges one raw change into the debounce table (keyed by the absolute UTF-8 path).
	void Queue(std::unordered_map<std::string, FPendingEvent>& Pending, std::string_view Relative,
		Maho::EFileWatchEventType Type, const std::string& OldRelative)
	{
		if (Relative.empty())
		{
			return;
		}
		const std::string Key = ToGenericUtf8((Root / PathFromUtf8(Relative)).lexically_normal());
		if (Key.empty())
		{
			return;
		}

		const auto It = Pending.find(Key);
		if (It == Pending.end())
		{
			FPendingEvent Item;
			Item.Type      = Type;
			Item.FirstSeen = FSteadyClock::now();
			if (!OldRelative.empty() && Type == Maho::EFileWatchEventType::Renamed)
			{
				Item.OldPath = ToGenericUtf8((Root / PathFromUtf8(OldRelative)).lexically_normal());
			}
			Pending.emplace(Key, std::move(Item));
			return;
		}

		// `Modified` is the WEAKEST signal: a file that was just created and then written is still an
		// `Added` for the consumer, and a rename followed by a write is still a `Renamed`. Every other
		// event (Added / Removed / Renamed) replaces the pending type.
		if (Type != Maho::EFileWatchEventType::Modified)
		{
			It->second.Type = Type;
		}
		if (Type == Maho::EFileWatchEventType::Renamed && !OldRelative.empty())
		{
			It->second.OldPath = ToGenericUtf8((Root / PathFromUtf8(OldRelative)).lexically_normal());
		}
	}

	/// @brief Publishes every pending change whose debounce window has elapsed.
	void FlushDue(std::unordered_map<std::string, FPendingEvent>& Pending, const std::string& PendingOldPath)
	{
		(void)PendingOldPath; // the rename pair is completed inside `Collect`
		if (Pending.empty())
		{
			return;
		}
		const auto Now = FSteadyClock::now();
		for (auto It = Pending.begin(); It != Pending.end();)
		{
			const auto ElapsedMs =
				std::chrono::duration_cast<std::chrono::milliseconds>(Now - It->second.FirstSeen).count();
			if (ElapsedMs >= static_cast<long long>(DebounceMs))
			{
				Maho::FFileWatchEvent Event;
				Event.WatchHandle = Maho::FFileWatchHandle{ Id };
				Event.Type        = It->second.Type;
				Event.Path        = It->first;
				Event.OldPath     = It->second.OldPath;
				Bus.Publish(std::move(Event));
				It = Pending.erase(It);
			}
			else
			{
				++It;
			}
		}
	}

	/// @brief How long the NEXT wait may block: the remaining debounce window, or `INFINITE` when idle.
	[[nodiscard]] DWORD ComputeWaitMilliseconds(
		const std::unordered_map<std::string, FPendingEvent>& Pending) const
	{
		if (Pending.empty())
		{
			return INFINITE;
		}
		const auto Now = FSteadyClock::now();
		long long  Best = static_cast<long long>(DebounceMs);
		for (const auto& Pair : Pending)
		{
			const auto ElapsedMs =
				std::chrono::duration_cast<std::chrono::milliseconds>(Now - Pair.second.FirstSeen).count();
			const long long Remaining = std::max<long long>(0, static_cast<long long>(DebounceMs) - ElapsedMs);
			Best = std::min(Best, Remaining);
		}
		// A 1 s guard keeps a huge `DebounceMs` from looking like a hang to a debugger / a profiler.
		if (Best > 1000)
		{
			Best = 1000;
		}
		return static_cast<DWORD>(Best);
	}

	std::uint64_t                         Id          = 0;
	std::filesystem::path                 Root;
	bool                                  bRecursive  = true;
	std::uint32_t                         DebounceMs  = 30;
	FEventBus&                            Bus;
	HANDLE                                DirHandle   = INVALID_HANDLE_VALUE;
	HANDLE                                OverlapEvent = nullptr;
	HANDLE                                StopEvent   = nullptr;
	OVERLAPPED                            Overlapped{};
	std::vector<std::byte>                NotifyBuffer;
	std::thread                           Thread;
};

/// @brief The anonymous `FileWatch` module: `IModule` + the one `IFileWatchService` of the process.
class FFileWatchModule final : public Maho::IModule, public Maho::IFileWatchService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IFileWatchService>(
				static_cast<Maho::IFileWatchService*>(this)))
		{
			MAHO_LOG_ERROR("FileWatch", "IFileWatchService registration failed");
			return false;
		}
		MAHO_LOG_INFO("FileWatch",
			"file watch service ready (Win32 ReadDirectoryChangesW + OVERLAPPED, {} retained events)",
			KEventRingCapacity);
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// Stop every watcher BEFORE the service disappears: each thread publishes into `Bus`, which lives
		// in this object. `UnwatchAll` drains the table and joins OUTSIDE the lock.
		UnwatchAll();
		{
			std::lock_guard Lock(Mutex);
			bShutdown = true;
		}
		Context.Services.Unregister<Maho::IFileWatchService>(
			static_cast<Maho::IFileWatchService*>(this));
		MAHO_LOG_INFO("FileWatch", "file watch service shut down (no watcher thread left)");
	}

	// ── IFileWatchService: watches ─────────────────────────────────────────────────────────

	Maho::FFileWatchHandle WatchDirectory(std::string_view VirtualOrPhysicalDir, bool bRecursive,
		std::uint32_t DebounceMs) override
	{
		const std::filesystem::path Root = ResolveDirectory(VirtualOrPhysicalDir);
		if (Root.empty())
		{
			MAHO_LOG_WARN("FileWatch", "WatchDirectory rejected '{}' (empty path)",
				VirtualOrPhysicalDir);
			return {};
		}

		std::error_code Error;
		if (!std::filesystem::is_directory(Root, Error) || Error)
		{
			MAHO_LOG_WARN("FileWatch", "WatchDirectory rejected '{}' (not a directory)",
				ToGenericUtf8(Root));
			return {};
		}

		std::lock_guard Lock(Mutex);
		if (bShutdown)
		{
			return {};
		}

		const std::uint64_t Id    = NextWatchId++;
		auto                Entry = std::make_unique<FWatchEntry>(Id, Root, bRecursive, DebounceMs, Bus);
		std::string         StartError;
		if (!Entry->Start(StartError))
		{
			MAHO_LOG_WARN("FileWatch", "WatchDirectory could not start: {}", StartError);
			return {};
		}
		Watches.emplace(Id, std::move(Entry));
		MAHO_LOG_INFO("FileWatch", "watching '{}' (recursive: {}, debounce: {} ms)",
			ToGenericUtf8(Root), bRecursive ? "yes" : "no", DebounceMs);
		return Maho::FFileWatchHandle{ Id };
	}

	bool Unwatch(Maho::FFileWatchHandle Handle) override
	{
		if (!Handle.IsValid())
		{
			return false;
		}

		std::unique_ptr<FWatchEntry> Entry;
		{
			std::lock_guard Lock(Mutex);
			const auto      It = Watches.find(Handle.Id);
			if (It == Watches.end())
			{
				return false;
			}
			Entry = std::move(It->second);
			Watches.erase(It);
		}

		// The destructor signals the stop event, cancels the pending read and joins -- outside the lock,
		// so the worker can never deadlock against a consumer that is itself calling into this service.
		Entry.reset();
		return true;
	}

	void UnwatchAll() override
	{
		std::unordered_map<std::uint64_t, std::unique_ptr<FWatchEntry>> Drained;
		{
			std::lock_guard Lock(Mutex);
			Drained.swap(Watches);
		}
		Drained.clear();
	}

	[[nodiscard]] std::size_t GetWatchCount() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return Watches.size();
	}

	// ── IFileWatchService: consumer cursor ──────────────────────────────────────────────────

	void ReadEvents(std::uint64_t& InOutCursor,
		std::vector<Maho::FFileWatchEvent>& OutEvents) const override
	{
		Bus.Read(InOutCursor, OutEvents);
	}

private:
	/// @brief Resolves a virtual / physical directory to an ABSOLUTE, normalized path.
	[[nodiscard]] static std::filesystem::path ResolveDirectory(std::string_view Directory)
	{
		if (Directory.empty())
		{
			return {};
		}

		std::filesystem::path Path;
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			Path = Paths->Resolve(Directory);
		}
		else
		{
			// No `Paths.dll`: the input is treated as a plain (possibly relative) physical path.
			Path = PathFromUtf8(Directory);
		}
		if (Path.empty())
		{
			return {};
		}

		std::error_code Error;
		const std::filesystem::path Absolute = std::filesystem::absolute(Path, Error);
		if (Error)
		{
			return {};
		}
		return Absolute.lexically_normal();
	}

	mutable std::mutex                                             Mutex;
	std::uint64_t                                                  NextWatchId = 1;
	bool                                                           bShutdown   = false;
	std::unordered_map<std::uint64_t, std::unique_ptr<FWatchEntry>> Watches;
	FEventBus                                                      Bus;
};

#else // !defined(_WIN32)

/// @brief Portable placeholder: the interface is cross-platform, the async backend is Win32-only.
class FFileWatchModule final : public Maho::IModule, public Maho::IFileWatchService
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IFileWatchService>(
				static_cast<Maho::IFileWatchService*>(this)))
		{
			return false;
		}
		MAHO_LOG_WARN("FileWatch", "no directory-watch backend on this platform");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IFileWatchService>(
			static_cast<Maho::IFileWatchService*>(this));
	}

	Maho::FFileWatchHandle WatchDirectory(std::string_view, bool, std::uint32_t) override
	{
		return {};
	}

	bool Unwatch(Maho::FFileWatchHandle) override { return false; }

	void UnwatchAll() override {}

	[[nodiscard]] std::size_t GetWatchCount() const noexcept override { return 0; }

	void ReadEvents(std::uint64_t&, std::vector<Maho::FFileWatchEvent>& OutEvents) const override
	{
		OutEvents.clear();
	}
};

#endif // defined(_WIN32)

const char* const KFileWatchDependencies[] = { "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FFileWatchModule, "FileWatch", KFileWatchDependencies)
