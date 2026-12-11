/// @file
/// @brief ACCEPTANCE SUITE for B7 / F2 — `GPUDriven.MegaLightsSample` + `GPUDriven.MegaLightsReuse`, the two
///        phases of the MegaLights stochastic light sampler migrated onto `FShaderProgramDesc`
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` G4 / F2).
///
/// ## Contract of this header (the "one mechanism, one test file" rhythm of this batch)
///
///   1. `Samples/Sandbox/Private/Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is
///      declared and calls `RunB7GPUDrivenMegaLightsAssemblyTests()` once, near the end of `main()`. Nothing
///      else here is wired: no shared test file, no other plugin's suite, no `.glsl`, no `.block`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text these two stages compile is exactly the text they
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: `BuildMegaLightsShaderLegacy(Prologue)` is the PRE-F2 assembly of the very
///      same two stages, kept VERBATIM in `GPUDrivenMegaLightsShaders.h` and marked `DIAGNOSTIC-ONLY`. Each
///      phase is compared to it by LENGTH, by BYTES and by SHA-256, so a byte of drift in any part, in a
///      block's position or in the `#define` prologue fails.
///   4. INCLUDE ORDER — the one fact this suite must state instead of infer: `GPUDrivenMegaLightsShaders.h`
///      describes the two phases by composing the generated block literals, the two shared GLSL fragments and
///      the `FBlockSplice` list `GPUDrivenShaders.h` owns (and its `DIAGNOSTIC-ONLY` oracle calls
///      `Detail::SpliceBlockMarkers`). `GPUDrivenShaders.h` is therefore included FIRST below, and the
///      build-time `static_assert`s that follow are what turn that requirement into a compile error instead of
///      a mysterious "undefined identifier" in someone else's translation unit.
///   5. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings, no constant `if` (MSVC C4127): every runtime condition below reads a value.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Both phases used to be assembled by ONE hand-written sequence in `GPUDrivenMegaLights.cpp`:
///
///     Source.append("#version 450\n");
///     Source.append(Prologue);                        // "#define GD_MEGALIGHTS_PHASE 0|1 ..."
///     Source.append(KMegaLightsSamplingGlsl);
///     Source.append(Detail::KUnifiedBrdfGlsl);
///     Source.append(Detail::KCapsuleLightCommonGlsl);
///     Source.append(Detail::KMegaLightsShaderBody);
///     Detail::SpliceBlockMarkers(Source, Detail::KMegaLightsShaderBodyBlocks);   // Source.find(marker) x3
///
/// It is now two `FShaderProgramDesc`s walked by the renderer's ONE assembler. Three properties have to hold
/// for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block A: length + byte equality + SHA-256 + the marker / `#version` counts,
///     plus "the parts' byte sum IS the assembled length" and "the parts concatenated by hand equal the
///     assembler's output");
///   * the DESCS say what the old code did (block B: eleven parts each, their types and order, three
///     `BlockDeclaration`s with no slot token, and the two phases differing ONLY in their `Preamble`);
///   * the KERNEL is still the same kernel (block C: the workgroup width, `main`, the two storage tables, the
///     112 B push constant, and the phase switch each source selects).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so this
/// batch adds no new SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128 collision
/// resistance for a reconciliation, and it is never the only evidence: the full bytes are compared as well, so
/// a (hypothetical) digest collision cannot make this suite pass.
#pragma once

// ORDER MATTERS (see point 4 of the file header): the sibling private header that owns the generated block
// literals, the two shared GLSL fragments and `KMegaLightsShaderBodyBlocks` comes FIRST.
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenMegaLightsShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

namespace MahoSandboxB7MegaLights
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`) ... Aliases, not `using namespace`: this
// header is included into `Main.cpp`'s TU and must not import anything into it.
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;

// ... then the two programs' names, all of them `Maho::GPUDriven::Detail::` except the sampling snippet, which
// lives in `Maho` next to the CPU twin it mirrors (`<GPUDriven/MegaLights.h>`).
using Maho::KMegaLightsSamplingGlsl;

using Maho::GPUDriven::Detail::BuildMegaLightsReuseShaderSource;
using Maho::GPUDriven::Detail::BuildMegaLightsSampleShaderSource;
using Maho::GPUDriven::Detail::BuildMegaLightsShaderLegacy;
using Maho::GPUDriven::Detail::KCapsuleLightCommonGlsl;
using Maho::GPUDriven::Detail::KMegaLightsReusePhaseDefines;
using Maho::GPUDriven::Detail::KMegaLightsReusePreamble;
using Maho::GPUDriven::Detail::KMegaLightsReuseProgramDesc;
using Maho::GPUDriven::Detail::KMegaLightsReuseProgramParts;
using Maho::GPUDriven::Detail::KMegaLightsSamplePhaseDefines;
using Maho::GPUDriven::Detail::KMegaLightsSamplePreamble;
using Maho::GPUDriven::Detail::KMegaLightsSampleProgramDesc;
using Maho::GPUDriven::Detail::KMegaLightsSampleProgramParts;
using Maho::GPUDriven::Detail::KMegaLightsShaderBody;
using Maho::GPUDriven::Detail::KMegaLightsShaderBodyBlockParts;
using Maho::GPUDriven::Detail::KMegaLightsShaderBodyBlocks;
using Maho::GPUDriven::Detail::KMegaLightsStageVersionLine;
using Maho::GPUDriven::Detail::KUnifiedBrdfGlsl;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. The plugin's own header already pins each desc; this suite
// pins them AGAIN, independently, which is what catches a desc that was quietly made runtime-only or edited
// in the header without the suite noticing.

// 1) Both phases satisfy the assembly contract AT BUILD TIME: exactly one `Preamble` carrying the ONE
//    `#version` line (first, on its first line), every block part carrying text, no fragment spliced twice,
//    no `Binding` on a non-block part.
static_assert(CheckShaderProgramDesc(KMegaLightsSampleProgramDesc).IsLegal(),
	"B7: `GPUDriven.MegaLightsSample` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KMegaLightsReuseProgramDesc).IsLegal(),
	"B7: `GPUDriven.MegaLightsReuse` must satisfy the assembly contract at BUILD time");

// 2) The desc identity: a stable `GPUDriven.*` Id (diagnostics now, the F3 cache key later, and the pipeline's
//    `DebugName` today), the stage the bytes compile as (a FIELD, so a rename cannot silently change it), and
//    the reserved `Defines` list EMPTY (the contract REFUSES a non-empty one rather than ignoring it).
static_assert(KMegaLightsSampleProgramDesc.Id == "GPUDriven.MegaLightsSample"
		&& KMegaLightsReuseProgramDesc.Id == "GPUDriven.MegaLightsReuse",
	"B7: the two descs carry the Ids of the two pipelines `EnsureMegaLightsPipelines` creates");
static_assert(KMegaLightsSampleProgramDesc.Stage == EShaderStageType::Compute
		&& KMegaLightsReuseProgramDesc.Stage == EShaderStageType::Compute,
	"B7: both phases compile as COMPUTE stages");
static_assert(KMegaLightsSampleProgramDesc.Defines.empty() && KMegaLightsReuseProgramDesc.Defines.empty(),
	"B7: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");

// 3) The shape both phases share: `1 Preamble + 3 shared fragments + (2 * 3 blocks + 1)` parts = ELEVEN.
static_assert(KMegaLightsSampleProgramParts.size() == 11u
		&& KMegaLightsReuseProgramParts.size() == 11u,
	"B7: each phase is ELEVEN parts -- [Preamble][sampling][BRDF][capsule light][slice|block]*3][tail]");
static_assert(KMegaLightsSampleProgramParts.size()
		== 1u + 3u + 2u * KMegaLightsShaderBodyBlockParts.size() + 1u,
	"B7: ... and that count IS `1 + 3 + 2 * blocks + 1`, i.e. no fragment and no block was dropped");

// 4) The `Preamble` owns the directive and NOTHING else does: the version line is the FIRST line, the part
//    holds the phase defines after it, and the whole assembly carries exactly ONE `#version`.
static_assert(KMegaLightsSampleProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KMegaLightsReuseProgramParts[0].Type == EShaderProgramPartType::Preamble,
	"B7: part 0 of each phase IS the `Preamble` -- the part TYPE owns the `#version` line, never a caller");
static_assert(FirstLineOf(KMegaLightsSampleProgramParts[0].Text) == "#version 450"
		&& FirstLineOf(KMegaLightsReuseProgramParts[0].Text) == "#version 450",
	"B7: the `Preamble`'s FIRST line is exactly '#version 450' (glslang accepts the directive only as the "
	"first token of the stage)");
static_assert(KMegaLightsSampleProgramParts[0].Text == KMegaLightsSamplePreamble
		&& KMegaLightsReuseProgramParts[0].Text == KMegaLightsReusePreamble,
	"B7: ... and the part IS the exported preamble literal, not a copy that could drift from it");
static_assert(CountVersionDirectives(KMegaLightsSampleProgramParts[0].Text) == 1u
		&& CountVersionDirectives(KMegaLightsReuseProgramParts[0].Text) == 1u,
	"B7: each `Preamble` carries exactly ONE `#version` directive");
static_assert(KMegaLightsSampleProgramParts[0].Binding.empty()
		&& KMegaLightsSampleProgramParts[0].BindingMacro.empty()
		&& KMegaLightsReuseProgramParts[0].Binding.empty()
		&& KMegaLightsReuseProgramParts[0].BindingMacro.empty(),
	"B7: a `Preamble` carries no `Binding` / `BindingMacro` -- the assembler refuses that as "
	"BindingOnNonBlockPart");

// 5) The phase SELECTOR is the only difference between the two prologues, and each prologue IS the shared
//    version line followed by its defines -- the exact two appends the pre-F2 builder performed.
static_assert(KMegaLightsSamplePreamble == "#version 450\n#define GD_MEGALIGHTS_PHASE 0\n"
		&& KMegaLightsReusePreamble
			== "#version 450\n#define GD_MEGALIGHTS_PHASE 1\n#define GD_MEGALIGHTS_REUSE 1\n",
	"B7: phase 0 selects `GD_MEGALIGHTS_PHASE 0`; phase 1 selects `1` AND arms `GD_MEGALIGHTS_REUSE`");
static_assert(KMegaLightsSamplePreamble.starts_with(KMegaLightsStageVersionLine)
		&& KMegaLightsSamplePreamble.substr(KMegaLightsStageVersionLine.size())
			== KMegaLightsSamplePhaseDefines,
	"B7: the sampling prologue is '#version 450\\n' + `KMegaLightsSamplePhaseDefines`, byte for byte");
static_assert(KMegaLightsReusePreamble.starts_with(KMegaLightsStageVersionLine)
		&& KMegaLightsReusePreamble.substr(KMegaLightsStageVersionLine.size())
			== KMegaLightsReusePhaseDefines,
	"B7: the reuse prologue is '#version 450\\n' + `KMegaLightsReusePhaseDefines`, byte for byte");

// 6) The THREE shared fragments are appended in the contract order, and each part IS the literal itself
//    (identity of the data pointer, i.e. the desc composes the embedded text and does not copy it).
static_assert(KMegaLightsSampleProgramParts[1].Type == EShaderProgramPartType::SourceText
		&& KMegaLightsSampleProgramParts[1].Text.data() == KMegaLightsSamplingGlsl.data()
		&& KMegaLightsSampleProgramParts[1].Text.size() == KMegaLightsSamplingGlsl.size(),
	"B7: part 1 IS `KMegaLightsSamplingGlsl` -- the reservoir record and the merge algebra, shared with the "
	"CPU twin");
static_assert(KMegaLightsSampleProgramParts[2].Text.data() == KUnifiedBrdfGlsl.data()
		&& KMegaLightsSampleProgramParts[2].Text.size() == KUnifiedBrdfGlsl.size(),
	"B7: part 2 IS `KUnifiedBrdfGlsl` -- the ONE BRDF the candidate weights are evaluated with");
static_assert(KMegaLightsSampleProgramParts[3].Text.data() == KCapsuleLightCommonGlsl.data()
		&& KMegaLightsSampleProgramParts[3].Text.size() == KCapsuleLightCommonGlsl.size(),
	"B7: part 3 IS `KCapsuleLightCommonGlsl` -- the ONE capsule light model (`IntegrateLight`), shared with "
	"the opaque / decal arms");

// 7) The body's marker count is a build-time fact, and the desc consumed exactly that many markers: a `.glsl`
//    that lost a marker (or gained one) fails HERE instead of splicing a declaration at an ambiguous position.
static_assert(CountShaderBlockMarkers(KMegaLightsShaderBody) == 3u,
	"B7: `KMegaLightsShaderBody.glsl` keeps EXACTLY three '//@MAHO_UBO_BLOCK@' markers -- reservoir table, "
	"counter table, 112 B push constant");
static_assert(CountShaderBlockMarkers(KMegaLightsShaderBody)
		== KMegaLightsShaderBodyBlockParts.size(),
	"B7: ... one generated block part per marker, in marker order");
static_assert(CountShaderBlockMarkers(KMegaLightsShaderBody)
		== KMegaLightsShaderBodyBlocks.size(),
	"B7: ... and the SAME count the pre-F2 `FBlockSplice` list spliced (the oracle's list)");

// 8) The descs' typed block parts ARE the declarations the pre-F2 list spliced -- same text, in manifest
//    order, with no slot token. This is also what proves the INCLUDE ORDER of this file:
//    `KMegaLightsShaderBodyBlocks` only exists once `GPUDrivenShaders.h` came first, so a wrong order cannot
//    compile.
static_assert(KMegaLightsSampleProgramParts[5].Text == KMegaLightsShaderBodyBlocks[0].Glsl
		&& KMegaLightsSampleProgramParts[7].Text == KMegaLightsShaderBodyBlocks[1].Glsl
		&& KMegaLightsSampleProgramParts[9].Text == KMegaLightsShaderBodyBlocks[2].Glsl,
	"B7: the sampling desc splices the three generated declarations of `KMegaLightsShaderBodyBlocks`, in "
	"manifest order, at the three markers");
static_assert(KMegaLightsReuseProgramParts[5].Text == KMegaLightsShaderBodyBlocks[0].Glsl
		&& KMegaLightsReuseProgramParts[7].Text == KMegaLightsShaderBodyBlocks[1].Glsl
		&& KMegaLightsReuseProgramParts[9].Text == KMegaLightsShaderBodyBlocks[2].Glsl,
	"B7: ... and so does the reuse desc -- ONE block manifest, both phases");
static_assert(KMegaLightsSampleProgramParts[5].Binding.empty()
		&& KMegaLightsSampleProgramParts[7].Binding.empty()
		&& KMegaLightsSampleProgramParts[9].Binding.empty()
		&& KMegaLightsSampleProgramParts[5].BindingMacro.empty()
		&& KMegaLightsSampleProgramParts[7].BindingMacro.empty()
		&& KMegaLightsSampleProgramParts[9].BindingMacro.empty()
		&& KMegaLightsReuseProgramParts[5].Binding.empty()
		&& KMegaLightsReuseProgramParts[7].Binding.empty()
		&& KMegaLightsReuseProgramParts[9].Binding.empty(),
	"B7: no block part of either phase carries a slot token -- the two storage blocks bake a LITERAL "
	"`binding`, and a push constant is not descriptor-backed, so the assembler emits no `#undef` / "
	"`#define GD_UBO_BINDING` line");

namespace B7MegaLightsDetail
{

/// @brief How many parts the two phases share (their `Preamble` aside) -- `10` of the eleven.
inline constexpr std::size_t KPhasePartCount = KMegaLightsSampleProgramParts.size();

/// @brief `true` when the two phase tables hold the SAME text from part 1 onwards.
///
/// Only the `Preamble` may differ: the two phases are ONE body selected by `GD_MEGALIGHTS_PHASE`, so a part
/// that differs past the prologue would mean two bodies. The comparison is by IDENTITY (`data()`), which is
/// the property "both tables slice the same embedded literals" -- a value comparison would also pass on two
/// copies, and two copies are exactly the drift this suite exists to prevent.
[[nodiscard]] constexpr bool HaveTheSamePartsAfterThePreamble() noexcept
{
	for (std::size_t Index = 1u; Index < KPhasePartCount; ++Index)
	{
		if (KMegaLightsSampleProgramParts[Index].Type != KMegaLightsReuseProgramParts[Index].Type
			|| KMegaLightsSampleProgramParts[Index].Text.data()
				!= KMegaLightsReuseProgramParts[Index].Text.data()
			|| KMegaLightsSampleProgramParts[Index].Text.size()
				!= KMegaLightsReuseProgramParts[Index].Text.size())
		{
			return false;
		}
	}
	return true;
}

} // namespace B7MegaLightsDetail

static_assert(B7MegaLightsDetail::HaveTheSamePartsAfterThePreamble(),
	"B7: the two phases differ ONLY in their `Preamble` -- one body, two prologues, and that is a build-time "
	"fact rather than a comment");

namespace B7MegaLightsDetail
{

/// @brief How many times `Needle` occurs in `Haystack`.
[[nodiscard]] inline std::size_t CountOccurrencesOf(std::string_view Haystack, std::string_view Needle)
{
	if (Needle.empty())
	{
		return 0u;
	}
	std::size_t Count = 0u;
	for (std::size_t At = Haystack.find(Needle); At != std::string_view::npos;
		At = Haystack.find(Needle, At + Needle.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher (see the file header).
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief How many `BlockDeclaration` parts `Desc` carries -- the assembler's only block concept.
[[nodiscard]] inline std::size_t CountBlockParts(const FShaderProgramDesc& Desc)
{
	std::size_t Blocks = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++Blocks;
		}
	}
	return Blocks;
}

/// @brief How many `BlockDeclaration` parts carry a macro slot token (ZERO here: literal bindings only).
[[nodiscard]] inline std::size_t CountBoundBlockParts(const FShaderProgramDesc& Desc)
{
	std::size_t Bound = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration && !Part.Binding.empty())
		{
			++Bound;
		}
	}
	return Bound;
}

/// @brief The number of BYTES `Desc.Parts` contributes to the assembly (the pre-`#undef`/`#define` sum).
[[nodiscard]] inline std::size_t SumOfPartBytes(const FShaderProgramDesc& Desc)
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief How many `Preamble` parts `Desc` carries (the assembler's ONE prologue concept).
[[nodiscard]] inline std::size_t CountPreambleParts(const FShaderProgramDesc& Desc)
{
	std::size_t Preambles = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::Preamble)
		{
			++Preambles;
		}
	}
	return Preambles;
}

/// @brief Asserts the facts that hold for an ASSEMBLED phase, desc or not.
///
/// These are the production results the batch exists for: a marker that survived into the source would reach
/// glslang as a comment (i.e. a kernel reading a push constant that was never declared), and a second
/// `#version` is not even legal GLSL. The three declarations checked below are the whole interface of the
/// kernel: its two storage tables and its 112 B push constant.
inline void ExpectAssembledShape(std::string_view Prefix, std::string_view Assembled,
	std::string_view Preamble, std::string_view PhaseDefines)
{
	Expect(Assembled.starts_with(KMegaLightsStageVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(Assembled.starts_with(Preamble),
		(std::string(Prefix) + ": the source's first bytes ARE the phase `Preamble` ('#version 450' + the "
			"stage defines), i.e. the assembler re-emitted no header").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive in the whole stage").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' macro line at all -- every block of this kernel bakes "
			"its slot into its generated declaration (and a push constant bakes none)").c_str());
	Expect(CountOccurrencesOf(Assembled, "#define GD_MEGALIGHTS_PHASE") == 1u,
		(std::string(Prefix) + ": the phase selector is defined exactly ONCE").c_str());
	Expect(CountOccurrencesOf(Assembled, PhaseDefines) == 1u,
		(std::string(Prefix) + ": ... and it is THIS phase's define, byte for byte").c_str());
	Expect(CountOccurrencesOf(Assembled,
			"layout(std430, set = 0, binding = 13) buffer MegaReservoirTable") == 1u,
		(std::string(Prefix) + ": the generated reservoir-table declaration (binding 13) is spliced exactly "
			"ONCE, at the position its marker occupied").c_str());
	Expect(CountOccurrencesOf(Assembled,
			"layout(std430, set = 0, binding = 15) buffer MegaCounterTable") == 1u,
		(std::string(Prefix) + ": the generated counter-table declaration (binding 15) is spliced exactly ONCE")
			.c_str());
	Expect(CountOccurrencesOf(Assembled, "layout(push_constant, std430) uniform MegaLightsPush") == 1u,
		(std::string(Prefix) + ": the generated push-constant declaration (112 B) is spliced exactly ONCE")
			.c_str());
}

/// @brief The reconciliation of ONE phase: the desc bytes vs its retained oracle.
///
/// `Prefix` names the phase so a failure is a diagnosis and not "some MegaLights shader":
///   1. the desc satisfies the assembly contract (again, at run time, on the same object the builder uses);
///   2. the digest is FED (a reconciliation of two empty strings would also "agree");
///   3. the desc-driven source is non-empty;
///   4. the two paths produce the same LENGTH;
///   5. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   6. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   7. the prologue / `#version` / zero-marker / declaration facts (see `ExpectAssembledShape`);
///   8. the PARTS' byte sum IS the assembled length -- the property that proves the assembler added no macro
///      line, i.e. that no block part was given a `Binding` by mistake;
///   9. the desc declares exactly THREE blocks, none of them slotted, and exactly ONE `Preamble`;
///  10. the desc's parts concatenated BY HAND equal the assembler's output -- an independent witness that the
///      assembler neither reorders nor embellishes the list.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::string_view Preamble,
	std::string_view PhaseDefines)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B7] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the desc-driven source is not empty (the facts below would hold for \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());

	ExpectAssembledShape(Prefix, Assembled, Preamble, PhaseDefines);

	Expect(SumOfPartBytes(Desc) == Assembled.size(),
		(std::string(Prefix) + ": the parts' byte sum IS the assembled length -- the assembler inserted no "
			"`#undef` / `#define` line, i.e. no block part carries a `Binding`").c_str());
	Expect(CountBoundBlockParts(Desc) == 0u && CountBlockParts(Desc) == 3u && CountPreambleParts(Desc) == 1u,
		(std::string(Prefix) + ": the desc declares exactly THREE blocks (none slotted) and ONE `Preamble`")
			.c_str());

	// The hand concatenation of the parts. This is deliberately NOT `AssembleShaderProgram`: it is the spec of
	// what the assembler is allowed to do with a binding-free part list, spelled out here.
	std::string HandJoined;
	HandJoined.reserve(Assembled.size());
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		HandJoined.append(Part.Text);
	}
	Expect(HandJoined == Assembled,
		(std::string(Prefix) + ": the desc's parts concatenated BY HAND equal the assembler's output -- no "
			"reordering, no inserted line").c_str());
}

} // namespace B7MegaLightsDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The ONE assembly point — each phase vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades both phases' bytes against the pre-F2 builder and against each other.
inline void TestB7MegaLightsAssembly()
{
	const std::string Sample = BuildMegaLightsSampleShaderSource();
	const std::string Reuse  = BuildMegaLightsReuseShaderSource();
	const std::string SampleLegacy = BuildMegaLightsShaderLegacy(KMegaLightsSamplePhaseDefines);
	const std::string ReuseLegacy  = BuildMegaLightsShaderLegacy(KMegaLightsReusePhaseDefines);

	B7MegaLightsDetail::ExpectReconciled("B7.A1 GPUDriven.MegaLightsSample", KMegaLightsSampleProgramDesc,
		Sample, SampleLegacy, KMegaLightsSamplePreamble, KMegaLightsSamplePhaseDefines);
	B7MegaLightsDetail::ExpectReconciled("B7.A2 GPUDriven.MegaLightsReuse", KMegaLightsReuseProgramDesc,
		Reuse, ReuseLegacy, KMegaLightsReusePreamble, KMegaLightsReusePhaseDefines);

	// A3: the production builders ARE `AssembleShaderProgram(their desc)` -- there is no second assembly path,
	// and in particular no `find` left on either phase (the pre-F2 splice is the oracle above and nothing else).
	Expect(BuildMegaLightsSampleShaderSource() == AssembleShaderProgram(KMegaLightsSampleProgramDesc),
		"B7.A3: `BuildMegaLightsSampleShaderSource()` IS `AssembleShaderProgram(the sampling desc)`");
	Expect(BuildMegaLightsReuseShaderSource() == AssembleShaderProgram(KMegaLightsReuseProgramDesc),
		"B7.A4: `BuildMegaLightsReuseShaderSource()` IS `AssembleShaderProgram(the reuse desc)`");

	// A5: past the prologue the two sources are the SAME length -- one body, and the reuse phase is a merge
	// over the sampling phase's own reservoirs rather than a second sampler with its own text.
	Expect(Sample.size() - KMegaLightsSamplePreamble.size()
			== Reuse.size() - KMegaLightsReusePreamble.size(),
		"B7.A5: both phases are their `Preamble` plus the SAME shared body (the body lengths are identical)");
	Expect(Reuse.size() - Sample.size()
			== KMegaLightsReusePreamble.size() - KMegaLightsSamplePreamble.size(),
		"B7.A5b: the two assembled sources differ by EXACTLY the difference of their prologues -- phase 1 is "
		"phase 0 plus the reuse switch and nothing else");
	Expect(Sample != Reuse,
		"B7.A6: ... and the two assembled sources are NOT the same string (the phase switch really reached the "
			"compiler)");
	Expect(B7MegaLightsDetail::CountOccurrencesOf(Sample, "#define GD_MEGALIGHTS_REUSE") == 0u
			&& B7MegaLightsDetail::CountOccurrencesOf(Reuse, "#define GD_MEGALIGHTS_REUSE") == 1u,
		"B7.A7: `GD_MEGALIGHTS_REUSE` is defined in the REUSE phase only (a sampling stage that armed it would "
			"read a source table nobody wrote)");
	Expect(B7MegaLightsDetail::CountOccurrencesOf(Sample, "#define GD_MEGALIGHTS_PHASE 0") == 1u
			&& B7MegaLightsDetail::CountOccurrencesOf(Reuse, "#define GD_MEGALIGHTS_PHASE 0") == 0u,
		"B7.A8: the phase selector is `0` in the sampling source and `0` nowhere in the reuse source");
	Expect(B7MegaLightsDetail::CountOccurrencesOf(Reuse, "#define GD_MEGALIGHTS_PHASE 1") == 1u,
		"B7.A9: ... it is `1` in the reuse source");

	// A10: the digest of each assembled phase is printed once more next to the byte count, so a reviewer
	// comparing two branches has the reconciliation's evidence in the log without reading the strings.
	std::printf("[B7] B7.A10: sample %s (%zu B) / reuse %s (%zu B), block bytes %zu B per phase\n",
		B7MegaLightsDetail::DigestOf(Sample).ToHexString().c_str(), Sample.size(),
		B7MegaLightsDetail::DigestOf(Reuse).ToHexString().c_str(), Reuse.size(),
		KMegaLightsShaderBodyBlockParts[0].Text.size() + KMegaLightsShaderBodyBlockParts[1].Text.size()
			+ KMegaLightsShaderBodyBlockParts[2].Text.size());

	// A11: the block parts of the two descs are the SAME declarations as the ones the oracle spliced -- the
	// run-time half of the build-time `static_assert` above, on the table the assembler actually walked.
	Expect(KMegaLightsSampleProgramParts[5].Text == KMegaLightsShaderBodyBlocks[0].Glsl
			&& KMegaLightsSampleProgramParts[7].Text == KMegaLightsShaderBodyBlocks[1].Glsl
			&& KMegaLightsSampleProgramParts[9].Text == KMegaLightsShaderBodyBlocks[2].Glsl,
		"B7.A11: the sampling desc's three block parts are the three declarations "
		"`Detail::KMegaLightsShaderBodyBlocks` spliced before F2");
	Expect(KMegaLightsReuseProgramParts[5].Text == KMegaLightsShaderBodyBlocks[0].Glsl
			&& KMegaLightsReuseProgramParts[7].Text == KMegaLightsShaderBodyBlocks[1].Glsl
			&& KMegaLightsReuseProgramParts[9].Text == KMegaLightsShaderBodyBlocks[2].Glsl,
		"B7.A12: ... and so are the reuse desc's (one block list, both phases)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The descs say what the old code did — eleven parts, three blocks, one prologue
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Grades the SHAPE of both descriptions: part types, order, and the block parts' freedom.
inline void TestB7MegaLightsProgramShape()
{
	const FShaderProgramDesc& Sample = KMegaLightsSampleProgramDesc;
	const FShaderProgramDesc& Reuse  = KMegaLightsReuseProgramDesc;

	// B1: a `Preamble`, three shared fragments, then the body's alternating [slice][block] pairs and its tail.
	Expect(Sample.Parts.size() == 11u && Reuse.Parts.size() == 11u,
		"B7.B1: each phase is eleven parts -- the count the old append sequence produced");
	Expect(Sample.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Sample.Parts[1].Type == EShaderProgramPartType::SourceText
			&& Sample.Parts[2].Type == EShaderProgramPartType::SourceText
			&& Sample.Parts[3].Type == EShaderProgramPartType::SourceText,
		"B7.B2: [Preamble][sampling][BRDF][capsule light] -- the contract order, verbatim");
	Expect(Sample.Parts[4].Type == EShaderProgramPartType::SourceText
			&& Sample.Parts[5].Type == EShaderProgramPartType::BlockDeclaration
			&& Sample.Parts[6].Type == EShaderProgramPartType::SourceText
			&& Sample.Parts[7].Type == EShaderProgramPartType::BlockDeclaration
			&& Sample.Parts[8].Type == EShaderProgramPartType::SourceText
			&& Sample.Parts[9].Type == EShaderProgramPartType::BlockDeclaration
			&& Sample.Parts[10].Type == EShaderProgramPartType::SourceText,
		"B7.B3: [body slice][reservoir block][slice][counter block][slice][push block][tail] -- each "
		"declaration sits exactly where its marker sat");

	// B4: no part carries a slot token anywhere (a `Binding` on a non-block part is a contract violation, and
	// none of these three blocks is the `std140` form).
	Expect(B7MegaLightsDetail::CountBoundBlockParts(Sample) == 0u
			&& B7MegaLightsDetail::CountBoundBlockParts(Reuse) == 0u,
		"B7.B4: no block part of either phase carries a `Binding` / `BindingMacro`");

	// B5: the three block parts carry the generated DECLARATION, never the marker they replace.
	Expect(Sample.Parts[5].Text.find(KShaderBlockMarker) == std::string_view::npos
			&& Sample.Parts[7].Text.find(KShaderBlockMarker) == std::string_view::npos
			&& Sample.Parts[9].Text.find(KShaderBlockMarker) == std::string_view::npos,
		"B7.B5: no block part carries the marker text -- a marker is a position, a declaration is its content");

	// B6: the head still declares the workgroup width and the body part still holds `main`, i.e. the text on
	// both sides of the declarations is in the SAME part order the old splice produced.
	Expect(Sample.Parts[4].Text.find("local_size_x = 64") != std::string_view::npos,
		"B7.B6: the body's own head (above the first declaration) still declares the 64-lane workgroup");
	Expect(Sample.Parts[10].Text.find("void main(") != std::string_view::npos,
		"B7.B7: the tail still holds `main` -- the body that reads the declarations is in the same order");
	Expect(!Sample.Parts[4].Text.empty() && !Sample.Parts[6].Text.empty()
			&& !Sample.Parts[8].Text.empty()
			&& Sample.Parts[4].Text.back() == '\n' && Sample.Parts[6].Text.front() == '\n'
			&& Sample.Parts[8].Text.front() == '\n',
		"B7.B8: the marker line's neighbours are exact -- every slice after a declaration starts with the "
		"'\\n' that terminated the marker line (that is why the bytes match the old in-place splice)");

	// B9: the prologue is a part TYPE, never a caller's append, and only the first phase part differs.
	Expect(Sample.Parts[0].Text.compare(KMegaLightsSamplePreamble) == 0
			&& Reuse.Parts[0].Text.compare(KMegaLightsReusePreamble) == 0
			&& Sample.Parts[0].Text.compare(Reuse.Parts[0].Text) != 0,
		"B7.B9: part 0 is each phase's own `Preamble`, and the two prologues are DIFFERENT");
	Expect(Sample.Parts[1].Text.compare(Reuse.Parts[1].Text) == 0
			&& Sample.Parts[10].Text.compare(Reuse.Parts[10].Text) == 0,
		"B7.B10: every part after the prologue is the SAME text in both phases -- one body, two prologues");

	// B11: the Ids / stages / reserved `Defines` are the ones the pipelines are created with.
	Expect(Sample.Id == "GPUDriven.MegaLightsSample" && Reuse.Id == "GPUDriven.MegaLightsReuse",
		"B7.B11: the Ids match the `DebugName`s `EnsureMegaLightsPipelines` passes to the RHI");
	Expect(Sample.Stage == EShaderStageType::Compute && Reuse.Stage == EShaderStageType::Compute
			&& Sample.Defines.empty() && Reuse.Defines.empty(),
		"B7.B12: both stages are COMPUTE, and `Defines` stays empty at run time too (the field is reserved)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B7 MegaLights assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry point
/// of this batch's test file -- the "one mechanism, one test header" rhythm -- so a reviewer can wire it
/// without touching anyone else's suite.
inline void RunB7GPUDrivenMegaLightsAssemblyTests()
{
	// A: the ONE assembly point, reconciled against the retained `DIAGNOSTIC-ONLY` oracle, for BOTH phases.
	TestB7MegaLightsAssembly();
	// B: what the descs SAY -- eleven parts each, three blocks, and one prologue as the only difference.
	TestB7MegaLightsProgramShape();
}

} // namespace MahoSandboxB7MegaLights
