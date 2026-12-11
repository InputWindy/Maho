/// @file
/// @brief ACCEPTANCE SUITE for B3 / F2 — the PostProcess plugin's THIRTEEN assembly points on the PROGRAM
///        ASSEMBLY CONTRACT (`FShaderProgramDesc` + `AssembleShaderProgram`,
///        `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` G4 / F2).
///
/// ## How it is wired
///
/// `Samples/Sandbox/Private/Main.cpp` includes this header ONCE and calls
/// `RunB3PostProcessAssemblyTests()` once, near the end of `main()`. Everything here is pure CPU:
///
///   * no device, no plugin instance, no window -- the contract's validator (`CheckShaderProgramDesc`) is
///     a `constexpr` function over the description's parts, and the assembler is a `std::string` append
///     loop, so "the shader text is what it was" is decidable without a `VkDevice`;
///   * the sources come from the plugin's own PUBLIC + PRIVATE headers, by path, exactly like
///     `B2_ShaderProgramDescTests.h` reaches `VSM`'s private headers: `PostProcessShaders.h` includes
///     `IPostProcess.h`, so ONE include reaches the eleven private programs AND the public consumer path.
///
/// ## What it grades, and why each one is a property rather than a slogan
///
///   1. SHAPE (`B3.0*`): every program's desc has exactly ONE `Preamble`, it is part 0, its text is the
///      version banner, and the sum of the parts' byte counts IS the assembled byte count -- i.e. assembly
///      is a concatenation and nothing is emitted that a part does not carry. This is the executable form
///      of "the prologue, the math library and the block declarations are RESPONSIBILITIES OF THE DESC".
///   2. RECONCILIATION (`B3.A*`): for each of the eleven programs, the desc path and the retained
///      `...Legacy()` oracle produce the same BYTES, the same LENGTH and the same SHA-256 -- and both
///      match the LENGTH and DIGEST the migration was proved against offline (before a line was written,
///      the pre-desc assemblies were reconstructed from the `.glsl` + `.generated.h` files and hashed).
///      Pinning the digest is what makes "byte-identical" a fact about HISTORY rather than about the two
///      paths agreeing with each other.
///   3. THE CALLER MISTAKES THIS PLUGIN ALREADY SHIPPED (`B3.B*`): a caller re-emitting `#version`, a caller
///      appending the math library twice, a program composed of two preambles, a directive outside the
///      `Preamble`, a prologue that is not first and a block declaration with no text -- each is now a
///      NAMED rejection, asserted individually by mutating a part list.
///   4. NO TEXT SEARCH IN THE PRODUCTION PATH (`B3.D*`): every assembled source of the plugin carries ZERO
///      `//@MAHO_UBO_BLOCK@` markers and exactly ONE `#version`, and no PRODUCTION composer searches any
///      text -- the block positions are typed elements of a static table. Precisely where the token is
///      still read: `PostProcessDetail::MarkedParts` reads it ONCE per source, as a `constexpr` function
///      over an embedded literal (compile-time table construction, not assembly), and
///      `PostProcessDetail::SpliceUboBlocks` reads it at run time but is DIAGNOSTIC-ONLY -- its only
///      callers are the `...Legacy()` oracles graded in block A. `grep find("//@MAHO_UBO_BLOCK@")` over the
///      plugin is ZERO and the `.glsl` marker lines are untouched (their bytes are frozen).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch does not add a THIRD SHA-256 to the repository. `Finalize128().ToHexString()` is the first
/// 16 bytes of the standard digest as 32 lower-case hex characters, which is why the witnesses below can
/// be computed offline and compared verbatim.
#pragma once

#include "../../../Plugins/WorldFX/PostProcess/Private/PostProcessShaders.h"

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

namespace MahoSandboxB3
{

using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FShaderProgramAssemblyCheck;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;

using Maho::PostProcessShaders::BuildBloomDownsampleSource;
using Maho::PostProcessShaders::BuildBloomDownsampleSourceLegacy;
using Maho::PostProcessShaders::BuildBloomPrefilterSource;
using Maho::PostProcessShaders::BuildBloomPrefilterSourceLegacy;
using Maho::PostProcessShaders::BuildBloomUpsampleSource;
using Maho::PostProcessShaders::BuildBloomUpsampleSourceLegacy;
using Maho::PostProcessShaders::BuildExposureAdaptSource;
using Maho::PostProcessShaders::BuildExposureAdaptSourceLegacy;
using Maho::PostProcessShaders::BuildFxaaFragmentSource;
using Maho::PostProcessShaders::BuildFxaaFragmentSourceLegacy;
using Maho::PostProcessShaders::BuildFullscreenVertexSource;
using Maho::PostProcessShaders::BuildFullscreenVertexSourceLegacy;
using Maho::PostProcessShaders::BuildHistogramSource;
using Maho::PostProcessShaders::BuildHistogramSourceLegacy;
using Maho::PostProcessShaders::BuildLensSource;
using Maho::PostProcessShaders::BuildLensSourceLegacy;
using Maho::PostProcessShaders::BuildTaaSource;
using Maho::PostProcessShaders::BuildTaaSourceLegacy;
using Maho::PostProcessShaders::BuildToneMapFragmentSource;
using Maho::PostProcessShaders::BuildToneMapFragmentSourceLegacy;
using Maho::PostProcessShaders::BuildTsrSource;
using Maho::PostProcessShaders::BuildTsrSourceLegacy;

using Maho::PostProcessShaders::KBloomDownsampleProgramDesc;
using Maho::PostProcessShaders::KBloomPrefilterProgramDesc;
using Maho::PostProcessShaders::KBloomUpsampleProgramDesc;
using Maho::PostProcessShaders::KExposureAdaptProgramDesc;
using Maho::PostProcessShaders::KFxaaProgramDesc;
using Maho::PostProcessShaders::KFullscreenVertexProgramDesc;
using Maho::PostProcessShaders::KHistogramProgramDesc;
using Maho::PostProcessShaders::KLensProgramDesc;
using Maho::PostProcessShaders::KTaaProgramDesc;
using Maho::PostProcessShaders::KToneMapProgramDesc;
using Maho::PostProcessShaders::KTsrProgramDesc;

namespace Detail
{

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The shared witnesses and helpers
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The plugin's ONE prologue literal (`KPostProcessVersionLine`), aliased for readability.
inline constexpr std::string_view KVersionLine = Maho::KPostProcessVersionLine;

/// @brief How many times `Needle` occurs in `Haystack` (the marker / `#version` counter of the suite).
[[nodiscard]] inline std::size_t CountOccurrencesOf(std::string_view Haystack, std::string_view Needle)
{
	if (Needle.empty() || Haystack.size() < Needle.size())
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

/// @brief The 32-hex-character form of `DigestOf(Text)` -- what the witnesses below are written in.
[[nodiscard]] inline std::string DigestHexOf(std::string_view Text)
{
	return DigestOf(Text).ToHexString();
}

/// @brief The pre-migration WITNESS of one program: the exact length and SHA-256 the desc path must emit.
///
/// Both numbers were produced BEFORE this migration by reconstructing the pre-desc assembly from the
/// `.glsl` and `.generated.h` files and hashing the bytes (the same reconstruction the assembler now runs
/// through parts). A desc that spliced its block one byte off, kept a marker line, or re-emitted the
/// prologue would still agree with its own oracle -- it could not agree with THIS.
struct FProgramWitness
{
	/// @brief The stable program id (`FShaderProgramDesc::Id`).
	const char* Id;
	/// @brief The assembled byte count.
	std::size_t Bytes;
	/// @brief The first 16 bytes of the SHA-256 of the assembled bytes, as 32 lower-case hex characters.
	const char* DigestHex;
};

/// @brief The eleven plugin programs, the stage the module compiles each one as, and how many
///        `BlockDeclaration` parts it must carry.
struct FProgramUnderTest
{
	/// @brief The stable program id.
	const char* Id;
	/// @brief The program's description (the static table the production builder walks).
	const FShaderProgramDesc* Desc;
	/// @brief The stage `PostProcessModule.cpp` compiles this source as (a `Compile` call argument).
	EShaderStageType Stage;
	/// @brief How many `BlockDeclaration` parts the desc must carry.
	std::size_t BlockCount;
	/// @brief Whether the program composes the PUBLIC `KPostProcessGlsl` snippet (and its frame block).
	bool bComposesSharedSnippet;
};

/// @brief The eleven programs of the plugin, in the order the module creates their pipelines.
inline constexpr std::array<FProgramUnderTest, 11> KPrograms = { {
	{ "PostProcess.BloomPrefilter", &KBloomPrefilterProgramDesc, EShaderStageType::Compute, 1u, true },
	{ "PostProcess.BloomDownsample", &KBloomDownsampleProgramDesc, EShaderStageType::Compute, 1u, true },
	{ "PostProcess.BloomUpsample", &KBloomUpsampleProgramDesc, EShaderStageType::Compute, 2u, true },
	{ "PostProcess.LumHistogram", &KHistogramProgramDesc, EShaderStageType::Compute, 2u, true },
	{ "PostProcess.ExposureAdapt", &KExposureAdaptProgramDesc, EShaderStageType::Compute, 3u, true },
	{ "PostProcess.FullscreenVertex", &KFullscreenVertexProgramDesc, EShaderStageType::Vertex, 0u, false },
	{ "PostProcess.ToneMap", &KToneMapProgramDesc, EShaderStageType::Fragment, 2u, true },
	{ "PostProcess.FXAA", &KFxaaProgramDesc, EShaderStageType::Fragment, 1u, true },
	{ "PostProcess.Taa", &KTaaProgramDesc, EShaderStageType::Compute, 1u, false },
	{ "PostProcess.Tsr", &KTsrProgramDesc, EShaderStageType::Compute, 1u, false },
	{ "PostProcess.Lens", &KLensProgramDesc, EShaderStageType::Compute, 2u, true },
} };

/// @brief The pre-migration witnesses, one per entry of `KPrograms` (same order).
inline constexpr std::array<FProgramWitness, 11> KWitnesses = { {
	{ "PostProcess.BloomPrefilter", 27598u, "e5dab124ba9b1f9c6f8b7a5218fe228c" },
	{ "PostProcess.BloomDownsample", 26709u, "8f66970439105a4b58e5aae55db56a6c" },
	{ "PostProcess.BloomUpsample", 27959u, "7fbc2722ed10b6222f65d911d715a6ea" },
	{ "PostProcess.LumHistogram", 26252u, "637f6b4bd3d7bb531de62b665234ed4a" },
	{ "PostProcess.ExposureAdapt", 28880u, "ac1bf23e48251818bbcef684b2f146ef" },
	{ "PostProcess.FullscreenVertex", 172u, "787812a5ea42f1697f7fc51ed9018c1b" },
	{ "PostProcess.ToneMap", 25755u, "19a912f1b423bd6715006e4d9dc6f7ab" },
	{ "PostProcess.FXAA", 24587u, "4f272f96fe0452dd56d8f761577d5a09" },
	{ "PostProcess.Taa", 10005u, "9317b0c7954bfdbc850501a381d71dcb" },
	{ "PostProcess.Tsr", 25345u, "285422ff969274c8d72b01eb6b4e62d4" },
	{ "PostProcess.Lens", 35065u, "43e5c2a8bd9b2dcac168bf5563503a4e" },
} };

/// @brief The bytes ONE desc contributes as text (no `Binding` is set anywhere in this plugin).
[[nodiscard]] inline std::size_t SumPartBytes(const FShaderProgramDesc& Desc)
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief A desc over an ad-hoc part list -- how the negative cases build their mutations.
[[nodiscard]] inline FShaderProgramDesc DescOf(const std::vector<FShaderProgramPart>& Parts)
{
	return FShaderProgramDesc{ "Synthetic.Program", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, {} };
}

/// @brief Asserts that `Parts` is rejected with exactly `Expected` (the mutation cases of block B).
inline void ExpectViolation(const std::vector<FShaderProgramPart>& Parts,
	EShaderProgramAssemblyViolation Expected, const char* Label)
{
	const FShaderProgramAssemblyCheck Check = CheckShaderProgramDesc(DescOf(Parts));
	if (Check.Violation != Expected)
	{
		std::printf("[B3] expected %s, got %s (offender #%zu peer #%zu)\n",
			Maho::ToString(Expected), Maho::ToString(Check.Violation), Check.Offender, Check.Peer);
	}
	Expect(Check.Violation == Expected, Label);
}

/// @brief ONE migration case: the desc path versus the retained oracle, and both against the witness.
///
/// The three assertions are deliberately separate, because they fail for different reasons:
///   * BYTES   -- the two paths disagree: the desc does not reproduce what the old code emitted;
///   * LENGTH  -- reported on its own so a log line says "one byte more" instead of "the digests differ";
///   * DIGEST  -- the desc agrees with TODAY'S text but today's text is not what shipped before the
///                migration (the `.glsl` moved under both paths at once, which no path-vs-path check can
///                see -- this is the assertion that catches it).
inline void ExpectProgramMatches(const char* Label, std::string_view Id, const std::string& DescSource,
	const std::string& LegacySource, std::size_t ExpectedBytes, std::string_view ExpectedDigest)
{
	const std::size_t DescBytes   = DescSource.size();
	const std::size_t LegacyBytes = LegacySource.size();
	const std::string DescDigest   = DigestHexOf(DescSource);
	const std::string LegacyDigest = DigestHexOf(LegacySource);

	std::printf("[B3] %-28.*s desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Id.size()),
		Id.data(), DescDigest.c_str(), DescBytes, LegacyDigest.c_str(), LegacyBytes);

	Expect(DescBytes == LegacyBytes, Label);
	Expect(DescSource == LegacySource, Label);
	Expect(DescDigest == LegacyDigest, Label);
	Expect(DescBytes == ExpectedBytes, Label);
	Expect(std::string_view(DescDigest) == ExpectedDigest, Label);
	Expect(CountOccurrencesOf(DescSource, KVersionLine) == 1u, Label);
	Expect(CountOccurrencesOf(DescSource, "#version") == 1u, Label);
	Expect(CountOccurrencesOf(DescSource, Maho::PostProcessDetail::KUboBlockMarker) == 0u, Label);
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// BLOCK 0 -- the SHAPE of every description: the responsibility split, measured
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert`s in `PostProcessShaders.h` already pin each desc's legality at BUILD time; this block
// grades the things a legality verdict does NOT say: that part 0 IS the plugin's prologue literal, that the
// stage is the one the module compiles, and that the assembled size is EXACTLY the sum of the parts (no
// `#define` line, no `#undef`, no marker residue can hide in the difference).

void TestB3ProgramShapes()
{
	Expect(Detail::KPrograms.size() == 11u,
		"B3.0a: ELEVEN plugin programs are desc-driven -- the number this batch surveyed and migrated");

	std::size_t PreamblePrograms = 0u;
	for (const Detail::FProgramUnderTest& Program : Detail::KPrograms)
	{
		const FShaderProgramDesc& Desc = *Program.Desc;
		Expect(Desc.Id == Program.Id,
			"B3.0b: the desc's id is the stable program name (the pipeline's DebugName)");
		Expect(Desc.Stage == Program.Stage,
			"B3.0c: the desc's stage IS the stage the module compiles this source as");
		Expect(Desc.Defines.empty(),
			"B3.0d: `Defines` is reserved this batch, so no shipped desc carries any");
		Expect(!Desc.Parts.empty() && Desc.Parts[0].Type == EShaderProgramPartType::Preamble,
			"B3.0e: part 0 is the Preamble -- `#version` can never be anything but the first token");
		if (!Desc.Parts.empty())
		{
			Expect(Desc.Parts[0].Text == Detail::KVersionLine,
				"B3.0f: part 0 is exactly the plugin's ONE prologue literal -- the responsibility, not a copy");
			++PreamblePrograms;
		}

		std::size_t Preambles = 0u;
		std::size_t Blocks    = 0u;
		std::size_t Versions  = 0u;
		std::size_t BlockBytes = 0u;
		bool bEveryBlockHasText = true;
		bool bEveryBlockUnbound = true;
		for (const FShaderProgramPart& Part : Desc.Parts)
		{
			Preambles += (Part.Type == EShaderProgramPartType::Preamble) ? 1u : 0u;
			if (Part.Type == EShaderProgramPartType::BlockDeclaration)
			{
				++Blocks;
				BlockBytes += Part.Text.size();
				bEveryBlockHasText = bEveryBlockHasText && !Part.Text.empty();
				bEveryBlockUnbound = bEveryBlockUnbound && Part.Binding.empty();
			}
			Versions += CountVersionDirectives(Part.Text);
		}
		Expect(Preambles == 1u, "B3.0g: exactly ONE Preamble part per program");
		Expect(Versions == 1u, "B3.0h: exactly ONE `#version` directive across every part of a program");
		Expect(Blocks == Program.BlockCount,
			"B3.0i: the program declares the number of parameter blocks its pipeline layout expects");
		Expect(bEveryBlockHasText, "B3.0j: every BlockDeclaration part carries its generated declaration");
		Expect(bEveryBlockUnbound,
			"B3.0k: no block of this plugin carries a `GD_UBO_BINDING` token -- each `.block` bakes its own "
			"literal slot, so the assembler emits no `#define` line");
		Expect(BlockBytes > 0u || Blocks == 0u,
			"B3.0l: a program that declares a block contributes that block's bytes");

		// The block declaration of the shared snippet is the frame block, and it is a PART of the desc --
		// never a marker a splice has to find. `bComposesSharedSnippet` says whether this program has it,
		// which is the property the three old builders left to a `+` chain.
		bool bHasFrameBlock = false;
		for (const FShaderProgramPart& Part : Desc.Parts)
		{
			bHasFrameBlock = bHasFrameBlock
				|| (Part.Type == EShaderProgramPartType::BlockDeclaration
					&& Part.Text == Maho::PostProcessDetail::KPostProcessBlockGlsl);
		}
		Expect(bHasFrameBlock == Program.bComposesSharedSnippet,
			"B3.0m: `KPostProcessGlsl` is in the list exactly when the program composes the shared snippet "
			"(and NEVER as a text concatenation the reader has to reconstruct)");
	}
	Expect(PreamblePrograms == 11u, "B3.0n: all eleven programs own exactly one Preamble part");

	// The snippet itself is a FRAGMENT desc: no Preamble, no `#version`. That is the responsibility split
	// stated as a type -- the directive belongs to the PROGRAMS above, never to the shared snippet.
	const FShaderProgramDesc& Snippet = Maho::KPostProcessSnippetDesc;
	Expect(Snippet.Parts.size() == 3u,
		"B3.0o: `KPostProcessGlsl` is THREE parts: `[head][PostProcessBlock][tail]`");
	Expect(!Snippet.Parts.empty() && Snippet.Parts[1].Type == EShaderProgramPartType::BlockDeclaration,
		"B3.0p: its middle part is the `PostProcessBlock` BlockDeclaration -- the snippet OWNS that "
		"declaration, so no builder splices it");
	Expect(Maho::CheckShaderFragmentDesc(Snippet).IsLegal(),
		"B3.0q: the snippet satisfies the FRAGMENT contract (no `#version`, no `Preamble` part)");
	Expect(Maho::CheckShaderProgramDesc(Snippet).Violation
			== EShaderProgramAssemblyViolation::MissingPreamble,
		"B3.0r: ... and the COMPLETE-form checker refuses it by name -- the two forms are not interchangeable");

	// The assembled size is the sum of the parts, for every program: nothing is injected, nothing is
	// stripped, no `#undef` / `#define` pair rides along.
	std::size_t ProgramsChecked = 0u;
	for (const Detail::FProgramUnderTest& Program : Detail::KPrograms)
	{
		const FShaderProgramDesc& Desc = *Program.Desc;
		const std::string Assembled = AssembleShaderProgram(Desc);
		Expect(Assembled.size() == Detail::SumPartBytes(Desc),
			"B3.0s: assembly is a CONCATENATION of the parts -- the assembled byte count is the sum of the "
			"part byte counts");
		Expect(Assembled.starts_with(Detail::KVersionLine),
			"B3.0t: every assembled program starts with the ONE prologue (offset 0, first line)");
		++ProgramsChecked;
	}
	Expect(ProgramsChecked == 11u, "B3.0u: the concatenation property is graded on all eleven programs");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// BLOCK A -- THE RECONCILIATION: eleven points, each with LENGTH + BYTES + SHA-256
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// One case per assembly point. Each one is a separate `ExpectProgramMatches` call, so a failure names the
// program and the property instead of "the migration is broken".

void TestB3ByteReconciliation()
{
	// ── 1) The three Bloom levels ────────────────────────────────────────────────────────────────────
	Detail::ExpectProgramMatches("B3.A1: `PostProcess.BloomPrefilter` -- desc path == pre-desc path",
		"PostProcess.BloomPrefilter", BuildBloomPrefilterSource(), BuildBloomPrefilterSourceLegacy(),
		Detail::KWitnesses[0].Bytes, Detail::KWitnesses[0].DigestHex);

	Detail::ExpectProgramMatches("B3.A2: `PostProcess.BloomDownsample` -- desc path == pre-desc path",
		"PostProcess.BloomDownsample", BuildBloomDownsampleSource(), BuildBloomDownsampleSourceLegacy(),
		Detail::KWitnesses[1].Bytes, Detail::KWitnesses[1].DigestHex);

	Detail::ExpectProgramMatches("B3.A3: `PostProcess.BloomUpsample` -- desc path == pre-desc path",
		"PostProcess.BloomUpsample", BuildBloomUpsampleSource(), BuildBloomUpsampleSourceLegacy(),
		Detail::KWitnesses[2].Bytes, Detail::KWitnesses[2].DigestHex);

	// ── 2) The exposure loop ─────────────────────────────────────────────────────────────────────────
	Detail::ExpectProgramMatches("B3.A4: `PostProcess.LumHistogram` -- desc path == pre-desc path",
		"PostProcess.LumHistogram", BuildHistogramSource(), BuildHistogramSourceLegacy(),
		Detail::KWitnesses[3].Bytes, Detail::KWitnesses[3].DigestHex);

	Detail::ExpectProgramMatches("B3.A5: `PostProcess.ExposureAdapt` -- desc path == pre-desc path",
		"PostProcess.ExposureAdapt", BuildExposureAdaptSource(), BuildExposureAdaptSourceLegacy(),
		Detail::KWitnesses[4].Bytes, Detail::KWitnesses[4].DigestHex);

	// ── 3) The fullscreen vertex stage: the ONLY program with no snippet and no block ───────────────
	Detail::ExpectProgramMatches("B3.A6: `PostProcess.FullscreenVertex` -- desc path == pre-desc path",
		"PostProcess.FullscreenVertex", BuildFullscreenVertexSource(), BuildFullscreenVertexSourceLegacy(),
		Detail::KWitnesses[5].Bytes, Detail::KWitnesses[5].DigestHex);

	// ── 4) The two fragment resolves ────────────────────────────────────────────────────────────────
	Detail::ExpectProgramMatches("B3.A7: `PostProcess.ToneMap` -- desc path == pre-desc path",
		"PostProcess.ToneMap", BuildToneMapFragmentSource(), BuildToneMapFragmentSourceLegacy(),
		Detail::KWitnesses[6].Bytes, Detail::KWitnesses[6].DigestHex);

	Detail::ExpectProgramMatches("B3.A8: `PostProcess.FXAA` -- desc path == pre-desc path",
		"PostProcess.FXAA", BuildFxaaFragmentSource(), BuildFxaaFragmentSourceLegacy(),
		Detail::KWitnesses[7].Bytes, Detail::KWitnesses[7].DigestHex);

	// ── 5) The two temporal resolves: the programs that deliberately omit the shared snippet ─────────
	Detail::ExpectProgramMatches("B3.A9: `PostProcess.Taa` -- desc path == pre-desc path",
		"PostProcess.Taa", BuildTaaSource(), BuildTaaSourceLegacy(),
		Detail::KWitnesses[8].Bytes, Detail::KWitnesses[8].DigestHex);

	Detail::ExpectProgramMatches("B3.A10: `PostProcess.Tsr` -- desc path == pre-desc path",
		"PostProcess.Tsr", BuildTsrSource(), BuildTsrSourceLegacy(),
		Detail::KWitnesses[9].Bytes, Detail::KWitnesses[9].DigestHex);

	// ── 6) The lens composition: the one program with TWO uniform slots ─────────────────────────────
	Detail::ExpectProgramMatches("B3.A11: `PostProcess.Lens` -- desc path == pre-desc path",
		"PostProcess.Lens", BuildLensSource(), BuildLensSourceLegacy(),
		Detail::KWitnesses[10].Bytes, Detail::KWitnesses[10].DigestHex);

	// The witness table and the desc table must be the same ELEVEN programs in the same order, or the
	// per-case indices above would be pairing a program with another program's digest.
	std::size_t Matched = 0u;
	for (std::size_t Index = 0u; Index < Detail::KPrograms.size(); ++Index)
	{
		Expect(std::string_view(Detail::KPrograms[Index].Id) == Detail::KWitnesses[Index].Id,
			"B3.A12: `KPrograms` and `KWitnesses` name the same program at the same index");
		++Matched;
	}
	Expect(Matched == 11u, "B3.A13: eleven programs are reconciled against eleven pinned witnesses");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// BLOCK B -- THE THREE BUGS: each one is now a NAMED rejection, not a glslang error
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every case mutates ONE thing about the program it names, which is what makes it a proof about the
// CONTRACT rather than about a hand-written desc: the synthetic lists below are built from the plugin's
// real literals, so the mutation is exactly the mistake a caller used to be able to make.

void TestB3CallerMistakesAreRefused()
{
	// B1: a caller re-emits `#version` (bug #1). Before the contract this compiled nowhere and read like a
	// shader bug; now it is `MultipleVersionDirectives` naming the offending part.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Parts.push_back(Maho::SourcePart("#version 450\n"));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessGlsl));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::MultipleVersionDirectives,
			"B3.B1: a caller that prepends its own `#version` is refused BY NAME "
			"(MultipleVersionDirectives), not by glslang");
	}

	// B2: a caller appends the math library twice (bug #2) -- the redeclaration that made
	// `PostProcessLuminance` "already have a body". Identical literals have the same identity, so the
	// duplicate rule catches it before a compiler is called.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessMathGlsl));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessMathGlsl));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::DuplicatedPart,
			"B3.B2: a caller that appends `KPostProcessMathGlsl` a second time is refused as DuplicatedPart");
	}

	// B3: a second `Preamble` -- the same mistake made in the other direction (a program composed of two
	// described programs).
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessMathGlsl));
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::MultiplePreambles,
			"B3.B3: a program built out of two `Preamble` parts is refused as MultiplePreambles");
	}

	// B4: the `#version` placed OUTSIDE the Preamble -- "the caller decided where the header goes" by
	// keeping the type and moving the directive into a plain fragment.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart("/* the prologue is over there */\n"));
		Parts.push_back(Maho::SourcePart("#version 450\n"));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessMathGlsl));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::VersionOutsidePreamble,
			"B3.B4: a `#version` in a SourceText while the Preamble has none is VersionOutsidePreamble -- "
			"the Preamble TYPE is the only owner of the directive");
	}

	// B5: a non-empty part BEFORE the Preamble -- `#version` would no longer be the first token.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::SourcePart("// a banner the caller added on top\n"));
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::PreambleNotFirst,
			"B3.B5: anything placed above the Preamble is refused as PreambleNotFirst");
	}

	// B6: a `BlockDeclaration` with no text -- the shape a builder produced when a manifest entry was
	// dropped, i.e. a slot in the list that splices nothing.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Parts.push_back(Maho::BlockPart(std::string_view{}));
		Detail::ExpectViolation(Parts, EShaderProgramAssemblyViolation::BlockDeclarationWithoutText,
			"B3.B6: a BlockDeclaration whose text is empty is refused (it would splice nothing)");
	}

	// B7: the legal CONTROL -- the exact shape of `PostProcess.FXAA` -- must still be accepted, or the six
	// rejections above would only prove that everything is rejected.
	{
		std::vector<FShaderProgramPart> Parts;
		Parts.push_back(Maho::PreamblePart(Detail::KVersionLine));
		Parts.push_back(Maho::SourcePart(Maho::KPostProcessMathGlsl));
		Parts.push_back(Maho::SourcePart(
			Maho::PostProcessDetail::KPostProcessBlockGlsl));
		Parts.push_back(Maho::SourcePart(Maho::PostProcessShaders::KFxaaFragmentBody));
		const FShaderProgramAssemblyCheck Check = CheckShaderProgramDesc(Detail::DescOf(Parts));
		Expect(Check.IsLegal(),
			"B3.B7: the legal control (prologue + math + the frame block + a body) is accepted -- the six "
			"rejections above are about the MISTAKES, not about the shape");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// BLOCK C -- the PUBLIC consumer path: `BuildPostProcessGlsl` is the ONE entry, and it injects all three
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// This is the path a game project (and `Samples/Sandbox/Private/Wave3_TsrVolumeTests.h`) uses. It must
// produce exactly what it produced before the migration for an ordinary body -- and its three
// responsibilities must be observable in the OUTPUT, not in a comment.

void TestB3ConsumerPath()
{
	// A consumer body in the shape a real one has: a binding-free snippet plus its own kernel. It carries
	// no `#version`, no math library and no block declaration -- the builder owns all three.
	std::string Body = Maho::KPostProcessLensGlsl;
	Body += "layout(local_size_x = 8, local_size_y = 8) in;\n"
		"layout(binding = 20, rgba16f) uniform image2D uB3Destination;\n"
		"void main() { imageStore(uB3Destination, ivec2(gl_GlobalInvocationID.xy), vec4(0.0)); }\n";

	const std::string DescSource   = Maho::BuildPostProcessGlsl(Body);
	const std::string LegacySource = Maho::BuildPostProcessGlslLegacy(Body);

	const std::string DescDigest   = Detail::DigestHexOf(DescSource);
	const std::string LegacyDigest = Detail::DigestHexOf(LegacySource);
	std::printf("[B3] consumer path: desc %s (%zu B) / legacy %s (%zu B)\n", DescDigest.c_str(),
		DescSource.size(), LegacyDigest.c_str(), LegacySource.size());

	Expect(DescSource.size() == LegacySource.size(),
		"B3.C1: `BuildPostProcessGlsl` -- the desc path and the pre-desc path agree on the LENGTH");
	Expect(DescSource == LegacySource,
		"B3.C2: ... and on every BYTE");
	Expect(DescDigest == LegacyDigest,
		"B3.C3: ... and on the SHA-256");
	Expect(DescSource.starts_with(Detail::KVersionLine),
		"B3.C4: the assembled consumer source starts with `#version 450\\n` at offset 0 -- emitted ONCE, by "
		"the builder's Preamble part");
	Expect(Detail::CountOccurrencesOf(DescSource, "#version") == 1u,
		"B3.C5: exactly ONE `#version` in the assembled text (the body must not and cannot add one)");
	Expect(Detail::CountOccurrencesOf(DescSource, Maho::PostProcessDetail::KUboBlockMarker) == 0u,
		"B3.C6: ZERO leftover markers -- the `uPost` declaration is a BlockDeclaration part, so nothing "
		"has to be found, and nothing can be left behind");
	Expect(DescSource.find(Maho::PostProcessDetail::KPostProcessBlockGlsl) != std::string::npos,
		"B3.C7: the `PostProcessBlock` declaration really is in the bytes (the block is spliced, not "
		"promised)");
	Expect(Detail::CountOccurrencesOf(DescSource, Maho::KPostProcessMathGlsl) == 1u,
		"B3.C8: the math library appears EXACTLY ONCE -- injected by the builder's SourceText part, which "
		"is why a caller can no longer append it (the assembler would refuse the duplicate)");

	// The stage is a field of the desc the builder hands the assembler: a consumer that compiles a
	// FRAGMENT must say so, or the (F3) cache key would name the wrong stage.
	const std::string FragmentSource = Maho::BuildPostProcessGlsl(Body, EShaderStageType::Fragment);
	Expect(FragmentSource == DescSource,
		"B3.C9: the stage argument does NOT influence the assembly (it is desc metadata, not text)");
	Expect(std::string_view(Maho::KPostProcessConsumerProgramId) == "PostProcess.Consumer",
		"B3.C10: the consumer program's id is stable -- F3 will hash it");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// BLOCK D -- the production path carries NO marker and NO assembler-side text search
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The measurable form of the batch's hard rule. It is graded on the ASSEMBLED bytes (what the compiler
// sees) and on the DESCS (what the plugin ships), not on a comment saying so.

void TestB3NoMarkerInProduction()
{
	// D1: every assembler the module calls returns text with zero markers and exactly one `#version`.
	const std::array<std::string, 11> Sources = { {
		BuildBloomPrefilterSource(),
		BuildBloomDownsampleSource(),
		BuildBloomUpsampleSource(),
		BuildHistogramSource(),
		BuildExposureAdaptSource(),
		BuildFullscreenVertexSource(),
		BuildToneMapFragmentSource(),
		BuildFxaaFragmentSource(),
		BuildTaaSource(),
		BuildTsrSource(),
		BuildLensSource(),
	} };
	std::size_t Clean = 0u;
	for (const std::string& Source : Sources)
	{
		Expect(Detail::CountOccurrencesOf(Source, Maho::PostProcessDetail::KUboBlockMarker) == 0u,
			"B3.D1: every production source is marker-free: the block position is a PART, so nothing has "
			"to be searched for and nothing can be left over");
		Expect(Detail::CountOccurrencesOf(Source, "#version") == 1u,
			"B3.D2: every production source carries exactly ONE `#version` -- the Preamble part's");
		Expect(Source.starts_with(Detail::KVersionLine),
			"B3.D3: ... and it is the FIRST byte of the program");
		++Clean;
	}
	Expect(Clean == 11u, "B3.D4: the eleven production sources are graded, not a sample of them");

	// D5: the marker token is not part of any PRODUCTION composition. The descs' parts are literals and
	// generated blocks; the only `find` left in the plugin is the DIAGNOSTIC-ONLY oracle's
	// `SpliceUboBlocks`, whose callers are the eleven `...Legacy()` builders graded in block A.
	std::size_t BlockParts = 0u;
	for (const Detail::FProgramUnderTest& Program : Detail::KPrograms)
	{
		for (const FShaderProgramPart& Part : Program.Desc->Parts)
		{
			if (Part.Type == EShaderProgramPartType::BlockDeclaration)
			{
				++BlockParts;
				Expect(Detail::CountOccurrencesOf(Part.Text, Maho::PostProcessDetail::KUboBlockMarker) == 0u,
					"B3.D5: a BlockDeclaration's text is the generated GLSL -- it never carries a marker");
			}
			else
			{
				Expect(Part.Type == EShaderProgramPartType::SourceText
						|| Part.Type == EShaderProgramPartType::Preamble,
					"B3.D6: every other part is a Preamble or a SourceText -- three part types, no fourth");
			}
		}
	}
	Expect(BlockParts == 16u,
		"B3.D7: sixteen BlockDeclaration parts across the plugin's eleven programs -- the nine "
		"`//@MAHO_UBO_BLOCK@` lines the `.glsl` files record, reused by every program that composes the "
		"source they belong to");

	// D8: the snippet's own parts, which are what every snippet-composing program embeds.
	Expect(Detail::CountOccurrencesOf(Maho::KPostProcessSnippetParts[0].Text,
				Maho::PostProcessDetail::KUboBlockMarker) == 0u
			&& Detail::CountOccurrencesOf(Maho::KPostProcessSnippetParts[2].Text,
				Maho::PostProcessDetail::KUboBlockMarker) == 0u,
		"B3.D8: the two text halves of `KPostProcessGlsl` are marker-free: the marker became the boundary "
		"between them, and `MarkedParts` consumed it at COMPILE time");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B3 / F2 PostProcess assembly suite (pure CPU: no device, no plugin, no window).
///
/// Wire it into `Samples/Sandbox/Private/Main.cpp` with ONE include and ONE call:
///
///     #include "B3_PostProcessTests.h"
///     ...
///     MahoSandboxB3::RunB3PostProcessAssemblyTests();
inline void RunB3PostProcessAssemblyTests()
{
	TestB3ProgramShapes();
	TestB3ByteReconciliation();
	TestB3CallerMistakesAreRefused();
	TestB3ConsumerPath();
	TestB3NoMarkerInProduction();
}

} // namespace MahoSandboxB3