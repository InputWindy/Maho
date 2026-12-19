# Maho — Clean Runtime Engine (ME-01 Rebuild)
#
# Five physical layers, strictly one-way dependencies:
#   Engine/Core           MahoCore.dll    : pure type-agnostic infrastructure (frozen, R1)
#   Engine/Runtime        MahoRuntime.dll : thin host shell, depends only on MahoCore (frozen, R1)
#   Plugins/              pure runtime engine-mechanism plugins (zero app assumption)
#   Projects/DefaultGame/ ProjectImporter + MahoGamePlayer
#   Tests/                independent CTest contract & acceptance suite (EXCLUDE_FROM_ALL)
cmake_minimum_required(VERSION 3.25)

# C is enabled solely for vendored Lua 5.4.7 C99 sources compiled privately into LuaScript.dll.
project(Maho LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(MahoBuildConfig)
include(MahoPlugin)
include(MahoSolutionTree)
include(MahoShaderHeader)
include(MahoUboLayout)
include(MahoUboVerify)
include(MahoShaderRevision)
include(MahoLayoutInvariants)
include(CTest)

# 1. Pure frozen base (R1: zero modifications)
add_subdirectory(Engine/Core)
add_subdirectory(Engine/Runtime)

# 2. Whitelisted engine-mechanism plugins
add_subdirectory(Plugins)

# 3. DefaultGame: ProjectImporter + MahoGamePlayer
add_subdirectory(Projects/DefaultGame)

# 4. Offline precompiled ShaderLibrary.bin (built via glslangValidator, zero runtime shader compiler)
find_program(MAHO_GLSLANG_VALIDATOR
	NAMES glslangValidator
	HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin"
)
if(NOT MAHO_GLSLANG_VALIDATOR)
	message(FATAL_ERROR
		"Maho requires glslangValidator (from Vulkan SDK) at build time to pack offline ShaderLibrary.bin.")
endif()

set(_maho_shader_lib_output "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/$<CONFIG>/ShaderLibrary.bin")
file(GLOB_RECURSE _maho_offline_shader_inputs CONFIGURE_DEPENDS
	"${CMAKE_SOURCE_DIR}/Plugins/*.glsl"
	"${CMAKE_SOURCE_DIR}/Plugins/*.block"
)
add_custom_command(
	OUTPUT "${_maho_shader_lib_output}"
	COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/cmake/MahoOfflineShaderPack.py"
		--src-root "${CMAKE_SOURCE_DIR}"
		--build-root "${CMAKE_BINARY_DIR}"
		--revision-file "${CMAKE_BINARY_DIR}/Generated/MahoShaderRevision.txt"
		--glslang "${MAHO_GLSLANG_VALIDATOR}"
		--out "${_maho_shader_lib_output}"
	DEPENDS
		"${CMAKE_SOURCE_DIR}/cmake/MahoOfflineShaderPack.py"
		"${CMAKE_BINARY_DIR}/Generated/MahoShaderRevision.txt"
		${_maho_offline_shader_inputs}
		Material
		RenderKit
		GeometryGpu
		TextureGpu
		GpuScene
		SceneRenderer
		Atmosphere
		PostProcess
		VirtualTexture
	COMMENT "[Maho] Packing offline ShaderLibrary.bin (rev=${MAHO_SHADER_REVISION_HEX})"
	VERBATIM
)
add_custom_target(MahoOfflineShaderLibrary ALL DEPENDS "${_maho_shader_lib_output}")
add_dependencies(MahoGamePlayer MahoOfflineShaderLibrary)

# 5. Long-lived CTest contract & acceptance suite (EXCLUDE_FROM_ALL so Shipping ships no test binary)
if(BUILD_TESTING)
	add_subdirectory(Tests)
	if(TARGET MahoEngineContractTests)
		add_dependencies(MahoEngineContractTests MahoOfflineShaderLibrary)
	endif()
else()
	message(STATUS "[Maho] BUILD_TESTING=OFF: Tests/ not configured")
endif()

maho_finalize_module_manifest()
maho_apply_solution_tree()
