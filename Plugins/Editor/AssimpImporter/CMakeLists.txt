# Editor-only DCC importer (`AssimpImporter.dll`, `TYPE Editor`).
#
# Two properties this file has to guarantee, both of them build-system properties rather than
# checklist items:
#
#   1. **A `Runtime` configure never touches Assimp.** The early `return()` below stops this file
#      before `add_subdirectory(ThirdParty/assimp)`, so a `runtime` preset builds no `assimp` target
#      at all and `build/runtime/bin` cannot contain a single `Assimp*` file. (`maho_add_plugin`'s own
#      `TYPE Editor` skip would leave the `add_subdirectory` in place, hence the explicit guard.)
#   2. **The third-party tree is trimmed and scoped.** Only the five importers this engine consumes are
#      compiled, tests / tools / install / export are off, zlib is built from Assimp's own contrib copy
#      (so no external zlib DLL is needed), and every third-party target gets `/W0` -- this project's
#      own `/W4` is never lowered globally.
#
# `BUILD_SHARED_LIBS` is saved / restored around the subdirectory: Assimp's CMake reads that variable
# to decide whether `assimp` is static, and leaking `OFF` upward would silently turn every later
# `maho_add_plugin` DLL into a static library.
if(NOT MAHO_TARGET_TYPE STREQUAL "Editor")
	return()
endif()

set(_maho_saved_build_shared_libs "${BUILD_SHARED_LIBS}")

# Assimp's CMake writes `CMAKE_DEBUG_POSTFIX "d"` into the CACHE (option `ASSIMP_INJECT_DEBUG_POSTFIX`),
# which would rename EVERY library of this project to `Assetd.dll` / `MahoCored.dll` in a Debug
# configure -- and the anonymous module loader resolves `<ModuleName>.dll`, so every plugin install
# would fail at runtime. Both sides are neutralized: the option is off, and the cache entry is pinned
# empty before the subdirectory and removed after it.
set(ASSIMP_INJECT_DEBUG_POSTFIX OFF CACHE BOOL "" FORCE)
set(CMAKE_DEBUG_POSTFIX "" CACHE STRING "" FORCE)

# Assimp 5.4.3 writes `add_custom_command(TARGET ...)` without a stage keyword. CMake 3.31+ flags that
# as the CMP0175 *developer* warning; the pre-3.31 behavior -- assume POST_BUILD -- is exactly what
# those copy commands need. Scope the OLD behavior to this vendored subdirectory:
#   - a plain `cmake_policy(SET CMP0175 OLD)` would be reset by Assimp's own
#     `cmake_minimum_required(3.22)`, so set the policy DEFAULT instead;
#   - unset it again after `add_subdirectory()` so Maho's own CMakeLists keep the strict NEW checking.
if(POLICY CMP0175)
	set(CMAKE_POLICY_DEFAULT_CMP0175 OLD)
endif()

set(BUILD_SHARED_LIBS                OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_TESTS               OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ASSIMP_TOOLS        OFF CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL                   OFF CACHE BOOL "" FORCE)
set(ASSIMP_WARNINGS_AS_ERRORS        OFF CACHE BOOL "" FORCE)
set(ASSIMP_NO_EXPORT                 ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ZLIB                ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_OBJ_IMPORTER        ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_FBX_IMPORTER        ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_GLTF_IMPORTER       ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_STL_IMPORTER        ON  CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_PLY_IMPORTER        ON  CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_SOURCE_DIR}/ThirdParty/assimp"
	"${CMAKE_BINARY_DIR}/ThirdParty/assimp" EXCLUDE_FROM_ALL)
if(POLICY CMP0175)
	unset(CMAKE_POLICY_DEFAULT_CMP0175)
endif()

set(BUILD_SHARED_LIBS "${_maho_saved_build_shared_libs}" CACHE BOOL "" FORCE)

# The project itself has no debug postfix: drop the cache entry so a later `cmake` invocation cannot
# inherit `d` and silently break `<ModuleName>.dll` resolution in a Debug configure.
unset(CMAKE_DEBUG_POSTFIX CACHE)
unset(CMAKE_DEBUG_POSTFIX)

# Third-party warnings stay inside the third-party targets: `/W0` on the static libraries (and on the
# contrib targets when this Assimp version creates them), never on a Maho target.
foreach(_maho_assimp_target assimp zlibstatic zlib pugixml openddlparser PolyTools draco)
	if(TARGET ${_maho_assimp_target})
		if(MSVC)
			target_compile_options(${_maho_assimp_target} PRIVATE /W0)
		else()
			target_compile_options(${_maho_assimp_target} PRIVATE -w)
		endif()
	endif()
endforeach()

maho_add_plugin(
	NAME AssimpImporter
	TYPE Editor
	HEADERS
		Public/AssimpImporter/IAssimpImporter.h
	SOURCES
		Private/AssimpImporterModule.cpp
	INTERFACE_DEPS
		Asset.Interfaces
		StandardAssets.Interfaces
	PRIVATE_DEPS
		Asset.Interfaces
		Paths.Interfaces
		Log.Interfaces
		# Stage 4: the `.mmat` / `.mmatinst` bridge. `Material.Interfaces` is header-only (an include
		# path, never an import library), and the service itself is resolved at RUN time through
		# `Maho::GetMaterialService()`, so this importer still loads and imports without `Material.dll`.
		Material.Interfaces
		Math
)

# STATIC link, PRIVATE: `assimp` (and the `zlibstatic` it carries) are absorbed into
# `AssimpImporter.dll`, so the PE import table stays `MahoCore.dll + CRT + KERNEL32.dll` and no
# third-party DLL has to be shipped next to the editor.
target_link_libraries(AssimpImporter PRIVATE assimp)

# Assimp generates `include/assimp/config.h` + `revision.h` into its BUILD tree, so both the source and
# the binary include directories are needed (`assimp`'s own INTERFACE includes do not always cover the
# generated header for an out-of-tree consumer).
target_include_directories(AssimpImporter PRIVATE
	"${CMAKE_SOURCE_DIR}/ThirdParty/assimp/include"
	"${CMAKE_BINARY_DIR}/ThirdParty/assimp/include"
)

add_dependencies(AssimpImporter assimp)
