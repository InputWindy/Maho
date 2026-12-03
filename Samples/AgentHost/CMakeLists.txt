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
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process. It matters most
# here: `AssimpImporter.dll` (static assimp) and `Render.dll` (static shaderc) are loaded next to it.
maho_attach_global_new(MahoAgentHost)
maho_group_sources(MahoAgentHost)

# Build-order only: guarantees every plugin DLL lands next to the executable before it is run. Every
# service -- `IRenderKitService`, `IGameWorld`, `IAssimpImporterService`, `IScriptService`, ... -- is
# resolved through `Maho::GetService<T>()` at runtime, never through a load-time import.
# `Transaction` / `FileWatch` / `MahoMCP` (M2) are here because `--test-mcp` needs the whole 5-tool-group
# surface (undo history + the asset/script/play-mode/inspect path) to be live on the first frame.
add_dependencies(MahoAgentHost Paths Name Config Log Platform ECS GameWorld SceneMirror RHI Render
	MeshFeature Asset UI UIFeature StandardAssets RenderKit AssimpImporter Script LuaScript VFS Reflect
	Archive Transaction FileWatch NanoMesh GPUDriven MahoMCP)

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
	AssimpImporter.Interfaces
	# Step 4.2: include path only -- the host never links Script.dll and never sees Lua/sol2.
	Script.Interfaces
	VFS.Interfaces
	Reflect.Interfaces
	Archive.Interfaces
	Transaction.Interfaces
	FileWatch.Interfaces
	# M2: include path only (`IMCP.h`); the MCP server itself is an anonymous DLL at runtime.
	MahoMCP.Interfaces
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