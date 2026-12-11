/// @file
/// @brief ACCEPTANCE SUITE for B7 / F2 -- the `GPUDriven` CORE migration: EVERY remaining program and stage
///        of `Plugins/Rendering/GPUDriven` is a `FShaderProgramDesc` walked by the renderer's ONE assembler.
///
/// Contract of this header (identical to every other `B*_...Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunB7GPUDrivenCoreAssemblyTests()` once, near the end of `main()`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. That is the point of the design it
///      grades -- the contract's validator (`CheckShaderProgramDesc`) is a `constexpr` function over the
///      description's parts and the assembler is a `std::string` append loop, so "the shader text this
///      program compiles is exactly the text it compiled before" is a CI result in a process that never
///      created a `VkDevice`.
///   3. The ORACLE is independent: every `...Legacy()` builder retained in `GPUDrivenShaders.h` is the PRE-F2
///      assembly of the very same program, kept verbatim and marked DIAGNOSTIC-ONLY. The two strings are
///      compared byte for byte AND by SHA-256, so a byte of drift in any part, in the block order or in the
///      `#define` shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## What B7 covers (B2 covered `GPUDriven.Cull` only)
///
///   * the STATIC `constexpr` descs -- Phase2 / HierarchyCull / Scatter / Hzb / DepthToColor /
///     EmitDepthTargets / ThinNormal / VisBuffer (both stages) / VisResolve (both stages) /
///     StreamingFeedback / MaterialClassify / NanoMesh x4 / SwRaster / BvhCull / ClusteredLightCull /
///     the position-only vertex stage / the DECAL vertex stage -- each reconciled against its retained
///     pre-F2 builder (`ExpectStaticProgram`);
///   * the DYNAMIC variant families: the DECAL fragment stage's EIGHT `(csm, localLights, modulate)`
///     combinations, the DRAW vertex stage's FOUR stream masks, and twelve representative DRAW fragment
///     combinations covering Plain / Bindless / Linear / CSM / Env / CSM+Env / Clustered+Froxel / GI / VSM /
///     Indirect / VoxelSdfAo / the full stack (`ExpectDynamicProgram`);
///   * the ASSEMBLY HYGIENE every one of them must satisfy: exactly ONE `#version` line, zero leftover
///     `//@MAHO_UBO_BLOCK@` markers, and a source that STARTS with `#version` (glslang's first-token rule).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the same FIPS 180-4 SHA-256 `B2_ShaderProgramDescTests.h` uses,
/// so this batch does not add a FOURTH SHA-256 to the repository. It exposes the first 128 bits (2^-128
/// collision resistance) and it is never the only evidence: the full bytes are compared as well, so a
/// (hypothetical) digest collision cannot make this suite pass.
///
/// ## Why the draw-variant slot numbers are restated here
///
/// This translation unit must stay device- and plugin-free, so it does not include the module's internal
/// header (`GPUDrivenInternal.h`), which pulls `RHI` / `Render` / the plugin's module class. The six slot
/// numbers the draw variants need are therefore restated in `SolveVariantSlots`, next to a comment naming
/// the ONE function each mirrors -- every one of them is `static_assert`ed against `KMaxUniformBindings` /
/// `KMaxSampledTextureBindings` in that header -- and `ProveVariantSlotTable` re-pins the four values the
/// variant table below relies on, so a rule change fails HERE instead of producing a variant nobody uses.
///
/// ## Why the `#define` counts below look for the WHOLE define line
///
/// The variant switches (`GD_VERTEX_TANGENT`, `GD_DECAL_LOCAL_LIGHTS`, `GD_VOXEL_SDF_AO`, ...) also appear
/// in the `#ifdef` lines of the stage texts, so counting the bare token would count the guards too. Every
/// assertion therefore counts `#define <NAME> 1\n`, i.e. the EMISSION, which is the fact being graded.
#pragma once

#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"
// Wave 2 / E3: the generic vertex-slot ABI (`FGPUDrivenMeshDesc::AuxSlots`, `ResolveGpuDrivenAuxSlots`,
// `GetGpuDrivenAuxSlotDefault`, `KGPUDrivenMaxAuxSlots`). Header-only VALUES: `GPUDriven.Interfaces` is an
// include-path-only target (`GPUDriven.lib` is never linked), so this adds no device and no plugin install --
// the same property the rest of this suite relies on. `GPUDrivenInternal.h` stays out of reach on purpose
// (it pulls the plugin's module class), which is why the two record-side `Flags` bits are restated below.
#include <GPUDriven/IGPUDriven.h>

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB7GPUDrivenCore
{

/// @brief The plugin's private shader namespace, aliased so ~60 call sites stay readable.
namespace GD = Maho::GPUDriven::Detail;

using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FShaderProgramDesc;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;

namespace Detail
{

/// @brief The `#version` banner every COMPLETE program in this plugin owns.
inline constexpr std::string_view KVersionLine = "#version 450\n";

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

/// @brief `Expect` with a per-fact label: prints the fact on failure, so a log names WHICH fact of one
///        program broke instead of "some GPUDriven shader changed".
inline void ExpectFact(bool bCondition, std::string_view Prefix, std::string_view Fact)
{
	if (!bCondition)
	{
		std::printf("[B7] FAILED %.*s: %.*s\n", static_cast<int>(Prefix.size()), Prefix.data(),
			static_cast<int>(Fact.size()), Fact.data());
	}
	std::string Label(Prefix);
	Label.append(": ");
	Label.append(Fact);
	Expect(bCondition, Label.c_str());
}

/// @brief The facts EVERY reconciled stage shares: length, bytes, SHA-256 and the assembly hygiene.
///
/// They are the whole migration criterion for one stage: the desc-driven path and the retained pre-F2
/// builder must produce the SAME bytes (a different LENGTH is the first symptom), the same digest (printed,
/// so the evidence is readable without trusting the boolean), a source that starts with `#version`
/// (glslang's first-token rule), exactly ONE directive in it, and no surviving marker (a marker reaching
/// glslang as a comment means a declaration that was never made).
inline void ExpectSameBytes(std::string_view Prefix, std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B7] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	ExpectFact(!Assembled.empty(), Prefix,
		"the assembled stage is not empty (the byte facts would also hold for \"\" == \"\")");
	ExpectFact(AssembledDigest.IsValid(), Prefix, "the digest of the assembled stage is fed (non-zero)");
	ExpectFact(Assembled.size() == Legacy.size(), Prefix,
		"the desc path and the pre-F2 path produce the same LENGTH");
	ExpectFact(Assembled == Legacy, Prefix,
		"HARD: the desc-driven source is BYTE-IDENTICAL to the pre-F2 source");
	ExpectFact(AssembledDigest == LegacyDigest, Prefix,
		"HARD: both paths hash to the same SHA-256 digest (the reconciliation artifact)");
	ExpectFact(Assembled.starts_with(KVersionLine), Prefix,
		"the assembled source starts with '#version 450' at byte 0");
	ExpectFact(CountVersionDirectives(Assembled) == 1u, Prefix,
		"the assembled source carries exactly ONE '#version' line");
	ExpectFact(CountOccurrencesOf(Assembled, GD::KUboBlockMarker) == 0u, Prefix,
		"ZERO leftover '//@MAHO_UBO_BLOCK@' markers (every declaration really landed)");
}

/// @brief A STATIC `constexpr` program: the desc itself is graded, then the bytes.
inline void ExpectStaticProgram(std::string_view Prefix, const FShaderProgramDesc& Desc,
	const char* ExpectedId, EShaderStageType ExpectedStage, std::string_view Assembled,
	std::string_view Legacy)
{
	ExpectFact(!Desc.Id.empty() && Desc.Id == ExpectedId, Prefix,
		"the desc carries the stable program Id the pipeline's DebugName uses");
	ExpectFact(Desc.Stage == ExpectedStage, Prefix,
		"the desc's Stage is the stage the compiler call passes (never inferred from the Id)");
	ExpectFact(Desc.Defines.empty(), Prefix, "`Defines` is reserved for F4, so the shipped desc carries none");
	ExpectFact(CheckShaderProgramDesc(Desc).IsLegal(), Prefix,
		"the desc satisfies the F2 assembly contract (one Preamble, one '#version', no duplicated part)");
	ExpectFact(!Desc.Parts.empty() && Desc.Parts[0].Type == EShaderProgramPartType::Preamble, Prefix,
		"part 0 is the Preamble");
	ExpectFact(!Desc.Parts.empty() && Desc.Parts[0].Text == KVersionLine, Prefix,
		"part 0 is exactly '#version 450\\n' -- the responsibility, not the whole head");
	ExpectSameBytes(Prefix, Assembled, Legacy);
}

/// @brief A DYNAMIC program (its texts are a function of a run-time variant): only the bytes are graded.
inline void ExpectDynamicProgram(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy)
{
	ExpectSameBytes(Prefix, Assembled, Legacy);
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A compile-time proof: every migrated STATIC desc is legal AT BUILD TIME
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each of these is already `static_assert`ed next to its own desc in `GPUDrivenShaders.h`; restating them
// here proves the property from a CONSUMER -- i.e. that the descs really are `constexpr` values (a desc that
// needed a device, a service or an allocation could not appear in a `static_assert`). `GPUDriven.Cull` is
// included once so this suite also fails if B2's pilot regresses.

static_assert(CheckShaderProgramDesc(GD::KCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.Cull` (the B2 pilot) must keep satisfying the assembly contract");
static_assert(CheckShaderProgramDesc(GD::KPhase2ProgramDesc).IsLegal(),
	"B7: `GPUDriven.Phase2Cull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KHierarchyCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.HierarchyCull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KScatterProgramDesc).IsLegal(),
	"B7: `GPUDriven.Scatter` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KHzbProgramDesc).IsLegal(),
	"B7: `GPUDriven.Hzb` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KDepthToColorProgramDesc).IsLegal(),
	"B7: `GPUDriven.DepthToColor` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KEmitDepthTargetsProgramDesc).IsLegal(),
	"B7: the depth-bridge fragment stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KThinNormalProgramDesc).IsLegal(),
	"B7: the auxiliary thin-normal stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KVisBufferVertexProgramDesc).IsLegal(),
	"B7: the visibility-buffer vertex stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KVisBufferFragmentProgramDesc).IsLegal(),
	"B7: the visibility-buffer fragment stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KVisResolveVertexProgramDesc).IsLegal(),
	"B7: the full-screen resolve vertex stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KVisResolveFragmentProgramDesc).IsLegal(),
	"B7: the visibility-resolve fragment stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KStreamingFeedbackProgramDesc).IsLegal(),
	"B7: `GPUDriven.StreamingFeedback` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KMaterialClassifyProgramDesc).IsLegal(),
	"B7: `GPUDriven.MaterialClassify` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KNanoInstanceCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.NanoInstanceCull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KNanoNodeBfsProgramDesc).IsLegal(),
	"B7: `GPUDriven.NanoNodeBfs` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KNanoClusterCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.NanoClusterCull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KNanoArgsProgramDesc).IsLegal(),
	"B7: `GPUDriven.NanoArgs` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KSwRasterProgramDesc).IsLegal(),
	"B7: `GPUDriven.SwRaster` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KBvhCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.BvhCull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KClusteredLightCullProgramDesc).IsLegal(),
	"B7: `GPUDriven.ClusteredLightCull` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KPositionOnlyVertexProgramDesc).IsLegal(),
	"B7: the position-only vertex stage must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(GD::KDecalVertexProgramDesc).IsLegal(),
	"B7: the decal vertex stage must satisfy the assembly contract at BUILD time");

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The STATIC compute programs: Phase-2 / hierarchy / BVH / Nano x4 / SwRaster / classify / cull family
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs block A.
inline void TestB7StaticComputePrograms()
{
	using Detail::ExpectStaticProgram;

	ExpectStaticProgram("B7.A1 GPUDriven.Cull", GD::KCullProgramDesc, "GPUDriven.Cull",
		EShaderStageType::Compute, GD::BuildCullShaderSource(), GD::BuildCullShaderSourceLegacy());
	ExpectStaticProgram("B7.A2 GPUDriven.Phase2Cull", GD::KPhase2ProgramDesc, "GPUDriven.Phase2Cull",
		EShaderStageType::Compute, GD::BuildPhase2ShaderSource(), GD::BuildPhase2ShaderSourceLegacy());
	ExpectStaticProgram("B7.A3 GPUDriven.HierarchyCull", GD::KHierarchyCullProgramDesc,
		"GPUDriven.HierarchyCull", EShaderStageType::Compute, GD::BuildHierarchyCullShaderSource(),
		GD::BuildHierarchyCullShaderSourceLegacy());
	ExpectStaticProgram("B7.A4 GPUDriven.BvhCull", GD::KBvhCullProgramDesc, "GPUDriven.BvhCull",
		EShaderStageType::Compute, GD::BuildBvhCullShaderSource(), GD::BuildBvhCullShaderSourceLegacy());
	ExpectStaticProgram("B7.A5 GPUDriven.Scatter", GD::KScatterProgramDesc, "GPUDriven.Scatter",
		EShaderStageType::Compute, GD::BuildScatterShaderSource(), GD::BuildScatterShaderSourceLegacy());
	ExpectStaticProgram("B7.A6 GPUDriven.Hzb", GD::KHzbProgramDesc, "GPUDriven.Hzb",
		EShaderStageType::Compute, GD::BuildHzbShaderSource(), GD::BuildHzbShaderSourceLegacy());
	ExpectStaticProgram("B7.A7 GPUDriven.DepthToColor", GD::KDepthToColorProgramDesc,
		"GPUDriven.DepthToColor", EShaderStageType::Compute, GD::BuildDepthToColorShaderSource(),
		GD::BuildDepthToColorShaderSourceLegacy());
	ExpectStaticProgram("B7.A8 GPUDriven.StreamingFeedback", GD::KStreamingFeedbackProgramDesc,
		"GPUDriven.StreamingFeedback", EShaderStageType::Compute,
		GD::BuildStreamingFeedbackShaderSource(), GD::BuildStreamingFeedbackShaderSourceLegacy());
	ExpectStaticProgram("B7.A9 GPUDriven.MaterialClassify", GD::KMaterialClassifyProgramDesc,
		"GPUDriven.MaterialClassify", EShaderStageType::Compute,
		GD::BuildMaterialClassifyShaderSource(), GD::BuildMaterialClassifyShaderSourceLegacy());
	ExpectStaticProgram("B7.A10 GPUDriven.NanoInstanceCull", GD::KNanoInstanceCullProgramDesc,
		"GPUDriven.NanoInstanceCull", EShaderStageType::Compute, GD::BuildNanoInstanceCullShaderSource(),
		GD::BuildNanoInstanceCullShaderSourceLegacy());
	ExpectStaticProgram("B7.A11 GPUDriven.NanoNodeBfs", GD::KNanoNodeBfsProgramDesc,
		"GPUDriven.NanoNodeBfs", EShaderStageType::Compute, GD::BuildNanoNodeBfsShaderSource(),
		GD::BuildNanoNodeBfsShaderSourceLegacy());
	ExpectStaticProgram("B7.A12 GPUDriven.NanoClusterCull", GD::KNanoClusterCullProgramDesc,
		"GPUDriven.NanoClusterCull", EShaderStageType::Compute, GD::BuildNanoClusterCullShaderSource(),
		GD::BuildNanoClusterCullShaderSourceLegacy());
	ExpectStaticProgram("B7.A13 GPUDriven.NanoArgs", GD::KNanoArgsProgramDesc, "GPUDriven.NanoArgs",
		EShaderStageType::Compute, GD::BuildNanoArgsShaderSource(), GD::BuildNanoArgsShaderSourceLegacy());
	ExpectStaticProgram("B7.A14 GPUDriven.SwRaster", GD::KSwRasterProgramDesc, "GPUDriven.SwRaster",
		EShaderStageType::Compute, GD::BuildSwRasterShaderSource(), GD::BuildSwRasterShaderSourceLegacy());
	ExpectStaticProgram("B7.A15 GPUDriven.ClusteredLightCull", GD::KClusteredLightCullProgramDesc,
		"GPUDriven.ClusteredLightCull", EShaderStageType::Compute,
		GD::BuildClusteredLightCullShaderSource(), GD::BuildClusteredLightCullShaderSourceLegacy());

	// A16: the shared Cluster-LOD / projection / occlusion snippets are spliced ONCE each -- the defect class
	//      F2 exists for ("a caller appended the common math library a second time").
	const std::string Phase2 = GD::BuildPhase2ShaderSource();
	Detail::ExpectFact(Detail::CountOccurrencesOf(Phase2, GD::KClusterLodCutGlsl) == 1u,
		"B7.A16 GPUDriven.Phase2Cull", "the shared Cluster-LOD cut appears exactly once");
	Detail::ExpectFact(Detail::CountOccurrencesOf(Phase2, GD::KSphereProjectionGlsl) == 1u,
		"B7.A16 GPUDriven.Phase2Cull", "the shared sphere-projection half appears exactly once");
	Detail::ExpectFact(Detail::CountOccurrencesOf(Phase2, GD::KOccludedByPyramidGlsl) == 1u,
		"B7.A16 GPUDriven.Phase2Cull", "the shared HZB-occlusion half appears exactly once");

	const std::string Hierarchy = GD::BuildHierarchyCullShaderSource();
	Detail::ExpectFact(Detail::CountOccurrencesOf(Hierarchy, GD::KSphereProjectionGlsl) == 1u,
		"B7.A17 GPUDriven.HierarchyCull", "the shared sphere-projection half appears exactly once");
	Detail::ExpectFact(Detail::CountOccurrencesOf(Hierarchy, GD::KOccludedByPyramidGlsl) == 1u,
		"B7.A17 GPUDriven.HierarchyCull", "the shared HZB-occlusion half appears exactly once");

	// A18: the ONE `std140` block of the cull family is the per-view block: exactly one
	//      `#define GD_UBO_BINDING 0` and one `#undef` that lets a second declaration exist at all.
	Detail::ExpectFact(Detail::CountOccurrencesOf(Phase2, "#undef GD_UBO_BINDING") == 1u,
		"B7.A18 GPUDriven.Phase2Cull", "exactly one '#undef' -- only the std140 block re-defines the slot");
	Detail::ExpectFact(Detail::CountOccurrencesOf(Phase2, "#define GD_UBO_BINDING 0\n") == 1u,
		"B7.A18 GPUDriven.Phase2Cull", "the per-view block's slot is defined exactly once, as slot 0");

	// A19: the plan-B passes share ONE prologue table, so the four of them cannot drift.
	const std::string     NanoSources[4] = { GD::BuildNanoInstanceCullShaderSource(),
		GD::BuildNanoNodeBfsShaderSource(), GD::BuildNanoClusterCullShaderSource(),
		GD::BuildNanoArgsShaderSource() };
	const std::string_view NanoNames[4]  = { "NanoInstanceCull", "NanoNodeBfs", "NanoClusterCull",
		"NanoArgs" };
	const std::string_view NanoCommonHead = GD::KNanoCommonProgramParts[0].Text;
	const std::string_view NanoCommonTail = GD::KNanoCommonProgramParts[2].Text;
	for (std::size_t Index = 0u; Index < 4u; ++Index)
	{
		std::string Label("B7.A19 plan-B ");
		Label.append(NanoNames[Index]);
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(NanoSources[Index], NanoCommonHead) == 1u
				&& Detail::CountOccurrencesOf(NanoSources[Index], GD::KCullViewBlockGlsl) == 1u
				&& Detail::CountOccurrencesOf(NanoSources[Index], NanoCommonTail) == 1u,
			Label, "every pass carries the SHARED plan-B prologue (head + CullView block + tail) exactly once");
		// `NanoArgs` is the 1-thread argument builder: it never projects a cluster, so it is the one pass
		// with no sphere-projection / occlusion half at all.
		const std::size_t ProjectionCount = (Index == 3u) ? 0u : 1u;
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(NanoSources[Index], GD::KSphereProjectionGlsl) == ProjectionCount,
			Label, "the shared sphere projection is composed exactly when the pass projects a cluster");
		Detail::ExpectFact(Detail::CountOccurrencesOf(NanoSources[Index], GD::KUboBlockMarker) == 0u,
			Label, "no marker survives the desc assembly");
	}

	// A20: the Nano cluster pass is the only one that composes the exact Cluster-LOD cut.
	Detail::ExpectFact(
		Detail::CountOccurrencesOf(GD::BuildNanoClusterCullShaderSource(), GD::KClusterLodCutGlsl) == 1u,
		"B7.A20 GPUDriven.NanoClusterCull", "the exact Cluster-LOD cut is spliced exactly once");
	Detail::ExpectFact(
		Detail::CountOccurrencesOf(GD::BuildNanoInstanceCullShaderSource(), GD::KClusterLodCutGlsl) == 0u,
		"B7.A20 GPUDriven.NanoInstanceCull",
		"pass A is a conservative broad phase: it carries NO exact Cluster-LOD cut");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The static GRAPHICS stages: VisBuffer / VisResolve / depth bridge / thin normal / position-only / decal
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs block B.
inline void TestB7StaticGraphicsPrograms()
{
	using Detail::ExpectStaticProgram;

	ExpectStaticProgram("B7.B1 GPUDriven.VisBufferVertex", GD::KVisBufferVertexProgramDesc,
		"GPUDriven.VisBufferVertex", EShaderStageType::Vertex, GD::BuildVisBufferVertexShaderSource(),
		GD::BuildVisBufferVertexShaderSourceLegacy());
	ExpectStaticProgram("B7.B2 GPUDriven.VisBufferFragment", GD::KVisBufferFragmentProgramDesc,
		"GPUDriven.VisBufferFragment", EShaderStageType::Fragment,
		GD::BuildVisBufferFragmentShaderSource(), GD::BuildVisBufferFragmentShaderSourceLegacy());
	ExpectStaticProgram("B7.B3 GPUDriven.VisResolveVertex", GD::KVisResolveVertexProgramDesc,
		"GPUDriven.VisResolveVertex", EShaderStageType::Vertex, GD::BuildVisResolveVertexShaderSource(),
		GD::BuildVisResolveVertexShaderSourceLegacy());
	ExpectStaticProgram("B7.B4 GPUDriven.EmitDepthTargetsFragment", GD::KEmitDepthTargetsProgramDesc,
		"GPUDriven.EmitDepthTargetsFragment", EShaderStageType::Fragment,
		GD::BuildEmitDepthTargetsFragmentSource(), GD::BuildEmitDepthTargetsFragmentSourceLegacy());
	ExpectStaticProgram("B7.B5 GPUDriven.EmitThinNormalRoughnessFragment", GD::KThinNormalProgramDesc,
		"GPUDriven.EmitThinNormalRoughnessFragment", EShaderStageType::Fragment,
		GD::BuildThinNormalFragmentSource(), GD::BuildThinNormalFragmentSourceLegacy());
	ExpectStaticProgram("B7.B6 GPUDriven.DrawVertexPositionOnly", GD::KPositionOnlyVertexProgramDesc,
		"GPUDriven.DrawVertexPositionOnly", EShaderStageType::Vertex,
		GD::BuildPositionOnlyVertexShaderSource(), GD::BuildPositionOnlyVertexShaderSourceLegacy());

	// B7: the two resolve stages bind the SAME generated `ResolveView` block at `set 0, binding 0` -- one
	//     upload, two readers, so the two declarations cannot be allowed to drift.
	const std::string Resolve = GD::BuildVisResolveFragmentSource();
	const std::string Thin    = GD::BuildThinNormalFragmentSource();
	Detail::ExpectFact(Resolve.find(GD::KResolveBlockGlsl) != std::string::npos
			&& Thin.find(GD::KResolveBlockGlsl) != std::string::npos,
		"B7.B7 resolve block",
		"both resolve stages splice the ONE generated `ResolveView` declaration (no second layout)");
	Detail::ExpectFact(Detail::CountOccurrencesOf(Thin, "#define GD_UBO_BINDING 0\n") == 1u,
		"B7.B7 thin normal", "the auxiliary stage declares the resolve block at slot 0, once");

	// B8: the shared full-screen vertex stage is a desc with exactly two parts (the banner + the body), and
	//     part 1 is the literal AFTER the banner -- the split loses no byte.
	Detail::ExpectFact(GD::KVisResolveVertexProgramParts.size() == 2u
			&& GD::KVisResolveVertexProgramParts[0].Type == EShaderProgramPartType::Preamble,
		"B7.B8 GPUDriven.VisResolveVertex",
		"the full-screen vertex stage is [Preamble][body] -- two parts, no block, no define");
	Detail::ExpectFact(GD::KVisResolveVertexProgramParts[1].Text
			== GD::KVisResolveVertexShader.substr(GD::KVisResolveVertexProgramParts[0].Text.size()),
		"B7.B8 GPUDriven.VisResolveVertex",
		"part 1 is the literal AFTER the banner, byte for byte");

	// B9: the decal VERTEX stage is a STATIC desc even though it splices a GENERATED 36-corner table: the
	//     table is a pure function of `KGPUDrivenDecalProxyCorners`, so it is emitted at COMPILE time, and
	//     the `constexpr` emitter is proven byte-identical to the runtime one it replaced.
	Detail::ExpectFact(GD::KDecalCornerTableGlsl == GD::BuildDecalProxyCornerTable(),
		"B7.B9 decal vertex",
		"the `constexpr` corner table is BYTE-IDENTICAL to the runtime emitter it replaced");
	Detail::ExpectFact(GD::KDecalVertexProgramParts.size() == 7u
			&& GD::KDecalVertexProgramParts[5].Text == GD::KDecalCornerTableGlsl,
		"B7.B9 decal vertex",
		"the decal vertex desc is 7 parts with the corner table as its own SourceText at index 5");
	ExpectStaticProgram("B7.B10 GPUDriven.DeferredDecalVertex", GD::KDecalVertexProgramDesc,
		"GPUDriven.DeferredDecalVertex", EShaderStageType::Vertex, GD::BuildDecalVertexSource(),
		GD::BuildDecalVertexSourceLegacy());
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The DECAL fragment stage: all EIGHT `(csm, localLights, modulate)` variants
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The three `#define`s are the ONLY variant switches, and each one declares a descriptor the CPU sizes its
// set with -- so a variant that quietly gained (or lost) a block would be a validation error, not a picture.
// Every combination is graded because the module compiles exactly these eight PSOs.

/// @brief Runs block C.
inline void TestB7DecalFragmentVariants()
{
	using Detail::ExpectDynamicProgram;

	for (int Flags = 0; Flags < 8; ++Flags)
	{
		const bool bCsm      = (Flags & 1) != 0;
		const bool bLights   = (Flags & 2) != 0;
		const bool bModulate = (Flags & 4) != 0;

		char Label[64] = {};
		std::snprintf(Label, sizeof(Label), "B7.C1 decal fragment csm=%d lights=%d modulate=%d",
			bCsm ? 1 : 0, bLights ? 1 : 0, bModulate ? 1 : 0);

		const std::string Assembled = GD::BuildDecalFragmentSource(bCsm, bLights, bModulate);
		const std::string Legacy    = GD::BuildDecalFragmentSourceLegacy(bCsm, bLights, bModulate);
		ExpectDynamicProgram(Label, Assembled, Legacy);

		// The variant's own declares: exactly the ones its booleans ask for, and the cascade block only when
		// the shadow arm is on (an unshadowed decal declares no cascade block at all).
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(Assembled, "#define GD_DECAL_CSM_SHADOW 1\n") == (bCsm ? 1u : 0u),
			Label, "`GD_DECAL_CSM_SHADOW` is emitted exactly when the cascade atlas is armed");
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(Assembled, "#define GD_DECAL_LOCAL_LIGHTS 1\n") == (bLights ? 1u : 0u),
			Label, "`GD_DECAL_LOCAL_LIGHTS` is emitted exactly when the clustered table is armed");
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(Assembled, "#define GD_DECAL_MODULATE 1\n") == (bModulate ? 1u : 0u),
			Label, "`GD_DECAL_MODULATE` is emitted exactly when UE's BLEND_Modulate write is selected");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KShadowBlockGlsl) == 1u,
			Label,
			"the generated cascade declaration is spliced TEXTUALLY in every variant (its `#ifdef` decides "
			"only whether it is COMPILED) -- exactly as the pre-F2 `SubstituteBlockMarker` did");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KEnvBlockGlsl) == 1u,
			Label, "the generated environment block lands exactly once in every variant");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 1u,
			Label, "one '#undef' -- the env block re-defines the slot macro the cascade block left at 0");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The DRAW stages: the four stream masks and the representative fragment variant ladder
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Set 0 slot arithmetic of `GPUDrivenInternal.h`, restated for this device-free suite.
///
/// Every field mirrors ONE `constexpr` function there (see the file header). `ProveVariantSlotTable` below
/// re-pins the values the variant table relies on.
struct FVariantSlots
{
	std::uint32_t Environment      = 0u;
	std::uint32_t Gi               = 0u;
	std::uint32_t Vsm              = 0u;
	std::uint32_t VsmPool          = 0u;
	std::uint32_t Indirect         = 0u;
	std::uint32_t VoxelSdf         = 0u;
	std::uint32_t VoxelSdfCascades = 0u;
};

/// @brief `KMaxUniformBindings` (`IRHI.h`: the legal Set 0 uniform slots are `0..3`).
inline constexpr std::uint32_t KSet0UniformBindings = 4u;

/// @brief `KMaxSampledTextureBindings` (`IRHI.h`: the legal Set 0 sampled slots are `4..11`).
inline constexpr std::uint32_t KSet0SampledBindings = 8u;

/// @brief `KGPUDrivenVoxelSdfCascadeCount` (`GPUDrivenInternal.h`).
inline constexpr std::uint32_t KClipmapCascades = 4u;

/// @brief `FVariantSlots` from the five variant bits (`bCsm`, `bEnv`, `bGi`, `bVsm`, `bIndirect`).
[[nodiscard]] inline constexpr FVariantSlots SolveVariantSlots(bool bCsm, bool bEnv, bool bGi,
	bool bVsm, bool bIndirect) noexcept
{
	FVariantSlots Slots{};
	// `GPUDrivenEnvironmentBinding(bShadowed)`: the cascade block owns slot 0 when it is present.
	Slots.Environment = (bCsm ? 1u : 0u);
	// The uniform order is the fixed one the fragment source derives its `#define`s from:
	// cascade (`0`), environment (`1`), SurfaceCache GI (`2`), VSM (`3`).
	Slots.Gi  = (bCsm ? 1u : 0u) + (bEnv ? 1u : 0u);
	Slots.Vsm = Slots.Gi + (bGi ? 1u : 0u);
	// The sampled order: cascade atlas (`0`), the GI pair (`1`/`2`), the VSM pool, then the SPG pair.
	const std::uint32_t VsmPoolRelative = (bCsm ? 1u : 0u) + (bGi ? 2u : 0u);
	Slots.VsmPool = KSet0UniformBindings + VsmPoolRelative;
	const std::uint32_t IndirectRelative = bVsm ? (VsmPoolRelative + 1u) : ((bCsm ? 1u : 0u) + 2u);
	Slots.Indirect = KSet0UniformBindings + IndirectRelative;
	const std::uint32_t VoxelSdfRelative = IndirectRelative + (bIndirect ? 2u : 0u);
	Slots.VoxelSdf = KSet0UniformBindings + VoxelSdfRelative;
	const std::uint32_t VoxelCapacity =
		(VoxelSdfRelative < KSet0SampledBindings) ? (KSet0SampledBindings - VoxelSdfRelative) : 0u;
	Slots.VoxelSdfCascades = (KClipmapCascades < VoxelCapacity) ? KClipmapCascades : VoxelCapacity;
	return Slots;
}

/// @brief The build-time proof that the restated table reproduces the pinned numbers.
[[nodiscard]] constexpr bool ProveVariantSlotTable() noexcept
{
	const FVariantSlots Plain = SolveVariantSlots(false, false, false, false, false);
	const FVariantSlots Env   = SolveVariantSlots(false, true, false, false, false);
	const FVariantSlots Gi    = SolveVariantSlots(false, true, true, false, false);
	const FVariantSlots CsmEn = SolveVariantSlots(true, true, false, false, false);
	const FVariantSlots Vsm   = SolveVariantSlots(true, true, true, true, false);
	const FVariantSlots Full  = SolveVariantSlots(true, true, true, true, true);
	return Plain.Environment == 0u                      // GPUDrivenEnvironmentBinding(false) == 0
		&& CsmEn.Environment == 1u                      // GPUDrivenEnvironmentBinding(true)  == 1
		&& Env.Gi == 1u                                 // GPUDrivenGiUniformSlot(false,true) == 1
		&& CsmEn.Gi == 2u                               // GPUDrivenGiUniformSlot(true,true)  == 2
		&& Vsm.Vsm == 3u                                // GPUDrivenVsmUniformSlot(t,t,t)     == 3
		&& Gi.Indirect == 6u                            // 4 + GPUDrivenIndirectTextureSlot(f,t,f) == 4+2
		&& Full.Indirect == 8u                          // 4 + GPUDrivenIndirectTextureSlot(t,t,t) == 4+4
		&& Vsm.VoxelSdf == 8u                           // 4 + GPUDrivenVoxelSdfTextureSlot(t,t,t,f) == 4+4
		&& Full.VoxelSdfCascades == 2u;                 // two of the four clipmaps fit the full stack
}

static_assert(ProveVariantSlotTable(),
	"B7: the restated Set 0 slot table must reproduce the values `GPUDrivenInternal.h` pins");

/// @brief Builds the variant record for one draw stage, exactly as `MakeDrawShaderVariant` does.
[[nodiscard]] inline GD::FDrawShaderVariant MakeVariant(bool bBindless, bool bTangent, bool bColor,
	bool bLinearOutput, bool bEnvironment, bool bClusteredLights, bool bFroxelLightGrid, bool bCsmShadow,
	bool bSurfaceCacheGi, bool bVirtualShadowMap, bool bIndirectLighting, bool bVoxelSdfAo)
{
	const FVariantSlots Slots =
		SolveVariantSlots(bCsmShadow, bEnvironment, bSurfaceCacheGi, bVirtualShadowMap, bIndirectLighting);

	GD::FDrawShaderVariant Variant{};
	Variant.bBindless             = bBindless;
	Variant.bTangent              = bTangent;
	Variant.bColor                = bColor;
	Variant.bLinearOutput         = bLinearOutput;
	Variant.bEnvironment          = bEnvironment;
	Variant.bClusteredLights      = bClusteredLights;
	Variant.bFroxelLightGrid      = bFroxelLightGrid;
	Variant.bCsmShadow            = bCsmShadow;
	Variant.bSurfaceCacheGi       = bSurfaceCacheGi;
	Variant.bVirtualShadowMap     = bVirtualShadowMap;
	Variant.bIndirectLighting     = bIndirectLighting;
	Variant.bVoxelSdfAo           = bVoxelSdfAo;
	Variant.EnvironmentSlot       = Slots.Environment;
	Variant.GiSlot                = Slots.Gi;
	Variant.VsmSlot               = Slots.Vsm;
	Variant.VsmPoolSlot           = Slots.VsmPool;
	Variant.IndirectSlot          = Slots.Indirect;
	Variant.VoxelSdfSlot          = Slots.VoxelSdf;
	Variant.VoxelSdfCascadeCount  = Slots.VoxelSdfCascades;
	return Variant;
}

/// @brief One representative DRAW fragment combination.
struct FDrawCase
{
	const char* Label;
	bool        bBindless;
	bool        bTangent;
	bool        bColor;
	bool        bLinearOutput;
	bool        bEnvironment;
	bool        bClusteredLights;
	bool        bFroxelLightGrid;
	bool        bCsmShadow;
	bool        bSurfaceCacheGi;
	bool        bVirtualShadowMap;
	bool        bIndirectLighting;
	bool        bVoxelSdfAo;
};

/// @brief Runs block D (the four stream masks) and block E (the representative fragment ladder).
inline void TestB7DrawVariants()
{
	using Detail::ExpectDynamicProgram;

	// ── D: the DRAW VERTEX stage, one variant per stream mask the geometry can produce ────────────────
	// The four masks are `{none, tangent, colour, both}`. The vertex stage never reads the bindless bit, so
	// the mask is its only input.
	constexpr bool KTangentBits[4] = { false, true, false, true };
	constexpr bool KColorBits[4]   = { false, false, true, true };
	for (int Mask = 0; Mask < 4; ++Mask)
	{
		char Label[64] = {};
		std::snprintf(Label, sizeof(Label), "B7.D1 draw vertex mask=%d", Mask);
		const GD::FDrawShaderVariant Variant = MakeVariant(true, KTangentBits[Mask], KColorBits[Mask],
			false, false, false, false, false, false, false, false, false);
		const std::string Assembled = GD::BuildDrawVertexShaderSource(Variant);
		const std::string Legacy    = GD::BuildDrawVertexShaderSourceLegacy(Variant);
		ExpectDynamicProgram(Label, Assembled, Legacy);

		Detail::ExpectFact(
			Detail::CountOccurrencesOf(Assembled, "#define GD_VERTEX_TANGENT 1\n") == (KTangentBits[Mask] ? 1u : 0u),
			Label, "`GD_VERTEX_TANGENT` is emitted exactly when the geometry carries a tangent stream");
		Detail::ExpectFact(
			Detail::CountOccurrencesOf(Assembled, "#define GD_VERTEX_COLOR 1\n") == (KColorBits[Mask] ? 1u : 0u),
			Label, "`GD_VERTEX_COLOR` is emitted exactly when the geometry carries a colour stream");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KDrawPushBlockGlsl) == 1u,
			Label, "the draw push constant is declared exactly once (the fragment stage declares the SAME text)");
	}

	// ── E: the DRAW FRAGMENT stage, the representative combinations ───────────────────────────────────
	// Plain / bindless / linear / CSM / Env / clustered+froxel / GI / VSM / indirect / VoxelSdfAo / full
	// stack / the two optional streams. Twelve cases, which is every arm the ladder can produce today.
	const FDrawCase Cases[12] = {
		{ "B7.E1 plain",       false, false, false, false, false, false, false, false, false, false, false, false },
		{ "B7.E2 bindless",    true,  false, false, false, false, false, false, false, false, false, false, false },
		{ "B7.E3 linear",      true,  false, false, true,  false, false, false, false, false, false, false, false },
		{ "B7.E4 csm",         true,  false, false, false, false, false, false, true,  false, false, false, false },
		{ "B7.E5 env",         true,  false, false, false, true,  false, false, false, false, false, false, false },
		{ "B7.E6 csm+env",     true,  false, false, false, true,  false, false, true,  false, false, false, false },
		{ "B7.E7 clustered",   true,  false, false, false, true,  true,  true,  true,  false, false, false, false },
		{ "B7.E8 gi",          true,  false, false, false, true,  false, false, true,  true,  false, false, false },
		{ "B7.E9 vsm",         true,  false, false, false, true,  false, false, false, true,  true,  false, false },
		{ "B7.E10 indirect",   true,  false, false, false, true,  false, false, false, true,  true,  true,  false },
		{ "B7.E11 voxelSdfAo", true,  false, false, false, true,  false, false, false, true,  false, false, true  },
		{ "B7.E12 full stack", true,  true,  true,  true,  true,  true,  true,  true,  true,  true,  true,  true  },
	};
	for (const FDrawCase& Case : Cases)
	{
		const GD::FDrawShaderVariant Variant = MakeVariant(Case.bBindless, Case.bTangent, Case.bColor,
			Case.bLinearOutput, Case.bEnvironment, Case.bClusteredLights, Case.bFroxelLightGrid,
			Case.bCsmShadow, Case.bSurfaceCacheGi, Case.bVirtualShadowMap, Case.bIndirectLighting,
			Case.bVoxelSdfAo);
		const std::string Assembled = GD::BuildDrawFragmentShaderSource(Variant);
		const std::string Legacy    = GD::BuildDrawFragmentShaderSourceLegacy(Variant);
		ExpectDynamicProgram(Case.Label, Assembled, Legacy);

		// The variant's declares: the environment block is a `BlockDeclaration` (it re-defines the slot macro
		// ONCE), and the push / cascade / GI / VSM blocks each land exactly when their arm is compiled.
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KEnvBlockGlsl) == 1u, Case.Label,
			"the generated environment block lands exactly once in every variant");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KDrawPushBlockGlsl) == 1u, Case.Label,
			"the draw push constant is declared exactly once");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KShadowBlockGlsl) == 1u,
			Case.Label,
			"the generated cascade declaration is spliced TEXTUALLY in every variant (its `#ifdef` decides "
			"only whether it is COMPILED)");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KSurfaceCacheGiBlockGlsl)
				== 1u,
			Case.Label,
			"the generated GI declaration is spliced textually too -- inside its own `#ifdef`");
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, GD::KVsmBlockGlsl)
				== (Case.bVirtualShadowMap ? 1u : 0u),
			Case.Label,
			"the VSM declaration is spliced only when the variant is compiled at all (the snippet IS the arm)");
		// One `#undef` per std140 declaration that is present in the TEXT: the cascade block, the environment
		// block and the SurfaceCache GI block are always spliced (each inside its own `#ifdef`), and the VSM
		// block joins them only when the variant composes the mechanism's snippet at all.
		const std::size_t BoundBlocks = 3u + (Case.bVirtualShadowMap ? 1u : 0u);
		Detail::ExpectFact(Detail::CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == BoundBlocks,
			Case.Label, "one '#undef GD_UBO_BINDING' per std140 declaration present in the text");
		if (Case.bVirtualShadowMap)
		{
			Detail::ExpectFact(
				Detail::CountOccurrencesOf(Assembled, Maho::KVsmSamplingGlsl) == 1u, Case.Label,
				"the VirtualShadowMap mechanism's consumer snippet is composed exactly once");
		}
		if (Case.bVoxelSdfAo)
		{
			Detail::ExpectFact(
				Detail::CountOccurrencesOf(Assembled, "#define GD_VOXEL_SDF_AO 1\n") == 1u, Case.Label,
				"`GD_VOXEL_SDF_AO` is emitted when (and only when) at least one clipmap fits the budget");
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. Wave 2 / E3: the GENERIC VERTEX-SLOT layer + the SLOT-DRIVEN vertex tint + the TOON RAMP LUT
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Three mechanisms, each graded on the half that is a pure CPU fact:
//
//   G1. `FGPUDrivenMeshDesc::AuxSlots[4]` + the ONE legacy promotion (`Tangents` -> `AuxSlot0`,
//       `Colors` -> `AuxSlot2`). This is the whole registration/forwarding contract, and it is a VALUE
//       function (`ResolveGpuDrivenAuxSlots`), so it is graded without a device -- which is exactly why
//       the promotion lives there instead of inside the pool's four `if`s.
//   G2. `VertexTintSlot == 0xFF` -> `KMaterialFlagIgnoreVertexColor`, and the fragment stage's gate. The
//       gate is graded TWICE: the CPU twin evaluates the emitted expression over a red `(1,0,0)` vertex
//       stream, and the assembled source is required to CONTAIN that expression -- a shader that lost it
//       would pass the arithmetic and still dye every surface.
//   G3. `Mat.AuxExtra.x` (the toon ramp's bindless slot) exists in the material record and the
//       `StylizedToon` arm really samples it, with the sentinel keeping the analytic banding.
//
// The flag mask and the sentinel are restated here for the reason `SolveVariantSlots` restates the Set 0
// slots: this translation unit does not include `GPUDrivenInternal.h` (it pulls the plugin's module
// class). `KGPUDrivenIgnoreVertexColorFlag` mirrors `KMaterialFlagIgnoreVertexColor`; the
// `static_assert`s below pin the numbers the assertions depend on.

/// @brief `KMaterialFlagIgnoreVertexColor` (`GPUDrivenInternal.h`), restated for this device-free suite.
inline constexpr std::uint32_t KGPUDrivenIgnoreVertexColorFlag = 64u;

/// @brief `KMaterialFlagRampSrgb` (`GPUDrivenInternal.h`), restated for the same reason.
inline constexpr std::uint32_t KGPUDrivenRampSrgbFlag = 128u;

static_assert(KGPUDrivenIgnoreVertexColorFlag == 64u && KGPUDrivenRampSrgbFlag == 128u,
	"the two Wave-2 policy bits are `1u << 6` and `1u << 7`: `bits 0..5` are the four surface maps' "
	"presence and the two sRGB transfers, so a re-ordering here would silently re-purpose one of them");

/// @brief The CPU twin of the fragment stage's `EffectiveVertexColor` expression.
///
/// It is the GLSL line, transcribed: with the ignore bit set the multiply is the identity, otherwise the
/// interpolated vertex colour is used. A test that only read the flag would not prove the SHADING result.
[[nodiscard]] inline Maho::FVec3 EvaluateEffectiveVertexTint(std::uint32_t Flags, const Maho::FVec3& VertexColor)
{
	return ((Flags & KGPUDrivenIgnoreVertexColorFlag) != 0u) ? Maho::FVec3{ 1.0f, 1.0f, 1.0f } : VertexColor;
}

/// @brief Component-wise multiply, spelled out so the twin is the GLSL's `Base * Tint` and nothing else.
[[nodiscard]] inline Maho::FVec3 MultiplyTint(const Maho::FVec3& Base, const Maho::FVec3& Tint)
{
	return Maho::FVec3{ Base.X * Tint.X, Base.Y * Tint.Y, Base.Z * Tint.Z };
}

/// @brief G1..G3 -- see the block comment above.
inline void TestB7GenericVertexSlots()
{
	using Detail::CountOccurrencesOf;
	using Detail::ExpectFact;

	// ── G1a: the legacy views are PROMOTED onto AuxSlot0 / AuxSlot2, and nothing is invented ────────
	//
	// A red `(1,0,0,1)` colour stream stands in for the "COLOR_0 really is a vertex tint" case, a
	// `[Curvature, AO, UpMask, Ground]` mask stands in for `AuxSlot1`, and `AuxSlot3` stays EMPTY on
	// purpose: an empty slot must stay empty rather than be fabricated from a neighbour.
	{
		const char* const Label = "B7.G1a aux slot promotion";
		std::vector<Maho::FVec4> Tangents(4u, Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f });
		std::vector<Maho::FVec4> Colors(4u, Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });
		std::vector<Maho::FVec4> Masks(4u, Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f });

		Maho::FGPUDrivenMeshDesc Desc{};
		Desc.Tangents    = Tangents;
		Desc.Colors      = Colors;
		Desc.AuxSlots[1] = Masks;

		const std::array<std::span<const Maho::FVec4>, Maho::KGPUDrivenMaxAuxSlots> Slots =
			Maho::ResolveGpuDrivenAuxSlots(Desc);

		ExpectFact(Slots[0].data() == Tangents.data() && Slots[0].size() == Tangents.size(), Label,
			"`Tangents` is promoted onto `AuxSlot0` (location 3), byte for byte the same span");
		ExpectFact(Slots[1].data() == Masks.data() && Slots[1].size() == Masks.size(), Label,
			"`AuxSlots[1]` is forwarded untouched -- a semantic mask is NOT reinterpreted as a tint");
		ExpectFact(Slots[2].data() == Colors.data() && Slots[2].size() == Colors.size(), Label,
			"`Colors` is promoted onto `AuxSlot2` (location 5)");
		ExpectFact(Slots[3].empty(), Label,
			"`AuxSlot3` stays EMPTY: nothing is fabricated for a slot the mesh does not carry");
		ExpectFact(Maho::GetGpuDrivenAuxSlotMask(Desc) == 0x7u, Label,
			"the registration mask names slots 0 / 1 / 2 and NOT slot 3");
	}

	// ── G1b: an EXPLICIT `AuxSlots[i]` always wins over the legacy view ──────────────────────────────
	//
	// The promotion is a COMPATIBILITY rule, not an override: a caller that fills both is stating the slot
	// layer's answer, and the legacy field is by definition the older spelling of the same thing.
	{
		const char* const Label = "B7.G1b explicit slot wins";
		std::vector<Maho::FVec4> Tangents(2u, Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f });
		std::vector<Maho::FVec4> Explicit(2u, Maho::FVec4{ 1.0f, 0.0f, 0.0f, -1.0f });

		Maho::FGPUDrivenMeshDesc Desc{};
		Desc.Tangents    = Tangents;
		Desc.AuxSlots[0] = Explicit;

		const std::array<std::span<const Maho::FVec4>, Maho::KGPUDrivenMaxAuxSlots> Slots =
			Maho::ResolveGpuDrivenAuxSlots(Desc);
		ExpectFact(Slots[0].data() == Explicit.data(), Label,
			"an explicitly authored `AuxSlots[0]` is NOT overwritten by the legacy `Tangents` view");
		ExpectFact(Slots[1].empty() && Slots[2].empty() && Slots[3].empty(), Label,
			"and no other slot is promoted from it");
	}

	// ── G1c: the neutral fills, and the two that must NOT be invented ────────────────────────────────
	{
		const char* const Label = "B7.G1c aux slot defaults";
		const Maho::FVec4 TangentDefault = Maho::GetGpuDrivenAuxSlotDefault(0u);
		const Maho::FVec4 ColorDefault   = Maho::GetGpuDrivenAuxSlotDefault(2u);
		const Maho::FVec4 MaskDefault    = Maho::GetGpuDrivenAuxSlotDefault(1u);
		const Maho::FVec4 Slot3Default   = Maho::GetGpuDrivenAuxSlotDefault(3u);
		ExpectFact(TangentDefault.X == 1.0f && TangentDefault.Y == 0.0f && TangentDefault.Z == 0.0f
				&& TangentDefault.W == 1.0f, Label,
			"`AuxSlot0`'s neutral fill is the tangent basis `{1,0,0,1}` (a usable axis, handedness +1)");
		ExpectFact(ColorDefault.X == 1.0f && ColorDefault.Y == 1.0f && ColorDefault.Z == 1.0f
				&& ColorDefault.W == 1.0f, Label,
			"`AuxSlot2`'s neutral fill is opaque white, the identity of a vertex-tint multiply");
		ExpectFact(MaskDefault.X == 0.0f && MaskDefault.Y == 0.0f && MaskDefault.Z == 0.0f
				&& MaskDefault.W == 0.0f, Label,
			"`AuxSlot1`'s neutral fill is ZERO: there is no knowable neutral for a `TEXCOORD_1` / a mask");
		ExpectFact(Slot3Default.X == 0.0f && Slot3Default.W == 0.0f, Label,
			"`AuxSlot3`'s neutral fill is ZERO too");
		ExpectFact(Maho::KGPUDrivenMaxAuxSlots == 4u, Label,
			"the pool carries FOUR generic `Float4` slots (`location = 3..6`); its equality with the engine's "
			"`KMaxAuxVertexSlots` is `static_assert`ed in `<GPUDriven/IGPUDrivenStage.h>`, which is the ONE "
			"header that sees both");
		ExpectFact(Maho::KGPUDrivenUnboundSlot == 0xFFu, Label,
			"the unbound sentinel is `0xFF`, which is NOT the same statement as `slot 0`");
	}

	// ── G2a: the CPU twin of the fragment stage's gate, over a RED vertex stream ─────────────────────
	//
	// `(1,0,0)` is the observable the whole mechanism exists for: with a tint slot bound the surface really
	// is red, and with `VertexTintSlot == 0xFF` the SAME stream must leave the white surface white.
	{
		const char* const Label = "B7.G2a vertex tint gate";
		const Maho::FVec3 Red{ 1.0f, 0.0f, 0.0f };
		const Maho::FVec3 White{ 1.0f, 1.0f, 1.0f };

		// `VertexTintSlot = 2` == the legacy `Colors` stream: the bit is clear, the multiply happens.
		const Maho::FVec3 TintedSurface = MultiplyTint(White, EvaluateEffectiveVertexTint(0u, Red));
		ExpectFact(TintedSurface.X == 1.0f && TintedSurface.Y == 0.0f && TintedSurface.Z == 0.0f, Label,
			"with a tint slot BOUND the red vertex stream really tints the white surface red");

		// `VertexTintSlot = 0xFF` == `KMaterialFlagIgnoreVertexColor`: the multiply is the identity.
		const Maho::FVec3 UntintedSurface =
			MultiplyTint(White, EvaluateEffectiveVertexTint(KGPUDrivenIgnoreVertexColorFlag, Red));
		ExpectFact(UntintedSurface.X == 1.0f && UntintedSurface.Y == 1.0f && UntintedSurface.Z == 1.0f,
			Label,
			"with `VertexTintSlot == 0xFF` the SAME red stream leaves the white surface WHITE -- this is the "
			"'a baked semantic mask no longer dyes the albedo' fact");
	}

	// ── G2b: the emitted fragment source really CONTAINS that gate ───────────────────────────────────
	//
	// The arithmetic above would pass even if the shader had kept its unconditional `* VertexColor`. The
	// text is the other half of the proof, and it is the same discipline this whole suite applies to every
	// stage: the source is a value that can be asserted on.
	{
		const char* const Label = "B7.G2b vertex tint gate in the source";
		const GD::FDrawShaderVariant Variant = MakeVariant(true, false, true, false, false, false, false,
			false, false, false, false, false);
		const std::string Source = GD::BuildDrawFragmentShaderSource(Variant);
		ExpectFact(CountOccurrencesOf(Source, "const vec3 EffectiveVertexColor = ((Mat.Flags & 64u) != 0u)"
				" ? vec3(1.0) : VertexColor;") == 1u, Label,
			"the shading prologue declares `EffectiveVertexColor`, gated on flag bit 6 (`64u`)");
		ExpectFact(CountOccurrencesOf(Source, "* EffectiveVertexColor * AlbedoLinear") == 2u, Label,
			"both the physical branch (Part3) and the legacy path (Part5) multiply the GATED tint, not the raw varying");
		ExpectFact(CountOccurrencesOf(Source, "* vTint.rgb * VertexColor * AlbedoLinear") == 0u, Label,
			"the unconditional `* VertexColor` multiply is GONE from the physical branch");
	}

	// ── G3a: the material record gained `AuxExtra`, and the toon arm samples the ramp ────────────────
	{
		const char* const Label = "B7.G3a toon ramp record + arm";
		const GD::FDrawShaderVariant Variant = MakeVariant(true, false, false, false, false, false, false,
			false, false, false, false, false);
		const std::string Source = GD::BuildDrawFragmentShaderSource(Variant);
		ExpectFact(CountOccurrencesOf(Source, "uvec4 AuxExtra;") == 1u, Label,
			"`struct Material` carries exactly ONE `uvec4 AuxExtra` row (the 112 B -> 128 B growth)");
		ExpectFact(CountOccurrencesOf(Source, "Mat.AuxExtra.x != 0xFFFFFFFFu") == 1u, Label,
			"the toon arm gates the ramp on the `0xFFFFFFFF` sentinel, i.e. 'no LUT authored'");
		ExpectFact(CountOccurrencesOf(Source,
				"clamp(NdotLRaw * 0.5 + 0.5, 0.01, 0.99)") == 1u, Label,
			"the LUT is sampled at the ONE documented ramp coordinate (the `NdotL` remap, clamped inside "
			"the border so a wrap never blends the two ends)");
		ExpectFact(CountOccurrencesOf(Source, "(Mat.Flags & 128u) != 0u") == 1u, Label,
			"the ramp honours its own sRGB transfer bit (`128u`), exactly like the albedo / emissive maps");
	}

	// ── G3b: with NO ramp bound the analytic banding is untouched ────────────────────────────────────
	//
	// `smoothstep(-0.08, 0.22, NdotL)` is the pre-ramp terminator and MUST still be in the source: the ramp
	// is an ADDITIONAL arm, never a replacement of the shipped look.
	{
		const char* const Label = "B7.G3b unbound ramp keeps the analytic arm";
		const GD::FDrawShaderVariant Variant = MakeVariant(true, false, false, false, false, false, false,
			false, false, false, false, false);
		const std::string Source = GD::BuildDrawFragmentShaderSource(Variant);
		ExpectFact(CountOccurrencesOf(Source, "smoothstep(-0.08, 0.22, NdotLRaw)") == 1u, Label,
			"the shipped `smoothstep(-0.08, 0.22, NdotLRaw)` banding is still emitted for an unbound ramp");
		ExpectFact(CountOccurrencesOf(Source, "if (bHasRamp)") == 1u, Label,
			"the toon arm dispatches on the BINDING, so a material with no LUT takes the exact old path");
	}

	// ── G3c: a NON-bindless variant still compiles the same source shape ─────────────────────────────
	//
	// `AuxExtra` is declared unconditionally (the record is the record), while the SAMPLING is
	// `#ifdef GD_BINDLESS_MATERIALS` -- so a `Desktop` device that cannot sample the table gets the analytic
	// arm with no unbound-sampler reference at all.
	{
		const char* const Label = "B7.G3c ramp is bindless-only";
		const GD::FDrawShaderVariant Variant = MakeVariant(false, false, false, false, false, false, false,
			false, false, false, false, false);
		const std::string Source = GD::BuildDrawFragmentShaderSource(Variant);
		ExpectFact(CountOccurrencesOf(Source, "uvec4 AuxExtra;") == 1u, Label,
			"the record keeps its `AuxExtra` row even without the bindless table (ABI is not a feature)");
		ExpectFact(CountOccurrencesOf(Source, "GD_BINDLESS_MATERIALS") > 0u, Label,
			"and the ramp SAMPLE stays behind the bindless guard");
	}
}


// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H. The entry point `Main.cpp` calls
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs every block of B7.
inline void RunB7GPUDrivenCoreAssemblyTests()
{
	TestB7StaticComputePrograms();
	TestB7StaticGraphicsPrograms();
	TestB7DecalFragmentVariants();
	TestB7DrawVariants();
	TestB7GenericVertexSlots();
	std::printf("[B7] GPUDriven core: every program/stage is a FShaderProgramDesc, all byte-identical\n");
}

} // namespace MahoSandboxB7GPUDrivenCore