/// @file
/// @brief ACCEPTANCE SUITE for **F2 on the `Material` plugin's two fallback stages** -- the shipped
///        checkerboard vertex / fragment pair that draws while a real material is still compiling
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header
///
///   1. It is the ONLY test header of this migration. `Samples/Sandbox/Private/Main.cpp` includes it AFTER
///      the `Expect(bool, const char*)` primitive is declared and calls `RunB5MaterialFallbackAssemblyTests()`
///      once. Nothing else is edited here -- no shared test file, no `Main.cpp`, no `.glsl`, no `.block`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the fallback text this plugin compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: each of the two stages has a retained `...Legacy()` builder holding the
///      PRE-F2 `SpliceBlockMarkers` code verbatim (marked `DIAGNOSTIC-ONLY` in the plugin). Each pair is
///      compared by LENGTH, by BYTES and by SHA-256, so a byte of drift -- in a slice, in a declaration's
///      position, or in the `'\n'` the old splice pushed after every declaration -- fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Both stages used to be `std::string`s assembled at RUN time:
///
///     Source = Kernel;                                   // the embedded `.glsl`, `#version 460` at byte 0
///     Source.find("//@MAHO_UBO_BLOCK@");                   // ... per declaration ...
///     Source.replace(At, MarkerSize, BlockGlsl);          // the declaration takes the marker's position
///     Source.push_back('\n');                            // ... plus ONE byte of its own
///
/// They are `constexpr FShaderProgramDesc`s in `Plugins/Rendering/MaterialCompiler/Private/MaterialFallbackShaders.h`
/// now -- `[Preamble][FRAME BLOCK][\n][between][PUSH BLOCK][\n][tail]` (7 parts) and
/// `[Preamble][FRAME BLOCK][\n][tail]` (4 parts) -- assembled by `AssembleShaderProgram`, the renderer's ONE
/// assembler. (M3 / F6.3 moved that header, with the two `.glsl` files, out of the Runtime plugin, because
/// `Material.dll` must contain no GLSL text at all. It is reached by RELATIVE path, exactly like
/// `ShaderProgramCacheCore.h` in `M1_ShaderFunnelTests.h`: a `TYPE Runtime` target must never name
/// `MaterialCompiler.Interfaces`. The generated-header include path and the generation order belong to
/// `Samples/Sandbox/CMakeLists.txt`, which adds the build-side directory and
/// `add_dependencies(MahoSandbox MaterialCompiler)`.) Two properties have to hold for the swap to be a
/// no-op, and each is graded below:
///   * the BYTES are identical (A1, A2: length + byte equality + SHA-256 + the directive / marker counts);
///   * the desc says what the old code did (B1..B9: the part counts and types, the two declarations at their
///     marker positions, the pushed terminator after each one, the ONE `#version 460`, the stages, the Ids,
///     and the exact byte accounting of the splice).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this migration adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are compared
/// as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/Rendering/MaterialCompiler/Private/MaterialFallbackShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

namespace MahoSandboxB5MaterialFallback
{

/// The plugin's assembly namespace, aliased so the assertions below read as the plugin's own vocabulary
/// instead of a wall of `Maho::`. An alias, not a `using namespace`: this header is included into
/// `Main.cpp`'s TU and must not import anything into it.
namespace Fallback = Maho::MaterialFallbackShaders;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. Both fallback descs are `inline constexpr` (every part is an
// embedded literal, a generated declaration or a one-byte terminator), so this suite proves each one legal
// at build time independently of the plugin header that declares it.

static_assert(CheckShaderProgramDesc(Fallback::KFallbackVertexProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(Fallback::KFallbackFragmentProgramDesc).IsLegal(),
	"B5: both fallback stages must satisfy the assembly contract at BUILD time");
static_assert(Fallback::KFallbackVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& Fallback::KFallbackFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"B5: `Stage` is the stage `CompileGlslStageToSpirvWithDiagnostics` compiles the bytes as -- the two "
	"fallback stages are a VERTEX and a FRAGMENT, and the field is never inferred from `Id`");
static_assert(Fallback::KFallbackVertexProgramParts.size() == 7u
		&& Fallback::KFallbackFragmentProgramParts.size() == 4u,
	"B5: the vertex stage is SEVEN parts ([Preamble][FRAME BLOCK][\\n][between][PUSH BLOCK][\\n][tail]) and "
	"the fragment stage FOUR ([Preamble][FRAME BLOCK][\\n][tail]): the legacy splice's marker+`'\\n'` per "
	"declaration, expressed as parts");
static_assert(Fallback::KFallbackVertexProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& Fallback::KFallbackFragmentProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(Fallback::KFallbackVertexProgramParts[0u].Text) == "#version 460"
		&& FirstLineOf(Fallback::KFallbackFragmentProgramParts[0u].Text) == "#version 460",
	"B5: part 0 of each stage IS the `Preamble`, and its FIRST line is `#version 460` -- glslang accepts the "
	"directive only as the first token of the stage");
static_assert(CountVersionDirectives(Fallback::KFallbackVertexProgramParts[0u].Text) == 1u
		&& CountVersionDirectives(Fallback::KFallbackFragmentProgramParts[0u].Text) == 1u,
	"B5: each `Preamble` carries exactly ONE directive");
static_assert(Fallback::KFallbackVertexBlockParts.size() == 2u
		&& Fallback::KFallbackFragmentBlockParts.size() == 1u,
	"B5: the vertex stage declares TWO blocks (UBO 0, then the per-draw push range); the fragment stage ONE "
	"(the UBO 0 it shares with the vertex stage)");
static_assert(Fallback::KFallbackVertexProgramParts[2u].Text == Fallback::KFallbackFrameTerminator
		&& Fallback::KFallbackVertexProgramParts[5u].Text == Fallback::KFallbackPushTerminator
		&& Fallback::KFallbackFragmentProgramParts[2u].Text == Fallback::KFallbackFrameTerminator,
	"B5: every declaration is followed by ITS terminator -- the ONE byte `Source.push_back('\\n')` pushed, "
	"which the migration must reproduce or the assembled stage is one byte shorter per marker");
static_assert(Fallback::KFallbackVertexProgramParts[3u].Text == std::string_view("\n"),
	"B5: the vertex stage's two markers are on ADJACENT lines (`...time.\\n//@MAHO_UBO_BLOCK@\\n"
	"//@MAHO_UBO_BLOCK@\\nlayout(...)`), so the slice between them is exactly one line feed -- which is why "
	"the assembled stage reads `}\\n\\n\\n` after the FRAME declaration");

namespace B5MaterialFallbackDetail
{

/// @brief How many times `Needle` occurs in `Haystack` (an empty needle counts zero times).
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

/// @brief The text after `Literal`'s LAST `//@MAHO_UBO_BLOCK@` (the whole literal when it has none).
///
/// A fallback stage ends with the text that follows its last declaration, so this is the suffix the
/// assembled program has to end with -- the witness that the tail was appended LAST and exactly once.
[[nodiscard]] inline std::string_view TailAfterLastMarker(std::string_view Literal)
{
	const std::size_t At = Literal.rfind(KShaderBlockMarker);
	if (At == std::string_view::npos)
	{
		return Literal;
	}
	return Literal.substr(At + KShaderBlockMarker.size());
}

/// @brief `Literal`'s byte count with every marker replaced by `BlockBytes + 1` -- the legacy splice's size.
///
/// This is the arithmetic the pre-F2 `SpliceBlockMarkers` performed (`Source.append(Block)` +
/// `Source.push_back('\n')` per marker, the surrounding text untouched), so a desc that lost a terminator,
/// landed a declaration twice or consumed a byte of the `.glsl` fails here even before the byte comparison.
[[nodiscard]] inline std::size_t ExpectedSplicedBytes(std::string_view Literal,
	std::span<const std::string_view> Blocks)
{
	std::size_t Total = Literal.size() - Blocks.size() * KShaderBlockMarker.size();
	for (const std::string_view Block : Blocks)
	{
		Total += Block.size() + 1u;
	}
	return Total;
}

/// @brief The facts EVERY assembled fallback source must satisfy, whatever produced it.
///
/// They are the ones a byte-level regression cannot survive:
///   1. the digest is FED (a reconciliation of two empty strings would also "agree");
///   2. the source is non-empty;
///   3. the same LENGTH as the oracle;
///   4. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   5. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   6. `#version 460` at byte 0, and exactly ONE directive (the fallback stages are COMPLETE programs, not
///      fragments: 1, never 0);
///   7. ZERO leftover `//@MAHO_UBO_BLOCK@` markers -- every declaration really landed, and none reached
///      glslang as a comment;
///   8. ZERO `#undef GD_UBO_BINDING` lines: both `.block` files spell their slot LITERALLY (or declare a push
///      constant), so the `#undef` / `#define` shape of a BOUND block part would be a byte-level regression;
///   9. the text after the LAST marker appears ONCE, at the END -- the tail was appended exactly once and
///      nothing was appended after it.
inline void ExpectAssemblyFacts(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::string_view TrailingText)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B5] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the desc-driven source is not empty (facts 3-5 would hold for \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with("#version 460"),
		(std::string(Prefix) + ": the source starts with '#version 460' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' pair -- the fallback `.block`s bake their slot into "
			"their own declaration (a BOUND block part would change the bytes)").c_str());
	Expect(!TrailingText.empty() && Assembled.ends_with(TrailingText),
		(std::string(Prefix) + ": the stage's last section is at the END of the source").c_str());
	Expect(CountOccurrencesOf(Assembled, TrailingText) == 1u,
		(std::string(Prefix) + ": ... and it occurs exactly ONCE (the tail was appended exactly once)")
			.c_str());
}

/// @brief `ExpectAssemblyFacts` PLUS the desc-shape facts of ONE fallback stage.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::string_view TrailingText,
	std::size_t ExpectedBlockParts)
{
	Expect(!Desc.Id.empty() && Desc.Id.starts_with("Material."),
		(std::string(Prefix) + ": the desc carries a stable `Material.<Stage>` Id (diagnostics now, the F3 "
			"cache key's name later)").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(Assembled == AssembleShaderProgram(Desc),
		(std::string(Prefix) + ": the builder IS the assembler -- it hand-appends nothing").c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Prefix) + ": the desc fills no `Defines` -- the field is reserved and refused, never "
			"silently ignored").c_str());
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0u].Text.starts_with("#version 460"),
		(std::string(Prefix) + ": part 0 IS the `Preamble`, and it starts with '#version 460'").c_str());
	Expect(CountBlockParts(Desc) == ExpectedBlockParts,
		(std::string(Prefix) + ": the desc declares the expected number of blocks").c_str());

	// Every declaration of this plugin is a LITERAL-binding `.block`, so no block part may carry a token: one
	// that did would emit an `#undef` / `#define` pair and change the bytes.
	bool bEveryBlockIsLiteral = true;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			bEveryBlockIsLiteral = bEveryBlockIsLiteral && Part.Binding.empty()
				&& Part.BindingMacro.empty();
		}
	}
	Expect(bEveryBlockIsLiteral,
		(std::string(Prefix) + ": every `BlockDeclaration` carries an EMPTY Binding (the generated "
			"declaration names its own slot)").c_str());

	ExpectAssemblyFacts(Prefix, Assembled, Legacy, TrailingText);
}

} // namespace B5MaterialFallbackDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The two fallback stages -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB5MaterialFallbackStages()
{
	using B5MaterialFallbackDetail::TailAfterLastMarker;

	// A1: the vertex stage. TWO declarations (UBO 0, then the push range), each followed by the `'\n'` the
	// pre-F2 splice pushed -- the byte the assembled stage's blank lines are made of.
	const std::string_view VertexLiteral = Fallback::KMaterialFallbackVertexGlsl;
	const std::string VertexDesc   = Fallback::BuildFallbackVertexGlsl();
	const std::string VertexLegacy = Fallback::BuildFallbackVertexGlslLegacy();
	B5MaterialFallbackDetail::ExpectReconciled("B5.A1 Material.Fallback.Vertex",
		Fallback::KFallbackVertexProgramDesc, VertexDesc, VertexLegacy,
		TailAfterLastMarker(VertexLiteral), 2u);

	// A2: the fragment stage. ONE declaration -- the UBO 0 it shares with the vertex stage, so a fallback
	// frame and a real material frame read the same `uFrame` by construction.
	const std::string_view FragmentLiteral = Fallback::KMaterialFallbackFragmentGlsl;
	const std::string FragmentDesc   = Fallback::BuildFallbackFragmentGlsl();
	const std::string FragmentLegacy = Fallback::BuildFallbackFragmentGlslLegacy();
	B5MaterialFallbackDetail::ExpectReconciled("B5.A2 Material.Fallback.Fragment",
		Fallback::KFallbackFragmentProgramDesc, FragmentDesc, FragmentLegacy,
		TailAfterLastMarker(FragmentLiteral), 1u);

	// A3: the ORACLE itself keeps the splice's shape -- zero leftover markers on both paths, i.e. the two
	// builders really consumed every marker rather than one of them happening to agree.
	Expect(B5MaterialFallbackDetail::CountOccurrencesOf(VertexLegacy, KShaderBlockMarker) == 0u
			&& B5MaterialFallbackDetail::CountOccurrencesOf(FragmentLegacy, KShaderBlockMarker) == 0u,
		"B5.A3: both paths consumed EVERY marker (zero leftovers in the oracle too)");

	// A4/A5: the byte accounting of the splice, independently of the byte comparison: the literal, minus the
	// markers, plus each declaration, plus ONE pushed line feed per declaration.
	Expect(VertexDesc.size() == B5MaterialFallbackDetail::ExpectedSplicedBytes(
			VertexLiteral, Fallback::KFallbackVertexBlocks),
		"B5.A4: the vertex stage is the literal minus TWO markers plus TWO declarations plus TWO pushed "
		"line feeds -- the exact size the pre-F2 `SpliceBlockMarkers` produced");
	Expect(FragmentDesc.size() == B5MaterialFallbackDetail::ExpectedSplicedBytes(
			FragmentLiteral, Fallback::KFallbackFragmentBlocks),
		"B5.A5: the fragment stage is the literal minus ONE marker plus ONE declaration plus ONE pushed "
		"line feed");

	// A6: the TWO stages are different sources, and the UBO 0 declaration is the SAME generated text in both
	// -- one `.block`, one declaration, two stages: a material frame and a fallback frame agree on `uFrame`.
	Expect(VertexDesc != FragmentDesc,
		"B5.A6: the vertex and fragment fallback stages are different sources");
	const std::string_view FrameBlock = Fallback::KFallbackVertexBlocks[0u];
	Expect(B5MaterialFallbackDetail::CountOccurrencesOf(VertexDesc, FrameBlock) == 1u
			&& B5MaterialFallbackDetail::CountOccurrencesOf(FragmentDesc, FrameBlock) == 1u,
		"B5.A7: the SAME generated UBO 0 declaration lands in both stages, exactly once each");
	Expect(B5MaterialFallbackDetail::CountOccurrencesOf(VertexDesc, Fallback::KFallbackVertexBlocks[1u]) == 1u
			&& B5MaterialFallbackDetail::CountOccurrencesOf(
					FragmentDesc, Fallback::KFallbackVertexBlocks[1u]) == 0u,
		"B5.A8: the push-range declaration lands ONLY in the vertex stage (a fragment has no push constant)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The descs say what the old code did -- part order, terminators, declarations, slices, stages
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB5MaterialFallbackProgramShapes()
{
	// B1: the part list of the vertex stage, type by type: the declarations are at index 1 and 4 and each is
	// followed by its terminator -- a list index, never a search result.
	const std::array<EShaderProgramPartType, 7u> VertexTypes = { {
		EShaderProgramPartType::Preamble,
		EShaderProgramPartType::BlockDeclaration,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::BlockDeclaration,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::SourceText,
	} };
	bool bVertexOrder = Fallback::KFallbackVertexProgramParts.size() == VertexTypes.size();
	for (std::size_t Index = 0u; bVertexOrder && Index < VertexTypes.size(); ++Index)
	{
		bVertexOrder = Fallback::KFallbackVertexProgramParts[Index].Type == VertexTypes[Index];
	}
	Expect(bVertexOrder,
		"B5.B1: the vertex stage is [Preamble][FRAME BLOCK][\\n][between][PUSH BLOCK][\\n][tail]");

	// B2: the fragment stage's four parts.
	const std::array<EShaderProgramPartType, 4u> FragmentTypes = { {
		EShaderProgramPartType::Preamble,
		EShaderProgramPartType::BlockDeclaration,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::SourceText,
	} };
	bool bFragmentOrder = Fallback::KFallbackFragmentProgramParts.size() == FragmentTypes.size();
	for (std::size_t Index = 0u; bFragmentOrder && Index < FragmentTypes.size(); ++Index)
	{
		bFragmentOrder = Fallback::KFallbackFragmentProgramParts[Index].Type == FragmentTypes[Index];
	}
	Expect(bFragmentOrder, "B5.B2: the fragment stage is [Preamble][FRAME BLOCK][\\n][tail]");

	// B3: the declarations ARE the generated texts (identity, not just position).
	Expect(Fallback::KFallbackVertexProgramParts[1u].Text == Fallback::KFallbackVertexBlocks[0u]
			&& Fallback::KFallbackVertexProgramParts[4u].Text == Fallback::KFallbackVertexBlocks[1u]
			&& Fallback::KFallbackFragmentProgramParts[1u].Text == Fallback::KFallbackFragmentBlocks[0u],
		"B5.B3: each declaration part IS its generated `K<Prefix>BlockGlsl`, in file order");

	// B4: the terminators are ONE line feed each, and they are the byte the old splice pushed.
	Expect(Fallback::KFallbackVertexProgramParts[2u].Text == std::string_view("\n")
			&& Fallback::KFallbackVertexProgramParts[5u].Text == std::string_view("\n")
			&& Fallback::KFallbackFragmentProgramParts[2u].Text == std::string_view("\n"),
		"B5.B4: every declaration is followed by exactly ONE line feed -- `Source.push_back('\\n')`");

	// B5/B6: the two slices around the declarations are the `.glsl`'s own text: the preamble slice starts
	// the literal, each tail starts with the newline that ended the last marker line, and the slice between
	// the vertex stage's two adjacent markers is exactly that one newline.
	const std::string_view VertexLiteral   = Fallback::KMaterialFallbackVertexGlsl;
	const std::string_view FragmentLiteral = Fallback::KMaterialFallbackFragmentGlsl;
	Expect(VertexLiteral.starts_with(Fallback::KFallbackVertexProgramParts[0u].Text)
			&& FragmentLiteral.starts_with(Fallback::KFallbackFragmentProgramParts[0u].Text),
		"B5.B5: the `Preamble` slice IS the head of the embedded `.glsl` (`#version 460` at byte 0)");
	Expect(Fallback::KFallbackVertexProgramParts[6u].Text.starts_with("\n")
			&& VertexLiteral.ends_with(Fallback::KFallbackVertexProgramParts[6u].Text)
			&& Fallback::KFallbackFragmentProgramParts[3u].Text.starts_with("\n")
			&& FragmentLiteral.ends_with(Fallback::KFallbackFragmentProgramParts[3u].Text),
		"B5.B6: each tail IS the suffix of the embedded `.glsl`, and it starts with the newline that ended "
		"the last marker line (the marker was consumed, nothing else)");
	Expect(Fallback::KFallbackVertexProgramParts[3u].Text == std::string_view("\n"),
		"B5.B7: the slice between the vertex stage's two markers is exactly one line feed (the markers are "
		"on adjacent lines), which is why the assembled stage has a blank line per declaration");

	// B8: the pieces plus the consumed markers reconstruct each literal's SIZE exactly -- the proof that the
	// marker scan consumed the marker and no surrounding byte.
	std::size_t VertexSlices = Fallback::KFallbackVertexProgramParts[0u].Text.size()
		+ Fallback::KFallbackVertexProgramParts[3u].Text.size()
		+ Fallback::KFallbackVertexProgramParts[6u].Text.size();
	std::size_t FragmentSlices = Fallback::KFallbackFragmentProgramParts[0u].Text.size()
		+ Fallback::KFallbackFragmentProgramParts[3u].Text.size();
	Expect(VertexSlices + 2u * KShaderBlockMarker.size() == VertexLiteral.size()
			&& FragmentSlices + KShaderBlockMarker.size() == FragmentLiteral.size(),
		"B5.B8: each stage's non-declaration slices plus the consumed markers are exactly its `.glsl`");

	// B9: the two descs, their stages and their block counts, as one table -- a reviewer reads the plugin's
	// whole fallback surface in one place.
	const std::array<const FShaderProgramDesc*, 2u> Descs = { {
		&Fallback::KFallbackVertexProgramDesc,
		&Fallback::KFallbackFragmentProgramDesc,
	} };
	const std::array<std::size_t, 2u> ExpectedBlocks = { { 2u, 1u } };
	for (std::size_t Index = 0u; Index < Descs.size(); ++Index)
	{
		const FShaderProgramDesc& Desc = *Descs[Index];
		Expect(B5MaterialFallbackDetail::CountBlockParts(Desc) == ExpectedBlocks[Index],
			(std::string("B5.B9: desc #") + std::to_string(Index) + " declares "
				+ std::to_string(ExpectedBlocks[Index])
				+ " block part(s) -- the vertex stage TWO (UBO 0, then the push range), the fragment ONE")
				.c_str());
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B5 Material-fallback assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this migration's test file, so a reviewer can wire it without touching anyone else's suite.
inline void RunB5MaterialFallbackAssemblyTests()
{
	// A: the two fallback stages, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB5MaterialFallbackStages();
	// B: what the descs SAY -- part order, terminators, declarations, slices, and the exact byte accounting.
	TestB5MaterialFallbackProgramShapes();
}

} // namespace MahoSandboxB5MaterialFallback