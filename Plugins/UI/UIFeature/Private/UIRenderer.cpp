/// @file
/// @brief The ONLY translation boundary of the whole UI stack: ImGui `ImDrawData` -> `IRHI` draws.
///
/// Design constraints (M3 architecture red lines):
///   - NO `imgui_impl_vulkan` and NO `vulkan.h`: the backend is `IRHICommandList`, so the SAME code path
///     renders on the Desktop 1.3 dynamic-rendering track and on the Mobile 1.1 render-pass track. The
///     UI pass binds ONE colour attachment and `DepthAttachment = nullptr`, which is why the pipeline's
///     `DepthFormat` is `ERHIFormat::Unknown` �?it matches both tiers exactly, with zero validation
///     error about a render pass / dynamic-rendering depth mismatch.
///   - The ImGui context is never touched here from a worker thread: the caller snapshots the frame into
///     a `FUIDrawPacket` (plain vectors of PODs) and this file replays that packet.
///   - Per-ring-slot dynamic vertex / index buffers are `CpuToGpu` and grown on the SUBMIT thread; the
///     old buffers go through the RHI's two-frame deferred destroy, so a frame still in flight can never
///     read memory that was just freed.

#include "UIRenderer.h"

// `MAHO_CHECKF`: the contract assertion the retained `DIAGNOSTIC-ONLY` splice oracle at the bottom of
// this file reports through (and the one `Render/ShaderProgramDesc.h` reaches every assembler call
// with). Core is header + `MahoCore.dll`, which this plugin already links, so this adds no dependency.
#include <Core/Base/Fatal.h>
#include <Log/ILog.h>
// F2: `FShaderProgramDesc` + the ONE assembler (`AssembleShaderProgram`) + the shared part-construction
// primitives (`MakeMarkedProgramParts`). Header-only, through `Render.Interfaces`: no descriptor set, no
// device and no new import library enters this DLL.
#include <Render/ShaderProgramDesc.h>
// F3-F7 / M1: the process's ONE GLSL -> SPIR-V funnel. `Render` still creates the pipelines, but a STAGE is
// compiled by `IShaderProgramLibrary::AcquireGlslStage` (content key over the assembled bytes + memory LRU +
// in-flight de-duplication + the disk ShaderDDC), reached anonymously through
// `Maho::GetShaderProgramLibrary()`. HEADER-ONLY, and it already arrives via `Render.Interfaces`'
// `ShaderProgram.Interfaces`, so no import library enters `UIFeature.dll`.
#include <Shader/IShaderProgramLibrary.h>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::UIFeatureDetail
{

// ── The GPU push-constant range of the UI stages: ONE `.block` for ALL THREE stages ───────────────
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns `Private/Shaders/Blocks/UIPushConstant.block` into `UIPushConstant.generated.h` in the BUILD
// tree, and that header holds, from ONE std430 pass:
//
//   KUIPushConstantBlockBytes        the block's declared size (std430: the end of the last member
//                                    rounded up to the block's largest alignment -- 24, while the
//                                    RANGE is the 20 bytes the members span; see the assert block)
//   KUIPushConstantOffset_<Field>    per-field byte offset  } the same numbers the generated GLSL
//   KUIPushConstantSpan_<Field>      per-field byte span    } carries as `layout(offset = N)`
//   KUIPushConstantBlockGlsl         the GLSL declaration itself
//
// ONE file for THREE stages: the vertex stage (`KVertexShader`), the classic coverage fragment stage
// (`KFragmentShader`) and the MSDF fragment stage (`KMsdfFragmentShader`) declare the SAME GLSL block
// name (`UIPushConstantBlock`) and instance (`uPC`), with the SAME members at the SAME offsets --
// one pushed range serves all three. Splitting the member list per stage (the pre-round layout, a
// 16 B vertex file plus a 20 B fragment file) was the only way the two could disagree about an
// offset, and it left `KVertexShader` spliced from a DIFFERENT source than the fragment stages; a
// GLSL block name is part of the shader source, so one block name now means one `.block`.
// `FUIPushConstants` below is the CPU side of that member list, and `sizeof(FUIPushConstants)` is
// both pipelines' `Desc.PushConstantBytes`.
//
// The generated header carries no `#include` of its own -- it is expanded INSIDE the namespace below,
// so a standard header pulled in there would be a namespace-pollution bug -- which is why `<cstdint>`
// above must precede it.
namespace UIPushLayoutDetail
{
#include "UIPushConstant.generated.h"
} // namespace UIPushLayoutDetail

namespace
{

/// @brief The ONE line a `.glsl` leaves where it used to declare a GPU block by hand.
///
/// ALIASED to the renderer's `KShaderBlockMarker`, never re-spelled: two literals would let a `.glsl`
/// be migrated under one spelling and consumed under the other. NOTHING in the production path
/// searches it any more -- the three `constexpr` descs below consume it ONCE, at desc-construction
/// time, and each assembled stage's parts carry no marker at all (`static_assert`-ed further down).
/// The retained `DIAGNOSTIC-ONLY` splice oracle at the bottom of this namespace is its only remaining
/// reader, and it is not on any production path.
inline constexpr std::string_view KUboBlockMarker = Maho::KShaderBlockMarker;

/// @brief Push-constant block: `vec2 Scale` + `vec2 Translate` + the MSDF pixel range == 20 bytes.
///
/// The `MsdfScreenPxRange` field (Wave 2C.1) is declared by ALL THREE stages of the ONE `.block`, so
/// the two pipelines share one push-constant range; the vertex and classic coverage stages simply
/// never read it.
struct FUIPushConstants
{
	float ScaleX     = 0.0f;
	float ScaleY     = 0.0f;
	float TranslateX = 0.0f;
	float TranslateY = 0.0f;
	float MsdfScreenPxRange = 1.0f;
};

// THE CPU <-> GLSL LAYOUT GUARD. `FUIPushConstants` is the CPU side of the member list ALL THREE
// stages declare (`UIPushConstant.block`), which is also the range BOTH pipelines declare
// (`Desc.PushConstantBytes`) and the number of bytes `PushConstants` uploads. A member inserted into
// the `.block` without the struct (or the reverse) fails HERE, in this translation unit.
//
// A GLSL row maps to SEVERAL C++ scalars (`vec2 Scale` -> `ScaleX` / `ScaleY`, `vec2 Translate` ->
// `TranslateX` / `TranslateY`), and the single-source contract forbids pretending otherwise: the
// `offsetof` asserts below therefore spell the mapping out -- the `.x` member at the row's generated
// offset, the `.y` member one `float` further -- instead of asserting `offsetof(T, Row)` on a member
// that does not exist.
//
// `KUIPushConstantBlockBytes` is 24, not 20, and that is std430 doing its job rather than a mismatch:
// the block's LAST member (`PxRange`) ends at byte 20 while the block's largest member alignment is 8
// (two `vec2`s), so the DECLARATION is padded to 24. Bytes 20..24 are alignment padding that no member
// occupies, so the RANGE (and the push) stays the 20 bytes the members actually span -- which is why
// the range below is spelled as "the end of the last member", proven at build time, rather than as the
// padded block size. (The hand-written declaration this `.block` replaced produced the same 24 B
// struct: glslang lays an explicit `{ vec2; vec2; float; }` push block out identically.)
static_assert(offsetof(FUIPushConstants, ScaleX) == UIPushLayoutDetail::KUIPushConstantOffset_Scale,
	"Scale.x: the C++ offsetof must equal the generated std430 offset of `vec2 Scale`");
static_assert(offsetof(FUIPushConstants, ScaleY)
		== UIPushLayoutDetail::KUIPushConstantOffset_Scale + sizeof(float),
	"Scale.y: the second scalar of `vec2 Scale` sits one float past the generated offset (a GLSL row "
	"maps to two C++ scalars, so the mapping is spelled out here)");
static_assert(offsetof(FUIPushConstants, TranslateX)
		== UIPushLayoutDetail::KUIPushConstantOffset_Translate,
	"Translate.x: the C++ offsetof must equal the generated std430 offset of `vec2 Translate`");
static_assert(offsetof(FUIPushConstants, TranslateY)
		== UIPushLayoutDetail::KUIPushConstantOffset_Translate + sizeof(float),
	"Translate.y: the second scalar of `vec2 Translate` sits one float past the generated offset");
static_assert(offsetof(FUIPushConstants, MsdfScreenPxRange)
		== UIPushLayoutDetail::KUIPushConstantOffset_PxRange,
	"MsdfScreenPxRange: the C++ offsetof must equal the generated std430 offset of `float PxRange`");
static_assert(UIPushLayoutDetail::KUIPushConstantOffset_PxRange
			+ UIPushLayoutDetail::KUIPushConstantSpan_PxRange
		== sizeof(FUIPushConstants),
	"the block's LAST member must end exactly at `sizeof(FUIPushConstants)`: that end IS the pushed "
	"byte count and the `VkPushConstantRange::size`, so a member appended to the .block without the "
	"C++ struct would push fewer bytes than the shader declares");
static_assert(sizeof(FUIPushConstants) <= UIPushLayoutDetail::KUIPushConstantBlockBytes,
	"the USED bytes of the push range may never exceed the block's declared (std430-padded) size: a "
	"declaration smaller than the upload would read past what the shader was told is there");
static_assert(UIPushLayoutDetail::KUIPushConstantSpan_Scale
			== UIPushLayoutDetail::KUIPushConstantOffset_Translate,
	"`Translate` must begin where the two scalars of `Scale` end: the CPU struct is laid out by the "
	"compiler and cannot be reordered, so a gap here would mean the .block and the struct disagree");

/// @brief Initial dynamic-buffer size per ring slot (grown on demand, never shrunk).
inline constexpr std::uint64_t KInitialVertexBytes = 64ull * 1024ull;
inline constexpr std::uint64_t KInitialIndexBytes  = 32ull * 1024ull;

/// @brief Vertex stage: pixel coordinates -> clip space, packed colour unpacked by hand.
///
/// The `0xFFu` masks are deliberate: `ImDrawVert::col` is a packed `R | G << 8 | B << 16 | A << 24`
/// value, and unpacking it in GLSL keeps `ERHIVertexFormat` free of an extra `UNorm8x4` case (the RHI
/// deliberately exposes only `Float2/3/4` + `UInt32`).
#include "Shaders/KVertexShader.glsl.h"

/// @brief Fragment stage: the font atlas (or a UI image) modulated by the interpolated vertex colour.
///
/// `uFontTex` sits at `set = 0, binding = KMaxUniformBindings (4) + 0`, the one Set 0 convention shared
/// by every tier and driven by `SampledTextureBindingCount = 1`.
#include "Shaders/KFragmentShader.glsl.h"

/// @brief Fragment stage of the MSDF pipeline (Wave 2C.1): `median(r, g, b)` + `fwidth` anti-aliasing.
///
/// The three channels are three DISTANCE fields whose median reconstructs a sharp corner (that is the
/// whole point of MSDF over a single-channel SDF): the shader takes the median of the sampled channels,
/// converts it into a pixel distance with the frame's `PxRange`, and normalises by the screen-space
/// derivative `fwidth` of that same median so the edge stays exactly one output pixel wide at ANY
/// magnification -- the "sharpness is preserved under scaling" half of the contract. GLSL has no
/// built-in `median`, so the three-way median is written out (min/max of min/max is exactly it).
#include "Shaders/KMsdfFragmentShader.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The THREE stage descriptions -- the plugin's whole assembly, as DATA (plan item F2)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// BEFORE F2 every stage was a `std::string` produced by `BuildUIStageSource(Kernel)`, which
// `Source.find(KUboBlockMarker)`-ed the embedded literal and `Source.replace`-d the generated
// declaration into it. NOW each stage is ONE `constexpr FShaderProgramDesc` whose part list is
// `[Preamble][BLOCK][tail]`, and the renderer's single assembler (`AssembleShaderProgram`) walks that
// list. The marker is consumed HERE, at desc-construction time, so the production path has nothing
// left to search for -- and the `static_assert`s below are the build-time proof of that (no part of
// any desc carries a marker, and the assembled length is a closed form over the literal).
//
// WHY `bFirstSliceIsPreamble = true` FOR ALL THREE: each `.glsl` starts with `#version 450` on its
// FIRST line (`KVertexShader.glsl:1`, `KFragmentShader.glsl:1`, `KMsdfFragmentShader.glsl:1`), so the
// slice before the marker IS the stage's prologue -- exactly the bytes the pre-F2 path had, because it
// replaced the marker IN PLACE and appended no newline. The `'\n'` that ended the marker line stays in
// the TAIL slice, which is why the assembly is byte-identical without any newline bank (the closed
// form below pins the length; `Samples/Sandbox/Private/B6_UIFeatureTests.h` pins the byte identity on
// an equivalent 3-part single-push-constant desc, since this plugin has NO `.Interfaces` target and
// therefore cannot expose its descs to the sample).

/// @brief The ONE generated declaration every UI stage splices: the plugin's push-constant range.
///
/// `BlockPart(Glsl)` leaves the slot token EMPTY on purpose: `UIPushConstant.block` is a PUSH CONSTANT,
/// which is not descriptor-backed at all, so the assembler emits the declaration text and NO
/// `#undef` / `#define GD_UBO_BINDING` pair -- byte for byte what the pre-F2 splice emitted. ONE table
/// for THREE stages is what makes a single `VkPushConstantRange` cover both pipelines.
inline constexpr std::array<FShaderProgramPart, 1u> KUIPushBlockParts = { {
	BlockPart(UIPushLayoutDetail::KUIPushConstantBlockGlsl),
} };

/// @brief The parts of `UIFeature.ImGui.Vertex` (3), in BYTE order: `[Preamble][BLOCK][tail]`.
inline constexpr auto KUIVertexProgramParts =
	MakeMarkedProgramParts(KVertexShader, KUIPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief The parts of `UIFeature.ImGui.Fragment` (3): the classic coverage stage.
inline constexpr auto KUIFragmentProgramParts =
	MakeMarkedProgramParts(KFragmentShader, KUIPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief The parts of `UIFeature.ImGui.MsdfFragment` (3): the MSDF coverage stage (Wave 2C.1).
inline constexpr auto KUIMsdfFragmentProgramParts =
	MakeMarkedProgramParts(KMsdfFragmentShader, KUIPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief THE description of `UIFeature.ImGui.Vertex`: pixel coordinates -> clip space, packed colour
///        unpacked by hand.
inline constexpr FShaderProgramDesc KUIVertexProgramDesc = {
	"UIFeature.ImGui.Vertex",
	EShaderStageType::Vertex,
	KUIVertexProgramParts,
};

/// @brief THE description of `UIFeature.ImGui.Fragment`: the font atlas (or a UI image) modulated by
///        the interpolated vertex colour.
inline constexpr FShaderProgramDesc KUIFragmentProgramDesc = {
	"UIFeature.ImGui.Fragment",
	EShaderStageType::Fragment,
	KUIFragmentProgramParts,
};

/// @brief THE description of `UIFeature.ImGui.MsdfFragment`: `median(r, g, b)` + `fwidth`
///        anti-aliasing.
inline constexpr FShaderProgramDesc KUIMsdfFragmentProgramDesc = {
	"UIFeature.ImGui.MsdfFragment",
	EShaderStageType::Fragment,
	KUIMsdfFragmentProgramParts,
};

// ── The BUILD-time proofs: marker counts, part counts, `#version` position, byte closed form ───────

/// @brief The number of BYTES `Parts` contributes to an assembly (the sum, BEFORE any macro line).
///
/// Equal to the assembled length only when the assembler emitted no `#undef` / `#define` pair -- i.e.
/// when no part carried a `Binding`. Every UI block part is a push constant, so that equality is the
/// assertion itself, measured rather than assumed.
[[nodiscard]] constexpr std::size_t SumUIProgramPartBytes(
	std::span<const FShaderProgramPart> Parts) noexcept
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief The CLOSED FORM of one stage's assembled length: the literal minus its ONE marker, plus the
///        ONE generated declaration.
///
/// This is the whole content of "the desc describes the bytes the splice produced", expressed as
/// arithmetic: an in-place `replace` of the marker by the declaration cannot change any other byte, so
/// the length is a function of three sizes and nothing else. A dropped slice, a duplicated block or a
/// marker left in a slice all break this equality at BUILD time.
[[nodiscard]] constexpr std::size_t UIAssembledBytes(std::string_view Literal,
	std::string_view Declaration) noexcept
{
	return Literal.size() - Maho::KShaderBlockMarker.size() + Declaration.size();
}

// ONE marker per stage, and it is the SAME generated declaration in all three: a `.glsl` whose
// declaration was deleted without leaving its marker (or whose marker was duplicated) fails the build
// of every consumer, not the first frame that records the UI.
static_assert(Maho::CountShaderBlockMarkers(KVertexShader) == 1u,
	"KVertexShader keeps ONE marker: the generated `UIPushConstant.block` declaration");
static_assert(Maho::CountShaderBlockMarkers(KFragmentShader) == 1u,
	"KFragmentShader keeps ONE marker: the SAME generated `UIPushConstant.block` declaration");
static_assert(Maho::CountShaderBlockMarkers(KMsdfFragmentShader) == 1u,
	"KMsdfFragmentShader keeps ONE marker: the SAME generated `UIPushConstant.block` declaration");

// ... and ONE marker is exactly ONE block part: `MakeMarkedProgramParts` consumes one block per marker,
// IN ORDER, so a surplus marker would survive inside a slice as a GLSL COMMENT (silently), and a
// missing one would put the declaration at an ambiguous position.
static_assert(Maho::CountShaderBlockMarkers(KVertexShader) == KUIPushBlockParts.size()
		&& Maho::CountShaderBlockMarkers(KFragmentShader) == KUIPushBlockParts.size()
		&& Maho::CountShaderBlockMarkers(KMsdfFragmentShader) == KUIPushBlockParts.size(),
	"one marker per generated declaration: every stage's marker count must equal "
	"`KUIPushBlockParts.size()` (the ONE `.block` all three stages declare)");

// The part counts are ARITHMETIC: `MakeMarkedProgramParts` returns `2 * BlockCount + 1` parts, so a
// stage with one declaration is `[Preamble][BLOCK][tail]` and nothing else.
static_assert(KUIVertexProgramParts.size() == 3u
		&& KUIFragmentProgramParts.size() == 3u
		&& KUIMsdfFragmentProgramParts.size() == 3u,
	"each UI stage is EXACTLY three parts -- [Preamble][BLOCK][tail] -- because each `.glsl` carries "
	"exactly ONE '//@MAHO_UBO_BLOCK@' marker");

// THE assembly contract, proven at BUILD time: ONE `Preamble` carrying the ONE `#version` as the first
// non-empty part, every declaration at its part position, no text twice. A desc that would emit a
// second directive or drop the declaration cannot compile.
static_assert(CheckShaderProgramDesc(KUIVertexProgramDesc).IsLegal(),
	"`UIFeature.ImGui.Vertex` must satisfy the Complete assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KUIFragmentProgramDesc).IsLegal(),
	"`UIFeature.ImGui.Fragment` must satisfy the Complete assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KUIMsdfFragmentProgramDesc).IsLegal(),
	"`UIFeature.ImGui.MsdfFragment` must satisfy the Complete assembly contract at BUILD time");

// The prologue facts: part 0 is the `Preamble`, its FIRST line is the directive, and the THREE parts
// together carry exactly ONE `#version` -- glslang accepts it only as the first token of a stage, and
// this plugin spells it in the `.glsl` files, nowhere else.
static_assert(KUIVertexProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUIVertexProgramParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUIVertexProgramParts[0].Text) == 1u
		&& KUIFragmentProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUIFragmentProgramParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUIFragmentProgramParts[0].Text) == 1u
		&& KUIMsdfFragmentProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUIMsdfFragmentProgramParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUIMsdfFragmentProgramParts[0].Text) == 1u,
	"part 0 of all three descs is the Preamble and its first line is exactly '#version 450' -- the ONE "
	"prologue, spelled in the `.glsl`'s byte 0 and nowhere else");

// The declaration sits at part 1 in all three, its text IS the generated literal (a projection of it,
// never a second copy), and it carries NO slot token: a push constant has no `binding`, so the
// assembler's `#undef` / `#define` branch is not taken for any UI stage.
static_assert(KUIVertexProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUIVertexProgramParts[1].Text
			== std::string_view{ UIPushLayoutDetail::KUIPushConstantBlockGlsl }
		&& KUIVertexProgramParts[1].Binding.empty() && KUIVertexProgramParts[1].BindingMacro.empty()
		&& KUIFragmentProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUIFragmentProgramParts[1].Text
			== std::string_view{ UIPushLayoutDetail::KUIPushConstantBlockGlsl }
		&& KUIFragmentProgramParts[1].Binding.empty() && KUIFragmentProgramParts[1].BindingMacro.empty()
		&& KUIMsdfFragmentProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUIMsdfFragmentProgramParts[1].Text
			== std::string_view{ UIPushLayoutDetail::KUIPushConstantBlockGlsl }
		&& KUIMsdfFragmentProgramParts[1].Binding.empty()
		&& KUIMsdfFragmentProgramParts[1].BindingMacro.empty(),
	"part 1 of all three descs IS the generated `UIPushConstant.block` declaration, with NO slot token: "
	"a push constant is not descriptor-backed, so the assembler emits the text and no macro line");

// ZERO `find` / `replace` LEFT IN THE PRODUCTION PATH, as a build-time fact: the marker was consumed
// at desc-construction time, so NO part of any desc carries one. The assembler only ever appends part
// text, so "the marker cannot reach glslang and cannot be searched for" is stated by these numbers
// rather than by a comment.
static_assert(Maho::CountShaderBlockMarkers(KUIVertexProgramParts[0].Text) == 0u
		&& Maho::CountShaderBlockMarkers(KUIVertexProgramParts[2].Text) == 0u
		&& Maho::CountShaderBlockMarkers(KUIFragmentProgramParts[0].Text) == 0u
		&& Maho::CountShaderBlockMarkers(KUIFragmentProgramParts[2].Text) == 0u
		&& Maho::CountShaderBlockMarkers(KUIMsdfFragmentProgramParts[0].Text) == 0u
		&& Maho::CountShaderBlockMarkers(KUIMsdfFragmentProgramParts[2].Text) == 0u,
	"the marker is consumed by `MakeMarkedProgramParts`: no part of any UI desc carries one, so the "
	"assembly is a traversal of typed parts and never a text search");

// ... and the BYTE CLOSED FORM: each desc's parts sum to the literal with its ONE marker replaced by
// the ONE declaration, which is what makes the assembled bytes the pre-F2 bytes.
static_assert(SumUIProgramPartBytes(KUIVertexProgramParts)
		== UIAssembledBytes(KVertexShader, UIPushLayoutDetail::KUIPushConstantBlockGlsl),
	"the vertex desc's parts sum to `|literal| - |marker| + |declaration|` -- an in-place replacement, "
	"byte for byte");
static_assert(SumUIProgramPartBytes(KUIFragmentProgramParts)
		== UIAssembledBytes(KFragmentShader, UIPushLayoutDetail::KUIPushConstantBlockGlsl),
	"the coverage fragment desc's parts sum to the same closed form");
static_assert(SumUIProgramPartBytes(KUIMsdfFragmentProgramParts)
		== UIAssembledBytes(KMsdfFragmentShader, UIPushLayoutDetail::KUIPushConstantBlockGlsl),
	"the MSDF fragment desc's parts sum to the same closed form -- one `.block` for THREE stages");

// THE NEWLINE DETAIL, as a build-time fact: the `'\n'` that terminated each marker line is the FIRST
// byte of the TAIL slice. That is what makes `MakeMarkedProgramParts` -- and not a variant that pushes
// a newline after every declaration -- the exact pre-F2 spelling here: the old splice replaced the
// marker IN PLACE and appended nothing, so no newline bank is needed anywhere in this plugin (unlike
// the plugins whose legacy splice did `push_back('\n')`).
static_assert(KUIVertexProgramParts[2].Text.starts_with("\n")
		&& KUIFragmentProgramParts[2].Text.starts_with("\n")
		&& KUIMsdfFragmentProgramParts[2].Text.starts_with("\n"),
	"each stage's tail slice begins with the '\\n' that terminated its marker line: the marker is "
	"replaced in place, and the pre-F2 splice appended no newline");

// ── The production entry points: the FOUR compile points call the assembler DIRECTLY ────────────────
//
// There is no `BuildUIStageSource(Kernel)` and no per-stage wrapper any more: each compile site names
// the ONE desc its stage IS (`AssembleShaderProgram(KUIVertexProgramDesc)` etc.), so "which text does
// this pipeline compile" is answered by reading the call -- and the vertex stage, named by BOTH pipeline
// builders, cannot be assembled from two different texts. The three facts a reader needs at a call site
// live on the desc above it:
//   * `#version 450\n` (plus the stage's own comment banner) is the `Preamble` part, so the compiled
//     stage's first token is the directive;
//   * the generated `UIPushConstant.block` declaration is the `BlockDeclaration` part, so it sits exactly
//     where the hand-written declaration used to sit -- before every `uPC` member is read;
//   * the tail slice keeps the `'\n'` that terminated the marker line, so the assembled bytes are the
//     pre-F2 bytes with nothing inserted (`static_assert`-ed above).

/// @brief Set 0 sampled-texture slot the UI pipeline consumes (`0` -> GLSL `binding = 4`).
inline constexpr std::uint32_t KFontTextureSlot = 0;

/// @brief Encodes a module-boundary-safe GPU handle into an `ImTextureID` (zero pointer, 64 bits).
[[nodiscard]] constexpr std::uint64_t EncodeTextureId(FRHITextureHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32)
		| static_cast<std::uint64_t>(Handle.Index);
}

/// @brief Rounds a byte count up to a 4 KB multiple, so a buffer never ends on a sub-texel boundary.
[[nodiscard]] constexpr std::uint64_t RoundUp4K(std::uint64_t Bytes) noexcept
{
	return ((Bytes + 4095ull) / 4096ull) * 4096ull;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// DIAGNOSTIC-ONLY -- the PRE-F2 splice, retained as the reconciliation oracle
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// NOTHING IN PRODUCTION MAY CALL THIS. It is the OLD `Source.find` + `Source.replace` splice, kept BYTE
// FOR BYTE -- same `find`, same two `MAHO_CHECKF` conditions, same in-place `replace`, and crucially NO
// newline appended after the declaration (the `.glsl`'s own `'\n'` after the marker is what separated
// the declaration from the next line, and it is in the TAIL slice of every desc above). That is exactly
// why the descs use `MakeMarkedProgramParts` with no newline bank.
//
// WHO USES IT: nobody in this translation unit -- this plugin has no `.Interfaces` target, so its
// descs and these private headers cannot be reached from `Samples/Sandbox`. The B6 suite therefore
// re-derives this same oracle from the same formula and compares it against an EQUIVALENT
// single-push-constant 3-part desc (`Samples/Sandbox/Private/B6_UIFeatureTests.h`), while the three
// real descs are pinned in-place by the `static_assert`s above. When the F2 `DIAGNOSTIC-ONLY` oracles
// are removed (plan M1), this block goes with them.
//
// The former `std::string SpliceBlockMarker(std::string_view, std::string_view)` convenience overload
// is NOT retained: its ONLY caller was `BuildUIStageSource`, which no longer exists, and a second
// unreferenced internal-linkage function would be a second C4505 to defend. The algorithm -- the only
// thing an oracle has to preserve -- is this function, unchanged.
//
// @param Source the embedded `.glsl` bytes of one stage, mutated in place.
// @param Glsl   the generated `K<Prefix>BlockGlsl` of that stage's push range.
[[maybe_unused]] inline void SpliceBlockMarkerLegacy(std::string& Source, std::string_view Glsl)
{
	const std::size_t At = Source.find(KUboBlockMarker);
	MAHO_CHECKF(At != std::string::npos
			&& Source.find(KUboBlockMarker, At + KUboBlockMarker.size()) == std::string::npos,
		"a UIFeature stage must carry the block marker '//@MAHO_UBO_BLOCK@' EXACTLY once: none means "
		"the .glsl lost the position of its push-constant declaration, two mean an ambiguous splice "
		"position");
	if (At == std::string::npos)
	{
		return;
	}
	Source.replace(At, KUboBlockMarker.size(), Glsl);
}

// A single ODR-use keeps the retained oracle out of MSVC /W4's C4505 ("unreferenced function with
// internal linkage has been removed"): taking its address IS a reference, so the function is never
// "unreferenced" on any MSVC version, whatever it makes of `[[maybe_unused]]` on a function. Nothing
// calls through the pointer, so it costs no run-time code; the anchor itself is `[[maybe_unused]]`
// because no translation unit reads it either, and R5 is a 0-warning gate.
[[maybe_unused]] constexpr auto KLegacySpliceOracleAnchor = &SpliceBlockMarkerLegacy;

} // namespace

bool FUIRenderer::Initialize(IRenderService& InRender, IRHI& InDevice, std::size_t FramesInFlight,
	ERHIFormat ColorFormat, ImGuiContext* Context)
{
	Release(InDevice);

	Render              = &InRender;
	RHI                 = &InDevice;
	PipelineColorFormat = ColorFormat;

	if (!CreatePipeline())
	{
		Release(InDevice);
		return false;
	}
	if (!CreateMsdfPipeline())
	{
		// The MSDF branch is OPTIONAL BY CONSTRUCTION: a project that never asks for it keeps the classic
		// coverage atlas, and a shader-compiler hiccup must not take the whole UI down.
		MAHO_LOG_ERROR("UIFeature", "the MSDF UI pipeline could not be created (coverage path stays active)");
	}
	if (!CreateFontTexture(InDevice, Context))
	{
		Release(InDevice);
		return false;
	}

	RingSlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxUISlots));
	// One buffer pair per ring slot: a single-context game UI produces exactly one packet per frame.
	Slots.assign(RingSlotCount, FUISlotBuffers{});
	for (std::size_t Slot = 0; Slot < RingSlotCount; ++Slot)
	{
		if (!EnsureSlotCapacity(Slot, KInitialVertexBytes, KInitialIndexBytes))
		{
			MAHO_LOG_ERROR("UIFeature", "dynamic UI buffer creation failed (slot={})", Slot);
			Release(InDevice);
			return false;
		}
	}

	bReady = true;
	MAHO_LOG_INFO("UIFeature",
		"renderer ready ({} ring slots, font atlas {}x{}, push constants {} B)", RingSlotCount,
		FontTextureWidth, FontTextureHeight, static_cast<unsigned>(sizeof(FUIPushConstants)));
	return true;
}

void FUIRenderer::Release(IRHI& InDevice)
{
	for (FUISlotBuffers& Buffer : Slots)
	{
		if (Buffer.VertexBuffer.IsValid())
		{
			InDevice.DestroyBuffer(Buffer.VertexBuffer);
		}
		if (Buffer.IndexBuffer.IsValid())
		{
			InDevice.DestroyBuffer(Buffer.IndexBuffer);
		}
		Buffer = FUISlotBuffers{};
	}
	Slots.clear();
	RingSlotCount = 0;

	if (FontTexture.IsValid())
	{
		InDevice.DestroyTexture(FontTexture);
	}
	FontTexture       = {};
	FontTextureWidth  = 0;
	FontTextureHeight = 0;

	// The MSDF atlas is a plain sampled texture this renderer OWNS, so it is destroyed here too.
	if (MsdfTexture.IsValid())
	{
		InDevice.DestroyTexture(MsdfTexture);
	}
	MsdfTexture       = {};
	MsdfTextureWidth  = 0;
	MsdfTextureHeight = 0;
	bMsdfReady        = false;

	// The pipeline is CACHED BY THE RENDERER (`GetOrCreateGraphicsPipeline`): it survives a hot reload
	// and is released in `IRenderService::Shutdown`, so this feature never destroys it.
	Pipeline     = {};
	MsdfPipeline = {};

	bReady = false;
	Render = nullptr;
	RHI    = nullptr;
}

bool FUIRenderer::CreatePipeline()
{
	if (Render == nullptr)
	{
		return false;
	}

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	// The push range is declared back where its hand-written declaration used to sit, by the ONE desc
	// this stage IS. BOTH stages of this pipeline read the SAME `UIPushConstant.block` member list -- and
	// `CreateMsdfPipeline` assembles the vertex stage from the very same DESC, one `.glsl` compiled by
	// two builders -- which is what lets every stage of both pipelines agree about every offset of the
	// single pushed range.
	// F3-F7 / M1: the assembled TEXT is this renderer's business; the COMPILE belongs to the process's one
	// shader funnel, `Maho::GetShaderProgramLibrary()`. Two consequences worth knowing here:
	//   * the classic and the MSDF pipeline assemble the SAME vertex stage, so the second `AcquireGlslStage`
	//     is answered by the memory LRU without touching `shaderc` (before M1 each pipeline compiled it);
	//   * a build without the compiler fails HERE with that service's own diagnostic instead of through a
	//     bridge inside `Render.dll`.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	std::string Diagnostic;
	const std::string VertexSource   = AssembleShaderProgram(KUIVertexProgramDesc);
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(VertexSource, EShaderStageType::Vertex, "UIFeature.ImGui.Vertex",
			VertexSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("UIFeature", "UI vertex shader compilation failed: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}
	const std::string FragmentSource = AssembleShaderProgram(KUIFragmentProgramDesc);
	if (!ShaderLib->AcquireGlslStage(FragmentSource, EShaderStageType::Fragment,
			"UIFeature.ImGui.Fragment", FragmentSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("UIFeature", "UI fragment shader compilation failed: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}

	const FRHIVertexBinding VertexBindings[] = {
		FRHIVertexBinding{ 0, static_cast<std::uint32_t>(sizeof(FUIDrawVertex)), false },
	};
	const FRHIVertexAttribute VertexAttributes[] = {
		FRHIVertexAttribute{ 0, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, X)) },
		FRHIVertexAttribute{ 1, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, U)) },
		FRHIVertexAttribute{ 2, 0, ERHIVertexFormat::UInt32,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, Color)) },
	};

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = VertexSpirv;
	Desc.FragmentSpirv              = FragmentSpirv;
	Desc.VertexBindings             = VertexBindings;
	Desc.VertexAttributes           = VertexAttributes;
	Desc.ColorFormat                = PipelineColorFormat;
	// The UI pass binds ONLY the colour attachment, so `Unknown` is the depth format the render pass /
	// dynamic-rendering info declares on BOTH tiers. `D32_SFloat` here would be a validation error.
	Desc.DepthFormat                = ERHIFormat::Unknown;
	// The range is the END OF THE BLOCK'S LAST MEMBER (20 B), which the asserts above prove equals
	// `sizeof(FUIPushConstants)`: the `.block`'s 24 B std430 size is trailing alignment padding no
	// member occupies, so declaring 24 here would widen the range without pushing a single extra byte.
	Desc.PushConstantBytes          = static_cast<std::uint32_t>(sizeof(FUIPushConstants));
	Desc.UniformBindingCount        = 0;
	Desc.SampledTextureBindingCount = 1;
	Desc.bAlphaBlend                = true;
	Desc.bDepthTest                 = false;
	Desc.bDepthWrite                = false;
	Desc.DepthCompareOp             = ERHICompareOp::Always;
	Desc.CullMode                   = ERHICullMode::None;
	Desc.FrontFace                  = ERHIFrontFace::CounterClockwise;
	Desc.DebugName                  = "UIFeature.ImGui";

	Pipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("UIFeature", "UI graphics pipeline creation failed");
		Pipeline = {};
		return false;
	}
	return true;
}

bool FUIRenderer::CreateMsdfPipeline()
{
	if (Render == nullptr)
	{
		return false;
	}

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	// The SAME vertex stage: MSDF only changes how ONE sampled texel becomes coverage, which is a
	// fragment-stage concern. Sharing the vertex shader also means the geometry layout is identical,
	// so a packet can switch pipelines between two draw commands with no buffer change.
	// The SAME vertex DESC -- literally the same `constexpr` desc the classic pipeline assembles: the MSDF
	// pipeline shares the vertex stage and the `UIPushConstant.block` declaration, so the two pipelines
	// declare one range.
	// The SAME vertex stage, compiled through the SAME funnel: `CreatePipeline` already put these exact
	// bytes in the cache, so this call is a memory HIT and only the MSDF fragment stage is new.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	std::string Diagnostic;
	const std::string VertexSource   = AssembleShaderProgram(KUIVertexProgramDesc);
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(VertexSource, EShaderStageType::Vertex, "UIFeature.ImGui.Vertex",
			VertexSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("UIFeature", "MSDF vertex shader compilation failed: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}
	const std::string FragmentSource = AssembleShaderProgram(KUIMsdfFragmentProgramDesc);
	if (!ShaderLib->AcquireGlslStage(FragmentSource, EShaderStageType::Fragment,
			"UIFeature.Msdf.Fragment", FragmentSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("UIFeature", "MSDF fragment shader compilation failed: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}

	const FRHIVertexBinding VertexBindings[] = {
		FRHIVertexBinding{ 0, static_cast<std::uint32_t>(sizeof(FUIDrawVertex)), false },
	};
	const FRHIVertexAttribute VertexAttributes[] = {
		FRHIVertexAttribute{ 0, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, X)) },
		FRHIVertexAttribute{ 1, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, U)) },
		FRHIVertexAttribute{ 2, 0, ERHIVertexFormat::UInt32,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, Color)) },
	};

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = VertexSpirv;
	Desc.FragmentSpirv              = FragmentSpirv;
	Desc.VertexBindings             = VertexBindings;
	Desc.VertexAttributes           = VertexAttributes;
	Desc.ColorFormat                = PipelineColorFormat;
	Desc.DepthFormat                = ERHIFormat::Unknown;
	// The range is the END OF THE BLOCK'S LAST MEMBER (20 B), which the asserts above prove equals
	// `sizeof(FUIPushConstants)`: the `.block`'s 24 B std430 size is trailing alignment padding no
	// member occupies, so declaring 24 here would widen the range without pushing a single extra byte.
	Desc.PushConstantBytes          = static_cast<std::uint32_t>(sizeof(FUIPushConstants));
	Desc.UniformBindingCount        = 0;
	Desc.SampledTextureBindingCount = 1;
	Desc.bAlphaBlend                = true;
	Desc.bDepthTest                 = false;
	Desc.bDepthWrite                = false;
	Desc.DepthCompareOp             = ERHICompareOp::Always;
	Desc.CullMode                   = ERHICullMode::None;
	Desc.FrontFace                  = ERHIFrontFace::CounterClockwise;
	Desc.DebugName                  = "UIFeature.ImGui.Msdf";

	MsdfPipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!MsdfPipeline.IsValid())
	{
		MsdfPipeline = {};
		return false;
	}
	return true;
}

bool FUIRenderer::SetMsdfAtlas(IRHI& InDevice, std::uint32_t Width, std::uint32_t Height,
	std::span<const std::uint8_t> Rgb8)
{
	if (Width == 0u || Height == 0u || !MsdfPipeline.IsValid())
	{
		return false;
	}
	const std::size_t Expected = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 3u;
	if (Rgb8.size() < Expected)
	{
		MAHO_LOG_ERROR("UIFeature", "MSDF atlas upload rejected: {} bytes for a {}x{} RGB image", Rgb8.size(),
			Width, Height);
		return false;
	}

	// `R8G8B8A8_UNorm` is the one 8-bit format every tier supports; the blue channel is untouched and
	// alpha is forced to 255 because the fragment stage reads `.rgb` only.
	std::vector<std::uint8_t> Rgba(static_cast<std::size_t>(Width) * Height * 4u);
	const std::size_t Texels = static_cast<std::size_t>(Width) * Height;
	for (std::size_t Texel = 0; Texel < Texels; ++Texel)
	{
		Rgba[(Texel * 4u) + 0u] = Rgb8[(Texel * 3u) + 0u];
		Rgba[(Texel * 4u) + 1u] = Rgb8[(Texel * 3u) + 1u];
		Rgba[(Texel * 4u) + 2u] = Rgb8[(Texel * 3u) + 2u];
		Rgba[(Texel * 4u) + 3u] = 255u;
	}

	if (MsdfTexture.IsValid())
	{
		InDevice.DestroyTexture(MsdfTexture);
		MsdfTexture = {};
		bMsdfReady  = false;
	}

	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = "UIFeature.MsdfAtlas";

	MsdfTexture = InDevice.CreateTexture(Desc);
	if (!MsdfTexture.IsValid())
	{
		MAHO_LOG_ERROR("UIFeature", "MSDF atlas texture creation failed ({}x{})", Width, Height);
		return false;
	}
	if (!InDevice.UploadTexture(MsdfTexture, std::as_bytes(std::span<const std::uint8_t>(Rgba))))
	{
		MAHO_LOG_ERROR("UIFeature", "MSDF atlas upload failed ({}x{})", Width, Height);
		InDevice.DestroyTexture(MsdfTexture);
		MsdfTexture = {};
		return false;
	}

	MsdfTextureWidth  = Width;
	MsdfTextureHeight = Height;
	bMsdfReady        = true;
	MAHO_LOG_INFO("UIFeature", "MSDF glyph atlas uploaded ({}x{}, 3-channel distance field)", Width,
		Height);
	return true;
}

bool FUIRenderer::CreateFontTexture(IRHI& InDevice, ImGuiContext* Context){
	FontTexture = {};
	if (Context == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "no ImGui context to build a font atlas from");
		return false;
	}

	// The atlas belongs to the context, so the context must be current while it is built and while the
	// texture id is published back into it.
	ImGui::SetCurrentContext(Context);
	ImGuiIO& IO = ImGui::GetIO();
	if (IO.Fonts == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "the ImGui context has no font atlas");
		return false;
	}

	constexpr const char* KDebugName = "UIFeature.FontAtlas";

	unsigned char* Pixels = nullptr;
	int            Width  = 0;
	int            Height = 0;
	IO.Fonts->GetTexDataAsRGBA32(&Pixels, &Width, &Height);
	if (Pixels == nullptr || Width <= 0 || Height <= 0)
	{
		MAHO_LOG_ERROR("UIFeature", "{}: the ImGui font atlas produced no pixels", KDebugName);
		return false;
	}

	FRHITextureDesc Desc{};
	Desc.Width     = static_cast<std::uint32_t>(Width);
	Desc.Height    = static_cast<std::uint32_t>(Height);
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = KDebugName;

	FontTexture = InDevice.CreateTexture(Desc);
	if (!FontTexture.IsValid())
	{
		MAHO_LOG_ERROR("UIFeature", "{}: font atlas texture creation failed ({}x{})", KDebugName, Width,
			Height);
		return false;
	}

	const auto ByteCount = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 4u;
	const std::span<const std::byte> PixelBytes(reinterpret_cast<const std::byte*>(Pixels), ByteCount);
	// The default copy region (`{0,0,0}`) means "the WHOLE mip" -- never `FRHIExtent3D`'s `{1,1,1}`
	// default, which would upload a single texel and leave every glyph invisible.
	if (!InDevice.UploadTexture(FontTexture, PixelBytes))
	{
		MAHO_LOG_ERROR("UIFeature", "{}: font atlas upload failed", KDebugName);
		return false;
	}

	// The translator and every `ImGui::Image` share this encoding: a 64-bit value handle, no pointer.
	IO.Fonts->SetTexID(static_cast<ImTextureID>(EncodeTextureId(FontTexture)));

	FontTextureWidth  = static_cast<std::uint32_t>(Width);
	FontTextureHeight = static_cast<std::uint32_t>(Height);
	return true;
}

bool FUIRenderer::EnsureSlotCapacity(std::size_t Slot, std::uint64_t VertexBytes,
	std::uint64_t IndexBytes)
{
	if (RHI == nullptr || Slot >= Slots.size())
	{
		return false;
	}

	FUISlotBuffers& Buffer = Slots[Slot];

	const auto Grow = [this, Slot](FRHIBufferHandle& Handle, std::uint64_t& Capacity,
		std::uint64_t Required, ERHIBufferUsage Usage, const char* DebugName) -> bool
	{
		if (Required <= Capacity && Handle.IsValid())
		{
			return true;
		}

		// 1.5x headroom (rounded to 4 KB) so a UI that grows by one line does not reallocate every frame.
		const std::uint64_t NewCapacity = RoundUp4K((std::max)(Required, Capacity + (Capacity / 2)));
		if (Handle.IsValid())
		{
			// Two-frame deferred destroy inside the RHI: a frame still in flight keeps reading the old
			// allocation until its own slot fence has been waited.
			RHI->DestroyBuffer(Handle);
			Handle = {};
		}

		FRHIBufferDesc Desc{};
		Desc.SizeBytes = NewCapacity;
		Desc.Usage     = Usage;
		// Persistently mapped: the execute body writes the packet straight into the ring buffer.
		Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = DebugName;

		Handle = RHI->CreateBuffer(Desc);
		if (!Handle.IsValid())
		{
			MAHO_LOG_ERROR("UIFeature", "{} buffer allocation failed ({} B, slot={})", DebugName,
				NewCapacity, Slot);
			Capacity = 0;
			return false;
		}
		Capacity = NewCapacity;
		return true;
	};

	if (!Grow(Buffer.VertexBuffer, Buffer.VertexCapacityBytes, VertexBytes, ERHIBufferUsage::Vertex,
			"UIFeature.Vertices"))
	{
		return false;
	}
	return Grow(Buffer.IndexBuffer, Buffer.IndexCapacityBytes, IndexBytes, ERHIBufferUsage::Index,
		"UIFeature.Indices");
}

void FUIRenderer::Draw(IRHI& InDevice, IRHICommandList& Commands, const FUIDrawPacket& Packet,
	FRHITextureHandle ColorTarget, FRHIExtent2D Extent, std::size_t Slot, ERHILoadOp LoadOp,
	FRHIClearColor ClearColor)
{
	if (!bReady || !ColorTarget.IsValid() || Extent.Width == 0 || Extent.Height == 0)
	{
		return;
	}

	// The clear below is the pass's whole job when there is nothing to draw, so these guards decide
	// whether GEOMETRY is emitted �?not whether the target is initialized. A frame whose UI declared
	// nothing still leaves a cleared, well-defined composite target behind.
	const bool bSlotUsable = Slot < Slots.size();

	const FUISlotBuffers* Buffer = bSlotUsable ? &Slots[Slot] : nullptr;
	bool                  bDraw   = Buffer != nullptr && !Packet.IsEmpty() && Pipeline.IsValid()
		&& Buffer->VertexBuffer.IsValid() && Buffer->IndexBuffer.IsValid();

	if (bDraw)
	{
		const std::span<const FUIDrawVertex> VertexBytes(Packet.Vertices.data(), Packet.Vertices.size());
		const std::span<const std::uint32_t> IndexBytes(Packet.Indices.data(), Packet.Indices.size());
		if (VertexBytes.size_bytes() > Buffer->VertexCapacityBytes
			|| IndexBytes.size_bytes() > Buffer->IndexCapacityBytes)
		{
			// `EnsureSlotCapacity` runs on the submit thread; a mismatch here means the packet outgrew the
			// ring between snapshot and replay, which must never silently truncate geometry.
			bDraw = false;
		}
		else if (!InDevice.UploadBuffer(Buffer->VertexBuffer, std::as_bytes(VertexBytes))
			|| !InDevice.UploadBuffer(Buffer->IndexBuffer, std::as_bytes(IndexBytes)))
		{
			bDraw = false;
		}
	}

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture    = ColorTarget;
	ColorAttachment.LoadOp     = LoadOp;
	ColorAttachment.StoreOp    = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = ClearColor;

	FRHIRenderingInfo RenderingInfo{};
	RenderingInfo.RenderArea       = Extent;
	RenderingInfo.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	RenderingInfo.DepthAttachment  = nullptr; // no depth attachment: the pipeline declares `Unknown`

	const FUIPushConstants PushConstants{ Packet.ScaleX, Packet.ScaleY, Packet.TranslateX,
		Packet.TranslateY, (Packet.MsdfScreenPxRange > 0.0f) ? Packet.MsdfScreenPxRange : 1.0f };

	Commands.BeginRendering(RenderingInfo);
	if (!bDraw)
	{
		// Clear-only frame (no declared widgets, or a geometry allocation failure): the attachment still
		// has to be initialized, and this is the ONE place that happens.
		Commands.EndRendering();
		return;
	}

	Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
		static_cast<float>(Extent.Height));
	Commands.SetScissor(0, 0, Extent.Width, Extent.Height);
	// The coverage stage is the frame's DEFAULT: a packet that never names the MSDF atlas never touches
	// the second pipeline, which is what keeps a project that does not opt in byte-identical.
	Commands.BindPipeline(Pipeline);
	Commands.PushConstants(Pipeline, 0, static_cast<std::uint32_t>(sizeof(FUIPushConstants)),
		&PushConstants);
	Commands.BindVertexBuffer(0, Buffer->VertexBuffer);
	// The packet's index buffer is ALWAYS 32-bit (`FUIDrawPacket::Indices`): one index format, so no
	// `ImDrawIdx` width decision has to cross the module boundary.
	Commands.BindIndexBuffer(Buffer->IndexBuffer, 0, true);

	FRHITextureHandle BoundTexture{};
	bool              bMsdfBound = false;
	for (const FUIDrawCommand& Command : Packet.Commands)
	{
		if (Command.IndexCount == 0 || Command.ScissorWidth == 0 || Command.ScissorHeight == 0)
		{
			continue; // an empty scissor is a clipped-out window, not a validation error to provoke
		}

		Commands.SetScissor(Command.ScissorX, Command.ScissorY, Command.ScissorWidth,
			Command.ScissorHeight);

		// ── Wave 2C.1: the MSDF branch ────────────────────────────────────────────────────────────
		// A command flagged `bMsdfGlyphs` was emitted against the 3-channel atlas, so it must be replayed
		// by the pipeline whose fragment stage takes `median(r, g, b)` and normalises by `fwidth`. The
		// switch happens per DRAW COMMAND (not per frame), which is what lets one HUD mix MSDF text with
		// a coverage-atlas tooltip from ImGui's own widgets without a second render pass.
		const bool bWantMsdf = Command.bMsdfGlyphs && bMsdfReady && MsdfPipeline.IsValid();
		if (bWantMsdf != bMsdfBound)
		{
			Commands.BindPipeline(bWantMsdf ? MsdfPipeline : Pipeline);
			const FRHIPipelineHandle& Active = bWantMsdf ? MsdfPipeline : Pipeline;
			Commands.PushConstants(Active, 0, static_cast<std::uint32_t>(sizeof(FUIPushConstants)),
				&PushConstants);
			bMsdfBound = bWantMsdf;
		}

		// An Image node with an invalid handle falls back to the font atlas, so the sampler slot is
		// always a REAL texture (a null bind is a validation error, and it would also sample garbage).
		FRHITextureHandle Texture = Command.Texture.IsValid() ? Command.Texture : FontTexture;
		if (bWantMsdf)
		{
			Texture = MsdfTexture; // the MSDF atlas is the only legal sample under that pipeline
		}
		if (Texture != BoundTexture)
		{
			Commands.BindSampledTexture(KFontTextureSlot, Texture, ERHISamplerType::LinearClamp);
			BoundTexture = Texture;
		}

		Commands.DrawIndexed(Command.IndexCount, 1, Command.IndexOffset,
			static_cast<std::int32_t>(Command.VertexOffset));
	}

	Commands.EndRendering();
}

} // namespace Maho::UIFeatureDetail
