# The PURE Runtime shipping game host (`MahoGamePlayer.exe`) -- M-F4-A.
#
# What it is: the executable a SHIPPED Maho game boots from. It contains no editor, no MCP server, no
# agent bus and no DCC importer, and it reaches every engine mechanism through the anonymous service
# registry (`Maho::GetService<T>()`), never through a plugin import library. It mounts the game's
# `Content.mpak` (or a loose content directory) on the VFS at `/Game`, restores the OFPA world from
# `/Game/World/`, loads the game's Lua systems from `/Game/Scripts/`, and runs a real frame loop --
# interactive on a window, `--headless --frames=N --capture=<png>` for automated acceptance.
#
# WHY EVERY DEPENDENCY BELOW IS `add_dependencies` AND NOT `target_link_libraries`:
#   `add_dependencies` fixes the BUILD ORDER only. It guarantees every plugin DLL lands next to
#   `MahoGamePlayer.exe` before the first run, while the executable itself keeps a PE import table of
#   `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll` -- no `MahoMCP.dll`, no `MahoAgentBus.dll`,
#   no `AssimpImporter.dll`, no `*Editor*`. That is the whole point of this target: a shipping host
#   must not be able to load an editor plugin even by accident.
#
# The list is EXACTLY the pure-`TYPE Runtime` plugin set this host names in `Config.StartupModules`
# (verified with `maho_add_plugin`: every one of them is Runtime, so a `runtime` configure builds all
# of them and an `editor` configure builds the very same DLLs). There is deliberately NO
# `MahoMCP` / `MahoAgentBus` / `AssimpImporter` / `MahoAgentHost` anywhere in this file.
#
# `ProjectImporter` (M-F5-A) belongs to that same pure-Runtime set: it is the general "converted project
# bundle -> a loaded, lit, collidable, streamed Maho world" plugin, it imports only `MahoCore.dll` + the
# CRT + `KERNEL32.dll`, and this host reaches it through `Maho::GetProjectImporter()` -- so it can load a
# real 3D PBR asset package out of `Content.mpak` without ever importing a plugin `.lib`.
#
# `Projects/DefaultGame/CMakeLists.txt` adds this directory unconditionally, so `runtime-shipping`,
# `runtime-release` AND `editor-release` all produce the executable -- a shipped game and the editor
# that authors it are built from one tree, and the shipping host never drifts from the editor's
# content format.
add_executable(MahoGamePlayer
	Private/Main.cpp
)

# Every self-built EXE allocates through MahoCore's `FMemory` like every DLL in the process: one module
# left out of the global `operator new` takeover is one module whose objects live on the CRT heap while
# its neighbours release them on `FMemory`'s (a silent 0xC0000005 rather than a build error).
maho_attach_global_new(MahoGamePlayer)
maho_group_sources(MahoGamePlayer)

# Build-order only (see the header comment): the whole pure-Runtime plugin set, so a clean tree can run
# the executable straight from the build directory with zero PATH tricks.
add_dependencies(MahoGamePlayer
	# Foundation
	Paths Name Config Log Platform
	# F3-F7 / M0: the shader IDENTITY layer (`ShaderProgram`, TYPE Runtime). The glue that reaches the
	# COMPILER (`ShaderProgramCompiler`, TYPE Compiler) is a separate, TARGET-guarded edge below: since
	# M5 a Shipping build installs no compiler at all, and under `-DMAHO_BUILD_COMPILER=OFF` the target
	# does not exist -- `add_dependencies` on a non-existent target is a generate-time ERROR, not a no-op.
	ShaderProgram
	# The project chain: world data, the Game -> Render snapshot bridge, the 3D pipeline
	ECS GameWorld SceneMirror RHI Render SceneRenderer
	# Assets + the project's render kit / game UI
	Asset UI UIFeature StandardAssets RenderKit
	# Scripting (the language backend is a separate DLL resolved anonymously)
	Script LuaScript ScriptBindings
	# Serialization + the virtual file system the `.mpak` is mounted on
	VFS Reflect Archive
	# The gameplay / big-world mechanisms the content may reference
	Physics WorldPartition Material NanoMesh GPUDriven
	# The default highest-quality render stack (all optional providers, resolved anonymously)
	SurfaceCache SpatialAccel VoxelSDF PostProcess Atmosphere
	# M-F5-A: the world-IMPORT plugin. `Maho::GetProjectImporter()` is resolved anonymously at run time
	# (see `Private/Main.cpp`), so this is a BUILD-ORDER edge only -- the executable links no
	# `ProjectImporter.lib` and `dumpbin /DEPENDENTS` keeps its two Maho DLLs. It is what lets a
	# `Content.mpak` that carries `world_scene_manifest.json` load real 3D PBR `.glb` art, its textures,
	# the 3A HDR environment and triangle-mesh collision in one call.
	ProjectImporter
)

# ── The compiler edges (`TYPE Compiler`), M0..M4 transition entries -- now fully optional ──────────
#
# `Config.StartupModules` names these two ONLY in a `!MAHO_SPIRV_ONLY` build (`Private/Main.cpp`):
# a Debug / Release developer run still compiles GLSL and `.mmat` source in process, through each
# Runtime module's reverse-registered fallback. A Shipping build names neither, because
# `MAHO_SPIRV_ONLY=1` makes the whole fallback path absent from `ShaderProgram.dll` / `Material.dll`.
#
# BUILD ORDER only, zero `.lib`, and -- the part that matters for `-DMAHO_BUILD_COMPILER=OFF` -- guarded
# by `if(TARGET ...)`: with the compiler switch off no Compiler target exists, so an unguarded
# `add_dependencies` would fail at GENERATE time and make "a Runtime tree with no compiler" impossible to
# even configure. A missing target here is the intended ship shape, not an error.
if(TARGET ShaderProgramCompiler)
	add_dependencies(MahoGamePlayer ShaderProgramCompiler)
endif()
if(TARGET MaterialCompiler)
	add_dependencies(MahoGamePlayer MaterialCompiler)
endif()

# Header-only interface targets only: include paths, zero plugin `.lib` imports. `MahoRuntime` is the
# ONLY import library this executable links, which is exactly what `dumpbin /DEPENDENTS` proves.
target_link_libraries(MahoGamePlayer PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	Math
	Components
	ECS.Interfaces
	GameWorld.Interfaces
	SceneMirror.Interfaces
	RHI.Interfaces
	Render.Interfaces
	# Include path only: `Shader/IShaderProgramLibrary.h` (the `LoadLibraryFromFile` /
	# `GetShaderProgramLibrary()` service surface) plus `ShaderRevision.generated.h`, which
	# `ShaderProgram.Interfaces` carries as an INTERFACE include directory. Header-only, so
	# `ShaderProgram.dll` is installed from `Config.StartupModules` and `dumpbin /DEPENDENTS` gains nothing.
	# This is the edge that makes the M5-2 ship self-proof (`--version` -> `shaderRevision=<16-hex>`) a
	# property of the binary HEADER rather than of a hard-coded literal.
	ShaderProgram.Interfaces
	Asset.Interfaces
	StandardAssets.Interfaces
	RenderKit.Interfaces
	# Include path only (`IMaterial.h`): the typed material system is installed from `Config.StartupModules`
	# and reached through `Maho::GetMaterialService()`, so `Material.lib` is never linked here. The host
	# brings its GPU half up once the device and the renderer exist, and releases it in the teardown.
	Material.Interfaces
	UI.Interfaces
	# Include path only (`IScript.h`): the Lua VM lives in `LuaScript.dll`, which the loader installs
	# anonymously, so no script backend `.lib` is ever linked here.
	Script.Interfaces
	# Include path only (`IScriptBindings.h`): the `World.*` / `Input.*` / `Time.*` control surface the
	# game's Lua reads is published by `ScriptBindings.dll` at run time.
	ScriptBindings.Interfaces
	VFS.Interfaces
	Reflect.Interfaces
	Archive.Interfaces
	# M-F5-A: INCLUDE PATH ONLY (`IProjectImporter.h` + `ProjectImporterTypes.h`). The importer service
	# itself is resolved through `Maho::GetProjectImporter()` at run time -- exactly like every other
	# plugin this host drives -- so `ProjectImporter.lib` is NEVER linked into the executable and the PE
	# import table stays `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
	ProjectImporter.Interfaces
)
target_compile_features(MahoGamePlayer PRIVATE cxx_std_20)