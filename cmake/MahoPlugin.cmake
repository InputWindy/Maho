# Declarative plugin & module helper replacing the legacy Python project generator.
#
# Every plugin owns its pure interface headers under its own `Public/<PluginName>/` directory and
# exposes them through a header-only INTERFACE target. Consumers link ONLY that INTERFACE target,
# which carries include directories (plus the transitive interface dependencies) and NEVER a DLL
# import library -- that is what keeps cross-plugin linking truly anonymous.
#
# Usage (dynamic plugin):
#   maho_add_plugin(
#       NAME    MyPlugin
#       TYPE    Runtime|Editor       # optional, default Runtime
#       SOURCES Private/Foo.cpp ...
#       HEADERS Public/MyPlugin/IMyPlugin.h ...   # optional, for IDE organization
#       DEPS    <targets>            # optional legacy PUBLIC links (MahoCore is automatic unless NO_CORE)
#       INTERFACE_DEPS <iface ...>   # optional: interface targets the plugin's OWN Public/ headers need
#       PRIVATE_DEPS   <iface ...>   # optional: interface targets used only by Private/ sources
#       NO_CORE                      # optional, used only by MahoCore itself
#       NO_INTERFACE_TARGET          # optional, suppress the automatic <Name>.Interfaces target
#       STATIC                       # optional, build a static library instead of a DLL
#       NO_GLOBAL_NEW                # optional, do NOT compile GlobalNewOverride.cpp into this target
#   )
#
# Usage (pure header plugin / frozen interface target):
#   maho_add_interface_plugin(
#       NAME    Math                 # target name, e.g. Math / SceneMirror / RHI.Interfaces
#       HEADERS Public/Math/IMath.h  # optional
#       DEPS    <iface ...>          # optional transitive INTERFACE targets (never a .lib)
#       NO_CORE                      # optional: do not transitively link MahoCore
#   )
#
# Automatically, for maho_add_plugin:
#   - skips Editor-only plugins when MAHO_TARGET_TYPE == Runtime
#   - creates a SHARED library target
#   - generates <GeneratedDir>/<Name>Api.h with MAHO_<UPPER>_API
#   - exposes Public/ + <GeneratedDir> as PUBLIC include dirs and Private/ as PRIVATE
#   - applies MahoBuildConfig macros and C++20 settings
#   - creates the header-only <Name>.Interfaces target when Public/ exists (unless NO_CORE /
#     NO_INTERFACE_TARGET). <Name>.Interfaces NEVER links <Name> -- zero cross-plugin .lib imports.
#   - compiles Engine/Core/Private/Memory/GlobalNewOverride.cpp into every non-STATIC target (unless
#     NO_GLOBAL_NEW), so the whole process shares MahoCore's FMemory heap.
#
# Usage (sample executable -- executables are not plugins, so attach the override explicitly):
#   maho_attach_global_new(MahoSomeDemo)

# ── Global `operator new` takeover (Windows multi-DLL heap safety) ──────────────────────────────
#
# `Engine/Core/Private/Memory/GlobalNewOverride.cpp` reroutes every C++ `new` / `delete` of the module
# it is compiled into to `MahoCore.dll`'s `FMemory`. It must therefore be compiled into EVERY self-built
# DLL and EXE of the process: one module left out is one module whose objects live on the CRT heap while
# its neighbours release them on `FMemory`'s, which is a silent `0xC0000005` / heap-corruption crash
# rather than a build error.
#
# STATIC libraries must be skipped -- they are absorbed into a DLL that already carries the override, so
# a second definition would be `LNK2005: operator new already defined`.
function(maho_attach_global_new target)
	if(NOT TARGET ${target})
		message(FATAL_ERROR "maho_attach_global_new: unknown target '${target}'.")
	endif()

	get_target_property(_maho_global_new_type ${target} TYPE)
	if(_maho_global_new_type STREQUAL "STATIC_LIBRARY" OR _maho_global_new_type STREQUAL "INTERFACE_LIBRARY")
		message(STATUS "[Maho] Global new override skipped for ${_maho_global_new_type} target: ${target}")
		return()
	endif()

	# Idempotent: a target that already carries the override must not compile it twice.
	get_target_property(_maho_global_new_attached ${target} MAHO_GLOBAL_NEW_ATTACHED)
	if(_maho_global_new_attached)
		return()
	endif()
	get_target_property(_maho_global_new_sources ${target} SOURCES)
	if(_maho_global_new_sources)
		foreach(_maho_source IN LISTS _maho_global_new_sources)
			if(_maho_source MATCHES "GlobalNewOverride\\.cpp$")
				set_target_properties(${target} PROPERTIES MAHO_GLOBAL_NEW_ATTACHED TRUE)
				return()
			endif()
		endforeach()
	endif()

	set(_maho_global_new_source "${CMAKE_SOURCE_DIR}/Engine/Core/Private/Memory/GlobalNewOverride.cpp")
	if(NOT EXISTS "${_maho_global_new_source}")
		message(FATAL_ERROR
			"maho_attach_global_new: '${_maho_global_new_source}' is missing. Every Maho module must "
			"compile it, or its C++ heap would diverge from MahoCore's FMemory.")
	endif()

	target_sources(${target} PRIVATE "${_maho_global_new_source}")
	set_target_properties(${target} PROPERTIES MAHO_GLOBAL_NEW_ATTACHED TRUE)
endfunction()

function(maho_add_interface_plugin)
	set(options NO_CORE)
	set(oneValueArgs NAME)
	set(multiValueArgs HEADERS DEPS)
	cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

	if(NOT ARG_NAME)
		message(FATAL_ERROR "maho_add_interface_plugin: NAME is required.")
	endif()

	if(TARGET ${ARG_NAME})
		message(FATAL_ERROR "maho_add_interface_plugin: target '${ARG_NAME}' is already defined.")
	endif()

	add_library(${ARG_NAME} INTERFACE ${ARG_HEADERS})
	target_include_directories(${ARG_NAME} INTERFACE
		"${CMAKE_CURRENT_SOURCE_DIR}/Public"
	)
	target_compile_features(${ARG_NAME} INTERFACE cxx_std_20)

	if(NOT ARG_NO_CORE)
		target_link_libraries(${ARG_NAME} INTERFACE MahoCore)
	endif()

	if(ARG_DEPS)
		target_link_libraries(${ARG_NAME} INTERFACE ${ARG_DEPS})
	endif()

	# IDE organization: interface libraries also produce a .vcxproj (their headers are listed as
	# `None` items), so mirror `Public/` there too instead of leaving every header in `Header Files`.
	maho_group_sources(${ARG_NAME})
endfunction()

function(maho_add_plugin)
	set(options NO_CORE STATIC NO_INTERFACE_TARGET NO_GLOBAL_NEW)
	set(oneValueArgs NAME TYPE)
	set(multiValueArgs SOURCES HEADERS DEPS INTERFACE_DEPS PRIVATE_DEPS)
	cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

	if(NOT ARG_NAME)
		message(FATAL_ERROR "maho_add_plugin: NAME is required.")
	endif()

	if(NOT ARG_TYPE)
		set(ARG_TYPE "Runtime")
	endif()

	if(NOT ARG_TYPE STREQUAL "Runtime" AND NOT ARG_TYPE STREQUAL "Editor")
		message(FATAL_ERROR "maho_add_plugin(${ARG_NAME}): TYPE must be Runtime or Editor, got '${ARG_TYPE}'.")
	endif()

	if(ARG_TYPE STREQUAL "Editor" AND MAHO_TARGET_TYPE STREQUAL "Runtime")
		message(STATUS "[Maho] Skipping Editor-only plugin: ${ARG_NAME}")
		return()
	endif()

	string(TOUPPER "${ARG_NAME}" _upper_name)
	set(_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/Generated/${ARG_NAME}")
	set(_api_header "${_gen_dir}/${ARG_NAME}Api.h")

	set(MAHO_PLUGIN_UPPER "${_upper_name}")
	set(MAHO_PLUGIN_NAME "${ARG_NAME}")
	configure_file(
		"${CMAKE_SOURCE_DIR}/cmake/PluginApi.h.in"
		"${_api_header}"
		@ONLY
	)

	if(ARG_STATIC)
		add_library(${ARG_NAME} STATIC ${ARG_SOURCES} ${ARG_HEADERS} "${_api_header}")
	else()
		add_library(${ARG_NAME} SHARED ${ARG_SOURCES} ${ARG_HEADERS} "${_api_header}")
		target_compile_definitions(${ARG_NAME}
			PUBLIC  MAHO_BUILD_SHARED=1
			PRIVATE MAHO_${_upper_name}_EXPORTS=1
		)
	endif()

	target_compile_features(${ARG_NAME} PUBLIC cxx_std_20)

	# Every non-STATIC module takes the global `operator new` override automatically: a plugin DLL that
	# forgot it would be the one module in the process with a private C++ heap (`NO_GLOBAL_NEW` opts
	# out explicitly, e.g. for a target that is measured with the CRT allocator on purpose).
	if(NOT ARG_STATIC)
		if(ARG_NO_GLOBAL_NEW)
			message(STATUS "[Maho] Global new override explicitly disabled for: ${ARG_NAME}")
		else()
			maho_attach_global_new(${ARG_NAME})
		endif()
	endif()

	target_include_directories(${ARG_NAME}
		PUBLIC
			"${CMAKE_CURRENT_SOURCE_DIR}/Public"
			"${_gen_dir}"
		PRIVATE
			"${CMAKE_CURRENT_SOURCE_DIR}/Private"
	)

	target_link_libraries(${ARG_NAME} PUBLIC MahoBuildConfig)

	if(NOT ARG_NO_CORE)
		target_link_libraries(${ARG_NAME} PUBLIC MahoCore)
	endif()

	# Legacy PUBLIC dependencies (kept for source compatibility with existing plugin manifests).
	if(ARG_DEPS)
		target_link_libraries(${ARG_NAME} PUBLIC ${ARG_DEPS})
	endif()

	# Interface targets needed by this plugin's own Public/ headers are visible to the plugin too,
	# but they are linked PRIVATE: a build-level detail never leaks through a DLL import.
	if(ARG_INTERFACE_DEPS)
		target_link_libraries(${ARG_NAME} PRIVATE ${ARG_INTERFACE_DEPS})
	endif()

	# Implementation-only interface dependencies (Private/ sources), never propagated.
	if(ARG_PRIVATE_DEPS)
		target_link_libraries(${ARG_NAME} PRIVATE ${ARG_PRIVATE_DEPS})
	endif()

	# Header-only interface target: include paths only, ZERO link of ${ARG_NAME} itself.
	if(NOT ARG_NO_INTERFACE_TARGET
			AND NOT ARG_NO_CORE
			AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Public"
			AND NOT TARGET ${ARG_NAME}.Interfaces)
		add_library(${ARG_NAME}.Interfaces INTERFACE)
		target_include_directories(${ARG_NAME}.Interfaces INTERFACE
			"${CMAKE_CURRENT_SOURCE_DIR}/Public"
		)
		target_compile_features(${ARG_NAME}.Interfaces INTERFACE cxx_std_20)
		target_link_libraries(${ARG_NAME}.Interfaces INTERFACE MahoCore)
		if(ARG_INTERFACE_DEPS)
			target_link_libraries(${ARG_NAME}.Interfaces INTERFACE ${ARG_INTERFACE_DEPS})
		endif()
	endif()

	# IDE organization only: the .vcxproj filters mirror `Public/` and `Private/` (see
	# cmake/MahoSolutionTree.cmake). Called after every source -- including the generated API header
	# and the global-new override -- has been attached to the target.
	maho_group_sources(${ARG_NAME})
endfunction()