/// @file
/// @brief The `SceneRenderer` plugin's FOUR GLSL stages — and the three generated GPU parameter blocks they
///        declare — as **F2 program DESCRIPTIONS** (plan item **F2** / **G4**,
///        `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`).
///
/// ## What this header owns
///
/// All four stages are COMPLETE single-file `.glsl` sources that open with `#version 450` at byte 0:
///
///   | `.glsl` | stage | `//@MAHO_UBO_BLOCK@` markers |
///   |---|---|---|
///   | `Shaders/KMeshFeatureVertexShader.glsl`                  | vertex   | TWO (`SceneUniformBlock`, then the per-draw push range) |
///   | `Shaders/KMeshFeatureFragmentShader.glsl`                | fragment | ONE (`SceneUniformBlock`, shared with the vertex stage) |
///   | `Shaders/KMeshFeatureThinNormalVertexShader.glsl`        | vertex   | NONE (one oversized triangle, no uniform) |
///   | `Shaders/KMeshFeatureThinNormalFragmentShader.glsl`      | fragment | ONE (`ThinNormalBlock`) |
///
/// `maho_embed_shaders` turns each `.glsl` into `Shaders/<VarName>.glsl.h` at BUILD time, and
/// `maho_generate_ubo_layout` turns `Private/Shaders/Blocks/{MeshSceneUniform,ThinNormal,MeshObjectPush}.block`
/// into the `K<Prefix>BlockGlsl` declarations those markers receive (plus the `K<Prefix>BlockBytes` /
/// `K<Prefix>Offset_*` numbers `SceneRendererModule.cpp` pins its C++ records against). The bytes of a stage
/// are therefore a pure function of BUILD-time generated texts that this header never spells: one `.block`
/// edit moves the emitted declaration, the C++ record's `offsetof` asserts and this desc together.
///
/// The generated block headers are included HERE (inside `Maho::SceneRendererDetail`, the namespace that owns
/// the records) because this header needs the same `K<Prefix>BlockGlsl` texts the module needs the same
/// numbers from; the module includes this header instead of them, so there is exactly ONE inclusion point.
///
/// ## What F2 replaced here
///
/// `SceneRendererModule.cpp` used to assemble every stage with its own `SpliceBlockMarkers` — one
/// `Kernel.find("//@MAHO_UBO_BLOCK@")` per declaration, at RUN time, behind a `MAHO_CHECKF` that could only
/// ever fire when the marker count was already wrong. That is plan item **G4** ("no self-written text
/// parsing"). The four stages are `constexpr FShaderProgramDesc`s now — ONE ordered part list each — so the
/// marker scan happens ONCE, at COMPILE time, and `AssembleShaderProgram` (the renderer's ONLY assembler)
/// walks a list INDEX: no `find`, no `replace`, no count. `CheckShaderProgramDesc` proves each desc's shape
/// at BUILD time (the `static_assert`s below) instead of on the first frame that creates a pipeline, and
/// `SceneRendererModule.cpp`'s production path no longer contains the words `SpliceBlockMarkers` or
/// `find(KUboBlockMarker)` at all.
///
/// ## The property this migration must not change: the BYTES
///
/// The pre-F2 splice pushed ONE `'\n'` of its own after every declaration (the pre-batch
/// `SceneRendererModule.cpp:207`, `Source.push_back('\n')`), on top of the line feed the generated declaration
/// already ends with, so an assembled stage carries a blank line where a marker used to be. Those bytes are in
/// production, so the descs reproduce them (see `KNewlineBank` below). The old code survives as
/// `...Legacy()` (marked `DIAGNOSTIC-ONLY`) because it is the ORACLE of the byte-level reconciliation.
///
/// ## Why a `BlockDeclaration` carries no `Binding`
///
/// All three `.block` files spell their own slot LITERALLY (`MeshSceneUniform.block` / `ThinNormal.block`:
/// `uniform binding 0`; `MeshObjectPush.block` is a push constant and has no binding at all), which is
/// exactly what the pre-F2 splice emitted. A non-empty `Binding` would make the assembler prepend an
/// `#undef` / `#define GD_UBO_BINDING` pair and CHANGE the bytes; the `static_assert`s below pin that,
/// because it is a property of the generated text and not a choice.
///
/// ## Why every stage is a COMPLETE program (`bFirstSliceIsPreamble = true`)
///
/// A desc's first slice becomes its `Preamble` only when the `.glsl` really carries the directive, and
/// `#version` must be the FIRST TOKEN of a stage (glslang rejects it anywhere else). All four `.glsl` files
/// were read for this batch: each one's byte 0 is `#version 450`, so each desc passes `true` and the
/// `PreambleVersionNotFirstLine` / `MissingPreamble` rules the assembly contract enforces are satisfied by
/// construction. A stage that opened with a comment would fail the `static_assert` below instead of failing
/// inside glslang.
///
/// ## Visibility: PRIVATE to this plugin, on purpose
///
/// `SceneRenderer` has no `Public/` directory, so `maho_add_plugin` creates no `SceneRenderer.Interfaces` target
/// and both `maho_embed_shaders` and `maho_generate_ubo_layout` keep their build-side include directories
/// PRIVATE to the plugin target (their configure output says so: "no 'SceneRenderer.Interfaces' target exists;
/// the generated headers stay private to this plugin"). Consequently NO consumer can include this header —
/// doing so from `Samples/Sandbox` would be a C1083 on `Shaders/KMeshFeatureVertexShader.glsl.h`. The
/// Sandbox therefore grades the assembly SHAPE (`B6_SceneRendererTests.h`) and the plugin grades its own descs
/// here, at build time, where the generated bytes are actually visible.
///
/// ## The two spellings of "which blocks, in which order"
///
/// `K<Stage>Blocks` (a table of the generated texts) is what the `DIAGNOSTIC-ONLY` oracle splices as text,
/// and `K<Stage>BlockParts` is what the desc carries; the `static_assert`s pin them to each other, so the two
/// paths cannot list different declarations in different orders. The order IS the file order of the `.glsl`:
/// the Nth marker receives the Nth entry, and a swap makes the body reference a member no block declares,
/// which glslang rejects on the first assembly.
#pragma once

#include <Render/ShaderProgramDesc.h>

// `MAHO_CHECKF`: the contract assertion the retained pre-F2 oracle (`SpliceBlockMarkersLegacy`, diagnostics
// only) reports a marker mismatch through. Core is header + `MahoCore.dll`, which this plugin already
// links, so this adds no dependency and no import.
#include <Core/Base/Fatal.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// ── The generated GPU parameter blocks: the C++ numbers AND the GLSL declarations ────────────────────
//
// `maho_generate_ubo_layout(TARGET SceneRenderer BLOCKS ...)` (called from this plugin's `CMakeLists.txt`)
// turns each `Private/Shaders/Blocks/<Name>.block` into `GeneratedUboLayout/<Name>.generated.h` in the BUILD
// tree, holding, from ONE layout pass per block (std140 for a `uniform` block, std430 for a `pushconstant`
// one):
//
//   K<Prefix>BlockBytes        the whole block. For a push-constant block this IS
//                              `Desc.PushConstantBytes` / the `vkCmdPushConstants` size.
//   K<Prefix>Set / Binding     the descriptor slot, because the `.block` spells it as a number
//   K<Prefix>Offset_<Field>    per-field byte offset  } the same numbers the generated GLSL carries
//   K<Prefix>Span_<Field>      per-field byte span    } as `layout(offset = N)`
//   K<Prefix>BlockGlsl         the GLSL declaration itself, every member `layout(offset = N)`
//
// `SceneRendererModule.cpp`'s records (`FSceneUniform` / `FThinNormalUniforms` / `FObjectPushConstants`) pin
// every one of those numbers against the compiler's own `offsetof`, so a reordering on EITHER side is a
// build failure in that translation unit rather than a silently shifted GPU buffer.
//
// The include sits INSIDE the namespace that owns those records. Like `Shaders/<VarName>.glsl.h`, a
// generated header carries no `#include` of its own (a standard header pulled in here would be a
// namespace-pollution bug), which is why `<cstdint>` above must precede it.
//
// THERE ARE THREE `.block` FILES FOR FOUR DECLARATIONS: `MeshSceneUniform.block` is declared by BOTH the
// vertex and the fragment stage (they read the same 96 B per-slot upload), so it is one block and one
// generated text, spliced into both -- and a second declaration of it could only drift.
namespace Maho::SceneRendererDetail
{
#include "MeshSceneUniform.generated.h"
#include "ThinNormal.generated.h"
#include "MeshObjectPush.generated.h"
} // namespace Maho::SceneRendererDetail

namespace Maho::SceneRendererShaders
{

// ── The four embedded stages (pure GLSL, embedded at BUILD time) ─────────────────────────────────────
//
// `#include` INSIDE this namespace on purpose: `maho_embed_shaders` emits ONE
// `inline constexpr const char* K<VarName>` per `.glsl` and the header deliberately carries no `#include`
// of its own, so the ambient namespace is what gives each literal its home -- exactly how
// `MaterialFallbackShaders.h` / `WaterShaders.h` consume their own embedded sources.
#include "Shaders/KMeshFeatureFragmentShader.glsl.h"
#include "Shaders/KMeshFeatureThinNormalFragmentShader.glsl.h"
#include "Shaders/KMeshFeatureThinNormalVertexShader.glsl.h"
#include "Shaders/KMeshFeatureVertexShader.glsl.h"

/// @brief Vertex stage: object transform + scene view-projection, world normal / tangent / colour forwarded.
///
/// The four `in` locations are the `FLocalVertexFactory::Default` contract, 1:1 and in this exact order --
/// position 0, normal 1, uv0 2, tangent 3 -- because the factory derives the pipeline's attributes from
/// `GetVertexAttributeLocation`.
inline constexpr std::string_view KVertexShaderLiteral = KMeshFeatureVertexShader;

/// @brief Fragment stage — the SAME lit model, modulated by an optional albedo texture.
///
/// `uAlbedoMap` lives at `set = 0, binding = 4`, the Set 0 convention
/// `FRHIGraphicsPipelineDesc::SampledTextureBindingCount` + `IRHICommandList::BindSampledTexture` use.
inline constexpr std::string_view KFragmentShaderLiteral = KMeshFeatureFragmentShader;

/// @brief The thin G-buffer's vertex stage: one full-screen triangle, no vertex buffer at all.
inline constexpr std::string_view KThinNormalVertexShaderLiteral = KMeshFeatureThinNormalVertexShader;

/// @brief The thin G-buffer's fragment stage: depth -> world position -> world normal + roughness.
inline constexpr std::string_view KThinNormalFragmentShaderLiteral = KMeshFeatureThinNormalFragmentShader;

// ── The generated declarations, in MARKER order ──────────────────────────────────────────────────────
//
// THIS TABLE IS THE ONE SPELLING of "which blocks does this stage declare, in which order": the
// `DIAGNOSTIC-ONLY` oracle splices it as text and the descs below turn it into `BlockDeclaration` parts, so
// the two paths cannot list different declarations.
inline constexpr std::array<std::string_view, 2u> KVertexShaderBlocks = { {
	Maho::SceneRendererDetail::KMeshSceneBlockGlsl,
	Maho::SceneRendererDetail::KMeshObjectPushBlockGlsl,
} };
inline constexpr std::array<std::string_view, 1u> KFragmentShaderBlocks = { {
	Maho::SceneRendererDetail::KMeshSceneBlockGlsl,
} };
inline constexpr std::array<std::string_view, 1u> KThinNormalFragmentShaderBlocks = { {
	Maho::SceneRendererDetail::KThinNormalBlockGlsl,
} };

/// @brief The thin G-buffer's VERTEX stage declares no block at all (one oversized triangle, no uniform):
///        a marker in it would make the splice count one too many.
inline constexpr std::array<std::string_view, 0u> KThinNormalVertexShaderBlocks = {};

static_assert(CountShaderBlockMarkers(KVertexShaderLiteral) == KVertexShaderBlocks.size(),
	"KMeshFeatureVertexShader.glsl keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block (the "
	"scene block, then the push range), at the position each hand-written declaration used to occupy");
static_assert(CountShaderBlockMarkers(KFragmentShaderLiteral) == KFragmentShaderBlocks.size(),
	"KMeshFeatureFragmentShader.glsl keeps ONE marker: the scene block it shares with the vertex stage");
static_assert(CountShaderBlockMarkers(KThinNormalFragmentShaderLiteral)
		== KThinNormalFragmentShaderBlocks.size(),
	"KMeshFeatureThinNormalFragmentShader.glsl keeps ONE marker: the thin G-buffer's camera block");
static_assert(CountShaderBlockMarkers(KThinNormalVertexShaderLiteral) == 0u
		&& KThinNormalVertexShaderBlocks.size() == 0u,
	"the thin G-buffer's vertex stage declares no block at all (one oversized triangle, no uniform), so a "
	"marker in it would make the splice count one too many");
static_assert(!KVertexShaderBlocks[0u].empty() && !KVertexShaderBlocks[1u].empty()
		&& !KFragmentShaderBlocks[0u].empty() && !KThinNormalFragmentShaderBlocks[0u].empty(),
	"every generated declaration must carry text: an empty `BlockDeclaration` is refused by "
	"`CheckShaderProgramDesc` (`BlockDeclarationWithoutText`), and an empty one here would mean the "
	"`.block` produced nothing the shader can read");
static_assert(CountShaderBlockMarkers(KVertexShaderBlocks[0u]) == 0u
		&& CountShaderBlockMarkers(KVertexShaderBlocks[1u]) == 0u
		&& CountShaderBlockMarkers(KFragmentShaderBlocks[0u]) == 0u
		&& CountShaderBlockMarkers(KThinNormalFragmentShaderBlocks[0u]) == 0u,
	"a generated declaration must not itself carry a marker: the marker is the `.glsl`'s splice position, "
	"never part of the declaration");

// ── The ONE byte the pre-F2 splice pushed after every declaration ────────────────────────────────────
//
// `SpliceBlockMarkers` appended the generated declaration AND a `'\n'` of its own:
//
//     Source.append(Kernel.substr(Cursor, At - Cursor));
//     Source.append(Block);
//     Source.push_back('\n');            // <-- THIS byte (SceneRendererModule.cpp:207 before this batch)
//     Cursor = At + KUboBlockMarker.size();
//
// while the generated declaration already ends with a line feed, so an assembled SceneRenderer stage reads
//
//     } uScene;\n  \n  \n  layout(location = 0) out vec3 vWorldPosition;
//                  ^    ^
//                  |    +-- the newline that ended the marker LINE (the next slice starts with it)
//                  +------- the byte the splice pushed
//
// i.e. a blank line where the marker stood. Those bytes are part of the shader text every shipped frame has
// compiled, so each `BlockDeclaration` below is followed by a `SourceText` holding exactly that `'\n'`.
// `MakeMarkedProgramParts` deliberately stops at `2 * N + 1` parts (it performs the `Source.replace` the
// generic migration needed); this plugin's pre-F2 path did the `replace` PLUS this push, so its table is
// `3 * N + 1` parts and `Detail::MakeSplicedProgramParts` is the ONE place that shape is spelled.
//
// WHY THE FOUR TERMINATORS ARE FOUR OFFSETS OF ONE OBJECT -- not one shared constant and not four `"\n"`
// literals: `CheckShaderProgramPartIdentity` refuses two parts whose `(data(), size())` are IDENTICAL (the
// rule that catches "the shared math library was appended twice"), and the vertex stage's TWO terminators
// ARE two different parts that happen to hold the same character. A single shared constant would be
// reported as `DuplicatedPart` at the first `AssembleShaderProgram` call (the desc is validated at RUN time
// by the assembler as well as at build time by the `static_assert`), and four identical one-byte literals
// would be the same defect one stage later: a linker that folds identical read-only COMDATs (`/OPT:ICF`)
// gives them ONE address. Views at DIFFERENT OFFSETS of ONE object cannot collide under either rule, and
// each view is exactly one line feed.
inline constexpr std::string_view KNewlineBank = "\n\n\n\n";

/// @brief The `'\n'` the pre-F2 splice pushed after the vertex stage's SCENE declaration.
///
/// The length is spelled (`1u`) rather than left to `traits::length`: the constant behind it is four line
/// feeds, and a view that took all of them would be a byte-level regression in every assembled stage.
inline constexpr std::string_view KVertexSceneTerminator = KNewlineBank.substr(0u, 1u);
/// @brief The `'\n'` the pre-F2 splice pushed after the vertex stage's PUSH-RANGE declaration.
inline constexpr std::string_view KVertexPushTerminator = KNewlineBank.substr(1u, 1u);
/// @brief The `'\n'` the pre-F2 splice pushed after the fragment stage's scene declaration.
inline constexpr std::string_view KFragmentSceneTerminator = KNewlineBank.substr(2u, 1u);
/// @brief The `'\n'` the pre-F2 splice pushed after the thin G-buffer's camera declaration.
inline constexpr std::string_view KThinNormalCameraTerminator = KNewlineBank.substr(3u, 1u);

static_assert(KVertexSceneTerminator.size() == 1u && KVertexSceneTerminator[0u] == '\n'
		&& KVertexPushTerminator.size() == 1u && KVertexPushTerminator[0u] == '\n'
		&& KFragmentSceneTerminator.size() == 1u && KFragmentSceneTerminator[0u] == '\n'
		&& KThinNormalCameraTerminator.size() == 1u && KThinNormalCameraTerminator[0u] == '\n',
	"each terminator is exactly ONE line feed -- the byte `Source.push_back('\\n')` pushed, and nothing "
	"else may sneak into it");
static_assert(KNewlineBank.size() == 4u
		&& KVertexSceneTerminator.data() == KNewlineBank.data()
		&& KVertexPushTerminator.data() == KNewlineBank.data() + 1
		&& KFragmentSceneTerminator.data() == KNewlineBank.data() + 2
		&& KThinNormalCameraTerminator.data() == KNewlineBank.data() + 3,
	"the four terminators are FOUR DIFFERENT views (consecutive offsets of ONE object): "
	"`CheckShaderProgramPartIdentity` compares `(data(), size())` at run time, so one shared address would "
	"refuse the vertex desc as `DuplicatedPart` -- the trap this bank exists to avoid");

// ── The blocks and the terminators as PART TABLES ───────────────────────────────────────────────────

/// @brief One `BlockDeclaration` part per generated text, in the same order, `Binding` EMPTY.
inline constexpr std::array<FShaderProgramPart, 2u> KVertexShaderBlockParts = { {
	BlockPart(Maho::SceneRendererDetail::KMeshSceneBlockGlsl),
	BlockPart(Maho::SceneRendererDetail::KMeshObjectPushBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KFragmentShaderBlockParts = { {
	BlockPart(Maho::SceneRendererDetail::KMeshSceneBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KThinNormalFragmentShaderBlockParts = { {
	BlockPart(Maho::SceneRendererDetail::KThinNormalBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 0u> KThinNormalVertexShaderBlockParts = {};

static_assert(KVertexShaderBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KVertexShaderBlockParts[0u].Text == KVertexShaderBlocks[0u]
		&& KVertexShaderBlockParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KVertexShaderBlockParts[1u].Text == KVertexShaderBlocks[1u]
		&& KFragmentShaderBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFragmentShaderBlockParts[0u].Text == KFragmentShaderBlocks[0u]
		&& KThinNormalFragmentShaderBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KThinNormalFragmentShaderBlockParts[0u].Text == KThinNormalFragmentShaderBlocks[0u],
	"each block part IS the generated declaration, in file order -- the position is the list index, so the "
	"two paths (`K<Stage>Blocks` for the oracle, these parts for the descs) cannot disagree");
static_assert(KVertexShaderBlockParts[0u].Binding.empty() && KVertexShaderBlockParts[0u].BindingMacro.empty()
		&& KVertexShaderBlockParts[1u].Binding.empty() && KVertexShaderBlockParts[1u].BindingMacro.empty()
		&& KFragmentShaderBlockParts[0u].Binding.empty()
		&& KFragmentShaderBlockParts[0u].BindingMacro.empty()
		&& KThinNormalFragmentShaderBlockParts[0u].Binding.empty()
		&& KThinNormalFragmentShaderBlockParts[0u].BindingMacro.empty(),
	"every SceneRenderer declaration carries an EMPTY `Binding`: the three `.block` files spell their slot "
	"LITERALLY (set 0 / binding 0) or declare a push constant (no binding), so a `GD_UBO_BINDING` token "
	"here would emit an `#undef`/`#define` pair the pre-F2 bytes never had");

/// @brief The terminator of each declaration, in the same order.
inline constexpr std::array<std::string_view, 2u> KVertexShaderTerminators = { {
	KVertexSceneTerminator,
	KVertexPushTerminator,
} };
inline constexpr std::array<std::string_view, 1u> KFragmentShaderTerminators = { {
	KFragmentSceneTerminator,
} };
inline constexpr std::array<std::string_view, 1u> KThinNormalFragmentShaderTerminators = { {
	KThinNormalCameraTerminator,
} };
inline constexpr std::array<std::string_view, 0u> KThinNormalVertexShaderTerminators = {};

namespace Detail
{

/// @brief `MakeMarkedProgramParts` PLUS the `'\n'` the pre-F2 splice pushed after every declaration.
///
/// The public primitive turns a marker-carrying literal into `[slice][block]...[tail]` (`2 * N + 1` parts);
/// the pre-F2 splice additionally pushed one line feed after each block, so this wrapper interleaves that
/// byte:
///
///     [slice0][BLOCK0][TERMINATOR0][slice1][BLOCK1][TERMINATOR1]...[tail]      (3 * N + 1 parts)
///
/// Everything else -- the ONE marker scan, the marker being consumed, the slice and tail boundaries, the
/// first slice becoming the `Preamble` -- is `MakeMarkedProgramParts` itself, so this is not a second
/// implementation of the splice: it is the same table with the legacy byte put back where it belonged.
/// With `BlockCount == 0` it is the identity (ONE `Preamble` part, no terminator), which is the thin
/// G-buffer's vertex stage.
///
/// @param Literal     the embedded `.glsl` literal (one marker per block, in order).
/// @param Blocks      the generated declarations, IN MARKER ORDER.
/// @param Terminators the byte each declaration was followed by, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 3u * BlockCount + 1u> MakeSplicedProgramParts(
	std::string_view Literal, const std::array<FShaderProgramPart, BlockCount>& Blocks,
	const std::array<std::string_view, BlockCount>& Terminators) noexcept
{
	// All four stages are COMPLETE (their `.glsl` carries `#version 450` at byte 0), so the first slice is
	// the `Preamble` in every case: the flag is not a caller decision here, it is the form of the file.
	const std::array<FShaderProgramPart, 2u * BlockCount + 1u> Marked =
		MakeMarkedProgramParts(Literal, Blocks, /*bFirstSliceIsPreamble=*/true);

	std::array<FShaderProgramPart, 3u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		Parts[Cursor] = Marked[2u * Index];                        // the slice before this marker
		++Cursor;
		Parts[Cursor] = Marked[2u * Index + 1u];                   // the declaration itself
		++Cursor;
		Parts[Cursor] = SourcePart(Terminators[Index]);            // the byte the old splice pushed
		++Cursor;
	}
	Parts[Cursor] = Marked[2u * BlockCount];                       // the text after the LAST marker
	return Parts;
}

} // namespace Detail

// ── The part tables ──────────────────────────────────────────────────────────────────────────────────

/// @brief The parts of `SceneRenderer.Vertex` (7):
///        `[Preamble][SCENE BLOCK][\n][between][PUSH BLOCK][\n][tail]`.
inline constexpr auto KVertexShaderProgramParts = Detail::MakeSplicedProgramParts(
	KVertexShaderLiteral, KVertexShaderBlockParts, KVertexShaderTerminators);

/// @brief The parts of `SceneRenderer.Fragment` (4): `[Preamble][SCENE BLOCK][\n][tail]`.
inline constexpr auto KFragmentShaderProgramParts = Detail::MakeSplicedProgramParts(
	KFragmentShaderLiteral, KFragmentShaderBlockParts, KFragmentShaderTerminators);

/// @brief The parts of `SceneRenderer.ThinNormalVertex` (1): `[Preamble]` -- the whole literal.
inline constexpr auto KThinNormalVertexShaderProgramParts = Detail::MakeSplicedProgramParts(
	KThinNormalVertexShaderLiteral, KThinNormalVertexShaderBlockParts, KThinNormalVertexShaderTerminators);

/// @brief The parts of `SceneRenderer.ThinNormalFragment` (4): `[Preamble][CAMERA BLOCK][\n][tail]`.
inline constexpr auto KThinNormalFragmentShaderProgramParts = Detail::MakeSplicedProgramParts(
	KThinNormalFragmentShaderLiteral, KThinNormalFragmentShaderBlockParts,
	KThinNormalFragmentShaderTerminators);

// ── The descriptions ────────────────────────────────────────────────────────────────────────────────

/// @brief THE description of the shipped forward-mesh VERTEX stage.
inline constexpr FShaderProgramDesc KVertexProgramDesc = {
	"SceneRenderer.Vertex",
	EShaderStageType::Vertex,
	KVertexShaderProgramParts,
};

/// @brief THE description of the shipped forward-mesh FRAGMENT stage.
inline constexpr FShaderProgramDesc KFragmentProgramDesc = {
	"SceneRenderer.Fragment",
	EShaderStageType::Fragment,
	KFragmentShaderProgramParts,
};

/// @brief THE description of the thin G-buffer's VERTEX stage (one oversized triangle, no block).
inline constexpr FShaderProgramDesc KThinNormalVertexProgramDesc = {
	"SceneRenderer.ThinNormalVertex",
	EShaderStageType::Vertex,
	KThinNormalVertexShaderProgramParts,
};

/// @brief THE description of the thin G-buffer's FRAGMENT stage (depth -> normal + roughness).
inline constexpr FShaderProgramDesc KThinNormalFragmentProgramDesc = {
	"SceneRenderer.ThinNormalFragment",
	EShaderStageType::Fragment,
	KThinNormalFragmentShaderProgramParts,
};

static_assert(KVertexShaderProgramParts.size() == 7u,
	"the vertex stage is SEVEN parts: [Preamble][SCENE BLOCK][\\n][between][PUSH BLOCK][\\n][tail] -- two "
	"declarations, each followed by the byte the pre-F2 splice pushed");
static_assert(KFragmentShaderProgramParts.size() == 4u
		&& KThinNormalFragmentShaderProgramParts.size() == 4u,
	"each ONE-declaration stage is FOUR parts: [Preamble][BLOCK][\\n][tail]");
static_assert(KThinNormalVertexShaderProgramParts.size() == 1u,
	"the thin G-buffer's vertex stage is ONE part: the whole `.glsl` is its `Preamble` (no marker, no "
	"block, and therefore no pushed byte either)");
static_assert(KVertexShaderProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KFragmentShaderProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KThinNormalVertexShaderProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KThinNormalFragmentShaderProgramParts[0u].Type == EShaderProgramPartType::Preamble,
	"part 0 of every stage IS the `Preamble`: all four `.glsl` files open with `#version 450` at byte 0, so "
	"the first slice owns the directive (a stage that opened with a comment would fail the line check below, "
	"not fail inside glslang)");
static_assert(FirstLineOf(KVertexShaderProgramParts[0u].Text) == "#version 450"
		&& FirstLineOf(KFragmentShaderProgramParts[0u].Text) == "#version 450"
		&& FirstLineOf(KThinNormalVertexShaderProgramParts[0u].Text) == "#version 450"
		&& FirstLineOf(KThinNormalFragmentShaderProgramParts[0u].Text) == "#version 450",
	"`#version 450` is the FIRST LINE of every `Preamble`, i.e. the first token of the stage: glslang "
	"accepts the directive nowhere else");
static_assert(CountVersionDirectives(KVertexShaderProgramParts[0u].Text) == 1u
		&& CountVersionDirectives(KFragmentShaderProgramParts[0u].Text) == 1u
		&& CountVersionDirectives(KThinNormalVertexShaderProgramParts[0u].Text) == 1u
		&& CountVersionDirectives(KThinNormalFragmentShaderProgramParts[0u].Text) == 1u,
	"each `Preamble` carries exactly ONE directive");
static_assert(KVertexShaderProgramParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KVertexShaderProgramParts[1u].Text == KVertexShaderBlocks[0u]
		&& KVertexShaderProgramParts[4u].Type == EShaderProgramPartType::BlockDeclaration
		&& KVertexShaderProgramParts[4u].Text == KVertexShaderBlocks[1u]
		&& KFragmentShaderProgramParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFragmentShaderProgramParts[1u].Text == KFragmentShaderBlocks[0u]
		&& KThinNormalFragmentShaderProgramParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KThinNormalFragmentShaderProgramParts[1u].Text == KThinNormalFragmentShaderBlocks[0u],
	"the declarations land at their MARKER positions (vertex: part 1 = the scene block, part 4 = the push "
	"range; fragment: part 1 = the shared scene block; thin fragment: part 1 = the camera block) -- a list "
	"index, never a search result");
static_assert(KVertexShaderProgramParts[2u].Text == KVertexSceneTerminator
		&& KVertexShaderProgramParts[5u].Text == KVertexPushTerminator
		&& KFragmentShaderProgramParts[2u].Text == KFragmentSceneTerminator
		&& KThinNormalFragmentShaderProgramParts[2u].Text == KThinNormalCameraTerminator,
	"each declaration is followed by ITS terminator, the byte `Source.push_back('\\n')` used to push");
static_assert(KVertexShaderProgramParts[3u].Text == std::string_view("\n"),
	"the vertex stage's two markers are on ADJACENT lines, so the slice between them is exactly one line "
	"feed -- which is why the assembled stage reads `}\\n\\n\\n` after the scene declaration");
static_assert(CountVersionDirectives(KVertexShaderProgramParts[3u].Text) == 0u
		&& CountVersionDirectives(KVertexShaderProgramParts[6u].Text) == 0u
		&& CountVersionDirectives(KFragmentShaderProgramParts[3u].Text) == 0u
		&& CountVersionDirectives(KThinNormalFragmentShaderProgramParts[3u].Text) == 0u,
	"no slice of any stage re-emits a `#version` line: exactly ONE directive per program, in its `Preamble` "
	"-- the defect F2 exists to make impossible");
static_assert(KVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& KFragmentProgramDesc.Stage == EShaderStageType::Fragment
		&& KThinNormalVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& KThinNormalFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"`Stage` is the stage the compiler call actually compiles the bytes as -- it is never inferred from `Id`");
static_assert(KVertexProgramDesc.Id == "SceneRenderer.Vertex"
		&& KFragmentProgramDesc.Id == "SceneRenderer.Fragment"
		&& KThinNormalVertexProgramDesc.Id == "SceneRenderer.ThinNormalVertex"
		&& KThinNormalFragmentProgramDesc.Id == "SceneRenderer.ThinNormalFragment",
	"each desc carries a stable `SceneRenderer.<Stage>` Id: the diagnosis in a fatal message now, the F3 cache "
	"key's name later");
static_assert(CheckShaderProgramDesc(KVertexProgramDesc).IsLegal(),
	"`SceneRenderer.Vertex` must satisfy the assembly contract at BUILD time: one `Preamble` carrying the ONE "
	"`#version 450` line, first, and the two declarations at their marker positions");
static_assert(CheckShaderProgramDesc(KFragmentProgramDesc).IsLegal(),
	"`SceneRenderer.Fragment` must satisfy the assembly contract at BUILD time (one `Preamble`, one "
	"declaration, no duplicated part)");
static_assert(CheckShaderProgramDesc(KThinNormalVertexProgramDesc).IsLegal(),
	"`SceneRenderer.ThinNormalVertex` must satisfy the assembly contract at BUILD time: ONE `Preamble` part "
	"holding the whole `.glsl`");
static_assert(CheckShaderProgramDesc(KThinNormalFragmentProgramDesc).IsLegal(),
	"`SceneRenderer.ThinNormalFragment` must satisfy the assembly contract at BUILD time");

// ── The byte accounting, as a CLOSED FORM over the parts ─────────────────────────────────────────────
//
// Two independent spellings of the same number, both `constexpr`, so "the desc assembles the legacy bytes"
// is a BUILD-time fact even though `AssembleShaderProgram` itself allocates:
//
//   * `SumProgramPartTextBytes` walks the PART LIST (what the assembler will append, in order);
//   * `SplicedProgramByteCount` walks the `.glsl` LITERAL and its block table (what the pre-F2
//     `SpliceBlockMarkers` produced: the text minus every marker, plus every declaration, plus ONE pushed
//     line feed per declaration).
//
// They are equal for all four stages, and `Samples/Sandbox` grades the same identity on its own fixture
// (`B6_SceneRendererTests.h`), where the real generated bytes are not visible.

/// @brief `Desc`'s assembled size, from its parts: `AssembleShaderProgram` appends every `Text` verbatim,
///        and adds `#undef` / `#define` bytes ONLY for a block part that carries a `Binding` (none here).
[[nodiscard]] constexpr std::size_t SumProgramPartTextBytes(const FShaderProgramDesc& Desc) noexcept
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief The size the pre-F2 `SpliceBlockMarkers` produced for `Literal` + `Blocks` (see above).
[[nodiscard]] constexpr std::size_t SplicedProgramByteCount(std::string_view Literal,
	std::span<const std::string_view> Blocks) noexcept
{
	std::size_t Total = Literal.size() - Blocks.size() * KShaderBlockMarker.size();
	for (const std::string_view Block : Blocks)
	{
		Total += Block.size() + 1u;
	}
	return Total;
}

/// @brief `true` when `Desc` is LEGAL **and** its parts sum to the pre-F2 splice's byte count.
///
/// One predicate instead of hand-pairing eight `static_assert`s: a stage either reproduces the splice or it
/// does not, and both independent derivations live inside this one function
/// (`SumProgramPartTextBytes` over the part list, `SplicedProgramByteCount` over the literal and its block
/// table), so a caller cannot check one of them and forget the other. `SceneRendererModule.cpp` -- the TU that
/// really hands these bytes to `IShaderProgramLibrary::AcquireGlslStage` -- asserts the same predicate, so the plugin's guarantee
/// is stated where the pipeline is created as well as where the desc is defined.
[[nodiscard]] constexpr bool ReproducesPreF2Splice(const FShaderProgramDesc& Desc,
	std::string_view Literal, std::span<const std::string_view> Blocks) noexcept
{
	return CheckShaderProgramDesc(Desc).IsLegal()
		&& SumProgramPartTextBytes(Desc) == SplicedProgramByteCount(Literal, Blocks);
}

static_assert(ReproducesPreF2Splice(KVertexProgramDesc, KVertexShaderLiteral, KVertexShaderBlocks),
	"SceneRenderer.Vertex: a legal desc whose parts sum to the literal minus TWO markers plus TWO "
	"declarations plus TWO pushed line feeds -- the exact size the pre-F2 `SpliceBlockMarkers` produced");
static_assert(ReproducesPreF2Splice(KFragmentProgramDesc, KFragmentShaderLiteral, KFragmentShaderBlocks),
	"SceneRenderer.Fragment: minus ONE marker plus ONE declaration plus ONE pushed line feed");
static_assert(
	ReproducesPreF2Splice(KThinNormalVertexProgramDesc, KThinNormalVertexShaderLiteral,
		KThinNormalVertexShaderBlocks),
	"SceneRenderer.ThinNormalVertex: no marker and no declaration, so the assembled stage IS the `.glsl` byte "
	"for byte (not one byte longer: there is no declaration to push a line feed after)");
static_assert(
	ReproducesPreF2Splice(KThinNormalFragmentProgramDesc, KThinNormalFragmentShaderLiteral,
		KThinNormalFragmentShaderBlocks),
	"SceneRenderer.ThinNormalFragment: minus ONE marker plus ONE declaration plus ONE pushed line feed");
static_assert(SumProgramPartTextBytes(KThinNormalVertexProgramDesc) == KThinNormalVertexShaderLiteral.size(),
	"the no-block stage is exactly its literal -- the degenerate case the assembly primitives document");

// ── The builders: ONE assembler call, no text of their own ──────────────────────────────────────────
//
// `SceneRendererModule.cpp` (both pipeline creators) calls THESE, never a hand-written append sequence: the
// stage the compiler receives and the desc the contract validated are the same object, not two
// hand-maintained copies.

/// @brief The forward-mesh VERTEX stage: `[Preamble][SCENE BLOCK][\n][between][PUSH BLOCK][\n][tail]`.
[[nodiscard]] inline std::string BuildSceneRendererVertexSource()
{
	return AssembleShaderProgram(KVertexProgramDesc);
}

/// @brief The forward-mesh FRAGMENT stage: `[Preamble][SCENE BLOCK][\n][tail]`.
[[nodiscard]] inline std::string BuildSceneRendererFragmentSource()
{
	return AssembleShaderProgram(KFragmentProgramDesc);
}

/// @brief The thin G-buffer's VERTEX stage: `[Preamble]` (the whole `.glsl`).
[[nodiscard]] inline std::string BuildSceneRendererThinNormalVertexSource()
{
	return AssembleShaderProgram(KThinNormalVertexProgramDesc);
}

/// @brief The thin G-buffer's FRAGMENT stage: `[Preamble][CAMERA BLOCK][\n][tail]`.
[[nodiscard]] inline std::string BuildSceneRendererThinNormalFragmentSource()
{
	return AssembleShaderProgram(KThinNormalFragmentProgramDesc);
}

// ── The retained pre-F2 splice: the byte-level ORACLE (diagnostics only) ─────────────────────────────
//
// VERBATIM the code `SceneRendererModule.cpp` ran in production before this batch, with ONE substitution: the
// module's private `KUboBlockMarker` was the same token as the public `Maho::KShaderBlockMarker` (the header
// that defines the assembly primitives), so the oracle names the public constant instead of keeping a second
// copy of the string. Every byte it emits is unchanged -- including the `push_back('\n')` each desc above
// reproduces.
//
// REMOVAL CRITERION: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this with them.

/// @brief Replaces every `//@MAHO_UBO_BLOCK@` of `Kernel` with its generated block text, IN FILE ORDER.
///
/// A marker-count mismatch is FATAL at source-assembly time with a message that names the contract, instead
/// of a `glslang` error that reads like a shader bug. With `MAHO_DO_CHECK` off the check vanishes and the
/// unspliced source is returned, so the same defect then fails loudly at shader compile rather than
/// uploading a stage that still contains the markers.
///
/// **DIAGNOSTIC-ONLY** -- see the section comment above.
[[nodiscard]] inline std::string SpliceBlockMarkersLegacy(std::string_view Kernel,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountShaderBlockMarkers(Kernel);
	MAHO_CHECKF(Markers == Blocks.size(),
		"a SceneRenderer stage must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block: "
		"none means the .glsl lost the position of a declaration, a mismatch means the splice order of "
		"SceneRendererShaders.h no longer matches the file");
	if (Markers != Blocks.size())
	{
		return std::string(Kernel);
	}

	std::size_t Capacity = Kernel.size();
	for (const std::string_view Block : Blocks)
	{
		Capacity += Block.size() + 1u;
	}

	std::string Source;
	Source.reserve(Capacity);

	std::size_t Cursor = 0u;
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Kernel.find(KShaderBlockMarker, Cursor);
		Source.append(Kernel.substr(Cursor, At - Cursor));
		Source.append(Block);
		Source.push_back('\n');
		Cursor = At + KShaderBlockMarker.size();
	}
	Source.append(Kernel.substr(Cursor));
	return Source;
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildSceneRendererVertexSource()`, kept VERBATIM as
///        the byte-level oracle of the desc above.
///
/// Nothing in this plugin calls it (the production path is desc-only, and this header is PRIVATE to the
/// plugin, so `Samples/Sandbox` cannot reach it -- see the file header): it exists so a future batch can
/// reconcile the two paths again on a tree where these generated headers are visible, exactly as
/// `B5_MaterialFallbackTests.h` does for the Material plugin.
[[nodiscard]] inline std::string BuildSceneRendererVertexSourceLegacy()
{
	return SpliceBlockMarkersLegacy(KVertexShaderLiteral, KVertexShaderBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildSceneRendererFragmentSource()`.
[[nodiscard]] inline std::string BuildSceneRendererFragmentSourceLegacy()
{
	return SpliceBlockMarkersLegacy(KFragmentShaderLiteral, KFragmentShaderBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildSceneRendererThinNormalVertexSource()`, which
///        is the literal itself (no marker, so the loop body never runs).
[[nodiscard]] inline std::string BuildSceneRendererThinNormalVertexSourceLegacy()
{
	return SpliceBlockMarkersLegacy(KThinNormalVertexShaderLiteral, KThinNormalVertexShaderBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildSceneRendererThinNormalFragmentSource()`.
[[nodiscard]] inline std::string BuildSceneRendererThinNormalFragmentSourceLegacy()
{
	return SpliceBlockMarkersLegacy(KThinNormalFragmentShaderLiteral, KThinNormalFragmentShaderBlocks);
}

} // namespace Maho::SceneRendererShaders
