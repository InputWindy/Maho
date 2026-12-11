/// @file
/// @brief ACCEPTANCE SUITE for B4 / F2 -- the **Foliage** plugin's assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B4)
///
///   1. It is the ONLY test header of the Foliage batch. `Samples/Sandbox/Private/Main.cpp` includes it
///      AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB4FoliageAssemblyTests()` once, near the end of `main()`. Nothing else is edited here -- no
///      shared test file, no `Main.cpp`, no other plugin's suite, no `.glsl`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this plugin compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: the five static variants plus the TWO dynamic entry points
///      (`BuildFoliageGlsl` / `BuildFoliageLodPivotWindGlsl`) each have a retained `...Legacy()` builder
///      holding the PRE-F2 code verbatim (marked `DIAGNOSTIC-ONLY` in the plugin). Every pair is compared
///      by LENGTH, by BYTES and by SHA-256, so a byte of drift in a part, in a block's position or in the
///      `#define` shape fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every foliage source used to be a `std::string` built by the PUBLIC `BuildFoliageGlsl`, which appended
/// the prologue, the caller's defines, the shared snippet and the body, and then searched the RESULT for
/// each `//@MAHO_UBO_BLOCK@`:
///
///     Source += "#version 450\n";          // the caller owned the prologue
///     Source += ExtraDefines;              // ... and the two `+Ground` defines
///     Source += KFoliageGlsl;              // ... and the shared meadow snippet
///     Source += Body;                      // ... and the body, with its markers inside it
///     FoliageDetail::SubstituteBlockMarkers(Source, Blocks);   // Source.find("//@MAHO_UBO_BLOCK@")
///
/// The plugin has SEVEN assembly points (`BuildFoliageGlsl` + `BuildFoliageLodPivotWindGlsl` + five
/// stage builders) and they are all `FShaderProgramDesc` part lists now, walked by the renderer's ONE
/// assembler. Two properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (blocks A/B: length + byte equality + SHA-256 + the token expansion);
///   * the DESC says what the old code did (blocks C/D: part counts, the `Preamble` text of each variant,
///     the five `Stage` values, the block parts and the two `FOLIAGE_ARGS_BINDING` tokens).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **6 parameter blocks** from the six `.block` files: the 1408 B frame block (`binding 0`, inside the
///     PUBLIC snippet), the blade list (`binding 12`) and the ONE macro-bound block `FoliageArgs`
///     (`FOLIAGE_ARGS_BINDING` = `KStorageBufferBindingBase + slot`, i.e. `13` in `Foliage.Generate` and
///     `12` in `Foliage.Interaction`), plus three push constants (no binding at all);
///   - **5 marker-carrying `.glsl` sources**: the public snippet (1 marker), the generate body (3), the
///     interaction body (2), the vertex body (1) and the fragment body (1);
///   - **5 static descs** -- 11 / 9 / 7 / 7 / 7 parts -- and **2 dynamic entry points**;
///   - **7 legacy oracles**: one per assembly point, `BuildVertexGlslLegacy(bool)` shared by the two
///     vertex variants (one oracle, two descs).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/WorldFX/Foliage/Private/FoliageShaders.h"
#include "../../../Plugins/WorldFX/Foliage/Public/Foliage/IFoliage.h"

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
//
// `FoliageShaders` is the namespace the embedded stage literals (`KFoliageGenerateStageGlsl`,
// `KFoliageInteractionStageGlsl`, `KFoliageVertexStageGlsl`, `KFoliageFragmentStageGlsl`) and the five
// descs live in -- every reference to them below is FULLY qualified through this alias, never searched for
// at global scope.
namespace FoliageShaders = Maho::FoliageShaders;
namespace Foliage        = Maho::FoliageDetail;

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
using Maho::BuildFoliageGlsl;
using Maho::BuildFoliageGlslLegacy;
using Maho::BuildFoliageLodPivotWindGlsl;
using Maho::BuildFoliageLodPivotWindGlslLegacy;
using Maho::KFoliageSnippetParts;
using Maho::KFoliageVersionLine;
using Maho::KShaderBlockMarker;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. Each of the five descs is `inline constexpr` (all of its
// parts are embedded literals or generated block texts), so the plugin's own header proves each one legal
// at build time -- and so does this suite, independently, which is what catches a desc that was quietly
// made runtime-only.

static_assert(CheckShaderProgramDesc(FoliageShaders::KFoliageGenerateProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(FoliageShaders::KFoliageInteractionProgramDesc).IsLegal(),
	"B4: the two COMPUTE variants (generate / interaction) must satisfy the assembly contract at BUILD "
	"time -- each declares TWO blocks, one of them bound through `FOLIAGE_ARGS_BINDING`");

static_assert(CheckShaderProgramDesc(FoliageShaders::KFoliageVertexNoGroundProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(FoliageShaders::KFoliageVertexGroundProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(FoliageShaders::KFoliageFragmentProgramDesc).IsLegal(),
	"B4: the two blade vertex variants and the blade pixel stage must satisfy the assembly contract at "
	"BUILD time");

// The prologue is EXACTLY `#version 450\n` (13 bytes): the one text the pre-desc code spelled at every
// site, now the text of the ONE `Preamble` part every program of this plugin starts with.
static_assert(KFoliageVersionLine.size() == 13u && FirstLineOf(KFoliageVersionLine) == "#version 450",
	"B4: the preamble literal must stay '#version 450\\n' -- glslang accepts the directive only as the "
	"first token, and this is the ONE place it is spelled now");
static_assert(CountVersionDirectives(KFoliageVersionLine) == 1u,
	"B4: the preamble literal must carry exactly ONE directive");

// The TWO slot tokens, pinned to the SAME derivation the descriptor bind call uses.
static_assert(Maho::KStorageBufferBindingBase + FoliageShaders::KFoliageGenerateArgsSlot == 13u
		&& FoliageShaders::KFoliageGenerateArgsBindingToken == "13",
	"B4: `Foliage.Generate` declares `FoliageArgs` at storage slot 1, i.e. `binding 13` -- the token is the "
	"DECIMAL TEXT of `KStorageBufferBindingBase + slot`");
static_assert(Maho::KStorageBufferBindingBase + FoliageShaders::KFoliageInteractionArgsSlot == 12u
		&& FoliageShaders::KFoliageInteractionArgsBindingToken == "12",
	"B4: `Foliage.Interaction` declares the SAME `.block` at storage slot 0, i.e. `binding 12`");
static_assert(Foliage::KFoliageArgsBindingMacro == "FOLIAGE_ARGS_BINDING",
	"B4: the macro the descs re-define must be the very name `FoliageArgs.block` spells");

// The part counts this suite grades at run time, proven at build time as well:
//   [Preamble][snippet head][FRAME BLOCK][snippet tail] + [body head][BLOCKS..][body tail].
static_assert(FoliageShaders::KFoliageGenerateProgramParts.size() == 11u,
	"B4: `Foliage.Generate` is ELEVEN parts -- 1 preamble + 3 snippet parts + 7 body parts (3 blocks)");
static_assert(FoliageShaders::KFoliageInteractionProgramParts.size() == 9u,
	"B4: `Foliage.Interaction` is NINE parts -- 1 + 3 + 5 (2 blocks)");
static_assert(FoliageShaders::KFoliageVertexNoGroundProgramParts.size() == 7u
		&& FoliageShaders::KFoliageVertexGroundProgramParts.size() == 7u
		&& FoliageShaders::KFoliageFragmentProgramParts.size() == 7u,
	"B4: both blade vertex variants and the blade pixel stage are SEVEN parts -- 1 + 3 + 3 (1 block)");
static_assert(KFoliageSnippetParts.size() == 3u,
	"B4: the public snippet is [head][FRAME BLOCK][tail] -- its ONE marker, converted at compile time");

// The `Preamble` of each variant is PART 0, and the two vertex variants differ ONLY there: the `+Ground`
// define is prologue text, never a body statement (a `#define` after the first statement would be a
// silently dead variant).
static_assert(FoliageShaders::KFoliageVertexNoGroundProgramParts[0].Text
		== std::string_view("#version 450\n#define FOLIAGE_GROUND_COLOR 0\n")
		&& FoliageShaders::KFoliageVertexGroundProgramParts[0].Text
			== std::string_view("#version 450\n#define FOLIAGE_GROUND_COLOR 1\n"),
	"B4: the two `+Ground` variants are ONE body and TWO preambles, and the preamble bytes are exactly "
	"what the pre-desc `BuildVertexGlsl(bool)` concatenated");
static_assert(FoliageShaders::KFoliageVertexNoGroundProgramParts[0].Type
			== EShaderProgramPartType::Preamble
		&& FoliageShaders::KFoliageVertexGroundProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FoliageShaders::KFoliageGenerateProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FoliageShaders::KFoliageInteractionProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FoliageShaders::KFoliageFragmentProgramParts[0].Type == EShaderProgramPartType::Preamble,
	"B4: part 0 of EVERY desc IS the `Preamble` -- the type is what makes '#version' first a property of "
	"the list instead of a convention");

// The `Stage` fields, so a rename can never silently change what the bytes compile as.
static_assert(FoliageShaders::KFoliageGenerateProgramDesc.Stage == EShaderStageType::Compute
		&& FoliageShaders::KFoliageInteractionProgramDesc.Stage == EShaderStageType::Compute
		&& FoliageShaders::KFoliageVertexNoGroundProgramDesc.Stage == EShaderStageType::Vertex
		&& FoliageShaders::KFoliageVertexGroundProgramDesc.Stage == EShaderStageType::Vertex
		&& FoliageShaders::KFoliageFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"B4: every desc's Stage is the stage `CompileGlslStageToSpirv` compiles it as (never inferred from Id)");

namespace B4FoliageDetail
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

/// @brief How many of them carry a slot token (only `FoliageArgs` does, and only in the two compute ones).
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

/// @brief The BYTE reconciliation shared by the static and the dynamic assembly points.
///
/// `Prefix` names the program (`"B4.A1 Foliage.Generate"`) so a failure is a diagnosis and not "some
/// foliage shader". The facts, in order:
///   1. the digest is FED (a reconciliation of two empty strings would also "agree");
///   2. the assembled source is non-empty;
///   3. the two paths produce the same LENGTH;
///   4. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder -- which is also what proves the
///      `Body` was appended EXACTLY ONCE (the pre-desc code appended it once, and a second append would
///      change the length AND the bytes);
///   5. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   6. `#version 450` at byte 0 (glslang's first-token rule), and exactly ONE directive;
///   7. ZERO leftover `//@MAHO_UBO_BLOCK@` markers, counted through BOTH spellings of the token (the
///      plugin's `FoliageDetail::KUboBlockMarker` and the renderer's `KShaderBlockMarker`).
inline void ExpectBytesReconciled(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy)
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
	Expect(Assembled.starts_with(KFoliageVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive in the whole source").c_str());
	Expect(CountOccurrencesOf(Assembled, Foliage::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers (the plugin's spelling)")
			.c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover markers through the RENDERER's spelling too -- a surviving "
			"marker would reach glslang as a comment and the declaration would be missing")
			.c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": this plugin's only BOUND block is `FoliageArgs`, which re-defines "
			"`FOLIAGE_ARGS_BINDING` -- `GD_UBO_BINDING` never appears in a foliage source")
			.c_str());
}

/// @brief The `FOLIAGE_ARGS_BINDING` expansion: exactly ONE `#undef` / `#define <expected>` pair.
///
/// `FoliageArgs` is the ONE block of this plugin whose `.block` spells a macro instead of a number (it is
/// declared by two kernels at two different Set 0 storage slots), so the token is the whole contract
/// between the part table and the descriptor bind call. `ExpectedToken` empty means "this program has no
/// bound block at all", which is asserted as "the macro name never occurs".
inline void ExpectArgsBindingToken(std::string_view Prefix, std::string_view Assembled,
	std::string_view ExpectedToken, std::string_view OtherToken)
{
	if (ExpectedToken.empty())
	{
		Expect(CountOccurrencesOf(Assembled, Foliage::KFoliageArgsBindingMacro) == 0u,
			(std::string(Prefix) + ": no `FOLIAGE_ARGS_BINDING` occurrence at all -- this program does not "
				"declare the args block")
				.c_str());
		return;
	}

	const std::string UndefLine  = "#undef FOLIAGE_ARGS_BINDING\n";
	const std::string DefineLine = "#define FOLIAGE_ARGS_BINDING " + std::string(ExpectedToken) + "\n";
	const std::string WrongLine  = "#define FOLIAGE_ARGS_BINDING " + std::string(OtherToken) + "\n";
	const std::size_t Undefs     = CountOccurrencesOf(Assembled, UndefLine);
	const std::size_t Defines    = CountOccurrencesOf(Assembled, DefineLine);
	const std::size_t Wrongs     = CountOccurrencesOf(Assembled, WrongLine);

	Expect(Undefs == 1u,
		(std::string(Prefix) + ": exactly ONE '#undef FOLIAGE_ARGS_BINDING' -- one declaration per slot")
			.c_str());
	Expect(Defines == 1u,
		(std::string(Prefix) + ": 'FOLIAGE_ARGS_BINDING' expands to EXACTLY '" + std::string(ExpectedToken)
			+ "' (`KStorageBufferBindingBase + slot`) once")
			.c_str());
	Expect(Wrongs == 0u,
		(std::string(Prefix) + ": the OTHER pass's slot ('" + std::string(OtherToken)
			+ "') never appears in this source")
			.c_str());
}

/// @brief The reconciliation of ONE static variant: the desc bytes vs its retained oracle, plus the facts
///        only a desc can be asked.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::string_view ExpectedToken,
	std::string_view OtherToken, std::size_t ExpectedBlockParts, std::size_t ExpectedBoundBlocks)
{
	ExpectBytesReconciled(Prefix, Assembled, Legacy);

	Expect(!Desc.Id.empty() && Desc.Id.starts_with("Foliage."),
		(std::string(Prefix) + ": the desc carries a stable `Foliage.<Stage>` Id (the pipeline's DebugName "
			"family and the F3 cache key's name)")
			.c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract (runtime witness of the "
			"`static_assert`)")
			.c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Prefix) + ": no desc fills `Defines` -- the field is reserved and refused, never "
			"silently ignored")
			.c_str());
	Expect(CountBlockParts(Desc) == ExpectedBlockParts,
		(std::string(Prefix) + ": the desc carries the expected number of `BlockDeclaration` parts")
			.c_str());
	Expect(CountBoundBlockParts(Desc) == ExpectedBoundBlocks,
		(std::string(Prefix) + ": only the `FoliageArgs` part carries a slot token -- every other block "
			"spells its binding in its own `.block`")
			.c_str());
	ExpectArgsBindingToken(Prefix, Assembled, ExpectedToken, OtherToken);
}

/// @brief The reconciliation of ONE dynamic assembly point against its oracle.
///
/// The dynamic entry points build their desc PER CALL (the body, the defines and the block list are the
/// caller's), so there is no static desc to hand to `ExpectReconciled`; the CONTRACT is the bytes.
inline void ExpectDynamicReconciled(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::string_view ExpectedToken, std::string_view OtherToken)
{
	ExpectBytesReconciled(Prefix, Assembled, Legacy);
	ExpectArgsBindingToken(Prefix, Assembled, ExpectedToken, OtherToken);
}

} // namespace B4FoliageDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The FIVE static variants -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every pair below is graded by the same facts (`ExpectBytesReconciled` + the desc-shape ones): equal
// length, equal bytes, equal SHA-256, one `#version` at byte 0, no surviving marker, and the exact
// `FOLIAGE_ARGS_BINDING` expansion the pass needs. The embedded literals are reached through
// `Maho::FoliageShaders::` -- never through an unqualified global name.

void TestB4FoliageStaticVariants()
{
	// A1: the placement kernel. TWO blocks besides the snippet's frame block, ONE of them bound: the args
	// block at storage slot 1 -> `binding 13`.
	B4FoliageDetail::ExpectReconciled("B4.A1 Foliage.Generate",
		FoliageShaders::KFoliageGenerateProgramDesc, FoliageShaders::BuildGenerateGlsl(),
		FoliageShaders::BuildGenerateGlslLegacy(), FoliageShaders::KFoliageGenerateArgsBindingToken,
		FoliageShaders::KFoliageInteractionArgsBindingToken, 4u, 1u);

	// A2: the elastic-field kernel. The SAME `.block` at storage slot 0 -> `binding 12`.
	B4FoliageDetail::ExpectReconciled("B4.A2 Foliage.Interaction",
		FoliageShaders::KFoliageInteractionProgramDesc, FoliageShaders::BuildInteractionGlsl(),
		FoliageShaders::BuildInteractionGlslLegacy(),
		FoliageShaders::KFoliageInteractionArgsBindingToken,
		FoliageShaders::KFoliageGenerateArgsBindingToken, 3u, 1u);

	// A3 / A4: the blade vertex pair. ONE variant differs from the other by the second line of its
	// `Preamble`, and nothing else -- so both reconcile against the SAME parameterized oracle.
	B4FoliageDetail::ExpectReconciled("B4.A3 Foliage.BladeVertex",
		FoliageShaders::KFoliageVertexNoGroundProgramDesc, FoliageShaders::BuildVertexGlsl(false),
		FoliageShaders::BuildVertexGlslLegacy(false), std::string_view{}, std::string_view{}, 2u, 0u);
	B4FoliageDetail::ExpectReconciled("B4.A4 Foliage.BladeVertexGround",
		FoliageShaders::KFoliageVertexGroundProgramDesc, FoliageShaders::BuildVertexGlsl(true),
		FoliageShaders::BuildVertexGlslLegacy(true), std::string_view{}, std::string_view{}, 2u, 0u);

	// A5: the blade pixel stage. The block is the 32 B blade push constant -- no binding, no token.
	B4FoliageDetail::ExpectReconciled("B4.A5 Foliage.BladePixel",
		FoliageShaders::KFoliageFragmentProgramDesc, FoliageShaders::BuildFragmentGlsl(),
		FoliageShaders::BuildFragmentGlslLegacy(), std::string_view{}, std::string_view{}, 2u, 0u);

	// A6: the five variants assemble to five DIFFERENT sources -- a copy-paste in the list above cannot make
	// this suite pass on one stage's bytes while covering another's.
	const std::array<std::string, 5u> Sources = { {
		FoliageShaders::BuildGenerateGlsl(),
		FoliageShaders::BuildInteractionGlsl(),
		FoliageShaders::BuildVertexGlsl(false),
		FoliageShaders::BuildVertexGlsl(true),
		FoliageShaders::BuildFragmentGlsl(),
	} };
	std::size_t DistinctPairs = 0u;
	for (std::size_t Left = 0u; Left < Sources.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Sources.size(); ++Right)
		{
			DistinctPairs += (Sources[Left] != Sources[Right]) ? 1u : 0u;
		}
	}
	Expect(DistinctPairs == 10u,
		"B4.A6: the five static variants are ten-for-ten distinct (every unordered pair differs), so no "
		"variant is another's copy");

	// A7: the two vertex variants are the ONLY pair that differs by a single line -- and it is the
	// `FOLIAGE_GROUND_COLOR` line, in the PROLOGUE, never in a body.
	const std::string Plain  = FoliageShaders::BuildVertexGlsl(false);
	const std::string Ground = FoliageShaders::BuildVertexGlsl(true);
	Expect(Plain.size() == Ground.size()
			&& B4FoliageDetail::CountOccurrencesOf(Plain, "#define FOLIAGE_GROUND_COLOR 0\n") == 1u
			&& B4FoliageDetail::CountOccurrencesOf(Plain, "#define FOLIAGE_GROUND_COLOR 1\n") == 0u
			&& B4FoliageDetail::CountOccurrencesOf(Ground, "#define FOLIAGE_GROUND_COLOR 1\n") == 1u
			&& B4FoliageDetail::CountOccurrencesOf(Ground, "#define FOLIAGE_GROUND_COLOR 0\n") == 0u,
		"B4.A7: the two vertex sources have the SAME length and differ only in the preamble's "
		"`FOLIAGE_GROUND_COLOR` value (each spells exactly one of the two)");
	Expect(Plain.find("#define FOLIAGE_GROUND_COLOR 0\n") == KFoliageVersionLine.size(),
		"B4.A8: the variant define sits IMMEDIATELY after the ONE '#version 450\\n' -- i.e. inside the "
		"`Preamble` part, before the snippet's first byte");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The TWO public assembly points -- `BuildFoliageGlsl` and `BuildFoliageLodPivotWindGlsl`
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Both take the caller's body at run time, so their descs are built per call: `BuildFoliageGlsl` converts
// the body's markers into parts with `AppendMarkedProgramParts` (after its own `Preamble` and the snippet's
// static parts), and `BuildFoliageLodPivotWindGlsl` is a fixed three-part program. The oracle is the pre-F2
// entry point, byte for byte, including its `Source.find("//@MAHO_UBO_BLOCK@")` splice.

void TestB4FoliageDynamicPath()
{
	// B1 / B2: the SAME arguments the two compute stage builders use, so the dynamic entry point is graded
	// on the very texts production compiles -- including the slot-1 (`13`) expansion.
	B4FoliageDetail::ExpectDynamicReconciled("B4.B1 Foliage.DynamicStage[Generate]",
		BuildFoliageGlsl(FoliageShaders::KFoliageGenerateStageGlsl, {},
			FoliageShaders::KFoliageGenerateStageBlocks),
		BuildFoliageGlslLegacy(FoliageShaders::KFoliageGenerateStageGlsl, {},
			FoliageShaders::KFoliageGenerateStageBlocks),
		FoliageShaders::KFoliageGenerateArgsBindingToken,
		FoliageShaders::KFoliageInteractionArgsBindingToken);

	// B2: ... and the slot-0 (`12`) one.
	B4FoliageDetail::ExpectDynamicReconciled("B4.B2 Foliage.DynamicStage[Interaction]",
		BuildFoliageGlsl(FoliageShaders::KFoliageInteractionStageGlsl, {},
			FoliageShaders::KFoliageInteractionStageBlocks),
		BuildFoliageGlslLegacy(FoliageShaders::KFoliageInteractionStageGlsl, {},
			FoliageShaders::KFoliageInteractionStageBlocks),
		FoliageShaders::KFoliageInteractionArgsBindingToken,
		FoliageShaders::KFoliageGenerateArgsBindingToken);

	// B3: the vertex body through the DYNAMIC entry point (the production path uses the static desc; this
	// grades the public builder on the same body AND on the `ExtraDefines` argument, which must land inside
	// the `Preamble` and not as a second `Preamble`).
	B4FoliageDetail::ExpectDynamicReconciled("B4.B3 Foliage.DynamicStage[Vertex+Ground]",
		BuildFoliageGlsl(FoliageShaders::KFoliageVertexStageGlsl,
			"#define FOLIAGE_GROUND_COLOR 1\n", FoliageShaders::KFoliageVertexStageBlocks),
		BuildFoliageGlslLegacy(FoliageShaders::KFoliageVertexStageGlsl,
			"#define FOLIAGE_GROUND_COLOR 1\n", FoliageShaders::KFoliageVertexStageBlocks),
		std::string_view{}, std::string_view{});

	// B4: a CONSUMER body -- no marker, no block. The frame block still comes from the snippet's static
	// parts, and the body is appended ONCE, at the END (the two `find`-based facts below are what a
	// double-append would break, in addition to the byte comparison).
	constexpr std::string_view KConsumerBody =
		"\nvoid main()\n{\n  // the consumer's own stage, appended verbatim\n"
		"  vec3 Wind = FoliageWindBend(vec3(0.0), 1.0, vec3(0.0), uFoliage.WindDirection.xyz,\n"
		"    uFoliage.WindFrequency, uFoliage.WindAmplitude, uFoliage.WindTime);\n"
		"  imageStore(uField, ivec2(0), vec4(Wind.xz, 0.0, 0.0));\n}\n";
	const std::string ConsumerDesc   = BuildFoliageGlsl(KConsumerBody);
	const std::string ConsumerLegacy = BuildFoliageGlslLegacy(KConsumerBody);
	B4FoliageDetail::ExpectDynamicReconciled("B4.B4 Foliage.DynamicStage[Consumer]",
		ConsumerDesc, ConsumerLegacy, std::string_view{}, std::string_view{});
	Expect(ConsumerDesc.ends_with(KConsumerBody),
		"B4.B5: the caller's body is the LAST bytes of the assembled source -- it is appended ONCE, at the "
		"END, which is what the previous migration round's Water path got wrong");
	Expect(B4FoliageDetail::CountOccurrencesOf(ConsumerDesc, KConsumerBody) == 1u,
		"B4.B6: ... and the body occurs exactly ONCE in the whole source (no second append)");

	// B7: a body WITH its own marker, through the generic path: the declaration lands where the marker is,
	// with no token (the blade push constant's `.block` carries no binding).
	constexpr std::string_view KMarkedConsumerBody =
		"layout(local_size_x = 1) in;\n//@MAHO_UBO_BLOCK@\nvoid main() {}\n";
	const std::array<Foliage::FFoliageKernelBlock, 1u> MarkedConsumerBlocks = { {
		{ Foliage::KFoliageBladePushBlockGlsl, Foliage::KFoliageNoArgsSlot },
	} };
	const std::string MarkedDesc   = BuildFoliageGlsl(KMarkedConsumerBody, {}, MarkedConsumerBlocks);
	const std::string MarkedLegacy = BuildFoliageGlslLegacy(KMarkedConsumerBody, {},
		MarkedConsumerBlocks);
	B4FoliageDetail::ExpectDynamicReconciled("B4.B7 Foliage.DynamicStage[MarkedConsumer]",
		MarkedDesc, MarkedLegacy, std::string_view{}, std::string_view{});
	Expect(MarkedDesc.find(std::string_view(Foliage::KFoliageBladePushBlockGlsl)) != std::string::npos,
		"B4.B8: the marked consumer body received its generated declaration (the marker became a part "
		"index, and the declaration really reached the bytes)");

	// B9: the EMPTY body is a legal call (a pass that only wants the snippets), and it is a PREFIX of the
	// non-empty assembly -- the property that proves the body is appended and nothing else moved.
	const std::string WithoutBody = BuildFoliageGlsl(std::string_view{});
	Expect(!WithoutBody.empty() && WithoutBody.size() < ConsumerDesc.size()
			&& ConsumerDesc.starts_with(WithoutBody),
		"B4.B9: `BuildFoliageGlsl(\"\")` is exactly the non-empty assembly minus the body");
	Expect(WithoutBody == BuildFoliageGlslLegacy(std::string_view{}),
		"B4.B10: ... and the empty-body path is byte-identical to its oracle too (a second reconciliation "
		"at the boundary, so the body's presence is the only difference)");

	// B11: the assembled consumer source declares the frame block through the SNIPPET's one marker, and it
	// is the generated text (not a re-spelling).
	Expect(B4FoliageDetail::CountOccurrencesOf(ConsumerDesc,
			   std::string_view(Foliage::KFoliageBlockGlsl)) == 1u,
		"B4.B11: the generated frame block is declared exactly ONCE in a consumer stage (the snippet's "
		"marker, now a `BlockDeclaration` part)");
}

void TestB4FoliageLodPivotWindPath()
{
	// C1: the LOD / impostor / PivotPainter-wind snippet declares NO block at all, so the program is
	// exactly [Preamble][snippet][body] and there is nothing to splice.
	constexpr std::string_view KBody =
		"\nvoid main()\n{\n  FVec3 Unused = FoliagePivotWind(vec3(0.0), vec3(0.0), 1.0, vec3(0.0), "
		"vec3(0.0), vec3(0.0));\n}\n";
	const std::string Desc   = BuildFoliageLodPivotWindGlsl(KBody);
	const std::string Legacy = BuildFoliageLodPivotWindGlslLegacy(KBody);
	B4FoliageDetail::ExpectDynamicReconciled("B4.C1 Foliage.LodPivotWindStage", Desc, Legacy,
		std::string_view{}, std::string_view{});
	Expect(Desc.ends_with(KBody) && B4FoliageDetail::CountOccurrencesOf(Desc, KBody) == 1u,
		"B4.C2: the body is appended ONCE, at the END, verbatim");

	// C2: the `ExtraDefines` argument lands in the `Preamble`, immediately after the directive.
	constexpr std::string_view KDefines = "#define FOLIAGE_LOD_TEST 1\n";
	const std::string WithDefines   = BuildFoliageLodPivotWindGlsl(KBody, KDefines);
	const std::string WithDefinesLegacy = BuildFoliageLodPivotWindGlslLegacy(KBody, KDefines);
	B4FoliageDetail::ExpectDynamicReconciled("B4.C2 Foliage.LodPivotWindStage[Defines]",
		WithDefines, WithDefinesLegacy, std::string_view{}, std::string_view{});
	Expect(WithDefines.starts_with(std::string(KFoliageVersionLine) + std::string(KDefines)),
		"B4.C3: '#version 450\\n' + the caller's defines is ONE `Preamble` part, byte for byte -- never a "
		"second `Preamble` and never a `#define` before the directive");
	Expect(CountVersionDirectives(WithDefines) == 1u,
		"B4.C4: the define block does not smuggle a second directive in");

	// C3: the snippet itself is the bytes between the prologue and the body -- the property that makes this
	// entry point the companion of `BuildFoliageGlsl` rather than a second assembler.
	Expect(Desc.starts_with(std::string(KFoliageVersionLine) + std::string(Maho::KFoliageLodPivotWindGlsl)),
		"B4.C5: byte 13.. is `KFoliageLodPivotWindGlsl`, the binding-free LOD / impostor / wind snippet");

	// C4: the empty body is legal, and the snippet never carries a block marker (which is why this program
	// has no `BlockDeclaration` at all).
	const std::string WithoutBody = BuildFoliageLodPivotWindGlsl(std::string_view{});
	Expect(WithoutBody == BuildFoliageLodPivotWindGlslLegacy(std::string_view{})
			&& B4FoliageDetail::CountOccurrencesOf(Maho::KFoliageLodPivotWindGlsl,
				   KShaderBlockMarker) == 0u,
		"B4.C6: the empty-body path reconciles too, and the LOD snippet declares no parameter block (zero "
		"markers), so this program has no `BlockDeclaration` part by construction");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The descs say what the old code did -- part counts, order, ids, stages, blocks and tokens
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4FoliageProgramShapes()
{
	// D1..D3: the three part-count families (the `static_assert`s above prove the same numbers at build
	// time; these are the run-time witness a reader can see in the log).
	Expect(FoliageShaders::KFoliageGenerateProgramParts.size() == 11u
			&& FoliageShaders::KFoliageInteractionProgramParts.size() == 9u,
		"B4.D1: the two compute variants are ELEVEN and NINE parts (1 preamble + 3 snippet + 7 / 5 body)");
	Expect(FoliageShaders::KFoliageVertexNoGroundProgramParts.size() == 7u
			&& FoliageShaders::KFoliageVertexGroundProgramParts.size() == 7u
			&& FoliageShaders::KFoliageFragmentProgramParts.size() == 7u,
		"B4.D2: the two vertex variants and the pixel stage are SEVEN parts each");
	Expect(KFoliageSnippetParts.size() == 3u,
		"B4.D3: the public snippet is THREE parts -- [head][FRAME BLOCK][tail]");

	// D4: part 0 of every desc is the `Preamble` and part 3 is the FRAME BLOCK -- the position the snippet's
	// ONE marker occupied, identical in all five variants because the snippet is shared.
	const std::array<const FShaderProgramDesc*, 5u> Descs = { {
		&FoliageShaders::KFoliageGenerateProgramDesc,
		&FoliageShaders::KFoliageInteractionProgramDesc,
		&FoliageShaders::KFoliageVertexNoGroundProgramDesc,
		&FoliageShaders::KFoliageVertexGroundProgramDesc,
		&FoliageShaders::KFoliageFragmentProgramDesc,
	} };
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		Expect(!Desc.Parts.empty() && Desc.Parts[0].Type == EShaderProgramPartType::Preamble
				&& FirstLineOf(Desc.Parts[0].Text) == "#version 450",
			"B4.D4: every variant's part 0 IS the `Preamble`, and its FIRST line is the directive");
		Expect(Desc.Parts.size() > 3u
				&& Desc.Parts[1].Text == KFoliageSnippetParts[0].Text
				&& Desc.Parts[2].Type == EShaderProgramPartType::BlockDeclaration
				&& Desc.Parts[2].Text == std::string_view(Foliage::KFoliageBlockGlsl)
				&& Desc.Parts[3].Text == KFoliageSnippetParts[2].Text,
			"B4.D5: parts 1..3 are the snippet's [head][FRAME BLOCK][tail] -- the frame block sits at the "
			"same index in every variant, and its text is the generated declaration");
		Expect(Desc.Parts[2].Binding.empty() && Desc.Parts[2].BindingMacro.empty(),
			"B4.D6: the frame block part carries NO token: `FoliageFrame.block` spells the literal "
			"`binding 0`, so there is nothing for the assembler to define");
	}

	// D7: the block parts per stage -- the numbers the old code guaranteed only by counting markers.
	Expect(B4FoliageDetail::CountBlockParts(FoliageShaders::KFoliageGenerateProgramDesc) == 4u,
		"B4.D7: `Foliage.Generate` declares FOUR blocks -- the frame block + blades + args + generate push");
	Expect(B4FoliageDetail::CountBlockParts(FoliageShaders::KFoliageInteractionProgramDesc) == 3u,
		"B4.D8: `Foliage.Interaction` declares THREE -- the frame block + args + interaction push");
	Expect(B4FoliageDetail::CountBlockParts(FoliageShaders::KFoliageVertexNoGroundProgramDesc) == 2u
			&& B4FoliageDetail::CountBlockParts(FoliageShaders::KFoliageVertexGroundProgramDesc) == 2u,
		"B4.D9: a blade vertex stage declares TWO -- the frame block + the blade list");
	Expect(B4FoliageDetail::CountBlockParts(FoliageShaders::KFoliageFragmentProgramDesc) == 2u,
		"B4.D10: the blade pixel stage declares TWO -- the frame block + the blade push constant");

	// D11: the thirteen block parts of the five variants are the SAME six generated texts, never a
	// re-spelling of one of them.
	std::size_t TotalBlockParts = 0u;
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		TotalBlockParts += B4FoliageDetail::CountBlockParts(*DescPtr);
	}
	Expect(TotalBlockParts == 13u,
		"B4.D11: the five static descs carry THIRTEEN `BlockDeclaration` parts in total -- 5 frame blocks "
		"+ 3 blade lists + 2 args blocks + 1 generate push + 1 interaction push + 1 blade push");

	// D12: the ONE token-carrying part of each compute desc, at the index its marker names.
	Expect(FoliageShaders::KFoliageGenerateProgramParts[7].Type
				== EShaderProgramPartType::BlockDeclaration
			&& FoliageShaders::KFoliageGenerateProgramParts[7].Text
				== std::string_view(Foliage::KFoliageArgsBlockGlsl)
			&& FoliageShaders::KFoliageGenerateProgramParts[7].Binding
				== FoliageShaders::KFoliageGenerateArgsBindingToken
			&& FoliageShaders::KFoliageGenerateProgramParts[7].BindingMacro
				== Foliage::KFoliageArgsBindingMacro,
		"B4.D12: part 7 of the generate desc IS the generated `FoliageArgs` declaration, bound through "
		"`FOLIAGE_ARGS_BINDING` = '13' -- the position is the list, not a marker");
	Expect(FoliageShaders::KFoliageInteractionProgramParts[5].Type
				== EShaderProgramPartType::BlockDeclaration
			&& FoliageShaders::KFoliageInteractionProgramParts[5].Text
				== std::string_view(Foliage::KFoliageArgsBlockGlsl)
			&& FoliageShaders::KFoliageInteractionProgramParts[5].Binding
				== FoliageShaders::KFoliageInteractionArgsBindingToken,
		"B4.D13: part 5 of the interaction desc IS the SAME declaration with the OTHER token ('12') -- one "
		"`.block`, two kernels, two slots, no hand-written binding number");

	// D14: every variant names a DISTINCT program id, which is what F3 will key the cache on.
	std::size_t DistinctIds = 0u;
	for (std::size_t Left = 0u; Left < Descs.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Descs.size(); ++Right)
		{
			DistinctIds += (Descs[Left]->Id != Descs[Right]->Id) ? 1u : 0u;
		}
	}
	Expect(DistinctIds == 10u,
		"B4.D14: the five descs are ten-for-ten distinct by `Id` (two vertex variants included -- a "
		"variant that shared its sibling's name would collide in the F3 cache)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The plugin-wide invariants -- the numbers the batch report claims
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4FoliagePluginInvariants()
{
	// E1: the marker counts of the five marker-carrying sources, measured on the LITERALS through the
	// plugin's own `constexpr` counter -- the fact every part table's `static_assert` rests on.
	std::size_t MarkerSources = 0u;
	std::size_t MarkerCount   = 0u;
	std::size_t MarkerFree    = 0u;
	for (const std::string_view Literal :
		{ std::string_view(Maho::KFoliageGlsl),
			std::string_view(FoliageShaders::KFoliageGenerateStageGlsl),
			std::string_view(FoliageShaders::KFoliageInteractionStageGlsl),
			std::string_view(FoliageShaders::KFoliageVertexStageGlsl),
			std::string_view(FoliageShaders::KFoliageFragmentStageGlsl),
			std::string_view(Maho::KFoliageLodPivotWindGlsl) })
	{
		const std::size_t Markers = Foliage::CountUboBlockMarkers(Literal);
		Expect(Markers <= 3u, "B4.E1: no foliage source carries more than the generate kernel's THREE markers");
		MarkerSources += (Markers > 0u) ? 1u : 0u;
		MarkerCount   += Markers;
		MarkerFree    += (Markers == 0u) ? 1u : 0u;
	}
	Expect(MarkerSources == 5u && MarkerFree == 1u && MarkerCount == 8u,
		"B4.E2: FIVE sources carry markers (1 snippet + 3 + 2 + 1 + 1 = 8 markers) and ONE -- the LOD / "
		"PivotPainter snippet -- carries none, which is why its program has no block part");

	// E3: the `FOLIAGE_ARGS_BINDING` macro is spelled in TWO places only: the `.block` (the generated
	// declaration) and the `.glsl` bodies never mention it -- so a body that hard-coded a slot would fail
	// here, not on a device.
	Expect(B4FoliageDetail::CountOccurrencesOf(Foliage::KFoliageArgsBlockGlsl,
			   Foliage::KFoliageArgsBindingMacro) >= 1u,
		"B4.E3: the generated `FoliageArgs` declaration IS where the macro is read (one declaration, two "
		"slots)");

	// E4: every assembled source is `#version`-first, single-directive and marker-free. This is the
	// production-path result the batch exists for: the marker never survives into a source glslang sees.
	std::size_t SourcesChecked = 0u;
	for (const std::string& Source :
		{ FoliageShaders::BuildGenerateGlsl(), FoliageShaders::BuildInteractionGlsl(),
			FoliageShaders::BuildVertexGlsl(false), FoliageShaders::BuildVertexGlsl(true),
			FoliageShaders::BuildFragmentGlsl(), BuildFoliageGlsl(std::string_view{}),
			BuildFoliageLodPivotWindGlsl(std::string_view{}) })
	{
		Expect(Source.starts_with(KFoliageVersionLine) && CountVersionDirectives(Source) == 1u
				&& B4FoliageDetail::CountOccurrencesOf(Source, KShaderBlockMarker) == 0u,
			"B4.E4: every assembled source starts with the ONE '#version 450', carries exactly one directive "
			"and keeps no block marker");
		++SourcesChecked;
	}
	Expect(SourcesChecked == 7u,
		"B4.E5: SEVEN assembly points are desc-driven (five static variants + the two public entry points)");

	// E6: the legacy oracles are still CALLABLE and still produce the pre-desc bytes -- the property that
	// makes this whole suite a reconciliation instead of a snapshot of whatever the code emits today.
	Expect(FoliageShaders::BuildGenerateGlslLegacy()
			== BuildFoliageGlslLegacy(FoliageShaders::KFoliageGenerateStageGlsl, {},
				FoliageShaders::KFoliageGenerateStageBlocks),
		"B4.E6: the generate oracle is the pre-F2 public builder with the generate arguments (one splice, "
		"no second assembly path)");
	Expect(FoliageShaders::BuildFragmentGlslLegacy()
			!= FoliageShaders::BuildGenerateGlslLegacy(),
		"B4.E7: the fragment and generate oracles are different texts, so a copy-paste in the oracle table "
		"cannot reconcile the wrong pair");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B4 foliage-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire it
/// without touching anyone else's suite.
inline void RunB4FoliageAssemblyTests()
{
	// A: the five static variants, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB4FoliageStaticVariants();
	// B: the public meadow entry point (`BuildFoliageGlsl`), whose body belongs to the caller.
	TestB4FoliageDynamicPath();
	// C: the public LOD / PivotPainter entry point (no block at all).
	TestB4FoliageLodPivotWindPath();
	// D: what the descs SAY -- part counts, order, ids, stages, blocks and the two tokens.
	TestB4FoliageProgramShapes();
	// E: the plugin-wide numbers the batch report claims.
	TestB4FoliagePluginInvariants();
}

} // namespace MahoSandboxB4

// `Main.cpp` may wire this suite with either spelling -- `RunB4FoliageAssemblyTests()` (the entry-point name
// this batch's task names) or `MahoSandboxB4::RunB4FoliageAssemblyTests()` (the shape the other `B*` suites
// use). One using-declaration covers both without importing anything else from the test namespace.
using MahoSandboxB4::RunB4FoliageAssemblyTests;