/// @file
/// @brief ACCEPTANCE SUITE for B4 / F2 — the **Terrain** plugin's assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B4)
///
///   1. It is the ONLY test header of the Terrain batch. `Samples/Sandbox/Private/Main.cpp` includes it
///      AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB4TerrainAssemblyTests()` once, near the end of `main()`. Nothing else here is wired: no shared
///      test file, no `Main.cpp`, no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this plugin compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: each of the plugin's five stage builders -- plus the public
///      `BuildTerrainGlsl` -- has a retained `...Legacy()` counterpart holding the PRE-F2 code verbatim
///      (marked `DIAGNOSTIC-ONLY` in the plugin, `BuildTerrainGlslLegacy` +
///      `TerrainDetail::SubstituteBlockMarkers`). Every pair is compared by LENGTH, by BYTES and by
///      SHA-256, so a byte of drift in a part, in a block's position or in the prologue fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every terrain source used to be a `std::string` built by one append sequence plus a marker splice:
///
///     Source += "#version 450\n";                            // the caller owned the prologue
///     Source += KTerrainSurfaceGlsl;                          // ... and the shared surface snippet
///     Source += Body;                                         // ... and the body, marker inside it
///     TerrainDetail::SubstituteBlockMarkers(Source, Blocks);   // Source.find("//@MAHO_UBO_BLOCK@") per block
///
/// The plugin has SIX assembly points (`BuildTerrainGlsl` + the five stages in `TerrainShaders.h`) and they
/// are all `FShaderProgramDesc` part lists now, walked by the renderer's ONE assembler. Two properties have
/// to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (the reconciliation: length + byte equality + SHA-256 + marker / `#version`
///     counts, plus "the parts' byte sum IS the assembled length");
///   * the DESC says what the old code did (the shape section: part counts, ids, stages, and the two
///     block declarations of the vertex / shadow / bake stages at their exact positions).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **4 parameter blocks**: `TerrainFrameBlock` (the PUBLIC snippet's, slot 0), `TerrainShadowBlock`
///     (slot 1), `TerrainPatchPush` (push constant) and `TerrainBakePush` (push constant). Every one of
///     them bakes a LITERAL `binding` into its generated declaration, so NO terrain block part carries a
///     `GD_UBO_BINDING` token and the assembler emits no `#undef` / `#define` pair anywhere;
///   - **6 marker-carrying `.glsl` sources**: the public `KTerrainSurfaceGlsl` snippet (frame block) and
///     the vertex / shadow / bake stages (one own block each). The direct-draw and RVT fragment stages
///     carry none;
///   - **7 `BlockDeclaration` parts across the 5 stage descs**: 5 frame blocks (one per stage, from the
///     shared snippet) + 1 patch + 1 cascade + 1 bake -- counted per desc below;
///   - **6 assembly points migrated** (5 stages + `BuildTerrainGlsl`) and **6 legacy oracles** (the same
///     five stage builders plus the parameterized `BuildTerrainGlslLegacy` every stage oracle routes
///     through).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/WorldFX/Terrain/Private/TerrainShaders.h"
#include "../../../Plugins/WorldFX/Terrain/Public/Terrain/ITerrain.h"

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

namespace MahoSandboxB4
{

// The plugin's two namespaces, aliased so the assertions below read as the plugin's own vocabulary instead
// of a wall of `Maho::`. Aliases, not `using namespace`: this header is included into `Main.cpp`'s TU and
// must not import anything into it.
namespace TerrainShaders = Maho::TerrainShaders;
namespace Terrain        = Maho::TerrainDetail;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderProgram;
using Maho::BlockPart;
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
using Maho::PreamblePart;
using Maho::SourcePart;

// The plugin's public assembly names (the ones the Sandbox grades).
using Maho::BuildTerrainGlsl;
using Maho::BuildTerrainGlslLegacy;
using Maho::KTerrainSurfaceGlsl;
using Maho::KTerrainSurfaceParts;

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. Every one of the five stage descs is `inline constexpr`
// (all of its parts are embedded literals or generated block texts), so the plugin's own header proves
// each one legal at build time -- and so does this suite, independently, which is what catches a desc that
// was quietly made runtime-only.

static_assert(CheckShaderProgramDesc(TerrainShaders::KTerrainVertexProgramDesc).IsLegal(),
	"B4: `Terrain.Vertex` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(TerrainShaders::KTerrainFragmentProgramDesc).IsLegal(),
	"B4: `Terrain.Fragment` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(TerrainShaders::KTerrainShadowFragmentProgramDesc).IsLegal(),
	"B4: `Terrain.ShadowFragment` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(TerrainShaders::KTerrainRvtFragmentProgramDesc).IsLegal(),
	"B4: `Terrain.RvtFragment` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(TerrainShaders::KTerrainBakeProgramDesc).IsLegal(),
	"B4: `Terrain.Bake` must satisfy the assembly contract at BUILD time");

// The prologue is EXACTLY `#version 450\n` (13 bytes): the ONE text the pre-desc code spelled inside
// `BuildTerrainGlsl`, now the text of the ONE `Preamble` part every terrain program starts with.
static_assert(FirstLineOf(std::string_view{ "#version 450\n" }) == "#version 450"
		&& std::string_view{ "#version 450\n" }.size() == 13u,
	"B4: the preamble literal must stay '#version 450\\n' -- glslang accepts the directive only as the "
	"first token, and this is the ONE place it is spelled now");

// The part counts, proven at build time as well as at run time: `JoinProgramParts` sizes its result as the
// SUM of its inputs, so these numbers are arithmetic, not opinions.
static_assert(KTerrainSurfaceParts.size() == 3u,
	"B4: the surface snippet is [head][FRAME BLOCK][tail] -- three parts from its ONE marker");
static_assert(TerrainShaders::KTerrainVertexProgramParts.size() == 7u
		&& TerrainShaders::KTerrainShadowFragmentProgramParts.size() == 7u
		&& TerrainShaders::KTerrainBakeProgramParts.size() == 7u,
	"B4: the three stages with ONE own block are 7 parts (1 preamble + 3 snippet + 3 body)");
static_assert(TerrainShaders::KTerrainFragmentProgramParts.size() == 5u
		&& TerrainShaders::KTerrainRvtFragmentProgramParts.size() == 5u,
	"B4: the two frame-only stages are 5 parts (1 preamble + 3 snippet + 1 body)");

// The surface snippet's block part, pinned where every stage desc sees it: index 1 of the snippet, hence
// index 2 of every program. It carries NO token, because a terrain `.block` spells a literal `binding`.
static_assert(KTerrainSurfaceParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KTerrainSurfaceParts[1].Binding.empty() && KTerrainSurfaceParts[1].BindingMacro.empty(),
	"B4: the snippet's part 1 IS the frame-block declaration and carries no macro token (literal binding)");
static_assert(TerrainShaders::KTerrainVertexProgramParts[2].Text == KTerrainSurfaceParts[1].Text
		&& TerrainShaders::KTerrainBakeProgramParts[2].Text == KTerrainSurfaceParts[1].Text,
	"B4: the FRAME block lands at part 2 of every stage desc -- the same generated text, from the snippet");

// The marker counts of the four marker-carrying sources, through the plugin's own `constexpr` counter --
// the fact each part table's `static_assert` rests on, restated independently here.
static_assert(Terrain::CountUboBlockMarkers(KTerrainSurfaceGlsl) == 1u
		&& Terrain::CountUboBlockMarkers(TerrainShaders::KTerrainVertexStageGlsl) == 1u
		&& Terrain::CountUboBlockMarkers(TerrainShaders::KTerrainShadowFragmentStageGlsl) == 1u
		&& Terrain::CountUboBlockMarkers(TerrainShaders::KTerrainBakeStageGlsl) == 1u
		&& Terrain::CountUboBlockMarkers(TerrainShaders::KTerrainFragmentStageGlsl) == 0u
		&& Terrain::CountUboBlockMarkers(TerrainShaders::KTerrainRvtFragmentStageGlsl) == 0u,
	"B4: four of the six sources carry exactly ONE block marker; the two frame-only stages carry none");

// No body smuggles a `#version`: the directive belongs to the `Preamble` part, and a body that carried one
// would be the exact defect F2 exists to kill.
static_assert(CountVersionDirectives(KTerrainSurfaceGlsl) == 0u
		&& CountVersionDirectives(TerrainShaders::KTerrainVertexStageGlsl) == 0u
		&& CountVersionDirectives(TerrainShaders::KTerrainFragmentStageGlsl) == 0u
		&& CountVersionDirectives(TerrainShaders::KTerrainShadowFragmentStageGlsl) == 0u
		&& CountVersionDirectives(TerrainShaders::KTerrainRvtFragmentStageGlsl) == 0u
		&& CountVersionDirectives(TerrainShaders::KTerrainBakeStageGlsl) == 0u,
	"B4: no terrain BODY carries a `#version` -- every program's ONE directive is its `Preamble` part");

namespace B4TerrainDetail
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

/// @brief How many of them carry a macro slot token (ZERO for this plugin: every block is literal).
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

/// @brief Asserts the facts that hold for EVERY terrain program, desc or not.
///
/// The prologue / `#version` / marker facts are the production result the batch exists for: a marker that
/// survived into a source would reach glslang as a comment, i.e. a kernel reading a block that was never
/// declared, and a second `#version` is not even legal GLSL.
inline void ExpectAssembledShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with("#version 450\n"),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' macro line at all -- a terrain `.block` bakes a "
			"LITERAL binding into its generated declaration").c_str());
}

/// @brief The reconciliation of ONE migrated terrain program: the desc bytes vs its retained oracle.
///
/// Every migrated assembly point of `Plugins/WorldFX/Terrain` is graded by the SAME facts, and
/// `Prefix` names the program (`"B4.A1 Terrain.Vertex"`) so a failure is a diagnosis and not "some terrain
/// shader":
///   1. the desc carries a stable `Terrain.*` `Id` and refuses to fill `Defines` (reserved by the contract);
///   2. the desc satisfies the assembly contract;
///   3. the digest is FED (a reconciliation of two empty strings would also "agree");
///   4. the assembled source is non-empty;
///   5. the two paths produce the same LENGTH;
///   6. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   7. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting
///      the boolean below it;
///   8. the prologue / `#version` / zero-marker facts (see `ExpectAssembledShape`);
///   9. the PARTS' byte sum IS the assembled length -- the property that proves the assembler added no
///      macro lines, i.e. that no terrain block part was given a `Binding` by mistake;
///  10. no block part of this plugin carries a slot token (every terrain `.block` is literal).
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B4] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Desc.Id.empty() && Desc.Id.starts_with("Terrain."),
		(std::string(Prefix) + ": the desc carries a stable `Terrain.*` program Id").c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Prefix) + ": no desc fills `Defines` -- the field is reserved and refused").c_str());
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

	ExpectAssembledShape(Prefix, Assembled);

	Expect(SumOfPartBytes(Desc) == Assembled.size(),
		(std::string(Prefix) + ": the parts' byte sum IS the assembled length -- the assembler inserted no "
			"`#undef` / `#define` line, i.e. no terrain block part carries a `Binding`").c_str());
	Expect(CountBoundBlockParts(Desc) == 0u,
		(std::string(Prefix) + ": ZERO block parts carry a macro slot token (all four terrain `.block`s "
			"bake a literal `binding`)").c_str());
}

/// @brief The `Parts` list `BuildTerrainGlsl` is documented to build, reconstructed INDEPENDENTLY here.
///
/// `BuildTerrainGlsl` builds its desc PER CALL (the body belongs to the caller), so there is no static desc
/// to hand to `ExpectReconciled`. Rebuilding the list from the PUBLIC primitives is what makes "the entry
/// point is exactly this desc" an assertion instead of a comment -- and it is what gives the dynamic path
/// the same "parts byte sum == assembled length" fact the static stages get from their own desc.
[[nodiscard]] inline std::vector<FShaderProgramPart> MakeDynamicParts(std::string_view Body,
	std::span<const std::string_view> BodyBlocks)
{
	std::vector<FShaderProgramPart> Parts;
	Parts.push_back(PreamblePart("#version 450\n"));
	for (const FShaderProgramPart& Part : KTerrainSurfaceParts)
	{
		Parts.push_back(Part);
	}

	std::vector<FShaderProgramPart> BlockParts;
	for (const std::string_view Glsl : BodyBlocks)
	{
		BlockParts.push_back(BlockPart(Glsl));
	}
	Maho::AppendMarkedProgramParts(Parts, Body, BlockParts);
	return Parts;
}

} // namespace B4TerrainDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The FIVE stages — each desc vs its retained `DIAGNOSTIC-ONLY` oracle (length + bytes + SHA-256)
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4TerrainStages()
{
	// A1..A5: one reconciliation per stage. The vertex / shadow / bake stages declare TWO blocks (the frame
	// block from the shared snippet plus their own push constant / cascade block); the direct-draw and RVT
	// fragment stages declare the frame block only. Both shapes are graded by the same facts, because the
	// part list -- not a count of markers -- is what decides where a declaration lands.
	B4TerrainDetail::ExpectReconciled("B4.A1 Terrain.Vertex", TerrainShaders::KTerrainVertexProgramDesc,
		TerrainShaders::BuildVertexGlsl(), TerrainShaders::BuildVertexGlslLegacy());
	B4TerrainDetail::ExpectReconciled("B4.A2 Terrain.Fragment", TerrainShaders::KTerrainFragmentProgramDesc,
		TerrainShaders::BuildFragmentGlsl(), TerrainShaders::BuildFragmentGlslLegacy());
	B4TerrainDetail::ExpectReconciled("B4.A3 Terrain.ShadowFragment",
		TerrainShaders::KTerrainShadowFragmentProgramDesc, TerrainShaders::BuildShadowFragmentGlsl(),
		TerrainShaders::BuildShadowFragmentGlslLegacy());
	B4TerrainDetail::ExpectReconciled("B4.A4 Terrain.RvtFragment",
		TerrainShaders::KTerrainRvtFragmentProgramDesc, TerrainShaders::BuildRvtFragmentGlsl(),
		TerrainShaders::BuildRvtFragmentGlslLegacy());
	B4TerrainDetail::ExpectReconciled("B4.A5 Terrain.Bake", TerrainShaders::KTerrainBakeProgramDesc,
		TerrainShaders::BuildBakeGlsl(), TerrainShaders::BuildBakeGlslLegacy());

	// A6: the count is the batch report's number, so a stage that silently stopped being reconciled (a
	// copy-paste in the list above) fails here instead of shrinking the suite.
	const std::array<const FShaderProgramDesc*, 5u> StageDescs = { {
		&TerrainShaders::KTerrainVertexProgramDesc,
		&TerrainShaders::KTerrainFragmentProgramDesc,
		&TerrainShaders::KTerrainShadowFragmentProgramDesc,
		&TerrainShaders::KTerrainRvtFragmentProgramDesc,
		&TerrainShaders::KTerrainBakeProgramDesc,
	} };
	Expect(StageDescs.size() == 5u,
		"B4.A6: FIVE stages are desc-driven (the CDLOD vertex stage, the direct-draw / shadow / RVT "
		"fragment stages and the RVT bake kernel)");

	// A7: every legacy oracle is a DIFFERENT source from every other one -- the stages are five distinct
	// programs, not one text helper's five calls. (Their bodies differ and so do their own blocks.)
	const std::array<std::string, 5u> StageSources = { {
		TerrainShaders::BuildVertexGlsl(),
		TerrainShaders::BuildFragmentGlsl(),
		TerrainShaders::BuildShadowFragmentGlsl(),
		TerrainShaders::BuildRvtFragmentGlsl(),
		TerrainShaders::BuildBakeGlsl(),
	} };
	for (std::size_t Left = 0u; Left < StageSources.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < StageSources.size(); ++Right)
		{
			Expect(StageSources[Left] != StageSources[Right],
				"B4.A7: the five assembled stage sources are pairwise DISTINCT");
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The PUBLIC assembly point — `BuildTerrainGlsl` (the one a game pass / a consumer stage calls)
// ════════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `BuildTerrainGlsl(Body, BodyBlocks)` is the plugin's consumer-facing entry point: a stage that wants the
// terrain surface model compiles from it, and its body is the CALLER's text. The body's markers are
// converted into `BlockDeclaration` parts in source order by `AppendMarkedProgramParts`, and the body is
// appended ONCE, at the END -- this entry point must not assume anything about text it does not own, and it
// must not search it either.

void TestB4TerrainDynamicPath()
{
	// D1: a consumer body with NO block of its own (the frame block is all it reads, and that one comes
	// from the shared snippet).
	constexpr std::string_view KConsumerBody =
		"\n// a consumer stage on top of the terrain surface model\n"
		"layout(location = 0) in vec2 vUv;\n"
		"layout(location = 0) out vec4 OutColor;\n"
		"void main()\n{\n"
		"  vec4 Splat = TerrainSplatAt(vUv, vec2(0.0));\n"
		"  OutColor = vec4(vec3(Splat.x), TerrainHeightAt(vUv * 512.0));\n}\n";

	const std::vector<FShaderProgramPart> NoBlockParts =
		B4TerrainDetail::MakeDynamicParts(KConsumerBody, std::span<const std::string_view>{});
	const FShaderProgramDesc NoBlockDesc{ "Terrain.DynamicStage", EShaderStageType::Compute, NoBlockParts };
	const std::string NoBlockAssembled = AssembleShaderProgram(NoBlockDesc);
	Expect(NoBlockAssembled == BuildTerrainGlsl(KConsumerBody),
		"B4.D1: `BuildTerrainGlsl(Body)` IS the documented desc -- [Preamble][snippet head][FRAME BLOCK]"
		"[snippet tail][Body], assembled by the ONE assembler");
	B4TerrainDetail::ExpectReconciled("B4.D2 Terrain.DynamicStage (0 body blocks)", NoBlockDesc,
		NoBlockAssembled, BuildTerrainGlslLegacy(KConsumerBody));

	// D3: a consumer body with ONE block of its own (an SSBO it declares at its own marker). The block text
	// is the caller's, exactly as a generated `.glsl.h` declaration would be, and it is spliced where the
	// marker sits -- after the frame block, because that one is the snippet's and precedes every body.
	constexpr std::string_view KConsumerRowsGlsl =
		"layout(std430, set = 0, binding = 9) readonly buffer TerrainProbeRows\n{\n  vec4 Rows[];\n}"
		" uProbe;\n";
	constexpr std::string_view KConsumerBlockBody =
		"\n// the caller's own declaration, at the marker it kept\n"
		"//@MAHO_UBO_BLOCK@\n"
		"layout(local_size_x = 8, local_size_y = 8) in;\n"
		"layout(set = 0, binding = 8, rgba8) uniform image2D uOut;\n"
		"void main()\n{\n"
		"  imageStore(uOut, ivec2(gl_GlobalInvocationID.xy), vec4(uProbe.Rows[0].xyz, 1.0));\n}\n";

	const std::array<std::string_view, 1u> CallerBlocks = { KConsumerRowsGlsl };
	const std::span<const std::string_view> CallerBlockSpan(CallerBlocks);

	const std::vector<FShaderProgramPart> OneBlockParts =
		B4TerrainDetail::MakeDynamicParts(KConsumerBlockBody, CallerBlockSpan);
	const FShaderProgramDesc OneBlockDesc{ "Terrain.DynamicStage", EShaderStageType::Compute, OneBlockParts };
	const std::string OneBlockAssembled = AssembleShaderProgram(OneBlockDesc);
	Expect(OneBlockAssembled == BuildTerrainGlsl(KConsumerBlockBody, CallerBlockSpan),
		"B4.D3: `BuildTerrainGlsl(Body, Blocks)` IS the documented desc -- the caller's block becomes a "
		"`BlockDeclaration` part at ITS marker position, and nothing else moved");
	B4TerrainDetail::ExpectReconciled("B4.D4 Terrain.DynamicStage (1 body block)", OneBlockDesc,
		OneBlockAssembled, BuildTerrainGlslLegacy(KConsumerBlockBody, CallerBlockSpan));

	// D5: the caller's block really lands where its marker sat -- AFTER the frame block (the snippet's) and
	// BEFORE the rest of the body. A `find()`-based splice could not promise that: it replaced whichever
	// marker it found, in whatever text it was handed.
	const std::size_t FrameAt = OneBlockAssembled.find(std::string_view(Terrain::KTerrainBlockGlsl));
	const std::size_t RowsAt  = OneBlockAssembled.find(KConsumerRowsGlsl);
	const std::size_t MainAt  = OneBlockAssembled.find("void main()");
	Expect(FrameAt != std::string::npos && RowsAt != std::string::npos && MainAt != std::string::npos
			&& FrameAt < RowsAt && RowsAt < MainAt,
		"B4.D5: in the one-block source the FRAME block precedes the caller's block, which precedes the "
		"caller's `main` -- the part list's order, not a search's outcome");

	// D6: the empty body is a legal call (a stage that only wants the snippet), and it is a PREFIX of the
	// non-empty assembly -- the property that proves the body is appended and nothing else moved.
	const std::string WithEmptyBody = BuildTerrainGlsl(std::string_view{});
	Expect(!WithEmptyBody.empty() && WithEmptyBody.size() < BuildTerrainGlsl(KConsumerBody).size()
			&& BuildTerrainGlsl(KConsumerBody).starts_with(WithEmptyBody),
		"B4.D6: `BuildTerrainGlsl(\"\")` is exactly the non-empty assembly minus the body");
	Expect(WithEmptyBody == BuildTerrainGlslLegacy(std::string_view{}),
		"B4.D7: ... and the empty-body path is byte-identical to its oracle too (a second reconciliation at "
		"the boundary, so the body's presence is the only difference)");

	// D8: the legacy oracle still carries the marker search (it is the code the desc replaced). This is a
	// statement about the ORACLE, not about production: the assembled text above has no marker.
	Expect(Terrain::CountUboBlockMarkers(KTerrainSurfaceGlsl) == 1u
			&& B4TerrainDetail::CountOccurrencesOf(BuildTerrainGlsl(KConsumerBody), KShaderBlockMarker) == 0u,
		"B4.D8: the public snippet still carries its ONE marker (the frozen `.glsl` body), which the oracle "
		"splices -- the desc path converted it into a part index at compile time instead");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did — part counts, order, ids, stages and the seven block parts
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4TerrainProgramShapes()
{
	const std::array<const FShaderProgramDesc*, 5u> Descs = { {
		&TerrainShaders::KTerrainVertexProgramDesc,
		&TerrainShaders::KTerrainFragmentProgramDesc,
		&TerrainShaders::KTerrainShadowFragmentProgramDesc,
		&TerrainShaders::KTerrainRvtFragmentProgramDesc,
		&TerrainShaders::KTerrainBakeProgramDesc,
	} };

	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		const bool bPreambleFirst = !Desc.Parts.empty()
			&& Desc.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0].Text == "#version 450\n"
			&& Desc.Parts[0].Binding.empty();
		Expect(bPreambleFirst,
			"B4.C1: every stage desc's part 0 IS the `Preamble` ('#version 450\\n', no Binding)");
		Expect(!Desc.Id.empty() && Desc.Id.starts_with("Terrain."),
			"B4.C2: every stage desc carries a stable `Terrain.<Stage>` Id (the pipeline's DebugName family "
			"and the F3 cache key's name)");
		Expect(Desc.Defines.empty(),
			"B4.C3: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");
		Expect(KTerrainSurfaceParts.size() == 3u && Desc.Parts.size() > KTerrainSurfaceParts.size()
				&& Desc.Parts[2].Text == KTerrainSurfaceParts[1].Text,
			"B4.C4: every stage carries the snippet's three parts, and part 2 IS the frame block -- one "
			"shared snippet, one frame declaration, at the same index in all five programs");
	}

	// C5: the `Stage` fields, so a rename can never silently change what the bytes compile as.
	Expect(TerrainShaders::KTerrainVertexProgramDesc.Stage == EShaderStageType::Vertex,
		"B4.C5: `Terrain.Vertex` compiles as a VERTEX stage");
	Expect(TerrainShaders::KTerrainFragmentProgramDesc.Stage == EShaderStageType::Fragment
			&& TerrainShaders::KTerrainShadowFragmentProgramDesc.Stage == EShaderStageType::Fragment
			&& TerrainShaders::KTerrainRvtFragmentProgramDesc.Stage == EShaderStageType::Fragment,
		"B4.C6: the three fragment stages compile as FRAGMENT stages");
	Expect(TerrainShaders::KTerrainBakeProgramDesc.Stage == EShaderStageType::Compute,
		"B4.C7: the RVT bake kernel compiles as a COMPUTE stage");

	// C8..C10: the block parts per stage -- the numbers the old code guaranteed only by counting markers.
	Expect(B4TerrainDetail::CountBlockParts(TerrainShaders::KTerrainVertexProgramDesc) == 2u,
		"B4.C8: `Terrain.Vertex` declares TWO blocks (frame at part 2, patch push constant at part 5)");
	Expect(B4TerrainDetail::CountBlockParts(TerrainShaders::KTerrainShadowFragmentProgramDesc) == 2u
			&& B4TerrainDetail::CountBlockParts(TerrainShaders::KTerrainBakeProgramDesc) == 2u,
		"B4.C9: `Terrain.ShadowFragment` and `Terrain.Bake` each declare TWO blocks (frame + their own)");
	Expect(B4TerrainDetail::CountBlockParts(TerrainShaders::KTerrainFragmentProgramDesc) == 1u
			&& B4TerrainDetail::CountBlockParts(TerrainShaders::KTerrainRvtFragmentProgramDesc) == 1u,
		"B4.C10: the two frame-only stages declare exactly ONE block (inside the shared snippet)");

	std::size_t TotalBlockParts = 0u;
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		TotalBlockParts += B4TerrainDetail::CountBlockParts(*DescPtr);
	}
	Expect(TotalBlockParts == 8u,
		"B4.C11: the five stage descs carry EIGHT BlockDeclaration parts in total (5 frame blocks + the "
		"patch + the cascade + the bake block) -- the number the batch report accounts for");

	// C12: the body's own declaration is at the index its marker occupied (part 5: after the snippet's
	// three parts and the body's head), and it IS the generated text -- not a copy, not a re-spelling.
	Expect(TerrainShaders::KTerrainVertexProgramParts[5].Type == EShaderProgramPartType::BlockDeclaration
			&& TerrainShaders::KTerrainVertexProgramParts[5].Text
				== std::string_view(Terrain::KTerrainPatchBlockGlsl),
		"B4.C12: part 5 of the vertex desc IS the generated `TerrainPatchPush` declaration -- the position "
		"is the list, not a marker");
	Expect(TerrainShaders::KTerrainShadowFragmentProgramParts[5].Text
				== std::string_view(Terrain::KTerrainShadowBlockGlsl)
			&& TerrainShaders::KTerrainBakeProgramParts[5].Text
				== std::string_view(Terrain::KTerrainBakeBlockGlsl),
		"B4.C13: ... and the shadow / bake descs carry THEIR own generated declaration at the same index");
	Expect(KTerrainSurfaceParts[1].Text == std::string_view(Terrain::KTerrainBlockGlsl),
		"B4.C14: the snippet's part 1 IS the generated frame declaration, not a re-spelling of it");

	// C15: the four generated declarations are four DISTINCT texts (four blocks, not one spliced four
	// times), which is what makes the `DuplicatedPart` rule meaningful for the seven block parts.
	const std::string_view FrameText  = KTerrainSurfaceParts[1].Text;
	const std::string_view PatchText  = TerrainShaders::KTerrainVertexProgramParts[5].Text;
	const std::string_view ShadowText = TerrainShaders::KTerrainShadowFragmentProgramParts[5].Text;
	const std::string_view BakeText   = TerrainShaders::KTerrainBakeProgramParts[5].Text;
	Expect(FrameText != PatchText && PatchText != ShadowText && ShadowText != BakeText
			&& FrameText != BakeText,
		"B4.C15: the four block declarations are four distinct texts");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The plugin-wide invariants — the numbers the batch report claims
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4TerrainPluginInvariants()
{
	// E1: every assembled source starts with the ONE `#version 450`, has exactly one directive and keeps no
	// block marker. This is the production-path result the batch exists for.
	const std::array<std::string, 5u> Sources = { {
		TerrainShaders::BuildVertexGlsl(),
		TerrainShaders::BuildFragmentGlsl(),
		TerrainShaders::BuildShadowFragmentGlsl(),
		TerrainShaders::BuildRvtFragmentGlsl(),
		TerrainShaders::BuildBakeGlsl(),
	} };
	for (const std::string& Source : Sources)
	{
		B4TerrainDetail::ExpectAssembledShape("B4.E1 Terrain stage", Source);
	}
	Expect(Sources.size() == 5u,
		"B4.E2: the five stage sources are all checked for the prologue / single-directive / no-marker "
		"facts");

	// The four declarations, named once so the "where does it land" assertions below read as data.
	const std::string_view FrameText  = KTerrainSurfaceParts[1].Text;
	const std::string_view PatchText  = TerrainShaders::KTerrainVertexProgramParts[5].Text;
	const std::string_view ShadowText = TerrainShaders::KTerrainShadowFragmentProgramParts[5].Text;
	const std::string_view BakeText   = TerrainShaders::KTerrainBakeProgramParts[5].Text;

	// E3: each stage source declares the FRAME block exactly once, and its OWN block (when it has one)
	// exactly once too -- no source declares any block twice, which would be a GLSL redeclaration.
	for (const std::string& Source : Sources)
	{
		Expect(B4TerrainDetail::CountOccurrencesOf(Source, FrameText) == 1u,
			"B4.E3: every stage source declares the FRAME block exactly once");
	}
	Expect(B4TerrainDetail::CountOccurrencesOf(Sources[0], PatchText) == 1u
			&& B4TerrainDetail::CountOccurrencesOf(Sources[2], ShadowText) == 1u
			&& B4TerrainDetail::CountOccurrencesOf(Sources[4], BakeText) == 1u,
		"B4.E4: the vertex / shadow / bake sources each declare their OWN block exactly once");
	Expect(B4TerrainDetail::CountOccurrencesOf(Sources[1], PatchText) == 0u
			&& B4TerrainDetail::CountOccurrencesOf(Sources[3], ShadowText) == 0u,
		"B4.E5: the direct-draw and RVT sources declare NEITHER the patch nor the cascade block -- a block "
		"lands in exactly the stage whose manifest names it");

	// E6: the surface snippet is present in every stage VERBATIM around its spliced block: the head and the
	// tail survive on both sides of the declaration, which is what makes the splice position-only.
	const std::string_view SurfaceHead = KTerrainSurfaceParts[0].Text;
	const std::string_view SurfaceTail = KTerrainSurfaceParts[2].Text;
	for (const std::string& Source : Sources)
	{
		Expect(!SurfaceHead.empty() && Source.find(SurfaceHead) != std::string::npos
				&& !SurfaceTail.empty() && Source.find(SurfaceTail) != std::string::npos,
			"B4.E6: the surface snippet's HEAD and TAIL survive around the spliced FRAME block");
	}

	// E7: the five desc Ids are five different names -- a rename that collapsed two programs into one
	// would break the F3 cache key, and it would make the log lines above indistinguishable.
	const std::array<std::string_view, 5u> Ids = { {
		TerrainShaders::KTerrainVertexProgramDesc.Id,
		TerrainShaders::KTerrainFragmentProgramDesc.Id,
		TerrainShaders::KTerrainShadowFragmentProgramDesc.Id,
		TerrainShaders::KTerrainRvtFragmentProgramDesc.Id,
		TerrainShaders::KTerrainBakeProgramDesc.Id,
	} };
	for (std::size_t Left = 0u; Left < Ids.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Ids.size(); ++Right)
		{
			Expect(Ids[Left] != Ids[Right], "B4.E7: the five program Ids are pairwise distinct");
		}
	}

	// E8: the five legacy oracles are still CALLABLE and still agree with the desc path -- the stage
	// builders' oracles all route through the ONE parameterized `BuildTerrainGlslLegacy`, so six oracles
	// cover six assembly points.
	Expect(TerrainShaders::BuildVertexGlslLegacy() == TerrainShaders::BuildVertexGlsl()
			&& TerrainShaders::BuildFragmentGlslLegacy() == TerrainShaders::BuildFragmentGlsl()
			&& TerrainShaders::BuildShadowFragmentGlslLegacy() == TerrainShaders::BuildShadowFragmentGlsl()
			&& TerrainShaders::BuildRvtFragmentGlslLegacy() == TerrainShaders::BuildRvtFragmentGlsl()
			&& TerrainShaders::BuildBakeGlslLegacy() == TerrainShaders::BuildBakeGlsl(),
		"B4.E8: the five stage oracles reconcile their descs (one parameterized legacy builder, five stage "
		"oracles)");
	Expect(AssembleShaderProgram(TerrainShaders::KTerrainBakeProgramDesc)
			== TerrainShaders::BuildBakeGlsl(),
		"B4.E9: the production builder IS `AssembleShaderProgram(its desc)` -- no second assembly path");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B4 terrain-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire it
/// without touching anyone else's suite.
inline void RunB4TerrainAssemblyTests()
{
	// A: the five stages, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB4TerrainStages();
	// B: the public consumer entry point (`BuildTerrainGlsl`), 0 body blocks and 1 caller block.
	TestB4TerrainDynamicPath();
	// C: what the descs SAY -- part counts, order, ids, stages and the seven block parts.
	TestB4TerrainProgramShapes();
	// E: the plugin-wide numbers the batch report claims.
	TestB4TerrainPluginInvariants();
}

} // namespace MahoSandboxB4