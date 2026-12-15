# Independent CMake process. The upstream project changes configuration names
# and generates a header under its source root, so never add it to the host.
cmake_minimum_required(VERSION 3.25)
if(NOT ROOT OR NOT TOOLSET OR NOT PLATFORM OR NOT CONFIG MATCHES "^(debug|release)$")
	message(FATAL_ERROR "Missing PhysX cache, toolchain or configuration.")
endif()
file(MAKE_DIRECTORY "${ROOT}")
file(LOCK "${ROOT}/build.lock" TIMEOUT 1800)

# SHA-256 over the sorted list of (file SHA-256, relative path) for every
# consumed input from 4f5f47733d72bc0966af6b1e469eb76acbae7d69. Independent
# of compression, tar timestamps and files outside the SDK.
set(pin 943735e043487614f2f0c812c618fbe782e06400340735ce7d4aee2d45ac62b6)
set(archive_hash 7e58606bf7caeca900a43e2dd4b90337d258b0bddfd9af0a7365f79967905837)
set(tag 110.3-omni-and-physx-5.9.1)
set(src "${ROOT}/s")
set(bin "${ROOT}/b")

function(verify_sources dir)
	file(GLOB_RECURSE files LIST_DIRECTORIES false RELATIVE "${dir}"
		"${dir}/buildtools/*" "${dir}/include/*" "${dir}/source/*" "${dir}/pvdruntime/*" "${dir}/pvddom/*")
	list(APPEND files CMakeLists.txt LICENSE.md README.md)
	list(REMOVE_ITEM files include/PxConfig.h)
	list(SORT files)
	set(manifest "")
	foreach(path IN LISTS files)
		file(SHA256 "${dir}/${path}" hash)
		string(APPEND manifest "${hash}  ${path}\n")
	endforeach()
	string(SHA256 actual "${manifest}")
	if(NOT actual STREQUAL pin)
		message(FATAL_ERROR "PhysX 5.9.1 source identity mismatch (${actual}). Check the archive or select a clean cache.")
	endif()
endfunction()

if(NOT ARCHIVE)
	set(ARCHIVE "${ROOT}/source.tar.gz")
	if(NOT EXISTS "${ARCHIVE}")
		message(STATUS "Downloading NVIDIA PhysX 5.9.1")
		file(DOWNLOAD "https://codeload.github.com/NVIDIA-Omniverse/PhysX/tar.gz/refs/tags/${tag}"
			"${ARCHIVE}.part" STATUS status TLS_VERIFY ON INACTIVITY_TIMEOUT 120 TIMEOUT 1500
			EXPECTED_HASH "SHA256=${archive_hash}" SHOW_PROGRESS)
		list(GET status 0 code)
		if(NOT code EQUAL 0)
			message(FATAL_ERROR "PhysX download failed (${status}). Set MAHO_PHYSX_ARCHIVE to an offline archive.")
		endif()
		file(RENAME "${ARCHIVE}.part" "${ARCHIVE}")
	endif()
endif()

file(SHA256 "${ARCHIVE}" actual)
if(NOT actual STREQUAL archive_hash)
	message(FATAL_ERROR "PhysX archive SHA-256 mismatch. Supply the original 5.9.1 tar.gz via MAHO_PHYSX_ARCHIVE.")
endif()
if(NOT EXISTS "${src}")
	string(RANDOM LENGTH 8 nonce)
	set(stage "${ROOT}/unpack-${nonce}")
	set(base "PhysX-${tag}/physx")
	file(ARCHIVE_EXTRACT INPUT "${ARCHIVE}" DESTINATION "${stage}" PATTERNS
		"${base}/CMakeLists.txt" "${base}/README.md" "${base}/LICENSE.md" "${base}/buildtools/*"
		"${base}/source/*" "${base}/include/*" "${base}/pvdruntime/*" "${base}/pvddom/*")
	verify_sources("${stage}/${base}")
	file(RENAME "${stage}/${base}" "${src}")
	file(REMOVE_RECURSE "${stage}")
else()
	verify_sources("${src}")
endif()

file(SHA256 "${CMAKE_CURRENT_LIST_FILE}" driver)
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/PhysXSDK.cmake" consumer)
string(SHA256 recipe "${driver}:${consumer}:${CMAKE_VERSION}")
set(stamp "${ROOT}/${CONFIG}.stamp")
if(EXISTS "${stamp}")
	file(READ "${stamp}" previous)
endif()
set(ready TRUE)
foreach(lib PhysXExtensions PhysXCooking PhysX PhysXPvdSDK PhysXCommon PhysXFoundation)
	if(NOT EXISTS "${ROOT}/bin/win.x86_64.vc143.md/${CONFIG}/${lib}_static_64.lib")
		set(ready FALSE)
	endif()
endforeach()
if(ready AND previous STREQUAL recipe AND EXISTS "${src}/include/PxConfig.h")
	return()
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${src}" -B "${bin}"
	-G "Visual Studio 17 2022" -A x64 "-DCMAKE_VS_GLOBALS=VCToolsVersion=${TOOLSET}"
	"-DCMAKE_SYSTEM_VERSION=${PLATFORM}" -DPX_GENERATE_GPU_PROJECTS=OFF
	-DPX_GENERATE_STATIC_LIBRARIES=ON -DNV_USE_STATIC_WINCRT=OFF -DNV_USE_DEBUG_WINCRT=ON
	-DPX_FLOAT_POINT_PRECISE_MATH=ON "-DPX_OUTPUT_LIB_DIR=${ROOT}"
	"-DPX_OUTPUT_BIN_DIR=${ROOT}" "-DPX_OUTPUT_DLL_DIR=${ROOT}"
	COMMAND_ERROR_IS_FATAL ANY)
# Upstream enables /MP per project. Keep independent projects serialized.
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${bin}" --config "${CONFIG}"
	--target PhysXExtensions PhysXCooking --parallel 1 COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${stamp}" "${recipe}")
