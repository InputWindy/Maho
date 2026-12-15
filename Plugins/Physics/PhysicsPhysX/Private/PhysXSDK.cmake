# See docs/PHYSICS_SDK_BUILD.md. No PhysX settings on Interfaces or the parent project.
set(MAHO_PHYSX_CACHE "${CMAKE_BINARY_DIR}/px" CACHE PATH "Writable local PhysX build cache")
set(MAHO_PHYSX_ARCHIVE "" CACHE FILEPATH "Offline PhysX 5.9.1 source archive")

function(maho_link_physx_sdk target)
	if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
		message(FATAL_ERROR "The PhysX CPU backend requires Windows x64 with VS 2022.")
	endif()

	# MahoBuildConfig can select a newer compiler than CMake's initial detection.
	set(toolset "${CMAKE_VS_PLATFORM_TOOLSET_VERSION}")
	foreach(setting IN LISTS CMAKE_VS_GLOBALS)
		if(setting MATCHES "^VCToolsVersion=(.+)$")
			set(toolset "${CMAKE_MATCH_1}")
		endif()
	endforeach()
	if(NOT toolset AND CMAKE_CXX_COMPILER MATCHES "/Tools/MSVC/([0-9.]+)/")
		set(toolset "${CMAKE_MATCH_1}")
	endif()
	set(platform "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
	if(NOT platform)
		string(REGEX REPLACE "[/\\\\]+$" "" platform "$ENV{WindowsSDKVersion}")
	endif()
	if(NOT toolset OR NOT platform OR NOT MAHO_PHYSX_CACHE)
		message(FATAL_ERROR "PhysX requires a resolved MSVC toolset, Windows SDK and nonempty cache directory.")
	endif()

	set(root "${MAHO_PHYSX_CACHE}/4f5f477-${toolset}-${platform}")
	set(config "$<IF:$<CONFIG:Debug>,debug,release>")
	set(libs PhysXExtensions PhysXCooking PhysX PhysXPvdSDK PhysXCommon PhysXFoundation)
	string(LENGTH "${root}" length)
	if(length GREATER 140)
		message(FATAL_ERROR "Select a shorter MAHO_PHYSX_CACHE directory for the VS 2022 SDK build.")
	endif()

	add_custom_target(${target}SDK
		COMMAND "${CMAKE_COMMAND}" "-DROOT=${root}" "-DCONFIG=${config}"
			"-DARCHIVE=${MAHO_PHYSX_ARCHIVE}" "-DTOOLSET=${toolset}" "-DPLATFORM=${platform}"
			-P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/BuildPhysX.cmake"
		VERBATIM)
	add_dependencies(${target} ${target}SDK)
	target_include_directories(${target} PRIVATE "${root}/s/include")
	target_compile_definitions(${target} PRIVATE
		PX_PHYSX_STATIC_LIB DISABLE_CUDA_PHYSX PX_PUBLIC_RELEASE=1
		"$<$<CONFIG:Debug>:PX_DEBUG=1;PX_CHECKED=1>"
		PX_SUPPORT_PVD=$<CONFIG:Debug> PX_SUPPORT_OMNI_PVD=$<CONFIG:Debug>)
	# Use the SDK's private library directory. A shared cache is external to
	# Ninja's output graph and must not be erased by its clean target.
	target_link_directories(${target} PRIVATE "${root}/bin/win.x86_64.vc143.md/${config}")
	foreach(lib IN LISTS libs)
		target_link_libraries(${target} PRIVATE "${lib}_static_64.lib")
	endforeach()
	set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
		"${CMAKE_CURRENT_FUNCTION_LIST_FILE}" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/BuildPhysX.cmake")
	add_custom_command(TARGET ${target} POST_BUILD
		COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${root}/s/LICENSE.md"
			"$<TARGET_FILE_DIR:${target}>/PhysX-LICENSE.md"
		VERBATIM)
endfunction()
