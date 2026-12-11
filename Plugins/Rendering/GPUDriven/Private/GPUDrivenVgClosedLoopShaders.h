/// @file
/// @brief The Wave 2B / W2B.4 GLSL 450 compute kernels: PROGRAMMABLE RASTER (Masked + WPO), the CLUSTER BATCH
///        bidirectional queue (+ the optional SW depth extraction) and the FOUR-PASS SHADING BINNING -- and
///        their `FShaderProgramDesc` DESCRIPTIONS (plan item **F2**,
///        `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`).
///
/// Why these live in their own header instead of `GPUDrivenShaders.h`: the file above is the shipped draw /
/// cull / resolve surface (237 KB of variants whose byte content is pinned by the existing acceptance runs),
/// while everything here is a NEW mechanism that is armed by its own switch and by its own probe. Keeping the
/// two apart means "did this wave touch a shipped variant" is answered by looking at the diff's files.
///
/// ## What the kernels ARE, now that the module no longer appends strings
///
/// Every kernel is a `#version 450` compute stage whose source is ONE `FShaderProgramDesc`: `[Preamble]`
/// (the directive plus the variant's whole `#define` prologue) followed by the body's marker-separated
/// slices and generated block declarations, in byte order. The prologue is what makes ONE body serve several
/// pipelines (`GD_ALPHA_MASK`: Masked vs. opaque; `GD_BIN_PASS` / `GD_BIN_GROUP_SIZE`: the four binning
/// passes) without duplicating the rasteriser -- and it is a part TYPE, never a caller's `append`.
///
/// The SIX compile points of `GPUDrivenVgClosedLoop.cpp` and the NINE variants they compile:
///
/// | compile point                                    | body                                    | variant                            | desc |
/// |---|---|---|---|
/// | `EnsureProgrammableRasterPipelines` (opaque)     | `KProgrammableRasterShaderBody`         | `AlphaMask = Opaque`               | `KProgrammableRasterVariantProgramDesc` |
/// | `EnsureProgrammableRasterPipelines` (MASKED)     | `KProgrammableRasterShaderBody`         | `AlphaMask = Masked`               | `KProgrammableRasterMaskedVariantProgramDesc` |
/// | `EnsureClusterBatchPipelines` (push)             | `KClusterBatchPushShaderBody`           | none                               | `KClusterBatchPushProgramDesc` |
/// | `EnsureClusterBatchPipelines` (trim)             | `KClusterBatchArgsShaderBody`           | none                               | `KClusterBatchArgsProgramDesc` |
/// | `EnsureSwDepthExtractPipeline`                   | `KSwDepthExtractShaderBody`             | none                               | `KSwDepthExtractProgramDesc` |
/// | `EnsureShadingBinPipelines` (pass 0..3)          | `KShadingBinShaderBody`                 | `PassIndex = 0..3`                 | `BuildVgClosedLoopShadingBinProgram` |
///
/// F4b: a variant is `FShaderProgramDesc::Defines`, produced by a `Resolve*Variant` function from a
/// `MakeAxisTable` domain (section 2b) and emitted by the renderer's ONE assembler directly after `#version`.
/// The two `ProgrammableRaster` values and the four binning passes therefore share ONE `constexpr` part table
/// per kernel and differ ONLY in their macro list -- there is no prologue string for a caller to get wrong.
///
/// ## Byte identity (the migration's acceptance criterion)
///
/// `BuildVgClosedLoopShaderLegacy` below is the PRE-F2 assembly kept VERBATIM and marked `DIAGNOSTIC-ONLY`:
/// `#version 450` + the prologue + the body + an in-place `//@MAHO_UBO_BLOCK@` splice that pushes NO extra
/// byte (`Detail::SpliceBlockMarkers` is a pure `Source.replace`). `Samples/Sandbox`'s
/// `B7_GPUDrivenVgClosedLoopTests.h` assembles all nine variants BOTH ways and asserts LENGTH, BYTES and
/// SHA-256 equality, so this refactor is proven to change no shader text at all.
///
/// ## Include order
///
/// This header consumes `FBlockSplice`, the block manifests (`K...Blocks`) and `SpliceBlockMarkers` from
/// `GPUDrivenShaders.h`, so BOTH orders are legal -- the include below makes the dependency a property of
/// THIS header instead of a rule every caller has to remember (`GPUDrivenInternal.h` pulls this header in
/// BEFORE any translation unit has seen `GPUDrivenShaders.h`). A translation unit that wants the two
/// spelled out includes `GPUDrivenShaders.h` FIRST anyway.
///
/// Layout contract (identical to every other kernel in this plugin):
///   uniform `0..3`, sampled `4..11`, storage buffer `12..19`, storage image `20..23`.
#pragma once

#include "GPUDrivenShaders.h"

// F4b: the ENGINE-LEVEL declarative variant framework (`FAxisDesc` / `MakeAxisTable` /
// `MakeAxisUsageTable` / `FVariantDomain` / `EnumerateVariantDomain`), shared by every shader family in the
// engine. Header-only and Runtime-compilable, so this private header declares its two domains next to the
// kernels they describe.
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::GPUDriven::Detail
{

/// @brief The ONE line every kernel here starts with (`#version` must be the stage's first token).
inline constexpr std::string_view KVgClosedLoopVersionLine = "#version 450\n";

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The five kernel bodies (the `.glsl` literals, with their markers still in place)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `GPUDriven.ProgrammableRaster`: WPO displacement + masked alpha clip + the `VisBuffer64` record.
///
/// One invocation per CLUSTER JOB with a sequential triangle loop, which is exactly how
/// `RasterizeProgrammableClusters` (the CPU twin in `<GPUDriven/ProgrammableRaster.h>`) walks the same data:
/// the two therefore produce the same `atomicMax` winners AND the same counter values, so a regression can
/// diff the counters as well as the pixels.
///
/// The prologue the module prepends supplies:
///   `#define GD_ALPHA_MASK 1`  -- the pipeline declares the `R8_UNORM` alpha mask at sampled slot 0.
#include "Shaders/KProgrammableRasterShaderBody.glsl.h"

/// @brief `GPUDriven.ClusterBatch` PUSH: one invocation per visible cluster, appended from ONE of two ends.
///
/// The prologue the module prepends supplies nothing (one pipeline, one pass).
#include "Shaders/KClusterBatchPushShaderBody.glsl.h"

/// @brief `GPUDriven.ClusterBatch` TRIM: ONE thread that runs `CalculateSafeRasterizerArgs`'s collision trim.
#include "Shaders/KClusterBatchArgsShaderBody.glsl.h"

/// @brief `GPUDriven.SwDepthExtract`: copies the packed depth of every record into an `R32_SFloat` target.
///
/// The storage image lives at slot `20` (the first of the `KMaxStorageImageBindings` group), which is the ONLY
/// place this plugin may write an image from a dispatch.
#include "Shaders/KSwDepthExtractShaderBody.glsl.h"

/// @brief The four-pass shading binning, ONE body selected by `#define GD_BIN_PASS` (COUNT..VALIDATE).
///
/// The prologue the module prepends supplies:
///   `#define GD_BIN_PASS 0..3`       -- which pass this pipeline is;
///   `#define GD_BIN_GROUP_SIZE 64|256` -- COUNT / SCATTER walk quads or pixels at 64; RESERVE / VALIDATE run
///                                        ONE 256-thread workgroup so the prefix sum is deterministic (and
///                                        therefore byte-comparable with the CPU twin).
///
/// The prologue must be emitted BEFORE this body but AFTER `#version 450`, which is why the body starts with
/// a `layout` rather than the version directive.
#include "Shaders/KShadingBinShaderBody.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The generated parameter blocks, IN MARKER ORDER (one table per body)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the SAME declarations the pre-F2 `SpliceBlockMarkers` spliced, in the SAME order, expressed as
// `BlockDeclaration` parts so the assembler can emit them at their POSITION in the list instead of finding
// a marker in a string. A storage block bakes a LITERAL `binding` into its generated text and a push
// constant names none at all, so every part below carries an EMPTY `Binding` -- which is why the assembler
// emits no `#undef` / `#define GD_UBO_BINDING` line for any of them, byte for byte like the old splice.

/// @brief `KProgrammableRasterShaderBody`'s 3 declarations: the 64-bit target (`binding 15`), the counter
///        block (`binding 16`) and the 80 B push range `RasterPush`.
inline constexpr std::array<FShaderProgramPart, 3u> KProgrammableRasterProgramBlockParts = { {
	Maho::BlockPart(KVisBuffer64BlockGlsl),
	Maho::BlockPart(KRasterCountersBlockGlsl),
	Maho::BlockPart(KRasterPushBlockGlsl),
} };

/// @brief `KClusterBatchPushShaderBody`'s 2 declarations: the bidirectional batch buffer and its push range.
inline constexpr std::array<FShaderProgramPart, 2u> KClusterBatchPushProgramBlockParts = { {
	Maho::BlockPart(KClusterBatchPushBufferBlockGlsl),
	Maho::BlockPart(KClusterBatchPushBlockGlsl),
} };

/// @brief `KClusterBatchArgsShaderBody`'s 2 declarations: the batch buffer (read back) and its push range.
inline constexpr std::array<FShaderProgramPart, 2u> KClusterBatchArgsProgramBlockParts = { {
	Maho::BlockPart(KClusterBatchArgsBufferBlockGlsl),
	Maho::BlockPart(KClusterBatchArgsPushBlockGlsl),
} };

/// @brief `KSwDepthExtractShaderBody`'s 2 declarations: the READ-ONLY `VisBuffer64` (slot 0) and the push
///        range.
inline constexpr std::array<FShaderProgramPart, 2u> KSwDepthExtractProgramBlockParts = { {
	Maho::BlockPart(KVisBuffer64RoBlockGlsl),
	Maho::BlockPart(KSwDepthPushBlockGlsl),
} };

/// @brief `KShadingBinShaderBody`'s 5 declarations: the four Set 0 storage blocks and the push range.
inline constexpr std::array<FShaderProgramPart, 5u> KShadingBinProgramBlockParts = { {
	Maho::BlockPart(KShadingBinsBlockGlsl),
	Maho::BlockPart(KShadingBinArgsBlockGlsl),
	Maho::BlockPart(KCompactElementsBlockGlsl),
	Maho::BlockPart(KBinCountersBlockGlsl),
	Maho::BlockPart(KShadeBinPushBlockGlsl),
} };

// A `.glsl` whose declaration was deleted without leaving a marker (or whose marker was duplicated) fails the
// build of every consumer, not the first frame that needs the pipeline: the marker count is a COMPILE-TIME
// property of the embedded literal, pinned against the part table it is spliced from. The counter is the
// SHARED one (`Render/ShaderProgramDesc.h`), so the marker token has one spelling codebase-wide.
static_assert(Maho::CountShaderBlockMarkers(KProgrammableRasterShaderBody)
		== KProgrammableRasterProgramBlockParts.size(),
	"`KProgrammableRasterShaderBody` declares EXACTLY three generated blocks (the 64-bit visibility target, "
	"the counter block and the push range), so it must carry EXACTLY three '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KClusterBatchPushShaderBody)
		== KClusterBatchPushProgramBlockParts.size(),
	"`KClusterBatchPushShaderBody` declares EXACTLY two generated blocks (the batch buffer and the push "
	"range), so it must carry EXACTLY two '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KClusterBatchArgsShaderBody)
		== KClusterBatchArgsProgramBlockParts.size(),
	"`KClusterBatchArgsShaderBody` declares EXACTLY two generated blocks (the batch buffer and the push "
	"range), so it must carry EXACTLY two '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KSwDepthExtractShaderBody)
		== KSwDepthExtractProgramBlockParts.size(),
	"`KSwDepthExtractShaderBody` declares EXACTLY two generated blocks (the read-only visibility buffer and "
	"the push range), so it must carry EXACTLY two '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KShadingBinShaderBody) == KShadingBinProgramBlockParts.size(),
	"`KShadingBinShaderBody` declares EXACTLY five generated blocks (bins, bin args, compact elements, "
	"counters, push range), so it must carry EXACTLY five '//@MAHO_UBO_BLOCK@' markers");

// The bodies are FRAGMENTS, not stages: `#version` belongs to the `Preamble` part this header supplies, and a
// body that grew a directive of its own would put one in the MIDDLE of the stage.
static_assert(Maho::CountVersionDirectives(KProgrammableRasterShaderBody) == 0u
		&& Maho::CountVersionDirectives(KClusterBatchPushShaderBody) == 0u
		&& Maho::CountVersionDirectives(KClusterBatchArgsShaderBody) == 0u
		&& Maho::CountVersionDirectives(KSwDepthExtractShaderBody) == 0u
		&& Maho::CountVersionDirectives(KShadingBinShaderBody) == 0u,
	"not one of the five bodies carries a `#version` line: the directive is the Preamble's, and glslang only "
	"accepts it as the stage's first token");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// ── F4b — the TWO declarative variant domains of this file ────────────────────────────────────────
//
// Two of the five kernels have a compile-time switch, so this header declares exactly two domains. Each is
// declared ONCE and read by three consumers: the resolver below (which produces the program's `#define`s), the
// production builders, and `Samples/Sandbox/Private/M2_OtherVariantsTests.h`, which enumerates the domain and
// proves every legal combination compiles, is byte-identical to its pre-migration oracle and is single-axis
// sensitive (G5b). The other three kernels have no switch at all and therefore no domain.
//
// Before F4b both selectors reached glslang as TEXT spliced into a `Preamble` string. They are now
// `FShaderProgramDesc::Defines`, emitted by the ONE assembler directly after `#version`, so no caller builds
// a `#define` line and the directive can never be re-emitted.

/// @brief `ProgrammableRaster`'s ONE axis value: whether the pipeline declares the `R8_UNORM` alpha mask.
enum class EVgRasterAlphaMaskType : std::uint32_t
{
	/// @brief No alpha mask: every triangle is opaque and `#ifdef GD_ALPHA_MASK` is not taken.
	Opaque = 0,
	/// @brief The pipeline declares the alpha mask at sampled slot 0 and the body clips against it.
	Masked = 1,
};

/// @brief `ProgrammableRaster`'s axis table: ONE axis (`AlphaMask`, 2 values).
///
/// `bInterface == true`: the MASKED variant declares ONE MORE sampled texture (`SampledTextureBindingCount`
/// 0 -> 1), so the axis changes the descriptor-set shape as well as the code.
inline constexpr std::array<FAxisDesc, 1u> KProgrammableRasterAxes = MakeAxisTable(
	std::array<FAxisDesc, 1u>{ {
		{ 0u, "AlphaMask", 2u, true },
	} });

/// @brief What `GPUDriven.ProgrammableRaster` does with `AlphaMask`: it reads it.
inline constexpr std::array<FAxisUsageEntry, 1u> KProgrammableRasterAxisUsage =
	MakeAxisUsageTable<1u>(std::array<FAxisUsageEntry, 1u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The `ProgrammableRaster` domain: one axis, two combinations, both `Legal`.
inline constexpr FVariantDomain KProgrammableRasterVariantDomain = {
	"GPUDriven.VgClosedLoop.ProgrammableRaster",
	KProgrammableRasterAxes,
	nullptr,
	2u,
};

/// @brief `ShadingBin`'s ONE axis: which of the four passes this pipeline is (`GD_BIN_PASS`).
///
/// The value IS the pass index -- `0` COUNT, `1` RESERVE, `2` SCATTER, `3` VALIDATE -- because the body's
/// `#if` chain and the CPU twin (`RunFourPassShadingBinning`) both key on that number. Spelling the axis as a
/// value (instead of four `bool`s) is what lets the workgroup width stay DERIVED from it
/// (`VgClosedLoopShadingBinGroupSize`).
enum class EVgShadingBinPassType : std::uint32_t
{
	Count    = 0,
	Reserve  = 1,
	Scatter  = 2,
	Validate = 3,
};

/// @brief `ShadingBin`'s axis table: ONE axis (`PassIndex`, 4 values).
///
/// `bInterface == false`: all four passes declare the SAME five Set 0 storage blocks and the same push range,
/// so the axis changes the code (and the workgroup width the code declares) but not the binding-set shape.
inline constexpr std::array<FAxisDesc, 1u> KShadingBinAxes = MakeAxisTable(
	std::array<FAxisDesc, 1u>{ {
		{ 0u, "PassIndex", 4u, false },
	} });

/// @brief What `GPUDriven.ShadingBin` does with `PassIndex`: it reads it.
inline constexpr std::array<FAxisUsageEntry, 1u> KShadingBinAxisUsage =
	MakeAxisUsageTable<1u>(std::array<FAxisUsageEntry, 1u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The `ShadingBin` domain: one axis, four combinations, all four `Legal`.
inline constexpr FVariantDomain KShadingBinVariantDomain = {
	"GPUDriven.VgClosedLoop.ShadingBin",
	KShadingBinAxes,
	nullptr,
	4u,
};

static_assert(IsAxisTableValid(KProgrammableRasterAxes) && IsAxisTableValid(KShadingBinAxes),
	"both axis tables must be `MakeAxisTable`-valid: indices 0..N-1, a value count, a unique name");
static_assert(IsAxisUsageTableValid(KProgrammableRasterAxisUsage, 1u)
		&& IsAxisUsageTableValid(KShadingBinAxisUsage, 1u),
	"each usage table must name EVERY axis exactly once (G4: a new axis cannot be forgotten)");
static_assert(IsAxisConsumed(KProgrammableRasterAxisUsage, 0u) && IsAxisConsumed(KShadingBinAxisUsage, 0u),
	"the one axis of each of these two kernels IS its variant: both types READ it");
static_assert(GetVariantDomainSize(KProgrammableRasterAxes)
		== KProgrammableRasterVariantDomain.MaxCandidates
	&& GetVariantDomainSize(KShadingBinAxes) == KShadingBinVariantDomain.MaxCandidates,
	"the declared upper bounds must be the domains' real sizes, or a coverage test would grade a phantom");

/// @brief The verdict + the `#define`s of ONE `ProgrammableRaster` variant.
struct FVgRasterVariantResolution
{
	/// @brief `Legal` for both values: both variants ship.
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Empty when `Legality == Legal`.
	std::string_view Reason{};

	/// @brief The macros of this variant, in EMISSION order (the OPAQUE variant emits none).
	std::array<FShaderDefine, 1u> Defines{};

	/// @brief How many entries of `Defines` are live (`0` for OPAQUE -- the body compiles with no switch).
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief THE `ProgrammableRaster` resolver: `GD_ALPHA_MASK` only when the mask is declared.
///
/// The two results reproduce the pre-migration prologues byte for byte: OPAQUE emitted NOTHING after
/// `#version 450\n`, MASKED emitted `#define GD_ALPHA_MASK 1\n`.
[[nodiscard]] constexpr FVgRasterVariantResolution ResolveProgrammableRasterVariant(
	EVgRasterAlphaMaskType AlphaMask) noexcept
{
	FVgRasterVariantResolution Resolution{};
	if (AlphaMask == EVgRasterAlphaMaskType::Masked)
	{
		Resolution.Defines[0] = FShaderDefine{ "GD_ALPHA_MASK", "1" };
		Resolution.DefineCount = 1u;
	}
	return Resolution;
}

/// @brief The workgroup width of ONE binning pass.
///
/// RESERVE (1) and VALIDATE (3) run ONE 256-thread workgroup so their prefix sum is deterministic (and
/// therefore byte-comparable with `RunFourPassShadingBinning`, the CPU twin); COUNT (0) walks one 2x2 quad
/// per thread and SCATTER (2) one pixel per thread, both at 64.
///
/// This is the ONE definition of the rule: the pipeline loop reads it, the resolver below writes it into the
/// kernel's `Defines`, and `Samples/Sandbox` reconciles the assembled bytes against it.
[[nodiscard]] constexpr std::uint32_t VgClosedLoopShadingBinGroupSize(std::uint32_t Pass) noexcept
{
	return ((Pass == 1u) || (Pass == 3u)) ? 256u : 64u;
}

/// @brief The verdict + the `#define`s of ONE `ShadingBin` pass.
struct FVgShadingBinVariantResolution
{
	/// @brief `Legal` for the four declared passes; `IllegalByDesign` outside them (see below).
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Why a combination is refused (empty when `Legal`).
	std::string_view Reason{};

	/// @brief `GD_BIN_PASS` then `GD_BIN_GROUP_SIZE`, in that order -- the pre-migration prologue's order.
	std::array<FShaderDefine, 2u> Defines{};

	/// @brief How many entries of `Defines` are live.
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief The DECIMAL TEXT of each pass index -- the `GD_BIN_PASS` replacement token.
///
/// A table rather than `std::to_string`, because the resolver is `constexpr`: the token must alias `static`
/// storage for the desc's `Defines` to outlive the call. The four entries are `static_assert`ed to be the
/// decimal spelling of `EVgShadingBinPassType` below, so a renumbered axis cannot silently emit a wrong pass.
inline constexpr std::array<std::string_view, 4u> KVgShadingBinPassTokens = { {
	"0", "1", "2", "3",
} };

/// @brief THE `ShadingBin` resolver: `GD_BIN_PASS` and `GD_BIN_GROUP_SIZE` for ONE pass.
///
/// The group width is DERIVED from `VgClosedLoopShadingBinGroupSize` -- the ONE definition of "RESERVE and
/// VALIDATE run ONE 256-thread workgroup so their prefix sum is deterministic" -- so the kernel, the pipeline
/// loop and this resolver cannot disagree about it.
///
/// A pass index outside `0..3` is `IllegalByDesign` with an empty `Defines` list: the domain has exactly four
/// members, and a fifth would compile a kernel whose `#if` chain has no branch (i.e. no `main`), which is a
/// build-the-wrong-program defect rather than a variant.
[[nodiscard]] constexpr FVgShadingBinVariantResolution ResolveVgShadingBinVariant(
	std::uint32_t PassIndex) noexcept
{
	FVgShadingBinVariantResolution Resolution{};
	if (PassIndex >= KVgShadingBinPassTokens.size())
	{
		Resolution.Legality = EVariantLegalityType::IllegalByDesign;
		Resolution.Reason   = "the shading-bin domain is the four passes COUNT..VALIDATE (0..3)";
		return Resolution;
	}
	Resolution.Defines[0] = FShaderDefine{ "GD_BIN_PASS", KVgShadingBinPassTokens[PassIndex] };
	Resolution.Defines[1] = FShaderDefine{ "GD_BIN_GROUP_SIZE",
		(VgClosedLoopShadingBinGroupSize(PassIndex) == 256u) ? std::string_view{ "256" }
															 : std::string_view{ "64" } };
	Resolution.DefineCount = 2u;
	return Resolution;
}

// The axis' declared enumeration and the token table are ONE fact: a renumbered value that left the table
// behind would emit a `GD_BIN_PASS` that selects a different pass of the SAME body.
static_assert(static_cast<std::uint32_t>(EVgShadingBinPassType::Count) == 0u
		&& static_cast<std::uint32_t>(EVgShadingBinPassType::Reserve) == 1u
		&& static_cast<std::uint32_t>(EVgShadingBinPassType::Scatter) == 2u
		&& static_cast<std::uint32_t>(EVgShadingBinPassType::Validate) == 3u,
	"the pass axis values are the pass INDEX arithmetic `GroupCounts[Pass]` and the body's `#if` chain use");
static_assert(KVgShadingBinPassTokens[0u] == "0" && KVgShadingBinPassTokens[1u] == "1"
		&& KVgShadingBinPassTokens[2u] == "2" && KVgShadingBinPassTokens[3u] == "3",
	"the token table must be the decimal spelling of the pass axis, in axis order");
static_assert(ResolveVgShadingBinVariant(4u).Legality == EVariantLegalityType::IllegalByDesign
		&& ResolveVgShadingBinVariant(4u).GetDefines().empty(),
	"a pass index outside the domain must be refused by DESIGN, with no macro list (G5a: the verdict is data)");

// 3) **DIAGNOSTIC-ONLY** — the PRE-F4b static descriptions (the acceptance suites' pins)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These six `constexpr` descs are the F2 shape of the nine variants, BEFORE the selectors became
// `FShaderProgramDesc::Defines`: the MASKED and the binning prologues still carry their `#define`s as
// `Preamble` TEXT here. They are kept VERBATIM because
// `Samples/Sandbox/Private/B7_GPUDrivenVgClosedLoopTests.h` asserts their part counts, their `Preamble`
// literals and that their `Defines` list is EMPTY, and because the byte oracle
// (`BuildVgClosedLoopShaderLegacy`) is driven from the same manifests.
//
// The PRODUCTION path is section 4 (`KProgrammableRasterVariantProgramDesc` /
// `KProgrammableRasterMaskedVariantProgramDesc` / `BuildVgClosedLoopShadingBinProgram`): the same parts, with
// the variant as `Defines`. The two assemble to identical bytes -- that equality is the migration's
// acceptance criterion, asserted by `Samples/Sandbox/Private/M2_OtherVariantsTests.h`.
//
// REMOVAL CRITERION: the batch that updates B7's "`Defines` is reserved" assertions (the class of assertion
// plan §M2-Step 0 already retired in `B2_ShaderProgramDescTests.h`) deletes this section together with
// `KProgrammableRasterMaskedPreamble` / `KShadingBinPass0Preamble`.
//
// Every one of them is `[Preamble][slice0][BLOCK 0]..[BLOCK n-1][tail]`: the preamble owns the directive and
// the variant's defines, and `bFirstSliceIsPreamble = false` on purpose -- a body slice is NOT a prologue.

/// @brief The parts of `GPUDriven.ProgrammableRaster` (opaque): 8 -- `[Preamble][7 body/block parts]`.
inline constexpr auto KProgrammableRasterProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KProgrammableRasterShaderBody, KProgrammableRasterProgramBlockParts, false));

/// @brief THE description of `GPUDriven.ProgrammableRaster` (the opaque variant; `Desc.DebugName` matches).
inline constexpr FShaderProgramDesc KProgrammableRasterProgramDesc = {
	"GPUDriven.ProgrammableRaster",
	EShaderStageType::Compute,
	KProgrammableRasterProgramParts,
};

/// @brief The `Preamble` of the MASKED variant: the directive, then the define the body's `#ifdef` reads.
///
/// It is a single `Preamble` part on purpose: `#version` must be the program's FIRST token, so the define
/// cannot be a part of its own, and the body's `#ifdef GD_ALPHA_MASK` block has to sit BELOW both.
inline constexpr std::string_view KProgrammableRasterMaskedPreamble =
	"#version 450\n#define GD_ALPHA_MASK 1\n";

/// @brief The parts of `GPUDriven.ProgrammableRaster.Masked`: the SAME body and blocks, one define more.
inline constexpr auto KProgrammableRasterMaskedProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KProgrammableRasterMaskedPreamble),
	Maho::MakeMarkedProgramParts(KProgrammableRasterShaderBody, KProgrammableRasterProgramBlockParts, false));

/// @brief THE description of `GPUDriven.ProgrammableRaster.Masked` (sampled slot 0 == the alpha mask).
inline constexpr FShaderProgramDesc KProgrammableRasterMaskedProgramDesc = {
	"GPUDriven.ProgrammableRaster.Masked",
	EShaderStageType::Compute,
	KProgrammableRasterMaskedProgramParts,
};

/// @brief The parts of `GPUDriven.ClusterBatch` (the PUSH pass): 6.
inline constexpr auto KClusterBatchPushProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KClusterBatchPushShaderBody, KClusterBatchPushProgramBlockParts, false));

/// @brief THE description of `GPUDriven.ClusterBatch` (one invocation per visible cluster).
inline constexpr FShaderProgramDesc KClusterBatchPushProgramDesc = {
	"GPUDriven.ClusterBatch",
	EShaderStageType::Compute,
	KClusterBatchPushProgramParts,
};

/// @brief The parts of `GPUDriven.ClusterBatch.Args` (the TRIM pass): 6.
inline constexpr auto KClusterBatchArgsProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KClusterBatchArgsShaderBody, KClusterBatchArgsProgramBlockParts, false));

/// @brief THE description of `GPUDriven.ClusterBatch.Args` (ONE thread, the collision trim).
inline constexpr FShaderProgramDesc KClusterBatchArgsProgramDesc = {
	"GPUDriven.ClusterBatch.Args",
	EShaderStageType::Compute,
	KClusterBatchArgsProgramParts,
};

/// @brief The parts of `GPUDriven.SwDepthExtract`: 6.
inline constexpr auto KSwDepthExtractProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KSwDepthExtractShaderBody, KSwDepthExtractProgramBlockParts, false));

/// @brief THE description of `GPUDriven.SwDepthExtract` (one invocation per pixel, one `R32_SFloat` store).
inline constexpr FShaderProgramDesc KSwDepthExtractProgramDesc = {
	"GPUDriven.SwDepthExtract",
	EShaderStageType::Compute,
	KSwDepthExtractProgramParts,
};

/// @brief The `Preamble` of `GPUDriven.ShadingBin` PASS 0 -- the one variant whose prologue is a literal.
///
/// Passes 1..3 carry a different number in the same two defines, so their prologues are built at RUN time
/// (see section 4); pass 0 is spelled out here so the desc shape of the binning kernel is still a BUILD-time
/// fact, and `Samples/Sandbox` asserts that the run-time builder's pass-0 bytes ARE this desc's bytes.
inline constexpr std::string_view KShadingBinPass0Preamble =
	"#version 450\n#define GD_BIN_PASS 0\n#define GD_BIN_GROUP_SIZE 64\n";

/// @brief The parts of `GPUDriven.ShadingBin` PASS 0: 12 -- `[Preamble][11 body/block parts]`.
inline constexpr auto KShadingBinPass0ProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KShadingBinPass0Preamble),
	Maho::MakeMarkedProgramParts(KShadingBinShaderBody, KShadingBinProgramBlockParts, false));

/// @brief THE description of `GPUDriven.ShadingBin` (the four-pass binning kernel).
inline constexpr FShaderProgramDesc KShadingBinPass0ProgramDesc = {
	"GPUDriven.ShadingBin",
	EShaderStageType::Compute,
	KShadingBinPass0ProgramParts,
};

// The BUILD-time proof of every STATIC desc: one `Preamble` carrying the ONE `#version` (first), every
// declaration at its part position, no text twice, no `Binding` on a non-block part.
static_assert(Maho::CheckShaderProgramDesc(KProgrammableRasterProgramDesc).IsLegal(),
	"`GPUDriven.ProgrammableRaster` must satisfy the F2 assembly contract at BUILD time");
static_assert(Maho::CheckShaderProgramDesc(KProgrammableRasterMaskedProgramDesc).IsLegal(),
	"`GPUDriven.ProgrammableRaster.Masked` must satisfy the F2 assembly contract at BUILD time");
static_assert(Maho::CheckShaderProgramDesc(KClusterBatchPushProgramDesc).IsLegal(),
	"`GPUDriven.ClusterBatch` must satisfy the F2 assembly contract at BUILD time");
static_assert(Maho::CheckShaderProgramDesc(KClusterBatchArgsProgramDesc).IsLegal(),
	"`GPUDriven.ClusterBatch.Args` must satisfy the F2 assembly contract at BUILD time");
static_assert(Maho::CheckShaderProgramDesc(KSwDepthExtractProgramDesc).IsLegal(),
	"`GPUDriven.SwDepthExtract` must satisfy the F2 assembly contract at BUILD time");
static_assert(Maho::CheckShaderProgramDesc(KShadingBinPass0ProgramDesc).IsLegal(),
	"`GPUDriven.ShadingBin` must satisfy the F2 assembly contract at BUILD time");

// The part COUNT is the shape of the assembly, so it is pinned to the marker count: the preamble, one
// `[slice][block]` pair per declaration, then the tail.
static_assert(KProgrammableRasterProgramParts.size() == 2u * KProgrammableRasterProgramBlockParts.size() + 2u,
	"`GPUDriven.ProgrammableRaster` is [Preamble] + 2 * 3 block slices + [tail] == 8 parts");
static_assert(KProgrammableRasterMaskedProgramParts.size() == KProgrammableRasterProgramParts.size(),
	"the MASKED variant is the SAME body behind one more define: it must have the same part count");
static_assert(KClusterBatchPushProgramParts.size() == 2u * KClusterBatchPushProgramBlockParts.size() + 2u,
	"`GPUDriven.ClusterBatch` is [Preamble] + 2 * 2 block slices + [tail] == 6 parts");
static_assert(KClusterBatchArgsProgramParts.size() == 2u * KClusterBatchArgsProgramBlockParts.size() + 2u,
	"`GPUDriven.ClusterBatch.Args` is [Preamble] + 2 * 2 block slices + [tail] == 6 parts");
static_assert(KSwDepthExtractProgramParts.size() == 2u * KSwDepthExtractProgramBlockParts.size() + 2u,
	"`GPUDriven.SwDepthExtract` is [Preamble] + 2 * 2 block slices + [tail] == 6 parts");
static_assert(KShadingBinPass0ProgramParts.size() == 2u * KShadingBinProgramBlockParts.size() + 2u,
	"`GPUDriven.ShadingBin` is [Preamble] + 2 * 5 block slices + [tail] == 12 parts");

// The prologues' own shape: exactly ONE directive each, on their FIRST line, and the variant define AFTER it.
static_assert(Maho::FirstLineOf(KVgClosedLoopVersionLine) == "#version 450"
		&& Maho::CountVersionDirectives(KVgClosedLoopVersionLine) == 1u
		&& Maho::FirstLineOf(KProgrammableRasterMaskedPreamble) == "#version 450"
		&& Maho::CountVersionDirectives(KProgrammableRasterMaskedPreamble) == 1u
		&& Maho::FirstLineOf(KShadingBinPass0Preamble) == "#version 450"
		&& Maho::CountVersionDirectives(KShadingBinPass0Preamble) == 1u,
	"every `Preamble` this header declares carries exactly ONE `#version 450`, and it is its first line");
static_assert(KProgrammableRasterMaskedPreamble.size() > KVgClosedLoopVersionLine.size()
		&& KProgrammableRasterMaskedPreamble.substr(KVgClosedLoopVersionLine.size())
			== "#define GD_ALPHA_MASK 1\n",
	"the MASKED prologue is the version line followed by the ONE define the body's `#ifdef` reads");
static_assert(KShadingBinPass0Preamble.substr(KVgClosedLoopVersionLine.size())
		== "#define GD_BIN_PASS 0\n#define GD_BIN_GROUP_SIZE 64\n",
	"the binning prologue's two defines follow the version line in the order the pre-F2 builder wrote them");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The PRODUCTION builders: ONE part table per kernel, the resolver's `Defines` per variant
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `[Preamble "#version 450\n"][the body's parts]` is the SAME table for every value of a kernel's axis: the
// switch is `FShaderProgramDesc::Defines`. Nothing here builds a `#define` line, and nothing here can re-emit
// the directive -- both are the assembler's job (`Render/ShaderProgramDesc.h`).

/// @brief The name every shading-bin variant reports (the pipeline's `DebugName` matches).
inline constexpr std::string_view KShadingBinProgramId = "GPUDriven.ShadingBin";

/// @brief The two `#define`s of ONE binning pass -- WITHOUT the `#version` line.
///
/// DERIVED from `ResolveVgShadingBinVariant`, never hand-written: this is the TEXT spelling of the same
/// `Defines` list the assembler emits, which is what keeps the `DIAGNOSTIC-ONLY` oracle (whose signature is
/// "prologue text") and the production desc (whose variant is `Defines`) ONE fact instead of two that can
/// drift. The directive never appears here: it belongs to the `Preamble` part the desc owns.
[[nodiscard]] inline std::string MakeVgClosedLoopShadingBinPrologue(std::uint32_t Pass)
{
	const FVgShadingBinVariantResolution Resolution = ResolveVgShadingBinVariant(Pass);
	std::string Prologue;
	Prologue.reserve(80u);
	for (const FShaderDefine& Define : Resolution.GetDefines())
	{
		Prologue.append("#define ");
		Prologue.append(Define.Name);
		if (!Define.Value.empty())
		{
			Prologue.push_back(' ');
			Prologue.append(Define.Value);
		}
		Prologue.push_back('\n');
	}
	return Prologue;
}

/// @brief `ProgrammableRaster`'s parts, shared by BOTH values of `AlphaMask` (8).
inline constexpr auto KProgrammableRasterVariantProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KProgrammableRasterShaderBody, KProgrammableRasterProgramBlockParts, false));

/// @brief The two `ProgrammableRaster` resolutions, pinned at BUILD time (the resolver is `constexpr`).
inline constexpr FVgRasterVariantResolution KProgrammableRasterOpaqueResolution =
	ResolveProgrammableRasterVariant(EVgRasterAlphaMaskType::Opaque);
inline constexpr FVgRasterVariantResolution KProgrammableRasterMaskedResolution =
	ResolveProgrammableRasterVariant(EVgRasterAlphaMaskType::Masked);

/// @brief THE production description of the OPAQUE `GPUDriven.ProgrammableRaster` (no macro at all).
inline constexpr FShaderProgramDesc KProgrammableRasterVariantProgramDesc = {
	"GPUDriven.ProgrammableRaster",
	EShaderStageType::Compute,
	KProgrammableRasterVariantProgramParts,
	KProgrammableRasterOpaqueResolution.GetDefines(),
};

/// @brief THE production description of `GPUDriven.ProgrammableRaster.Masked` (`GD_ALPHA_MASK 1`).
inline constexpr FShaderProgramDesc KProgrammableRasterMaskedVariantProgramDesc = {
	"GPUDriven.ProgrammableRaster.Masked",
	EShaderStageType::Compute,
	KProgrammableRasterVariantProgramParts,
	KProgrammableRasterMaskedResolution.GetDefines(),
};

static_assert(Maho::CheckShaderProgramDesc(KProgrammableRasterVariantProgramDesc).IsLegal()
		&& Maho::CheckShaderProgramDesc(KProgrammableRasterMaskedVariantProgramDesc).IsLegal(),
	"both `ProgrammableRaster` productions must satisfy the assembly contract at BUILD time");
static_assert(KProgrammableRasterVariantProgramParts.size()
		== KProgrammableRasterProgramParts.size(),
	"the production table is the pre-migration table with a directive-only `Preamble`: the part COUNT must "
	"not change, or the body would be sliced differently");
static_assert(KProgrammableRasterOpaqueResolution.GetDefines().empty()
		&& KProgrammableRasterMaskedResolution.GetDefines().size() == 1u,
	"OPAQUE emits no macro (the pre-migration prologue was the directive alone); MASKED emits `GD_ALPHA_MASK`");
static_assert(FirstLineOf(KProgrammableRasterVariantProgramParts[0u].Text) == "#version 450"
		&& CountVersionDirectives(KProgrammableRasterVariantProgramParts[0u].Text) == 1u,
	"the production `Preamble` IS the ONE directive: the variant is a `Defines` entry, never prologue text");

/// @brief Assembles ONE value of the `AlphaMask` axis through the renderer's ONE assembler.
///
/// The module's ONLY production path for the two raster variants: the axis selects a `Defines` list, not a
/// hand-built prologue, so a masked stage cannot compile without `GD_ALPHA_MASK` (and an opaque one cannot
/// acquire it by accident).
[[nodiscard]] inline std::string BuildProgrammableRasterShaderSource(bool bMasked)
{
	return Maho::AssembleShaderProgram(
		bMasked ? KProgrammableRasterMaskedVariantProgramDesc : KProgrammableRasterVariantProgramDesc);
}

/// @brief `ShadingBin`'s parts, shared by ALL FOUR passes (12).
inline constexpr auto KShadingBinVariantProgramParts = Maho::JoinProgramParts(
	Maho::MakePreambleParts(KVgClosedLoopVersionLine),
	Maho::MakeMarkedProgramParts(KShadingBinShaderBody, KShadingBinProgramBlockParts, false));

/// @brief The four passes' resolutions, pinned at BUILD time (one entry per axis value, in axis order).
inline constexpr std::array<FVgShadingBinVariantResolution, 4u> KVgShadingBinVariantResolutions = { {
	ResolveVgShadingBinVariant(static_cast<std::uint32_t>(EVgShadingBinPassType::Count)),
	ResolveVgShadingBinVariant(static_cast<std::uint32_t>(EVgShadingBinPassType::Reserve)),
	ResolveVgShadingBinVariant(static_cast<std::uint32_t>(EVgShadingBinPassType::Scatter)),
	ResolveVgShadingBinVariant(static_cast<std::uint32_t>(EVgShadingBinPassType::Validate)),
} };

static_assert(KShadingBinVariantProgramParts.size() == KShadingBinPass0ProgramParts.size(),
	"the production table is the pre-migration table with a directive-only `Preamble`: the part COUNT must "
	"not change, or the body would be sliced differently");
static_assert(KVgShadingBinVariantResolutions[0u].Legality == EVariantLegalityType::Legal
		&& KVgShadingBinVariantResolutions[1u].Legality == EVariantLegalityType::Legal
		&& KVgShadingBinVariantResolutions[2u].Legality == EVariantLegalityType::Legal
		&& KVgShadingBinVariantResolutions[3u].Legality == EVariantLegalityType::Legal,
	"all four passes ship, so no combination of this domain is illegal");

/// @brief Assembles ONE of the four `GPUDriven.ShadingBin` passes (`0` COUNT..`3` VALIDATE).
///
/// The pass number is the AXIS VALUE (`EVgShadingBinPassType`), the resolver turns it into
/// `GD_BIN_PASS` / `GD_BIN_GROUP_SIZE`, and the assembler emits them directly after `#version` -- so the
/// prologue text is never concatenated by a caller (the `DIAGNOSTIC-ONLY` oracle below is the only place
/// that still spells it, and it spells it from the SAME resolver).
///
/// A pass index outside `0..3` resolves to `IllegalByDesign` with NO macros: the stage then fails to compile
/// (the body's `#if` chain has no branch for it), which is the loud failure a fifth pass deserves.
[[nodiscard]] inline std::string BuildVgClosedLoopShadingBinProgram(std::uint32_t Pass)
{
	const FVgShadingBinVariantResolution Resolution = ResolveVgShadingBinVariant(Pass);
	const FShaderProgramDesc Desc{ KShadingBinProgramId, EShaderStageType::Compute,
		KShadingBinVariantProgramParts, Resolution.GetDefines() };
	return Maho::AssembleShaderProgram(Desc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The pre-F2 oracle (DIAGNOSTIC-ONLY)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the wave kernels, kept VERBATIM as the oracle of the
///        byte-level reconciliation and DELETED in the next batch.
///
/// It is not a production path: no kernel above calls it, and as an `inline` function in a private header it
/// costs the shipped binary nothing. Its ONLY caller is `Samples/Sandbox`'s
/// `B7_GPUDrivenVgClosedLoopTests.h`, which asserts that all NINE variants assemble to the SAME bytes (and
/// the same SHA-256) through the descs above as they do here, i.e. that migrating the programs to
/// descriptions changed no shader text.
///
/// Why keep the old code instead of rebuilding it inside the test: the oracle then IS the code it replaces,
/// so the comparison cannot be weakened by a later edit on one side only, and the next batch deletes one
/// function instead of transcribing it.
///
/// The splice is `Detail::SpliceBlockMarkers`, a pure `Source.replace` that pushes NO extra byte: the
/// `'\n'` that terminated each marker line survives in the body and terminates the generated declaration
/// instead. That is exactly what `MakeMarkedProgramParts` reproduces by keeping the marker's trailing `'\n'`
/// in the NEXT slice -- and it is the byte this oracle exists to pin.
///
/// @note DIAGNOSTIC-ONLY. Removal criterion: the batch migration of the remaining builders deletes this
///       function together with the marker constants it uses.
/// @param Prologue the variant's `#define`s, WITHOUT `#version 450` (this function writes the directive).
/// @param Body     the marker-carrying body literal.
/// @param Blocks   the body's generated declarations, in marker order.
[[nodiscard]] inline std::string BuildVgClosedLoopShaderLegacy(std::string_view Prologue,
	std::string_view Body, std::span<const FBlockSplice> Blocks)
{
	std::string Source;
	Source.reserve(64u + Prologue.size() + Body.size() + 512u);
	Source.append("#version 450\n");
	Source.append(Prologue);
	Source.append(Body);
	SpliceBlockMarkers(Source, Blocks);
	return Source;
}

} // namespace Maho::GPUDriven::Detail