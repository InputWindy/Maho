# Game-side script bindings (`ScriptBindings.dll`): the `World.*` / `Input.*` / `Physics.*` / `UI.*` /
# `Log.*` / `Time.*` surface, published ONLY through `IScriptService::RegisterNativeFunction`.
#
# Isolation as a build-level guarantee:
#   - no `lua` include path and no sol2 source: this target cannot see a VM type even by accident, so a
#     backend other than Lua gets the very same API for free;
#   - the Public header names `FInputFrame` (from `Platform.Interfaces`) and `IScriptService` (from
#     `Script.Interfaces`), so BOTH are interface dependencies;
#   - every other capability (`GameWorld` / `Components` / `ECS` / `UI` / `Physics` / `Log` / `Math`) is a
#     PRIVATE include path: no consumer of `ScriptBindings.Interfaces` inherits an implementation detail.
maho_add_plugin(
	NAME ScriptBindings
	TYPE Runtime
	HEADERS
		Public/ScriptBindings/IScriptBindings.h
	SOURCES
		Private/ScriptBindingsModule.cpp
	INTERFACE_DEPS
		Script.Interfaces
		Platform.Interfaces
	PRIVATE_DEPS
		GameWorld.Interfaces
		Components
		ECS.Interfaces
		Platform.Interfaces
		Physics.Interfaces
		UI.Interfaces
		Log.Interfaces
		Math
)