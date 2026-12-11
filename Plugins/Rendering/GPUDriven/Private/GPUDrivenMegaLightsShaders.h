/// @file
/// @brief Wave 3 / W3.2 (closes **M06**): the MegaLights compute kernels — candidate sampling + reservoir
///        selection (phase 1) and the spatial-reuse merge (phase 2).
///
/// Why these live in their own header instead of `GPUDrivenShaders.h`: that file is the shipped draw / cull /
/// resolve surface, whose byte content is pinned by every existing acceptance run. Everything here is a NEW
/// mechanism, armed by its own switch and driven by its own probe, so "did this wave touch a shipped variant"
/// is answered by looking at the diff's file list.
///
/// Both phases are ONE body selected by `#define GD_MEGALIGHTS_PHASE`:
///   * `0` — `GPUDriven.MegaLightsSample`: draw `K` candidate lights per pixel, weight them by
///     `rendered radiance x distance falloff x the unified BRDF`, select one through the reservoir's streaming
///     CDF, reconstruct `L = f(x) * W` with `W = (1 / p_hat) * (w_sum / M)`;
///   * `1` — `GPUDriven.MegaLightsReuse`: merge the pixel's own reservoir with up to
///     `SpatialSampleCount - 1` neighbouring ones (`w = p_hat(x) * W * M`, the ReSTIR merge rule). It reads
///     phase 1's buffer through binding 16 and writes binding 13, so the two phases are two DISPATCHES with a
///     buffer barrier between them — never one dispatch reading its own output (that is a race, not a reuse).
///
/// Layout contract (identical to every other kernel in this plugin): uniform `0..3`, sampled `4..11`, storage
/// buffer `12..19`, storage image `20..23`. This mechanism needs no image at all.
///
/// ## F2 (this batch): each phase IS one `FShaderProgramDesc`
///
/// Before F2 the module composed both phases with ONE hand-written append sequence —
/// `BuildMegaLightsShader(Prologue)` in `GPUDrivenMegaLights.cpp` — and then spliced the three generated
/// parameter blocks by SEARCHING the assembled text for `//@MAHO_UBO_BLOCK@`
/// (`Detail::SpliceBlockMarkers`). The program is DATA now:
///
///   * `KMegaLightsSampleProgramDesc` / `KMegaLightsReuseProgramDesc` are `constexpr` descriptions of the two
///     phases, walked by the renderer's ONE assembler (`AssembleShaderProgram`, `Render/ShaderProgramDesc.h`).
///     Nothing is searched, a second `#version` cannot be emitted, and the same shared fragment spliced twice
///     is refused by IDENTITY (never by parsing text);
///   * the ONLY difference between the two descs is the `Preamble` (its stage defines): `GD_MEGALIGHTS_PHASE
///     0` versus `GD_MEGALIGHTS_PHASE 1` + `GD_MEGALIGHTS_REUSE 1`. Every part after it is the SAME text, and
///     that is asserted at build time rather than left to a comment;
///   * `BuildMegaLightsSampleShaderSource()` / `BuildMegaLightsReuseShaderSource()` are the production entry
///     points and are exactly `AssembleShaderProgram` of the corresponding desc;
///   * `BuildMegaLightsShaderLegacy(Prologue)` is the PRE-F2 body kept VERBATIM and marked
///     `DIAGNOSTIC-ONLY`; `Samples/Sandbox`'s `B7_GPUDrivenMegaLightsTests.h` assembles the two phases BOTH
///     ways and compares LENGTH, every BYTE and the SHA-256 digest (`Maho::FMaterialHasher`), so the
///     migration is proven to change no shader text at all.
///
/// The one transitional boundary is the batch-wide one and dies with the markers: the `.glsl` still leaves a
/// `//@MAHO_UBO_BLOCK@` line where each generated declaration belongs, and `MakeMarkedProgramParts` converts
/// `(literal, block list, ...)` into typed parts ONCE, at COMPILE time. The marker count is `static_assert`ed
/// next to the block list, so a `.glsl` that lost (or gained) a marker is a build failure instead of a
/// declaration spliced at an ambiguous position.
///
/// ## F4b (this batch): the phase selector is `Defines`, not prologue text
///
/// The two phases are ONE declarative variant domain (section "F4b" below): one axis `Phase {Sample, Reuse}`,
/// a `MakeAxisTable` / `MakeAxisUsageTable` declaration and a `constexpr` resolver that yields the program's
/// `FShaderProgramDesc::Defines`. The production descs therefore carry a `Preamble` that is EXACTLY
/// `"#version 450\n"`, and the renderer's ONE assembler emits the selector immediately after it. The old pair
/// of preambles (the directive PLUS the defines, as text) survives only as the `DIAGNOSTIC-ONLY` pins that
/// `B7_GPUDrivenMegaLightsTests.h` asserts, and the two paths are proven byte-identical by
/// `Samples/Sandbox/Private/M2_OtherVariantsTests.h`.
///
/// ## Include contract (why this header names a sibling instead of including it)
///
/// The descs compose the SAME generated literals and the SAME shared fragments `GPUDrivenShaders.h` owns
/// (`KMegaReservoirTableBlockGlsl` / `KMegaCounterTableBlockGlsl` / `KMegaLightsPushBlockGlsl`,
/// `KUnifiedBrdfGlsl`, `KCapsuleLightCommonGlsl`), and the legacy oracle calls `Detail::SpliceBlockMarkers`
/// with `Detail::KMegaLightsShaderBodyBlocks`. This header therefore REQUIRES `GPUDrivenShaders.h` to be
/// included FIRST. It does not include it itself: that 1 800-line private header is a SIBLING of this one
/// (the shipped draw / cull / resolve surface), not a dependency of a kernel, and every consumer of this
/// header includes both in that order — the module's own translation unit (`GPUDrivenMegaLights.cpp`) and
/// `Samples/Sandbox`'s B7 suite.
///
/// The ONE literal it does include itself is `KMegaLightsSamplingGlsl`: it lives in `Maho` (next to the CPU
/// twin it mirrors, see `<GPUDriven/MegaLights.h>`) and `GPUDrivenShaders.h` does not provide it.
#pragma once

#include <Render/ShaderProgramDesc.h>
// F4b: the ENGINE-LEVEL declarative variant framework (`FAxisDesc` / `MakeAxisTable` /
// `MakeAxisUsageTable` / `FVariantDomain` / `EnumerateVariantDomain`). Header-only and Runtime-compilable,
// so this private header can declare the domain next to the kernel it describes.
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// `KMegaLightsSamplingGlsl` — the reservoir record and the merge algebra, shared with the CPU twin in
// `<GPUDriven/MegaLights.h>` — lives in `Maho`, exactly where that public header includes it. `#pragma once`
// makes this include a no-op when the public header came first, and keeps the literal in ONE namespace
// whichever include wins.
namespace Maho
{
#include "Shaders/KMegaLightsSamplingGlsl.glsl.h"
} // namespace Maho

namespace Maho::GPUDriven::Detail
{

/// @brief The deterministic sampler + the two MegaLights phases (one body, `GD_MEGALIGHTS_PHASE`).
///
/// The macros the program supplies (`FShaderProgramDesc::Defines` since F4b) are:
///   `GD_MEGALIGHTS_PHASE` = `0` | `1`;
///   `GD_MEGALIGHTS_REUSE` = `1`  (phase 1 only: the source reservoir table at binding 16).
#include "Shaders/KMegaLightsShaderBody.glsl.h"

// ── F4b — the ONE declarative variant domain of this kernel (2 legal variants) ────────────────────
//
// `GPUDriven.MegaLights` is ONE body selected by ONE compile-time switch, so its variant domain is ONE axis
// with two values. The axis is declared here ONCE, and three consumers read the same declaration: the
// resolver below (which produces the program's `Defines`), the production builders, and
// `Samples/Sandbox/Private/M2_OtherVariantsTests.h`, which enumerates the domain and proves every legal
// combination is compilable, byte-identical to its pre-migration oracle and single-axis sensitive (G5b).
//
// Before F4b the selector reached glslang as TEXT (`KMegaLightsSamplePhaseDefines` concatenated into a
// hand-built `Preamble`). It is now `FShaderProgramDesc::Defines`, so the ONE assembler
// (`Render/ShaderProgramDesc.h`) emits it directly after `#version` — a caller can no longer spell the
// directive, and the define's position (first token after the directive) is a property of the FIELD.

/// @brief Which of the two phases the ONE body compiles (`GD_MEGALIGHTS_PHASE`).
enum class EMegaLightsPhaseType : std::uint32_t
{
	/// @brief Phase 1: draw K candidate lights per pixel and select one through the reservoir's streaming CDF.
	Sample = 0,
	/// @brief Phase 2: merge the pixel's reservoir with its spatial neighbours' (the ReSTIR merge rule).
	Reuse = 1,
};

/// @brief The axis table: ONE axis (`Phase`, 2 values).
///
/// `bInterface == false` on purpose: the two phases bind the SAME descriptor groups (the reuse phase only
/// adds the source reservoir table at slot 4), so the axis changes the CODE and the pipeline's binding count,
/// but not the shape of the interface the axis itself describes.
inline constexpr std::array<FAxisDesc, 1u> KMegaLightsAxes = MakeAxisTable(
	std::array<FAxisDesc, 1u>{ {
		{ 0u, "Phase", 2u, false },
	} });

/// @brief What the ONE program type of this domain does with that axis: it READS it (the selector IS the
///        program -- there is no second body).
inline constexpr std::array<FAxisUsageEntry, 1u> KMegaLightsAxisUsage =
	MakeAxisUsageTable<1u>(std::array<FAxisUsageEntry, 1u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The domain: one axis, two combinations, every one of them `Legal` (both phases ship).
inline constexpr FVariantDomain KMegaLightsVariantDomain = {
	"GPUDriven.MegaLights",
	KMegaLightsAxes,
	nullptr,
	2u,
};

static_assert(IsAxisTableValid(KMegaLightsAxes),
	"the MegaLights axis table must be `MakeAxisTable`-valid: indices 0..N-1, a value count, a unique name");
static_assert(IsAxisUsageTableValid(KMegaLightsAxisUsage,
		static_cast<std::uint32_t>(KMegaLightsAxes.size())),
	"the MegaLights usage table must name EVERY axis exactly once (G4: a new axis cannot be forgotten)");
static_assert(IsAxisConsumed(KMegaLightsAxisUsage, 0u),
	"`Phase` is the whole variant: the one program type of this domain READS it");
static_assert(GetVariantDomainSize(KMegaLightsAxes) == KMegaLightsVariantDomain.MaxCandidates,
	"the declared upper bound must be the domain's real size, or a coverage test would grade a phantom");

/// @brief The verdict + the `#define`s of ONE phase -- the F4b resolver's whole output.
///
/// The `Defines` array is FIXED-CAPACITY and inline (no allocation): the domain's largest permutation emits
/// two macros, so the storage is a `std::array` and `DefineCount` says how many entries are live. The names
/// and values are `std::string_view`s onto `static` literals, so the list outlives every desc that aliases it.
struct FMegaLightsVariantResolution
{
	/// @brief `Legal` for both phases: the domain has no illegal combination.
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Empty when `Legality == Legal` (the contract of `FVariantDomain::Classify`).
	std::string_view Reason{};

	/// @brief The macros of this phase, IN EMISSION ORDER (the assembler emits them in this order).
	std::array<FShaderDefine, 2u> Defines{};

	/// @brief How many entries of `Defines` are live.
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief THE resolver: which `#define`s the ONE body needs to compile as `Phase`.
///
/// The two lists reproduce the pre-migration prologue byte for byte, in the same order:
///   * `Sample` -> `#define GD_MEGALIGHTS_PHASE 0\n`;
///   * `Reuse`  -> `#define GD_MEGALIGHTS_PHASE 1\n#define GD_MEGALIGHTS_REUSE 1\n`.
///
/// `constexpr` (not merely `inline`) so a caller can pin a permutation at BUILD time -- the two production
/// descs below are `constexpr` and `static_assert`ed, which is what turns "the wrong macro list for a phase"
/// into a build failure instead of a kernel that reads a source table nobody wrote.
[[nodiscard]] constexpr FMegaLightsVariantResolution ResolveMegaLightsVariant(
	EMegaLightsPhaseType Phase) noexcept
{
	FMegaLightsVariantResolution Resolution{};
	Resolution.Defines[0] = FShaderDefine{ "GD_MEGALIGHTS_PHASE",
		(Phase == EMegaLightsPhaseType::Sample) ? std::string_view{ "0" } : std::string_view{ "1" } };
	Resolution.DefineCount = 1u;
	if (Phase == EMegaLightsPhaseType::Reuse)
	{
		// Phase 2 reads phase 1's reservoir table through binding 16, so its body's `#ifdef` is armed by the
		// SECOND macro -- the only difference between the two programs besides the selector's value.
		Resolution.Defines[1] = FShaderDefine{ "GD_MEGALIGHTS_REUSE", "1" };
		Resolution.DefineCount = 2u;
	}
	return Resolution;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// F2 — the two phases as `FShaderProgramDesc`s (see the file header)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `#version 450` and its line break — the ONE spelling both `Preamble` parts start with.
///
/// It is a named constant (rather than a line copy-pasted into two literals) because "the directive is the
/// FIRST line of the `Preamble`" is a rule of the assembly contract
/// (`EShaderProgramAssemblyViolation::PreambleVersionNotFirstLine`), so the two descs must not be able to
/// disagree about the spelling of the very line that rule is about.
inline constexpr std::string_view KMegaLightsStageVersionLine = "#version 450\n";

/// @brief The phase-0 stage defines: the selector the ONE body reads to compile the sampling kernel.
inline constexpr std::string_view KMegaLightsSamplePhaseDefines = "#define GD_MEGALIGHTS_PHASE 0\n";

/// @brief The phase-1 stage defines: the same selector plus the reuse switch the body's `#ifdef` reads.
inline constexpr std::string_view KMegaLightsReusePhaseDefines =
	"#define GD_MEGALIGHTS_PHASE 1\n#define GD_MEGALIGHTS_REUSE 1\n";

/// @brief The COMPLETE `Preamble` of `GPUDriven.MegaLightsSample`: the version line, then the stage defines.
inline constexpr std::string_view KMegaLightsSamplePreamble =
	"#version 450\n#define GD_MEGALIGHTS_PHASE 0\n";

/// @brief The COMPLETE `Preamble` of `GPUDriven.MegaLightsReuse` (the SAME version line, the reuse defines).
inline constexpr std::string_view KMegaLightsReusePreamble =
	"#version 450\n#define GD_MEGALIGHTS_PHASE 1\n#define GD_MEGALIGHTS_REUSE 1\n";

// Each `Preamble` IS the shared version line immediately followed by its defines — the exact two appends the
// pre-F2 builder performed (`Source.append("#version 450\n"); Source.append(Prologue);`). Pinned here so the
// `DIAGNOSTIC-ONLY` oracle, which is handed the DEFINES and prepends the version line itself, cannot drift
// from the literal the desc actually compiles.
static_assert(KMegaLightsSamplePreamble.starts_with(KMegaLightsStageVersionLine)
		&& KMegaLightsSamplePreamble.substr(KMegaLightsStageVersionLine.size())
			== KMegaLightsSamplePhaseDefines,
	"`KMegaLightsSamplePreamble` must be '#version 450\\n' followed by EXACTLY `KMegaLightsSamplePhaseDefines` "
	"-- the pre-F2 builder's two appends, in that order");
static_assert(KMegaLightsReusePreamble.starts_with(KMegaLightsStageVersionLine)
		&& KMegaLightsReusePreamble.substr(KMegaLightsStageVersionLine.size())
			== KMegaLightsReusePhaseDefines,
	"`KMegaLightsReusePreamble` must be '#version 450\\n' followed by EXACTLY `KMegaLightsReusePhaseDefines` "
	"-- the pre-F2 builder's two appends, in that order");

/// @brief The three parameter blocks `KMegaLightsShaderBody.glsl` declares, IN MARKER ORDER, as typed parts.
///
/// `[0]` `MegaReservoirTable` (set 0, `binding 13`: the 32 B `MegaLightsReservoir` records the phase writes and
/// the reuse phase reads), `[1]` `MegaCounterTable` (`binding 15`: the runtime-sized `atomicAdd` word array
/// published through `EMegaLightsCounterType`), `[2]` `MegaLightsPush` (the 112 B push constant that carries
/// `FGPUDrivenMegaLightsPush`).
///
/// The table is DERIVED from `Detail::KMegaLightsShaderBodyBlocks` -- the `FBlockSplice` manifest the
/// `DIAGNOSTIC-ONLY` oracle splices -- through the batch's ONE adapter (`Detail::MakeBlockPartTable`), so this
/// kernel has no second spelling of "which blocks, in which order". NONE of the three carries a `Binding`
/// token: the two storage blocks bake a LITERAL `binding` into their generated text (so the slot and the
/// descriptor-set layout read the same number, never a copy), and a push constant is not descriptor-backed at
/// all -- which is why the assembler emits no `#undef` / `#define GD_UBO_BINDING` line for either phase, and
/// why the assembled bytes are the parts' bytes exactly.
inline constexpr std::array<FShaderProgramPart, 3> KMegaLightsShaderBodyBlockParts =
	MakeBlockPartTable(KMegaLightsShaderBodyBlocks);

// The marker count of the ONE body both phases assemble: a body that lost its push-constant marker -- or
// gained a second one -- fails this build instead of splicing the wrong text at run time.
static_assert(::Maho::CountShaderBlockMarkers(KMegaLightsShaderBody)
		== KMegaLightsShaderBodyBlockParts.size(),
	"`KMegaLightsShaderBody.glsl` keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per parameter block it "
	"declares -- its reservoir table, its counter table and its ONE 112 B push constant -- each where a "
	"hand-written `layout(...)` used to sit");

// ... and the manifest those parts were derived from declares NO slot token, which is the fact that makes the
// assembled bytes the parts' bytes: a `Binding` here would make the assembler emit a `#undef` / `#define`
// pair instead of the literal `binding = 13` / `binding = 15` the generated declarations already carry.
static_assert(KMegaLightsShaderBodyBlockParts[0].Binding.empty()
		&& KMegaLightsShaderBodyBlockParts[1].Binding.empty()
		&& KMegaLightsShaderBodyBlockParts[2].Binding.empty()
		&& KMegaLightsShaderBodyBlockParts[0].BindingMacro.empty()
		&& KMegaLightsShaderBodyBlockParts[1].BindingMacro.empty()
		&& KMegaLightsShaderBodyBlockParts[2].BindingMacro.empty(),
	"no MegaLights block may carry a slot token: the two storage blocks bake a literal `binding`, and a push "
	"constant is not descriptor-backed, so the assembler must emit no `#undef` / `#define GD_UBO_BINDING` line");

/// @brief The parts of `GPUDriven.MegaLightsSample`, in the exact byte order the program is compiled in:
///
///     [Preamble: #version 450 + the phase-0 defines]
///     [KMegaLightsSamplingGlsl] [KUnifiedBrdfGlsl] [KCapsuleLightCommonGlsl]
///     [body up to marker 0] [reservoir block] [body slice] [counter block] [body slice] [push block] [tail]
///
/// The order is the CONTRACT, not a convenience: the sampling snippet declares the reservoir record and the
/// merge algebra, the unified BRDF declares the weighting function, the capsule light model declares
/// `IntegrateLight` / `SphereHorizonCosWrap`, and only then may the body reference any of them.
///
/// Every primitive below is written with an explicit `::Maho::` qualifier: `Maho::GPUDriven::Detail` (this very
/// namespace, via `GPUDrivenShaders.h`) declares its OWN `MakeMarkedProgramParts` -- the `#version`-splitting
/// overload the cull pilot uses -- which HIDES `Render/ShaderProgramDesc.h`'s one for unqualified lookup. The
/// qualification names the assembler's primitive, not a plugin-local variant, which is what the F2 contract
/// asks for.
inline constexpr auto KMegaLightsSampleProgramParts = ::Maho::JoinProgramParts(
	::Maho::MakePreambleParts(KMegaLightsSamplePreamble),
	::Maho::MakeSourceParts(KMegaLightsSamplingGlsl),
	::Maho::MakeSourceParts(KUnifiedBrdfGlsl),
	::Maho::MakeSourceParts(KCapsuleLightCommonGlsl),
	::Maho::MakeMarkedProgramParts(KMegaLightsShaderBody, KMegaLightsShaderBodyBlockParts, false));

/// @brief The parts of `GPUDriven.MegaLightsReuse`: identical to the sampling phase's except the `Preamble`.
inline constexpr auto KMegaLightsReuseProgramParts = ::Maho::JoinProgramParts(
	::Maho::MakePreambleParts(KMegaLightsReusePreamble),
	::Maho::MakeSourceParts(KMegaLightsSamplingGlsl),
	::Maho::MakeSourceParts(KUnifiedBrdfGlsl),
	::Maho::MakeSourceParts(KCapsuleLightCommonGlsl),
	::Maho::MakeMarkedProgramParts(KMegaLightsShaderBody, KMegaLightsShaderBodyBlockParts, false));

/// @brief **DIAGNOSTIC-ONLY** — THE pre-F4b description of `GPUDriven.MegaLightsSample`.
///
/// It is the F2 shape of the program (the phase selector LIVING INSIDE the `Preamble` PART's text) kept
/// VERBATIM as the decomposition the acceptance suites pin: `Samples/Sandbox/Private/B7_GPUDrivenMegaLightsTests.h`
/// asserts this desc's `Preamble` literal, its part count and that `Defines` is EMPTY, and
/// `BuildMegaLightsSampleShaderSource()` (the production builder) must assemble to EXACTLY these bytes.
/// The PRODUCTION path uses `KMegaLightsSampleVariantProgramDesc` above, whose `Preamble` is the directive
/// alone and whose selector is `Defines`.
///
/// REMOVAL CRITERION: the batch that updates `B7`'s "`Defines` is reserved" assertions (the class of
/// assertion plan §M2-Step 0 already retired in `B2_ShaderProgramDescTests.h`) deletes this object together
/// with `KMegaLightsSamplePreamble` / `KMegaLightsSamplePhaseDefines`.
///
/// `Id` matches the pipeline's `DebugName` in `EnsureMegaLightsPipelines`, so a log line, a capture or (F3) a
/// cache entry names the same program the shader text belongs to.
inline constexpr FShaderProgramDesc KMegaLightsSampleProgramDesc = {
	"GPUDriven.MegaLightsSample",
	EShaderStageType::Compute,
	KMegaLightsSampleProgramParts,
};

/// @brief **DIAGNOSTIC-ONLY** — THE pre-F4b description of `GPUDriven.MegaLightsReuse` (see above).
inline constexpr FShaderProgramDesc KMegaLightsReuseProgramDesc = {
	"GPUDriven.MegaLightsReuse",
	EShaderStageType::Compute,
	KMegaLightsReuseProgramParts,
};

// The two descs must satisfy the assembly contract AT BUILD TIME: one `#version` (in the `Preamble`, on its
// first line, first part), every `BlockDeclaration` carrying text, no fragment spliced twice, no `Binding` on
// a non-block part. A malformed desc then breaks the build of every consumer instead of failing inside
// glslang on the first frame that needs the stage.
static_assert(::Maho::CheckShaderProgramDesc(KMegaLightsSampleProgramDesc).IsLegal(),
	"`KMegaLightsSampleProgramDesc` must satisfy the F2 assembly contract (Render/ShaderProgramDesc.h)");
static_assert(::Maho::CheckShaderProgramDesc(KMegaLightsReuseProgramDesc).IsLegal(),
	"`KMegaLightsReuseProgramDesc` must satisfy the F2 assembly contract (Render/ShaderProgramDesc.h)");

// The part count is a build-time identity: `1 Preamble + 3 shared fragments + (2 * 3 blocks + 1)` slices,
// which is what proves no fragment and no block was dropped while the append sequence became a description.
static_assert(KMegaLightsSampleProgramParts.size() == 1u + 3u + 2u * KMegaLightsShaderBodyBlockParts.size() + 1u,
	"`GPUDriven.MegaLightsSample` is [Preamble][3 shared fragments][slice|block]*3][tail] -- 11 parts");
static_assert(KMegaLightsReuseProgramParts.size() == KMegaLightsSampleProgramParts.size(),
	"both phases are the SAME body: only the `Preamble` differs, so their part counts must be identical");

// ── F4b — the PRODUCTION descriptions: ONE part table, `Defines` selects the phase ───────────────
//
// The two production programs share EVERY part (the body, the three snippets, the three generated
// declarations) and differ only in the `Defines` list the resolver hands them. That is the difference from
// the pre-migration pair above, whose only difference was the TEXT of part 0 -- i.e. a `#define` spliced into
// a string by a caller rather than a macro of the program.

/// @brief The parts BOTH phases compile: `[Preamble #version 450][3 shared fragments][slice|block]*3][tail]`.
///
/// The `Preamble` is the directive ALONE. The phase selector is `FShaderProgramDesc::Defines`, so the
/// assembler -- and only the assembler -- writes the `#define` lines, immediately after that directive.
inline constexpr auto KMegaLightsVariantProgramParts = ::Maho::JoinProgramParts(
	::Maho::MakePreambleParts(KMegaLightsStageVersionLine),
	::Maho::MakeSourceParts(KMegaLightsSamplingGlsl),
	::Maho::MakeSourceParts(KUnifiedBrdfGlsl),
	::Maho::MakeSourceParts(KCapsuleLightCommonGlsl),
	::Maho::MakeMarkedProgramParts(KMegaLightsShaderBody, KMegaLightsShaderBodyBlockParts, false));

/// @brief The two phases' resolutions, pinned at BUILD time (the resolver is `constexpr`).
inline constexpr FMegaLightsVariantResolution KMegaLightsSampleResolution =
	ResolveMegaLightsVariant(EMegaLightsPhaseType::Sample);
inline constexpr FMegaLightsVariantResolution KMegaLightsReuseResolution =
	ResolveMegaLightsVariant(EMegaLightsPhaseType::Reuse);

/// @brief THE production description of `GPUDriven.MegaLightsSample` (F2 desc + F4b `Defines`).
inline constexpr FShaderProgramDesc KMegaLightsSampleVariantProgramDesc = {
	"GPUDriven.MegaLightsSample",
	EShaderStageType::Compute,
	KMegaLightsVariantProgramParts,
	KMegaLightsSampleResolution.GetDefines(),
};

/// @brief THE production description of `GPUDriven.MegaLightsReuse` (F2 desc + F4b `Defines`).
inline constexpr FShaderProgramDesc KMegaLightsReuseVariantProgramDesc = {
	"GPUDriven.MegaLightsReuse",
	EShaderStageType::Compute,
	KMegaLightsVariantProgramParts,
	KMegaLightsReuseResolution.GetDefines(),
};

// The two descriptions' own shape: `#version` first, the selector after it (as a FIELD, emitted by the one
// assembler), and no `#version` anywhere else in the list.
static_assert(CheckShaderProgramDesc(KMegaLightsSampleVariantProgramDesc).IsLegal(),
	"the sampling phase's production desc must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KMegaLightsReuseVariantProgramDesc).IsLegal(),
	"the reuse phase's production desc must satisfy the F2 assembly contract at BUILD time");
static_assert(KMegaLightsVariantProgramParts.size() == KMegaLightsSampleProgramParts.size(),
	"the production table is the pre-migration table with a Preamble that carries only the directive: the "
	"part COUNT must not change, or the body would be sliced differently");
static_assert(KMegaLightsVariantProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KMegaLightsVariantProgramParts[0u].Text) == "#version 450"
		&& CountVersionDirectives(KMegaLightsVariantProgramParts[0u].Text) == 1u,
	"the production `Preamble` IS the ONE directive and nothing else: the phase selector is a `Defines` entry");
static_assert(KMegaLightsSampleResolution.GetDefines().size() == 1u
		&& KMegaLightsReuseResolution.GetDefines().size() == 2u,
	"phase 0 selects the phase only; phase 1 additionally arms the reuse switch (binding 16)");
static_assert(KMegaLightsSampleResolution.Legality == EVariantLegalityType::Legal
		&& KMegaLightsReuseResolution.Legality == EVariantLegalityType::Legal,
	"both phases ship, so no combination of this domain is illegal");

/// @brief Assembles `GPUDriven.MegaLightsSample`: its production description through the ONE assembler (F2).
///
/// The module's ONLY production path for the sampling stage: there is no second assembly sequence, no
/// `find` on this route, and no caller-built `#define` string (the selector is the desc's `Defines`).
/// The result is byte-identical to the pre-migration source (pinned by the Sandbox suite and by
/// `M2_OtherVariantsTests.h` against the `DIAGNOSTIC-ONLY` oracle below).
[[nodiscard]] inline std::string BuildMegaLightsSampleShaderSource()
{
	return ::Maho::AssembleShaderProgram(KMegaLightsSampleVariantProgramDesc);
}

/// @brief Assembles `GPUDriven.MegaLightsReuse`: the SAME parts, the reuse phase's `Defines`.
[[nodiscard]] inline std::string BuildMegaLightsReuseShaderSource()
{
	return ::Maho::AssembleShaderProgram(KMegaLightsReuseVariantProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly of both phases, kept VERBATIM as the oracle of the
///        byte-level reconciliation and DELETED in the next batch.
///
/// It is the body of the removed `BuildMegaLightsShader(Prologue)` from `GPUDrivenMegaLights.cpp`, unchanged:
/// the four appends in the contract order, then `Detail::SpliceBlockMarkers` -- a `Source.replace` per
/// marker with NO extra line break, which is why the desc-driven bytes above are identical to it.
///
/// It is not a production path: nothing in `GPUDriven.dll` calls it, and as an `inline` function in a private
/// header it costs the shipped binary nothing. Its ONLY caller is `Samples/Sandbox`'s
/// `B7_GPUDrivenMegaLightsTests.h`, which asserts that `BuildMegaLightsSampleShaderSource()` /
/// `BuildMegaLightsReuseShaderSource()` and this function produce the SAME bytes (and the same SHA-256
/// digest), i.e. that migrating the two phases to descriptions changed no shader text.
///
/// Why keep the old code instead of rebuilding it inside the test: the oracle then IS the code it replaced, so
/// the comparison cannot be weakened by a later edit on one side only, and the next batch deletes one function
/// instead of transcribing it.
///
/// @param Prologue the stage defines ONLY (`KMegaLightsSamplePhaseDefines` / `KMegaLightsReusePhaseDefines`);
///                 the version line is prepended here, exactly as the removed builder did.
/// @note DIAGNOSTIC-ONLY. Removal criterion: the batch migration that deletes the `//@MAHO_UBO_BLOCK@` marker
///       lines deletes this function together with `Detail::SpliceBlockMarkers`'s last marker caller.
[[nodiscard]] inline std::string BuildMegaLightsShaderLegacy(std::string_view Prologue)
{
	std::string Source;
	Source.reserve(32u + Prologue.size() + KMegaLightsSamplingGlsl.size() + KUnifiedBrdfGlsl.size()
		+ KCapsuleLightCommonGlsl.size() + KMegaLightsShaderBody.size());
	Source.append("#version 450\n");
	Source.append(Prologue);
	Source.append(KMegaLightsSamplingGlsl);
	Source.append(KUnifiedBrdfGlsl);
	Source.append(KCapsuleLightCommonGlsl);
	Source.append(KMegaLightsShaderBody);
	// The kernel's ONE push constant (`Shaders/Blocks/MegaLightsPush.block`, 112 B) and its two storage
	// tables, spliced at the markers the hand-written declarations used to occupy. ONE range serves BOTH
	// phases, which is why both phase calls pass the same list.
	SpliceBlockMarkers(Source, KMegaLightsShaderBodyBlocks);
	return Source;
}

} // namespace Maho::GPUDriven::Detail
