# `Jimao3A.exe` — the PC shipping host of 《几猫》 (Berth 04).
#
# It is a THIN host: it owns the process, the window, the device and the frame loop, and nothing else.
# Every piece of game content lives in `JimaoWorld.dll`; every pixel is produced by `JimaoRender.dll`.
# The executable links NO plugin import library -- only `MahoRuntime`, `MahoCore` and header-only
# `*.Interfaces` targets -- so `dumpbin /DEPENDENTS Jimao3A.exe` is exactly
# `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
#
# `maho_attach_global_new` is mandatory: every module of the process must allocate through
# MahoCore's `FMemory`, or an object created here and released inside a plugin would cross heaps.
add_executable(Jimao3A
	Private/Main.cpp
)

maho_attach_global_new(Jimao3A)
maho_group_sources(Jimao3A)

# Build-order only: every plugin DLL (and the two content files it reads) must exist next to the
# executable before it runs. No target here is LINKED -- the dependency is purely "build first".
add_dependencies(Jimao3A
	Paths Name Config Log VFS Platform RHI Render Physics Script LuaScript
	PCGGeom PCGMaterial PCGTex2D PCGAudio
	JimaoRender JimaoWorld
)

target_link_libraries(Jimao3A PRIVATE
	MahoRuntime
	JimaoWorld.Interfaces
	JimaoRender.Interfaces
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	VFS.Interfaces
	Platform.Interfaces
	Math
	RHI.Interfaces
	Render.Interfaces
	Physics.Interfaces
	Script.Interfaces
	PCGGeom.Interfaces
	PCGMaterial.Interfaces
	PCGTex2D.Interfaces
	PCGAudio.Interfaces
)
target_compile_features(Jimao3A PRIVATE cxx_std_20)

# The shipping payload: the INI and the Lua balance script are copied next to the executable, and
# `Jimao3A` resolves both through `IPaths::GetExecutableDir()`, so it runs from ANY working directory.
add_custom_command(TARGET Jimao3A POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:Jimao3A>/Config"
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:Jimao3A>/Scripts"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/Jimao3A.ini"
		"$<TARGET_FILE_DIR:Jimao3A>/Config/Jimao3A.ini"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Scripts/jimao_balance.lua"
		"$<TARGET_FILE_DIR:Jimao3A>/Scripts/jimao_balance.lua"
	COMMENT "Copying Jimao3A.ini and jimao_balance.lua next to Jimao3A"
)