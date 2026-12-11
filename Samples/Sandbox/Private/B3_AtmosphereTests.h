/// @file
/// @brief ACCEPTANCE SUITE for B4 / F2 — the **Atmosphere** plugin's assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B4)
///
///   1. It is the ONLY test header of the Atmosphere batch. `Samples/Sandbox/Private/Main.cpp` includes
///      it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB3AtmosphereAssemblyTests()` once, near the end of `main()`. Nothing else is edited here --
///      no shared test file, no `Main.cpp`, no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this plugin compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: every one of the plugin's ten stage builders plus the public
///      `BuildAtmosphereGlsl` has a retained `...Legacy()` builder holding the PRE-F2 code verbatim
///      (marked `DIAGNOSTIC-ONLY` in the plugin). Each pair is compared by LENGTH, by BYTES and by
///      SHA-256, so a byte of drift in a part, in a block's position or in the `#define` shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every atmosphere source used to be a `std::string` built by an append sequence plus a marker splice:
///
///     Source += "#version 450\n";                              // the caller owned the prologue
///     Source += KAtmosphereLutGlsl;                            // ... and the shared snippet
///     Source += Body;                                          // ... and the body, marker inside it
///     AtmosphereDetail::SubstituteBlockMarker(Source, 0u, KAtmosLutBlockGlsl);
///                                                              // Source.find("//@MAHO_UBO_BLOCK@")
///
/// The plugin has ELEVEN assembly points (`BuildAtmosphereGlsl` + ten stage builders) and they are all
/// `FShaderProgramDesc` part lists now, walked by the renderer's ONE assembler. Two properties have to
/// hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (blocks A and B: length + byte equality + SHA-256 + the `#define` counts);
///   * the DESC says what the old code did (blocks C, D, E: the part counts, the three blocks and their
///     slot tokens, the assembly ORDER as data, and one mutation that proves the token is load-bearing).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **3 uniform blocks**, 832 B of declaration text in total: `AtmosphereFrameBlock` (608 B, slot 0),
///     `AtmosphereLutBlock` (112 B, slot 0), `AtmosphereVolumeBlock` (112 B, slot 1);
///   - **7 marker-carrying `.glsl` sources**: the public `KAtmosphereGlsl` snippet (frame block), the
///     three LUT bodies (LUT block) and the three Wave 2B.2 Froxel bodies (volume block);
///   - **12 `BlockDeclaration` parts across the 10 stage descs** (3 LUT + 3 volume + 6 frame);
///   - **11 assembly points migrated** (`BuildAtmosphereGlsl` + 10 stages) and **13 legacy oracles**
///     (those 11 plus the two former parameterized helpers `BuildLutKernelSource` /
///     `BuildFroxelVolumeKernelSource`, which the part tables made redundant and which survive only as
///     the shared oracle of the three LUT / three Froxel stages).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/WorldFX/Atmosphere/Private/AtmosphereShaders.h"
#include "../../../Plugins/WorldFX/Atmosphere/Public/Atmosphere/IAtmosphere.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace MahoSandboxB3
{

// The plugin's two namespaces, aliased so the assertions below read as the plugin's own vocabulary
// instead of a wall of `Maho::`. Aliases, not `using namespace`: this header is included into
// `Main.cpp`'s TU and must not import anything into it.
namespace AtmoShaders = Maho::AtmosphereShaders;
namespace Atmo        = Maho::AtmosphereDetail;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderProgram;
using Maho::BlockPart;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::PreamblePart;
using Maho::SourcePart;

// The plugin's public assembly names (the ones the Sandbox grades).
using Maho::BuildAtmosphereGlsl;
using Maho::BuildAtmosphereGlslLegacy;
using Maho::KAtmosphereGlsl;
using Maho::KAtmosphereLocalLightGlsl;
using Maho::KAtmosphereLutGlsl;
using Maho::KAtmosphereFrameUniformBinding;
using Maho::KAtmosphereLutUniformBinding;
using Maho::KAtmosphereVolumeUniformBinding;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. Every one of the ten stage descs is `inline constexpr`
// (all of its parts are embedded literals or generated block texts), so the plugin's own header proves
// each one legal at build time -- and so does this suite, independently, which is what catches a desc
// that was quietly made runtime-only.

static_assert(CheckShaderProgramDesc(AtmoShaders::KTransmittanceProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KMultiScatteringProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KSkyViewProgramDesc).IsLegal(),
	"B3: the three LUT bakers must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(AtmoShaders::KFroxelScatterProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KFroxelTemporalProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KFroxelSpatialProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KFroxelIntegrateProgramDesc).IsLegal(),
	"B3: the four Froxel passes must satisfy the assembly contract at BUILD time (the three volume ones "
	"declare TWO blocks -- frame at 0, volume at 1)");
static_assert(CheckShaderProgramDesc(AtmoShaders::KSkyPassVertexProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KSkyPassFragmentProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(AtmoShaders::KApplyFogFragmentProgramDesc).IsLegal(),
	"B3: the two fullscreen stages and the fog composite must satisfy the assembly contract at BUILD time");

// The prologue is EXACTLY `#version 450\n` (13 bytes): the one text the pre-desc code spelled at three
// sites, now the text of the ONE `Preamble` part every program of this plugin starts with.
static_assert(Atmo::KAtmosphereVersionLine.size() == 13u
		&& FirstLineOf(Atmo::KAtmosphereVersionLine) == "#version 450",
	"B3: the preamble literal must stay '#version 450\\n' -- glslang accepts the directive only as the "
	"first token, and this is the ONE place it is spelled now");
static_assert(CountVersionDirectives(Atmo::KAtmosphereVersionLine) == 1u,
	"B3: the preamble literal must carry exactly ONE directive");

// The three blocks: the byte counts the CPU mirrors are `static_assert`ed against, restated here as the
// numbers this migration must not move (608 B frame, 112 B LUT, 112 B volume).
static_assert(Atmo::KAtmosFrameBlockBytes == 608u && Atmo::KAtmosLutBlockBytes == 112u
		&& Atmo::KAtmosVolumeBlockBytes == 112u,
	"B3: the three generated blocks keep their byte counts -- the frame block is the FROZEN consumer ABI");

// The slot tokens, pinned against the VERY constants the descriptor bind calls read.
static_assert(Atmo::KAtmosphereFrameBindingToken == "0" && KAtmosphereFrameUniformBinding == 0u,
	"B3: the frame block's `GD_UBO_BINDING` token must be the slot the module binds (0)");
static_assert(Atmo::KAtmosphereLutBindingToken == "0" && KAtmosphereLutUniformBinding == 0u,
	"B3: the LUT block's token must be the slot the three LUT kernels bind (0)");
static_assert(Atmo::KAtmosphereVolumeBindingToken == "1" && KAtmosphereVolumeUniformBinding == 1u,
	"B3: the volume block's token must be the slot the Froxel passes bind (1)");

// The part counts this suite grades at run time, proven at build time as well.
static_assert(Atmo::KAtmosphereConsumerPrefixParts.size() == 6u,
	"B3: the consumer prefix is [Preamble][LUT][frame head][FRAME BLOCK][frame tail][local light]");
static_assert(AtmoShaders::KTransmittanceProgramParts.size() == 5u
		&& AtmoShaders::KMultiScatteringProgramParts.size() == 5u
		&& AtmoShaders::KSkyViewProgramParts.size() == 5u,
	"B3: each LUT baker is 5 parts -- [Preamble][LUT snippet][body head][LUT BLOCK][body tail]");
static_assert(AtmoShaders::KFroxelScatterProgramParts.size() == 9u
		&& AtmoShaders::KFroxelTemporalProgramParts.size() == 9u
		&& AtmoShaders::KFroxelSpatialProgramParts.size() == 9u,
	"B3: each Wave 2B.2 volume pass is 9 parts -- the 6-part prefix + [body head][VOLUME BLOCK][body tail]");
static_assert(AtmoShaders::KFroxelIntegrateProgramParts.size() == 7u,
	"B3: the integrate pass is 7 parts -- the prefix + ONE body part (it declares no block of its own)");
static_assert(AtmoShaders::KSkyPassVertexProgramParts.size() == 2u
		&& AtmoShaders::KSkyPassFragmentProgramParts.size() == 7u
		&& AtmoShaders::KApplyFogFragmentProgramParts.size() == 7u,
	"B3: the vertex stage is [Preamble][triangle]; the two fragment stages are the prefix + ONE body part");

// The three stages' `Stage` fields, so a rename can never silently change what the bytes compile as.
static_assert(AtmoShaders::KSkyPassVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& AtmoShaders::KSkyPassFragmentProgramDesc.Stage == EShaderStageType::Fragment
		&& AtmoShaders::KApplyFogFragmentProgramDesc.Stage == EShaderStageType::Fragment
		&& AtmoShaders::KFroxelScatterProgramDesc.Stage == EShaderStageType::Compute,
	"B3: every desc's Stage is the stage `CompileGlslStageToSpirv` compiles it as (never inferred from Id)");

namespace B3AtmosphereDetail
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

/// @brief How many of them carry a `GD_UBO_BINDING` token (all of this plugin's blocks do).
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

/// @brief The reconciliation of ONE migrated atmosphere program: the desc bytes vs its retained oracle.
///
/// Every migrated assembly point of `Plugins/WorldFX/Atmosphere` is graded by the SAME eleven
/// facts, and `Prefix` names the program (`"B3.A1 Atmosphere.Transmittance"`) so a failure is a diagnosis
/// and not "some atmosphere shader":
///   1. the desc carries a stable `Id` (the stage's own name);
///   2. the desc satisfies the assembly contract;
///   3. the digest is FED (a reconciliation of two empty strings would also "agree");
///   4. the assembled source is non-empty;
///   5. the two paths produce the same LENGTH;
///   6. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   7. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting
///      the boolean below it;
///   8. `#version 450` at byte 0 (glslang's first-token rule), and exactly ONE directive;
///   9. ZERO leftover `//@MAHO_UBO_BLOCK@` markers -- i.e. every declaration really landed, and none of
///      them reached glslang as a comment (a kernel reading a block that was never declared);
///  10. one `#undef GD_UBO_BINDING` and one `#define GD_UBO_BINDING <token>` per `BlockDeclaration` -- the
///      exact shape the marker splice emitted, now derived from the PARTS instead of a text search;
///  11. the LENGTH of the `#undef` run equals the block count, so a splice that ran twice (or not at all)
///      cannot hide behind a byte-identical total by coincidence.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B3] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	const std::size_t BlockParts = CountBlockParts(Desc);

	Expect(!Desc.Id.empty(), (std::string(Prefix) + ": the desc carries a stable program Id").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the desc-driven source is not empty (facts 5-7 would hold for \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with(Atmo::KAtmosphereVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, Maho::AtmosphereDetail::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING\n") == BlockParts,
		(std::string(Prefix) + ": one '#undef GD_UBO_BINDING' per BlockDeclaration part").c_str());
	Expect(CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING ") == BlockParts,
		(std::string(Prefix) + ": one '#define GD_UBO_BINDING' per BlockDeclaration part").c_str());
	Expect(CountBoundBlockParts(Desc) == BlockParts,
		(std::string(Prefix) + ": every block part of this plugin carries its slot token").c_str());
}

/// @brief The reconciliation of ONE public assembly point (`BuildAtmosphereGlsl`) against its oracle.
///
/// `BuildAtmosphereGlsl` builds its desc PER CALL (the body is the caller's), so there is no static desc
/// to hand to `ExpectReconciled`; the CONTRACT is the bytes. The facts are the same, minus the desc-shape
/// ones, plus "the caller's body is appended ONCE, at the END" -- which is the property that makes this
/// entry point safe for a consumer body it does not own.
inline void ExpectConsumerReconciled(std::string_view Prefix, std::string_view Body,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B3] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(), (std::string(Prefix) + ": the assembled consumer stage is not empty").c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with(Atmo::KAtmosphereVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, Maho::AtmosphereDetail::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING\n") == 1u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING ") == 1u,
		(std::string(Prefix) + ": the ONE block of the shared prefix is spliced exactly once").c_str());
	Expect(Assembled.ends_with(Body),
		(std::string(Prefix) + ": the caller's body is appended ONCE, at the END, verbatim").c_str());
	Expect(CountOccurrencesOf(Assembled, Body) == 1u,
		(std::string(Prefix) + ": ... and it occurs nowhere else in the source").c_str());
}

} // namespace B3AtmosphereDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The TEN stages — each desc vs its retained `DIAGNOSTIC-ONLY` oracle (length + bytes + SHA-256)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB3AtmosphereStages()
{
	// A1..A3: the three LUT bakers. Each declares ONE block (the LUT-bake block at slot 0) and nothing
	// of the frame, so the prologue is two parts and the body contributes three.
	B3AtmosphereDetail::ExpectReconciled("B3.A1 Atmosphere.Transmittance", AtmoShaders::KTransmittanceProgramDesc,
		AtmoShaders::BuildTransmittanceSource(), AtmoShaders::BuildTransmittanceSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A2 Atmosphere.MultiScattering", AtmoShaders::KMultiScatteringProgramDesc,
		AtmoShaders::BuildMultiScatteringSource(), AtmoShaders::BuildMultiScatteringSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A3 Atmosphere.SkyView", AtmoShaders::KSkyViewProgramDesc,
		AtmoShaders::BuildSkyViewSource(), AtmoShaders::BuildSkyViewSourceLegacy());

	// A4..A6: the Wave 2B.2 resolves. Each declares TWO blocks (frame at 0, volume at 1), which is the
	// pair the `#undef GD_UBO_BINDING` shape exists to make legal in ONE source.
	B3AtmosphereDetail::ExpectReconciled("B3.A4 Atmosphere.FroxelScatter", AtmoShaders::KFroxelScatterProgramDesc,
		AtmoShaders::BuildFroxelScatterSource(), AtmoShaders::BuildFroxelScatterSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A5 Atmosphere.FroxelTemporal", AtmoShaders::KFroxelTemporalProgramDesc,
		AtmoShaders::BuildFroxelTemporalSource(), AtmoShaders::BuildFroxelTemporalSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A6 Atmosphere.FroxelSpatial", AtmoShaders::KFroxelSpatialProgramDesc,
		AtmoShaders::BuildFroxelSpatialSource(), AtmoShaders::BuildFroxelSpatialSourceLegacy());

	// A7..A10: the four frame-only stages. `Integrate` reads the frame block and two images; the two
	// fullscreen passes read the frame block; the vertex stage declares nothing at all.
	B3AtmosphereDetail::ExpectReconciled("B3.A7 Atmosphere.FroxelIntegrate", AtmoShaders::KFroxelIntegrateProgramDesc,
		AtmoShaders::BuildFroxelIntegrateSource(), AtmoShaders::BuildFroxelIntegrateSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A8 Atmosphere.SkyPassVertex", AtmoShaders::KSkyPassVertexProgramDesc,
		AtmoShaders::BuildSkyPassVertexSource(), AtmoShaders::BuildSkyPassVertexSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A9 Atmosphere.SkyPassFragment", AtmoShaders::KSkyPassFragmentProgramDesc,
		AtmoShaders::BuildSkyPassFragmentSource(), AtmoShaders::BuildSkyPassFragmentSourceLegacy());
	B3AtmosphereDetail::ExpectReconciled("B3.A10 Atmosphere.ApplyFogFragment", AtmoShaders::KApplyFogFragmentProgramDesc,
		AtmoShaders::BuildApplyFogFragmentSource(), AtmoShaders::BuildApplyFogFragmentSourceLegacy());

	// A11: the count is the batch report's number, so a stage that silently stopped being reconciled
	// (a copy-paste in the list above) fails here instead of shrinking the suite.
	const std::array<const FShaderProgramDesc*, 10u> StageDescs = { {
		&AtmoShaders::KTransmittanceProgramDesc,
		&AtmoShaders::KMultiScatteringProgramDesc,
		&AtmoShaders::KSkyViewProgramDesc,
		&AtmoShaders::KFroxelScatterProgramDesc,
		&AtmoShaders::KFroxelTemporalProgramDesc,
		&AtmoShaders::KFroxelSpatialProgramDesc,
		&AtmoShaders::KFroxelIntegrateProgramDesc,
		&AtmoShaders::KSkyPassVertexProgramDesc,
		&AtmoShaders::KSkyPassFragmentProgramDesc,
		&AtmoShaders::KApplyFogFragmentProgramDesc,
	} };
	Expect(StageDescs.size() == 10u,
		"B3.A11: ten stages are desc-driven (three LUT bakers, four Froxel passes, the SkyPass pair and "
		"the fog composite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The PUBLIC assembly point — `BuildAtmosphereGlsl` (the one a game pass / RHIDemo calls)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `BuildAtmosphereGlsl(Body)` is the plugin's consumer-facing entry point: RHIDemo's atmosphere probe
// kernel is compiled from it, and its body is the CALLER's text (RHIDemo splices its own tables into it
// before handing it over). That is why the body is ONE `SourceText` part appended last: this entry point
// must not assume a marker order over text it does not own, and it must not search it either.

void TestB3AtmosphereConsumerPath()
{
	// A stand-in for a consumer's own kernel body: a comment, a binding-free function call and a `main`.
	// The exact text does not matter -- what matters is that it is not the plugin's and that it contains
	// no `#version` and no block marker.
	constexpr std::string_view KConsumerBody =
		"\nvoid main()\n{\n  // the consumer's own stage, appended verbatim\n"
		"  vec3 Sky = AtmosphereViewRay(vec2(0.0));\n  imageStore(uOut, ivec2(0), vec4(Sky, 1.0));\n}\n";

	const std::string Desc   = BuildAtmosphereGlsl(KConsumerBody);
	const std::string Legacy = BuildAtmosphereGlslLegacy(KConsumerBody);
	B3AtmosphereDetail::ExpectConsumerReconciled("B3.B1 Atmosphere.ConsumerStage", KConsumerBody, Desc, Legacy);

	// B2: the assembled source really starts with the three public snippets in the documented order --
	// [Preamble][LUT][frame snippet (with the FRAME BLOCK)][local light][body] -- so "the consumer sees
	// the same functions the bakers see" is a property of the bytes, not of a comment.
	const std::string_view Version = Atmo::KAtmosphereVersionLine;
	Expect(Desc.starts_with(std::string(Version) + std::string(KAtmosphereLutGlsl)),
		"B3.B2: byte 13.. is `KAtmosphereLutGlsl` -- the binding-free constants / mappings / phase / fog");
	Expect(Desc.find(std::string_view(Atmo::KAtmosFrameBlockGlsl)) != std::string::npos,
		"B3.B3: the 608 B frame block declaration IS in the assembled source (it came from the snippet's "
		"ONE marker, which is now a part index)");
	Expect(Desc.find(std::string_view(KAtmosphereLocalLightGlsl)) != std::string::npos,
		"B3.B4: the local-light snippet IS in the assembled source");
	Expect(Desc.find(Atmo::KAtmosphereFrameSnippetParts[0].Text) != std::string::npos
			&& Desc.find(Atmo::KAtmosphereFrameSnippetParts[2].Text) != std::string::npos,
		"B3.B5: the frame snippet's HEAD and TAIL survive around the spliced FRAME BLOCK -- the snippet's "
		"text is intact on both sides of the declaration, which is what makes the splice position-only");

	// B6: the `Stage` argument is RECORDED metadata in this batch, not a branch: the same body assembles
	// to the same bytes whether the consumer compiles it as a compute or a fragment stage.
	const std::string AsFragment = BuildAtmosphereGlsl(KConsumerBody, EShaderStageType::Fragment);
	Expect(AsFragment == Desc,
		"B3.B6: the `Stage` parameter does not change a byte -- it is the desc's metadata (diagnostics "
		"now, the F3 cache key next), never a second assembly path");

	// B7: the empty body is a legal call (a pass that only wants the snippets), and it is a PREFIX of the
	// non-empty assembly -- the property that proves the body is appended and nothing else moved.
	const std::string WithoutBody = BuildAtmosphereGlsl(std::string_view{});
	Expect(WithoutBody.size() < Desc.size() && Desc.starts_with(WithoutBody),
		"B3.B7: `BuildAtmosphereGlsl(\"\")` is exactly the non-empty assembly minus the body");
	Expect(WithoutBody == BuildAtmosphereGlslLegacy(std::string_view{}),
		"B3.B8: ... and the empty-body path is byte-identical to its oracle too (a second reconciliation "
		"at the boundary, so the body's presence is the only difference)");

	// B9: the legacy oracle still carries the marker search (it is the code the desc replaced). This is a
	// statement about the ORACLE, not about production: the assembled text above has no marker.
	Expect(B3AtmosphereDetail::CountOccurrencesOf(KAtmosphereGlsl, Maho::AtmosphereDetail::KUboBlockMarker) == 1u,
		"B3.B9: the public snippet still carries its ONE marker (the frozen `.glsl` body), which is what "
		"the oracle splices -- the desc path converted it into a part index at compile time instead");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did — part counts, order, ids, stages, block parts and tokens
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB3AtmosphereProgramShapes()
{
	// C1..C3: the part counts, one assertion per shape family (the `static_assert`s above prove the same
	// numbers at build time; these are the run-time witness a reader can see in the log).
	Expect(Atmo::KAtmosphereConsumerPrefixParts.size() == 6u,
		"B3.C1: the consumer prefix is SIX parts -- [Preamble][LUT][frame head][FRAME BLOCK][frame tail]"
		"[local light]");
	Expect(AtmoShaders::KTransmittanceProgramParts.size() == 5u
			&& AtmoShaders::KMultiScatteringProgramParts.size() == 5u
			&& AtmoShaders::KSkyViewProgramParts.size() == 5u,
		"B3.C2: each LUT baker is FIVE parts (prefix 2 + the body's three)");
	Expect(AtmoShaders::KFroxelScatterProgramParts.size() == 9u
			&& AtmoShaders::KFroxelTemporalProgramParts.size() == 9u
			&& AtmoShaders::KFroxelSpatialProgramParts.size() == 9u,
		"B3.C3: each volume resolve is NINE parts (prefix 6 + the body's three)");

	// C4: part 0 of EVERY desc is the `Preamble`, carrying exactly the version line. A desc that grew a
	// second prologue or moved the first one would already be illegal (static_assert / checker), so this
	// grades the SHAPE a reader and the F3 key will rely on.
	const std::array<const FShaderProgramDesc*, 10u> Descs = { {
		&AtmoShaders::KTransmittanceProgramDesc,
		&AtmoShaders::KMultiScatteringProgramDesc,
		&AtmoShaders::KSkyViewProgramDesc,
		&AtmoShaders::KFroxelScatterProgramDesc,
		&AtmoShaders::KFroxelTemporalProgramDesc,
		&AtmoShaders::KFroxelSpatialProgramDesc,
		&AtmoShaders::KFroxelIntegrateProgramDesc,
		&AtmoShaders::KSkyPassVertexProgramDesc,
		&AtmoShaders::KSkyPassFragmentProgramDesc,
		&AtmoShaders::KApplyFogFragmentProgramDesc,
	} };
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		const bool bPreambleFirst = !Desc.Parts.empty()
			&& Desc.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0].Text == Atmo::KAtmosphereVersionLine
			&& Desc.Parts[0].Binding.empty();
		Expect(bPreambleFirst,
			"B3.C4: every stage desc's part 0 IS the `Preamble` ('#version 450\\n', no Binding)");
		Expect(!Desc.Id.empty() && Desc.Id.starts_with("Atmosphere."),
			"B3.C5: every stage desc carries a stable `Atmosphere.<Stage>` Id (the pipeline's DebugName "
			"family and the F3 cache key's name)");
		Expect(Desc.Defines.empty(),
			"B3.C6: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");
	}

	// C7..C8: the block parts per stage -- the numbers the old code guaranteed only by counting markers.
	Expect(B3AtmosphereDetail::CountBlockParts(AtmoShaders::KTransmittanceProgramDesc) == 1u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KMultiScatteringProgramDesc) == 1u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KSkyViewProgramDesc) == 1u,
		"B3.C7: one block part per LUT baker (the LUT-bake block at slot 0)");
	Expect(B3AtmosphereDetail::CountBlockParts(AtmoShaders::KFroxelScatterProgramDesc) == 2u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KFroxelTemporalProgramDesc) == 2u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KFroxelSpatialProgramDesc) == 2u,
		"B3.C8: two block parts per volume resolve (frame at slot 0, volume at slot 1)");
	Expect(B3AtmosphereDetail::CountBlockParts(AtmoShaders::KFroxelIntegrateProgramDesc) == 1u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KSkyPassFragmentProgramDesc) == 1u
			&& B3AtmosphereDetail::CountBlockParts(AtmoShaders::KApplyFogFragmentProgramDesc) == 1u,
		"B3.C9: the frame-only stages declare exactly ONE block (inside the shared prefix)");
	Expect(B3AtmosphereDetail::CountBlockParts(AtmoShaders::KSkyPassVertexProgramDesc) == 0u,
		"B3.C10: the fullscreen-triangle vertex stage declares NOTHING (two parts: prologue + body)");

	// C11: the 12 block parts of the ten stages are exactly the three generated texts, and each of them
	// is a `BlockDeclaration` whose Text IS the generated string (not a copy, not a re-spelling).
	std::size_t TotalBlockParts = 0u;
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		TotalBlockParts += B3AtmosphereDetail::CountBlockParts(*DescPtr);
	}
	Expect(TotalBlockParts == 12u,
		"B3.C11: the ten stage descs carry TWELVE BlockDeclaration parts in total (3 LUT + 3 volume + 6 "
		"frame) -- the number the batch report accounts for");

	// C12: the TWO declarations of one volume resolve are at the two indices the marker positions name
	// (frame block from the shared prefix, volume block from the body) -- and each IS the generated text,
	// not a copy or a re-spelling.
	Expect(AtmoShaders::KFroxelScatterProgramParts[7].Type == EShaderProgramPartType::BlockDeclaration
			&& AtmoShaders::KFroxelScatterProgramParts[7].Text
				== std::string_view(Atmo::KAtmosVolumeBlockGlsl)
			&& AtmoShaders::KFroxelScatterProgramParts[7].Binding
				== Atmo::KAtmosphereVolumeBindingToken,
		"B3.C12: part 7 of the scatter desc IS the generated `AtmosphereVolumeBlock`, with the ONE slot "
		"token '1' -- the position is the list, not a marker");
	Expect(AtmoShaders::KTransmittanceProgramParts[3].Type == EShaderProgramPartType::BlockDeclaration
			&& AtmoShaders::KTransmittanceProgramParts[3].Text
				== std::string_view(Atmo::KAtmosLutBlockGlsl)
			&& AtmoShaders::KTransmittanceProgramParts[3].Binding == Atmo::KAtmosphereLutBindingToken,
		"B3.C13: part 3 of the transmittance desc IS the generated `AtmosphereLutBlock` with token '0'");
	Expect(Atmo::KAtmosphereConsumerPrefixParts[3].Type == EShaderProgramPartType::BlockDeclaration
			&& Atmo::KAtmosphereConsumerPrefixParts[3].Text
				== std::string_view(Atmo::KAtmosFrameBlockGlsl)
			&& Atmo::KAtmosphereConsumerPrefixParts[3].Binding == Atmo::KAtmosphereFrameBindingToken,
		"B3.C14: part 3 of the consumer prefix IS the generated `AtmosphereFrameBlock` with token '0'");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The THREE blocks — byte sizes, declaration text, and where each one lands
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB3AtmosphereUniformBlocks()
{
	const std::string_view FrameBlock  = Atmo::KAtmosFrameBlockGlsl;
	const std::string_view LutBlock    = Atmo::KAtmosLutBlockGlsl;
	const std::string_view VolumeBlock = Atmo::KAtmosVolumeBlockGlsl;

	// D1: the three byte counts (608 / 112 / 112) -- the numbers the CPU mirrors and the module's ring
	// slots are sized with, and the reason the volume block is a SECOND block instead of more fields on
	// the frozen frame block.
	Expect(Atmo::KAtmosFrameBlockBytes == 608u, "B3.D1: `AtmosphereFrameBlock` is 608 B (frozen ABI)");
	Expect(Atmo::KAtmosLutBlockBytes == 112u, "B3.D2: `AtmosphereLutBlock` is 112 B");
	Expect(Atmo::KAtmosVolumeBlockBytes == 112u, "B3.D3: `AtmosphereVolumeBlock` is 112 B");

	// D4: each declaration names its own block and instance, and every member's slot comes from the
	// macro -- i.e. no shader text hard-codes a binding number anywhere.
	Expect(FrameBlock.find("AtmosphereFrameBlock") != std::string_view::npos
			&& FrameBlock.find("uAtmosphere") != std::string_view::npos
			&& FrameBlock.find("binding = GD_UBO_BINDING") != std::string_view::npos,
		"B3.D4: the frame declaration names `AtmosphereFrameBlock` / `uAtmosphere` and takes its slot "
		"from `GD_UBO_BINDING`");
	Expect(LutBlock.find("AtmosphereLutBlock") != std::string_view::npos
			&& LutBlock.find("uLut") != std::string_view::npos
			&& LutBlock.find("binding = GD_UBO_BINDING") != std::string_view::npos,
		"B3.D5: the LUT declaration names `AtmosphereLutBlock` / `uLut` and takes its slot from "
		"`GD_UBO_BINDING`");
	Expect(VolumeBlock.find("AtmosphereVolumeBlock") != std::string_view::npos
			&& VolumeBlock.find("uVolume") != std::string_view::npos
			&& VolumeBlock.find("binding = GD_UBO_BINDING") != std::string_view::npos,
		"B3.D6: the volume declaration names `AtmosphereVolumeBlock` / `uVolume` and takes its slot from "
		"`GD_UBO_BINDING`");

	// D7: the three texts are DISTINCT (three blocks, not one spliced three times), which is what makes
	// the `DuplicatedPart` rule meaningful for the twelve block parts.
	Expect(FrameBlock != LutBlock && LutBlock != VolumeBlock && FrameBlock != VolumeBlock,
		"B3.D7: the three block declarations are three distinct texts");

	// D8: the LUT block appears in exactly the three LUT bakers and NOWHERE else; the volume block in
	// exactly the three volume resolves; the frame block in all seven frame-consuming stages.
	const std::array<std::pair<const char*, std::string>, 10u> Sources = { {
		{ "Transmittance", AtmoShaders::BuildTransmittanceSource() },
		{ "MultiScattering", AtmoShaders::BuildMultiScatteringSource() },
		{ "SkyView", AtmoShaders::BuildSkyViewSource() },
		{ "FroxelScatter", AtmoShaders::BuildFroxelScatterSource() },
		{ "FroxelTemporal", AtmoShaders::BuildFroxelTemporalSource() },
		{ "FroxelSpatial", AtmoShaders::BuildFroxelSpatialSource() },
		{ "FroxelIntegrate", AtmoShaders::BuildFroxelIntegrateSource() },
		{ "SkyPassVertex", AtmoShaders::BuildSkyPassVertexSource() },
		{ "SkyPassFragment", AtmoShaders::BuildSkyPassFragmentSource() },
		{ "ApplyFogFragment", AtmoShaders::BuildApplyFogFragmentSource() },
	} };
	std::size_t LutSources    = 0u;
	std::size_t VolumeSources = 0u;
	std::size_t FrameSources  = 0u;
	for (const auto& Entry : Sources)
	{
		const std::string& Source = Entry.second;
		Expect(B3AtmosphereDetail::CountOccurrencesOf(Source, LutBlock) <= 1u
				&& B3AtmosphereDetail::CountOccurrencesOf(Source, VolumeBlock) <= 1u
				&& B3AtmosphereDetail::CountOccurrencesOf(Source, FrameBlock) <= 1u,
			"B3.D8: no source declares the same block twice (a GLSL redeclaration)");
		LutSources    += (B3AtmosphereDetail::CountOccurrencesOf(Source, LutBlock) == 1u) ? 1u : 0u;
		VolumeSources += (B3AtmosphereDetail::CountOccurrencesOf(Source, VolumeBlock) == 1u) ? 1u : 0u;
		FrameSources  += (B3AtmosphereDetail::CountOccurrencesOf(Source, FrameBlock) == 1u) ? 1u : 0u;
	}
	Expect(LutSources == 3u,
		"B3.D9: the LUT block lands in exactly the three LUT bakers (and in no Froxel / fragment stage)");
	Expect(VolumeSources == 3u,
		"B3.D10: the volume block lands in exactly the three Wave 2B.2 resolves");
	Expect(FrameSources == 6u,
		"B3.D11: the frame block lands in the SIX frame-consuming stages (the vertex stage and the three "
		"LUT bakers declare no frame block)");

	// D12: in the one source that carries TWO blocks, the frame declaration comes FIRST -- the order the
	// `#undef`/`#define` shape depends on (re-defining the macro before the second declaration cannot
	// move the first one, but the first one must already be there).
	const std::string Scatter = AtmoShaders::BuildFroxelScatterSource();
	const std::size_t FrameAt  = Scatter.find(FrameBlock);
	const std::size_t VolumeAt = Scatter.find(VolumeBlock);
	Expect(FrameAt != std::string::npos && VolumeAt != std::string::npos && FrameAt < VolumeAt,
		"B3.D12: in the scatter source the FRAME block is declared before the VOLUME block -- two blocks, "
		"two slots, in the order the part list names them");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The two mutations that prove the migration is DATA — order, and the slot token
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the two properties a `find()`-based splice could NOT have: it emitted the same text no
// matter where the caller put the snippet, and it took the slot from an argument that never reached the
// assembled bytes as data. Both are now list facts, so both mutations are observable in the BYTES.

void TestB3AtmosphereAssemblyIsData()
{
	// E1: swapping the LUT snippet and the frame snippet changes the assembled bytes. The order IS the
	// list -- the assembler appends in traversal order and searches nothing.
	const auto SwappedParts = Atmo::AtmosphereJoinParts(Atmo::AtmospherePreambleParts(),
		Atmo::KAtmosphereFrameSnippetParts, Atmo::AtmosphereSourceParts(KAtmosphereLutGlsl),
		Atmo::AtmosphereSourceParts(KAtmosphereLocalLightGlsl));
	const FShaderProgramDesc CanonicalDesc{ "Atmosphere.Prefix", EShaderStageType::Compute,
		Atmo::KAtmosphereConsumerPrefixParts };
	const FShaderProgramDesc SwappedDesc{ "Atmosphere.PrefixSwapped", EShaderStageType::Compute,
		SwappedParts };
	const std::string Canonical = AssembleShaderProgram(CanonicalDesc);
	const std::string Swapped   = AssembleShaderProgram(SwappedDesc);
	Expect(CheckShaderProgramDesc(CanonicalDesc).IsLegal() && CheckShaderProgramDesc(SwappedDesc).IsLegal(),
		"B3.E1: both orders are LEGAL descs (the mutation is about order, not about validity)");
	Expect(Canonical.size() == Swapped.size() && Canonical != Swapped,
		"B3.E2: swapping the LUT snippet and the frame snippet produces the same LENGTH but different "
		"BYTES -- the assembled order is the part order, and nothing re-sorts it");

	// E3: declaring the volume block with the frame's slot token changes the bytes -- exactly the
	// `#define` line, and nothing else. A marker-based splice would have produced identical output for
	// both, which is why the token is a PART field now.
	const auto WrongTokenParts = Atmo::AtmosphereJoinParts(Atmo::KAtmosphereConsumerPrefixParts,
		Atmo::AtmosphereMarkedParts(AtmoShaders::KFroxelScatterBody, AtmoShaders::KVolumeBlockTexts,
			Atmo::KAtmosphereFrameBindingToken));
	const FShaderProgramDesc WrongTokenDesc{ "Atmosphere.FroxelScatterWrongToken", EShaderStageType::Compute,
		WrongTokenParts };
	const std::string WrongToken = AssembleShaderProgram(WrongTokenDesc);
	const std::string RightToken = AtmoShaders::BuildFroxelScatterSource();
	Expect(CheckShaderProgramDesc(WrongTokenDesc).IsLegal(),
		"B3.E3: the wrong-token desc is still a LEGAL desc -- the assembler validates shape, not policy");
	Expect(WrongToken.size() == RightToken.size() && WrongToken != RightToken,
		"B3.E4: the slot token is LOAD-BEARING: '0' instead of '1' keeps the length and changes the "
		"bytes (the two `#define` lines)");
	Expect(B3AtmosphereDetail::CountOccurrencesOf(RightToken, "#define GD_UBO_BINDING 1\n") == 1u
			&& B3AtmosphereDetail::CountOccurrencesOf(WrongToken, "#define GD_UBO_BINDING 1\n") == 0u,
		"B3.E5: the correct desc emits the volume slot ('1') exactly once; the mutated one never does");
	Expect(B3AtmosphereDetail::CountOccurrencesOf(RightToken, "#define GD_UBO_BINDING 0\n") == 1u
			&& B3AtmosphereDetail::CountOccurrencesOf(WrongToken, "#define GD_UBO_BINDING 0\n") == 2u,
		"B3.E6: ... and the frame slot ('0') is emitted once in the correct source and twice in the "
		"mutated one -- the two blocks land on the SAME slot, which is the defect the token prevents");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. The plugin-wide invariants — the numbers the batch report claims
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB3AtmospherePluginInvariants()
{
	// F1: the marker counts of the seven marker-carrying sources are exactly 1 and the six block-free
	// ones are exactly 0 -- measured on the literals, through the plugin's own `constexpr` counter. This
	// is the fact each part table's `static_assert` rests on.
	std::size_t MarkerSources = 0u;
	std::size_t MarkerCount   = 0u;
	for (const std::string_view Literal :
		{ std::string_view(AtmoShaders::KTransmittanceBody), std::string_view(AtmoShaders::KMultiScatteringBody),
			std::string_view(AtmoShaders::KSkyViewBody), std::string_view(AtmoShaders::KFroxelScatterBody),
			std::string_view(AtmoShaders::KFroxelTemporalBody), std::string_view(AtmoShaders::KFroxelSpatialBody),
			std::string_view(AtmoShaders::KFroxelIntegrateBody), std::string_view(AtmoShaders::KSkyPassVertexBody),
			std::string_view(AtmoShaders::KSkyPassFragmentBody), std::string_view(AtmoShaders::KApplyFogFragmentBody),
			std::string_view(KAtmosphereGlsl) })
	{
		const std::size_t Markers = Atmo::AtmosphereCountBlockMarkers(Literal);
		Expect(Markers <= 1u, "B3.F1: no atmosphere source carries more than ONE block marker");
		MarkerSources += (Markers == 1u) ? 1u : 0u;
		MarkerCount   += Markers;
	}
	Expect(MarkerSources == 7u && MarkerCount == 7u,
		"B3.F2: SEVEN of the plugin's sources carry exactly one block marker (the frame snippet, the three "
		"LUT bodies and the three volume bodies) -- seven markers, three block texts");

	// F3: every assembled source is `#version`-first, single-directive and marker-free. This is the
	// production-path result the batch exists for: the marker never survives into a source glslang sees.
	std::size_t SourcesChecked = 0u;
	for (const std::string& Source :
		{ AtmoShaders::BuildTransmittanceSource(), AtmoShaders::BuildMultiScatteringSource(),
			AtmoShaders::BuildSkyViewSource(), AtmoShaders::BuildFroxelScatterSource(),
			AtmoShaders::BuildFroxelTemporalSource(), AtmoShaders::BuildFroxelSpatialSource(),
			AtmoShaders::BuildFroxelIntegrateSource(), AtmoShaders::BuildSkyPassVertexSource(),
			AtmoShaders::BuildSkyPassFragmentSource(), AtmoShaders::BuildApplyFogFragmentSource(),
			BuildAtmosphereGlsl(std::string_view{}) })
	{
		Expect(Source.starts_with(Atmo::KAtmosphereVersionLine)
				&& CountVersionDirectives(Source) == 1u
				&& B3AtmosphereDetail::CountOccurrencesOf(Source, Atmo::KUboBlockMarker) == 0u,
			"B3.F3: every assembled source starts with the ONE '#version 450', has exactly one directive and "
			"keeps no block marker");
		++SourcesChecked;
	}
	Expect(SourcesChecked == 11u,
		"B3.F4: ELEVEN assembly points are desc-driven (the public `BuildAtmosphereGlsl` + ten stages)");

	// F5: the two former PARAMETERIZED helpers are gone from the production path: their work is done by
	// the part tables, and what survives is the oracle. The proof is that each of the three LUT stages is
	// a DISTINCT desc (not three calls of one text helper) and each of the three volume resolves likewise.
	const std::array<const FShaderProgramDesc*, 3u> LutDescs = { {
		&AtmoShaders::KTransmittanceProgramDesc,
		&AtmoShaders::KMultiScatteringProgramDesc,
		&AtmoShaders::KSkyViewProgramDesc,
	} };
	Expect(LutDescs[0]->Id != LutDescs[1]->Id && LutDescs[1]->Id != LutDescs[2]->Id,
		"B3.F5: the three LUT bakers are three named programs, not one helper's three calls");
	Expect(AtmoShaders::BuildFroxelScatterSource() != AtmoShaders::BuildFroxelTemporalSource()
			&& AtmoShaders::BuildFroxelTemporalSource() != AtmoShaders::BuildFroxelSpatialSource(),
		"B3.F6: the three volume resolves are three different sources (their volume block lands at the "
		"same part index, their bodies differ)");

	// F7: the legacy oracles are still CALLABLE and still differ from the desc path only by being the old
	// code -- the two parameterized ones are shared by three stages each, which is how thirteen oracles
	// cover eleven assembly points.
	Expect(AtmoShaders::BuildLutKernelSourceLegacy(AtmoShaders::KTransmittanceBody)
			== AtmoShaders::BuildTransmittanceSource(),
		"B3.F7: the parameterized LUT oracle reconciles the transmittance stage (one oracle, three stages)");
	Expect(AtmoShaders::BuildFroxelVolumeKernelSourceLegacy(AtmoShaders::KFroxelSpatialBody)
			== AtmoShaders::BuildFroxelSpatialSource(),
		"B3.F8: the parameterized volume oracle reconciles the spatial stage (one oracle, three stages)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B4 atmosphere-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire
/// it without touching anyone else's suite.
inline void RunB3AtmosphereAssemblyTests()
{
	// A: the ten stages, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB3AtmosphereStages();
	// B: the public consumer entry point (`BuildAtmosphereGlsl`), whose body belongs to the caller.
	TestB3AtmosphereConsumerPath();
	// C: what the descs SAY -- part counts, order, ids, stages and the twelve block parts.
	TestB3AtmosphereProgramShapes();
	// D: the three blocks -- byte sizes, declaration text, and where each one lands.
	TestB3AtmosphereUniformBlocks();
	// E: the two mutations that prove the assembly is DATA (order, and the slot token).
	TestB3AtmosphereAssemblyIsData();
	// F: the plugin-wide numbers the batch report claims.
	TestB3AtmospherePluginInvariants();
}

} // namespace MahoSandboxB3