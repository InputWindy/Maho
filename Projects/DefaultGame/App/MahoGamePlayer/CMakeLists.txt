# `MahoGamePlayer` -- the ONE DefaultGame host executable (Presentation + Scripted Game).
#
# What it is:
#   * PRESENTATION mode: boots only the Runtime presentation modules (Paths ... ProjectImporter),
#     loads a native Studio scene package (or the explicit `--demo` 48-cube benchmark), renders and
#     captures honest frames. `Script.dll` / `LuaScript.dll` / `ScriptBindings.dll` may be DELETED from
#     the distribution directory: they are probed on disk, never assumed, and the exact same binary
#     then boots with a strictly smaller module batch.
#   * SCRIPTED GAME mode: the same binary, with those three DLLs present, additionally loads project
#     Lua, feeds a deterministic input schedule, advances the world at a fixed timestep and verifies a
#     save / load round trip against an isolated save path.
#
# Dependency red line (R3, verified with `dumpbin /DEPENDENTS`):
#   * `target_link_libraries` names `MahoRuntime`, header-only `*.Interfaces` targets and the header-only
#     `Math` interface plugin -- NOT ONE plugin import library, so the executable's import table is
#     `MahoRuntime.dll` + `MahoCore.dll` + CRT + `KERNEL32.dll`;
#   * every plugin the player drives at run time is reached through `Maho::GetService<T>()` on an
#     include-path-only interface, which is exactly what lets a shipped bundle omit a plugin DLL.
#
# `add_dependencies` names the Runtime plugins the player LOADS at run time. It is a build-ORDER edge
# only (it makes the DLLs land next to the executable before a capture run starts); it never becomes a
# link edge, and it is deliberately restricted to the whitelist below.
add_executable(MahoGamePlayer
	Private/Main.cpp
	Private/InspectionHost.h
	Private/ResidencyInspection.h
	Private/RenderInputInspection.h
	Private/RenderInputInspection.cpp
	Private/PageStreamingInspection.h
	Private/PageStreamingInspection.cpp
	Private/GeometryResidencyInspection.h
	Private/GeometryResidencyInspection.cpp
	Private/TextureResidencyInspection.h
	Private/TextureResidencyInspection.cpp
	Private/RenderScenePipeline.h
	Private/RenderScenePipeline.cpp
	Private/QualityPreset.h
	Private/QualityPreset.cpp
	Private/SceneInspection.h
	Private/GeometryDemandOptions.h
	Private/ViewCullingInspection.h
	Private/LightInspection.h
	Private/VertexFactoryInspection.h
	Private/VertexFactoryInspection.cpp
	Private/GpuSceneInspection.h
	Private/GpuSceneInspection.cpp
	Private/GeometryGpuInspection.h
	Private/GeometryGpuInspection.cpp
	Private/RenderSceneInspection.h
	Private/RenderSceneInspection.cpp
	Private/RenderSceneIndexInspection.h
	Private/RenderDerivationInspection.h
	Private/VirtualPageInspection.h
	Private/PlayerWorldTrace.h
	Private/GameplaySession.h
)

target_compile_features(MahoGamePlayer PRIVATE cxx_std_20)

# `Private/` keeps a host-local header possible without leaking an include path to anyone else.
target_include_directories(MahoGamePlayer PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/Private"
)

# Windows multi-DLL heap safety: the executable reroutes its own `new` / `delete` to `MahoCore.dll`'s
# `FMemory`. Every self-built module of the process carries this override, so an object allocated in the
# player and released in a plugin (or the other way round) lands on ONE heap.
maho_attach_global_new(MahoGamePlayer)

# ── The ONLY link list: MahoRuntime + header-only interfaces ────────────────────────────────────
#
# `MahoRuntime` PUBLIC-links `MahoBuildConfig` (the /W4 + /utf-8 + MAHO_* macro carrier) and `MahoCore`,
# so those arrive transitively and are not named here -- which keeps this list exactly what the contract
# allows: the frozen Runtime host plus header-only interface targets, plus `Math`.
#
# `Math` is a `maho_add_interface_plugin` INTERFACE target (include paths only; no DLL, no `.lib`).
# `<Components/StandardComponents.h>` needs no entry of its own: `GameWorld.Interfaces` INTERFACE-links
# `Components` (its public header publishes `FSceneEntityRecord`), so the include path arrives through the
# interface chain instead of a link this target would have to name.
target_link_libraries(MahoGamePlayer PRIVATE
	MahoRuntime

	# Value header the host includes directly (the `FVec3` / `FMat4` vocabulary).
	Math

	# Foundation interfaces: the player resolves each service at run time.
	Paths.Interfaces
	Config.Interfaces
	Log.Interfaces
	VFS.Interfaces
	Platform.Interfaces
	Asset.Interfaces
	VirtualResource

	# Graphics interfaces (`IRHI`, the shader library + its content hash, the renderer, the kit, the
	# material service, the two WorldFX services the kit drives).
	PageStreaming
	GeometryGpu.Interfaces
	TextureGpu.Interfaces
	GpuScene.Interfaces
	RHI.Interfaces
	ShaderProgram.Interfaces
	Render.Interfaces
	RenderKit.Interfaces
	Material.Interfaces
	Atmosphere.Interfaces
	PostProcess.Interfaces

	# World interfaces (the ECS container, the project world, the scoped ECS render read).
	ECS.Interfaces
	WorldPartition.Interfaces
	GameWorld.Interfaces
	SceneMirror.Interfaces

	# Scripting interfaces (language-agnostic service + the runtime bindings surface).
	Script.Interfaces
	ScriptBindings.Interfaces

	# The project-side importer (header-only `*.Interfaces`; `ProjectImporter.dll` is loaded by name).
	ProjectImporter.Interfaces
)

# ── Build-order edges: the Runtime plugin DLLs the player loads at run time ─────────────────────
#
# This is the ME-01 whitelist and nothing else. `MahoOfflineShaderLibrary` (which packs
# `ShaderLibrary.bin` next to the executable) is attached by the ROOT `CMakeLists.txt`, because it is a
# whole-tree artifact, not an app-level one.
add_dependencies(MahoGamePlayer
	Paths
	Name
	Config
	Log
	Platform
	VFS
	Reflect
	Archive
	Asset
	StandardAssets
	GeometryGpu
	TextureGpu
	GpuScene
	RHI
	ShaderProgram
	Render
	Material
	Atmosphere
	PostProcess
	ECS
	WorldPartition
	GameWorld
	SceneMirror
	RenderKit
	SceneRenderer
	ProjectImporter
	Script
	LuaScript
	ScriptBindings
)

# The player resolves `ShaderLibrary.bin` and the plugin DLLs relative to ITS OWN directory (never the
# process working directory), so a debugger / IDE launch from anywhere behaves exactly like a shipped
# bundle launch.
set_target_properties(MahoGamePlayer PROPERTIES
	VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:MahoGamePlayer>"
)
