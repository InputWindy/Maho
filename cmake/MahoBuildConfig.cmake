# Two-axis build configuration matrix (single source of truth):
#   Axis 1: MAHO_TARGET_TYPE    = Runtime | Editor
#   Axis 2: Configuration       = Debug   | Release | Shipping
#
# Shipping x Editor is forbidden both here (configure-time when single-config)
# and in Engine/Core/Private/Base/Fatal.cpp (compile-time for multi-config).

set(MAHO_TARGET_TYPE "Editor" CACHE STRING "Build target type: Runtime or Editor")
set_property(CACHE MAHO_TARGET_TYPE PROPERTY STRINGS Runtime Editor)

# ── MSVC toolset pin (static `shaderc` in `ShaderProgramCompiler` needs the 14.40+ STL) ──
#
# `ShaderProgramCompiler.dll` (`TYPE Compiler`, F3-F7 / M0) statically links the Vulkan SDK's
# `shaderc_combined(d).lib` -- it moved there from `Render.dll` precisely so that a shipped Runtime build
# contains no compiler at all. Those objects are built
# against a newer MSVC STL than VS2022's oldest installed toolset: they reference the `__std_*`
# vectorized-algorithm helpers, which do not exist before MSVC 14.40. Linking with, say, 14.38 fails
# with exactly seven unresolved externals (`__std_search_1`, `__std_remove_8`,
# `__std_find_last_trivial_1`, `__std_min_4u`, `__std_max_4u`, `__std_min_4i`, `__std_mismatch_4`).
#
# Pinning MSBuild to the newest installed toolset keeps that static link valid — which matters,
# because the whole point of the static link is that no third-party DLL appears in a PE import table.
# The pin is derived from the toolset CMake already selected, so it stays correct on a machine whose
# VS ships a single (already new enough) toolset: nothing is pinned unless an older one was picked.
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
				"ShaderProgramCompiler statically links the Vulkan SDK's shaderc, which requires MSVC >= "
				"${_maho_min_msvc_toolset}; the newest installed toolset is ${_maho_best_toolset}. "
				"Install a newer MSVC toolset through the Visual Studio installer.")
		endif()

		if(NOT _maho_best_toolset STREQUAL _maho_selected_toolset)
			list(APPEND CMAKE_VS_GLOBALS "VCToolsVersion=${_maho_best_toolset}")
			message(STATUS
				"[Maho] MSVC toolset pinned to ${_maho_best_toolset} (CMake selected "
				"${_maho_selected_toolset}) so the SDK's static shaderc links")
		endif()
	endif()
endif()

if(NOT MAHO_TARGET_TYPE STREQUAL "Runtime" AND NOT MAHO_TARGET_TYPE STREQUAL "Editor")
	message(FATAL_ERROR
		"Invalid MAHO_TARGET_TYPE='${MAHO_TARGET_TYPE}'. Expected 'Runtime' or 'Editor'.")
endif()

# Register Shipping as a first-class CMake configuration alongside Debug / Release.
get_property(_maho_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_maho_is_multi_config)
	if(MAHO_TARGET_TYPE STREQUAL "Editor")
		set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "" FORCE)
	else()
		set(CMAKE_CONFIGURATION_TYPES "Debug;Release;Shipping" CACHE STRING "" FORCE)
	endif()
else()
	if(NOT CMAKE_BUILD_TYPE)
		set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build configuration: Debug, Release, Shipping" FORCE)
	endif()
	set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release Shipping)
	if(MAHO_TARGET_TYPE STREQUAL "Editor" AND CMAKE_BUILD_TYPE STREQUAL "Shipping")
		message(FATAL_ERROR
			"Shipping x Editor is forbidden. Ship an editor with Release x Editor.")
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
	MAHO_BUILD_TARGET=${MAHO_TARGET_TYPE}
	$<$<STREQUAL:${MAHO_TARGET_TYPE},Editor>:MAHO_EDITOR_BUILD=1>
	$<$<STREQUAL:${MAHO_TARGET_TYPE},Runtime>:MAHO_RUNTIME_BUILD=1>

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

	# ── M5-1 / G-C + G-R: the SPIR-V-ONLY shader shape ────────────────────────────────────────
	#
	# `Shipping` is THE shipped configuration, and a shipped Maho process must not be able to compile
	# GLSL at all: every program it draws was baked into `ShaderLibrary.bin` by `MahoShaderCook`, so the
	# Runtime half of F3-F7 (`ShaderProgram`, `Material`, `Render`) is compiled with the fallback-compiler
	# path CUT OUT rather than merely unexercised. Debug / Release keep the in-process compiler so a
	# developer edits a `.glsl` and sees it on the next frame.
	#
	# WHY A PER-CONFIG MACRO AND NOT A PRESET: `MAHO_SPIRV_ONLY` is a property of the CONFIGURATION, not
	# of a preset. Every existing preset (R7: all five must stay green) keeps working untouched; a
	# `runtime-shipping` build is SPIR-V-only because it is Shipping, and a `--config Shipping` build of
	# the same tree is too. Adding a preset would have made the same configuration mean two different
	# things depending on how it was invoked, which is exactly the drift this macro exists to prevent.
	#
	# It is also mirrored into `build/ModuleManifest.json` (`buildCompiler`) and asserted by
	# `MahoGamePlayer --version` (`shaderMode=spirv-only`), so "the ship binary has no compiler" is a
	# machine-readable build fact instead of a claim.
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
