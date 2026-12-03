# `JimaoRenderTest.exe` — the end-to-end verification of the S3.1 `JimaoRender` pipeline.
#
# It links NO plugin DLL: only the anonymous-host runtime (`MahoRuntime`) plus header-only interface
# targets. `Log` / `Config` / `Paths` / `Platform` / `RHI` / `Render` / `PCGGeom` / `PCGMaterial` /
# `PCGTex2D` / `JimaoRender` all reach it through `Maho::GetService<T>()` at runtime, so the EXE's PE
# import table can never contain a business plugin DLL (audited with `dumpbin /DEPENDENTS`).
add_executable(JimaoRenderTest
	Private/Main.cpp
)

# Every module of this process allocates through MahoCore's `FMemory` (Windows multi-DLL heap safety).
maho_attach_global_new(JimaoRenderTest)
maho_group_sources(JimaoRenderTest)

# Build-order only: every plugin DLL must exist next to the executable before it runs.
add_dependencies(JimaoRenderTest Paths Name Config Log Platform RHI Render
	PCGGeom PCGMaterial PCGTex2D JimaoRender)

target_link_libraries(JimaoRenderTest PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	Math
	RHI.Interfaces
	Render.Interfaces
	PCGGeom.Interfaces
	PCGMaterial.Interfaces
	PCGTex2D.Interfaces
	JimaoRender.Interfaces
)
target_compile_features(JimaoRenderTest PRIVATE cxx_std_20)

# Its own INI so running the other samples can never rewrite this test's settings.
add_custom_command(TARGET JimaoRenderTest POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:JimaoRenderTest>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/JimaoRenderTest.ini"
		"$<TARGET_FILE_DIR:JimaoRenderTest>/Config/JimaoRenderTest.ini"
	COMMENT "Copying JimaoRenderTest.ini next to JimaoRenderTest"
)