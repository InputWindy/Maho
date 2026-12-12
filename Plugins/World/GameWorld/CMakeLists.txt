# Project-specialized world plugin (`GameWorld.dll`) of `DefaultGame`.
#
# It is a PROJECT plugin, not engine mechanism: `Plugins/ECS` is a pure multi-instance data container
# (zero world / system / phase concept) and this plugin adds the project's own semantics on top of it
# -- the managed default/active container, the two project phases, prefab instantiation, `.mscene`
# serialization (through `Archive`/`Reflect`) and the `EnterPlayMode` / `ExitPlayMode` clone.
#
# Wave A adds the `.mworld` / OFPA / LWC large-world layer to the SAME plugin:
#   - `WorldDocumentTypes.h` is the pure-value description of a loaded world package;
#   - `Private/MiniJson.h` is a zero-dependency read-only RFC 8259 parser (the loader must work in a
#     process with neither `Archive.dll` nor any third-party JSON library);
#   - `Private/WorldDocumentLoader` reads `.mworld` + `*.mentity` + `*.mcluster` + `*.mlayer` +
#     `world_scene_manifest.json` + `*.mworldfx.json` + `benchmark_cameras.json`, all sorted so two
#     loads of one directory are element-for-element identical;
#   - `Private/WorldStreamingBridge` is the ONLY implementation of `WorldPartition`'s
#     `ICellActivationSink`: it turns the decision layer's four callbacks into ECS entity churn.
#   - `Private/WorldDocumentWriter` (M-F1) is the INVERSE of the loader: it writes the ECS world back
#     out as `main.mworld` + `Regions/<rx>_<rz>/Entities/<guid32hex>.mentity` +
#     `Layers/<layer>.mlayer` with deterministic ordering, 2-space canonical JSON and a merged
#     (never overwriting) layer membership list, so N agents can save N regions of one world directory
#     without a single Git conflict. It shares `MiniJson`'s parser for the read-merge-write of
#     `*.mlayer`, and adds no dependency of any kind (standard library only).
#
# ABSOLUTE dependency red line (verified with `dumpbin /DEPENDENTS`):
#   - the ONLY import is `MahoCore.dll` + CRT + `KERNEL32`: every dependency below is a header-only
#     `*.Interfaces` target (include paths only), so `GameWorld.dll` never imports a plugin `.lib`;
#   - Wave A adds exactly ONE new interface dependency, `WorldPartition.Interfaces` (header-only --
#     there is no `WorldPartition.lib` import, and the service is resolved through
#     `Maho::GetWorldPartitionService()` at run time, so a process without that DLL still loads `.mscene`
#     scenes and prefabs exactly as before);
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
		Public/GameWorld/IGameWorld.h
		Public/GameWorld/EntityEditContract.h
		Public/GameWorld/WorldDocumentTypes.h
		Private/EntityGuidRegistry.h
		Private/MiniJson.h
		Private/WorldDocumentLoader.h
		Private/WorldDocumentWriter.h
		Private/WorldPathUtil.h
		Private/WorldStreamingBridge.h
	SOURCES
		Private/GameWorldModule.cpp
		Private/EntityGuidRegistry.cpp
		Private/WorldDocumentLoader.cpp
		Private/WorldDocumentWriter.cpp
		Private/WorldStreamingBridge.cpp
	INTERFACE_DEPS
		ECS.Interfaces
		Asset.Interfaces
		StandardAssets.Interfaces
		# `Public/GameWorld/IGameWorld.h` declares `FSceneEntityRecord` (the `.mscene` record), whose
		# payloads ARE the four standard components: the header is only compilable with their include path.
		Components
		# Wave A: `IGameWorld.h` names `FEntityGuid` / `FLoadedWorldPackage` / the streaming entry points,
		# so every consumer of `GameWorld.Interfaces` needs this header-only include path. It carries no
		# `.lib` import -- `GameWorld.dll` still resolves the service through `GetWorldPartitionService()`.
		WorldPartition.Interfaces
	PRIVATE_DEPS
		RenderKit.Interfaces
		Log.Interfaces
		# B2 / M1: include path only -- `Archive.dll` / `Reflect.dll` / `VFS.dll` are probed at run time,
		# never declared as module dependencies, so a process without them still runs the whole world.
		Reflect.Interfaces
		Archive.Interfaces
		VFS.Interfaces
)
