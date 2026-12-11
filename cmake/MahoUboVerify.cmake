# ── Build-time SPIR-V offset gate (`maho_verify_shader_layout`) ────────────────────────────────
#
# The FOURTH and last build-time step of the GPU-parameter pipeline, and the only one that checks the
# GPU half against something OUTSIDE this repository:
#
#     (1) SOURCE   `Shaders/Blocks/<Name>.block`     -- the ONE declaration of a block (form, layout,
#                                                       binding, fields, records);
#     (2) BUILD    `maho_generate_ubo_layout(...)`   -- `cmake/MahoUboLayout.cmake`: ONE std140/std430
#                                                       pass emits BOTH the C++ constants
#                                                       (`K<Prefix>Offset_<Field>` ...) and the GLSL
#                                                       text (`K<Prefix>BlockGlsl`, every member
#                                                       `layout(offset = N)`);
#     (3) COMPILE  `static_assert(offsetof(...))`    -- the C++ mirror of the block is pinned to those
#                                                       constants, so a reordering of the `.block`
#                                                       recompiles into a hard error;
#     (4) BUILD    `maho_verify_shader_layout`       -- THIS FILE: hands that same generated GLSL
#                                                       declaration to `glslangValidator`, reads the
#                                                       `OpMemberDecorate ... Offset` / `ArrayStride`
#                                                       / `MatrixStride` the GLSL compiler produced
#                                                       and compares them, field by field and record
#                                                       by record, with the generated constants. A
#                                                       disagreement FAILS THE BUILD.
#
# WHY STEP (4) EXISTS -- the ONE hole steps (2) and (3) cannot close:
#   Step (2) makes CPU and GPU agree by construction, and step (3) proves the C++ side really has the
#   generated numbers. Both are blind to a wrong LAYOUT RULE: if the std140/std430 arithmetic itself is
#   wrong, the constants and the `layout(offset = N)` in the GLSL inherit the SAME wrong number, every
#   `static_assert` still passes, and the build is green -- while the driver, which implements GLSL 4.50
#   §7.6.2.2 / §7.6.2.3, lays the block out differently. That is the failure class that already cost this
#   project three incidents (`MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md` §1), and `uLod` being written at 208
#   but read at 192 is exactly what it looks like. No C++ construct can catch it, because the C++ side
#   contains no second copy of the rule. A GLSL compiler can: it re-derives every offset, array stride and
#   matrix stride from the specification, and steps (2)/(3) never ask it.
#   The reference toolchain's own front end is therefore the authority this gate measures against -- the
#   same `glslangValidator` a human runs by hand when adding a block, only automatic and unfakeable.
#
# NO CALL SITE PER PLUGIN, ON PURPOSE:
#   The two other generators are called from each plugin's `CMakeLists.txt` because they produce
#   per-plugin outputs. This gate has no new output to declare and nothing to add per block: it verifies
#   the ones that already exist. So it derives its work from the generator's own registry --
#   `maho_generate_ubo_layout` appends every producer to `MAHO_UBO_LAYOUT_TARGETS` and rides each `.block`
#   and each `<Name>.generated.h` on the plugin target's SOURCES -- and wires itself up in a deferred pass
#   at the end of the ROOT directory scope (the only moment at which every target of the tree, including
#   the samples, exists). A per-plugin call site would be a second place to forget on the next plugin.
#
# WHAT IT BUILDS, PER PRODUCER TARGET `<t>`:
#   * `${CMAKE_BINARY_DIR}/MahoUboVerify/<t>/blocks.txt` -- a manifest of `<block>\t<header>\t<display>`
#     triples, rewritten only when its content changes (a rewrite would only dirty the stamp below and
#     re-run the gate on an unrelated `CMakeLists.txt` edit);
#   * one `add_custom_command(OUTPUT ...)` that runs `MahoUboVerify.py` over that manifest and writes
#     `<t>/verify.stamp` ONLY when every block matched -- the stamp is the build system's failure signal,
#     so a mismatch stops the build instead of printing a warning nobody reads;
#   * the `MahoUboVerify_<t>` driver target the roadmap names, ordered after `MahoUboLayouts_<t>` (the
#     headers must exist before they can be verified) and depended on by `<t>`, so the gate runs as part
#     of a normal build of that plugin -- and therefore of every preset, of `ALL_BUILD`, and of any sample
#     that links it.
#   The probes (`<t>/<Name>.frag`) and the modules they compile to (`<t>/<Name>.spv`) stay in the build
#   tree on purpose: when a gate fires they are the evidence, and when nothing fires they cost nothing.
#
# THE PROBE, AND WHY ITS `layout(offset = N)` QUALIFIERS ARE STRIPPED:
#   One minimal fragment shader per block -- `#version 450`, the macros the declaration uses, the
#   definitions of any `external` record (the host shader owns those; the `.block` owns their layout, and
#   glslang needs a definition to lay one out), the generated declaration itself, and an empty `main`.
#   The generator writes an explicit `layout(offset = N)` on every member, so a probe that kept them
#   would only prove "the compiler stores the number it was told" -- circular. Removing them is what
#   turns the compiler into an independent judge: it must reach the same offsets from the std140/std430
#   rule alone. `ArrayStride` and `MatrixStride` are never emitted by the generator into the GLSL at all,
#   so those two were always the compiler's own answer (`vec3[]` striding 16 in std430, `mat2[]` 32 vs 16,
#   a std430 record being as small as 4 B -- the exact details that were hand-checked with the same tool
#   while the std430 table was written). A declaration that names a type GLSL only exposes behind an
#   extension (the visibility buffer's 64-bit `uint64_t` word) also gets that extension in the probe's
#   prologue: the host shader declares it above the splice point, and a gate that reported "undeclared
#   identifier" for a `#extension` would be reporting its own omission.
#
# WHAT THE GATE CANNOT CATCH, AND WHY NOTHING IS LOST:
#   It cannot catch a `.block` whose field ORDER changed AND whose header was regenerated before the gate
#   ran: both halves then inherit the new offsets by construction and the GPU agrees with them. That case
#   belongs to step (3) -- the C++ mirror's `static_assert(offsetof(...) == K...Offset_X)` stops the build
#   in the translation unit that includes the block. What step (4) adds is the case NO C++ check can see:
#   a wrong RULE, where CPU and GPU agree with each other and disagree with the driver.
#
# A MISSING TOOL IS NOT A BUILD FAILURE, A MISMATCH IS:
#   `glslangValidator` is part of the Vulkan SDK, not of this repository. When it cannot be found the gate
#   prints ONE `STATUS` line and is skipped -- a machine without the SDK still builds and still has steps
#   (1)-(3). Once it IS found, every block of the build is verified: an unavailable checker is
#   an environment problem, a disagreement is a correctness problem, and only the second one may stop a
#   build. Override the path with `-DMAHO_GLSLANG_VALIDATOR=<path to glslangValidator>`.
#
# OPTIONS:
#   MAHO_VERIFY_SHADER_LAYOUT (default ON)   OFF removes the gate from the build graph completely: no
#                                            command, no driver target, no manifest, no probes.
#   MAHO_GLSLANG_VALIDATOR     (default "")  empty = auto-detect (`PATH`, then `$ENV{VULKAN_SDK}/Bin`).
#
# Usage: nothing to call.
#   include(MahoUboVerify)                   # once, from the root CMakeLists.txt, AFTER MahoUboLayout
#
# The `.block` grammar, the std140/std430 table and the emission format all belong to
# `cmake/MahoUboLayout.cmake`; this file adds no second parser and no second layout rule -- it imports the
# generator's own `parse` / `layout` / `element_metrics` / `glsl_text` / `header_text` / `struct_glsl_lines`
# from the copy the build already wrote into the build tree (`${CMAKE_BINARY_DIR}/CMakeFiles/
# MahoUboLayout.py`). That is what keeps "std140/std430 is implemented ONCE" true while a second
# implementation is checking it.

include_guard(GLOBAL)

option(MAHO_VERIFY_SHADER_LAYOUT
	"Verify every generated GPU parameter block against the offsets/strides glslangValidator derives"
	ON)

if(NOT MAHO_VERIFY_SHADER_LAYOUT)
	message(STATUS "[Maho] shader-layout gate: disabled (MAHO_VERIFY_SHADER_LAYOUT=OFF)")
	return()
endif()

# ── The GLSL compiler ──────────────────────────────────────────────────────────────────────────
#
# `glslangValidator` is the authority this gate measures against, and it is NOT assumed to exist:
# `PATH` first (some distributions install it there), then the Vulkan SDK's `Bin` directory -- the
# generic variable, never a hard-coded install path (R11: no machine-specific path in a repo file).
set(MAHO_GLSLANG_VALIDATOR "" CACHE FILEPATH
	"glslangValidator used by the build-time SPIR-V layout gate (empty = auto-detect)")

if(NOT MAHO_GLSLANG_VALIDATOR)
	find_program(_MAHO_GLSLANG_VALIDATOR_ON_PATH NAMES glslangValidator glslangValidator.exe NO_CACHE)
	if(_MAHO_GLSLANG_VALIDATOR_ON_PATH)
		set(_maho_glslang_candidate "${_MAHO_GLSLANG_VALIDATOR_ON_PATH}")
	elseif(DEFINED ENV{VULKAN_SDK})
		set(_maho_glslang_candidate "$ENV{VULKAN_SDK}/Bin/glslangValidator.exe")
		if(NOT EXISTS "${_maho_glslang_candidate}")
			set(_maho_glslang_candidate "$ENV{VULKAN_SDK}/bin/glslangValidator")
		endif()
	else()
		set(_maho_glslang_candidate "")
	endif()
	if(_maho_glslang_candidate AND EXISTS "${_maho_glslang_candidate}")
		set(MAHO_GLSLANG_VALIDATOR "${_maho_glslang_candidate}" CACHE FILEPATH
			"glslangValidator used by the build-time SPIR-V layout gate (empty = auto-detect)" FORCE)
	endif()
	unset(_MAHO_GLSLANG_VALIDATOR_ON_PATH)
	unset(_maho_glslang_candidate)
endif()

if(NOT MAHO_GLSLANG_VALIDATOR OR NOT EXISTS "${MAHO_GLSLANG_VALIDATOR}")
	if(MAHO_GLSLANG_VALIDATOR)
		message(STATUS
			"[Maho] shader-layout gate: glslangValidator not found at "
			"'${MAHO_GLSLANG_VALIDATOR}' -- the SPIR-V offset gate is SKIPPED.")
	else()
		message(STATUS
			"[Maho] shader-layout gate: glslangValidator not found (PATH, VULKAN_SDK) -- the SPIR-V "
			"offset gate is SKIPPED. Configure with -DMAHO_GLSLANG_VALIDATOR=<path> to enable it.")
	endif()
	return()
endif()

# ── Interpreter ───────────────────────────────────────────────────────────────────────────────
#
# The same cache entry both other generators use, so a machine that configured either of them needs no
# second configuration. Resolved here only so that a tree WITHOUT an interpreter still configures: the
# gate is a checker, and a checker that cannot run must never be the reason a build stops.
if(NOT MAHO_PYTHON_EXECUTABLE)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(Python3_Interpreter_FOUND)
		set(MAHO_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH
			"Python 3 interpreter used by the Maho build-time generators (empty = auto-detect)" FORCE)
	endif()
endif()
if(NOT MAHO_PYTHON_EXECUTABLE OR NOT EXISTS "${MAHO_PYTHON_EXECUTABLE}")
	message(STATUS
		"[Maho] shader-layout gate: no Python 3 interpreter (MAHO_PYTHON_EXECUTABLE is unset) -- "
		"the SPIR-V offset gate is SKIPPED.")
	return()
endif()

# ── The verifier itself ────────────────────────────────────────────────────────────────────────
#
# Written into the build tree (never the source tree) whenever this module is included, exactly like the
# other two generators, so the build system can re-run it without the repository owning a generated
# artefact.
set(MAHO_UBO_VERIFY_TOOL "${CMAKE_BINARY_DIR}/CMakeFiles/MahoUboVerify.py")
set(_maho_ubo_verify_tool_source [==[
#!/usr/bin/env python3
"""Verify every generated GPU parameter block against the offsets and strides glslang derives.

Usage:
    MahoUboVerify.py --manifest <blocks.txt> --generator <MahoUboLayout.py>
                     --glslang <glslangValidator> --work <directory> --stamp <file>
                     [--label <target>] [--verbose]

The manifest holds one `<block path>\t<generated header path>\t<display path>` triple per line; blank
lines and `#` comments are ignored.

THE GAP THIS CLOSES
===================
`maho_generate_ubo_layout` emits BOTH halves of a block from ONE std140/std430 pass: the C++ constants
(`K<Prefix>Offset_<Field>` ...) and the GLSL declaration (every member carrying `layout(offset = N)`).
The C++ mirror is then pinned to those constants by `static_assert(offsetof(...) == K...Offset_X)`.
Both checks are blind to the one failure that matters most:

    if the layout RULE is wrong, the constants and the GLSL text inherit the SAME wrong number, every
    `static_assert` still passes and the build is green -- while the driver, which implements GLSL 4.50
    section 7.6.2.2 / 7.6.2.3, lays the block out differently. That is a silently shifted block at run
    time: the exact incident class (a field written at 208, read at 192) the single-source effort exists
    to remove.

Nothing in a C++ build can catch it, because the C++ side holds no independent copy of the rule. A GLSL
compiler can, because it re-derives every offset, array stride and matrix stride from the specification.
This tool is that compiler run over every block, at build time, with the build's own numbers as the
expected values.

WHAT IT DOES, PER BLOCK
=======================
 1. Re-parses the `.block` and re-runs the generator's OWN layout pass -- imported from
    `MahoUboLayout.py`, never re-implemented here, so the build keeps exactly one std140/std430
    implementation even though a second party is now checking it.
 2. Compares the generated header ON DISK with what that pass produces now: every constant and the
    `K<Prefix>BlockGlsl` text verbatim. A header left behind by a hand edit or by a skipped build step is
    a build failure here instead of a silent shift later.
 3. Writes a probe shader (`<work>/<Name>.frag`): `#version 450`, the macros the declaration uses, the
    definitions of any `external` record (the host shader owns those; the `.block` owns their layout, and
    a compiler needs a definition to lay one out), the shipped declaration with its
    `layout(offset = N)` qualifiers REMOVED, and an empty `main`. Removing them is what makes the check
    non-circular: the compiler must reach every offset from the rule alone.
 4. Runs `glslangValidator -V`, reads the decorations the compiler emitted
    (`OpMemberDecorate ... Offset`, `ArrayStride`, `MatrixStride`) and compares them, member by member
    and record by record, with the `K<Prefix>Offset_*` / `K<Prefix>Span_*` / `K<Prefix>Stride_*`
    constants the build ships.
 5. Writes the stamp file ONLY when every block matched, so a mismatch stops the build. The probes and
    the compiled modules stay next to it as the evidence.

WHAT IT DELIBERATELY DOES NOT DO
================================
It touches no device: the layout of a std140/std430 block is a compile-time fact and `glslangValidator`
is the reference front end, so no GPU (and no engine shader compiler) is involved. It also cannot catch
a `.block` whose field ORDER changed AND whose header was regenerated before the gate ran: CPU and GPU
then agree on the new offsets by construction, and that case belongs to the C++ mirror's `static_assert`.
What this gate adds is the only check that can see a wrong rule -- the GPU side's independent truth.
"""

import argparse
import importlib.util
import os
import re
import struct
import subprocess
import sys

# ── SPIR-V ─────────────────────────────────────────────────────────────────────────────────────
# A raw module is a 5-word header followed by `word0 = (word count << 16) | opcode` instructions. Only
# the handful of facts a block layout is made of are read here, so no external disassembler (and no
# second tool to install) is needed.
MAGIC = 0x07230203
SWAPPED_MAGIC = 0x03022307

OP_NAME = 5
OP_MEMBER_NAME = 6
OP_TYPE_MATRIX = 24
OP_TYPE_ARRAY = 28
OP_TYPE_RUNTIME_ARRAY = 29
OP_TYPE_STRUCT = 30
OP_CONSTANT = 43
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72

DECORATION_BLOCK = 2
DECORATION_BUFFER_BLOCK = 3
DECORATION_COL_MAJOR = 5
DECORATION_ARRAY_STRIDE = 6
DECORATION_MATRIX_STRIDE = 7
DECORATION_OFFSET = 35

# The generated header's constant declarations, the block-text extraction and the one qualifier this
# tool removes are the ONLY things it knows about the emission format; every number comes from the
# generator's own pass.
CONSTANT_LINE = re.compile(
    r"^inline constexpr std::uint32_t (K[A-Za-z0-9_]+) = ([0-9]+)u;$", re.MULTILINE)
RAW_STRING = re.compile(r'R"GLSL\((.*?)\)GLSL"', re.DOTALL)
OFFSET_QUALIFIER = re.compile(r"^([ \t]*)layout\(offset = [0-9]+\)[ \t]", re.MULTILINE)
DECLARED_MACRO = re.compile(r"\b(?:set|binding)\s*=\s*([A-Za-z_][A-Za-z0-9_]*)")
PROVENANCE = re.compile(
    r"^// GENERATED from (.*?) -- do not edit; edit the \.block instead\.$", re.MULTILINE)

# A `.block` may name a type that GLSL only exposes behind an extension (the 64-bit integers the
# visibility buffer stores). The host shader enables that extension ABOVE the splice point, so the probe
# must enable it too -- otherwise the gate would report a compilation error that is not a layout error.
# This table is about the PROBE's prologue, never about a layout: the sizes and alignments stay in the
# generator's own type table.
TYPE_EXTENSIONS = (
    (re.compile(r"\b(?:int8_t|uint8_t|[iu]8vec[234])\b"),
     "GL_EXT_shader_explicit_arithmetic_types_int8"),
    (re.compile(r"\b(?:int16_t|uint16_t|[iu]16vec[234])\b"),
     "GL_EXT_shader_explicit_arithmetic_types_int16"),
    (re.compile(r"\b(?:int64_t|uint64_t|[iu]64vec[234]|[iu]64mat[234])\b"),
     "GL_EXT_shader_explicit_arithmetic_types_int64"),
    (re.compile(r"\b(?:float16_t|f16vec[234]|f16mat[234])\b"),
     "GL_EXT_shader_explicit_arithmetic_types_float16"),
    (re.compile(r"\b(?:float64_t|double|dvec[234]|dmat[234])\b"), "GL_ARB_gpu_shader_fp64"),
)

# Any chunk limit reproduces the constant section byte for byte (it only cuts the GLSL literal), so the
# expected header is rebuilt at a fixed limit and compared field by field rather than byte by byte.
EXPECTED_CHUNK_BYTES = 8000


def fail(message):
    sys.stderr.write("[maho_ubo_verify] error: %s\n" % message)
    raise SystemExit(1)


def note(message):
    sys.stdout.write("[maho_ubo_verify] %s\n" % message)


def indented(text):
    return "\n".join("    " + line for line in text.rstrip("\n").split("\n"))


def read_bytes(path, display, what):
    try:
        with open(path, "rb") as handle:
            return handle.read()
    except OSError as error:
        fail("%s: cannot read the %s '%s' (%s)" % (display, what, path, error))


def decode(raw, display, what):
    if raw.startswith(b"\xef\xbb\xbf"):
        raw = raw[3:]
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as error:
        fail("%s: the %s is not valid UTF-8 (%s)" % (display, what, error))


def load_generator(path):
    """Import the ONE layout implementation this build already wrote into the build tree."""
    if not os.path.isfile(path):
        fail("the layout generator '%s' is missing; include cmake/MahoUboLayout.cmake BEFORE this "
             "module (it owns the only std140/std430 pass the build has, and this gate verifies that "
             "pass instead of writing a second one)" % path)
    specification = importlib.util.spec_from_file_location("maho_ubo_layout_generator", path)
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    required = ("parse", "layout", "glsl_text", "header_text", "element_metrics",
                "external_records", "struct_glsl_lines", "RUNTIME", "SCALAR_VECTOR",
                "MATRIX_COLUMNS")
    missing = [name for name in required if not hasattr(module, name)]
    if missing:
        fail("the layout generator '%s' no longer exposes %s; this gate reads a block's layout "
             "through that API on purpose (a second std140 implementation is exactly what the "
             "single-source rule forbids) -- extend the gate rather than duplicating the rule"
             % (path, ", ".join(missing)))
    return module


class Spirv(object):
    """The layout facts of one module, read straight out of the binary."""

    def __init__(self, data, display):
        if len(data) < 20:
            fail("%s: the compiled module is shorter than a SPIR-V header" % display)
        magic = struct.unpack_from("<I", data, 0)[0]
        if magic == MAGIC:
            self.order = "<"
        elif magic == SWAPPED_MAGIC:
            self.order = ">"
        else:
            fail("%s: glslangValidator produced no SPIR-V module (magic 0x%08x)" % (display, magic))
        count = (len(data) - 20) // 4
        self.words = struct.unpack_from("%s%dI" % (self.order, count), data, 20)
        self.names = {}
        self.member_names = {}
        self.type_decorations = {}
        self.member_decorations = {}
        self.structs = {}
        self.arrays = {}
        self.matrices = {}
        self.constants = {}
        self._read()

    def _read(self):
        index = 0
        total = len(self.words)
        while index < total:
            head = self.words[index]
            length = head >> 16
            if length == 0 or index + length > total:
                fail("the SPIR-V module is truncated (instruction at word %d claims %d words)"
                     % (index, length))
            self._instruction(head & 0xFFFF, self.words[index + 1:index + length])
            index += length

    def _instruction(self, opcode, operands):
        if not operands:
            return
        if opcode == OP_NAME:
            self.names[operands[0]] = self._string(operands[1:])
        elif opcode == OP_MEMBER_NAME:
            self.member_names.setdefault(operands[0], {})[operands[1]] = self._string(operands[2:])
        elif opcode == OP_TYPE_STRUCT:
            self.structs[operands[0]] = list(operands[1:])
        elif opcode == OP_TYPE_ARRAY:
            self.arrays[operands[0]] = (operands[1], operands[2])
        elif opcode == OP_TYPE_RUNTIME_ARRAY:
            self.arrays[operands[0]] = (operands[1], None)
        elif opcode == OP_TYPE_MATRIX:
            self.matrices[operands[0]] = (operands[1], operands[2])
        elif opcode == OP_CONSTANT and len(operands) >= 3:
            # A 32-bit integer constant: the only kind a std140/std430 array length can be.
            self.constants[operands[1]] = operands[2]
        elif opcode == OP_DECORATE and len(operands) >= 2:
            self.type_decorations.setdefault(operands[0], {})[operands[1]] = list(operands[2:])
        elif opcode == OP_MEMBER_DECORATE and len(operands) >= 3:
            (self.member_decorations.setdefault(operands[0], {})
             .setdefault(operands[1], {})[operands[2]]) = list(operands[3:])

    def _string(self, words):
        raw = b"".join(struct.pack(self.order + "I", word) for word in words)
        return raw.split(b"\x00")[0].decode("utf-8", "replace")

    def member_offset(self, struct_id, index):
        decorations = self.member_decorations.get(struct_id, {}).get(index, {})
        values = decorations.get(DECORATION_OFFSET)
        return values[0] if values else None

    def member_stride(self, struct_id, index, decoration):
        decorations = self.member_decorations.get(struct_id, {}).get(index, {})
        values = decorations.get(decoration)
        return values[0] if values else None

    def has_member_decoration(self, struct_id, index, decoration):
        # A decoration with no operand (`ColMajor`) is stored as an EMPTY list: presence is membership,
        # never "the first operand exists".
        return decoration in self.member_decorations.get(struct_id, {}).get(index, {})

    def array_stride(self, type_id):
        values = self.type_decorations.get(type_id, {}).get(DECORATION_ARRAY_STRIDE)
        return values[0] if values else None

    def array_of(self, type_id):
        return self.arrays.get(type_id)

    def matrix_of(self, type_id):
        return self.matrices.get(type_id)

    def block_structs(self):
        return [identifier for identifier, decorations in self.type_decorations.items()
                if DECORATION_BLOCK in decorations or DECORATION_BUFFER_BLOCK in decorations]


def strip_offsets(text):
    """Drop every `layout(offset = N)` qualifier, keeping the indentation (`-> (text, count)`)."""
    return OFFSET_QUALIFIER.subn(lambda match: match.group(1), text)


def required_extensions(text):
    """The `#extension` directives this declaration needs to compile at all."""
    return [name for pattern, name in TYPE_EXTENSIONS if pattern.search(text)]


def extract_block_glsl(header, prefix, display):
    marker = "inline constexpr const char* K%sBlockGlsl =" % prefix
    index = header.find(marker)
    if index < 0:
        fail("%s: the generated header declares no `K%sBlockGlsl`" % (display, prefix))
    return "".join(RAW_STRING.findall(header[index:]))


class BlockVerifier(object):
    """One block: the shipped constants/GLSL vs the layout a GLSL compiler derives from them."""

    def __init__(self, generator, block, structs, fields, constants, display, verbose):
        self.generator = generator
        self.block = block
        self.structs = structs
        self.fields = fields
        self.constants = constants
        self.prefix = block["cpp_prefix"]
        self.rule = block["layout"]
        self.display = display
        self.verbose = verbose
        self.problems = []
        self.rows = []
        self.stats = {"field offset": 0, "record offset": 0, "array stride": 0,
                      "matrix stride": 0}

    def problem(self, message):
        self.problems.append(message)

    def constant(self, suffix, infix, label):
        key = "K%s%s_%s" % (self.prefix, suffix, infix)
        if key not in self.constants:
            self.problem("%s: the generated header declares no `%s`" % (label, key))
            return None
        return self.constants[key]

    def record(self, message, verdict="MISMATCH"):
        self.problem(message)
        return verdict

    def compare(self, module, struct_id, specs, kind, base):
        """Compare one struct's members. `base` is the ABSOLUTE offset of its element 0: the generated
        constants are absolute (`offsetof(Block, Field[0].Member)`), while SPIR-V decorates a record's
        members relative to the record, so the two are reconciled here and nowhere else."""
        members = module.structs.get(struct_id)
        if members is None:
            self.problem("the SPIR-V module's `%s` members are not a struct type" % kind)
            return
        if len(members) != len(specs):
            self.problem("the %s list has %d member(s) in the SPIR-V module but %d in the generated "
                         "declaration" % (kind, len(members), len(specs)))
            return
        for index, spec in enumerate(specs):
            type_id = members[index]
            shipped_name = module.member_names.get(struct_id, {}).get(index)
            if shipped_name is not None and shipped_name != spec["name"]:
                self.problem("%s %d is `%s` in the SPIR-V module but `%s` in the generated "
                             "declaration" % (kind, index, shipped_name, spec["name"]))

            absolute = self.constant("Offset", spec["infix"], spec["label"])
            expected = None if absolute is None else absolute - base
            actual = module.member_offset(struct_id, index)
            self.stats[kind + " offset"] += 1
            verdict = "ok"
            if actual is None:
                verdict = self.record("%s: the SPIR-V module carries no `OpMemberDecorate ... "
                                      "Offset` for this member" % spec["label"], "MISSING")
            elif expected is not None and expected != actual:
                verdict = self.record(
                    "%s: offset is %d in the SPIR-V module but %d in the generated header "
                    "(`K%sOffset_%s`) -- the %s rule and the GLSL compiler disagree"
                    % (spec["label"], actual, expected, self.prefix, spec["infix"], self.rule.name))
            self.rows.append((spec["label"], "%s offset" % kind, expected, actual, verdict))

            element_id = type_id
            array = module.array_of(type_id)
            if array is not None:
                element_id, length_id = array
                expected_stride, source = self.expected_stride(spec)
                actual_stride = module.array_stride(type_id)
                self.stats["array stride"] += 1
                verdict = "ok"
                if actual_stride is None:
                    verdict = self.record("%s: the SPIR-V module carries no `ArrayStride` for this "
                                          "array" % spec["label"], "MISSING")
                elif expected_stride is not None and expected_stride != actual_stride:
                    verdict = self.record(
                        "%s: `ArrayStride` is %d in the SPIR-V module but %d from the generated "
                        "header (%s) -- the %s rule and the GLSL compiler disagree"
                        % (spec["label"], actual_stride, expected_stride, source, self.rule.name))
                self.rows.append((spec["label"], "array stride", expected_stride, actual_stride,
                                  verdict))
                if length_id is not None and spec["record"] is not None and expected_stride:
                    length = module.constants.get(length_id)
                    span = self.constant("Span", spec["infix"], spec["label"])
                    if length is None:
                        self.problem("%s: the array length is not a 32-bit constant in the SPIR-V "
                                     "module" % spec["label"])
                    elif span is not None and span != expected_stride * length:
                        self.problem("%s: `K%sSpan_%s` is %d but the record stride %d x %d "
                                     "element(s) is %d -- the generated constants contradict each "
                                     "other" % (spec["label"], self.prefix, spec["infix"], span,
                                                expected_stride, length,
                                                expected_stride * length))

            matrix = module.matrix_of(element_id)
            if matrix is not None:
                _, columns = matrix
                column_size, column_align = self.generator.SCALAR_VECTOR["vec%d" % columns]
                expected_stride = self.rule.array_stride(column_size, column_align)
                actual_stride = module.member_stride(
                    struct_id, index, DECORATION_MATRIX_STRIDE)
                self.stats["matrix stride"] += 1
                verdict = "ok"
                if actual_stride is None:
                    verdict = self.record("%s: the SPIR-V module carries no `MatrixStride` for this "
                                          "matrix" % spec["label"], "MISSING")
                elif actual_stride != expected_stride:
                    verdict = self.record(
                        "%s: `MatrixStride` is %d in the SPIR-V module but %d from the generated "
                        "header (a %s column in %s) -- the rule and the GLSL compiler disagree"
                        % (spec["label"], actual_stride, expected_stride,
                           self.generator.SCALAR_VECTOR["vec%d" % columns], self.rule.name))
                if not module.has_member_decoration(struct_id, index, DECORATION_COL_MAJOR):
                    verdict = self.record("%s: the matrix is not decorated `ColMajor`, so the "
                                          "column strides above describe nothing" % spec["label"])
                self.rows.append((spec["label"], "matrix stride", expected_stride, actual_stride,
                                  verdict))

            record = spec["record"]
            if record is not None:
                nested = []
                for member in record.members:
                    nested.append({
                        "name": member.name,
                        "infix": "%s_%s" % (spec["infix"], member.name),
                        "label": "%s.%s" % (spec["label"], member.name),
                        "type": member.glsl_type,
                        "count": member.count,
                        "record": self.structs.get(member.glsl_type),
                    })
                self.compare(module, element_id, nested, "record",
                             base if absolute is None else absolute)

    def expected_stride(self, spec):
        """(stride, where it came from) for one array member -- never a second rule implementation."""
        if spec["record"] is not None:
            value = self.constant("Stride", spec["infix"], spec["label"])
            return value, "`K%sStride_%s`" % (self.prefix, spec["infix"])
        count = spec["count"]
        if count != self.generator.RUNTIME and count > 0:
            span = self.constant("Span", spec["infix"], spec["label"])
            if span is None:
                return None, ""
            if span % count:
                self.problem("%s: `K%sSpan_%s` is %d, which is not a whole number of %d-byte "
                             "elements" % (spec["label"], self.prefix, spec["infix"], span, count))
                return None, ""
            return (span // count,
                    "`K%sSpan_%s` / %d" % (self.prefix, spec["infix"], count))
        size, align = self.generator.element_metrics(spec["type"], self.structs, self.rule,
                                                     self.display, [])
        return (self.rule.array_stride(size, align),
                "the %s rule for a `%s[]` element" % (self.rule.name, spec["type"]))

    def run(self, module):
        block_ids = module.block_structs()
        if len(block_ids) != 1:
            self.problem("the compiled probe declares %d block-decorated struct(s); it declares "
                         "exactly one block" % len(block_ids))
            return
        block_id = block_ids[0]
        shipped_name = module.names.get(block_id)
        if shipped_name is not None and shipped_name != self.block["name"]:
            self.problem("the probe's block struct is named `%s` in the SPIR-V module but the .block "
                         "declares `%s`" % (shipped_name, self.block["name"]))
        specs = [{
            "name": field.member,
            "infix": field.name,
            "label": "`%s`" % field.member,
            "type": field.glsl_type,
            "count": field.count,
            "record": self.structs.get(field.glsl_type),
        } for field in self.fields]
        self.compare(module, block_id, specs, "field", 0)

    def rendered_rows(self):
        if not self.rows:
            return []
        width = max(len(row[0]) for row in self.rows)
        lines = []
        for label, kind, expected, actual, verdict in self.rows:
            lines.append("  %-*s  %-14s %8s %8s  %s" % (
                width, label, kind,
                "-" if expected is None else expected,
                "-" if actual is None else actual,
                verdict))
        return lines


def read_manifest(path):
    entries = []
    raw = decode(read_bytes(path, path, "block manifest"), path, "block manifest")
    for lineno, line in enumerate(raw.splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) != 3:
            fail("%s:%d: expected `<block>\\t<header>\\t<display>`" % (path, lineno))
        entries.append((parts[2].strip(), parts[0].strip(), parts[1].strip()))
    return entries


def verify_block(generator, arguments, display, block_path, header_path):
    """Verify one block; returns the number of problems found and prints the evidence."""
    raw = read_bytes(header_path, display, "generated header")
    header = decode(raw, display, "generated header")

    # The header was generated with its call site's display path, and that string is part of the text
    # this tool re-emits; read it back instead of guessing it from the manifest.
    provenance = PROVENANCE.search(header)
    provenance = provenance.group(1) if provenance else display

    block, structs, fields, runtime_field = generator.parse(block_path, provenance)
    rule = block["layout"]
    prefix = block["cpp_prefix"]
    block_bytes = generator.layout(fields, structs, rule, provenance)
    emitted = generator.glsl_text(block, fields, structs, rule, provenance)
    problems = []

    # ── (1) the shipped header is still exactly what this `.block` generates ────────────────────
    payload = generator.header_text(block, fields, structs, block_bytes, emitted.encode("utf-8"),
                                    provenance, EXPECTED_CHUNK_BYTES, runtime_field)
    expected_constants = dict(CONSTANT_LINE.findall(decode(payload, display, "regenerated header")))
    shipped_constants = dict(CONSTANT_LINE.findall(header))
    differences = []
    for name in sorted(set(expected_constants) | set(shipped_constants)):
        if name not in shipped_constants:
            differences.append("`%s` = %s is missing from the header"
                               % (name, expected_constants[name]))
        elif name not in expected_constants:
            differences.append("the header declares `%s` = %s, which this .block no longer produces"
                               % (name, shipped_constants[name]))
        elif shipped_constants[name] != expected_constants[name]:
            differences.append("`%s` is %s in the header but %s from this .block"
                               % (name, shipped_constants[name], expected_constants[name]))
    shipped_glsl = extract_block_glsl(header, prefix, display)
    text_matches = shipped_glsl == emitted
    if differences or not text_matches:
        problems.append("the generated header does not match the .block (a stale header, a header "
                        "edited by hand, or a skipped generation step)")
        problems.extend(differences[:8])
        if len(differences) > 8:
            problems.append("... and %d more differing constant(s)" % (len(differences) - 8))
        if not text_matches:
            problems.append("the `K%sBlockGlsl` text differs from the declaration this .block "
                            "produces now" % prefix)

    # ── (2) the probe: the shipped declaration, with every explicit offset removed ─────────────
    stripped, qualifiers = strip_offsets(shipped_glsl)
    if qualifiers != len(fields):
        problems.append("the generated declaration carries %d `layout(offset = ...)` qualifier(s) "
                        "for %d field(s)" % (qualifiers, len(fields)))
    probe = ["#version 450"]
    for extension in required_extensions(shipped_glsl):
        probe.append("#extension %s : require" % extension)
    probe.append("")
    probe.append("// Probe for %s, generated by cmake/MahoUboVerify.cmake." % display)
    probe.append("// Every `layout(offset = N)` qualifier is REMOVED on purpose: the compiler below "
                 "must derive")
    probe.append("// each offset from the std140/std430 rule itself, otherwise this gate would only "
                 "be reading")
    probe.append("// the generator's own answer back out of the shader text.")
    macros = sorted(set(DECLARED_MACRO.findall(shipped_glsl)))
    for macro in macros:
        probe.append("#define %s 0" % macro)
    if macros:
        probe.append("")
    for struct in generator.external_records(fields, structs, rule):
        probe.append("// `struct %s` is defined by the host shader; the probe re-declares the layout "
                     "the .block owns" % struct.name)
        probe.append("// for it, because the compiler needs a definition to lay one out.")
        probe.extend(generator.struct_glsl_lines(struct))
        probe.append("")
    probe.append(stripped.rstrip("\n"))
    probe.append("")
    probe.append("void main() {}")
    probe_text = "\n".join(probe) + "\n"

    stem = os.path.splitext(os.path.basename(block_path))[0]
    fragment = stem + ".frag"
    module_name = stem + ".spv"
    os.makedirs(arguments.work, exist_ok=True)
    with open(os.path.join(arguments.work, fragment), "w", encoding="utf-8", newline="\n") as handle:
        handle.write(probe_text)

    # ── (3) compile it, then read what the compiler made of it ─────────────────────────────────
    verifier = BlockVerifier(generator, block, structs, fields,
                             dict((name, int(value)) for name, value in shipped_constants.items()),
                             display, arguments.verbose)
    result = subprocess.run([arguments.glslang, "-V", "-o", module_name, fragment],
                            cwd=arguments.work, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, universal_newlines=True,
                            errors="replace")
    if result.returncode != 0:
        problems.append("glslangValidator rejected the generated declaration (exit %d):\n%s"
                        % (result.returncode, indented(result.stdout)))
    else:
        module = Spirv(read_bytes(os.path.join(arguments.work, module_name), display,
                                  "compiled probe"), display)
        verifier.run(module)

    problems.extend(verifier.problems)

    if problems:
        note("%s -> %s (%s %s, %d B): FAILED with %d problem(s)"
             % (display, os.path.basename(header_path), block["form"], rule.name, block_bytes,
                len(problems)))
        for line in verifier.rendered_rows():
            sys.stdout.write(line + "\n")
        for problem in problems:
            sys.stderr.write("[maho_ubo_verify] error: %s: %s\n" % (display, problem))
        return len(problems)

    note("%s -> %s (%s %s, %d B): %d field offset(s), %d record offset(s), %d array stride(s), "
         "%d matrix stride(s) -- OK"
         % (display, os.path.basename(header_path), block["form"], rule.name, block_bytes,
            verifier.stats["field offset"], verifier.stats["record offset"],
            verifier.stats["array stride"], verifier.stats["matrix stride"]))
    if arguments.verbose:
        for line in verifier.rendered_rows():
            sys.stdout.write(line + "\n")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(
        description="Verify generated GPU parameter blocks against the offsets/strides glslang "
                    "derives.")
    parser.add_argument("--manifest", required=True,
                        help="`<block>\\t<header>\\t<display>` per line")
    parser.add_argument("--generator", required=True,
                        help="the MahoUboLayout.py copy the build wrote (the ONE std140/std430 pass)")
    parser.add_argument("--glslang", required=True, help="glslangValidator")
    parser.add_argument("--work", required=True, help="directory for the probes and modules")
    parser.add_argument("--stamp", required=True,
                        help="written only when every block matched")
    parser.add_argument("--label", default="", help="target name for the messages")
    parser.add_argument("--verbose", action="store_true",
                        help="print the per-member comparison of every block, not just failures")
    arguments = parser.parse_args(argv[1:])
    label = ("%s: " % arguments.label) if arguments.label else ""

    generator = load_generator(arguments.generator)
    entries = read_manifest(arguments.manifest)
    if not entries:
        fail("%s: the manifest lists no block" % arguments.manifest)

    problems = 0
    failed = 0
    for display, block_path, header_path in entries:
        found = verify_block(generator, arguments, display, block_path, header_path)
        if found:
            failed += 1
            problems += found

    if problems:
        note("%s%d of %d block(s) did not match the SPIR-V the GLSL compiler produced (%d "
             "problem(s)) -- the build stops here on purpose (the generated GLSL text above is what "
             "the GPU would see)" % (label, failed, len(entries), problems))
        return 1

    directory = os.path.dirname(arguments.stamp)
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(arguments.stamp, "wb") as handle:
        handle.write(("verified %d block(s)\n" % len(entries)).encode("utf-8"))
    note("%s%d block(s) verified against glslangValidator -- OK" % (label, len(entries)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
]==])

# Written only when its content actually changes: the tool is a dependency of every verification stamp,
# so rewriting it on each configure would re-run the whole gate on an unrelated `CMakeLists.txt` edit.
# The comparison is newline-insensitive on purpose: `file(WRITE)` stores "\n" as CRLF on Windows, so the
# bytes read back are not byte-identical to the literal even when nothing changed.
if(EXISTS "${MAHO_UBO_VERIFY_TOOL}")
	file(READ "${MAHO_UBO_VERIFY_TOOL}" _maho_ubo_verify_tool_existing)
	string(REPLACE "\r\n" "\n" _maho_ubo_verify_tool_existing "${_maho_ubo_verify_tool_existing}")
else()
	set(_maho_ubo_verify_tool_existing "")
endif()
string(REPLACE "\r\n" "\n" _maho_ubo_verify_tool_source_compared "${_maho_ubo_verify_tool_source}")
if(NOT "${_maho_ubo_verify_tool_existing}" STREQUAL "${_maho_ubo_verify_tool_source_compared}")
	file(WRITE "${MAHO_UBO_VERIFY_TOOL}" "${_maho_ubo_verify_tool_source}")
endif()

# ── The deferred pass that wires the gate into the build graph ─────────────────────────────────
#
# WHY IT IS DEFERRED, AND WHY IT TAKES NO ARGUMENTS:
#   Every target that owns a block has to exist before a driver target can depend on it, and the samples
#   (which own blocks too) are the LAST directories of the tree. This module is included from the root
#   `CMakeLists.txt` before any `add_subdirectory`, so a call registered here runs when the root directory
#   scope ends -- after every plugin, project and sample.
#
# WHERE THE WORK COMES FROM (no per-plugin call site, and no re-derivation of the generator's inputs):
#   `maho_generate_ubo_layout` appends every producer to `MAHO_UBO_LAYOUT_TARGETS`, and it rides each
#   `.block` AND each `<Name>.generated.h` on the producer's SOURCES (the `.block` for IDE visibility, the
#   header as a GENERATED HEADER_FILE_ONLY entry). Both lists are therefore a property of the target, which
#   is exactly what this pass needs: the `.block` files are the inputs, the headers are the artifacts the
#   gate reads, and their stems are the join key (the generator refuses two blocks of one target that stem
#   to the same header name, so the pairing is unambiguous). Enumerating the source tree instead would
#   silently verify a `.block` that no target has ever generated.
function(_maho_ubo_verify_finalize)
	get_property(_producers GLOBAL PROPERTY MAHO_UBO_LAYOUT_TARGETS)
	if(NOT _producers)
		return()
	endif()
	list(REMOVE_DUPLICATES _producers)

	# The generator is the ONE std140/std430 implementation this gate verifies; without it there is
	# nothing to compare a block against, and guessing would be worse than stopping.
	if(NOT MAHO_UBO_LAYOUT_TOOL OR NOT EXISTS "${MAHO_UBO_LAYOUT_TOOL}")
		message(FATAL_ERROR
			"maho_verify_shader_layout: the UBO layout generator "
			"'${MAHO_UBO_LAYOUT_TOOL}' is missing, so no block can be verified. Include "
			"cmake/MahoUboLayout.cmake (which writes it) before cmake/MahoUboVerify.cmake.")
	endif()

	set(_targets 0)
	set(_blocks_total 0)
	# ONE index over the FOUR Maho-authored layers (`Engine/` `Plugins/` `Projects/` `Samples/`, the same
	# scope `MahoLayoutInvariants` uses), built before the producer loop. A plugin names its blocks
	# RELATIVE to its own source directory (`Private/Shaders/Blocks/X.block`) and CMake exposes no
	# per-target source directory to re-anchor that against, so
	# `get_filename_component(... ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")` invents
	# `<root>/Private/Shaders/Blocks/X.block` -- a file that exists nowhere, which the build system
	# reports only as an `MSB8064` "missing dependency" warning AFTER the verify command has run. The
	# index therefore maps a `.block` FILE NAME to its repo-relative path, which is exact as long as the
	# names are unique (asserted at the end of this function) and costs one glob.
	# Naming the layers (rather than globbing `${CMAKE_SOURCE_DIR}/**`) also keeps `build/` out of the
	# index: `build/` lives INSIDE the source tree for every preset and holds probe / negative-test
	# scratch blocks that must never be mistaken for a source block.
	if(NOT DEFINED _maho_ubo_verify_block_map)
		set(_maho_block_roots "")
		foreach(_root IN ITEMS Engine Plugins Projects Samples)
			if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/${_root}")
				list(APPEND _maho_block_roots "${_root}")
			endif()
		endforeach()
		if(NOT _maho_block_roots)
			message(FATAL_ERROR
				"maho_verify_shader_layout: none of the source layers (Engine, Plugins, Projects, "
				"Samples) exists under '${CMAKE_SOURCE_DIR}', so the `.block` index would be empty.")
		endif()
		set(_maho_all_blocks "")
		foreach(_root IN LISTS _maho_block_roots)
			file(GLOB_RECURSE _found RELATIVE "${CMAKE_SOURCE_DIR}"
				"${CMAKE_SOURCE_DIR}/${_root}/*.block")
			list(APPEND _maho_all_blocks ${_found})
		endforeach()
		list(REMOVE_DUPLICATES _maho_all_blocks)
		list(SORT _maho_all_blocks)
		if(NOT _maho_all_blocks)
			message(FATAL_ERROR
				"maho_verify_shader_layout: the `.block` index over ${_maho_block_roots} is empty, so no "
				"block could be resolved for any producer target.")
		endif()
		set(_maho_ubo_verify_block_map "")
		foreach(_candidate IN LISTS _maho_all_blocks)
			get_filename_component(_candidate_name "${_candidate}" NAME)
			string(APPEND _maho_ubo_verify_block_map "${_candidate_name}\t${_candidate}\n")
		endforeach()
	endif()
	foreach(_producer IN LISTS _producers)
		get_target_property(_sources ${_producer} SOURCES)
		if(NOT _sources)
			continue()
		endif()

		set(_blocks "")
		set(_headers "")
		foreach(_source IN LISTS _sources)
			get_filename_component(_name "${_source}" NAME)
			if(_name MATCHES "\\.block$")
				if(IS_ABSOLUTE "${_source}")
					set(_block_file "${_source}")
				else()
					# Relative to the producer's directory: look the FILE NAME up in the tree index.
					string(REGEX MATCH "(^|\n)${_name}\t([^\n]*)" _match
						"${_maho_ubo_verify_block_map}")
					if(NOT CMAKE_MATCH_2)
						message(FATAL_ERROR
							"maho_verify_shader_layout(${_producer}): the block source "
							"'${_source}' is relative and no '.block' with that file name exists "
							"anywhere in the tree, so the gate cannot tell which file to verify.")
					endif()
					set(_block_file "${CMAKE_SOURCE_DIR}/${CMAKE_MATCH_2}")
				endif()
				list(APPEND _blocks "${_block_file}")
			elseif(_name MATCHES "[.]generated[.]h$")
				get_filename_component(_absolute "${_source}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
				list(APPEND _headers "${_absolute}")
			endif()
		endforeach()
		if(NOT _blocks)
			# A producer with no `.block` on its SOURCES is not something this gate can enumerate; the
			# generator always adds both, so this is a generator/module contract break rather than a
			# normal state, and silently skipping it would leave blocks unverified forever.
			message(FATAL_ERROR
				"maho_verify_shader_layout(${_producer}): the target registered UBO layouts but "
				"carries no '.block' source, so the gate cannot tell which blocks to verify. "
				"maho_generate_ubo_layout is expected to add each '.block' to the target's SOURCES.")
		endif()
		list(SORT _blocks)
		list(REMOVE_DUPLICATES _blocks)
		list(REMOVE_DUPLICATES _headers)

		set(_work "${CMAKE_BINARY_DIR}/MahoUboVerify/${_producer}")
		set(_manifest "${_work}/blocks.txt")
		set(_stamp "${_work}/verify.stamp")
		# `file(WRITE)` below does not create parent directories, and the custom command's output lives
		# here too: create it once at configure time so neither depends on the generator's behaviour.
		file(MAKE_DIRECTORY "${_work}")
		# `_blocks` already holds REAL absolute paths (resolved above through the tree-wide index), so the
		# manifest and the `DEPENDS` list below name files that exist: a relative `.block` re-anchored at
		# `${CMAKE_SOURCE_DIR}` would put a nonexistent dependency on the custom command, which MSBuild
		# reports as `MSB8064` only after the verify step has already run.
		set(_manifest_text "")
		foreach(_block IN LISTS _blocks)
			get_filename_component(_stem "${_block}" NAME_WE)
			set(_header "")
			foreach(_candidate IN LISTS _headers)
				get_filename_component(_candidate_name "${_candidate}" NAME)
				string(REGEX REPLACE "[.]generated[.]h$" "" _candidate_stem "${_candidate_name}")
				if(_candidate_stem STREQUAL _stem)
					set(_header "${_candidate}")
					break()
				endif()
			endforeach()
			if(NOT _header)
				message(FATAL_ERROR
					"maho_verify_shader_layout(${_producer}): no generated header for "
					"'${_stem}.block' among the target's generated headers (${_headers}). The gate "
					"reads the shipped constants and GLSL text from that header, so a missing one "
					"would leave the block unverified.")
			endif()
			# The display path only reaches the probe's banner comment; keep it repo-relative so the
			# build tree never records a machine-specific absolute path (R11).
			file(RELATIVE_PATH _display "${CMAKE_SOURCE_DIR}" "${_block}")
			string(REPLACE "\\" "/" _display "${_display}")
			string(APPEND _manifest_text "${_block}\t${_header}\t${_display}\n")
		endforeach()

		# Only rewritten when its content changes: a rewrite would bump the manifest's timestamp, dirty
		# the stamp below and re-run the whole gate on an unrelated `CMakeLists.txt` edit. The comparison
		# normalises CRLF for the same reason the tool comparison above does.
		set(_manifest_existing "")
		if(EXISTS "${_manifest}")
			file(READ "${_manifest}" _manifest_existing)
			string(REPLACE "\r\n" "\n" _manifest_existing "${_manifest_existing}")
		endif()
		if(NOT "${_manifest_existing}" STREQUAL "${_manifest_text}")
			file(WRITE "${_manifest}" "${_manifest_text}")
		endif()

		# `DEPENDS` names only files this pass can see in ITS directory scope: the `.block` sources (a
		# block edit must re-run the gate), the manifest, and the two tools. The generated headers are
		# deliberately NOT listed -- they are produced in the plugin's directory, and crossing that
		# boundary with a file-level dependency is generator-specific; the header freshness is covered
		# by the `MahoUboLayouts_<t>` ordering edge below (which regenerates them first) and by check (1)
		# inside the tool, which compares the header against the `.block` it just parsed.
		add_custom_command(
			OUTPUT "${_stamp}"
			COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${MAHO_UBO_VERIFY_TOOL}"
				--manifest "${_manifest}"
				--generator "${MAHO_UBO_LAYOUT_TOOL}"
				--glslang "${MAHO_GLSLANG_VALIDATOR}"
				--work "${_work}"
				--stamp "${_stamp}"
				--label "${_producer}"
			DEPENDS "${_manifest}" ${_blocks} "${MAHO_UBO_VERIFY_TOOL}" "${MAHO_UBO_LAYOUT_TOOL}"
			COMMENT "Verifying the GPU parameter-block layouts of ${_producer} against SPIR-V"
			VERBATIM)
		set_source_files_properties("${_stamp}" PROPERTIES GENERATED TRUE)

		set(_driver "MahoUboVerify_${_producer}")
		if(NOT TARGET ${_driver})
			add_custom_target(${_driver} DEPENDS "${_stamp}")
		endif()
		# The solution-tree pass has already run by the time this deferred pass creates the driver, so
		# give it the folder its plugin carries instead of leaving it at the solution root. FOLDER is
		# ignored by non-Visual-Studio generators, exactly like `maho_apply_solution_tree`.
		get_target_property(_producer_folder ${_producer} FOLDER)
		if(_producer_folder)
			set_target_properties(${_driver} PROPERTIES FOLDER "${_producer_folder}")
		endif()
		# The headers must be generated before they can be verified. A target-level edge (rather than a
		# file-level one) is what both Visual Studio and Ninja order correctly across directory scopes.
		if(TARGET "MahoUboLayouts_${_producer}")
			add_dependencies(${_driver} "MahoUboLayouts_${_producer}")
		endif()
		# ... and the gate is part of building the plugin, so every preset, `ALL_BUILD` and every sample
		# that links it runs it -- no extra invocation to remember.
		add_dependencies(${_producer} ${_driver})

		list(LENGTH _blocks _count)
		math(EXPR _blocks_total "${_blocks_total} + ${_count}")
		math(EXPR _targets "${_targets} + 1")
	endforeach()

	if(_targets GREATER 0)
		message(STATUS
			"[Maho] shader-layout gate: ${_blocks_total} block(s) of ${_targets} target(s) verified "
			"against '${MAHO_GLSLANG_VALIDATOR}' (probes: ${CMAKE_BINARY_DIR}/MahoUboVerify)")
	endif()

	# The tree-wide index above resolves a RELATIVE `.block` source by FILE NAME, which is exact only
	# while the names are unique. Assert it once, here, so a future duplicate is a configure error that
	# says why instead of a gate that silently verifies the wrong file.
	set(_block_names "")
	foreach(_candidate IN LISTS _maho_all_blocks)
		get_filename_component(_candidate_name "${_candidate}" NAME)
		list(APPEND _block_names "${_candidate_name}")
	endforeach()
	list(LENGTH _maho_all_blocks _block_files)
	list(SORT _block_names)
	list(REMOVE_DUPLICATES _block_names)
	list(LENGTH _block_names _block_unique_count)
	if(NOT _block_unique_count EQUAL _block_files)
		message(FATAL_ERROR
			"maho_verify_shader_layout: two '.block' files share a file name "
			"(${_block_files} file(s), ${_block_unique_count} distinct name(s)), so a plugin's relative "
			"'Private/Shaders/Blocks/<Name>.block' source can no longer be resolved to exactly one file. "
			"Rename one of them: the layout gate keys its manifest on the file name.")
	endif()
endfunction()

cmake_language(DEFER CALL _maho_ubo_verify_finalize)