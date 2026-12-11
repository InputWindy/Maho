/// @file
/// @brief Pure interface for the OPTIONAL Platform plugin (`IPlatform`): OS window, dedicated
///        affinity message pump, atomic published window state, and frame-tagged `FInputFrame` ring.
///
/// Thread contract (the reason this interface exists in this shape): the window's message queue belongs
/// to ONE dedicated affinity thread, which pumps CONTINUOUSLY for as long as the window exists. No other
/// call may wait for that thread — `PollEvents` only swaps an accumulator, every getter is atomic. That is
/// what keeps the engine's frame loop alive while Win32 runs its modal move/size loop inside
/// `DispatchMessageW` during an interactive window drag.
///
/// CLI / compute / server applications simply do NOT install `Platform.dll` — `GetPlatform()`
/// returns `nullptr` and zero OS window resources are touched.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

enum class EInputEventType : std::uint8_t
{
	None = 0,
	KeyDown,
	KeyUp,
	CharInput,
	MouseMove,
	MouseButtonDown,
	MouseButtonUp,
	MouseWheel,
	WindowResize,
	WindowFocus,
};

struct FInputEvent
{
	EInputEventType Type      = EInputEventType::None;
	std::uint32_t   KeyCode   = 0;     // Platform virtual key code (e.g. VK_ESCAPE = 0x1B on Win32)
	std::uint32_t   Codepoint = 0;     // UTF-32 character for CharInput
	std::uint8_t    Button    = 0;     // 0=Left, 1=Right, 2=Middle
	bool            bRepeat   = false;
	bool            bFocused  = false;
	float           X         = 0.0f;  // Mouse X or Resize Width
	float           Y         = 0.0f;  // Mouse Y or Resize Height
	float           WheelDelta = 0.0f;
};

/// @brief Immutable frame-tagged snapshot produced once per `PollEvents(FrameNumber)`.
///        Multiple consumers (Game, Editor) each keep their own cursor so they never steal events.
struct FInputFrame
{
	std::uint64_t            FrameNumber = 0;
	std::uint32_t            WindowWidth = 0;
	std::uint32_t            WindowHeight = 0;
	float                    MouseX = 0.0f;
	float                    MouseY = 0.0f;

	/// @brief Frame-accumulated RELATIVE mouse delta X (raw input while the cursor is locked).
	///
	/// This is the FPS camera's yaw/pitch source, and it is deliberately NOT `MouseX - PreviousX`: while
	/// the cursor is locked the pointer is re-centred every pump, so an absolute delta would be zero (or
	/// a wrap-around spike). With `bCursorLocked == true` it carries the OS raw-motion delta; unlocked it
	/// falls back to the plain client-area move delta.
	float                    MouseDeltaX = 0.0f;

	/// @brief Frame-accumulated relative mouse delta Y (see `MouseDeltaX`).
	float                    MouseDeltaY = 0.0f;

	/// @brief The cursor-lock state this frame was captured in (the snapshot is self-describing).
	bool                     bCursorLocked = false;

	std::vector<FInputEvent> Events;
};

struct FWindowDesc
{
	std::string   Title     = "Maho";
	std::uint32_t Width     = 1280;
	std::uint32_t Height    = 720;
	bool          bHeadless = false; // true = no OS window created (automated tests / servers)
	bool          bResizable = true;
};

class IPlatform
{
public:
	virtual ~IPlatform() = default;

	/// @brief Creates the window on the dedicated Platform affinity thread and IMMEDIATELY publishes
	///        cached window handle/dimensions before returning.
	virtual bool CreateWindow(const FWindowDesc& Desc) = 0;

	/// @brief Destroys the window on the dedicated Platform affinity thread.
	virtual void DestroyWindow() = 0;

	/// @brief Publishes ONE frame-tagged input snapshot and returns immediately.
	///
	/// It only swaps out the events the Platform affinity thread has accumulated so far (a short lock,
	/// microseconds), so it can NEVER stall on Win32's MODAL move/size loop (`WM_ENTERSIZEMOVE` ..
	/// `WM_EXITSIZEMOVE`): that loop lives inside `DispatchMessageW` on the affinity thread for the whole
	/// duration of a user's border drag. Consecutive `WM_SIZE` messages are coalesced in place by the
	/// platform, so one published frame carries at most one `WindowResize` — the newest size.
	virtual void PollEvents(std::uint64_t FrameNumber) = 0;

	/// @brief Reads all published input frames with `FrameNumber > InOutCursor` (updating cursor).
	virtual void ReadInputFrames(std::uint64_t& InOutCursor, std::vector<FInputFrame>& OutFrames) const = 0;

	/// @brief Drains OS drag-and-drop file paths received since the last call.
	virtual void DrainDroppedFiles(std::vector<std::string>& OutPaths) = 0;

	// ── FPS camera cursor control ──────────────────────────────────────────────────────────

	/// @brief Locks / unlocks the OS cursor inside the client area, hides it and enables raw relative
	///        mouse deltas (FPS camera mode).
	///
	/// While locked the pointer is re-centred every pump and the OS cursor is hidden, so the mouse can
	/// never leave the window and no pointer acceleration curve is applied: the deltas that reach
	/// `FInputFrame::MouseDeltaX/Y` are the raw motion of the device.
	///
	/// Focus contract: a locked cursor is TEMPORARILY released when the window loses focus
	/// (`WM_KILLFOCUS` / `WM_ACTIVATE` deactivated) — the clip is dropped and the cursor becomes visible
	/// again — and re-applied automatically when focus returns. `DestroyWindow` / `Shutdown` always
	/// `ClipCursor(nullptr)` and restore cursor visibility, so the user's mouse can never be trapped.
	///
	/// @note Safe to call from ANY thread: the request is marshalled onto the Platform affinity thread,
	///       which is the only thread that may touch `ShowCursor` / `ClipCursor` for this window.
	/// @note In headless mode this only records the flag (no Win32 call is made), so a headless test can
	///       assert the state machine without a window.
	virtual void SetCursorLocked(bool bLocked) = 0;

	/// @brief Whether the cursor lock is currently requested (lock-free, safe from any thread).
	[[nodiscard]] virtual bool IsCursorLocked() const noexcept = 0;

	/// @brief Lock-free cached window queries (safe from ANY thread).
	[[nodiscard]] virtual void*         GetNativeWindowHandle() const noexcept = 0;
	[[nodiscard]] virtual void*         GetNativeInstanceHandle() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetWidth() const noexcept              = 0;
	[[nodiscard]] virtual std::uint32_t GetHeight() const noexcept             = 0;
	[[nodiscard]] virtual bool          IsHeadless() const noexcept            = 0;
	[[nodiscard]] virtual bool          HasWindow() const noexcept             = 0;
	[[nodiscard]] virtual bool          ShouldClose() const noexcept           = 0;
	virtual void                        RequestClose() noexcept                = 0;
	virtual void                        SetTitle(std::string_view NewTitle)    = 0;
};

[[nodiscard]] inline IPlatform* GetPlatform() noexcept
{
	return GetService<IPlatform>();
}

} // namespace Maho
