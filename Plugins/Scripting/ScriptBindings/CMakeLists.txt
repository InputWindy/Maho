# Runtime script bindings (`ScriptBindings.dll`): the `World.*` / `Input.*` / `Time.*` / `Log.*` surface,
# published ONLY through `IScriptService::RegisterNativeFunction`.
#
# This is the MINIMAL runtime control surface: an entity and its transform, the frame's input edges, the
# host's frame clock and a log line. Nothing else is published -- there is no gameplay stack table at all,
# and there is no editor or source-write verb: `World.SaveState` / `World.LoadState` round-trip a game
# state STRING through `IGameWorld::SaveSceneToString` / `LoadSceneFromString`, so a script can never touch
# a project's source content.
#
# Isolation as a build-level guarantee:
#   - no `lua` include path and no sol2 source: this target cannot see a VM type even by accident, so a
#     backend other than Lua gets the very same API for free;
#   - the Public header names `FInputFrame` (from `Platform.Interfaces`) and `IScriptService` (from
#     `Script.Interfaces`), so BOTH are interface dependencies;
#   - `GameWorld` / `ECS` / `Components` / `Log` / `Math` are PRIVATE include paths: no consumer of
#     `ScriptBindings.Interfaces` inherits an implementation detail, and the import table of the DLL stays
#     `MahoCore.dll + KERNEL32.dll + MSVC CRT` because every service is probed at CALL time.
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
		Log.Interfaces
		Math
)
