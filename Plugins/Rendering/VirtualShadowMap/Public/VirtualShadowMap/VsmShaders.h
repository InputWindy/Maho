/// @file
/// @brief Every GLSL 450 source the virtual-shadow-map mechanism owns, plus the consumer-facing
///        `KVsmSamplingGlsl` fragment a shading pass concatenates to sample a VSM directly.
///
/// Why the shaders live in a PUBLIC header instead of the module's `.cpp`:
///   - `KVsmSamplingGlsl` is a CONSUMER API. `GPUDriven`'s `GD_VIRTUAL_SHADOW_MAP` variant concatenates it
///     after its own `#version` line, binds the page-table SSBO to the Set 0 storage-buffer slot the
///     Wave-2A plan reserves for VSM (`binding = 19`) and hands the physical pool in as a `usampler2D`
///     FUNCTION PARAMETER — so the sampling contract is one include, with no link edge and no private
///     header.
///   - the mechanism's own three passes (page marking, page raster, SMRT evaluation) live here too, so a
///     drift between the CPU reference (`VsmMath.h`) and the kernel that must agree with it is one diff.
///
/// **Texture contract:** every depth carrier this mechanism reads or writes is `R32_UInt` holding
/// `floatBitsToUint(ReverseZDepth)`. That choice is what lets ONE texture be both the `imageAtomicMax`
/// target of the raster pass and a `usampler2D` the sampler reads back byte-exactly (an `R32_SFloat`
/// storage image cannot be atomically maxed, and a `D32_SFloat` depth attachment cannot be copied to a
/// buffer by `IRHI::CopyTextureToBuffer`). It is also what the plan specifies for the physical pool.
///
/// Wave 0 Set 0 slot rules obeyed EVERYWHERE below (never a literal group base written out by hand):
///   | group                 | bindings | shader spelling                              |
///   |-----------------------|----------|----------------------------------------------|
///   | `UniformBuffer`       | 0 .. 3   | `binding = 0`                                |
///   | `CombinedImageSampler`| 4 .. 11  | `binding = KMaxUniformBindings + slot`       |
///   | `StorageBuffer`       | 12 .. 19 | `binding = KStorageBufferBindingBase + slot` |
///   | `StorageImage`        | 20 .. 23 | `binding = KStorageImageBindingBase + slot`  |
#pragma once

#include <Core/Base/Fatal.h>

#include <VirtualShadowMap/VsmMath.h>

// The PROGRAM ASSEMBLY CONTRACT (F2): `FShaderProgramDesc` + `AssembleShaderProgram`, the renderer's ONE
// assembler (`Plugins/Rendering/Render/Public/Render/ShaderProgramDesc.h`). It is a PUBLIC dependency of this header
// because the program descriptions below are public: `VsmShaders.h` is reached through
// `VirtualShadowMap.Interfaces` by every consumer that compiles `KVsmSamplingGlsl` (`GPUDriven` names it),
// and a desc's type has to be visible wherever the desc is spelled. Header-only, so the plugin's
// "zero cross-plugin `.lib`" red line is untouched (`VirtualShadowMap/CMakeLists.txt` carries the note).
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) The generated GPU parameter blocks -- ONE `.block` per declaration
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) turns every
// `Private/Shaders/Blocks/<Name>.block` into `GeneratedUboLayout/<Name>.generated.h` at BUILD time,
// holding `K<Prefix>BlockBytes` / `K<Prefix>Offset_<Field>` / `K<Prefix>Span_<Field>` /
// `K<Prefix>Binding` / `K<Prefix>Set` and `K<Prefix>BlockGlsl` -- the declaration itself, every member
// carrying `layout(offset = N)` -- all from ONE layout pass.
//
// WHY THEY ARE INCLUDED HERE (a PUBLIC header): the assemblers below are inline and PUBLIC
//   (`KVsmSamplingGlsl` is concatenated by `GPUDriven`'s fragment variant), so the generated names must
//   be visible in every translation unit that includes this header. `maho_generate_ubo_layout` exports
//   its build-side directory through `VirtualShadowMap.Interfaces` for exactly that reason, the same way
//   `maho_embed_shaders` exports the `.glsl.h` directory.
//
// The seven blocks the PUBLIC sources declare live here; the twelve the PRIVATE kernels declare
//   (the per-pixel marker's uniform + two tables, the build pass's uniform, the allocator's push and
//   its seven storage buffers) are included by `Private/VsmShaderBlocks.h`, next to their splice lists.
//
// The headers have no `#include` of their own on purpose: they are included INSIDE this namespace,
// exactly like the `Shaders/*.glsl.h` literals, and `<cstdint>` above is what makes `std::uint32_t`
// visible here.
#include "VsmMarkingParams.generated.h"
#include "VsmPageFlags.generated.h"
#include "VsmReceiverMasks.generated.h"
#include "VsmProjectionBuffer.generated.h"
#include "VsmPageTable.generated.h"
#include "VsmSmrtParams.generated.h"
#include "VsmRasterPush.generated.h"

/// @brief The ONE line every COMPLETE source of this plugin starts with.
///
/// It is the text of a `Preamble` part, so it is written ONCE and can never be re-emitted by a body
/// literal: `CountVersionDirectives` of every `.glsl` of this plugin is `static_assert`ed to `0` below and
/// in the private headers, and `CheckShaderProgramDesc` rejects a desc whose `#version` is not the ONE
/// directive of the ONE `Preamble` part. The pre-desc path had `std::string("#version 450\n") + ...` at
/// seven sites, i.e. seven places that could each prepend a header.
inline constexpr std::string_view KVsmVersionLine = "#version 450\n";

/// @brief The ONE line a `.glsl` leaves where it declares a GPU block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (the same lesson `GPUDrivenShaders.h` records -- moving ONE block
/// reproducibly changed a driver's codegen while every SPIR-V offset stayed identical). Each `.glsl`
/// therefore keeps this marker at exactly the position its hand-written `layout(...)` used to occupy.
///
/// WHO CONSUMES IT: `VsmMarkedParts` turns `(literal, blocks)` into typed `FShaderProgramPart`s ONCE, when a
/// program's static part table is built, so every source's blocks are spliced by POSITION and nothing is
/// searched at assembly time. `VsmCountBlockMarkers` is the compile-time proof that a marker run and its
/// block list agree. Those two are the ONLY production readers of this token; `VsmSpliceBlockMarkers` /
/// `VsmWithBlocks` below are DIAGNOSTIC-ONLY (see their own note).
inline constexpr std::string_view KVsmBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KVsmBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: a marker count is a BUILD-time fact of an embedded literal, so the
/// `static_assert`s at the end of this header pin it instead of leaving the match to run time.
[[nodiscard]] constexpr std::size_t VsmCountBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KVsmBlockMarker); At != std::string_view::npos;
		At = Source.find(KVsmBlockMarker, At + KVsmBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc splice: replaces the FIRST `Blocks.size()` markers of `Source`,
///        in order, with generated blocks.
///
/// It is kept VERBATIM because it is the ORACLE of the byte-level reconciliation in `Samples/Sandbox`: each
/// migrated source's `VsmBuild...Legacy()` calls it, and `B2.E*` / `B2.F*` / `B2.H*` assert that the desc path
/// produces the same bytes, the same length and the same SHA-256. An oracle that had been "tidied up" would
/// prove nothing.
///
/// A marker left over (a `.glsl` declares more blocks than the list has texts) or exhausted (fewer) is
/// FATAL here, at source-assembly time, instead of a `glslang` error that reads like a shader bug on the
/// first frame that needs the kernel. The `static_assert`s below prove the two counts are equal, so this
/// check is the checked-build belt to that compile-time brace.
///
/// @note NO PRODUCTION PATH CALLS IT ANY MORE -- that is this batch's result. Every block-carrying source of
///       this plugin is a `FShaderProgramDesc` whose blocks are `BlockDeclaration` parts at their positions:
///       the twelve complete programs, the consumer sampling snippet and the allocator's shared prelude (the
///       last two were the final `find` call sites in the plugin). The only remaining callers are the
///       DIAGNOSTIC-ONLY `VsmBuild...Legacy()` builders that the Sandbox reconciles against. Deleting this
///       function is the closing step of F2 and is deliberately NOT in this batch: the oracle is what proves
///       the migration changed no byte.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
inline void VsmSpliceBlockMarkers(std::string& Source, std::span<const std::string_view> Blocks)
{
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Source.find(KVsmBlockMarker);
		MAHO_CHECKF(At != std::string_view::npos,
			"an assembled VirtualShadowMap GLSL source declares MORE parameter blocks than its "
			"generated-block list has texts: a '.glsl' carries a '//@MAHO_UBO_BLOCK@' marker that no "
			"builder splices");
		if (At == std::string_view::npos)
		{
			// Unreachable in a checked build (the `static_assert`s prove the counts match), and this early
			// return keeps the function total in a shipping build: the shader then fails to compile loudly
			// instead of the process reading a source that silently lacks a block.
			return;
		}
		Source.replace(At, KVsmBlockMarker.size(), Block);
	}
}

/// @overload
///
/// **DIAGNOSTIC-ONLY** for the same reason as `VsmSpliceBlockMarkers`: it is the pre-desc composition kept as
/// the reconciliation oracle, never a production path.
[[nodiscard]] inline std::string VsmWithBlocks(std::string_view Literal,
	std::span<const std::string_view> Blocks)
{
	std::string Source{ Literal };
	VsmSpliceBlockMarkers(Source, Blocks);
	return Source;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0.5) The PROGRAM PATH and the FRAGMENT PATH — one `FShaderProgramDesc` per source, two assembler entries
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT CHANGED (and why it is a data change, not a refactor)
//   Before this batch every source of this plugin was a `std::string` built by concatenation plus a
//   `find` of the block marker per block: the `#version` line was spelled at each of the seven complete
//   sites, the order of the declarations was whatever the markers happened to say, and a block could be
//   spliced twice with no diagnosis (a GLSL redeclaration that reads like a shader bug). Now a source is
//   DATA: `[Preamble][SourceText]...[BlockDeclaration]...` in one ordered table, walked by the renderer's
//   ONE assembler (`Render/ShaderProgramDesc.h`), which:
//     - for a COMPLETE program (`AssembleShaderProgram`) refuses anything but exactly ONE `Preamble`
//       carrying the ONE `#version` line, FIRST;
//     - for a FRAGMENT (`AssembleShaderFragment`) refuses ANY `#version` in any part -- the definition of a
//       fragment, because the consumer owns the directive (`GPUDriven` for `KVsmSamplingGlsl`, the
//       `Preamble` part for everything else);
//     - refuses the SAME fragment text twice (by literal identity -- what catches "the core was prepended
//       twice", the mistake `KVsmSmrtEvaluateGlsl` documents);
//     - appends each `BlockDeclaration` AT ITS POSITION. There is no `find`, no marker count and no
//       second splice loop on either path.
//
// WHY TWO ENTRY POINTS AND NOT A FORM FIELD
//   `Render/ShaderProgramDesc.h` records the decision in full (option (a) of the two the batch weighed). The
//   short version: the thirteen descs that already ship are COMPLETE and their bytes are in production, so
//   leaving `CheckShaderProgramDesc` a literal, branch-free sequence of the rules it shipped with is what
//   makes "the migration changed no shader text" reviewable. A mis-called form is not silent either: a
//   Complete desc handed to `AssembleShaderFragment` is `VersionInFragment` (its `Preamble` carries the
//   directive) and a fragment handed to `AssembleShaderProgram` is `MissingPreamble`.
//
// THE FRAGMENTS OF THIS PLUGIN (all eight desc-driven after this batch)
//   `KVsmSmrtCotMaxRayAngleFragmentDesc` (the SMRT intermediate line), `KVsmCoreFragmentDesc` (the shared
//   core), `KVsmSamplingFragmentDesc` (the consumer snippet), `KVsmPageWorkItemConstantsFragmentDesc` (the
//   tile ladder), `KVsmPageWorkItemBindingsFragmentDesc` (the build kernel's SSBO slots),
//   `KVsmPageTileWorkItemFragmentDesc` (the consumer per-tile mapping), `KVsmPageAllocatorDefinesFragmentDesc`
//   (the two group-size `#define`s, which the FRAGMENT form deliberately ALLOWS -- only `#version` is
//   forbidden) and `KVsmPageAllocatorPreludeFragmentDesc` (the allocator's shared prelude, the last
//   `find`-based splice in the plugin). Every one of them is reconciled byte-for-byte against its retained
//   `DIAGNOSTIC-ONLY` builder by `Samples/Sandbox/Private/B2_ShaderProgramDescTests.h` section VSM-H.
//
// WHY SOME TABLES ARE `inline const` AND NOT `inline constexpr`
//   A part's text is a `std::string_view`, and this plugin GENERATES part of its GLSL from the C++
//   constants that also size the CPU mirrors (`std::to_string` of a group size, of a binding, of the SMRT
//   cotangent). Such a text has no `constexpr` spelling without a second, `constexpr` number formatter
//   -- i.e. a second source of truth for the very bytes this migration is proving unchanged. So a table
//   that contains a generated fragment is `inline const` (still ONE static table, still walked by the ONE
//   assembler); a table made only of embedded literals is `inline constexpr` and additionally
//   `static_assert`s its own legality at BUILD time. That is why every fragment desc here is `inline const`
//   and every one of them is graded at RUN time by the Sandbox instead; the assembler's own `constexpr`
//   checker is pinned at build time in `Render/ShaderProgramDesc.h` (section 6).

/// @brief Appends `Table` to `Parts` at `Cursor` -- the loop `VsmJoinParts` is built from.
template <std::size_t Total, std::size_t Count>
constexpr void VsmAppendParts(std::array<FShaderProgramPart, Total>& Parts, std::size_t& Cursor,
	const std::array<FShaderProgramPart, Count>& Table) noexcept
{
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Parts[Cursor++] = Table[Index];
	}
}

/// @brief Concatenates part tables IN ORDER — the ONLY way two tables compose.
///
/// This is data composition, not text concatenation: the result is a static table whose elements are the
/// same `std::string_view`s, so the assembler still sees ONE list and the duplicate rule still compares
/// literals by identity across the whole program.
template <std::size_t... Counts>
[[nodiscard]] constexpr std::array<FShaderProgramPart, (Counts + ... + 0u)> VsmJoinParts(
	const std::array<FShaderProgramPart, Counts>&... Tables) noexcept
{
	std::array<FShaderProgramPart, (Counts + ... + 0u)> Parts{};
	std::size_t Cursor = 0u;
	(VsmAppendParts(Parts, Cursor, Tables), ...);
	return Parts;
}

/// @brief The ONE `Preamble` of a complete program, as a one-part table (`#version` first, by contract).
/// @param Preamble the prologue text: `KVsmVersionLine`, or the version line plus a stage's generated
///                 `#define`s (`KVsmPageAllocatorPreambleGlsl`).
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> VsmPreambleParts(
	std::string_view Preamble = KVsmVersionLine) noexcept
{
	return { { PreamblePart(Preamble) } };
}

/// @brief ONE ordinary fragment as a one-part table (an `addition` to a `VsmJoinParts` list).
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> VsmSourceParts(std::string_view Text) noexcept
{
	return { { SourcePart(Text) } };
}

/// @brief The parts of ONE marker-carrying literal: `[head][block][slice]...[tail]` (`2 * N + 1` parts).
///
/// The position of every marker becomes the position of a `BlockDeclaration` element, ONCE, at COMPILE
/// time: from then on nothing searches the text. This is the same conversion `GPUDrivenShaders.h`'s
/// `MakeMarkedProgramParts` performs for the cull pilot, minus the `#version` split (here the prologue is
/// already its own `#version 450\n` literal rather than the head of the kernel literal).
///
/// A marker the list does not cover (or a list longer than the marker run) is a COMPILE-TIME fact of the
/// caller: `VsmCountBlockMarkers(Literal) == Blocks.size()` is `static_assert`ed next to every manifest,
/// and the slice is clamped instead of left to underflow so a counting mistake cannot become an
/// out-of-bounds `substr`.
/// @param Literal the `.glsl` literal (or a generated view of it) carrying the markers.
/// @param Blocks  the generated `K<Prefix>BlockGlsl` texts, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 1u> VsmMarkedParts(
	std::string_view Literal, const std::array<std::string_view, BlockCount>& Blocks) noexcept
{
	std::array<FShaderProgramPart, 2u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	std::size_t SegmentBegin = 0u;
	std::size_t SearchFrom = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		const std::size_t Found = Literal.find(KVsmBlockMarker, SearchFrom);
		const std::size_t MarkerAt = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::size_t SliceEnd = (MarkerAt > SegmentBegin) ? MarkerAt : SegmentBegin;
		Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin, SliceEnd - SegmentBegin));
		// NO `Binding`: every block this plugin declares bakes its `binding` into its own generated text
		// (`.block` is the single source of the slot), so the assembler must emit no `#define` line.
		Parts[Cursor++] = BlockPart(Blocks[Index]);
		SegmentBegin = (MarkerAt >= Literal.size()) ? Literal.size() : MarkerAt + KVsmBlockMarker.size();
		SearchFrom = SegmentBegin;
	}
	Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin));
	return Parts;
}

// ── The per-source marker manifests ──────────────────────────────────────────────────────────────
//
// Each list is that `.glsl`'s declarations in SOURCE ORDER, and each text is the SAME generated one the
// C++ constants come from -- so the slot, the access qualifier and the member list cannot disagree.

/// @brief The blocks `KVsmPageMarkingBodyGlsl.glsl` declares, in marker order.
inline constexpr std::array<std::string_view, 4> KVsmPageMarkingBodyBlocks = {{
	KVsmMarkingParamsBlockGlsl,
	KVsmPageFlagsBlockGlsl,
	KVsmReceiverMasksBlockGlsl,
	KVsmProjectionBufferBlockGlsl,
}};

/// @brief The blocks `KVsmSamplingBodyGlsl.glsl` declares, in marker order.
inline constexpr std::array<std::string_view, 1> KVsmSamplingBodyBlocks = {{
	KVsmPageTableBlockGlsl,
}};

/// @brief The blocks `KVsmSmrtEvaluateKernelGlsl.glsl` declares, in marker order.
inline constexpr std::array<std::string_view, 1> KVsmSmrtEvaluateKernelBlocks = {{
	KVsmSmrtParamsBlockGlsl,
}};

/// @brief The blocks `KVsmPageRasterVertexBodyGlsl.glsl` declares, in marker order.
inline constexpr std::array<std::string_view, 1> KVsmPageRasterVertexBodyBlocks = {{
	KVsmRasterPushBlockGlsl,
}};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The shared core: constants, the 176 B projection record and the page-table decode
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT`, GENERATED from the one C++ definition.
///
/// UE hands its kernels `SMRTCotMaxRayAngleFromLight = 1 / tan(MaxRayAngleFromLight)`
/// (`VirtualShadowMapArray.cpp:649`). Maho has no per-light uniform for it, so the value is baked into the
/// shared GLSL — but it is baked FROM `KVsmSmrtCotMaxRayAngleFromLight` (`VsmMath.h`) rather than typed a
/// second time, because two spellings of one constant is exactly the drift this mechanism must not have.
///
/// This is the SMRT **intermediate**: the generated line that exists only to be spliced into the core, and
/// the reason the core is a runtime string rather than an embedded literal. It is now a FRAGMENT desc of its
/// own (§0.5) with the generated line as its ONE part, so the line is a typed element instead of an operand
/// of a `+` chain, and the fragment assembler proves it cannot carry a `#version` into the core.
inline const std::string KVsmSmrtCotMaxRayAngleSourceGlsl =
	std::string("const float VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT = ")
	+ std::to_string(static_cast<double>(KVsmSmrtCotMaxRayAngleFromLight)) + ";\n";

/// @brief The parts of the SMRT cotangent fragment: its ONE generated line.
inline const auto KVsmSmrtCotMaxRayAngleFragmentParts =
	VsmSourceParts(KVsmSmrtCotMaxRayAngleSourceGlsl);

/// @brief THE description of the SMRT cotangent fragment (`VirtualShadowMap.SmrtCotMaxRayAngle`).
///
/// `Stage` on a FRAGMENT desc is the stage of the mechanism's OWN program that composes it — a fragment
/// compiles as nothing by itself, so the field names the program whose bytes it becomes (F3 hashes it, so
/// the value has to be stable; it is not a compile target).
inline const FShaderProgramDesc KVsmSmrtCotMaxRayAngleFragmentDesc = {
	"VirtualShadowMap.SmrtCotMaxRayAngle",
	EShaderStageType::Compute,
	KVsmSmrtCotMaxRayAngleFragmentParts,
};

/// @brief The cotangent line, through the FRAGMENT assembler (no prologue: the core cannot have one).
inline const std::string KVsmSmrtCotMaxRayAngleGlsl =
	AssembleShaderFragment(KVsmSmrtCotMaxRayAngleFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the cotangent line (oracle of `B2.H1`).
///
/// Removal criterion: the batch that deletes the fragment path deletes it, together with the desc it mirrors.
[[nodiscard]] inline std::string VsmBuildSmrtCotMaxRayAngleGlslLegacy()
{
	return std::string("const float VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT = ")
		+ std::to_string(static_cast<double>(KVsmSmrtCotMaxRayAngleFromLight)) + ";\n";
}

/// @brief Constants, the `VsmProjection` record and the page-table decode — NO bindings, NO `#version`.
///
/// It is the exact GLSL mirror of `VsmTypes.h`'s `FVsmPageTableEntry` / `FVsmLightProjectionGpu`. The C++
/// `static_assert`s pin the byte size and the field masks, and the S1 test pins the round trip, so a shader
/// that read a different bit than the encoder writes would be a build-time or test-time failure rather
/// than a black shadow map.
#include "Shaders/KVsmCoreBodyGlsl.glsl.h"

// The GLSL text is the pure `.glsl` above (a real shader file since docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md);
// the SMRT constant generated two blocks up is a typed part of the fragment below, because it is a
// `std::to_string` of a C++ constant and therefore cannot live in a static shader file. Plan §1.4: the
// composition stays in C++, each segment is its own file, and the assembled bytes are unchanged.
//
// @note A FRAGMENT, and it now SAYS so: its desc has two parts (the body literal + the SMRT line) and
//       `AssembleShaderFragment` is what validates it (§0.5). The one capability it still exercises as text
//       is the NESTING: the cotangent fragment enters THIS desc as its assembled text, one `SourceText`, not
//       as a sub-program part — the assembler has no sub-program part, and §"What it deliberately does NOT
//       do" in `Render/ShaderProgramDesc.h` records that as the remaining gap. What the desc buys today is
//       that the core is a typed, reconciled composition instead of an anonymous `+` chain, and that the
//       fragment contract (`no #version`) is checked on text that is compiled by EVERY program of this
//       mechanism.
inline const auto KVsmCoreFragmentParts =
	VsmJoinParts(VsmSourceParts(KVsmCoreBodyGlsl), VsmSourceParts(KVsmSmrtCotMaxRayAngleGlsl));

/// @brief THE description of the shared core fragment (`VirtualShadowMap.Core`).
inline const FShaderProgramDesc KVsmCoreFragmentDesc = {
	"VirtualShadowMap.Core",
	EShaderStageType::Compute,
	KVsmCoreFragmentParts,
};

/// @brief The shared core, through the FRAGMENT assembler — spliced into every program of this mechanism.
inline const std::string KVsmCoreGlsl = AssembleShaderFragment(KVsmCoreFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the core (oracle of `B2.H2`).
[[nodiscard]] inline std::string VsmBuildCoreGlslLegacy()
{
	return KVsmCoreBodyGlsl + KVsmSmrtCotMaxRayAngleGlsl;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The consumer snippet: `KVsmSamplingGlsl`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The canonical GLSL a consumer (`GPUDriven`) concatenates to SAMPLE a virtual shadow map.
///
/// A pure TEXT constant: the renderer's `CompileGlslStageToSpirv` turns it into bytecode at run time,
/// exactly like `KSurfaceCacheGlsl` / `KClusterLodCutGlsl`. It declares only the page-table SSBO (at the
/// reserved binding `19`) and takes the physical pool as a `usampler2D` FUNCTION PARAMETER, because a
/// sampler cannot be a struct member — taking it as a parameter is what lets a consumer keep its own
/// sampler bindings and still call into this mechanism.
///
/// What it encodes (every rule of the CPU half, so GPU and CPU cannot disagree):
///   - `VsmDecodePageTable` / `VsmLevelPageTableOffset` (S1, the `R32_UInt` ABI);
///   - `VsmLookupPage` / `VsmPageFromUv` / `VsmSampleResidentPage`, **one** page-table lookup and the
///     virtual -> physical texel translation;
///   - `VsmSampleVirtualShadowMapLocal`: a local light follows `LodOffset` **within the same virtual shadow
///     map** (`ShadowVirtualToPhysicalUV` + `SampleVirtualShadowMap`,
///     `VirtualShadowMapProjectionCommon.ush:313-330, 102-137`) — the descriptor IS the answer, the sampler
///     no longer scans mips;
///   - `VsmSampleVirtualShadowMapClipmap`: a directional light follows `LodOffset` **across clipmap levels**
///     (`SampleVirtualShadowMapClipmap`, `:191-230`), re-projecting into the coarser level and converting its
///     depth back into the receiver's level with `CalcClipmapRelativeTransform`'s scale / bias (`:157-189`);
///   - `VsmCalcPixelFootprintLocal` / `VsmResolveMipFromFootprint` (the S5 rule including the
///     `bUseReceiverMask` gate that forces mip 0 — the branch that stops a local light leaking through a
///     wall);
///   - `VsmSampleShadowSingleTap`, one biased depth compare (the hard / debug path);
///   - `VsmSmrtTrace` / `VsmEvaluateSoftShadow`, the S7 cone: pow2 step, depth-history slope extrapolation,
///     the `1.05` relative tolerance, the `±ExtrapolateSlope` clamp and the golden-angle ray spread whose
///     width follows the receiver footprint (which is what makes the penumbra grow with distance);
///   - `VsmGetTangentBasis` / `VsmGetLocalConeSin` / `VsmGetClampedRayDistanceScaleLocal` /
///     `VsmEvaluateLocalLightSoftShadow`, the LOCAL light's cone (`TraceLocalLight`,
///     `VirtualShadowMapProjectionSpot.ush:278-287, 338-388`): every ray is drawn inside the lamp's own
///     angular size (`SourceRadius / DistToLight`) and is cut at
///     `DistToLight * 0.75 * clamp(1.5 / (cos + cot(angle) * sin), 0, 1)` by ITS angle to the cone axis.
///
/// @note The **coarse** pages (`MarkCoarsePages`) are NOT produced here. They are added by the owner of the
///       page TABLE — the CPU half (`VsmMarkCoarsePages` in `MarkPagesCPU`) — because a coarse page is only
///       usable once it has a physical page and a page-table entry, and the marking kernel here writes the
///       REQUEST FLAGS only. UE's ordering ("coarse first, pixel pages overwrite") is therefore honoured
///       inside `MarkPagesCPU`, on one side of the boundary, instead of by two writers racing on the same
///       page-flag word (`VirtualShadowMapArray.cpp:2076-2081` explains why the ordering is mandatory).
#include "Shaders/KVsmSamplingBodyGlsl.glsl.h"

// The shared core is prepended HERE rather than duplicated into the `.glsl`: `KVsmCoreGlsl` carries the
// generated `VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT`, so this snippet could never be a standalone static file
// (plan §1.4). Order is the contract -- core first, then everything the snippet adds -- and the page-table
// declaration is spliced at the marker the snippet leaves exactly where its hand-written `layout(...)` sat.
//
// @note THIS IS A FRAGMENT and it is now ASSEMBLED AS ONE: four parts, `[core][head][page table][tail]`, and
//       `AssembleShaderFragment` is the function that proves it carries no `#version`. That is exactly what
//       a consumer needs to know -- `GPUDriven` appends it AFTER its own `#version` line
//       (`GPUDrivenModule.cpp`) -- and the contract check now says so instead of leaving it to a comment.
//       Its BYTES and its `std::string` type are unchanged (public consumer API), and the page-table
//       declaration is at its position because a `BlockDeclaration` element is there, not because a `find`
//       found a marker.
inline const auto KVsmSamplingFragmentParts = VsmJoinParts(VsmSourceParts(KVsmCoreGlsl),
	VsmMarkedParts(KVsmSamplingBodyGlsl, KVsmSamplingBodyBlocks));

/// @brief THE description of the consumer sampling fragment (`VirtualShadowMap.Sampling`).
inline const FShaderProgramDesc KVsmSamplingFragmentDesc = {
	"VirtualShadowMap.Sampling",
	EShaderStageType::Compute,
	KVsmSamplingFragmentParts,
};

/// @brief The canonical consumer snippet, through the FRAGMENT assembler.
inline const std::string KVsmSamplingGlsl = AssembleShaderFragment(KVsmSamplingFragmentDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc composition of the sampling snippet (oracle of `B2.H3`).
///
/// It keeps the `find`-based splice (`VsmWithBlocks`) ON PURPOSE: that is the code the desc replaced, so the
/// byte-level reconciliation in `Samples/Sandbox` compares the two PATHS and not two spellings of one.
[[nodiscard]] inline std::string VsmBuildSamplingGlslLegacy()
{
	return VsmWithBlocks(KVsmCoreGlsl + KVsmSamplingBodyGlsl, KVsmSamplingBodyBlocks);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) S3 — the page-marking compute pass
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The page-marking kernel's body (`#version` and `KVsmCoreGlsl` are prepended by the accessor).
///
/// Set 0 layout, exactly the Wave 0 slots:
///   - `binding = 0`  : `VsmMarkingParams` (uniform)
///   - `binding = 4`  : `usampler2D` the primary-view Reverse-Z depth as float bits (sampled slot 0)
///   - `binding = 12` : `uint VsmPageFlags[]` (storage slot 0)
///   - `binding = 13` : `uint VsmReceiverMasks[]` (storage slot 1, `4` words per page)
///   - `binding = 14` : `VsmProjection VsmProjections[]` (storage slot 2)
#include "Shaders/KVsmPageMarkingBodyGlsl.glsl.h"

/// @brief The parts of the complete page-marking source, in the exact byte order it compiles in.
///
/// `[Preamble][core][body head][VsmMarkingParams][slice][VsmPageFlags][slice][VsmReceiverMasks][slice]
/// [VsmProjectionBuffer][tail]`: the FOUR declarations land at the positions their `.glsl` markers occupy,
/// which is exactly where the hand-written `layout(...)` sat -- the order is the LIST, never a `find`.
///
/// NOT `constexpr`: part 1 is `KVsmCoreGlsl`, which carries the SMRT cotangent generated from the C++
/// constant (`std::to_string`), so it has no compile-time spelling. See §0.5.
inline const auto KVsmPageMarkingProgramParts = VsmJoinParts(VsmPreambleParts(),
	VsmSourceParts(KVsmCoreGlsl), VsmMarkedParts(KVsmPageMarkingBodyGlsl, KVsmPageMarkingBodyBlocks));

/// @brief THE description of the page-marking compute program (`Id` = the pipeline's DebugName family).
inline const FShaderProgramDesc KVsmPageMarkingProgramDesc = {
	"VirtualShadowMap.PageMarking",
	EShaderStageType::Compute,
	KVsmPageMarkingProgramParts,
};

/// @brief The complete page-marking compute source (`#version` + core + body), through the ONE assembler.
///
/// Its FOUR blocks (`VsmMarkingParams` + the three storage tables) are part of the desc in FILE ORDER, so
/// the generated declarations land where the hand-written ones sat and no caller can splice a fifth.
inline const std::string KVsmPageMarkingGlsl = AssembleShaderProgram(KVsmPageMarkingProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the page-marking source.
///
/// Not a production path: it is the ORACLE of the byte-level reconciliation in
/// `Samples/Sandbox/Private/B2_ShaderProgramDescTests.h` (`B2.E1`), which asserts that
/// `KVsmPageMarkingGlsl` and this function produce the same bytes and the same SHA-256 digest, i.e. that
/// moving the program onto a `FShaderProgramDesc` changed no shader text. Removal criterion: the batch
/// that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together with them.
[[nodiscard]] inline std::string VsmBuildPageMarkingGlslLegacy()
{
	return VsmWithBlocks(std::string(KVsmVersionLine) + KVsmCoreGlsl + KVsmPageMarkingBodyGlsl,
		KVsmPageMarkingBodyBlocks);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) S3 — the physical page raster (the depth write into the pool)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The page-raster vertex stage: a caster vertex transformed into the PAGE's own clip space.
///
/// The pass binds one viewport per page (the page's rectangle inside the physical pool texture) and pushes
/// that page's `WorldToPageClip`, so a single draw covers exactly one page and the raster path needs no
/// page-table lookup at all — the virtual -> physical mapping already happened when the page was allocated.
#include "Shaders/KVsmPageRasterVertexBodyGlsl.glsl.h"

// `#version` is the prologue the C++ owns (plan §0③ `#define prologue + std::to_string` assembly); the
// stage body is the pure `.glsl` above and its ONE push constant is a `BlockDeclaration` part at its
// marker. The assembled string still starts with `#version 450\n` at offset 0.
//
// THIS ONE IS `constexpr`: every part is an embedded literal (the prologue and the body), so the desc is a
// BUILD-time fact -- `CheckShaderProgramDesc` is `static_assert`ed below, which is the strongest form of
// "this program can never emit a second `#version` or splice its push constant twice".
inline constexpr auto KVsmPageRasterVertexProgramParts = VsmJoinParts(VsmPreambleParts(),
	VsmMarkedParts(KVsmPageRasterVertexBodyGlsl, KVsmPageRasterVertexBodyBlocks));

/// @brief THE description of the page-raster VERTEX stage (`VsmRasterPush` is its ONE push constant).
inline constexpr FShaderProgramDesc KVsmPageRasterVertexProgramDesc = {
	"VirtualShadowMap.PageRasterVertex",
	EShaderStageType::Vertex,
	KVsmPageRasterVertexProgramParts,
};

static_assert(CheckShaderProgramDesc(KVsmPageRasterVertexProgramDesc).IsLegal(),
	"`VirtualShadowMap.PageRasterVertex` must satisfy the assembly contract at BUILD time: one `Preamble` "
	"carrying the ONE `#version` line, first, and its push-constant declaration at its position");

inline const std::string KVsmPageRasterVertexGlsl = AssembleShaderProgram(KVsmPageRasterVertexProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the page-raster vertex stage (oracle of `B2.E2`).
[[nodiscard]] inline std::string VsmBuildPageRasterVertexGlslLegacy()
{
	return VsmWithBlocks(std::string(KVsmVersionLine) + KVsmPageRasterVertexBodyGlsl,
		KVsmPageRasterVertexBodyBlocks);
}

/// @brief The page-raster fragment stage: `gl_FragCoord.z` as `floatBitsToUint` into an `R32_UINT` target.
///
/// Why a COLOUR target and a real depth attachment instead of `imageAtomicMax` into a storage image: the
/// `fragmentStoresAndAtomics` device feature is NOT enabled on every profile (the Desktop Vulkan 1.1 track
/// leaves it off), and a fragment shader may not write a storage image at all without it. A depth-tested
/// colour write needs no such feature and is in fact what a production VSM does -- the hardware depth test
/// with `Greater` under Reverse-Z keeps exactly the NEAREST occluder, and the colour target records the
/// winning depth as raw bits for the sampler to read back verbatim.
///
/// So: `R32_UINT` colour attachment + `D32_SFloat` depth attachment, `DepthCompareOp::Greater`, depth write
/// on. The colour target IS the physical pool.
#include "Shaders/KVsmPageRasterFragmentBodyGlsl.glsl.h"

// Same shape as the vertex stage: `#version` prologue in C++, fragment body in the `.glsl` -- and no
// parameter block at all, so its desc is exactly two parts and the whole program is a `constexpr` fact.
inline constexpr auto KVsmPageRasterFragmentProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmPageRasterFragmentBodyGlsl));

/// @brief THE description of the page-raster FRAGMENT stage (no block: it writes `gl_FragCoord.z` only).
inline constexpr FShaderProgramDesc KVsmPageRasterFragmentProgramDesc = {
	"VirtualShadowMap.PageRasterFragment",
	EShaderStageType::Fragment,
	KVsmPageRasterFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KVsmPageRasterFragmentProgramDesc).IsLegal(),
	"`VirtualShadowMap.PageRasterFragment` must satisfy the assembly contract at BUILD time (two parts: the "
	"ONE `Preamble` and the body, which declares nothing)");

inline const std::string KVsmPageRasterFragmentGlsl =
	AssembleShaderProgram(KVsmPageRasterFragmentProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the page-raster fragment stage (oracle of `B2.E3`).
[[nodiscard]] inline std::string VsmBuildPageRasterFragmentGlslLegacy()
{
	return std::string(KVsmVersionLine) + KVsmPageRasterFragmentBodyGlsl;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4b) S3 — the per-PAGE init (the far-plane write that replaces the whole-pool clear)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The per-page init VERTEX stage: one full-viewport triangle, no vertex buffer, no push constant.
///
/// Paired with `KVsmPageRasterFragmentGlsl` (which writes `floatBitsToUint(gl_FragCoord.z)` into the `R32_UInt`
/// pool), one `Draw(3)` inside a page's viewport/scissor writes that page's texels to the far plane. It is the
/// mechanism that lets the pool PERSIST across frames — the whole-pool clear it replaces destroyed every
/// cached page's depth, which is what made the sun shadow depend on the frame budget
/// (`docs/ue_distill/vsm_o6_page_draw_commands.md` §4 states the failure and UE's per-page init).
#include "Shaders/KVsmPageInitVertexBodyGlsl.glsl.h"

inline constexpr auto KVsmPageInitVertexProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmPageInitVertexBodyGlsl));

/// @brief THE description of the per-page init VERTEX stage (`VirtualShadowMap.PageInitVertex`).
inline constexpr FShaderProgramDesc KVsmPageInitVertexProgramDesc = {
	"VirtualShadowMap.PageInitVertex",
	EShaderStageType::Vertex,
	KVsmPageInitVertexProgramParts,
};

static_assert(CheckShaderProgramDesc(KVsmPageInitVertexProgramDesc).IsLegal(),
	"`VirtualShadowMap.PageInitVertex` must satisfy the assembly contract at BUILD time: one `Preamble` "
	"carrying the ONE `#version` line, first, and a body that declares nothing");

/// @brief The complete per-page init vertex source.
inline const std::string KVsmPageInitVertexGlsl = AssembleShaderProgram(KVsmPageInitVertexProgramDesc);

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) S7 — the SMRT evaluation pass (a receiver grid into an R32_SFloat image)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The SMRT evaluation body: one shadow factor per receiver pixel.
///
/// Set 0 layout:
///   - `binding = 0`  : `VsmSmrtParams` (uniform, 288 B)
///   - `binding = 4`  : `usampler2D` the primary-view depth as float bits (sampled slot 0)
///   - `binding = 5`  : `usampler2D` the physical pool (sampled slot 1)
///   - `binding = 6`  : `sampler2D` the primary-view WORLD NORMAL (sampled slot 2)
///   - `binding = 19` : the page table (`KVsmSamplingGlsl`, storage slot 7)
///   - `binding = 20` : `r32f image2D` the shadow-factor output (storage image slot 0)
///
/// The receiver normal is READ PER PIXEL from the G-buffer, never taken as a uniform: a cone whose surface
/// lift uses another pixel's normal is lifted off the wrong plane, and a normal that is uniform for the whole
/// screen makes every sloped surface either acne-ridden or fully lit. This is UE's own arrangement -- the
/// projection code reads the screen-space normal before tracing (`VirtualShadowMapProjection.usf`).
///
/// It is the GPU twin of the CPU `VsmEvaluateSoftShadowFactor`, and it is what the S10 acceptance gate
/// reads back: an occluded pixel must come out dark and an unoccluded one bright.
#include "Shaders/KVsmSmrtEvaluateKernelGlsl.glsl.h"

/// @brief The parts of the complete SMRT evaluation source, in the exact byte order it compiles in.
///
/// `[Preamble][KVsmSamplingGlsl][kernel head][VsmSmrtParams][kernel tail]`. The sampling snippet is ONE
/// `SourceText` part: it is itself a fragment (`KVsmCoreGlsl` + the sampling body, with the page-table
/// block already spliced) AND a runtime string, so it cannot be a nested desc -- the assembler has no
/// sub-program part (see §0.5). The kernel's ONE uniform block IS a `BlockDeclaration` at its marker.
///
/// The core arrives exactly ONCE, inside `KVsmSamplingGlsl`. Prepending it here as well used to be a
/// silent redeclaration that only glslang noticed; the assembler now REFUSES it by identity
/// (`DuplicatedPart`) before a compiler is ever called -- `B2.G5` grades exactly that mutation.
inline const auto KVsmSmrtEvaluateProgramParts =
	VsmJoinParts(VsmPreambleParts(), VsmSourceParts(KVsmSamplingGlsl),
		VsmMarkedParts(KVsmSmrtEvaluateKernelGlsl, KVsmSmrtEvaluateKernelBlocks));

/// @brief THE description of the SMRT evaluation compute program (`#version` + core + sampling + body).
inline const FShaderProgramDesc KVsmSmrtEvaluateProgramDesc = {
	"VirtualShadowMap.SmrtEvaluate",
	EShaderStageType::Compute,
	KVsmSmrtEvaluateProgramParts,
};

inline const std::string KVsmSmrtEvaluateGlsl = AssembleShaderProgram(KVsmSmrtEvaluateProgramDesc);

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of the SMRT evaluation source (oracle of `B2.E4`).
///
/// It keeps the two intermediate strings of the old code (`the sampling snippet + the spliced kernel`,
/// then the version line prepended) so the oracle IS the code the desc replaced, byte for byte.
[[nodiscard]] inline std::string VsmBuildSmrtEvaluateGlslLegacy()
{
	const std::string Body = KVsmSamplingGlsl
		+ VsmWithBlocks(KVsmSmrtEvaluateKernelGlsl, KVsmSmrtEvaluateKernelBlocks);
	return std::string(KVsmVersionLine) + Body;
}

// ── There is no pool-clear SHADER on purpose ────────────────────────────────────────────────────
//
// The pool is an `R32_UINT` COLOUR attachment, so clearing it is `LoadOp::Clear` on a rendering pass — no
// kernel, no storage image, and no dependency on a device feature. `RecordPhysicalPoolClear` records exactly
// that pass, which is also what the raster pass begins with.

// ── The marker-count proofs: a lost or duplicated marker is a BUILD failure ──────────────────────
//
// The marker count of an embedded literal is a COMPILE-TIME fact, so it is pinned here instead of being
// left to the run-time `MAHO_CHECKF` in `VsmSpliceBlockMarkers`: a `.glsl` whose declaration was deleted
// without leaving the marker -- or whose marker was duplicated -- fails the build of every consumer
// (`GPUDriven` included, for the sampling snippet), not the first frame. It is also the number of texts
// each splice consumes, which is what proves the splice can neither run out of markers nor leave one.
static_assert(VsmCountBlockMarkers(KVsmPageMarkingBodyGlsl) == KVsmPageMarkingBodyBlocks.size(),
	"`KVsmPageMarkingBodyGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker per declaration (the "
	"112 B uniform block + the page flags, the receiver masks and the projection table)");
static_assert(VsmCountBlockMarkers(KVsmSamplingBodyGlsl) == KVsmSamplingBodyBlocks.size(),
	"`KVsmSamplingBodyGlsl.glsl` keeps exactly one marker: the page table at `binding 19`, which every "
	"consumer of `KVsmSamplingGlsl` compiles");
static_assert(VsmCountBlockMarkers(KVsmSmrtEvaluateKernelGlsl) == KVsmSmrtEvaluateKernelBlocks.size(),
	"`KVsmSmrtEvaluateKernelGlsl.glsl` keeps exactly one marker: its 288 B uniform block");
static_assert(VsmCountBlockMarkers(KVsmPageRasterVertexBodyGlsl) == KVsmPageRasterVertexBodyBlocks.size(),
	"`KVsmPageRasterVertexBodyGlsl.glsl` keeps exactly one marker: its 64 B push constant");

// ── The `#version` proofs: a body that re-emits a header is a BUILD failure ─────────────────────
//
// The ONE `#version` of every complete source is the `Preamble` part (`KVsmVersionLine`). A `.glsl` that
// carried one too would be the exact defect F2 exists to kill (glslang only accepts the directive as the
// FIRST token of the stage, so the stage would stop compiling with a diagnosis that reads like a shader
// bug), and `CheckShaderProgramDesc` would report `MultipleVersionDirectives` -- but only for a desc it
// can see. These asserts make "every body literal is a fragment" a compile-time fact of the literal
// itself, on the `constexpr` `CountVersionDirectives` counter, in the same place the marker counts are
// pinned. `VsmGpuPageMarkerShaders.h` / `VsmGpuPageWorkItemsShaders.h` /
// `VsmGpuPageAllocatorShaders.h` pin their own literals the same way.
static_assert(CountVersionDirectives(KVsmCoreBodyGlsl) == 0u,
	"`KVsmCoreBodyGlsl.glsl` is a FRAGMENT: the `#version` line belongs to the `Preamble` part of the "
	"program that includes it, never to the shared core");
static_assert(CountVersionDirectives(KVsmSamplingBodyGlsl) == 0u,
	"`KVsmSamplingBodyGlsl.glsl` is a FRAGMENT a consumer prepends its own prologue to (`GPUDriven` does): "
	"a `#version` here would be a second directive in that consumer's program");
static_assert(CountVersionDirectives(KVsmPageMarkingBodyGlsl) == 0u,
	"`KVsmPageMarkingBodyGlsl.glsl` is a body: `KVsmPageMarkingProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KVsmSmrtEvaluateKernelGlsl) == 0u,
	"`KVsmSmrtEvaluateKernelGlsl.glsl` is a body: `KVsmSmrtEvaluateProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KVsmPageRasterVertexBodyGlsl) == 0u,
	"`KVsmPageRasterVertexBodyGlsl.glsl` is a body: `KVsmPageRasterVertexProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KVsmPageRasterFragmentBodyGlsl) == 0u,
	"`KVsmPageRasterFragmentBodyGlsl.glsl` is a body: `KVsmPageRasterFragmentProgramDesc` owns its "
	"`#version`");
static_assert(CountVersionDirectives(KVsmVersionLine) == 1u,
	"the ONE prologue literal must carry exactly one directive -- it IS the `Preamble` of every complete "
	"source of this plugin");

// The two push ranges are the `VkPushConstantRange::size` of the pipelines that push them, and the raster
// one is also the size of the C++ record the module uploads -- pinned HERE because both are numbers this
// public header owns and the module must not re-derive.
static_assert(KVsmRasterPushBlockBytes == 64u,
	"the page-raster push is one `mat4` (64 B): `FVsmRasterPushConstants` is `float[16]`");
static_assert(KVsmMarkingParamsBlockBytes == 112u && KVsmSmrtParamsBlockBytes == 288u,
	"the two PUBLIC uniform blocks must keep the byte sizes their C++ mirrors assert "
	"(`FVsmMarkingUniforms` 112 / `FVsmSmrtUniforms` 288); the marker's 192 B and the build kernel's 16 B "
	"blocks are private and are pinned in `Private/VsmShaderBlocks.h`");

/// @brief The byte size of one `VsmProjection` record, from the ONE `.block` that lays it out.
///
/// 176 B (`mat4` + `mat4` + `uvec4` + `vec4` + `vec4`) is what the host uploads per view and what
/// `VsmProjections[i]` strides in every kernel. Both projection `.block`s (`VsmProjectionBuffer` at
/// `binding 14`, `VsmMarkProjectionTable` at `binding 12`) lay out the SAME record, so this names the
/// public one and `Private/VsmShaderBlocks.h` asserts the other derives the identical number.
inline constexpr std::uint32_t KVsmProjectionStructBytes = KVsmProjectionBufferStructBytes_Projections;

static_assert(KVsmProjectionStructBytes == 176u && KVsmProjectionBufferStride_Projections == 176u,
	"the `VsmProjection` record is 176 B and its array stride is the same 176 B: the host uploads one "
	"record per view and every kernel indexes it at this stride");

} // namespace Maho
