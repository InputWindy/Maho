/// @file
/// @brief ACCEPTANCE SUITE for B4 / F2 -- the **Water** plugin's assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B4)
///
///   1. It is the ONLY test header of the Water batch. `Samples/Sandbox/Private/Main.cpp` includes it AFTER
///      the `Expect(bool, const char*)` primitive is declared and calls `RunB4WaterAssemblyTests()` once.
///      Nothing else is edited here -- no shared test file, no `Main.cpp`, no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this plugin compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: each of the plugin's SIX static stage variants (`BuildVertexGlsl` /
///      `BuildQuadTreeVertexGlsl` / the four `BuildFragmentGlsl` combinations) plus the two PUBLIC dynamic
///      entry points (`BuildWaterGlsl` with 0 and with 1 body block, and `BuildWaterUnderwaterGlsl`) has a
///      retained `...Legacy()` builder holding the PRE-F2 code verbatim (marked `DIAGNOSTIC-ONLY` in the
///      plugin). Each pair is compared by LENGTH, by BYTES and by SHA-256, so a byte of drift in a part, in
///      a block's position or in the `#define` shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every water source used to be a `std::string` built by an append sequence plus a marker splice:
///
///     Source += "#version 450\n";                       // the caller owned the prologue
///     Source += ExtraDefines;                           // ... and the variant defines
///     Source += KWaterGlsl;                             // ... and the shared snippet
///     Source += Body;                                   // ... and the body, markers inside it
///     WaterDetail::SubstituteBlockMarkers(Source, ...); // Source.find("//@MAHO_UBO_BLOCK@") per block
///
/// The plugin's six static stages are `constexpr` part tables in `Private/WaterShaders.h` now, and the two
/// public entry points build their list at run time and hand it to the SAME assembler. Two properties have
/// to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (A1..A6 for the static stages, B1..B4 for the dynamic paths: length + byte
///     equality + SHA-256 + the directive / marker / `#undef` counts);
///   * the desc says what the old code did (C1..C9: part counts, the nine block parts and their positions,
///     the four variant preambles, the stages, and the snippet's own three parts).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **2 vertex stages**: `Water.VertexStage` (7 parts, 2 declarations) and `Water.QuadTreeVertexStage`
///     (9 parts, 3 declarations);
///   - **4 fragment variants**: `Water.FragmentStage.{NoOptional,ShoreSdf,SkyCube,ShoreSdfSkyCube}`, 5 parts
///     each, ONE declaration apiece (the frame block, from the shared snippet);
///   - **9 `BlockDeclaration` parts across the six static descs** (2 + 3 + 4 x 1);
///   - **8 assembly points migrated** (6 stages + `BuildWaterGlsl` + `BuildWaterUnderwaterGlsl`) and **8
///     legacy oracles**;
///   - **1 public snippet** (`KWaterGlsl`, 3 parts, `[head][544 B FRAME BLOCK][tail]`).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/WorldFX/Water/Private/WaterShaders.h"
#include "../../../Plugins/WorldFX/Water/Public/Water/IWater.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace MahoSandboxB4
{

// The plugin's two namespaces, aliased so the assertions below read as the plugin's own vocabulary instead
// of a wall of `Maho::`. Aliases, not `using namespace`: this header is included into `Main.cpp`'s TU and
// must not import anything into it.
namespace WaterShaders = Maho::WaterShaders;
namespace WaterDetail  = Maho::WaterDetail;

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

// The plugin's public assembly names (the ones the Sandbox grades).
using Maho::BuildWaterGlsl;
using Maho::BuildWaterGlslLegacy;
using Maho::BuildWaterUnderwaterGlsl;
using Maho::BuildWaterUnderwaterGlslLegacy;
using Maho::KWaterGlsl;
using Maho::KWaterVersionLine;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. Every one of the six stage descs is `inline constexpr` (all
// of its parts are embedded literals or generated block texts), so the plugin's own header proves each one
// legal at build time -- and so does this suite, independently, which is what catches a desc that was
// quietly made runtime-only.

static_assert(CheckShaderProgramDesc(WaterShaders::KWaterVertexProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(WaterShaders::KWaterQuadTreeVertexProgramDesc).IsLegal(),
	"B4: the two vertex stages must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(WaterShaders::KWaterFragmentProgramDescs[0u]).IsLegal()
		&& CheckShaderProgramDesc(WaterShaders::KWaterFragmentProgramDescs[1u]).IsLegal()
		&& CheckShaderProgramDesc(WaterShaders::KWaterFragmentProgramDescs[2u]).IsLegal()
		&& CheckShaderProgramDesc(WaterShaders::KWaterFragmentProgramDescs[3u]).IsLegal(),
	"B4: the four optics variants must satisfy the assembly contract at BUILD time (the two variant defines "
	"live INSIDE the one `Preamble` part, so `#version` is still the first token)");

// The prologue is EXACTLY `#version 450\n` (13 bytes): the one text the pre-desc code spelled at three
// sites, now the text of the ONE `Preamble` part every water program starts with.
static_assert(KWaterVersionLine.size() == 13u && FirstLineOf(KWaterVersionLine) == "#version 450"
		&& CountVersionDirectives(KWaterVersionLine) == 1u,
	"B4: the preamble literal must stay '#version 450\\n' -- glslang accepts the directive only as the "
	"first token, and this is the ONE place it is spelled");

// The part counts this suite grades at run time, proven at build time as well.
static_assert(WaterShaders::KWaterVertexProgramParts.size() == 7u,
	"B4: the mesh vertex stage is SEVEN parts -- [Preamble][frame head][FRAME BLOCK][frame tail]"
	"[body head][PUSH BLOCK][body tail]");
static_assert(WaterShaders::KWaterQuadTreeVertexProgramParts.size() == 9u,
	"B4: the quad-tree stage is NINE parts -- its body declares TWO blocks (node table, then push constant)");
static_assert(WaterShaders::KWaterFragmentProgramPartsNoOptional.size() == 5u
		&& WaterShaders::KWaterFragmentProgramPartsShoreSdf.size() == 5u
		&& WaterShaders::KWaterFragmentProgramPartsSkyCube.size() == 5u
		&& WaterShaders::KWaterFragmentProgramPartsShoreSdfSkyCube.size() == 5u,
	"B4: each optics variant is FIVE parts -- [Preamble][frame head][FRAME BLOCK][frame tail][body], and the "
	"body itself declares no block");

// The public snippet: three parts, the FRAME BLOCK in the middle, no `#version` anywhere in it.
static_assert(WaterDetail::KWaterSnippetParts.size() == 3u
		&& WaterDetail::KWaterSnippetParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& WaterDetail::KWaterSnippetParts[1u].Text
			== std::string_view(WaterDetail::KWaterBlockGlsl)
		&& WaterDetail::KWaterSnippetParts[1u].Binding.empty()
		&& CountVersionDirectives(WaterDetail::KWaterSnippetParts[0u].Text) == 0u
		&& CountVersionDirectives(WaterDetail::KWaterSnippetParts[2u].Text) == 0u,
	"B4: `KWaterSnippetParts` is [head][FRAME BLOCK][tail], the declaration carries NO `GD_UBO_BINDING` "
	"token (the generated `binding` is a literal), and no slice of the snippet carries a `#version`");

// The four variant preambles: one directive each, and each starts with the ONE version line.
static_assert(WaterShaders::KWaterFragmentPreambleNoOptional.starts_with(KWaterVersionLine)
		&& WaterShaders::KWaterFragmentPreambleShoreSdf.starts_with(KWaterVersionLine)
		&& WaterShaders::KWaterFragmentPreambleSkyCube.starts_with(KWaterVersionLine)
		&& WaterShaders::KWaterFragmentPreambleShoreSdfSkyCube.starts_with(KWaterVersionLine)
		&& CountVersionDirectives(WaterShaders::KWaterFragmentPreambleNoOptional) == 1u
		&& CountVersionDirectives(WaterShaders::KWaterFragmentPreambleShoreSdf) == 1u
		&& CountVersionDirectives(WaterShaders::KWaterFragmentPreambleSkyCube) == 1u
		&& CountVersionDirectives(WaterShaders::KWaterFragmentPreambleShoreSdfSkyCube) == 1u,
	"B4: every variant preamble is '#version 450\\n' + ITS two defines, in that order, with exactly one "
	"directive -- the shape the pre-desc `Defines +=` pair produced");

// The stages, so a rename can never silently change what the bytes compile as.
static_assert(WaterShaders::KWaterVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& WaterShaders::KWaterQuadTreeVertexProgramDesc.Stage == EShaderStageType::Vertex
		&& WaterShaders::KWaterFragmentProgramDescs[0u].Stage == EShaderStageType::Fragment
		&& WaterShaders::KWaterFragmentProgramDescs[3u].Stage == EShaderStageType::Fragment,
	"B4: every desc's Stage is the stage `CompileGlslStageToSpirv` compiles it as (never inferred from Id)");

namespace B4WaterDetail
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
/// A stage body ends with the text that follows its last declaration, so this is the suffix the assembled
/// program has to end with -- the witness that the body really was appended LAST and exactly once.
[[nodiscard]] inline std::string_view TailAfterLastMarker(std::string_view Literal)
{
	const std::size_t At = Literal.rfind(WaterDetail::KUboBlockMarker);
	if (At == std::string_view::npos)
	{
		return Literal;
	}
	return Literal.substr(At + WaterDetail::KUboBlockMarker.size());
}

/// @brief The facts EVERY assembled water source must satisfy, whatever produced it.
///
/// They are the ones a byte-level regression cannot survive:
///   1. the digest is FED (a reconciliation of two empty strings would also "agree");
///   2. the source is non-empty;
///   3. the same LENGTH as the oracle;
///   4. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   5. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting
///      the boolean below it;
///   6. `#version 450` at byte 0 (glslang's first-token rule), and exactly ONE directive;
///   7. ZERO leftover `//@MAHO_UBO_BLOCK@` markers -- every declaration really landed, and none of them
///      reached glslang as a comment;
///   8. ZERO `#undef GD_UBO_BINDING` lines: the water `.block`s spell `binding = N` literally, so the
///      `#undef` / `#define` shape of a BOUND block part would be a byte-level regression here;
///   9. the stage's trailing section (the text after its last marker) appears ONCE, at the END -- i.e. the
///      body was appended exactly once and nothing was appended after it.
inline void ExpectAssemblyFacts(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::string_view TrailingText)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B4] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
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
	Expect(Assembled.starts_with(KWaterVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, WaterDetail::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' pair -- the water blocks bake their slot into their "
			"own declaration (a BOUND block part would change the bytes)").c_str());
	Expect(!TrailingText.empty() && Assembled.ends_with(TrailingText),
		(std::string(Prefix) + ": the stage's last section is at the END of the source").c_str());
	Expect(CountOccurrencesOf(Assembled, TrailingText) == 1u,
		(std::string(Prefix) + ": ... and it occurs exactly ONCE (the body was appended exactly once)")
			.c_str());
}

/// @brief `ExpectAssemblyFacts` PLUS the desc-shape facts of ONE static stage variant.
inline void ExpectStaticReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::string_view TrailingText)
{
	Expect(!Desc.Id.empty(),
		(std::string(Prefix) + ": the desc carries a stable program Id").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(Assembled == AssembleShaderProgram(Desc),
		(std::string(Prefix) + ": the builder is the assembler -- it hand-appends nothing").c_str());
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0u].Text.starts_with(KWaterVersionLine),
		(std::string(Prefix) + ": part 0 IS the `Preamble`, and it starts with the ONE version line").c_str());

	// Every declaration of this plugin's stages is a LITERAL-binding `.block`, so no block part may carry a
	// token: one that did would emit an `#undef`/`#define` pair and change the bytes.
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
		(std::string(Prefix) + ": every `BlockDeclaration` carries an EMPTY Binding (a literal `binding = N`)")
			.c_str());

	ExpectAssemblyFacts(Prefix, Assembled, Legacy, TrailingText);
}

/// @brief `ExpectAssemblyFacts` for the PUBLIC surface entry point (`BuildWaterGlsl`), whose body belongs
///        to the caller.
///
/// There is no static desc to inspect (`BuildWaterGlsl` builds its part list per call), so the CONTRACT is
/// the bytes -- plus the one property that makes this entry point safe for a body it does not own: it is
/// appended ONCE, at the END, and the frame block still lands where the snippet's marker was.
inline void ExpectConsumerReconciled(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::string_view TrailingText)
{
	ExpectAssemblyFacts(Prefix, Assembled, Legacy, TrailingText);
	Expect(Assembled.find(std::string_view(WaterDetail::KWaterBlockGlsl)) != std::string_view::npos,
		(std::string(Prefix) + ": the 544 B frame block declaration IS in the assembled source (it came "
			"from the snippet's ONE marker, which is now a part index)").c_str());
	Expect(CountOccurrencesOf(Assembled, std::string_view(WaterDetail::KWaterBlockGlsl)) == 1u,
		(std::string(Prefix) + ": ... declared exactly once (a doubled block is a GLSL redeclaration)")
			.c_str());
}

/// @brief `ExpectAssemblyFacts` for the PUBLIC underwater entry point (`BuildWaterUnderwaterGlsl`).
///
/// The underwater snippet is parameter-driven, so this composite declares NO block at all -- which is
/// exactly why `BuildWaterUnderwaterGlsl` must not splice the frame block the surface entry point splices,
/// and why the frame-block witness of `ExpectConsumerReconciled` does NOT apply here.
inline void ExpectUnderwaterReconciled(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::string_view TrailingText)
{
	ExpectAssemblyFacts(Prefix, Assembled, Legacy, TrailingText);
	Expect(CountOccurrencesOf(Assembled, "layout(std140") == 0u
			&& CountOccurrencesOf(Assembled, std::string_view(WaterDetail::KWaterBlockGlsl)) == 0u,
		(std::string(Prefix) + ": the composite declares NO uniform block -- the underwater snippet is "
			"parameter-driven, so no frame block and no `std140` declaration is spliced").c_str());
}

} // namespace B4WaterDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The SIX static stage variants -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4WaterStaticVariants()
{
	using B4WaterDetail::TailAfterLastMarker;

	// A1..A2: the two vertex stages. The constant patch declares ONE block of its own (the 16 B pass push
	// constant); the adaptive cut declares TWO (the node table, then the same push constant).
	B4WaterDetail::ExpectStaticReconciled("B4.A1 Water.VertexStage",
		WaterShaders::KWaterVertexProgramDesc, WaterShaders::BuildVertexGlsl(),
		WaterShaders::BuildVertexGlslLegacy(),
		TailAfterLastMarker(WaterShaders::KWaterVertexStageGlsl));
	B4WaterDetail::ExpectStaticReconciled("B4.A2 Water.QuadTreeVertexStage",
		WaterShaders::KWaterQuadTreeVertexProgramDesc, WaterShaders::BuildQuadTreeVertexGlsl(),
		WaterShaders::BuildQuadTreeVertexGlslLegacy(),
		TailAfterLastMarker(WaterShaders::KWaterQuadTreeVertexStageGlsl));

	// A3..A6: the four optics variants, INDEXED the way the module indexes them --
	// `Variant = (bSdf ? 1 : 0) | (bCube ? 2 : 0)` -- so the preamble the desc carries IS the variant.
	struct FVariantCase
	{
		const char*       Prefix;
		std::size_t       Variant;
		bool              bShoreSdf;
		bool              bSkyCube;
	};
	const std::array<FVariantCase, 4u> Variants = { {
		{ "B4.A3 Water.FragmentStage.NoOptional", 0u, false, false },
		{ "B4.A4 Water.FragmentStage.ShoreSdf", 1u, true, false },
		{ "B4.A5 Water.FragmentStage.SkyCube", 2u, false, true },
		{ "B4.A6 Water.FragmentStage.ShoreSdfSkyCube", 3u, true, true },
	} };
	for (const FVariantCase& Case : Variants)
	{
		const std::string Assembled = WaterShaders::BuildFragmentGlsl(Case.bShoreSdf, Case.bSkyCube);
		const std::string Legacy =
			WaterShaders::BuildFragmentGlslLegacy(Case.bShoreSdf, Case.bSkyCube);
		B4WaterDetail::ExpectStaticReconciled(Case.Prefix,
			WaterShaders::KWaterFragmentProgramDescs[Case.Variant], Assembled, Legacy,
			WaterShaders::KWaterFragmentStageGlsl);

		// The variant selection is LOAD-BEARING: the two defines the desc's `Preamble` carries are the two
		// the caller asked for, and they are the ONLY difference between the four sources.
		const std::string ShoreSdfDefine =
			Case.bShoreSdf ? "#define WATER_SHORE_SDF 1\n" : "#define WATER_SHORE_SDF 0\n";
		const std::string SkyCubeDefine =
			Case.bSkyCube ? "#define WATER_SKY_CUBE 1\n" : "#define WATER_SKY_CUBE 0\n";
		Expect(Assembled.starts_with(std::string(KWaterVersionLine) + ShoreSdfDefine + SkyCubeDefine),
			(std::string(Case.Prefix) + ": the source opens with the version line + THIS variant's two "
				"defines, in the pre-desc order").c_str());
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The PUBLIC entry points -- `BuildWaterGlsl` (0 and 1 body block) and `BuildWaterUnderwaterGlsl`
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `BuildWaterGlsl(Body, ExtraDefines, BodyBlocks)` is the plugin's consumer-facing entry point: RHIDemo's
// water probe / a game pass compiles a body that is the CALLER's text. That is why the body is sliced by
// `AppendMarkedProgramParts` and appended LAST -- and why `Body` must reach the output exactly once. The
// previous round's defect was a body appended TWICE (once by the slicer, once by a stray
// `Parts.push_back(SourcePart(Body))`); B1/B2 are the assertions that would have caught it.

namespace
{

/// The caller's body with NO marker: it must appear once, whole, at the end.
inline constexpr std::string_view KProbeBodyNoBlock =
	"\n// The consumer's own stage: no marker, no block, one call into the shared snippet.\n"
	"void main()\n{\n  vec3 World = WaterReconstructWorldPosition(vec2(0.5), 0.5);\n"
	"  oColor = vec4(World, 1.0);\n}\n";

/// The caller's body with ONE marker: the push constant is declared where the marker stands, and the text
/// after it is the source's tail.
inline constexpr std::string_view KProbeBodyOneBlock =
	"\n//@MAHO_UBO_BLOCK@\nlayout(location = 0) out vec4 oProbe;\n\nvoid main()\n{\n"
	"  oProbe = vec4(1.0);\n}\n";

/// The one generated block that body declares (the 16 B push constant -- the "1 block" case).
inline constexpr std::array<std::string_view, 1u> KProbeBodyBlocks = { {
	WaterDetail::KWaterPassBlockGlsl,
} };

/// The underwater consumer's body: it declares nothing and calls the parameter-driven model.
inline constexpr std::string_view KProbeUnderwaterBody =
	"\nvoid main()\n{\n  WaterUnderwaterState State = WaterEvaluateUnderwater(0.0, vec3(0.0), "
	"vec3(0.0, 0.0, -1.0));\n  oColor = vec4(State.FogColor, 1.0);\n}\n";

/// A define block that a consumer may prepend (`ExtraDefines` must land INSIDE the `Preamble` part).
inline constexpr std::string_view KProbeExtraDefines = "#define WATER_PROBE_VARIANT 1\n";

} // namespace

void TestB4WaterDynamicAssemblyPoints()
{
	using B4WaterDetail::TailAfterLastMarker;

	// B1: the 0-block case -- `[Preamble][frame head][FRAME BLOCK][frame tail][BODY]`. The body is the
	// LAST text of the source, once, verbatim.
	{
		const std::string Desc   = BuildWaterGlsl(KProbeBodyNoBlock);
		const std::string Legacy = BuildWaterGlslLegacy(KProbeBodyNoBlock);
		B4WaterDetail::ExpectConsumerReconciled("B4.B1 Water.ConsumerStage (0 blocks)", Desc, Legacy,
			KProbeBodyNoBlock);
		Expect(Desc.ends_with(KProbeBodyNoBlock) && B4WaterDetail::CountOccurrencesOf(Desc, KProbeBodyNoBlock) == 1u,
			"B4.B2: the caller's body is appended ONCE, at the END, verbatim -- the exact defect this "
			"migration had to close");
	}

	// B3: the 1-block case -- the body's own marker receives the push constant, and the text after that
	// marker is the tail. This is the case that proves the body's markers are spliced AT THEIR POSITION and
	// not appended after it.
	{
		const std::string Desc   = BuildWaterGlsl(KProbeBodyOneBlock, {}, KProbeBodyBlocks);
		const std::string Legacy = BuildWaterGlslLegacy(KProbeBodyOneBlock, {}, KProbeBodyBlocks);
		const std::string_view Tail = TailAfterLastMarker(KProbeBodyOneBlock);
		B4WaterDetail::ExpectConsumerReconciled("B4.B3 Water.ConsumerStage (1 block)", Desc, Legacy, Tail);
		Expect(B4WaterDetail::CountOccurrencesOf(Desc, WaterDetail::KWaterPassBlockGlsl) == 1u,
			"B4.B4: the body's ONE generated block is spliced exactly once (the marker's position, not a "
			"second copy)");
		Expect(Desc.find(WaterDetail::KWaterPassBlockGlsl)
				> Desc.find(std::string_view(WaterDetail::KWaterBlockGlsl)),
			"B4.B5: the FRAME block (from the snippet) precedes the PUSH block (from the body) -- the marker "
			"order the old sequential splice relied on is the part order now");
	}

	// B6: `ExtraDefines` goes INSIDE the `Preamble` part, i.e. between `#version 450\n` and the snippet --
	// NOT as a second `Preamble` (refused) and not after the snippet (too late for its `#if`).
	{
		const std::string Desc   = BuildWaterGlsl(KProbeBodyNoBlock, KProbeExtraDefines);
		const std::string Legacy = BuildWaterGlslLegacy(KProbeBodyNoBlock, KProbeExtraDefines);
		B4WaterDetail::ExpectConsumerReconciled("B4.B6 Water.ConsumerStage (extra defines)", Desc, Legacy,
			KProbeBodyNoBlock);
		Expect(Desc.starts_with(std::string(KWaterVersionLine) + std::string(KProbeExtraDefines)),
			"B4.B7: the extra defines follow the version line immediately (one `Preamble` part, not two)");
	}

	// B8: the empty body is a legal call (a pass that only wants the snippet), and it is a strict PREFIX of
	// the non-empty assembly -- the property that proves the body is appended and nothing else moved.
	{
		const std::string Empty       = BuildWaterGlsl(std::string_view{});
		const std::string EmptyLegacy = BuildWaterGlslLegacy(std::string_view{});
		const std::string WithBody    = BuildWaterGlsl(KProbeBodyNoBlock);
		Expect(Empty == EmptyLegacy,
			"B4.B8: the empty-body path is byte-identical to its oracle too");
		Expect(!Empty.empty() && WithBody.starts_with(Empty) && WithBody.size() > Empty.size(),
			"B4.B9: `BuildWaterGlsl(\"\")` is exactly the non-empty assembly minus the body");
	}

	// B10..B12: the underwater composite -- three parts (preamble, snippet, body), no block at all.
	{
		const std::string Desc = BuildWaterUnderwaterGlsl(KProbeUnderwaterBody);
		const std::string Legacy = BuildWaterUnderwaterGlslLegacy(KProbeUnderwaterBody);
		B4WaterDetail::ExpectUnderwaterReconciled("B4.B10 Water.UnderwaterStage", Desc, Legacy,
			KProbeUnderwaterBody);

		const std::string WithDefines =
			BuildWaterUnderwaterGlsl(KProbeUnderwaterBody, KProbeExtraDefines);
		const std::string WithDefinesLegacy =
			BuildWaterUnderwaterGlslLegacy(KProbeUnderwaterBody, KProbeExtraDefines);
		B4WaterDetail::ExpectUnderwaterReconciled("B4.B11 Water.UnderwaterStage (extra defines)", WithDefines,
			WithDefinesLegacy, KProbeUnderwaterBody);
		Expect(WithDefines.starts_with(std::string(KWaterVersionLine) + std::string(KProbeExtraDefines)),
			"B4.B12: the underwater `ExtraDefines` also lands inside the ONE `Preamble` part");

		// The underwater snippet declares NO block (it is parameter-driven), so the assembled composite
		// carries none either -- which is what lets it compose with any stage's binding table.
		Expect(B4WaterDetail::CountOccurrencesOf(Desc, "#undef GD_UBO_BINDING") == 0u
				&& B4WaterDetail::CountOccurrencesOf(Desc, "layout(std140") == 0u,
			"B4.B13: the underwater composite declares NO uniform block -- no frame block, no slot, no "
			"`std140` declaration");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did -- part counts, order, ids, stages, block parts and preambles
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4WaterProgramShapes()
{
	// C1..C3: the part counts (the `static_assert`s above prove the same numbers at build time; these are
	// the run-time witness a reader can see in the log).
	Expect(WaterShaders::KWaterVertexProgramParts.size() == 7u,
		"B4.C1: the mesh vertex stage is SEVEN parts");
	Expect(WaterShaders::KWaterQuadTreeVertexProgramParts.size() == 9u,
		"B4.C2: the quad-tree stage is NINE parts (TWO body declarations)");
	Expect(WaterShaders::KWaterFragmentProgramPartsNoOptional.size() == 5u
			&& WaterShaders::KWaterFragmentProgramPartsShoreSdf.size() == 5u
			&& WaterShaders::KWaterFragmentProgramPartsSkyCube.size() == 5u
			&& WaterShaders::KWaterFragmentProgramPartsShoreSdfSkyCube.size() == 5u,
		"B4.C3: each optics variant is FIVE parts (ONE declaration: the frame block)");

	// C4: the six descs, and the nine declarations they carry between them.
	const std::array<const FShaderProgramDesc*, 6u> Descs = { {
		&WaterShaders::KWaterVertexProgramDesc,
		&WaterShaders::KWaterQuadTreeVertexProgramDesc,
		&WaterShaders::KWaterFragmentProgramDescs[0u],
		&WaterShaders::KWaterFragmentProgramDescs[1u],
		&WaterShaders::KWaterFragmentProgramDescs[2u],
		&WaterShaders::KWaterFragmentProgramDescs[3u],
	} };
	std::size_t TotalBlockParts = 0u;
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		TotalBlockParts += B4WaterDetail::CountBlockParts(Desc);
		Expect(!Desc.Id.empty() && Desc.Id.starts_with("Water."),
			"B4.C4: every stage desc carries a stable `Water.<Stage>` Id (the pipeline's DebugName family "
			"and the F3 cache key's name)");
		Expect(Desc.Defines.empty(),
			"B4.C5: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");
		Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
				&& Desc.Parts[0u].Text.starts_with(KWaterVersionLine),
			"B4.C6: every stage desc's part 0 IS the `Preamble` ('#version 450\\n' first)");
	}
	Expect(TotalBlockParts == 9u,
		"B4.C7: the six stage descs carry NINE BlockDeclaration parts in total (2 vertex + 3 quad-tree + "
		"4 x 1 fragment) -- the number the batch report accounts for");
	Expect(B4WaterDetail::CountBlockParts(WaterShaders::KWaterVertexProgramDesc) == 2u
			&& B4WaterDetail::CountBlockParts(WaterShaders::KWaterQuadTreeVertexProgramDesc) == 3u
			&& B4WaterDetail::CountBlockParts(WaterShaders::KWaterFragmentProgramDescs[3u]) == 1u,
		"B4.C8: the per-stage declaration counts -- 2 / 3 / 1 (the frame block plus the stage's own)");

	// C9: the FRAME block's position is identical in all six descs (index 2, the snippet's marker), and it
	// IS the generated `WaterFrame` declaration -- a position, not a search result.
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramPart& Frame = DescPtr->Parts[2u];
		Expect(Frame.Type == EShaderProgramPartType::BlockDeclaration
				&& Frame.Text == std::string_view(WaterDetail::KWaterBlockGlsl)
				&& Frame.Binding.empty() && Frame.BindingMacro.empty(),
			"B4.C9: part 2 of every stage desc IS the generated `WaterFrame` declaration, with NO "
			"`GD_UBO_BINDING` token (its `binding` is a literal)");
	}

	// C10: the snippet's own parts reconstruct the frozen `.glsl` byte for byte, apart from the ONE marker
	// line the declaration replaced -- which is what proves the scan consumed exactly the marker and no
	// surrounding byte.
	const std::string_view SnippetHead = WaterDetail::KWaterSnippetParts[0u].Text;
	const std::string_view SnippetTail = WaterDetail::KWaterSnippetParts[2u].Text;
	Expect(SnippetHead.size() + SnippetTail.size() + WaterDetail::KUboBlockMarker.size()
			== std::string_view(KWaterGlsl).size(),
		"B4.C10: `KWaterSnippetParts`'s two slices plus the ONE consumed marker are exactly `KWaterGlsl`");
	Expect(std::string_view(KWaterGlsl).starts_with(SnippetHead)
			&& std::string_view(KWaterGlsl).ends_with(SnippetTail),
		"B4.C11: ... and they are its prefix and its suffix (the marker was consumed, nothing else)");

	// C12: the four variants are four DISTINCT sources, each carrying its own two defines exactly once --
	// i.e. the variant really is the preamble, not a comment.
	const std::array<std::string, 4u> VariantSources = { {
		WaterShaders::BuildFragmentGlsl(false, false),
		WaterShaders::BuildFragmentGlsl(true, false),
		WaterShaders::BuildFragmentGlsl(false, true),
		WaterShaders::BuildFragmentGlsl(true, true),
	} };
	std::size_t DistinctPreambles = 0u;
	for (std::size_t Index = 0u; Index < VariantSources.size(); ++Index)
	{
		bool bUnique = true;
		for (std::size_t Other = 0u; Other < VariantSources.size(); ++Other)
		{
			bUnique = bUnique && (Other == Index || VariantSources[Other] != VariantSources[Index]);
		}
		DistinctPreambles += bUnique ? 1u : 0u;
		Expect(B4WaterDetail::CountOccurrencesOf(VariantSources[Index], "#define WATER_SHORE_SDF") == 1u
				&& B4WaterDetail::CountOccurrencesOf(VariantSources[Index], "#define WATER_SKY_CUBE") == 1u,
			"B4.C12: each variant carries its two defines exactly once");
	}
	Expect(DistinctPreambles == 4u,
		"B4.C13: the four variants are four DIFFERENT sources (the variant IS the preamble, not a comment)");

	// C14: the two vertex stages are different sources too (their bodies differ), and each carries the
	// pass push constant exactly once.
	const std::string Vertex      = WaterShaders::BuildVertexGlsl();
	const std::string QuadTree    = WaterShaders::BuildQuadTreeVertexGlsl();
	Expect(Vertex != QuadTree,
		"B4.C14: the mesh vertex stage and the quad-tree stage are different sources");
	Expect(B4WaterDetail::CountOccurrencesOf(Vertex, WaterDetail::KWaterPassBlockGlsl) == 1u
			&& B4WaterDetail::CountOccurrencesOf(QuadTree, WaterDetail::KWaterPassBlockGlsl) == 1u,
		"B4.C15: the SAME generated push-constant declaration lands in both vertex stages, once each");
	Expect(B4WaterDetail::CountOccurrencesOf(QuadTree, WaterDetail::KWaterNodeTableBlockGlsl) == 1u
			&& B4WaterDetail::CountOccurrencesOf(Vertex, WaterDetail::KWaterNodeTableBlockGlsl) == 0u,
		"B4.C16: the node table lands ONLY in the adaptive-cut stage -- the constant patch has no node table");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B4 water-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire it
/// without touching anyone else's suite.
inline void RunB4WaterAssemblyTests()
{
	// A: the six static stage variants, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB4WaterStaticVariants();
	// B: the two PUBLIC entry points, whose body belongs to the caller (once, at the end).
	TestB4WaterDynamicAssemblyPoints();
	// C: what the descs SAY -- part counts, order, ids, stages, the nine block parts and the preambles.
	TestB4WaterProgramShapes();
}

} // namespace MahoSandboxB4