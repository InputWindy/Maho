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
#       TYPE    Runtime|Editor|Compiler   # optional, default Runtime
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

# ── `TYPE Compiler` and the build-time compiler switch ─────────────────────────────────────────
#
# A plugin is one of three types:
#   Runtime  -- ships in the game process (`ShaderProgram`, `Render`, `Material`, ...);
#   Editor   -- authoring only, never in a Runtime configure (`MahoMCP`, `AssimpImporter`, ...);
#   Compiler -- a DEV/EDITOR build tool that produces cooked data (`ShaderProgramCompiler`,
#               `MaterialCompiler`, `MahoShaderCook`). It owns the third-party compiler stack
#               (`shaderc`) and may depend on Runtime modules, NEVER the other way round.
#
# `MAHO_BUILD_COMPILER` is the transition switch of the F3-F7 split:
#   - an `Editor` configure ALWAYS builds every `TYPE Compiler` plugin (they are the editor's tools);
#   - a `Runtime` configure builds them while this option is ON (M0..M4, so the existing Runtime hosts
#     and the Sandbox can still compile GLSL in-process) and skips them entirely when it is OFF (the
#     M5 ship shape: a Runtime tree that contains no compiler DLL and no `shaderc` object at all).
#
# The switch can never be used to smuggle a compiler into a Runtime module: `maho_finalize_module_manifest()`
# (below, called once from the root `CMakeLists.txt`) refuses at CONFIGURE time any dependency edge from a
# `TYPE Runtime` target to a `TYPE Compiler` target or its `.Interfaces`.
option(MAHO_BUILD_COMPILER "Build Compiler-type plugins (dev/editor tools that own the shader compiler)" ON)

# Every `maho_add_plugin` call appends `"<Name>|<Type>"` here. It is the ONE registry the module
# manifest and the dependency-inversion gate read, so neither can drift from what was really configured.
set_property(GLOBAL PROPERTY MAHO_PLUGIN_REGISTRY "")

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

	if(NOT ARG_TYPE STREQUAL "Runtime" AND NOT ARG_TYPE STREQUAL "Editor" AND NOT ARG_TYPE STREQUAL "Compiler")
		message(FATAL_ERROR
			"maho_add_plugin(${ARG_NAME}): TYPE must be Runtime, Editor or Compiler, got '${ARG_TYPE}'.")
	endif()

	if(ARG_TYPE STREQUAL "Editor" AND MAHO_TARGET_TYPE STREQUAL "Runtime")
		message(STATUS "[Maho] Skipping Editor-only plugin: ${ARG_NAME}")
		return()
	endif()

	# A `TYPE Compiler` plugin is a dev/editor tool. `Editor` always builds it; `Runtime` builds it only
	# while `MAHO_BUILD_COMPILER` is ON (M0..M4). See the option's comment at the top of this file.
	if(ARG_TYPE STREQUAL "Compiler" AND MAHO_TARGET_TYPE STREQUAL "Runtime" AND NOT MAHO_BUILD_COMPILER)
		message(STATUS "[Maho] Skipping Compiler-only plugin: ${ARG_NAME} (MAHO_BUILD_COMPILER=OFF)")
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

	# ── `TYPE Compiler` self-identification (M5-1) ────────────────────────────────────────────
	#
	# A `TYPE Compiler` target compiles its own sources with `MAHO_COMPILER_MODULE=1`. It is PRIVATE on
	# purpose and has two uses:
	#   * a compiler-side translation unit can assert the invariant it exists to uphold (its code may
	#     only ever live in a target that IS a compiler), and
	#   * a shared source that is compiled by both a Runtime and a Compiler target can gate the half that
	#     would otherwise drag `shaderc` into the Runtime one.
	#
	# It is NOT the SPIR-V-only switch: `MAHO_SPIRV_ONLY` (`cmake/MahoBuildConfig.cmake`) is a property
	# of the CONFIGURATION and is what cuts the fallback path out of a shipped Runtime module. A Compiler
	# plugin still has that macro = 0 in Debug / Release, because it is a dev tool, not a shipped module.
	#
	# The define is attached BEFORE the module manifest gate below runs, and it never becomes
	# PUBLIC/INTERFACE: a Runtime target that consumed it would be claiming to be a compiler, which is
	# exactly the dependency inversion the finalize gate refuses.
	if(ARG_TYPE STREQUAL "Compiler")
		target_compile_definitions(${ARG_NAME} PRIVATE MAHO_COMPILER_MODULE=1)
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

	# Recorded LAST, so the manifest and the dependency-inversion gate see exactly the plugins that were
	# really configured (an Editor-only plugin skipped in a Runtime configure never appears, and neither
	# does a Compiler plugin skipped by `MAHO_BUILD_COMPILER=OFF`).
	set_property(GLOBAL APPEND PROPERTY MAHO_PLUGIN_REGISTRY "${ARG_NAME}|${ARG_TYPE}")
endfunction()

# ── Module manifest + dependency-inversion gate ────────────────────────────────────────────────
#
# Reads the `MAHO_PLUGIN_REGISTRY` list into `<prefix>_names` / `<prefix>_types` (parallel lists).
function(_maho_parse_plugin_registry out_names out_types)
	get_property(_maho_registry GLOBAL PROPERTY MAHO_PLUGIN_REGISTRY)
	set(_maho_names "")
	set(_maho_types "")
	foreach(_maho_entry IN LISTS _maho_registry)
		string(REPLACE "|" ";" _maho_fields "${_maho_entry}")
		list(LENGTH _maho_fields _maho_field_count)
		if(NOT _maho_field_count EQUAL 2)
			message(FATAL_ERROR "MAHO_PLUGIN_REGISTRY entry '${_maho_entry}' is not '<Name>|<Type>'.")
		endif()
		list(GET _maho_fields 0 _maho_name)
		list(GET _maho_fields 1 _maho_type)
		list(APPEND _maho_names "${_maho_name}")
		list(APPEND _maho_types "${_maho_type}")
	endforeach()
	set(${out_names} "${_maho_names}" PARENT_SCOPE)
	set(${out_types} "${_maho_types}" PARENT_SCOPE)
endfunction()

# Transitive closure of a target's link dependencies (LINK_LIBRARIES + INTERFACE_LINK_LIBRARIES),
# descending through INTERFACE_LIBRARY targets (i.e. every `*.Interfaces`). Generator expressions are
# skipped: a conditional spelling of a compiler interface would be a violation just the same, but it
# cannot be resolved before generation, and the plain spelling is what `maho_add_plugin` documents.
function(_maho_collect_link_closure target out_var)
	set(_maho_pending "")

	get_target_property(_maho_direct ${target} LINK_LIBRARIES)
	if(_maho_direct)
		list(APPEND _maho_pending ${_maho_direct})
	endif()
	get_target_property(_maho_iface ${target} INTERFACE_LINK_LIBRARIES)
	if(_maho_iface)
		list(APPEND _maho_pending ${_maho_iface})
	endif()

	set(_maho_seen "")
	set(_maho_closure "")
	while(_maho_pending)
		list(POP_FRONT _maho_pending _maho_dep)
		if(_maho_dep MATCHES "^\\$<")
			continue()
		endif()
		if(NOT TARGET "${_maho_dep}")
			continue()
		endif()
		list(FIND _maho_seen "${_maho_dep}" _maho_seen_index)
		if(NOT _maho_seen_index EQUAL -1)
			continue()
		endif()
		list(APPEND _maho_seen "${_maho_dep}")
		list(APPEND _maho_closure "${_maho_dep}")

		get_target_property(_maho_dep_kind "${_maho_dep}" TYPE)
		if(_maho_dep_kind STREQUAL "INTERFACE_LIBRARY")
			get_target_property(_maho_dep_links "${_maho_dep}" INTERFACE_LINK_LIBRARIES)
			if(_maho_dep_links)
				list(APPEND _maho_pending ${_maho_dep_links})
			endif()
		endif()
	endwhile()

	set(${out_var} "${_maho_closure}" PARENT_SCOPE)
endfunction()

# THE dependency-inversion gate of the F3-F7 split, plus the deterministic `ModuleManifest.json`.
#
# Must be called from the ROOT `CMakeLists.txt` after the last `add_subdirectory(...)` and before
# `maho_apply_solution_tree()`, because it reads the complete registry.
#
# 1) Hard gate (no exemption, `FATAL_ERROR` at CONFIGURE time): a `TYPE Runtime` target may not depend,
#    directly or through any `*.Interfaces` chain, on a `TYPE Compiler` target or its `.Interfaces`.
#    Without this, `Render` could quietly link `ShaderProgramCompiler` and every "the compiler can be
#    absent from a ship" claim in `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §1.2 would
#    be prose instead of a build fact.
# 2) `${CMAKE_BINARY_DIR}/ModuleManifest.json` -- the machine-readable answer to "what does this build
#    contain", consumed by `maho ship` (copy only `type == Runtime`) and by the Sandbox acceptance test.
#    Module order is sorted by name, so two configures of the same tree produce byte-identical JSON.
function(maho_finalize_module_manifest)
	_maho_parse_plugin_registry(_maho_names _maho_types)

	list(LENGTH _maho_names _maho_plugin_count)
	if(_maho_plugin_count EQUAL 0)
		message(FATAL_ERROR
			"maho_finalize_module_manifest: the plugin registry is empty. It must run after the last "
			"add_subdirectory(...) that declares plugins.")
	endif()

	# ── 2) The manifest (written first, so a gate failure still leaves the evidence behind) ─────────
	set(_maho_json "{\n")
	string(APPEND _maho_json "  \"targetType\": \"${MAHO_TARGET_TYPE}\",\n")
	if(MAHO_BUILD_COMPILER)
		string(APPEND _maho_json "  \"buildCompiler\": true,\n")
	else()
		string(APPEND _maho_json "  \"buildCompiler\": false,\n")
	endif()
	string(APPEND _maho_json "  \"modules\": [\n")

	set(_maho_sorted_names ${_maho_names})
	list(SORT _maho_sorted_names)
	set(_maho_lines "")
	foreach(_maho_name IN LISTS _maho_sorted_names)
		list(FIND _maho_names "${_maho_name}" _maho_index)
		list(GET _maho_types ${_maho_index} _maho_type)
		list(APPEND _maho_lines "    { \"name\": \"${_maho_name}\", \"type\": \"${_maho_type}\" }")
	endforeach()
	list(JOIN _maho_lines ",\n" _maho_body)
	string(APPEND _maho_json "${_maho_body}\n  ]\n}\n")
	file(WRITE "${CMAKE_BINARY_DIR}/ModuleManifest.json" "${_maho_json}")

	# ── 1) The gate ───────────────────────────────────────────────────────────────────────────────
	# Every name a compiler plugin owns: the target itself and its header-only `.Interfaces`.
	set(_maho_forbidden "")
	foreach(_maho_name IN LISTS _maho_names)
		list(FIND _maho_names "${_maho_name}" _maho_index)
		list(GET _maho_types ${_maho_index} _maho_type)
		if(_maho_type STREQUAL "Compiler")
			list(APPEND _maho_forbidden "${_maho_name}" "${_maho_name}.Interfaces")
		endif()
	endforeach()

	# ── 1b) `MAHO_BUILD_COMPILER=OFF` must really mean ZERO compilers ───────────────────────────
	# The other direction of the same invariant: with the switch OFF a RUNTIME configure has no compiler
	# module at all, so the manifest it writes contains only `Runtime` entries. Checking it here makes
	# "`-DMAHO_BUILD_COMPILER=OFF` builds a tree with no compiler" a configure-time fact rather than an
	# observation about whatever the registry happened to contain.
	if(NOT MAHO_BUILD_COMPILER AND MAHO_TARGET_TYPE STREQUAL "Runtime" AND _maho_forbidden)
		message(FATAL_ERROR
			"[Maho] MAHO_BUILD_COMPILER=OFF, yet the plugin registry still contains TYPE Compiler "
			"target(s): ${_maho_forbidden}.\n"
			"A Runtime build with the compiler switch off must contain no compiler module, no compiler "
			"`*.Interfaces` and no `shaderc` object.")
	endif()

	set(_maho_runtime_targets "")
	foreach(_maho_name IN LISTS _maho_names)
		list(FIND _maho_names "${_maho_name}" _maho_index)
		list(GET _maho_types ${_maho_index} _maho_type)
		if(_maho_type STREQUAL "Runtime" AND TARGET "${_maho_name}")
			list(APPEND _maho_runtime_targets "${_maho_name}")
		endif()
	endforeach()

	foreach(_maho_target IN LISTS _maho_runtime_targets)
		_maho_collect_link_closure("${_maho_target}" _maho_closure)
		foreach(_maho_dep IN LISTS _maho_closure)
			list(FIND _maho_forbidden "${_maho_dep}" _maho_forbidden_index)
			if(NOT _maho_forbidden_index EQUAL -1)
				message(FATAL_ERROR
					"[Maho] DEPENDENCY INVERSION VIOLATION: the TYPE Runtime target '${_maho_target}' "
					"depends on '${_maho_dep}', which belongs to a TYPE Compiler plugin.\n"
					"A Runtime target (and a Runtime '*.Interfaces' chain) may NEVER name a Compiler "
					"target: the compiler is a build-time tool that must be absent from a shipped build. "
					"Runtime code reaches the compiler through the reverse-registered callback "
					"`IShaderFallbackCompiler` (register in the Compiler module's Startup(), never a link "
					"edge). See docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md §1.2.")
			endif()
		endforeach()
	endforeach()

	message(STATUS
		"[Maho] ModuleManifest: ${CMAKE_BINARY_DIR}/ModuleManifest.json "
		"(${_maho_plugin_count} plugins, targetType=${MAHO_TARGET_TYPE}, "
		"buildCompiler=${MAHO_BUILD_COMPILER}; Runtime->Compiler edges: 0)")
endfunction()