add_executable(MahoWindowDemo
	Private/Main.cpp
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process.
maho_attach_global_new(MahoWindowDemo)
maho_group_sources(MahoWindowDemo)

# Build-order only: MahoWindowDemo NEVER links plugin DLLs; they are installed anonymously at runtime.
add_dependencies(MahoWindowDemo Paths Name Config Log Platform)

# Header-only interface targets ONLY: include paths, zero plugin .lib imports.
target_link_libraries(MahoWindowDemo PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
)
target_compile_features(MahoWindowDemo PRIVATE cxx_std_20)

add_custom_command(TARGET MahoWindowDemo POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoWindowDemo>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/DefaultEngine.ini"
		"$<TARGET_FILE_DIR:MahoWindowDemo>/Config/DefaultEngine.ini"
	COMMENT "Copying DefaultEngine.ini next to MahoWindowDemo"
)