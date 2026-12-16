# Consume the retired cache entry on existing Runtime builds. Reject any
# other value so an old build directory cannot silently change its product.
if(DEFINED MAHO_TARGET_TYPE)
	if(NOT MAHO_TARGET_TYPE STREQUAL "Runtime")
		message(FATAL_ERROR
			"MAHO_TARGET_TYPE is obsolete. Use cmake --preset runtime in a Runtime build tree.")
	endif()
	unset(MAHO_TARGET_TYPE CACHE)
endif()

# Keep the MSVC 14.40+ toolset baseline. Resolve the newest installed
# compatible toolset when Visual Studio selects an older one.
if(MSVC AND CMAKE_GENERATOR MATCHES "^Visual Studio")
	set(_maho_min_msvc_toolset "14.40")

	if(CMAKE_CXX_COMPILER MATCHES "/Tools/MSVC/([0-9]+\\.[0-9]+\\.[0-9]+)/")
		set(_maho_selected_toolset "${CMAKE_MATCH_1}")

		# .../VC/Tools/MSVC/<version>/bin/Hostx64/x64/cl.exe -> .../VC/Tools/MSVC
		get_filename_component(_maho_msvc_version_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
		get_filename_component(_maho_msvc_version_dir "${_maho_msvc_version_dir}" DIRECTORY)
		get_filename_component(_maho_msvc_version_dir "${_maho_msvc_version_dir}" DIRECTORY)
		get_filename_component(_maho_msvc_version_dir "${_maho_msvc_version_dir}" DIRECTORY)
		get_filename_component(_maho_msvc_tools_dir "${_maho_msvc_version_dir}" DIRECTORY)

		set(_maho_best_toolset "${_maho_selected_toolset}")
		if(EXISTS "${_maho_msvc_tools_dir}")
			file(GLOB _maho_toolset_dirs LIST_DIRECTORIES true "${_maho_msvc_tools_dir}/*")
			foreach(_maho_candidate IN LISTS _maho_toolset_dirs)
				get_filename_component(_maho_candidate_name "${_maho_candidate}" NAME)
				if(_maho_candidate_name MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$"
						AND EXISTS "${_maho_candidate}/bin/Hostx64/x64/cl.exe"
						AND _maho_candidate_name VERSION_GREATER _maho_best_toolset)
					set(_maho_best_toolset "${_maho_candidate_name}")
				endif()
			endforeach()
		endif()

		if(_maho_best_toolset VERSION_LESS _maho_min_msvc_toolset)
			message(FATAL_ERROR
				"Maho requires MSVC >= "
				"${_maho_min_msvc_toolset}; the newest installed toolset is ${_maho_best_toolset}. "
				"Install a newer MSVC toolset through the Visual Studio installer.")
		endif()

		if(NOT _maho_best_toolset STREQUAL _maho_selected_toolset)
			list(APPEND CMAKE_VS_GLOBALS "VCToolsVersion=${_maho_best_toolset}")
			message(STATUS
				"[Maho] MSVC toolset pinned to ${_maho_best_toolset} (CMake selected "
				"${_maho_selected_toolset})")
		endif()
	endif()
endif()

# All Runtime configurations share the same target graph.
set(_maho_configurations Debug Release Shipping)
get_property(_maho_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_maho_is_multi_config)
	set(CMAKE_CONFIGURATION_TYPES "${_maho_configurations}" CACHE STRING "" FORCE)
else()
	if("${CMAKE_BUILD_TYPE}" STREQUAL "")
		set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build configuration" FORCE)
	endif()
	set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS ${_maho_configurations})
	if(NOT CMAKE_BUILD_TYPE IN_LIST _maho_configurations)
		message(FATAL_ERROR
			"Invalid CMAKE_BUILD_TYPE='${CMAKE_BUILD_TYPE}'. Expected Debug, Release or Shipping.")
	endif()
endif()

# Compiler / linker flags for the custom Shipping configuration mirror Release
# with full optimization and stripped debug diagnostics.
if(MSVC)
	set(CMAKE_CXX_FLAGS_SHIPPING "/O2 /Ob2 /DNDEBUG /MD" CACHE STRING "" FORCE)
	# `Shipping` is a CUSTOM configuration, so CMake has no built-in flag set for either language: the
	# C side needs its own copy or the vendored C99 sources (Lua) would silently build unoptimised and
	# without the dynamic CRT in the one configuration that must not link two runtimes.
	set(CMAKE_C_FLAGS_SHIPPING "/O2 /Ob2 /DNDEBUG /MD" CACHE STRING "" FORCE)
	set(CMAKE_EXE_LINKER_FLAGS_SHIPPING "/INCREMENTAL:NO /OPT:REF /OPT:ICF" CACHE STRING "" FORCE)
	set(CMAKE_SHARED_LINKER_FLAGS_SHIPPING "/INCREMENTAL:NO /OPT:REF /OPT:ICF" CACHE STRING "" FORCE)
else()
	set(CMAKE_CXX_FLAGS_SHIPPING "-O3 -DNDEBUG" CACHE STRING "" FORCE)
	set(CMAKE_C_FLAGS_SHIPPING "-O3 -DNDEBUG" CACHE STRING "" FORCE)
	set(CMAKE_EXE_LINKER_FLAGS_SHIPPING "" CACHE STRING "" FORCE)
	set(CMAKE_SHARED_LINKER_FLAGS_SHIPPING "" CACHE STRING "" FORCE)
endif()

# Interface target carrying the derived build-shape macros for every Maho target.
add_library(MahoBuildConfig INTERFACE)

target_compile_definitions(MahoBuildConfig INTERFACE
	MAHO_BUILD_TARGET=Runtime
	MAHO_RUNTIME_BUILD=1

	$<$<CONFIG:Debug>:MAHO_BUILD_TYPE=Debug>
	$<$<CONFIG:Release>:MAHO_BUILD_TYPE=Release>
	$<$<CONFIG:Shipping>:MAHO_BUILD_TYPE=Shipping>

	$<$<CONFIG:Debug>:MAHO_BUILD_DEBUG=1>
	$<$<CONFIG:Release>:MAHO_BUILD_RELEASE=1>
	$<$<CONFIG:Shipping>:MAHO_BUILD_SHIPPING=1>

	# Behavior macros: Debug & Release keep diagnostics; Shipping strips them.
	$<$<NOT:$<CONFIG:Shipping>>:MAHO_DO_CHECK=1>
	$<$<CONFIG:Shipping>:MAHO_DO_CHECK=0>
	$<$<NOT:$<CONFIG:Shipping>>:MAHO_DO_ENSURE=1>
	$<$<CONFIG:Shipping>:MAHO_DO_ENSURE=0>
	$<$<NOT:$<CONFIG:Shipping>>:MAHO_WITH_TRACE=1>
	$<$<CONFIG:Shipping>:MAHO_WITH_TRACE=0>
	$<$<NOT:$<CONFIG:Shipping>>:MAHO_WITH_STATS=1>
	$<$<CONFIG:Shipping>:MAHO_WITH_STATS=0>
	$<$<NOT:$<CONFIG:Shipping>>:MAHO_WITH_LOGGING=1>
	$<$<CONFIG:Shipping>:MAHO_WITH_LOGGING=0>

	# All builds use precompiled SPIR-V from offline-packed ShaderLibrary.bin (no runtime compiler).
	MAHO_SPIRV_ONLY=1
)

if(MSVC)
	target_compile_options(MahoBuildConfig INTERFACE
		/W4
		/wd4324
		/utf-8
		/Zc:__cplusplus
		/Zc:preprocessor
		/permissive-
	)
else()
	target_compile_options(MahoBuildConfig INTERFACE
		-Wall
		-Wextra
		-Wpedantic
	)
endif()
