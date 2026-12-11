# ── Build-time GPU parameter-block layout (`maho_generate_ubo_layout`) ───────────────────────────
#
# The THIRD build-time generator of the codebase (the shader embedder lives in
# `cmake/MahoShaderHeader.cmake`; this one is its sibling in shape, not just in spirit):
#
#     (1) SOURCE      `Shaders/Blocks/<Name>.block`   -- the ONLY declaration of a GPU parameter
#                                                        block: its FORM (`uniform` / `buffer` /
#                                                        `pushconstant`), its memory layout, its
#                                                        binding, every field (name, GLSL type,
#                                                        array length, optional `as <member>`, a
#                                                        comment) and the `struct` records a field
#                                                        stores.
#     (2) BUILD       `maho_generate_ubo_layout(...)` -- this file: turns every `.block` of a target
#                                                        into `${CMAKE_CURRENT_BINARY_DIR}/
#                                                        GeneratedUboLayout/<Name>.generated.h`,
#                                                        which holds, from ONE layout pass:
#                                                          K<Prefix>Offset_<Field>   (per field)
#                                                          K<Prefix>Span_<Field>     (per field)
#                                                          K<Prefix>Binding / Set    (literal only)
#                                                          K<Prefix>BlockBytes       (whole block)
#                                                          K<Prefix>BlockGlsl        (the GLSL text,
#                                                            every member `layout(offset = N)`,
#                                                            the `struct` definitions first)
#     (3) RUNTIME     unchanged C++                   -- `GPUDrivenInternal.h` pins every offset with
#                                                        `static_assert(offsetof(...) == K...Offset_X)`
#                                                        and `BuildFragmentShaderSource` splices
#                                                        `Detail::K<Prefix>BlockGlsl`.
#
# WHY THIS EXISTS (the failure it makes impossible):
#   A block used to be declared THREE times by hand -- the C++ struct, the GLSL block, and the
#   byte count in a `static_assert`. The only check was that the C++ `sizeof` matched its own
#   hand-computed constant, so CPU and GLSL could disagree about a field offset with zero diagnostics;
#   growing the block by 16 B once ran a fixed-size staging area over its end at run time. A generated
#   header makes the offset a BUILD-TIME fact on both sides at once: the C++ constant and the
#   `layout(offset = N)` inside the emitted GLSL come from the SAME arithmetic in the SAME process.
#
# THE THREE FORMS (selected by a clause on the `.block`'s `block` line; the default is `uniform`):
#
#     form           clause          layout    emitted declaration
#     ------------   -------------   -------   ----------------------------------------------------
#     uniform        (default)       std140    layout(std140, set = N, binding = M) uniform B
#     buffer         `buffer`        std430    layout(std430, set = N, binding = M) [access] buffer B
#     pushconstant   `pushconstant`  std430    layout(push_constant, std430) uniform B
#
#   All three end with `{ <members> } <instance>;` (the instance may be omitted for an unnamed
#   block), and every member carries an explicit `layout(offset = N)` in ALL of them -- the emission
#   form changes the qualifiers, never the numbers.
#   A `uniform` block defaults its binding to the macro `GD_UBO_BINDING` (the shader assembler
#   re-emits it at the splice site); a `buffer` block REQUIRES an explicit `binding` (a number or a
#   macro -- the generator refuses to invent a descriptor slot); a `pushconstant` block takes neither
#   `set` nor `binding` because it is not descriptor-backed, and its `K<Prefix>BlockBytes` is exactly
#   the `VkPushConstantRange::size` to declare. A LITERAL `binding`/`set` additionally emits
#   `K<Prefix>Binding` / `K<Prefix>Set`, so the C++ descriptor-set layout reads the same number the
#   shader declares instead of a copy of it. `readonly` / `writeonly` select the SSBO access
#   qualifier, and `[]` declares the runtime-sized array of an SSBO (last member only).
#
# THE std140 RULE IMPLEMENTED HERE (GLSL 4.50 spec §7.6.2.2, "Standard Uniform Block Layout", rules
# 3-9 -- the exact table this file applies, and the only std140 table anywhere in the build):
#     float / uint / int      size 4,  align 4
#     vec2 / uvec2 / ivec2    size 8,  align 8
#     vec3 / uvec3 / ivec3    size 12, align 16
#     vec4 / uvec4 / ivec4    size 16, align 16
#     mat2 / mat3 / mat4      size 32 / 48 / 64, align 16  (N columns, each padded to a vec4)
#     array                   element stride = roundup(element size, 16), size = stride * count,
#                             alignment 16
#     struct                  size = roundup(end of the last member, its alignment),
#                             alignment = its largest member alignment rounded up to 16
#     array of struct         element stride = the struct's size (already a multiple of 16), align 16
#     a member's offset       = roundup(end of the previous member, its alignment)
#     block size              = roundup(end of the last member, the block's largest alignment)
#
# THE std430 RULE IMPLEMENTED HERE (GLSL 4.50 spec §7.6.2.3 -- a SECOND table, reached ONLY by a
# `.block` that asks for it, so no existing std140 block can move), identical to std140 except:
#     array                   element stride = roundup(element size, element ALIGNMENT)
#                             -> float[] 4, vec2[] 8, vec3[] 16, vec4[] 16, mat2[] 16, mat4[] 64,
#                                record[] = its own (tightly packed) size
#     struct                  alignment = its largest member alignment, with NO vec4 floor
#                             -> a record of two floats is 8 B, not 16
#     block size              the same "roundup(end, largest alignment)", but that alignment is no
#                             longer forced up to 16 by arrays / records
#   `vec3[]` is the one place a first reading goes wrong: std430 removes the vec4 PADDING OF AN
#   ARRAY, not the ALIGNMENT OF A VECTOR. A `vec3` is 12 B aligned to 16 in BOTH layouts, and an
#   array stride rounds the element size up to that base alignment -- so a `vec3` array strides 16,
#   not 12. Only `float[]` (4), `vec2[]` (8) and records of small members actually tighten. The
#   temporary std430 sample this table was validated against (`glslangValidator` + the SPIR-V
#   `ArrayStride` it emits) is the authority, not a hand count.
#
#   The scalar set is `float` / `uint` / `int` PLUS the two 64-BIT INTEGERS (`uint64_t` / `int64_t`,
#   spelled by `GL_EXT_shader_explicit_arithmetic_types_int64`): GLSL 4.50 §7.6.2.1 gives a scalar a
#   base alignment equal to its own size in BOTH layouts, so a 64-bit integer is (8 B, align 8) -- not
#   a 16-byte member -- and an array of it strides 8 under std430. That is the layout of the one
#   64-bit record this engine writes with `atomicMax` (`VisBuffer64`: `(floatBitsToUint(depth) << 32)
#   | visId`), and the feature it rides on (`shaderInt64` / `shaderBufferInt64Atomics`) is declared by
#   the pipeline that binds the buffer, never by a layout, so no CPU mirror becomes device-dependent.
#   Still absent, deliberately: `double`/`dvec*` (a CPU mirror would depend on `shaderFloat64`), the
#   64-bit integer VECTORS and matrices (nothing in this tree declares one, and each would add a
#   base-alignment row of its own -- `u64vec3` is 24 B aligned to 32), and `bool`/`bvec*` (the width
#   of a bool component inside a block is not fixed across drivers). A `vec3` member already wastes
#   its fourth component. A type outside this table -- and any struct the `.block` does not declare --
#   is a FATAL_ERROR at build time, not a guess.
#
# STRUCTS (what the two largest hand-written records needed, and the reason the rule above had to
# cover nested declarations at all -- the VSM projection table `VsmProjections[65]` and the resolve
# stage's inline material table `Materials[32]`):
#   * a `.block` may declare `struct <Name> [external] { <type> <Member>[<count>]; ... };` above the
#     field that stores it (declaration order is GLSL's own rule, so nothing is forward-referenced);
#   * record members are laid out by the SAME `layout()` pass as block members, and the emitted GLSL
#     carries the definitions BEFORE the block declaration, so `<Name> <field>[n]` is declared against
#     a type that same text just defined;
#   * every record member also gets `K<Prefix>Offset_<Field>_<Member>` /
#     `K<Prefix>Span_<Field>_<Member>` -- the ABSOLUTE offset of that member in element 0, i.e. exactly
#     what `offsetof(FBlock, Field[0].Member)` reports -- plus `K<Prefix>StructBytes_<Field>` and
#     `K<Prefix>Stride_<Field>` (the element size and the array stride between elements);
#   * `external` marks a record whose DEFINITION belongs to the host shader -- a type that a lower
#     layer owns and other stages already use (the VirtualShadowMap plugin's `VsmProjection` is
#     declared by `KVsmCoreBodyGlsl.glsl`, which its page-marking / work-item kernels and its
#     projection SSBO all read). Such a record still contributes its numbers -- offsets, size, stride
#     -- but emits no GLSL definition, so the block text compiles against the host's declaration and
#     the `.block` stays the single source of truth for the layout;
#   * a record this generator emits may not embed an EXTERNAL one (the host's definition would arrive
#     after the generated text), and a declared record no field stores is a FATAL_ERROR: both would
#     otherwise ship a silently dead or mislaid record into every shader that splices the block.
#
# What the function does, per target:
#   * resolves every `.block` against `${CMAKE_CURRENT_SOURCE_DIR}` and FATAL_ERRORs on a missing file,
#     a wrong extension, or two blocks that would emit the SAME `<Name>.generated.h`;
#   * registers one `add_custom_command(OUTPUT ... DEPENDS <the .block> <this module's tool>)` per
#     block, marks the output GENERATED + HEADER_FILE_ONLY (a header, never a translation unit), and
#     attaches it to the target plus a `MahoUboLayouts_<t>` driver target, so the header is generated
#     *before* the first compile in every generator (VS and Ninja both order `add_dependencies`
#     correctly, whereas `PRE_BUILD` degrades to `PRE_LINK` outside Visual Studio);
#   * adds `${CMAKE_CURRENT_BINARY_DIR}/GeneratedUboLayout` to the target's PRIVATE include path
#     (idempotently, so a plugin may call this once per sub-module), and exports the same directory through
#     `<t>.Interfaces` when that target exists: a generated header is reached from a `Private/` header that
#     test translation units also include, so the consumers' `-I` list has to carry it too (deferred, like
#     the shader embedder, so `<t>.Interfaces` provably exists by the time the export is applied);
#   * orders every CONSUMER of that directory against the driver target --
#     `add_dependencies(<consumer> MahoUboLayouts_<t>)` for every target of the build that reaches
#     `<t>.Interfaces` or `<t>` DIRECTLY OR THROUGH ANY CHAIN of link dependencies (the deferred
#     `_maho_ubo_layout_finalize` pass at the bottom of this file). The include path alone is not
#     enough: a consumer that only links the header-only `.Interfaces` target gets the `-I` entry
#     without any build-order edge, so on a clean tree it compiles before the header exists and the
#     build dies with C1083 in a project that never mentions UBO layouts at all;
#   * never writes into the source tree: `<Name>.generated.h` lives in the build directory only, and a
#     stale copy in the source tree is a FATAL_ERROR (a quoted include resolves next to the including
#     file first, so a leftover header would silently shadow the generated one -- the exact bug R22
#     documents for `.glsl.h`, and the reason this check exists here too).
#
# Incremental behaviour: the generated header is rewritten only when its bytes change (the tool
# compares before replacing), and this module is written into the build tree only when ITS content
# changes, so an unrelated `CMakeLists.txt` edit does not regenerate headers and recompile the plugin.
#
# Usage (one call per plugin target, after `maho_add_plugin`):
#   include(MahoUboLayout)                          # once, from the root CMakeLists.txt
#   maho_generate_ubo_layout(TARGET GPUDriven
#                            BLOCKS Private/Shaders/Blocks/Environment.block)
#
# The `.block` field syntax is documented at the top of the block file itself
# (`Plugins/Rendering/GPUDriven/Private/Shaders/Blocks/Environment.block`); the full grammar -- the form /
# layout / binding / access clauses on the `block` line and the `struct` / `struct ... external`
# declarations above it -- is the docstring of the generator below (`MahoUboLayout.py`), which is the
# tool that enforces it line by line.

include_guard(GLOBAL)

# ── Interpreter ─────────────────────────────────────────────────────────────────────────────────
#
# Python, not CMake: the layout pass, the C++/GLSL emission and the byte-exact "only rewrite when the
# content changed" protocol are all things `file(WRITE)` cannot express (it also turns "\n" into
# "\r\n" on Windows, and the generated header must be LF everywhere). `MAHO_PYTHON_EXECUTABLE` is the
# same cache entry `maho_embed_shaders` uses, so a machine that configured the shader embedder needs
# no second configuration.
set(MAHO_PYTHON_EXECUTABLE "" CACHE FILEPATH
	"Python 3 interpreter used by the Maho build-time generators (empty = auto-detect)")
set(MAHO_UBO_GLSL_CHUNK_BYTES "8000" CACHE STRING
	"Maximum bytes per emitted GLSL literal of a generated block (MSVC C2026 fires above 16380)")

if(NOT MAHO_PYTHON_EXECUTABLE)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(Python3_Interpreter_FOUND)
		set(MAHO_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH
			"Python 3 interpreter used by the Maho build-time generators (empty = auto-detect)" FORCE)
	endif()
endif()
if(NOT MAHO_PYTHON_EXECUTABLE OR NOT EXISTS "${MAHO_PYTHON_EXECUTABLE}")
	message(FATAL_ERROR
		"maho_generate_ubo_layout needs a Python 3 interpreter (none found on PATH and "
		"MAHO_PYTHON_EXECUTABLE is unset). Install Python 3 or configure with "
		"-DMAHO_PYTHON_EXECUTABLE=<path to python.exe>.")
endif()

# ── The generator itself ────────────────────────────────────────────────────────────────────────
#
# Written into the build tree (never the source tree) whenever this module is included, so it can be
# re-run by the build system without the repository owning a second generated artefact.
set(MAHO_UBO_LAYOUT_TOOL "${CMAKE_BINARY_DIR}/CMakeFiles/MahoUboLayout.py")
set(_maho_ubo_layout_tool_source [==[
#!/usr/bin/env python3
"""Generate the C++ + GLSL halves of one GPU parameter block from a declarative `.block` file.

Usage:
    MahoUboLayout.py <input.block> <output.generated.h> <display-path> [chunk-limit]

THE INPUT (UTF-8, no BOM, LF; one declaration per line; `#` starts a comment, and `#` after code
starts a trailing comment that is copied into BOTH generated halves as `//`):

    block <GlslBlockName> [as <InstanceName>] [<clause> ...];

    struct <StructName> [external]
    {
        <glslType> <MemberName>[<Count>];
        ...
    };

    <glslType> <FieldName>[<Count>] [as <GlslMemberName>];

A record's opening brace may sit on the `struct` line or on the line after it; its closing line is
exactly `};`. A record must be declared ABOVE the line that stores it, in the same file.

THE CLAUSES of the `block` line, each at most once and in any order:

    cppprefix <Identifier>        C++ constant prefix (default: the `.block` file's stem)
    glslprefix <Identifier>       prefix every GLSL member name gets when its field has no `as`
                                  (default: no prefix)
    uniform                       descriptor-backed UNIFORM block -- the DEFAULT form; emitted as
                                  `layout(std140, set = <set>, binding = <binding>) uniform`
    buffer                        SHADER STORAGE buffer (SSBO); emitted as
                                  `layout(std430, set = <set>, binding = <binding>) [access] buffer`
    pushconstant                  the PUSH CONSTANT range; emitted as
                                  `layout(push_constant, std430) uniform`
    std140 / std430               the MEMORY LAYOUT, spelled out when it is not the form's own.
                                  Defaults: std140 for `uniform`, std430 for `buffer` and
                                  `pushconstant`. Asking for the other one is a FATAL_ERROR: Vulkan
                                  lays a uniform buffer out std140 and a storage buffer / push
                                  constant range std430, so the other spelling would be a
                                  declaration no descriptor can be matched to.
    set <integer|Identifier>      `set = <value>`; default 0. Not allowed with `pushconstant`.
    binding <integer|Identifier>  `binding = <value>`. Default for `uniform` is the macro
                                  `GD_UBO_BINDING` (the assembler re-emits it at the splice site);
                                  `buffer` has NO default and REQUIRES this clause (a storage block
                                  without a binding is a FATAL_ERROR, never a guess); forbidden with
                                  `pushconstant`. An INTEGER value additionally emits
                                  `K<Prefix>Binding` (and `K<Prefix>Set`), so the C++ descriptor
                                  set layout reads the very same number instead of a copy of it.
    readonly / writeonly          the SSBO access qualifier (`buffer` only, mutually exclusive)

`[]` as an array length declares the RUNTIME-SIZED array of a `buffer` block: it must be the last
field of the block and the only one (GLSL: only the last member of a storage block may be unsized).
A `uniform` / `pushconstant` block cannot declare one -- its length would not be a layout fact.

THE EMITTED HEADER:

    K<Prefix>BlockBytes          the whole block. For a `pushconstant` block this is exactly the
                                 `VkPushConstantRange::size`; for a `buffer` block that ends in a
                                 runtime-sized array it is the fixed header size (the array itself
                                 has no bound). A std430 block has NO 16 B floor, so
                                 `float a[3];` is 12 B, where std140 spends 48 B on the same
                                 three floats (its array stride is 16).
    K<Prefix>Offset_<Field>      per-field byte offset
    K<Prefix>Span_<Field>        per-field byte span (0 for a runtime-sized array)
    K<Prefix>Binding / Set       only when the corresponding clause gave an INTEGER
    K<Prefix>BlockGlsl           the GLSL declaration (records included), every member carrying
                                 `layout(offset = N)`

A struct-typed field also yields K<Prefix>StructBytes_<Field>, K<Prefix>Stride_<Field> and one
K<Prefix>Offset_/Span_ pair per record member, named `<Field>_<Member>`: the ABSOLUTE block offset
of that member inside element 0, which is what `offsetof(FBlock, Field[0].Member)` returns.

Both the offsets in the constants and the `offset = N` in the GLSL string are produced by the ONE
`layout()` pass below, under the ONE `Layout` rule the block's form selects: there is no second
implementation of std140 or of std430 anywhere in the build.
"""

import os
import re
import sys

DEFAULT_CHUNK = 8000
DELIMITER = b"GLSL"
IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\Z")
UNSIGNED = re.compile(r"(?:0|[1-9][0-9]*)\Z")

# A `[]` array length: the runtime-sized array of a storage block (its size is not a layout fact).
RUNTIME = -1


def fail(message):
    sys.stderr.write("[maho_ubo_layout] error: %s\n" % message)
    raise SystemExit(1)


def align_up(value, alignment):
    return (value + alignment - 1) // alignment * alignment


class Layout(object):
    """One memory layout: exactly the rules on which std140 and std430 differ.

    GLSL 4.50 §7.6.2.2 (std140) and §7.6.2.3 (std430) agree on everything else -- a scalar/vector's
    (size, base alignment) pair (`vec3` is 12 B occupying 16 in BOTH layouts), a matrix being an
    array of column vectors, a member's offset being the end of the previous member rounded up to
    its own alignment -- so those live ONCE, in `SCALAR_VECTOR` and `element_metrics()` below. This
    class carries only the three differences:

      * ARRAY stride: std140 rounds an element up to a multiple of 16 B; std430 rounds it up to the
        element's own alignment. Hence `float[]` 4 B (std430) vs 16 B (std140), `vec2[]` 8 vs 16,
        `vec4[]` 16 vs 16, `mat2[]` 16 vs 32, `mat4[]` 64 vs 64. `vec3[]` is 16 in BOTH layouts:
        a `vec3`'s base alignment is 16 B, and std430 rounds the 12 B element up to that alignment
        -- it is the vec4 PADDING OF THE ARRAY that std430 removes, not the vector's alignment.
      * RECORD alignment: std140 rounds a record's largest member alignment up to 16 B; std430 uses
        it as is. A std430 record is therefore tightly packed and may be as small as 4 B.
      * BLOCK alignment (the consequence of the two above): std430 has no 16 B floor, so a block of
        `float a[3];` is 12 B (std140 spends 48 B on the same array) and a record of two floats is
        8 B instead of 16 B. The generator keeps taking the block size as "end of the last member
        rounded up to the block's largest member alignment" in both layouts; std140 reaches 16-byte
        multiples through its own array/record floors, which is why the ten std140 blocks keep
        their exact byte counts.
    """

    def __init__(self, name, vec4_floor):
        self.name = name
        self.vec4_floor = vec4_floor

    def array_stride(self, element_size, element_align):
        return (align_up(element_size, 16) if self.vec4_floor
                else align_up(element_size, element_align))

    def array_align(self, element_align):
        return 16 if self.vec4_floor else element_align

    def record_align(self, largest_member_align):
        return align_up(largest_member_align, 16) if self.vec4_floor else largest_member_align

    def record_stride(self, record_size, record_align):
        return (align_up(record_size, 16) if self.vec4_floor
                else align_up(record_size, record_align))


STD140 = Layout("std140", True)
STD430 = Layout("std430", False)
LAYOUTS = {"std140": STD140, "std430": STD430}

# (size, base alignment) of one element -- IDENTICAL in std140 and std430. A bare `float`/`uint`/
# `int` is the only 4-byte member; `vec3` occupies 12 but is aligned to 16; a 64-bit integer scalar is
# 8 B aligned to 8 (its own size, never rounded up to 16).
#
# Deliberately absent, and these are the only types a `.block` may therefore not name:
#   * `bool` / `bvec2..4`: the width a bool component takes inside a block is not fixed across
#     drivers, so a CPU mirror built on it would be driver-dependent;
#   * `double` / `dvec*` / `dmat*`: they would make the CPU mirror depend on the device's
#     `shaderFloat64` feature;
#   * the 64-bit integer VECTORS / matrices (`i64vec2` .. `u64mat4`, and the `i64`/`u64` aliases):
#     nothing in this tree declares one, and each needs a base-alignment row of its own (`u64vec3` is
#     24 B aligned to 32) that would ship untested;
#   * the non-square matrices (`mat3x2` ...): each would need its own row / column rule spelled out.
SCALAR_VECTOR = {
    "float": (4, 4),
    "uint": (4, 4),
    "int": (4, 4),
    # The 64-bit integers (`GL_EXT_shader_explicit_arithmetic_types_int64`). GLSL 4.50 §7.6.2.1:
    # "a scalar of size N has a base alignment of N", so (8, 8) in BOTH layouts -- the type of the
    # packed `VisBuffer64` record, whose `uint64_t[]` therefore strides 8 under std430. Both names
    # are the extension's own (`uint64_t` / `int64_t`), which is what the shaders already spell.
    "int64_t": (8, 8),
    "uint64_t": (8, 8),
    "vec2": (8, 8),
    "vec3": (12, 16),
    "vec4": (16, 16),
    "uvec2": (8, 8),
    "uvec3": (12, 16),
    "uvec4": (16, 16),
    "ivec2": (8, 8),
    "ivec3": (12, 16),
    "ivec4": (16, 16),
}
# A matrix is an array of COLUMNS, each a vector of that many components (see `element_metrics`).
MATRIX_COLUMNS = {"mat2": 2, "mat3": 3, "mat4": 4}
SUPPORTED_TYPES = sorted(list(SCALAR_VECTOR) + list(MATRIX_COLUMNS))

# The block forms and the memory layout each one is allowed to use (Vulkan's own pairing).
FORM_LAYOUT = {"uniform": "std140", "buffer": "std430", "pushconstant": "std430"}
FORMS = ("uniform", "buffer", "pushconstant")
ACCESS = ("readonly", "writeonly")

BLOCK_HEADER_LINE = re.compile(
    r"^block\s+([A-Za-z_][A-Za-z0-9_]*)"
    r"(?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?"
    r"(?P<rest>.*)\Z")
FIELD_LINE = re.compile(
    r"^([A-Za-z_][A-Za-z0-9_]*)\s+([A-Za-z_][A-Za-z0-9_]*)"
    r"(?:\s*\[\s*([0-9]*)\s*\])?"
    r"(?:\s+as\s+([A-Za-z_][A-Za-z0-9_]*))?\s*;\s*\Z")
# `struct <Name> [external]` with the opening brace on the SAME line (`{` captured) or on the next
# one (accepted, because the repository's shaders put a record's brace on its own line).
STRUCT_HEADER_LINE = re.compile(
    r"^struct\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s+(external))?\s*(\{)?\s*\Z")
STRUCT_MEMBER_LINE = re.compile(
    r"^([A-Za-z_][A-Za-z0-9_]*)\s+([A-Za-z_][A-Za-z0-9_]*)"
    r"(?:\s*\[\s*([0-9]*)\s*\])?\s*;\s*\Z")
STRUCT_BRACE_LINE = re.compile(r"^\{\s*\Z")
STRUCT_FOOTER_LINE = re.compile(r"^\}\s*;\s*\Z")


def array_suffix(count):
    """The GLSL / C++ declaration suffix of one array length (`[]`, `[24]` or nothing)."""
    if count == RUNTIME:
        return "[]"
    return ("[%d]" % count) if count else ""


class Member(object):
    """One member of a `struct` declared in the `.block` (a field of the record)."""

    def __init__(self, glsl_type, name, count, comment, line):
        self.glsl_type = glsl_type
        self.name = name
        self.count = count
        self.comment = comment
        self.line = line
        self.offset = 0        # relative to the START of the enclosing record
        self.span = 0

    def declaration(self):
        return "%s%s" % (self.name, array_suffix(self.count))


class Struct(object):
    """A `struct` declared in the `.block`: the ONE record definition both halves are emitted from.

    `external` means the host shader owns the definition (a record that belongs to a layer this
    generator cannot emit into, e.g. a mechanism's own shared shader snippet). Such a record
    contributes its LAYOUT -- offsets, size, stride -- and emits no GLSL, so the block text compiles
    against the host's declaration; the `.block` stays the single source of truth for the numbers.
    """

    def __init__(self, name, external, line):
        self.name = name
        self.external = external
        self.line = line
        self.awaiting_brace = False
        self.members = []
        self.member_names = set()
        self.size = 0          # 0 until resolved: a declared record always ends up non-empty
        self.align = 1


class Field(object):
    def __init__(self, glsl_type, name, count, member, comment, line):
        self.glsl_type = glsl_type
        self.name = name
        self.count = count
        self.member = member
        self.comment = comment
        self.line = line
        self.offset = 0
        self.span = 0

    def member_declaration(self):
        return "%s%s" % (self.member, array_suffix(self.count))


def parse_block_header(code, display, lineno):
    """Parse `block <Name> [as <Instance>] [<clause> ...]` into the block descriptor.

    The clauses are scanned as whitespace-separated tokens rather than matched by one regular
    expression, so they may appear in any order and a misspelled one is a FATAL_ERROR that names it
    (an unknown clause silently ignored would become a block declared with the wrong form or the
    wrong binding -- exactly the class of drift this generator exists to remove).
    """
    if not code.endswith(";"):
        fail("%s:%d: the `block ...;` header must end with `;`" % (display, lineno))
    match = BLOCK_HEADER_LINE.match(code[:-1].rstrip())
    if not match:
        fail("%s:%d: cannot parse the `block` header `%s` (expected `block <GlslBlockName> "
             "[as <InstanceName>] [<clause> ...];`)" % (display, lineno, code))

    block = {
        "name": match.group(1),
        "instance": match.group(2),
        "cpp_prefix": None,
        "glsl_prefix": "",
        "form": None,
        "layout": None,
        "set": None,
        "binding": None,
        "access": None,
        "line": lineno,
    }

    tokens = match.group("rest").split()
    seen = set()

    def once(clause):
        if clause in seen:
            fail("%s:%d: the `%s` clause appears twice in the `block` header"
                 % (display, lineno, clause))
        seen.add(clause)

    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token in ("cppprefix", "glslprefix"):
            if index + 1 >= len(tokens):
                fail("%s:%d: `%s` needs an identifier" % (display, lineno, token))
            value = tokens[index + 1]
            if not IDENTIFIER.match(value):
                fail("%s:%d: `%s %s`: '%s' is not a valid identifier"
                     % (display, lineno, token, value, value))
            once(token)
            block["cpp_prefix" if token == "cppprefix" else "glsl_prefix"] = value
            index += 2
            continue
        if token in ("set", "binding"):
            if index + 1 >= len(tokens):
                fail("%s:%d: `%s` needs a decimal number or a macro name" % (display, lineno, token))
            value = tokens[index + 1]
            if not (UNSIGNED.match(value) or IDENTIFIER.match(value)):
                fail("%s:%d: `%s %s`: expected a decimal number or a macro name"
                     % (display, lineno, token, value))
            once(token)
            block[token] = value
            index += 2
            continue
        if token in FORMS:
            once("form")
            block["form"] = token
            index += 1
            continue
        if token in LAYOUTS:
            once("layout")
            block["layout"] = token
            index += 1
            continue
        if token in ACCESS:
            once("access")
            block["access"] = token
            index += 1
            continue
        fail("%s:%d: unknown clause `%s` in the `block` header (clauses: cppprefix, glslprefix, "
             "uniform | buffer | pushconstant, std140 | std430, set <n>, binding <n|macro>, "
             "readonly | writeonly)" % (display, lineno, token))

    form = block["form"] or "uniform"
    expected_layout = FORM_LAYOUT[form]
    layout_name = block["layout"] or expected_layout
    if layout_name != expected_layout:
        fail("%s:%d: a `%s` block is laid out %s in Vulkan; `%s` would emit a declaration no "
             "descriptor can be matched to. Drop the `%s` clause."
             % (display, lineno, form, expected_layout, layout_name, layout_name))
    block["form"] = form
    block["layout"] = LAYOUTS[layout_name]

    # The shipped shape of the ten existing blocks (`uniform`, std140, `GD_UBO_BINDING`, set 0): its
    # generated text stays word for word what it has always been. `cppprefix` / `glslprefix` do not
    # change the shader declaration, so they do not leave this shape; nor do the defaults filled in
    # below, which is why this is decided from the clauses as they were WRITTEN.
    block["legacy"] = (form == "uniform" and layout_name == "std140"
                       and block["binding"] is None and block["set"] is None
                       and block["access"] is None)

    if form == "pushconstant":
        for clause in ("binding", "set", "access"):
            if block[clause] is not None:
                fail("%s:%d: a `pushconstant` block has no %s: push constants are not "
                     "descriptor-backed, so drop the `%s` clause"
                     % (display, lineno, clause, clause))
    elif form == "uniform":
        if block["access"] is not None:
            fail("%s:%d: `%s` is an SSBO access qualifier; it is only valid on a `buffer` block"
                 % (display, lineno, block["access"]))
        if block["binding"] is None:
            block["binding"] = "GD_UBO_BINDING"
    elif block["binding"] is None:
        fail("%s:%d: a `buffer` (SSBO) block needs an explicit `binding <number|macro>`; this "
             "generator refuses to invent a descriptor slot" % (display, lineno))
    block["set"] = block["set"] or "0"

    # The `set`/`binding` a C++ mirror must agree with are constants when they are written as
    # numbers; a macro is the assembler's business and yields no constant.
    block["set_literal"] = UNSIGNED.match(block["set"]) is not None
    block["binding_literal"] = (block["binding"] is not None
                                and UNSIGNED.match(block["binding"]) is not None)
    return block


def parse(path, display):
    try:
        with open(path, "rb") as handle:
            body = handle.read()
    except OSError as error:
        fail("cannot read %s (%s)" % (display, error))
    if body.startswith(b"\xef\xbb\xbf"):
        body = body[3:]
    try:
        text = body.decode("utf-8")
    except UnicodeDecodeError as error:
        fail("%s is not valid UTF-8 (%s)" % (display, error))

    block = None
    structs = {}            # insertion-ordered: a record may only be used after it is declared
    fields = []
    field_names = set()
    member_names = set()
    open_struct = None
    for lineno, raw in enumerate(text.replace("\r\n", "\n").split("\n"), 1):
        code, _, comment = raw.partition("#")
        code = code.strip()
        comment = comment.strip()
        if not code:
            continue

        if open_struct is not None and open_struct.awaiting_brace:
            if not STRUCT_BRACE_LINE.match(code):
                fail("%s:%d: expected the `{` that opens struct '%s'"
                     % (display, lineno, open_struct.name))
            open_struct.awaiting_brace = False
            continue

        if open_struct is not None:
            match = STRUCT_FOOTER_LINE.match(code)
            if match:
                if not open_struct.members:
                    fail("%s:%d: struct '%s' declares no member"
                         % (display, lineno, open_struct.name))
                open_struct = None
                continue
            match = STRUCT_MEMBER_LINE.match(code)
            if not match:
                fail("%s:%d: cannot parse `%s` inside struct '%s' (expected "
                     "`<glslType> <Member>[<count>];` or a closing `};`)"
                     % (display, lineno, code, open_struct.name))
            glsl_type, name = match.group(1), match.group(2)
            if glsl_type not in SCALAR_VECTOR and glsl_type not in MATRIX_COLUMNS \
                    and glsl_type not in structs:
                fail("%s:%d: unsupported type '%s' in struct '%s' (supported built-ins: %s; a struct "
                     "type must be declared ABOVE the line that uses it)"
                     % (display, lineno, glsl_type, open_struct.name, ", ".join(SUPPORTED_TYPES)))
            if match.group(3) is not None and not match.group(3):
                fail("%s:%d: struct member '%s' cannot be a runtime-sized array (only the last "
                     "field of a `buffer` block may be unsized)" % (display, lineno, name))
            count = int(match.group(3)) if match.group(3) is not None else 0
            if match.group(3) is not None and count < 1:
                fail("%s:%d: an array length must be >= 1" % (display, lineno))
            if name in open_struct.member_names:
                fail("%s:%d: duplicate member '%s' in struct '%s'"
                     % (display, lineno, name, open_struct.name))
            open_struct.member_names.add(name)
            open_struct.members.append(Member(glsl_type, name, count, comment, lineno))
            continue

        if code.startswith("block") and (len(code) == 5 or not (code[5].isalnum() or code[5] == "_")):
            if block is not None:
                fail("%s:%d: the `block ...;` header must appear exactly once" % (display, lineno))
            block = parse_block_header(code, display, lineno)
            continue

        match = STRUCT_HEADER_LINE.match(code)
        if match:
            name = match.group(1)
            if name in SCALAR_VECTOR or name in MATRIX_COLUMNS:
                fail("%s:%d: struct name '%s' collides with the built-in type of that name"
                     % (display, lineno, name))
            if name in structs:
                fail("%s:%d: struct '%s' is declared twice" % (display, lineno, name))
            struct = Struct(name, match.group(2) is not None, lineno)
            struct.awaiting_brace = match.group(3) is None
            structs[name] = struct
            open_struct = struct
            continue

        match = FIELD_LINE.match(code)
        if not match:
            fail("%s:%d: cannot parse `%s` (expected `block <Name> [as <Instance>] [<clause> ...];`, "
                 "`struct <Name> [external] { ... };` or `<type> <Field>[<count>] [as <Member>];`)"
                 % (display, lineno, code))
        if block is None:
            fail("%s:%d: the first declaration must be the `block ...;` header"
                 % (display, lineno))

        glsl_type, name = match.group(1), match.group(2)
        if glsl_type not in SCALAR_VECTOR and glsl_type not in MATRIX_COLUMNS \
                and glsl_type not in structs:
            fail("%s:%d: unsupported type '%s' (supported built-ins: %s; a struct type must be "
                 "declared ABOVE the line that uses it)"
                 % (display, lineno, glsl_type, ", ".join(SUPPORTED_TYPES)))
        count = 0
        if match.group(3) is not None:
            if not match.group(3):
                count = RUNTIME
            else:
                count = int(match.group(3))
                if count < 1:
                    fail("%s:%d: an array length must be >= 1" % (display, lineno))
        if not IDENTIFIER.match(name):
            fail("%s:%d: '%s' is not a valid C++ member name" % (display, lineno, name))

        member = match.group(4) if match.group(4) is not None else block["glsl_prefix"] + name
        if name in field_names:
            fail("%s:%d: duplicate field '%s'" % (display, lineno, name))
        if member in member_names:
            fail("%s:%d: duplicate GLSL member '%s'" % (display, lineno, member))
        field_names.add(name)
        member_names.add(member)
        fields.append(Field(glsl_type, name, count, member, comment, lineno))

    if open_struct is not None:
        if open_struct.awaiting_brace:
            fail("%s: struct '%s' is missing its opening `{`" % (display, open_struct.name))
        fail("%s: struct '%s' is never closed with `};`" % (display, open_struct.name))
    if block is None:
        fail("%s: no `block <GlslBlockName> [as <InstanceName>] [<clause> ...];` header" % display)
    if not fields:
        fail("%s: the block declares no field" % display)
    if block["cpp_prefix"] is None:
        block["cpp_prefix"] = os.path.splitext(os.path.basename(path))[0]
    if not IDENTIFIER.match(block["cpp_prefix"]):
        fail("%s: cpp prefix '%s' is not a valid C++ identifier"
             % (display, block["cpp_prefix"]))

    runtime = [field for field in fields if field.count == RUNTIME]
    if runtime:
        first = runtime[0]
        if block["form"] != "buffer":
            fail("%s: field '%s' is a runtime-sized array, which only a `buffer` (SSBO) block can "
                 "declare; a `%s` block needs a fixed length"
                 % (display, first.name, block["form"]))
        if len(runtime) > 1 or fields[-1] is not first:
            fail("%s: field '%s' is a runtime-sized array: GLSL allows only the LAST member of a "
                 "storage block to be unsized, and only one of them"
                 % (display, first.name))
    runtime_field = runtime[0] if runtime else None

    # A record nothing reaches would emit dead GLSL into every shader that splices the block, and is
    # almost always a rename that missed: refuse it instead of carrying it silently.
    used = set()

    def mark(struct):
        if struct.name in used:
            return
        used.add(struct.name)
        for member in struct.members:
            if member.glsl_type in structs:
                mark(structs[member.glsl_type])

    for field in fields:
        if field.glsl_type in structs:
            mark(structs[field.glsl_type])
    unused = [name for name in structs if name not in used]
    if unused:
        fail("%s: struct(s) %s declared but never used by a block field (delete the declaration or "
             "add the field that stores it)"
             % (display, ", ".join("'%s'" % name for name in unused)))

    # The generator emits the definition of every record it owns, recursively, so a record it does
    # NOT own cannot be embedded in one it does: the host's definition would arrive after this text.
    for struct in structs.values():
        if struct.external:
            continue
        for member in struct.members:
            inner = structs.get(member.glsl_type)
            if inner is not None and inner.external:
                fail("%s: struct '%s' embeds the EXTERNAL record '%s' (member '%s'); a record the host "
                     "shader defines cannot be part of a record this generator emits -- declare '%s' "
                     "here too, or make '%s' external"
                     % (display, struct.name, inner.name, member.name, inner.name, struct.name))
    return block, structs, fields, runtime_field


def element_metrics(glsl_type, structs, rule, display, stack):
    """(size, alignment) of ONE element of `glsl_type` -- a built-in, or a resolved record."""
    if glsl_type in SCALAR_VECTOR:
        return SCALAR_VECTOR[glsl_type]
    if glsl_type in MATRIX_COLUMNS:
        columns = MATRIX_COLUMNS[glsl_type]
        column_size, column_align = SCALAR_VECTOR["vec%d" % columns]
        # A matrix is an array of COLUMNS, so it obeys the array rule of the layout in force: a
        # `mat2` is two `vec2` columns (16 B in std430, 32 B in std140, whose column stride is 16),
        # a `mat4` is four 16 B columns (64 B in both).
        return rule.array_stride(column_size, column_align) * columns, column_align
    struct = structs[glsl_type]
    resolve_struct(struct, structs, rule, display, stack)
    return struct.size, struct.align


def resolve_struct(struct, structs, rule, display, stack):
    """Assign every member of `struct` its record-relative offset and return its size/alignment."""
    if struct.size:
        return
    if struct.name in stack:
        fail("%s: struct '%s' contains itself" % (display, struct.name))
    stack.append(struct.name)
    offset = 0
    alignment = 1
    for member in struct.members:
        size, align = element_metrics(member.glsl_type, structs, rule, display, stack)
        if member.count:
            size = rule.array_stride(size, align) * member.count
            align = rule.array_align(align)
        offset = align_up(offset, align)
        member.offset = offset
        member.span = size
        offset += size
        alignment = max(alignment, align)
    stack.pop()
    # std140 rule 6: a record's base alignment is its largest member alignment ROUNDED UP TO A VEC4
    # (16 B), and the record is padded to it. std430 uses the largest member alignment as is, which
    # is exactly what makes an SSBO record tightly packed.
    struct.align = rule.record_align(alignment)
    struct.size = align_up(offset, struct.align)


def layout(fields, structs, rule, display):
    """The ONE pass: assigns `offset`/`span` to every field and returns the block's size."""
    offset = 0
    alignment = 1
    for field in fields:
        size, align = element_metrics(field.glsl_type, structs, rule, display, [])
        if field.count == RUNTIME:
            # An unsized array contributes no byte of its own; the block's size is where it BEGINS,
            # which is the fixed header a descriptor range (or a push constant range) covers.
            offset = align_up(offset, align)
            field.offset = offset
            field.span = 0
            alignment = max(alignment, align)
            continue
        if field.count:
            # std140: an array's element stride is its element size rounded up to 16, and the array
            # itself is aligned to 16 -- `vec4 x[4]`, `float x[4]` and `Record x[4]` all stride 16.
            # std430: the stride is the element size rounded up to the element's OWN alignment
            # (`float[]` 4, `vec2[]` 8, `vec3[]` 16, `vec4[]` 16, `mat4[]` 64, `Record[]` its
            # tightly packed size), and the array is aligned to its element alignment.
            size = rule.array_stride(size, align) * field.count
            align = rule.array_align(align)
        offset = align_up(offset, align)
        field.offset = offset
        field.span = size
        offset += size
        alignment = max(alignment, align)
    return align_up(offset, alignment)


def emitted_records(fields, structs):
    """The records the block's GLSL must DEFINE, in declaration order (a valid GLSL order)."""
    emitted = set()

    def collect(struct):
        # An EXTERNAL record -- and everything it embeds -- is defined by the host shader: this
        # generator owns its numbers, not its text.
        if struct.name in emitted or struct.external:
            return
        emitted.add(struct.name)
        for member in struct.members:
            if member.glsl_type in structs:
                collect(structs[member.glsl_type])

    for field in fields:
        if field.glsl_type in structs:
            collect(structs[field.glsl_type])
    return [struct for name, struct in structs.items() if name in emitted]


def external_records(fields, structs, rule):
    """The EXTERNAL records this block reads, in first-use order (documented in the GLSL text)."""
    seen = []

    def collect(struct):
        if struct.name in [entry.name for entry in seen]:
            return
        for member in struct.members:
            if member.glsl_type in structs:
                collect(structs[member.glsl_type])
        seen.append(struct)

    for field in fields:
        if field.glsl_type in structs:
            collect(structs[field.glsl_type])
    return [struct for struct in seen if struct.external]


def struct_glsl_lines(struct):
    lines = ["struct %s" % struct.name, "{"]
    for member in struct.members:
        line = "  %s %s;" % (member.glsl_type, member.declaration())
        if member.comment:
            line += "  // " + member.comment
        lines.append(line)
    lines.append("};")
    return lines


def block_declaration(block):
    """The `layout(...) <qualifier> <Name>` line, per block form (the ONE place it is spelled)."""
    if block["form"] == "pushconstant":
        return "layout(push_constant, %s) uniform %s" % (block["layout"].name, block["name"])
    qualifiers = [block["layout"].name,
                  "set = %s" % block["set"],
                  "binding = %s" % block["binding"]]
    if block["form"] == "buffer":
        access = (block["access"] + " ") if block["access"] else ""
        return "layout(%s) %sbuffer %s" % (", ".join(qualifiers), access, block["name"])
    return "layout(%s) uniform %s" % (", ".join(qualifiers), block["name"])


def glsl_text(block, fields, structs, rule, display):
    lines = [
        "// %s -- generated from %s; edit the .block, not this line."
        % (block["name"], display),
    ]
    for struct in emitted_records(fields, structs):
        lines.extend(struct_glsl_lines(struct))
        # A blank line between the record and whatever follows keeps the emitted text readable and
        # cannot change any offset: the layout is computed from the declarations, not from the text.
        lines.append("")
    for struct in external_records(fields, structs, rule):
        lines.append("// `struct %s` (%d B, %d B stride) is declared by the HOST shader: the .block "
                     "owns its layout only."
                     % (struct.name, struct.size, rule.record_stride(struct.size, struct.align)))
    lines.append(block_declaration(block))
    lines.append("{")
    for field in fields:
        line = "  layout(offset = %d) %s %s;" % (
            field.offset, field.glsl_type, field.member_declaration())
        if field.comment:
            line += "  // " + field.comment
        lines.append(line)
    instance = (" " + block["instance"]) if block["instance"] else ""
    lines.append("}%s;" % instance)
    return "\n".join(lines) + "\n"


def split_chunks(data, limit):
    """Cut `data` into chunks of at most `limit` bytes, preferring line ends (MSVC C2026)."""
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
            take = newline + 1
        else:
            take = limit
            while take > 1 and (data[position + take] & 0xC0) == 0x80:
                take -= 1
        chunks.append(data[position:position + take])
        position += take
    return chunks


def declare_constants(names, name, display):
    """Register one generated C++ constant, refusing a name two fields would both produce."""
    if name in names:
        fail("%s: the generated constant '%s' would be declared twice (two different fields or "
             "members compose the same name); rename one of them" % (display, name))
    names.add(name)


def record_constant_lines(prefix, suffix, label, absolute, struct, structs, rule,
                          lines, names, display):
    """Append the constants of ONE record-valued entity, recursing into its record-typed members.

    `absolute` is the entity's byte offset in the block, so every member constant is the absolute
    offset of that member inside element 0 -- the value `offsetof` reports on the C++ mirror.
    """
    lines.append("// record %s: struct %s -- %d B per element, %d B array stride (%s)."
                 % (label, struct.name, struct.size,
                    rule.record_stride(struct.size, struct.align), rule.name))
    name = "K%sStructBytes_%s" % (prefix, suffix)
    declare_constants(names, name, display)
    lines.append("inline constexpr std::uint32_t %s = %du;" % (name, struct.size))
    name = "K%sStride_%s" % (prefix, suffix)
    declare_constants(names, name, display)
    lines.append("inline constexpr std::uint32_t %s = %du;"
                 % (name, rule.record_stride(struct.size, struct.align)))
    for member in struct.members:
        member_suffix = "%s_%s" % (suffix, member.name)
        member_label = "%s.%s" % (label, member.declaration())
        lines.append("// %s -- record offset %d; %s"
                     % (member_label, member.offset, member.comment or "(no comment)"))
        name = "K%sOffset_%s" % (prefix, member_suffix)
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;"
                     % (name, absolute + member.offset))
        name = "K%sSpan_%s" % (prefix, member_suffix)
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;" % (name, member.span))
        inner = structs.get(member.glsl_type)
        if inner is not None:
            record_constant_lines(prefix, member_suffix, member_label,
                                  absolute + member.offset, inner, structs, rule,
                                  lines, names, display)


def block_size_comment(block, runtime_field):
    """The sentence above `K<Prefix>BlockBytes` -- it says what that number MEANS for this form."""
    layout_name = block["layout"].name
    if block["legacy"] or (block["form"] == "uniform" and not runtime_field):
        return ("// The whole %s block: the end of the last field, rounded up to its largest "
                "alignment." % layout_name)
    if block["form"] == "pushconstant":
        return ("// The PUSH CONSTANT range: %s, the end of the last field rounded up to the block's "
                "largest alignment (std430 has no 16 B floor). This number is the "
                "`VkPushConstantRange::size` to declare." % layout_name)
    if runtime_field is not None:
        return ("// The %s block's FIXED header: the offset of the runtime-sized array `%s` (that "
                "array is unbounded, so it contributes no byte here)."
                % (layout_name, runtime_field.member))
    return ("// The whole %s block: the end of the last field, rounded up to the block's largest "
            "alignment (std430 has no 16 B floor)." % layout_name)


def header_prologue(block, prefix, display):
    """The provenance paragraph -- the shipped wording for a legacy block, an accurate one otherwise."""
    layout_name = block["layout"].name
    if block["legacy"]:
        return [
            "#pragma once",
            "// GENERATED from %s -- do not edit; edit the .block instead." % display,
            "//",
            "// ONE std140 pass (maho_generate_ubo_layout, cmake/MahoUboLayout.cmake) produced everything",
            "// below: the C++ offsets AND the `layout(offset = N)` inside K%sBlockGlsl are the same"
            % prefix,
            "// numbers, so there is no second implementation of the rule that could drift from this one.",
            "// GPUDrivenInternal.h pins every offset against the compiler's own `offsetof` with a",
            "// `static_assert`, which is what turns a reordering of the .block into a BUILD failure.",
            "//",
            "// NO `#include` on purpose: this header is included INSIDE the namespace that owns the",
            "// block's C++ record (`namespace Maho::GPUDriven::Detail`), exactly like the",
            "// `Shaders/*.glsl.h` headers. A standard header pulled in there would be a namespace",
            "// pollution bug, so the includer owns its own <cstdint>.",
        ]
    return [
        "#pragma once",
        "// GENERATED from %s -- do not edit; edit the .block instead." % display,
        "//",
        "// ONE %s pass (maho_generate_ubo_layout, cmake/MahoUboLayout.cmake) produced everything"
        % layout_name,
        "// below: the C++ offsets AND the `layout(offset = N)` inside K%sBlockGlsl are the same"
        % prefix,
        "// numbers, so there is no second implementation of the rule that could drift from this one.",
        "// The C++ mirror of this block pins every offset against the compiler's own `offsetof` with",
        "// a `static_assert`, which is what turns a reordering of the .block into a BUILD failure.",
        "//",
        "// NO `#include` on purpose: this header is included INSIDE the namespace that owns the",
        "// block's C++ record, exactly like the `Shaders/*.glsl.h` headers. A standard header pulled",
        "// in there would be a namespace pollution bug, so the includer owns its own <cstdint>.",
    ]


def glsl_placement_lines(block):
    """The paragraph above `K<Prefix>BlockGlsl` -- how this form is spliced and bound."""
    if block["legacy"]:
        return [
            "// The GLSL declaration, spliced at FILE SCOPE by the shader assembler",
            "// (`BuildFragmentShaderSource` in GPUDrivenModule.cpp) before the body that reads `%s`."
            % block["instance"],
            "// `GD_UBO_BINDING` is a MACRO the assembler emits from `GPUDrivenEnvironmentBinding()`: the",
            "// same function the descriptor-set layout and the bind call read, so the three spellings",
            "// cannot disagree and no binding number is hard-coded in the shader text.",
        ]
    lines = [
        "// The GLSL declaration, spliced at FILE SCOPE at the `//@MAHO_UBO_BLOCK@` marker",
        "// (the ONE splice point: the assembler replaces that line with this text, so the block is",
        "// declared exactly where its users need it, and nowhere else).",
    ]
    if block["form"] == "pushconstant":
        lines.append("// A PUSH CONSTANT block: no descriptor, no binding -- `K%sBlockBytes` is the "
                     "`VkPushConstantRange::size`." % block["cpp_prefix"])
    elif block["binding_literal"]:
        lines.append("// `binding` is a LITERAL here, and `K%sBinding` is the SAME number the C++ "
                     "descriptor-set layout binds, so neither side holds a copy that can drift."
                     % block["cpp_prefix"])
    else:
        lines.append("// `binding` is the MACRO `%s`, which the shader assembler defines at the "
                     "splice position: the descriptor-set layout and the bind call read the same "
                     "source, so no number is hard-coded in the shader text." % block["binding"])
    return lines


def header_text(block, fields, structs, block_bytes, glsl, display, limit, runtime_field):
    prefix = block["cpp_prefix"]
    lines = header_prologue(block, prefix, display)
    lines.extend([
        "",
        block_size_comment(block, runtime_field),
        "inline constexpr std::uint32_t K%sBlockBytes = %du;" % (prefix, block_bytes),
    ])
    names = set()
    declare_constants(names, "K%sBlockBytes" % prefix, display)
    if block["set_literal"] and not block["legacy"] and block["form"] != "pushconstant":
        lines.append("// The descriptor set `K%sBlockGlsl` declares, as a C++ constant." % prefix)
        name = "K%sSet" % prefix
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;" % (name, int(block["set"])))
    if block["binding_literal"] and not block["legacy"]:
        lines.append("// The descriptor binding `K%sBlockGlsl` declares: one number shared by the "
                     "shader and the descriptor-set layout." % prefix)
        name = "K%sBinding" % prefix
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;" % (name, int(block["binding"])))
    lines.extend([
        "",
        "// Per-field offsets and spans, in declaration order (the order the GLSL block below uses).",
    ])
    for field in fields:
        lines.append("// %s%s -- %s" % (
            field.member,
            array_suffix(field.count),
            field.comment if field.comment else "(no comment)"))
        name = "K%sOffset_%s" % (prefix, field.name)
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;" % (name, field.offset))
        name = "K%sSpan_%s" % (prefix, field.name)
        declare_constants(names, name, display)
        lines.append("inline constexpr std::uint32_t %s = %du;" % (name, field.span))
        struct = structs.get(field.glsl_type)
        if struct is not None:
            if struct.external:
                lines.append(
                    "// %s stores the EXTERNAL record %s: its definition belongs to the host shader, "
                    "so only its layout is emitted here."
                    % (field.member_declaration(), struct.name))
            # The label names ELEMENT 0, because every member offset is the absolute offset of that
            # member in element 0 -- the quantity the mirror's `offsetof` reports.
            record_constant_lines(prefix, field.name,
                                  field.member + ("[0]" if field.count else ""),
                                  field.offset, struct, structs, block["layout"],
                                  lines, names, display)
    if runtime_field is not None:
        lines.extend([
            "",
            "// `%s` is the runtime-sized array: its offset is the first byte AFTER the fixed header, "
            "and" % runtime_field.member,
            "// `K%sBlockBytes` above is exactly that offset. Nothing is allocated for it here."
            % prefix,
        ])
    if any(field.glsl_type in structs for field in fields):
        lines.extend([
            "",
            "// Every `<Entity>` above is `<Field>` or `<Field>_<Member>`, and its Offset is the",
            "// ABSOLUTE byte offset inside the block of that member of element 0 -- exactly what",
            "// `offsetof(FBlock, Field[0].Member)` reports, so the C++ mirror of a record is pinned by",
            "// the same numbers the generated GLSL declares.",
        ])
    lines.append("")
    lines.extend(glsl_placement_lines(block))
    lines.append("inline constexpr const char* K%sBlockGlsl =" % prefix)
    chunks = split_chunks(glsl, limit) or [b""]
    body = []
    for index, chunk in enumerate(chunks):
        if index:
            body.append(b" ")
        body.append(b'R"' + DELIMITER + b"(" + chunk + b")" + DELIMITER + b'"')
    body.append(b";\n")
    return ("\n".join(lines)).encode("utf-8") + b"\n" + b"".join(body)


def main(argv):
    if len(argv) not in (4, 5):
        fail("usage: <input.block> <output.generated.h> <display-path> [chunk-limit]")
    source_path, output_path, display = argv[1:4]
    limit = int(argv[4]) if len(argv) == 5 else DEFAULT_CHUNK
    if limit < 256:
        fail("chunk limit %d is too small to be useful" % limit)

    block, structs, fields, runtime_field = parse(source_path, display)
    rule = block["layout"]
    block_bytes = layout(fields, structs, rule, display)
    glsl = glsl_text(block, fields, structs, rule, display).encode("utf-8")
    if b")" + DELIMITER + b'"' in glsl:
        fail("%s emits a GLSL snippet containing the raw-string terminator )%s\""
             % (display, DELIMITER.decode()))

    payload = header_text(block, fields, structs, block_bytes, glsl, display, limit, runtime_field)
    directory = os.path.dirname(output_path)
    if directory:
        os.makedirs(directory, exist_ok=True)

    # Content-identical output is left untouched: rewriting the same bytes would only bump the
    # header's mtime, recompile every TU that includes it, and turn an unrelated CMakeLists edit
    # into a full plugin rebuild. The header is a pure function of the .block and the chunk limit.
    description = "%s %s" % (block["form"], rule.name)
    try:
        with open(output_path, "rb") as handle:
            if handle.read() == payload:
                sys.stdout.write("[maho_ubo_layout] %s -> %s (%d field(s), %d B, %s, unchanged)\n"
                                 % (display, os.path.basename(output_path), len(fields),
                                    block_bytes, description))
                return
    except OSError:
        pass

    temporary_path = output_path + ".tmp"
    with open(temporary_path, "wb") as handle:
        handle.write(payload)
    os.replace(temporary_path, output_path)     # atomic: a cancelled build never leaves half a header

    sys.stdout.write("[maho_ubo_layout] %s -> %s (%d field(s), %d B, %s)\n"
                     % (display, os.path.basename(output_path), len(fields), block_bytes,
                        description))


if __name__ == "__main__":
    main(sys.argv)
]==])

# Written only when its content actually changes: the tool is a dependency of every generated header,
# so rewriting it on each configure would regenerate every block and recompile every TU that includes
# one, turning an unrelated `CMakeLists.txt` edit into a full plugin rebuild.
if(EXISTS "${MAHO_UBO_LAYOUT_TOOL}")
	file(READ "${MAHO_UBO_LAYOUT_TOOL}" _maho_ubo_layout_tool_existing)
else()
	set(_maho_ubo_layout_tool_existing "")
endif()
if(NOT _maho_ubo_layout_tool_existing STREQUAL _maho_ubo_layout_tool_source)
	file(WRITE "${MAHO_UBO_LAYOUT_TOOL}" "${_maho_ubo_layout_tool_source}")
endif()

# ── maho_generate_ubo_layout ───────────────────────────────────────────────────────────────────

function(_maho_ubo_layout_append_include_directory target directory visibility)
	# Idempotent: a plugin may call maho_generate_ubo_layout once per sub-module.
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

# Creates the ordering-only driver target once per plugin, after every call for that target has
# contributed its outputs (deferred to the end of the directory scope).
function(_maho_ubo_layout_flush target)
	get_property(_outputs GLOBAL PROPERTY "MAHO_UBO_LAYOUTS_${target}")
	if(NOT _outputs)
		return()
	endif()

	set(_driver "MahoUboLayouts_${target}")
	if(NOT TARGET ${_driver})
		add_custom_target(${_driver} DEPENDS ${_outputs})
	endif()
	add_dependencies(${target} ${_driver})
	set_property(GLOBAL APPEND PROPERTY MAHO_UBO_LAYOUT_TARGETS "${target}")

	# Export the build-side directory through the header-only `<t>.Interfaces` target as well. A
	# generated header is normally reached through a PRIVATE header of this plugin
	# (`GPUDrivenInternal.h`), but `GPUDrivenShaders.h` is ALSO included by test translation units of
	# `MahoSandbox` (through a relative path) and defines an inline assembler that splices the generated
	# GLSL text. Those TUs link only `<t>.Interfaces`, so without this export the quoted include inside
	# that header resolves in the plugin and fails everywhere else -- a C1083 in a project that does not
	# mention UBO layouts at all. Exactly the reason `maho_embed_shaders` exports its directory here too.
	get_property(_export_dirs GLOBAL PROPERTY "MAHO_UBO_LAYOUT_DIRS_${target}")
	if(TARGET ${target}.Interfaces)
		foreach(_directory IN LISTS _export_dirs)
			_maho_ubo_layout_append_include_directory(
				${target}.Interfaces "${_directory}" INTERFACE)
		endforeach()
	elseif(_export_dirs)
		message(STATUS
			"[Maho] maho_generate_ubo_layout(${target}): no '${target}.Interfaces' target exists; the "
			"generated headers stay private to this plugin.")
	endif()
endfunction()

# -- Consumer ordering (the same gap `MahoShaderHeader.cmake` closes) ------------------------------
#
# `add_dependencies(<plugin> MahoUboLayouts_<plugin>)` (in the flush above) orders the PLUGIN against
# its own generated headers, but says nothing about the CONSUMERS of those headers. A consumer links
# the header-only `<plugin>.Interfaces` target, which carries the include DIRECTORY and has NO build
# step, so nothing orders "generate `GeneratedUboLayout/<Name>.generated.h`" before "compile the TU
# that includes it". On a tree where the header does not exist yet (a fresh build directory, or any
# configure after a `.block` / this module changed) that consumer fails with C1083 in a project that
# never mentions UBO layouts at all -- observed with `ScriptBindings` (through `VFX.Interfaces`) and
# with `MahoAgentBus` (through `Terrain.Interfaces` -> `VirtualTexture.Interfaces`).
#
# WHICH targets are affected is NOT "the ones whose `LINK_LIBRARIES` names the producer". The include
# directory propagates down the WHOLE link graph, so a target that reaches `<t>.Interfaces` three hops
# away -- `MahoGamePlayer -> RenderKit.Interfaces -> Atmosphere.Interfaces`, `MahoAgentBus ->
# Terrain.Interfaces -> VirtualTexture.Interfaces` -- sees the generated directory and needs the very
# same ordering edge. Matching only the consumer's own `LINK_LIBRARIES` (what this function used to
# do) leaves exactly those consumers uncovered, and they are the majority: a deep chain is the normal
# shape here, because every `maho_add_plugin` re-exports its `INTERFACE_DEPS` through `<t>.Interfaces`.
# So the pass below walks the link CLOSURE of every consumer, once, and matches the producers inside
# it -- which is also why the fix cannot rot when a new plugin is inserted into the middle of a chain.
#
# It cannot be fixed inside `maho_generate_ubo_layout`: the consumer may be configured later in the
# tree. This file is included from the top-level `CMakeLists.txt` before any `add_subdirectory`, so a
# deferred call registered here runs once the root scope ends, when every target exists -- and after
# every per-directory flush has created its `MahoUboLayouts_<t>` driver target. That is why the pass
# below may treat `MAHO_UBO_LAYOUT_TARGETS` as complete: every call site today sits in a plugin's own
# directory scope, whose deferrals run before the root's.

function(_maho_ubo_layout_collect_targets out directory)
	set(_targets "")
	get_property(_local DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
	if(_local)
		list(APPEND _targets ${_local})
	endif()
	get_property(_children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
	foreach(_child IN LISTS _children)
		_maho_ubo_layout_collect_targets(_nested "${_child}")
		if(_nested)
			list(APPEND _targets ${_nested})
		endif()
	endforeach()
	set(${out} "${_targets}" PARENT_SCOPE)
endfunction()

# Normalises ONE `LINK_LIBRARIES` / `INTERFACE_LINK_LIBRARIES` entry to the name of a target of this
# build, or "" when the entry is not one. The shapes CMake actually writes into those properties:
#
#   `VFX.Interfaces`                  a plain target name -- the normal case;
#   `Maho::VFX`                       an ALIAS name (`maho_add_interface_plugin`'s frozen targets are
#                                     regularly aliased); resolved through `ALIASED_TARGET`;
#   `$<LINK_ONLY:Name>`               a PRIVATE dependency of an INTERFACE library (CMake records it
#                                     with the wrapper still attached) -- peeled off below;
#   `$<BUILD_INTERFACE:Name>`         the same, for the build-interface-only half;
#   `x.lib` / `/abs/path/x.lib`       an import library or a path: a FILE, never a target;
#   `$<TARGET_FILE:Name>` / `-lfoo`   any other generator expression / a raw link flag: not a target.
#
# `if(TARGET)` is the authority on the last step: a name that does not resolve is something this build
# cannot order, and guessing at it would let a typo become a silent missing edge (or a configure
# error in a module whose whole job is to be the last word on build order).
function(_maho_ubo_layout_link_target out entry)
	set(${out} "" PARENT_SCOPE)
	set(_pending "${entry}")
	# The wrappers are plain text at configure time (a property is not evaluated as a generator
	# expression), so peeling them is a loop over the prefix, not a recursive property read.
	while(_pending MATCHES "^\\$<(LINK_ONLY|BUILD_INTERFACE):(.*)>$")
		set(_pending "${CMAKE_MATCH_2}")
	endwhile()
	if(NOT _pending OR _pending MATCHES "\\$<")
		return()
	endif()
	if(_pending MATCHES "[/\\\\]" OR _pending MATCHES "\\.(lib|a|so|dylib|tbd|obj)$")
		return()
	endif()
	if(NOT TARGET "${_pending}")
		return()
	endif()
	get_target_property(_alias_of "${_pending}" ALIASED_TARGET)
	if(_alias_of)
		set(_pending "${_alias_of}")
	endif()
	set(${out} "${_pending}" PARENT_SCOPE)
endfunction()

# Every target `start` reaches through `target_link_libraries` / `INTERFACE_LINK_LIBRARIES`,
# transitively, INCLUDING `start` itself. Breadth-first over the two properties, so a consumer is
# matched no matter how many header-only `.Interfaces` targets sit between it and the producer.
#
# The closure is walked through INTERFACE libraries as well: they never compile anything, but they are
# exactly the nodes that carry an include directory from one plugin to the next, so stopping at them
# would reproduce the direct-link-only bug this pass replaces.
function(_maho_ubo_layout_link_closure out start)
	set(_seen "${start}")
	set(_queue "${start}")
	while(_queue)
		list(POP_FRONT _queue _current)
		foreach(_property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
			get_target_property(_entries "${_current}" ${_property})
			if(NOT _entries)
				continue()
			endif()
			foreach(_entry IN LISTS _entries)
				_maho_ubo_layout_link_target(_linked "${_entry}")
				if(NOT _linked OR "${_linked}" IN_LIST _seen)
					continue()
				endif()
				list(APPEND _seen "${_linked}")
				list(APPEND _queue "${_linked}")
			endforeach()
		endforeach()
	endwhile()
	set(${out} "${_seen}" PARENT_SCOPE)
endfunction()

function(_maho_ubo_layout_finalize)
	get_property(_producers GLOBAL PROPERTY MAHO_UBO_LAYOUT_TARGETS)
	if(NOT _producers)
		return()
	endif()
	list(REMOVE_DUPLICATES _producers)

	_maho_ubo_layout_collect_targets(_all "${CMAKE_SOURCE_DIR}")

	# Only a target with a build step can be ordered, and only a target with a build step compiles an
	# include: an INTERFACE library has neither, and a UTILITY target (a custom target -- including the
	# `MahoUboLayouts_*` / `MahoShaderHeaders_*` driver targets themselves) feeds no compiler.
	set(_consumers "")
	foreach(_candidate IN LISTS _all)
		get_target_property(_type "${_candidate}" TYPE)
		if(NOT _type OR _type STREQUAL "INTERFACE_LIBRARY" OR _type STREQUAL "UTILITY")
			continue()
		endif()
		list(APPEND _consumers "${_candidate}")
	endforeach()

	set(_edges 0)
	foreach(_consumer IN LISTS _consumers)
		# Once per consumer, not once per (consumer, producer) pair: the link graph is walked ~130
		# times below instead of ~130 x `producers`, which keeps configure time flat as blocks are added.
		_maho_ubo_layout_link_closure(_reachable "${_consumer}")
		get_target_property(_includes "${_consumer}" INCLUDE_DIRECTORIES)
		if(NOT _includes)
			set(_includes "")
		endif()

		foreach(_producer IN LISTS _producers)
			if(_consumer STREQUAL _producer)
				continue()
			endif()
			set(_driver "MahoUboLayouts_${_producer}")
			if(NOT TARGET ${_driver})
				# `maho_generate_ubo_layout` attached no output to this target; there is no step to order.
				continue()
			endif()

			# A consumer reaches the generated directory through the header-only `.Interfaces` target
			# (the normal case) or through the plugin itself (a sample that links the DLL). Either one
			# anywhere in the closure is a C1083 waiting for the next clean build.
			set(_needs FALSE)
			foreach(_provider "${_producer}.Interfaces" "${_producer}")
				if("${_provider}" IN_LIST _reachable)
					set(_needs TRUE)
					break()
				endif()
			endforeach()

			# Belt and braces: a target that names the build-side directory DIRECTLY (the configure-order
			# fallbacks in `Plugins/Rendering/SurfaceCache` / `Plugins/Rendering/VoxelSDF` reach another plugin's `Public/`
			# that way) also compiles a generated header, and no link edge can order that one.
			if(NOT _needs)
				get_property(_directories GLOBAL PROPERTY "MAHO_UBO_LAYOUT_DIRS_${_producer}")
				foreach(_directory IN LISTS _directories)
					if("${_directory}" IN_LIST _includes)
						set(_needs TRUE)
						break()
					endif()
				endforeach()
			endif()

			if(_needs)
				add_dependencies(${_consumer} ${_driver})
				math(EXPR _edges "${_edges} + 1")
			endif()
		endforeach()
	endforeach()

	if(_edges GREATER 0)
		list(LENGTH _producers _producer_count)
		message(STATUS
			"[Maho] UBO layout ordering: ${_edges} consumer dependency edge(s) over "
			"${_producer_count} block producer(s)")
	endif()
endfunction()

cmake_language(DEFER CALL _maho_ubo_layout_finalize)

function(maho_generate_ubo_layout)
	cmake_parse_arguments(ARG "" "TARGET" "BLOCKS" ${ARGN})

	if(NOT ARG_TARGET)
		message(FATAL_ERROR "maho_generate_ubo_layout: TARGET is required.")
	endif()
	if(NOT TARGET ${ARG_TARGET})
		message(FATAL_ERROR "maho_generate_ubo_layout: unknown target '${ARG_TARGET}'.")
	endif()
	get_target_property(_target_type ${ARG_TARGET} TYPE)
	if(_target_type STREQUAL "INTERFACE_LIBRARY")
		message(FATAL_ERROR
			"maho_generate_ubo_layout(${ARG_TARGET}): an INTERFACE library has no build step to hang "
			"the generation on; call it on the plugin target that compiles the block's users.")
	endif()

	if(NOT ARG_BLOCKS)
		message(FATAL_ERROR
			"maho_generate_ubo_layout(${ARG_TARGET}): BLOCKS is required (one or more '.block' files).")
	endif()

	# A quoted include resolves next to the INCLUDING file first, so a checked-in
	# `<Name>.generated.h` would win over the generated one and this generator would silently do
	# nothing. R22 documents the same trap for `.glsl.h`.
	file(GLOB_RECURSE _stale_headers CONFIGURE_DEPENDS
		"${CMAKE_CURRENT_SOURCE_DIR}/*.generated.h")
	if(_stale_headers)
		string(REPLACE ";" "\n  " _stale_list "${_stale_headers}")
		message(FATAL_ERROR
			"maho_generate_ubo_layout(${ARG_TARGET}): ${CMAKE_CURRENT_SOURCE_DIR} contains a "
			"checked-in '.generated.h':\n  ${_stale_list}\n"
			"A generated header belongs in the build directory only (it would shadow the generated "
			"one). Delete it and keep the '.block' that produces it.")
	endif()

	set(_output_directory "${CMAKE_CURRENT_BINARY_DIR}/GeneratedUboLayout")
	set(_outputs "")
	set(_stems "")

	foreach(_block IN LISTS ARG_BLOCKS)
		get_filename_component(_absolute "${_block}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
		if(NOT EXISTS "${_absolute}")
			message(FATAL_ERROR
				"maho_generate_ubo_layout(${ARG_TARGET}): BLOCKS entry '${_block}' does not exist "
				"(resolved to '${_absolute}').")
		endif()
		get_filename_component(_extension "${_absolute}" EXT)
		if(NOT _extension STREQUAL ".block")
			message(FATAL_ERROR
				"maho_generate_ubo_layout(${ARG_TARGET}): '${_block}' is not a '.block' file.")
		endif()

		get_filename_component(_stem "${_absolute}" NAME_WE)
		if(NOT _stem MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
			message(FATAL_ERROR
				"maho_generate_ubo_layout(${ARG_TARGET}): '${_absolute}' does not stem to a valid "
				"C++ identifier ('${_stem}'). The file stem names the generated header.")
		endif()
		list(FIND _stems "${_stem}" _duplicate)
		if(NOT _duplicate EQUAL -1)
			message(FATAL_ERROR
				"maho_generate_ubo_layout(${ARG_TARGET}): two blocks of this target both stem to "
				"'${_stem}'; they would generate the same '${_stem}.generated.h' and the second would "
				"silently overwrite the first.")
		endif()
		list(APPEND _stems "${_stem}")

		file(RELATIVE_PATH _display "${CMAKE_CURRENT_SOURCE_DIR}" "${_absolute}")
		string(REPLACE "\\" "/" _display "${_display}")

		set(_output "${_output_directory}/${_stem}.generated.h")

		add_custom_command(
			OUTPUT "${_output}"
			COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${MAHO_UBO_LAYOUT_TOOL}"
				"${_absolute}" "${_output}" "${_display}" "${MAHO_UBO_GLSL_CHUNK_BYTES}"
			DEPENDS "${_absolute}" "${MAHO_UBO_LAYOUT_TOOL}"
			COMMENT "Generating GPU parameter-block layout ${_display} -> GeneratedUboLayout/${_stem}.generated.h"
			VERBATIM)

		# Never a translation unit: the header only carries `inline constexpr` definitions.
		set_source_files_properties("${_output}" PROPERTIES
			GENERATED TRUE
			HEADER_FILE_ONLY TRUE)
		# The declarative source itself rides the target for IDE visibility; it is never compiled.
		set_source_files_properties("${_absolute}" PROPERTIES HEADER_FILE_ONLY TRUE)
		target_sources(${ARG_TARGET} PRIVATE "${_absolute}")

		list(APPEND _outputs "${_output}")
	endforeach()

	target_sources(${ARG_TARGET} PRIVATE ${_outputs})

	# `#include "<Name>.generated.h"` must resolve unchanged from the plugin's own sources.
	_maho_ubo_layout_append_include_directory(${ARG_TARGET} "${_output_directory}" PRIVATE)

	# ... and from every target that includes a header of this plugin which splices the generated
	# GLSL (recorded now, exported by the deferred flush so `<t>.Interfaces` provably exists, and
	# de-duplicated so repeated calls add the path once).
	get_property(_export_dirs GLOBAL PROPERTY "MAHO_UBO_LAYOUT_DIRS_${ARG_TARGET}")
	if(NOT _output_directory IN_LIST _export_dirs)
		set_property(GLOBAL APPEND PROPERTY "MAHO_UBO_LAYOUT_DIRS_${ARG_TARGET}"
			"${_output_directory}")
	endif()

	# One ordering-only driver target per plugin (deferred so repeated calls and a call that precedes
	# `maho_add_plugin`'s target creation both work). `cmake_language(DEFER CALL ...)` expands its
	# arguments when the deferred call RUNS, so the target name is baked in through `EVAL CODE`.
	get_property(_queued GLOBAL PROPERTY "MAHO_UBO_LAYOUTS_${ARG_TARGET}")
	set_property(GLOBAL APPEND PROPERTY "MAHO_UBO_LAYOUTS_${ARG_TARGET}" ${_outputs})
	if(NOT _queued)
		cmake_language(EVAL CODE
			"cmake_language(DEFER CALL _maho_ubo_layout_flush [==[${ARG_TARGET}]==])")
	endif()

	list(LENGTH _outputs _count)
	message(STATUS
		"[Maho] maho_generate_ubo_layout(${ARG_TARGET}): ${_count} block(s) -> "
		"${_output_directory}")
endfunction()