# ── Build-time GLSL embedding (`maho_embed_shaders`) ─────────────────────────────────────────────
#
# The second third of the shader pipeline described in
# `docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md` (and its Appendix A, which records the final usage):
#
#     (1) SOURCE      `Shaders/<VarName>.glsl`   -- pure GLSL, first line `#version ...`, editable by
#                                                    glslangValidator / RenderDoc / any GLSL tooling.
#     (2) BUILD       `maho_embed_shaders(...)`  -- this file: turns every `.glsl` of a target into
#                                                    `${CMAKE_CURRENT_BINARY_DIR}/Shaders/<VarName>.glsl.h`,
#                                                    a C++ header holding the SAME BYTES as N adjacent raw
#                                                    string literals.
#     (3) RUNTIME     unchanged C++              -- keeps `#include "Shaders/<VarName>.glsl.h"` and every
#                                                    `std::string`/`std::string_view` call site untouched.
#
# Why the header is generated instead of checked in:
#   * `KVfxSimulateGlsl` and friends used to be single literals sitting in `.cpp`/`.h` files. MSVC's
#     C2026 ("string too big, trailing characters truncated") fires above 16380 bytes of one literal, so
#     the only durable shape is "N literals of <= 8000 bytes, split at line ends, concatenated by the
#     compiler". Doing that by hand in 226 files is exactly the kind of thing a build step must own.
#   * The `.glsl` stays a real shader file: diff-able, lint-able, reviewable, and every embedded byte is
#     still visible in the repository.
#
# GENERATION IS BYTE-EXACT -- the invariant the 5 migration agents (S1..S5) are graded on:
#   concatenation of the emitted literals  ==  bytes of the `.glsl` file (after CRLF -> LF and BOM removal)
# so the shader text handed to Vulkan is bit-identical to what the old inline literal produced. The
# emitted header itself is always LF and always `#pragma once`.
#
# Usage (one call per plugin target, after `maho_add_plugin`):
#   include(MahoShaderHeader)                       # once, from the repository root CMakeLists.txt
#   maho_embed_shaders(TARGET VFX TYPE std::string_view)
#   maho_embed_shaders(TARGET Foo DIRS Private/Glsl Public/Foo/Shaders TYPE "const char*")
#
# Arguments:
#   TARGET <t>            required. The plugin/sample target the headers belong to.
#   TYPE <c++ type>       optional, default `const char*`. The declared type of every generated
#                         `inline constexpr <TYPE> <VarName>`. MUST be chosen per target so that the
#                         EXISTING call sites keep compiling without one edit:
#                             `std::string_view` -> call sites use `.find/.rfind/.substr/size` or build a
#                                                   `std::array<std::string_view, N>`;
#                             `const char*`      -> call sites concatenate (`A + B`), assign to a
#                                                   `const char*`, or pass to a `const char*` parameter.
#                         (`.find` on a `const char*` does not compile, `std::string + std::string_view`
#                         does not compile: there is no type that serves both, so it is explicit.)
#   DIRS <rel-dir...>     optional. Replaces the default glob of
#                             Private/Shaders/*.glsl  +  Public/*/Shaders/*.glsl
#                         with the listed directories (relative to the plugin root).
#
# What the function does, per target:
#   * globs the `.glsl` files, and derives the C++ variable name from the file stem verbatim
#     (`Shaders/KVsmCoreGlsl.glsl` -> `KVsmCoreGlsl`; the stem IS the variable name -- contract 1.1);
#   * FATAL_ERROR if two `.glsl` of one target share a stem (different directories), instead of silently
#     letting one header overwrite the other;
#   * FATAL_ERROR if a stale `*.glsl.h` is still checked in anywhere under the plugin: a quoted include
#     resolves relative to the *including* file before any `-I` path, so a leftover source-tree header
#     would silently shadow the generated one;
#   * registers one `add_custom_command(OUTPUT ... DEPENDS <the .glsl> <this module>)` per shader, marks
#     the output GENERATED + HEADER_FILE_ONLY (a header, never a translation unit), and attaches it to
#     the target plus a `MahoShaderHeaders_<t>` driver target so the header is generated *before* the
#     first compile in every generator (VS and Ninja both order `add_dependencies` correctly, whereas
#     `PRE_BUILD` degrades to `PRE_LINK` outside Visual Studio);
#   * adds `${CMAKE_CURRENT_BINARY_DIR}` to the target's PRIVATE include path (idempotently), which is
#     what lets `#include "Shaders/<VarName>.glsl.h"` stay byte-for-byte unchanged;
#   * adds the same include path INTERFACE to `<t>.Interfaces` (when that target exists), because a
#     generated header is regularly reached through a `Public/` header and therefore has to resolve in
#     CONSUMING targets too (GPUDriven includes
#     `<PostProcess/IPostProcess.h>`, VoxelSDF includes `<StreamingCore/StreamingFeedback.h>` -- each of
#     which contains an `#include "Shaders/..."`). This is deliberately NOT conditioned on where the
#     `.glsl` sits: whether a `Public/` header hands a shader to consumers is a property of the header,
#     not of the shader's sub-directory, and an omission here surfaces as a C1083 in a *different*
#     project -- an error nobody can trace back to this call. The export is applied by the deferred
#     flush (below) so `<t>.Interfaces` is guaranteed to exist even when `maho_add_plugin` has not run
#     yet, and it is idempotent, so repeated calls never duplicate the path.
#
# Incremental behaviour: the header is rewritten only when its `.glsl` changed, so exactly the TUs that
# include it recompile -- not the whole plugin. Regenerate-everything is never needed.

include_guard(GLOBAL)

# ── Interpreter ─────────────────────────────────────────────────────────────────────────────────
#
# The generator is a Python script (single-file, from this module's embedded copy). CMake cannot write it
# itself: `file(WRITE)` translates "\n" to "\r\n" on Windows, and a CRLF inside a raw string literal is
# part of the string value -- the generated header must be LF on every machine so that the byte-exactness
# check is host independent. Python is the only external tool the build takes on; override the
# interpreter with `-DMAHO_PYTHON_EXECUTABLE=<path>` when a machine needs it.
set(MAHO_PYTHON_EXECUTABLE "" CACHE FILEPATH
	"Python 3 interpreter used by maho_embed_shaders (empty = auto-detect)")
set(MAHO_SHADER_CHUNK_BYTES "8000" CACHE STRING
	"Maximum bytes per emitted C++ string literal (MSVC C2026 fires above 16380)")

if(NOT MAHO_PYTHON_EXECUTABLE)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(Python3_Interpreter_FOUND)
		set(MAHO_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH
			"Python 3 interpreter used by maho_embed_shaders (empty = auto-detect)" FORCE)
	endif()
endif()
if(NOT MAHO_PYTHON_EXECUTABLE OR NOT EXISTS "${MAHO_PYTHON_EXECUTABLE}")
	message(FATAL_ERROR
		"maho_embed_shaders needs a Python 3 interpreter (none found on PATH and "
		"MAHO_PYTHON_EXECUTABLE is unset). Install Python 3 or configure with "
		"-DMAHO_PYTHON_EXECUTABLE=<path to python.exe>.")
endif()

# ── The generator itself ────────────────────────────────────────────────────────────────────────
#
# Written into the build tree (never the source tree) whenever this module is included, so it can be
# re-run by the build system without the repository owning a second generated artefact.
set(MAHO_SHADER_HEADER_TOOL "${CMAKE_BINARY_DIR}/CMakeFiles/MahoShaderHeader.py")
set(_maho_shader_tool_source [==[
#!/usr/bin/env python3
"""Embed one GLSL source file into a C++ header of adjacent raw-string literals.

Usage:
    maho_shader_header.py <input.glsl> <output.glsl.h> <VariableName> <cxx-type> <display-path> [limit]

The emitted header is:

    #pragma once
    // GENERATED from <display-path> -- do not edit; edit the .glsl instead.
    inline constexpr <cxx-type> <VariableName> = R"GLSL(<chunk 1>)GLSL" R"GLSL(<chunk 2>)GLSL";

The concatenation of the chunks is byte-identical to the input file after (a) dropping a UTF-8 BOM and
(b) normalising CRLF to LF, which makes the embedded shader independent of how git checked the file out.
Chunks are cut at line ends whenever one is available within `limit` bytes; a single line longer than
`limit` is cut at the last UTF-8 code point boundary instead. The output file is always LF.
"""

import os
import re
import sys

DEFAULT_LIMIT = 8000
DELIMITER = b"GLSL"
IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\Z")


def fail(message):
    sys.stderr.write("[maho_embed_shaders] error: %s\n" % message)
    raise SystemExit(1)


def split_chunks(data, limit):
    """Cut `data` into chunks of at most `limit` bytes, preferring line ends."""
    chunks = []
    position = 0
    total = len(data)
    while position < total:
        if total - position <= limit:
            chunks.append(data[position:])
            break
        window = data[position:position + limit]
        newline = window.rfind(b"\n")
        if newline >= 0:
            take = newline + 1                      # keep the newline inside this chunk
        else:
            # One physical line is longer than the limit: fall back to a hard cut, but never split a
            # UTF-8 code point (each byte of a code point except the first matches 0b10xxxxxx).
            take = limit
            while take > 1 and (data[position + take] & 0xC0) == 0x80:
                take -= 1
        chunks.append(data[position:position + take])
        position += take
    return chunks


def main(argv):
    if len(argv) not in (6, 7):
        fail("usage: <input.glsl> <output.glsl.h> <VariableName> <cxx-type> <display-path> [limit]")
    source_path, output_path, variable, cxx_type, display = argv[1:6]
    limit = int(argv[6]) if len(argv) == 7 else DEFAULT_LIMIT

    if limit < 256:
        fail("chunk limit %d is too small to be useful" % limit)
    if not IDENTIFIER.match(variable):
        fail("'%s' is not a valid C++ identifier; the .glsl stem IS the variable name "
             "(rename the file, e.g. KVsmCoreGlsl.glsl)" % variable)
    if not cxx_type.strip():
        fail("the C++ type of '%s' is empty (pass maho_embed_shaders(... TYPE <type>))" % variable)
    if not os.path.isfile(source_path):
        fail("source file not found: %s" % source_path)

    with open(source_path, "rb") as handle:
        body = handle.read()

    if body.startswith(b"\xef\xbb\xbf"):
        body = body[3:]
    body = body.replace(b"\r\n", b"\n")
    if b"\x00" in body:
        fail("%s contains a NUL byte -- it is not a text shader" % display)
    if b")" + DELIMITER + b'"' in body:
        fail("%s contains the raw-string terminator )%s\" -- it cannot be embedded verbatim"
             % (display, DELIMITER.decode()))

    chunks = split_chunks(body, limit) or [b""]

    lines = [b"#pragma once\n",
             ("// GENERATED from %s -- do not edit; edit the .glsl instead.\n" % display).encode("utf-8"),
             ("// %d literal(s) of <= %d bytes, cut at line ends: no single literal can reach the "
              "MSVC C2026 limit anymore.\n" % (len(chunks), limit)).encode("utf-8")]
    # Deliberately NO `#include` here. The old hand-written `.glsl.h` had none either, because these
    # headers are included INSIDE `namespace Maho` (`VfxGpuPipeline.h:343`), where pulling a standard
    # header in would either be a no-op (already included globally) or a namespace pollution bug. The
    # including header owns its own `<string_view>` as before -- the migration adds no include edge.

    lines.append(("inline constexpr %s %s = " % (cxx_type, variable)).encode("utf-8"))
    for index, chunk in enumerate(chunks):
        if index:
            lines.append(b" ")
        lines.append(b'R"' + DELIMITER + b"(" + chunk + b")" + DELIMITER + b'"')
    lines.append(b";\n")
    payload = b"".join(lines)

    directory = os.path.dirname(output_path)
    if directory:
        os.makedirs(directory, exist_ok=True)

    # Content-identical output is left untouched. A configure re-runs this command (CMake rewrites the
    # VS `.rule` files, so the declared output looks stale), and rewriting the same bytes would only
    # bump the header's mtime -- which recompiles every TU that includes it and turns an unrelated
    # CMakeLists edit into a full shader rebuild. The header is a pure function of the `.glsl` bytes,
    # the declaration type and the chunk limit, so identical bytes mean nothing downstream changed.
    try:
        with open(output_path, "rb") as handle:
            if handle.read() == payload:
                sys.stdout.write("[maho_embed_shaders] %s -> %s (unchanged, %d bytes)\n"
                                 % (display, os.path.basename(output_path), len(payload)))
                return
    except OSError:
        pass                                  # missing / unreadable: fall through and write it

    temporary_path = output_path + ".tmp"
    with open(temporary_path, "wb") as handle:
        handle.write(payload)
    os.replace(temporary_path, output_path)       # atomic: a cancelled build never leaves half a header

    sys.stdout.write("[maho_embed_shaders] %s -> %s (%d bytes, %d chunk(s))\n"
                     % (display, os.path.basename(output_path), len(payload), len(chunks)))


if __name__ == "__main__":
    main(sys.argv)
]==])

# Written only when its content actually changes: the tool is a dependency of every generated header, so
# rewriting it on each configure would regenerate all 226 headers and recompile every TU that includes
# one, turning an unrelated `CMakeLists.txt` edit into a full shader rebuild.
if(EXISTS "${MAHO_SHADER_HEADER_TOOL}")
	file(READ "${MAHO_SHADER_HEADER_TOOL}" _maho_shader_tool_existing)
else()
	set(_maho_shader_tool_existing "")
endif()
if(NOT _maho_shader_tool_existing STREQUAL _maho_shader_tool_source)
	file(WRITE "${MAHO_SHADER_HEADER_TOOL}" "${_maho_shader_tool_source}")
endif()

# ── maho_embed_shaders ─────────────────────────────────────────────────────────────────────────

function(_maho_embed_shaders_append_include_directory target directory visibility)
	# Idempotent: a plugin may call maho_embed_shaders more than once (e.g. DIRS per sub-module).
	if(visibility STREQUAL "INTERFACE")
		get_target_property(_existing ${target} INTERFACE_INCLUDE_DIRECTORIES)
	else()
		get_target_property(_existing ${target} INCLUDE_DIRECTORIES)
	endif()
	if(NOT _existing)
		set(_existing "")
	endif()
	list(FIND _existing "${directory}" _index)
	if(_index EQUAL -1)
		target_include_directories(${target} ${visibility} "${directory}")
	endif()
endfunction()

# Creates the ordering-only driver target, and exports the generated-header directory through
# `<t>.Interfaces`, once per plugin -- after every `maho_embed_shaders` call for that directory has
# contributed its outputs (deferred to the end of the directory scope).
function(_maho_embed_shaders_flush target)
	get_property(_outputs GLOBAL PROPERTY "MAHO_SHADER_HEADERS_${target}")
	if(NOT _outputs)
		return()
	endif()

	set(_driver "MahoShaderHeaders_${target}")
	if(NOT TARGET ${_driver})
		add_custom_target(${_driver} DEPENDS ${_outputs})
	endif()
	add_dependencies(${target} ${_driver})

	# Export the build-side directory through the header-only `<t>.Interfaces` target, so that a
	# `#include "Shaders/<VarName>.glsl.h"` inside one of this plugin's `Public/` headers also resolves
	# from every CONSUMING target. Done here (deferred to the end of the directory scope) rather than at
	# call time: `maho_add_plugin` creates `<t>.Interfaces`, and a call site may legally precede it.
	get_property(_export_dirs GLOBAL PROPERTY "MAHO_SHADER_HEADER_DIRS_${target}")
	if(TARGET ${target}.Interfaces)
		# Public headers can include generated shaders through several interface libraries.
		# Propagate build order along the same chain as the include path, without linking a DLL.
		add_dependencies(${target}.Interfaces ${_driver})
		foreach(_directory IN LISTS _export_dirs)
			_maho_embed_shaders_append_include_directory(
				${target}.Interfaces "${_directory}" INTERFACE)
		endforeach()
	elseif(_export_dirs)
		message(STATUS
			"[Maho] maho_embed_shaders(${target}): no '${target}.Interfaces' target exists; the "
			"generated headers stay private to this plugin.")
	endif()
endfunction()

function(maho_embed_shaders)
	cmake_parse_arguments(ARG "" "TARGET;TYPE" "DIRS" ${ARGN})

	if(NOT ARG_TARGET)
		message(FATAL_ERROR "maho_embed_shaders: TARGET is required.")
	endif()
	if(NOT TARGET ${ARG_TARGET})
		message(FATAL_ERROR "maho_embed_shaders: unknown target '${ARG_TARGET}'.")
	endif()

	get_target_property(_target_type ${ARG_TARGET} TYPE)
	if(_target_type STREQUAL "INTERFACE_LIBRARY")
		message(FATAL_ERROR
			"maho_embed_shaders(${ARG_TARGET}): an INTERFACE library has no build step to hang the "
			"generation on; call it on the plugin target that compiles the shader users.")
	endif()

	set(_type "${ARG_TYPE}")
	if(NOT _type)
		set(_type "const char*")
	endif()

	# ── Which directories hold the shaders ──────────────────────────────────────────────────────
	set(_candidate_dirs "")
	if(ARG_DIRS)
		foreach(_relative IN LISTS ARG_DIRS)
			get_filename_component(_absolute "${_relative}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
			if(NOT IS_DIRECTORY "${_absolute}")
				message(FATAL_ERROR
					"maho_embed_shaders(${ARG_TARGET}): DIRS entry '${_relative}' is not a directory "
					"(resolved to '${_absolute}').")
			endif()
			list(APPEND _candidate_dirs "${_absolute}")
		endforeach()
	else()
		# The repository-wide layout: `Private/Shaders/` for implementation-only shaders and
		# `Public/<Module>/Shaders/` for the ones a `Public/` header hands to consumers.
		if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/Private/Shaders")
			list(APPEND _candidate_dirs "${CMAKE_CURRENT_SOURCE_DIR}/Private/Shaders")
		endif()
		file(GLOB _module_dirs LIST_DIRECTORIES true CONFIGURE_DEPENDS
			"${CMAKE_CURRENT_SOURCE_DIR}/Public/*")
		foreach(_module_dir IN LISTS _module_dirs)
			if(IS_DIRECTORY "${_module_dir}/Shaders")
				list(APPEND _candidate_dirs "${_module_dir}/Shaders")
			endif()
		endforeach()
	endif()

	if(NOT _candidate_dirs)
		message(FATAL_ERROR
			"maho_embed_shaders(${ARG_TARGET}): no shader directory under "
			"'${CMAKE_CURRENT_SOURCE_DIR}' (looked for Private/Shaders/ and Public/*/Shaders/; pass "
			"DIRS <relative dir...> for a different layout).")
	endif()

	# ── Stale source-tree headers ───────────────────────────────────────────────────────────────
	# A quoted include is resolved relative to the INCLUDING file first, so a leftover checked-in
	# `<VarName>.glsl.h` would win over the generated one and the migration would silently do nothing.
	file(GLOB_RECURSE _stale_headers CONFIGURE_DEPENDS
		"${CMAKE_CURRENT_SOURCE_DIR}/*.glsl.h")
	if(_stale_headers)
		string(REPLACE ";" "\n  " _stale_list "${_stale_headers}")
		message(FATAL_ERROR
			"maho_embed_shaders(${ARG_TARGET}): ${CMAKE_CURRENT_SOURCE_DIR} still contains checked-in "
			"'.glsl.h' headers:\n  ${_stale_list}\n"
			"Those files shadow the generated ones (a quoted include resolves next to the including "
			"file first). Rename each to '<VarName>.glsl' (the stem is the variable name) and delete the "
			"'.glsl.h' -- see docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md Appendix A.")
	endif()

	# ── Collect + validate ─────────────────────────────────────────────────────────────────────
	set(_sources "")
	foreach(_directory IN LISTS _candidate_dirs)
		file(GLOB _found CONFIGURE_DEPENDS "${_directory}/*.glsl")
		list(APPEND _sources ${_found})
	endforeach()
	if(NOT _sources)
		message(FATAL_ERROR
			"maho_embed_shaders(${ARG_TARGET}): no '.glsl' file in ${_candidate_dirs}.")
	endif()
	list(SORT _sources)

	set(_names "")
	set(_outputs "")
	foreach(_source IN LISTS _sources)
		get_filename_component(_name "${_source}" NAME_WE)
		if(NOT _name MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
			message(FATAL_ERROR
				"maho_embed_shaders(${ARG_TARGET}): '${_source}' does not stem to a valid C++ "
				"identifier ('${_name}'). The file stem IS the variable name.")
		endif()

		list(FIND _names "${_name}" _duplicate)
		if(NOT _duplicate EQUAL -1)
			# `_names` and `_sources` advance in lockstep (one name appended per sorted source), so the
			# index of the earlier name is the index of the earlier path.
			list(GET _sources ${_duplicate} _duplicate_source)
			message(FATAL_ERROR
				"maho_embed_shaders(${ARG_TARGET}): two shaders of this target both stem to "
				"'${_name}':\n  ${_duplicate_source}\n  ${_source}\n"
				"They would generate the same 'Shaders/${_name}.glsl.h' and the second would silently "
				"overwrite the first. Rename one of them.")
		endif()
		list(APPEND _names "${_name}")

		file(RELATIVE_PATH _display "${CMAKE_CURRENT_SOURCE_DIR}" "${_source}")
		string(REPLACE "\\" "/" _display "${_display}")

		set(_output "${CMAKE_CURRENT_BINARY_DIR}/Shaders/${_name}.glsl.h")

		add_custom_command(
			OUTPUT "${_output}"
			COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${MAHO_SHADER_HEADER_TOOL}"
				"${_source}" "${_output}" "${_name}" "${_type}" "${_display}"
				"${MAHO_SHADER_CHUNK_BYTES}"
			DEPENDS "${_source}" "${MAHO_SHADER_HEADER_TOOL}"
			COMMENT "Embedding GLSL ${_display} -> Shaders/${_name}.glsl.h"
			VERBATIM)

		# Never a translation unit: the header only carries a `inline constexpr` definition.
		set_source_files_properties("${_output}" PROPERTIES
			GENERATED TRUE
			HEADER_FILE_ONLY TRUE)

		list(APPEND _outputs "${_output}")
	endforeach()

	target_sources(${ARG_TARGET} PRIVATE ${_outputs})

	# `#include "Shaders/<VarName>.glsl.h"` must resolve unchanged from the plugin's own sources.
	_maho_embed_shaders_append_include_directory(${ARG_TARGET} "${CMAKE_CURRENT_BINARY_DIR}" PRIVATE)

	# ... and from every target that includes one of this plugin's `Public/` headers. Recorded now and
	# applied by the deferred flush, which runs after the whole directory scope (so `<t>.Interfaces`,
	# created by `maho_add_plugin`, provably exists) and de-duplicates, so several calls for one target
	# add the path once.
	set_property(GLOBAL APPEND PROPERTY "MAHO_SHADER_HEADER_DIRS_${ARG_TARGET}"
		"${CMAKE_CURRENT_BINARY_DIR}")

	# One ordering-only driver target per plugin (and the `.Interfaces` export) once every
	# `maho_embed_shaders` call for this directory has contributed its outputs.
	#
	# `cmake_language(DEFER CALL ...)` expands its arguments when the deferred call RUNS, at the end of
	# the directory scope -- at which point the function-local `${ARG_TARGET}` no longer exists. Passing
	# it directly schedules a flush for the EMPTY target name, which then returns immediately: the driver
	# target is never created and nothing is ever exported. The `EVAL CODE` wrapper evaluates the
	# deferred command line now (baking the target name in) and the `[==[...]==]` quoting keeps it
	# literal when the deferred call executes.
	get_property(_queued GLOBAL PROPERTY "MAHO_SHADER_HEADERS_${ARG_TARGET}")
	if(NOT _queued)
		cmake_language(EVAL CODE
			"cmake_language(DEFER CALL _maho_embed_shaders_flush [==[${ARG_TARGET}]==])")
	endif()
	set_property(GLOBAL APPEND PROPERTY "MAHO_SHADER_HEADERS_${ARG_TARGET}" ${_outputs})
	set_property(GLOBAL APPEND PROPERTY MAHO_SHADER_HEADER_TARGETS "${ARG_TARGET}")

	list(LENGTH _outputs _count)
	message(STATUS
		"[Maho] maho_embed_shaders(${ARG_TARGET}): ${_count} .glsl -> "
		"${CMAKE_CURRENT_BINARY_DIR}/Shaders (${_type})")
endfunction()

# ── Cross-plugin generation ordering ───────────────────────────────────────────────────────────
#
# The include path alone is not enough. A generated header is consumed through another plugin's
# `Public/` header, but a consumer links only `<t>.Interfaces` -- a header-only INTERFACE library with
# no build step -- so nothing orders "generate `Shaders/KX.glsl.h`" before "compile the TU that includes
# it". On a tree where the header does not exist yet (a fresh build directory, or any configure after
# the `.glsl`/this module changed) the consumer fails with C1083 in a project that does not mention
# shaders at all, which is exactly the failure this module exists to prevent.
#
# `add_dependencies(<consumer> MahoShaderHeaders_<t>)` closes the gap: the driver target carries the
# `add_custom_command`s for that plugin's headers (CMake emits them as CustomBuild rules in the driver
# project), so every consumer builds them first, in every generator.
#
# It cannot be done inside `maho_embed_shaders`: when StreamingCore is configured, GPUDriven -- a
# consumer further down `Plugins/CMakeLists.txt` -- does not exist yet. This file is included from the
# top-level `CMakeLists.txt` *before* any `add_subdirectory`, so a deferred call registered HERE runs
# once the root directory scope ends, i.e. after every plugin, project and sample target exists.

function(_maho_shader_headers_collect_targets out directory)
	set(_targets "")
	get_property(_local DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
	if(_local)
		list(APPEND _targets ${_local})
	endif()
	get_property(_children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
	foreach(_child IN LISTS _children)
		_maho_shader_headers_collect_targets(_nested "${_child}")
		if(_nested)
			list(APPEND _targets ${_nested})
		endif()
	endforeach()
	set(${out} "${_targets}" PARENT_SCOPE)
endfunction()

function(_maho_shader_headers_finalize)
	get_property(_producers GLOBAL PROPERTY MAHO_SHADER_HEADER_TARGETS)
	if(NOT _producers)
		return()
	endif()
	list(REMOVE_DUPLICATES _producers)

	_maho_shader_headers_collect_targets(_all "${CMAKE_SOURCE_DIR}")

	foreach(_producer IN LISTS _producers)
		set(_driver "MahoShaderHeaders_${_producer}")
		if(NOT TARGET ${_driver})
			continue()
		endif()

		# A consumer reaches the shader either through the header-only target (the normal case) or, for
		# a sample that links the plugin itself, through the plugin target.
		set(_providers "")
		foreach(_candidate "${_producer}.Interfaces" "${_producer}")
			if(TARGET ${_candidate})
				list(APPEND _providers "${_candidate}")
			endif()
		endforeach()

		foreach(_consumer IN LISTS _all)
			if(_consumer STREQUAL _producer)
				continue()
			endif()
			get_target_property(_type ${_consumer} TYPE)
			if(_type STREQUAL "INTERFACE_LIBRARY" OR _type STREQUAL "UTILITY")
				continue()
			endif()
			get_target_property(_links ${_consumer} LINK_LIBRARIES)
			if(NOT _links)
				continue()
			endif()
			foreach(_provider IN LISTS _providers)
				if(_provider IN_LIST _links)
					add_dependencies(${_consumer} ${_driver})
					break()
				endif()
			endforeach()
		endforeach()
	endforeach()
endfunction()

cmake_language(DEFER CALL _maho_shader_headers_finalize)
