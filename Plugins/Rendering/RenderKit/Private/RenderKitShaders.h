/// @file
/// @brief The RenderKit's TWO HDR-resolve GPU programs expressed as DATA (`FShaderProgramDesc`) -- the
///        project-side half of plan item **F2** (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`,
///        the same batch that migrated `GPUDriven` / `VFX` / `Terrain` / `Water` / `Foliage` /
///        `VolumetricCloud` / `VirtualTexture` / `PostProcess`).
///
/// ## What this header owns, and why it exists at all
///
/// `RenderKit.HdrResolve` used to be assembled by ONE append sequence inside
/// `FRenderKitModule::FHdrResolveFeature::InitializeResources`:
///
///     std::string UniformBlockSource{ KHdrResolveUniformBlockGlsl };
///     SubstituteUboBlockMarker(UniformBlockSource, RenderKitDetail::KHdrResolveBlockGlsl);  // a find + replace
///     FragmentSource += "#version 450\n";                     // the caller chose where `#version` goes
///     FragmentSource += KPostProcessMathGlsl;                 // ... and that the math library is injected
///     FragmentSource += UniformBlockSource;                   // ... and that the block is spliced, in that order
///     FragmentSource += KHdrResolveFragmentBody;
///
/// Three responsibilities -- the `#version` prologue, the SHARED tone-curve text, the generated `std140`
/// declaration -- were therefore decided ad hoc at the call site, and the splice position was decided by a
/// TEXT SEARCH (`Source.find("//@MAHO_UBO_BLOCK@")`). That is plan item **G4**. After F2 the program is DATA:
///
///   - `RenderKit.HdrResolve.Vertex`   -- **1 part**: the whole frozen `.glsl`, whose FIRST line is
///     `#version 450`, as the `Preamble`;
///   - `RenderKit.HdrResolve.Fragment` -- **6 parts**: `[Preamble][tone curves][block snippet head]
///     [generated HdrResolveBlock][block snippet tail][body]`.
///
/// Assembly is a traversal of that list (`AssembleShaderProgram`) and nothing is searched for. The
/// `static_assert`s next to each desc are the BUILD-time proof of the contract
/// (`CheckShaderProgramDesc(...).IsLegal()`), so a desc that would emit two `#version` lines, splice the
/// math library twice or lose the block's position fails the build of every consumer -- RenderKit.dll AND
/// `Samples/Sandbox` -- instead of the first frame that creates the pipeline.
///
/// ## Why the generated block's POSITION is a part and no longer a marker
///
/// `Private/Shaders/KHdrResolveUniformBlockGlsl.glsl` is a frozen snippet that keeps the single line
/// `//@MAHO_UBO_BLOCK@` where the hand-written `layout(set = 0, binding = 0) uniform HdrResolveBlock
/// { ... } uHdr;` used to sit (the `.block` file is the block's only source of truth). `MakeMarkedProgramParts`
/// performs the marker-to-part conversion ONCE, at COMPILE time: the marker is consumed and
/// `K<Prefix>BlockGlsl` becomes a `BlockDeclaration` element at exactly that byte position. The marker
/// therefore still lives in the `.glsl` -- that is what makes the frozen text greppable -- but it is never
/// SEARCHED in production: the assembler walks parts.
///
/// The generated declaration bakes a LITERAL `binding 0` into its own text (the `.block` spells
/// `binding 0`), so the block part carries NO `GD_UBO_BINDING` token: no `#undef` / `#define` line is
/// emitted, and the assembled bytes are exactly the parts' bytes. That is not a coincidence to rely on --
/// `Samples/Sandbox/Private/B6_RenderKitTests.h` asserts `sum(part bytes) == assembled size`.
///
/// ## The byte-identity criterion (and how it is graded)
///
/// F2's acceptance criterion is "the migration changed no shader text". The two builders below are the
/// PRODUCTION path; the two `...Legacy()` functions are the pre-F2 code kept VERBATIM and marked
/// `DIAGNOSTIC-ONLY`, so the sandbox can compare the two PATHS (code the desc replaced vs. the desc)
/// instead of comparing the desc with itself. They are in this header -- reachable by both the plugin and
/// the test -- for the same reason `Render/GpuSkinning.h` keeps `BuildGpuSkinComputeSourceLegacy`: an
/// oracle inside an anonymous namespace of the `.cpp` could be called by neither.
///
/// ## What is deliberately NOT here
///
///   - no hashing (`ProgramKey` is F3's job), no variant resolution (`Defines` is reserved and REFUSED
///     while non-empty), no compiler call (this header knows GLSL text, not `IRenderService`);
///   - no second prologue spelling: `KHdrResolveFragmentPreamble` is the ONE `"#version 450\n"` this
///     plugin types, and it is a `Preamble` part, never a caller's append.
#pragma once

// `KPostProcessMathGlsl`: the SHARED tone-curve text (AgX / ACES-fitted / Reinhard + sRGB + IGN dither).
// `PostProcess.Interfaces` is a HEADER-ONLY target, so this adds an include path and NO import -- a
// process that ships `RenderKit` without `PostProcess.dll` still compiles this stage, and the resolve then
// applies the same transfer function the chain would have applied (that is the whole point of sharing the
// TEXT instead of a second copy of the curve).
#include <PostProcess/IPostProcess.h>
// `FShaderProgramDesc` / `AssembleShaderProgram` / `MakeMarkedProgramParts` / `JoinProgramParts` -- the
// renderer's ONLY shader-assembly vocabulary (plan item F2's public primitives).
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho::RenderKit
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The generated `std140` block (`Private/Shaders/Blocks/HdrResolve.block`, ONE std140 pass)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns the `.block` into `GeneratedUboLayout/HdrResolve.generated.h` in the BUILD tree, holding:
//
//   KHdrResolveBlockBytes      the whole block (176 B)
//   KHdrResolveSet / Binding   the descriptor slot, because the `.block` spells both as numbers
//   KHdrResolveOffset_<Field>  per-field byte offset  } the same numbers the generated GLSL carries
//   KHdrResolveSpan_<Field>    per-field byte span    } as `layout(offset = N)`
//   KHdrResolveBlockGlsl       the GLSL declaration itself
//
// `FHdrResolveUniforms` (`Private/RenderKitModule.cpp`) pins every one of those numbers against the
// compiler's own `offsetof`, so a reordering on EITHER side is a build failure rather than a silently
// shifted HDR resolve.
//
// The generated header carries no `#include` of its own -- it is expanded INSIDE the namespace that owns
// the block's constants, so a standard header pulled in there would be a namespace-pollution bug -- which
// is why `<cstdint>` above must precede it. It is included HERE and nowhere else: `#pragma once` plus a
// second include inside a DIFFERENT namespace is exactly how one build would end up with the constants in
// one namespace and its consumers looking in another.
namespace RenderKitDetail
{
#include "HdrResolve.generated.h"
} // namespace RenderKitDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The three frozen `.glsl` snippets, byte for byte (`maho_embed_shaders`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The full-screen triangle: no vertex buffer, no attribute, three vertices covering the viewport.
///
/// A COMPLETE stage: its FIRST line is `#version 450`, so the whole literal is this program's `Preamble`
/// part and no caller has to know where the directive goes. Vulkan clip space has Y pointing DOWN, and the
/// body maps `Corner.y = 0 -> y = -1` so `vUV.y = 0` stays at the TOP of the screen -- the resolve must not
/// flip the 3D scene upside down relative to `Scene3DColorHdr` / `Scene3DDepth`.
#include "Shaders/KHdrResolveVertexShader.glsl.h"

/// @brief The `std140` block the HDR resolve AND the sky backplate share (byte-identical to
///        `FHdrResolveUniforms`).
///
/// It is its own literal because the two fragment stages are the SAME physical sky evaluated on the same
/// camera: a duplicated block declaration is exactly how a "sky pass" and a "sky resolve" drift into two
/// different suns. Both sources are built by concatenating this string, so a field added here reaches both.
///
/// The literal is ONE marker line where the hand-written declaration used to sit:
/// `Private/Shaders/Blocks/HdrResolve.block` is the block's only source of truth, and
/// `KHdrResolveUniformBlockParts` below turns that marker into a `BlockDeclaration` part at COMPILE time.
#include "Shaders/KHdrResolveUniformBlockGlsl.glsl.h"

/// @brief The HDR resolve's fragment BODY (the `#version` + the shared tone-curve text + the uniform block
///        are prepended).
///
/// WHAT THIS PASS IS. It is the EMERGENCY path, recorded only when no `PostProcess` chain is installed
/// (`Maho::GetPostProcess()` is null or uninitialized). Its whole job is one legal transfer function on an
/// image somebody else already finished: exposure (`uHdr.CameraUp.w`), tone map (`PostProcessToneMap`), then
/// sRGB + one LSB of IGN dither in the encoded domain. It deliberately owns NO look -- no gather bloom, no
/// directional AA, no grade: those live in `Plugins/WorldFX/PostProcess`, and a second, subtly
/// different copy here is exactly the divergence that makes "the same frame" depend on which DLL loaded.
#include "Shaders/KHdrResolveFragmentBody.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The parts: the one prologue, the one block, and the two part tables
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE `#version` line this plugin types -- a `Preamble` PART, never a caller's `+=`.
///
/// `#version` is legal only as the FIRST token of a stage, which is why the type that owns it is also the
/// part the assembler requires to be FIRST (`PreambleNotFirst` / `PreambleVersionNotFirstLine`).
inline constexpr std::string_view KHdrResolveFragmentPreamble = "#version 450\n";

/// @brief How many `//@MAHO_UBO_BLOCK@` markers each frozen snippet carries -- a BUILD-time fact.
///
/// A snippet that lost its marker (the declaration deleted again) or gained a second one (an ambiguous
/// position) must fail HERE, not as a `glslang` error on the frame that creates the pipeline.
static_assert(CountShaderBlockMarkers(KHdrResolveUniformBlockGlsl) == 1u,
	"KHdrResolveUniformBlockGlsl must carry EXACTLY one '//@MAHO_UBO_BLOCK@': the generated std140 block "
	"(`HdrResolve.block`) is spliced there, and nowhere else");
static_assert(CountShaderBlockMarkers(KHdrResolveVertexShader) == 0u,
	"the full-screen triangle declares no parameter block, so its literal carries no marker -- that is "
	"what makes it a ONE-part program");
static_assert(CountShaderBlockMarkers(KHdrResolveFragmentBody) == 0u,
	"the fragment BODY declares no parameter block of its own (it reads `uHdr`, declared by the snippet "
	"above), so it carries no marker");

/// @brief The generated `HdrResolveBlock` declaration, IN MARKER ORDER (one).
///
/// `BlockPart` takes an EMPTY binding token on purpose: the `.block` spells `binding 0` as a LITERAL, so
/// the generated text names its own slot and the assembler emits no `#undef` / `#define GD_UBO_BINDING`
/// pair -- byte for byte what the pre-F2 `Source.replace` produced.
inline constexpr std::array<FShaderProgramPart, 1u> KHdrResolveBlockParts = { {
	BlockPart(RenderKitDetail::KHdrResolveBlockGlsl),
} };

/// @brief The empty block table, for the stage that declares none (the vertex program).
inline constexpr std::array<FShaderProgramPart, 0u> KNoHdrResolveBlockParts = {};

/// @brief `KHdrResolveUniformBlockGlsl` as TYPED PARTS: `[head][HdrResolveBlock][tail]` (`2 * 1 + 1`).
///
/// This is the migration of "the snippet + the declaration it carries" in one line of data: the `uHdr`
/// declaration becomes a `BlockDeclaration` element between the snippet's two text halves, at exactly the
/// byte position the marker occupies, computed at COMPILE time. Assembled, it is the snippet's own text
/// with the generated declaration where the hand-written one used to sit.
///
/// The snippet's tail is EMPTY today (the marker is its last line and the `.glsl` has no trailing
/// newline). Empty slices are kept rather than dropped -- an empty `Text` has no identity, so
/// `CheckShaderProgramPartIdentity` skips it -- which keeps this table's size a pure function of the
/// marker count.
inline constexpr auto KHdrResolveUniformBlockParts =
	MakeMarkedProgramParts(KHdrResolveUniformBlockGlsl, KHdrResolveBlockParts);

/// @brief `KHdrResolveVertexShader` as TYPED PARTS: ONE `Preamble` (`2 * 0 + 1`).
///
/// `bFirstSliceIsPreamble = true` is the single-file COMPLETE form: the whole literal starts with
/// `#version 450`, so the first (and only) slice of a zero-block literal IS the program.
inline constexpr auto KHdrResolveVertexProgramParts =
	MakeMarkedProgramParts(KHdrResolveVertexShader, KNoHdrResolveBlockParts,
		/*bFirstSliceIsPreamble=*/true);

/// @brief The HDR resolve fragment source as SIX typed parts, in byte order.
///
///     [Preamble   `#version 450\n`]
///     [SourceText `KPostProcessMathGlsl`]        the SHARED tone curves / sRGB / dither
///     [SourceText  snippet head]                 the comment block above the declaration
///     [BlockDeclaration `HdrResolveBlock`]       the generated std140 text, at its marker's position
///     [SourceText  snippet tail]                 EMPTY today (the marker ended the snippet)
///     [SourceText `KHdrResolveFragmentBody`]     this pass's own body
///
/// `JoinProgramParts` sizes the result as the SUM of the inputs (`1 + 1 + 3 + 1 == 6`), so no part count
/// is written by hand -- the arithmetic mistake "somebody edited the list and forgot the size" cannot
/// happen, and the `static_assert` below pins the number for a reader.
inline constexpr auto KHdrResolveFragmentProgramParts = JoinProgramParts(
	MakePreambleParts(KHdrResolveFragmentPreamble),
	MakeSourceParts(KPostProcessMathGlsl),
	KHdrResolveUniformBlockParts,
	MakeSourceParts(KHdrResolveFragmentBody));

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The two descriptions, each pinned by its contract at BUILD time
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `RenderKit.HdrResolve.Vertex` -- the full-screen triangle (ONE `Preamble` part).
inline constexpr FShaderProgramDesc KHdrResolveVertexProgramDesc = {
	"RenderKit.HdrResolve.Vertex",
	EShaderStageType::Vertex,
	KHdrResolveVertexProgramParts,
};

/// @brief `RenderKit.HdrResolve.Fragment` -- the tone-mapped resolve (SIX parts, see above).
inline constexpr FShaderProgramDesc KHdrResolveFragmentProgramDesc = {
	"RenderKit.HdrResolve.Fragment",
	EShaderStageType::Fragment,
	KHdrResolveFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KHdrResolveVertexProgramDesc).IsLegal(),
	"`RenderKit.HdrResolve.Vertex` must satisfy the assembly contract at BUILD time: ONE `Preamble` part "
	"whose first line is the `#version` directive");
static_assert(CheckShaderProgramDesc(KHdrResolveFragmentProgramDesc).IsLegal(),
	"`RenderKit.HdrResolve.Fragment` must satisfy the assembly contract at BUILD time: ONE `Preamble`, the "
	"shared tone-curve text ONCE, the generated block at its position, and no text used twice");

static_assert(KHdrResolveVertexProgramParts.size() == 1u
		&& KHdrResolveVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KHdrResolveVertexProgramParts[0].Text == KHdrResolveVertexShader,
	"the vertex program is the WHOLE frozen `.glsl` as its `Preamble`: no prologue was fabricated, so an "
	"edit to the triangle's text reaches the compiled stage with nothing to keep in sync");
static_assert(CountVersionDirectives(KHdrResolveVertexProgramParts[0].Text) == 1u
		&& FirstLineOf(KHdrResolveVertexProgramParts[0].Text) == "#version 450",
	"the vertex `Preamble` carries exactly ONE `#version`, on its FIRST line -- glslang accepts the "
	"directive only as the first token of a stage");

static_assert(KHdrResolveUniformBlockParts.size() == 3u
		&& KHdrResolveUniformBlockParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KHdrResolveUniformBlockParts[1].Text
			== std::string_view{ RenderKitDetail::KHdrResolveBlockGlsl }
		&& KHdrResolveUniformBlockParts[1].Binding.empty()
		&& KHdrResolveUniformBlockParts[1].BindingMacro.empty(),
	"the block table is `[head][HdrResolveBlock][tail]`, and the declaration IS the generated text with "
	"NO slot token -- the `.block` bakes the literal `binding 0`, so the assembler adds no `#undef` / "
	"`#define` line and the assembled bytes equal the parts' bytes");
static_assert(KHdrResolveUniformBlockParts[0].Text.ends_with("\n")
		&& KHdrResolveUniformBlockParts[2].Text.empty(),
	"the snippet's head ends with the '\\n' that preceded the marker and its tail is EMPTY (the marker is "
	"the snippet's last line, which the `.glsl` does not terminate with a newline) -- the two facts that "
	"make the byte-identical splice of the pre-F2 `Source.replace` reproducible from parts");

static_assert(KHdrResolveFragmentProgramParts.size() == 6u
		&& KHdrResolveFragmentProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KHdrResolveFragmentProgramParts[1].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[2].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[3].Type == EShaderProgramPartType::BlockDeclaration
		&& KHdrResolveFragmentProgramParts[4].Type == EShaderProgramPartType::SourceText
		&& KHdrResolveFragmentProgramParts[5].Type == EShaderProgramPartType::SourceText,
	"the fragment program is SIX parts in byte order: [Preamble][tone curves][snippet head][the generated "
	"block][snippet tail][body] -- the order the pre-F2 append sequence produced, now a list");
static_assert(KHdrResolveFragmentProgramParts[1].Text == std::string_view{ KPostProcessMathGlsl },
	"part 1 IS the shared tone-curve text (`KPostProcessMathGlsl`), not a copy of it: the resolve and "
	"`PostProcess.ToneMap` run literally the same AgX / ACES / Reinhard code");
static_assert(KHdrResolveFragmentProgramParts[4].Text.empty(),
	"part 4 is the snippet's EMPTY tail (the marker was its last line), kept in the list so this table's "
	"size stays a pure function of the marker count");
static_assert(KHdrResolveFragmentProgramParts[5].Text == KHdrResolveFragmentBody,
	"the LAST part is the fragment body itself, so the stage's own text is spliced verbatim after the "
	"declaration it reads");

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The PRODUCTION builders -- one line each, and no second assembly path
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The vertex stage's GLSL: `AssembleShaderProgram(KHdrResolveVertexProgramDesc)`.
///
/// There is no other route from a desc to bytes anywhere in the engine, so "the plugin appends a
/// `#version`" is no longer expressible: the bytes are the `Preamble` part.
[[nodiscard]] inline std::string BuildHdrResolveVertexSource()
{
	return AssembleShaderProgram(KHdrResolveVertexProgramDesc);
}

/// @brief The fragment stage's GLSL: `AssembleShaderProgram(KHdrResolveFragmentProgramDesc)`.
///
/// The prologue, the shared tone curves, the generated `std140` declaration and the body are FOUR
/// responsibilities expressed as SIX typed parts; this function owns none of them, it only walks the list.
[[nodiscard]] inline std::string BuildHdrResolveFragmentSource()
{
	return AssembleShaderProgram(KHdrResolveFragmentProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 6) **DIAGNOSTIC-ONLY** -- the pre-F2 assembly, kept VERBATIM as the byte-identity oracle
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// F2's acceptance criterion is "the migration changed no shader text", and the only way to PROVE it is to
// keep the code the desc replaced and compare the two PATHS. Nothing in production calls anything below:
// `Samples/Sandbox/Private/B6_RenderKitTests.h` does, by length, by bytes and by SHA-256.
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this together
// with them (the marker is the only thing this oracle needs that the desc does not).

namespace RenderKitShaderDetail
{

/// @brief **DIAGNOSTIC-ONLY** -- replaces `Source`'s ONE `KShaderBlockMarker` with the generated block text.
///
/// This is `SubstituteUboBlockMarker` as it shipped before F2, unchanged: a `find` for the marker, a fatal
/// check that it occurs exactly once, and an in-place `replace`. It emitted NO `#undef` / `#define` pair
/// (the block's `.block` carries a literal binding), which is the reason the desc-driven path is
/// byte-identical with a `BlockPart` that carries no slot token.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Glsl   the generated `KHdrResolveBlockGlsl`.
inline void SpliceUboBlockMarkerLegacy(std::string& Source, std::string_view Glsl)
{
	const std::size_t At = Source.find(KShaderBlockMarker);
	MAHO_CHECKF(At != std::string::npos
			&& Source.find(KShaderBlockMarker, At + KShaderBlockMarker.size()) == std::string::npos,
		"the RenderKit fragment source must carry the block marker '//@MAHO_UBO_BLOCK@' EXACTLY once: "
		"none means the .glsl lost the position of its declaration, two mean an ambiguous splice "
		"position");
	if (At == std::string::npos)
	{
		// Unreachable: the `static_assert` above proves the count, and `MAHO_CHECKF` terminates in a
		// checked build. Returning the unspliced source keeps this a total function in a shipping build
		// (the shader then fails to compile, loudly, instead of the pipeline reading a half-built source).
		return;
	}
	Source.replace(At, KShaderBlockMarker.size(), Glsl);
}

} // namespace RenderKitShaderDetail

/// @brief **DIAGNOSTIC-ONLY** -- the vertex stage as F2 found it: the frozen literal, handed to the
///        compiler as-is. The desc path returns the same bytes because its only part IS that literal.
[[nodiscard]] inline std::string BuildHdrResolveVertexSourceLegacy()
{
	return std::string(KHdrResolveVertexShader);
}

/// @brief **DIAGNOSTIC-ONLY** -- the fragment stage as F2 found it: `#version`, the shared tone curves, the
///        marker-spliced block snippet, the body.
///
/// This is `FHdrResolveFeature::InitializeResources`'s pre-F2 append sequence, VERBATIM, including the
/// `256u` reserve padding and the ORDER of the four `+=` statements (that order IS the shader).
[[nodiscard]] inline std::string BuildHdrResolveFragmentSourceLegacy()
{
	const std::string_view MathGlsl{ KPostProcessMathGlsl };

	std::string UniformBlockSource{ KHdrResolveUniformBlockGlsl };
	RenderKitShaderDetail::SpliceUboBlockMarkerLegacy(UniformBlockSource,
		RenderKitDetail::KHdrResolveBlockGlsl);

	std::string FragmentSource;
	FragmentSource.reserve(256u + MathGlsl.size() + UniformBlockSource.size()
		+ KHdrResolveFragmentBody.size());
	FragmentSource += "#version 450\n";
	FragmentSource += MathGlsl;
	FragmentSource += UniformBlockSource;
	FragmentSource += KHdrResolveFragmentBody;
	return FragmentSource;
}

} // namespace Maho::RenderKit