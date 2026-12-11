# ── Configure-time layout invariants (`MahoLayoutInvariants`) ───────────────────────────────────
#
# A gate beside the four-step GPU-parameter pipeline, and the only one that runs before a single target
# exists. It enforces the two layout invariants of round 7 of the single-source effort, plus the M1
# shader-funnel invariant:
#
#   (1) A `.glsl` may not DECLARE a parameter block by hand.
#       `layout(...) uniform Name { ... }`, `layout(...) buffer Name { ... }` and the push-constant range
#       `layout(push_constant, ...) uniform Name { ... }` all belong in a `.block` file, which emits the
#       C++ constants AND the GLSL text from ONE std140/std430 pass (`cmake/MahoUboLayout.cmake`) and whose
#       numbers the SPIR-V gate re-derives (`cmake/MahoUboVerify.cmake`). A hand-written declaration has
#       no C++ mirror and no SPIR-V check: it is the exact shape of the three incidents that motivated the
#       whole effort (a field written at 208 and read at 192, a duplicated `uBvhMask`, an environment
#       block that overran its staging area). Every live one FAILS the configure, with file and line.
#
#   (2) A GPU record's `K...Bytes` may not be a bare literal.
#       A byte count that a `static_assert(sizeof(T) == K...Bytes, ...)` pins IS a C++ type's size, so it
#       must be spelled `sizeof(T)` (or the generated `K<Prefix>BlockBytes` /
#       `K<Prefix>StructBytes_<Field>`) -- then a field added to `T` moves the number by construction. A
#       literal is a second copy of the layout. An EXTERNAL byte format (a file header, a wire-protocol
#       record, a BC block size, a budget) is not a C++ record and stays legal, but the contract requires
#       it to say so: the declaration's line, or the comment block immediately above it, must carry the
#       marker `外部格式` (`external format` / `external byte format` / `external wire format`).
#
#   (3) `CompileGlsl(Stage)?ToSpirv(WithDiagnostics)?` may not come BACK (M1, `MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE`).
#       M1 deleted `IRenderService::CompileGlslToSpirv` / `CompileGlslStageToSpirv` /
#       `CompileGlslStageToSpirvWithDiagnostics` and moved all 130 call sites onto `IShaderProgramLibrary`
#       (content key + `ShaderDDC` + reverse-registered compiler). That migration is worth exactly as much
#       as the build's ability to KEEP it: a single plugin that re-declares a compile entry point on
#       `IRenderService`, or calls one, silently re-opens the funnel (a business plugin naming a compiler
#       target again, a second cache, a second platform resolve). This invariant scans the same C++ file
#       list invariant 2 uses, with comments and string literals blanked, and FAILS the configure on any
#       live occurrence outside the one translation unit that legitimately OWNS the `shaderc` backend.
#       The only other allowed reader is the Sandbox's compile-time ABSENCE DETECTOR
#       (`Samples/Sandbox/Private/M1_ShaderFunnelTests.h`), where the names may appear ONLY in a
#       paren-free address-of form (`&T::CompileGlslStageToSpirv`); an actual invocation there is still a
#       violation, and the detector's own `static_assert`s fail the build if the member ever returns.
#
# WHY CONFIGURE TIME, AND WHY A PYTHON TOOL INSTEAD OF `file(READ)` + REGEX:
#   All three invariants are facts about TEXT, so none needs a compiler, a GPU or a build graph: `file(GLOB)`
#   finds the files and the check runs on every configure, which is exactly when a developer who just
#   added a block or bumped a byte count finds out. Nothing enters the build graph, so no preset, target
#   or sample gains a dependency -- and a tree that fails here has no artefacts to clean up.
#   The parsing, however, cannot be a CMake regex: `strip_code` has to be a real lexer. Every one of these
#   blocks used to be hand-written, so the shaders are FULL of the old declarations kept as comments
#   (`// layout(set = 0, binding = 0, std140) uniform VsmMarkingParams { ... } U;` used to sit here), and a
#   pattern that cannot tell a comment from code reports dozens of false positives -- a checker that
#   would be turned off within a day. `MahoLayoutInvariants.py` blanks `//`, `/* ... */`, string literals,
#   C++ raw strings and character literals IN PLACE (same length, same newlines), so every reported line is
#   the file's own line. It is written into `${CMAKE_BINARY_DIR}/CMakeFiles/` on every configure whose
#   content changed -- the same protocol as the other three generators, and the reason the repository owns
#   no generated artefact.
#   CMake still owns DISCOVERY (`file(GLOB_RECURSE)` over the four source layers plus the manifest it
#   writes), so the scope of the check is one obvious list in this file rather than a hidden `os.walk`.
#
# THE THREE ESCAPE HATCHES, AND WHY THEY ARE NOT A WEAK SPOT:
#   * INVARIANT 1 has a CENSUS (`HANDWRITTEN_PENDING` in the tool): the hand-written declarations that
#     predate this gate. They are raw storage views (`uvec4[]`, `uint[]` -- one runtime-sized array, no C++
#     mirror struct, so no `.block` owns them yet), and moving one also moves the descriptor binding of the
#     plugin that declares it -- the owning plugin's write set. The census may only SHRINK: it is keyed by
#     file AND block name (a second hand-written block in the same file, or a renamed one, still fails),
#     and every entry that no longer matches a live declaration is reported on every configure until it is
#     deleted. A NEW hand-written declaration has no entry and therefore stops the configure.
#   * INVARIANT 2 has the marker above and an (empty) exemption ledger with the same self-cleaning rule.
#   * INVARIANT 3 has TWO path lists, and both are as narrow as the mechanism allows: the `shaderc` backend
#     TU (which owns the identifiers) and the Sandbox's ABSENCE DETECTOR (which may only take their
#     address). Neither can hide a reintroduced ENTRY POINT: a declaration or a call is a `(` after the
#     name, which the detector form does not have and which the detector's `static_assert` rejects.
#   All three live in the tool source below, i.e. in this file, so an exception is a reviewed line of this
#   module and never an invisible state of a build tree.
#
# SNAPSHOT at the round this gate landed (so a later reader can tell growth from drift):
#   229 `.glsl` scanned;   0 hand-written block declarations outside the census (40 in it);
#   396 C++ files scanned; 87 `K...Bytes` constants pinned to a C++ type; 0 bare literals among them
#   (3 exempt as documented external formats). Cost: ~2 s at configure time, once per configure.
#
# SNAPSHOT at M1 (the round invariant 3 landed): the same C++ file list, 0 legacy `CompileGlsl*ToSpirv`
#   occurrences outside the `shaderc` backend TU and the detector's paren-free address-of forms, i.e. the
#   130 migrated call sites stayed migrated.
#
# WHAT THIS CANNOT SEE (and what covers it): a GPU byte count that NO `static_assert` pins -- there is
# nothing in the text that says "I am a record's size", and guessing from a name is precisely the kind of
# heuristic this file refuses. Closing it is the `MAHO_UBO_STRUCT` endgame
# (`docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md` section 3): the struct and its byte count are emitted from
# one declaration, so no byte count exists to check. Likewise a shader edited while the tree stays
# configured is re-checked at the next configure, not on the next build -- by design: configure is where
# the check belongs and where it costs nothing.
#
# OPTIONS:
#   MAHO_VERIFY_HANDWRITTEN_LAYOUTS (default ON)  OFF skips invariant 1 completely (no file list, no scan).
#   MAHO_VERIFY_GPU_RECORD_BYTES    (default ON)  OFF skips invariant 2 completely.
#   MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE (default ON)  OFF skips invariant 3 completely.
#   With all three OFF this module returns immediately: no interpreter lookup, no tool, no scan.
#
# Usage: nothing to call.
#   include(MahoLayoutInvariants)      # once, from the root CMakeLists.txt, after MahoUboLayout
#
# The contracts this file enforces are `docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md` (the single source of a
# block), `docs/MAHO_M1_SHADER_FUNNEL_AND_CATALOG_PLAN.md` (the single shader compile funnel) and
# `AGENTS.md` R0/R22 (no temporary patch, shaders stay text and are embedded at build time).

include_guard(GLOBAL)

option(MAHO_VERIFY_HANDWRITTEN_LAYOUTS
	"Fail the configure when a `.glsl` declares a uniform/storage/push-constant block by hand" ON)
option(MAHO_VERIFY_GPU_RECORD_BYTES
	"Fail the configure when a GPU record's `K...Bytes` is a bare literal instead of `sizeof(T)`" ON)
option(MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE
	"Fail the configure when a `CompileGlsl*ToSpirv` entry point reappears outside the shader backend" ON)

if(NOT MAHO_VERIFY_HANDWRITTEN_LAYOUTS AND NOT MAHO_VERIFY_GPU_RECORD_BYTES
	AND NOT MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE)
	message(STATUS
		"[Maho] layout invariants: disabled (MAHO_VERIFY_HANDWRITTEN_LAYOUTS=OFF, "
		"MAHO_VERIFY_GPU_RECORD_BYTES=OFF and MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE=OFF)")
	return()
endif()

# ── Interpreter ────────────────────────────────────────────────────────────────────────────────
#
# The same cache entry the other generators use, so a machine that configured any of them needs no second
# configuration. A missing interpreter is a FATAL_ERROR here (not a silent skip): these two invariants are
# the whole point of the module, and a gate that quietly does not run is worse than no gate. In practice the
# root `CMakeLists.txt` includes `MahoUboLayout` first, which already requires Python.
if(NOT MAHO_PYTHON_EXECUTABLE)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(Python3_Interpreter_FOUND)
		set(MAHO_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH
			"Python 3 interpreter used by the Maho build-time generators (empty = auto-detect)" FORCE)
	endif()
endif()
if(NOT MAHO_PYTHON_EXECUTABLE OR NOT EXISTS "${MAHO_PYTHON_EXECUTABLE}")
	message(FATAL_ERROR
		"maho_verify_layout_invariants needs a Python 3 interpreter (none found on PATH and "
		"MAHO_PYTHON_EXECUTABLE is unset) -- it is the lexer that tells a commented-out block declaration "
		"from a live one. Install Python 3, configure with -DMAHO_PYTHON_EXECUTABLE=<path to python.exe>, "
		"or turn the gate off with -DMAHO_VERIFY_HANDWRITTEN_LAYOUTS=OFF "
		"-DMAHO_VERIFY_GPU_RECORD_BYTES=OFF.")
endif()

# ── The checker itself ──────────────────────────────────────────────────────────────────────────
#
# Written into the build tree (never the source tree) whenever this module is included, so the build system
# can re-run it without the repository owning a generated artefact.
set(MAHO_LAYOUT_INVARIANTS_TOOL "${CMAKE_BINARY_DIR}/CMakeFiles/MahoLayoutInvariants.py")
set(_maho_layout_invariants_tool_source [==[
#!/usr/bin/env python3
r"""The layout invariants of the shader-parameter single-source effort, plus the M1 shader funnel,
checked at configure time.

Usage:
    MahoLayoutInvariants.py --root <repository> [--glsl-manifest <file>]
                            [--source-manifest <file>] [--legacy-manifest <file>]
                            --report <file> [--verbose]

`--glsl-manifest`, `--source-manifest` and `--legacy-manifest` hold one repository-relative path per line
(blank lines and lines starting with `#` are ignored); CMake owns the discovery (`file(GLOB_RECURSE)`) and
this tool owns the parsing, so there is exactly one place that knows what a file list is and one place
that knows what a declaration is. Only the invariants whose manifest was passed are checked.

INVARIANT 1 -- a `.glsl` may not declare a layout block by hand.
================================================================
`layout(...) uniform Name { ... }`, `layout(...) buffer Name { ... }` and the push-constant range
`layout(push_constant, ...) uniform Name { ... }` are the declarations the build-time generator exists to
own: they belong in a `.block` file, which emits the C++ constants AND the GLSL text from ONE
std140/std430 pass (`cmake/MahoUboLayout.cmake`), and whose numbers are then re-derived by
`glslangValidator` (`cmake/MahoUboVerify.cmake`). A hand-written one is a block with NO C++ mirror and NO
SPIR-V check -- exactly the drift class that cost this project three incidents (`uLod` written at 208 and
read at 192, a duplicated `uBvhMask`, an environment block that overran its staging area). This tool
fails the configure on every such declaration, naming the file and the line.

THE COMMENT RULE IS THE WHOLE DIFFICULTY
========================================
Every one of these blocks used to be handwritten, so the shaders are full of the OLD declarations --
commented out, kept as an explanation of what used to occupy the spot (`// layout(set = 0, binding = 0,
std140) uniform VsmMarkingParams { ... } U;` used to sit here`). A checker that greps for `layout(` would
report dozens of false positives and would be turned off within a day. So the source is first passed
through a real lexer (`strip_code`): `//` to end of line, `/* ... */` across lines, string literals, C++
raw strings (`R"GLSL( ... )GLSL"`) and character literals are all blanked IN PLACE -- every byte of a
comment is replaced by a space, never by nothing -- so the declarations that remain are exactly the live
ones, and every reported line number is the file's own line number.

INVARIANT 2 -- a GPU record's `K...Bytes` may not be a bare literal.
====================================================================
The byte count of a C++ record the GPU reads must be `sizeof(T)` or a generated value
(`K<Prefix>BlockBytes` / `K<Prefix>StructBytes_<Field>`), so that a field added to `T` moves the number by
construction. A literal is a second copy of the layout, and removing those copies is what the `.block`
migration is for.
A constant DESCRIBES A C++ RECORD exactly when some `static_assert(sizeof(T) == K...Bytes, ...)` pins it:
that assert IS the claim "this number is a C++ type's size", so this tool reads the claim instead of
guessing from a name -- there is no naming heuristic and no type registry to drift. A literal carrying
that claim is a violation.

Two kinds of number stay legal, and both are recognized HERE, not by a human's memory:
  * an EXTERNAL BYTE FORMAT -- a file header, a wire-protocol record, a BC block size, a budget. It is not
    a C++ record at all, so it is not pinned by `sizeof`; when one IS pinned (a `#pragma pack` wire struct
    is the common case) the contract's own escape hatch applies: the declaration's line, or the comment
    block immediately above it, must carry the marker `外部格式` (or `external format` /
    `external byte format` / `external wire format`). `strip_code` is deliberately NOT used for this
    lookup: the marker lives in a comment, and a comment is exactly what is being read.
  * an ENTRY IN `RECORD_BYTES_EXEMPTIONS` below, with a written reason. That ledger is the ONLY other
    place an exception may exist, it is keyed by file AND name (not by file, so a second constant in the
    same header is still caught), and it is self-cleaning: an entry that no longer matches a live
    violation is reported as stale, so a migration must delete its own exemption or keep printing that
    reminder.

WHAT THIS CANNOT SEE, SAID PLAINLY
==================================
A GPU byte count that NO `static_assert` pins is invisible to any mechanical checker that refuses naming
heuristics -- there is nothing in the text that says "I am a record's size". Closing that gap is the
`MAHO_UBO_STRUCT` endgame (`docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md` section 3), where the struct and
its byte count are emitted from one declaration and no byte count exists to check. The same document's
section 4 binds the goal: change a GPU struct's field -> a build error or a build-time sync, never a third
outcome. This tool is the part of that goal that can be enforced from the text today.
A pin written `static_assert(sizeof(T) <= K...Bytes)` is an UPPER BOUND, not a size, and is not read as
one; only `==` counts. A `#define K...Bytes 32` is not a `constexpr` declaration and is not scanned.

INVARIANT 3 -- the M1 shader funnel stays closed.
=================================================
M1 (`docs/MAHO_M1_SHADER_FUNNEL_AND_CATALOG_PLAN.md`) deleted `IRenderService::CompileGlslToSpirv` /
`CompileGlslStageToSpirv` / `CompileGlslStageToSpirvWithDiagnostics` and moved all 130 call sites onto
`IShaderProgramLibrary` (content key + `ShaderDDC` + reverse-registered compiler). A migration is only
worth what the build can KEEP: one plugin that re-declares a compile entry point on `IRenderService`, or
calls one, re-opens the funnel silently -- a second cache, a second platform resolve, a compiler name in a
Runtime plugin. So every live occurrence of the identifier in the C++ file list is a configure ERROR.

Two path lists, and nothing else:
  * `LEGACY_COMPILE_OWNER_FILES` -- the ONE `shaderc` translation unit. It owns the identifiers; a future
    backend refactor may name them freely.
  * `LEGACY_COMPILE_DETECTOR_FILES` -- the Sandbox's compile-time ABSENCE DETECTOR. Its job is to spell the
    deleted members' NAMES in a paren-free address-of form (`&T::CompileGlslStageToSpirv`, a `requires`
    expression, a `std::void_t`), which cannot invoke or declare anything, and whose very presence makes
    the detector's `static_assert` fail the build the moment the member exists again. A `(` after the name
    -- the shape of a call OR of a declaration -- is therefore STILL a violation in this file.
Everything else is scanned identically to invariant 2: `strip_code` first, so a comment or a string
literal that mentions the old name (and there are many, kept as history) is not a violation.
"""

import argparse
import os
import re
import sys

# ── The two ledgers: the ONLY places an exception may be written down ────────────────────────────
#
# PENDING (invariant 1). The census of hand-written declarations that PREDATE this gate. It may only
# SHRINK: adding a name here is a reviewed decision (a new block is declared in a `.block` file, not by
# hand), and every entry that no longer matches a live declaration is reported on every configure until
# it is deleted. Keyed by file AND block name, so a second hand-written block in the same file -- or a
# renamed one -- is still a failure.
#
# The declarations below are raw storage views (`uvec4[]`, `uint[]`, one-word structs) whose layout is a
# single runtime-sized array: they have no C++ mirror struct, so no `.block` owns them yet, and moving one
# moves the descriptor binding of the plugin that declares it. That is the owning plugin's write set, not
# this checker's -- hence a census instead of a hard stop, for exactly these names.
HANDWRITTEN_PENDING = (
    # GPUDriven -- culling / raster / resolve storage views.
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KClusterBatchPushShaderBody.glsl", "BatchClusters"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KClusteredLightCullShader.glsl", "ClusteredLights"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KDecalCommonGlsl.glsl", "DecalTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KDecalCommonGlsl.glsl", "DecalLights"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KEmitDepthTargetsFragmentShader.glsl", "InstanceTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KFragmentShaderBodyPart1.glsl", "MaterialTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KFragmentShaderBodyPart1SurfaceCacheGi.glsl",
     "GDSurfaceCacheCards"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KFragmentShaderBodyPart1SurfaceCacheGi.glsl",
     "GDSurfaceCacheMeshCardsTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KFragmentShaderBodyPart2.glsl", "GDClusteredLights"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KFragmentShaderBodyPart2FroxelGrid.glsl",
     "GDClusteredLightGrid"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KHierarchyCullShaderPrologue.glsl", "HierarchyNodes"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KMegaLightsShaderBody.glsl", "MegaLightTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KMegaLightsShaderBody.glsl", "MegaRadianceTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KMegaLightsShaderBody.glsl", "MegaSourceTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KNanoInstanceCullShader.glsl", "HierarchyNodes"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KNanoNodeBfsShader.glsl", "HierarchyNodes"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KProgrammableRasterShaderBody.glsl", "RasterJobs"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KProgrammableRasterShaderBody.glsl", "IndexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KProgrammableRasterShaderBody.glsl", "VertexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KScatterShader.glsl", "DeltaTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KScatterShader.glsl", "SceneTable"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KShadingBinShaderBody.glsl", "PixelBinIds"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KSwRasterShader.glsl", "SwJobs"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KSwRasterShader.glsl", "IndexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KSwRasterShader.glsl", "VisVertexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KThinNormalFragmentShader.glsl", "IndexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KThinNormalFragmentShader.glsl", "VisVertexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KVisBufferVertexShader.glsl", "IndexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KVisBufferVertexShader.glsl", "VisVertexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KVisResolveFragmentBody.glsl", "IndexPool"),
    ("Plugins/Rendering/GPUDriven/Private/Shaders/KVisResolveFragmentBody.glsl", "VisVertexPool"),
    # Render -- the GPU-skinning source/current/previous buffers.
    ("Plugins/Rendering/Render/Public/Render/Shaders/KGpuSkinComputeGlsl.glsl", "GpuSkinSourceVertexBuffer"),
    ("Plugins/Rendering/Render/Public/Render/Shaders/KGpuSkinComputeGlsl.glsl",
     "GpuSkinCurrentBoneMatrixBuffer"),
    ("Plugins/Rendering/Render/Public/Render/Shaders/KGpuSkinComputeGlsl.glsl",
     "GpuSkinPreviousBoneMatrixBuffer"),
    ("Plugins/Rendering/Render/Public/Render/Shaders/KGpuSkinComputeGlsl.glsl", "GpuSkinnedVertexBuffer"),
    # SpatialAccel -- the BVH node / primitive / AABB arrays.
    ("Plugins/Rendering/SpatialAccel/Public/SpatialAccel/Shaders/KSpatialBvhExactRayGlsl.glsl",
     "SpatialBvhPrimAabbs"),
    ("Plugins/Rendering/SpatialAccel/Public/SpatialAccel/Shaders/KSpatialBvhGlsl.glsl", "SpatialBvhNodes"),
    ("Plugins/Rendering/SpatialAccel/Public/SpatialAccel/Shaders/KSpatialBvhGlsl.glsl", "SpatialBvhPrims"),
    # SurfaceCache -- the card table.
    ("Plugins/Rendering/SurfaceCache/Public/SurfaceCache/Shaders/KSurfaceCacheGlsl.glsl", "SurfaceCacheCards"),
    # Atmosphere -- the local-light table.
    ("Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelScatterBody.glsl",
     "AtmosphereLocalLightsBlock"),
)

# PENDING (invariant 2). Empty on purpose: every bare literal that a `static_assert` pins is either
# `sizeof`-derived or annotated as an external byte format, so no exemption is needed. Should one ever be
# needed, the form is `{"path": ..., "constant": ..., "reason": ...}` and the reason is printed by every
# configure that consumes it.
RECORD_BYTES_EXEMPTIONS = ()

# The escape hatch the contract names for an external byte format: the declaration's own line, or the
# comment block immediately above it, has to say WHY the number is not a C++ type's size.
EXTERNAL_FORMAT_MARKERS = (
    "外部格式",
    "external format",
    "external byte format",
    "external wire format",
)

# How far up a declaration's own line the "comment block immediately above" may reach. Deep enough for the
# two/three-line `@note` blocks the codebase writes, short enough that an unrelated banner cannot justify a
# literal by accident.
ANNOTATION_LINES = 12

# ── Parsers ──────────────────────────────────────────────────────────────────────────────────────
#
# INVARIANT 1. `layout(...)` immediately followed by the memory qualifiers and the storage qualifier, the
# block name, then an opening brace. Only whitespace and the GLSL memory qualifiers
# (`coherent` / `volatile` / `restrict` / `readonly` / `writeonly`) may sit between `)` and `uniform` /
# `buffer`, which is what stops the pattern from walking across `;` and pairing a declaration on one line
# with an unrelated brace further down: `layout(set = 0, binding = 4) uniform sampler2D uAlbedo;` has no
# brace at all and can never match. A push-constant range is spelled
# `layout(push_constant, std430) uniform Name {` -- the `push_constant` sits INSIDE the parentheses and the
# qualifier after them is still `uniform`, so group 1 tells the two forms apart for the message.
BLOCK_DECLARATION = re.compile(
    r"\blayout\s*\(([^()]*)\)\s*"
    r"(?:(?:coherent|volatile|restrict|readonly|writeonly)\s+)*"
    r"(uniform|buffer)\s+([A-Za-z_][A-Za-z0-9_]*)?\s*\{")

# INVARIANT 2. A `K...Bytes` declaration; the initializer stops at `;`, `{` or `}` so one declaration can
# never swallow the next statement.
BYTES_DECLARATION = re.compile(r"\b(K[A-Za-z0-9_]*Bytes)\s*=\s*([^;{}]+);")
ASSERT_KEYWORD = re.compile(r"\bstatic_assert\s*\(")
BYTES_NAME = re.compile(r"\bK[A-Za-z0-9_]*Bytes\b")

# A NUMBER, and nothing else, must remain once the numbers are removed for an initializer to count as a
# bare literal: `16384`, `32u`, `64ull * 1024ull`, `1u << 20`, `8u * (8u + 4u) + 36u * 4u` are literals;
# `sizeof(T)`, `Detail::KXBlockBytes` and `KVTPhysicalTileSize * KVTPhysicalTileSize * 4u` are not -- they
# derive from a type or from named constants, which is the point of the invariant.
NUMBER = re.compile(r"(?:0[xX][0-9a-fA-F]+|\d+)(?:[uUlL]*)")
LITERAL_REMAINDER = re.compile(r"[+\-*<>()/\s]*\Z")

IDENTIFIER_CHARACTER = re.compile(r"[A-Za-z0-9_]")

# ── The M1 shader-funnel ledgers (invariant 3) ──────────────────────────────────────────────────
#
# The deleted `IRenderService` entry points, as one identifier pattern. `CompileGlslToSpirv`,
# `CompileGlslStageToSpirv` and `CompileGlslStageToSpirvWithDiagnostics` all match; the surviving M1 names
# (`AcquireGlslStage`, `CompileGlslViaFallback`, `AcquireProgram`, `CompileStageToSpirvWithDiagnostics`)
# deliberately do not -- they do not end in `ToSpirv(WithDiagnostics)` after `CompileGlsl`.
LEGACY_COMPILE_IDENTIFIER = re.compile(r"\bCompileGlsl(?:Stage)?ToSpirv(?:WithDiagnostics)?\b")

# The ONE translation unit that OWNS the `shaderc` backend: it may name the legacy spellings (and does, in
# the historical note at the top of both files). A backend refactor is free to keep or drop them.
LEGACY_COMPILE_OWNER_FILES = (
    "Plugins/Rendering/ShaderProgramCompiler/Private/ShaderCompilerBackend.h",
    "Plugins/Rendering/ShaderProgramCompiler/Private/ShaderCompilerBackend.cpp",
)

# The Sandbox's compile-time ABSENCE DETECTOR: the only legitimate reader of a DELETED name. It may only
# use the paren-free address-of form, which is checked below -- a call or a declaration (`(` after the
# name) is still a violation here, so this list cannot be used to put an entry point back.
LEGACY_COMPILE_DETECTOR_FILES = (
    "Samples/Sandbox/Private/M1_ShaderFunnelTests.h",
)

# The shape a call or a DECLARATION has: the name, then an argument list. Used ONLY to tighten the detector
# file, where the paren-free forms are the whole point.
LEGACY_COMPILE_CALL_SHAPE = re.compile(r"\bCompileGlsl(?:Stage)?ToSpirv(?:WithDiagnostics)?\s*\(")


def force_utf8_standard_streams():
    """Speak UTF-8 on both pipes whatever the console code page is (R10: the tree is UTF-8).

    Without this a Windows console -- or the pipe CMake reads -- would encode the marker below in the
    ANSI code page and the FATAL_ERROR text would reach the terminal as mojibake.
    """
    for stream in (sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            try:
                reconfigure(encoding="utf-8", errors="replace")
            except (ValueError, OSError):
                pass


def fail(message):
    sys.stderr.write("[maho_layout] error: %s\n" % message)
    raise SystemExit(2)


def note(message):
    sys.stdout.write("%s\n" % message)


def blank(characters, text, start, end):
    """Replace `text[start:end]` with spaces in `characters`, keeping every newline in place."""
    limit = min(end, len(text))
    for index in range(start, limit):
        if text[index] != "\n":
            characters[index] = " "


def strip_code(text):
    """Blank every comment and every literal IN PLACE, so what is left is the code.

    Blanking rather than removing is what keeps `file:line` exact: the returned string has the same length
    and the same newlines as `text`, so an offset in one is an offset in the other. The lexer handles the
    four shapes a shader or a C++ header can hide a declaration inside: a `//` line comment, a `/* block
    comment */` (across lines), a string literal (with escapes) and a C++ raw string literal
    (`R"GLSL( ... )GLSL"`), whose terminator is its own delimiter.
    """
    characters = list(text)
    total = len(text)
    index = 0
    while index < total:
        character = text[index]
        if character == "/" and index + 1 < total and text[index + 1] == "/":
            end = text.find("\n", index)
            end = total if end < 0 else end
            blank(characters, text, index, end)
            index = end
        elif character == "/" and index + 1 < total and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            end = total if end < 0 else end + 2
            blank(characters, text, index, end)
            index = end
        elif character == '"':
            end = index + 1
            while end < total:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] == '"':
                    end += 1
                    break
                end += 1
            blank(characters, text, index, end)
            index = end
        elif (character == "R" and index + 1 < total and text[index + 1] == '"'
              and (index == 0 or not IDENTIFIER_CHARACTER.match(text[index - 1]))):
            open_paren = text.find("(", index + 2)
            if open_paren < 0:
                index += 1
                continue
            delimiter = text[index + 2:open_paren]
            close = text.find(")" + delimiter + '"', open_paren + 1)
            end = total if close < 0 else close + len(delimiter) + 2
            blank(characters, text, index, end)
            index = end
        elif (character == "'"
              and (index == 0 or not IDENTIFIER_CHARACTER.match(text[index - 1]))):
            # A character literal (`'\0'`, `'\n'`). A digit separator (`1'000'000`) is preceded by a digit
            # and is therefore not treated as one -- it needs no blanking, and no declaration can hide
            # inside it.
            end = index + 1
            while end < total:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] in ("'", "\n"):
                    end += 1
                    break
                end += 1
            blank(characters, text, index, end)
            index = end
        else:
            index += 1
    return "".join(characters)


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def is_literal_initializer(initializer):
    """True when the initializer is only numbers and arithmetic -- no `sizeof`, no named constant."""
    if "sizeof" in initializer:
        return False
    return LITERAL_REMAINDER.match(NUMBER.sub("", initializer)) is not None


def assertion_body(text, open_paren):
    """The text inside the parenthesis that starts at `open_paren` (balanced), or None."""
    depth = 0
    index = open_paren
    total = len(text)
    while index < total:
        character = text[index]
        if character == "(":
            depth += 1
        elif character == ")":
            depth -= 1
            if depth == 0:
                return text[open_paren + 1:index]
        index += 1
    return None


def annotation_of(lines, index):
    """The declaration's own line plus the contiguous comment/blank block above it, lower-cased."""
    collected = [lines[index]]
    step = index - 1
    while step >= 0 and len(collected) <= ANNOTATION_LINES:
        stripped = lines[step].strip()
        if stripped and not stripped.startswith(("//", "/*", "*", "*/")):
            break
        collected.append(lines[step])
        step -= 1
    return "\n".join(collected).lower()


def marked_external(annotation):
    return any(marker in annotation for marker in EXTERNAL_FORMAT_MARKERS)


def read_manifest(path):
    if not path:
        return []
    if not os.path.isfile(path):
        fail("the file list '%s' does not exist (the CMake module writes it during configure)" % path)
    with open(path, "rb") as handle:
        raw = handle.read()
    if raw.startswith(b"\xef\xbb\xbf"):
        raw = raw[3:]
    entries = []
    for line in raw.decode("utf-8").replace("\r\n", "\n").split("\n"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        entries.append(line.replace("\\", "/"))
    return entries


def read_text(root, path):
    absolute = os.path.join(root, path.replace("/", os.sep))
    try:
        with open(absolute, "rb") as handle:
            raw = handle.read()
    except OSError as error:
        fail("cannot read '%s' (%s)" % (path, error))
    if raw.startswith(b"\xef\xbb\xbf"):
        raw = raw[3:]
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError as error:
        fail("%s is not valid UTF-8 (%s) -- every source file of this repository is UTF-8 without a BOM "
             "(R10)" % (path, error))


# ── Invariant 1: no hand-written layout declaration in a `.glsl` ────────────────────────────────
def check_shader_declarations(root, manifest, report):
    entries = read_manifest(manifest)
    pending = set(HANDWRITTEN_PENDING)
    violations = []
    waiting = []
    for path in entries:
        source = read_text(root, path)
        code = strip_code(source)
        for match in BLOCK_DECLARATION.finditer(code):
            line = line_of(code, match.start())
            qualifier = match.group(1)
            form = "pushconstant" if "push_constant" in qualifier else match.group(2)
            name = match.group(3) or "<unnamed>"
            key = (path, name)
            if key in pending:
                pending.discard(key)
                waiting.append((path, line, name, form))
                continue
            violations.append((path, line, name, form))
    stale = sorted(pending)
    report.append("[shader] %d .glsl file(s) scanned" % len(entries))
    for path, line, name, form in waiting:
        report.append("[pending] %s:%d `%s` %s -- in the census; a .block migration removes it"
                      % (path, line, name, form))
    for path, line, name, form in violations:
        report.append("[violation] %s:%d handwritten `layout(...) %s %s {` declaration"
                      % (path, line, form, name))
    for path, name in stale:
        report.append("[stale] %s `%s` is no longer a hand-written declaration -- delete that census "
                      "entry from cmake/MahoLayoutInvariants.cmake" % (path, name))
    for path, line, name, form in violations:
        sys.stderr.write(
            "[maho_layout] error: %s:%d: handwritten `layout(...) %s %s {` declaration -- a block is "
            "declared ONCE, in a `.block` file, and spliced with `//@MAHO_UBO_BLOCK@`; a hand-written one "
            "has no C++ mirror and no SPIR-V check (docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md)\n"
            % (path, line, form, name))
    for path, name in stale[:5]:
        sys.stderr.write(
            "[maho_layout] warning: %s: the census entry for `%s` no longer matches a live declaration -- "
            "delete it from cmake/MahoLayoutInvariants.cmake\n" % (path, name))
    if len(stale) > 5:
        sys.stderr.write("[maho_layout] warning: ... and %d more census entr(y/ies) that no longer match "
                         "(the evidence report names every one)\n" % (len(stale) - 5))
    note("shader declarations: %d .glsl file(s), %d hand-written block declaration(s), %d in the census "
         "(pending migration), %d stale census entr(y/ies)"
         % (len(entries), len(violations), len(waiting), len(stale)))
    return violations, stale


# ── Invariant 2: a pinned GPU record's `K...Bytes` may not be a bare literal ────────────────────
def check_record_bytes(root, manifest, report):
    entries = read_manifest(manifest)
    pins = {}
    literals = []
    for path in entries:
        source = read_text(root, path)
        code = strip_code(source)
        lines = source.replace("\r\n", "\n").split("\n")
        for match in ASSERT_KEYWORD.finditer(code):
            body = assertion_body(code, match.end() - 1)
            if body is None or "sizeof" not in body or "==" not in body:
                continue
            line = line_of(code, match.start())
            for name in BYTES_NAME.findall(body):
                pins.setdefault(name, []).append("%s:%d" % (path, line))
        for match in BYTES_DECLARATION.finditer(code):
            initializer = match.group(2).strip()
            if not is_literal_initializer(initializer):
                continue
            line = line_of(code, match.start())
            literals.append({
                "path": path,
                "line": line,
                "name": match.group(1),
                "initializer": " ".join(initializer.split()),
                "annotation": annotation_of(lines, line - 1),
            })
    remaining = dict(((entry["path"], entry["constant"]), entry["reason"])
                     for entry in RECORD_BYTES_EXEMPTIONS)
    violations = []
    exempted = []
    for entry in literals:
        if entry["name"] not in pins:
            continue
        key = (entry["path"], entry["name"])
        if marked_external(entry["annotation"]):
            exempted.append((entry, "documented as an external byte format"))
        elif key in remaining:
            exempted.append((entry, remaining.pop(key)))
        else:
            violations.append(entry)
    stale = [(key[0], key[1], reason) for key, reason in sorted(remaining.items())]
    report.append("[record] %d C++ file(s) scanned, %d constant(s) pinned to a C++ type by "
                  "`static_assert(sizeof(...) == ...)`" % (len(entries), len(pins)))
    for entry, reason in exempted:
        report.append("[exempt] %s:%d `%s = %s` -- %s"
                      % (entry["path"], entry["line"], entry["name"], entry["initializer"], reason))
    for entry in violations:
        report.append("[violation] %s:%d `%s = %s` describes a C++ record (pinned at %s) but is a bare "
                      "literal" % (entry["path"], entry["line"], entry["name"],
                                   entry["initializer"], ", ".join(sorted(set(pins[entry["name"]])))))
    for path, name, reason in stale:
        report.append("[stale] %s `%s` is no longer a bare literal of a pinned record -- delete that "
                      "ledger entry from cmake/MahoLayoutInvariants.cmake (%s)" % (path, name, reason))
    for entry in violations:
        sys.stderr.write(
            "[maho_layout] error: %s:%d: `%s = %s` is pinned to a C++ type by "
            "`static_assert(sizeof(...) == %s)` but is a bare literal -- spell it `sizeof(T)` (or the "
            "generated `K<Prefix>BlockBytes` / `K<Prefix>StructBytes_<Field>`), or, if it describes an "
            "EXTERNAL byte format (a file header / wire record / BC block size / budget), say so with the "
            "marker `外部格式` (\"external format\") on the line or in the comment block immediately "
            "above it\n"
            % (entry["path"], entry["line"], entry["name"], entry["initializer"], entry["name"]))
    for path, name, reason in stale[:5]:
        sys.stderr.write(
            "[maho_layout] warning: %s: the exemption for `%s` no longer matches a live violation -- "
            "delete that ledger entry from cmake/MahoLayoutInvariants.cmake\n" % (path, name))
    if len(stale) > 5:
        sys.stderr.write("[maho_layout] warning: ... and %d more stale ledger entr(y/ies)\n"
                         % (len(stale) - 5))
    note("record bytes: %d C++ file(s), %d pinned constant(s), %d bare literal(s), %d exempt"
         % (len(entries), len(pins), len(violations), len(exempted)))
    return violations, stale


# ── Invariant 3: no legacy `CompileGlsl*ToSpirv` entry point outside the backend ─────────────────
def check_legacy_shader_compile(root, manifest, report):
    entries = read_manifest(manifest)
    owners = set(LEGACY_COMPILE_OWNER_FILES)
    detectors = set(LEGACY_COMPILE_DETECTOR_FILES)
    violations = []
    detector_uses = []
    for path in entries:
        if path in owners:
            continue
        source = read_text(root, path)
        code = strip_code(source)
        for match in LEGACY_COMPILE_IDENTIFIER.finditer(code):
            line = line_of(code, match.start())
            if path in detectors:
                call = LEGACY_COMPILE_CALL_SHAPE.match(code, match.start())
                if call is None:
                    detector_uses.append((path, line, match.group(0)))
                    continue
                violations.append((path, line, match.group(0),
                                   "a parenthesised form in the absence detector is a call or a "
                                   "declaration, not a detection"))
                continue
            violations.append((path, line, match.group(0), ""))
    report.append("[funnel] %d C++ file(s) scanned for a resurrected `CompileGlsl*ToSpirv` entry point"
                  % len(entries))
    for path, line, name in detector_uses:
        report.append("[detector] %s:%d names `%s` without calling it (the absence detector at work)"
                      % (path, line, name))
    for path, line, name, reason in violations:
        detail = (" -- %s" % reason) if reason else ""
        report.append("[violation] %s:%d `%s`%s" % (path, line, name, detail))
    for path, line, name, reason in violations:
        detail = (" (%s)" % reason) if reason else ""
        sys.stderr.write(
            "[maho_layout] error: %s:%d: `%s` came back%s -- M1 deleted the `IRenderService` compile entry "
            "points and moved every call site onto `IShaderProgramLibrary` (content key + ShaderDDC + "
            "the reverse-registered `ShaderProgramCompiler`); re-introducing one re-opens the funnel "
            "(`docs/MAHO_M1_SHADER_FUNNEL_AND_CATALOG_PLAN.md` section 1.4). Compile through "
            "`Maho::GetShaderProgramLibrary()->AcquireProgram(Id, Stage, Defines, Platform, ...)` or "
            "`AcquireProgramForDevice(...)`, or -- for GLSL text a tool legitimately holds -- through "
            "`AcquireGlslStage(...)`\n" % (path, line, name, detail))
    note("shader funnel: %d C++ file(s), %d legacy compile entry point(s) outside the backend, "
         "%d detector mention(s)" % (len(entries), len(violations), len(detector_uses)))
    return violations


def main(argv):
    parser = argparse.ArgumentParser(
        description="Check the layout invariants and the M1 shader-funnel invariant.")
    parser.add_argument("--root", required=True, help="repository root the manifests are relative to")
    parser.add_argument("--glsl-manifest", help="the `.glsl` files to check for handwritten declarations")
    parser.add_argument("--source-manifest", help="the C++ files to check for bare-literal `K...Bytes`")
    parser.add_argument("--legacy-manifest",
                        help="the C++ files to check for a resurrected `CompileGlsl*ToSpirv` entry point")
    parser.add_argument("--report", required=True, help="where the evidence report is written")
    parser.add_argument("--verbose", action="store_true", help="print every exemption, not just a count")
    arguments = parser.parse_args(argv[1:])
    force_utf8_standard_streams()
    if not arguments.glsl_manifest and not arguments.source_manifest and not arguments.legacy_manifest:
        fail("no manifest was given (--glsl-manifest / --source-manifest / --legacy-manifest), so there is "
             "nothing to check")

    report = [
        "# Maho layout invariants -- evidence written by cmake/MahoLayoutInvariants.cmake at configure",
        "# time. Not a source file; delete it and the next configure writes it again.",
        "",
    ]
    problems = 0
    stale = []
    if arguments.glsl_manifest:
        found, outdated = check_shader_declarations(arguments.root, arguments.glsl_manifest, report)
        stale.extend(outdated)
        problems += len(found)
    if arguments.source_manifest:
        found, outdated = check_record_bytes(arguments.root, arguments.source_manifest, report)
        stale.extend(outdated)
        problems += len(found)
    if arguments.legacy_manifest:
        problems += len(check_legacy_shader_compile(arguments.root, arguments.legacy_manifest, report))

    report.append("")
    report.append("# %d violation(s), %d stale entr(y/ies)" % (problems, len(stale)))
    directory = os.path.dirname(arguments.report)
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(arguments.report, "w", encoding="utf-8", newline="\n") as handle:
        handle.write("\n".join(report) + "\n")

    if arguments.verbose:
        for line in report:
            sys.stdout.write("%s\n" % line)

    if problems:
        note("%d violation(s) -- the configure stops here on purpose" % problems)
        return 1
    note("all requested invariants hold")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))]==])

# The comparison is newline-insensitive on purpose: `file(WRITE)` stores "\n" as CRLF on Windows, so the
# bytes read back are never identical to the literal above even when nothing changed -- and rewriting the tool
# on every configure would make every check look like a new one.
function(_maho_layout_write_if_changed path text)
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

_maho_layout_write_if_changed("${MAHO_LAYOUT_INVARIANTS_TOOL}" "${_maho_layout_invariants_tool_source}")

# ── Discovery, and the check ───────────────────────────────────────────────────────────────────
#
# The scope is the four Maho-authored layers of `AGENTS.md` §一 (`Engine/` `Plugins/` `Projects/`
# `Samples/`). Third-party code (`ThirdParty/`, R4) is not ours to single-source, `build/` is generated (and
# sits INSIDE the source tree for every preset), `Saved/` is data and `docs/` is prose. Naming the layers
# instead of excluding those directories also means a new build directory name cannot silently widen the
# scan.
set(_maho_layout_roots "")
foreach(_root IN ITEMS Engine Plugins Projects Samples)
	if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/${_root}")
		list(APPEND _maho_layout_roots "${_root}")
	endif()
endforeach()
if(NOT _maho_layout_roots)
	message(FATAL_ERROR
		"maho_verify_layout_invariants: none of the source layers (Engine, Plugins, Projects, Samples) "
		"exists under '${CMAKE_SOURCE_DIR}', so there is nothing to check -- the module is included from "
		"the wrong directory.")
endif()

set(_maho_layout_work "${CMAKE_BINARY_DIR}/MahoLayoutInvariants")
file(MAKE_DIRECTORY "${_maho_layout_work}")
set(_maho_layout_arguments
	--root "${CMAKE_SOURCE_DIR}"
	--report "${_maho_layout_work}/report.txt")

if(MAHO_VERIFY_HANDWRITTEN_LAYOUTS)
	set(_maho_layout_shaders "")
	foreach(_root IN LISTS _maho_layout_roots)
		file(GLOB_RECURSE _found RELATIVE "${CMAKE_SOURCE_DIR}"
			"${CMAKE_SOURCE_DIR}/${_root}/*.glsl")
		list(APPEND _maho_layout_shaders ${_found})
	endforeach()
	# `.block` is the DECLARATION format, never a shader, and is excluded explicitly: it is where the very
	# line this check rejects is allowed to live.
	list(FILTER _maho_layout_shaders EXCLUDE REGEX "[.]block$")
	list(SORT _maho_layout_shaders)
	list(LENGTH _maho_layout_shaders _maho_layout_shader_count)
	if(_maho_layout_shader_count EQUAL 0)
		message(FATAL_ERROR
			"maho_verify_layout_invariants: the GLOB found no `.glsl` under "
			"${_maho_layout_roots}, so the no-hand-written-block invariant would pass by scanning "
			"nothing. The layers are discovered as `${CMAKE_SOURCE_DIR}/<layer>/*.glsl`.")
	endif()
	string(REPLACE ";" "\n" _maho_layout_shader_text "${_maho_layout_shaders}")
	_maho_layout_write_if_changed("${_maho_layout_work}/shaders.txt"
		"${_maho_layout_shader_text}\n")
	list(APPEND _maho_layout_arguments
		--glsl-manifest "${_maho_layout_work}/shaders.txt")
endif()

if(MAHO_VERIFY_GPU_RECORD_BYTES OR MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE)
	set(_maho_layout_sources "")
	foreach(_root IN LISTS _maho_layout_roots)
		file(GLOB_RECURSE _found RELATIVE "${CMAKE_SOURCE_DIR}"
			"${CMAKE_SOURCE_DIR}/${_root}/*.h"
			"${CMAKE_SOURCE_DIR}/${_root}/*.hpp"
			"${CMAKE_SOURCE_DIR}/${_root}/*.cpp"
			"${CMAKE_SOURCE_DIR}/${_root}/*.inl")
		list(APPEND _maho_layout_sources ${_found})
	endforeach()
	list(SORT _maho_layout_sources)
	list(REMOVE_DUPLICATES _maho_layout_sources)
	list(LENGTH _maho_layout_sources _maho_layout_source_count)
	if(_maho_layout_source_count EQUAL 0)
		message(FATAL_ERROR
			"maho_verify_layout_invariants: the GLOB found no C++ source under ${_maho_layout_roots}, so "
			"the `K...Bytes` invariant would pass by scanning nothing.")
	endif()
	string(REPLACE ";" "\n" _maho_layout_source_text "${_maho_layout_sources}")
	_maho_layout_write_if_changed("${_maho_layout_work}/sources.txt"
		"${_maho_layout_source_text}\n")
	# The SAME C++ file list serves both C++ invariants, and each one is turned on by its own option:
	# the manifest only tells the tool WHAT to read, the option tells it WHETHER to check.
	if(MAHO_VERIFY_GPU_RECORD_BYTES)
		list(APPEND _maho_layout_arguments
			--source-manifest "${_maho_layout_work}/sources.txt")
	endif()
	if(MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE)
		list(APPEND _maho_layout_arguments
			--legacy-manifest "${_maho_layout_work}/sources.txt")
	endif()
endif()

execute_process(
	COMMAND "${MAHO_PYTHON_EXECUTABLE}" "${MAHO_LAYOUT_INVARIANTS_TOOL}" ${_maho_layout_arguments}
	WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
	RESULT_VARIABLE _maho_layout_result
	OUTPUT_VARIABLE _maho_layout_stdout
	ERROR_VARIABLE _maho_layout_stderr)

# The tool's own summary lines are the audit trail of a passing configure: how many files were scanned, how
# many constants were pinned, how many declarations are still in the census.
if(_maho_layout_stdout)
	string(REPLACE "\r\n" "\n" _maho_layout_stdout "${_maho_layout_stdout}")
	string(STRIP "${_maho_layout_stdout}" _maho_layout_stdout)
	string(REPLACE "\n" "\n[Maho] " _maho_layout_stdout "[Maho] ${_maho_layout_stdout}")
	message(STATUS "${_maho_layout_stdout}")
endif()

if(NOT "${_maho_layout_result}" STREQUAL "0")
	string(REPLACE "\r\n" "\n" _maho_layout_stderr "${_maho_layout_stderr}")
	string(STRIP "${_maho_layout_stderr}" _maho_layout_stderr)
	message(FATAL_ERROR
		"maho_verify_layout_invariants: an invariant does not hold.\n\n"
		"${_maho_layout_stderr}\n\n"
		"A parameter block is declared ONCE, in `Shaders/Blocks/<Name>.block`, and spliced into the shader "
		"with the `//@MAHO_UBO_BLOCK@` marker (`cmake/MahoUboLayout.cmake`); a GPU record's byte count is "
		"`sizeof(T)` or the generated `K<Prefix>BlockBytes`; and GLSL is compiled through "
		"`IShaderProgramLibrary` (`AcquireProgram` / `AcquireProgramForDevice` / `AcquireGlslStage`), never "
		"through a `CompileGlsl*ToSpirv` entry point. The evidence report (every file and line, with the "
		"exemptions and the census) is '${_maho_layout_work}/report.txt'. To check everything except the "
		"invariant you are working around, configure with -DMAHO_VERIFY_HANDWRITTEN_LAYOUTS=OFF, "
		"-DMAHO_VERIFY_GPU_RECORD_BYTES=OFF or -DMAHO_VERIFY_NO_LEGACY_SHADER_COMPILE=OFF.")
endif()

unset(_maho_layout_roots)
unset(_maho_layout_arguments)
unset(_maho_layout_shaders)
unset(_maho_layout_sources)
unset(_maho_layout_shader_text)
unset(_maho_layout_source_text)
unset(_maho_layout_stdout)
unset(_maho_layout_stderr)
unset(_maho_layout_result)
unset(_root)
unset(_found)
