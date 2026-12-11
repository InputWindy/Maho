/// @file
/// @brief The terrain GLSL stages: the CDLOD vertex stage (continuous morphing), the direct-draw PBR
///        fragment stage (Height-Lerp + steep-slope triplanar), the RVT-atlas fragment variant and the
///        compute kernel that bakes a page of the same surface into a virtual-texture physical tile.
///
/// Every stage is assembled from the PUBLIC snippet `KTerrainSurfaceGlsl`, so the CPU reference and the
/// GPU implementation are the same expression tree by construction. The vertex stage is shared verbatim by
/// the PBR pipeline and the `PositionOnly` depth / CSM pipeline (they differ only in the fragment stage and
/// the colour attachment), which is what guarantees the depth pass and the shading pass produce the SAME
/// geometry.
///
/// The morph itself, once more, because it is the whole CDLOD contract:
/// @code
///   Grid     = aLocalXZ * PatchGridSize;             // the vertex's own lattice coordinate
///   Snapped  = floor(Grid * 0.5 + 0.5) * 2.0;        // the PARENT lattice (even points only)
///   Morphed  = mix(Grid, Snapped, Factor) / PatchGridSize;
///   Factor   = clamp((Distance - MorphStart) / (MorphEnd - MorphStart), 0, 1);
/// @endcode
/// `Factor` depends only on the vertex's world XZ distance, so two neighbouring patches at the same level
/// compute the SAME factor on their shared edge, and a patch reaching `Factor == 1` sits exactly on its
/// parent's lattice -- which is where the parent is at `Factor == 0`. Both sides then sample the same
/// height texel with the same bilinear weights, so the seam is watertight to float precision.
///
/// ## What the F2 migration changed (and what it did NOT)
///
/// Before this batch every stage was a `std::string` built by `BuildTerrainGlsl` -- one append sequence plus
/// a marker search:
///
///     Source += "#version 450\n";                        // the caller decided where `#version` goes
///     Source += KTerrainSurfaceGlsl;                     // ... and injected the shared snippet
///     Source += Body;                                    // ... and the body, with its marker inside it
///     SubstituteBlockMarkers(Source, {Frame, BodyBlock}); // a TEXT SEARCH per block
///
/// Each stage is now a `FShaderProgramDesc` -- ONE ordered part table (plan item F2) -- walked by the
/// renderer's ONE assembler (`Render/ShaderProgramDesc.h`):
///
///     [Preamble "#version 450\n"] [snippet head] [FRAME BLOCK] [snippet tail]
///                                 [body head] [BODY BLOCK 0] [body tail]
///
/// so:
///   - the `#version` line is the ONE `Preamble` part and can never be re-emitted by a body;
///   - the shared snippet is a `SourceText` part, so one spliced twice is a REFUSED `DuplicatedPart`
///     instead of a GLSL redeclaration;
///   - each parameter block is a `BlockDeclaration` part AT ITS POSITION, and the position is the LIST --
///     the marker was converted into a part index ONCE, at COMPILE time, in `KTerrainSurfaceParts`
///     (`Terrain/ITerrain.h`) and in the per-stage tables below. Nothing searches any text.
///
/// A terrain `.block` declares a LITERAL `binding` (`KTerrainBlockGlsl` spells `binding = 0`), so every
/// block part here carries NO `Binding` token and the assembler emits the declaration text alone -- not the
/// `#undef` / `#define GD_UBO_BINDING` pair a macro-slotted plugin emits. That is why the assembled length
/// of every terrain stage is exactly the sum of its parts' lengths.
///
/// The `.glsl` bodies are BYTE-FROZEN, so the marker lines stay where they are; the five pre-desc builders
/// survive as the **DIAGNOSTIC-ONLY** `...Legacy()` oracles at the bottom of this header, and
/// `Samples/Sandbox/Private/B4_TerrainTests.h` proves every new path is byte-identical to its oracle.
#pragma once

#include <Terrain/ITerrain.h>

#include "TerrainFrame.generated.h"
#include "TerrainShadowBlock.generated.h"
#include "TerrainBakePush.generated.h"
#include "TerrainPatchPush.generated.h"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace Maho::TerrainShaders
{

/// @brief The CDLOD vertex stage (used by BOTH the PBR and the `PositionOnly` pipelines).
///
/// Reads `aLocalXZ` (a `Float2` patch-local position in `[0, 1]`), the per-patch 64-byte push constant and
/// the Set 0 frame block, morphs the vertex, samples the height field and writes `vWorldPosition`.
#include "Shaders/KTerrainVertexStageGlsl.glsl.h"

/// @brief The direct-draw fragment stage: eight-layer Height-Lerp + steep-slope triplanar, per pixel.
///
/// The height and the normal are re-evaluated from the height field AT THE PIXEL, not interpolated from the
/// vertices, so the shading is independent of the triangle the pixel landed on -- which is also what makes
/// it comparable to `EvaluateTerrainSurfaceCpu` texel for texel.
#include "Shaders/KTerrainFragmentStageGlsl.glsl.h"

/// @brief The SHADOWED direct-draw fragment stage: the same surface model, lit through a 4-cascade atlas.
///
/// It is a SEPARATE variant (not a `#define` inside the default body) so the unshadowed pipeline keeps its
/// exact three-slot descriptor set: `P4.4` compares a rendered texel against `EvaluateTerrainSurfaceCpu`
/// within a few 8-bit steps, and that comparison only stays meaningful if the lighting formula the test
/// grades is untouched. The shadow variant therefore binds TWO extra resources (`binding = 1` = the
/// `FTerrainShadowBlock`, `binding = 7` = the atlas) and changes the LIGHTING, never the surface.
///
/// The lighting model is A8's `E * NdotL` in both variants; this one multiplies the direct term by the
/// cascade visibility and adds the caller's sky irradiance as the ambient term. The retired
/// `ShadowAmbient` floor (a plugin-local fraction of the sun) is gone: a shadowed surface loses the SUN,
/// not a tuned percentage of it, and what it keeps receiving is the SKY -- a number the caller owns
/// (`FTerrainDrawDesc::SkyIrradiance`, the same field semantic as batch E's `FFoliageDrawDesc`).
#include "Shaders/KTerrainShadowFragmentStageGlsl.glsl.h"

/// @brief The RVT-atlas fragment stage: ONE virtual-texture sample instead of the whole layer stack.
///
/// It implements the SAME page-table decode + 4 px border mapping as `KVirtualTextureSampleGlsl`, minus the
/// GPU feedback atomic. That omission is deliberate: a FRAGMENT stage that writes an SSBO requires the
/// device's `fragmentStoresAndAtomics` feature, which this RHI does not enable on ANY tier, so the standard
/// snippet would be rejected by the Validation Layer the moment the pipeline was created. Page requests
/// therefore belong to a compute pass -- which is where an RVT's feedback lives in every industrial
/// renderer anyway (a coarse compute streamer pass, not a per-pixel atomic).
///
/// Binding layout: `4` = the height field (shared with the VERTEX stage, which needs the same set/binding
/// type), `5` = page table (`usampler2D`), `6` = physical atlas. Putting the page table at binding 4 would
/// collide with the vertex stage's `sampler2D` height map -- one Set 0 binding cannot be float-typed in one
/// stage and uint-typed in another, and the Validation Layer reports exactly that as a format mismatch.
#include "Shaders/KTerrainRvtFragmentStageGlsl.glsl.h"

/// @brief The RVT bake kernel: one physical tile of the terrain surface, border included.
///
/// Contract, straight from `IVirtualTextureBakeProvider`:
///   - the destination is `TileSizeWithBorder x TileSizeWithBorder` (`136 x 136`) at `DstOffset`;
///   - the inner `128 x 128` is the page's real content, the 4 px border REPLICATES the edge texels (done by
///     clamping the local coordinate), which is what keeps a hardware bilinear tap across a page seam from
///     bleeding the neighbour's colour in;
///   - `PageX / PageY / MipLevel` name the virtual page, so the kernel derives the world rectangle itself.
///
/// Push constants (32 B): `uPage = (PageX, PageY, MipLevel, VirtualResolution)`,
/// `uTarget = (DstX, DstY, TileSize, Border)`. The world size and the whole layer stack come from the
/// terrain frame block at `binding = 0`, i.e. from the SAME data the direct-draw path shades with.
#include "Shaders/KTerrainBakeStageGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The per-stage block manifests — as PARTS (the ONE declaration of "which block this stage owns")
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `Private/Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin splices
// -- the frame block (`TerrainFrame.block`, in the PUBLIC snippet, declared once in `KTerrainSurfaceParts`),
// the cascade block (`TerrainShadowBlock.block`) and the two push constants (`TerrainPatchPush.block`,
// `TerrainBakePush.block`). Each `.glsl` keeps one `//@MAHO_UBO_BLOCK@` line at exactly the position its
// hand-written `layout(...)` declaration used to occupy.
//
// Each table below is that stage's OWN blocks (the frame block is the snippet's, not the stage's), as
// `BlockPart`s with NO token: a terrain `.block` carries a literal `binding`, so the assembler splices the
// text and emits no `#define` line. The legacy oracles take the same texts as
// `std::span<const std::string_view>`, and `TerrainBlockTexts` DERIVES that list from these very parts --
// one declaration of "which block", two consumers, so the oracle cannot drift from the desc it reconciles.

/// @brief The block each stage declares besides the frame block, as typed parts (no `Binding`: literal).
inline constexpr std::array<FShaderProgramPart, 1u> KTerrainVertexStageBlockParts = {
	{ BlockPart(TerrainDetail::KTerrainPatchBlockGlsl) } };
inline constexpr std::array<FShaderProgramPart, 0u> KTerrainFragmentStageBlockParts = {};
inline constexpr std::array<FShaderProgramPart, 1u> KTerrainShadowFragmentStageBlockParts = {
	{ BlockPart(TerrainDetail::KTerrainShadowBlockGlsl) } };
inline constexpr std::array<FShaderProgramPart, 0u> KTerrainRvtFragmentStageBlockParts = {};
inline constexpr std::array<FShaderProgramPart, 1u> KTerrainBakeStageBlockParts = {
	{ BlockPart(TerrainDetail::KTerrainBakeBlockGlsl) } };

/// @brief The `Text` of each block part, in order -- the list the legacy marker splice consumes.
///
/// A projection, not a second declaration: it exists so `Build*GlslLegacy()` receives EXACTLY the texts the
/// desc splices, which is what makes "the oracle reconciles the migration" a statement about one block
/// manifest instead of two that happen to agree today.
template <std::size_t Count>
[[nodiscard]] constexpr std::array<std::string_view, Count> TerrainBlockTexts(
	const std::array<FShaderProgramPart, Count>& Parts) noexcept
{
	std::array<std::string_view, Count> Texts{};
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Texts[Index] = Parts[Index].Text;
	}
	return Texts;
}

/// @brief The generated blocks of each stage, in ITS marker order (`0` entries = frame block only).
inline constexpr std::array<std::string_view, 1u> KTerrainVertexStageBlocks =
	TerrainBlockTexts(KTerrainVertexStageBlockParts);
inline constexpr std::array<std::string_view, 0u> KTerrainFragmentStageBlocks =
	TerrainBlockTexts(KTerrainFragmentStageBlockParts);
inline constexpr std::array<std::string_view, 1u> KTerrainShadowFragmentStageBlocks =
	TerrainBlockTexts(KTerrainShadowFragmentStageBlockParts);
inline constexpr std::array<std::string_view, 0u> KTerrainRvtFragmentStageBlocks =
	TerrainBlockTexts(KTerrainRvtFragmentStageBlockParts);
inline constexpr std::array<std::string_view, 1u> KTerrainBakeStageBlocks =
	TerrainBlockTexts(KTerrainBakeStageBlockParts);

// ── The marker counts: a BUILD-time property of every stage ────────────────────────────────────────
//
// A `.glsl` whose declaration was deleted without leaving the marker -- or whose marker was duplicated --
// fails the build of every consumer here, not the first frame. It is also the number of texts the part
// table consumes, so these `static_assert`s are what prove the splice can neither run out of markers nor
// leave one behind.
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainSurfaceGlsl) == 1u,
	"the public terrain snippet carries EXACTLY one block marker: the frame block's");
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainVertexStageGlsl)
	== KTerrainVertexStageBlockParts.size(),
	"the CDLOD vertex stage declares exactly one block besides the frame block (the patch push constant)");
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainFragmentStageGlsl)
	== KTerrainFragmentStageBlockParts.size(),
	"the direct-draw fragment stage declares NO block of its own: the frame block comes from the snippet");
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainShadowFragmentStageGlsl)
	== KTerrainShadowFragmentStageBlockParts.size(),
	"the shadowed fragment stage declares exactly one block besides the frame block (the cascade block)");
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainRvtFragmentStageGlsl)
	== KTerrainRvtFragmentStageBlockParts.size(),
	"the RVT fragment stage declares NO block of its own: the frame block comes from the snippet");
static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainBakeStageGlsl)
	== KTerrainBakeStageBlockParts.size(),
	"the RVT bake kernel declares exactly one block besides the frame block (the bake push constant)");

// ── The `#version` proofs: a body that re-emits a header is a BUILD failure ───────────────────────
//
// The ONE `#version` of every complete stage is its `Preamble` part. A body that carried one too would be
// the exact defect F2 exists to kill (glslang only accepts the directive as the FIRST token of a stage),
// and `CheckShaderProgramDesc` would refuse it as `MultipleVersionDirectives`.
static_assert(CountVersionDirectives(KTerrainVertexStageGlsl) == 0u,
	"the CDLOD vertex stage is a BODY: `KTerrainVertexProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KTerrainFragmentStageGlsl) == 0u,
	"the direct-draw fragment stage is a BODY: `KTerrainFragmentProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KTerrainShadowFragmentStageGlsl) == 0u,
	"the shadow fragment stage is a BODY: `KTerrainShadowFragmentProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KTerrainRvtFragmentStageGlsl) == 0u,
	"the RVT fragment stage is a BODY: `KTerrainRvtFragmentProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KTerrainBakeStageGlsl) == 0u,
	"the bake kernel is a BODY: `KTerrainBakeProgramDesc` owns its `#version`");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The five static descs — ONE ordered part table per stage, assembled by the renderer's ONE assembler
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The part counts follow from the primitives, never from a number typed by hand: `JoinProgramParts` sizes
// its result as the SUM of its inputs, `KTerrainSurfaceParts` is `[head][FRAME BLOCK][tail]` (3), and
// `MakeMarkedProgramParts` is `2 * BlockCount + 1`. A stage with one own block is therefore
// `1 + 3 + 3 = 7` parts and a frame-only stage `1 + 3 + 1 = 5`.

/// @brief The parts of `Terrain.Vertex` (7): `[Preamble][head][FRAME][tail][head][PATCH][tail]`.
inline constexpr auto KTerrainVertexProgramParts = JoinProgramParts(MakePreambleParts("#version 450\n"),
	KTerrainSurfaceParts,
	MakeMarkedProgramParts(KTerrainVertexStageGlsl, KTerrainVertexStageBlockParts));

/// @brief THE description of the CDLOD vertex stage (`Terrain.Vertex`).
inline constexpr FShaderProgramDesc KTerrainVertexProgramDesc = {
	"Terrain.Vertex",
	EShaderStageType::Vertex,
	KTerrainVertexProgramParts,
};

static_assert(CheckShaderProgramDesc(KTerrainVertexProgramDesc).IsLegal(),
	"`Terrain.Vertex` must satisfy the assembly contract at BUILD time: one `Preamble` carrying the ONE "
	"`#version` line, first, and the frame + patch blocks at their positions");

/// @brief The parts of `Terrain.Fragment` (5): the prologue, the snippet's three, the body.
inline constexpr auto KTerrainFragmentProgramParts = JoinProgramParts(MakePreambleParts("#version 450\n"),
	KTerrainSurfaceParts, MakeMarkedProgramParts(KTerrainFragmentStageGlsl, KTerrainFragmentStageBlockParts));

/// @brief THE description of the direct-draw fragment stage (`Terrain.Fragment`).
inline constexpr FShaderProgramDesc KTerrainFragmentProgramDesc = {
	"Terrain.Fragment",
	EShaderStageType::Fragment,
	KTerrainFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KTerrainFragmentProgramDesc).IsLegal(),
	"`Terrain.Fragment` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Terrain.ShadowFragment` (7).
inline constexpr auto KTerrainShadowFragmentProgramParts = JoinProgramParts(
	MakePreambleParts("#version 450\n"), KTerrainSurfaceParts,
	MakeMarkedProgramParts(KTerrainShadowFragmentStageGlsl, KTerrainShadowFragmentStageBlockParts));

/// @brief THE description of the shadowed direct-draw fragment stage (`Terrain.ShadowFragment`).
inline constexpr FShaderProgramDesc KTerrainShadowFragmentProgramDesc = {
	"Terrain.ShadowFragment",
	EShaderStageType::Fragment,
	KTerrainShadowFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KTerrainShadowFragmentProgramDesc).IsLegal(),
	"`Terrain.ShadowFragment` must satisfy the assembly contract at BUILD time: the cascade block is a "
	"`BlockDeclaration` at ITS position -- its literal `binding = 1` is baked into the generated text");

/// @brief The parts of `Terrain.RvtFragment` (5).
inline constexpr auto KTerrainRvtFragmentProgramParts = JoinProgramParts(
	MakePreambleParts("#version 450\n"), KTerrainSurfaceParts,
	MakeMarkedProgramParts(KTerrainRvtFragmentStageGlsl, KTerrainRvtFragmentStageBlockParts));

/// @brief THE description of the RVT-atlas fragment stage (`Terrain.RvtFragment`).
inline constexpr FShaderProgramDesc KTerrainRvtFragmentProgramDesc = {
	"Terrain.RvtFragment",
	EShaderStageType::Fragment,
	KTerrainRvtFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KTerrainRvtFragmentProgramDesc).IsLegal(),
	"`Terrain.RvtFragment` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Terrain.Bake` (7).
inline constexpr auto KTerrainBakeProgramParts = JoinProgramParts(MakePreambleParts("#version 450\n"),
	KTerrainSurfaceParts,
	MakeMarkedProgramParts(KTerrainBakeStageGlsl, KTerrainBakeStageBlockParts));

/// @brief THE description of the RVT bake kernel (`Terrain.Bake`).
inline constexpr FShaderProgramDesc KTerrainBakeProgramDesc = {
	"Terrain.Bake",
	EShaderStageType::Compute,
	KTerrainBakeProgramParts,
};

static_assert(CheckShaderProgramDesc(KTerrainBakeProgramDesc).IsLegal(),
	"`Terrain.Bake` must satisfy the assembly contract at BUILD time: the bake push constant is a "
	"`BlockDeclaration` at its position, and the frame block comes from the shared snippet");

// ── The shapes those descs must keep (the numbers `B4_TerrainTests.h` also grades at run time) ─────
static_assert(KTerrainVertexProgramParts.size() == 7u && KTerrainShadowFragmentProgramParts.size() == 7u
		&& KTerrainBakeProgramParts.size() == 7u,
	"the three stages that own ONE block are seven parts: [Preamble][head][FRAME][tail][head][BLOCK][tail]");
static_assert(KTerrainFragmentProgramParts.size() == 5u && KTerrainRvtFragmentProgramParts.size() == 5u,
	"the two frame-only stages are five parts: [Preamble][head][FRAME][tail][body]");
static_assert(KTerrainVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KTerrainVertexProgramParts[0].Text == "#version 450\n"
		&& KTerrainFragmentProgramParts[0].Text == "#version 450\n"
		&& KTerrainShadowFragmentProgramParts[0].Text == "#version 450\n"
		&& KTerrainRvtFragmentProgramParts[0].Text == "#version 450\n"
		&& KTerrainBakeProgramParts[0].Text == "#version 450\n",
	"part 0 of every stage IS the `Preamble`, carrying exactly '#version 450\\n' -- the ONE prologue");
static_assert(KTerrainVertexProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration
		&& KTerrainVertexProgramParts[2].Text == std::string_view(TerrainDetail::KTerrainBlockGlsl)
		&& KTerrainVertexProgramParts[2].Binding.empty()
		&& KTerrainVertexProgramParts[5].Type == EShaderProgramPartType::BlockDeclaration
		&& KTerrainVertexProgramParts[5].Text == std::string_view(TerrainDetail::KTerrainPatchBlockGlsl),
	"`Terrain.Vertex` declares the FRAME block at part 2 (from the shared snippet) and the PATCH push "
	"constant at part 5 (from its own body) -- two declarations, two positions, neither with a macro token");
static_assert(KTerrainBakeProgramParts[2].Text == std::string_view(TerrainDetail::KTerrainBlockGlsl)
		&& KTerrainBakeProgramParts[5].Text == std::string_view(TerrainDetail::KTerrainBakeBlockGlsl)
		&& KTerrainShadowFragmentProgramParts[5].Text
			== std::string_view(TerrainDetail::KTerrainShadowBlockGlsl),
	"each of the three one-block stages splices ITS OWN generated declaration (patch / bake / cascade) "
	"after the frame block, at the position its marker occupied");

/// @brief The number of `BlockDeclaration` parts `Parts` carries (a DIAGNOSTIC-layer helper, not assembly).
template <std::size_t Count>
[[nodiscard]] constexpr std::size_t TerrainCountBlockParts(
	const std::array<FShaderProgramPart, Count>& Parts) noexcept
{
	std::size_t Blocks = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++Blocks;
		}
	}
	return Blocks;
}

/// @brief ... and how many of them carry a macro slot token (ZERO in this plugin: every block is literal).
template <std::size_t Count>
[[nodiscard]] constexpr std::size_t TerrainCountBoundBlockParts(
	const std::array<FShaderProgramPart, Count>& Parts) noexcept
{
	std::size_t Bound = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration && !Part.Binding.empty())
		{
			++Bound;
		}
	}
	return Bound;
}

static_assert(TerrainCountBlockParts(KTerrainVertexProgramParts) == 2u
		&& TerrainCountBlockParts(KTerrainShadowFragmentProgramParts) == 2u
		&& TerrainCountBlockParts(KTerrainBakeProgramParts) == 2u
		&& TerrainCountBlockParts(KTerrainFragmentProgramParts) == 1u
		&& TerrainCountBlockParts(KTerrainRvtFragmentProgramParts) == 1u,
	"every stage declares the frame block; the vertex / shadow / bake stages add exactly one of their own");
static_assert(TerrainCountBoundBlockParts(KTerrainVertexProgramParts) == 0u
		&& TerrainCountBoundBlockParts(KTerrainFragmentProgramParts) == 0u
		&& TerrainCountBoundBlockParts(KTerrainShadowFragmentProgramParts) == 0u
		&& TerrainCountBoundBlockParts(KTerrainRvtFragmentProgramParts) == 0u
		&& TerrainCountBoundBlockParts(KTerrainBakeProgramParts) == 0u,
	"NO terrain block part carries a `GD_UBO_BINDING` token: every `.block` here bakes a LITERAL `binding` "
	"into its generated text, so the assembler emits the declaration and nothing else");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The five assemblers — one entry point, one desc each, no append sequence
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each returns the COMPLETE GLSL the compiler is handed (the `std::string` `TerrainModule.cpp` already
// stores and passes to `IRenderService::CompileGlslStageToSpirv`), so no consumer changes. What changed is
// where the bytes come from: `AssembleShaderProgram` walks the static part table above -- it validates the
// desc first (ONE `Preamble` first, the ONE `#version`, no duplicated text) and is FATAL on a violation, so
// a malformed desc is caught at assembly time with a part index instead of as a glslang error that reads
// like a shader bug.

/// @brief The CDLOD vertex stage (used by BOTH the PBR and the `PositionOnly` pipelines).
[[nodiscard]] inline std::string BuildVertexGlsl()
{
	return AssembleShaderProgram(KTerrainVertexProgramDesc);
}

/// @brief The direct-draw fragment stage: eight-layer Height-Lerp + steep-slope triplanar, per pixel.
[[nodiscard]] inline std::string BuildFragmentGlsl()
{
	return AssembleShaderProgram(KTerrainFragmentProgramDesc);
}

/// @brief The SHADOWED direct-draw fragment stage: the same surface model, lit through a 4-cascade atlas.
///
/// The same order `TerrainModule` records: 0 = frame block (from the snippet), 1 = the shadow block,
/// 4/5/6 = height map / two splat maps, 7 = the shadow atlas. The cascade block's `binding = 1` is
/// generated from `TerrainShadowBlock.block` (`KTerrainShadowBinding`), so the descriptor the module binds
/// and the slot the shader declares are the same number.
[[nodiscard]] inline std::string BuildShadowFragmentGlsl()
{
	return AssembleShaderProgram(KTerrainShadowFragmentProgramDesc);
}

/// @brief The RVT-atlas fragment stage: ONE virtual-texture sample instead of the whole layer stack.
[[nodiscard]] inline std::string BuildRvtFragmentGlsl()
{
	return AssembleShaderProgram(KTerrainRvtFragmentProgramDesc);
}

/// @brief The RVT bake kernel: one physical tile of the terrain surface, border included.
[[nodiscard]] inline std::string BuildBakeGlsl()
{
	return AssembleShaderProgram(KTerrainBakeProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The DIAGNOSTIC-ONLY oracles — the pre-desc builders, verbatim
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the code the descs REPLACED, kept byte for byte: `Samples/Sandbox/Private/B4_TerrainTests.h`
// asserts that, for every one of the five stages, the desc path and its oracle produce the same LENGTH, the
// same BYTES and the same SHA-256. An oracle that had been "tidied up" would prove nothing, which is why it
// still goes through `BuildTerrainGlslLegacy` -- the plugin's last runtime marker search, which lives in
// `Terrain/ITerrain.h` next to the marker it searches for and is called from HERE and nowhere else.
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes these together
// with them, at which point there is no text to reconcile against.

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Terrain.Vertex`.
[[nodiscard]] inline std::string BuildVertexGlslLegacy()
{
	return BuildTerrainGlslLegacy(KTerrainVertexStageGlsl, KTerrainVertexStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Terrain.Fragment`.
[[nodiscard]] inline std::string BuildFragmentGlslLegacy()
{
	return BuildTerrainGlslLegacy(KTerrainFragmentStageGlsl, KTerrainFragmentStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Terrain.ShadowFragment`.
[[nodiscard]] inline std::string BuildShadowFragmentGlslLegacy()
{
	return BuildTerrainGlslLegacy(KTerrainShadowFragmentStageGlsl, KTerrainShadowFragmentStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Terrain.RvtFragment`.
[[nodiscard]] inline std::string BuildRvtFragmentGlslLegacy()
{
	return BuildTerrainGlslLegacy(KTerrainRvtFragmentStageGlsl, KTerrainRvtFragmentStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Terrain.Bake`.
[[nodiscard]] inline std::string BuildBakeGlslLegacy()
{
	return BuildTerrainGlslLegacy(KTerrainBakeStageGlsl, KTerrainBakeStageBlocks);
}

} // namespace Maho::TerrainShaders