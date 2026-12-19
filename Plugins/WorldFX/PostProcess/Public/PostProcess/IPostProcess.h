/// @file
/// @brief The INDEPENDENT HDR post-processing mechanism (`IPostProcessService`): a physically-based
///        5-level energy-conserving Bloom (Jimenez 2014 13-tap dual-filter downsample + 9-tap tent
///        progressive upsample), a GPU 64-bin log-luminance histogram auto-exposure with percentile
///        outlier rejection and eye-adaptation smoothing (a fully GPU-closed loop: nothing is ever read
///        back), three industrial tone mappers (AgX / ACES-fitted / extended Reinhard), a fantasy
///        Lift-Gamma-Gain colour grade, white balance, saturation / contrast, a vignette, sRGB encoding
///        with IGN dithering, and FXAA 3.11 Quality -- plus the standard GLSL snippet a consumer pass
///        includes (`KPostProcessGlsl`).
///
/// Why the Bloom is a PYRAMID and not a blur:
///   - A single wide gaussian on the full-resolution HDR image costs O(radius^2) per pixel and still
///     produces the flat "dream glow" of a cheap demo. The physical answer is a mip pyramid:
///       1. `Prefilter` (half resolution) applies the SOFT-KNEE threshold and the KARIS AVERAGE -- a
///          4-tap luminance-weighted average, which is what stops a sub-pixel specular from becoming a
///          flickering firefly as the camera moves;
///       2. `Downsample` runs the 13-tap dual filter (Jimenez, COD:AW) from mip 0 to mip 4 (1/32), so
///          every level is a properly band-limited 2x reduction instead of a point sample;
///       3. `Upsample` runs the 9-tap tent filter back up, ADDING each level onto the coarser one, so
///          the halo is wide AND smooth instead of a hard-edged bright patch.
///   - The prefilter weights are `1 / (1 + luminance)`, which is the Karis average: a 10,000-nit pixel
///     contributes no more than a 10-nit one, so the energy is conserved and the fireflies are gone.
///
/// Why the exposure is a GPU HISTOGRAM:
///   - A CPU readback of the average luminance stalls the pipeline for a full round trip. The
///     histogram pass therefore bins `log2(luminance)` into 64 bins in SHARED memory (one atomic per
///     tile, not per pixel), the adapt pass rejects the darkest `LowPercent` and the brightest
///     `HighPercent` of the PIXELS (not of the bins), and the result is written to a persistent
///     `ExposureBuffer` that the tone-map pass reads directly. The whole loop never leaves the GPU.
///
/// Temporal anti-aliasing (W1B.3) sits in FRONT of all of the above, on the HDR image:
///   - `PostProcessHaltonJitter` produces the deterministic Halton(2, 3) sub-pixel offset of the frame;
///   - the `Taa` resolve consumes the depth buffer (and optionally a velocity buffer), reconstructs the
///     previous frame's screen position of every pixel on the FIXED output pixel grid (the history UV
///     carries no jitter), variance-clips the history in YCoCg *in the reversible Karis compressed
///     domain*, and rejects it on a depth discontinuity -- which is what makes it an anti-aliased image
///     instead of a smear. A 3x3 nearest-depth dilation lets a 1px foreground/background outline borrow
///     the foreground's motion instead of being skipped when its own depth is 0 (`Depth == 0` is the sky);
///     the far-plane background is re-projected as well.
///
/// Temporal SUPER resolution (W3.1) adds three things on top of that resolve:
///   - SHADING REJECTION: a pixel whose shading changed while its depth did not (a moving specular, a mip
///     pop) has its history weight collapsed by the relative luminance delta -- but that rejection is
///     DAMPED on a high-contrast neighbourhood, because a thin geometry (a railing, a hair card) has the
///     same luma signature and must keep its history or it flickers (`FTsrAdvancedParams`);
///   - a REPROJECTION FIELD smoothing that lets a majority of the 3x3 neighbourhood outvote one broken
///     velocity texel, so a single bad pixel cannot streak a history lookup;
///   - low-resolution internal rendering (50% .. 100% `RenderScale`) reconstructed at the target extent by
///     a separable Catmull-Rom cubic folded into 3x3 bilinear taps -- a partition of unity with the exact
///     first moment, so it preserves a uniform image and reproduces a linear ramp.
///
/// `EvaluatePostProcessVolumes` (W3.1) is the explicit spatial blend: a volume is DATA (an AABB, a blend
/// radius, a priority, a weight, an override mask and a parameter block) and the evaluator is a PURE
/// function of `(camera position, volumes, base parameters)` -- ascending priority, linear distance
/// falloff, stable ties. And `FLocalExposureParams` / `FMotionBlurParams` / `FDepthOfFieldParams` are the
/// three physical lens kernels (bilateral local exposure, velocity-reconstruction motion blur, thin-lens
/// circle of confusion), each with a CPU reference and a binding-free GLSL mirror.
///
/// @note This header is PURE MECHANISM: `Core` (the header-only `MAHO_CHECKF` the block splice uses, a
///       macro of `MahoCore.dll`, which this plugin links anyway), `Math`, the header-only
///       `RHI.Interfaces` and -- since F2/B3 -- the header-only `Render.Interfaces`, because the one
///       consumer assembler below hands out a `FShaderProgramDesc` and that type lives in
///       `Render/ShaderProgramDesc.h`. It names no `Atmosphere` / `NanoMesh` / `GPUDriven` /
///       `VirtualTexture` / `SpatialAccel` / `VoxelSDF` / `SurfaceCache` symbol, so `PostProcess.dll`
///       imports nothing but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with
///       no device at all (the whole CPU reference math needs no `IRHI`, and `Render.Interfaces` is headers
///       only, never a `.lib`).
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/ShaderProgramDesc.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) THE GENERATED TRUTH of the eight parameter blocks (+ the ONE marker splice)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A GPU parameter block used to be declared THREE times by hand -- the C++ mirror struct below, the
// `layout(...)` block declaration inside a `.glsl`, and a written-in byte count (`224` / `176` / `160` /
// `sizeof(float)` / `16`) -- with the binding number spelled a fourth time in the bind call. Nothing
// compared them, so a field inserted in the middle of one copy shifted the other two silently.
//
// The declarative `Private/Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET PostProcess BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE pass per
// block at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block (for a `pushconstant` block: the push range size)
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span
//   K<Prefix>Binding / Set    the descriptor slot, when the `.block` writes it as a NUMBER
//   K<Prefix>BlockGlsl        the GLSL declaration, every member carrying `layout(offset = N)`
//
// The `layout(offset = N)` of the GLSL text and the C++ constants below are the SAME arithmetic from the
// SAME process, so the CPU and the GPU halves cannot disagree about a byte; the `static_assert`s next to
// each mirror struct pin the compiler's own `offsetof` against them, which turns a reorder into a BUILD
// failure in every translation unit that includes this header -- instead of a scrambled frame at run time.
//
// The EIGHT blocks (four uniform, two storage, one push constant, plus the `readonly` half of the
// exposure row) and WHY there are three files for two storage buffers:
//   PostProcessBlock    std140, slot 0, 224 B -- read by every stage of the chain
//   TaaBlock            std140, slot 0 of ITS pipeline, 176 B
//   TsrBlock            std140, slot 0 of ITS pipeline, 224 B
//   LensBlock           std140, slot 1 (next to `PostProcessBlock`), 160 B
//   HistogramBuffer     std430, slot 12, runtime-sized `uint uBins[]` (fixed header 0 B)
//   ExposureBuffer      std430, slot 13, READ-WRITE `vec4 uExposure` (16 B) -- the adapt pass
//   ExposureReadBuffer  std430, slot 12, `readonly`  `vec4 uExposure` (16 B) -- the tone-map pass
//   UpsamplePush        std430 push constant, 4 B (`K...BlockBytes` IS the push range size)
// A `.block` names ONE form (slot + access qualifier), and those two passes genuinely fill DIFFERENT
// storage slots with the same 16-byte row (slot 0 is the histogram in one of them, the exposure state in
// the other), so the exposure row has one file per form and the same GLSL block name in both.
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in inside
// `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are what they
// need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `PostProcess.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `PostProcessDetail` is the plugin's ONE `Detail` namespace, not a new one: the CPU reference math in
// `Private/PostProcessMath.h` opens the same namespace (that header includes THIS one first), so the
// generated offsets and the math helpers a test grades them with are named alike and live together.

/// @brief The ONE prologue every complete source of this plugin owns, and the ONLY `Preamble` part.
///
/// It is a NAMED constant (not a `"#version 450\n"` typed at each builder) because, after F2/B3, the
/// directive is a `Preamble` PART: the assembler proves exactly one part carries it, that it is the first
/// part of the program, and that the line is that part's FIRST line. A caller can therefore no longer
/// "just prepend the header" -- doing so is a named FATAL (`MultipleVersionDirectives` /
/// `VersionOutsidePreamble`), not a glslang error on the first frame.
inline constexpr std::string_view KPostProcessVersionLine = "#version 450\n";

namespace PostProcessDetail
{
#include "ExposureBuffer.generated.h"
#include "ExposureReadBuffer.generated.h"
#include "HistogramBuffer.generated.h"
#include "LensBlock.generated.h"
#include "PostProcessBlock.generated.h"
#include "TaaBlock.generated.h"
#include "TsrBlock.generated.h"
#include "UpsamplePush.generated.h"
// UE 5.6 post-processing additions (WAVE 2C): the physical-Bloom controls, the exact
// histogram / eye-adaptation controls and the ACES + 32^3 color-grading LUT controls. Each is a NEW
// `.block` (the eight pre-existing blocks stay byte-identical), generated by the same std140 pass.
#include "BloomAdvancedBlock.generated.h"
#include "ExposureAdvancedBlock.generated.h"
#include "ColorGradingBlock.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded `.glsl` is a BUILD-time fact, so the
/// `static_assert`s in `Private/PostProcessShaders.h` pin it instead of leaving it to a run-time scan.
[[nodiscard]] constexpr std::size_t CountUboBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KUboBlockMarker, At + KUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief ONE generated block of a source's `//@MAHO_UBO_BLOCK@` sequence: its text, spliced verbatim.
struct FUboBlock
{
	std::string_view Glsl = {};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0b) THE DESCRIBED-PROGRAM PARTS (F2 / B3) — where `#version`, the math library and a block declaration
//     become explicit ELEMENTS of one typed list, instead of three implicit decisions of a `+` chain
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT THIS REPLACES, and why it is a contract rather than a refactor:
//
//   Before B3 the plugin had thirteen assembly points, and each one decided three things by hand:
//
//     Source.append("#version 450\n");                  // WHO emits the prologue
//     Source += KPostProcessMathGlsl;                   // WHO injects the shared math library
//     SpliceUboBlocks(Source, Blocks);                  // WHERE each generated block goes
//
//   The last round produced three bugs from exactly that freedom: a caller re-emitted `#version`, a caller
//   appended the math library twice (a redeclaration glslang reports from inside the library), and a block
//   was spliced at a position that belonged to a different stage. After B3 a source is DATA:
//
//     `[Preamble][SourceText]...[BlockDeclaration]...` — ONE ordered list, walked by
//     `AssembleShaderProgram` / `AssembleShaderFragment` (`Render/ShaderProgramDesc.h`), which
//     REFUSES a second `#version`, a second copy of the same literal, a `Preamble` that is not first and a
//     `BlockDeclaration` with no text.
//
//   The responsibility is expressed by the TYPE of a part, once, for every program of the plugin:
//
//     Preamble          = `KPostProcessVersionLine` (and, later, the stage's own `#define`s)
//     SourceText        = `KPostProcessMathGlsl`, `KPostProcessGlsl`'s halves, a kernel body
//     BlockDeclaration  = one generated `K<Prefix>BlockGlsl`, at the POSITION of the marker it replaces
//
// THE MARKER, AND WHY IT IS STILL HERE
//
//   A `.glsl` cannot be split into "text before the block" and "text after it" without editing the file,
//   and every byte of every embedded `.glsl` is FROZEN: F2's acceptance is that the assembled source is
//   byte-identical to the pre-migration one (`Samples/Sandbox/Private/B3_PostProcessTests.h` pins the
//   SHA-256 of all eleven programs). So the marker LINE stays in the `.glsl` -- it is the recorded position
//   of the declaration, exactly where the hand-written `layout(...)` used to be -- and `MarkedParts` below
//   converts it into `BlockDeclaration` ELEMENTS ONCE, at COMPILE time, when a static part table is built.
//
//   What that buys, measured rather than asserted:
//     - NO assembled text is ever searched. `MarkedParts` runs over an embedded LITERAL during constant
//       evaluation; by the time a `std::string` exists, the block positions are already typed elements.
//     - the ONLY remaining run-time `find` in this plugin is `SpliceUboBlocks` below, which is
//       DIAGNOSTIC-ONLY: its callers are the `...Legacy()` builders that exist to be compared against.
//     - a marker that was lost or duplicated is caught TWICE: `static_assert(CountUboBlockMarkers(...) ==
//       Blocks.size())` next to every manifest (build time), and the assembler's own part rules.

/// @brief Appends `Table` to `Parts` at `Cursor` — the loop `JoinParts` is built from.
template <std::size_t Total, std::size_t Count>
constexpr void AppendParts(std::array<FShaderProgramPart, Total>& Parts, std::size_t& Cursor,
	const std::array<FShaderProgramPart, Count>& Table) noexcept
{
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Parts[Cursor++] = Table[Index];
	}
}

/// @brief Concatenates part tables IN ORDER — the ONLY way two tables compose.
///
/// Data composition, not text concatenation: the result is a static table holding the same
/// `std::string_view`s, so the assembler still sees ONE list, and its duplicate rule still compares the
/// literals by IDENTITY across the whole program (which is what catches "the math library was appended
/// twice" -- the defect that produced a redeclaration this plugin has already shipped once).
template <std::size_t... Counts>
[[nodiscard]] constexpr std::array<FShaderProgramPart, (Counts + ... + 0u)> JoinParts(
	const std::array<FShaderProgramPart, Counts>&... Tables) noexcept
{
	std::array<FShaderProgramPart, (Counts + ... + 0u)> Parts{};
	std::size_t Cursor = 0u;
	(AppendParts(Parts, Cursor, Tables), ...);
	return Parts;
}

/// @brief The program's ONE `Preamble`, as a one-part table (`#version` first, by contract).
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> PreambleParts(
	std::string_view Preamble = KPostProcessVersionLine) noexcept
{
	return { { PreamblePart(Preamble) } };
}

/// @brief ONE ordinary fragment as a one-part table (a math library, a body, a body half).
///
/// Additive on purpose: `SourceParts` is how a caller ADDS text, so an assembly point reads as a list of
/// typed decisions rather than as `A + B + C`. Two `SourceParts` of the SAME literal are refused by the
/// assembler, so "I forgot this was already in the list" cannot become a redeclaration.
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> SourceParts(std::string_view Text) noexcept
{
	return { { SourcePart(Text) } };
}

/// @brief The parts of ONE marker-carrying literal: `[head][block][slice]...[tail]` (`2 * N + 1` parts).
///
/// The position of every marker becomes the position of a `BlockDeclaration` element ONCE, at COMPILE time;
/// from then on nothing searches any text. This is the conversion `GPUDrivenShaders.h`'s
/// `MakeMarkedProgramParts` performs for the cull pilot and `VsmShaders.h`'s `VsmMarkedParts` for the
/// shadow plugin, spelled for this plugin so the three are not the same helper pretending to be generic.
///
/// A marker the list does not cover (or a list longer than the marker run) is a COMPILE-TIME fact of the
/// caller: `CountUboBlockMarkers(Literal) == Blocks.size()` is `static_assert`ed next to every manifest, and
/// the slice is CLAMPED rather than left to underflow, so a counting mistake cannot become an
/// out-of-bounds `substr` (which would be a constant-evaluation error in a `constexpr` table anyway).
/// @param Literal the `.glsl` literal carrying the markers.
/// @param Blocks  the generated `K<Prefix>BlockGlsl` texts, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 1u> MarkedParts(
	std::string_view Literal, const std::array<FUboBlock, BlockCount>& Blocks) noexcept
{
	std::array<FShaderProgramPart, 2u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	std::size_t SegmentBegin = 0u;
	std::size_t SearchFrom = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		const std::size_t Found = Literal.find(KUboBlockMarker, SearchFrom);
		const std::size_t MarkerAt = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::size_t SliceEnd = (MarkerAt > SegmentBegin) ? MarkerAt : SegmentBegin;
		Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin, SliceEnd - SegmentBegin));
		// NO `Binding`: see `BlockParts` above -- every block of this plugin names its own slot.
		Parts[Cursor++] = BlockPart(Blocks[Index].Glsl);
		SegmentBegin = (MarkerAt >= Literal.size()) ? Literal.size() : MarkerAt + KUboBlockMarker.size();
		SearchFrom = SegmentBegin;
	}
	Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin));
	return Parts;
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc splice: replaces the FIRST remaining markers with blocks.
///
/// NO PRODUCTION PATH CALLS IT ANY MORE -- that is this batch's result. It is kept VERBATIM because it is
/// the ORACLE of the byte-level reconciliation in `Samples/Sandbox/Private/B3_PostProcessTests.h`: each
/// migrated builder's `...Legacy()` calls it, and every `B3.*` case asserts that the desc path produces the
/// same bytes, the same length and the same SHA-256. An oracle that had been "tidied up" into a second
/// spelling of the desc would prove nothing, so the `find` stays HERE and nowhere else.
///
/// Each generated text names its own slot (`binding = N` is baked inside it, from the number the C++
/// reads back as `K<Prefix>Binding`), so this function never has to know a binding: a PERMUTATION cannot
/// move a descriptor either, because these declarations are independent file-scope globals and the only
/// ordering constraint is "a block precedes its first use" -- true of every marker position, since each
/// marker sits exactly where the hand-written declaration used to be and every use already followed it.
///
/// A marker left over (more `.glsl` markers than the list has texts) or exhausted (fewer) is FATAL here,
/// at source-assembly time, instead of a `glslang` error that reads like a GLSL bug on the first frame
/// that needs the kernel: the marker is the ONLY thing that fixes WHERE a declaration sits.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated blocks that source declares, in marker order.
inline void SpliceUboBlocks(std::string& Source, std::span<const FUboBlock> Blocks)
{
	for (const FUboBlock& Block : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"an assembled post-process GLSL source declares MORE parameter blocks than its "
			"generated-block list has texts: a .glsl carries a '//@MAHO_UBO_BLOCK@' marker that no "
			"builder splices");
		if (At == std::string::npos)
		{
			// Unreachable in a checked build; returning the half-assembled source keeps this total in a
			// shipping build, where the shader then fails to compile loudly instead of the process
			// reading a string that silently lacks a declaration.
			return;
		}
		Source.replace(At, KUboBlockMarker.size(), Block.Glsl);
	}
	MAHO_CHECKF(Source.find(KUboBlockMarker) == std::string::npos,
		"a post-process GLSL source carries MORE '//@MAHO_UBO_BLOCK@' markers than its "
		"generated-block list splices: every marker must be matched by exactly one generated text");
}

} // namespace PostProcessDetail

// ── The descriptor slots, read from the `.block` files instead of typed here ─────────────────────
//
// Every number below is the generated `K<Prefix>Binding` (or a difference of two of them), so the shader
// declaration and the bind call read ONE source. The `static_assert`s pin the FROZEN values the
// descriptor-set convention and every authored kernel depend on: a `.block` edit that moved a slot would
// otherwise silently bind the histogram where the exposure state is expected.

/// @brief The `set 0` uniform slot `PostProcessBlock` (`uPost`) occupies -- slot 0.
inline constexpr std::uint32_t KPostProcessUniformBinding = PostProcessDetail::KPostProcessBinding;

/// @brief The `set 0` uniform slot the TAA resolve's own block occupies -- slot 0 of ITS pipeline.
inline constexpr std::uint32_t KTaaUniformBinding = PostProcessDetail::KTaaBinding;

/// @brief The `set 0` uniform slot the TSR resolve's own block occupies -- slot 0 of ITS pipeline.
inline constexpr std::uint32_t KTsrUniformBinding = PostProcessDetail::KTsrBinding;

/// @brief The `set 0` uniform slot the lens composition's block occupies -- slot 1, beside `uPost`.
inline constexpr std::uint32_t KLensUniformBinding = PostProcessDetail::KLensBinding;

/// @brief How many `set 0` uniform slots each of those pipelines declares (`binding + 1`).
inline constexpr std::uint32_t KPostProcessUniformBindingCount = KPostProcessUniformBinding + 1u;
inline constexpr std::uint32_t KTaaUniformBindingCount         = KTaaUniformBinding + 1u;
inline constexpr std::uint32_t KTsrUniformBindingCount         = KTsrUniformBinding + 1u;
inline constexpr std::uint32_t KLensUniformBindingCount        = KLensUniformBinding + 1u;

/// @brief The storage-buffer SLOT (0-based, `binding = KStorageBufferBindingBase + Slot`) of each SSBO.
inline constexpr std::uint32_t KPostProcessHistogramSlot =
	PostProcessDetail::KHistogramBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KPostProcessExposureSlot =
	PostProcessDetail::KExposureBufferBinding - KStorageBufferBindingBase;
inline constexpr std::uint32_t KPostProcessExposureReadSlot =
	PostProcessDetail::KExposureReadBufferBinding - KStorageBufferBindingBase;

/// @brief How many storage-buffer slots each kernel's descriptor set layout declares.
inline constexpr std::uint32_t KPostProcessHistogramStorageBufferCount = KPostProcessHistogramSlot + 1u;
inline constexpr std::uint32_t KPostProcessAdaptStorageBufferCount     = KPostProcessExposureSlot + 1u;
inline constexpr std::uint32_t KPostProcessToneMapStorageBufferCount   = KPostProcessExposureReadSlot + 1u;

/// @brief The Bloom upsample's push constant range -- `K...BlockBytes` IS the `VkPushConstantRange::size`.
inline constexpr std::uint32_t KUpsamplePushConstantBytes = PostProcessDetail::KUpsamplePushBlockBytes;

static_assert(KPostProcessUniformBindingCount == 1u && KTaaUniformBindingCount == 1u
		&& KTsrUniformBindingCount == 1u,
	"every pre-WAVE-2C pipeline this plugin CREATES declares EXACTLY ONE `set 0` uniform slot, which is "
	"what lets one `UniformBindingCount` expression serve the shared `Compile` lambda in "
	"`PostProcessModule.cpp`; the WAVE 2C pipelines that read `uPost` plus an appended block declare "
	"`KPostProcessAdvancedUniformBindingCount == 2`, exactly like the lens composition");
static_assert(KLensUniformBindingCount == 2u,
	"the lens composition is the one source that declares TWO uniform slots (`PostProcessBlock` at 0 and "
	"`LensBlock` at 1), so a consumer that creates that pipeline asks for `KLensUniformBindingCount` "
	"slots -- the plugin's own chain never records it");
static_assert(KPostProcessUniformBinding == 0u && KTaaUniformBinding == 0u && KTsrUniformBinding == 0u
		&& KLensUniformBinding == 1u,
	"the four uniform slots are FROZEN: `PostProcessBlock` / `TaaBlock` / `TsrBlock` at slot 0 of their "
	"own pipelines and `LensBlock` at slot 1, exactly what the generated `K<Prefix>Binding` numbers say");
static_assert(PostProcessDetail::KHistogramBufferBinding == 12u
		&& PostProcessDetail::KExposureBufferBinding == 13u
		&& PostProcessDetail::KExposureReadBufferBinding == 12u,
	"the storage band is FROZEN at `KStorageBufferBindingBase + 0/1` (12/13): the histogram is slot 0, "
	"the exposure state is slot 1 for the adapt pass and slot 0 for the tone map");
static_assert(KPostProcessAdaptStorageBufferCount == 2u && KPostProcessHistogramStorageBufferCount == 1u
		&& KPostProcessToneMapStorageBufferCount == 1u,
	"the three kernels declare 2 / 1 / 1 storage-buffer slots, derived from the same numbers");
static_assert(KStorageBufferBindingBase + KPostProcessAdaptStorageBufferCount <= KStorageImageBindingBase,
	"the storage-buffer group must not run into the storage-IMAGE group (`16..19` is the buffer half, "
	"`20..23` the image half)");
static_assert(PostProcessDetail::KUpsamplePushBlockBytes == sizeof(float)
		&& PostProcessDetail::KUpsamplePushOffset_LevelWeight == 0u
		&& PostProcessDetail::KUpsamplePushSpan_LevelWeight == sizeof(float),
	"the Bloom upsample push is ONE float at offset 0 (the plugin has no C++ mirror struct for it -- the "
	"CPU side pushes the scalar directly -- so this is the assert that pins the block against it: "
	"`K...BlockBytes` is the range size, the offset is where `PushComputeConstants` starts and the span is "
	"what the kernel reads)");

// ── The WAVE 2C blocks: three NEW std140 uniforms, NEVER an edit of the eight frozen ones ────────
//
//   BloomAdvancedBlock     binding 1 -- physical-Bloom scatter / exposure-aware threshold / composite
//                                       fraction (read by the physical prefilter + upsample and by the
//                                       tone-map composite)
//   ExposureAdvancedBlock  binding 1 -- the UE 5.6 eye-adaptation derivatives (MUp/MDown), the linear
//                                       transition distance, the black-bucket influence and ForceTarget
//   ColorGradingBlock      binding 0 -- the ACES + 32^3 LUT bake inputs (WhiteTemp/Tint, AP1 ColorCorrect,
//                                       BlueCorrection, ExpandGamut, ToneCurveAmount, Film*, LUT size)
//
// The three share `binding 1` with `LensBlock` because they live in DIFFERENT pipelines: a pipeline either
// reads `uPost` + one of these, or it owns its own `binding 0` (`ColorGradingBlock`, which no `uPost`
// accompanies). The assertions pin the declared slots so the bind calls and the `.block` files cannot
// drift apart.
inline constexpr std::uint32_t KBloomAdvancedUniformBinding = PostProcessDetail::KBloomAdvancedBinding;
inline constexpr std::uint32_t KExposureAdvancedUniformBinding = PostProcessDetail::KExposureAdvancedBinding;
inline constexpr std::uint32_t KColorGradingUniformBinding = PostProcessDetail::KColorGradingBinding;

/// @brief How many `set 0` uniform slots a pipeline that reads `uPost` plus ONE WAVE 2C block declares.
inline constexpr std::uint32_t KPostProcessAdvancedUniformBindingCount = 2u;

static_assert(KBloomAdvancedUniformBinding == 1u && KExposureAdvancedUniformBinding == 1u
		&& KColorGradingUniformBinding == 0u && KLensUniformBinding == 1u,
	"`BloomAdvancedBlock` and `ExposureAdvancedBlock` sit at slot 1 beside `uPost` (exactly like "
	"`LensBlock`); `ColorGradingBlock` owns slot 0 of the CombineLUT pipeline, which reads no `uPost`");
static_assert(PostProcessDetail::KBloomAdvancedBlockBytes == 32u
		&& PostProcessDetail::KExposureAdvancedBlockBytes == 32u
		&& PostProcessDetail::KColorGradingBlockBytes == 144u,
	"the post-ACES blocks are two, two and nine vec4 rows: 32 / 32 / 144 bytes. They are APPENDED "
	"infrastructure -- the eight frozen `.block` sizes are untouched");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen pipeline dimensions
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Number of Bloom pyramid levels (`Mip 0` is half resolution, `Mip 4` is 1/32).
inline constexpr std::uint32_t KBloomMipCount = 5;

/// @brief Number of auto-exposure histogram bins (`log2` luminance, -12 .. +16 EV by default).
inline constexpr std::uint32_t KPostProcessHistogramBins = 64;

/// @brief Smallest exposure multiplier the adaptation may produce (`2^-13.3`).
inline constexpr float KPostProcessMinExposure = 1.0e-4f;

/// @brief Largest exposure multiplier the adaptation may produce (`2^13.3`).
inline constexpr float KPostProcessMaxExposure = 1.0e4f;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The tone mappers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The three industrial tone curves this mechanism can switch between at runtime.
///
/// They are NOT three spellings of one curve:
///   - `AgX` applies the real AgX **inset / outset matrices** (which is where its famous smooth
///     highlight desaturation comes from -- a saturated bright red bleeds its energy into green and
///     blue inside the inset, so it can never clip to a fluorescent yellow like a per-channel curve
///     does), a log2 encoding and a degree-6 monotone contrast polynomial.
///   - `ACESFitted` is the Stephen Hill RRT+ODT fit (two ACEScg matrices around a rational curve).
///   - `ReinhardExtended` is the extended Reinhard `L*(1+L/W^2)/(1+L)` baseline.
enum class EToneMapperType : std::uint8_t
{
	AgX              = 0, ///< the fantasy default: filmic, desaturating highlights, no clipping
	ACESFitted       = 1, ///< the Academy reference fit (brighter upper mid-tones)
	ReinhardExtended = 2, ///< the classic baseline (`WhitePoint` is the extended white)
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2b) TAA: the anti-aliasing mode, the history parameters and the deterministic HALTON jitter
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Why temporal anti-aliasing at all:
//   - MSAA multiplies the GEOMETRY cost of every triangle and does nothing for a shader-shaded edge
//     (a specular highlight, a foliage cutout, a thin cable). The industrial answer is to sample the
//     frame ONCE at a sub-pixel offset that changes every frame (the jitter) and to integrate those
//     samples over time (the history), which is anti-aliasing for the cost of one compute pass.
//   - The three things that make it an ENGINE feature instead of a blur are all here: a DETERMINISTIC
//     low-discrepancy jitter (Halton(2, 3), so two runs of the same frame produce the same bytes), a
//     NEIGHBOURHOOD CLAMP in a decorrelated space (YCoCg variance clipping -- it is what makes a moving
//     object not smear), and a DISOCCLUSION REJECTION (a pixel whose history belongs to a surface that
//     is no longer visible must not average it in -- the "ghost" every naive TAA shows).

/// @brief How the finished image is anti-aliased.
///
/// `Fxaa` is the pre-existing default and keeps a pipeline that never sets this field byte-identical to
/// what it always produced. `Taa` consumes a depth buffer (and optionally a velocity buffer) and
/// therefore needs `FPostProcessFrameDesc::DepthTexture`; the chain FALLS BACK to no TAA (not to a
/// black frame) when the frame does not provide one.
enum class EAntiAliasingType : std::uint8_t
{
	None = 0, ///< no anti-aliasing at all (a pixel-exact capture / a data-driven comparison)
	Fxaa = 1, ///< FXAA 3.11 Quality over the graded LDR image (the historical default)
	Taa  = 2, ///< temporal anti-aliasing on the HDR image (jitter + history + variance clip)
	Tsr  = 3, ///< W3.1: temporal SUPER resolution (TAA + shading rejection + low-res reconstruction)
};

/// @brief The temporal-anti-aliasing history / rejection parameters.
///
/// Every default is the value an industrial TAA uses, so a caller that only sets
/// `Params.AntiAliasingType = Taa` gets a correct implementation:
///   - `HistoryWeightMin = 0.04` is the floor the history is clamped to when a pixel is moving fast or is
///     freshly disoccluded (5% history keeps a tiny amount of stability without smearing);
///   - `HistoryWeightMax = 0.95` is the static-pixel history weight -- a 20-frame effective window, which
///     is what converges the 8/16 jitter phases without visible lag;
///   - `VarianceGamma = 1.25` is the Salvi / UE box width in `sigma` units;
///   - `VelocityRejectionScale = 1.0` multiplies the pixel speed before it attenuates the history (the
///     `WeightClampingPixelSpeed` analog: a fast pixel trusts the current frame, a slow one trusts the
///     history);
///   - `DisocclusionDepthThreshold = 0.02` is the RELATIVE view-depth difference above which the history
///     is considered to belong to another surface.
struct FTaaParams
{
	/// @brief Master switch (`false` disables the pass even when `AntiAliasingType == Taa`).
	bool bEnabled = true;
	/// @brief History weight floor (`0.04` = the moving / disoccluded pixel still keeps 4%).
	float HistoryWeightMin = 0.04f;
	/// @brief History weight ceiling (`0.95` = a static pixel is a 20-frame exponential average).
	float HistoryWeightMax = 0.95f;
	/// @brief Variance-clipping box width in standard deviations (`1.25` = Salvi's clamp).
	float VarianceGamma = 1.25f;
	/// @brief Multiplier on the pixel speed in the history-weight attenuation (`1.0` = the reference).
	float VelocityRejectionScale = 1.0f;
	/// @brief Relative view-depth difference above which the pixel counts as DISOCCLUDED (`0.02` = 2%).
	float DisocclusionDepthThreshold = 0.02f;
	/// @brief Drops the history for exactly one frame (a camera cut / a teleport / a resolution change).
	bool bResetHistory = false;
};

/// @brief Number of jitter phases the deterministic generator produces by default (`8`).
inline constexpr std::uint32_t KPostProcessDefaultJitterPhases = 8;

/// @brief The largest number of jitter phases `PostProcessHaltonJitter` accepts (`64`).
///
/// WAVE 2C raised this from `16` because UE 5.6's TSR expands its 8-sample temporal sequence by
/// `1 / RenderScale^2` and snaps it UP to the next prime: 100% -> 11, 75% -> 17, 67% -> 19,
/// 50% -> 37 (`SceneVisibility.cpp:10086-10127`). A 16-entry clamp would silently truncate the 50%
/// sequence to 16 phases, so the output pixels would never receive the dense sub-pixel grid the
/// low-resolution input needs. The DEFAULT stays `8`: every pre-existing TAA caller keeps its phase
/// sequence byte for byte.
inline constexpr std::uint32_t KPostProcessMaxJitterPhases = 64;

/// @brief Smallest render scale TSR accepts (`0.5` = quarter the pixels of the target extent).
inline constexpr float KPostProcessTsrMinRenderScale = 0.5f;

/// @brief Largest render scale TSR accepts (`1.0` = no reconstruction, a smarter TAA).
inline constexpr float KPostProcessTsrMaxRenderScale = 1.0f;

/// @brief The number of TSR jitter phases for a render scale (UE 5.6 `SceneVisibility.cpp:10086-10127`).
///
/// TSR always starts from 8 samples, scales them by `max(1, 1 / RenderScale^2)` so the LOW-resolution
/// input covers every full-resolution sub-pixel position, and then snaps UP to the first prime at or above
/// that count. The prime snap is what makes the Halton(2,3) sequence land on a complete, low-discrepancy
/// cycle instead of repeating a divisor. For the four supported scales:
///   100% -> 11, 75% -> 17, 67% -> 19, 50% -> 37.
/// `KPostProcessDefaultJitterPhases` is NOT changed: a host that wants TSR's density passes this result
/// to `PostProcessHaltonJitter` explicitly.
[[nodiscard]] inline std::uint32_t PostProcessTsrJitterPhases(float RenderScale) noexcept
{
	// The first primes, verbatim UE's table ordering. The scan starts at `max(4, (Samples - 1) / 5)`:
	// that skips the four smallest primes the reference also skips (2, 3, 5, 7), so a TSR sequence can
	// never drop below the 8-sample baseline.
	static constexpr std::uint32_t KPrimes[] = {
		2u, 3u, 5u, 7u, 11u, 13u, 17u, 19u, 23u, 29u, 31u, 37u, 41u, 43u, 47u, 53u, 59u, 61u,
		67u, 71u, 73u, 79u, 83u, 89u, 97u, 101u, 103u, 107u, 109u, 113u, 127u, 131u, 137u, 139u,
		149u, 151u, 157u, 163u, 167u, 173u, 179u, 181u, 191u, 193u, 197u, 199u, 211u, 223u, 227u,
		229u, 233u, 239u, 241u, 251u };

	const float Scale = (std::max)(KPostProcessTsrMinRenderScale,
		(std::min)(RenderScale, KPostProcessTsrMaxRenderScale));
	const float Expanded = 8.0f / (Scale * Scale);
	const std::uint32_t Samples = static_cast<std::uint32_t>(
		(std::max)(1.0f, std::round(Expanded)));
	const std::uint32_t StartIndex = (std::max)(4u, (Samples > 0u) ? ((Samples - 1u) / 5u) : 0u);
	const std::uint32_t PrimeCount = static_cast<std::uint32_t>(sizeof(KPrimes) / sizeof(KPrimes[0]));
	for (std::uint32_t Index = StartIndex; Index < PrimeCount; ++Index)
	{
		if (KPrimes[Index] >= Samples)
		{
			return (std::min)(KPrimes[Index], KPostProcessMaxJitterPhases);
		}
	}
	return KPostProcessMaxJitterPhases;
}

/// @brief One integer extent (the TSr internal render target / any derived low-resolution size).
struct FPostProcessExtent
{
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
};

/// @brief The LOW-resolution internal extent TSR renders at for a render scale (UE `ApplyResolutionFraction`).
///
/// UE 5.6 covers the full output with `CeilToInt(Extent * Fraction)`; a `round` would leave the last row
/// and column uncovered on odd extents (641x361 at 67% -> 430x242, where `round` gives 429x242). This is
/// the `ceil` implementation, with a small relative proximity snap so the float representation of 0.67f
/// (`0.6700000167`) does not turn an exact 300 * 0.67 = 201 into 202. At 100% the result is EXACTLY the
/// output extent (never `Extent + 1`). `RenderScale` is clamped to the TSR window `[0.5, 1.0]`.
[[nodiscard]] inline FPostProcessExtent PostProcessTsrInternalExtent(std::uint32_t OutWidth,
	std::uint32_t OutHeight, float RenderScale) noexcept
{
	const float Scale = (std::max)(KPostProcessTsrMinRenderScale,
		(std::min)(RenderScale, KPostProcessTsrMaxRenderScale));
	const auto Fit = [Scale](std::uint32_t Extent) noexcept -> std::uint32_t
	{
		if (Extent == 0u)
		{
			return 0u;
		}
		if (Scale >= KPostProcessTsrMaxRenderScale)
		{
			return Extent;
		}
		const double Scaled  = static_cast<double>(Extent) * static_cast<double>(Scale);
		const double Nearest = std::round(Scaled);
		const double Tolerance = 1.0e-6 * (std::max)(1.0, Scaled);
		if (std::fabs(Scaled - Nearest) <= Tolerance)
		{
			return (std::max)(1u, static_cast<std::uint32_t>(Nearest));
		}
		return (std::max)(1u, static_cast<std::uint32_t>(std::ceil(Scaled)));
	};
	return FPostProcessExtent{ Fit(OutWidth), Fit(OutHeight) };
}

/// @brief The radical inverse of `Index` in `Base` (the Halton coordinate), in `[0, 1)`.
///
/// `Index == 0` returns exactly `0`, and the sequence for `1, 2, 3, ...` is the standard low-discrepancy
/// one (`base 2`: `1/2, 1/4, 3/4, 1/8, ...`). Integer-only arithmetic in `double`, so the result is
/// bit-identical on every compiler -- the "two runs, `memcmp == 0`" red line starts here.
[[nodiscard]] inline double PostProcessRadicalInverse(std::uint32_t Index, std::uint32_t Base) noexcept
{
	if (Index == 0u || Base < 2u)
	{
		return 0.0;
	}
	double      Result  = 0.0;
	double      Inverse = 1.0 / static_cast<double>(Base);
	std::uint32_t Value = Index;
	while (Value > 0u)
	{
		const std::uint32_t Digit = Value % Base;
		Result += static_cast<double>(Digit) * Inverse;
		Inverse /= static_cast<double>(Base);
		Value /= Base;
	}
	return Result;
}

/// @brief The deterministic sub-pixel jitter for `FrameIndex`, in PIXELS, inside `(-0.5, +0.5)`.
///
/// Halton(2, 3): the frame's phase is `(FrameIndex % SampleCount) + 1`, so a loop of `SampleCount`
/// frames visits every phase exactly once and then repeats -- a periodic sequence the accumulator can
/// converge on, which is exactly what TAA needs (a white-noise jitter never fully converges). TSR passes
/// the prime period from `PostProcessTsrJitterPhases` (11 / 17 / 19 / 37 for 100 / 75 / 67 / 50 %).
///
/// @param FrameIndex  Monotonic frame counter (a `uint32`, so a 4-billion-frame process wraps harmlessly).
/// @param SampleCount Number of phases (`0` = the default 8; the ceiling is `KPostProcessMaxJitterPhases`
///                    = 64, enough for the 50% TSR period of 37).
/// @param Width       Render target width in pixels (`0` => a zero jitter, never a division by zero).
/// @param Height      Render target height in pixels (`0` => a zero jitter).
/// @return The offset in PIXELS to add to the projection (see `PostProcessApplyProjectionJitter`).
[[nodiscard]] inline FVec2 PostProcessHaltonJitter(std::uint32_t FrameIndex, std::uint32_t SampleCount,
	std::uint32_t Width, std::uint32_t Height) noexcept
{
	if (Width == 0u || Height == 0u)
	{
		return FVec2{ 0.0f, 0.0f };
	}
	std::uint32_t Phases = (SampleCount == 0u) ? KPostProcessDefaultJitterPhases : SampleCount;
	Phases               = (std::max)(std::uint32_t{ 1u }, (std::min)(Phases, KPostProcessMaxJitterPhases));
	const std::uint32_t Sample = (FrameIndex % Phases) + 1u;
	const float         X = static_cast<float>(PostProcessRadicalInverse(Sample, 2u)) - 0.5f;
	const float         Y = static_cast<float>(PostProcessRadicalInverse(Sample, 3u)) - 0.5f;
	return FVec2{ X, Y };
}

/// @brief Injects `JitterPixels` into a projection matrix (the standard post-projection offset).
///
/// A clip-space offset of `+JitterPixels` is `clip.xy += (2 * JitterPixels / Size) * clip.w`, which is a
/// modification of the matrix's THIRD column (the `z_view` column) because `clip.w == -z_view` for any
/// perspective projection: the term added to `clip.x` is
/// `(2 * Jx / Width) * At(2,3) * z_view == (2 * Jx / Width) * clip.w`. The rendered image therefore
/// shifts by exactly `+JitterPixels` pixels, which is the convention `PostProcessHaltonJitter` and the
/// TAA pass share.
///
/// @note Only the projection's own `At(2,3)` term is used, so an orthographic matrix (whose `clip.w` is
///       constant) gets a constant offset -- also correct.
[[nodiscard]] inline FMat4 PostProcessApplyProjectionJitter(FMat4 Projection, const FVec2& JitterPixels,
	std::uint32_t Width, std::uint32_t Height) noexcept
{
	if (Width == 0u || Height == 0u)
	{
		return Projection;
	}
	const float W  = static_cast<float>(Width);
	const float H  = static_cast<float>(Height);
	const float W4 = Projection.At(2, 3);
	Projection.At(2, 0) += (2.0f * JitterPixels.X / W) * W4;
	Projection.At(2, 1) += (2.0f * JitterPixels.Y / H) * W4;
	return Projection;
}

/// @brief The general 4x4 inverse (cofactor expansion, `double` accumulation, `Identity` when singular).
///
/// `Math/IMath.h` deliberately ships no inverse (the render side never needed one), but the TAA
/// reprojection DOES: `CurrInvViewProj` is what turns a depth-buffer value back into a world position.
/// The accumulation is in `double` and the pivot test is relative to the matrix's own scale, so a
/// reverse-Z projection (whose third row is `1e-4`-sized) inverts without a precision loss.
[[nodiscard]] inline FMat4 PostProcessInvertMatrix(const FMat4& Matrix) noexcept
{
	// Column-major storage: `At(Col, Row)`.
	const double A[16] = {
		Matrix.At(0, 0), Matrix.At(0, 1), Matrix.At(0, 2), Matrix.At(0, 3),
		Matrix.At(1, 0), Matrix.At(1, 1), Matrix.At(1, 2), Matrix.At(1, 3),
		Matrix.At(2, 0), Matrix.At(2, 1), Matrix.At(2, 2), Matrix.At(2, 3),
		Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2), Matrix.At(3, 3) };

	// The cofactor matrix of a column-major `A` laid out as `A[Col * 4 + Row]`.
	double C[16];
	C[0]  =  (A[5] * (A[10] * A[15] - A[14] * A[11]) - A[9] * (A[6] * A[15] - A[14] * A[7])
			+ A[13] * (A[6] * A[11] - A[10] * A[7]));
	C[1]  = -(A[1] * (A[10] * A[15] - A[14] * A[11]) - A[9] * (A[2] * A[15] - A[14] * A[3])
			+ A[13] * (A[2] * A[11] - A[10] * A[3]));
	C[2]  =  (A[1] * (A[6] * A[15] - A[14] * A[7]) - A[5] * (A[2] * A[15] - A[14] * A[3])
			+ A[13] * (A[2] * A[7] - A[6] * A[3]));
	C[3]  = -(A[1] * (A[6] * A[11] - A[10] * A[7]) - A[5] * (A[2] * A[11] - A[10] * A[3])
			+ A[9] * (A[2] * A[7] - A[6] * A[3]));
	C[4]  = -(A[4] * (A[10] * A[15] - A[14] * A[11]) - A[8] * (A[6] * A[15] - A[14] * A[7])
			+ A[12] * (A[6] * A[11] - A[10] * A[7]));
	C[5]  =  (A[0] * (A[10] * A[15] - A[14] * A[11]) - A[8] * (A[2] * A[15] - A[14] * A[3])
			+ A[12] * (A[2] * A[11] - A[10] * A[3]));
	C[6]  = -(A[0] * (A[6] * A[15] - A[14] * A[7]) - A[4] * (A[2] * A[15] - A[14] * A[3])
			+ A[12] * (A[2] * A[7] - A[6] * A[3]));
	C[7]  =  (A[0] * (A[6] * A[11] - A[10] * A[7]) - A[4] * (A[2] * A[11] - A[10] * A[3])
			+ A[8] * (A[2] * A[7] - A[6] * A[3]));
	C[8]  =  (A[4] * (A[9] * A[15] - A[13] * A[11]) - A[8] * (A[5] * A[15] - A[13] * A[7])
			+ A[12] * (A[5] * A[11] - A[9] * A[7]));
	C[9]  = -(A[0] * (A[9] * A[15] - A[13] * A[11]) - A[8] * (A[1] * A[15] - A[13] * A[3])
			+ A[12] * (A[1] * A[11] - A[9] * A[3]));
	C[10] =  (A[0] * (A[5] * A[15] - A[13] * A[7]) - A[4] * (A[1] * A[15] - A[13] * A[3])
			+ A[12] * (A[1] * A[7] - A[5] * A[3]));
	C[11] = -(A[0] * (A[5] * A[11] - A[9] * A[7]) - A[4] * (A[1] * A[11] - A[9] * A[3])
			+ A[8] * (A[1] * A[7] - A[5] * A[3]));
	C[12] = -(A[4] * (A[9] * A[14] - A[13] * A[10]) - A[8] * (A[5] * A[14] - A[13] * A[6])
			+ A[12] * (A[5] * A[10] - A[9] * A[6]));
	C[13] =  (A[0] * (A[9] * A[14] - A[13] * A[10]) - A[8] * (A[1] * A[14] - A[13] * A[2])
			+ A[12] * (A[1] * A[10] - A[9] * A[2]));
	C[14] = -(A[0] * (A[5] * A[14] - A[13] * A[6]) - A[4] * (A[1] * A[14] - A[13] * A[2])
			+ A[12] * (A[1] * A[6] - A[5] * A[2]));
	C[15] =  (A[0] * (A[5] * A[10] - A[9] * A[6]) - A[4] * (A[1] * A[10] - A[9] * A[2])
			+ A[8] * (A[1] * A[6] - A[5] * A[2]));

	// `det = A[0] * C[0] + A[1] * C[4] + A[2] * C[8] + A[3] * C[12]` for the column-major layout above.
	const double Determinant = A[0] * C[0] + A[1] * C[4] + A[2] * C[8] + A[3] * C[12];
	double       Scale       = 0.0;
	for (int Index = 0; Index < 16; ++Index)
	{
		Scale = (std::max)(Scale, std::fabs(A[Index]));
	}
	if (!(std::fabs(Determinant) > 1.0e-12 * (std::max)(Scale * Scale * Scale, 1.0e-30)))
	{
		return FMat4::Identity();
	}
	const double Inverse = 1.0 / Determinant;

	FMat4 Result{};
	for (int Col = 0; Col < 4; ++Col)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			// `C` above is already the ADJUGATE laid out in column-major order (the cofactor expansion
			// below is written in the transposed arrangement, exactly like the classic `gluInvertMatrix`),
			// so the scaled matrix is the inverse with NO further transpose.
			Result.At(Col, Row) = static_cast<float>(C[Col * 4 + Row] * Inverse);
		}
	}
	return Result;
}

/// @brief One pixel's static-scene reprojection: the history lookup and the screen velocity.
///
/// This is the CPU mirror of the TAA kernel's depth reprojection:
///   1. take the pixel's UNJITTERED position `Uv - JitterPixels / Size` (the jitter is what the renderer
///      added to the projection, so the depth at `Uv` really belongs to that sub-pixel position);
///   2. rebuild the WORLD position with `CurrInvViewProj`;
///   3. project it with `PrevViewProj`, which is the previous frame's UNJITTERED view-projection;
///   4. the difference between that position and the UNJITTERED current position is the frame's screen
///      motion (`MotionUv == PrevUnjitteredUv - UnjitteredUv`), and the history is sampled at
///      `HistoryUv = Uv + MotionUv`.
///
/// The history buffer lives on the FIXED output pixel grid (no jitter, UE 5.6
/// `RenderNaniteTaaJitter_UE56_DISTILL.md` §1.4 / §6.3), so the previous frame's jitter is deliberately
/// NOT added to `HistoryUv`: doing so would make a static camera sample at `Uv != HistoryUv` every frame.
/// In a static camera `PrevViewProj == CurrViewProj`, so `MotionUv == (0, 0)` and `HistoryUv == Uv`
/// exactly (up to floating-point roundoff). The `PrevJitterPixels` argument is retained for ABI / source
/// compatibility but is no longer part of the history mapping.
struct FTaaReprojection
{
	/// @brief `false` when the depth is degenerate -- the caller must then trust the current frame only.
	bool bValid = false;
	/// @brief Where the history is sampled, in UV (`Uv + VelocityUv`, the fixed output pixel grid).
	FVec2 HistoryUv{ 0.0f, 0.0f };
	/// @brief `HistoryUv - Uv`: the frame-to-frame screen motion of this pixel, in UV units
	///        (`PrevUnjitteredUv - UnjitteredUv`; exactly zero for a static camera).
	FVec2 VelocityUv{ 0.0f, 0.0f };
	/// @brief The world position the depth reconstructed (also the disocclusion probe's origin).
	FVec3 WorldPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief Distance from the camera, in metres (the disocclusion test's denominator).
	float ViewDepth = 0.0f;
};

/// @brief Reconstructs one pixel's world position from a Reverse-Z depth value and an inverse view-proj.
///
/// `Ndc = (Uv * 2 - 1, Depth)` -- Vulkan's Y-down NDC matches the UV convention (both grow downwards), so
/// there is no flip here, unlike an OpenGL / D3D `y-up` pipeline.
/// @param OutViewDepth Receives the LINEAR view depth (metres in front of the camera). This is a free
///        by-product of the unprojection: for any perspective `Inverse(Projection * View)` the
///        homogeneous `w` of the unprojected point is `1 / viewDepth` EXACTLY
///        (`w = ((far - near) * depth + near) / (far * near)`), so the depth test needs no camera
///        position at all -- which matters because `InvViewProj * (0,0,0,1)` answers the FAR-PLANE
///        centre, not the eye point.
[[nodiscard]] inline FVec3 PostProcessUnprojectDepth(const FMat4& CurrInvViewProj, const FVec2& Uv,
	float Depth, bool& bOutValid, float& OutViewDepth) noexcept
{
	const FVec4 Clip = CurrInvViewProj * FVec4{ (Uv.X * 2.0f) - 1.0f, (Uv.Y * 2.0f) - 1.0f, Depth, 1.0f };
	bOutValid        = std::fabs(Clip.W) > 1.0e-9f;
	const float Inverse = bOutValid ? (1.0f / Clip.W) : 0.0f;
	OutViewDepth        = (Clip.W > 1.0e-9f) ? Inverse : 0.0f;
	return FVec3{ Clip.X * Inverse, Clip.Y * Inverse, Clip.Z * Inverse };
}

/// @brief The CPU reference of the TAA kernel's static-pixel reprojection (`FTaaReprojection`).
[[nodiscard]] inline FTaaReprojection PostProcessComputeStaticReprojection(const FMat4& CurrInvViewProj,
	const FMat4& PrevViewProj, float Depth, const FVec2& Uv, const FVec2& JitterPixels,
	const FVec2& PrevJitterPixels, std::uint32_t Width, std::uint32_t Height) noexcept
{
	FTaaReprojection Result;
	if (Width == 0u || Height == 0u || !(Depth > 0.0f) || !(Depth <= 1.0f))
	{
		return Result;
	}
	// The previous jitter is kept in the signature for ABI / source compatibility, but the history grid
	// is fixed and unjittered, so it must NOT move `HistoryUv` (UE 5.6 `ClipToPrevClip` uses the NoAA
	// matrices on both ends).
	(void)PrevJitterPixels;
	const float W = static_cast<float>(Width);
	const float H = static_cast<float>(Height);

	// 1) The pixel's UNJITTERED position.
	const FVec2 Unjittered{ Uv.X - (JitterPixels.X / W), Uv.Y - (JitterPixels.Y / H) };

	// 2) The world position the depth buffer carries (+ its exact linear view depth).
	bool        bWorldValid = false;
	float       ViewDepth   = 0.0f;
	const FVec3 World = PostProcessUnprojectDepth(CurrInvViewProj, Unjittered, Depth, bWorldValid,
		ViewDepth);
	if (!bWorldValid)
	{
		return Result;
	}

	// 3) The same world point in the PREVIOUS frame's UNJITTERED screen space.
	const FVec4 Clip = PrevViewProj * FVec4{ World.X, World.Y, World.Z, 1.0f };
	if (!(std::fabs(Clip.W) > 1.0e-9f))
	{
		return Result;
	}
	const float Inverse = 1.0f / Clip.W;
	const FVec2 Ndc{ Clip.X * Inverse, Clip.Y * Inverse };
	const FVec2 PrevUnjittered{ (Ndc.X * 0.5f) + 0.5f, (Ndc.Y * 0.5f) + 0.5f };

	// 4) `MotionUv` is the motion of the UNJITTERED surface point; the history stays on the fixed output
	//    pixel grid, so it is `Uv + MotionUv` (== Uv exactly for a static camera, since then
	//    `PrevUnjittered == Unjittered`). Adding `PrevJitterPixels` here was the historical half-pixel
	//    drift bug: every frame the history was sampled off the pixel centre.
	Result.bValid        = true;
	Result.WorldPosition = World;
	Result.ViewDepth     = ViewDepth;
	Result.VelocityUv    = FVec2{ PrevUnjittered.X - Unjittered.X,
		PrevUnjittered.Y - Unjittered.Y };
	Result.HistoryUv     = FVec2{ Uv.X + Result.VelocityUv.X, Uv.Y + Result.VelocityUv.Y };
	return Result;
}

// ── The reversible Karis HDR compression (TAA's history weighting, UE 5.6 `TemporalAA.usf`) ─────
//
// High-frequency HDR content (a glint on snow, a bright leaf edge) must not dominate the temporal
// average: a single 1000-nit sample next to a 0.1 wall would otherwise overwrite 20 frames of history.
// UE 5.6 handles this with the Karis luminance weight; the variant used here is the EXACTLY REVERSIBLE
// compression `c / (1 + Y)` (`TemporalAA.usf:624-635, 2286-2292`, and `TSRColorSpace.ush:162-195` for
// the reversible GCS spelling). Because the map is a bijection on non-negative colours, every variance
// clip and history blend can be performed in the compressed domain and the result decoded back with no
// loss for a constant colour:
//
//   Y        = 0.25 R + 0.5 G + 0.25 B   (the YCoCg luma `TaaYCoCgFromRgb(...).x`, so it is exactly
//                                         the quantity the variance box already works in)
//   mapped   = C / (1 + max(Y, 0))
//   decoded  = mapped / max(1 - max(Y_mapped, 0), 1e-4)
//
// (`Y_mapped = Y / (1 + Y)` implies `1 - Y_mapped = 1 / (1 + Y)`, hence the exact inverse.) The GPU
// kernel (`KTaaMathGlsl` / `KTaaComputeBody`) runs these same formulas; the inline copies below are what
// a CPU-only test grades.

/// @brief The YCoCg luma (`0.25 R + 0.5 G + 0.25 B`) used by the Karis compression.
[[nodiscard]] inline float PostProcessTaaKarisLuma(const FVec3& Color) noexcept
{
	return (0.25f * Color.X) + (0.5f * Color.Y) + (0.25f * Color.Z);
}

/// @brief `TaaTonemapKaris`: the reversible Karis compression `C / (1 + max(Y, 0))`.
[[nodiscard]] inline FVec3 PostProcessTaaTonemapKaris(const FVec3& LinearRgb) noexcept
{
	const float Y = (std::max)(PostProcessTaaKarisLuma(LinearRgb), 0.0f);
	const float S = 1.0f / (1.0f + Y);
	return FVec3{ LinearRgb.X * S, LinearRgb.Y * S, LinearRgb.Z * S };
}

/// @brief `TaaUntonemapKaris`: the exact inverse of `PostProcessTaaTonemapKaris`.
[[nodiscard]] inline FVec3 PostProcessTaaUntonemapKaris(const FVec3& Mapped) noexcept
{
	const float Y = (std::max)(PostProcessTaaKarisLuma(Mapped), 0.0f);
	const float S = 1.0f / (std::max)(1.0f - Y, 1.0e-4f);
	return FVec3{ Mapped.X * S, Mapped.Y * S, Mapped.Z * S };
}

/// @brief The Karis per-sample luminance weight `1 / (1 + max(Y, 0))` (the reference's `HdrWeight`).
[[nodiscard]] inline float PostProcessTaaHdrWeight(const FVec3& Color) noexcept
{
	return 1.0f / (1.0f + (std::max)(PostProcessTaaKarisLuma(Color), 0.0f));
}

/// @brief The CPU reference of the GLSL `TaaClipAabb` (UE 5.6 `TemporalAA.usf:644-682`).
///
/// Walks the segment `History -> Current` and stops where it FIRST enters `[BoxMin, BoxMax]`, so the
/// clipped history keeps the hue of the blend direction instead of being pulled to a box corner by a
/// per-channel clamp. A near-zero direction component is replaced by `1e-5` WITH its sign: the GPU
/// kernel cannot divide by zero and the `saturate` must not see inf/NaN.
[[nodiscard]] inline FVec3 PostProcessTaaClipAabb(const FVec3& BoxMin, const FVec3& BoxMax,
	const FVec3& History, const FVec3& Current) noexcept
{
	const FVec3 Direction = Current - History;
	const auto  Guard = [](float Value) -> float
	{
		return std::fabs(Value) < 1.0e-5f ? ((Value < 0.0f) ? -1.0e-5f : 1.0e-5f) : Value;
	};
	const float DirX = Guard(Direction.X);
	const float DirY = Guard(Direction.Y);
	const float DirZ = Guard(Direction.Z);
	const auto  Enter = [](float Min, float Max, float Origin, float DirectionComponent) -> float
	{
		const float TMin = (Min - Origin) / DirectionComponent;
		const float TMax = (Max - Origin) / DirectionComponent;
		return (std::min)(TMin, TMax);
	};
	const float EnterX = Enter(BoxMin.X, BoxMax.X, History.X, DirX);
	const float EnterY = Enter(BoxMin.Y, BoxMax.Y, History.Y, DirY);
	const float EnterZ = Enter(BoxMin.Z, BoxMax.Z, History.Z, DirZ);
	const float ClipBlend = (std::max)((std::max)(EnterX, EnterY), EnterZ);
	const float Blend = std::clamp(ClipBlend, 0.0f, 1.0f);
	return History + (Current - History) * Blend;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2c) TSR: the advanced temporal super-resolution controls (W3.1)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// TSR is a TAA that runs at a LOWER internal resolution and reconstructs the TARGET resolution, and it
// adds the two mechanisms that turn a temporal accumulator into a shipping one:
//
//   - SHADING REJECTION. A pixel whose SHADING changed (a moving specular highlight, a shimmering strand
//     of rain, a texture whose mip popped) while its DEPTH did not is the classic TAA ghost: the depth
//     test says "same surface", so the history is kept, and the bright shading change is averaged over
//     20 frames into a smeared trail. The rejection measures the relative luminance delta between the
//     current frame and the history and collapses the history weight by it -- BUT it is scaled down by
//     the local contrast, because a THIN geometry (a wire, a railing, foliage, a hair card) legitimately
//     has a luma history difference that is 100% of its own luminance, and rejecting it would turn the
//     thin object into a flickering dashed line. That second term is the "thin geometry contrast
//     protection": high local contrast => the rejection is damped to zero.
//
//   - REPROJECTION FIELD SMOOTHING. A velocity buffer is per-pixel and therefore noisy: one bad texel
//     (a depth edge, a disambiguated band, a moving mask) points the history lookup at the wrong place and
//     leaves a visible streak. The field is smoothed over the 3x3 neighbourhood by a MAJORITY VOTE: the
//     neighbours that agree with the centre within `ReprojectionOutlierPixels` denoise it by `Strength`,
//     and when FEWER THAN FIVE agree the centre is the outlier and the field REPLACES it outright -- which
//     is what lets one broken texel be discarded instead of averaged in.
//
// Both are pure deterministic arithmetic, so the CPU reference (`Private/PostProcessMath.h`) and the GPU
// kernel (`PostProcessShaders::KTsrComputeBody`) run the SAME formulas and a test can grade both.

// `KPostProcessTsrMinRenderScale` / `KPostProcessTsrMaxRenderScale` were defined above, next to the
// jitter-period helper that reads them (WAVE 2C), so the two constants have ONE home.

/// @brief TSR's advanced controls (only read when `FPostProcessParams::AntiAliasingType == Tsr`).
///
/// Every default is a shipping value, so a host that only flips `AntiAliasingType` to `Tsr` gets the
/// documented algorithm: 100% render scale (identical to TAA at first), flicker rejection on, the
/// thin-geometry protection window `0.25 .. 0.60`, and a half-strength reprojection-field smoothing.
struct FTsrAdvancedParams
{
	/// @brief Master switch (`false` disables TSR even when the AA mode is `Tsr`).
	bool bEnabled = true;

	// ── Low-resolution internal rendering -> target-resolution reconstruction ─────────────────────
	/// @brief The internal render scale, `0.5 .. 1.0` (clamped; `0.5` = 2x2 target pixels per texel).
	///
	/// The host renders its geometry / lighting at `round(RenderScale * Extent)` and publishes that image
	/// through `FPostProcessFrameDesc::TsrInternalColor`; the TSR resolve reconstructs the FULL extent from
	/// it. The module derives `GetTsrInternalWidth/Height()` from this field, so a host that consults those
	/// two accessors allocates exactly the right internal targets.
	float RenderScale = 1.0f;

	/// @brief Blend between a bilinear fetch (`0`) and the 3x3-tap Catmull-Rom reconstruction (`1`).
	///
	/// A pure bilinear upsample loses the high frequencies below the internal resolution (the image looks
	/// soft); the cubic reconstruction recovers them, and `0.75` is the value that sharpens without ringing
	/// on a specular edge.
	float UpsampleSharpness = 0.75f;

	// ── Shading rejection (flicker detection + thin-geometry contrast protection) ────────────────
	/// @brief `false` keeps the history on a shading change (the pre-W3.1 TAA behaviour).
	bool bEnableShadingRejection = true;
	/// @brief Relative luminance delta that counts as a FLICKER (`0.15` = a 15% swing).
	float FlickerLuminanceThreshold = 0.15f;
	/// @brief Local contrast below which a neighbourhood is FLAT: the rejection applies at full strength.
	float ThinGeometryContrastLow = 0.25f;
	/// @brief Local contrast above which the neighbourhood is THIN: the rejection is fully damped.
	float ThinGeometryContrastHigh = 0.60f;
	/// @brief Scales the computed rejection (`0` = never reject, `1` = the reference formula).
	float AntiFlickerStrength = 1.0f;

	// ── The reprojection field ───────────────────────────────────────────────────────────────────
	/// @brief `false` consumes the velocity buffer exactly as TAA does (no field smoothing).
	bool bSmoothReprojectionField = true;
	/// @brief Blend toward the coherent 3x3 average (`0` = raw, `1` = fully smoothed); see the majority vote.
	float ReprojectionSmoothingStrength = 0.5f;
	/// @brief A neighbour moving further than this (in PIXELS) from the centre is discarded.
	float ReprojectionOutlierPixels = 4.0f;
};

/// @brief The outcome of the shading-rejection test for one pixel (every term is an observable).
struct FTsrShadingRejection
{
	/// @brief `|Lcurrent - Lhistory| / max(Lcurrent, Lhistory)`: the relative shading change.
	float RelativeDelta = 0.0f;
	/// @brief `(Lmax - Lmin) / max(Lmax)` of the neighbourhood: the thin-geometry signature.
	float LocalContrast = 0.0f;
	/// @brief `smoothstep(ThinLow, ThinHigh, LocalContrast)`: `1` = fully protected thin geometry.
	float ThinGeometryProtection = 0.0f;
	/// @brief The final rejection in `[0, 1]`: the history weight is multiplied by `1 - Rejection`.
	float Rejection = 0.0f;

	/// @brief The factor the history weight is multiplied by (`1` = trust the history, `0` = drop it).
	[[nodiscard]] constexpr float HistoryScale() const noexcept
	{
		return 1.0f - Rejection;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2d) Local Exposure / Motion Blur / Diaphragm DOF: the physical lens kernels (W3.1)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These three are the "camera lens" of an HDR game: a bilateral LOCAL EXPOSURE that compresses the local
// contrast of an HDR image so a lit window does not blow out to white while the alley beside it keeps its
// shadow detail; a VELOCITY-RECONSTRUCTED MOTION BLUR that integrates the frame along the motion vector
// over the shutter interval; and a DIAPHRAGM DEPTH OF FIELD whose circle of confusion is the real thin-
// lens formula (`c = A f |S2 - S1| / (S2 (S1 - f))`) rather than an artist curve.
//
// The three are value kernels + GLSL functions: a consumer pass composes them (the plugin's own chain
// never applies them, so a caller that does not ask pays nothing), and every one of them has an exact CPU
// mirror exposed through `IPostProcessService` so the math can be graded with no device.

/// @brief The bilateral local-exposure parameters (UE `PostProcessLocalExposure` in mechanism form).
///
/// The kernel is a bilateral filter over the pixel's log2 luminance: `SpatialSigmaPixels` is the spatial
/// gaussian and `LuminanceSigma` (in STOPS) is the range gaussian, so a bright window does not lift the
/// exposure of the dark alley next to it -- which a plain gaussian blur cannot do.
struct FLocalExposureParams
{
	/// @brief `false` leaves the image untouched (the default: a consumer opts in).
	bool bEnabled = false;
	/// @brief How much of the LOCAL contrast is compressed (`0.5` = half).
	float DetailCompression = 0.5f;
	/// @brief How hard a region brighter than `HighlightPivotLog2` is pulled down (`0` = not at all).
	float HighlightTame = 0.5f;
	/// @brief How hard a region darker than `ShadowPivotLog2` is lifted (`0` = not at all).
	float ShadowLift = 0.5f;
	/// @brief The `log2` luminance above which the highlight taming starts (`0` = 1 nit).
	float HighlightPivotLog2 = 0.0f;
	/// @brief The `log2` luminance below which the shadow lift starts (`-4` = 0.0625 nits).
	float ShadowPivotLog2 = -4.0f;
	/// @brief Spatial gaussian sigma, in pixels (`5` = a 15-px support).
	float SpatialSigmaPixels = 5.0f;
	/// @brief Range gaussian sigma, in STOPS of the log2 luminance (`0.5` = a 0.5-stop tolerance).
	float LuminanceSigma = 0.5f;
	/// @brief The gain floor (`0.25` = no pixel is darkened more than 2 stops by this kernel).
	///
	/// Uploaded to `PostProcess.Lens` in `FPostProcessLensBlock::Gain.x`; the kernel reads it from there.
	float MinGain = 0.25f;
	/// @brief The gain ceiling (`4` = no pixel is lifted more than 2 stops by this kernel).
	///
	/// Uploaded to `PostProcess.Lens` in `FPostProcessLensBlock::Gain.y`; the kernel reads it from there.
	float MaxGain = 4.0f;
};

/// @brief The `PostProcess.Lens` std140 block, field for field (`Private/PostProcessShaders.h`'s `LensBlock`).
///
/// ONE layout for the whole lens pass, so a consumer that fills the block and the compute kernel that reads
/// it cannot disagree about an offset. It is also why the two local-exposure gains are FIELDS here instead
/// of literals in the kernel: `FLocalExposureParams::MinGain` / `MaxGain` are the authored values, this
/// block is how they reach the GPU, and a `0.25 / 4.0` inside the kernel was a second source of truth that
/// silently overrode any project that authored something else.
struct FPostProcessLensBlock
{
	/// @brief This frame's UNJITTERED `inverse(Projection * View)` (depth -> linear view depth).
	FMat4 InvViewProj{};
	/// @brief `x` = local exposure enabled, `y` = detail compression, `z` = highlight tame,
	///        `w` = shadow lift (`FLocalExposureParams`).
	FVec4 LocalExposure{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = highlight pivot, `y` = shadow pivot, `z` = spatial sigma, `w` = luma sigma.
	FVec4 Ranges{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = motion blur enabled, `y` = shutter fraction, `z` = max blur px, `w` = sample count
	///        (`FMotionBlurParams`).
	FVec4 MotionBlur{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = DOF enabled, `y` = focal mm, `z` = f-stop, `w` = focus distance (`FDepthOfFieldParams`).
	FVec4 DepthOfField{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = sensor height mm, `y` = max CoC px, `z` = target resolution height, `w` = spare.
	FVec4 Sensor{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = `FLocalExposureParams::MinGain`, `y` = `FLocalExposureParams::MaxGain`.
	FVec4 Gain{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FPostProcessLensBlock) == PostProcessDetail::KLensBlockBytes,
	"`FPostProcessLensBlock` is `KPostProcessLensBlockBytes` bytes: mat4 (64) + six vec4 (96) == 160, the "
	"std140 rows `Private/Shaders/Blocks/LensBlock.block` declares");
static_assert(offsetof(FPostProcessLensBlock, InvViewProj) == PostProcessDetail::KLensOffset_InvViewProj
		&& offsetof(FPostProcessLensBlock, LocalExposure) == PostProcessDetail::KLensOffset_LocalExposure
		&& offsetof(FPostProcessLensBlock, Ranges) == PostProcessDetail::KLensOffset_Ranges
		&& offsetof(FPostProcessLensBlock, MotionBlur) == PostProcessDetail::KLensOffset_MotionBlur
		&& offsetof(FPostProcessLensBlock, DepthOfField) == PostProcessDetail::KLensOffset_DepthOfField
		&& offsetof(FPostProcessLensBlock, Sensor) == PostProcessDetail::KLensOffset_Sensor
		&& offsetof(FPostProcessLensBlock, Gain) == PostProcessDetail::KLensOffset_Gain,
	"every `LensBlock` row must sit at the generated offset: `uLensGain` is the SEVENTH row (sixth "
	"`vec4`), right after `uLensSensor`, and a swap would feed the authored `MinGain` / `MaxGain` to the "
	"wrong row");

/// @brief The largest sample count a motion-blur kernel may carry (`16` = a 2-px step at 32 px of blur).
inline constexpr std::uint32_t KPostProcessMotionBlurMaxSamples = 16;

/// @brief The velocity-reconstruction motion-blur parameters.
struct FMotionBlurParams
{
	/// @brief `false` leaves the image untouched (the default: a consumer opts in).
	bool bEnabled = false;
	/// @brief The fraction of one frame the shutter is open (`0.5` = a 180-degree shutter).
	float ShutterFraction = 0.5f;
	/// @brief Upper bound on the blur length, in PIXELS (`32` = a quarter of a 128-px frame).
	float MaxBlurPixels = 32.0f;
	/// @brief Taps along the velocity direction (`8`; clamped to `1 .. KPostProcessMotionBlurMaxSamples`).
	std::uint32_t SampleCount = 8;
};

/// @brief A motion-blur reconstruction kernel: where to sample, with what weight, and how far it reaches.
///
/// `OffsetsUv[i]` is ADDED to the pixel's own UV, the weights sum to exactly `1`, and the tap positions are
/// SYMMETRIC about zero (`t_i = (i + 0.5) / N - 0.5`), which is what makes the kernel reproduce a linear
/// gradient exactly -- the property the acceptance suite grades.
struct FMotionBlurKernel
{
	FVec2 OffsetsUv[KPostProcessMotionBlurMaxSamples]{};
	float Weights[KPostProcessMotionBlurMaxSamples]{};
	/// @brief How many of the arrays' entries are live (`>= 1`).
	std::uint32_t SampleCount = 1;
	/// @brief The blur length actually used, in pixels (after the `MaxBlurPixels` clamp).
	float BlurLengthPixels = 0.0f;
	/// @brief The (clamped) direction in UV units (`0, 0` when the pixel is static).
	FVec2 DirectionUv{ 0.0f, 0.0f };
	/// @brief `true` when the pixel does not move: the kernel is a single centred tap.
	bool bStatic = true;
};

/// @brief The physical-aperture depth-of-field parameters (a real thin lens, not an artist curve).
struct FDepthOfFieldParams
{
	/// @brief `false` leaves the image untouched (the default: a consumer opts in).
	bool bEnabled = false;
	/// @brief Focal length in millimetres (`50` = a normal prime).
	float FocalLengthMm = 50.0f;
	/// @brief The aperture's f-number (`1.8` = wide open, `16` = deep focus).
	float FStop = 1.8f;
	/// @brief The focus distance in METRES (`5` = the subject plane).
	float FocusDistanceMeters = 5.0f;
	/// @brief The sensor height in millimetres (`24` = a full-frame 36x24 sensor).
	float SensorHeightMm = 24.0f;
	/// @brief The CoC is clamped to this many PIXELS (`24` = a fourth of a 96-px tall frame).
	float MaxCoCPixels = 24.0f;
	/// @brief The acceptable CoC, in PIXELS, that defines the hyperfocal distance (`2`).
	float AcceptableCoCPixels = 2.0f;
};

/// @brief The AP1 ColorCorrect block of the ACES 32^3 LUT bake (`FPostProcessParams::ColorGrading`).
struct FPostProcessColorGradingParams
{
	/// @brief `rgb` = per-channel saturation, `w` = global multiplier (`(1,1,1,1)` = neutral).
	FVec4 Saturation{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `rgb` = per-channel contrast around 0.18, `w` = global multiplier.
	FVec4 Contrast{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `rgb` = per-channel gamma, `w` = global multiplier.
	FVec4 Gamma{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `rgb` = per-channel gain, `w` = global multiplier.
	FVec4 Gain{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `rgb` = per-channel offset, `w` = global additive offset.
	FVec4 Offset{ 0.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief The full post-processing parameter block (every field is a real control, never a placeholder).
struct FPostProcessParams
{
	// ── Bloom (Jimenez 2014) ─────────────────────────────────────────────────────────────────────
	/// @brief Enables the Bloom pyramid (a disabled chain still binds the 1x1 black fallback).
	bool bEnableBloom = true;
	/// @brief The soft-knee threshold (`1.0` = only HDR pixels above display white bloom).
	float BloomThreshold = 1.0f;
	/// @brief Width of the smooth transition below the threshold (`0` = a hard cut, which bands).
	float BloomKnee = 0.5f;
	/// @brief Additive weight of the pyramid in the composite (`0.05` = a subtle halo).
	float BloomIntensity = 0.05f;
	/// @brief Multiplier on the 9-tap tent filter's tap spacing (`1` = one texel per level).
	float BloomRadius = 1.0f;
	/// @brief Per-level progressive-upsample weights, `[0]` widest .. `[4]` unused base.
	float BloomMipWeights[KBloomMipCount] = { 0.80f, 0.80f, 0.80f, 0.80f, 1.0f };

	// ── Auto exposure (64-bin log luminance histogram) ───────────────────────────────────────────
	/// @brief `false` locks the exposure to `ManualEV100` (used by exact colour-regression asserts).
	bool bAutoExposure = true;
	/// @brief Middle grey the auto exposure targets: `exposure = KeyValue / averageLuminance`.
	float KeyValue = 0.18f;
	/// @brief Fraction of the DARKEST pixels discarded before averaging (`0.10` = 10%).
	float LowPercent = 0.10f;
	/// @brief Fraction of the BRIGHTEST pixels kept out of the average (`0.95` = the top 5% is cut).
	float HighPercent = 0.95f;
	/// @brief `log2` luminance of histogram bin 0 (`-12` = 0.00024 nits).
	float MinLogLuminance = -12.0f;
	/// @brief `log2` luminance of the last histogram bin (`16` = 65536 nits).
	float MaxLogLuminance = 16.0f;
	/// @brief Eye-adaptation rate when the scene gets DARKER (exposure rises), in e-folds / second.
	float AdaptSpeedUp = 3.0f;
	/// @brief Eye-adaptation rate when the scene gets BRIGHTER (exposure falls), in e-folds / second.
	float AdaptSpeedDown = 1.5f;
	/// @brief The locked EV100 used when `bAutoExposure == false` (`0` => exposure 1.0).
	float ManualEV100 = 0.0f;
	/// @brief Manual exposure compensation multiplier applied in BOTH modes (`1.0` = neutral).
	float ExposureCompensation = 1.0f;

	// ── Tone mapping ─────────────────────────────────────────────────────────────────────────────
	/// @brief The curve (`AgX` is the fantasy default).
	EToneMapperType ToneMapper = EToneMapperType::AgX;
	/// @brief Extended-Reinhard white point (`4.0` = 4x middle grey clips).
	float WhitePoint = 4.0f;

	// ── Fantasy colour grading ───────────────────────────────────────────────────────────────────
	/// @brief Display-space contrast around middle grey (`1.0` = neutral).
	float Contrast = 1.0f;
	/// @brief Display-space saturation (`1.0` = neutral, `0` = greyscale).
	float Saturation = 1.0f;
	/// @brief White-balance colour temperature in Kelvin (`6500` = neutral D65).
	float WhiteBalanceKelvin = 6500.0f;
	/// @brief White-balance tint (`>0` = magenta, `<0` = green; `0` = neutral).
	float WhiteBalanceTint = 0.0f;
	/// @brief ASC-CDL style lift, applied AFTER the tone curve (`0` = neutral).
	FVec3 Lift{ 0.0f, 0.0f, 0.0f };
	/// @brief Per-channel gamma (`1` = neutral, `>1` = brighter mid-tones).
	FVec3 Gamma{ 1.0f, 1.0f, 1.0f };
	/// @brief Per-channel gain (`1` = neutral).
	FVec3 Gain{ 1.0f, 1.0f, 1.0f };
	/// @brief Radial vignette strength (`0` = off, `1` = the corners go black).
	float VignetteIntensity = 0.0f;
	/// @brief Normalized radius where the vignette starts (`0.6` = the outer 40% darkens).
	float VignetteStart = 0.6f;

	// ── Finishing ────────────────────────────────────────────────────────────────────────────────
	/// @brief IGN triangular dither amplitude in 1/255 units (`1.0` = +/- half an LSB).
	float DitherStrength = 1.0f;
	/// @brief Enables the FXAA 3.11 Quality pass.
	bool bEnableFxaa = true;
	/// @brief FXAA sub-pixel term scale (`0.75` = Lottes' quality preset).
	float FxaaSubpixel = 0.75f;
	/// @brief FXAA relative edge threshold (`0.166` = 1/6, the quality preset).
	float FxaaEdgeThreshold = 0.166f;
	/// @brief FXAA absolute edge threshold (a luma range below this is never touched).
	float FxaaEdgeThresholdMin = 0.0833f;

	// ── Anti-aliasing mode + the TAA history (W1B.3, APPENDED) ──────────────────────────────────────
	//
	// APPENDED at the end of the block on purpose: every pre-existing aggregate initialiser and every
	// already-compiled consumer keeps its field order and its defaults, and `Fxaa` is what
	// `bEnableFxaa == true` always meant -- so a pipeline that never touches these two fields produces
	// exactly the image it produced before TAA existed.
	/// @brief Which anti-aliaser runs (`Fxaa` = the historical behaviour).
	EAntiAliasingType AntiAliasingType = EAntiAliasingType::Fxaa;
	/// @brief The temporal-anti-aliasing history / rejection parameters (only read when `Taa` is active).
	FTaaParams Taa{};

	// ── The W3.1 append (TSR + the lens kernels) ─────────────────────────────────────────────────────
	//
	// APPENDED at the very end of the block for exactly the reason the W1B.3 pair was: every pre-existing
	// aggregate initialiser and every already-compiled consumer keeps its field order and its defaults, so
	// a caller that never touches these four fields produces the image it always produced.
	/// @brief TSR's advanced controls (only read when `AntiAliasingType == Tsr`).
	FTsrAdvancedParams Tsr{};
	/// @brief The bilateral local-exposure kernel (`bEnabled == false` by default: opt in).
	FLocalExposureParams LocalExposure{};
	/// @brief The velocity-reconstruction motion-blur kernel (`bEnabled == false` by default: opt in).
	FMotionBlurParams MotionBlur{};
	/// @brief The physical-aperture depth-of-field kernel (`bEnabled == false` by default: opt in).
	FDepthOfFieldParams DepthOfField{};

	// ── The Gap #3 append: the AUTO-EXPOSURE EV100 WINDOW ─────────────────────────────────────────
	//
	// APPENDED at the very end for the reason the three blocks above were: a caller that never touches
	// these two fields keeps the exact parameter order, the exact defaults and the exact image it had.
	//
	// Both are in the SAME EV100 stop the manual path already uses (`ManualEV100`, `exposure = 2^-EV100`),
	// so "the automatic path is the manual path with the exponent measured instead of authored" stays
	// literally true. The window is the physical range an eye can adapt inside; without it, `KeyValue /
	// Luma` has no floor and a lamp-lit wall averages to ~0 luminance, asking for a `1000x` exposure
	// that turns histogram noise into a white screen.

	/// @brief Brightest exposure the histogram may reach (`-4` => `2^4 = 16x`).
	float MinEV100 = -4.0f;
	/// @brief Darkest exposure the histogram may reach (`12` => `2^-12`).
	float MaxEV100 = 12.0f;

	// ── W2B.4d: the UE 5.6 FILM CURVE (`TonemapCommon.ush` `FilmToneMap`) ───────────────────────────
	//
	// APPENDED at the very end for the reason every block above was: a caller that never touches
	// `bEnableFilmCurve` keeps the exact parameter order, the exact defaults and the exact image.
	//
	// WHAT IT IS: the toe / shoulder / black-clip / white-clip segments of UE's own `FilmToneMap`. In UE
	// the tone mapping is TWO stacked stages -- the ACES RRT core (`ACESInputMat` -> glow / red modifier ->
	// `AP1_2_AP0`), and then these five numbers, which reshape the resulting `log10` curve: a soft toe
	// below the `0.18` middle-grey match point, a straight segment through it, and a shoulder that
	// asymptotes at `1 + FilmWhiteClip` instead of clipping. That is why a UE frame keeps a black point
	// that FALLS to zero smoothly instead of the hard clip a per-channel curve produces.
	//
	// WHAT IT IS NOT: a second full tone mapper, and NOT a stage stacked on top of this engine's
	// `PostProcessToneMap` (`AgX` / `ACESFitted` / `ReinhardExtended`). `KPostProcessGlsl`'s
	// `PostProcessResolve` picks exactly ONE of the two: with `bEnableFilmCurve` armed (its arm flag is
	// `uPostFilmExtra.y`) the resolve calls `PostProcessFilmCurve` and SKIPS `PostProcessToneMap`, which
	// is the same mutual exclusivity UE's `TonemapCommon.ush` has between its RRT core and the film
	// segments. The resolved `0.18 -> 0.18` calibration point is shared by both paths, so switching the
	// arm flag does not shift middle grey.
	//
	// THE DEFAULTS ARE UE 5.6's OWN. `bEnableFilmCurve == false` (the default) applies NO film curve at all,
	// so every pre-existing caller, every regression suite and every capture keeps its bytes.
	/// @brief `true` applies the UE film toe / shoulder segments on top of the tone mapper.
	bool bEnableFilmCurve = false;
	/// @brief The straight segment's slope (`0.88` = UE's default).
	float FilmSlope = 0.88f;
	/// @brief The toe's strength (`0.55` = UE's default; `> 0.8` puts middle grey on the straight segment).
	float FilmToe = 0.55f;
	/// @brief The shoulder's strength (`0.26` = UE's default).
	float FilmShoulder = 0.26f;
	/// @brief The black point's clip (`0.0` = UE's default: the toe reaches zero, it never clips).
	float FilmBlackClip = 0.0f;
	/// @brief The white point's clip (`0.04` = UE's default: the shoulder asymptotes just above 1).
	float FilmWhiteClip = 0.04f;

	// ── WAVE 2C: the UE 5.6 physical Bloom / exact histogram exposure / ACES 32^3 LUT path ───────────
	//
	// APPENDED at the very end (after `FilmWhiteClip`) for exactly the reason every earlier block was:
	// every pre-existing aggregate initialiser and every already-compiled consumer keeps its field order,
	// and every new switch DEFAULTS OFF. A host that never sets these produces the same image it always
	// had, byte for byte.

	/// @brief Arms the energy-conserving physical Bloom (`false` = the legacy additive pyramid).
	bool bEnablePhysicalBloom = false;
	/// @brief Scatter in the progressive tent upsample: `0` = fine level only, `1` = coarse level only.
	///
	/// The new upsample returns `mix(Fine, Coarse, Scatter)` -- a CONVEX combination, so every level keeps
	/// its energy. The legacy `Fine + Coarse * weight` is the additive chain that doubles the energy at
	/// every step and is why `BloomIntensity` used to have to be a tiny number.
	float BloomScatter = 0.65f;
	/// @brief Threshold the Bloom in the EYE-ADAPTED domain (`Luminance(scene) * Exposure`).
	///
	/// Only read when `bEnablePhysicalBloom` is set. `true` is UE 5.6 `PostProcessBloom.usf:58-66`: the
	/// threshold is compared after exposure, the returned colour stays in scene-radiance scale (the
	/// tone-map applies the exposure exactly once).
	bool bBloomExposureThreshold = true;

	/// @brief Arms the UE 5.6 64-bin two-bucket histogram + exact eye adaptation (`false` = legacy path).
	bool bUseUeEyeAdaptation = false;
	/// @brief The stop distance at which the eye adaptation switches from exponential to linear (`1.5`).
	float EyeAdaptationStartDistance = 1.5f;
	/// @brief Weight applied to histogram bucket 0 (`0` = black pixels do not influence the meter).
	float BlackHistogramBucketInfluence = 0.0f;

	/// @brief Arms the ACES Filmic + 32^3 3D LUT color-grading path (`false` = legacy tone map).
	bool bUseAcesColorGradingLut = false;
	/// @brief UE `BlueCorrection`: blue correction applied before the film curve and undone after it.
	float BlueCorrection = 0.6f;
	/// @brief UE `ExpandGamut`: how far saturated colours are expanded toward the wide gamut.
	float ExpandGamut = 1.0f;
	/// @brief UE `ToneCurveAmount`: `0` skips the film curve, `1` applies it fully.
	float ToneCurveAmount = 1.0f;
	/// @brief The ColorCorrect block the CombineLUT bake reads.
	FPostProcessColorGradingParams ColorGrading{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2e) The PostProcessVolume spatial blender (W3.1): explicit data + explicit evaluation
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A game changes its look by WALKING THROUGH it: an interior is warm and dark, the courtyard outside is
// cold and bright, the water is blue-green, the cave is crushed and monochrome. The mechanism here is
// deliberately NOT a global "current params" mutable that a tick order decides: a volume is DATA (an AABB,
// a priority, a weight, an override mask and a parameter block) and `EvaluatePostProcessVolumes` is a PURE
// function of `(camera position, volumes, base parameters)`. Two evaluations of the same input are
// bit-identical, the blend order is a documented rule (ascending priority, ties in array order), and a
// caller can therefore assert an exact image at any camera position.

/// @brief The parameter GROUPS a volume may override (a bit mask: `OverrideMask`).
///
/// A group is the unit of blending: a volume that overrides only `Exposure` cannot accidentally reset the
/// caller's Bloom, which is what makes "this room is 2 stops darker" a one-line volume instead of a copy of
/// the whole parameter block.
enum class EPostProcessOverrideType : std::uint32_t
{
	None         = 0u,
	Bloom        = 1u << 0u,  ///< `bEnableBloom`, threshold / knee / intensity / radius / mip weights
	Exposure     = 1u << 1u,  ///< auto / key value / percentiles / log window / speeds / EV100 / EV comp
	ToneCurve    = 1u << 2u,  ///< `ToneMapper`, `WhitePoint`
	ColorGrading = 1u << 3u,  ///< contrast, saturation, white balance, lift / gamma / gain
	Vignette     = 1u << 4u,  ///< `VignetteIntensity`, `VignetteStart`
	AntiAliasing = 1u << 5u,  ///< AA mode, the TAA block, the dither and the FXAA knobs
	Tsr          = 1u << 6u,  ///< `FTsrAdvancedParams`
	LocalExposure = 1u << 7u, ///< `FLocalExposureParams`
	MotionBlur   = 1u << 8u,  ///< `FMotionBlurParams`
	DepthOfField = 1u << 9u,  ///< `FDepthOfFieldParams`
	All          = (1u << 10u) - 1u,
};

/// @brief `ToMask(EPostProcessOverrideType::Bloom | ...)` support for the flag pairs.
[[nodiscard]] constexpr std::uint32_t operator|(EPostProcessOverrideType Left,
	EPostProcessOverrideType Right) noexcept
{
	return static_cast<std::uint32_t>(Left) | static_cast<std::uint32_t>(Right);
}

[[nodiscard]] constexpr std::uint32_t operator|(std::uint32_t Left,
	EPostProcessOverrideType Right) noexcept
{
	return Left | static_cast<std::uint32_t>(Right);
}

/// @brief The mask of one group (`ToMask(EPostProcessOverrideType::Tsr)` == `1u << 6`).
[[nodiscard]] constexpr std::uint32_t ToMask(EPostProcessOverrideType Bit) noexcept
{
	return static_cast<std::uint32_t>(Bit);
}

/// @brief `true` when `Mask` carries `Bit`.
[[nodiscard]] constexpr bool HasOverride(std::uint32_t Mask, EPostProcessOverrideType Bit) noexcept
{
	return (Mask & static_cast<std::uint32_t>(Bit)) != 0u;
}

/// @brief How many candidate volumes one evaluation considers (`64`; the rest are ignored).
inline constexpr std::uint32_t KPostProcessMaxVolumes = 64;

/// @brief One post-process volume: an AABB, a falloff, a priority and the parameter groups it overrides.
struct FPostProcessVolumeDesc
{
	/// @brief `false` excludes the volume without removing it from the list.
	bool bEnabled = true;

	/// @brief The AABB's minimum corner, in WORLD metres.
	FVec3 BoundsMin{ -1000.0f, -1000.0f, -1000.0f };
	/// @brief The AABB's maximum corner, in WORLD metres (`BoundsMin > BoundsMax` is normalized pair-wise).
	FVec3 BoundsMax{ 1000.0f, 1000.0f, 1000.0f };

	/// @brief The distance OUTSIDE the AABB over which the weight falls LINEARLY to zero, in metres.
	///
	/// `0` makes the volume a hard inside/outside switch, which is what a test asserts against; a game uses
	/// `50..500` so the interior look fades in as the player walks through the door.
	float BlendRadius = 100.0f;

	/// @brief Higher wins: the blend walks the candidates in ASCENDING priority order.
	std::int32_t Priority = 0;

	/// @brief The volume's own weight in `[0, 1]` (multiplied by the distance falloff).
	float Weight = 1.0f;

	/// @brief Which parameter groups this volume overrides (`ToMask(All)` by default).
	std::uint32_t OverrideMask = ToMask(EPostProcessOverrideType::All);

	/// @brief The parameters this volume contributes (only the masked groups are read).
	FPostProcessParams Overrides{};
};

/// @brief What `EvaluatePostProcessVolumes` produced, plus the observables a test / a debug overlay reads.
struct FPostProcessVolumeBlendResult
{
	/// @brief The blended parameter block (the base parameters when no volume applied).
	FPostProcessParams Params{};
	/// @brief How many volumes actually contributed (`0` = the base parameters came through untouched).
	std::uint32_t AppliedVolumes = 0;
	/// @brief The union of the applied volumes' `OverrideMask`s.
	std::uint32_t EffectiveMask = 0;
	/// @brief The saturating accumulation of the applied weights (`1` = the top volume fully won).
	float TotalWeight = 0.0f;
	/// @brief The smallest AABB distance among the applied volumes (metres; `0` = the camera is inside).
	float NearestDistance = 0.0f;
};

/// @brief The Euclidean distance from `Point` to the AABB (`0` when the point is inside it).
[[nodiscard]] inline float PostProcessDistanceToAabb(const FVec3& Point, const FVec3& BoundsMin,
	const FVec3& BoundsMax) noexcept
{
	const FVec3 Low{ (std::min)(BoundsMin.X, BoundsMax.X), (std::min)(BoundsMin.Y, BoundsMax.Y),
		(std::min)(BoundsMin.Z, BoundsMax.Z) };
	const FVec3 High{ (std::max)(BoundsMin.X, BoundsMax.X), (std::max)(BoundsMin.Y, BoundsMax.Y),
		(std::max)(BoundsMin.Z, BoundsMax.Z) };
	const FVec3 Closest{ (std::max)(Low.X, (std::min)(Point.X, High.X)),
		(std::max)(Low.Y, (std::min)(Point.Y, High.Y)),
		(std::max)(Low.Z, (std::min)(Point.Z, High.Z)) };
	return (Point - Closest).Length();
}

/// @brief The LINEAR distance falloff: `1` inside the AABB, `0` beyond `BlendRadius` outside it.
[[nodiscard]] inline float PostProcessVolumeDistanceWeight(float Distance, float BlendRadius) noexcept
{
	if (!(BlendRadius > 1.0e-4f))
	{
		return (Distance <= 0.0f) ? 1.0f : 0.0f;
	}
	const float Normalized = (std::max)(Distance, 0.0f) / BlendRadius;
	return 1.0f - (std::min)(Normalized, 1.0f);
}

/// @brief One scalar's contribution to a blend (`Base + (Override - Base) * Alpha`).
[[nodiscard]] inline float PostProcessBlendValue(float Base, float Override, float Alpha) noexcept
{
	return Base + ((Override - Base) * Alpha);
}

/// @brief One `bool`'s contribution: a flag cannot be interpolated, so it crosses over at 50%.
[[nodiscard]] inline bool PostProcessBlendFlag(bool Base, bool Override, float Alpha) noexcept
{
	return (Alpha >= 0.5f) ? Override : Base;
}

/// @brief One `FVec3`'s contribution.
[[nodiscard]] inline FVec3 PostProcessBlendVector(const FVec3& Base, const FVec3& Override,
	float Alpha) noexcept
{
	return FVec3{ PostProcessBlendValue(Base.X, Override.X, Alpha),
		PostProcessBlendValue(Base.Y, Override.Y, Alpha),
		PostProcessBlendValue(Base.Z, Override.Z, Alpha) };
}

/// @brief Blends exactly the GROUPS `Mask` names from `Override` into `Accumulated` by `Alpha`.
///
/// This is the whole "which fields does a volume own" rule, spelled out once so no two groups can drift:
///   - scalars and vectors LERP;
///   - `bool`s and enums CROSS OVER at `Alpha >= 0.5` (a flag has no midpoint);
///   - `FTaaParams::bResetHistory` is deliberately NEVER blended -- a volume must not be able to force a
///     temporal history reset just because the camera entered it.
inline void PostProcessBlendParamsByMask(FPostProcessParams& Accumulated,
	const FPostProcessParams& Override, std::uint32_t Mask, float Alpha) noexcept
{
	const float T = (std::max)(0.0f, (std::min)(Alpha, 1.0f));

	if (HasOverride(Mask, EPostProcessOverrideType::Bloom))
	{
		Accumulated.bEnableBloom = PostProcessBlendFlag(Accumulated.bEnableBloom,
			Override.bEnableBloom, T);
		Accumulated.BloomThreshold = PostProcessBlendValue(Accumulated.BloomThreshold,
			Override.BloomThreshold, T);
		Accumulated.BloomKnee = PostProcessBlendValue(Accumulated.BloomKnee, Override.BloomKnee, T);
		Accumulated.BloomIntensity = PostProcessBlendValue(Accumulated.BloomIntensity,
			Override.BloomIntensity, T);
		Accumulated.BloomRadius = PostProcessBlendValue(Accumulated.BloomRadius, Override.BloomRadius, T);
		for (std::uint32_t Mip = 0; Mip < KBloomMipCount; ++Mip)
		{
			Accumulated.BloomMipWeights[Mip] = PostProcessBlendValue(Accumulated.BloomMipWeights[Mip],
				Override.BloomMipWeights[Mip], T);
		}
	}

	if (HasOverride(Mask, EPostProcessOverrideType::Exposure))
	{
		Accumulated.bAutoExposure = PostProcessBlendFlag(Accumulated.bAutoExposure,
			Override.bAutoExposure, T);
		Accumulated.KeyValue = PostProcessBlendValue(Accumulated.KeyValue, Override.KeyValue, T);
		Accumulated.LowPercent = PostProcessBlendValue(Accumulated.LowPercent, Override.LowPercent, T);
		Accumulated.HighPercent = PostProcessBlendValue(Accumulated.HighPercent, Override.HighPercent, T);
		Accumulated.MinLogLuminance = PostProcessBlendValue(Accumulated.MinLogLuminance,
			Override.MinLogLuminance, T);
		Accumulated.MaxLogLuminance = PostProcessBlendValue(Accumulated.MaxLogLuminance,
			Override.MaxLogLuminance, T);
		Accumulated.AdaptSpeedUp = PostProcessBlendValue(Accumulated.AdaptSpeedUp,
			Override.AdaptSpeedUp, T);
		Accumulated.AdaptSpeedDown = PostProcessBlendValue(Accumulated.AdaptSpeedDown,
			Override.AdaptSpeedDown, T);
		Accumulated.ManualEV100 = PostProcessBlendValue(Accumulated.ManualEV100, Override.ManualEV100, T);
		Accumulated.ExposureCompensation = PostProcessBlendValue(Accumulated.ExposureCompensation,
			Override.ExposureCompensation, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::ToneCurve))
	{
		if (T >= 0.5f)
		{
			Accumulated.ToneMapper = Override.ToneMapper;
		}
		Accumulated.WhitePoint = PostProcessBlendValue(Accumulated.WhitePoint, Override.WhitePoint, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::ColorGrading))
	{
		Accumulated.Contrast = PostProcessBlendValue(Accumulated.Contrast, Override.Contrast, T);
		Accumulated.Saturation = PostProcessBlendValue(Accumulated.Saturation, Override.Saturation, T);
		Accumulated.WhiteBalanceKelvin = PostProcessBlendValue(Accumulated.WhiteBalanceKelvin,
			Override.WhiteBalanceKelvin, T);
		Accumulated.WhiteBalanceTint = PostProcessBlendValue(Accumulated.WhiteBalanceTint,
			Override.WhiteBalanceTint, T);
		Accumulated.Lift = PostProcessBlendVector(Accumulated.Lift, Override.Lift, T);
		Accumulated.Gamma = PostProcessBlendVector(Accumulated.Gamma, Override.Gamma, T);
		Accumulated.Gain = PostProcessBlendVector(Accumulated.Gain, Override.Gain, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::Vignette))
	{
		Accumulated.VignetteIntensity = PostProcessBlendValue(Accumulated.VignetteIntensity,
			Override.VignetteIntensity, T);
		Accumulated.VignetteStart = PostProcessBlendValue(Accumulated.VignetteStart,
			Override.VignetteStart, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::AntiAliasing))
	{
		if (T >= 0.5f)
		{
			Accumulated.AntiAliasingType = Override.AntiAliasingType;
		}
		Accumulated.Taa.bEnabled = PostProcessBlendFlag(Accumulated.Taa.bEnabled, Override.Taa.bEnabled, T);
		Accumulated.Taa.HistoryWeightMin = PostProcessBlendValue(Accumulated.Taa.HistoryWeightMin,
			Override.Taa.HistoryWeightMin, T);
		Accumulated.Taa.HistoryWeightMax = PostProcessBlendValue(Accumulated.Taa.HistoryWeightMax,
			Override.Taa.HistoryWeightMax, T);
		Accumulated.Taa.VarianceGamma = PostProcessBlendValue(Accumulated.Taa.VarianceGamma,
			Override.Taa.VarianceGamma, T);
		Accumulated.Taa.VelocityRejectionScale = PostProcessBlendValue(
			Accumulated.Taa.VelocityRejectionScale, Override.Taa.VelocityRejectionScale, T);
		Accumulated.Taa.DisocclusionDepthThreshold = PostProcessBlendValue(
			Accumulated.Taa.DisocclusionDepthThreshold, Override.Taa.DisocclusionDepthThreshold, T);
		Accumulated.DitherStrength = PostProcessBlendValue(Accumulated.DitherStrength,
			Override.DitherStrength, T);
		Accumulated.bEnableFxaa = PostProcessBlendFlag(Accumulated.bEnableFxaa, Override.bEnableFxaa, T);
		Accumulated.FxaaSubpixel = PostProcessBlendValue(Accumulated.FxaaSubpixel,
			Override.FxaaSubpixel, T);
		Accumulated.FxaaEdgeThreshold = PostProcessBlendValue(Accumulated.FxaaEdgeThreshold,
			Override.FxaaEdgeThreshold, T);
		Accumulated.FxaaEdgeThresholdMin = PostProcessBlendValue(Accumulated.FxaaEdgeThresholdMin,
			Override.FxaaEdgeThresholdMin, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::Tsr))
	{
		Accumulated.Tsr.bEnabled = PostProcessBlendFlag(Accumulated.Tsr.bEnabled,
			Override.Tsr.bEnabled, T);
		Accumulated.Tsr.RenderScale = PostProcessBlendValue(Accumulated.Tsr.RenderScale,
			Override.Tsr.RenderScale, T);
		Accumulated.Tsr.UpsampleSharpness = PostProcessBlendValue(Accumulated.Tsr.UpsampleSharpness,
			Override.Tsr.UpsampleSharpness, T);
		Accumulated.Tsr.bEnableShadingRejection = PostProcessBlendFlag(
			Accumulated.Tsr.bEnableShadingRejection, Override.Tsr.bEnableShadingRejection, T);
		Accumulated.Tsr.FlickerLuminanceThreshold = PostProcessBlendValue(
			Accumulated.Tsr.FlickerLuminanceThreshold, Override.Tsr.FlickerLuminanceThreshold, T);
		Accumulated.Tsr.ThinGeometryContrastLow = PostProcessBlendValue(
			Accumulated.Tsr.ThinGeometryContrastLow, Override.Tsr.ThinGeometryContrastLow, T);
		Accumulated.Tsr.ThinGeometryContrastHigh = PostProcessBlendValue(
			Accumulated.Tsr.ThinGeometryContrastHigh, Override.Tsr.ThinGeometryContrastHigh, T);
		Accumulated.Tsr.AntiFlickerStrength = PostProcessBlendValue(Accumulated.Tsr.AntiFlickerStrength,
			Override.Tsr.AntiFlickerStrength, T);
		Accumulated.Tsr.bSmoothReprojectionField = PostProcessBlendFlag(
			Accumulated.Tsr.bSmoothReprojectionField, Override.Tsr.bSmoothReprojectionField, T);
		Accumulated.Tsr.ReprojectionSmoothingStrength = PostProcessBlendValue(
			Accumulated.Tsr.ReprojectionSmoothingStrength, Override.Tsr.ReprojectionSmoothingStrength, T);
		Accumulated.Tsr.ReprojectionOutlierPixels = PostProcessBlendValue(
			Accumulated.Tsr.ReprojectionOutlierPixels, Override.Tsr.ReprojectionOutlierPixels, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::LocalExposure))
	{
		Accumulated.LocalExposure.bEnabled = PostProcessBlendFlag(Accumulated.LocalExposure.bEnabled,
			Override.LocalExposure.bEnabled, T);
		Accumulated.LocalExposure.DetailCompression = PostProcessBlendValue(
			Accumulated.LocalExposure.DetailCompression, Override.LocalExposure.DetailCompression, T);
		Accumulated.LocalExposure.HighlightTame = PostProcessBlendValue(
			Accumulated.LocalExposure.HighlightTame, Override.LocalExposure.HighlightTame, T);
		Accumulated.LocalExposure.ShadowLift = PostProcessBlendValue(Accumulated.LocalExposure.ShadowLift,
			Override.LocalExposure.ShadowLift, T);
		Accumulated.LocalExposure.HighlightPivotLog2 = PostProcessBlendValue(
			Accumulated.LocalExposure.HighlightPivotLog2, Override.LocalExposure.HighlightPivotLog2, T);
		Accumulated.LocalExposure.ShadowPivotLog2 = PostProcessBlendValue(
			Accumulated.LocalExposure.ShadowPivotLog2, Override.LocalExposure.ShadowPivotLog2, T);
		Accumulated.LocalExposure.SpatialSigmaPixels = PostProcessBlendValue(
			Accumulated.LocalExposure.SpatialSigmaPixels, Override.LocalExposure.SpatialSigmaPixels, T);
		Accumulated.LocalExposure.LuminanceSigma = PostProcessBlendValue(
			Accumulated.LocalExposure.LuminanceSigma, Override.LocalExposure.LuminanceSigma, T);
		Accumulated.LocalExposure.MinGain = PostProcessBlendValue(Accumulated.LocalExposure.MinGain,
			Override.LocalExposure.MinGain, T);
		Accumulated.LocalExposure.MaxGain = PostProcessBlendValue(Accumulated.LocalExposure.MaxGain,
			Override.LocalExposure.MaxGain, T);
	}

	if (HasOverride(Mask, EPostProcessOverrideType::MotionBlur))
	{
		Accumulated.MotionBlur.bEnabled = PostProcessBlendFlag(Accumulated.MotionBlur.bEnabled,
			Override.MotionBlur.bEnabled, T);
		Accumulated.MotionBlur.ShutterFraction = PostProcessBlendValue(
			Accumulated.MotionBlur.ShutterFraction, Override.MotionBlur.ShutterFraction, T);
		Accumulated.MotionBlur.MaxBlurPixels = PostProcessBlendValue(Accumulated.MotionBlur.MaxBlurPixels,
			Override.MotionBlur.MaxBlurPixels, T);
		if (T >= 0.5f)
		{
			Accumulated.MotionBlur.SampleCount = Override.MotionBlur.SampleCount;
		}
	}

	if (HasOverride(Mask, EPostProcessOverrideType::DepthOfField))
	{
		Accumulated.DepthOfField.bEnabled = PostProcessBlendFlag(Accumulated.DepthOfField.bEnabled,
			Override.DepthOfField.bEnabled, T);
		Accumulated.DepthOfField.FocalLengthMm = PostProcessBlendValue(
			Accumulated.DepthOfField.FocalLengthMm, Override.DepthOfField.FocalLengthMm, T);
		Accumulated.DepthOfField.FStop = PostProcessBlendValue(Accumulated.DepthOfField.FStop,
			Override.DepthOfField.FStop, T);
		Accumulated.DepthOfField.FocusDistanceMeters = PostProcessBlendValue(
			Accumulated.DepthOfField.FocusDistanceMeters, Override.DepthOfField.FocusDistanceMeters, T);
		Accumulated.DepthOfField.SensorHeightMm = PostProcessBlendValue(
			Accumulated.DepthOfField.SensorHeightMm, Override.DepthOfField.SensorHeightMm, T);
		Accumulated.DepthOfField.MaxCoCPixels = PostProcessBlendValue(
			Accumulated.DepthOfField.MaxCoCPixels, Override.DepthOfField.MaxCoCPixels, T);
		Accumulated.DepthOfField.AcceptableCoCPixels = PostProcessBlendValue(
			Accumulated.DepthOfField.AcceptableCoCPixels, Override.DepthOfField.AcceptableCoCPixels, T);
	}
}

/// @brief THE spatial blend: `BaseParams` + every enabled volume that reaches `CameraPos`.
///
/// The rule, in exactly this order (which is what makes two runs identical):
///   1. a volume's distance weight is `1` inside its AABB and falls LINEARLY to `0` at `BlendRadius`
///      metres outside it; the applied weight is `Weight * distanceWeight`;
///   2. the candidates are walked in ASCENDING `Priority` order, and equal priorities keep their ARRAY
///      order (a stable insertion sort, so no `<algorithm>` implementation detail can reorder them);
///   3. each candidate LERPs its masked groups into the accumulated block by its weight, so a later
///      (higher-priority) volume paints over an earlier one and a partially-weighted volume fades in.
///
/// @param CameraPos  The camera's world position (the only input that decides which volumes apply).
/// @param Volumes    The candidates (at most `KPostProcessMaxVolumes` are considered).
/// @param BaseParams The block a volume-less world produces (the "outdoor" look, say).
/// @return The blended block plus the observables (`AppliedVolumes`, `TotalWeight`, ...).
[[nodiscard]] inline FPostProcessVolumeBlendResult EvaluatePostProcessVolumes(const FVec3& CameraPos,
	std::span<const FPostProcessVolumeDesc> Volumes, const FPostProcessParams& BaseParams) noexcept
{
	FPostProcessVolumeBlendResult Result;
	Result.Params = BaseParams;

	const std::uint32_t Count = static_cast<std::uint32_t>(
		(std::min)(Volumes.size(), static_cast<std::size_t>(KPostProcessMaxVolumes)));

	// 1) The candidates, in a FIXED array: this evaluator allocates nothing, which is what lets it run from
	//    a render callback with no allocator churn and from a test with no heap assertions.
	std::uint32_t Indices[KPostProcessMaxVolumes]{};
	float         Weights[KPostProcessMaxVolumes]{};
	float         Distances[KPostProcessMaxVolumes]{};
	std::uint32_t Candidates = 0;
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const FPostProcessVolumeDesc& Volume = Volumes[Index];
		if (!Volume.bEnabled)
		{
			continue;
		}
		const float Distance = PostProcessDistanceToAabb(CameraPos, Volume.BoundsMin, Volume.BoundsMax);
		const float DistanceWeight = PostProcessVolumeDistanceWeight(Distance, Volume.BlendRadius);
		const float Weight = (std::max)(0.0f, (std::min)(Volume.Weight, 1.0f)) * DistanceWeight;
		if (!(Weight > 0.0f))
		{
			continue;
		}
		Indices[Candidates]   = Index;
		Weights[Candidates]   = Weight;
		Distances[Candidates] = Distance;
		++Candidates;
	}

	// 2) A STABLE insertion sort by ascending priority. Stability is not a nicety here: two volumes at the
	//    same priority must blend in array order on every run and every platform.
	for (std::uint32_t Outer = 1; Outer < Candidates; ++Outer)
	{
		const std::uint32_t Index    = Indices[Outer];
		const float         Weight   = Weights[Outer];
		const float         Distance = Distances[Outer];
		const std::int32_t  Priority = Volumes[Index].Priority;
		std::uint32_t       Inner    = Outer;
		while (Inner > 0u && Volumes[Indices[Inner - 1u]].Priority > Priority)
		{
			Indices[Inner]   = Indices[Inner - 1u];
			Weights[Inner]   = Weights[Inner - 1u];
			Distances[Inner] = Distances[Inner - 1u];
			--Inner;
		}
		Indices[Inner]   = Index;
		Weights[Inner]   = Weight;
		Distances[Inner] = Distance;
	}

	// 3) The sequential blend.
	float Accumulated = 0.0f;
	float Nearest     = 3.4e38f;
	for (std::uint32_t Slot = 0; Slot < Candidates; ++Slot)
	{
		const FPostProcessVolumeDesc& Volume = Volumes[Indices[Slot]];
		const float                   Alpha  = Weights[Slot];
		PostProcessBlendParamsByMask(Result.Params, Volume.Overrides, Volume.OverrideMask, Alpha);
		Result.EffectiveMask |= Volume.OverrideMask;
		Accumulated += (1.0f - Accumulated) * Alpha;
		Nearest = (std::min)(Nearest, Distances[Slot]);
		++Result.AppliedVolumes;
	}
	Result.TotalWeight     = Accumulated;
	Result.NearestDistance = (Result.AppliedVolumes > 0u) ? Nearest : 0.0f;
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU configuration and the per-frame description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything `IPostProcessService::Initialize` needs.
struct FPostProcessConfig
{
	/// @brief The initial parameters (a host may change them at any time with `SetParams`).
	FPostProcessParams Params{};

	/// @brief The extent the Bloom pyramid and the graded-LDR intermediate are allocated for.
	///
	/// `RecordPostProcess` re-fits them lazily when a frame arrives with a different extent (the same
	/// contract every texture-creating render API has: call it at a frame boundary).
	std::uint32_t InitialWidth  = 1920;
	std::uint32_t InitialHeight = 1080;

	/// @brief Renderer target names the `PostProcess`-stage feature drives on its own.
	///
	/// `nullptr` (the default) means "the host records the chain explicitly through
	/// `RecordPostProcess`", which is what a CLI / cook process and the numerical tests do. When a host
	/// registers both names the feature also records the chain inside its own `BuildFrame`, so a game
	/// gets the same code path without any extra plumbing.
	const char* SceneColorTargetName = nullptr;
	const char* LdrColorTargetName   = nullptr;
};

/// @brief One frame: the HDR input, the LDR output and the adaptation step.
struct FPostProcessFrameDesc
{
	/// @brief The HDR scene colour (`R16G16B16A16_SFloat`, linear, already tone-mapping-ready).
	FRHITextureHandle SceneColor{};
	/// @brief Where the finished LDR image is written (`R8G8B8A8_UNorm` / `B8G8R8A8_UNorm`).
	FRHITextureHandle LdrColor{};
	/// @brief `LdrColor`'s format (selects / caches the matching pipeline).
	ERHIFormat LdrFormat = ERHIFormat::R8G8B8A8_UNorm;
	/// @brief Full-resolution extent of BOTH textures (`0` = reuse the last valid extent).
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	/// @brief Wall-clock delta used by the eye-adaptation smoothing (`1/60` by default).
	float DeltaTimeSeconds = 1.0f / 60.0f;
	/// @brief `true` snaps the exposure to this frame's target instead of adapting (a scene cut).
	bool bResetExposure = false;

	// ── TAA inputs (W1B.3, APPENDED: every default means "not provided") ─────────────────────────────
	//
	// The whole block is APPENDED and every member is a value with a zero / identity default, so a caller
	// that never fills it in (every pre-existing test, the CPU-only cook path, the pre-W1B.3 renderers)
	// keeps exactly the behaviour it had. The TAA pass is only recorded when
	// `Params.AntiAliasingType == Taa` AND `Params.Taa.bEnabled` AND `DepthTexture` is valid; a frame that
	// names no depth therefore degrades to "no TAA" instead of a black image.

	/// @brief The Reverse-Z depth buffer of this frame (`R32_SFloat` / `D32_SFloat`, sampled).
	///
	/// This is what turns a screen pixel back into a world position: the ONLY input that lets the pass
	/// compute a static-scene reprojection with no velocity buffer at all.
	FRHITextureHandle DepthTexture{};

	/// @brief The optional screen-space velocity buffer (`R16G16_SFloat`, `rg = PrevUv - CurrUv`).
	///
	/// When it is valid the TAA pass CONSUMES it instead of re-deriving a static velocity, which is what
	/// makes a skinned character / a moving object correct: the contract is UV units, jitter-free (a
	/// producer such as the GPU-skinning path publishes `PrevPosition -> CurrPosition` and the pass adds
	/// the jitter correction itself).
	FRHITextureHandle VelocityTexture{};

	/// @brief The inverse of this frame's UNJITTERED `Projection * View` (the depth reconstruction).
	FMat4 CurrInvViewProj = FMat4::Identity();

	/// @brief The previous frame's UNJITTERED `Projection * View` (the history reprojection).
	FMat4 PrevViewProj = FMat4::Identity();

	/// @brief This frame's sub-pixel jitter, in PIXELS (see `PostProcessHaltonJitter`).
	FVec2 JitterPixels{ 0.0f, 0.0f };

	/// @brief The previous frame's sub-pixel jitter, in PIXELS (the history's own phase).
	FVec2 PrevJitterPixels{ 0.0f, 0.0f };

	/// @brief Drops the history for exactly this frame (a cut / teleport / a resolution change).
	bool bResetTaaHistory = false;

	// ── TSR's low-resolution internal image (W3.1, APPENDED) ────────────────────────────────────────
	//
	// APPENDED with a `{}` / `0` default, so a frame that never sets these is byte-compatible with the
	// pre-W3.1 contract: the resolve falls back to `SceneColor` as its own internal image, which at a 100%
	// render scale is the exact identity (the reconstruction lands exactly on a texel centre).

	/// @brief The LOW-resolution internal scene colour (`R16G16B16A16_SFloat`, sampled, linear HDR).
	///
	/// This is what makes TSR a SUPER-resolution algorithm instead of a smarter TAA: the renderer runs its
	/// opaque / lighting passes at `RenderScale * Extent` and publishes that smaller image here, and the TSR
	/// resolve reconstructs it at the FULL target extent with a 3x3 bilinear Catmull-Rom kernel.
	FRHITextureHandle TsrInternalColor{};

	/// @brief The internal image's declared extent (`0` = derive it from `Params.Tsr.RenderScale`).
	///
	/// The shader reads the real extent with `textureSize`, so this pair only feeds the module's
	/// `GetTsrInternalWidth/Height()` publication and the stats; a mismatch is not a validation error, it
	/// is simply the host telling the module a different number than the texture carries.
	std::uint32_t TsrInternalWidth  = 0;
	std::uint32_t TsrInternalHeight = 0;

	/// @brief Which temporal history slot this frame resolves into (APPENDED, default `0`).
	///
	/// A view's history is only meaningful against that view's own output pixels. A host that renders
	/// more than one view into the same target extent (split screen, a preview thumbnail, a second
	/// player) names each view here and the module gives every distinct id its own TAA / TSR ping-pong
	/// history pair, extent, index and validity state. `0` is the historical single-view behaviour and
	/// costs nothing extra until another id is actually used.
	std::uint32_t HistoryViewId = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The GPU uniform block the shaders read
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The std140 block `KPostProcessGlsl` declares at `set 0, binding 0`.
///
/// Twelve 16-byte rows in the exact order of the GLSL member list, so `std140` and this struct are the
/// same bytes. `static_assert` pins the size and every consumer copies it verbatim.
struct FPostProcessGpuParams
{
	/// @brief `x` = threshold, `y` = knee, `z` = intensity, `w` = radius.
	FVec4 Bloom{ 1.0f, 0.5f, 0.05f, 1.0f };
	/// @brief `x` = auto exposure, `y` = min log2 lum, `z` = max log2 lum, `w` = histogram bins.
	FVec4 Exposure{ 1.0f, -12.0f, 16.0f, static_cast<float>(KPostProcessHistogramBins) };
	/// @brief `x` = low percent, `y` = high percent, `z` = speed up, `w` = speed down.
	FVec4 Adaptation{ 0.10f, 0.95f, 3.0f, 1.5f };
	/// @brief `x` = delta time, `y` = initialize, `z` = manual EV100, `w` = compensation.
	FVec4 Timing{ 1.0f / 60.0f, 1.0f, 0.0f, 1.0f };
	/// @brief `x` = tone mapper, `y` = white point, `z` = contrast, `w` = saturation.
	FVec4 Tone{ 0.0f, 4.0f, 1.0f, 1.0f };
	/// @brief `xyz` = white-balance multipliers, `w` = vignette intensity.
	FVec4 WhiteBalance{ 1.0f, 1.0f, 1.0f, 0.0f };
	/// @brief `xyz` = lift, `w` = vignette start.
	FVec4 Lift{ 0.0f, 0.0f, 0.0f, 0.6f };
	/// @brief `xyz` = gamma, `w` = dither strength.
	FVec4 Gamma{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `xyz` = gain, `w` = FXAA sub-pixel scale.
	FVec4 Gain{ 1.0f, 1.0f, 1.0f, 0.75f };
	/// @brief `x` = FXAA enabled, `y` = edge threshold, `z` = edge threshold min, `w` = reserved.
	FVec4 Post{ 1.0f, 0.166f, 0.0833f, 0.0f };
	/// @brief `x` = width, `y` = height, `z` = 1/width, `w` = 1/height.
	FVec4 Viewport{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `x` = bloom mip count, `y` = key value, `z` = reserved, `w` = reserved.
	FVec4 Misc{ static_cast<float>(KBloomMipCount), 0.18f, 0.0f, 0.0f };
	/// @brief `x` = film slope, `y` = film toe, `z` = film shoulder, `w` = film black clip (W2B.4d).
	FVec4 Film{ 0.88f, 0.55f, 0.26f, 0.0f };
	/// @brief `x` = film white clip, `y` = `1` when the film curve is armed, `zw` = reserved (W2B.4d).
	FVec4 FilmExtra{ 0.04f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FPostProcessGpuParams) == PostProcessDetail::KPostProcessBlockBytes,
	"`FPostProcessGpuParams` is `KPostProcessBlockBytes` bytes (fourteen vec4 rows = 224, std140); the two "
	"film rows were APPENDED after `Misc` in W2B.4d, so every pre-existing offset is unchanged");
static_assert(offsetof(FPostProcessGpuParams, Bloom) == PostProcessDetail::KPostProcessOffset_Bloom
		&& offsetof(FPostProcessGpuParams, Exposure) == PostProcessDetail::KPostProcessOffset_Exposure
		&& offsetof(FPostProcessGpuParams, Adaptation) == PostProcessDetail::KPostProcessOffset_Adaptation
		&& offsetof(FPostProcessGpuParams, Timing) == PostProcessDetail::KPostProcessOffset_Timing
		&& offsetof(FPostProcessGpuParams, Tone) == PostProcessDetail::KPostProcessOffset_Tone
		&& offsetof(FPostProcessGpuParams, WhiteBalance)
			== PostProcessDetail::KPostProcessOffset_WhiteBalance
		&& offsetof(FPostProcessGpuParams, Lift) == PostProcessDetail::KPostProcessOffset_Lift
		&& offsetof(FPostProcessGpuParams, Gamma) == PostProcessDetail::KPostProcessOffset_Gamma
		&& offsetof(FPostProcessGpuParams, Gain) == PostProcessDetail::KPostProcessOffset_Gain
		&& offsetof(FPostProcessGpuParams, Post) == PostProcessDetail::KPostProcessOffset_Post
		&& offsetof(FPostProcessGpuParams, Viewport) == PostProcessDetail::KPostProcessOffset_Viewport
		&& offsetof(FPostProcessGpuParams, Misc) == PostProcessDetail::KPostProcessOffset_Misc
		&& offsetof(FPostProcessGpuParams, Film) == PostProcessDetail::KPostProcessOffset_Film
		&& offsetof(FPostProcessGpuParams, FilmExtra) == PostProcessDetail::KPostProcessOffset_FilmExtra,
	"every row of `PostProcessBlock` must sit at the generated std140 offset: the bloom/exposure `Misc` "
	"row at byte 176, the two film rows at 192 and 208. A field inserted in the MIDDLE of "
	"`Private/Shaders/Blocks/PostProcessBlock.block` fails HERE, in every translation unit that includes "
	"this header");

/// @brief The WAVE 2C physical-Bloom controls (`BloomAdvancedBlock`, std140, set 0 binding 1).
struct FBloomAdvancedGpuParams
{
	/// @brief `x` = scatter, `y` = composite fraction, `z` = physical enabled, `w` = exposure threshold.
	FVec4 Control{ 0.65f, 0.0f, 0.0f, 1.0f };
	/// @brief Reserved.
	FVec4 Reserved{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FBloomAdvancedGpuParams) == PostProcessDetail::KBloomAdvancedBlockBytes,
	"`FBloomAdvancedGpuParams` is the two-row `BloomAdvancedBlock` (32 B std140)");
static_assert(offsetof(FBloomAdvancedGpuParams, Control) == PostProcessDetail::KBloomAdvancedOffset_Control
		&& offsetof(FBloomAdvancedGpuParams, Reserved) == PostProcessDetail::KBloomAdvancedOffset_Reserved,
	"`Control` is row 0 and `Reserved` row 1 of `BloomAdvancedBlock`");

/// @brief The WAVE 2C exact histogram / eye-adaptation controls (`ExposureAdvancedBlock`, binding 1).
struct FExposureAdvancedGpuParams
{
	/// @brief `x` = MUp, `y` = MDown, `z` = StartDistance, `w` = BlackHistogramBucketInfluence.
	FVec4 Adapt{ 1.0f, 1.0f, 1.5f, 0.0f };
	/// @brief `x` = ForceTarget, `y` = UseUeMode, `z` = reserved, `w` = reserved.
	FVec4 Misc{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FExposureAdvancedGpuParams) == PostProcessDetail::KExposureAdvancedBlockBytes,
	"`FExposureAdvancedGpuParams` is the two-row `ExposureAdvancedBlock` (32 B std140)");
static_assert(offsetof(FExposureAdvancedGpuParams, Adapt) == PostProcessDetail::KExposureAdvancedOffset_Adapt
		&& offsetof(FExposureAdvancedGpuParams, Misc) == PostProcessDetail::KExposureAdvancedOffset_Misc,
	"`Adapt` is row 0 and `Misc` row 1 of `ExposureAdvancedBlock`");

/// @brief The WAVE 2C ACES + 32^3 LUT bake inputs (`ColorGradingBlock`, std140, set 0 binding 0).
struct FColorGradingGpuParams
{
	FVec4 WhiteBalance{ 6500.0f, 0.0f, 1.0f, 0.0f };
	FVec4 Saturation{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Contrast{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Gamma{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Gain{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Offset{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 Film{ 0.88f, 0.55f, 0.26f, 0.0f };
	FVec4 FilmExtra{ 0.04f, 0.6f, 1.0f, 1.0f };
	FVec4 Misc{ 32.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FColorGradingGpuParams) == PostProcessDetail::KColorGradingBlockBytes,
	"`FColorGradingGpuParams` is the nine-row `ColorGradingBlock` (144 B std140)");
static_assert(offsetof(FColorGradingGpuParams, WhiteBalance) == PostProcessDetail::KColorGradingOffset_WhiteBalance
		&& offsetof(FColorGradingGpuParams, Saturation) == PostProcessDetail::KColorGradingOffset_Saturation
		&& offsetof(FColorGradingGpuParams, Contrast) == PostProcessDetail::KColorGradingOffset_Contrast
		&& offsetof(FColorGradingGpuParams, Gamma) == PostProcessDetail::KColorGradingOffset_Gamma
		&& offsetof(FColorGradingGpuParams, Gain) == PostProcessDetail::KColorGradingOffset_Gain
		&& offsetof(FColorGradingGpuParams, Offset) == PostProcessDetail::KColorGradingOffset_Offset
		&& offsetof(FColorGradingGpuParams, Film) == PostProcessDetail::KColorGradingOffset_Film
		&& offsetof(FColorGradingGpuParams, FilmExtra) == PostProcessDetail::KColorGradingOffset_FilmExtra
		&& offsetof(FColorGradingGpuParams, Misc) == PostProcessDetail::KColorGradingOffset_Misc,
	"every `ColorGradingBlock` row must sit at the generated offset: the LUT bake reads the WhiteBalance, "
	"ColorCorrect, Film and Misc rows in exactly this order");

/// @brief The std140 block the TAA kernel declares at `set 0, binding 0` (a SEPARATE binding).
///
/// It is not appended to `FPostProcessGpuParams` on purpose: that block is a frozen 192-byte ABI that a
/// consumer's own kernel (and three regression suites) pins by `static_assert`, so growing it would break
/// every one of them. The TAA pass therefore owns its OWN uniform block, and it is the only pipeline in
/// this plugin with `UniformBindingCount == 1` and no `PostProcessBlock` at all.
struct FTaaGpuParams
{
	/// @brief This frame's UNJITTERED `inverse(Projection * View)` (depth -> world).
	FMat4 CurrInvViewProj;
	/// @brief The previous frame's UNJITTERED `Projection * View` (world -> history UV).
	FMat4 PrevViewProj;
	/// @brief `xy` = this frame's jitter in pixels, `zw` = the previous frame's jitter in pixels.
	FVec4 Jitter{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = history weight min, `y` = history weight max, `z` = variance gamma, `w` = speed scale.
	FVec4 Weights{ 0.04f, 0.95f, 1.25f, 1.0f };
	/// @brief `x` = disocclusion depth threshold, `y` = reset, `z` = has velocity texture, `w` = reserved.
	FVec4 Misc{ 0.02f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FTaaGpuParams) == PostProcessDetail::KTaaBlockBytes,
	"`FTaaGpuParams` is `KTaaBlockBytes` bytes: two mat4 + three vec4 rows = 176, a 16-byte multiple as "
	"std140 requires");
static_assert(offsetof(FTaaGpuParams, CurrInvViewProj) == PostProcessDetail::KTaaOffset_CurrInvViewProj
		&& offsetof(FTaaGpuParams, PrevViewProj) == PostProcessDetail::KTaaOffset_PrevViewProj
		&& offsetof(FTaaGpuParams, Jitter) == PostProcessDetail::KTaaOffset_Jitter
		&& offsetof(FTaaGpuParams, Weights) == PostProcessDetail::KTaaOffset_Weights
		&& offsetof(FTaaGpuParams, Misc) == PostProcessDetail::KTaaOffset_Misc,
	"every `TaaBlock` row must sit at the generated offset: the first vec4 follows the two 64-byte "
	"matrices (128) and the last row ends the block at 176");

/// @brief The std140 block the TSR kernel declares at `set 0, binding 0` (its OWN binding, W3.1).
///
/// Eight rows: two 64-byte matrices and six `vec4`s = 224 bytes. It is deliberately a SEPARATE block for
/// the same reason `FTaaGpuParams` is: the frozen 192-byte `FPostProcessGpuParams` ABI must not grow, and a
/// kernel with its own block owns `UniformBindingCount == 1` and nothing else at `binding 0`.
struct FTsrGpuParams
{
	/// @brief This frame's UNJITTERED `inverse(Projection * View)` (`xy` of 128).
	FMat4 CurrInvViewProj;
	/// @brief The previous frame's UNJITTERED `Projection * View` (the history reprojection).
	FMat4 PrevViewProj;
	/// @brief `xy` = this frame's jitter in pixels, `zw` = the previous frame's jitter in pixels.
	FVec4 Jitter{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = history weight min, `y` = history weight max, `z` = variance gamma, `w` = speed scale.
	FVec4 Weights{ 0.04f, 0.95f, 1.25f, 1.0f };
	/// @brief `x` = flicker threshold, `y` = thin-geometry contrast low, `z` = ... high, `w` = strength.
	FVec4 Shading{ 0.15f, 0.25f, 0.60f, 1.0f };
	/// @brief `x` = smoothing strength, `y` = outlier pixels, `z` = smooth field, `w` = reset history.
	FVec4 Reprojection{ 0.5f, 4.0f, 1.0f, 0.0f };
	/// @brief `x` = upsample sharpness, `y` = has a low-res internal image, `z`/`w` = its extent.
	FVec4 Upscale{ 0.75f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = disocclusion threshold, `y` = has a velocity texture, `z` = shading rejection on, `w` = spare.
	FVec4 Misc{ 0.02f, 0.0f, 1.0f, 0.0f };
};

static_assert(sizeof(FTsrGpuParams) == PostProcessDetail::KTsrBlockBytes,
	"`FTsrGpuParams` is `KTsrBlockBytes` bytes: two mat4 + six vec4 rows = 224 (a 16-byte multiple, as "
	"std140 requires)");
static_assert(offsetof(FTsrGpuParams, CurrInvViewProj) == PostProcessDetail::KTsrOffset_CurrInvViewProj
		&& offsetof(FTsrGpuParams, PrevViewProj) == PostProcessDetail::KTsrOffset_PrevViewProj
		&& offsetof(FTsrGpuParams, Jitter) == PostProcessDetail::KTsrOffset_Jitter
		&& offsetof(FTsrGpuParams, Weights) == PostProcessDetail::KTsrOffset_Weights
		&& offsetof(FTsrGpuParams, Shading) == PostProcessDetail::KTsrOffset_Shading
		&& offsetof(FTsrGpuParams, Reprojection) == PostProcessDetail::KTsrOffset_Reprojection
		&& offsetof(FTsrGpuParams, Upscale) == PostProcessDetail::KTsrOffset_Upscale
		&& offsetof(FTsrGpuParams, Misc) == PostProcessDetail::KTsrOffset_Misc,
	"every `TsrBlock` row must sit at the generated offset: the shading-rejection row at byte 160 and the "
	"last row ends the block at 224");

/// @brief The 16-byte persistent `ExposureBuffer` the adapt pass owns and the tone mapper reads.
///
/// This is the whole auto-exposure state. It is written by a dispatch and read by the tone-map draw in
/// the SAME command list, so no frame ever asks the CPU what the exposure is.
struct FPostProcessExposureState
{
	/// @brief The adapted exposure multiplier the tone mapper multiplies the scene by.
	float Exposure = 1.0f;
	/// @brief The percentile-clipped average log2 luminance of the frame just measured.
	float AverageLogLuminance = 0.0f;
	/// @brief `log2(Exposure)` (the value the adaptation actually smooths).
	float LogExposure = 0.0f;
	/// @brief Reserved (keeps the SSBO a 16-byte row).
	float Reserved = 0.0f;
};

static_assert(sizeof(FPostProcessExposureState) == PostProcessDetail::KExposureBufferBlockBytes,
	"the exposure buffer is one std430 vec4 row: `sizeof(FPostProcessExposureState)` must equal "
	"`KExposureBufferBlockBytes` (16). The read-only declaration of the SAME row "
	"(`ExposureReadBuffer.block`, slot 12) carries the same 16 B, and the two generated numbers are "
	"asserted equal next to this struct");
static_assert(PostProcessDetail::KExposureBufferBlockBytes
		== PostProcessDetail::KExposureReadBufferBlockBytes,
	"the adapt pass (slot 13, read-write) and the tone-map pass (slot 12, readonly) declare the SAME "
	"16-byte row: the two `.block` files must agree on its size or one of the two passes would read a "
	"truncated vec4");
static_assert(offsetof(FPostProcessExposureState, Exposure)
		== PostProcessDetail::KExposureBufferOffset_Exposure
		&& offsetof(FPostProcessExposureState, Exposure)
			== PostProcessDetail::KExposureReadBufferOffset_Exposure,
	"`uExposure` IS `FPostProcessExposureState`: the generated row offset (0) is where the CPU's "
	"`Exposure` scalar lives, in BOTH declarations of the row");
static_assert(offsetof(FPostProcessExposureState, AverageLogLuminance) == 4u
		&& offsetof(FPostProcessExposureState, LogExposure) == 8u
		&& offsetof(FPostProcessExposureState, Reserved) == 12u,
	"the intra-row packing (`x` multiplier, `y` average log2 luminance, `z` log2 exposure, `w` spare) is "
	"the one thing the generated vec4 row does not spell -- pinned here, by hand, exactly once");
static_assert(PostProcessDetail::KExposureBufferSpan_Exposure == sizeof(FPostProcessExposureState)
		&& PostProcessDetail::KExposureReadBufferSpan_Exposure == sizeof(FPostProcessExposureState),
	"the shader sees ONE `vec4`; the CPU splits it into four floats, so the spans must agree with "
	"`sizeof` on both declarations");

// ── The histogram SSBO's generated layout ────────────────────────────────────────────────────────
//
// A runtime-sized array is the WHOLE block, so `K...BlockBytes` is 0: it is exactly the offset of
// `uBins[]`, and the array's own length comes from the buffer's byte size at bind time
// (`KPostProcessHistogramBins * sizeof(uint32_t)`, allocated in `PostProcessModule.cpp`). The ONE number
// this block does own is its descriptor slot, which `KPostProcessHistogramSlot` reads back.
static_assert(PostProcessDetail::KHistogramBufferBlockBytes == 0u
		&& PostProcessDetail::KHistogramBufferOffset_Bins == 0u
		&& PostProcessDetail::KHistogramBufferSpan_Bins == 0u,
	"`HistogramBuffer` has no fixed member: `BlockBytes` (0) is the offset of the runtime-sized `uBins`, "
	"and the array itself contributes no byte to the declaration");
static_assert(KPostProcessHistogramBins == 64u,
	"the 64-bin histogram is a FROZEN ABI: `KHistogramBody`'s `shared uint uSharedBins[64]` and the adapt "
	"pass's 64-iteration walk are authored against it, and the buffer allocation is this many uint32s");

/// @brief The "does the plugin actually work" counters (never a timing, always a count).
struct FPostProcessStats
{
	std::uint64_t Frames            = 0; ///< `RecordPostProcess` calls that ran the full chain
	std::uint64_t BloomPrefilters   = 0;
	std::uint64_t BloomDownsamples   = 0;
	std::uint64_t BloomUpsamples     = 0;
	std::uint64_t HistogramPasses   = 0;
	std::uint64_t ExposureAdapts    = 0;
	std::uint64_t ToneMapPasses     = 0;
	std::uint64_t FxaaPasses        = 0;
	std::uint64_t FeatureFrames     = 0; ///< `BuildFrame` calls the `PostProcess` feature participated in
	std::uint64_t TaaPasses         = 0; ///< TAA resolve dispatches (W1B.3)
	std::uint64_t TaaHistoryResets  = 0; ///< frames that dropped the history (first frame / cut / resize)
	std::uint32_t BloomMipCount     = 0;
	std::uint32_t HistogramBins     = 0;

	// ── TSR (W3.1, APPENDED) ─────────────────────────────────────────────────────────────────────
	std::uint64_t TsrPasses              = 0; ///< TSR resolve dispatches
	std::uint64_t TsrHistoryResets       = 0; ///< TSR frames that dropped the history
	std::uint64_t TsrReconstructionPasses = 0; ///< of those, the ones that reconstructed a LOW-res image
	std::uint32_t TsrInternalWidth       = 0; ///< the internal extent the last TSR frame reconstructed from
	std::uint32_t TsrInternalHeight      = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

class IRDGBuilder;

/// @brief The post-processing mechanism: a CPU reference half that needs no device, and a GPU half.
class IPostProcessService
{
public:
	virtual ~IPostProcessService() = default;

	/// @brief Before scheduling any recording through this service, enlist its
	/// private layouts and temporal history in the current graph transaction.
	/// Idempotent for multiple passes in the same graph.
	virtual void TrackFrame(IRDGBuilder& Graph, std::size_t Slot) = 0;

	// ── The CPU reference half (deterministic, no device, usable from a cook / CLI process) ───────

	/// @brief The AgX transform of one linear HDR colour (inset -> log2 -> degree-6 curve -> outset
	///        -> highlight shoulder), in display-linear `[0, 1)`.
	///
	/// This is the exact function the `PostProcess.ToneMap` shader runs, so a colour-regression test can
	/// grade the curve from a process with no GPU at all.
	[[nodiscard]] virtual FVec3 EvaluateAgxCpu(const FVec3& LinearColor) const = 0;

	/// @brief The ACES-fitted (Hill RRT+ODT) transform of one linear HDR colour, in `[0, 1)`.
	[[nodiscard]] virtual FVec3 EvaluateAcesCpu(const FVec3& LinearColor) const = 0;

	/// @brief The extended-Reinhard transform of one linear HDR colour, in `[0, 1)`.
	[[nodiscard]] virtual FVec3 EvaluateReinhardCpu(const FVec3& LinearColor, float WhitePoint) const = 0;

	/// @brief The Bloom SOFT-KNEE prefilter of one HDR colour (the curve, not the Karis spatial term).
	///
	/// Below `Threshold - Knee` the result is exactly zero; above `Threshold + Knee` it is exactly
	/// `Color - Threshold`; in between it is the quadratic knee that keeps the first derivative
	/// continuous, which is what prevents the visible ring a hard threshold paints around a sun.
	[[nodiscard]] virtual FVec3 EvaluateBloomSoftKneeCpu(const FVec3& HdrColor, float Threshold,
		float Knee) const = 0;

	/// @brief `log2(luminance)` -> the 64-bin histogram index (`KInvalidBin` when not representable).
	static constexpr std::uint32_t KInvalidBin = 0xFFFFFFFFu;
	[[nodiscard]] virtual std::uint32_t ComputeLogLuminanceBinCpu(float Luminance,
		float MinLogLuminance, float MaxLogLuminance, std::uint32_t BinCount) const = 0;

	/// @brief The percentile-clipped average `log2` luminance of a histogram.
	///
	/// The weights are PIXELS: the darkest `LowPercent` of the pixels and the brightest
	/// `(1 - HighPercent)` are excluded by partially clipping the boundary bins, so a 40-pixel 10,000-nit
	/// sun cannot move the average of a 2-megapixel night scene. Returns `false` for an empty histogram.
	[[nodiscard]] virtual bool ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
		float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
		float& OutAverageLogLuminance) const = 0;

	/// @brief The exposure the histogram implies (`KeyValue / exp2(averageLogLuminance)`).
	///
	/// This is the TARGET, before the eye-adaptation smoothing; a test compares it with the value the
	/// GPU adapt pass actually wrote into `ExposureBuffer`.
	[[nodiscard]] virtual float ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
		const FPostProcessParams& Params) const = 0;

	/// @brief The white-balance channel multipliers for a `(Kelvin, tint)` pair (`6500, 0` = 1,1,1).
	[[nodiscard]] virtual FVec3 ComputeWhiteBalanceCpu(float Kelvin, float Tint) const = 0;

	// ── The GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Creates the Bloom pyramid, the histogram / exposure buffers and every pipeline.
	virtual bool Initialize(const FPostProcessConfig& Config) = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Replaces the parameters (the next `RecordPostProcess` uses them; nothing reallocates).
	virtual void SetParams(const FPostProcessParams& Params) = 0;
	[[nodiscard]] virtual FPostProcessParams GetParams() const noexcept = 0;

	/// @brief Records the WHOLE chain into `List`: Bloom -> histogram -> adaptation -> tone map -> FXAA.
	///
	/// The caller owns the submit and guarantees that `Desc.SceneColor` is in `ShaderRead` and
	/// `Desc.LdrColor` in `ColorAttachment` on entry. The plugin owns every transition of its OWN
	/// textures (the Bloom pyramid, the LDR intermediate) and of its two buffers, and leaves each of
	/// them in the state its next pass expects, so consecutive frames need no fix-up.
	///
	/// @note Reallocating the pyramid happens here, lazily, when `Width`/`Height` change: call it at a
	///       frame boundary (the same contract every texture-creating render API has).
	[[nodiscard]] virtual bool RecordPostProcess(IRHI& RHI, IRHICommandList& List,
		const FPostProcessFrameDesc& Desc) = 0;

	/// @brief Publishes this frame's targets to the `PostProcess`-stage feature.
	///
	/// The host calls it once per frame; the feature then records the chain on its own inside
	/// `BuildFrame` when the config named both renderer targets. Without a published frame the feature
	/// stays idle, so a host that drives the explicit API pays nothing.
	virtual void SetFrameDesc(const FPostProcessFrameDesc& Frame) = 0;

	// ── Accessors ────────────────────────────────────────────────────────────────────────────────

	/// @brief One Bloom pyramid level of the DOWNSAMPLE chain (`Mip 0` = half resolution).
	[[nodiscard]] virtual FRHITextureHandle GetBloomMip(std::uint32_t Mip) const noexcept = 0;
	/// @brief One Bloom pyramid level of the PROGRESSIVE UPSAMPLE chain (the final Bloom is `Mip 0`).
	[[nodiscard]] virtual FRHITextureHandle GetBloomUpsampleMip(std::uint32_t Mip) const noexcept = 0;
	/// @brief The 64-bin histogram (`uint32` per bin, zeroed by the adapt pass every frame).
	[[nodiscard]] virtual FRHIBufferHandle GetHistogramBuffer() const noexcept = 0;
	/// @brief The persistent `FPostProcessExposureState` buffer the tone mapper reads.
	[[nodiscard]] virtual FRHIBufferHandle GetExposureBuffer() const noexcept = 0;
	/// @brief The internal graded-LDR texture FXAA reads (`0` when the last frame had no FXAA).
	[[nodiscard]] virtual FRHITextureHandle GetLdrIntermediate() const noexcept = 0;

	[[nodiscard]] virtual std::uint32_t GetBloomWidth(std::uint32_t Mip) const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetBloomHeight(std::uint32_t Mip) const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetWidth() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetHeight() const noexcept = 0;

	[[nodiscard]] virtual FPostProcessStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FPostProcessConfig GetConfig() const noexcept = 0;

	// ── The TAA CPU reference half (W1B.3, APPENDED at the very END of the interface) ────────────
	//
	// APPENDED for the same reason `RenderKit`'s 3A block is: inserting a virtual anywhere above would
	// shift the vtable slot of every method declared after it, and every already-built consumer would
	// dispatch into the wrong body. A caller that never asks for TAA never calls any of these.
	//
	// These five methods are the CPU mirrors of the TAA kernel's own math, so a test (and a cook process
	// with no device at all) can grade the EXACT formulas the GPU runs instead of a plausible restatement.

	/// @brief `Rgb -> YCoCg` (the reversible lifting transform TAA does its statistics in).
	///
	/// `Y = 0.25 R + 0.5 G + 0.25 B`, `Co = 0.5 R - 0.5 B`, `Cg = -0.25 R + 0.5 G - 0.25 B`. YCoCg is
	/// used instead of RGB because luma and chroma decorrelate: a variance box that is tight in
	/// luminance is what kills the smear a per-channel RGB box leaves on a saturated edge.
	[[nodiscard]] virtual FVec3 RgbToYCoCgCpu(const FVec3& Rgb) const = 0;

	/// @brief `YCoCg -> Rgb` (the exact inverse of `RgbToYCoCgCpu`, clamped to non-negative).
	[[nodiscard]] virtual FVec3 YCoCgToRgbCpu(const FVec3& YCoCg) const = 0;

	/// @brief The 3x3 YCoCg VARIANCE CLIP of one history texel against the current neighbourhood.
	///
	/// Computes the mean and the per-channel standard deviation of `CurrentNeighborhood` (in YCoCg),
	/// intersects the `mean +/- VarianceGamma * sigma` box with the neighbourhood's own min/max AABB and
	/// clamps the history into it. That is the Salvi (2011) / UE `ClipHistoryToCurrentFrame` recipe: the
	/// AABB alone lets a single bright neighbour widen the box without limit, the sigma term alone lets a
	/// bimodal neighbourhood (an edge) clip a legitimate history -- together they do neither.
	/// @param HistoryColor        The history texel (linear RGB).
	/// @param CurrentNeighborhood 3x3 = 9 current-frame texels, RGB (`< 9` still works: mean/sigma over the
	///                            samples that ARE there).
	/// @param VarianceGamma       Box width in sigma (`1.25` = the default; `<= 0` degenerates to the AABB).
	/// @return The clipped history, back in linear RGB.
	[[nodiscard]] virtual FVec3 VarianceClipCpu(const FVec3& HistoryColor,
		std::span<const FVec3> CurrentNeighborhood, float VarianceGamma) const = 0;

	/// @brief The static-scene reprojection of one pixel (see `PostProcessComputeStaticReprojection`).
	///
	/// This is the function the kernel's depth branch runs: un-jitter, un-project, re-project with the
	/// previous view-projection, re-apply the previous jitter. It is exposed so a test can assert the
	/// velocity of a KNOWN camera move analytically (and catch a sign flip, which is the classic bug).
	[[nodiscard]] virtual FTaaReprojection ComputeStaticReprojectionCpu(const FMat4& CurrInvViewProj,
		const FMat4& PrevViewProj, float Depth, const FVec2& Uv, const FVec2& JitterPixels,
		const FVec2& PrevJitterPixels, std::uint32_t Width, std::uint32_t Height) const = 0;

	/// @brief The history weight of one pixel: the velocity attenuation + the disocclusion rejection.
	///
	/// `Weight = mix(HistoryWeightMin, HistoryWeightMax, 1 / (1 + VelocityPixels * VelocityRejectionScale
	/// / 8))`, and `HistoryWeightMin` when `bDisoccluded`. This IS the UE `WeightClampingPixelSpeed`
	/// mechanism: the faster a pixel moves the less it is allowed to remember, which is what removes a
	/// trailing ghost from a sprinting character without touching a static wall.
	/// @param VelocityPixels      The pixel's screen speed, in pixels (`|VelocityUv| * Size`).
	/// @param bDisoccluded        `true` when the depth test rejected the history.
	[[nodiscard]] virtual float ComputeHistoryWeightCpu(float VelocityPixels, bool bDisoccluded,
		const FTaaParams& TaaParams) const = 0;

	// ── The TAA GPU observables (W1B.3, APPENDED) ────────────────────────────────────────────────

	/// @brief The `R16G16B16A16_SFloat` history texture the LAST TAA frame resolved INTO.
	///
	/// Two of these exist (a ping-pong pair, so the pass never samples and writes one image in the same
	/// dispatch). This accessor names the one that holds the newest result -- which is also the image the
	/// Bloom / tone-map half of the chain consumes -- so a test can read it back and grade the resolve
	/// itself instead of inferring it from a tone-mapped 8-bit frame.
	/// @return `{}` when the last frame did not run TAA.
	[[nodiscard]] virtual FRHITextureHandle GetTaaColorTexture() const noexcept = 0;

	/// @brief The index (`0` / `1`) of the history texture `GetTaaColorTexture` currently names.
	[[nodiscard]] virtual std::uint32_t GetTaaHistoryIndex() const noexcept = 0;

	// ── The TSR + volume + lens reference half (W3.1, APPENDED at the very END of the interface) ───
	//
	// APPENDED for the same reason the W1B.3 block was: a virtual inserted anywhere above would shift the
	// vtable slot of every method declared after it. A caller that never asks for TSR / a volume blend /
	// the lens kernels never calls any of these.
	//
	// Each is the CPU mirror of a GPU formula that also ships as GLSL (the TSR kernel's own math, or the
	// `KPostProcessLensGlsl` snippet a consumer pass compiles), so the two halves can be graded against each
	// other instead of against a plausible restatement.

	/// @brief The shading-rejection test of one pixel (flicker detection + thin-geometry protection).
	///
	/// Mirrors `PostProcessTsrShadingRejection` in `KPostProcessTsrGlsl`.
	/// @param CurrentColor              The reconstructed current-frame colour of the pixel.
	/// @param HistoryColor              The reprojected history colour of the pixel.
	/// @param LowResolutionNeighbourhood The 3x3 neighbourhood the LOCAL CONTRAST is measured on (the thin-
	///                                  geometry signature). Fewer than 9 samples still works.
	/// @param TsrParams                 The thresholds / strength (see `FTsrAdvancedParams`).
	[[nodiscard]] virtual FTsrShadingRejection EvaluateTsrShadingRejectionCpu(
		const FVec3& CurrentColor, const FVec3& HistoryColor,
		std::span<const FVec3> LowResolutionNeighbourhood, const FTsrAdvancedParams& TsrParams) const = 0;

	/// @brief The 3x3 MAJORITY-VOTE denoise of a velocity field (`PostProcessTsrSmoothVelocity`'s mirror).
	///
	/// A neighbour whose velocity differs from the centre's by more than `OutlierPixels` (measured in PIXELS,
	/// hence `PixelScale`) does not count as agreement. Five or more agreeing neighbours make the centre
	/// trustworthy and the result is `mix(centre, coherentAverage, Strength)`; fewer make the CENTRE the
	/// outlier and the coherent neighbour average replaces it outright, so one broken velocity texel can
	/// never streak a history lookup while a real object boundary keeps its own motion.
	[[nodiscard]] virtual FVec2 SmoothReprojectionFieldCpu(const FVec2& CenterVelocity,
		std::span<const FVec2> NeighbourVelocities, const FVec2& PixelScale, float OutlierPixels,
		float Strength) const = 0;

	/// @brief The low-resolution -> target-resolution reconstruction at one target UV.
	///
	/// Mirrors `PostProcessTsrReconstruct` in `KPostProcessTsrGlsl`: the separable Catmull-Rom cubic folded
	/// into 3x3 BILINEAR taps (a partition of unity with the exact first moment, so a uniform image and a
	/// linear ramp both come through exactly) with clamp-to-edge addressing, blended against a plain bilinear
	/// fetch by `Sharpness`. The CPU version emulates the sampler exactly -- `x = Uv * Width - 0.5` clamped
	/// into `[0, Width - 1]`, then two texels and the fractional weight -- so a GPU readback can be compared
	/// against it directly.
	/// @param LowResolutionColor The internal image, row-major, `LowWidth * LowHeight` texels.
	/// @param TargetUv           The TARGET-resolution UV to reconstruct (texel centre = `(i + 0.5) / W`).
	[[nodiscard]] virtual FVec3 ReconstructTsrUpsampleCpu(std::span<const FVec3> LowResolutionColor,
		std::uint32_t LowWidth, std::uint32_t LowHeight, const FVec2& TargetUv,
		float Sharpness) const = 0;

	/// @brief The explicit PostProcessVolume blend (a pure function of its three arguments).
	///
	/// This is the cross-DLL face of the header's inline `EvaluatePostProcessVolumes`; the two are the same
	/// code, so a host never has to guess which copy a test graded.
	[[nodiscard]] virtual FPostProcessVolumeBlendResult EvaluatePostProcessVolumesCpu(const FVec3& CameraPos,
		std::span<const FPostProcessVolumeDesc> Volumes, const FPostProcessParams& BaseParams) const = 0;

	/// @brief The bilateral local-exposure GAIN of one pixel (the multiplier the colour is scaled by).
	///
	/// Mirrors `PostProcessLocalExposureGain` in `KPostProcessLensGlsl`: a bilateral (spatial gaussian x
	/// range gaussian in STOPS) average of `log2(luminance)`, then
	/// `gain = exp2(-DetailCompression * detail - HighlightTame * max(avg - HiPivot, 0)
	///              + ShadowLift * max(LoPivot - avg, 0))`, clamped to `[MinGain, MaxGain]`.
	/// @param CenterColor             The pixel's own linear HDR colour.
	/// @param Neighbourhood           The neighbourhood's colours (up to 9; the caller's order is irrelevant).
	/// @param NeighbourDistancePixels The matching distances, in pixels (parallel to `Neighbourhood`).
	[[nodiscard]] virtual float ComputeLocalExposureGainCpu(const FVec3& CenterColor,
		std::span<const FVec3> Neighbourhood, std::span<const float> NeighbourDistancePixels,
		const FLocalExposureParams& LocalExposureParams) const = 0;

	/// @brief The local-exposure-graded colour (`CenterColor * gain`), clamped to non-negative.
	[[nodiscard]] virtual FVec3 ApplyLocalExposureCpu(const FVec3& HdrColor,
		std::span<const FVec3> Neighbourhood, std::span<const float> NeighbourDistancePixels,
		const FLocalExposureParams& LocalExposureParams) const = 0;

	/// @brief The motion-blur reconstruction kernel of one pixel (offsets, weights, clamped length).
	///
	/// Mirrors `PostProcessMotionBlurWeight` in `KPostProcessLensGlsl`. The taps are symmetric about the
	/// pixel centre (`t_i = (i + 0.5) / N - 0.5`) and the weights sum to exactly `1`, so the kernel
	/// reproduces a linear gradient exactly -- which is what the acceptance suite asserts.
	[[nodiscard]] virtual FMotionBlurKernel ComputeMotionBlurKernelCpu(const FVec2& VelocityUv,
		std::uint32_t Width, std::uint32_t Height, const FMotionBlurParams& MotionBlurParams) const = 0;

	/// @brief The SIGNED circle of confusion of a view depth, in pixels (positive = in front of focus).
	///
	/// The thin-lens formula `c = (f / N) * f * |S2 - S1| / (S2 * (S1 - f))` in millimetres, converted to
	/// pixels through the sensor height and the render height, and clamped to `MaxCoCPixels`.
	[[nodiscard]] virtual float ComputeCircleOfConfusionPixelsCpu(float ViewDepthMeters,
		const FDepthOfFieldParams& DepthOfFieldParams, std::uint32_t ResolutionHeight) const = 0;

	/// @brief The hyperfocal distance in metres (`f^2 / (N * c) + f`), the focus distance at which
	///        everything from half of it to infinity is inside `AcceptableCoCPixels`.
	[[nodiscard]] virtual float ComputeHyperfocalDistanceMetersCpu(
		const FDepthOfFieldParams& DepthOfFieldParams, std::uint32_t ResolutionHeight) const = 0;

	// ── The TSR GPU observables (W3.1, APPENDED) ─────────────────────────────────────────────────

	/// @brief The `R16G16B16A16_SFloat` TSR image the LAST TSR frame resolved INTO (`{}` when none ran).
	///
	/// The TSR resolve is a ping-pong pair exactly like TAA's, and this names the newest half -- the image
	/// the Bloom / tone-map half of the chain consumes -- so a test can read the RESOLUTION back and grade
	/// the reconstruction itself instead of inferring it from an 8-bit frame.
	[[nodiscard]] virtual FRHITextureHandle GetTsrColorTexture() const noexcept = 0;

	/// @brief The index (`0` / `1`) of the TSR history texture `GetTsrColorTexture` currently names.
	[[nodiscard]] virtual std::uint32_t GetTsrHistoryIndex() const noexcept = 0;

	/// @brief The internal extent the module would render at, derived from `Params.Tsr.RenderScale`.
	[[nodiscard]] virtual std::uint32_t GetTsrInternalWidth() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetTsrInternalHeight() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the post-processing service (`nullptr` when not installed).
[[nodiscard]] inline IPostProcessService* GetPostProcess() noexcept
{
	return GetService<IPostProcessService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The standard GLSL a consumer pass prepends
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Binding-free GLSL: the tone curves, the soft-knee Bloom window, sRGB and the dither.
///
/// Nothing here declares a descriptor, so this half can be prepended to any kernel or fragment stage.
/// The functions are the SAME text the CPU reference implements (`Private/PostProcessMath.h`) and the
/// same text the plugin's own passes run, which is what keeps the three halves honest.
#include "Shaders/KPostProcessMathGlsl.glsl.h"

/// @brief The parameter block + the composed resolve / FXAA functions (declare ONE descriptor).
///
/// Declares ONE `std140` block at `set 0, binding 0` (the `FPostProcessGpuParams` mirror) and NOTHING
/// else, so a consumer binds one uniform buffer plus whichever textures its own pass wants and calls
/// these functions with those samplers as ARGUMENTS (never as a hidden global binding).
///
/// The block itself is NOT in this text: the snippet carries the single line `//@MAHO_UBO_BLOCK@` where
/// its hand-written `layout(...) uniform PostProcessBlock { ... } uPost;` used to be. That LINE is the
/// recorded POSITION of the declaration and nothing else -- `KPostProcessSnippetParts` below turns it into
/// a `BlockDeclaration` part at compile time, and `BuildPostProcessGlsl` hands that table to the renderer's
/// ONE assembler. A consumer therefore never splices anything by hand: it calls `BuildPostProcessGlsl`,
/// which OWNS the prologue, the math library and the declaration (and refuses a body that re-emits any of
/// the three).
#include "Shaders/KPostProcessGlsl.glsl.h"

/// @brief The blocks `KPostProcessGlsl` declares, in its `//@MAHO_UBO_BLOCK@` source order (one).
///
/// It is the MANIFEST of the snippet -- the text list the marker run is matched against -- and it is what
/// the DIAGNOSTIC-ONLY oracle splices. The production path (`KPostProcessSnippetParts`) consumes the SAME
/// list through `MarkedParts`, so the two can never disagree about which declaration is where.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KPostProcessGlslBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
}};

/// @brief `KPostProcessGlsl` as TYPED PARTS: `[head][PostProcessBlock][tail]` (`2 * 1 + 1`).
///
/// This is the migration of "the math snippet + the block it declares" in one line of data: the `uPost`
/// declaration is a `BlockDeclaration` element between the snippet's two text halves, at exactly the byte
/// position the marker occupies, computed at COMPILE time. Assembled, it is the snippet's own text with the
/// generated declaration where the hand-written one used to sit -- byte for byte what the pre-desc path
/// produced (the sandbox pins the digest of every program that contains it).
inline constexpr std::array<FShaderProgramPart, 3> KPostProcessSnippetParts =
	PostProcessDetail::MarkedParts(KPostProcessGlsl, KPostProcessGlslBlocks);

/// @brief The snippet as a desc of its own: a FRAGMENT (it carries no `#version`; a program's `Preamble`
///        owns the directive).
///
/// Grading it with the FRAGMENT checker at BUILD time is the proof of the responsibility split this batch
/// exists for: the snippet can never smuggle in a prologue, so a program that composes it cannot end up
/// with two `#version` lines.
inline constexpr FShaderProgramDesc KPostProcessSnippetDesc = {
	"PostProcess.Snippet",
	EShaderStageType::Compute,
	KPostProcessSnippetParts,
};

static_assert(CheckShaderFragmentDesc(KPostProcessSnippetDesc).IsLegal(),
	"`KPostProcessGlsl` is a FRAGMENT: its three parts are `[head][PostProcessBlock][tail]`, none before "
	"the `PostProcessBlock` declaration it owns, and NONE of them carries a `#version` -- the directive is "
	"the `Preamble` part of whatever program composes it");

// The marker count is a COMPILE-TIME property of the embedded snippet: a `KPostProcessGlsl.glsl` whose
// declaration was deleted without leaving the marker -- or whose marker was duplicated -- fails the build
// of every consumer, not the first frame. It is also the number of texts `MarkedParts` consumes, which is
// what proves the conversion can neither run out of markers nor leave one behind.
static_assert(PostProcessDetail::CountUboBlockMarkers(KPostProcessGlsl) == KPostProcessGlslBlocks.size(),
	"`KPostProcessGlsl` keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker -- the `PostProcessBlock` "
	"declaration -- and that line is the recorded position of that declaration: none means the .glsl lost "
	"it, two mean an ambiguous position");

/// @brief Binding-free GLSL: TSR's reconstruction, shading rejection and reprojection-field math (W3.1).
///
/// Requires `KPostProcessMathGlsl` for `PostProcessLuminance` (the plugin's own assembler prepends it, and so
/// must a consumer that calls these). Nothing here declares a descriptor, so the block can be prepended to
/// any kernel or fragment stage -- and the CPU mirrors in `Private/PostProcessMath.h` evaluate the SAME
/// expressions in the same order, which is what lets the acceptance suite compare a GPU readback with the
/// reference at 1e-4 instead of asserting a plausible trend.
#include "Shaders/KPostProcessTsrGlsl.glsl.h"

/// @brief Binding-free GLSL: the bilateral local exposure, the motion-blur kernel and the DOF CoC (W3.1).
///
/// Requires `KPostProcessMathGlsl` (for `PostProcessLuminance`). A consumer pass composes these: the
/// plugin's own chain never applies them, so a project that does not ask pays nothing for them.
#include "Shaders/KPostProcessLensGlsl.glsl.h"

/// @brief The stable program id of the consumer stage `BuildPostProcessGlsl` assembles.
inline constexpr std::string_view KPostProcessConsumerProgramId = "PostProcess.Consumer";

/// @brief The canonical consumer source: four responsibilities, FOUR PARTS, one assembler.
///
///     [Preamble  `#version 450\n`]
///     [SourceText `KPostProcessMathGlsl`]        the tone curves / sRGB / dither
///     [SourceText `[head]`][BlockDeclaration `PostProcessBlock`][SourceText `[tail]`]
///                                                the composed resolve / FXAA + its ONE declaration
///     [SourceText `Body`]                        the consumer's own kernel
///
/// Three things this function used to leave to its caller are now ITS OWN, and each one is a part whose
/// type the assembler validates:
///
///   1. the `#version` prologue -- a caller that prepends one is now `MultipleVersionDirectives`,
///   2. the shared math library -- a caller that appends it again is `DuplicatedPart` (identity) and, if it
///      copied the text instead, would still be a redeclaration only glslang would see; the point is that
///      the plugin no longer OFFERS a way to add it,
///   3. the `PostProcessBlock` declaration -- it is a `BlockDeclaration` at its position, so there is no
///      marker left in the assembled text to forget, duplicate or reorder.
///
/// @param Body   the stage's own GLSL. It must be a FRAGMENT (no `#version`) and must not re-state the math
///               library or the `uPost` declaration: that is exactly what the assembler refuses.
/// @param Stage  the stage the bytes compile as; it enters the desc (and, from F3 on, the cache key) and
///               does NOT influence the assembly.
/// @return `Body` wrapped in the prologue + math library + parameter block, through the ONE assembler.
[[nodiscard]] inline std::string BuildPostProcessGlsl(std::string_view Body,
	EShaderStageType Stage = EShaderStageType::Compute)
{
	// One local table, in byte order: the four responsibilities above, with the snippet's three parts in
	// the middle -- `1 + 1 + 3 + 1 == 6` elements, every one of them filled below. Nothing is concatenated
	// as text and nothing is spliced: the assembler walks this list.
	std::array<FShaderProgramPart, 6u> Parts{};
	std::size_t Cursor = 0u;
	PostProcessDetail::AppendParts(Parts, Cursor, PostProcessDetail::PreambleParts());
	PostProcessDetail::AppendParts(Parts, Cursor, PostProcessDetail::SourceParts(KPostProcessMathGlsl));
	PostProcessDetail::AppendParts(Parts, Cursor, KPostProcessSnippetParts);
	PostProcessDetail::AppendParts(Parts, Cursor, PostProcessDetail::SourceParts(Body));
	MAHO_CHECKF(Cursor == Parts.size(),
		"the consumer assembler's part table must be filled exactly: %zu of %zu parts were written",
		Cursor, Parts.size());

	const FShaderProgramDesc Desc{ KPostProcessConsumerProgramId, Stage, Parts };
	return AssembleShaderProgram(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc consumer assembly (oracle of `B3.C*`).
///
/// This is `BuildPostProcessGlsl` as it shipped before B3, VERBATIM: a `#version` typed here, the math
/// library appended here, the snippet appended here, and `SpliceUboBlocks` searching the assembled string
/// for the declaration's marker. It exists so the sandbox can compare the two PATHS -- the code the desc
/// replaced against the desc -- instead of comparing the desc with itself. Removal criterion: the batch
/// that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this together with them.
///
/// @param Body   the stage's own GLSL (one marker per parameter block it declares).
/// @param Blocks the generated blocks `Body` (and `KPostProcessGlsl`) declare, IN MARKER ORDER.
[[nodiscard]] inline std::string BuildPostProcessGlslLegacy(std::string_view Body,
	std::span<const PostProcessDetail::FUboBlock> Blocks)
{
	std::string Source;
	Source.reserve(std::char_traits<char>::length(KPostProcessMathGlsl)
		+ std::char_traits<char>::length(KPostProcessGlsl) + Body.size() + 16u);
	Source += "#version 450\n";
	Source += KPostProcessMathGlsl;
	Source += KPostProcessGlsl;
	Source += Body;
	PostProcessDetail::SpliceUboBlocks(Source, Blocks);
	return Source;
}

/// @overload
///
/// The common case: the body declares no parameter block of its own, so the only marker in the assembled
/// source is the `PostProcessBlock` one inside `KPostProcessGlsl`. **DIAGNOSTIC-ONLY** for the same reason
/// as the two-argument overload above.
[[nodiscard]] inline std::string BuildPostProcessGlslLegacy(std::string_view Body)
{
	return BuildPostProcessGlslLegacy(Body,
		std::span<const PostProcessDetail::FUboBlock>(KPostProcessGlslBlocks));
}

} // namespace Maho
