/// @file
/// @brief The two Material FALLBACK stages -- the shipped checkerboard proxy that a material which is still
///        compiling draws -- as **F2 program DESCRIPTIONS** (plan item **F2** / **G4**,
///        `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`).
///
/// ## Where this header lives now (M3 / F6.3), and why
///
/// It moved out of `Plugins/Rendering/Material` into `Plugins/Rendering/MaterialCompiler` (`TYPE Compiler`) together with the
/// two `.glsl` files: `Material.dll` is a SHIPPED Runtime module and must contain no GLSL text at all.
/// The two stages are registered into the global `ShaderCatalog` by
/// `Private/MaterialFallbackCatalog.cpp`, so the Runtime reaches them by ID --
/// `IShaderProgramLibrary::AcquireProgramForDevice(FProgramId::FromLiteral("Material.Fallback.Vertex" |
/// "Material.Fallback.Fragment"), Stage, {}, Spirv)` -- and a shipped process answers that from the baked
/// `ShaderLibrary.bin` with no compiler present. The emitted BYTES are unchanged; that is why this file
/// still owns the `DIAGNOSTIC-ONLY` pre-F2 oracle the Sandbox reconciles against.
///
/// ## What this header owns
///
/// Both stages are COMPLETE single-file `.glsl` sources that open with `#version 460` at byte 0:
///
///   - `Private/Shaders/KMaterialFallbackVertexGlsl.glsl` -- TWO `//@MAHO_UBO_BLOCK@` markers (UBO 0, then
///     the per-draw push range);
///   - `Private/Shaders/KMaterialFallbackFragmentGlsl.glsl` -- ONE (the UBO 0 it shares with the vertex
///     stage and with every run-time-generated material shader).
///
/// `maho_embed_shaders` turns each `.glsl` into `Shaders/<VarName>.glsl.h` at BUILD time, and
/// `maho_generate_ubo_layout` (called by `Plugins/Rendering/Material/CMakeLists.txt`, whose PUBLIC
/// `MaterialParamLayout.h` owns the block) turns `MaterialFrameConstants.block` +
/// `MaterialPushConstants.block` into the `K<Prefix>BlockGlsl` declarations those markers receive. The
/// bytes of a fallback stage are therefore a pure function of two BUILD-time generated texts that this
/// header never spells: one `.block` edit moves the emitted declaration, the run-time emitter's copy and
/// this desc together.
///
/// ## What F2 replaced here
///
/// `MaterialModule.cpp` used to assemble each stage with `SpliceBlockMarkers`: one
/// `Source.find("//@MAHO_UBO_BLOCK@")` plus a `Source.replace` per declaration, at RUN time, behind a
/// `MAHO_CHECKF` that could only ever fire when the marker count was already wrong. The two stages are
/// `constexpr FShaderProgramDesc`s now -- ONE ordered part list each -- so the marker scan happens ONCE, at
/// COMPILE time, and `AssembleShaderProgram` (the renderer's ONLY assembler) walks a list INDEX: no `find`,
/// no `replace`, no count, and `CheckShaderProgramDesc` proves the shape at build time instead of the first
/// fallback draw.
///
/// ## The property this migration must not change: the BYTES
///
/// The pre-F2 splice pushed ONE `'\n'` of its own after every declaration (`Source.push_back('\n')`), on top
/// of the line feed the generated declaration already ends with, so an assembled fallback stage carries a
/// blank line where a marker used to be. That byte is part of the shader text in production, so the desc
/// reproduces it: each `BlockDeclaration` is followed by a `SourceText` holding exactly that `'\n'`. A desc
/// that spliced only the declaration would be one byte shorter per marker than the bytes every shipped frame
/// has been compiling since the fallback was introduced.
///
/// The old code survives as `...Legacy()` (marked `DIAGNOSTIC-ONLY`) because it is the ORACLE:
/// `Samples/Sandbox/Private/B5_MaterialFallbackTests.h` asserts that each desc assembles the same LENGTH, the
/// same BYTES and the same SHA-256 as its oracle, so "the migration changed no shader text" is a CI result
/// and not a claim.
///
/// ## Why a `BlockDeclaration` carries no `Binding`
///
/// Both `.block` files spell their own slot LITERALLY (`MaterialFrameConstants.block`:
/// `layout(std140, set = 0, binding = 0)`; `MaterialPushConstants.block` is a push constant and has no
/// binding at all), which is exactly what the pre-F2 splice emitted. A non-empty `Binding` here would make
/// the assembler prepend an `#undef` / `#define GD_UBO_BINDING` pair and CHANGE the bytes -- the
/// `static_assert`s below pin that, because it is a property of the generated text and not a choice.
#pragma once

#include <Material/IMaterial.h>
#include <Material/MaterialParamLayout.h>
#include <Render/ShaderProgramDesc.h>

// `MAHO_CHECKF`: the contract assertion the retained pre-F2 oracle reports a marker mismatch through. Core
// is header + `MahoCore.dll`, which this plugin already links, so this adds no dependency.
#include <Core/Base/Fatal.h>

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace Maho::MaterialFallbackShaders
{

// ── The two embedded stages (pure GLSL, embedded at BUILD time) ────────────────────────────────────
//
// `#include` INSIDE this namespace on purpose: the generated header declares ONE
// `inline constexpr const char* K<VarName>` and deliberately carries no `#include` of its own (see
// `cmake/MahoShaderHeader.cmake`), so the ambient namespace is what gives each literal its home -- exactly
// how `WaterShaders.h` / `VfxGpuPipeline.h` consume their own embedded sources.
#include "Shaders/KMaterialFallbackFragmentGlsl.glsl.h"
#include "Shaders/KMaterialFallbackVertexGlsl.glsl.h"

// ── The generated declarations, in MARKER order ────────────────────────────────────────────────────
//
// THIS TABLE IS THE ONE SPELLING of "which blocks does this stage declare, in which order": the
// `DIAGNOSTIC-ONLY` oracle splices it as text and the desc below turns it into `BlockDeclaration` parts, so
// the two paths cannot list different declarations. The order is the file order of the `.glsl`
// (UBO 0 first, then the push range).
inline constexpr std::array<std::string_view, 2u> KFallbackVertexBlocks = { {
	MaterialGpuLayout::KMaterialFrameBlockGlsl,
	MaterialPushLayout::KMaterialPushBlockGlsl,
} };
inline constexpr std::array<std::string_view, 1u> KFallbackFragmentBlocks = { {
	MaterialGpuLayout::KMaterialFrameBlockGlsl,
} };

static_assert(KFallbackVertexBlocks.size() == CountShaderBlockMarkers(KMaterialFallbackVertexGlsl),
	"`KMaterialFallbackVertexGlsl.glsl` keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block "
	"(UBO 0, then the push range), at the position each hand-written declaration used to occupy");
static_assert(KFallbackFragmentBlocks.size() == CountShaderBlockMarkers(KMaterialFallbackFragmentGlsl),
	"`KMaterialFallbackFragmentGlsl.glsl` keeps EXACTLY ONE marker: the UBO 0 declaration it shares with "
	"every generated material shader (and with the fallback vertex stage)");
static_assert(!KFallbackVertexBlocks[0u].empty() && !KFallbackVertexBlocks[1u].empty()
		&& !KFallbackFragmentBlocks[0u].empty(),
	"both generated declarations must carry text: an empty `BlockDeclaration` is refused by "
	"`CheckShaderProgramDesc` (`BlockDeclarationWithoutText`), and an empty one here would mean the "
	"`.block` produced nothing the shader can read");
static_assert(CountShaderBlockMarkers(KFallbackVertexBlocks[0u]) == 0u
		&& CountShaderBlockMarkers(KFallbackVertexBlocks[1u]) == 0u,
	"a generated declaration must not itself carry a marker: the marker is the `.glsl`'s splice position, "
	"never part of the declaration");

// ── The ONE byte the pre-F2 splice pushed after every declaration ──────────────────────────────────
//
// `SpliceBlockMarkersLegacy` below appends the generated declaration AND a `'\n'` of its own
// (`Source.push_back('\n')`), while the generated text already ends with a line feed. The assembled stage
// therefore reads
//
//     } uFrame;\n  \n  \n  layout(location = 0) in vec3 aPosition;
//                  ^    ^
//                  |    +-- the marker line's own ending (the next slice starts with it)
//                  +------- the byte the splice pushed
//
// i.e. a blank line where the marker stood. Both stages keep that byte as a `SourceText` part of its own.
//
// WHY THE TWO TERMINATORS ARE TWO OFFSETS OF ONE OBJECT, and neither one shared constant nor two `"\n"`
// literals: `CheckShaderProgramPartIdentity` refuses two parts whose `(data(), size())` are IDENTICAL -- the
// rule that catches "the shared math library was appended twice" -- and the vertex stage's two terminators
// ARE two different parts that happen to hold the same character. A single shared constant would be
// reported as `DuplicatedPart` at the first `AssembleShaderProgram` call (the desc is validated at RUN time
// by the assembler as well as at build time by the `static_assert`), and two identical one-byte objects
// would be the same defect one stage later: a linker that folds identical read-only COMDATs (`/OPT:ICF`)
// gives them ONE address. Two views at DIFFERENT OFFSETS of ONE object cannot collide under either rule,
// and each view is exactly one line feed.
inline constexpr std::string_view KFallbackTerminatorText = "\n\n";

/// @brief The `'\n'` the pre-F2 splice pushed after the FRAME (UBO 0) declaration.
///
/// The length is spelled (`1u`) rather than left to `traits::length`: the constant behind it is two line
/// feeds, and a view that took both would be a byte-level regression in every assembled stage.
inline constexpr std::string_view KFallbackFrameTerminator = KFallbackTerminatorText.substr(0u, 1u);
/// @brief The `'\n'` the pre-F2 splice pushed after the PUSH-RANGE declaration.
inline constexpr std::string_view KFallbackPushTerminator = KFallbackTerminatorText.substr(1u, 1u);

static_assert(KFallbackFrameTerminator.size() == 1u && KFallbackFrameTerminator[0u] == '\n'
		&& KFallbackPushTerminator.size() == 1u && KFallbackPushTerminator[0u] == '\n',
	"each terminator is exactly ONE line feed -- the byte `Source.push_back('\\n')` pushed, and nothing "
	"else may sneak into it");
static_assert(KFallbackFrameTerminator.data() != KFallbackPushTerminator.data()
		&& KFallbackPushTerminator.data() == KFallbackFrameTerminator.data() + 1,
	"the two terminators must be DIFFERENT views (different offsets of ONE object): "
	"`CheckShaderProgramPartIdentity` compares `(data(), size())` at run time, so one shared address would "
	"refuse the vertex desc as `DuplicatedPart`");

// ── The blocks and the terminators as PART TABLES ─────────────────────────────────────────────────

/// @brief One `BlockDeclaration` part per generated text, in the same order, `Binding` EMPTY.
inline constexpr std::array<FShaderProgramPart, 2u> KFallbackVertexBlockParts = { {
	BlockPart(MaterialGpuLayout::KMaterialFrameBlockGlsl),
	BlockPart(MaterialPushLayout::KMaterialPushBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KFallbackFragmentBlockParts = { {
	BlockPart(MaterialGpuLayout::KMaterialFrameBlockGlsl),
} };

static_assert(KFallbackVertexBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackVertexBlockParts[0u].Text == KFallbackVertexBlocks[0u]
		&& KFallbackVertexBlockParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackVertexBlockParts[1u].Text == KFallbackVertexBlocks[1u]
		&& KFallbackFragmentBlockParts[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackFragmentBlockParts[0u].Text == KFallbackFragmentBlocks[0u],
	"each block part IS the generated declaration, in file order -- the position is the list index, so the "
	"two paths (`KFallback*Blocks` for the oracle, these parts for the desc) cannot disagree");
static_assert(KFallbackVertexBlockParts[0u].Binding.empty() && KFallbackVertexBlockParts[0u].BindingMacro.empty()
		&& KFallbackVertexBlockParts[1u].Binding.empty() && KFallbackVertexBlockParts[1u].BindingMacro.empty()
		&& KFallbackFragmentBlockParts[0u].Binding.empty()
		&& KFallbackFragmentBlockParts[0u].BindingMacro.empty(),
	"every fallback declaration carries an EMPTY `Binding`: both `.block` files spell their slot LITERALLY "
	"(UBO 0) or declare a push constant (no binding), so a `GD_UBO_BINDING` token here would emit an "
	"`#undef`/`#define` pair the pre-F2 bytes never had");

/// @brief The terminator of each declaration, in the same order.
inline constexpr std::array<std::string_view, 2u> KFallbackVertexTerminators = { {
	KFallbackFrameTerminator,
	KFallbackPushTerminator,
} };
inline constexpr std::array<std::string_view, 1u> KFallbackFragmentTerminators = { {
	KFallbackFrameTerminator,
} };

// ── The part tables ────────────────────────────────────────────────────────────────────────────────

/// @brief `MakeMarkedProgramParts` PLUS the `'\n'` the pre-F2 splice pushed after every declaration.
///
/// The public primitive turns a marker-carrying literal into `[slice][block]...[tail]`; the pre-F2 splice
/// additionally pushed one line feed after each block, so this wrapper interleaves that byte:
///
///     [slice0][BLOCK0][TERMINATOR0][slice1][BLOCK1][TERMINATOR1]...[tail]      (3 * N + 1 parts)
///
/// Everything else -- the ONE marker scan, the marker being consumed, the slice and tail boundaries, the
/// optional `Preamble` first slice -- is `MakeMarkedProgramParts` itself, so this is not a second
/// implementation of the splice: it is the same table with the legacy byte put back where it belonged.
///
/// @param Literal               the embedded `.glsl` literal (one marker per block, in order).
/// @param Blocks                the generated declarations, IN MARKER ORDER.
/// @param Terminators           the byte each declaration was followed by, IN MARKER ORDER.
/// @param bFirstSliceIsPreamble `true` for a COMPLETE `.glsl` that opens with `#version` (both fallback
///                              stages are).
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 3u * BlockCount + 1u> MakeSplicedProgramParts(
	std::string_view Literal, const std::array<FShaderProgramPart, BlockCount>& Blocks,
	const std::array<std::string_view, BlockCount>& Terminators, bool bFirstSliceIsPreamble) noexcept
{
	const std::array<FShaderProgramPart, 2u * BlockCount + 1u> Marked =
		MakeMarkedProgramParts(Literal, Blocks, bFirstSliceIsPreamble);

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

/// @brief The parts of `Material.Fallback.Vertex` (7): `[Preamble][FRAME BLOCK][\n][slice][PUSH BLOCK]`
///        `[\n][tail]`.
inline constexpr auto KFallbackVertexProgramParts = MakeSplicedProgramParts(
	KMaterialFallbackVertexGlsl, KFallbackVertexBlockParts, KFallbackVertexTerminators,
	/*bFirstSliceIsPreamble=*/true);

/// @brief The parts of `Material.Fallback.Fragment` (4): `[Preamble][FRAME BLOCK][\n][tail]`.
inline constexpr auto KFallbackFragmentProgramParts = MakeSplicedProgramParts(
	KMaterialFallbackFragmentGlsl, KFallbackFragmentBlockParts, KFallbackFragmentTerminators,
	/*bFirstSliceIsPreamble=*/true);

// ── The descriptions ──────────────────────────────────────────────────────────────────────────────

/// @brief THE description of the shipped checkerboard fallback VERTEX stage.
inline constexpr FShaderProgramDesc KFallbackVertexProgramDesc = {
	"Material.Fallback.Vertex",
	EShaderStageType::Vertex,
	KFallbackVertexProgramParts,
};

/// @brief THE description of the shipped checkerboard fallback FRAGMENT stage.
inline constexpr FShaderProgramDesc KFallbackFragmentProgramDesc = {
	"Material.Fallback.Fragment",
	EShaderStageType::Fragment,
	KFallbackFragmentProgramParts,
};

static_assert(KFallbackVertexProgramParts.size() == 7u,
	"the fallback vertex stage is SEVEN parts: [Preamble][FRAME BLOCK][\\n][between][PUSH BLOCK][\\n]"
	"[tail] -- two declarations, each followed by the byte the pre-F2 splice pushed");
static_assert(KFallbackFragmentProgramParts.size() == 4u,
	"the fallback fragment stage is FOUR parts: [Preamble][FRAME BLOCK][\\n][tail] -- ONE declaration");
static_assert(KFallbackVertexProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KFallbackFragmentProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& CountVersionDirectives(KFallbackVertexProgramParts[0u].Text) == 1u
		&& CountVersionDirectives(KFallbackFragmentProgramParts[0u].Text) == 1u,
	"part 0 of each stage IS the `Preamble`, and it carries the ONE `#version 460` line: glslang accepts the "
	"directive only as the first token of the stage");
static_assert(KFallbackVertexProgramParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackVertexProgramParts[1u].Text == KFallbackVertexBlocks[0u]
		&& KFallbackVertexProgramParts[4u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackVertexProgramParts[4u].Text == KFallbackVertexBlocks[1u]
		&& KFallbackFragmentProgramParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFallbackFragmentProgramParts[1u].Text == KFallbackFragmentBlocks[0u],
	"the declarations land at their MARKER positions (vertex: part 1 = UBO 0, part 4 = the push range; "
	"fragment: part 1 = UBO 0) -- a list index, never a search result");
static_assert(KFallbackVertexProgramParts[2u].Text == KFallbackFrameTerminator
		&& KFallbackVertexProgramParts[5u].Text == KFallbackPushTerminator
		&& KFallbackFragmentProgramParts[2u].Text == KFallbackFrameTerminator,
	"each declaration is followed by ITS terminator, the byte `Source.push_back('\\n')` used to push");
static_assert(CountVersionDirectives(KFallbackVertexProgramParts[3u].Text) == 0u
		&& CountVersionDirectives(KFallbackVertexProgramParts[6u].Text) == 0u
		&& CountVersionDirectives(KFallbackFragmentProgramParts[3u].Text) == 0u,
	"no slice of either stage re-emits a `#version` line: exactly ONE directive per program, in its "
	"`Preamble` -- the defect F2 exists to make impossible");
static_assert(CheckShaderProgramDesc(KFallbackVertexProgramDesc).IsLegal(),
	"`Material.Fallback.Vertex` must satisfy the assembly contract at BUILD time: one `Preamble` carrying the "
	"ONE `#version` line, first, and the two declarations at their positions");
static_assert(CheckShaderProgramDesc(KFallbackFragmentProgramDesc).IsLegal(),
	"`Material.Fallback.Fragment` must satisfy the assembly contract at BUILD time (one `Preamble`, one "
	"declaration, no duplicated part)");

// ── The builders: ONE assembler call, no text of their own ────────────────────────────────────────

/// @brief The fallback VERTEX stage: `[Preamble][FRAME BLOCK][\n][between][PUSH BLOCK][\n][tail]`.
///
/// Assembles `KFallbackVertexProgramDesc`, i.e. the renderer's one assembler -- so the stage the compiler
/// receives and the desc the contract validated are the same object, not two hand-maintained copies.
[[nodiscard]] inline std::string BuildFallbackVertexGlsl()
{
	return AssembleShaderProgram(KFallbackVertexProgramDesc);
}

/// @brief The fallback FRAGMENT stage: `[Preamble][FRAME BLOCK][\n][tail]`.
[[nodiscard]] inline std::string BuildFallbackFragmentGlsl()
{
	return AssembleShaderProgram(KFallbackFragmentProgramDesc);
}

// ── The retained pre-F2 splice: the byte-level ORACLE (diagnostics only) ───────────────────────────
//
// VERBATIM the code `MaterialModule.cpp` ran in production before this batch, with ONE substitution: the
// module's private `KUboBlockMarker` was the same token as the public `Maho::KShaderBlockMarker` (the header
// that defines the assembly primitives), so the oracle names the public constant instead of keeping a second
// copy of the string. Every byte it emits is unchanged -- including the `push_back('\n')` the desc above
// reproduces.
//
// REMOVAL CRITERION: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this with them.

/// @brief Replaces every `//@MAHO_UBO_BLOCK@` of `Kernel` with its generated block text, IN FILE ORDER.
///
/// A marker-count mismatch is FATAL at source-assembly time with a message that names the contract, instead
/// of a `shaderc` error that reads like a shader bug on the fallback path (which only runs while a real
/// material is still compiling, i.e. exactly when nobody is looking).
///
/// **DIAGNOSTIC-ONLY** -- see the section comment above.
[[nodiscard]] inline std::string SpliceBlockMarkersLegacy(std::string_view Kernel,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountShaderBlockMarkers(Kernel);
	MAHO_CHECKF(Markers == Blocks.size(),
		"a Material fallback stage must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated "
		"block: none means the .glsl lost the position of a declaration, a mismatch means the splice "
		"order of MaterialModule.cpp no longer matches the file");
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

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildFallbackVertexGlsl`, kept VERBATIM as the
///        byte-level oracle of `Samples/Sandbox/Private/B5_MaterialFallbackTests.h` (`B5.A1`).
[[nodiscard]] inline std::string BuildFallbackVertexGlslLegacy()
{
	return SpliceBlockMarkersLegacy(KMaterialFallbackVertexGlsl, KFallbackVertexBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildFallbackFragmentGlsl`, the oracle of `B5.A2`.
[[nodiscard]] inline std::string BuildFallbackFragmentGlslLegacy()
{
	return SpliceBlockMarkersLegacy(KMaterialFallbackFragmentGlsl, KFallbackFragmentBlocks);
}

} // namespace Maho::MaterialFallbackShaders