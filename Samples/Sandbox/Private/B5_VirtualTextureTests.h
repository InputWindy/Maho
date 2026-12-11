/// @file
/// @brief ACCEPTANCE SUITE for B5 / F2 — the **VirtualTexture** plugin's two assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B5)
///
///   1. It is the ONLY test header of the VirtualTexture batch. `Samples/Sandbox/Private/Main.cpp` includes
///      it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB5VirtualTextureAssemblyTests()` once, near the end of `main()`. Nothing else here is wired: no
///      shared test file, no `Main.cpp`, no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validators are
///      `constexpr` functions over a description's PARTS and the assemblers are `std::string` append loops,
///      so "the shader text this plugin compiles is exactly the text it compiled before" is a CI result in a
///      process that never created a `VkDevice`.
///   3. The ORACLES are independent: `SpliceVTPageTableRasterBlocksLegacy` and `SpliceVTSampleBlocksLegacy`
///      are the PRE-F2 `Source.find` / `Source.replace` splices, retained verbatim and marked
///      `DIAGNOSTIC-ONLY` in the plugin. Every pair is compared by LENGTH, by BYTES and by SHA-256, so a
///      byte of drift in a slice, in a block's position or in a directive fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Each of the plugin's two marker-carrying snippets used to be a `std::string` with a text search per
/// declaration:
///
///     std::string Source{ Kernel };                                    // the caller owned the prologue
///     const std::size_t At = Source.find("//@MAHO_UBO_BLOCK@");         // ... and one find() per block
///     Source.replace(At, KVTUboBlockMarker.size(), Block);
///
/// Both are `FShaderProgramDesc` part lists now, walked by the renderer's ONE assembler, and the FORM of each
/// is a fact of its text rather than a convention:
///
///   | assembly point                      | form     | assembler                | `#version` |
///   |-------------------------------------|----------|--------------------------|------------|
///   | `KVTPageTableRasterProgramDesc`     | Complete | `AssembleShaderProgram`  | 1          |
///   | `KVirtualTextureSampleFragmentDesc` | Fragment | `AssembleShaderFragment` | 0          |
///   | `SpliceVTPageTableRasterBlocks`     | Fragment | `AssembleShaderFragment` | 0          |
///   | `SpliceVTSampleBlocks`              | Fragment | `AssembleShaderFragment` | 0          |
///
/// The two PRODUCTION entries are FRAGMENTS on purpose, and this suite proves it on the BYTES: neither
/// `.glsl` carries a directive (`KVTPageTableRasterGlsl.glsl:1` and `KVirtualTextureSampleGlsl.glsl:1` are
/// comments), and both call sites own their prologue — `VirtualTextureModule.cpp` prefixes
/// `#version 450\n#define KVT_TABLE_WORDS <1|2>\n` to select the page-table variant, and `Samples/RHIDemo`
/// appends the snippet to a kernel that already has one. A `Preamble` emitted by a splice would be a SECOND
/// `#version` in the middle of a stage, i.e. the exact defect F2 exists to kill.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` — the FIPS 180-4 SHA-256 the material DDC already keys on — so this
/// batch adds no fifth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128 collision
/// resistance for a reconciliation, and it is never the only evidence: the full bytes are compared as well,
/// so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/Rendering/VirtualTexture/Public/VirtualTexture/IVirtualTexture.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB5VT
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AppendMarkedProgramParts;
using Maho::AssembleShaderFragment;
using Maho::AssembleShaderProgram;
using Maho::CheckShaderFragmentDesc;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::KShaderBlockMarker;

// The plugin's public assembly names — the ones this suite grades.
using Maho::BuildVTPageTableRasterSource;
using Maho::BuildVTSampleSnippet;
using Maho::CountVTUboBlockMarkers;
using Maho::KVTFeedbackRingBlockGlsl;
using Maho::KVTUboBlockMarker;
using Maho::KVTPageTableRasterBlockParts;
using Maho::KVTPageTableRasterGlsl;
using Maho::KVTPageTableRasterKernelParts;
using Maho::KVTPageTableRasterProgramDesc;
using Maho::KVTPageTableRasterProgramParts;
using Maho::KVTPageTableRasterVersionLine;
using Maho::KVTRasterPushBlockGlsl;
using Maho::KVTUpdateListBlockGlsl;
using Maho::KVirtualTextureSampleBlockParts;
using Maho::KVirtualTextureSampleFragmentDesc;
using Maho::KVirtualTextureSampleFragmentParts;
using Maho::KVirtualTextureSampleGlsl;
using Maho::SpliceVTPageTableRasterBlocks;
using Maho::SpliceVTPageTableRasterBlocksLegacy;
using Maho::SpliceVTSampleBlocks;
using Maho::SpliceVTSampleBlocksLegacy;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA. The plugin's own header
// proves both descs legal; this suite proves it again, independently, so a desc that was quietly made
// runtime-only (and lost its `static_assert`) still cannot pass through here.

static_assert(CheckShaderProgramDesc(KVTPageTableRasterProgramDesc).IsLegal(),
	"B5: `VirtualTexture.PageTableRaster` must satisfy the COMPLETE assembly contract at BUILD time");
static_assert(CheckShaderFragmentDesc(KVirtualTextureSampleFragmentDesc).IsLegal(),
	"B5: `VirtualTexture.SampleSnippet` must satisfy the FRAGMENT assembly contract at BUILD time");

// The prologue is EXACTLY `#version 450\n` (13 bytes) and it is ONE directive: the only text the complete
// form of this plugin contributes to a prologue.
static_assert(CountVersionDirectives(KVTPageTableRasterVersionLine) == 1u
		&& FirstLineOf(KVTPageTableRasterVersionLine) == std::string_view{ "#version 450" }
		&& KVTPageTableRasterVersionLine.size() == 13u,
	"B5: the raster program's `Preamble` must stay '#version 450\\n' — glslang accepts the directive only "
	"as the first token, and this is the ONE place this plugin spells it");

// Neither embedded literal carries a directive: the kernel and the snippet are BODIES by definition, and a
// `#version` inside one would be a directive in the middle of the consumer's stage.
static_assert(CountVersionDirectives(KVTPageTableRasterGlsl) == 0u
		&& CountVersionDirectives(KVirtualTextureSampleGlsl) == 0u,
	"B5: neither the raster kernel nor the sampling snippet carries a `#version` — the directive belongs to "
	"the consumer (`VirtualTextureModule.cpp`) or to the `Preamble` part of the complete desc");

// The two marker counts and the three part counts, proven at build time: `MakeMarkedProgramParts` is
// `2 * N + 1` parts by construction and `JoinProgramParts` sizes its result as the SUM of its inputs, so
// these numbers are arithmetic, not opinions.
static_assert(CountShaderBlockMarkers(KVTPageTableRasterGlsl) == 2u
		&& CountVTUboBlockMarkers(KVTPageTableRasterGlsl) == 2u,
	"B5: the raster kernel carries EXACTLY two block markers (the update list, then the push range)");
static_assert(CountShaderBlockMarkers(KVirtualTextureSampleGlsl) == 1u
		&& CountVTUboBlockMarkers(KVirtualTextureSampleGlsl) == 1u,
	"B5: the sampling snippet carries EXACTLY one block marker (the feedback ring)");
static_assert(KVTPageTableRasterKernelParts.size() == 5u
		&& KVTPageTableRasterProgramParts.size() == 6u
		&& KVirtualTextureSampleFragmentParts.size() == 3u,
	"B5: the three part tables are [head][BLOCK][slice][BLOCK][tail] (5), that table behind one `Preamble` "
	"(6), and [head][BLOCK][tail] (3) for the snippet");

// The declarations are `BlockDeclaration` parts at their positions, and NONE of them carries a slot token:
// every `.block` of this plugin bakes a LITERAL `binding` into its generated text (the SSBO spells
// `binding = 12`, the push constant has no binding at all), so the assembler emits no `#undef` / `#define`
// pair and the assembled length is exactly the parts' byte sum.
static_assert(KVTPageTableRasterKernelParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KVTPageTableRasterKernelParts[1].Text == std::string_view{ KVTUpdateListBlockGlsl }
		&& KVTPageTableRasterKernelParts[1].Binding.empty()
		&& KVTPageTableRasterKernelParts[1].BindingMacro.empty()
		&& KVTPageTableRasterKernelParts[3].Type == EShaderProgramPartType::BlockDeclaration
		&& KVTPageTableRasterKernelParts[3].Text == std::string_view{ KVTRasterPushBlockGlsl }
		&& KVTPageTableRasterKernelParts[3].Binding.empty(),
	"B5: part 1 IS the generated `VTUpdateList` declaration and part 3 the generated `VTPageTableRasterPush` "
	"one, both with NO token — the marker POSITION is the whole answer to 'where does the block go'");
static_assert(KVirtualTextureSampleFragmentParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KVirtualTextureSampleFragmentParts[1].Text == std::string_view{ KVTFeedbackRingBlockGlsl }
		&& KVirtualTextureSampleFragmentParts[1].Binding.empty(),
	"B5: the snippet's part 1 IS the generated `VTFeedbackRing` declaration, with no token");

// The Preamble is the FIRST part of the complete desc and it is nothing but the directive: the pre-F2 path
// had the banner in the CALLER's string, where a second one could be prepended by anybody.
static_assert(KVTPageTableRasterProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KVTPageTableRasterProgramParts[0].Text == KVTPageTableRasterVersionLine
		&& KVTPageTableRasterProgramParts[1].Type == EShaderProgramPartType::SourceText,
	"B5: the complete raster program is [Preamble '#version 450\\n'][kernel head]... — the directive has a "
	"TYPE now, not a string prefix");

// The two forms reject EACH OTHER's descs, which is what makes a mis-called entry point a NAMED failure and
// never a silently different assembly. A fragment handed to the complete checker has no `Preamble`; a
// program handed to the fragment checker carries a directive.
static_assert(CheckShaderProgramDesc(KVirtualTextureSampleFragmentDesc).Violation
		== EShaderProgramAssemblyViolation::MissingPreamble,
	"B5: the sampling SNIPPET is not a program — the complete checker says `MissingPreamble`");
static_assert(CheckShaderFragmentDesc(KVTPageTableRasterProgramDesc).Violation
		== EShaderProgramAssemblyViolation::VersionInFragment,
	"B5: the raster PROGRAM is not a fragment — the fragment checker names the `#version` it carries");

// ── The two custom inputs of block B/C: a CALLER's own kernel / snippet ──────────────────────────────
//
// The production entries take the text as a parameter, so "the splice works for the embedded literal only"
// would be a silent regression. These literals carry the same markers and are split here at the SAME
// positions the splice consumes them, so the expected output of each case is arithmetic rather than a
// captured dump. `KCustom*Middle`/`Tail` start with the `\n` the marker line left in the next slice.

/// @brief A caller's own raster kernel: head, marker, body, marker, tail.
inline constexpr std::string_view KCustomRasterKernelGlsl =
	"// a caller's own kernel head\n"
	"//@MAHO_UBO_BLOCK@\n"
	"layout(local_size_x = 32) in;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"void main() {}\n";

/// @brief The three non-block slices of `KCustomRasterKernelGlsl`, in output order.
inline constexpr std::string_view KCustomRasterHead   = "// a caller's own kernel head\n";
inline constexpr std::string_view KCustomRasterMiddle = "\nlayout(local_size_x = 32) in;\n";
inline constexpr std::string_view KCustomRasterTail   = "\nvoid main() {}\n";

/// @brief A caller's own sampling snippet: head, marker, tail.
inline constexpr std::string_view KCustomSampleSnippetGlsl =
	"// a caller's own snippet: the ring at its marker\n"
	"//@MAHO_UBO_BLOCK@\n"
	"uint VTSampleCustomRequestCount() { return uFeedback[0]; }\n";

/// @brief The two non-block slices of `KCustomSampleSnippetGlsl`, in output order.
inline constexpr std::string_view KCustomSampleHead =
	"// a caller's own snippet: the ring at its marker\n";
inline constexpr std::string_view KCustomSampleTail =
	"\nuint VTSampleCustomRequestCount() { return uFeedback[0]; }\n";

namespace Detail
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

/// @brief The number of BYTES `Parts` contributes to an assembly (the pre-`#undef`/`#define` sum).
///
/// Equal to the assembled length only when the assembler emitted no macro line -- i.e. when no block part
/// of this plugin carried a `Binding`. That equality IS the assertion, so it is measured, never assumed.
[[nodiscard]] inline std::size_t SumOfPartBytes(std::span<const FShaderProgramPart> Parts)
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief Two part tables element by element: type, TEXT IDENTITY, binding token and macro name.
///
/// IDENTITY (pointer + size), not equality: a `BlockDeclaration` must be the very generated literal, and a
/// slice must be the very substring of the very `.glsl` — a copy is a different fact even when it reads the
/// same, exactly as `CheckShaderProgramPartIdentity` treats it.
[[nodiscard]] inline bool SameParts(std::span<const FShaderProgramPart> Left,
	std::span<const FShaderProgramPart> Right)
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0u; Index < Left.size(); ++Index)
	{
		const FShaderProgramPart& A = Left[Index];
		const FShaderProgramPart& B = Right[Index];
		if (A.Type != B.Type || A.Text.data() != B.Text.data() || A.Text.size() != B.Text.size()
			|| A.Binding.data() != B.Binding.data() || A.Binding.size() != B.Binding.size()
			|| A.BindingMacro.data() != B.BindingMacro.data()
			|| A.BindingMacro.size() != B.BindingMacro.size())
		{
			return false;
		}
	}
	return true;
}

/// @brief The form-INDEPENDENT reconciliation of ONE assembly point: the desc bytes vs its retained oracle.
///
/// `Prefix` names the point (`"B5.B4 VirtualTexture.PageTableRaster.Splice"`) so a failure is a diagnosis
/// and not "some VT shader". The facts graded here hold for BOTH forms:
///   1. the result is non-empty (the byte / digest facts would also hold for two empty strings);
///   2. the digest is FED (a reconciliation of two empty strings would also "agree");
///   3. the two paths produce the same LENGTH;
///   4. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-F2 splice;
///   5. HARD: the same SHA-256 digest — printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   6. ZERO leftover `//@MAHO_UBO_BLOCK@` markers: every declaration really landed, and none reached
///      glslang as a comment where it is required.
///
/// The prologue / `#version` facts are NOT here: they are the ONE thing the two forms disagree about, so
/// they live in `ExpectCompleteShape` / `ExpectFragmentShape` instead of behind a flag (a flag would let a
/// caller grade a fragment as a program).
inline void ExpectReconciled(std::string_view Prefix, std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B5] %.*s: assembled %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the assembled text is not empty (the byte facts would hold for \"\")")
			.c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven text is fed (non-zero)").c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-F2 path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven text is BYTE-IDENTICAL to the pre-F2 text").c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
}

/// @brief The prologue facts of a COMPLETE program: one directive, at byte 0, and the parts' own `#define`s.
inline void ExpectCompleteShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with(KVTPageTableRasterVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, "#define KVT_TABLE_WORDS") == 1u,
		(std::string(Prefix) + ": the kernel's own `#ifndef KVT_TABLE_WORDS` default is the only variant "
							   "define — the assembler added no caller header").c_str());
}

/// @brief The prologue facts of a FRAGMENT: NO directive at all, which is what a consumer can rely on.
inline void ExpectFragmentShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(!Assembled.starts_with("#version"),
		(std::string(Prefix) + ": a fragment never starts with '#version'").c_str());
	Expect(CountVersionDirectives(Assembled) == 0u,
		(std::string(Prefix) + ": ZERO '#version' directives — the definition of a fragment").c_str());
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The descs really describe the two snippets (ids, stages, part counts, positions, no tokens)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5DescriptionShape()
{
	// A1 / A2: stable ids and the stage each text becomes (a fragment compiles as nothing by itself, so its
	// `Stage` names the program whose bytes it enters; the value has to be stable for F3's key).
	Expect(KVTPageTableRasterProgramDesc.Id == "VirtualTexture.PageTableRaster",
		"B5.A1: the raster program's id is the stable name the pipeline's DebugName family uses");
	Expect(KVirtualTextureSampleFragmentDesc.Id == "VirtualTexture.SampleSnippet",
		"B5.A2: the sampling fragment's id is its own stable name (`VirtualTexture.SampleSnippet`)");

	// A3 / A4: the stage, and the reserved field left EMPTY (a non-empty `Defines` is refused by the
	// contract, so a desc that set one could not assemble at all).
	Expect(KVTPageTableRasterProgramDesc.Stage == EShaderStageType::Compute
			&& KVirtualTextureSampleFragmentDesc.Stage == EShaderStageType::Compute,
		"B5.A3: both descs are Compute — the stage the compiler call passes, never inferred from the Id");
	Expect(KVTPageTableRasterProgramDesc.Defines.empty()
			&& KVirtualTextureSampleFragmentDesc.Defines.empty(),
		"B5.A4: neither desc fills `Defines` — the field is reserved and refused, never ignored");

	// A5 / A6: the desc's parts ARE the static table (no copy, no second truth source), for both forms.
	Expect(KVTPageTableRasterProgramDesc.Parts.data() == KVTPageTableRasterProgramParts.data()
			&& KVTPageTableRasterProgramDesc.Parts.size() == KVTPageTableRasterProgramParts.size(),
		"B5.A5: the raster desc's `Parts` view IS the static six-part table");
	Expect(KVirtualTextureSampleFragmentDesc.Parts.data() == KVirtualTextureSampleFragmentParts.data()
			&& KVirtualTextureSampleFragmentDesc.Parts.size()
				== KVirtualTextureSampleFragmentParts.size(),
		"B5.A6: the sampling desc's `Parts` view IS the static three-part table");

	// A7: the marker token has ONE owner. `KVTUboBlockMarker` is an ALIAS of the renderer's
	// `KShaderBlockMarker`, not a second spelling, so a marker the shared primitives do not recognise cannot
	// exist in this plugin.
	Expect(KVTUboBlockMarker == KShaderBlockMarker,
		"B5.A7: this plugin's marker name IS `Render/ShaderProgramDesc.h`'s `KShaderBlockMarker`");

	// A8 - A11: one Preamble in the program (at part 0), none in the fragment; one `#version` there and none
	// here; the block declarations of each; and NO slot token anywhere (a `.block` of this plugin bakes a
	// literal `binding`, so the assembler emits no macro line).
	std::size_t ProgramPreambles   = 0u;
	std::size_t ProgramPreambleAt  = KVTPageTableRasterProgramParts.size();
	std::size_t FragmentPreambles  = 0u;
	std::size_t ProgramVersions    = 0u;
	std::size_t FragmentVersions   = 0u;
	std::size_t ProgramBlocks      = 0u;
	std::size_t FragmentBlocks     = 0u;
	std::size_t BoundBlocks        = 0u;
	for (std::size_t Index = 0u; Index < KVTPageTableRasterProgramParts.size(); ++Index)
	{
		const FShaderProgramPart& Part = KVTPageTableRasterProgramParts[Index];
		if (Part.Type == EShaderProgramPartType::Preamble)
		{
			if (ProgramPreambles == 0u)
			{
				ProgramPreambleAt = Index;
			}
			++ProgramPreambles;
		}
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++ProgramBlocks;
			BoundBlocks += Part.Binding.empty() ? 0u : 1u;
		}
		ProgramVersions += CountVersionDirectives(Part.Text);
	}
	for (const FShaderProgramPart& Part : KVirtualTextureSampleFragmentParts)
	{
		FragmentPreambles += (Part.Type == EShaderProgramPartType::Preamble) ? 1u : 0u;
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++FragmentBlocks;
			BoundBlocks += Part.Binding.empty() ? 0u : 1u;
		}
		FragmentVersions += CountVersionDirectives(Part.Text);
	}
	Expect(ProgramPreambles == 1u && ProgramPreambleAt == 0u,
		"B5.A8: the raster program has exactly ONE Preamble and it is part 0");
	Expect(FragmentPreambles == 0u,
		"B5.A9: the sampling fragment has NO Preamble — that type IS the directive's owner");
	Expect(ProgramVersions == 1u && FragmentVersions == 0u,
		"B5.A10: one '#version' across the program's parts and ZERO across the fragment's");
	Expect(ProgramBlocks == 2u && FragmentBlocks == 1u,
		"B5.A11: the program carries the kernel's two block declarations, the fragment the ring's one");
	Expect(BoundBlocks == 0u,
		"B5.A12: no block part of this plugin carries a slot token — every `.block` bakes a LITERAL binding, "
		"so the assembler emits no `#undef` / `#define` pair (and the length is the parts' sum)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The page-table raster kernel: the static entry (complete) AND the dynamic entry (splice) vs the oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5RasterReconciliation()
{
	// The pre-F2 COMPLETE source of this kernel is the module's own composition: the `#version` banner it
	// prefixes, then the `find` / `replace` splice. It is built here from the retained legacy splice, so the
	// oracle contains no line of the desc path.
	const std::string LegacySplice = SpliceVTPageTableRasterBlocksLegacy(KVTPageTableRasterGlsl);
	const std::string LegacySource = std::string(KVTPageTableRasterVersionLine) + LegacySplice;

	// B1 / B2: the STATIC entry — the `constexpr` desc through `AssembleShaderProgram`.
	const std::string FromDesc = BuildVTPageTableRasterSource();
	Detail::ExpectReconciled("B5.B1 VirtualTexture.PageTableRaster", FromDesc, LegacySource);
	Detail::ExpectCompleteShape("B5.B1 VirtualTexture.PageTableRaster", FromDesc);
	Expect(AssembleShaderProgram(KVTPageTableRasterProgramDesc) == FromDesc,
		"B5.B2: `BuildVTPageTableRasterSource` IS `AssembleShaderProgram(desc)` — one entry point, no "
		"second assembly");
	Expect(FromDesc == std::string(KVTPageTableRasterVersionLine) + LegacySplice,
		"B5.B3: the complete desc assembly IS the `#version` banner followed by the pre-F2 splice — the "
		"`Preamble` part and the module's prefix are the same 13 bytes");
	Expect(FromDesc.size() == Detail::SumOfPartBytes(KVTPageTableRasterProgramDesc.Parts),
		"B5.B4: the assembled length IS the parts' byte sum — the assembler added no macro line, i.e. no "
		"kernel block part was given a `Binding` by mistake");

	// B5 / B6: the DYNAMIC entry — the production splice the module calls. It must be prologue-free and
	// byte-identical to the oracle: this pair is the core of "the migration changed no shader text".
	const std::string FromSplice = SpliceVTPageTableRasterBlocks(KVTPageTableRasterGlsl);
	Detail::ExpectReconciled("B5.B5 VirtualTexture.PageTableRaster.Splice", FromSplice, LegacySplice);
	Detail::ExpectFragmentShape("B5.B5 VirtualTexture.PageTableRaster.Splice", FromSplice);
	Expect(FromSplice.size() == Detail::SumOfPartBytes(KVTPageTableRasterKernelParts),
		"B5.B6: the splice's length IS the kernel parts' byte sum — no `#undef` / `#define` line either");
	Expect(FromSplice == LegacySplice,
		"B5.B7: HARD: the production splice is byte-identical to the pre-F2 splice of the same literal");

	// B8 / B9: the DEFAULT argument is the canonical literal, and an explicit argument is the same call. A
	// migration that special-cased one of them would be two paths; there is exactly one.
	Expect(SpliceVTPageTableRasterBlocks() == FromSplice,
		"B5.B8: the default argument (the embedded kernel) goes through the SAME assembler call as an "
		"explicit `KVTPageTableRasterGlsl` — no `Kernel.data()` special case exists");
	Expect(!FromSplice.empty() && FromSplice.find(KVTUpdateListBlockGlsl) != std::string::npos
			&& FromSplice.find(KVTRasterPushBlockGlsl) != std::string::npos,
		"B5.B9: both generated declarations really landed in the spliced kernel");

	// B10: a BLOCK ORDER that is the table's, not a search result: the update list precedes the push range in
	// the output because the table says so (and the two markers are in that order in the `.glsl`).
	Expect(FromSplice.find(KVTUpdateListBlockGlsl) < FromSplice.find(KVTRasterPushBlockGlsl),
		"B5.B10: the update-list declaration precedes the push-constant range — the marker order is the block "
		"order, and the table is the order");

	// B11 / B12: a caller's OWN kernel goes through the same assembler, and it is still byte-identical to the
	// pre-F2 splice: the entry point is generic, not a handler for one hard-coded literal.
	Detail::ExpectReconciled("B5.B11 VirtualTexture.PageTableRaster.Splice(custom)",
		SpliceVTPageTableRasterBlocks(KCustomRasterKernelGlsl),
		SpliceVTPageTableRasterBlocksLegacy(KCustomRasterKernelGlsl));
	Expect(SpliceVTPageTableRasterBlocks(KCustomRasterKernelGlsl)
			== std::string(KCustomRasterHead) + KVTUpdateListBlockGlsl + std::string(KCustomRasterMiddle)
				+ KVTRasterPushBlockGlsl + std::string(KCustomRasterTail),
		"B5.B12: the custom kernel's two declarations land at ITS marker positions, byte for byte — the "
		"splice is a traversal of the caller's text, not of the embedded literal");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The published sampling snippet: the static entry (fragment) AND the dynamic entry vs the oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5SampleReconciliation()
{
	const std::string Legacy = SpliceVTSampleBlocksLegacy(KVirtualTextureSampleGlsl);

	// C1 / C2: the STATIC entry — the `constexpr` FRAGMENT desc through `AssembleShaderFragment`. No
	// `#version` anywhere, which is the property a consumer (`Samples/RHIDemo`, a material stage) relies on.
	const std::string FromDesc = BuildVTSampleSnippet();
	Detail::ExpectReconciled("B5.C1 VirtualTexture.SampleSnippet", FromDesc, Legacy);
	Detail::ExpectFragmentShape("B5.C1 VirtualTexture.SampleSnippet", FromDesc);
	Expect(AssembleShaderFragment(KVirtualTextureSampleFragmentDesc) == FromDesc,
		"B5.C2: `BuildVTSampleSnippet` IS `AssembleShaderFragment(desc)` — the fragment counterpart of B5.B2");
	Expect(FromDesc.size() == Detail::SumOfPartBytes(KVirtualTextureSampleFragmentDesc.Parts),
		"B5.C3: the assembled length IS the parts' byte sum — the assembler added no macro line");

	// C4: the DYNAMIC entry — the production splice every consumer calls, byte-identical to the oracle.
	const std::string FromSplice = SpliceVTSampleBlocks(KVirtualTextureSampleGlsl);
	Detail::ExpectReconciled("B5.C4 VirtualTexture.SampleSnippet.Splice", FromSplice, Legacy);
	Detail::ExpectFragmentShape("B5.C4 VirtualTexture.SampleSnippet.Splice", FromSplice);
	Expect(SpliceVTSampleBlocks() == FromSplice,
		"B5.C5: the default argument is the canonical snippet, through the SAME assembler call");

	// C6 / C7: the ring is declared ONCE and ABOVE every sampling entry point — which is what makes
	// `uFeedback` visible to all of them, and the reason the marker's position is preserved exactly.
	Expect(Detail::CountOccurrencesOf(FromSplice, "buffer VTFeedbackRing") == 1u,
		"B5.C6: exactly ONE `VTFeedbackRing` declaration in the assembled snippet");
	Expect(FromSplice.find(KVTFeedbackRingBlockGlsl) < FromSplice.find("VTSampleVirtualTexture"),
		"B5.C7: the declaration precedes the sampling entry points — the marker's position, preserved");

	// C8 / C9: a caller's OWN snippet: the same assembler, the same bytes as the pre-F2 splice.
	Detail::ExpectReconciled("B5.C8 VirtualTexture.SampleSnippet.Splice(custom)",
		SpliceVTSampleBlocks(KCustomSampleSnippetGlsl),
		SpliceVTSampleBlocksLegacy(KCustomSampleSnippetGlsl));
	Expect(SpliceVTSampleBlocks(KCustomSampleSnippetGlsl)
			== std::string(KCustomSampleHead) + KVTFeedbackRingBlockGlsl
				+ std::string(KCustomSampleTail),
		"B5.C9: a custom snippet's ring lands at ITS marker position, byte for byte");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The compile-time and run-time conversions produce the SAME part list (one idea, two entry points)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `MakeMarkedProgramParts` (compile time, for an embedded literal) and `AppendMarkedProgramParts` (run time,
// for a caller's text) are two entry points of ONE idea. If they disagreed, the static and the dynamic
// assembly of the same literal would differ while both reconciled against the oracle — so they are compared
// directly, element by element, INCLUDING the identity of every slice.

inline void TestB5StaticDynamicAgreement()
{
	std::vector<FShaderProgramPart> KernelParts;
	AppendMarkedProgramParts(KernelParts, KVTPageTableRasterGlsl, KVTPageTableRasterBlockParts);
	Expect(Detail::SameParts(KernelParts, KVTPageTableRasterKernelParts),
		"B5.D1: `AppendMarkedProgramParts` reproduces `KVTPageTableRasterKernelParts` element for element — "
		"same types, same TEXT views, same (empty) binding tokens");

	std::vector<FShaderProgramPart> SnippetParts;
	AppendMarkedProgramParts(SnippetParts, KVirtualTextureSampleGlsl, KVirtualTextureSampleBlockParts);
	Expect(Detail::SameParts(SnippetParts, KVirtualTextureSampleFragmentParts),
		"B5.D2: ... and it reproduces `KVirtualTextureSampleFragmentParts` the same way");

	// D3: the run-time list assembles to the pre-F2 splice's bytes, which is the property a caller of the
	// dynamic entry actually depends on.
	Expect(AssembleShaderFragment(FShaderProgramDesc{ "VirtualTexture.PageTableRaster.Splice",
			  EShaderStageType::Compute, KernelParts })
			== SpliceVTPageTableRasterBlocksLegacy(KVTPageTableRasterGlsl),
		"B5.D3: the run-time part list assembles to the pre-F2 splice's bytes — one assembler, one result");

	// D4: the complete form and the splice differ by EXACTLY the prologue, no more and no less. That is the
	// whole content of "the two production entries are fragments, the desc is a program".
	{
		const std::string Complete = BuildVTPageTableRasterSource();
		const std::string Splice   = SpliceVTPageTableRasterBlocks(KVTPageTableRasterGlsl);
		Expect(Complete.size() == Splice.size() + KVTPageTableRasterVersionLine.size()
				&& Complete.starts_with(KVTPageTableRasterVersionLine)
				&& std::string_view{ Complete }.substr(KVTPageTableRasterVersionLine.size())
					== std::string_view{ Splice },
			"B5.D4: the complete program IS its `Preamble` followed by the splice — the only difference "
			"between the two forms of this kernel is the 13-byte header");
	}

	// D5: the snippet's two forms are the same by definition (a fragment has no prologue to add), and both are
	// the oracle's bytes. Asserted explicitly so a `BuildVTSampleSnippet` that ever prefixed a header would
	// fail HERE rather than in a consumer's stage.
	Expect(BuildVTSampleSnippet() == SpliceVTSampleBlocks(KVirtualTextureSampleGlsl)
			&& BuildVTSampleSnippet() == SpliceVTSampleBlocksLegacy(KVirtualTextureSampleGlsl),
		"B5.D5: the snippet's desc assembly, its splice and the pre-F2 splice are the same bytes");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The contract itself: the two forms refuse each other's text, and every verdict is NAMED
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The migration's safety argument is not "we always call the right entry point" — it is "the wrong entry
// point is a named FATAL". These cases are the independent evidence, on the plugin's OWN descs.

inline void TestB5FormContract()
{
	// E1 / E2: the two named verdicts (the `static_assert`s above prove the same facts at build time; this is
	// the run-time half, so the diagnosis is visible in the log when one of them regresses).
	Expect(CheckShaderProgramDesc(KVirtualTextureSampleFragmentDesc).Violation
			== EShaderProgramAssemblyViolation::MissingPreamble,
		"B5.E1: the snippet handed to the COMPLETE checker is `MissingPreamble`, by name");
	Expect(CheckShaderFragmentDesc(KVTPageTableRasterProgramDesc).Violation
			== EShaderProgramAssemblyViolation::VersionInFragment
			&& CheckShaderFragmentDesc(KVTPageTableRasterProgramDesc).Offender == 0u,
		"B5.E2: the program handed to the FRAGMENT checker is `VersionInFragment` at part 0 — the `Preamble` "
		"that owns the directive");

	// E3: the flag is what states the form, and the kernel's head cannot be promoted to a `Preamble`: doing so
	// is refused by name, which is the proof that `KVTPageTableRasterKernelParts`'s `false` is deliberate and
	// not a default that happened to compile.
	{
		const auto Promoted = Maho::MakeMarkedProgramParts(KVTPageTableRasterGlsl,
			KVTPageTableRasterBlockParts, /*bFirstSliceIsPreamble=*/true);
		const FShaderProgramDesc PromotedDesc{ "VirtualTexture.PageTableRaster.Promoted",
			EShaderStageType::Compute, Promoted };
		Expect(CheckShaderProgramDesc(PromotedDesc).Violation
				== EShaderProgramAssemblyViolation::MissingVersionDirective,
			"B5.E3: promoting the kernel's comment head to a `Preamble` is `MissingVersionDirective` — the "
			"reason `KVTPageTableRasterKernelParts` is not built with that flag");
	}

	// E4: an ad-hoc desc over the snippet's part table is a legal FRAGMENT — the form the production splice
	// assembles — so the entry point the two production functions call is the one the text belongs to.
	Expect(CheckShaderFragmentDesc(FShaderProgramDesc{ "VirtualTexture.SampleSnippet.Model",
			  EShaderStageType::Compute, KVirtualTextureSampleFragmentParts })
			.IsLegal(),
		"B5.E4: the snippet's part table is a legal FRAGMENT desc — the form `SpliceVTSampleBlocks` assembles");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B5 / F2 VirtualTexture assembly suite (pure CPU: no device, no plugin, no window).
inline void RunB5VirtualTextureAssemblyTests()
{
	TestB5DescriptionShape();
	TestB5RasterReconciliation();
	TestB5SampleReconciliation();
	TestB5StaticDynamicAgreement();
	TestB5FormContract();
}

} // namespace MahoSandboxB5VT