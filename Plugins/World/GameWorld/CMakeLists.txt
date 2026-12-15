# Project-specialized world plugin (`GameWorld.dll`) of `DefaultGame`.
#
# It is a PROJECT plugin, not engine mechanism: `Plugins/World/ECS` is a pure multi-instance data
# container (zero world / system / phase concept) and this plugin adds the project's own semantics on
# top of it -- the managed default/active container, the two project phases, the standard component
# vocabulary, prefab instantiation, the `.mscene` save / load round trip (through `Archive`/`Reflect`)
# and the project's stable `FEntityGuid` identity table.
#
# The large-world layer lives in the SAME plugin and is strictly READ-ONLY:
#   - `WorldDocumentTypes.h` is the pure-value description of a loaded world package;
#   - `Private/MiniJson.h` is a zero-dependency read-only RFC 8259 parser (the loader must work in a
#     process with neither `Archive.dll` nor any third-party JSON library);
#   - `Private/WorldPathUtil.h` is the one place a path string becomes a `std::filesystem::path`
#     (UTF-8 first, the process's narrow encoding as the fallback), without ever throwing;
#   - `Private/WorldDocumentLoader` reads `.mworld` + `*.mentity` + `*.mcluster` + `*.mlayer` +
#     `world_scene_manifest.json` + `*.mworldfx.json` + `benchmark_cameras.json`, all sorted so two
#     loads of one directory are element-for-element identical;
#   - `Private/WorldStreamingBridge` is the ONLY implementation of `WorldPartition`'s
#     `ICellActivationSink`: it turns the decision layer's four callbacks into ECS entity churn;
#   - `Private/EntityGuidRegistry` is the bidirectional `FEntityGuid` <-> `FEntity` table that keeps a
#     streamed-out / re-loaded entity's identity stable (duplicate-GUID registration is REFUSED, never
#     silently re-bound).
#
# There is deliberately NO world-document writer (no source-scene write-back) and no edit-revision /
# OCC contract: runtime game state is saved through `SaveSceneFile` to an isolated save path, and the
# engine never writes the content it loaded. See `docs/ME01_CLEAN_REBUILD_PLAN.md` §1.3 (26).
#
# ABSOLUTE dependency red line (verified with `dumpbin /DEPENDENTS`):
#   - the ONLY import is `MahoCore.dll` + CRT + `KERNEL32`: every dependency below is a header-only
#     `*.Interfaces` target (include paths only), so `GameWorld.dll` never imports a plugin `.lib`;
#   - `WorldPartition.Interfaces` is a header-only include path (there is no `WorldPartition.lib`
#     import): the service is resolved through `Maho::GetWorldPartitionService()` at run time, so a
#     process without that DLL still loads `.mscene` scenes and prefabs exactly as before;
#   - `RenderKit` is a RUNTIME-OPTIONAL service (`GetRenderKit()` may answer `nullptr` in a CLI
#     process), so it appears only in PRIVATE_DEPS (a build-time include path) and never as a module
#     dependency of the plugin descriptor;
#   - `ECS` / `Asset` / `StandardAssets` / `Log` are the RUNTIME dependencies declared by
#     `GameWorldModule.cpp`'s `KGameWorldDependencies`, in that install order;
#   - `Archive` / `Reflect` / `VFS` are PRIVATE_DEPS include paths only: all three are probed at call
#     time (`GetArchiveService()` / `GetReflectRegistry()` / `GetVFS()`), so a process that installs no
#     reflection still runs the whole world -- it simply cannot save or load a `.mscene`.
maho_add_plugin(
	NAME GameWorld
	TYPE Runtime
	HEADERS
		Public/GameWorld/SimulationSpatialTypes.h
		Public/GameWorld/SpatialSaveFormat.h
		Public/GameWorld/SpatialSave.h
		Public/GameWorld/SpatialSaveObjects.h
		Public/GameWorld/SimulationGeometry.h
		Public/GameWorld/SimulationSpatialTree.h
		Public/GameWorld/SimulationDynamicTree.h
		Public/GameWorld/SimulationSpatial.h
		Public/GameWorld/SimulationShapeQueries.h
		Public/GameWorld/SceneProxyTypes.h
		Public/GameWorld/SceneProxy.h
		Public/GameWorld/SceneEntities3d.h
		Public/GameWorld/SceneDomains3d.h
		Public/GameWorld/IGameWorld.h
		Public/GameWorld/WorldPartDirectory.h
		Public/GameWorld/WorldObjects.h
		Public/GameWorld/RigidBodyWorld.h
		Public/GameWorld/SimulationBudget.h
		Public/GameWorld/WorldStreamTypes.h
		Public/GameWorld/WorldStreaming3d.h
		Public/GameWorld/WorldObservation.h
		Public/GameWorld/SimulationClock.h
		Public/GameWorld/ControlAuthority.h
		Public/GameWorld/ControlValues.h
		Public/GameWorld/SimulationSchedule.h
		Public/GameWorld/DoorMotion.h
		Public/GameWorld/RigidAnimation.h
		Public/GameWorld/ObjectPlayback.h
		Public/GameWorld/SimulationLOD.h
		Public/GameWorld/SceneStep3d.h
		Public/GameWorld/ControlCommands.h
		Public/GameWorld/SkillExecution.h
		Public/GameWorld/SkillGroup.h
		Public/GameWorld/TimedAttribute.h
		Public/GameWorld/EventMachine.h
		Public/GameWorld/ControlStep.h
		Public/GameWorld/ScheduledSceneStep3d.h
		Public/GameWorld/WorldDocumentTypes.h
		Public/GameWorld/SimulationCharacter.h
		Public/GameWorld/CharacterMotion.h
		Public/GameWorld/CharacterPoseMotion.h
		Public/GameWorld/MotionMix.h
		Public/GameWorld/SimulationView.h
		Public/GameWorld/WorldActivity.h
		Public/GameWorld/WorldMigration.h
		Private/EntityGuidRegistry.h
		Private/MiniJson.h
		Private/WorldDocumentLoader.h
		Private/WorldPathUtil.h
		Private/WorldStreamingBridge.h
	SOURCES
		Private/GameWorldModule.cpp
		Private/EntityGuidRegistry.cpp
		Private/WorldDocumentLoader.cpp
		Private/WorldStreamingBridge.cpp
	INTERFACE_DEPS
		ECS.Interfaces
		Physics.Interfaces
		Asset.Interfaces
		StandardAssets.Interfaces
		# `Public/GameWorld/IGameWorld.h` declares `FSceneEntityRecord` (the `.mscene` record), whose
		# payloads ARE the four standard components: the header is only compilable with their include path.
		Components
		# `IGameWorld.h` names `FEntityGuid` / `FLoadedWorldPackage` / the streaming entry points, so every
		# consumer of `GameWorld.Interfaces` needs this header-only include path. It carries no `.lib`
		# import -- `GameWorld.dll` still resolves the service through `GetWorldPartitionService()`.
		WorldPartition.Interfaces
	PRIVATE_DEPS
		RenderKit.Interfaces
		Log.Interfaces
		# Include path only -- `Archive.dll` / `Reflect.dll` / `VFS.dll` are probed at run time, never
		# declared as module dependencies, so a process without them still runs the whole world.
		Reflect.Interfaces
		Archive.Interfaces
		VFS.Interfaces
)
