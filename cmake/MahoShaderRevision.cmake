# ── The deterministic build-time shader revision (`MAHO_SHADER_REVISION`, M4-1) ───────────────────
#
# THE problem this module solves, in one sentence: a `ShaderLibrary.bin` is a cache of SPIR-V keyed by
# content, and a shipped process must REFUSE a library that was baked from other sources -- so the whole
# tree needs ONE number that changes exactly when something that can change a compiled program changes.
#
# `KShaderRevision` is that number. It is computed ONCE, here, at configure time, from the BYTES of:
#
#   - every `.glsl` and every `.block` under `Plugins/`, `Projects/` and `Samples/` (the shader text and
#     the parameter-block declarations that are spliced into it);
#   - every `.h` / `.cpp` under `Plugins/Rendering/ShaderProgramCompiler/Private/` and
#     `Plugins/Rendering/MaterialCompiler/Private/` -- the two modules whose own source decides how a
#     program is assembled, keyed and emitted. A change there can change every compiled program without
#     touching a single `.glsl`, which is exactly the class of drift a shader-only digest would miss.
#
# The digest (frozen; see the tool's docstring for the byte-exact recipe):
#
#   SHA-256( for each source file, strictly ASCENDING by POSIX relative path:
#                <relative path> NUL <LF-normalised bytes> NUL
#            | "Maho.ShaderRevision/1" )
#
# and `KShaderRevision` is the FIRST 8 bytes of that digest read as a big-endian unsigned 64-bit integer
# (so it is endian-independent and identical on every machine). Two products are written, from the SAME
# digest, so they cannot disagree:
#
#   1. `${CMAKE_BINARY_DIR}/Generated/ShaderRevision/ShaderRevision.generated.h`
#        `namespace Maho { inline constexpr std::uint64_t KShaderRevision; ... }`, exposed to every
#        target that links `ShaderProgram.Interfaces` (see `Plugins/Rendering/ShaderProgram/CMakeLists.txt`), so a
#        Runtime module, a tool and a test all `#include <ShaderRevision.generated.h>` with no extra
#        `-I` entry of their own.
#   2. `${CMAKE_BINARY_DIR}/Generated/MahoShaderRevision.txt`
#        ONE line: 16 lower-case hex digits + `\n`. This is what `MahoShaderCook --revision-file=` reads
#        and what `ship_pipeline.mjs` audits the shipped library against.
#
# WHY A DIGEST AND NOT A COUNTER / TIMESTAMP / GIT HASH:
#   - a counter needs a human to remember to bump it (and then to be right about WHICH change needs it);
#   - a timestamp makes two builds of one tree differ, i.e. it destroys the one property
#     "two cooks of the same sources produce byte-identical output" that `M4-2` exists to guarantee;
#   - a git hash changes for a `docs/` edit that cannot affect a shader, and is unavailable in an
#     exported source drop. The digest is a pure function of the bytes that CAN affect a shader.
#
# WHY THE SOURCES ARE NORMALISED (CRLF -> LF) BEFORE HASHING:
#   Git's `core.autocrlf` is a per-machine setting, so one checkout may hold CRLF shaders and another LF
#   ones. The compiled bytes are produced from whatever the file holds, but a *revision* that differed
#   between two checkouts of the same commit would make a library "incompatible" for no reason. LF
#   normalisation makes the number a property of the TEXT, which is what an author reasons about -- and a
#   checkout that really changes a shader's bytes still changes the LF-normalised bytes.
#
# WHY THE OUTPUTS ARE WRITTEN ONLY WHEN THEIR BYTES CHANGE:
#   The generated header is included by Runtime modules, tools and the acceptance suite. Rewriting it
#   with identical content bumps its mtime and recompiles every consumer -- on Windows, MSBuild will
#   happily rebuild a third of the tree because a configure touched one include. `_write_if_changed`
#   below makes an unrelated `CMakeLists.txt` edit cost nothing.
#
# ORDERING IN THE ROOT `CMakeLists.txt`:
#   `include(MahoShaderRevision)` runs BEFORE `add_subdirectory(Plugins)`, so the header already exists
#   when `Plugins/Rendering/ShaderProgram/CMakeLists.txt` exports its directory, and it is written during configure
#   (there is no build step to order against).
#
# EVOLUTION SLOT (deliberately reserved): the digest is domain-separated by `Maho.ShaderRevision/1`, so a
# future per-program revision can append a SECOND domain-separated block (`"Maho.ShaderRevision/1"` stays
# readable) and/or widen the digest without any consumer changing: the header is the only interface, and
# `MahoShaderRevision.txt` is the only file format. Nothing here needs to be re-derived to add it.
#
# WHAT THIS CANNOT SEE, SAID PLAINLY: a plugin's own `Private/<Owner>Shaders.h` carries the PART TABLES that
# decide how a program is assembled, and those files -- like the `*ShaderCatalog.cpp` translation units --
# are NOT in the digest (the scope above is the two COMPILER modules' `Private/`, which is where the
# assembler, the key formula and the material emitter live). Moving a part in `WaterShaders.h` therefore
# changes the assembled GLSL without changing `KShaderRevision`. That is sound for the shipping loop this
# milestone builds -- `ship_pipeline.mjs` always cooks with the binaries it just built, so the library and
# the sources are from one tree by construction -- and it is exactly why the per-program revision slot above
# exists. Closing it properly (digest the part tables too, or fold each program's own assembly digest into
# its catalog row) is a per-program revision, not a wider glob: a glob would also re-stamp the whole library
# for a comment edit in a header no program reads.
#
# Contract: `docs/MAHO_M4_M5_COOK_AND_SHIP_PLAN.md` §一 M4-1 and
# `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §4.2 / G6.

include_guard(GLOBAL)

# ── Interpreter ────────────────────────────────────────────────────────────────────────────────
#
# The same cache entry the other generators use (`MAHO_SHADER_HEADER_TOOL` / `MahoLayoutInvariants`), so a
# machine that configured any of them needs no second configuration. A missing interpreter is a
# FATAL_ERROR: `KShaderRevision` has no fallback value, and a build that silently skipped the digest would
# fail later with "the file <ShaderRevision.generated.h> cannot be found" from an unrelated target.
if(NOT MAHO_PYTHON_EXECUTABLE)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(Python3_Interpreter_FOUND)
		set(MAHO_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH
			"Python 3 interpreter used by the Maho build-time generators (empty = auto-detect)" FORCE)
	endif()
endif()
if(NOT MAHO_PYTHON_EXECUTABLE OR NOT EXISTS "${MAHO_PYTHON_EXECUTABLE}")
	message(FATAL_ERROR
		"maho_shader_revision needs a Python 3 interpreter (none found on PATH and "
		"MAHO_PYTHON_EXECUTABLE is unset) -- it computes the deterministic KShaderRevision that every "
		"ShaderLibrary.bin is stamped with. Install Python 3 or configure with "
		"-DMAHO_PYTHON_EXECUTABLE=<path to python.exe>.")
endif()

# ── The tool itself ───────────────────────────────────────────────────────────────────────────────
#
# Written into the BUILD tree (never the source tree) whenever this module is included, so the repository
# owns no generated artefact and the recipe below stays readable right here.
set(MAHO_SHADER_REVISION_TOOL "${CMAKE_BINARY_DIR}/CMakeFiles/MahoShaderRevision.py")
set(_maho_shader_revision_tool_source [==[
#!/usr/bin/env python3
r"""The deterministic SHADER REVISION of one Maho source tree (M4-1).

Usage:
    MahoShaderRevision.py --root <repository> --manifest <file>
                          --out-header <ShaderRevision.generated.h>
                          --out-revision <MahoShaderRevision.txt>

`--manifest` holds one repository-relative path per line (blank lines and lines starting with `#` are
ignored). CMake owns DISCOVERY (`file(GLOB_RECURSE)` over the layers and modules this digest must cover);
this tool owns the BYTE-EXACT recipe, so there is exactly one place that decides what the revision of a
tree IS.

THE RECIPE (frozen by the domain string; changing it is a new domain, never a silent edit):

    stream = b""
    for path in sorted(files):                     # strictly ascending POSIX relative path
        stream += path.encode("utf-8") + b"\x00"
        stream += lf_normalised(read_bytes(path))  + b"\x00"
    stream += b"Maho.ShaderRevision/1"
    KShaderRevision = int.from_bytes(sha256(stream).digest()[:8], "big")

Why each part is what it is:

  * the RELATIVE PATH is hashed, so renaming a shader (which changes every log line and the manifest, and
    can change which program owns it) is a revision change even when no byte of GLSL moved;
  * the NUL separators make the stream unambiguous: without them "ab" + "c" and "a" + "bc" would hash the
    same, and an author could rename a file to collide with another;
  * the bytes are LF-normalised, because Git's `core.autocrlf` is per-machine and a revision that
    differed between two checkouts of the SAME commit would make a perfectly good ShaderLibrary.bin look
    incompatible (see the CMake module's note);
  * the domain is hashed LAST and only once, so the digest is also a hash of the file LIST (an empty tree
    hashes the domain alone instead of hashing nothing at all);
  * the FIRST 8 bytes, big-endian, are the 64-bit value: endian-independent, and identical on every
    machine that has the same sources.

Both outputs are written ONLY when their bytes change. On Windows that matters: the generated header is
included by Runtime modules, so rewriting it with identical content would recompile them for nothing.

Exit codes: 0 = the revision was computed (and at most two files rewritten); 2 = a real error (a missing
manifest entry, a non-UTF-8 path, an unwritable output).
"""

import argparse
import hashlib
import os
import sys

# The domain separator of the recipe. A future revision scheme appends a SECOND, differently-named domain
# instead of editing this one, so a library baked by an old tool stays verifiable by an old consumer.
DOMAIN = b"Maho.ShaderRevision/1"

# `KShaderRevisionHex` is exactly this many lower-case hex digits (the `MahoShaderRevision.txt` line).
HEX_DIGITS = 16

BOM = b"\xef\xbb\xbf"

# The generated header, as ONE template. `@REVISION@` / `@HEX@` / `@SOURCE_COUNT@` are the three values the
# digest produces; nothing else in the file varies between two builds of one tree, so two configures of the
# same sources write BYTE-IDENTICAL headers (which is what `write_if_changed` relies on).
HEADER_TEMPLATE = """/// @file
/// @brief GENERATED by `cmake/MahoShaderRevision.cmake` -- DO NOT EDIT, and never check it in.
///
/// The deterministic SHADER REVISION of the source tree this build was configured from: the first 64 bits
/// (big-endian) of
///
///     SHA-256( for each source file, strictly ascending by POSIX relative path:
///                  <relative path> NUL <LF-normalised bytes> NUL
///              then the fixed domain "Maho.ShaderRevision/1" )
///
/// over every `.glsl` / `.block` under `Plugins/`, `Projects/` and `Samples/`, plus every `.h` / `.cpp`
/// under `Plugins/Rendering/ShaderProgramCompiler/Private/` and
/// `Plugins/Rendering/MaterialCompiler/Private/` -- the two modules whose own source decides how a program
/// is assembled, keyed and emitted. @SOURCE_COUNT@ source files are covered by this revision.
///
/// `KShaderRevision` is stamped into every `MHSL` (`ShaderLibrary.bin`) header, and
/// `IShaderProgramLibrary::LoadLibraryFromBytes` REFUSES a library baked for another revision -- which is
/// what makes "a shipped build never runs a shader compiled from other sources" a load-time fact instead
/// of a hope. `KShaderRevisionHex` is the same value as 16 lower-case hex digits, i.e. the single line of
/// `<build>/Generated/MahoShaderRevision.txt` and the `--revision-file=` input of `MahoShaderCook`.
#pragma once

#include <cstdint>
#include <string_view>

namespace Maho
{

/// @brief The deterministic shader revision of the sources this binary was built from.
///
/// A pure function of the bytes (see the formula above), so two machines that configured the same sources
/// compute the same number and a library cooked on one is loadable on the other.
inline constexpr std::uint64_t KShaderRevision = 0x@REVISION@ull;

/// @brief `KShaderRevision` as 16 lower-case hex digits (the `MahoShaderRevision.txt` spelling).
inline constexpr std::string_view KShaderRevisionHex = "@HEX@";

/// @brief How many source files the digest above covers (a diagnostic: it moves whenever the tree gains or
///        loses a shader, which is why it is printed next to the revision).
inline constexpr std::uint32_t KShaderRevisionSourceCount = @SOURCE_COUNT@u;

} // namespace Maho
"""


def force_utf8_standard_streams():
    """Speak UTF-8 on both pipes whatever the console code page is (R10: the tree is UTF-8)."""
    for stream in (sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            try:
                reconfigure(encoding="utf-8", errors="replace")
            except (ValueError, OSError):
                pass


def fail(message):
    sys.stderr.write("[maho_shader_revision] error: %s\n" % message)
    raise SystemExit(2)


def read_manifest(path):
    """The manifest as POSIX relative paths (BOM stripped, `\\` normalised, comments skipped)."""
    if not os.path.isfile(path):
        fail("the file list '%s' does not exist (the CMake module writes it during configure)" % path)
    with open(path, "rb") as handle:
        raw = handle.read()
    if raw.startswith(BOM):
        raw = raw[3:]
    entries = []
    for line in raw.decode("utf-8").replace("\r\n", "\n").split("\n"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line.replace("\\", "/"))
    return entries


def normalised_bytes(root, relative):
    """The file's bytes with a UTF-8 BOM dropped and EVERY line ending normalised to a single LF."""
    absolute = os.path.join(root, relative.replace("/", os.sep))
    try:
        with open(absolute, "rb") as handle:
            raw = handle.read()
    except OSError as error:
        fail("cannot read '%s' (%s)" % (relative, error))
    if raw.startswith(BOM):
        raw = raw[3:]
    # CRLF first, then a lone CR: `\r\r\n` would otherwise leave a stray `\r` behind.
    return raw.replace(b"\r\n", b"\n").replace(b"\r", b"\n")


def write_if_changed(path, payload):
    """Writes `payload` atomically, and only when the bytes differ. Returns whether it wrote."""
    if os.path.isfile(path):
        try:
            with open(path, "rb") as handle:
                if handle.read() == payload:
                    return False
        except OSError:
            pass
    directory = os.path.dirname(path)
    if directory:
        os.makedirs(directory, exist_ok=True)
    temporary = path + ".tmp"
    with open(temporary, "wb") as handle:
        handle.write(payload)
    os.replace(temporary, path)
    return True


def render_header(revision, hex_text, source_count):
    """The generated header, byte for byte (LF only, ASCII only, no BOM -- R10)."""
    return (HEADER_TEMPLATE
            .replace("@SOURCE_COUNT@", "%d" % source_count)
            .replace("@REVISION@", "%016x" % revision)
            .replace("@HEX@", hex_text)
            .encode("ascii"))


def main(argv):
    parser = argparse.ArgumentParser(description="Compute the deterministic Maho shader revision.")
    parser.add_argument("--root", required=True, help="repository root the manifest paths are relative to")
    parser.add_argument("--manifest", required=True, help="one repository-relative path per line")
    parser.add_argument("--out-header", required=True, help="the generated ShaderRevision.generated.h")
    parser.add_argument("--out-revision", required=True, help="the single-line 16-hex revision file")
    arguments = parser.parse_args(argv[1:])
    force_utf8_standard_streams()

    entries = sorted(read_manifest(arguments.manifest))
    if not entries:
        fail("the manifest names no source file, so the revision would be the digest of nothing -- the "
             "CMake module's discovery is broken")
    for previous, current in zip(entries, entries[1:]):
        if current == previous:
            fail("the manifest names '%s' twice (paths must be unique)" % current)

    hasher = hashlib.sha256()
    for relative in entries:
        hasher.update(relative.encode("utf-8"))
        hasher.update(b"\x00")
        hasher.update(normalised_bytes(arguments.root, relative))
        hasher.update(b"\x00")
    hasher.update(DOMAIN)

    digest = hasher.digest()
    revision = int.from_bytes(digest[:8], "big")
    hex_text = "%0*x" % (HEX_DIGITS, revision)

    wrote_header = write_if_changed(arguments.out_header,
                                    render_header(revision, hex_text, len(entries)))
    wrote_revision = write_if_changed(arguments.out_revision, (hex_text + "\n").encode("ascii"))

    sys.stdout.write("ShaderRevision: %s (%d source files%s)\n"
                     % (hex_text, len(entries),
                        "" if (wrote_header or wrote_revision) else ", up to date"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))]==])

# `file(WRITE)` stores `\n` as CRLF on Windows, so the bytes read back are never identical to the literal
# above even when nothing changed; comparing with `\r\n` folded to `\n` keeps the tool from being rewritten
# on every configure (which would bump its mtime and, through it, every dependent custom command).
function(_maho_shader_revision_write_if_changed path text)
	set(_existing "")
	if(EXISTS "${path}")
		file(READ "${path}" _existing)
		string(REPLACE "\r\n" "\n" _existing "${_existing}")
	endif()
	string(REPLACE "\r\n" "\n" _candidate "${text}")
	if(NOT "${_existing}" STREQUAL "${_candidate}")
		file(WRITE "${path}" "${text}")
	endif()
endfunction()

_maho_shader_revision_write_if_changed("${MAHO_SHADER_REVISION_TOOL}"
	"${_maho_shader_revision_tool_source}")

# ── Discovery ─────────────────────────────────────────────────────────────────────────────────
#
# The scope is EXACTLY "the bytes that can change a compiled program", and it is spelled as three layers
# plus two module directories rather than as one recursive glob with exclusions: naming the layers means a
# new build directory or a new `Saved/` artefact cannot silently widen or narrow the digest.
set(_maho_shader_revision_roots "")
foreach(_root IN ITEMS Plugins Projects Samples)
	if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/${_root}")
		list(APPEND _maho_shader_revision_roots "${_root}")
	endif()
endforeach()
if(NOT _maho_shader_revision_roots)
	message(FATAL_ERROR
		"maho_shader_revision: none of the source layers (Plugins, Projects, Samples) exists under "
		"'${CMAKE_SOURCE_DIR}' -- the module is included from the wrong directory.")
endif()

set(_maho_shader_revision_sources "")
foreach(_root IN LISTS _maho_shader_revision_roots)
	# `CONFIGURE_DEPENDS` is load-bearing here (unlike the layout-invariant gates, which are re-checked at
	# the next configure anyway): a NEW `.glsl` must enter the digest on the very next build, or a tree that
	# gained a shader would keep stamping libraries with the old revision and a shipped process would happily
	# load a library that does not describe its sources. The cost is a directory listing per build, which
	# `maho_embed_shaders` already pays for the same directories.
	file(GLOB_RECURSE _found CONFIGURE_DEPENDS RELATIVE "${CMAKE_SOURCE_DIR}"
		"${CMAKE_SOURCE_DIR}/${_root}/*.glsl"
		"${CMAKE_SOURCE_DIR}/${_root}/*.block")
	list(APPEND _maho_shader_revision_sources ${_found})
endforeach()

# The two `TYPE Compiler` modules whose PRIVATE source assembles / keys / emits a program. Their headers
# and translation units are part of the revision because a change there changes every compiled module
# without touching a shader -- `MaterialGlslEmitter.cpp` alone can rewrite every material pass.
foreach(_module IN ITEMS ShaderProgramCompiler MaterialCompiler)
	foreach(_extension IN ITEMS h cpp)
		file(GLOB_RECURSE _found CONFIGURE_DEPENDS RELATIVE "${CMAKE_SOURCE_DIR}"
			"${CMAKE_SOURCE_DIR}/Plugins/Rendering/${_module}/Private/*.${_extension}")
		list(APPEND _maho_shader_revision_sources ${_found})
	endforeach()
endforeach()

if(NOT _maho_shader_revision_sources)
	message(FATAL_ERROR
		"maho_shader_revision: the GLOB found no shader / compiler source under "
		"${_maho_shader_revision_roots} plus the two compiler modules, so KShaderRevision would be the "
		"digest of nothing.")
endif()

# Strictly ascending POSIX relative paths -- the order the digest is defined over. `file(GLOB_RECURSE
# RELATIVE)` already yields `/` separators on every host, and `list(SORT)` is the byte order Python's
# `sorted()` applies to the same strings.
list(SORT _maho_shader_revision_sources)
list(REMOVE_DUPLICATES _maho_shader_revision_sources)

set(_maho_shader_revision_work "${CMAKE_BINARY_DIR}/MahoShaderRevision")
file(MAKE_DIRECTORY "${_maho_shader_revision_work}")
string(REPLACE ";" "\n" _maho_shader_revision_manifest_text "${_maho_shader_revision_sources}")
_maho_shader_revision_write_if_changed("${_maho_shader_revision_work}/sources.txt"
	"${_maho_shader_revision_manifest_text}\n")

# ── The two products, from ONE digest ─────────────────────────────────────────────────────────
#
# `MAHO_SHADER_REVISION_INCLUDE_DIR` is a CACHE INTERNAL variable (not a plain one) because
# `Plugins/Rendering/ShaderProgram/CMakeLists.txt` -- a DIFFERENT directory scope -- exports it through
# `ShaderProgram.Interfaces`. A normal variable would end at this file's scope and that consumer would see
# nothing.
set(MAHO_SHADER_REVISION_INCLUDE_DIR "${CMAKE_BINARY_DIR}/Generated/ShaderRevision" CACHE INTERNAL
	"The directory holding the generated ShaderRevision.generated.h" FORCE)
set(_maho_shader_revision_header
	"${MAHO_SHADER_REVISION_INCLUDE_DIR}/ShaderRevision.generated.h")
set(_maho_shader_revision_file "${CMAKE_BINARY_DIR}/Generated/MahoShaderRevision.txt")
file(MAKE_DIRECTORY "${MAHO_SHADER_REVISION_INCLUDE_DIR}")

execute_process(
	COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${MAHO_SHADER_REVISION_TOOL}"
		--root "${CMAKE_SOURCE_DIR}"
		--manifest "${_maho_shader_revision_work}/sources.txt"
		--out-header "${_maho_shader_revision_header}"
		--out-revision "${_maho_shader_revision_file}"
	WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
	RESULT_VARIABLE _maho_shader_revision_result
	OUTPUT_VARIABLE _maho_shader_revision_stdout
	ERROR_VARIABLE _maho_shader_revision_stderr)

if(NOT "${_maho_shader_revision_result}" STREQUAL "0")
	string(REPLACE "\r\n" "\n" _maho_shader_revision_stderr "${_maho_shader_revision_stderr}")
	string(STRIP "${_maho_shader_revision_stderr}" _maho_shader_revision_stderr)
	message(FATAL_ERROR
		"maho_shader_revision: the shader revision could not be computed.\n\n"
		"${_maho_shader_revision_stderr}\n\n"
		"Every build stamps `KShaderRevision` into each ShaderLibrary.bin and each process refuses a "
		"library baked for another revision, so a build without it cannot be shipped or cooked.")
endif()

# The tool's ONE status line: `[Maho] ShaderRevision: <16-hex> (<N> source files)`.
string(REPLACE "\r\n" "\n" _maho_shader_revision_stdout "${_maho_shader_revision_stdout}")
string(STRIP "${_maho_shader_revision_stdout}" _maho_shader_revision_stdout)
if(_maho_shader_revision_stdout)
	message(STATUS "[Maho] ${_maho_shader_revision_stdout}")
endif()

# The 16-hex spelling, for a caller that wants to print / compare it without reading the file.
if(EXISTS "${_maho_shader_revision_file}")
	file(READ "${_maho_shader_revision_file}" _maho_shader_revision_hex)
	string(STRIP "${_maho_shader_revision_hex}" _maho_shader_revision_hex)
	set(MAHO_SHADER_REVISION_HEX "${_maho_shader_revision_hex}" CACHE INTERNAL
		"The deterministic shader revision of this tree, as 16 lower-case hex digits" FORCE)
else()
	message(FATAL_ERROR
		"maho_shader_revision: the tool reported success but '${_maho_shader_revision_file}' does not "
		"exist -- a build would then have no revision to stamp.")
endif()

unset(_maho_shader_revision_roots)
unset(_maho_shader_revision_sources)
unset(_maho_shader_revision_manifest_text)
unset(_maho_shader_revision_stdout)
unset(_maho_shader_revision_stderr)
unset(_maho_shader_revision_result)
unset(_maho_shader_revision_hex)
unset(_root)
unset(_module)
unset(_extension)
unset(_found)