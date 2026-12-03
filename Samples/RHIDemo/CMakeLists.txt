# End-to-end verification executable for the Step 2.2 RHI plugin (plus the S1.1 / S2.2 render + GPU
# material slices it now covers).
#
# It links NO plugin DLL: only the anonymous-host runtime (`MahoRuntime`) and header-only interface
# targets. `RHI` / `Platform` / `Config` / `Log` / `Render` / `PCGMaterial` reach it exclusively through
# `Maho::GetService<T>()` at runtime, so the PE import table of MahoRHIDemo.exe can never contain
# RHI.dll, Render.dll or PCGMaterial.dll (verified with `dumpbin /DEPENDENTS`).
add_executable(MahoRHIDemo
	Private/Main.cpp
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process.
maho_attach_global_new(MahoRHIDemo)
maho_group_sources(MahoRHIDemo)

# Build-order only: guarantees the DLLs land next to the executable before it is run. `NanoMesh` is a
# START-ORDER / file-presence dependency only: the demo resolves `INanoMeshService` at run time through
# `Maho::GetNanoMesh()`, so it names the header-only `NanoMesh.Interfaces` target and never `NanoMesh.lib`.
add_dependencies(MahoRHIDemo Paths Name Config Log Platform RHI Render PCGMaterial GPUDriven NanoMesh)

target_link_libraries(MahoRHIDemo PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	RHI.Interfaces
	Render.Interfaces
	PCGMaterial.Interfaces
	GPUDriven.Interfaces
	NanoMesh.Interfaces
)
target_compile_features(MahoRHIDemo PRIVATE cxx_std_20)

add_custom_command(TARGET MahoRHIDemo POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoRHIDemo>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/DefaultEngine.ini"
		"$<TARGET_FILE_DIR:MahoRHIDemo>/Config/DefaultEngine.ini"
	COMMENT "Copying DefaultEngine.ini next to MahoRHIDemo"
)