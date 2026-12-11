/// @file
/// @brief ACCEPTANCE SUITE for B2 / F2 — the PROGRAM ASSEMBLY CONTRACT (`FShaderProgramDesc` +
///        `AssembleShaderProgram`, `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` G4 / F2).
///
/// Contract of this header (identical to every other `Wave*Tests.h`, i.e. the reason it is INCLUDED and
/// not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunB2ShaderProgramDescTests()` once, near the end of `main()`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. That is the point of the design
///      it grades -- the contract's validator (`CheckShaderProgramDesc`) is a `constexpr` function over
///      the description's parts, and the assembler is a `std::string` append loop, so "the shader text
///      this program compiles is exactly the text it compiled before" is a CI result in a process that
///      never created a `VkDevice`.
///   3. The ORACLE is independent: `BuildCullShaderSourceLegacy()` is the PRE-F2 assembly of the very same
///      program, kept verbatim and marked DIAGNOSTIC-ONLY. The two strings are compared byte for byte AND
///      by SHA-256, so a byte of drift in any part, in the block order or in the `#define` shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// `GPUDriven.Cull` used to be assembled by a hand-written sequence:
///
///     Source.append(KCullShaderPrologue);
///     SpliceBlockMarkers(Source, KCullShaderPrologueBlocks);         // Source.find("//@MAHO_UBO_BLOCK@")
///     SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);         // another find()
///     Source.append(KClusterLodCutGlsl);                             // the shared math, appended by the caller
///     ...
///
/// It is now one `FShaderProgramDesc` (`KCullProgramDesc`) walked by the renderer's ONE assembler. Two
/// properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block B: byte equality + SHA-256 + the `#define`/marker counts);
///   * the DESC says what the old code did (block A: one `Preamble`, one `#version`, five block parts,
///     the one `Binding` token), and the assembler refuses every way a caller could break that
///     (block C: one mutation per rule, with the exact violation).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch does not add a THIRD SHA-256 to the repository (there are already two: `GameplaySave` and
/// `Material`). It exposes the first 128 bits; that is 2^-128 collision resistance for a reconciliation,
/// and it is never the only evidence: the full bytes are compared as well, so a (hypothetical) digest
/// collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"
// B2, second half: the VirtualShadowMap plugin's twelve complete sources AND the eight fragments they compose
// from. The PRIVATE headers are included by path, exactly like `GPUDrivenShaders.h` above: their
// `#include "Shaders/<VarName>.glsl.h"` resolves through the build directory `maho_embed_shaders` exports on
// `VirtualShadowMap.Interfaces`, and both the public and the private `.glsl` of a target land in that ONE
// directory. Nothing is edited in them -- this header only READS the descs and calls the retained
// `DIAGNOSTIC-ONLY` builders.
#include "../../../Plugins/Rendering/VirtualShadowMap/Private/VsmGpuPageAllocatorShaders.h"
#include "../../../Plugins/Rendering/VirtualShadowMap/Private/VsmGpuPageMarkerShaders.h"
#include "../../../Plugins/Rendering/VirtualShadowMap/Private/VsmGpuPageWorkItemsShaders.h"
#include "../../../Plugins/Rendering/VirtualShadowMap/Public/VirtualShadowMap/VsmShaders.h"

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

namespace MahoSandboxB2
{

using Maho::AssembleShaderProgram;
using Maho::BlockPart;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FShaderDefine;
using Maho::FShaderProgramAssemblyCheck;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::PreamblePart;
using Maho::SourcePart;
using Maho::ToString;

using Maho::GPUDriven::Detail::BuildCullShaderSource;
using Maho::GPUDriven::Detail::BuildCullShaderSourceLegacy;
using Maho::GPUDriven::Detail::KCullProgramDesc;
using Maho::GPUDriven::Detail::KCullProgramParts;
using Maho::GPUDriven::Detail::KCullShaderEpilogue;
using Maho::GPUDriven::Detail::KCullShaderPrologue;
using Maho::GPUDriven::Detail::KClusterLodCutGlsl;
using Maho::GPUDriven::Detail::KOccludedByPyramidGlsl;
using Maho::GPUDriven::Detail::KSphereProjectionGlsl;
using Maho::GPUDriven::Detail::KUboBlockMarker;

// ── The VirtualShadowMap programs (the second half of B2) ────────────────────────────────────────
// The assembly contract's own names, re-stated here because a VSM source is where the `Preamble` /
// `BlockDeclaration` split is load-bearing (a `.glsl` NEVER carries `#version`): `KVsmVersionLine` is the
// ONE prologue literal and `KVsmBlockMarker` is the line the descs consume.
using Maho::KVsmBlockMarker;
using Maho::KVsmVersionLine;

// The public profiles: the shared core + the sampling snippet (fragments), then the four programs.
using Maho::KVsmCoreGlsl;
using Maho::KVsmSamplingBodyGlsl;
using Maho::KVsmPageMarkingBodyBlocks;
using Maho::KVsmPageMarkingBodyGlsl;
using Maho::KVsmPageMarkingGlsl;
using Maho::KVsmPageMarkingProgramDesc;
using Maho::KVsmPageMarkingProgramParts;
using Maho::KVsmPageRasterFragmentGlsl;
using Maho::KVsmPageRasterFragmentProgramDesc;
using Maho::KVsmPageRasterFragmentProgramParts;
using Maho::KVsmPageRasterVertexGlsl;
using Maho::KVsmPageRasterVertexProgramDesc;
using Maho::KVsmPageRasterVertexProgramParts;
using Maho::KVsmRasterPushBlockGlsl;
using Maho::KVsmSmrtEvaluateGlsl;
using Maho::KVsmSmrtEvaluateProgramDesc;
using Maho::KVsmSmrtEvaluateProgramParts;
using Maho::VsmBuildPageMarkingGlslLegacy;
using Maho::VsmBuildPageRasterFragmentGlslLegacy;
using Maho::VsmBuildPageRasterVertexGlslLegacy;
using Maho::VsmBuildSmrtEvaluateGlslLegacy;

// The private profiles (M4-A / M4-B / M4-C).
using Maho::KVsmBuildPageWorkItemsGlsl;
using Maho::KVsmBuildPageWorkItemsProgramDesc;
using Maho::KVsmBuildPageWorkItemsProgramParts;
using Maho::KVsmMarkPagesFromPixelsGlsl;
using Maho::KVsmMarkPagesFromPixelsProgramDesc;
using Maho::KVsmMarkPagesFromPixelsProgramParts;
using Maho::KVsmPageAllocatorAllocPrefixParts;
using Maho::KVsmPageAllocatorAllocateGlsl;
using Maho::KVsmPageAllocatorAllocateProgramDesc;
using Maho::KVsmPageAllocatorAppendGlsl;
using Maho::KVsmPageAllocatorAppendProgramDesc;
using Maho::KVsmPageAllocatorClearGlsl;
using Maho::KVsmPageAllocatorClearProgramDesc;
using Maho::KVsmPageAllocatorClearProgramParts;
using Maho::KVsmPageAllocatorGlsl;
using Maho::KVsmPageAllocatorPackGlsl;
using Maho::KVsmPageAllocatorPackProgramDesc;
using Maho::KVsmPageAllocatorPackProgramParts;
using Maho::KVsmPageAllocatorPreambleGlsl;
using Maho::KVsmPageAllocatorUpdateGlsl;
using Maho::KVsmPageAllocatorUpdateProgramDesc;
using Maho::KVsmPageRasterInstancedVertexGlsl;
using Maho::KVsmPageRasterInstancedVertexProgramDesc;
using Maho::KVsmPageRasterInstancedVertexProgramParts;
using Maho::KVsmPageWorkItemConstantsGlsl;
using Maho::KVsmPageWorkParamsBlockGlsl;
using Maho::VsmBuildBuildPageWorkItemsGlslLegacy;
using Maho::VsmBuildPageAllocatorAllocateGlslLegacy;
using Maho::VsmBuildPageAllocatorAppendGlslLegacy;
using Maho::VsmBuildPageAllocatorClearGlslLegacy;
using Maho::VsmBuildPageAllocatorPackGlslLegacy;
using Maho::VsmBuildPageAllocatorUpdateGlslLegacy;
using Maho::VsmBuildPageRasterInstancedVertexGlslLegacy;
using Maho::VsmBuildMarkPagesFromPixelsGlslLegacy;
using Maho::VsmMakeStorageBufferBindingGlsl;

// ── The EIGHT VSM fragments (the second half of this batch) ─────────────────────────────────────
// A fragment is a desc with NO `Preamble` and NO `#version`, assembled by `AssembleShaderFragment`. Each one
// below is reconciled against its retained `DIAGNOSTIC-ONLY` pre-desc builder, exactly like the programs of
// blocks E/F.
using Maho::AssembleShaderFragment;
using Maho::CheckShaderFragmentDesc;
using Maho::KVsmCoreFragmentDesc;
using Maho::KVsmCoreFragmentParts;
using Maho::KVsmPageAllocatorDefineGlsl;
using Maho::KVsmPageAllocatorDefinesFragmentDesc;
using Maho::KVsmPageAllocatorPreludeFragmentDesc;
using Maho::KVsmPageAllocatorPreludeFragmentParts;
using Maho::KVsmPageTileWorkItemFragmentDesc;
using Maho::KVsmPageTileWorkItemGlsl;
using Maho::KVsmPageWorkItemBindingsFragmentDesc;
using Maho::KVsmPageWorkItemBindingsGlsl;
using Maho::KVsmPageWorkItemConstantsFragmentDesc;
using Maho::KVsmPageWorkItemConstantsFragmentParts;
using Maho::KVsmSamplingFragmentDesc;
using Maho::KVsmSamplingFragmentParts;
using Maho::KVsmSmrtCotMaxRayAngleFragmentDesc;
using Maho::KVsmSmrtCotMaxRayAngleFragmentParts;
using Maho::KVsmSmrtCotMaxRayAngleGlsl;
using Maho::KVsmPageWorkItemBindingsFragmentParts;
using Maho::KVsmPageTileWorkItemFragmentParts;
using Maho::VsmBuildCoreGlslLegacy;
using Maho::VsmBuildPageAllocatorDefineGlslLegacy;
using Maho::VsmBuildPageAllocatorGlslLegacy;
using Maho::VsmBuildPageTileWorkItemGlslLegacy;
using Maho::VsmBuildPageWorkItemBindingsGlslLegacy;
using Maho::VsmBuildPageWorkItemConstantsGlslLegacy;
using Maho::VsmBuildSamplingGlslLegacy;
using Maho::VsmBuildSmrtCotMaxRayAngleGlslLegacy;

namespace Detail
{

/// @brief The `#version` banner every kernel in this plugin owns, and the pilot's only `Preamble`.
inline constexpr std::string_view KVersionLine = "#version 450\n";

/// @brief A stand-in for an ordinary GLSL fragment.
inline constexpr std::string_view KSyntheticFragment = "layout(local_size_x = 64) in;\n";

/// @brief A stand-in for a generated `std140` block: its slot is the `GD_UBO_BINDING` macro.
inline constexpr std::string_view KSyntheticBoundBlock =
	"layout(set = 0, binding = GD_UBO_BINDING) uniform TestBlock { vec4 Value; } uTest;\n";

/// @brief A stand-in for a generated storage block: its slot is already a literal in the text.
inline constexpr std::string_view KSyntheticStorageBlock =
	"layout(set = 0, binding = 7, std430) buffer TestBuffer { vec4 Rows[]; } uTest;\n";

/// @brief The two `Defines` shapes the assembler emits: one WITH a value and one BARE (`Value` empty).
///
/// The names are the exact tokens of the directives the byte assertions below expect (`#define FOO 1` and
/// `#define BAR`), so a shape change cannot hide behind a helper.
inline constexpr FShaderDefine KDefinesWithValueAndBare[] = { { "FOO", "1" }, { "BAR", "" } };

/// @brief One define, used by the negative cases that only need a NON-EMPTY list.
inline constexpr FShaderDefine KOneDefine[] = { { "GD_TEST", "1" } };

/// @brief A `Defines` list with an EMPTY name in the middle (the shape a resolver bug produces).
inline constexpr FShaderDefine KDefinesWithEmptyName[] = { { "FOO", "1" }, { "", "2" } };

/// @brief A `Defines` list that names the SAME macro twice (the shape a second resolver pass produces).
inline constexpr FShaderDefine KDefinesWithDuplicate[] = { { "FOO", "1" }, { "BAR", "" }, { "FOO", "2" } };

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

/// @brief The contract check over an ad-hoc part list (the negative cases of block C).
[[nodiscard]] inline FShaderProgramAssemblyCheck CheckPartsOf(const std::vector<FShaderProgramPart>& Parts,
	std::span<const FShaderDefine> Defines = {})
{
	const FShaderProgramDesc Desc{ "Synthetic.Program", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, Defines };
	return CheckShaderProgramDesc(Desc);
}

/// @brief Builds a desc over an ad-hoc part list, for the legal controls (`AssembleShaderProgram`).
[[nodiscard]] inline FShaderProgramDesc DescOf(const std::vector<FShaderProgramPart>& Parts,
	std::span<const FShaderDefine> Defines = {})
{
	return FShaderProgramDesc{ "Synthetic.Program", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, Defines };
}

/// @brief Asserts that `Parts` is rejected with exactly `Expected` (and, optionally, with `Defines` set).
inline void ExpectViolation(const std::vector<FShaderProgramPart>& Parts,
	EShaderProgramAssemblyViolation Expected, const char* Label,
	std::span<const FShaderDefine> Defines = {})
{
	const FShaderProgramAssemblyCheck Check = CheckPartsOf(Parts, Defines);
	if (Check.Violation != Expected)
	{
		std::printf("[B2] expected %s, got %s (offender #%zu peer #%zu) -- %s\n", ToString(Expected),
			ToString(Check.Violation), Check.Offender, Check.Peer, Label);
	}
	Expect(Check.Violation == Expected, Label);
}

/// @brief The FRAGMENT contract check over an ad-hoc part list (the negative cases of block H).
///
/// The fragment half of `CheckPartsOf`: same synthetic desc shape, the OTHER entry point. Both exist so a
/// negative case states which FORM it is grading, instead of relying on a flag.
[[nodiscard]] inline FShaderProgramAssemblyCheck CheckFragmentPartsOf(
	const std::vector<FShaderProgramPart>& Parts, std::span<const FShaderDefine> Defines = {})
{
	const FShaderProgramDesc Desc{ "Synthetic.Fragment", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, Defines };
	return CheckShaderFragmentDesc(Desc);
}

/// @brief Builds a FRAGMENT desc over an ad-hoc part list, for the legal controls (`AssembleShaderFragment`).
[[nodiscard]] inline FShaderProgramDesc FragmentDescOf(const std::vector<FShaderProgramPart>& Parts,
	std::span<const FShaderDefine> Defines = {})
{
	return FShaderProgramDesc{ "Synthetic.Fragment", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, Defines };
}

/// @brief Asserts that a FRAGMENT part list is rejected with exactly `Expected` (optionally with `Defines`).
inline void ExpectFragmentViolation(const std::vector<FShaderProgramPart>& Parts,
	EShaderProgramAssemblyViolation Expected, const char* Label,
	std::span<const FShaderDefine> Defines = {})
{
	const FShaderProgramAssemblyCheck Check = CheckFragmentPartsOf(Parts, Defines);
	if (Check.Violation != Expected)
	{
		std::printf("[B2] expected %s, got %s (offender #%zu peer #%zu) -- %s\n", ToString(Expected),
			ToString(Check.Violation), Check.Offender, Check.Peer, Label);
	}
	Expect(Check.Violation == Expected, Label);
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A compile-time proof of the two properties the batch exists for
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the validator is a PURE function (a call that
// needed a device, a service or an allocation could not appear here at all), and it is what makes the
// migrated program's shape a BUILD-time fact: a desc that would emit a second `#version`, splice a shared
// fragment twice or declare a block with no text cannot compile.

static_assert(CheckShaderProgramDesc(KCullProgramDesc).IsLegal(),
	"B2: `KCullProgramDesc` must satisfy the assembly contract at BUILD time");
static_assert(CountVersionDirectives(Detail::KVersionLine) == 1u,
	"B2: the version counter must see the one directive `Preamble` is built from");
static_assert(Maho::FirstLineOf(Detail::KVersionLine).starts_with("#version"),
	"B2: the preamble's first line IS the directive");

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The desc really describes the program (five blocks, one preamble, one binding)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2ProgramDescription()
{
	Expect(KCullProgramDesc.Id == "GPUDriven.Cull",
		"B2.A1: the program id is the stable name the pipeline's DebugName uses");
	Expect(KCullProgramDesc.Stage == EShaderStageType::Compute,
		"B2.A2: the cull kernel's stage is Compute (the stage the compiler call passes)");
	Expect(KCullProgramDesc.Defines.empty(),
		"B2.A3: `Defines` is reserved this batch, so the shipped desc carries none");
	Expect(KCullProgramDesc.Parts.data() == KCullProgramParts.data()
			&& KCullProgramDesc.Parts.size() == KCullProgramParts.size(),
		"B2.A4: the desc's parts ARE the static table (no copy, no second truth source)");

	// The FIRST part is the preamble and it is nothing but the version banner: the pre-F2 path had the
	// banner inside the kernel literal, where any caller could have prepended a second one.
	Expect(!KCullProgramParts.empty() && KCullProgramParts[0].Type == EShaderProgramPartType::Preamble,
		"B2.A5: part 0 is the Preamble");
	Expect(!KCullProgramParts.empty() && KCullProgramParts[0].Text == Detail::KVersionLine,
		"B2.A6: part 0 is exactly '#version 450\\n' -- the responsibility, not the whole head");

	std::size_t PreambleCount = 0u;
	std::size_t BlockCount    = 0u;
	std::size_t BoundBlocks   = 0u;
	std::size_t VersionCount  = 0u;
	bool bEveryBlockHasText   = true;
	for (const FShaderProgramPart& Part : KCullProgramParts)
	{
		PreambleCount += (Part.Type == EShaderProgramPartType::Preamble) ? 1u : 0u;
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++BlockCount;
			bEveryBlockHasText = bEveryBlockHasText && !Part.Text.empty();
			if (!Part.Binding.empty())
			{
				++BoundBlocks;
				Expect(Part.Binding == "0",
					"B2.A7: the one bound block (the per-view CullView, std140) carries the token '0'");
			}
		}
		VersionCount += CountVersionDirectives(Part.Text);
	}
	Expect(PreambleCount == 1u, "B2.A8: exactly ONE Preamble part");
	Expect(BlockCount == 5u, "B2.A9: five block declarations (4 storage + the per-view std140 block)");
	Expect(BoundBlocks == 1u,
		"B2.A10: exactly one block carries a Binding token (a storage block bakes its slot in its text)");
	Expect(bEveryBlockHasText, "B2.A11: every block part carries its generated declaration");
	Expect(VersionCount == 1u, "B2.A12: exactly one '#version' directive across every part");
	Expect(KCullShaderPrologue.starts_with(Detail::KVersionLine),
		"B2.A13: the Preamble IS the prologue literal's first line -- derived from the .glsl, not invented");
	Expect(KCullShaderPrologue.size() > Detail::KVersionLine.size()
			&& KCullProgramParts.size() > 1u && !KCullProgramParts[1].Text.empty(),
		"B2.A14: the rest of the literal's head is its own SourceText part (the split loses no byte)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. THE RECONCILIATION: the old path and the desc path produce the same bytes
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2ByteReconciliation()
{
	const std::string Assembled = BuildCullShaderSource();
	const std::string Legacy    = BuildCullShaderSourceLegacy();

	// The two digests are printed so a reader of the log can compare them WITHOUT trusting the boolean
	// below: the whole point of a reconciliation is that the evidence is visible.
	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = Detail::DigestOf(Legacy);
	std::printf("[B2] assembled (desc) %s : %zu bytes\n", AssembledDigest.ToHexString().c_str(),
		Assembled.size());
	std::printf("[B2] assembled (legacy) %s : %zu bytes\n", LegacyDigest.ToHexString().c_str(),
		Legacy.size());

	Expect(AssembledDigest.IsValid(), "B2.B1: the digest of the assembled source is fed (non-zero)");
	Expect(Assembled.size() == Legacy.size(), "B2.B2: the two paths produce the same LENGTH");
	Expect(Assembled == Legacy,
		"B2.B3: HARD: the desc-driven source is BYTE-IDENTICAL to the pre-F2 source");
	Expect(AssembledDigest == LegacyDigest,
		"B2.B4: HARD: the two paths hash to the same SHA-256 digest (the reconciliation artifact)");
	// A digest equality on two EMPTY strings would also pass, so the size is asserted against the parts:
	// the assembled source can never be shorter than the sum of its parts' text.
	std::size_t PartsBytes = 0u;
	for (const FShaderProgramPart& Part : KCullProgramParts)
	{
		PartsBytes += Part.Text.size();
	}
	Expect(Assembled.size() > PartsBytes,
		"B2.B5: the assembled source is longer than the raw parts, i.e. the block splices really happened");

	// The migration's own premise: the desc path consumed EVERY marker. A leftover marker in the assembled
	// text would mean a declaration that reached glslang as a comment (the kernel would read a block that
	// was never declared).
	Expect(Detail::CountOccurrencesOf(Assembled, KUboBlockMarker) == 0u,
		"B2.B6: the assembled source carries ZERO leftover '//@MAHO_UBO_BLOCK@' markers");
	Expect(Assembled.starts_with(Detail::KVersionLine),
		"B2.B7: the assembled source starts with '#version 450' (glslang's first-token rule)");
	Expect(Detail::CountOccurrencesOf(Assembled, "#version") == 1u,
		"B2.B8: the assembled source carries exactly ONE '#version' line");

	// The three shared fragments are spliced ONCE each -- the defect class F2 exists for ("a caller
	// appended the common math library a second time").
	Expect(Detail::CountOccurrencesOf(Assembled, KClusterLodCutGlsl) == 1u,
		"B2.B9: the shared Cluster-LOD cut appears exactly once");
	Expect(Detail::CountOccurrencesOf(Assembled, KSphereProjectionGlsl) == 1u,
		"B2.B10: the shared sphere-projection half appears exactly once");
	Expect(Detail::CountOccurrencesOf(Assembled, KOccludedByPyramidGlsl) == 1u,
		"B2.B11: the shared HZB-occlusion half appears exactly once");

	// The ONE bound block is the per-view `std140` block: exactly one `#define GD_UBO_BINDING 0`, and one
	// `#undef` that makes a second declaration in the same source possible at all.
	Expect(Detail::CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING 0\n") == 1u,
		"B2.B12: the per-view block's slot is defined exactly once, as slot 0");
	Expect(Detail::CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 1u,
		"B2.B13: exactly one '#undef' -- only the std140 block re-defines the slot macro");
	Expect(Assembled.find(KCullShaderEpilogue) != std::string::npos,
		"B2.B14: the epilogue (main) is present");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The contract: one mutation per rule, with the exact violation
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2ContractViolations()
{
	using Detail::KSyntheticBoundBlock;
	using Detail::KSyntheticFragment;
	using Detail::KVersionLine;

	// C1: nothing declared at all.
	Detail::ExpectViolation({}, EShaderProgramAssemblyViolation::NoParts,
		"B2.C1: an empty part list is rejected");

	// C2: no preamble -- the old "the caller forgot the header" defect.
	Detail::ExpectViolation({ SourcePart("#version 450\n") },
		EShaderProgramAssemblyViolation::MissingPreamble,
		"B2.C2: a '#version' living in a SourceText is not a preamble");

	// C3: two preambles -- the old "a caller emitted its own header" defect, which glslang reports as a
	//     '#version must be first' error and which reads like a shader bug. The two texts DIFFER on purpose:
	//     two identical ones would be reported as a duplicated part first, and this case is about the role.
	Detail::ExpectViolation({ PreamblePart(KVersionLine), PreamblePart("#version 450 // a second header\n"),
							 SourcePart(KSyntheticFragment) },
		EShaderProgramAssemblyViolation::MultiplePreambles,
		"B2.C3: two Preamble parts are rejected");

	// C4: a non-empty part before the preamble (`#version` would not be the first token).
	Detail::ExpectViolation({ SourcePart("// a comment\n"), PreamblePart(KVersionLine) },
		EShaderProgramAssemblyViolation::PreambleNotFirst,
		"B2.C4: text before the Preamble is rejected");

	// C5: a preamble that carries no directive at all.
	Detail::ExpectViolation({ PreamblePart("// no directive here\n") },
		EShaderProgramAssemblyViolation::MissingVersionDirective,
		"B2.C5: a preamble without '#version' is rejected");

	// C6: the directive appears twice (in a preamble AND in a fragment).
	Detail::ExpectViolation(
		{ PreamblePart(KVersionLine), SourcePart("#version 450\n"), SourcePart(KSyntheticFragment) },
		EShaderProgramAssemblyViolation::MultipleVersionDirectives,
		"B2.C6: two '#version' lines across the parts are rejected");

	// C7: the ONE directive is outside the preamble (the responsibility is misplaced).
	Detail::ExpectViolation({ PreamblePart("// banner\n"), SourcePart(KVersionLine) },
		EShaderProgramAssemblyViolation::VersionOutsidePreamble,
		"B2.C7: a '#version' outside the Preamble is rejected");

	// C8: a `#define` before the directive inside the same preamble (glslang rejects the order).
	Detail::ExpectViolation({ PreamblePart("#define GD_X 1\n#version 450\n") },
		EShaderProgramAssemblyViolation::PreambleVersionNotFirstLine,
		"B2.C8: a directive that is not the preamble's FIRST line is rejected");

	// C9: the shared math library appended twice -- a redeclaration, and the second of the two bugs the
	//     F2 design brief names.
	{
		const std::string_view Shared = "// the ONE shared math library\n";
		Detail::ExpectViolation({ PreamblePart(KVersionLine), SourcePart(Shared), SourcePart(Shared) },
			EShaderProgramAssemblyViolation::DuplicatedPart,
			"B2.C9: the same fragment twice is rejected (by literal identity, not by parsing)");
	}

	// C10: a block declaration with no text: a slot in the list that would splice nothing.
	Detail::ExpectViolation({ PreamblePart(KVersionLine), BlockPart(std::string_view{}) },
		EShaderProgramAssemblyViolation::BlockDeclarationWithoutText,
		"B2.C10: an empty BlockDeclaration is rejected");

	// C11: a binding token on a part that is not a block declaration (two responsibilities confused).
	{
		FShaderProgramPart Bad = SourcePart(KSyntheticFragment);
		Bad.Binding = "0";
		Detail::ExpectViolation({ PreamblePart(KVersionLine), Bad },
			EShaderProgramAssemblyViolation::BindingOnNonBlockPart,
			"B2.C11: a Binding on a SourceText is rejected");
	}

	// C12 / C13 / C14: `Defines` is EMITTED, and in the ONE legal position: after `#version ...\n`, before
	//      the rest of the Preamble. That position is what makes the field a RESOLVER's verdict instead of a
	//      caller's string concatenation -- a `#define` before the directive would make the directive
	//      illegal, and one after a part's text would introduce a macro in the middle of the declarations
	//      it governs.
	{
		const std::span<const FShaderDefine> Defines{ Detail::KDefinesWithValueAndBare };

		// The Preamble deliberately carries a SECOND line, so "before the rest of the preamble" is a real
		// position and the assertion cannot pass by accident on an empty tail.
		const std::string Preamble = std::string(KVersionLine) + std::string(KSyntheticFragment);
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(Preamble),
			SourcePart("void main() {}\n") };

		std::string Expected;
		Expected.append(KVersionLine);
		Expected.append("#define FOO 1\n");
		Expected.append("#define BAR\n");
		Expected.append(KSyntheticFragment);
		Expected.append("void main() {}\n");

		const std::string Assembled = AssembleShaderProgram(Detail::DescOf(Parts, Defines));
		Expect(Assembled == Expected,
			"B2.C12: `Defines` is emitted in LIST order, directly after `#version 450\\n` and before the "
			"Preamble's remaining text -- `#define FOO 1` (with a value), then the bare `#define BAR`");

		const std::size_t FirstDefineAt  = KVersionLine.size();
		const std::size_t SecondDefineAt = FirstDefineAt + std::string_view("#define FOO 1\n").size();
		Expect(Assembled.find("#define FOO 1\n") == FirstDefineAt
				&& Assembled.find("#define BAR\n") == SecondDefineAt,
			"B2.C13: ... at EXACTLY those offsets: the first define starts where the `#version` line ends, and "
			"the bare define follows it with no byte between them");

		Expect(Assembled.starts_with(KVersionLine)
				&& Detail::CountOccurrencesOf(Assembled, "#version") == 1u
				&& Detail::CountOccurrencesOf(Assembled, "#define") == 2u,
			"B2.C14: the defines neither move the directive off byte 0, nor add a second one, nor invent a "
			"third define line");
	}

	// C15: a Preamble whose `#version` line has NO trailing newline still assembles to a well-formed
	//      program: the directive's line is CLOSED before the first define instead of concatenating
	//      `#version 450` and `#define FOO 1` into one broken line.
	{
		const std::span<const FShaderDefine> Defines{ Detail::KDefinesWithValueAndBare };
		const std::vector<FShaderProgramPart> Parts{ PreamblePart("#version 450"),
			SourcePart("void main() {}\n") };
		Expect(AssembleShaderProgram(Detail::DescOf(Parts, Defines))
				== std::string("#version 450\n#define FOO 1\n#define BAR\nvoid main() {}\n"),
			"B2.C15: a one-line Preamble with no trailing newline gets the newline SUPPLIED before the "
			"defines -- a directive and a define never share a line");
	}

	// C16: an EMPTY define name is refused: `#define  <value>` is not a directive, and nothing could
	//      reference the macro. `Offender` is the index in `Defines` (not a part index).
	{
		const std::span<const FShaderDefine> Defines{ Detail::KDefinesWithEmptyName };
		const FShaderProgramAssemblyCheck Check = Detail::CheckPartsOf({ PreamblePart(KVersionLine) }, Defines);
		Expect(Check.Violation == EShaderProgramAssemblyViolation::EmptyDefineName && Check.Offender == 1u,
			"B2.C16: a define with an EMPTY Name is refused as EmptyDefineName, Offender = its index in "
			"`Defines`");
	}

	// C17: the SAME macro named twice is refused: the list is emitted in order, so the second entry would
	//      re-`#define` the first one (a glslang "macro redefined" error, or a line the resolver did not
	//      intend). `Offender` is the later entry, `Peer` the earlier one.
	{
		const std::span<const FShaderDefine> Defines{ Detail::KDefinesWithDuplicate };
		const FShaderProgramAssemblyCheck Check = Detail::CheckPartsOf({ PreamblePart(KVersionLine) }, Defines);
		Expect(Check.Violation == EShaderProgramAssemblyViolation::DuplicateDefineName
				&& Check.Offender == 2u && Check.Peer == 0u,
			"B2.C17: two defines with the SAME Name are refused as DuplicateDefineName, Offender = the later "
			"entry and Peer = the earlier one it would re-define");
	}

	// C18 / C19: the FRAGMENT form refuses the field outright -- a fragment owns no `#version`, so there is
	//      no legal position for the macros; the Complete program that consumes it emits them.
	{
		const std::span<const FShaderDefine> Defines{ Detail::KOneDefine };
		const std::vector<FShaderProgramPart> Parts{ SourcePart(KSyntheticFragment) };
		Detail::ExpectFragmentViolation(Parts, EShaderProgramAssemblyViolation::DefinesInFragment,
			"B2.C18: a FRAGMENT with a non-empty `Defines` is refused as DefinesInFragment -- emitting them "
			"here would put the macros before (or inside) the consumer's `#version`",
			Defines);
		Expect(Detail::CheckPartsOf(Parts, Defines).Violation
				== EShaderProgramAssemblyViolation::MissingPreamble,
			"B2.C19: ... and the same parts are a COMPLETE desc only once they carry a Preamble, i.e. the "
			"refusal above names the FORM and does not doubt the list");
	}

	// C20: the interaction F4 actually ships: defines AND a bound block in ONE desc -- the defines stay in
	//      the prologue, and the block's `#undef` / `#define <slot>` pair stays at the block's position.
	{
		const std::span<const FShaderDefine> Defines{ Detail::KDefinesWithValueAndBare };
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(KVersionLine), SourcePart(KSyntheticFragment),
			BlockPart(KSyntheticBoundBlock, "3") };
		std::string Expected;
		Expected.append(KVersionLine);
		Expected.append("#define FOO 1\n#define BAR\n");
		Expected.append(KSyntheticFragment);
		Expected.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 3\n");
		Expected.append(KSyntheticBoundBlock);
		Expect(AssembleShaderProgram(Detail::DescOf(Parts, Defines)) == Expected,
			"B2.C20: defines and a bound block coexist: the defines are emitted in the prologue and the "
			"block's '#undef' / '#define <slot>' pair stays at the block's position");
	}

	// C21: control -- a legal desc with one bound block assembles to EXACTLY the bytes the pre-F2 splice
	//      produced, including the `#undef` / `#define` pair.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(KVersionLine), SourcePart(KSyntheticFragment),
			BlockPart(KSyntheticBoundBlock, "3"), SourcePart("void main() {}\n") };
		std::string Expected;
		Expected.append(Detail::KVersionLine);
		Expected.append(KSyntheticFragment);
		Expected.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 3\n");
		Expected.append(KSyntheticBoundBlock);
		Expected.append("void main() {}\n");
		Expect(AssembleShaderProgram(Detail::DescOf(Parts)) == Expected,
			"B2.C21: a bound block emits '#undef' + '#define GD_UBO_BINDING <token>' before its text");
	}

	// C22: control -- a storage block (a literal slot inside its own text) emits NO `#define` line, which
	//      is exactly how the four storage blocks of the cull program splice today.
	{
		const std::vector<FShaderProgramPart> StorageParts{ PreamblePart(KVersionLine),
			BlockPart(Detail::KSyntheticStorageBlock) };
		const std::string Assembled = AssembleShaderProgram(Detail::DescOf(StorageParts));
		Expect(Assembled == std::string(KVersionLine) + std::string(Detail::KSyntheticStorageBlock),
			"B2.C22: a storage block (no Binding) splices its text verbatim and emits no define");
		Expect(Detail::CountOccurrencesOf(Assembled, "GD_UBO_BINDING") == 0u,
			"B2.C23: a storage block never mentions the std140 slot macro");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The assembler is a TRAVERSAL: the order is the list's, never a search result
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2AssemblyFollowsPartOrder()
{
	using Detail::KVersionLine;

	const std::string_view FirstPartText  = "// A\n";
	const std::string_view SecondPartText = "// B\n";

	const std::vector<FShaderProgramPart> PartsAB{ PreamblePart(KVersionLine), SourcePart(FirstPartText),
		SourcePart(SecondPartText) };
	const std::vector<FShaderProgramPart> PartsBA{ PreamblePart(KVersionLine), SourcePart(SecondPartText),
		SourcePart(FirstPartText) };
	const std::string AB = AssembleShaderProgram(Detail::DescOf(PartsAB));
	const std::string BA = AssembleShaderProgram(Detail::DescOf(PartsBA));

	Expect(AB == std::string(KVersionLine) + std::string(FirstPartText) + std::string(SecondPartText),
		"B2.D1: the assembled text is the parts in list order");
	Expect(BA == std::string(KVersionLine) + std::string(SecondPartText) + std::string(FirstPartText),
		"B2.D2: swapping two SourceText parts swaps exactly their text -- the order is DATA, not a find()");
	Expect(AB != BA, "B2.D3: the two orders really differ (the control above is not vacuous)");
}

namespace Vsm
{

/// @brief The reconciliation of ONE migrated VSM program: the desc bytes vs the retained legacy builder.
///
/// Every migrated program of `Plugins/Rendering/VirtualShadowMap` is graded by the SAME nine facts, and `Prefix`
/// names the program (`"B2.E1 VirtualShadowMap.PageMarking"`) so a failure is a diagnosis and not "some
/// VSM shader":
///   1. the desc carries a stable `Id` (the pipeline's `DebugName` family);
///   2. the desc satisfies the assembly contract;
///   3. the digest is fed (a reconciliation of two EMPTY strings would also "agree");
///   4. the two paths produce the same LENGTH;
///   5. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   6. HARD: the same SHA-256 digest — printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   7. `#version` at byte 0 (glslang's first-token rule);
///   8. exactly ONE `#version` line;
///   9. ZERO leftover `//@MAHO_UBO_BLOCK@` markers — i.e. every declaration really landed, and none of them
///      reached glslang as a comment (a kernel reading a block that was never declared).
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = Detail::DigestOf(Legacy);
	std::printf("[B2] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Desc.Id.empty(),
		(std::string(Prefix) + ": the desc carries a stable program Id").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with(Maho::KVsmVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(Detail::CountOccurrencesOf(Assembled, "#version") == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' line").c_str());
	Expect(Detail::CountOccurrencesOf(Assembled, Maho::KVsmBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
}

/// @brief The reconciliation of ONE migrated VSM **FRAGMENT**: the same nine facts, with the prologue ones
///        replaced by the property the fragment form PROMISES.
///
/// A fragment has no `#version` and no `Preamble`, so `ExpectReconciled`'s "starts with `#version`" and
/// "exactly ONE directive" would have to be inverted -- which is why this exists rather than an overload with
/// a flag (a flag would let a caller grade a fragment as a program). The facts:
///   1. the desc carries a stable `Id` (the fragment's own name);
///   2. `CheckShaderFragmentDesc` says the desc is legal (no `#version`, no `Preamble`, structure rules OK);
///   3. the digest is fed (a reconciliation of two EMPTY strings would also "agree");
///   4. the two paths produce the same LENGTH;
///   5. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   6. HARD: the same SHA-256 digest -- printed, so the evidence is readable without trusting the boolean;
///   7. ZERO `#version` directives in the ASSEMBLED text: the definition of a fragment, measured on the bytes
///      a consumer receives rather than on the checker's word for it;
///   8. ZERO leftover `//@MAHO_UBO_BLOCK@` markers: every declaration really landed;
///   9. non-empty (facts 4-6 would hold for two empty strings).
inline void ExpectFragmentReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = Detail::DigestOf(Legacy);
	std::printf("[B2] %.*s: fragment %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Desc.Id.empty(),
		(std::string(Prefix) + ": the fragment desc carries a stable Id").c_str());
	Expect(CheckShaderFragmentDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the FRAGMENT contract (no `#version`, no `Preamble`)")
			.c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven text is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the fragment is not empty (facts 4-6 would also hold for \"\" == \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven text is BYTE-IDENTICAL to the pre-desc text").c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(CountVersionDirectives(Assembled) == 0u,
		(std::string(Prefix) + ": ZERO '#version' directives -- the definition of a fragment").c_str());
	Expect(Detail::CountOccurrencesOf(Assembled, Maho::KVsmBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
}

} // namespace Vsm

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. VirtualShadowMap — the FOUR PUBLIC programs that moved onto a `FShaderProgramDesc`
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `VsmShaders.h` composes twelve complete sources and the mechanism's fragments. Every one of them is a
// `FShaderProgramDesc` after this batch: a COMPLETE source (`#version` first) goes through
// `AssembleShaderProgram` and is reconciled in blocks E/F; a FRAGMENT (no `#version` at all -- the shared core,
// the consumer sampling snippet, the allocator's defines and shared prelude, ...) goes through
// `AssembleShaderFragment` and is reconciled in block H. Each is compared byte for byte against the retained
// `DIAGNOSTIC-ONLY` builder whose code it replaced.

void TestB2VsmPublicPrograms()
{
	Vsm::ExpectReconciled("B2.E1 VirtualShadowMap.PageMarking", KVsmPageMarkingProgramDesc,
		KVsmPageMarkingGlsl, VsmBuildPageMarkingGlslLegacy());
	Vsm::ExpectReconciled("B2.E2 VirtualShadowMap.PageRasterVertex", KVsmPageRasterVertexProgramDesc,
		KVsmPageRasterVertexGlsl, VsmBuildPageRasterVertexGlslLegacy());
	Vsm::ExpectReconciled("B2.E3 VirtualShadowMap.PageRasterFragment", KVsmPageRasterFragmentProgramDesc,
		KVsmPageRasterFragmentGlsl, VsmBuildPageRasterFragmentGlslLegacy());
	Vsm::ExpectReconciled("B2.E4 VirtualShadowMap.SmrtEvaluate", KVsmSmrtEvaluateProgramDesc,
		KVsmSmrtEvaluateGlsl, VsmBuildSmrtEvaluateGlslLegacy());

	// E5: the two `constexpr` descs are BUILD-time facts, so their legality is already proven by a
	//     `static_assert` next to each of them. What is graded HERE is that the property was not lost
	//     silently: exactly one Preamble, carrying exactly the version line.
	Expect(KVsmPageRasterVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
			&& KVsmPageRasterVertexProgramParts[0].Text == Maho::KVsmVersionLine,
		"B2.E5: the raster vertex program's part 0 IS the Preamble ('#version 450\\n', nothing else)");
	Expect(KVsmPageRasterFragmentProgramParts.size() == 2u
			&& KVsmPageRasterFragmentProgramParts[1].Type == EShaderProgramPartType::SourceText,
		"B2.E6: the raster fragment program is exactly TWO parts (the Preamble + its block-free body)");
	Expect(KVsmPageRasterVertexProgramParts.size() == 4u
			&& KVsmPageRasterVertexProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration,
		"B2.E7: the raster vertex program is [Preamble][head][PUSH CONSTANT][tail] -- the push constant is "
		"a BlockDeclaration AT its position, not a marker splice");
	Expect(KVsmPageRasterVertexProgramParts[2].Text == std::string_view(Maho::KVsmRasterPushBlockGlsl)
			&& KVsmPageRasterVertexProgramParts[2].Binding.empty(),
		"B2.E8: that BlockDeclaration IS the generated `VsmRasterPush` text, with NO Binding token (its "
		"`binding` is baked into the `.block`, so the assembler must emit no `#define`)");
	Expect(KVsmPageRasterVertexProgramDesc.Stage == EShaderStageType::Vertex
			&& KVsmPageRasterFragmentProgramDesc.Stage == EShaderStageType::Fragment
			&& KVsmPageMarkingProgramDesc.Stage == EShaderStageType::Compute
			&& KVsmSmrtEvaluateProgramDesc.Stage == EShaderStageType::Compute,
		"B2.E9: each desc's Stage is the stage `CompileGlslStageToSpirv` compiles it as (never inferred "
		"from the Id)");

	// E10 / E11: the marking program's four declarations are the FOUR generated blocks, in file order, each
	//            spliced once -- the property the `find()`-based splice used to assert by hoping.
	std::size_t BoundBlocks = 0u;
	std::size_t BlockParts  = 0u;
	for (const FShaderProgramPart& Part : KVsmPageMarkingProgramParts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++BlockParts;
			BoundBlocks += Part.Binding.empty() ? 0u : 1u;
		}
	}
	Expect(BlockParts == Maho::KVsmPageMarkingBodyBlocks.size() && BlockParts == 4u,
		"B2.E10: the marking program carries exactly one BlockDeclaration per `.glsl` marker (four)");
	Expect(BoundBlocks == 0u,
		"B2.E11: none of them carries a Binding token: every slot is a literal inside its own `.block`");
	Expect(KVsmPageMarkingProgramParts.size() == 2u * 4u + 1u + 2u,
		"B2.E12: the part count is [Preamble][core] + [head][block][slice] x4 + [tail] -- the identity that "
		"proves no text and no block was dropped while the desc replaced the append sequence");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. VirtualShadowMap — the EIGHT PRIVATE programs (`VsmGpuPage*Shaders.h`)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2VsmPrivatePrograms()
{
	Vsm::ExpectReconciled("B2.F1 VirtualShadowMap.MarkPagesFromPixels",
		KVsmMarkPagesFromPixelsProgramDesc, KVsmMarkPagesFromPixelsGlsl,
		VsmBuildMarkPagesFromPixelsGlslLegacy());
	Vsm::ExpectReconciled("B2.F2 VirtualShadowMap.BuildPageWorkItems", KVsmBuildPageWorkItemsProgramDesc,
		KVsmBuildPageWorkItemsGlsl, VsmBuildBuildPageWorkItemsGlslLegacy());
	Vsm::ExpectReconciled("B2.F3 VirtualShadowMap.PageRasterInstancedVertex",
		KVsmPageRasterInstancedVertexProgramDesc, KVsmPageRasterInstancedVertexGlsl,
		VsmBuildPageRasterInstancedVertexGlslLegacy());
	Vsm::ExpectReconciled("B2.F4 VirtualShadowMap.PageAllocator.Clear",
		KVsmPageAllocatorClearProgramDesc, KVsmPageAllocatorClearGlsl,
		VsmBuildPageAllocatorClearGlslLegacy());
	Vsm::ExpectReconciled("B2.F5 VirtualShadowMap.PageAllocator.Update",
		KVsmPageAllocatorUpdateProgramDesc, KVsmPageAllocatorUpdateGlsl,
		VsmBuildPageAllocatorUpdateGlslLegacy());
	Vsm::ExpectReconciled("B2.F6 VirtualShadowMap.PageAllocator.Pack",
		KVsmPageAllocatorPackProgramDesc, KVsmPageAllocatorPackGlsl,
		VsmBuildPageAllocatorPackGlslLegacy());
	Vsm::ExpectReconciled("B2.F7 VirtualShadowMap.PageAllocator.Append",
		KVsmPageAllocatorAppendProgramDesc, KVsmPageAllocatorAppendGlsl,
		VsmBuildPageAllocatorAppendGlslLegacy());
	Vsm::ExpectReconciled("B2.F8 VirtualShadowMap.PageAllocator.Allocate",
		KVsmPageAllocatorAllocateProgramDesc, KVsmPageAllocatorAllocateGlsl,
		VsmBuildPageAllocatorAllocateGlslLegacy());

	// F9: the build kernel's ONE uniform block is a BlockDeclaration at its position, and its desc is the
	//     full `[Preamble][core][ladder][bindings][workgroup line][kernel]`, i.e. the intermediate
	//     `KVsmBuildPageWorkItemsBodyGlsl` string the old path needed is GONE (not merely bypassed).
	Expect(KVsmBuildPageWorkItemsProgramParts.size() == 8u
			&& KVsmBuildPageWorkItemsProgramParts[6].Type == EShaderProgramPartType::BlockDeclaration
			&& KVsmBuildPageWorkItemsProgramParts[6].Text
				== std::string_view(Maho::KVsmPageWorkParamsBlockGlsl),
		"B2.F9: the build kernel is 8 parts with its 16 B `MaxPages` block at part 6, as a "
		"BlockDeclaration -- the `layout line + spliced kernel` intermediate no longer exists");
	Expect(KVsmMarkPagesFromPixelsProgramParts.size() == 11u,
		"B2.F10: the per-pixel marker is [Preamble][core][provenance line][layout line] + 3 x "
		"[head][block][slice] + [tail] = 11 parts");
	Expect(KVsmPageRasterInstancedVertexProgramParts.size() == 3u
			&& KVsmPageRasterInstancedVertexProgramParts[1].Text
				== std::string_view(Maho::VsmMakeStorageBufferBindingGlsl(0u)),
		"B2.F11: the instanced raster stage is [Preamble][generated binding][body], and its binding text is "
		"STILL the generator's output (`KStorageBufferBindingBase + 0`), never a hand-written slot");

	// F12: the five allocator programs share ONE prefix table, so the seven storage declarations cannot
	//      drift between two dispatches of the same stage. Five prefixes of 4 parts + 1 body each.
	Expect(KVsmPageAllocatorAllocPrefixParts.size() == 4u
			&& KVsmPageAllocatorClearProgramParts.size() == 5u
			&& KVsmPageAllocatorPackProgramParts.size() == 5u,
		"B2.F12: every allocator program is [Preamble][workgroup line][core][prelude] + [body]");
	Expect(KVsmPageAllocatorAllocPrefixParts[0].Text
				== std::string_view(KVsmPageAllocatorPreambleGlsl)
			&& KVsmPageAllocatorPreambleGlsl.starts_with(Maho::KVsmVersionLine),
		"B2.F13: the allocator `Preamble` is '#version 450' FIRST and the two generated group-size defines "
		"second -- the only legal order (`PreambleVersionNotFirstLine` is the shape it avoids)");
	Expect(Maho::FirstLineOf(KVsmPageAllocatorPackGlsl) == std::string_view("#version 450"),
		"B2.F14: the pack kernel's first LINE is the directive (the defines follow it, never precede it)");
	Expect(KVsmPageAllocatorPackGlsl.find("#define VSM_PAGE_PACK_GROUP_SIZE") != std::string::npos
			&& KVsmPageAllocatorClearGlsl.find("#define VSM_PAGE_PACK_GROUP_SIZE") != std::string::npos,
		"B2.F15: BOTH group-size defines are emitted in every allocator preamble (they are one text)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H. VirtualShadowMap — the EIGHT FRAGMENTS (no `#version` at all), now desc-driven as well
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// A fragment is the text a program (or a CONSUMER, in `KVsmSamplingGlsl`'s case) splices AFTER its own
// prologue. Before this batch the assembler could not express one -- `CheckShaderProgramDesc` demands exactly
// one `Preamble`, FIRST -- so eight composition points of this plugin stayed on `VsmWithBlocks`, i.e. on a
// `find` of `//@MAHO_UBO_BLOCK@` per block. They are descs now, assembled by `AssembleShaderFragment` and
// validated by `CheckShaderFragmentDesc`, and each one is reconciled below against the DIAGNOSTIC-ONLY
// builder whose code it replaced (`Vsm::ExpectFragmentReconciled`: length + bytes + SHA-256 + no directive).
//
// The eight, in composition order: the SMRT cotangent line, the shared core, the consumer sampling snippet,
// the tile ladder, the build kernel's binding run, the consumer per-tile mapping, the allocator's two
// group-size macros and its shared prelude (the LAST `find` in the plugin).

void TestB2VsmFragmentPrograms()
{
	Vsm::ExpectFragmentReconciled("B2.H1 VirtualShadowMap.SmrtCotMaxRayAngle",
		KVsmSmrtCotMaxRayAngleFragmentDesc, KVsmSmrtCotMaxRayAngleGlsl,
		VsmBuildSmrtCotMaxRayAngleGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H2 VirtualShadowMap.Core", KVsmCoreFragmentDesc, KVsmCoreGlsl,
		VsmBuildCoreGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H3 VirtualShadowMap.Sampling", KVsmSamplingFragmentDesc,
		Maho::KVsmSamplingGlsl, VsmBuildSamplingGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H4 VirtualShadowMap.PageWorkItemConstants",
		KVsmPageWorkItemConstantsFragmentDesc, KVsmPageWorkItemConstantsGlsl,
		VsmBuildPageWorkItemConstantsGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H5 VirtualShadowMap.PageWorkItemBindings",
		KVsmPageWorkItemBindingsFragmentDesc, KVsmPageWorkItemBindingsGlsl,
		VsmBuildPageWorkItemBindingsGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H6 VirtualShadowMap.PageTileWorkItem",
		KVsmPageTileWorkItemFragmentDesc, KVsmPageTileWorkItemGlsl,
		VsmBuildPageTileWorkItemGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H7 VirtualShadowMap.PageAllocator.GroupSizeDefines",
		KVsmPageAllocatorDefinesFragmentDesc, KVsmPageAllocatorDefineGlsl,
		VsmBuildPageAllocatorDefineGlslLegacy());
	Vsm::ExpectFragmentReconciled("B2.H8 VirtualShadowMap.PageAllocator.Prelude",
		KVsmPageAllocatorPreludeFragmentDesc, KVsmPageAllocatorGlsl,
		VsmBuildPageAllocatorGlslLegacy());

	// H9: the consumer snippet -- the PUBLIC fragment that carried a `find` splice -- is
	//     `[core][head][PAGE TABLE][tail]`, and the declaration is an element at index 2. That position IS
	//     the answer to "where does the block go"; nothing searches the text for it.
	Expect(KVsmSamplingFragmentParts.size() == 4u
			&& KVsmSamplingFragmentParts[0].Text == std::string_view(KVsmCoreGlsl)
			&& KVsmSamplingFragmentParts[2].Type == EShaderProgramPartType::BlockDeclaration
			&& KVsmSamplingFragmentParts[2].Text == Maho::KVsmSamplingBodyBlocks[0]
			&& KVsmSamplingFragmentParts[2].Binding.empty(),
		"B2.H9: the consumer snippet is [core][head][page table][tail] -- the page-table declaration is a "
		"BlockDeclaration part at its position, not a marker the assembler had to find");

	// H10: the allocator's shared prelude -- the LAST `find`-per-block site in the plugin -- is
	//      `[generated head]` + 8 x `[block head][declaration]` + `[tail]` = 18 parts, and every declaration
	//      is at its position, in `.glsl` order: the 32 B push constant, then slots 12..18.
	{
		bool bPreludeInOrder = true;
		for (std::size_t Index = 0u; Index < Maho::KVsmPageAllocatorBodyBlocks.size(); ++Index)
		{
			const FShaderProgramPart& Part = KVsmPageAllocatorPreludeFragmentParts[2u * Index + 2u];
			bPreludeInOrder = bPreludeInOrder
				&& Part.Type == EShaderProgramPartType::BlockDeclaration
				&& Part.Text == Maho::KVsmPageAllocatorBodyBlocks[Index] && Part.Binding.empty();
		}
		Expect(Maho::KVsmPageAllocatorBodyBlocks.size() == 8u
				&& KVsmPageAllocatorPreludeFragmentParts.size()
					== 2u * Maho::KVsmPageAllocatorBodyBlocks.size() + 2u
				&& bPreludeInOrder,
			"B2.H10: the shared prelude is 18 parts -- the generated head, then its EIGHT declarations at their "
			"positions (the push constant plus the seven storage slots 12..18)");
	}

	// H11: no fragment desc owns a `Preamble` and no part of one carries a `Binding` -- the two structural
	//      facts that make "a fragment" a shape rather than a naming convention.
	{
		const FShaderProgramDesc* const Fragments[] = { &KVsmSmrtCotMaxRayAngleFragmentDesc,
			&KVsmCoreFragmentDesc, &KVsmSamplingFragmentDesc, &KVsmPageWorkItemConstantsFragmentDesc,
			&KVsmPageWorkItemBindingsFragmentDesc, &KVsmPageTileWorkItemFragmentDesc,
			&KVsmPageAllocatorDefinesFragmentDesc, &KVsmPageAllocatorPreludeFragmentDesc };
		bool bNoPreamble = true;
		bool bNoBinding  = true;
		for (const FShaderProgramDesc* const Fragment : Fragments)
		{
			for (const FShaderProgramPart& Part : Fragment->Parts)
			{
				bNoPreamble = bNoPreamble && Part.Type != EShaderProgramPartType::Preamble;
				bNoBinding  = bNoBinding && Part.Binding.empty();
			}
		}
		Expect(sizeof(Fragments) / sizeof(Fragments[0]) == 8u && bNoPreamble && bNoBinding,
			"B2.H11: all EIGHT fragment descs have zero `Preamble` parts and zero `Binding` tokens");
	}

	// H12 / H13: every migrated fragment is non-empty, directive-free and marker-free -- measured on the
	//            ASSEMBLED bytes, i.e. on what a consumer actually concatenates.
	std::size_t FragmentsChecked = 0u;
	for (const std::string_view Text : { std::string_view(KVsmSmrtCotMaxRayAngleGlsl),
		std::string_view(KVsmCoreGlsl), std::string_view(Maho::KVsmSamplingGlsl),
		std::string_view(KVsmPageWorkItemConstantsGlsl), std::string_view(KVsmPageWorkItemBindingsGlsl),
		std::string_view(KVsmPageTileWorkItemGlsl), std::string_view(KVsmPageAllocatorDefineGlsl),
		std::string_view(KVsmPageAllocatorGlsl) })
	{
		Expect(!Text.empty() && CountVersionDirectives(Text) == 0u
				&& Detail::CountOccurrencesOf(Text, Maho::KVsmBlockMarker) == 0u,
			"B2.H12: every migrated fragment is non-empty, carries NO '#version' and keeps no marker");
		++FragmentsChecked;
	}
	Expect(FragmentsChecked == 8u,
		"B2.H13: eight VSM fragments are desc-driven (the number the batch report accounts for)");

	// H14 / H15: THE `#define` PREFIX. A `#define` is legal in a fragment (the form forbids `#version` and
	//     nothing else), and the ORDER that must never move -- directive, then macros, then body -- is a fact
	//     about the consuming program's Preamble, so it is measured on the assembled program: byte 13 is the
	//     first macro, i.e. immediately after `#version 450\n`.
	Expect(CheckShaderFragmentDesc(KVsmPageAllocatorDefinesFragmentDesc).IsLegal()
			&& KVsmPageAllocatorDefineGlsl.starts_with("#define VSM_PAGE_ALLOC_GROUP_SIZE "),
		"B2.H14: the two group-size macros are an ASSEMBLED FRAGMENT -- a `#define` is not a directive the "
		"fragment form forbids");
	Expect(KVsmPageAllocatorPackGlsl.find("#define VSM_PAGE_ALLOC_GROUP_SIZE ")
			== Maho::KVsmVersionLine.size(),
		"B2.H15: in the assembled pack kernel the defines start at the byte AFTER the `#version` line -- "
		"`#version`, then the macros, then the body, unchanged");

	// H16: the two forms reject EXACTLY each other's descs, by name: a wrong entry point is a FATAL that says
	//      which rule was broken, never a silently different assembly.
	Expect(CheckShaderProgramDesc(KVsmSamplingFragmentDesc).Violation
				== EShaderProgramAssemblyViolation::MissingPreamble
			&& CheckShaderFragmentDesc(KVsmPageMarkingProgramDesc).Violation
				== EShaderProgramAssemblyViolation::VersionInFragment,
		"B2.H16: a fragment is `MissingPreamble` to the program checker and a program is `VersionInFragment` to "
		"the fragment checker -- the form is the entry point");

	// H17: the definition of a fragment, on REAL text of this plugin: one directive anywhere is refused.
	{
		const std::vector<FShaderProgramPart> Parts{ SourcePart(KVsmCoreGlsl),
			SourcePart(Maho::KVsmVersionLine) };
		Detail::ExpectFragmentViolation(Parts, EShaderProgramAssemblyViolation::VersionInFragment,
			"B2.H17: a fragment part carrying `#version` is refused -- the consumer owns the directive");
	}
	// H18 / H19: the same list is a legal COMPLETE program -- the pairing that proves the two checkers differ
	//            on exactly the property they should (the prologue), not on anything else.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(Maho::KVsmVersionLine),
			SourcePart(KVsmCoreGlsl) };
		Detail::ExpectFragmentViolation(Parts, EShaderProgramAssemblyViolation::VersionInFragment,
			"B2.H18: a COMPLETE program handed to the FRAGMENT entry point is refused");
		Expect(Detail::CheckPartsOf(Parts).IsLegal(),
			"B2.H19: ... and the very same parts ARE a legal complete program");
	}
	// H20: the identity rule is SHARED, so the mistake the SMRT kernel documents is caught in a fragment too.
	{
		const std::vector<FShaderProgramPart> Parts{ SourcePart(KVsmCoreGlsl), SourcePart(KVsmCoreGlsl) };
		Detail::ExpectFragmentViolation(Parts, EShaderProgramAssemblyViolation::DuplicatedPart,
			"B2.H20: a fragment that spliced the shared core TWICE is refused by identity");
	}
	// H21: the fragment assembler adds NOTHING. No `#version` is invented, no prologue is prepended and no
	//      newline is inserted -- the output is the parts, in order, byte for byte.
	{
		const std::string Assembled = AssembleShaderFragment(Detail::FragmentDescOf(
			std::vector<FShaderProgramPart>{ SourcePart(Detail::KSyntheticFragment),
				SourcePart(Detail::KSyntheticStorageBlock) }));
		Expect(Assembled
				== std::string(Detail::KSyntheticFragment) + std::string(Detail::KSyntheticStorageBlock),
			"B2.H21: `AssembleShaderFragment` emits the parts and NOTHING else -- it never invents a prologue");
	}
	// H22: a desc's `Parts` IS the static table (no copy, no second truth source), for the fragment form too.
	Expect(KVsmSamplingFragmentDesc.Parts.data() == KVsmSamplingFragmentParts.data()
			&& KVsmSamplingFragmentDesc.Parts.size() == KVsmSamplingFragmentParts.size()
			&& KVsmPageWorkItemConstantsFragmentDesc.Parts.data()
				== KVsmPageWorkItemConstantsFragmentParts.data(),
		"B2.H22: the fragment descs point AT their static part tables (the same identity rule the programs obey)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. VirtualShadowMap — the properties the desc makes MEASURABLE (order, identity, no re-splitting)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB2VsmAssemblyProperties()
{
	// G1: the declarations land in the DESC's order, which is the `.glsl`'s marker order -- the property the
	//     old splice expressed as "replace each successive marker", now expressed as list order.
	std::size_t Cursor = 0u;
	bool bInOrder      = true;
	bool bEachOnce     = true;
	for (const std::string_view Block : Maho::KVsmPageMarkingBodyBlocks)
	{
		const std::size_t At = KVsmPageMarkingGlsl.find(Block, Cursor);
		if (At == std::string::npos)
		{
			bInOrder = false;
			break;
		}
		bEachOnce = bEachOnce && Detail::CountOccurrencesOf(KVsmPageMarkingGlsl, Block) == 1u;
		Cursor    = At + Block.size();
	}
	Expect(bInOrder, "B2.G1: the four declarations appear in the desc's block order, left to right");
	Expect(bEachOnce, "B2.G2: each of them appears exactly ONCE (so no declaration can be reached twice)");

	// G3: THE mutation the docs of `KVsmSmrtEvaluateGlsl` warn about -- prepending the shared core a second
	//     time. Before the desc it was a redeclaration only glslang noticed; the assembler refuses it by
	//     IDENTITY (the same literal view twice), before any compiler is called.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(Maho::KVsmVersionLine),
			SourcePart(Maho::KVsmCoreGlsl), SourcePart(Maho::KVsmCoreGlsl) };
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::DuplicatedPart,
			"B2.G3: a program that prepends `KVsmCoreGlsl` TWICE is refused (the SMRT redeclaration, "
			"caught before glslang)");
	}

	// G4: ... and the SHIPPED SMRT desc is exactly the shape that passes, i.e. the core arrives once,
	//     inside `KVsmSamplingGlsl`.
	Expect(Detail::CountOccurrencesOf(KVsmSmrtEvaluateGlsl, Maho::KVsmCoreGlsl) == 1u,
		"B2.G4: the SMRT evaluation program carries the shared core exactly ONCE");
	// The sampling snippet is ONE assembled fragment (its page-table declaration is already inside it), so
	// it survives as contiguous text -- which is what makes "prepended once" measurable at all.
	Expect(Detail::CountOccurrencesOf(KVsmSmrtEvaluateGlsl, Maho::KVsmSamplingGlsl) == 1u,
		"B2.G5: ... and `KVsmSamplingGlsl` exactly ONCE (it carries the core AND the page table, so a second "
		"copy would redeclare both)");

	// G6: a program that lost its Preamble is refused -- and this is now the BOUNDARY between the two forms
	//     rather than a gap: the very same parts are a legal FRAGMENT (`CheckShaderFragmentDesc`), which is
	//     what block H grades. So the shape is accepted by exactly one entry point, and the one it is not
	//     accepted by names the missing prologue.
	{
		const std::vector<FShaderProgramPart> Parts{ SourcePart(Maho::KVsmCoreGlsl),
			SourcePart(Maho::KVsmPageMarkingBodyGlsl) };
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::MissingPreamble,
			"B2.G6: a FRAGMENT-shaped desc (no Preamble) is refused by the PROGRAM checker -- and accepted by "
			"the FRAGMENT one (that is block H's subject)");
		Expect(Detail::CheckFragmentPartsOf(Parts).IsLegal(),
			"B2.G6b: ... the same parts are legal as a FRAGMENT: the form is the entry point, not the parts");
	}

	// G7: every migrated source is a real program: it starts with the directive and carries no marker.
	std::size_t ProgramsChecked = 0u;
	for (const std::string_view Source :
		{ std::string_view(KVsmPageMarkingGlsl), std::string_view(KVsmPageRasterVertexGlsl),
			std::string_view(KVsmPageRasterFragmentGlsl), std::string_view(KVsmSmrtEvaluateGlsl),
			std::string_view(KVsmMarkPagesFromPixelsGlsl), std::string_view(KVsmBuildPageWorkItemsGlsl),
			std::string_view(KVsmPageRasterInstancedVertexGlsl), std::string_view(KVsmPageAllocatorClearGlsl),
			std::string_view(KVsmPageAllocatorUpdateGlsl), std::string_view(KVsmPageAllocatorPackGlsl),
			std::string_view(KVsmPageAllocatorAppendGlsl),
			std::string_view(KVsmPageAllocatorAllocateGlsl) })
	{
		Expect(Source.starts_with(Maho::KVsmVersionLine)
				&& Detail::CountOccurrencesOf(Source, "#version") == 1u
				&& Detail::CountOccurrencesOf(Source, Maho::KVsmBlockMarker) == 0u,
			"B2.G7: every migrated VSM source starts with the ONE '#version' and keeps no marker");
		++ProgramsChecked;
	}
	Expect(ProgramsChecked == 12u,
		"B2.G8: twelve complete VSM sources are desc-driven (the number the batch report accounts for)");

	// G9: the fragments are `#version`-free and marker-free, and they are so as ASSEMBLED DESC OUTPUT now --
	//     the `VsmWithBlocks` half of the boundary is gone from the production path (block H reconciles each
	//     one against the retained oracle, which is the only code left that searches a marker).
	Expect(Maho::KVsmCoreGlsl.find("#version") == std::string::npos
			&& KVsmPageWorkItemConstantsGlsl.find("#version") == std::string::npos
			&& KVsmPageAllocatorGlsl.find(Maho::KVsmBlockMarker) == std::string::npos,
		"B2.G9: the fragments are preamble-free and (after their splice) marker-free -- and block H proves they "
		"are desc-driven rather than hand-spliced");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I. F2 Step 0 -- the SHARED construction primitives and `BindingMacro`
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `docs/MAHO_RENDERING_FOUNDATION_F2_F7_MASTER_PLAN.md` §二 A.1 moves two things INTO `Render/ShaderProgramDesc.h`,
// and this block grades both:
//
//   1. `FShaderProgramPart::BindingMacro` + `BlockPartWithMacro(Glsl, Macro, Binding)`: a desc names the SLOT
//      MACRO itself, so `Foliage`'s `FOLIAGE_ARGS_BINDING` is a FIELD instead of a plugin-local
//      `Source.replace`. An EMPTY `BindingMacro` keeps `GD_UBO_BINDING` byte for byte, so no existing desc
//      changes; a macro on any other part type (or with an empty `Binding`) is refused.
//   2. The shared primitives: `KShaderBlockMarker`, `CountShaderBlockMarkers`, `MakePreambleParts`,
//      `MakeSourceParts`, `MakeBlockParts`, `JoinProgramParts`, `MakeMarkedProgramParts` and
//      `AppendMarkedProgramParts`. They are `constexpr`, so the `static_assert`s below are the proof that
//      each one does what its doc says -- and they are why the NEXT batches write no local copy of the same
//      two conversions (the cause of the B3/B5 rollbacks).
//
// The block letter is I, not H: H already numbers the VirtualShadowMap FRAGMENTS above (H1-H22), and a label
// in this suite is a failure ID, so two different checks must never share one.

using Maho::AppendMarkedProgramParts;
using Maho::BlockPartWithMacro;
using Maho::CountShaderBlockMarkers;
using Maho::JoinProgramParts;
using Maho::KShaderBlockMarker;
using Maho::MakeBlockParts;
using Maho::MakeMarkedProgramParts;
using Maho::MakePreambleParts;
using Maho::MakeSourceParts;

// ── The literals this block grades (byte-pinned: an edit to any of them is a visible change) ──────────

/// @brief The `#version` banner of the synthetic Step 0 programs.
inline constexpr std::string_view KStep0VersionLine = "#version 450\n";

/// @brief `Foliage`'s shape: a `std140` block whose slot macro the `.glsl` names ITSELF.
inline constexpr std::string_view KStep0FoliageBlockGlsl =
	"layout(set = 0, binding = FOLIAGE_ARGS_BINDING) uniform FoliageArgsBlock { vec4 Tint; } uFoliageArgs;\n";

/// @brief Two `GD_UBO_BINDING` blocks: the historical macro, used by the 2-block table.
inline constexpr std::string_view KStep0UboBlockGlslA =
	"layout(set = 0, binding = GD_UBO_BINDING) uniform Step0BlockA { vec4 A; } uStep0A;\n";
inline constexpr std::string_view KStep0UboBlockGlslB =
	"layout(set = 0, binding = GD_UBO_BINDING) uniform Step0BlockB { vec4 B; } uStep0B;\n";

/// @brief A storage block: its slot is a LITERAL in the text, so it carries no `Binding` and no macro.
inline constexpr std::string_view KStep0StorageBlockGlsl =
	"layout(set = 0, binding = 5, std430) buffer Step0Rows { vec4 Rows[]; } uStep0Rows;\n";

/// @brief The four marker layouts: none, one, two, and two ADJACENT (an EMPTY middle slice).
inline constexpr std::string_view KStep0ZeroBlockLiteral = "#version 450\nvoid main() {}\n";
inline constexpr std::string_view KStep0OneBlockLiteral =
	"#version 450\n//@MAHO_UBO_BLOCK@\nvoid main() {}\n";
inline constexpr std::string_view KStep0TwoBlockLiteral =
	"#version 450\n//@MAHO_UBO_BLOCK@\nconst uint STEP0_MID = 7u;\n//@MAHO_UBO_BLOCK@\nvoid main() {}\n";
inline constexpr std::string_view KStep0AdjacentMarkerLiteral =
	"#version 450\n//@MAHO_UBO_BLOCK@//@MAHO_UBO_BLOCK@\nvoid main() {}\n";

/// @brief A BODY literal (no `#version`, marker FIRST): the shape the dynamic builders append after their
///        own Preamble (`BuildTerrainGlsl` / `BuildWaterGlsl` / `BuildFoliageGlsl` / `BuildVolumetricCloudGlsl`).
inline constexpr std::string_view KStep0BodyLiteral = "//@MAHO_UBO_BLOCK@\nconst uint STEP0_BODY = 3u;\n";

/// @brief The block tables the literals are paired with (0 / 1 / 2 declarations, in marker order).
inline constexpr std::array<FShaderProgramPart, 0u> KStep0NoBlocks = {};
inline constexpr std::array<FShaderProgramPart, 1u> KStep0OneBlock = { { BlockPart(KStep0UboBlockGlslA, "2") } };
inline constexpr std::array<FShaderProgramPart, 2u> KStep0TwoBlocks = {
	{ BlockPart(KStep0UboBlockGlslA, "2"), BlockPart(KStep0UboBlockGlslB, "3") }
};

// ── I, compile-time half: the marker counter ────────────────────────────────────────────────────────

static_assert(KShaderBlockMarker == "//@MAHO_UBO_BLOCK@",
	"B2.I: the shared marker IS the token the `.glsl` files already carry -- adopting the primitive needs no "
	"shader edit");
static_assert(CountShaderBlockMarkers(KStep0ZeroBlockLiteral) == 0u
		&& CountShaderBlockMarkers(KStep0OneBlockLiteral) == 1u
		&& CountShaderBlockMarkers(KStep0TwoBlockLiteral) == 2u
		&& CountShaderBlockMarkers(KStep0AdjacentMarkerLiteral) == 2u
		&& CountShaderBlockMarkers(KStep0BodyLiteral) == 1u,
	"B2.I: `CountShaderBlockMarkers` is the BUILD-time count every desc pins its block table against "
	"(`static_assert(CountShaderBlockMarkers(Literal) == Blocks.size())`)");

// ── I, compile-time half: `MakeMarkedProgramParts` for 0 blocks (the degenerate single part) ─────────

inline constexpr auto KStep0ZeroBlockSourceParts =
	MakeMarkedProgramParts(KStep0ZeroBlockLiteral, KStep0NoBlocks);
static_assert(KStep0ZeroBlockSourceParts.size() == 1u
		&& KStep0ZeroBlockSourceParts[0].Type == EShaderProgramPartType::SourceText
		&& KStep0ZeroBlockSourceParts[0].Text == KStep0ZeroBlockLiteral,
	"B2.I: a marker-free literal and no blocks degenerate to ONE `SourceText` carrying the whole literal");

inline constexpr auto KStep0ZeroBlockPreambleParts =
	MakeMarkedProgramParts(KStep0ZeroBlockLiteral, KStep0NoBlocks, true);
static_assert(KStep0ZeroBlockPreambleParts.size() == 1u
		&& KStep0ZeroBlockPreambleParts[0].Type == EShaderProgramPartType::Preamble
		&& KStep0ZeroBlockPreambleParts[0].Text == KStep0ZeroBlockLiteral,
	"B2.I: `bFirstSliceIsPreamble` makes that ONE part the Preamble -- the single-file COMPLETE program");

inline constexpr FShaderProgramDesc KStep0ZeroBlockPreambleDesc = {
	"Step0.ZeroBlock", EShaderStageType::Compute, KStep0ZeroBlockPreambleParts
};
static_assert(CheckShaderProgramDesc(KStep0ZeroBlockPreambleDesc).IsLegal(),
	"B2.I: ... and that single part IS a legal complete program (`#version` is its first line)");

inline constexpr FShaderProgramDesc KStep0ZeroBlockSourceDesc = {
	"Step0.ZeroBlockBody", EShaderStageType::Compute, KStep0ZeroBlockSourceParts
};
static_assert(CheckShaderProgramDesc(KStep0ZeroBlockSourceDesc).Violation
		== EShaderProgramAssemblyViolation::MissingPreamble,
	"B2.I: ... while the SAME literal WITHOUT the flag is not a program: the flag says which form it belongs "
	"to, it is not decoration");

// ── I, compile-time half: 1 and 2 blocks (`[slice0][block0][slice1]...[tail]`) ──────────────────────

inline constexpr auto KStep0OneBlockParts =
	MakeMarkedProgramParts(KStep0OneBlockLiteral, KStep0OneBlock, true);
static_assert(KStep0OneBlockParts.size() == 3u
		&& KStep0OneBlockParts[0].Type == EShaderProgramPartType::Preamble
		&& KStep0OneBlockParts[0].Text == KStep0VersionLine && KStep0OneBlockParts[1].Type
			== EShaderProgramPartType::BlockDeclaration
		&& KStep0OneBlockParts[1].Text == KStep0UboBlockGlslA && KStep0OneBlockParts[1].Binding == "2"
		&& KStep0OneBlockParts[2].Type == EShaderProgramPartType::SourceText
		&& KStep0OneBlockParts[2].Text == "\nvoid main() {}\n",
	"B2.I: 1 block => [slice0][block][tail]; the marker is CONSUMED and the surrounding bytes are kept -- no "
	"newline is invented or eaten");

inline constexpr auto KStep0TwoBlockParts =
	MakeMarkedProgramParts(KStep0TwoBlockLiteral, KStep0TwoBlocks, true);
static_assert(KStep0TwoBlockParts.size() == 5u
		&& KStep0TwoBlockParts[0].Type == EShaderProgramPartType::Preamble
		&& KStep0TwoBlockParts[1].Text == KStep0UboBlockGlslA && KStep0TwoBlockParts[1].Binding == "2"
		&& KStep0TwoBlockParts[2].Type == EShaderProgramPartType::SourceText
		&& KStep0TwoBlockParts[2].Text == "\nconst uint STEP0_MID = 7u;\n"
		&& KStep0TwoBlockParts[3].Text == KStep0UboBlockGlslB && KStep0TwoBlockParts[3].Binding == "3"
		&& KStep0TwoBlockParts[4].Text == "\nvoid main() {}\n",
	"B2.I: 2 blocks => [head][block0][mid][block1][tail], in MARKER order -- the block table IS the order");

inline constexpr FShaderProgramDesc KStep0TwoBlockDesc = {
	"Step0.TwoBlocks", EShaderStageType::Compute, KStep0TwoBlockParts
};
static_assert(CheckShaderProgramDesc(KStep0TwoBlockDesc).IsLegal(),
	"B2.I: the 2-block table is a legal complete program (one Preamble first, one `#version`, no duplicate)");

// ── I, compile-time half: EMPTY slices (a body that STARTS with its marker, and adjacent markers) ────

inline constexpr auto KStep0BodyParts = MakeMarkedProgramParts(KStep0BodyLiteral, KStep0OneBlock);
static_assert(KStep0BodyParts.size() == 3u
		&& KStep0BodyParts[0].Type == EShaderProgramPartType::SourceText && KStep0BodyParts[0].Text.empty()
		&& KStep0BodyParts[1].Text == KStep0UboBlockGlslA
		&& KStep0BodyParts[2].Text == "\nconst uint STEP0_BODY = 3u;\n",
	"B2.I: a BODY literal that STARTS with its marker yields an EMPTY leading slice -- KEPT as a part, so the "
	"table's indexes stay a function of the marker count");

inline constexpr FShaderProgramDesc KStep0BodyFragmentDesc = {
	"Step0.Body", EShaderStageType::Compute, KStep0BodyParts
};
static_assert(CheckShaderFragmentDesc(KStep0BodyFragmentDesc).IsLegal(),
	"B2.I: an EMPTY slice never triggers `DuplicatedPart` -- the identity rule skips empty `Text`");

inline constexpr auto KStep0BodyProgramParts =
	JoinProgramParts(MakePreambleParts(KStep0VersionLine), KStep0BodyParts);
static_assert(KStep0BodyProgramParts.size() == 4u
		&& KStep0BodyProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KStep0BodyProgramParts[3].Text == "\nconst uint STEP0_BODY = 3u;\n",
	"B2.I: `JoinProgramParts` splices the caller's Preamble IN FRONT of a 3-part body table, and the size is "
	"the SUM of the inputs (1 + 3) -- nothing is counted by hand");

inline constexpr FShaderProgramDesc KStep0BodyProgramDesc = {
	"Step0.BodyProgram", EShaderStageType::Compute, KStep0BodyProgramParts
};
static_assert(CheckShaderProgramDesc(KStep0BodyProgramDesc).IsLegal(),
	"B2.I: ... and the joined desc is legal even though its index 1 is an EMPTY source: the first NON-EMPTY "
	"part is still the Preamble at index 0");

inline constexpr auto KStep0AdjacentParts =
	MakeMarkedProgramParts(KStep0AdjacentMarkerLiteral, KStep0TwoBlocks, true);
static_assert(KStep0AdjacentParts.size() == 5u && KStep0AdjacentParts[0].Text == KStep0VersionLine
		&& KStep0AdjacentParts[2].Type == EShaderProgramPartType::SourceText
		&& KStep0AdjacentParts[2].Text.empty()
		&& KStep0AdjacentParts[4].Text == "\nvoid main() {}\n",
	"B2.I: two ADJACENT markers produce an empty MIDDLE slice -- the shape a `.glsl` gets when two blocks "
	"sit on consecutive lines");

inline constexpr FShaderProgramDesc KStep0AdjacentDesc = {
	"Step0.Adjacent", EShaderStageType::Compute, KStep0AdjacentParts
};
static_assert(CheckShaderProgramDesc(KStep0AdjacentDesc).IsLegal(),
	"B2.I: ... and that desc is LEGAL: the empty middle slice is skipped by identity, not reported as a "
	"`DuplicatedPart`");

// ── I, compile-time half: `BindingMacro` and `JoinProgramParts` on the real shape ────────────────────

inline constexpr FShaderProgramPart KStep0FoliagePart =
	BlockPartWithMacro(KStep0FoliageBlockGlsl, "FOLIAGE_ARGS_BINDING", "13");
static_assert(KStep0FoliagePart.Type == EShaderProgramPartType::BlockDeclaration
		&& KStep0FoliagePart.Text == KStep0FoliageBlockGlsl && KStep0FoliagePart.Binding == "13"
		&& KStep0FoliagePart.BindingMacro == "FOLIAGE_ARGS_BINDING",
	"B2.I: `BlockPartWithMacro` is `BlockPart` PLUS the macro name -- one field on one type, no second part "
	"type and no second emission path");

inline constexpr auto KStep0FoliageParts = JoinProgramParts(MakePreambleParts(KStep0VersionLine),
	MakeBlockParts(KStep0FoliagePart), MakeSourceParts("void main() {}\n"));
static_assert(KStep0FoliageParts.size() == 3u
		&& KStep0FoliageParts[0].Type == EShaderProgramPartType::Preamble
		&& KStep0FoliageParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KStep0FoliageParts[1].BindingMacro == "FOLIAGE_ARGS_BINDING"
		&& KStep0FoliageParts[2].Type == EShaderProgramPartType::SourceText,
	"B2.I: `JoinProgramParts(MakePreambleParts, MakeBlockParts, MakeSourceParts)` composes in ARGUMENT order "
	"and its result's size is the sum");

inline constexpr FShaderProgramDesc KStep0FoliageDesc = {
	"Step0.FoliageArgs", EShaderStageType::Compute, KStep0FoliageParts
};
static_assert(CheckShaderProgramDesc(KStep0FoliageDesc).IsLegal(),
	"B2.I: a desc with a custom slot macro is a legal program -- `BindingMacro` is not a special case of the "
	"contract, it is part of it");

/// @brief Runs the F2 Step 0 block: the shared primitives and `BindingMacro`, at RUN time (bytes, not shapes).
void TestB2Step0Primitives()
{
	// "The same VIEWS": type, bytes, binding, slot macro, and the (data,size) identity the duplicate rule
	// uses. Two entry points that agree on all of it are the same conversion -- which is the point of having
	// ONE copy of it in the header instead of one per plugin.
	const auto SameParts = [](const std::vector<FShaderProgramPart>& Left,
							   const std::vector<FShaderProgramPart>& Right) noexcept {
		if (Left.size() != Right.size())
		{
			return false;
		}
		for (std::size_t Index = 0u; Index < Left.size(); ++Index)
		{
			if (Left[Index].Type != Right[Index].Type
				|| Left[Index].Text.data() != Right[Index].Text.data()
				|| Left[Index].Text.size() != Right[Index].Text.size()
				|| Left[Index].Binding != Right[Index].Binding
				|| Left[Index].BindingMacro != Right[Index].BindingMacro)
			{
				return false;
			}
		}
		return true;
	};
	const auto AsVector = [](const auto& Table) {
		return std::vector<FShaderProgramPart>(Table.begin(), Table.end());
	};

	// I1 - I3: the slot macro the desc NAMES, byte for byte (the shape `Foliage` hand-spliced before).
	const std::string FoliageMacroPair =
		"#undef FOLIAGE_ARGS_BINDING\n#define FOLIAGE_ARGS_BINDING 13\n";
	const std::string FoliageAssembled = AssembleShaderProgram(KStep0FoliageDesc);
	Expect(FoliageAssembled
			== std::string(KStep0VersionLine) + FoliageMacroPair + std::string(KStep0FoliageBlockGlsl)
				+ "void main() {}\n",
		"B2.I1: `BlockPartWithMacro` assembles to `#version`, then `#undef FOLIAGE_ARGS_BINDING` / "
		"`#define FOLIAGE_ARGS_BINDING 13`, then the block, then the body -- byte for byte");
	Expect(FoliageAssembled.find(FoliageMacroPair) == KStep0VersionLine.size()
			&& Detail::CountOccurrencesOf(FoliageAssembled, FoliageMacroPair) == 1u,
		"B2.I2: that pair is emitted EXACTLY once, immediately after the `#version` line -- the position the "
		"old hand-written `Source.replace` produced");
	Expect(Detail::CountOccurrencesOf(FoliageAssembled, "GD_UBO_BINDING") == 0u
			&& FoliageAssembled.find(KShaderBlockMarker) == std::string::npos,
		"B2.I3: naming a slot macro means NO `GD_UBO_BINDING` is emitted (no double define) and NO marker "
		"survives into the assembled source");

	// I4: the 100%-compatibility half -- an EMPTY `BindingMacro` is still `GD_UBO_BINDING`, byte for byte.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(KStep0VersionLine),
			BlockPart(KStep0UboBlockGlslA, "2"), SourcePart("void main() {}\n") };
		Expect(AssembleShaderProgram(Detail::DescOf(Parts))
				== std::string(KStep0VersionLine) + "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 2\n"
					+ std::string(KStep0UboBlockGlslA) + "void main() {}\n",
			"B2.I4: an EMPTY `BindingMacro` still emits `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING 2` -- "
			"every pre-Step-0 desc is unchanged");
	}

	// I5: `BlockPartWithMacro(Glsl, "", Binding)` is the documented `GD_UBO_BINDING` spelling, same bytes.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(KStep0VersionLine),
			BlockPartWithMacro(KStep0UboBlockGlslA, "", "2"), SourcePart("void main() {}\n") };
		Expect(AssembleShaderProgram(Detail::DescOf(Parts))
				== std::string(KStep0VersionLine) + "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 2\n"
					+ std::string(KStep0UboBlockGlslA) + "void main() {}\n",
			"B2.I5: `BlockPartWithMacro(Glsl, \"\", Binding)` is the `GD_UBO_BINDING` spelling -- ONE emission "
			"site, two names");
	}

	// I6 / I7: a macro on any part that is not a block is refused -- there is nothing for it to define.
	{
		FShaderProgramPart MacroOnPreamble = PreamblePart(KStep0VersionLine);
		MacroOnPreamble.BindingMacro         = "FOLIAGE_ARGS_BINDING";
		Detail::ExpectViolation({ MacroOnPreamble, SourcePart("void main() {}\n") },
			EShaderProgramAssemblyViolation::BindingOnNonBlockPart,
			"B2.I6: a `BindingMacro` on the PREAMBLE is refused as `BindingOnNonBlockPart` -- it would define "
			"a macro that no declaration consumes");
	}
	{
		FShaderProgramPart MacroOnText = SourcePart("void main() {}\n");
		MacroOnText.BindingMacro       = "FOLIAGE_ARGS_BINDING";
		Detail::ExpectViolation({ PreamblePart(KStep0VersionLine), MacroOnText },
			EShaderProgramAssemblyViolation::BindingOnNonBlockPart,
			"B2.I7: ... and on a `SourceText` too: the rule is about the PART TYPE, not about how plausible the "
			"macro name looks");
	}

	// I8: a macro with nothing to define is refused (it would hand glslang `binding = ;`).
	Detail::ExpectViolation({ PreamblePart(KStep0VersionLine),
								BlockPartWithMacro(KStep0FoliageBlockGlsl, "FOLIAGE_ARGS_BINDING", "") },
		EShaderProgramAssemblyViolation::BindingOnNonBlockPart,
		"B2.I8: a `BindingMacro` with an EMPTY `Binding` is refused as `BindingOnNonBlockPart` -- `#define X` "
		"with no token is not a contract, it is a broken `layout` line");

	// I9: ... while the storage-block shape (neither `Binding` nor macro) stays legal.
	{
		const std::vector<FShaderProgramPart> Parts{ PreamblePart(KStep0VersionLine),
			BlockPart(KStep0StorageBlockGlsl) };
		Expect(Detail::CheckPartsOf(Parts).IsLegal(),
			"B2.I9: a block with NEITHER a `Binding` nor a `BindingMacro` is still legal (its `.block` carries "
			"the literal slot)");
	}

	// I10: the FRAGMENT form shares the structure rules, so it refuses the same confusion by the same name.
	{
		FShaderProgramPart MacroOnFragment = SourcePart(KStep0FoliageBlockGlsl);
		MacroOnFragment.Binding             = "13";
		MacroOnFragment.BindingMacro        = "FOLIAGE_ARGS_BINDING";
		Detail::ExpectFragmentViolation({ MacroOnFragment },
			EShaderProgramAssemblyViolation::BindingOnNonBlockPart,
			"B2.I10: the FRAGMENT form refuses a `BindingMacro` on a non-block part with the SAME violation -- "
			"one rule, two entry points");
	}

	// I11 / I12: the 2-block table, at RUN time: `[head][block A][mid][block B][tail]`, each block preceded by
	// its own `#undef` / `#define` pair.
	Expect(KStep0TwoBlockParts.size() == 5u
			&& KStep0TwoBlockParts[1].Text == KStep0UboBlockGlslA
			&& KStep0TwoBlockParts[3].Text == KStep0UboBlockGlslB,
		"B2.I11: the build-time 2-block table is the table the runtime walks: [head][block A][mid][block B][tail]");
	Expect(AssembleShaderProgram(KStep0TwoBlockDesc)
			== std::string(KStep0VersionLine) + "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 2\n"
				+ std::string(KStep0UboBlockGlslA) + "\nconst uint STEP0_MID = 7u;\n"
				+ "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 3\n" + std::string(KStep0UboBlockGlslB)
				+ "\nvoid main() {}\n",
		"B2.I12: the assembled 2-block program is the literal with each marker REPLACED by its declaration and "
		"its define pair -- bytes, order and block slots");

	// I13: the flag decides the FORM, from the same literal: a body with no `#version` is a fragment, and only
	// the flagged (Preamble) shape is a program.
	{
		const std::vector<FShaderProgramPart> Parts = AsVector(KStep0BodyParts);
		Expect(Detail::CheckFragmentPartsOf(Parts).IsLegal()
				&& Detail::CheckPartsOf(Parts).Violation
					== EShaderProgramAssemblyViolation::MissingPreamble,
			"B2.I13: the SAME body literal is a legal FRAGMENT and not a program -- `bFirstSliceIsPreamble` is "
			"what states which form the literal belongs to");
	}

	// I14: adjacent markers: an EMPTY middle slice assembles to the two declarations back to back, and the
	//      desc is legal (the empty part is skipped by identity, never `DuplicatedPart`).
	Expect(AssembleShaderProgram(KStep0AdjacentDesc)
			== std::string(KStep0VersionLine) + "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 2\n"
				+ std::string(KStep0UboBlockGlslA) + "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 3\n"
				+ std::string(KStep0UboBlockGlslB) + "\nvoid main() {}\n",
		"B2.I14: adjacent markers assemble to the two declarations with NOTHING between them -- the empty slice "
		"adds no byte and breaks no rule");

	// I15 - I19: `AppendMarkedProgramParts` is the RUN-time twin of `MakeMarkedProgramParts`: the same parts, in
	// the same order, over the same `Literal` bytes (so the same `string_view`s, not copies), for every block
	// count and both flag values.
	const auto ExpectAppendMatchesMake = [&SameParts](const char* Label, std::string_view Literal,
													 std::span<const FShaderProgramPart> Blocks,
													 const std::vector<FShaderProgramPart>& Made,
													 bool bFirstSliceIsPreamble) {
		std::vector<FShaderProgramPart> Appended;
		AppendMarkedProgramParts(Appended, Literal, Blocks, bFirstSliceIsPreamble);
		Expect(SameParts(Appended, Made), Label);
	};
	ExpectAppendMatchesMake("B2.I15: `AppendMarkedProgramParts` == `MakeMarkedProgramParts` for 0 blocks "
							"(no flag): the whole literal, as ONE SourceText",
		KStep0ZeroBlockLiteral, KStep0NoBlocks, AsVector(KStep0ZeroBlockSourceParts), false);
	ExpectAppendMatchesMake("B2.I16: ... and for 0 blocks WITH the flag: the ONE part is a Preamble -- the "
							"degenerate case the two entry points must not disagree on",
		KStep0ZeroBlockLiteral, KStep0NoBlocks, AsVector(KStep0ZeroBlockPreambleParts), true);
	ExpectAppendMatchesMake("B2.I17: ... for 1 block, Preamble-first",
		KStep0OneBlockLiteral, KStep0OneBlock, AsVector(KStep0OneBlockParts), true);
	ExpectAppendMatchesMake("B2.I18: ... for 1 block from a BODY literal (an EMPTY leading slice is KEPT, and "
							"its view is the literal's own)",
		KStep0BodyLiteral, KStep0OneBlock, AsVector(KStep0BodyParts), false);
	ExpectAppendMatchesMake("B2.I19: ... for 2 blocks, Preamble-first",
		KStep0TwoBlockLiteral, KStep0TwoBlocks, AsVector(KStep0TwoBlockParts), true);

	// I20: and the two entry points agree on the BYTES a public builder actually ships: appending a dynamic
	//      body after the caller's own Preamble assembles to the same program as the `constexpr` composition.
	{
		std::vector<FShaderProgramPart> Parts{ PreamblePart(KStep0VersionLine) };
		AppendMarkedProgramParts(Parts, KStep0BodyLiteral, KStep0OneBlock);
		const std::string Appended = AssembleShaderProgram(Detail::DescOf(Parts));
		Expect(!Appended.empty() && Appended == AssembleShaderProgram(KStep0BodyProgramDesc)
				&& Appended.find(KShaderBlockMarker) == std::string::npos,
			"B2.I20: appending a BODY literal after the caller's Preamble assembles to the SAME bytes as "
			"`JoinProgramParts(MakePreambleParts, MakeMarkedProgramParts)` -- one assembler, no second "
			"`Source.replace`");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B2 / F2 program-assembly suite (pure CPU: no device, no plugin, no window).
inline void RunB2ShaderProgramDescTests()
{
	TestB2ProgramDescription();
	TestB2ByteReconciliation();
	TestB2ContractViolations();
	TestB2AssemblyFollowsPartOrder();
	// B2, second half: the VirtualShadowMap migration (four public programs, eight private ones, and the
	// eight fragments the fragment form made expressible).
	TestB2VsmPublicPrograms();
	TestB2VsmPrivatePrograms();
	TestB2VsmAssemblyProperties();
	TestB2VsmFragmentPrograms();
	// F2 Step 0: the shared construction primitives and `BindingMacro` -- the block every later batch
	// composes its descs with (`docs/MAHO_RENDERING_FOUNDATION_F2_F7_MASTER_PLAN.md` §二 A.1).
	TestB2Step0Primitives();
}

} // namespace MahoSandboxB2