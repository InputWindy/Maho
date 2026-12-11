# The AI-native agent host (`MahoAgentHost.exe`), built by the `editor` preset ONLY.
#
# M1 of the AI-Native MCP route replaced the five heavy ImGui editor panel plugins and the
# `Samples/EditorApp` shell with this: a LIGHTWEIGHT, headless-friendly host that exercises exactly the
# capabilities an agent drives -- a real 3D scene, the declarative game UI HUD, Lua scripted behaviour,
# the Assimp `.gltf` import chain, `SpawnPrefabByGuid`, `.mscene` save/load, `EnterPlayMode` /
# `ExitPlayMode`, and the AI EYE (`RenderKit::CaptureFrameToPng` -> a real PNG on disk).
#
# It is gated on the target type, so a `Runtime` configure creates NO target at all -- which is what makes
# "build/runtime/bin contains no `*AgentHost*` artefact" a build-system property instead of a checklist.
if(NOT MAHO_TARGET_TYPE STREQUAL "Editor")
	return()
endif()

add_executable(MahoAgentHost
	Private/Main.cpp
	# Wave A + Wave B (host-private, header-only): the play / HUD / benchmark module. The `.glb` reader
	# and the tiny JSON reader now belong to `ProjectImporter.dll` (`Projects/DefaultGame/Plugins/
	# ProjectImporter/Private/`), so this host no longer carries them -- it reaches the whole import
	# pipeline through `Maho::GetProjectImporter()` and links no plugin `.lib`.
	Private/WorldPlayMode.h
	# P0 route-A remediation: the FOUR skeletal / character acceptance gates (`--test-skeletal`,
	# `--test-character`, `--test-character-lua`, `--test-factory-character`) in their own host-private
	# header -- their constants, their code-built character fixture, their pixel measurements and the R16
	# blocking-upload window. `Main.cpp` keeps only the switch parsing and the glue calls.
	Private/SkeletalTestGates.h
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process. It matters most
# here: `AssimpImporter.dll` (static assimp) and `Render.dll` (static shaderc) are loaded next to it.
maho_attach_global_new(MahoAgentHost)
maho_group_sources(MahoAgentHost)

# Build-order only: guarantees every plugin DLL lands next to the executable before it is run. Every
# service -- `IRenderKitService`, `IGameWorld`, `IAssimpImporterService`, `IScriptService`, ... -- is
# resolved through `Maho::GetService<T>()` at runtime, never through a load-time import.
# `Transaction` / `FileWatch` / `MahoMCP` (M2) are here because `--test-mcp` needs the whole 5-tool-group
# surface (undo history + the asset/script/play-mode/inspect path) to be live on the first frame,
# `Material` (Stage 4) because the `material.*` group the host's own matrix calls needs it installed, and
# `StreamingCore` because the host's install batch proves it costs nothing when nothing asks for it.
add_dependencies(MahoAgentHost Paths Name Config Log Platform ECS GameWorld SceneMirror RHI Render
	SceneRenderer Asset UI UIFeature StandardAssets RenderKit AssimpImporter Script LuaScript VFS Reflect
	Archive Transaction FileWatch NanoMesh GPUDriven MahoMCP Material StreamingCore
	# F3-F7 / M0: `Config.StartupModules` names `ShaderProgram` (TYPE Runtime) and
	# `ShaderProgramCompiler` (TYPE Compiler), so both DLLs must exist before this host runs. Build-order
	# only: `Render` reaches the compiler through `IShaderProgramLibrary::CompileGlslViaFallback` and this
	# host links no plugin `.lib` at all. An `Editor` configure always builds the Compiler plugin.
	ShaderProgram ShaderProgramCompiler
	# M-F2: `--bus-port` publishes the GAME control surface (`World.*` / `Input.*` / `Time.*` / ...) by
	# installing `ScriptBindings.dll`, which is what makes `PlayInjectInputReq (0x0063)` reach a Lua
	# `Input.IsKeyDown` at all. Build-order only: the service is resolved through
	# `Maho::GetScriptBindings()`, so `ScriptBindings.lib` is never linked into this host.
	ScriptBindings
	# M7 Phase 2: `--test-agent-bus` needs the terrain the 100 agents sculpt and the scatter engine they
	# drive, so both DLLs (and the `TYPE Editor` agent bus itself) must land next to the executable
	# before it is run. Build-order only -- every one of them is resolved through `Maho::GetService<T>()`.
	Terrain PCGScatter MahoAgentBus
	# Wave A + Wave B: `--load-world` / `--play-world` drive the triangle-mesh physics and the spatial
	# partition at RUN time, and `--capture-benchmarks` reads the HDR chain the two WorldFX mechanisms
	# complete. Build-order only again: not one of these four is linked into the executable.
	Physics WorldPartition PostProcess Atmosphere
	# The world-IMPORT plugin: --load-world / --play-world resolve IProjectImporter through
	# Maho::GetProjectImporter() and link no .lib, so this stays a build-order edge only.
	ProjectImporter
	# Wave 2A / S1..S7: `--test-vsm` installs `VirtualShadowMap.dll` (which the default matrix deliberately
	# never installs) next to `GPUDriven` / `SceneRenderer`. Build-order only again: the service is resolved
	# through `Maho::GetVirtualShadowMap()`, so `VirtualShadowMap.lib` is not linked into the executable.
	# `SurfaceCache` is here for the same reason and for the DEFAULT highest-quality stack: the host loads
	# `SurfaceCache.dll` by default now, so the build must guarantee it lands next to the executable before
	# the first run -- without this dependency the default run would silently degrade to the pre-3A ambient
	# on a clean tree.
	VirtualShadowMap SurfaceCache
	# Wave B2b-2: `--test-skeletal` installs `Animation.dll` + `SkeletalRuntime.dll` from
	# `Config.StartupModules` (the default matrix deliberately never installs them), so both DLLs must land
	# next to the executable before it is run. Build-order only: not one `.lib` of either is linked.
	Animation SkeletalRuntime
	# Gap #2: the two plugins the DEFAULT highest-quality stack now installs, and the build must guarantee
	# their DLLs land next to the executable before it is run. Build-order only, exactly like the pair above:
	#   - `SpatialAccel` is the CPU BVH mechanism `GPUDriven` late-binds through `Maho::GetSpatialAccel()` to
	#     rebuild its scene TLAS every frame; without the DLL the cull silently degrades to the flat
	#     (per-instance frustum) path, which is correct but slower and blind to the hierarchy.
	#   - `VoxelSDF` owns the global distance field `SurfaceCache` traces for its shadow masks; without it the
	#     relight reports "SDF occlusion unavailable (no VoxelSDF service)" and every card is lit as if
	#     nothing occluded it.
	# Neither `.lib` is linked into this host: `Main.cpp` only names them in `Config.StartupModules`.
	SpatialAccel VoxelSDF)

# ── M3-4: the material COMPILER plugin (`TYPE Compiler`) ───────────────────────────────────────────
#
# `Config.StartupModules` now names `"MaterialCompiler"` for the whole M3..M4 transition window, so its
# DLL has to be next to the executable before the first run: `Material`'s `RegisterMaterial` forwards to
# whichever `IMaterialFallbackCompiler` that module registers at its own `Startup()`. `Material` itself
# never links it -- it stays a pure `TYPE Runtime` DLL with zero compiler content -- so this is a
# build-order edge, exactly like the `ShaderProgramCompiler` entry above.
#
# Guarded by `if(TARGET ...)` because `MAHO_BUILD_COMPILER=OFF` (the `runtime` presets, from M5 on)
# creates no Compiler target at all, and `add_dependencies` on a target that does not exist is a
# generate-time error rather than a no-op. At M5 this host also drops the entry from `StartupModules`.
if(TARGET MaterialCompiler)
	add_dependencies(MahoAgentHost MaterialCompiler)
endif()

target_link_libraries(MahoAgentHost PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	Math
	Components
	SceneMirror.Interfaces
	ECS.Interfaces
	GameWorld.Interfaces
	RHI.Interfaces
	Render.Interfaces
	Asset.Interfaces
	StandardAssets.Interfaces
	RenderKit.Interfaces
	UI.Interfaces
	# The default 3D pipeline, header-only: the host asserts that `NanoMesh` cooked the Cluster-LOD
	# assets and that `GPUDriven` really drew the scene, but it links neither `.lib` -- both services are
	# resolved through `Maho::GetNanoMesh()` / `Maho::GetGPUDriven()` at run time.
	NanoMesh.Interfaces
	GPUDriven.Interfaces
	# W0.2 / M10-G1: include path only (`ISurfaceCache.h`) for the `--test-surface-cache-gi` device gate.
	# The host resolves `Maho::GetSurfaceCache()` at run time, so it links no `SurfaceCache.dll`.
	SurfaceCache.Interfaces
	AssimpImporter.Interfaces
	# Step 4.2: include path only -- the host never links Script.dll and never sees Lua/sol2.
	Script.Interfaces
	# M-F2: include path only (`IScriptBindings.h`). The `--bus-port` mode drives `Input.*` of the Lua game
	# logic through `Maho::GetScriptBindings()` -> `UpdateInputSnapshot`, and the DLL itself is installed
	# from `Config.StartupModules`, so no plugin `.lib` becomes an import of this executable.
	ScriptBindings.Interfaces
	VFS.Interfaces
	Reflect.Interfaces
	Archive.Interfaces
	Transaction.Interfaces
	FileWatch.Interfaces
	# M2: include path only (`IMCP.h`); the MCP server itself is an anonymous DLL at runtime.
	MahoMCP.Interfaces
	# Stage 4: include path only (`IMaterial.h`). The host calls `IMaterialService::Initialize` once and
	# asserts the `material.*` MCP group works, but it links no `Material.dll`.
	Material.Interfaces
	# M7 Phase 2: include paths only (`ITerrain.h`, `IPCGScatter.h`, `IAgentBus.h`). The host drives the
	# terrain the 100 agents sculpt and the Bus itself through the service registry -- it links NO
	# plugin `.lib`, so `MahoAgentHost.exe` keeps zero cross-plugin import.
	Terrain.Interfaces
	PCGScatter.Interfaces
	MahoAgentBus.Interfaces
	# Wave A + Wave B (include path only): `Physics/IPhysics.h` (the TriangleMesh BVH + the character
	# controller), `WorldPartition/IWorldPartition.h` (cells + LWC), and the two WorldFX interface
	# targets the 3A HDR chain completes (`PostProcess` tone curves, `Atmosphere` fog / CSM). The host
	# links NO plugin `.lib` for any of them: `Physics.dll` / `WorldPartition.dll` are reached through
	# `Maho::GetPhysicsService()` / `Maho::GetWorldPartitionService()` at run time.
	Physics.Interfaces
	WorldPartition.Interfaces
	PostProcess.Interfaces
	Atmosphere.Interfaces
	# Wave 2A / S1..S7: include path only (`IVirtualShadowMap.h`) for the `--test-vsm` device gate. The host
	# resolves `Maho::GetVirtualShadowMap()` at run time, so it links no `VirtualShadowMap.dll`.
	VirtualShadowMap.Interfaces
	# Wave B2b-2: include paths only (`ISkeletalRuntime.h` / `ISkeletalWorldBridge.h` +
	# `StandardAssets/SkeletalAssets.h`). The `--test-skeletal` gate drives `SkeletalRuntime.dll` and
	# `Animation.dll` through the service registry and links NEITHER, so this executable keeps zero
	# cross-plugin import.
	SkeletalRuntime.Interfaces
	# Wave A + Wave B: INCLUDE PATH ONLY (IProjectImporter.h + ProjectImporterTypes.h). The importer
	# service itself is resolved through Maho::GetProjectImporter() at run time, exactly like every
	# other plugin this host drives, so ProjectImporter.lib is never linked into the executable.
	ProjectImporter.Interfaces
)
target_compile_features(MahoAgentHost PRIVATE cxx_std_20)

if(WIN32)
	# `--test-mcp` drives the server through a REAL loopback socket, so the host needs Winsock too.
	# Like the plugin's own link it is an OS library, never a bundled dependency.
	target_link_libraries(MahoAgentHost PRIVATE ws2_32)
endif()

# Its own INI file (`Config/AgentHost.ini`), so running the other samples never rewrites the host's
# window / ring settings (`Config/DefaultEngine.ini` is shared by every executable in the same bin dir).
add_custom_command(TARGET MahoAgentHost POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoAgentHost>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/AgentHost.ini"
		"$<TARGET_FILE_DIR:MahoAgentHost>/Config/AgentHost.ini"
	COMMENT "Copying AgentHost.ini next to MahoAgentHost"
)