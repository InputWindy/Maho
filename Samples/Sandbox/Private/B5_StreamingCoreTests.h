/// @file
/// @brief ACCEPTANCE SUITE for the **StreamingCore** half of F2 -- the plugin's FOUR compute kernels
///        migrated from a `std::string` marker splice to `constexpr FShaderProgramDesc` +
///        `AssembleShaderProgram` (`Render/ShaderProgramDesc.h`, `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` G4 / F2).
///
/// Contract of this header (identical to every other `Wave*Tests.h` / `B*Tests.h`, i.e. the reason it is
/// INCLUDED and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunB5StreamingCoreAssemblyTests()` once.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. That is the point of the design it
///      grades -- the contract's validator (`CheckShaderProgramDesc`) is a `constexpr` function over the
///      description's parts and the assembler is a `std::string` append loop, so "the shader text these four
///      kernels compile is exactly the text they compiled before" is a CI result in a process that never
///      created a `VkDevice`.
///   3. The ORACLE is independent: `Build*KernelSourceLegacy()` are the PRE-F2 assemblies of the very same
///      kernels, kept verbatim in `Private/StreamingCoreShaderBlocks.h` and marked DIAGNOSTIC-ONLY. The two
///      strings are compared byte for byte AND by SHA-256, so one byte of drift in any part, in the block
///      order or in the newline shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// `StreamingCoreModule.cpp` used to assemble every one of its kernels with a hand-written sequence:
///
///     const std::string Prefix = std::string("#version 450\n") + KStreamingPriorityGlsl;
///     const std::string ProduceSource = Prefix + BuildKernelSource(
///         KStreamingFeedbackProduceGlsl, KProduceBlockSplice);      // Source.find("//@MAHO_UBO_BLOCK@")
///     const std::string ScatterSource = std::string("#version 450\n") + BuildKernelSource(
///         KInstanceScatterGlsl, KScatterBlockSplice);               // note: NO priority prefix here
///
/// Each kernel is now one `constexpr FShaderProgramDesc` (`KProduceProgramDesc` /
/// `KCompactionProgramDesc` / `KFinalizeProgramDesc` / `KScatterProgramDesc`) walked by the renderer's ONE
/// assembler. Two properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block B: byte equality + SHA-256 + the marker / `#version` / block counts);
///   * the DESC says what the old code did (block A: one `Preamble`, one `#version`, one block part per
///     splice entry, no `Binding` token -- because every block bakes its literal slot into its own text --
///     and the priority prelude as part #1, or absent for the scatter kernel).
///
/// ## THE ONE BYTE that makes this migration different from the others, and how it is graded
///
/// The pre-F2 splice of THIS plugin was
///
///     Source.append(Block);
///     Source.push_back('\n');        // <-- `StreamingCoreShaderBlocks.h`: the legacy oracle's line
///
/// and the generated `K<Prefix>BlockGlsl` ALREADY ends with `'\n'`. So the old output carries a BLANK LINE
/// after every generated declaration, and a part list of `[slice][block]` -- what
/// `Maho::MakeMarkedProgramParts` produces, correctly, for the plugins whose splice inserted no newline --
/// would be one byte short per block here. The descs therefore emit `[slice][block]["\n"]`, and each
/// `"\n"` comes from its own slot in `Maho::StreamingCoreDetail::KNewlineSlots` (one address per block
/// index): `CheckShaderProgramPartIdentity` compares `(data(), size())`, so two parts pointing at ONE
/// `"\n"` literal would be refused as `DuplicatedPart`. Block D grades that contract from both sides -- the
/// real descs have distinct addresses and are legal, a synthetic desc that reuses one address is refused.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no FOURTH SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/Rendering/StreamingCore/Private/StreamingCoreShaderBlocks.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB5StreamingCore
{

// ── The assembly contract's own names ────────────────────────────────────────────────────────────────
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;
using Maho::PreamblePart;
using Maho::SourcePart;

// ── The four migrated kernels: their literals, their blocks, their descs and the DIAGNOSTIC-ONLY oracle ─
using Maho::KInstanceScatterGlsl;
using Maho::KStreamingFeedbackCompactionGlsl;
using Maho::KStreamingFeedbackFinalizeGlsl;
using Maho::KStreamingFeedbackProduceGlsl;
using Maho::KStreamingPriorityGlsl;

using Maho::StreamingCoreDetail::BuildCompactionKernelSourceLegacy;
using Maho::StreamingCoreDetail::BuildFinalizeKernelSourceLegacy;
using Maho::StreamingCoreDetail::BuildProduceKernelSourceLegacy;
using Maho::StreamingCoreDetail::BuildScatterKernelSourceLegacy;
using Maho::StreamingCoreDetail::CountLeftoverMarkers;
using Maho::StreamingCoreDetail::ExpectedProgramBytes;
using Maho::StreamingCoreDetail::KCompactionBlockSplice;
using Maho::StreamingCoreDetail::KCompactionProgramDesc;
using Maho::StreamingCoreDetail::KCompactionProgramParts;
using Maho::StreamingCoreDetail::KFinalizeBlockSplice;
using Maho::StreamingCoreDetail::KFinalizeProgramDesc;
using Maho::StreamingCoreDetail::KFinalizeProgramParts;
using Maho::StreamingCoreDetail::KNewlineSlots;
using Maho::StreamingCoreDetail::KProduceBlockSplice;
using Maho::StreamingCoreDetail::KProduceProgramDesc;
using Maho::StreamingCoreDetail::KProduceProgramParts;
using Maho::StreamingCoreDetail::KScatterBlockSplice;
using Maho::StreamingCoreDetail::KScatterProgramDesc;
using Maho::StreamingCoreDetail::KScatterProgramParts;
using Maho::StreamingCoreDetail::KStreamingVersionLine;
using Maho::StreamingCoreDetail::KUboBlockMarker;
using Maho::StreamingCoreDetail::NewlineSlot;
using Maho::StreamingCoreDetail::TotalPartBytes;

namespace Detail
{

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher (see the file header).
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief How many non-overlapping occurrences of `Needle` `Haystack` carries.
[[nodiscard]] inline std::size_t CountOccurrences(std::string_view Haystack, std::string_view Needle)
{
	if (Needle.empty() || Needle.size() > Haystack.size())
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

/// @brief `true` when `Text` carries at least one `'\n'`-only part of exactly one byte.
[[nodiscard]] inline bool IsSingleNewlinePart(const FShaderProgramPart& Part)
{
	return Part.Type == EShaderProgramPartType::SourceText && Part.Text.size() == 1u
		&& Part.Text[0] == '\n';
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 0. Compile-time proofs: the four descs satisfy the contract, and their parts say what the old code did
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest witness that the validator is a PURE function (a call that needed a
// device, a service or an allocation could not appear here at all), and it is what makes these four
// programs' shape a BUILD-time fact: a desc that would emit a second `#version`, splice the priority
// prelude twice or declare a block with no text cannot compile -- here or in the plugin header that owns
// the descs.
static_assert(CheckShaderProgramDesc(KProduceProgramDesc).IsLegal(),
	"B5.0a: `KProduceProgramDesc` must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KCompactionProgramDesc).IsLegal(),
	"B5.0b: `KCompactionProgramDesc` must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KFinalizeProgramDesc).IsLegal(),
	"B5.0c: `KFinalizeProgramDesc` must satisfy the F2 assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KScatterProgramDesc).IsLegal(),
	"B5.0d: `KScatterProgramDesc` must satisfy the F2 assembly contract at BUILD time");

static_assert(CountVersionDirectives(KStreamingVersionLine) == 1u,
	"B5.0e: the version counter must see the ONE directive every `Preamble` of this plugin is built from");
static_assert(CountShaderBlockMarkers(KUboBlockMarker) == 1u,
	"B5.0f: the marker counter must see exactly one marker in the line it is handed");
static_assert(KNewlineSlots.size() >= KScatterBlockSplice.size(),
	"B5.0g: the newline table must cover the longest splice list of the plugin");
static_assert(TotalPartBytes(KProduceProgramParts) > 0u && TotalPartBytes(KCompactionProgramParts) > 0u
		&& TotalPartBytes(KFinalizeProgramParts) > 0u && TotalPartBytes(KScatterProgramParts) > 0u,
	"B5.0h: every desc's parts carry text (a zero here would mean the conversion produced an empty table)");

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The descs really describe the four programs (shape + the priority prelude's placement)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The shape every one of the four descs must have, graded from the desc alone.
/// @param BlockCount   how many generated blocks the kernel's splice list holds.
/// @param bHasPrelude  `true` for the three kernels that compose the priority quantizer.
inline void ExpectProgramShape(std::string_view Id, const FShaderProgramDesc& Desc, std::size_t BlockCount,
	bool bHasPrelude)
{
	Expect(Desc.Id == Id, "B5.A1: the program id is the stable name the pipeline's DebugName uses");
	Expect(Desc.Stage == EShaderStageType::Compute, "B5.A2: every StreamingCore kernel is Compute");
	Expect(Desc.Defines.empty(),
		"B5.A3: `Defines` is reserved this batch, so the shipped descs carry none");

	std::size_t PreambleCount = 0u;
	std::size_t BlockParts    = 0u;
	std::size_t BoundParts    = 0u;
	std::size_t EmptyBlocks   = 0u;
	std::size_t VersionCount  = 0u;
	std::size_t MarkerCount   = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		PreambleCount += (Part.Type == EShaderProgramPartType::Preamble) ? 1u : 0u;
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++BlockParts;
			EmptyBlocks += Part.Text.empty() ? 1u : 0u;
		}
		// A `Binding` token would make the assembler emit `#undef` / `#define` lines the pre-F2 splice never
		// wrote, so NO part of this plugin may carry one: every storage block bakes its literal slot into
		// its own generated text and a push constant is not descriptor-backed at all.
		BoundParts += (Part.Binding.empty() && Part.BindingMacro.empty()) ? 0u : 1u;
		VersionCount += CountVersionDirectives(Part.Text);
		MarkerCount += CountShaderBlockMarkers(Part.Text);
	}

	Expect(PreambleCount == 1u, "B5.A4: exactly ONE `Preamble` part per program");
	Expect(BlockParts == BlockCount,
		"B5.A5: one `BlockDeclaration` part per entry of the kernel's splice list");
	Expect(BoundParts == 0u,
		"B5.A6: no part carries a `Binding` / `BindingMacro` -- the old splice emitted no `#define` line");
	Expect(EmptyBlocks == 0u, "B5.A7: every block part carries its generated declaration");
	Expect(VersionCount == 1u, "B5.A8: exactly one '#version' directive across every part");
	Expect(MarkerCount == 0u, "B5.A9: no part still carries a marker line (a marker is a LEGAL comment)");
	Expect(Desc.Parts.size() == (bHasPrelude ? 3u : 2u) + 3u * BlockCount,
		"B5.A10: the part table is [preamble][prelude?][slice][block]['\\n']... [tail], i.e. three parts per "
		"block (the pre-F2 splice wrote the block's text AND one '\\n') plus the head and the tail");
	Expect(!Desc.Parts.empty() && Desc.Parts[0].Type == EShaderProgramPartType::Preamble,
		"B5.A11: part 0 is the `Preamble` -- the `#version` is the first token of the stage");
	Expect(!Desc.Parts.empty() && Desc.Parts[0].Text == KStreamingVersionLine,
		"B5.A12: part 0 is exactly '#version 450\\n' -- the responsibility, not the whole head");

	if (bHasPrelude)
	{
		Expect(Desc.Parts.size() > 1u && Desc.Parts[1].Type == EShaderProgramPartType::SourceText
				&& Desc.Parts[1].Text == KStreamingPriorityGlsl,
			"B5.A13: the priority quantizer is part #1, a `SourceText` -- the pre-F2 `Prefix`'s second half, "
			"now typed so a second copy of it is refused by identity");
	}
	else
	{
		bool bCarriesPrelude = false;
		for (const FShaderProgramPart& Part : Desc.Parts)
		{
			bCarriesPrelude = bCarriesPrelude || (Part.Text == KStreamingPriorityGlsl);
		}
		Expect(!bCarriesPrelude,
			"B5.A14: the kernels that do not use the quantizer carry NO priority prelude (the scatter kernel "
			"was assembled without the `Prefix` before F2, and a desc keeps that asymmetry EXPRESSIBLE)");
	}
}

/// @brief A: the four descs, and the fact that each one's parts ARE the static table (no copy).
inline void TestB5ProgramDescriptions()
{
	ExpectProgramShape("StreamingCore.FeedbackProduce", KProduceProgramDesc, KProduceBlockSplice.size(), true);
	ExpectProgramShape("StreamingCore.FeedbackCompact", KCompactionProgramDesc, KCompactionBlockSplice.size(),
		true);
	ExpectProgramShape("StreamingCore.FeedbackFinalize", KFinalizeProgramDesc, KFinalizeBlockSplice.size(),
		true);
	ExpectProgramShape("StreamingCore.InstanceScatter", KScatterProgramDesc, KScatterBlockSplice.size(), false);

	Expect(KProduceProgramDesc.Parts.data() == KProduceProgramParts.data()
			&& KProduceProgramDesc.Parts.size() == KProduceProgramParts.size(),
		"B5.A15: the feeder's desc parts ARE the static table (no copy, no second truth source)");
	Expect(KCompactionProgramDesc.Parts.data() == KCompactionProgramParts.data()
			&& KCompactionProgramDesc.Parts.size() == KCompactionProgramParts.size(),
		"B5.A16: the compaction kernel's desc parts ARE its static table");
	Expect(KFinalizeProgramDesc.Parts.data() == KFinalizeProgramParts.data()
			&& KFinalizeProgramDesc.Parts.size() == KFinalizeProgramParts.size(),
		"B5.A17: the finalize kernel's desc parts ARE its static table");
	Expect(KScatterProgramDesc.Parts.data() == KScatterProgramParts.data()
			&& KScatterProgramDesc.Parts.size() == KScatterProgramParts.size(),
		"B5.A18: the scatter kernel's desc parts ARE its static table");

	// Each table's size is the closed form of ITS OWN block count (the compile-time `static_assert`s of the
	// plugin header, re-read here at run time so a reviewer sees the four numbers in the log's failures).
	Expect(KProduceProgramParts.size() == 3u + 3u * KProduceBlockSplice.size()
			&& KCompactionProgramParts.size() == 3u + 3u * KCompactionBlockSplice.size()
			&& KFinalizeProgramParts.size() == 3u + 3u * KFinalizeBlockSplice.size()
			&& KScatterProgramParts.size() == 2u + 3u * KScatterBlockSplice.size(),
		"B5.A19: every table is sized by its own block count -- three parts per block, plus the prelude for "
		"the three kernels that compose the quantizer");
	Expect(CountLeftoverMarkers(KProduceProgramParts) == 0u
			&& CountLeftoverMarkers(KCompactionProgramParts) == 0u
			&& CountLeftoverMarkers(KFinalizeProgramParts) == 0u
			&& CountLeftoverMarkers(KScatterProgramParts) == 0u,
		"B5.A20: run-time twin of the header's `static_assert`s -- zero leftover markers in all four tables");

	// A21: the ENGINE-WIDE marker counter agrees with each kernel's splice list, which is the fact the
	// plugin header pins with its own `CountBlockMarkers`. Reading it through `KShaderBlockMarker` here is
	// what proves the descs were built from the shared primitive over the SAME literal the `.glsl` embeds.
	Expect(CountShaderBlockMarkers(KStreamingFeedbackProduceGlsl) == KProduceBlockSplice.size()
			&& CountShaderBlockMarkers(KStreamingFeedbackCompactionGlsl) == KCompactionBlockSplice.size()
			&& CountShaderBlockMarkers(KStreamingFeedbackFinalizeGlsl) == KFinalizeBlockSplice.size()
			&& CountShaderBlockMarkers(KInstanceScatterGlsl) == KScatterBlockSplice.size(),
		"B5.A21: one marker per generated block in each of the four kernels, counted through the ENGINE-WIDE "
		"`KShaderBlockMarker` -- the descs and the oracle consume the same line");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B / C. THE RECONCILIATION: the desc path and the pre-F2 path produce the same bytes
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Assembles one program BOTH ways and grades the bytes, the digest and the assembly properties.
/// @param Id          the desc's `Id`, printed so the log names the kernel being reconciled.
/// @param Desc        the production description (`AssembleShaderProgram` is the module's own call).
/// @param Legacy      the DIAGNOSTIC-ONLY oracle's output for the same kernel.
/// @param Blocks      the generated blocks, in marker order (each must appear exactly once).
/// @param bHasPrelude `true` for the three kernels that compose the priority quantizer.
inline void ExpectProgramReconciled(std::string_view Id, const FShaderProgramDesc& Desc,
	const std::string& Legacy, std::span<const std::string_view> Blocks, bool bHasPrelude)
{
	// The EXACT call `StreamingCoreModule.cpp` makes -- one assembler, one desc, no text search.
	const std::string Assembled = AssembleShaderProgram(Desc);

	// The two digests are printed so a reader of the log can compare them WITHOUT trusting the booleans
	// below: the whole point of a reconciliation is that the evidence is visible.
	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = Detail::DigestOf(Legacy);
	std::printf("[B5] %.*s : %zu part(s), %zu block(s), prelude %s\n", static_cast<int>(Id.size()), Id.data(),
		Desc.Parts.size(), Blocks.size(), bHasPrelude ? "yes" : "no");
	std::printf("[B5]   desc   %s : %zu bytes\n", AssembledDigest.ToHexString().c_str(), Assembled.size());
	std::printf("[B5]   legacy %s : %zu bytes\n", LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Assembled.empty(),
		"B5.B0: the desc assembles to a non-empty source (an empty one would mean the checker refused it)");
	Expect(Assembled.size() == Legacy.size(), "B5.B1: the two paths produce the same LENGTH");
	Expect(Assembled == Legacy,
		"B5.B2: HARD: the desc-driven source is BYTE-IDENTICAL to the pre-F2 source -- including the ONE "
		"'\\n' the old splice pushed after every generated block");
	Expect(AssembledDigest.IsValid(), "B5.B3: the digest of the assembled source is fed (non-zero)");
	Expect(AssembledDigest == LegacyDigest,
		"B5.B4: HARD: the two paths hash to the same SHA-256 digest (the reconciliation artifact)");

	// ── C) the properties of the assembled TEXT, read from the bytes rather than from the parts ──
	Expect(Assembled.starts_with(KStreamingVersionLine),
		"B5.C1: the assembled source STARTS with '#version 450\\n' -- glslang accepts it nowhere else");
	Expect(Assembled.find(KShaderBlockMarker) == std::string::npos,
		"B5.C2: HARD: zero leftover '//@MAHO_UBO_BLOCK@' -- a surviving marker is a legal COMMENT, i.e. a "
		"declaration that silently never got spliced");
	Expect(Assembled.find(KUboBlockMarker) == std::string::npos,
		"B5.C3: ... and zero by the plugin-local spelling of the very same line");
	Expect(CountVersionDirectives(Assembled) == 1u,
		"B5.C4: exactly ONE '#version' directive in the assembled text (the defect F2 exists to kill)");
	Expect(Assembled.find("GD_UBO_BINDING") == std::string::npos,
		"B5.C5: no `GD_UBO_BINDING` line: every block of this plugin bakes its literal slot into its own "
		"generated text, so the assembler must emit no `#undef` / `#define` pair here");
	Expect(Detail::CountOccurrences(Assembled, KStreamingPriorityGlsl) == (bHasPrelude ? 1u : 0u),
		"B5.C6: the priority prelude appears exactly once in the kernels that use the quantizer and NOT at "
		"all in the one that does not");

	for (const std::string_view Block : Blocks)
	{
		Expect(Detail::CountOccurrences(Assembled, Block) == 1u,
			"B5.C7: every generated declaration is spliced exactly once (a second copy is a GLSL "
			"redeclaration, a missing one is a kernel that cannot compile)");
		// THE newline byte: the generated text ends with '\n' already, so `Block + "\n"` is the shape the
		// pre-F2 splice produced (and the shape a `[slice][block]` table would lose).
		Expect(Assembled.find(std::string(Block) + "\n") != std::string::npos,
			"B5.C8: every declaration is followed by the extra '\\n' the pre-F2 splice pushed -- the byte the "
			"`KNewlineSlots` parts exist for");
	}
}

/// @brief B / C, feeder: `StreamingCore.FeedbackProduce`.
inline void TestB5ProduceReconciliation()
{
	ExpectProgramReconciled("StreamingCore.FeedbackProduce", KProduceProgramDesc,
		BuildProduceKernelSourceLegacy(), KProduceBlockSplice, true);
}

/// @brief B / C, compaction: `StreamingCore.FeedbackCompact` (four blocks: input / table / stats / push).
inline void TestB5CompactionReconciliation()
{
	ExpectProgramReconciled("StreamingCore.FeedbackCompact", KCompactionProgramDesc,
		BuildCompactionKernelSourceLegacy(), KCompactionBlockSplice, true);
}

/// @brief B / C, finalize: `StreamingCore.FeedbackFinalize` (input / table / output / push).
inline void TestB5FinalizeReconciliation()
{
	ExpectProgramReconciled("StreamingCore.FeedbackFinalize", KFinalizeProgramDesc,
		BuildFinalizeKernelSourceLegacy(), KFinalizeBlockSplice, true);
}

/// @brief B / C, scatter: `StreamingCore.InstanceScatter` (five blocks, NO priority prelude, prefixless).
inline void TestB5ScatterReconciliation()
{
	ExpectProgramReconciled("StreamingCore.InstanceScatter", KScatterProgramDesc,
		BuildScatterKernelSourceLegacy(), KScatterBlockSplice, false);

	// The scatter kernel is the one program of this plugin the pre-F2 module assembled WITHOUT the priority
	// prefix. Its bytes must therefore differ from a hypothetical prelude-carrying assembly by exactly the
	// prelude -- which is what makes "the descs kept the asymmetry" measurable instead of assumed.
	const std::string Assembled       = AssembleShaderProgram(KScatterProgramDesc);
	const std::string WithPreludeText = std::string(KStreamingVersionLine) + KStreamingPriorityGlsl;
	Expect(!Assembled.starts_with(WithPreludeText),
		"B5.C9: the scatter kernel does NOT start with the priority prelude -- the one kernel that never "
		"composed the quantizer");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The newline-slot contract: ONE address per block index, and a shared address is refused
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// This block exists because the whole byte equality of THIS migration rests on it: if the four descs used
// one shared `"\n"` literal for their punctuation, `CheckShaderProgramPartIdentity` would have to be
// weakened (or the descs would be illegal), and every assembler byte would then be an assertion instead of
// a measurement.

/// @brief D: the real descs use one address per block, and reusing one is caught as `DuplicatedPart`.
inline void TestB5NewlineSlotContract()
{
	Expect(NewlineSlot(0u) == "\n" && NewlineSlot(0u).size() == 1u,
		"B5.D1: a newline slot is exactly one '\\n' byte");
	Expect(NewlineSlot(0u).data() != NewlineSlot(1u).data()
			&& NewlineSlot(1u).data() != NewlineSlot(2u).data(),
		"B5.D2: consecutive newline slots have DISTINCT addresses (a merged literal would share one)");

	// D3 / D4: every `'\n'`-only part of every desc is one byte, and the feeder's two are distinct.
	std::size_t NewlineParts   = 0u;
	bool      bDistinctNewline = true;
	const char* FirstAddress   = nullptr;
	for (const FShaderProgramPart& Part : KProduceProgramParts)
	{
		if (!Detail::IsSingleNewlinePart(Part))
		{
			continue;
		}
		++NewlineParts;
		if (FirstAddress == nullptr)
		{
			FirstAddress = Part.Text.data();
		}
		else
		{
			bDistinctNewline = bDistinctNewline && (Part.Text.data() != FirstAddress);
		}
	}
	Expect(NewlineParts == KProduceBlockSplice.size(),
		"B5.D3: the feeder's desc carries one '\\n' part per block -- the byte the old splice pushed");
	Expect(bDistinctNewline,
		"B5.D4: those '\\n' parts have DISTINCT addresses, which is what keeps the desc legal");

	// D5: the SAME slot twice is the defect the slot table prevents -- and the checker names it.
	std::vector<FShaderProgramPart> Parts;
	Parts.push_back(PreamblePart(KStreamingVersionLine));
	Parts.push_back(SourcePart(NewlineSlot(0u)));
	Parts.push_back(SourcePart(NewlineSlot(0u)));
	const FShaderProgramDesc DuplicatedDesc{ "Synthetic.DuplicatedNewline", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, {} };
	Expect(CheckShaderProgramDesc(DuplicatedDesc).Violation
			== EShaderProgramAssemblyViolation::DuplicatedPart,
		"B5.D5: two parts sharing ONE '\\n' address are refused as `DuplicatedPart` -- which is why the "
		"descs take one slot per block index instead of one shared literal");

	// D6: ... and one slot per index is legal, so D5 is about the address and not about the byte.
	Parts.back() = SourcePart(NewlineSlot(1u));
	const FShaderProgramDesc UniqueDesc{ "Synthetic.UniqueNewlines", EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Parts.data(), Parts.size() }, {} };
	Expect(CheckShaderProgramDesc(UniqueDesc).IsLegal(),
		"B5.D6: the SAME two '\\n' bytes from two DIFFERENT slots are legal -- the contract grades identity, "
		"not content");
	Expect(AssembleShaderProgram(UniqueDesc) == std::string(KStreamingVersionLine) + "\n\n",
		"B5.D7: ... and they assemble to exactly '#version 450\\n' followed by the two newline bytes");

	// D8: the part table's byte count equals BOTH the bytes the ORACLE produced and the closed form the
	// plugin header asserts at build time. The first half is what a `static_assert` cannot say (the oracle is
	// not `constexpr`); the second half is that same build-time proof, restated where a reader can see it.
	const std::string ProduceLegacy = BuildProduceKernelSourceLegacy();
	Expect(TotalPartBytes(KProduceProgramParts) == ProduceLegacy.size()
			&& TotalPartBytes(KProduceProgramParts)
				== ExpectedProgramBytes(KStreamingPriorityGlsl, KStreamingFeedbackProduceGlsl,
					KProduceBlockSplice),
		"B5.D8: the feeder's part bytes equal BOTH the bytes the pre-F2 splice produced AND the closed form "
		"(version + prelude + kernel - markers + blocks + one '\\n' each) the plugin header pins");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the StreamingCore / F2 assembly suite (pure CPU: no device, no plugin, no window).
inline void RunB5StreamingCoreAssemblyTests()
{
	TestB5ProgramDescriptions();
	TestB5ProduceReconciliation();
	TestB5CompactionReconciliation();
	TestB5FinalizeReconciliation();
	TestB5ScatterReconciliation();
	TestB5NewlineSlotContract();
}

} // namespace MahoSandboxB5StreamingCore