# Project-specialized world plugin (`GameWorld.dll`) of `DefaultGame`.
#
# It is a PROJECT plugin, not engine mechanism: `Plugins/ECS` is a pure multi-instance data container
# (zero world / system / phase concept) and this plugin adds the project's own semantics on top of it
# -- the managed default/active container, the two project phases, prefab instantiation, `.mscene`
# serialization (through `Archive`/`Reflect`) and the `EnterPlayMode` / `ExitPlayMode` clone.
#
# ABSOLUTE dependency red line (verified with `dumpbin /DEPENDENTS`):
#   - the ONLY import is `MahoCore.dll` + CRT + `KERNEL32`: every dependency below is a header-only
#     `*.Interfaces` target (include paths only), so `GameWorld.dll` never imports a plugin `.lib`;
#   - `RenderKit` is a RUNTIME-OPTIONAL service (`GetRenderKit()` may answer `nullptr` in a CLI
#     process), so it appears only in PRIVATE_DEPS (a build-time include path) and never as a module
#     dependency of the plugin descriptor;
#   - `ECS` / `Asset` / `StandardAssets` / `Log` are the RUNTIME dependencies declared by
#     `GameWorldModule.cpp`'s `KGameWorldDependencies`, in that install order;
#   - `Archive` / `Reflect` / `VFS` are PRIVATE_DEPS include paths only: all three are probed at call
#     time (`GetArchiveService()` / `GetReflectRegistry()` / `GetVFS()`), so a process that installs no
#     reflection still runs the whole world -- it simply cannot save or load a scene.
maho_add_plugin(
	NAME GameWorld
	TYPE Runtime
	HEADERS
		Public/GameWorld/IGameWorld.h
	SOURCES
		Private/GameWorldModule.cpp
	INTERFACE_DEPS
		ECS.Interfaces
		Asset.Interfaces
		StandardAssets.Interfaces
		# `Public/GameWorld/IGameWorld.h` declares `FSceneEntityRecord` (the `.mscene` record), whose
		# payloads ARE the four standard components: the header is only compilable with their include path.
		Components
	PRIVATE_DEPS
		RenderKit.Interfaces
		Log.Interfaces
		# B2 / M1: include path only -- `Archive.dll` / `Reflect.dll` / `VFS.dll` are probed at run time,
		# never declared as module dependencies, so a process without them still runs the whole world.
		Reflect.Interfaces
		Archive.Interfaces
		VFS.Interfaces
)