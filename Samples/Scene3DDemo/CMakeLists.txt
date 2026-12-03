# End-to-end 3D + declarative-UI verification executable for Step 3.2 (`Render.dll` flat RDG +
# `MeshFeature.dll` + `Asset.dll` async textures / meshes + `UI.dll` + `UIFeature.dll`).
#
# It links NO plugin DLL: only the anonymous-host runtime (`MahoRuntime`) and header-only interface
# targets. `ECS` / `GameWorld` / `RHI` / `Render` / `MeshFeature` / `Asset` / `UI` / `UIFeature` reach it
# exclusively through `Maho::GetService<T>()` at runtime, so the PE import table of
# MahoScene3DDemo.exe can never contain a business plugin DLL (verified with `dumpbin /DEPENDENTS`).
add_executable(MahoScene3DDemo
	Private/Main.cpp
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process.
maho_attach_global_new(MahoScene3DDemo)
maho_group_sources(MahoScene3DDemo)

# Build-order only: guarantees every plugin DLL lands next to the executable before it is run.
# `Reflect` / `Archive` (B2) are build-order entries exactly like `VFS` (B1): this demo resolves them
# through `Maho::GetService<T>()` at runtime, never through a load-time import.
add_dependencies(MahoScene3DDemo Paths Name Config Log Platform ECS GameWorld SceneMirror RHI Render
	MeshFeature Asset UI UIFeature StandardAssets RenderKit VFS Reflect Archive NanoMesh GPUDriven)

target_link_libraries(MahoScene3DDemo PRIVATE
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
	# Pure header-only interface targets: the demo RESOLVES the services through
	# `Maho::GetGPUDriven()` / `Maho::GetNanoMesh()` at run time, so neither `GPUDriven.dll` nor
	# `NanoMesh.dll` ever reaches this executable's import table.
	GPUDriven.Interfaces
	NanoMesh.Interfaces
	UI.Interfaces
)
target_compile_features(MahoScene3DDemo PRIVATE cxx_std_20)

# Its own INI file, so running the other demos never rewrites this demo's settings
# (`Config/DefaultEngine.ini` is shared by every sample executable in the same bin directory).
add_custom_command(TARGET MahoScene3DDemo POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoScene3DDemo>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/Scene3DDemo.ini"
		"$<TARGET_FILE_DIR:MahoScene3DDemo>/Config/Scene3DDemo.ini"
	COMMENT "Copying Scene3DDemo.ini next to MahoScene3DDemo"
)