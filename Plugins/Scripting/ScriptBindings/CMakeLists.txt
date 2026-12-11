# Game-side script bindings (`ScriptBindings.dll`): the `World.*` / `Character.*` / `Input.*` /
# `Physics.*` / `UI.*` / `Log.*` / `Time.*` surface plus the W0.5 gameplay tables (`Tags` / `Table` /
# `Save` / `ActionInput` / `CameraRig` / `Gameplay` / `Ability` / `Nav` / `AI` / `Anim` / `Audio` /
# `VFX` / `Seq` / `Partition`),
# published ONLY through `IScriptService::RegisterNativeFunction`.
#
# Isolation as a build-level guarantee:
#   - no `lua` include path and no sol2 source: this target cannot see a VM type even by accident, so a
#     backend other than Lua gets the very same API for free;
#   - the Public header names `FInputFrame` (from `Platform.Interfaces`) and `IScriptService` (from
#     `Script.Interfaces`), so BOTH are interface dependencies;
#   - every other capability (`GameWorld` / `Components` / `ECS` / `UI` / `Physics` / `Log` / `Math` and the
#     fourteen gameplay interfaces) is a PRIVATE include path: no consumer of `ScriptBindings.Interfaces`
#     inherits an implementation detail.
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
		# ── W0.5: the fourteen gameplay module tables ──────────────────────────────────────────────
		# Every entry below is a HEADER-ONLY `*.Interfaces` include path. Each service is probed through
		# `Maho::GetXxxService()` at CALL time, so `ScriptBindings.dll`'s import table stays
		# `MahoCore.dll + KERNEL32.dll + MSVC CRT`: a host that installs ScriptBindings without (say)
		# `Ability.dll` gets `Nil` / `false` from `Ability.*` instead of a load failure.
		GameplayTags.Interfaces
		DataTable.Interfaces
		GameplaySave.Interfaces
		Input.Interfaces
		Camera.Interfaces
		GameplayRuntime.Interfaces
		Ability.Interfaces
		Navigation.Interfaces
		AI.Interfaces
		Animation.Interfaces
		Audio.Interfaces
		VFX.Interfaces
		Sequencer.Interfaces
		WorldPartition.Interfaces
)