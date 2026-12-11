/// @file
/// @brief ACCEPTANCE SUITE for the RenderKit / F2 migration -- `RenderKit.HdrResolve.Vertex` and
///        `RenderKit.HdrResolve.Fragment` on `FShaderProgramDesc`
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`, G4 / F2).
///
/// ## Contract of this header (the "one program, one test file" rhythm of the B batch)
///
///   1. It is the ONLY test header of this batch. `Samples/Sandbox/Private/Main.cpp` includes it AFTER the
///      `Expect(bool, const char*)` primitive is declared and calls `RunB6RenderKitAssemblyTests()` once,
///      near the end of `main()`. Nothing else here is wired: no shared test file, no `Main.cpp`, no other
///      plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text these two stages compile is exactly the text they
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: `BuildHdrResolveVertexSourceLegacy()` /
///      `BuildHdrResolveFragmentSourceLegacy()` are the PRE-F2 assembly of the very same stages, kept
///      VERBATIM in `RenderKitShaders.h` and marked `DIAGNOSTIC-ONLY`. The two strings are compared by
///      LENGTH, by BYTES and by SHA-256, so a byte of drift in any part, in the block's position or in the
///      prologue fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## Why `RenderKit`'s descriptors are reachable from here at all
///
/// `Private/RenderKitShaders.h` is a PRIVATE header of a project plugin, and this file reaches it by the
/// same relative path `B4_TerrainTests.h` / `B4_WaterTests.h` use for `Private/TerrainShaders.h` /
/// `Private/WaterShaders.h`. What makes that possible without a single new CMake line is `RenderKit.Interfaces`
/// (which `Samples/Sandbox/CMakeLists.txt` already links): `maho_embed_shaders` and `maho_generate_ubo_layout`
/// both export their BUILD-tree directories through it, so the `#include "Shaders/KHdrResolve*.glsl.h"` and
/// `#include "HdrResolve.generated.h"` inside that header resolve in this translation unit exactly as they
/// resolve inside `RenderKit.dll`. Nothing is copied, and there is no second copy of the shader text to
/// compare against -- which is what makes this suite an acceptance test of the SHIPPED bytes.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// The fragment stage used to be a `std::string` built inside
/// `FRenderKitModule::FHdrResolveFeature::InitializeResources` by one append sequence plus a marker search:
///
///     std::string UniformBlockSource{ KHdrResolveUniformBlockGlsl };
///     SubstituteUboBlockMarker(UniformBlockSource, RenderKitDetail::KHdrResolveBlockGlsl);  // find + replace
///     FragmentSource += "#version 450\n";          // the caller owned the prologue ...
///     FragmentSource += KPostProcessMathGlsl;      // ... and the shared math library ...
///     FragmentSource += UniformBlockSource;        // ... and the block's splice position ...
///     FragmentSource += KHdrResolveFragmentBody;   // ... and the body
///
/// It is now SIX typed parts walked by the renderer's ONE assembler, and the vertex stage is ONE `Preamble`
/// part. Two properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block A: length + byte equality + SHA-256 + the marker / `#version` counts,
///     plus "the parts' byte sum IS the assembled length" and "the parts concatenated by hand equal the
///     assembler's output");
///   * the DESC says what the old code did (block B: the part count, their types and order, the `Id`, the
///     stage, the block part's position and its EMPTY slot token).
///
/// ## The two stages, as numbers this suite pins
///
///   - **1 parameter block**: `HdrResolveBlock` (`uHdr`, 176 B, set 0 binding 0). The `.block` spells
///     `binding 0` as a LITERAL, so the generated declaration bakes its slot into its own text and the block
///     part carries NO `GD_UBO_BINDING` token -- the assembler emits no `#undef` / `#define` pair, which is
///     why the assembled bytes are exactly the parts' bytes;
///   - **1 marker-carrying `.glsl` snippet**: `KHdrResolveUniformBlockGlsl` keeps one `//@MAHO_UBO_BLOCK@`
///     line where the hand-written declaration used to sit. `MakeMarkedProgramParts` converts it at COMPILE
///     time into `[head][HdrResolveBlock][tail]` -- and the tail is EMPTY (the marker is the snippet's last
///     line), which is the fact that makes the byte count add up;
///   - **1 COMPLETE single-file stage**: `KHdrResolveVertexShader` starts with `#version 450`, so its desc
///     is ONE `Preamble` part;
///   - **2 assembly points migrated** (the two `CompileGlslToSpirv` calls of the resolve feature) and
///     **2 legacy oracles**.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no new SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128 collision
/// resistance for a reconciliation, and it is never the only evidence: the full bytes are compared as well,
/// so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include <Material/MaterialShaderABI.h>
// `Maho::KPostProcessMathGlsl`: named directly by the assertions below (the fragment program's part 1 IS
// that text), so it is included directly rather than through `RenderKitShaders.h` transitively.
#include <PostProcess/IPostProcess.h>
#include <Render/ShaderProgramDesc.h>

// The shipped descriptors, the frozen `.glsl` snippets and the `DIAGNOSTIC-ONLY` pre-F2 oracles. Reached by
// relative path because `Private/` is not on `RenderKit.Interfaces`' include path -- the SAME convention
// `B4_TerrainTests.h` and `B4_WaterTests.h` use, and the reason no CMake edit is needed for this suite.
#include "../../../Plugins/Rendering/RenderKit/Private/RenderKitShaders.h"

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

namespace MahoSandboxB6RenderKit
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`) ...
using Maho::AssembleShaderProgram;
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

// ... and the RenderKit's (`Private/RenderKitShaders.h`). Aliases, not `using namespace`: this header is
// included into `Main.cpp`'s translation unit and must not import anything into it.
using Maho::RenderKit::BuildHdrResolveFragmentSource;
using Maho::RenderKit::BuildHdrResolveFragmentSourceLegacy;
using Maho::RenderKit::BuildHdrResolveVertexSource;
using Maho::RenderKit::BuildHdrResolveVertexSourceLegacy;
using Maho::RenderKit::KHdrResolveBlockParts;
using Maho::RenderKit::KHdrResolveFragmentBody;
using Maho::RenderKit::KHdrResolveFragmentPreamble;
using Maho::RenderKit::KHdrResolveFragmentProgramDesc;
using Maho::RenderKit::KHdrResolveFragmentProgramParts;
using Maho::RenderKit::KHdrResolveUniformBlockGlsl;
using Maho::RenderKit::KHdrResolveUniformBlockParts;
using Maho::RenderKit::KHdrResolveVertexProgramDesc;
using Maho::RenderKit::KHdrResolveVertexProgramParts;
using Maho::RenderKit::KHdrResolveVertexShader;
using Maho::RenderKit::RenderKitDetail::KHdrResolveBinding;
using Maho::RenderKit::RenderKitDetail::KHdrResolveBlockBytes;
using Maho::RenderKit::RenderKitDetail::KHdrResolveBlockGlsl;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The plugin's own header already pins the two descs; this suite pins them AGAIN, independently, which is
// what catches a desc that was quietly made runtime-only or edited in the header without the suite
// noticing.

static_assert(CheckShaderProgramDesc(KHdrResolveVertexProgramDesc).IsLegal(),
	"B6: `RenderKit.HdrResolve.Vertex` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KHdrResolveFragmentProgramDesc).IsLegal(),
	"B6: `RenderKit.HdrResolve.Fragment` must satisfy the assembly contract at BUILD time");

// The descs' identity: a stable `RenderKit.*` Id (diagnostics now, the F3 cache key later), the stage the
// bytes compile as (a FIELD, so a rename cannot silently change it), and the reserved `Defines` list EMPTY
// (the contract REFUSES a non-empty one rather than ignoring it).
static_assert(KHdrResolveVertexProgramDesc.Id == "RenderKit.HdrResolve.Vertex"
		&& KHdrResolveVertexProgramDesc.Stage == EShaderStageType::Vertex,
	"B6: the vertex desc carries the stable Id `RenderKit.HdrResolve.Vertex` and compiles as a VERTEX stage");
static_assert(KHdrResolveFragmentProgramDesc.Id == "RenderKit.HdrResolve.Fragment"
		&& KHdrResolveFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"B6: the fragment desc carries the stable Id `RenderKit.HdrResolve.Fragment` and compiles as a FRAGMENT "
	"stage");
static_assert(KHdrResolveVertexProgramDesc.Defines.empty() && KHdrResolveFragmentProgramDesc.Defines.empty(),
	"B6: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");

// The vertex stage's shape: ONE part, and it IS the whole frozen `.glsl`.
static_assert(KHdrResolveVertexProgramParts.size() == 1u
		&& KHdrResolveVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KHdrResolveVertexProgramParts[0].Text == KHdrResolveVertexShader,
	"B6: `RenderKit.HdrResolve.Vertex` is ONE `Preamble` part holding the whole full-screen triangle");
static_assert(FirstLineOf(KHdrResolveVertexProgramParts[0].Text) == "#version 450",
	"B6: the vertex program's FIRST line is the `#version` directive (glslang accepts it only as the first "
	"token of a stage)");

// The fragment stage's shape: SIX parts, in byte order, with the generated declaration at index 3.
static_assert(KHdrResolveFragmentProgramParts.size() == 6u,
	"B6: `RenderKit.HdrResolve.Fragment` is SIX parts -- [Preamble][tone curves][snippet head][the "
	"generated block][snippet tail][body]");
static_assert(KHdrResolveFragmentProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KHdrResolveFragmentProgramParts[1].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[2].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[3].Type == EShaderProgramPartType::BlockDeclaration
		&& KHdrResolveFragmentProgramParts[4].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[5].Type == EShaderProgramPartType::SourceText,
	"B6: the six parts are [Preamble][SourceText][SourceText][BlockDeclaration][SourceText][SourceText] in "
	"that order -- the prologue is a part TYPE, never a caller's append, and the block is at its POSITION");
static_assert(KHdrResolveFragmentProgramParts[0].Text == KHdrResolveFragmentPreamble,
	"B6: part 0 IS the plugin's ONE `#version 450` prologue, a `Preamble` part");
static_assert(KHdrResolveFragmentProgramParts[3].Text == std::string_view{ KHdrResolveBlockGlsl }
		&& KHdrResolveFragmentProgramParts[3].Binding.empty()
		&& KHdrResolveFragmentProgramParts[3].BindingMacro.empty(),
	"B6: part 3 IS the generated `HdrResolveBlock` declaration, with NO slot token -- the `.block` bakes "
	"the literal `binding 0`, so the assembler must emit no `#undef` / `#define GD_UBO_BINDING` line");
static_assert(KHdrResolveFragmentProgramParts[4].Text.empty(),
	"B6: the snippet's tail (part 4) is EMPTY -- the marker is the snippet's LAST line, which is why the "
	"marker's own text is the only thing the splice removes");
static_assert(KHdrResolveFragmentProgramParts[5].Text == KHdrResolveFragmentBody,
	"B6: the LAST part is the fragment body itself, spliced verbatim after the declaration it reads");

// The marker facts: exactly ONE in the block snippet, NONE in the two stages that declare no block. A
// snippet that lost its marker (the declaration deleted again) or gained a second one (an ambiguous
// position) must fail HERE, not as a `glslang` error on the frame that creates the pipeline.
static_assert(CountShaderBlockMarkers(KHdrResolveUniformBlockGlsl) == 1u
		&& CountShaderBlockMarkers(KHdrResolveVertexShader) == 0u
		&& CountShaderBlockMarkers(KHdrResolveFragmentBody) == 0u,
	"B6: the block snippet carries EXACTLY ONE shared `//@MAHO_UBO_BLOCK@` marker and the other two "
	"literals carry none (one spelling codebase-wide: `KShaderBlockMarker`)");
static_assert(KHdrResolveUniformBlockParts.size() == 3u,
	"B6: `MakeMarkedProgramParts` is `2 * blocks + 1` parts by construction -- one declaration, three parts");
static_assert(KHdrResolveBlockParts.size() == 1u,
	"B6: the RenderKit declares exactly ONE generated block");

// The directive lives in the Preamble and ONLY there: one across the whole fragment program.
static_assert(CountVersionDirectives(KHdrResolveFragmentProgramParts[0].Text) == 1u
		&& CountVersionDirectives(KHdrResolveFragmentProgramParts[1].Text) == 0u
		&& CountVersionDirectives(KHdrResolveFragmentProgramParts[3].Text) == 0u
		&& CountVersionDirectives(KHdrResolveFragmentProgramParts[5].Text) == 0u,
	"B6: the fragment program carries exactly ONE `#version`, inside its `Preamble` -- the shared tone-curve "
	"text, the generated block and the body carry none");

namespace B6RenderKitDetail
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

/// @brief How many of them carry a macro slot token (ZERO here: the block bakes a literal binding).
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

/// @brief The parts of `Desc` concatenated BY HAND -- the assembler's output as the spec describes it.
///
/// Deliberately NOT `AssembleShaderProgram`: this is the independent witness that the assembler neither
/// reorders nor embellishes a binding-free part list.
[[nodiscard]] inline std::string HandJoinedSource(const FShaderProgramDesc& Desc)
{
	std::string Joined;
	Joined.reserve(SumOfPartBytes(Desc));
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Joined.append(Part.Text);
	}
	return Joined;
}

/// @brief Asserts the facts that hold for an ASSEMBLED, COMPLETE stage, desc or not.
///
/// A marker that survived into the source would reach glslang as a comment -- i.e. a stage reading a
/// parameter block that was never declared -- and a second `#version` is not legal GLSL at all. Both are
/// checked against the assembled text, not against the parts.
inline void ExpectAssembledShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with("#version 450\n"),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' macro line at all -- the `.block` bakes the literal "
			"`binding 0`, so the assembler inserts nothing").c_str());
}

/// @brief The reconciliation of ONE program: the desc bytes vs the retained `DIAGNOSTIC-ONLY` oracle.
///
/// `Prefix` names the program so a failure is a diagnosis and not "some RenderKit shader":
///   1. the desc satisfies the assembly contract (again, at run time, on the same object the builder uses);
///   2. the assembled source is non-empty and its digest is FED (a reconciliation of two empty strings
///      would also "agree");
///   3. the two paths produce the same LENGTH;
///   4. HARD: the same BYTES as the pre-desc builder;
///   5. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting the
///      boolean below it;
///   6. the prologue / `#version` / zero-marker / no-macro-line facts (see `ExpectAssembledShape`);
///   7. the PARTS' byte sum IS the assembled length -- the property that proves the assembler added no
///      macro lines, i.e. that the block part was not given a `Binding` by mistake;
///   8. exactly ONE block part, and it carries no slot token;
///   9. the desc's parts concatenated BY HAND equal the assembler's output.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::size_t ExpectedBlockParts)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B6] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(!Assembled.empty() && AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the desc-driven source is not empty and its digest is fed").c_str());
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
			"`#undef` / `#define` line").c_str());
	Expect(CountBoundBlockParts(Desc) == 0u && CountBlockParts(Desc) == ExpectedBlockParts,
		(std::string(Prefix) + ": the desc declares the expected block count and carries no macro slot token")
			.c_str());
	Expect(HandJoinedSource(Desc) == Assembled,
		(std::string(Prefix) + ": the desc's parts concatenated BY HAND equal the assembler's output -- no "
			"reordering, no inserted line").c_str());
}

} // namespace B6RenderKitDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The TWO assembly points -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `RenderKit.HdrResolve.Vertex`: the full-screen triangle, one `Preamble` part, no block.
inline void TestB6RenderKitVertexAssembly()
{
	B6RenderKitDetail::ExpectReconciled("B6.A1 RenderKit.HdrResolve.Vertex",
		KHdrResolveVertexProgramDesc, BuildHdrResolveVertexSource(), BuildHdrResolveVertexSourceLegacy(), 0u);

	// A2: the production builder IS `AssembleShaderProgram(its desc)` -- there is no second assembly path
	// inside the plugin, and in particular no `#version` typed by a caller.
	Expect(BuildHdrResolveVertexSource() == AssembleShaderProgram(KHdrResolveVertexProgramDesc),
		"B6.A2: `BuildHdrResolveVertexSource()` IS `AssembleShaderProgram(KHdrResolveVertexProgramDesc)`");

	// A3: with ZERO blocks and `bFirstSliceIsPreamble = true` the single part IS the whole literal, so the
	// assembly is the literal byte for byte -- there is nothing to splice and nothing to prefix.
	Expect(BuildHdrResolveVertexSource() == std::string(KHdrResolveVertexShader)
			&& KHdrResolveVertexProgramParts[0].Text == KHdrResolveVertexShader,
		"B6.A3: the vertex assembly is the frozen `.glsl` byte for byte -- ONE `Preamble` part, no splice, "
		"no fabricated prologue");
	Expect(KHdrResolveVertexShader.starts_with("#version 450\n"),
		"B6.A4: the frozen triangle really does carry `#version 450` at byte 0 (that is WHY its single part "
		"may be the `Preamble`)");
}

/// @brief `RenderKit.HdrResolve.Fragment`: the tone-mapped resolve, six parts, one generated block.
inline void TestB6RenderKitFragmentAssembly()
{
	B6RenderKitDetail::ExpectReconciled("B6.B1 RenderKit.HdrResolve.Fragment",
		KHdrResolveFragmentProgramDesc, BuildHdrResolveFragmentSource(),
		BuildHdrResolveFragmentSourceLegacy(), 1u);

	// B2: the production builder IS `AssembleShaderProgram(its desc)`.
	Expect(BuildHdrResolveFragmentSource() == AssembleShaderProgram(KHdrResolveFragmentProgramDesc),
		"B6.B2: `BuildHdrResolveFragmentSource()` IS "
		"`AssembleShaderProgram(KHdrResolveFragmentProgramDesc)`");

	// B3: the assembled bytes are the frozen literal's bytes with the marker line replaced IN PLACE: the
	// body survives as the tail, the tone curves survive as the head, and the DECLARATION sits where the
	// marker sat -- the property the pre-F2 `Source.replace` had.
	const std::string Assembled = BuildHdrResolveFragmentSource();
	const std::string_view Body  = KHdrResolveFragmentProgramParts[5].Text;
	const std::string_view Block = KHdrResolveFragmentProgramParts[3].Text;
	Expect(Assembled.ends_with(Body) && Assembled.find(Block) != std::string::npos,
		"B6.B3: the body is the SUFFIX of the assembled source and the generated declaration is inside it -- "
		"the splice moved no text");
	Expect(Assembled.size() == KHdrResolveFragmentPreamble.size()
			+ std::string_view{ Maho::KPostProcessMathGlsl }.size()
			+ KHdrResolveUniformBlockGlsl.size() - KShaderBlockMarker.size()
			+ Block.size() + Body.size(),
		"B6.B4: the assembled length is the CLOSED FORM of the frozen literals -- prologue + tone curves + "
		"(snippet minus its marker) + the declaration + the body, and not one byte more");
	Expect(KHdrResolveUniformBlockGlsl.find(KShaderBlockMarker) != std::string_view::npos
			&& Assembled.find(KShaderBlockMarker) == std::string::npos,
		"B6.B5: the FROZEN snippet still carries its ONE marker (that is what the oracle splices, and the "
		"position the desc consumed), while the assembled source the compiler is handed has none");
	Expect(KHdrResolveUniformBlockParts[0].Text.size() + KHdrResolveUniformBlockParts[2].Text.size()
			== KHdrResolveUniformBlockGlsl.size() - KShaderBlockMarker.size(),
		"B6.B6: `[head] + [tail]` is the snippet minus the marker's own bytes -- the conversion neither "
		"kept nor duplicated a byte of the marker line");

	// B7: the declaration is the SHARED std140 pass's text: it names the block, its instance and its
	// literal slot, and it matches `FHdrResolveUniforms`' size -- the two halves cannot disagree.
	Expect(Block.find("layout(std140, set = 0, binding = 0) uniform HdrResolveBlock") != std::string_view::npos
			&& Block.find("} uHdr;") != std::string_view::npos,
		"B6.B7: the spliced declaration really is `layout(std140, set = 0, binding = 0) uniform "
		"HdrResolveBlock { ... } uHdr;`");
	Expect(KHdrResolveBinding == 0u && KHdrResolveBlockBytes == 176u,
		"B6.B8: the generated slot / size constants the descriptor-set layout and the ring stride read are "
		"still `binding 0` and 176 B");
	Expect(Block.find("layout(offset = 0) vec4 CameraForward;") != std::string_view::npos
			&& Block.find("layout(offset = 160) vec4 Params2;") != std::string_view::npos,
		"B6.B9: the declaration carries the std140 `layout(offset = N)` of the first and the last member "
		"(0 B and 160 B), i.e. the member the body reads is at the byte `FHdrResolveUniforms` uploads");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did -- part counts, order, and the block at index 3
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The two descs, read as data: no `find`, no `#version` typed by a caller, no marker anywhere.
inline void TestB6RenderKitProgramShape()
{
	const FShaderProgramDesc& Vertex   = KHdrResolveVertexProgramDesc;
	const FShaderProgramDesc& Fragment = KHdrResolveFragmentProgramDesc;

	Expect(!Vertex.Parts.empty() && Vertex.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Vertex.Parts[0].Binding.empty() && Vertex.Parts[0].BindingMacro.empty(),
		"B6.C1: the vertex program's part 0 IS the `Preamble` and carries no `Binding` / `BindingMacro`");
	Expect(!Fragment.Parts.empty() && Fragment.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Fragment.Parts[0].Binding.empty() && Fragment.Parts[0].BindingMacro.empty(),
		"B6.C2: the fragment program's part 0 IS the `Preamble` and carries no `Binding` / `BindingMacro`");

	// C3: the block part carries the generated DECLARATION, never the marker it replaces -- the marker is a
	// property of the frozen `.glsl`, not of the parts.
	Expect(Fragment.Parts[3].Text.find(KShaderBlockMarker) == std::string_view::npos,
		"B6.C3: the block part carries the generated declaration, never the marker line it replaced");

	// C4: the tone curves are the SHARED text, so this pass and `PostProcess.ToneMap` cannot disagree about
	// the transfer function; and the body still declares the resolve entry point.
	Expect(Fragment.Parts[1].Text == std::string_view{ Maho::KPostProcessMathGlsl },
		"B6.C4: part 1 IS `KPostProcessMathGlsl`, the engine's shared tone-curve text -- not a copy");
	Expect(Fragment.Parts[5].Text.find("void main()") != std::string_view::npos
			&& Fragment.Parts[5].Text.find("PostProcessToneMap(") != std::string_view::npos,
		"B6.C5: the body still holds `void main()` and the `PostProcessToneMap(...)` call that is the whole "
		"point of sharing the text");

	// C6: the head and the tail are two DISTINCT slices of the snippet (the identity rule the
	// `DuplicatedPart` violation names), and the empty tail cannot be reported as a duplicate.
	Expect(Fragment.Parts[4].Text.empty() && Fragment.Parts[2].Text.data() != Fragment.Parts[5].Text.data(),
		"B6.C6: the snippet's tail is empty and the head is a distinct slice of the frozen snippet (no text "
		"is used twice)");
	Expect(Fragment.Defines.empty() && Vertex.Defines.empty() && Fragment.Id == "RenderKit.HdrResolve.Fragment",
		"B6.C7: the descs keep their stable Ids and refuse to fill `Defines` at run time too");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B6 RenderKit assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one program, one test header" rhythm -- so a reviewer can wire
/// it without touching anyone else's suite.
inline void RunB6RenderKitAssemblyTests()
{
	// A: the vertex assembly point, reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB6RenderKitVertexAssembly();
	// B: the fragment assembly point, the six-part splice and the generated declaration's position.
	TestB6RenderKitFragmentAssembly();
	// C: what the two descs SAY -- part counts, types, order, and the shared tone-curve text.
	TestB6RenderKitProgramShape();
}

} // namespace MahoSandboxB6RenderKit