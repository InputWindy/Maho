# `FantasyWorld.exe` — the shipping host of 《FantasyWorld》 (Dawn Sanctuary Valley).
#
# It is a THIN host: it owns the process, the window, the device and the frame loop, and nothing else.
# Every piece of world content — the terrain, the PCG hero assets, the baked PBR sets, the scatter, the
# camera key frames and every render pass — lives in `FantasyScene.dll`. The executable links NO plugin
# import library: only `MahoRuntime`, `MahoCore` and header-only `*.Interfaces` targets, so
# `dumpbin /DEPENDENTS FantasyWorld.exe` is exactly
# `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
#
# `maho_attach_global_new` is mandatory: every module of the process must allocate through MahoCore's
# `FMemory`, or an object created here and released inside a plugin would cross heaps.
add_executable(FantasyWorld
	Private/Main.cpp
)

maho_attach_global_new(FantasyWorld)
maho_group_sources(FantasyWorld)

# Build-order only: every plugin DLL must exist next to the executable before it runs. No target here is
# LINKED — the dependency is purely "build first".
add_dependencies(FantasyWorld
	Paths Name Config Log VFS Platform RHI Render
	PCGGeom PCGMaterial PCGScatter NanoMesh
	GPUDriven SpatialAccel SurfaceCache VirtualTexture VoxelSDF
	Atmosphere Terrain Water Foliage VolumetricCloud GPUParticles PostProcess
	FantasyScene
)

target_link_libraries(FantasyWorld PRIVATE
	MahoRuntime
	FantasyScene.Interfaces
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	VFS.Interfaces
	Platform.Interfaces
	Math
	RHI.Interfaces
	Render.Interfaces
	PCGGeom.Interfaces
	PCGMaterial.Interfaces
	PCGScatter.Interfaces
)
target_compile_features(FantasyWorld PRIVATE cxx_std_20)

# The shipping payload: the INI is copied next to the executable, and `FantasyWorld` resolves it through
# `IPaths::GetExecutableDir()`, so it runs from ANY working directory.
add_custom_command(TARGET FantasyWorld POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:FantasyWorld>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/FantasyWorld.ini"
		"$<TARGET_FILE_DIR:FantasyWorld>/Config/FantasyWorld.ini"
	COMMENT "Copying FantasyWorld.ini next to FantasyWorld"
)
