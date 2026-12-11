/// @file
/// @brief The water GLSL stages: the camera-centred Gerstner mesh vertex stage, the ADAPTIVE QUAD-TREE
///        vertex stage (W2C.5) and the four fragment variants of the optics (core / +shoreline SDF /
///        +sky cube / both).
///
/// Every stage is assembled from the PUBLIC snippet `KWaterGlsl`, so the CPU reference in
/// `Public/Water/IWater.h` and the GPU implementation are the same expression tree by construction. The
/// vertex stage generates its grid from `gl_VertexIndex` -- there is NO vertex buffer and NO index buffer
/// in this plugin, which is why `Initialize` costs zero uploads and a water pass costs zero bandwidth.
///
/// The four fragment variants exist because the two OPTIONAL inputs (an external shoreline distance field
/// and an external sky `TextureCube`) must be absent without a binding hole: a `sampler2D` left unbound in
/// a declared slot is a validation error, while a variant that simply does not declare it is a legal
/// pipeline. `Variant = (bSdf ? 1 : 0) | (bCube ? 2 : 0)` names them, and the module records the matching
/// `BindSampledTexture` sequence.
///
/// ## What F2 changed here, and what it deliberately did NOT
///
/// Each of the six stages used to be a `Build*Glsl()` that called `Maho::BuildWaterGlsl(Body, Defines,
/// Blocks)` -- a `+=` chain plus a `Source.replace` per `//@MAHO_UBO_BLOCK@` marker. It is a `constexpr`
/// `FShaderProgramDesc` now: ONE ordered part list per stage, validated at BUILD time by
/// `CheckShaderProgramDesc` and assembled by `AssembleShaderProgram` (the renderer's one assembler). The
/// part list of every stage is
///
///   [Preamble] [snippet head] [FRAME BLOCK] [snippet tail] [body head] [STAGE BLOCK] ... [body tail]
///
/// i.e. byte for byte what the `+=` chain produced, with the declaration positions turned into list
/// indices at compile time. The stage builders `BuildVertexGlsl` / `BuildQuadTreeVertexGlsl` /
/// `BuildFragmentGlsl` are now one `AssembleShaderProgram` call each -- they have NO text of their own left
/// to get wrong.
///
/// The pre-F2 functions survive as `...Legacy()` (marked `DIAGNOSTIC-ONLY`) because they are the ORACLE:
/// `Samples/Sandbox/Private/B4_WaterTests.h` asserts that every desc assembles the same LENGTH, the same
/// BYTES and the same SHA-256 as its oracle. That is how "the migration changed no shader text" is a CI
/// result instead of a claim.
#pragma once

#include <Water/IWater.h>

// F4b: the ENGINE-LEVEL declarative variant framework (`FAxisDesc` / `MakeAxisTable` /
// `MakeAxisUsageTable` / `FVariantDomain` / `EnumerateVariantDomain`). Header-only and Runtime-compilable, so
// this private header declares the optics domain next to the stage that owns it.
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho::WaterShaders
{

// ── The generated parameter blocks each stage declares, in marker order ──────────────────────────
//
// `Private/Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin
// splices -- the frame block (`WaterFrame.block`, in the PUBLIC snippet), the pass push constant
// (`WaterPassPush.block`, shared by BOTH vertex stages) and the adaptive-cut node table
// (`WaterQuadTreeNodeTable.block`). Each `.glsl` keeps one `//@MAHO_UBO_BLOCK@` line at exactly the
// position its hand-written `layout(...)` declaration used to occupy.
//
// THIS TABLE IS THE ONE SPELLING of "which blocks does this stage declare, in which order": the legacy
// oracle splices it as text (`SubstituteBlockMarkers`) and the production descs convert it into
// `BlockDeclaration` parts (below), so the two paths cannot list different blocks.
//
// The counts are BUILD-time facts: a stage that lost its marker (or gained a second one) fails the
// `static_assert`s below in every translation unit that includes this header, instead of splicing the
// wrong declaration at run time.
inline constexpr std::array<std::string_view, 0> KWaterFragmentStageBlocks = {};
inline constexpr std::array<std::string_view, 1> KWaterVertexStageBlocks = {
	WaterDetail::KWaterPassBlockGlsl };
inline constexpr std::array<std::string_view, 2> KWaterQuadTreeVertexStageBlocks = {
	WaterDetail::KWaterNodeTableBlockGlsl, WaterDetail::KWaterPassBlockGlsl };

/// @brief The Set 0 storage-buffer SLOT the node table occupies (`0`) -- the index
///        `IRHICommandList::BindStorageBuffer` is called with.
///
/// The GLSL `binding` the generated declaration carries (`WaterDetail::KWaterNodeTableBinding`, 12) is
/// `KStorageBufferBindingBase + this slot`; deriving the slot from the generated binding instead of
/// repeating a 0 is what keeps the two ends of the descriptor write tied to one number.
inline constexpr std::uint32_t KWaterNodeTableSlot =
	WaterDetail::KWaterNodeTableBinding - KStorageBufferBindingBase;

static_assert(KWaterNodeTableSlot == 0u,
	"the node table is the FIRST (and only) Set 0 storage buffer of the quad-tree pass");

static_assert(WaterDetail::CountUboBlockMarkers(KWaterGlsl) == 1u,
	"the public water snippet carries EXACTLY one block marker: the frame block's");

// ── Those same lists as `BlockDeclaration` PARTS (F2) ────────────────────────────────────────────
//
// A stage's declaration position is a list INDEX now, so the list above has to exist as parts too. The
// conversion is mechanical and `constexpr`, and it is written ONCE, so "the blocks the oracle splices" and
// "the blocks the desc declares" cannot drift into two hand-maintained copies of the same table.

/// @brief `Texts` as `BlockDeclaration` parts, in the same order -- one part per generated declaration.
template <std::size_t Count>
[[nodiscard]] constexpr std::array<FShaderProgramPart, Count> MakeBlockDeclarationParts(
	const std::array<std::string_view, Count>& Texts) noexcept
{
	std::array<FShaderProgramPart, Count> Parts{};
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Parts[Index] = BlockPart(Texts[Index]);
	}
	return Parts;
}

/// @brief The fragment stage declares NO block of its own (the frame block comes from the snippet).
inline constexpr auto KWaterFragmentStageBlockParts =
	MakeBlockDeclarationParts(KWaterFragmentStageBlocks);
/// @brief The constant-patch vertex stage's ONE block: the 16 B pass push constant.
inline constexpr auto KWaterVertexStageBlockParts =
	MakeBlockDeclarationParts(KWaterVertexStageBlocks);
/// @brief The adaptive-cut stage's TWO blocks: the node table, then the pass push constant.
inline constexpr auto KWaterQuadTreeVertexStageBlockParts =
	MakeBlockDeclarationParts(KWaterQuadTreeVertexStageBlocks);

static_assert(KWaterFragmentStageBlockParts.size() == 0u
		&& KWaterVertexStageBlockParts.size() == 1u
		&& KWaterVertexStageBlockParts[0].Type == EShaderProgramPartType::BlockDeclaration
		&& KWaterVertexStageBlockParts[0].Text == std::string_view(WaterDetail::KWaterPassBlockGlsl)
		&& KWaterVertexStageBlockParts[0].Binding.empty()
		&& KWaterQuadTreeVertexStageBlockParts.size() == 2u
		&& KWaterQuadTreeVertexStageBlockParts[0].Type == EShaderProgramPartType::BlockDeclaration
		&& KWaterQuadTreeVertexStageBlockParts[0].Text
			== std::string_view(WaterDetail::KWaterNodeTableBlockGlsl)
		&& KWaterQuadTreeVertexStageBlockParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KWaterQuadTreeVertexStageBlockParts[1].Text
			== std::string_view(WaterDetail::KWaterPassBlockGlsl)
		&& KWaterQuadTreeVertexStageBlockParts[0].Binding.empty()
		&& KWaterQuadTreeVertexStageBlockParts[1].Binding.empty(),
	"every stage block part must carry the generated declaration AND an EMPTY `Binding`: the water `.block`s"
	" spell `binding = N` literally, so a `GD_UBO_BINDING` token here would emit an `#undef`/`#define` pair "
	"that changes the bytes");

#include "Shaders/KWaterVertexStageGlsl.glsl.h"

// ── 1) The constant-patch vertex stage ──────────────────────────────────────────────────────────
//
// `[Preamble][snippet head][FRAME BLOCK][snippet tail][body head][PASS PUSH BLOCK][body tail]` -- seven
// parts, of which exactly two are declarations (the frame block at index 2 from the public snippet, the
// pass push constant at index 5 from this stage's own body).

/// @brief The parts of `Water.VertexStage` (7).
inline constexpr auto KWaterVertexProgramParts = JoinProgramParts(
	MakePreambleParts(KWaterVersionLine), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterVertexStageGlsl, KWaterVertexStageBlockParts));

/// @brief THE description of the camera-centred Gerstner mesh vertex stage (`Water.VertexStage`).
inline constexpr FShaderProgramDesc KWaterVertexProgramDesc = {
	"Water.VertexStage",
	EShaderStageType::Vertex,
	KWaterVertexProgramParts,
};

static_assert(KWaterVertexProgramParts.size() == 7u,
	"the mesh vertex stage is SEVEN parts -- [Preamble][frame snippet: head, FRAME BLOCK, tail]"
	"[body head][PASS PUSH BLOCK][body tail]");
static_assert(KWaterVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KWaterVertexProgramParts[0].Text == KWaterVersionLine,
	"part 0 IS the `Preamble`: the ONE `#version 450\\n`, first, by contract");
static_assert(CheckShaderProgramDesc(KWaterVertexProgramDesc).IsLegal(),
	"`Water.VertexStage` must satisfy the assembly contract at BUILD time: one `Preamble` carrying the ONE "
	"`#version` line, first, and the two declarations at their positions");

/// @brief The mesh vertex stage: ONE Gerstner grid, decoded from `gl_VertexIndex`.
///
/// Six vertices per quad (no index buffer): `gl_VertexIndex / 6` selects the cell and `% 6` the corner.
/// The displacement comes from the SAME `WaterGerstnerSum` the CPU reference mirrors, so a wave crest the
/// shader draws is the crest `EvaluateGerstnerCpu` reports to a buoyancy probe.
///
/// The patch is placed from the push constant ALONE (`uMeshParams.zw == MeshCenterXZ`), never from the
/// eye: an anchored body (a lake) therefore keeps every vertex, wave crest and shoreline on a fixed world
/// position while the camera flies, and the open-ocean mode only moves by whole cells (the module does the
/// `floor`), so a vertex never swims between two frames.
///
/// The Gerstner displacement is evaluated at the UNDISPLACED world XZ -- the standard Gerstner
/// parameterisation, where the horizontal displacement is a function of the flat coordinate. That is what
/// makes the height field single-valued (and therefore what makes `sum(Steepness) < 1` the exact condition
/// for a fold-free surface).
///
/// Assembled from `KWaterVertexProgramDesc` -- the desc IS the stage, so there is no `+=` chain to reorder.
[[nodiscard]] inline std::string BuildVertexGlsl()
{
	return AssembleShaderProgram(KWaterVertexProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildVertexGlsl`, kept VERBATIM as the byte-level
///        ORACLE of `Samples/Sandbox/Private/B4_WaterTests.h` (`B4.A1`).
///
/// The code the desc replaced: `BuildWaterGlsl`'s `+=` chain plus one `Source.replace` per marker. Removal
/// criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it with them.
[[nodiscard]] inline std::string BuildVertexGlslLegacy()
{
	return BuildWaterGlslLegacy(KWaterVertexStageGlsl, {}, KWaterVertexStageBlocks);
}

#include "Shaders/KWaterQuadTreeVertexStageGlsl.glsl.h"

// ── 2) The adaptive quad-tree vertex stage ──────────────────────────────────────────────────────
//
// `[Preamble][snippet head][FRAME BLOCK][snippet tail][body head][NODE TABLE BLOCK][body middle]
// [PASS PUSH BLOCK][body tail]` -- NINE parts. The node table precedes the push constant because that is
// the marker order of `KWaterQuadTreeVertexStageGlsl.glsl`, and the generated declarations bake their own
// literal slots (`binding = 12` / the push constant), so neither needs a token.

/// @brief The parts of `Water.QuadTreeVertexStage` (9).
inline constexpr auto KWaterQuadTreeVertexProgramParts = JoinProgramParts(
	MakePreambleParts(KWaterVersionLine), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterQuadTreeVertexStageGlsl, KWaterQuadTreeVertexStageBlockParts));

/// @brief THE description of the adaptive-cut instanced vertex stage (`Water.QuadTreeVertexStage`).
inline constexpr FShaderProgramDesc KWaterQuadTreeVertexProgramDesc = {
	"Water.QuadTreeVertexStage",
	EShaderStageType::Vertex,
	KWaterQuadTreeVertexProgramParts,
};

static_assert(KWaterQuadTreeVertexProgramParts.size() == 9u,
	"the quad-tree vertex stage is NINE parts -- the 3-part snippet, its body's five (TWO blocks) and the "
	"preamble");
static_assert(KWaterQuadTreeVertexProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration
		&& KWaterQuadTreeVertexProgramParts[2].Text
			== std::string_view(WaterDetail::KWaterBlockGlsl),
	"part 2 is the FRAME block: the public snippet's declaration always lands first, because its position "
	"comes from the snippet's own marker and not from this stage");
static_assert(CheckShaderProgramDesc(KWaterQuadTreeVertexProgramDesc).IsLegal(),
	"`Water.QuadTreeVertexStage` must satisfy the assembly contract at BUILD time: TWO declarations besides "
	"the frame block, each a `BlockDeclaration` at its position");

/// @brief The ADAPTIVE QUAD-TREE vertex stage: ONE INSTANCE PER NODE, the grid decoded from `gl_VertexIndex`.
///
/// The constant patch above draws a single `MeshResolution x MeshResolution` grid. This stage draws the
/// WHOLE adaptive cut in one instanced draw: `gl_InstanceIndex` selects the node out of the `binding = 12`
/// node table and `gl_VertexIndex` decodes the node's own `PatchGrid x PatchGrid` lattice plus its four
/// skirt strips.
///
/// Every placement decision is made from WORLD coordinates (`BaseXZ`), which is why adjacent nodes of
/// different levels agree on their shared edge: the Gerstner sum is a pure function of the world XZ, so two
/// nodes that compute the same `BaseXZ` (which the nested lattices + the continuous morph guarantee at the
/// hand-over distance) produce the same height to the last bit.
///
/// The two anti-crack mechanisms, both visible below:
///   1. `WaterNodeMorphCoordinate` snaps a vertex towards the PARENT's lattice as its distance grows, so at
///      `Morph.y` the node's vertices ARE the coarse neighbour's vertices;
///   2. the four skirt strips (`SkirtDrop`) extrude every border vertex straight down by `Morph.z` metres,
///      so a T-junction at any other distance is covered by a vertical wall instead of a hole.
///
/// The fragment stage is UNCHANGED (same four optics variants), so a quad-tree pass and the constant patch
/// shade identically -- only the geometry source differs.
[[nodiscard]] inline std::string BuildQuadTreeVertexGlsl()
{
	return AssembleShaderProgram(KWaterQuadTreeVertexProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildQuadTreeVertexGlsl`, the oracle of `B4.A2`.
[[nodiscard]] inline std::string BuildQuadTreeVertexGlslLegacy()
{
	return BuildWaterGlslLegacy(KWaterQuadTreeVertexStageGlsl, {}, KWaterQuadTreeVertexStageBlocks);
}

#include "Shaders/KWaterFragmentStageGlsl.glsl.h"

// ── 3) **DIAGNOSTIC-ONLY** — the PRE-F4b four optics variants (the acceptance suite's pins) ──────
//
// These four `constexpr` PREAMBLES + their four part tables + the `KWaterFragmentProgramDescs` array are the
// F2 shape of the optics, BEFORE the variant became `FShaderProgramDesc::Defines`. They are kept VERBATIM
// because `Samples/Sandbox/Private/B4_WaterTests.h` asserts their part counts, their `#version` shape and
// that their `Defines` list is EMPTY, and because the byte oracle (`BuildFragmentGlslLegacy`) is graded
// against them.
//
// The PRODUCTION path is the F4b section below (`KWaterFragmentVariantProgramDescs`): the SAME parts, with
// the two macros as `Defines`, assembled to identical bytes -- the equality is asserted by
// `Samples/Sandbox/Private/M2_OtherVariantsTests.h`.
//
// REMOVAL CRITERION: the batch that updates B4's "`Defines` is reserved" assertions (the class of assertion
// plan §M2-Step 0 already retired in `B2_ShaderProgramDescTests.h`) deletes these four preambles, their four
// part tables and `KWaterFragmentProgramDescs`.
//
// The two optionals are selected by PREPROCESSOR defines, so the variant is a property of the `Preamble`
// part -- the ONLY part allowed to carry text between the `#version` line and the snippet (a `#define`
// after the snippet would be too late for the snippet's own `#if`, and a second `Preamble` part is refused
// by the contract). Four preambles, four part tables, four descs: one per `(bShoreSdf, bSkyCube)` pair.
//
// The bytes are exactly what `BuildWaterGlsl(Body, Defines, {})` produced: `#version 450\n` followed by
// `#define WATER_SHORE_SDF 0|1\n#define WATER_SKY_CUBE 0|1\n`.

/// @brief Variant 0 -- neither optional input: the core optics only.
inline constexpr std::string_view KWaterFragmentPreambleNoOptional =
	"#version 450\n#define WATER_SHORE_SDF 0\n#define WATER_SKY_CUBE 0\n";
/// @brief Variant 1 -- the external shoreline distance field at its own slot.
inline constexpr std::string_view KWaterFragmentPreambleShoreSdf =
	"#version 450\n#define WATER_SHORE_SDF 1\n#define WATER_SKY_CUBE 0\n";
/// @brief Variant 2 -- the external sky `TextureCube` at the slot the SDF would have taken.
inline constexpr std::string_view KWaterFragmentPreambleSkyCube =
	"#version 450\n#define WATER_SHORE_SDF 0\n#define WATER_SKY_CUBE 1\n";
/// @brief Variant 3 -- both, the sky cube at the slot AFTER the SDF's.
inline constexpr std::string_view KWaterFragmentPreambleShoreSdfSkyCube =
	"#version 450\n#define WATER_SHORE_SDF 1\n#define WATER_SKY_CUBE 1\n";

static_assert(KWaterFragmentPreambleNoOptional.starts_with(KWaterVersionLine)
		&& KWaterFragmentPreambleShoreSdf.starts_with(KWaterVersionLine)
		&& KWaterFragmentPreambleSkyCube.starts_with(KWaterVersionLine)
		&& KWaterFragmentPreambleShoreSdfSkyCube.starts_with(KWaterVersionLine),
	"every fragment variant's `Preamble` must START with the ONE `#version 450\\n`: glslang accepts the "
	"directive only as the first token of the stage");
static_assert(CountVersionDirectives(KWaterFragmentPreambleNoOptional) == 1u
		&& CountVersionDirectives(KWaterFragmentPreambleShoreSdf) == 1u
		&& CountVersionDirectives(KWaterFragmentPreambleSkyCube) == 1u
		&& CountVersionDirectives(KWaterFragmentPreambleShoreSdfSkyCube) == 1u,
	"each variant preamble carries exactly ONE directive (the defines follow it on their own lines)");
static_assert(CountVersionDirectives(KWaterFragmentStageGlsl) == 0u,
	"`KWaterFragmentStageGlsl.glsl` is a BODY: the variant preamble owns its `#version`, and a body that "
	"re-emitted one is the exact defect F2 exists to kill");

/// @brief The parts of `Water.FragmentStage.NoOptional` (5).
inline constexpr auto KWaterFragmentProgramPartsNoOptional = JoinProgramParts(
	MakePreambleParts(KWaterFragmentPreambleNoOptional), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterFragmentStageGlsl, KWaterFragmentStageBlockParts));

/// @brief The parts of `Water.FragmentStage.ShoreSdf` (5).
inline constexpr auto KWaterFragmentProgramPartsShoreSdf = JoinProgramParts(
	MakePreambleParts(KWaterFragmentPreambleShoreSdf), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterFragmentStageGlsl, KWaterFragmentStageBlockParts));

/// @brief The parts of `Water.FragmentStage.SkyCube` (5).
inline constexpr auto KWaterFragmentProgramPartsSkyCube = JoinProgramParts(
	MakePreambleParts(KWaterFragmentPreambleSkyCube), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterFragmentStageGlsl, KWaterFragmentStageBlockParts));

/// @brief The parts of `Water.FragmentStage.ShoreSdfSkyCube` (5).
inline constexpr auto KWaterFragmentProgramPartsShoreSdfSkyCube = JoinProgramParts(
	MakePreambleParts(KWaterFragmentPreambleShoreSdfSkyCube), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterFragmentStageGlsl, KWaterFragmentStageBlockParts));

static_assert(KWaterFragmentProgramPartsNoOptional.size() == 5u
		&& KWaterFragmentProgramPartsShoreSdf.size() == 5u
		&& KWaterFragmentProgramPartsSkyCube.size() == 5u
		&& KWaterFragmentProgramPartsShoreSdfSkyCube.size() == 5u,
	"each optics variant is FIVE parts -- [Preamble][frame snippet: head, FRAME BLOCK, tail][body]. The body "
	"declares no block: it reads the frame block of the shared snippet and its samplers are image bindings");

/// @brief THE four descriptions of the optics fragment stage, INDEXED BY `(bShoreSdf ? 1 : 0) | (bSkyCube ? 2 : 0)`.
///
/// The index is the variant number the module already uses for its PSO table and for its
/// `BindSampledTexture` sequence (`0` none, `1` SDF, `2` cube, `3` both), so `BuildFragmentGlsl` is one
/// arithmetic expression and one array read -- there is no branch that could assemble the wrong preamble.
inline constexpr std::array<FShaderProgramDesc, 4u> KWaterFragmentProgramDescs = { {
	{ "Water.FragmentStage.NoOptional", EShaderStageType::Fragment,
		KWaterFragmentProgramPartsNoOptional },
	{ "Water.FragmentStage.ShoreSdf", EShaderStageType::Fragment, KWaterFragmentProgramPartsShoreSdf },
	{ "Water.FragmentStage.SkyCube", EShaderStageType::Fragment, KWaterFragmentProgramPartsSkyCube },
	{ "Water.FragmentStage.ShoreSdfSkyCube", EShaderStageType::Fragment,
		KWaterFragmentProgramPartsShoreSdfSkyCube },
} };

static_assert(KWaterFragmentProgramDescs[0u].Stage == EShaderStageType::Fragment
		&& KWaterFragmentProgramDescs[1u].Stage == EShaderStageType::Fragment
		&& KWaterFragmentProgramDescs[2u].Stage == EShaderStageType::Fragment
		&& KWaterFragmentProgramDescs[3u].Stage == EShaderStageType::Fragment,
	"all four optics variants compile as the FRAGMENT stage -- recorded on the desc, never inferred from "
	"the Id");
static_assert(CheckShaderProgramDesc(KWaterFragmentProgramDescs[0u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentProgramDescs[1u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentProgramDescs[2u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentProgramDescs[3u]).IsLegal(),
	"all four optics variants must satisfy the assembly contract at BUILD time: the variant defines live "
	"inside the ONE `Preamble` part, so `#version` is still the first token");

// ── F4b — the OPTICS variant domain: `ShoreSdf x SkyCube` = 4 legal variants ──────────────────────
//
// The two optional inputs are ONE domain with TWO axes, declared here ONCE. Before F4b the variant reached
// glslang as the TEXT of a `Preamble` (`#define WATER_SHORE_SDF n\n#define WATER_SKY_CUBE n\n` concatenated by
// `BuildWaterGlslLegacy`'s caller). It is now `FShaderProgramDesc::Defines`: the resolver below produces the
// two `(name, value)` entries and the renderer's ONE assembler emits them directly after `#version`, so no
// caller builds a `#define` line and the directive cannot be re-emitted.

/// @brief `WATER_SHORE_SDF`: whether the external shoreline distance field is declared at its own slot.
enum class EWaterShoreSdfType : std::uint32_t
{
	/// @brief No distance field: the foam term falls back to water depth + noise alone.
	Off = 0,
	/// @brief Declare (and `#if`-gate) the external shoreline SDF at binding 6.
	On = 1,
};

/// @brief `WATER_SKY_CUBE`: whether the external sky `TextureCube` is declared (after the SDF when both live).
enum class EWaterSkyCubeType : std::uint32_t
{
	/// @brief No sky cube: the Fresnel term uses the neutral unit-radiance placeholder.
	Off = 0,
	/// @brief Declare the caller's sky cube at binding 6, or 7 when the SDF already took 6.
	On = 1,
};

/// @brief The optics axis table: TWO axes, `2 x 2 == 4` combinations.
///
/// `bInterface == true` for BOTH: an optional input is exactly a "declare the sampler or not" decision, so
/// each axis changes the descriptor-set shape (`SampledTextureBindingCount`) as well as the code -- which is
/// the reason the four variants exist at all (an unbound `sampler2D` is a validation error, an undeclared one
/// is a legal pipeline).
inline constexpr std::array<FAxisDesc, 2u> KWaterFragmentAxes = MakeAxisTable(
	std::array<FAxisDesc, 2u>{ {
		{ 0u, "ShoreSdf", 2u, true },
		{ 1u, "SkyCube", 2u, true },
	} });

/// @brief What `Water.FragmentStage` does with the two axes: it reads BOTH (each gates a sampler and a term).
inline constexpr std::array<FAxisUsageEntry, 2u> KWaterFragmentAxisUsage =
	MakeAxisUsageTable<2u>(std::array<FAxisUsageEntry, 2u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
		{ 1u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The optics domain: two axes, four combinations, all four `Legal`.
inline constexpr FVariantDomain KWaterFragmentVariantDomain = {
	"WorldFX.Water.FragmentStage",
	KWaterFragmentAxes,
	nullptr,
	4u,
};

static_assert(IsAxisTableValid(KWaterFragmentAxes),
	"the water axis table must be `MakeAxisTable`-valid: indices 0..N-1, a value count, a unique name");
static_assert(IsAxisUsageTableValid(KWaterFragmentAxisUsage,
		static_cast<std::uint32_t>(KWaterFragmentAxes.size())),
	"the water usage table must name EVERY axis exactly once (G4: a new axis cannot be forgotten)");
static_assert(IsAxisConsumed(KWaterFragmentAxisUsage, 0u) && IsAxisConsumed(KWaterFragmentAxisUsage, 1u),
	"both optional inputs are read by the optics body: an axis declared `NotApplicable` would be a dead "
	"sampler");
static_assert(GetVariantDomainSize(KWaterFragmentAxes) == KWaterFragmentVariantDomain.MaxCandidates,
	"the declared upper bound must be the domain's real size (4), or a coverage test would grade a phantom");

/// @brief The verdict + the `#define`s of ONE optics variant.
struct FWaterFragmentVariantResolution
{
	/// @brief `Legal` for all four combinations: each is a shipped pipeline.
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Empty when `Legality == Legal`.
	std::string_view Reason{};

	/// @brief `WATER_SHORE_SDF` then `WATER_SKY_CUBE`, in the pre-migration `Defines +=` order.
	std::array<FShaderDefine, 2u> Defines{};

	/// @brief How many entries of `Defines` are live (always `2`).
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief THE optics resolver: the two `#define`s of ONE `(ShoreSdf, SkyCube)` pair.
///
/// The values are `0` / `1` (the body reads them with `#if`, and `#if WATER_SHORE_SDF` needs an integer), and
/// the ORDER is the pre-migration one -- the same two `Defines +=` lines, now data.
[[nodiscard]] constexpr FWaterFragmentVariantResolution ResolveWaterFragmentVariant(
	EWaterShoreSdfType ShoreSdf, EWaterSkyCubeType SkyCube) noexcept
{
	FWaterFragmentVariantResolution Resolution{};
	Resolution.Defines[0] = FShaderDefine{ "WATER_SHORE_SDF",
		(ShoreSdf == EWaterShoreSdfType::On) ? std::string_view{ "1" } : std::string_view{ "0" } };
	Resolution.Defines[1] = FShaderDefine{ "WATER_SKY_CUBE",
		(SkyCube == EWaterSkyCubeType::On) ? std::string_view{ "1" } : std::string_view{ "0" } };
	Resolution.DefineCount = 2u;
	return Resolution;
}

/// @brief The parts of EVERY optics variant: `[Preamble "#version 450\n"][frame snippet][body]` (5).
///
/// ONE table for all four variants, because the variant is `Defines` now: the `Preamble` is the directive
/// alone and the two macros are emitted by the assembler, so a variant cannot accidentally change a part.
inline constexpr auto KWaterFragmentVariantProgramParts = JoinProgramParts(
	MakePreambleParts(KWaterVersionLine), WaterDetail::KWaterSnippetParts,
	MakeMarkedProgramParts(KWaterFragmentStageGlsl, KWaterFragmentStageBlockParts));

/// @brief The four variants' resolutions, in the DOMAIN's strict mixed-radix order.
///
/// Axis 0 (`ShoreSdf`) is the MOST significant digit, so the index IS the enumeration index of
/// `KWaterFragmentVariantDomain` -- a cook or a coverage report that walks the domain can index this table
/// directly instead of translating between two orderings.
inline constexpr std::array<FWaterFragmentVariantResolution, 4u> KWaterFragmentVariantResolutions = { {
	ResolveWaterFragmentVariant(EWaterShoreSdfType::Off, EWaterSkyCubeType::Off),
	ResolveWaterFragmentVariant(EWaterShoreSdfType::Off, EWaterSkyCubeType::On),
	ResolveWaterFragmentVariant(EWaterShoreSdfType::On, EWaterSkyCubeType::Off),
	ResolveWaterFragmentVariant(EWaterShoreSdfType::On, EWaterSkyCubeType::On),
} };

/// @brief THE four PRODUCTION descriptions of the optics fragment stage, in the same mixed-radix order.
///
/// The `Id` of each variant is the pre-migration table's (the pipeline's `DebugName`), and the `Preamble` is
/// now the ONE directive for all four -- the difference the compiler sees is the `Defines` list.
inline constexpr std::array<FShaderProgramDesc, 4u> KWaterFragmentVariantProgramDescs = { {
	{ "Water.FragmentStage.NoOptional", EShaderStageType::Fragment, KWaterFragmentVariantProgramParts,
		KWaterFragmentVariantResolutions[0u].GetDefines() },
	{ "Water.FragmentStage.SkyCube", EShaderStageType::Fragment, KWaterFragmentVariantProgramParts,
		KWaterFragmentVariantResolutions[1u].GetDefines() },
	{ "Water.FragmentStage.ShoreSdf", EShaderStageType::Fragment, KWaterFragmentVariantProgramParts,
		KWaterFragmentVariantResolutions[2u].GetDefines() },
	{ "Water.FragmentStage.ShoreSdfSkyCube", EShaderStageType::Fragment,
		KWaterFragmentVariantProgramParts, KWaterFragmentVariantResolutions[3u].GetDefines() },
} };

static_assert(KWaterFragmentVariantProgramParts.size() == KWaterFragmentProgramPartsNoOptional.size(),
	"the production table is the pre-migration table with a directive-only `Preamble`: the part COUNT must "
	"not change, or the snippet/body would be sliced differently");
static_assert(KWaterFragmentVariantProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KWaterFragmentVariantProgramParts[0u].Text == KWaterVersionLine,
	"the production `Preamble` IS the ONE `#version 450\\n`: the two macros are `Defines`, emitted after it");
static_assert(CheckShaderProgramDesc(KWaterFragmentVariantProgramDescs[0u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentVariantProgramDescs[1u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentVariantProgramDescs[2u]).IsLegal()
		&& CheckShaderProgramDesc(KWaterFragmentVariantProgramDescs[3u]).IsLegal(),
	"all four optics productions must satisfy the assembly contract at BUILD time: the directive is the "
	"first token and the macros are a FIELD, so no caller can place one above it");
static_assert(KWaterFragmentVariantResolutions[0u].GetDefines().size() == 2u
		&& KWaterFragmentVariantResolutions[1u].GetDefines().size() == 2u
		&& KWaterFragmentVariantResolutions[2u].GetDefines().size() == 2u
		&& KWaterFragmentVariantResolutions[3u].GetDefines().size() == 2u,
	"every optics variant defines BOTH switches: the body reads `WATER_SHORE_SDF` and `WATER_SKY_CUBE` with "
	"`#if`, and an undefined one is a compile error, not a default");
static_assert(KWaterFragmentVariantResolutions[0u].Defines[0u].Value == "0"
		&& KWaterFragmentVariantResolutions[1u].Defines[0u].Value == "0"
		&& KWaterFragmentVariantResolutions[2u].Defines[0u].Value == "1"
		&& KWaterFragmentVariantResolutions[3u].Defines[0u].Value == "1",
	"`WATER_SHORE_SDF` must follow axis 0 (`ShoreSdf`), which is the MOST significant digit of the variant");

/// @brief ONE fragment variant of the water optics.
///
/// The order of the steps is the physical order, and the demo grades each of them:
///   0. **occlusion**: one Reverse-Z compare against the opaque scene depth DISCARDS every fragment the
///      terrain / shore / rock / tree / building already covers. Without it the water is a sheet of foam
///      and sky reflection painted over dry land, because the water pass tests its own (cleared) depth;
///   1. reconstruct the seabed world position from the stored Reverse-Z depth (inverse projection);
///   2. `WaterDepth = max(WaterY - SceneWorldY, 0)` and the screen-space refraction, whose offset is
///      DEPTH GATED: an offset that lands on a world point ABOVE the surface is a foreground object seen
///      through the water, and falling back to the un-offset uv is what removes that ghost;
///   3. the double-layer Voronoi caustic, applied to the BOTTOM colour (it is light landing on the sand);
///   4. Beer-Lambert EXTINCTION over the slant path plus the water COLUMN's own in-scattering
///      (`WaterApplyAbsorptionSplit`: two independent distances, no blend weight);
///   5. two-source foam (water depth + the optional distance field), broken up by time-varying noise;
///   6. Schlick Fresnel into the caller's sky (`TextureCube`, or the neutral unit-radiance placeholder when
///      no producer is installed) and the GGX sun glitter lobe, which reflects the caller's sun radiance.
///
/// Assembled from `KWaterFragmentVariantProgramDescs[Variant]`; the variant only picks a `Defines` list (two
/// macros), so all four variants share the snippet, the body AND every part -- the preamble included.
/// @param bShoreSdf Declare (and `#if`-gate) the external shoreline distance field at binding 6.
/// @param bSkyCube Declare the external sky `TextureCube` at binding 6 or 7 (after the SDF when both live).
[[nodiscard]] inline std::string BuildFragmentGlsl(bool bShoreSdf, bool bSkyCube)
{
	// The domain's strict mixed-radix index: axis 0 (`ShoreSdf`) is the MOST significant digit, so this is
	// also the index a cook gets by enumerating `KWaterFragmentVariantDomain`.
	const std::size_t Variant = (bShoreSdf ? 2u : 0u) | (bSkyCube ? 1u : 0u);
	return AssembleShaderProgram(KWaterFragmentVariantProgramDescs[Variant]);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildFragmentGlsl`, the oracle of `B4.A3`..`B4.A6`.
///
/// The code the descs replaced, including the two `Defines +=` lines whose order the resolver's list
/// reproduces entry for entry.
[[nodiscard]] inline std::string BuildFragmentGlslLegacy(bool bShoreSdf, bool bSkyCube)
{
	std::string Defines;
	Defines += bShoreSdf ? "#define WATER_SHORE_SDF 1\n" : "#define WATER_SHORE_SDF 0\n";
	Defines += bSkyCube ? "#define WATER_SKY_CUBE 1\n" : "#define WATER_SKY_CUBE 0\n";

	return BuildWaterGlslLegacy(KWaterFragmentStageGlsl, Defines, KWaterFragmentStageBlocks);
}

// ── The marker counts: a BUILD-time property of every stage ────────────────────────────────────────
//
// A `.glsl` whose declaration was deleted without leaving the marker -- or whose marker was duplicated --
// fails the build of every consumer here, not the first frame. It is also the number of texts the
// assembler loop consumes, so these `static_assert`s are what prove the splice can neither run out of
// markers nor leave one behind at run time (the desc path converts them at compile time; the oracle still
// splices them at run time, and both read the SAME table above).
static_assert(WaterDetail::CountUboBlockMarkers(KWaterVertexStageGlsl) == KWaterVertexStageBlocks.size(),
	"the constant-patch vertex stage declares exactly one block besides the frame block (the pass push)");
static_assert(WaterDetail::CountUboBlockMarkers(KWaterQuadTreeVertexStageGlsl)
	== KWaterQuadTreeVertexStageBlocks.size(),
	"the adaptive quad-tree stage declares exactly two blocks besides the frame block (node table + push)");
static_assert(WaterDetail::CountUboBlockMarkers(KWaterFragmentStageGlsl) == KWaterFragmentStageBlocks.size(),
	"the optics fragment stage declares NO block of its own: the frame block comes from the snippet");

} // namespace Maho::WaterShaders