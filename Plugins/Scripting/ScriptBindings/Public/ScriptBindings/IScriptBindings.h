/// @file
/// @brief The RUNTIME script control surface (`IScriptBindingsService`): the one place that publishes
///        `World.*` / `Input.*` / `Time.*` / `Log.*` into a script VM.
///
/// Layering (the whole reason this lives under `Plugins/Scripting/`):
///   - It is a pure MECHANISM: every name it publishes is a runtime fact the ENGINE owns (an entity, a
///     transform, a key edge, a frame clock, a log line). Nothing here names a game concept, a HUD view, a
///     gameplay stack or a project asset, so the surface is identical for every project that installs it.
///   - It contains **zero `<lua.h>` and zero `<sol/sol.hpp>`**. Every function travels through
///     `IScriptService::RegisterNativeFunction` as an `FScriptNativeFn` over `FScriptValue`, so this DLL
///     never learns which language is on the other side and a Python / C# backend gets the same API for
///     free.
///   - Every entry point is FAIL-SOFT: a missing optional service (no `GameWorld`, no `Log`) or a
///     malformed argument answers `Nil` / `false` and never crashes the VM.
///
/// Two published snapshots, because a script may only read what the HOST's frame loop measured:
///   - `UpdateInputSnapshot` carries the frame's key / mouse edges and the pointer delta (`FInputFrame`);
///   - `UpdateTimeSnapshot` carries the frame's delta / elapsed time / frame index / fixed step.
/// Both are pushed, never pulled from a wall clock: a deterministic test (and a fixed-step game) needs the
/// clock it supplied, not `steady_clock` inside a binding.
///
/// Lifecycle contract (load-bearing):
///   - `Startup` registers the service and calls `BindAll()`.
///   - `Shutdown` MUST call `UnbindAll()`: every published function is a closure that captures the module
///     instance, so a binding left in the service cache after this DLL unloads would be a dangling
///     `this`. `UnbindAll` also removes the `World` / `Input` / `Time` / `Log` tables from the live VM, so
///     a script that runs after the uninstall sees a clean global namespace instead of half-dead functions.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Platform/IPlatform.h>

#include <cstddef>
#include <cstdint>

namespace Maho
{

class FWorldObjects;

/// @brief The HOST's clock for one frame, published into `Time.*`.
///
/// One struct instead of four setters, because the four numbers are one fact: the frame the host is about
/// to run. `ElapsedSeconds` is monotonic game time (it never jumps when the script is reloaded), and
/// `FixedDeltaSeconds` is the simulation step a fixed-step game advances by -- `0` means "this host does
/// not run a fixed step", which `Time.GetFixedDelta()` then reports verbatim instead of inventing one.
struct FScriptTimeFrame
{
	std::uint64_t FrameNumber       = 0; ///< Monotonic frame index (the same one the task system advanced).
	double        DeltaSeconds      = 0.0; ///< This frame's delta time in seconds.
	double        ElapsedSeconds    = 0.0; ///< Total game time in seconds since the host started.
	double        FixedDeltaSeconds = 0.0; ///< The fixed simulation step in seconds (`0` == none).
};

/// @brief The runtime script bindings service (implemented by the anonymous `ScriptBindings.dll`).
class IScriptBindingsService
{
public:
	virtual ~IScriptBindingsService() = default;

	/// Borrow the host's logical object directory until UnbindAll or a null assignment.
	/// This gives imported multipart instances the same API as script-created objects.
	virtual void SetWorldObjects(FWorldObjects* Directory) noexcept = 0;

	/// @brief Publishes this frame's input state to the `Input.*` bindings.
	///
	/// Called once per frame by the host. It records the frame-accumulated raw mouse deltas and folds the
	/// frame's `Events` into a key DOWN-set plus a per-frame PRESSED-set, which is exactly the
	/// `IsKeyDown` / `WasKeyPressed` pair a movement script needs (`WasKeyPressed` is a rising edge: true
	/// on the frame a key went down, false afterwards). The absolute pointer position is deliberately NOT
	/// republished here -- a host that needs it reads `IPlatform` directly, and a second copy of a value
	/// nobody in the script layer consumes would only be able to disagree with the first.
	virtual void UpdateInputSnapshot(const FInputFrame& Frame) = 0;

	/// @brief Forgets every recorded key / mouse button and the pointer state.
	virtual void ResetInputState() = 0;

	/// @brief Publishes this frame's clock to the `Time.*` bindings (see `FScriptTimeFrame`).
	virtual void UpdateTimeSnapshot(const FScriptTimeFrame& Frame) = 0;

	/// @brief Registers every `World.*` / `Input.*` / `Time.*` / `Log.*` function.
	/// @return `false` when no `IScriptService` is installed (nothing can be published); `true` otherwise,
	///         including a repeat call (a second `BindAll` is idempotent and re-registers the same names).
	virtual bool BindAll() = 0;

	/// @brief Removes every function and module table this plugin published.
	virtual void UnbindAll() = 0;

	/// @brief Number of native functions this plugin has currently published.
	[[nodiscard]] virtual std::size_t GetBoundFunctionCount() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the script bindings (`nullptr` when ScriptBindings is absent).
[[nodiscard]] inline IScriptBindingsService* GetScriptBindings() noexcept
{
	return GetService<IScriptBindingsService>();
}

} // namespace Maho
