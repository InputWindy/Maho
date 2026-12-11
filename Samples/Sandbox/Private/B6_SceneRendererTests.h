/// @file
/// @brief ACCEPTANCE SUITE for **F2 on the `SceneRenderer` plugin's four GLSL stages** — the forward mesh
///        vertex / fragment pair and the thin normal+roughness G-buffer pair
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## What the plugin migration did
///
/// `Plugins/Rendering/SceneRenderer/Private/SceneRendererModule.cpp` assembled every stage itself:
/// `KUboBlockMarker` + `CountBlockMarkers` + `SpliceBlockMarkers` — one `find("//@MAHO_UBO_BLOCK@")` and a
/// `replace`-equivalent `append` per generated declaration, at RUN time, with a `push_back('\n')` of its own
/// after each one. All of that is GONE, and the four stages are now `constexpr FShaderProgramDesc`s in
/// `Private/SceneRendererShaders.h`:
///
///   | desc | parts | shape |
///   |---|---|---|
///   | `KVertexProgramDesc`              | 7 | `[Preamble][SCENE BLOCK][\n][between][PUSH BLOCK][\n][tail]` |
///   | `KFragmentProgramDesc`            | 4 | `[Preamble][SCENE BLOCK][\n][tail]` |
///   | `KThinNormalVertexProgramDesc`    | 1 | `[Preamble]` (the whole `.glsl`: no marker at all) |
///   | `KThinNormalFragmentProgramDesc`  | 4 | `[Preamble][CAMERA BLOCK][\n][tail]` |
///
/// with `BuildSceneRenderer*Source()` as the ONE production entry point (one `AssembleShaderProgram` call) and
/// the pre-F2 splice retained as `BuildSceneRenderer*SourceLegacy()` (`DIAGNOSTIC-ONLY`, the byte oracle).
///
/// ## Why this suite does NOT `#include` the plugin's header (and grades the SHAPE instead)
///
/// `SceneRenderer` has no `Public/` directory, so `maho_add_plugin` creates no `SceneRenderer.Interfaces`
/// target, and that is exactly what the two generators report at configure time:
/// `maho_embed_shaders(SceneRenderer)` logs "no 'SceneRenderer.Interfaces' target exists; the generated headers
/// stay private to this plugin", and `maho_generate_ubo_layout` adds its `GeneratedUboLayout/` directory
/// PRIVATE for the same reason. This executable links neither the plugin target nor such an interface, so
/// `Private/SceneRendererShaders.h` — which includes `Shaders/KSceneRendererVertexShader.glsl.h` and
/// `MeshSceneUniform.generated.h` — would be an immediate **C1083** here. It is included by
/// `SceneRendererModule.cpp` only, and the plugin pins its OWN descs there, at BUILD time, where the generated
/// bytes really are visible (`static_assert(CheckShaderProgramDesc(...).IsLegal())`, the marker counts, the
/// `#version 450` line, and the closed-form assembled byte count).
///
/// What is left for this suite is the part a plugin cannot prove to itself: that the SHAPE every one of
/// those descs uses assembles the bytes the pre-F2 splice produced. FOUR fixtures reproduce the plugin's
/// marker geometry EXACTLY —
///
///   * `KVertexStageGlsl`              : two markers on ADJACENT lines (the scene block, then the push range);
///   * `KFragmentStageGlsl`            : one marker (the scene block the two forward stages share);
///   * `KThinNormalFragmentStageGlsl`  : one marker, a DIFFERENT generated text (the camera block);
///   * `KFullScreenStageGlsl`          : no marker at all (the thin G-buffer's vertex stage);
///
/// — and each is reconciled against an independent oracle holding the PRE-F2 algorithm verbatim, so the two
/// properties the migration had to preserve are CI results here:
///
///   1. **the bytes** (A): length, BYTES and SHA-256 of desc-driven vs pre-F2, plus the marker / directive /
///      `GD_UBO_BINDING` counts and the closed-form byte accounting;
///   2. **the traps** (C): the one `'\n'` the old splice pushed must come from DISTINCT offsets of one object
///      (a shared constant is refused as `DuplicatedPart` — the exact failure this batch had to avoid), a
///      desc whose first slice is NOT a `Preamble` has no `#version` at all, and a `#version` that is not on
///      the first line of its `Preamble` is refused (`PreambleVersionNotFirstLine`).
///
/// Contract of this header (identical to every other `B*Tests.h`): `Main.cpp` includes it AFTER the
/// `Expect(bool, const char*)` primitive is declared and calls `RunB6SceneRendererAssemblyTests()` once. It is
/// PURE CPU: no device, no plugin install, no window, no file. And it edits nothing else — no `Main.cpp`, no
/// `.glsl`, no `.block`, no plugin source.
#pragma once

// The assembly contract itself — `Render.Interfaces` is linked by `MahoSandbox`, and this header is the ONLY
// thing this suite needs from the renderer (no device, no service).
#include <Render/ShaderProgramDesc.h>

// `MAHO_CHECKF`, which the retained pre-F2 oracle reports a marker mismatch through (Core is header +
// `MahoCore.dll`, which this executable already links).
#include <Core/Base/Fatal.h>

// The engine's FIPS 180-4 SHA-256 (`Material.Interfaces` is an include path): the digest is never the only
// evidence — the full bytes are compared as well — but it makes a drift readable in the log.
#include <Material/MaterialShaderABI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB6SceneRenderer
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`). `using`-declarations, not
// `using namespace`: this header is included into `Main.cpp`'s translation unit and must import nothing
// into it.
using Maho::AppendMarkedProgramParts;
using Maho::AssembleShaderProgram;
using Maho::BlockPart;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramAssemblyCheck;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;
using Maho::MakeMarkedProgramParts;
using Maho::PreamblePart;
using Maho::SourcePart;

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// The fixture: the SceneRenderer plugin's marker geometry, reproduced exactly
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The texts below are NOT the plugin's shipped shader bytes (this executable cannot see them) — they are a
// faithful reproduction of their SHAPE: a COMPLETE stage whose byte 0 is `#version 450`, a comment block,
// then `//@MAHO_UBO_BLOCK@` on lines of its own where a hand-written `layout(...) uniform ...` used to sit,
// and a body. That shape is what the descs encode, and it is what the oracle below assembles.
namespace Fixture
{

/// @brief The forward-mesh VERTEX stage's geometry: TWO markers on ADJACENT lines (scene, then push).
///
/// Adjacency matters: the slice between the two markers is exactly one line feed, which is why the
/// assembled stage reads `}\n\n\n` after the scene declaration (the generated block's own line feed, the
/// byte the splice pushed, and the newline that ended the marker line).
inline constexpr std::string_view KVertexStageGlsl =
	"#version 450\n"
	"\n"
	"layout(location = 0) in vec3 InPosition;\n"
	"layout(location = 1) in vec3 InNormal;\n"
	"layout(location = 2) in vec2 InUV;\n"
	"layout(location = 3) in vec4 InTangent;\n"
	"\n"
	"// The scene block and the per-draw PUSH range are GENERATED: one marker each, in THIS order.\n"
	"//@MAHO_UBO_BLOCK@\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(location = 0) out vec3 vWorldPosition;\n"
	"void main()\n"
	"{\n"
	"    const vec4 WorldPosition = uObject.Model * vec4(InPosition, 1.0);\n"
	"    vWorldPosition = (uScene.ViewProj * WorldPosition).xyz;\n"
	"}\n";

/// @brief The forward-mesh FRAGMENT stage's geometry: ONE marker (the scene block the two stages share).
inline constexpr std::string_view KFragmentStageGlsl =
	"#version 450\n"
	"\n"
	"layout(location = 0) in vec3 vWorldPosition;\n"
	"\n"
	"// The scene block is GENERATED and is the SAME `.block` the vertex stage declares.\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(set = 0, binding = 4) uniform sampler2D uAlbedoMap;\n"
	"layout(location = 0) out vec4 OutColor;\n"
	"void main()\n"
	"{\n"
	"    OutColor = texture(uAlbedoMap, vec2(0.0)) * uScene.LightDirectionAndAmbient.w;\n"
	"}\n";

/// @brief The thin G-buffer's VERTEX stage's geometry: NO marker at all (one oversized triangle).
inline constexpr std::string_view KFullScreenStageGlsl =
	"#version 450\n"
	"\n"
	"void main()\n"
	"{\n"
	"    const vec2 Corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));\n"
	"    gl_Position = vec4(Corner * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

/// @brief The thin G-buffer's FRAGMENT stage's geometry: ONE marker, a DIFFERENT generated block (the camera
///        block, not the scene block) -- the same geometry as the forward fragment stage with another text.
inline constexpr std::string_view KThinNormalFragmentStageGlsl =
	"#version 450\n"
	"\n"
	"// The camera block is GENERATED: one marker, at the position its hand-written declaration occupied.\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;\n"
	"layout(location = 0) out vec4 OutNormalRoughness;\n"
	"void main()\n"
	"{\n"
	"    OutNormalRoughness = vec4(uThin.CameraForward.xyz, uThin.CameraPosition.w);\n"
	"}\n";

/// @brief The generated `SceneUniformBlock` declaration, shaped like `MeshSceneUniform.generated.h` (it ends
///        with a line feed, exactly as the generator emits it — that is why the splice's extra `'\n'` shows
///        up as a blank line).
inline constexpr std::string_view KSceneBlockGlsl =
	"layout(std140, set = 0, binding = 0) uniform SceneUniformBlock\n"
	"{\n"
	"    layout(offset = 0) mat4 ViewProj;\n"
	"    layout(offset = 64) vec4 CameraPos;\n"
	"    layout(offset = 80) vec4 LightDirectionAndAmbient;\n"
	"} uScene;\n";

/// @brief The generated per-draw PUSH range, shaped like `MeshObjectPush.generated.h`.
inline constexpr std::string_view KPushBlockGlsl =
	"layout(push_constant) uniform ObjectPushConstantBlock\n"
	"{\n"
	"    layout(offset = 0) mat4 Model;\n"
	"    layout(offset = 64) vec4 BaseColor;\n"
	"} uObject;\n";

/// @brief The generated camera block, shaped like `ThinNormal.generated.h`.
inline constexpr std::string_view KCameraBlockGlsl =
	"layout(std140, set = 0, binding = 0) uniform ThinNormalBlock\n"
	"{\n"
	"    layout(offset = 0) vec4 CameraPosition;\n"
	"    layout(offset = 16) vec4 CameraForward;\n"
	"} uThin;\n";

/// @brief The generated declarations of each stage, IN MARKER ORDER (the plugin's `K<Stage>Blocks`).
inline constexpr std::array<std::string_view, 2u> KVertexStageBlocks = { {
	KSceneBlockGlsl,
	KPushBlockGlsl,
} };
inline constexpr std::array<std::string_view, 1u> KFragmentStageBlocks = { {
	KSceneBlockGlsl,
} };
inline constexpr std::array<std::string_view, 1u> KThinNormalFragmentStageBlocks = { {
	KCameraBlockGlsl,
} };
inline constexpr std::array<std::string_view, 0u> KFullScreenStageBlocks = {};

/// @brief The ONE byte the pre-F2 splice pushed after every declaration, as FOUR different views.
///
/// This is the trap the migration had to survive, so the fixture reproduces BOTH the right and the wrong
/// spelling: the four views below are consecutive offsets of ONE object (different `data()`), while `C1`
/// shows what a single shared constant does to `CheckShaderProgramPartIdentity`.
inline constexpr std::string_view KNewlineBank = "\n\n\n\n";
inline constexpr std::string_view KVertexSceneTerminator = KNewlineBank.substr(0u, 1u);
inline constexpr std::string_view KVertexPushTerminator = KNewlineBank.substr(1u, 1u);
inline constexpr std::string_view KFragmentSceneTerminator = KNewlineBank.substr(2u, 1u);
inline constexpr std::string_view KCameraTerminator = KNewlineBank.substr(3u, 1u);

inline constexpr std::array<std::string_view, 2u> KVertexStageTerminators = { {
	KVertexSceneTerminator,
	KVertexPushTerminator,
} };
inline constexpr std::array<std::string_view, 1u> KFragmentStageTerminators = { {
	KFragmentSceneTerminator,
} };
inline constexpr std::array<std::string_view, 1u> KThinNormalFragmentStageTerminators = { {
	KCameraTerminator,
} };
inline constexpr std::array<std::string_view, 0u> KFullScreenStageTerminators = {};

/// @brief The block parts of each stage (`Binding` EMPTY: the generated declaration names its own slot).
inline constexpr std::array<FShaderProgramPart, 2u> KVertexStageBlockParts = { {
	BlockPart(KSceneBlockGlsl),
	BlockPart(KPushBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KFragmentStageBlockParts = { {
	BlockPart(KSceneBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 1u> KThinNormalFragmentStageBlockParts = { {
	BlockPart(KCameraBlockGlsl),
} };
inline constexpr std::array<FShaderProgramPart, 0u> KFullScreenStageBlockParts = {};

namespace Detail
{

/// @brief `MakeMarkedProgramParts` PLUS the `'\n'` the pre-F2 splice pushed after every declaration.
///
/// The SAME interleave the plugin header performs (it is 15 lines of index arithmetic, and a shared helper
/// would have to live in `Render/ShaderProgramDesc.h`, which is read-only for this batch): the public
/// primitive produces `[slice][block]...[tail]`, this puts the legacy byte back between them
/// (`[slice][BLOCK][\n]...[tail]`, `3 * N + 1` parts). Everything else — the marker scan, the marker being
/// consumed, the slice / tail boundaries, the first slice becoming the `Preamble` — is the primitive's.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 3u * BlockCount + 1u> MakeSplicedParts(
	std::string_view Literal, const std::array<FShaderProgramPart, BlockCount>& Blocks,
	const std::array<std::string_view, BlockCount>& Terminators) noexcept
{
	const std::array<FShaderProgramPart, 2u * BlockCount + 1u> Marked =
		MakeMarkedProgramParts(Literal, Blocks, /*bFirstSliceIsPreamble=*/true);

	std::array<FShaderProgramPart, 3u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		Parts[Cursor] = Marked[2u * Index];
		++Cursor;
		Parts[Cursor] = Marked[2u * Index + 1u];
		++Cursor;
		Parts[Cursor] = SourcePart(Terminators[Index]);
		++Cursor;
	}
	Parts[Cursor] = Marked[2u * BlockCount];
	return Parts;
}

} // namespace Detail

/// @brief The fixture descs, built exactly like the plugin's (same interleave, same flags).
inline constexpr auto KVertexStageParts = Detail::MakeSplicedParts(
	KVertexStageGlsl, KVertexStageBlockParts, KVertexStageTerminators);
inline constexpr auto KFragmentStageParts = Detail::MakeSplicedParts(
	KFragmentStageGlsl, KFragmentStageBlockParts, KFragmentStageTerminators);
inline constexpr auto KThinNormalFragmentStageParts = Detail::MakeSplicedParts(
	KThinNormalFragmentStageGlsl, KThinNormalFragmentStageBlockParts, KThinNormalFragmentStageTerminators);
inline constexpr auto KFullScreenStageParts = Detail::MakeSplicedParts(
	KFullScreenStageGlsl, KFullScreenStageBlockParts, KFullScreenStageTerminators);

inline constexpr FShaderProgramDesc KVertexStageDesc = {
	"B6.Fixture.Vertex",
	EShaderStageType::Vertex,
	KVertexStageParts,
};
inline constexpr FShaderProgramDesc KFragmentStageDesc = {
	"B6.Fixture.Fragment",
	EShaderStageType::Fragment,
	KFragmentStageParts,
};
inline constexpr FShaderProgramDesc KThinNormalFragmentStageDesc = {
	"B6.Fixture.ThinNormalFragment",
	EShaderStageType::Fragment,
	KThinNormalFragmentStageParts,
};
inline constexpr FShaderProgramDesc KFullScreenStageDesc = {
	"B6.Fixture.FullScreen",
	EShaderStageType::Vertex,
	KFullScreenStageParts,
};

} // namespace Fixture

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc of this shape that could not be assembled does not compile
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. The four fixture descs are `constexpr` (every part is a
// literal, a block text or a one-byte terminator), so their legality is a build-time fact of `MahoSandbox`
// itself -- independently of the plugin that pins the same rules for its own four descs.

static_assert(KShaderBlockMarker == "//@MAHO_UBO_BLOCK@",
	"B6: the fixture below spells the marker literally, so this pins it to the ONE token the plugin's `.glsl` "
	"files carry -- a second spelling would make the whole reconciliation meaningless");
static_assert(CountShaderBlockMarkers(Fixture::KVertexStageGlsl) == 2u
		&& CountShaderBlockMarkers(Fixture::KFragmentStageGlsl) == 1u
		&& CountShaderBlockMarkers(Fixture::KThinNormalFragmentStageGlsl) == 1u
		&& CountShaderBlockMarkers(Fixture::KFullScreenStageGlsl) == 0u,
	"B6: the four fixtures carry 2 / 1 / 1 / 0 markers -- the marker geometry of the plugin's vertex, "
	"fragment, thin-normal-fragment and thin-normal-vertex stages");
static_assert(Fixture::KVertexStageParts.size() == 7u && Fixture::KFragmentStageParts.size() == 4u
		&& Fixture::KThinNormalFragmentStageParts.size() == 4u
		&& Fixture::KFullScreenStageParts.size() == 1u,
	"B6: `2 * N + 1` parts from the public primitive plus ONE pushed line feed per declaration is "
	"`3 * N + 1`: 7 / 4 / 4 / 1 for the four fixtures");
static_assert(Fixture::KVertexStageParts[0u].Type == EShaderProgramPartType::Preamble
		&& Fixture::KFragmentStageParts[0u].Type == EShaderProgramPartType::Preamble
		&& Fixture::KThinNormalFragmentStageParts[0u].Type == EShaderProgramPartType::Preamble
		&& Fixture::KFullScreenStageParts[0u].Type == EShaderProgramPartType::Preamble,
	"B6: the first slice of a COMPLETE stage is its `Preamble` -- all four fixtures (and all four of the "
	"plugin's `.glsl`) open with the directive at byte 0");
static_assert(FirstLineOf(Fixture::KVertexStageParts[0u].Text) == "#version 450"
		&& FirstLineOf(Fixture::KFragmentStageParts[0u].Text) == "#version 450"
		&& FirstLineOf(Fixture::KThinNormalFragmentStageParts[0u].Text) == "#version 450"
		&& FirstLineOf(Fixture::KFullScreenStageParts[0u].Text) == "#version 450",
	"B6: `#version 450` is the FIRST LINE of every `Preamble`, i.e. the first token of the stage");
static_assert(Fixture::KVertexStageParts[1u].Type == EShaderProgramPartType::BlockDeclaration
		&& Fixture::KVertexStageParts[1u].Text == Fixture::KSceneBlockGlsl
		&& Fixture::KVertexStageParts[4u].Type == EShaderProgramPartType::BlockDeclaration
		&& Fixture::KVertexStageParts[4u].Text == Fixture::KPushBlockGlsl
		&& Fixture::KThinNormalFragmentStageParts[1u].Type
			== EShaderProgramPartType::BlockDeclaration
		&& Fixture::KThinNormalFragmentStageParts[1u].Text == Fixture::KCameraBlockGlsl,
	"B6: the declarations land at their MARKER positions (vertex: parts 1 and 4; thin-normal fragment: part "
	"1) -- a list index, never a search result");
static_assert(Fixture::KVertexStageParts[2u].Text == Fixture::KVertexSceneTerminator
		&& Fixture::KVertexStageParts[5u].Text == Fixture::KVertexPushTerminator
		&& Fixture::KFragmentStageParts[2u].Text == Fixture::KFragmentSceneTerminator,
	"B6: each declaration is followed by ITS terminator -- the byte `Source.push_back('\\n')` pushed");
static_assert(Fixture::KVertexStageParts[3u].Text == std::string_view("\n"),
	"B6: the vertex fixture's two markers are adjacent, so the slice between them is exactly one line feed");
static_assert(CheckShaderProgramDesc(Fixture::KVertexStageDesc).IsLegal()
		&& CheckShaderProgramDesc(Fixture::KFragmentStageDesc).IsLegal()
		&& CheckShaderProgramDesc(Fixture::KThinNormalFragmentStageDesc).IsLegal()
		&& CheckShaderProgramDesc(Fixture::KFullScreenStageDesc).IsLegal(),
	"B6: every fixture desc satisfies the assembly contract at BUILD time: one `Preamble` carrying the ONE "
	"`#version` line, first, the declarations at their positions, and no duplicated part");

namespace Detail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// The helpers (unqualified, inside `Detail`: the test bodies below name them fully qualified)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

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

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher.
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief `Literal`'s byte count with every marker replaced by `BlockBytes + 1` -- the pre-F2 splice's size.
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

/// @brief The text after `Literal`'s LAST marker (the whole literal when it has none).
[[nodiscard]] inline std::string_view TailAfterLastMarker(std::string_view Literal)
{
	const std::size_t At = Literal.rfind(KShaderBlockMarker);
	if (At == std::string_view::npos)
	{
		return Literal;
	}
	return Literal.substr(At + KShaderBlockMarker.size());
}

/// @brief The pre-F2 splice, VERBATIM: one `find` + `append` per block, plus the pushed `'\n'`.
///
/// This is the algorithm `SceneRendererModule.cpp` ran before this batch (its `KUboBlockMarker` was the very
/// token `KShaderBlockMarker` names, so the oracle uses the public constant). It is the ORACLE: every
/// property below is graded against its bytes, never against another desc.
///
/// **DIAGNOSTIC-ONLY** -- only a test calls it; nothing in the engine does.
[[nodiscard]] inline std::string SpliceBlockMarkersLegacy(std::string_view Kernel,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountShaderBlockMarkers(Kernel);
	MAHO_CHECKF(Markers == Blocks.size(),
		"the B6 fixture must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block");
	if (Markers != Blocks.size())
	{
		return std::string(Kernel);
	}

	std::size_t Capacity = Kernel.size();
	for (const std::string_view Block : Blocks)
	{
		Capacity += Block.size() + 1u;
	}

	std::string Source;
	Source.reserve(Capacity);

	std::size_t Cursor = 0u;
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Kernel.find(KShaderBlockMarker, Cursor);
		Source.append(Kernel.substr(Cursor, At - Cursor));
		Source.append(Block);
		Source.push_back('\n');
		Cursor = At + KShaderBlockMarker.size();
	}
	Source.append(Kernel.substr(Cursor));
	return Source;
}

/// @brief The RUN-time twin of the fixture table: `AppendMarkedProgramParts` + the same interleave.
///
/// The constexpr form cannot be used for a dynamic `Body`, so the assembly primitives also expose the
/// run-time appender; this reproduces the fixture's part list through it and the B block asserts the two
/// entry points agree item by item. That is the property a migration of a DYNAMIC stage depends on.
[[nodiscard]] inline std::vector<FShaderProgramPart> AppendSplicedParts(std::string_view Literal,
	std::span<const FShaderProgramPart> Blocks, std::span<const std::string_view> Terminators)
{
	std::vector<FShaderProgramPart> Marked;
	AppendMarkedProgramParts(Marked, Literal, Blocks, /*bFirstSliceIsPreamble=*/true);

	std::vector<FShaderProgramPart> Spliced;
	Spliced.reserve(Marked.size() + Terminators.size());
	std::size_t TerminatorIndex = 0u;
	for (const FShaderProgramPart& Part : Marked)
	{
		Spliced.push_back(Part);
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			if (TerminatorIndex < Terminators.size())
			{
				Spliced.push_back(SourcePart(Terminators[TerminatorIndex]));
			}
			++TerminatorIndex;
		}
	}
	return Spliced;
}

/// @brief A desc over a RUN-time part list (the assembler takes a `std::span` of parts, so this is enough).
[[nodiscard]] inline FShaderProgramDesc MakeDesc(std::string_view Id, EShaderStageType Stage,
	const std::vector<FShaderProgramPart>& Parts)
{
	return FShaderProgramDesc{ Id, Stage, Parts };
}

/// @brief The facts EVERY assembled fixture must satisfy, whatever produced it.
///
///   1. the digest is FED (a reconciliation of two empty strings would also "agree");
///   2. the source is non-empty;
///   3. the same LENGTH as the oracle, and the same CLOSED-FORM length as the literal + blocks;
///   4. HARD: the same BYTES as the pre-F2 splice;
///   5. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence;
///   6. `#version 450` at byte 0, and exactly ONE directive (a COMPLETE stage, never a fragment);
///   7. ZERO leftover `//@MAHO_UBO_BLOCK@` markers;
///   8. ZERO `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING` lines: the plugin's `.block` files bake their
///      slot into the generated declaration, so a BOUND block part would be a byte-level regression;
///   9. the text after the LAST marker appears ONCE, at the END (the tail was appended exactly once).
inline void ExpectAssemblyFacts(std::string_view Label, std::string_view Assembled,
	std::string_view Legacy, std::string_view Literal, std::span<const std::string_view> Blocks)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B6] %.*s: desc %s (%zu B) / pre-F2 %s (%zu B)\n", static_cast<int>(Label.size()),
		Label.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(AssembledDigest.IsValid(),
		(std::string(Label) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Label) + ": the desc-driven source is not empty").c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Label) + ": the desc path and the pre-F2 path produce the same LENGTH").c_str());
	Expect(Assembled.size() == ExpectedSplicedBytes(Literal, Blocks),
		(std::string(Label) + ": the length is the closed form -- literal minus markers, plus declarations, "
			"plus ONE pushed line feed each").c_str());
	Expect(Assembled == Legacy,
		(std::string(Label) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-F2 source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Label) + ": HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with("#version 450"),
		(std::string(Label) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Label) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Label) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Label) + ": no 'GD_UBO_BINDING' pair -- a bound block part would change the bytes")
			.c_str());

	const std::string_view Tail = TailAfterLastMarker(Literal);
	Expect(!Tail.empty() && Assembled.ends_with(Tail),
		(std::string(Label) + ": the stage's last section is at the END of the source").c_str());
	Expect(CountOccurrencesOf(Assembled, Tail) == 1u,
		(std::string(Label) + ": ... and it occurs exactly ONCE (the tail was appended exactly once)")
			.c_str());
}

/// @brief `ExpectAssemblyFacts` PLUS the desc-shape facts of ONE fixture stage.
inline void ExpectReconciled(std::string_view Label, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::string_view Literal,
	std::span<const std::string_view> Blocks, std::size_t ExpectedBlockParts)
{
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Label) + ": the desc satisfies the assembly contract").c_str());
	Expect(Assembled == AssembleShaderProgram(Desc),
		(std::string(Label) + ": the builder IS the assembler -- it hand-appends nothing").c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Label) + ": the desc fills no `Defines` -- the field is reserved and refused, never "
			"silently ignored").c_str());
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0u].Text.starts_with("#version 450"),
		(std::string(Label) + ": part 0 IS the `Preamble`, and it starts with '#version 450'").c_str());

	std::size_t BlockParts = 0u;
	bool bEveryBlockIsLiteral = true;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++BlockParts;
			bEveryBlockIsLiteral = bEveryBlockIsLiteral && Part.Binding.empty()
				&& Part.BindingMacro.empty();
		}
	}
	Expect(BlockParts == ExpectedBlockParts,
		(std::string(Label) + ": the desc declares the expected number of blocks").c_str());
	Expect(bEveryBlockIsLiteral,
		(std::string(Label) + ": every `BlockDeclaration` carries an EMPTY Binding (the generated "
			"declaration names its own slot)").c_str());

	ExpectAssemblyFacts(Label, Assembled, Legacy, Literal, Blocks);
}

} // namespace Detail

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The FOUR stage geometries -- each desc vs the retained pre-F2 oracle
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A1..A12: the forward-mesh vertex stage (2 markers), the two ONE-marker stages (the shared scene
///        block, the camera block) and the NO-marker stage, each reconciled byte for byte against
///        `SpliceBlockMarkersLegacy`.
inline void TestB6StageGeometries()
{
	// A1: TWO adjacent markers. The assembled stage must read `}\n` + pushed `\n` + the marker line's own
	// `\n` after the scene declaration, and the same after the push range.
	const std::string VertexDesc   = AssembleShaderProgram(Fixture::KVertexStageDesc);
	const std::string VertexLegacy =
		Detail::SpliceBlockMarkersLegacy(Fixture::KVertexStageGlsl, Fixture::KVertexStageBlocks);
	Detail::ExpectReconciled("B6.A1 SceneRenderer.Vertex shape", Fixture::KVertexStageDesc, VertexDesc,
		VertexLegacy, Fixture::KVertexStageGlsl, Fixture::KVertexStageBlocks, 2u);

	// A2: ONE marker -- the scene block the vertex and the fragment stage share (one `.block`, one generated
	// text, two stages).
	const std::string FragmentDesc   = AssembleShaderProgram(Fixture::KFragmentStageDesc);
	const std::string FragmentLegacy =
		Detail::SpliceBlockMarkersLegacy(Fixture::KFragmentStageGlsl, Fixture::KFragmentStageBlocks);
	Detail::ExpectReconciled("B6.A2 SceneRenderer.Fragment shape", Fixture::KFragmentStageDesc, FragmentDesc,
		FragmentLegacy, Fixture::KFragmentStageGlsl, Fixture::KFragmentStageBlocks, 1u);

	// A2b: the OTHER one-marker geometry -- the thin G-buffer's CAMERA block. Same shape, different generated
	// text: the plugin has two such stages and they must not end up sharing one desc.
	const std::string ThinNormalFragmentDesc =
		AssembleShaderProgram(Fixture::KThinNormalFragmentStageDesc);
	const std::string ThinNormalFragmentLegacy = Detail::SpliceBlockMarkersLegacy(
		Fixture::KThinNormalFragmentStageGlsl, Fixture::KThinNormalFragmentStageBlocks);
	Detail::ExpectReconciled("B6.A2b SceneRenderer.ThinNormalFragment shape",
		Fixture::KThinNormalFragmentStageDesc, ThinNormalFragmentDesc, ThinNormalFragmentLegacy,
		Fixture::KThinNormalFragmentStageGlsl, Fixture::KThinNormalFragmentStageBlocks, 1u);

	// A3: NO marker (the thin G-buffer's vertex stage). The degenerate case must be the literal ITSELF: not
	// one byte longer, because there is no declaration to push a line feed after, and not one byte shorter.
	const std::string FullScreenSource = AssembleShaderProgram(Fixture::KFullScreenStageDesc);
	Expect(FullScreenSource == std::string(Fixture::KFullScreenStageGlsl),
		"B6.A3: the no-marker stage assembles to EXACTLY its `.glsl` -- zero markers means zero spliced "
		"bytes, and an implementation that always pushed a line feed would fail here");
	Expect(FullScreenSource.size() == Fixture::KFullScreenStageGlsl.size(),
		"B6.A4: ... and has exactly the literal's length");
	Expect(CountVersionDirectives(FullScreenSource) == 1u
			&& FullScreenSource.starts_with("#version 450"),
		"B6.A5: it is still a COMPLETE program: `#version 450` at byte 0, exactly one directive");

	// A6: the two forward-mesh stages are different sources, and the SHARED scene declaration lands in both
	// exactly once -- one `.block`, two stages, no second spelling that could drift.
	Expect(VertexDesc != FragmentDesc,
		"B6.A6: the vertex and fragment stages are different sources");
	Expect(Detail::CountOccurrencesOf(VertexDesc, Fixture::KSceneBlockGlsl) == 1u
			&& Detail::CountOccurrencesOf(FragmentDesc, Fixture::KSceneBlockGlsl) == 1u,
		"B6.A7: the SAME generated scene declaration lands in both stages, exactly once each");
	Expect(Detail::CountOccurrencesOf(VertexDesc, Fixture::KPushBlockGlsl) == 1u
			&& Detail::CountOccurrencesOf(FragmentDesc, Fixture::KPushBlockGlsl) == 0u,
		"B6.A8: the push range lands ONLY in the vertex stage (a fragment has no push constant)");

	// A9: the pushed byte really is a BLANK LINE -- the visible form of `Source.push_back('\n')`. With the
	// two markers on ADJACENT lines the scene declaration is followed by THREE line feeds: the generated
	// declaration's own, the one the splice pushed, and the one that ended the marker line. A FOURTH would
	// mean a byte nobody pushed.
	const std::string VertexSceneTail = std::string(Fixture::KSceneBlockGlsl) + "\n\n";
	Expect(VertexDesc.find(VertexSceneTail) != std::string::npos,
		"B6.A9: the vertex stage's scene declaration is followed by the pushed line feed and the marker "
		"line's own ending (three line feeds in total = a blank line where the marker stood)");
	Expect(VertexDesc.find(VertexSceneTail + "\n") == std::string::npos,
		"B6.A10: ... and NOT a fourth one: the adjacent-marker slice is exactly one line feed");

	// A11: the fragment stage's ONE marker is followed by the declaration, the pushed line feed and the tail,
	// which itself starts with two line feeds -- FOUR in total, because the `.glsl` keeps a blank line after
	// the marker line. Five would be a second pushed byte.
	const std::string FragmentSceneTail = std::string(Fixture::KSceneBlockGlsl) + "\n\n\n";
	Expect(FragmentDesc.find(FragmentSceneTail) != std::string::npos,
		"B6.A11: the fragment stage's scene declaration is followed by four line feeds (its own, the pushed "
		"one, and the two the `.glsl` keeps after the marker line)");
	Expect(FragmentDesc.find(FragmentSceneTail + "\n") == std::string::npos,
		"B6.A12: ... and not five: exactly ONE pushed byte per declaration, never one per marker line");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The two assembly entry points agree (the property a DYNAMIC stage depends on)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief B1..B4: the `constexpr` table and the run-time appender produce the SAME part list, item by item.
inline void TestB6PartListAlgebra()
{
	// B1: the run-time twin of the vertex fixture: `AppendMarkedProgramParts` + the interleave.
	const std::vector<FShaderProgramPart> VertexParts = Detail::AppendSplicedParts(
		Fixture::KVertexStageGlsl, Fixture::KVertexStageBlockParts, Fixture::KVertexStageTerminators);
	Expect(VertexParts.size() == Fixture::KVertexStageParts.size(),
		"B6.B1: `AppendMarkedProgramParts` plus the interleave produces the SAME number of parts as the "
		"`constexpr` table");
	bool bSameItems = VertexParts.size() == Fixture::KVertexStageParts.size();
	for (std::size_t Index = 0u; bSameItems && Index < VertexParts.size(); ++Index)
	{
		const FShaderProgramPart& RunTime = VertexParts[Index];
		const FShaderProgramPart& CompileTime = Fixture::KVertexStageParts[Index];
		bSameItems = RunTime.Type == CompileTime.Type && RunTime.Text == CompileTime.Text
			&& RunTime.Binding == CompileTime.Binding
			&& RunTime.BindingMacro == CompileTime.BindingMacro;
	}
	Expect(bSameItems,
		"B6.B2: ... and every part agrees in type, text and binding -- the compile-time and run-time routes "
		"are ONE Part list, not two implementations");

	// B3: assembling the run-time list gives the same bytes as assembling the constexpr desc.
	const std::string RunTimeSource = AssembleShaderProgram(
		Detail::MakeDesc("B6.Fixture.VertexRuntime", EShaderStageType::Vertex, VertexParts));
	Expect(RunTimeSource == AssembleShaderProgram(Fixture::KVertexStageDesc),
		"B6.B3: the run-time part list assembles to the SAME bytes as the `constexpr` desc -- so a stage "
		"whose body arrives at run time cannot take a different route to the assembler");

	// B4: ... and those bytes are the pre-F2 bytes, from the same oracle as A1.
	Expect(RunTimeSource == Detail::SpliceBlockMarkersLegacy(
			Fixture::KVertexStageGlsl, Fixture::KVertexStageBlocks),
		"B6.B4: ... and they are the pre-F2 splice's bytes");

	// B5: the fragment fixture through the run-time route as well (ONE marker, the simplest non-degenerate
	// table).
	const std::vector<FShaderProgramPart> FragmentParts = Detail::AppendSplicedParts(
		Fixture::KFragmentStageGlsl, Fixture::KFragmentStageBlockParts, Fixture::KFragmentStageTerminators);
	const FShaderProgramDesc FragmentRunTimeDesc =
		Detail::MakeDesc("B6.Fixture.FragmentRuntime", EShaderStageType::Fragment, FragmentParts);
	Expect(CheckShaderProgramDesc(FragmentRunTimeDesc).IsLegal()
			&& AssembleShaderProgram(FragmentRunTimeDesc)
				== Detail::SpliceBlockMarkersLegacy(
					Fixture::KFragmentStageGlsl, Fixture::KFragmentStageBlocks),
		"B6.B5: the ONE-marker fixture is also legal and byte-identical through the run-time route");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The traps this migration had to survive
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief C1..C5: the shared-terminator trap, the missing-`Preamble` trap and the misplaced-`#version` trap.
inline void TestB6AssemblyTraps()
{
	// C1: ONE shared terminator view for BOTH declarations -- the exact mistake a "just append '\n' twice"
	// desc makes. The identity rule compares `(data(), size())`, so the second terminator IS the first part
	// and the desc is refused as `DuplicatedPart` at run time (and at build time, by the `static_assert` the
	// plugin header carries).
	std::vector<FShaderProgramPart> SharedParts(Fixture::KVertexStageParts.begin(),
		Fixture::KVertexStageParts.end());
	SharedParts[5u] = SourcePart(Fixture::KVertexSceneTerminator);
	const FShaderProgramAssemblyCheck SharedCheck = CheckShaderProgramDesc(
		Detail::MakeDesc("B6.Fixture.SharedTerminator", EShaderStageType::Vertex, SharedParts));
	Expect(SharedCheck.Violation == EShaderProgramAssemblyViolation::DuplicatedPart
			&& SharedCheck.Offender == 5u && SharedCheck.Peer == 2u,
		"B6.C1: a terminator SHARED with the other declaration is refused as DuplicatedPart, at the second "
		"one (offender 5, peer 2) -- which is why the plugin's terminators are different offsets of one bank");

	// C2: the four bank views are pairwise DIFFERENT pointers and each is exactly one line feed.
	Expect(Fixture::KVertexSceneTerminator.data() != Fixture::KVertexPushTerminator.data()
			&& Fixture::KFragmentSceneTerminator.data() != Fixture::KVertexSceneTerminator.data()
			&& Fixture::KCameraTerminator.data() != Fixture::KFragmentSceneTerminator.data(),
		"B6.C2: the bank's views have different `data()` -- `/OPT:ICF` cannot fold them into one address");
	Expect(Fixture::KVertexSceneTerminator.size() == 1u
			&& Fixture::KVertexPushTerminator.size() == 1u
			&& Fixture::KFragmentSceneTerminator.size() == 1u && Fixture::KCameraTerminator.size() == 1u,
		"B6.C3: each view is exactly ONE byte -- a view that took the whole bank would inject three extra "
		"line feeds per declaration");

	// C4: the SAME parts with the first slice demoted to a `SourceText` -- a stage that forgot
	// `bFirstSliceIsPreamble`. `#version` is then in an ordinary part with no `Preamble` at all, which the
	// assembler refuses as `MissingPreamble` (it would reach glslang with no prologue to own the directive).
	std::vector<FShaderProgramPart> NoPreambleParts(Fixture::KVertexStageParts.begin(),
		Fixture::KVertexStageParts.end());
	NoPreambleParts[0u] = SourcePart(NoPreambleParts[0u].Text);
	Expect(CheckShaderProgramDesc(Detail::MakeDesc("B6.Fixture.NoPreamble", EShaderStageType::Vertex,
			NoPreambleParts)).Violation == EShaderProgramAssemblyViolation::MissingPreamble,
		"B6.C4: a desc whose first slice is not a `Preamble` has no prologue at all -- how a '.glsl' that "
		"opened with a COMMENT instead of '#version 450' would fail");

	// C5: a comment ABOVE the directive inside the `Preamble` -- glslang accepts `#version` only as the
	// stage's first token, so the desc is refused by the line rule, not by a compiler error.
	std::vector<FShaderProgramPart> LateVersionParts(Fixture::KVertexStageParts.begin(),
		Fixture::KVertexStageParts.end());
	LateVersionParts[0u] = PreamblePart(std::string_view("// a comment above the directive\n#version 450\n"));
	Expect(CheckShaderProgramDesc(Detail::MakeDesc("B6.Fixture.LateVersion", EShaderStageType::Vertex,
			LateVersionParts)).Violation
			== EShaderProgramAssemblyViolation::PreambleVersionNotFirstLine,
		"B6.C5: `#version` not on the `Preamble`'s FIRST line is refused as PreambleVersionNotFirstLine -- "
		"the reason every SceneRenderer `.glsl` was read for this batch instead of assumed");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B6 SceneRenderer stage-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this file, so a reviewer can wire it without touching anyone else's suite.
inline void RunB6SceneRendererAssemblyTests()
{
	// A: the four stage geometries, each reconciled against the retained pre-F2 oracle.
	TestB6StageGeometries();
	// B: the `constexpr` table and the run-time appender are ONE part list.
	TestB6PartListAlgebra();
	// C: the shared-terminator, missing-`Preamble` and misplaced-`#version` traps.
	TestB6AssemblyTraps();
}

} // namespace MahoSandboxB6SceneRenderer