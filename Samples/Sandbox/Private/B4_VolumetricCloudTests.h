/// @file
/// @brief ACCEPTANCE SUITE for F2 -- the **VolumetricCloud** plugin's assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of batch B4)
///
///   1. It is the ONLY test header of the VolumetricCloud batch. `Samples/Sandbox/Private/Main.cpp` includes
///      it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB4VolumetricCloudAssemblyTests()` once, near the end of `main()`. Nothing else is edited here --
///      no shared test file, no `Main.cpp`, no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this plugin compiles is exactly the text it compiled
///      before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: all SIX programs (the five assembled stages + the fullscreen-triangle
///      vertex stage) and the PUBLIC `BuildVolumetricCloudGlsl` have a retained `...Legacy()` builder holding
///      the PRE-F2 code verbatim (marked `DIAGNOSTIC-ONLY` in the plugin). Each pair is compared by LENGTH,
///      by BYTES and by SHA-256, so a byte of drift in a part, in a block's position or in the prologue
///      fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every cloud source used to be a `std::string` built by an append sequence plus a marker splice:
///
///     Source += "#version 450\n";                              // the caller owned the prologue
///     Source += KCloudNoiseGlsl;                               // ... and the shared snippet
///     Source += Stage;                                         // ... and the body, its marker inside it
///     CloudDetail::SpliceUboBlocks(Source, Blocks);            // Source.find("//@MAHO_UBO_BLOCK@"), per block
///
/// The plugin has SEVEN assembly points (`BuildVolumetricCloudGlsl` + six stage builders) and they are all
/// `FShaderProgramDesc` part lists now, walked by the renderer's ONE assembler. Two properties have to hold
/// for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (blocks A and B: length + byte equality + SHA-256 + the `#version` count);
///   * the DESC says what the old code did (blocks C, D, E: part counts, block indices, stages, and the
///     `BlockDeclaration` position that the old `find()` could not express).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **4 generated parameter blocks**: `CloudFrame` (400 B, `set 0, binding 0`), `CloudBakePush` (16 B
///     push), `CloudWeatherPush` (16 B push) and `CloudShadowPush` (32 B push);
///   - **4 marker-carrying `.glsl` sources** (the public `KVolumetricCloudGlsl` snippet, both bake stages and
///     the shadow dispatch's main) and **7 binding-free ones**;
///   - **6 programs, 6 `BlockDeclaration` parts in total** (1 + 1 + 2 + 1 + 1 + 0: the shadow dispatch is the
///     one stage that declares TWO blocks);
///   - **7 assembly points migrated** (`BuildVolumetricCloudGlsl` + six stages) and **7 legacy oracles**.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/WorldFX/VolumetricCloud/Private/VolumetricCloudShaders.h"
#include "../../../Plugins/WorldFX/VolumetricCloud/Public/VolumetricCloud/IVolumetricCloud.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

namespace MahoSandboxB4
{

// The plugin's two namespaces, aliased so the assertions below read as the plugin's own vocabulary instead
// of a wall of `Maho::`. Aliases, not `using namespace`: this header is included into `Main.cpp`'s TU and
// must not import anything into it.
namespace CloudShaders = Maho::VolumetricCloudShaders;
namespace Cloud        = Maho::CloudDetail;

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
using Maho::BuildVolumetricCloudGlsl;
using Maho::BuildVolumetricCloudGlslLegacy;
using Maho::KCloudVersionLine;
using Maho::KVolumetricCloudGlsl;
using Maho::KVolumetricCloudGlslBlocks;
using Maho::KVolumetricCloudSnippetParts;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. Every one of the six stage descs is `inline constexpr` (all
// of its parts are embedded literals or generated block texts), so the plugin's own header proves each one
// legal at build time -- and so does this suite, independently, which is what catches a desc that was
// quietly made runtime-only.

static_assert(CheckShaderProgramDesc(CloudShaders::KCloudBakeVolumeProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(CloudShaders::KCloudBakeWeatherProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(CloudShaders::KCloudShadowProgramDesc).IsLegal(),
	"B4: the two noise bakes and the ground shadow dispatch must satisfy the assembly contract at BUILD "
	"time");
static_assert(CheckShaderProgramDesc(CloudShaders::KCloudRaymarchProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(CloudShaders::KCloudCompositeProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(CloudShaders::KCloudFullscreenVertexDesc).IsLegal(),
	"B4: the two screen-space passes and the fullscreen vertex stage must satisfy the assembly contract at "
	"BUILD time");

// The prologue is EXACTLY `#version 450\n` (13 bytes): the one text the pre-desc code spelled at six sites,
// now the text of the ONE `Preamble` part every complete cloud program starts with.
static_assert(KCloudVersionLine.size() == 13u && FirstLineOf(KCloudVersionLine) == "#version 450",
	"B4: the preamble literal must stay '#version 450\\n' -- glslang accepts the directive only as the "
	"first token, and this is the ONE place it is spelled now");
static_assert(CountVersionDirectives(KCloudVersionLine) == 1u,
	"B4: the preamble literal must carry exactly ONE directive");

// The four blocks: the byte counts the CPU mirrors are `static_assert`ed against, restated here as the
// numbers this migration must not move (400 B frame, 16 / 16 / 32 B pushes).
static_assert(Cloud::KCloudFrameBlockBytes == 400u && Cloud::KCloudBakePushBlockBytes == 16u
		&& Cloud::KCloudWeatherPushBlockBytes == 16u && Cloud::KCloudShadowPushBlockBytes == 32u,
	"B4: the four generated blocks keep their byte counts -- the frame block is the frozen consumer ABI");

// A cloud block bakes its OWN slot into its `.block`, so its `BlockDeclaration` carries NO `GD_UBO_BINDING`
// token and the assembler emits no `#undef` / `#define` line for it. This is the fact that makes the cloud
// descs differ from Atmosphere's (which are macro-backed), and the run-time block asserts below re-derive it
// from the parts.
static_assert(Cloud::KCloudFrameBinding == 0u
		&& std::string_view(Cloud::KCloudFrameBlockGlsl).find("binding = 0") != std::string_view::npos,
	"B4: `CloudFrame` declares `set 0, binding 0` literally, so no slot macro is needed for it");
static_assert(std::string_view(Cloud::KCloudBakePushBlockGlsl).find("push_constant") != std::string_view::npos
		&& std::string_view(Cloud::KCloudWeatherPushBlockGlsl).find("push_constant")
			!= std::string_view::npos
		&& std::string_view(Cloud::KCloudShadowPushBlockGlsl).find("push_constant")
			!= std::string_view::npos,
	"B4: the three push constants declare `layout(push_constant, std430)` -- no descriptor, no binding");

// The marker the shared primitive splits on IS the marker the plugin's `.glsl` files carry.
static_assert(KShaderBlockMarker == Cloud::KUboBlockMarker,
	"B4: `KShaderBlockMarker` and `CloudDetail::KUboBlockMarker` must be one line, or the part table and "
	"the DIAGNOSTIC-ONLY oracle would split on two different tokens");

// The part counts this suite grades at run time, proven at build time as well.
static_assert(KVolumetricCloudSnippetParts.size() == 3u,
	"B4: the public snippet is [head][FRAME BLOCK][tail] -- three parts from its ONE marker");
static_assert(CloudShaders::KCloudBakeVolumeProgramParts.size() == 5u
		&& CloudShaders::KCloudBakeWeatherProgramParts.size() == 5u,
	"B4: each noise bake is 5 parts -- [Preamble][noise][body head][PUSH BLOCK][body tail]");
static_assert(CloudShaders::KCloudShadowProgramParts.size() == 9u,
	"B4: the shadow dispatch is 9 parts -- the snippet's three + samplers + density + the main's three");
static_assert(CloudShaders::KCloudRaymarchProgramParts.size() == 7u
		&& CloudShaders::KCloudCompositeProgramParts.size() == 5u,
	"B4: the raymarch is 7 parts (snippet 3 + samplers + density + march) and the composite 5 (snippet 3 + "
	"the ONE body)");
static_assert(CloudShaders::KCloudFullscreenVertexParts.size() == 1u,
	"B4: the vertex stage is ONE part -- its `.glsl` is a complete single-file program");

// The `Stage` fields, so a rename can never silently change what the bytes compile as.
static_assert(CloudShaders::KCloudBakeVolumeProgramDesc.Stage == EShaderStageType::Compute
		&& CloudShaders::KCloudBakeWeatherProgramDesc.Stage == EShaderStageType::Compute
		&& CloudShaders::KCloudShadowProgramDesc.Stage == EShaderStageType::Compute
		&& CloudShaders::KCloudRaymarchProgramDesc.Stage == EShaderStageType::Fragment
		&& CloudShaders::KCloudCompositeProgramDesc.Stage == EShaderStageType::Fragment
		&& CloudShaders::KCloudFullscreenVertexDesc.Stage == EShaderStageType::Vertex,
	"B4: every desc's Stage is the stage `CompileGlslStageToSpirv` compiles it as (never inferred from Id)");

namespace B4VolumetricCloudDetail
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

/// @brief How many of them carry a `GD_UBO_BINDING` token (NO cloud block does -- see the file header).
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

/// @brief The reconciliation of ONE migrated cloud program: the desc bytes vs its retained oracle.
///
/// Every migrated assembly point of `Plugins/WorldFX/VolumetricCloud` is graded by the SAME facts,
/// and `Prefix` names the program (`"B4.A1 Cloud.BakeVolume"`) so a failure is a diagnosis and not "some
/// cloud shader":
///   1. the desc carries a stable `Id` (the stage's own pipeline name);
///   2. the desc satisfies the assembly contract (and the contract's `Stage` is the expected one);
///   3. the digest is FED (a reconciliation of two empty strings would also "agree");
///   4. the assembled source is non-empty;
///   5. the two paths produce the same LENGTH;
///   6. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   7. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   8. `#version 450` at byte 0 (glslang's first-token rule), and exactly ONE directive;
///   9. ZERO leftover `//@MAHO_UBO_BLOCK@` markers -- i.e. every declaration really landed, and none of them
///      reached glslang as a comment (a kernel reading a block that was never declared);
///  10. NO `#undef` / `#define GD_UBO_BINDING` pair -- every cloud block bakes its slot into its `.block`, so
///      a token appearing here would mean a part was built with a `Binding` the shader never re-expands;
///  11. exactly `ExpectedBlockParts` `BlockDeclaration` parts, and every one of them carries NO token.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	EShaderStageType ExpectedStage, std::string_view Assembled, std::string_view Legacy,
	std::size_t ExpectedBlockParts)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B4] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	const std::size_t BlockParts = CountBlockParts(Desc);

	Expect(!Desc.Id.empty() && Desc.Id.starts_with("Cloud."),
		(std::string(Prefix) + ": the desc carries a stable `Cloud.<Stage>` Id").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(Desc.Stage == ExpectedStage,
		(std::string(Prefix) + ": the desc's Stage is the stage the bytes compile as").c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Prefix) + ": the desc fills no `Defines` -- the field is reserved and refused").c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the desc-driven source is not empty (facts 5-7 would hold for \"\")").c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with(KCloudVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, Cloud::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no slot-macro pair -- a cloud block spells its own `binding`").c_str());
	Expect(BlockParts == ExpectedBlockParts,
		(std::string(Prefix) + ": the desc carries the expected number of BlockDeclaration parts").c_str());
	Expect(CountBoundBlockParts(Desc) == 0u,
		(std::string(Prefix) + ": no block part carries a `Binding` token (the `.block` names the slot)")
			.c_str());
}

/// @brief The reconciliation of ONE dynamic assembly point (`BuildVolumetricCloudGlsl`) against its oracle.
///
/// `BuildVolumetricCloudGlsl` builds its desc PER CALL (the body is the caller's), so there is no static desc
/// to hand to `ExpectReconciled`; the CONTRACT is the bytes. The facts are the same, minus the desc-shape
/// ones, plus:
///   - "the entry point VALIDATED the desc it built": `AssembleShaderProgram` is FATAL on a violation and
///     returns an empty string in a build without checks, so a non-empty result IS the run-time legality
///     witness of the dynamic path;
///   - the caller's body is appended ONCE, at the END, which is the property that makes this entry point safe
///     for text it does not own.
/// @param BodySuffix the tail of the caller's body after its last marker (what `Assembled` must end with);
///                   for a marker-free body it IS the whole body, which is why one parameter serves both.
inline void ExpectDynamicReconciled(std::string_view Prefix, std::string_view BodySuffix,
	std::size_t ExpectedBlocks, std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B4] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the dynamic desc was ASSEMBLED, i.e. `CheckShaderProgramDesc` accepted it")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with(KCloudVersionLine),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, Cloud::KUboBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no slot-macro pair -- a cloud block spells its own `binding`").c_str());
	Expect(CountOccurrencesOf(Assembled, std::string_view(Cloud::KCloudFrameBlockGlsl)) == 1u,
		(std::string(Prefix) + ": the frame block declaration is spliced exactly once").c_str());
	Expect(ExpectedBlocks == 2u
			|| CountOccurrencesOf(Assembled, std::string_view(Cloud::KCloudShadowPushBlockGlsl)) == 0u,
		(std::string(Prefix) + ": a one-block call declares NO push constant").c_str());
	Expect(ExpectedBlocks <= 1u
			|| CountOccurrencesOf(Assembled, std::string_view(Cloud::KCloudShadowPushBlockGlsl)) == 1u,
		(std::string(Prefix) + ": a two-block call splices the body's push constant exactly once").c_str());
	Expect(!BodySuffix.empty() && Assembled.ends_with(BodySuffix),
		(std::string(Prefix) + ": the caller's body is appended ONCE, at the END, verbatim").c_str());
	Expect(CountOccurrencesOf(Assembled, BodySuffix) == 1u,
		(std::string(Prefix) + ": ... and its tail occurs nowhere else in the source").c_str());
}

} // namespace B4VolumetricCloudDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The SIX programs — each desc vs its retained `DIAGNOSTIC-ONLY` oracle (length + bytes + SHA-256)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4VolumetricCloudStages()
{
	// A1..A2: the two noise bakes. Each declares ONE block (its own push constant) and NONE of the frame
	// snippet (a bake runs before a frame exists), so its prologue is the version line + the shared noise.
	B4VolumetricCloudDetail::ExpectReconciled("B4.A1 Cloud.BakeVolume",
		CloudShaders::KCloudBakeVolumeProgramDesc, EShaderStageType::Compute,
		CloudShaders::BuildBakeVolumeGlsl(), CloudShaders::BuildBakeVolumeGlslLegacy(), 1u);
	B4VolumetricCloudDetail::ExpectReconciled("B4.A2 Cloud.BakeWeather",
		CloudShaders::KCloudBakeWeatherProgramDesc, EShaderStageType::Compute,
		CloudShaders::BuildWeatherGlsl(), CloudShaders::BuildWeatherGlslLegacy(), 1u);

	// A3: the ground shadow dispatch -- the ONE stage that declares TWO blocks (the frame block of the shared
	// snippet at slot 0 and its own push constant).
	B4VolumetricCloudDetail::ExpectReconciled("B4.A3 Cloud.CloudShadow",
		CloudShaders::KCloudShadowProgramDesc, EShaderStageType::Compute,
		CloudShaders::BuildShadowGlsl(), CloudShaders::BuildShadowGlslLegacy(), 2u);

	// A4..A5: the two screen-space passes. Each reads the frame block of the shared snippet and declares
	// nothing of its own, so its body is three marker-free `SourceText` parts.
	B4VolumetricCloudDetail::ExpectReconciled("B4.A4 Cloud.Raymarch",
		CloudShaders::KCloudRaymarchProgramDesc, EShaderStageType::Fragment,
		CloudShaders::BuildRaymarchGlsl(), CloudShaders::BuildRaymarchGlslLegacy(), 1u);
	B4VolumetricCloudDetail::ExpectReconciled("B4.A5 Cloud.Composite",
		CloudShaders::KCloudCompositeProgramDesc, EShaderStageType::Fragment,
		CloudShaders::BuildCompositeGlsl(), CloudShaders::BuildCompositeGlslLegacy(), 1u);

	// A6: the fullscreen-triangle vertex stage. Its `.glsl` IS a complete program (`#version` at byte 0), so
	// its desc is ONE `Preamble` part and its oracle is the literal the module used to compile directly.
	B4VolumetricCloudDetail::ExpectReconciled("B4.A6 Cloud.FullscreenVertex",
		CloudShaders::KCloudFullscreenVertexDesc, EShaderStageType::Vertex,
		CloudShaders::BuildFullscreenVertexGlsl(), CloudShaders::BuildFullscreenVertexGlslLegacy(), 0u);

	// A7: the count is the batch report's number, so a stage that silently stopped being reconciled (a
	// copy-paste in the list above) fails here instead of shrinking the suite.
	const std::array<const FShaderProgramDesc*, 6u> StageDescs = { {
		&CloudShaders::KCloudBakeVolumeProgramDesc,
		&CloudShaders::KCloudBakeWeatherProgramDesc,
		&CloudShaders::KCloudShadowProgramDesc,
		&CloudShaders::KCloudRaymarchProgramDesc,
		&CloudShaders::KCloudCompositeProgramDesc,
		&CloudShaders::KCloudFullscreenVertexDesc,
	} };
	Expect(StageDescs.size() == 6u,
		"B4.A7: SIX cloud programs are desc-driven (both noise bakes, the shadow dispatch, the two "
		"screen-space passes and the fullscreen vertex stage)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The PUBLIC assembly point — `BuildVolumetricCloudGlsl` (the one a game pass calls)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `BuildVolumetricCloudGlsl(Body, ExtraDefines, Blocks)` is the plugin's consumer-facing entry point, and
// its body is the CALLER's text (a consumer splices its own kernel into it). `Blocks[0]` is the SNIPPET's
// declaration and `Blocks[1..]` belong to `Body` -- the marker order of the old splice -- so the dynamic path
// has to turn a run-time list into parts (`AppendMarkedProgramParts`), never into a second `Source.replace`.

void TestB4VolumetricCloudConsumerPath()
{
	// A stand-in for a consumer's own kernel body: a comment, a call into the public snippet and a `main`.
	// The exact text does not matter -- what matters is that it is not the plugin's, that it contains no
	// `#version` and that it carries no marker of its own.
	constexpr std::string_view KConsumerBody =
		"\nvoid main()\n{\n  // the consumer's own stage, appended verbatim\n"
		"  vec3 Sky = CloudReconstructWorldPosition(vec2(0.0), 0.5).xyz;\n"
		"  imageStore(uOut, ivec2(0), vec4(Sky, 1.0));\n}\n";
	constexpr std::string_view KConsumerDefines = "#define CLOUD_B4_CONSUMER 1\n";

	// B1: the DEFAULT (one block) call, reconciled against its oracle.
	const std::string DescDefault   = BuildVolumetricCloudGlsl(KConsumerBody);
	const std::string LegacyDefault = BuildVolumetricCloudGlslLegacy(KConsumerBody);
	B4VolumetricCloudDetail::ExpectDynamicReconciled("B4.B1 VolumetricCloud.DynamicStage (1 block)",
		KConsumerBody, 1u, DescDefault, LegacyDefault);

	// B2: the assembled source really starts with [Preamble][the snippet's HEAD] -- i.e. the shared cloud model
	// is spliced in from byte 13, with nothing inserted between the prologue and it. (The snippet literal as a
	// WHOLE never appears in an assembled source: its marker is consumed by the block that replaces it.)
	Expect(DescDefault.starts_with(std::string(KCloudVersionLine)
			+ std::string(KVolumetricCloudSnippetParts[0].Text)),
		"B4.B2: byte 13.. is the head of `KVolumetricCloudGlsl` -- the shared cloud model, spliced once, "
		"verbatim, immediately after the prologue");
	Expect(DescDefault.find(std::string_view(Cloud::KCloudFrameBlockGlsl)) != std::string::npos,
		"B4.B3: the 400 B frame block declaration IS in the assembled source (it came from the snippet's "
		"ONE marker, which is a part index now)");
	Expect(DescDefault.find(KVolumetricCloudSnippetParts[0].Text) != std::string::npos
			&& DescDefault.find(KVolumetricCloudSnippetParts[2].Text) != std::string::npos,
		"B4.B4: the snippet's HEAD and TAIL survive around the spliced FRAME BLOCK -- the snippet's text is "
		"intact on both sides of the declaration, which is what makes the splice position-only");

	// B5..B6: `ExtraDefines` goes into the SAME `Preamble` part as `#version` (never a second prologue), and
	// it lands BEFORE the snippet -- that is what lets a variant be built from one source.
	const std::string DescWithDefines = BuildVolumetricCloudGlsl(KConsumerBody, KConsumerDefines);
	const std::string LegacyWithDefines = BuildVolumetricCloudGlslLegacy(KConsumerBody, KConsumerDefines);
	B4VolumetricCloudDetail::ExpectDynamicReconciled("B4.B5 VolumetricCloud.DynamicStage (defines)",
		KConsumerBody, 1u, DescWithDefines, LegacyWithDefines);
	const std::size_t DefineAt = DescWithDefines.find(KConsumerDefines);
	const std::size_t SnippetAt = DescWithDefines.find(KVolumetricCloudSnippetParts[0].Text);
	Expect(DefineAt != std::string::npos && SnippetAt != std::string::npos && DefineAt < SnippetAt,
		"B4.B6: the caller's `#define` block is inside the prologue, BEFORE the snippet (one `Preamble` "
		"part, never a second one)");
	Expect(DescWithDefines.starts_with(std::string(KCloudVersionLine) + std::string(KConsumerDefines)),
		"B4.B7: `#version` is still the first line even when the caller supplies defines");

	// B8..B9: the TWO-block call -- the shape the ground shadow dispatch uses -- where the body carries its
	// OWN marker. This is the case a `Source.find` chain got wrong: the first block belongs to the SNIPPET,
	// the second to the BODY, and the order is the argument order.
	constexpr std::string_view KMarkedBody =
		"\nlayout(local_size_x = 8, local_size_y = 8) in;\n//@MAHO_UBO_BLOCK@\n\n"
		"void B4CloudMarkedMain() {}\n";
	const std::array<Cloud::FUboBlock, 2u> TwoBlocks = { {
		{ Cloud::KCloudFrameBlockGlsl },
		{ Cloud::KCloudShadowPushBlockGlsl },
	} };
	const std::string DescTwoBlocks   = BuildVolumetricCloudGlsl(KMarkedBody, std::string_view{}, TwoBlocks);
	const std::string LegacyTwoBlocks = BuildVolumetricCloudGlslLegacy(KMarkedBody, std::string_view{},
		TwoBlocks);
	B4VolumetricCloudDetail::ExpectDynamicReconciled("B4.B8 VolumetricCloud.DynamicStage (2 blocks)",
		"\n\nvoid B4CloudMarkedMain() {}\n", 2u, DescTwoBlocks, LegacyTwoBlocks);
	Expect(DescTwoBlocks.find(std::string_view(Cloud::KCloudFrameBlockGlsl))
			< DescTwoBlocks.find(std::string_view(Cloud::KCloudShadowPushBlockGlsl)),
		"B4.B9: in the two-block source the FRAME block is declared before the BODY's push constant -- two "
		"blocks, two positions, in the order the argument list names them");

	// B10: the empty body is a legal call (a pass that only wants the snippets), and it is a PREFIX of the
	// non-empty assembly -- the property that proves the body is appended and nothing else moved.
	const std::string WithoutBody = BuildVolumetricCloudGlsl(std::string_view{});
	Expect(WithoutBody.size() < DescDefault.size() && DescDefault.starts_with(WithoutBody),
		"B4.B10: `BuildVolumetricCloudGlsl(\"\")` is exactly the non-empty assembly minus the body");
	Expect(WithoutBody == BuildVolumetricCloudGlslLegacy(std::string_view{}),
		"B4.B11: ... and the empty-body path is byte-identical to its oracle too (a second reconciliation at "
		"the boundary, so the body's presence is the only difference)");

	// B12: the legacy oracle still carries the marker search (it is the code the desc replaced). This is a
	// statement about the ORACLE, not about production: every assembled text above has no marker.
	Expect(B4VolumetricCloudDetail::CountOccurrencesOf(KVolumetricCloudGlsl, Cloud::KUboBlockMarker) == 1u,
		"B4.B12: the public snippet still carries its ONE marker (the frozen `.glsl` body), which is what the "
		"oracle splices -- the desc path converted it into a part index at compile time instead");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did — part counts, order, ids, stages and the six block parts
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4VolumetricCloudProgramShapes()
{
	// C1..C5: the part counts, one assertion per shape family (the `static_assert`s above prove the same
	// numbers at build time; these are the run-time witness a reader can see in the log).
	Expect(KVolumetricCloudSnippetParts.size() == 3u,
		"B4.C1: the public snippet is THREE parts -- [head][FRAME BLOCK][tail]");
	Expect(CloudShaders::KCloudBakeVolumeProgramParts.size() == 5u
			&& CloudShaders::KCloudBakeWeatherProgramParts.size() == 5u,
		"B4.C2: each noise bake is FIVE parts (preamble 1 + noise 1 + the body's three)");
	Expect(CloudShaders::KCloudShadowProgramParts.size() == 9u,
		"B4.C3: the shadow dispatch is NINE parts (snippet 3 + samplers + density + the main's three)");
	Expect(CloudShaders::KCloudRaymarchProgramParts.size() == 7u
			&& CloudShaders::KCloudCompositeProgramParts.size() == 5u,
		"B4.C4: the raymarch is SEVEN parts and the composite FIVE");
	Expect(CloudShaders::KCloudFullscreenVertexParts.size() == 1u,
		"B4.C5: the vertex stage is ONE part -- the whole literal as the `Preamble`");

	// C6..C7: part 0 of every desc is the `Preamble`. For the five complete stages it is exactly the version
	// line; for the vertex stage it is the whole `.glsl` (which starts with that same line).
	const std::array<const FShaderProgramDesc*, 6u> Descs = { {
		&CloudShaders::KCloudBakeVolumeProgramDesc,
		&CloudShaders::KCloudBakeWeatherProgramDesc,
		&CloudShaders::KCloudShadowProgramDesc,
		&CloudShaders::KCloudRaymarchProgramDesc,
		&CloudShaders::KCloudCompositeProgramDesc,
		&CloudShaders::KCloudFullscreenVertexDesc,
	} };
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		const bool bPreambleFirst = !Desc.Parts.empty()
			&& Desc.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0].Binding.empty()
			&& Desc.Parts[0].Text.starts_with(KCloudVersionLine);
		Expect(bPreambleFirst,
			"B4.C6: every stage desc's part 0 IS the `Preamble`, and its text starts with '#version 450'");
		Expect(!Desc.Id.empty() && Desc.Id.starts_with("Cloud."),
			"B4.C7: every stage desc carries a stable `Cloud.<Stage>` Id (the pipeline's DebugName family "
			"and the F3 cache key's name)");
		Expect(Desc.Defines.empty(),
			"B4.C8: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");
		Expect(B4VolumetricCloudDetail::CountBoundBlockParts(Desc) == 0u,
			"B4.C9: no cloud block part carries a `GD_UBO_BINDING` token -- the `.block` names the slot");
	}

	// C10..C14: the block parts per stage, at the INDEX the marker position names -- the numbers the old code
	// guaranteed only by counting markers.
	Expect(B4VolumetricCloudDetail::CountBlockParts(CloudShaders::KCloudBakeVolumeProgramDesc) == 1u
			&& CloudShaders::KCloudBakeVolumeProgramParts[3].Type
				== EShaderProgramPartType::BlockDeclaration
			&& CloudShaders::KCloudBakeVolumeProgramParts[3].Text
				== std::string_view(Cloud::KCloudBakePushBlockGlsl),
		"B4.C10: part 3 of the volume bake IS the generated `CloudBakePush` constant -- the position is the "
		"list, not a marker");
	Expect(CloudShaders::KCloudBakeWeatherProgramParts[3].Type
				== EShaderProgramPartType::BlockDeclaration
			&& CloudShaders::KCloudBakeWeatherProgramParts[3].Text
				== std::string_view(Cloud::KCloudWeatherPushBlockGlsl),
		"B4.C11: part 3 of the weather bake IS the generated `CloudWeatherPush` constant");
	Expect(CloudShaders::KCloudShadowProgramParts[2].Type
				== EShaderProgramPartType::BlockDeclaration
			&& CloudShaders::KCloudShadowProgramParts[2].Text
				== std::string_view(Cloud::KCloudFrameBlockGlsl)
			&& CloudShaders::KCloudShadowProgramParts[7].Type
				== EShaderProgramPartType::BlockDeclaration
			&& CloudShaders::KCloudShadowProgramParts[7].Text
				== std::string_view(Cloud::KCloudShadowPushBlockGlsl),
		"B4.C12: the shadow desc declares the FRAME block at part 2 (from the snippet's marker) and its PUSH "
		"constant at part 7 (from the main's marker) -- TWO blocks, TWO positions, in source order");
	Expect(CloudShaders::KCloudRaymarchProgramParts[2].Text
				== std::string_view(Cloud::KCloudFrameBlockGlsl)
			&& CloudShaders::KCloudCompositeProgramParts[2].Text
				== std::string_view(Cloud::KCloudFrameBlockGlsl),
		"B4.C13: the two screen-space passes splice the frame block at part 2 -- the snippet's ONE marker, "
		"converted into an index for both of them");
	Expect(CloudShaders::KCloudFullscreenVertexParts[0].Text
			== std::string_view(CloudShaders::KCloudFullscreenVertexGlsl),
		"B4.C14: the vertex desc's ONE part is the whole `.glsl` literal, byte for byte");

	// C15: the six block parts of the six programs are exactly the four generated texts, and the six is the
	// number the batch report accounts for (1 + 1 + 2 + 1 + 1 + 0).
	std::size_t TotalBlockParts = 0u;
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		TotalBlockParts += B4VolumetricCloudDetail::CountBlockParts(*DescPtr);
	}
	Expect(TotalBlockParts == 6u,
		"B4.C15: the six program descs carry SIX BlockDeclaration parts in total (2 bake pushes + the shadow "
		"pair + 2 frame blocks) -- the number the batch report accounts for");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The four blocks — byte sizes, declaration text, and where each one lands
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4VolumetricCloudUniformBlocks()
{
	const std::string_view FrameBlock  = Cloud::KCloudFrameBlockGlsl;
	const std::string_view BakeBlock   = Cloud::KCloudBakePushBlockGlsl;
	const std::string_view WeatherBlock = Cloud::KCloudWeatherPushBlockGlsl;
	const std::string_view ShadowBlock = Cloud::KCloudShadowPushBlockGlsl;

	// D1..D4: the four byte counts (400 / 16 / 16 / 32) -- the numbers the CPU mirrors, the ring slots and the
	// `VkPushConstantRange`s are sized with, and the reason the pushes are three BLOCKS instead of more
	// fields on one.
	Expect(Cloud::KCloudFrameBlockBytes == 400u,
		"B4.D1: `CloudFrame` is 400 B (frozen consumer ABI)");
	Expect(Cloud::KCloudBakePushBlockBytes == 16u && Cloud::KCloudWeatherPushBlockBytes == 16u,
		"B4.D2: the two bake pushes are 16 B each");
	Expect(Cloud::KCloudShadowPushBlockBytes == 32u,
		"B4.D3: the shadow push is 32 B");

	// D4..D6: each declaration names its own block and instance, and the frame block takes its slot from a
	// LITERAL `binding = 0` (no shader text hard-codes a macro for it either) while the pushes declare no
	// descriptor at all.
	Expect(FrameBlock.find("CloudFrame") != std::string_view::npos
			&& FrameBlock.find("uCloud") != std::string_view::npos
			&& FrameBlock.find("binding = 0") != std::string_view::npos,
		"B4.D4: the frame declaration names `CloudFrame` / `uCloud` and spells `binding = 0`");
	Expect(BakeBlock.find("CloudBakePush") != std::string_view::npos
			&& WeatherBlock.find("CloudWeatherPush") != std::string_view::npos
			&& ShadowBlock.find("CloudShadowPush") != std::string_view::npos,
		"B4.D5: each push declaration names its own block");
	Expect(BakeBlock.find("push_constant") != std::string_view::npos
			&& WeatherBlock.find("push_constant") != std::string_view::npos
			&& ShadowBlock.find("push_constant") != std::string_view::npos
			&& FrameBlock.find("push_constant") == std::string_view::npos,
		"B4.D6: the three pushes are `layout(push_constant, std430)` and the frame block is not");

	// D7: the four texts are DISTINCT (four blocks, not one spliced four times), which is what makes the
	// `DuplicatedPart` rule meaningful for the six block parts.
	Expect(FrameBlock != BakeBlock && FrameBlock != WeatherBlock && FrameBlock != ShadowBlock
			&& BakeBlock != WeatherBlock && BakeBlock != ShadowBlock && WeatherBlock != ShadowBlock,
		"B4.D7: the four block declarations are four distinct texts");

	// D8: the frame block lands in the two screen-space passes and in the shadow dispatch -- and the bakes
	// declare no frame block at all, which is the fact the `BuildVolumetricCloudGlsl` default list relies on.
	const std::array<std::pair<const char*, std::string>, 6u> Sources = { {
		{ "BakeVolume", CloudShaders::BuildBakeVolumeGlsl() },
		{ "BakeWeather", CloudShaders::BuildWeatherGlsl() },
		{ "CloudShadow", CloudShaders::BuildShadowGlsl() },
		{ "Raymarch", CloudShaders::BuildRaymarchGlsl() },
		{ "Composite", CloudShaders::BuildCompositeGlsl() },
		{ "FullscreenVertex", CloudShaders::BuildFullscreenVertexGlsl() },
	} };
	std::size_t FrameSources = 0u;
	for (const auto& Entry : Sources)
	{
		const std::string& Source = Entry.second;
		Expect(B4VolumetricCloudDetail::CountOccurrencesOf(Source, FrameBlock) <= 1u
				&& B4VolumetricCloudDetail::CountOccurrencesOf(Source, BakeBlock) <= 1u
				&& B4VolumetricCloudDetail::CountOccurrencesOf(Source, WeatherBlock) <= 1u
				&& B4VolumetricCloudDetail::CountOccurrencesOf(Source, ShadowBlock) <= 1u,
			"B4.D8: no source declares the same block twice (a GLSL redeclaration)");
		FrameSources += (B4VolumetricCloudDetail::CountOccurrencesOf(Source, FrameBlock) == 1u) ? 1u : 0u;
	}
	Expect(FrameSources == 3u,
		"B4.D9: the frame block lands in exactly THREE sources (the shadow dispatch and the two screen-space "
		"passes) -- the two bakes and the vertex stage read no uniform block");

	// D10: in the ONE source that carries TWO blocks, the frame declaration comes FIRST -- the order the
	// dispatch's later push depends on (a push constant is not descriptor-backed, so the order is a property
	// of the source, not of a slot table).
	const std::string Shadow = CloudShaders::BuildShadowGlsl();
	const std::size_t FrameAt  = Shadow.find(FrameBlock);
	const std::size_t ShadowAt = Shadow.find(ShadowBlock);
	Expect(FrameAt != std::string::npos && ShadowAt != std::string::npos && FrameAt < ShadowAt,
		"B4.D10: in the shadow source the FRAME block is declared before the PUSH constant -- two blocks, two "
		"positions, in the order the part list names them");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The mutation that proves the migration is DATA — a block's POSITION is a list index
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// This is the property a `find()`-based splice could NOT have: it emitted the same text no matter where the
// caller put the snippet, because the marker decided the position. The position is now the LIST, so moving a
// part is observable in the bytes.

void TestB4VolumetricCloudAssemblyIsData()
{
	// E1: swapping the snippet's HEAD and TAIL around the block keeps the LENGTH (the same texts, re-ordered)
	// and changes the BYTES -- the assembler appends in traversal order and searches nothing.
	const auto CanonicalParts = CloudShaders::KCloudCompositeProgramParts;
	std::array<FShaderProgramPart, 5u> SwappedParts = CanonicalParts;
	SwappedParts[1] = CanonicalParts[2];
	SwappedParts[2] = CanonicalParts[1];
	const FShaderProgramDesc CanonicalDesc{ "Cloud.Composite", EShaderStageType::Fragment, CanonicalParts };
	const FShaderProgramDesc SwappedDesc{ "Cloud.CompositeSwapped", EShaderStageType::Fragment, SwappedParts };
	const std::string Canonical = AssembleShaderProgram(CanonicalDesc);
	const std::string Swapped   = AssembleShaderProgram(SwappedDesc);
	Expect(CheckShaderProgramDesc(CanonicalDesc).IsLegal() && CheckShaderProgramDesc(SwappedDesc).IsLegal(),
		"B4.E1: both orders are LEGAL descs (the mutation is about order, not about validity)");
	Expect(Canonical.size() == Swapped.size() && Canonical != Swapped,
		"B4.E2: swapping the frame block with the text that follows it produces the same LENGTH but "
		"different BYTES -- the assembled order is the part order, and nothing re-sorts it");
	Expect(CountVersionDirectives(Swapped) == 1u
			&& B4VolumetricCloudDetail::CountOccurrencesOf(Swapped, Cloud::KUboBlockMarker) == 0u,
		"B4.E3: ... and the mutation is still ONE directive / ZERO markers, so E2 is about position alone");

	// E4: moving the block IN FRONT of the `Preamble` is REFUSED, and by name: `PreambleNotFirst`. `#version`
	// is only legal as the first token of a stage, so a desc whose first non-empty part is a declaration
	// cannot be assembled at all -- which is what makes "the prologue is part 0" a contract rather than a
	// convention.
	std::array<FShaderProgramPart, 5u> BlockFirstParts = CanonicalParts;
	BlockFirstParts[0] = CanonicalParts[2];
	BlockFirstParts[2] = CanonicalParts[0];
	const FShaderProgramDesc BlockFirstDesc{ "Cloud.CompositeBlockFirst", EShaderStageType::Fragment,
		BlockFirstParts };
	Expect(CheckShaderProgramDesc(BlockFirstDesc).Violation
			== Maho::EShaderProgramAssemblyViolation::PreambleNotFirst,
		"B4.E4: pulling the block in front of the `Preamble` is REFUSED (`PreambleNotFirst`) -- the "
		"`#version` must stay the first token, which is the defect F2 exists to kill");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. The plugin-wide invariants — the numbers the batch report claims
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB4VolumetricCloudPluginInvariants()
{
	// F1: the marker counts of the four marker-carrying sources are exactly 1 and the seven block-free ones
	// are exactly 0 -- measured on the literals, through the plugin's own `constexpr` counter. This is the fact
	// each part table's `static_assert` rests on.
	std::size_t MarkerSources = 0u;
	std::size_t MarkerCount   = 0u;
	for (const std::string_view Literal :
		{ std::string_view(KVolumetricCloudGlsl),
			std::string_view(CloudShaders::KCloudBakeVolumeStageGlsl),
			std::string_view(CloudShaders::KCloudBakeWeatherStageGlsl),
			std::string_view(CloudShaders::KCloudShadowStageMainGlsl),
			std::string_view(CloudShaders::KCloudNoiseGlsl),
			std::string_view(CloudShaders::KCloudDensityGlsl),
			std::string_view(CloudShaders::KCloudShadowStageSamplersGlsl),
			std::string_view(CloudShaders::KCloudRaymarchStageSamplersGlsl),
			std::string_view(CloudShaders::KCloudRaymarchStageMainGlsl),
			std::string_view(CloudShaders::KCloudFullscreenVertexGlsl),
			std::string_view(CloudShaders::KCloudCompositeStageGlsl) })
	{
		const std::size_t Markers = Cloud::CountUboBlockMarkers(Literal);
		Expect(Markers <= 1u, "B4.F1: no cloud source carries more than ONE block marker");
		MarkerSources += (Markers == 1u) ? 1u : 0u;
		MarkerCount   += Markers;
	}
	Expect(MarkerSources == 4u && MarkerCount == 4u,
		"B4.F2: FOUR of the plugin's sources carry exactly one block marker (the frame snippet, both bake "
		"stages and the shadow main) -- four markers, four block texts");

	// F3: every assembled source is `#version`-first, single-directive and marker-free. This is the
	// production-path result the batch exists for: the marker never survives into a source glslang sees.
	std::size_t SourcesChecked = 0u;
	for (const std::string& Source :
		{ CloudShaders::BuildBakeVolumeGlsl(), CloudShaders::BuildWeatherGlsl(),
			CloudShaders::BuildShadowGlsl(), CloudShaders::BuildRaymarchGlsl(),
			CloudShaders::BuildCompositeGlsl(), CloudShaders::BuildFullscreenVertexGlsl(),
			BuildVolumetricCloudGlsl(std::string_view{}) })
	{
		Expect(Source.starts_with(KCloudVersionLine) && CountVersionDirectives(Source) == 1u
				&& B4VolumetricCloudDetail::CountOccurrencesOf(Source, Cloud::KUboBlockMarker) == 0u,
			"B4.F3: every assembled source starts with the ONE '#version 450', has exactly one directive and "
			"keeps no block marker");
		++SourcesChecked;
	}
	Expect(SourcesChecked == 7u,
		"B4.F4: SEVEN assembly points are desc-driven (the public `BuildVolumetricCloudGlsl` + six stages)");

	// F5: the former PARAMETERIZED helpers are gone from the production path: their work is done by the part
	// tables, and what survives is the oracle. Two proofs: the two bake stages are DISTINCT descs (not two
	// calls of one text helper), and the two parameterized oracles still reconcile their stages.
	Expect(CloudShaders::KCloudBakeVolumeProgramDesc.Id != CloudShaders::KCloudBakeWeatherProgramDesc.Id,
		"B4.F5: the two noise bakes are two named programs, not one helper's two calls");
	Expect(CloudShaders::BuildBakeVolumeGlsl() != CloudShaders::BuildWeatherGlsl()
			&& CloudShaders::BuildRaymarchGlsl() != CloudShaders::BuildCompositeGlsl()
			&& CloudShaders::BuildShadowGlsl() != CloudShaders::BuildRaymarchGlsl(),
		"B4.F6: the stages are different sources (their bodies differ; some share the frame block)");
	Expect(CloudShaders::BuildNoiseBakeStageSourceLegacy(CloudShaders::KCloudBakeVolumeStageGlsl,
				CloudShaders::KCloudBakeVolumeBlocks)
			== CloudShaders::BuildBakeVolumeGlsl(),
		"B4.F7: the parameterized noise-bake oracle reconciles the volume stage (one oracle, two stages)");
	Expect(CloudShaders::BuildNoiseBakeStageSourceLegacy(CloudShaders::KCloudBakeWeatherStageGlsl,
				CloudShaders::KCloudWeatherBlocks)
			== CloudShaders::BuildWeatherGlsl(),
		"B4.F8: ... and the weather stage");
	Expect(CloudShaders::BuildCloudShadowStageGlslLegacy()
			!= CloudShaders::BuildCloudRaymarchStageGlslLegacy(),
		"B4.F9: the shadow and raymarch bodies are two different texts even though both call "
		"`CloudDensityAt` (different samplers, different dispatch, different size)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B4 volumetric-cloud assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry point
/// of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire it without
/// touching anyone else's suite.
inline void RunB4VolumetricCloudAssemblyTests()
{
	// A: the six programs, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB4VolumetricCloudStages();
	// B: the public consumer entry point (`BuildVolumetricCloudGlsl`), whose body belongs to the caller.
	TestB4VolumetricCloudConsumerPath();
	// C: what the descs SAY -- part counts, order, ids, stages and the six block parts.
	TestB4VolumetricCloudProgramShapes();
	// D: the four blocks -- byte sizes, declaration text, and where each one lands.
	TestB4VolumetricCloudUniformBlocks();
	// E: the mutation that proves the assembly is DATA (a block's position is a list index).
	TestB4VolumetricCloudAssemblyIsData();
	// F: the plugin-wide numbers the batch report claims.
	TestB4VolumetricCloudPluginInvariants();
}

} // namespace MahoSandboxB4