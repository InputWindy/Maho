/// @file
/// @brief The GAME-SIDE script control surface (`IScriptBindingsService`): the one place that publishes
///        `World.*` / `Character.*` / `Input.*` / `Physics.*` / `UI.*` / `Log.*` / `Time.*` into a script
///        VM.
///
/// Layering (the whole reason this lives under `Projects/DefaultGame/Plugins/`):
///   - It is a PROJECT plugin because the API it exposes IS the game's control surface: `World.CreateEntity`
///     names the project's components, `UI.BeginView` names the project's HUD views. `Plugins/` must never
///     grow an opinion about a game.
///   - It contains **zero `<lua.h>` and zero `<sol/sol.hpp>`**. Every function travels through
///     `IScriptService::RegisterNativeFunction` as an `FScriptNativeFn` over `FScriptValue`, so this DLL
///     never learns which language is on the other side and a Python / C# backend gets the same API for
///     free.
///   - Every entry point is FAIL-SOFT: a missing optional service (no `GameWorld`, no `Physics`, no `UI`,
///     no `Platform`) or a malformed argument answers `Nil` / `false` and never crashes the VM.
///
/// Lifecycle contract (load-bearing):
///   - `Startup` registers the service and calls `BindAll()`.
///   - `Shutdown` MUST call `UnbindAll()`: every published function is a closure that captures the module
///     instance, so a binding left in the service cache after this DLL unloads would be a dangling
///     `this`. `UnbindAll` also removes the `World` / `Input` / ... tables from the live VM, so a script
///     that runs after the uninstall sees a clean global namespace instead of half-dead functions.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Platform/IPlatform.h>

#include <cstddef>

namespace Maho
{

/// @brief The game-side script bindings service (implemented by the anonymous `ScriptBindings.dll`).
class IScriptBindingsService
{
public:
	virtual ~IScriptBindingsService() = default;

	/// @brief Publishes this frame's input state to the `Input.*` bindings.
	///
	/// Called once per frame by the host. It records the pointer position, the frame-accumulated raw
	/// mouse deltas, the cursor-lock flag and the key / mouse button EDGES carried by `Frame::Events`
	/// (`WasKeyPressed` is a rising edge: true on the frame a key went down, false afterwards), which is
	/// exactly the state an FPS controller reads from a script.
	virtual void UpdateInputSnapshot(const FInputFrame& Frame) = 0;

	/// @brief Forgets every recorded key / mouse button and the pointer state.
	virtual void ResetInputState() = 0;

	/// @brief Registers every `World.*` / `Character.*` / `Input.*` / `Physics.*` / `UI.*` / `Log.*` /
	///        `Time.*` function.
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