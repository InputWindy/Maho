# ── Declarative engine shader catalogs (`maho_register_shader_catalog`) ─────────────────────────
#
# THE problem this module solves, in one sentence: a shader program is authored in the plugin that owns
# it, but the thing that turns `(program id, stage, defines)` into GLSL + SPIR-V is the `TYPE Compiler`
# module `ShaderProgramCompiler` -- and a Runtime plugin may not link, include or even name it.
#
# The two facts that make it work:
#
#   1. a catalog TRANSLATION UNIT is authored next to the program (`Plugins/<Owner>/Private/
#      <Owner>ShaderCatalog.cpp`) but COMPILED INTO `ShaderProgramCompiler`, so the plugin that owns the
#      `FShaderProgramDesc` never gains a compiler dependency;
#   2. the aggregation is CONFIGURE-TIME data: every declaration is recorded in a global property, and
#      `maho_finalize_shader_catalogs()` -- called from the root `CMakeLists.txt` AFTER every
#      `add_subdirectory` -- generates ONE dispatcher and attaches the catalog sources/depts to
#      `ShaderProgramCompiler`.
#
# Configuration order is what makes this free of dependency cycles:
#
#     Plugins/CMakeLists.txt:  ... ShaderProgramCompiler ... Render ... VoxelSDF ...
#     root CMakeLists.txt:     add_subdirectory(Plugins)  ->  ...  ->  maho_finalize_shader_catalogs()
#
# `ShaderProgramCompiler` is configured BEFORE `Render` / `VoxelSDF`, yet by the time this module's
# finalizer runs, `Render.Interfaces` and `VoxelSDF.Interfaces` EXIST, so
# `target_sources(ShaderProgramCompiler PRIVATE ...)` and
# `target_link_libraries(ShaderProgramCompiler PRIVATE ...)` both apply cleanly and the edge points
# Compiler -> Runtime, which is the LEGAL direction of the F3-F7 inversion. (`maho_finalize_module_manifest()`
# forbids only the reverse.)
#
# ## Usage (from a plugin's own `CMakeLists.txt`, after `maho_add_plugin`)
#
#   maho_register_shader_catalog(
#       OWNER        Render                       # the Register<OWNER>ShaderCatalog function's stem
#       LAYER        Engine                       # Engine|Project
#       SOURCES      Private/RenderShaderCatalog.cpp
#       DEPS         Render.Interfaces             # INTERFACE targets ONLY -- never a `.lib`
#       INCLUDE_DIRS Private)                     # optional: this plugin's PRIVATE header dirs, for a
#                                                 # catalog that has to see a `Private/` desc table
#                                                 # (`Private/VoxelSDFShaders.h` is the live example)
#
# The catalog file must define, in `namespace Maho::ShaderCompiler`:
#
#   void Register<OWNER>ShaderCatalog(Maho::IShaderProgramRegistry& Registry);
#
# and register one `FRegisteredShaderProgram` per program (`Id`, `Name`, `Stage`, `Assemble`).
#
# ## Why `DEPS` is validated to be INTERFACE targets, and nothing else
#
# `ShaderProgramCompiler` must stay importable as a build tool with no third-party runtime and no
# cross-plugin `.lib`. A `DEPS` entry that is a real library would put a plugin's DLL into the compiler's
# import table -- and, worse, a plugin `.lib` would make the compiler's link order decide the build.
# Every Maho dependency of this shape is a header-only `*.Interfaces` target (`Math` is one too), so the
# rule "TYPE == INTERFACE_LIBRARY" is both the intent and the mechanical check, and a violation is a
# CONFIGURE error rather than a link error 10 minutes later.
include_guard(GLOBAL)

# The two record lists. Each entry is ONE string:
#
#     <Owner>|<Layer>|<SourceCount>|<DepCount>|<IncludeDirCount>|<source...>|<dep...>|<include-dir...>
#
# The counts are what make the format unambiguous without an escape mechanism: a Windows path may not
# contain `|` (and the registration validates that), so the split is lossless, and no field may contain a
# `;` (the CMake list separator) either. `|` and `;` are rejected at registration time with a message that
# names the offending value, so a future path convention that breaks the encoding fails LOUDLY at
# configure time instead of silently producing a catalog that registers nothing.
set_property(GLOBAL PROPERTY MAHO_SHADER_CATALOG_ENGINE "")
set_property(GLOBAL PROPERTY MAHO_SHADER_CATALOG_PROJECT "")

# Fails unless `value` survives the record encoding and the CMake list, verbatim.
function(_maho_shader_catalog_validate_field what value owner)
	if(value MATCHES "[|;]")
		message(FATAL_ERROR
			"maho_register_shader_catalog(${owner}): the ${what} '${value}' contains a '|' or a ';', "
			"which the catalog record encoding and the CMake list representation cannot carry. Rename "
			"the path (or move the file) instead of weakening the encoding.")
	endif()
endfunction()

function(maho_register_shader_catalog)
	cmake_parse_arguments(ARG "" "OWNER;LAYER" "SOURCES;DEPS;INCLUDE_DIRS" ${ARGN})

	if(NOT ARG_OWNER)
		message(FATAL_ERROR "maho_register_shader_catalog: OWNER is required.")
	endif()
	if(NOT ARG_OWNER MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
		message(FATAL_ERROR
			"maho_register_shader_catalog: OWNER '${ARG_OWNER}' is not a C++ identifier. It is the stem of "
			"the generated call 'Register<OWNER>ShaderCatalog(...)', so it must be usable as a function "
			"name.")
	endif()
	if(NOT ARG_LAYER)
		set(ARG_LAYER "Engine")
	endif()
	if(NOT ARG_LAYER STREQUAL "Engine" AND NOT ARG_LAYER STREQUAL "Project")
		message(FATAL_ERROR
			"maho_register_shader_catalog(${ARG_OWNER}): LAYER must be Engine or Project, got '${ARG_LAYER}'.")
	endif()
	if(NOT ARG_SOURCES)
		message(FATAL_ERROR
			"maho_register_shader_catalog(${ARG_OWNER}): SOURCES is required -- at least the one "
			"translation unit that defines Register${ARG_OWNER}ShaderCatalog.")
	endif()
	if(ARG_UNPARSED_ARGUMENTS)
		message(FATAL_ERROR
			"maho_register_shader_catalog(${ARG_OWNER}): unrecognized argument(s) "
			"'${ARG_UNPARSED_ARGUMENTS}'.")
	endif()

	_maho_shader_catalog_validate_field("OWNER" "${ARG_OWNER}" "${ARG_OWNER}")

	# ── The sources, made ABSOLUTE here ───────────────────────────────────────────────────────────
	# They are consumed by a target in a DIFFERENT directory (the finalizer runs at the root), so a
	# relative path would be resolved against the wrong base. Resolving at declaration time is also what
	# lets the record carry a path that stays valid after this directory scope has ended.
	set(_sources "")
	foreach(_relative IN LISTS ARG_SOURCES)
		get_filename_component(_absolute "${_relative}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
		if(NOT EXISTS "${_absolute}")
			message(FATAL_ERROR
				"maho_register_shader_catalog(${ARG_OWNER}): source '${_relative}' does not exist "
				"(resolved to '${_absolute}').")
		endif()
		if(NOT _absolute MATCHES "\\.[cC][pP][pP]$")
			message(FATAL_ERROR
				"maho_register_shader_catalog(${ARG_OWNER}): '${_relative}' is not a '.cpp' file. A "
				"catalog is a translation unit (it defines a function); a header belongs in that "
				"translation unit's include list.")
		endif()
		_maho_shader_catalog_validate_field("source" "${_absolute}" "${ARG_OWNER}")
		list(APPEND _sources "${_absolute}")
	endforeach()

	# ── The dependencies: INTERFACE targets only (see the note at the top of this file) ─────────
	set(_deps "")
	foreach(_dep IN LISTS ARG_DEPS)
		_maho_shader_catalog_validate_field("dependency" "${_dep}" "${ARG_OWNER}")
		if(NOT TARGET "${_dep}")
			message(FATAL_ERROR
				"maho_register_shader_catalog(${ARG_OWNER}): DEPS entry '${_dep}' is not a target. It "
				"must be a header-only interface target that already exists when this file is "
				"configured (an earlier 'add_subdirectory').")
		endif()
		get_target_property(_dep_type "${_dep}" TYPE)
		if(NOT _dep_type STREQUAL "INTERFACE_LIBRARY")
			message(FATAL_ERROR
				"maho_register_shader_catalog(${ARG_OWNER}): DEPS entry '${_dep}' is a ${_dep_type}, not "
				"an INTERFACE library.\n"
				"The compiler must never import a plugin DLL: a catalog needs include paths and inline "
				"code only, so every DEPS entry has to be a header-only '*.Interfaces' target (or "
				"'Math', which is one). Linking a real library here would put that plugin into "
				"'ShaderProgramCompiler.dll''s PE import table and break the one-way isolation the F3-F7 "
				"split exists for.")
		endif()
		list(APPEND _deps "${_dep}")
	endforeach()

	# ── The optional PRIVATE include dirs ───────────────────────────────────────────────────────
	# A catalog often has to reach the desc table of its own plugin, and that table is frequently
	# `Private/` (`Plugins/Rendering/VoxelSDF/Private/VoxelSDFShaders.h`). Exposing the directory here keeps the
	# include OUT of the catalog file (`#include <VoxelSDFShaders.h>`, not a `../../` climb), which is
	# what makes the catalog relocatable with its plugin.
	set(_include_dirs "")
	foreach(_relative IN LISTS ARG_INCLUDE_DIRS)
		get_filename_component(_absolute "${_relative}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
		if(NOT IS_DIRECTORY "${_absolute}")
			message(FATAL_ERROR
				"maho_register_shader_catalog(${ARG_OWNER}): INCLUDE_DIRS entry '${_relative}' is not a "
				"directory (resolved to '${_absolute}').")
		endif()
		_maho_shader_catalog_validate_field("include directory" "${_absolute}" "${ARG_OWNER}")
		list(APPEND _include_dirs "${_absolute}")
	endforeach()

	list(LENGTH _sources _source_count)
	list(LENGTH _deps _dep_count)
	list(LENGTH _include_dirs _include_count)

	set(_record
		"${ARG_OWNER}|${ARG_LAYER}|${_source_count}|${_dep_count}|${_include_count}")
	foreach(_item IN LISTS _sources _deps _include_dirs)
		string(APPEND _record "|${_item}")
	endforeach()

	string(TOUPPER "${ARG_LAYER}" _layer_upper)
	set_property(GLOBAL APPEND PROPERTY "MAHO_SHADER_CATALOG_${_layer_upper}" "${_record}")

	list(LENGTH _deps _dep_count)
	message(STATUS
		"[Maho] ShaderCatalog: ${ARG_OWNER} (${ARG_LAYER}) -> ${_source_count} source(s), "
		"${_dep_count} interface dep(s), ${_include_count} private include dir(s)")
endfunction()

# ── The one place that parses the records back ────────────────────────────────────────────────
#
# Fills the four `_out_*` lists for the entries of ONE layer, in the order they were declared. The
# per-entry field counts are re-validated here: a record whose arithmetic does not add up means the
# encoding and the parser disagree, and the honest response is a configure failure rather than a catalog
# that silently drops a source.
function(_maho_shader_catalog_parse_layer layer out_owners out_sources out_deps out_include_dirs)
	get_property(_records GLOBAL PROPERTY "MAHO_SHADER_CATALOG_${layer}")
	set(_owners "")
	set(_sources "")
	set(_deps "")
	set(_include_dirs "")

	foreach(_record IN LISTS _records)
		string(REPLACE "|" ";" _fields "${_record}")
		list(LENGTH _fields _field_count)

		list(GET _fields 0 _owner)
		list(GET _fields 1 _record_layer)
		list(GET _fields 2 _source_count)
		list(GET _fields 3 _dep_count)
		list(GET _fields 4 _include_count)
		math(EXPR _expected "${_source_count} + ${_dep_count} + ${_include_count} + 5")
		if(NOT _field_count EQUAL _expected)
			message(FATAL_ERROR
				"[Maho] ShaderCatalog: the record of '${_owner}' (${_record_layer}) decodes to "
				"${_field_count} field(s) but declares ${_source_count} source(s) + ${_dep_count} dep(s) "
				"+ ${_include_count} include dir(s) + 5 header field(s) = ${_expected}. The catalog "
				"record encoding and this parser have drifted apart.")
		endif()
		# The record carries the CANONICAL spelling of the layer (`Engine` / `Project`); the property this
		# function reads is keyed by the upper-case form. Normalising here is what keeps
		# `MAHO_SHADER_CATALOG_ENGINE` and `LAYER Engine` one concept.
		string(TOUPPER "${_record_layer}" _record_layer_upper)
		if(NOT _record_layer_upper STREQUAL "${layer}")
			message(FATAL_ERROR
				"[Maho] ShaderCatalog: '${_owner}' is filed under LAYER ${layer} but its record says "
				"${_record_layer}.")
		endif()

		list(APPEND _owners "${_owner}")

		set(_cursor 5)
		# `foreach(RANGE a b)` with `b < a` would be an empty loop in CMake, but the guard is spelled out:
		# a catalog with zero include dirs is the COMMON case, and "the loop bound depends on a count that
		# may be zero" is exactly where an off-by-one hides.
		if(_source_count GREATER 0)
			foreach(_index RANGE 1 ${_source_count})
				list(GET _fields ${_cursor} _value)
				list(APPEND _sources "${_value}")
				math(EXPR _cursor "${_cursor} + 1")
			endforeach()
		endif()
		if(_dep_count GREATER 0)
			foreach(_index RANGE 1 ${_dep_count})
				list(GET _fields ${_cursor} _value)
				list(APPEND _deps "${_value}")
				math(EXPR _cursor "${_cursor} + 1")
			endforeach()
		endif()
		if(_include_count GREATER 0)
			foreach(_index RANGE 1 ${_include_count})
				list(GET _fields ${_cursor} _value)
				list(APPEND _include_dirs "${_value}")
				math(EXPR _cursor "${_cursor} + 1")
			endforeach()
		endif()
	endforeach()

	set(${out_owners} "${_owners}" PARENT_SCOPE)
	set(${out_sources} "${_sources}" PARENT_SCOPE)
	set(${out_deps} "${_deps}" PARENT_SCOPE)
	set(${out_include_dirs} "${_include_dirs}" PARENT_SCOPE)
endfunction()

# Writes `content` to `path` only when the bytes differ, and reports whether it wrote.
#
# Why this matters more here than anywhere else: the generated dispatcher is a SOURCE of a target, so
# rewriting it with identical bytes bumps its mtime and recompiles `ShaderProgramCompiler` -- which is the
# module that owns `shaderc`, i.e. the slowest translation units in the tree. A configure caused by an
# unrelated `CMakeLists.txt` edit must therefore not touch it.
function(_maho_shader_catalog_write_if_changed path content out_written)
	set(_existing "")
	if(EXISTS "${path}")
		file(READ "${path}" _existing)
	endif()
	if(_existing STREQUAL content)
		set(${out_written} "FALSE" PARENT_SCOPE)
		return()
	endif()
	file(WRITE "${path}" "${content}")
	set(${out_written} "TRUE" PARENT_SCOPE)
endfunction()

# ── maho_finalize_shader_catalogs ─────────────────────────────────────────────────────────────
#
# Called ONCE from the root `CMakeLists.txt`, AFTER every `add_subdirectory` and BEFORE
# `maho_finalize_module_manifest()` (which is the gate that reads the resulting link graph).
#
# What it does, in order:
#   1. returns immediately when there is no `ShaderProgramCompiler` target (a Runtime configure with
#      `MAHO_BUILD_COMPILER=OFF`, or a project that ships no compiler at all) -- the declarations stay
#      recorded and nothing is generated;
#   2. generates `${CMAKE_BINARY_DIR}/Generated/ShaderCatalog/RegisterEngineShaderCatalogs.generated.cpp`,
#      which is the ONLY definition of `Maho::ShaderCompiler::RegisterAllEngineShaderCatalogs`, calling
#      one `Register<OWNER>ShaderCatalog` per `LAYER Engine` declaration in OWNER order;
#   3. attaches every engine catalog source + that generated file to `ShaderProgramCompiler`
#      (`PRIVATE`), plus the interface `DEPS` and the declared private include dirs.
function(maho_finalize_shader_catalogs)
	if(NOT TARGET ShaderProgramCompiler)
		message(STATUS
			"[Maho] ShaderCatalog: no 'ShaderProgramCompiler' target in this configure "
			"(MAHO_BUILD_COMPILER=OFF or a non-Compiler build); catalog aggregation skipped, "
			"RegisterAllEngineShaderCatalogs is simply never referenced.")
		return()
	endif()

	_maho_shader_catalog_parse_layer(ENGINE _engine_owners _engine_sources _engine_deps
		_engine_include_dirs)
	_maho_shader_catalog_parse_layer(PROJECT _project_owners _project_sources _project_deps
		_project_include_dirs)

	# OWNER order is the registration order, and it is SORTED so that two configures of one tree produce
	# the same generated bytes (a set is unordered by nature, but the catalog must not be).
	list(LENGTH _engine_owners _engine_owner_count)
	if(_engine_owner_count GREATER 0)
		list(SORT _engine_owners)
		list(REMOVE_DUPLICATES _engine_owners)
	endif()

	set(_generated_dir "${CMAKE_BINARY_DIR}/Generated/ShaderCatalog")
	set(_generated "${_generated_dir}/RegisterEngineShaderCatalogs.generated.cpp")

	set(_content "/// @file\n")
	string(APPEND _content
		"/// @brief GENERATED by `cmake/MahoShaderCatalog.cmake` -- DO NOT EDIT.\n")
	string(APPEND _content "///\n")
	string(APPEND _content
		"/// The ONE definition of `Maho::ShaderCompiler::RegisterAllEngineShaderCatalogs`, produced from\n")
	string(APPEND _content
		"/// every `maho_register_shader_catalog(LAYER Engine ...)` declaration of this configure. It is\n")
	string(APPEND _content
		"/// called once by `ShaderProgramCompilerModule::Startup()`, so a new engine catalog becomes a\n")
	string(APPEND _content
		"/// `Register<OWNER>ShaderCatalog` call here WITHOUT anyone editing a source file.\n")
	string(APPEND _content "///\n")
	string(APPEND _content
		"/// Owners, in the order this file calls them (sorted, so the file is a function of the "
		"declarations only):\n")
	if(_engine_owner_count GREATER 0)
		foreach(_owner IN LISTS _engine_owners)
			string(APPEND _content "///   - ${_owner}\n")
		endforeach()
	else()
		string(APPEND _content "///   (none -- this build registers no engine program)\n")
	endif()
	string(APPEND _content "\n")
	string(APPEND _content "#include <ShaderCompiler/IShaderProgramRegistry.h>\n")
	string(APPEND _content "\n")
	string(APPEND _content "namespace Maho::ShaderCompiler\n{\n\n")

	if(_engine_owner_count GREATER 0)
		foreach(_owner IN LISTS _engine_owners)
			string(APPEND _content
				"void Register${_owner}ShaderCatalog(IShaderProgramRegistry& Registry);\n")
		endforeach()
		string(APPEND _content "\n")
	endif()

	string(APPEND _content "void RegisterAllEngineShaderCatalogs(IShaderProgramRegistry& Registry)\n{\n")
	if(_engine_owner_count GREATER 0)
		foreach(_owner IN LISTS _engine_owners)
			string(APPEND _content "\tRegister${_owner}ShaderCatalog(Registry);\n")
		endforeach()
	else()
		string(APPEND _content
			"\t// No engine catalog is declared in this configure. The function still exists (and still\n")
		string(APPEND _content
			"\t// does nothing), because `Startup()` calls it unconditionally: 'zero programs' is a\n")
		string(APPEND _content "\t// supported state, not a missing symbol.\n")
		string(APPEND _content "\t(void)Registry;\n")
	endif()
	string(APPEND _content "}\n\n")
	string(APPEND _content "} // namespace Maho::ShaderCompiler\n")

	_maho_shader_catalog_write_if_changed("${_generated}" "${_content}" _generated_written)
	set_source_files_properties("${_generated}" PROPERTIES GENERATED TRUE HEADER_FILE_ONLY FALSE)

	# ── The attribution ─────────────────────────────────────────────────────────────────────────
	# `PRIVATE` on purpose for all three: nothing downstream may see a catalog source, a compiler include
	# dir or a compiler link. The include dirs have to be PRIVATE too, or a `Private/` header of one
	# plugin would leak into every consumer of the compiler.
	#
	# The generated dispatcher is attached UNCONDITIONALLY: `ShaderProgramCompilerModule::Startup()` calls
	# `RegisterAllEngineShaderCatalogs`, and in a build with zero catalogs that symbol lives only in this
	# file (as an empty body). "No programs are registered" must be a supported state, not a link error.
	target_sources(ShaderProgramCompiler PRIVATE ${_engine_sources} "${_generated}")
	if(_engine_include_dirs)
		list(REMOVE_DUPLICATES _engine_include_dirs)
		target_include_directories(ShaderProgramCompiler PRIVATE ${_engine_include_dirs})
	endif()
	if(_engine_deps)
		list(REMOVE_DUPLICATES _engine_deps)
		target_link_libraries(ShaderProgramCompiler PRIVATE ${_engine_deps})
	endif()

	if(_generated_written)
		message(STATUS
			"[Maho] ShaderCatalog: wrote ${_generated} (${_engine_owner_count} engine catalog(s))")
	else()
		message(STATUS
			"[Maho] ShaderCatalog: ${_generated} is up to date (${_engine_owner_count} engine catalog(s), "
			"nothing rewritten)")
	endif()

	# Project-layer catalogs are RECORDED here and compiled by the project-side compiler that will own
	# them (M1-P4 / the material cook). They are deliberately NOT attached to `ShaderProgramCompiler`: a
	# project may not put its translation units into an engine tool, and today no project declares one.
	list(LENGTH _project_owners _project_owner_count)
	if(_project_owner_count GREATER 0)
		message(STATUS
			"[Maho] ShaderCatalog: ${_project_owner_count} Project-layer catalog(s) recorded "
			"(MAHO_SHADER_CATALOG_PROJECT); they are attached by the project-side compiler, not by "
			"ShaderProgramCompiler.")
	endif()
endfunction()