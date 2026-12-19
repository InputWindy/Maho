/// @file
/// @brief The GLSL bodies of the post-processing stages: the Bloom prefilter, the 13-tap downsample, the
///        9-tap tent upsample, the 64-bin histogram, the exposure adaptation, the tone-map resolve, the
///        FXAA resolve, the TAA resolve, the TSR resolve (W3.1), the lens composition (W3.1) and the two
///        fullscreen vertex stages.
///
/// Every source is assembled from the PUBLIC snippets in `PostProcess/IPostProcess.h`
/// (`KPostProcessMathGlsl` + `KPostProcessGlsl` + `KPostProcessTsrGlsl` + `KPostProcessLensGlsl`), so the
/// tone curves, the TSR reconstruction and the lens kernels a consumer calls are the exact bytes the
/// plugin's own passes call. A change to the Catmull-Rom weights therefore cannot desynchronise the plugin
/// from a game's custom pass -- they are literally the same text.
///
/// The plugin ships NO shader compiler and no third-party header: `IRenderService::CompileGlslStageToSpirv`
/// turns these strings into SPIR-V 1.3 at run time, which is why both device tracks (Mobile Vulkan 1.1
/// and Desktop/HighEnd) accept the bytecode.
#pragma once

#include <PostProcess/IPostProcess.h>

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace Maho::PostProcessShaders
{

/// @brief `PostProcess.BloomPrefilter`: soft-knee threshold + the KARIS AVERAGE, at half resolution.
///
/// The Karis average is the whole point of this pass: each output texel is the weighted average of four
/// bilinear taps with weights `1 / (1 + luminance)`. A sub-pixel 10,000-nit specular therefore
/// contributes a bounded amount of energy, instead of flickering as it crosses texel centres -- the
/// "firefly" artefact every naive threshold-and-blur bloom suffers from.
#include "Shaders/KBloomPrefilterBody.glsl.h"

/// @brief `PostProcess.BloomDownsample`: the Jimenez 13-tap dual filter, one level per dispatch.
#include "Shaders/KBloomDownsampleBody.glsl.h"

/// @brief `PostProcess.BloomUpsample`: the 9-tap tent filter, accumulated onto the finer downsample.
///
/// It reads TWO textures -- the coarser level it is expanding and this level's own downsample result --
/// and writes a THIRD, so no image is ever read and written in the same dispatch (which is what lets
/// every Bloom texture carry its own layout instead of a whole-image `GENERAL`).
#include "Shaders/KBloomUpsampleBody.glsl.h"

// WAVE 2C: the physically-based Bloom path (UE 5.6 Karis + exposure-domain threshold, convex upsample).
#include "Shaders/KBloomPrefilterPhysicalBody.glsl.h"
#include "Shaders/KBloomUpsamplePhysicalBody.glsl.h"

// WAVE 2C: the UE 5.6 two-bucket histogram and the exact eye adaptation.
#include "Shaders/KHistogramUeBody.glsl.h"
#include "Shaders/KExposureAdaptUeBody.glsl.h"

// WAVE 2C: the ACES 32^3 LUT bake and the LUT-sampling tone map.
#include "Shaders/KCombineLutBody.glsl.h"
#include "Shaders/KToneMapLutFragmentBody.glsl.h"

/// @brief `PostProcess.LumHistogram`: the 64-bin `log2` luminance histogram, shared-memory reduced.
///
/// One workgroup covers a 16x16 pixel tile: every invocation bins ONE pixel into a `shared uint[64]`
/// with an atomic, and the tile is then flushed with 64 global atomics instead of 256. A 1080p frame
/// therefore issues ~0.5M shared atomics and ~8K global ones -- the difference between a histogram that
/// costs 0.2 ms and one that costs 1.5 ms.
///
/// The kernel only ADDS. The adapt pass zeroes the 64 bins at the end of the frame, which is what lets
/// the whole exposure loop stay inside one command list with no CPU round trip.
#include "Shaders/KHistogramBody.glsl.h"

/// @brief `PostProcess.ExposureAdapt`: percentile rejection + eye adaptation + histogram reset.
///
/// One workgroup; invocation 0 walks the 64 bins. The walk is 64 iterations -- cheaper than any
/// parallel prefix sum once the dispatch and the barrier are counted -- and it is the only place the
/// `LowPercent` / `HighPercent` window is applied. The result is written straight into the persistent
/// `ExposureBuffer` the tone mapper reads, so nothing is ever copied back to the CPU.
#include "Shaders/KExposureAdaptBody.glsl.h"

// ── The compute-side helpers the four Bloom bodies call (declared in the public snippet) ─────────
// `PostProcessDownsample13` / `PostProcessUpsampleTent` live in `Private/PostProcessShaders.h`
// because only the plugin's own Bloom passes use them; a consumer that samples the finished Bloom
// needs none of them.

/// @brief The fullscreen triangle (Vulkan NDC: x right, y down, `z = 0`).
#include "Shaders/KFullscreenVertexBody.glsl.h"

/// @brief `PostProcess.ToneMap`: exposure + Bloom composite + grade + sRGB, luma packed into alpha.
///
/// The alpha channel carries the FXAA luma (`0.299 R + 0.587 G + 0.114 B` of the ENCODED pixel), so the
/// FXAA pass does zero extra luminance work -- it fetches nine alpha values and never touches RGB until
/// the final tap.
#include "Shaders/KToneMapFragmentBody.glsl.h"

/// @brief `PostProcess.FXAA`: the 3.11 Quality resolve over the graded LDR image.
#include "Shaders/KFxaaFragmentBody.glsl.h"

// ── The TAA resolve (W1B.3) ───────────────────────────────────────────────────────────────────────
//
// THE WHOLE POINT: this pass is what turns "one sample per pixel per frame" into an anti-aliased image.
// The renderer offsets the projection by a fraction of a pixel every frame (the Halton jitter), so each
// frame samples the scene at a DIFFERENT sub-pixel position; this kernel integrates those samples over
// time, and it does so without smearing, which is the part a naive `mix(history, current)` gets wrong:
//
//   1. REPROJECTION. A pixel must be compared with the history of the SAME SURFACE POINT, not the same
//      screen position. The depth buffer + `CurrInvViewProj` + `PrevViewProj` give exactly that for a
//      static scene (the alternative -- a velocity buffer -- is consumed when the frame provides one,
//      because a skinned / dynamic object's motion is NOT derivable from depth alone). `CurrInvViewProj`
//      and `PrevViewProj` are the UNJITTERED matrices (`ClipToPrevClip` in UE 5.6): the current pixel is
//      un-jittered for the world reconstruction, the previous projection is NOT re-jittered, and the
//      history lookup is `HistoryUv = Uv + (PrevUnjitteredUv - CurrUnjitteredUv)` on the FIXED output
//      pixel grid. A static camera therefore degenerates to `HistoryUv == Uv` exactly -- the historical
//      `+ PrevJitterPixels` term was a half-pixel drift. A 3x3 Reverse-Z maximum DILATES the closest
//      depth and its motion onto a 1px foreground/background outline (`Depth == 0` is the sky, not "no
//      history"); an all-background neighbourhood re-projects the far plane instead of clearing history.
//   2. VARIANCE CLIPPING in YCoCg, in the REVERSIBLE KARIS compressed domain (`C / (1 + max(Y, 0))`,
//      exactly inverted after the blend). The history is clamped into the 3x3 current neighbourhood's
//      `mean +/- Gamma * sigma` box intersected with its min/max AABB, and the compressed domain stops
//      a 1000-nit sample from dominating the temporal average. That is what makes a moving object's
//      trailing edge stop being a ghost: a history sample that is no longer in the neighbourhood cannot
//      survive the clamp.
//   3. DISOCCLUSION REJECTION. When the reprojected position's depth disagrees with this pixel's depth by
//      more than `DisocclusionDepthThreshold`, the history belongs to a surface that is no longer
//      visible (a newly revealed region), so the history weight collapses to `HistoryWeightMin`. Two
//      VALID foreground depths are required: a foreground/background contour is a sub-pixel edge and is
//      left to the variance clip rather than dropping the history.
//   4. SPEED-WEIGHTED HISTORY. The faster the pixel moves, the less it remembers (the UE
//      `WeightClampingPixelSpeed` curve), so a fast pan does not leave a long trail.
//   5. The 5-tap Catmull-Rom history tap. A plain bilinear fetch of a reprojected history loses high
//      frequencies every frame (the image "melts"); the Catmull-Rom weights recover the sharpness.

/// @brief The binding-free TAA math: YCoCg and the 5-tap Catmull-Rom history fetch.
#include "Shaders/KTaaMathGlsl.glsl.h"

/// @brief `PostProcess.Taa`: the temporal resolve, `R16G16B16A16_SFloat` history ping-pong.
///
/// One dispatch. It reads the HDR scene colour, the depth buffer (and the velocity buffer when the frame
/// supplied one) and the PREVIOUS history image, and writes the resolved image into the OTHER history
/// image -- so the two images are swapped every frame and no image is ever sampled and written at once.
///
/// The reset path (`uTaaMisc.y > 0.5`) is the ONLY path that writes the current frame straight through
/// without reading the history: that is what makes the first frame, a resolution change and a scene cut
/// produce a correct image instead of a blend with uninitialised memory. A `Depth == 0` background pixel
/// is NOT a reset: it takes part in the temporal resolve through the depth dilation / far-plane
/// re-projection above, which is what lets a 1px outline anti-alias over time.
#include "Shaders/KTaaComputeBody.glsl.h"

// ── The geometric kernels: the 13-tap downsample and the 9-tap tent upsample ─────────────────────

/// @brief The 13-tap dual-filter downsample (Jimenez, COD:AW) -- the weights sum to exactly 1.
///
/// Four taps at `+/-0.5` texel carry `0.125` each (they are the bilinear 2x2 averages), and the twelve
/// `+/-1.0` taps fold into four `0.03125` corner groups. The result is a proper band-limited 2x
/// reduction: a 4x4 box would alias, a 2x2 box would ring.
#include "Shaders/KDownsample13Glsl.glsl.h"

/// @brief The 9-tap tent upsample (weights `4, 2, 2, 2, 2, 1, 1, 1, 1` over 16).
#include "Shaders/KUpsampleTentGlsl.glsl.h"

// ── The TSR resolve (W3.1) ─────────────────────────────────────────────────────────────────────────
//
// WHAT THIS PASS ADDS OVER TAA, in one line each:
//   1. It consumes a LOW-RESOLUTION internal image and reconstructs the TARGET resolution from it (the
//      `PostProcessTsrReconstruct` 5-tap Catmull-Rom in `KPostProcessTsrGlsl`), which is the "super"
//      in temporal super resolution: the renderer shades a quarter of the pixels, the resolve pays for
//      the rest with a history that is already full resolution.
//   2. It REJECTS a history whose SHADING changed while the depth did not (the ghost a depth-only TAA
//      cannot see), and it damps that rejection on a high-contrast (thin) neighbourhood so a railing or a
//      hair card keeps its anti-aliasing instead of flickering.
//   3. It SMOOTHS the reprojection field with an outlier-rejecting 3x3 average, so one broken velocity
//      texel cannot streak an entire pixel.
//
// Everything else (the jitter cancellation, the depth reprojection, the neighbourhood variance clip, the
// speed-weighted history, the 5-tap Catmull-Rom history fetch) is the SAME math `PostProcess.Taa` runs,
// which is why `KTaaMathGlsl` is prepended verbatim instead of being re-spelled here.

/// @brief The binding-free TSR math plus the uniform block and the resolve's `main()`.
#include "Shaders/KTsrComputeBody.glsl.h"

/// @brief The `PostProcess.Lens` compute body: one pass that composes the three lens kernels (W3.1).
///
/// The plugin's OWN chain never records it -- the three kernels are opt-in and a caller that enables none
/// of them must not pay a pass for it -- so this body exists for a consumer (and for the acceptance suite,
/// which compiles it through the renderer's bridge to prove the snippet and this wiring are valid GLSL).
/// It declares three sampled textures, ONE storage image (`binding 20`) and the `PostProcessBlock` uniform
/// the math snippet already owns, which is exactly the shape `IPostProcessService` documents.
#include "Shaders/KLensComputeBody.glsl.h"

// ═══════════════════════════════════════════════════════════════════════════════════════════════════
// A) The parameter-block MANIFESTS: one list per SOURCE, in that source's marker order
// ═══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `Private/Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin binds.
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits each of them at BUILD time, from ONE
// std140 / std430 pass, as three things at once: the C++ offsets `IPostProcess.h` pins against
// `offsetof`, the `K<Prefix>Binding` / `K<Prefix>Set` numbers the module's bind calls read, and the
// `K<Prefix>BlockGlsl` text a program splices.
//
// Each `.glsl` keeps one `//@MAHO_UBO_BLOCK@` line at exactly the position its hand-written
// `layout(...) <Block> { ... } <inst>;` used to occupy. That line is the DECLARATION'S RECORDED POSITION,
// not an instruction to search anything: `PostProcessDetail::MarkedParts` turns `(literal, list)` into
// typed `BlockDeclaration` elements ONCE, at compile time, when a program's static part table is built.
//
// WHY THERE ARE TWO FAMILIES OF LIST
//   * the WHOLE-SOURCE lists below (`KBloomUpsampleBlocks`, `KHistogramBlocks`, `KExposureAdaptBlocks`,
//     `KToneMapBlocks`, `KLensBlocks`) are the pre-existing manifests of an ENTIRE assembled source --
//     `KPostProcessGlsl`'s marker first, then the body's. They are the input of the retained
//     DIAGNOSTIC-ONLY oracle, which must splice exactly what the old code spliced, in exactly that order.
//   * the PER-BODY lists (`K...BodyBlocks`) are what the PRODUCTION descs use, because a body's markers
//     belong to the body's OWN part table: the snippet's `PostProcessBlock` is already a typed element of
//     `KPostProcessSnippetParts` (`IPostProcess.h`), so a body may never claim it.
//   The `static_assert`s after them pin the second family to the first, entry for entry, so the two
//   spellings cannot drift -- which is the only cost of keeping the oracle verbatim.

/// @brief The blocks the Bloom UPSAMPLE source declares, in source order: the frame block, then the push.
///
/// **DIAGNOSTIC-ONLY** (oracle input): the frame block comes first because `KPostProcessGlsl` is the head
/// of that source and `KUpsamplePushBlockGlsl`'s marker sits inside `KBloomUpsampleBody`.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KBloomUpsampleBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
	{ PostProcessDetail::KUpsamplePushBlockGlsl },
}};

/// @brief The histogram source: the frame block, then the `binding 12` histogram SSBO.
/// **DIAGNOSTIC-ONLY** (oracle input).
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KHistogramBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
}};

/// @brief The adapt source: the frame block, the histogram (slot 12) and the exposure state (slot 13).
///
/// `KExposureAdaptBody` declares its two SSBOs in that order, which is why this list is
/// `HistogramBuffer` -> `ExposureBuffer` and not the other way round. **DIAGNOSTIC-ONLY** (oracle input).
inline constexpr std::array<PostProcessDetail::FUboBlock, 3> KExposureAdaptBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
	{ PostProcessDetail::KExposureBufferBlockGlsl },
}};

/// @brief The tone mapping source: the frame block, the physical-Bloom controls and the `readonly`
///        exposure row at slot 12. **DIAGNOSTIC-ONLY** (oracle input).
///
/// WAVE 2C appended the `BloomAdvancedBlock` marker before the exposure row in
/// `KToneMapFragmentBody`, so this list (in source order) gained an entry in the MIDDLE.
inline constexpr std::array<PostProcessDetail::FUboBlock, 3> KToneMapBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
	{ PostProcessDetail::KBloomAdvancedBlockGlsl },
	{ PostProcessDetail::KExposureReadBufferBlockGlsl },
}};

/// @brief The TAA resolve declares its OWN block and no `PostProcessBlock` at all.
///
/// It also does not include `KPostProcessGlsl`, so `KTaaBlockGlsl` is the only marker in the source. This
/// list therefore serves BOTH paths unchanged: it is already a single-source manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KTaaBlocks = {{
	{ PostProcessDetail::KTaaBlockGlsl },
}};

/// @brief The TSR resolve declares its OWN block and no `PostProcessBlock` at all.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KTsrBlocks = {{
	{ PostProcessDetail::KTsrBlockGlsl },
}};

/// @brief The lens composition: the frame block at slot 0 AND its own block at slot 1.
///
/// Both are UNIFORM blocks, so this is the one source of the plugin that declares two of them -- and it is
/// also the reason `LensBlock` had to be generated with a literal `binding = 1` rather than the assembler's
/// `GD_UBO_BINDING` macro: two macro definitions in one preprocessed source cannot disagree, but they are
/// harder to read than the two literal numbers the descriptor-set convention already freezes.
/// **DIAGNOSTIC-ONLY** (oracle input).
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KLensBlocks = {{
	{ PostProcessDetail::KPostProcessBlockGlsl },
	{ PostProcessDetail::KLensBlockGlsl },
}};

/// @brief The blocks `KBloomUpsampleBody` declares (its ONE push constant) -- the PRODUCTION manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KBloomUpsampleBodyBlocks = {{
	{ PostProcessDetail::KUpsamplePushBlockGlsl },
}};

/// @brief The blocks `KHistogramBody` declares (the `binding 12` histogram SSBO) -- PRODUCTION manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KHistogramBodyBlocks = {{
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
}};

/// @brief The blocks `KExposureAdaptBody` declares, in its own order -- PRODUCTION manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KExposureAdaptBodyBlocks = {{
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
	{ PostProcessDetail::KExposureBufferBlockGlsl },
}};

/// @brief The blocks `KToneMapFragmentBody` declares (physical-Bloom controls, then the `readonly`
///        exposure row at slot 12) -- PRODUCTION manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KToneMapBodyBlocks = {{
	{ PostProcessDetail::KBloomAdvancedBlockGlsl },
	{ PostProcessDetail::KExposureReadBufferBlockGlsl },
}};

/// @brief The block `KLensComputeBody` declares (`LensBlock`, slot 1) -- PRODUCTION manifest.
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KLensBodyBlocks = {{
	{ PostProcessDetail::KLensBlockGlsl },
}};

// ── WAVE 2C production manifests: the six new programs' body markers, in source order ──────────

/// @brief `KBloomPrefilterPhysicalBody`: BloomAdvancedBlock, then the readonly exposure row.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KBloomPrefilterPhysicalBodyBlocks = {{
	{ PostProcessDetail::KBloomAdvancedBlockGlsl },
	{ PostProcessDetail::KExposureReadBufferBlockGlsl },
}};

/// @brief `KBloomUpsamplePhysicalBody`: BloomAdvancedBlock (scatter + radius controls).
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KBloomUpsamplePhysicalBodyBlocks = {{
	{ PostProcessDetail::KBloomAdvancedBlockGlsl },
}};

/// @brief `KHistogramUeBody`: ExposureAdvancedBlock, then the histogram SSBO.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KHistogramUeBodyBlocks = {{
	{ PostProcessDetail::KExposureAdvancedBlockGlsl },
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
}};

/// @brief `KExposureAdaptUeBody`: ExposureAdvancedBlock, histogram, then the read-write exposure row.
inline constexpr std::array<PostProcessDetail::FUboBlock, 3> KExposureAdaptUeBodyBlocks = {{
	{ PostProcessDetail::KExposureAdvancedBlockGlsl },
	{ PostProcessDetail::KHistogramBufferBlockGlsl },
	{ PostProcessDetail::KExposureBufferBlockGlsl },
}};

/// @brief `KCombineLutBody`: ColorGradingBlock (slot 0; no `uPost` in this pipeline).
inline constexpr std::array<PostProcessDetail::FUboBlock, 1> KCombineLutBodyBlocks = {{
	{ PostProcessDetail::KColorGradingBlockGlsl },
}};

/// @brief `KToneMapLutFragmentBody`: BloomAdvancedBlock, then the readonly exposure row.
inline constexpr std::array<PostProcessDetail::FUboBlock, 2> KToneMapLutBodyBlocks = {{
	{ PostProcessDetail::KBloomAdvancedBlockGlsl },
	{ PostProcessDetail::KExposureReadBufferBlockGlsl },
}};

// The two families agree, entry for entry: the production list IS the tail of the whole-source list (the
// head of each of those is the `PostProcessBlock` that `KPostProcessSnippetParts` already owns). A change
// to one manifest that is not made to the other fails THIS build instead of splicing a different
// declaration into a shader.
static_assert(KBloomUpsampleBlocks[0].Glsl == KPostProcessGlslBlocks[0].Glsl
		&& KBloomUpsampleBlocks[1].Glsl == KBloomUpsampleBodyBlocks[0].Glsl,
	"`KBloomUpsampleBody` declares the frame block's slot through the snippet and its OWN push constant: the "
	"production manifest must be that source's declarations in the same order");
static_assert(KHistogramBlocks[0].Glsl == KPostProcessGlslBlocks[0].Glsl
		&& KHistogramBlocks[1].Glsl == KHistogramBodyBlocks[0].Glsl,
	"`KHistogramBody` declares the histogram SSBO; `KPostProcessGlsl` (its head) declares the frame block");
static_assert(KExposureAdaptBlocks[0].Glsl == KPostProcessGlslBlocks[0].Glsl
		&& KExposureAdaptBlocks[1].Glsl == KExposureAdaptBodyBlocks[0].Glsl
		&& KExposureAdaptBlocks[2].Glsl == KExposureAdaptBodyBlocks[1].Glsl,
	"`KExposureAdaptBody` declares TWO blocks in source order (histogram, then the read-write exposure "
	"row): the production manifest is that pair, and the frame block belongs to its head");
static_assert(KToneMapBlocks[0].Glsl == KPostProcessGlslBlocks[0].Glsl
		&& KToneMapBlocks[1].Glsl == KToneMapBodyBlocks[0].Glsl
		&& KToneMapBlocks[2].Glsl == KToneMapBodyBlocks[1].Glsl,
	"`KToneMapFragmentBody` declares the physical-Bloom controls and then the READONLY exposure row at "
	"slot 12 -- not the adapt pass's read-write row at slot 13, which is why it has its own `.block`");
static_assert(KLensBlocks[0].Glsl == KPostProcessGlslBlocks[0].Glsl
		&& KLensBlocks[1].Glsl == KLensBodyBlocks[0].Glsl,
	"`KLensComputeBody` declares `LensBlock` at slot 1, next to the frame block at slot 0 that "
	"`KPostProcessGlsl` owns: the lens composition is the ONE source with two uniform slots");

// ═══════════════════════════════════════════════════════════════════════════════════════════════════
// B) The seventeen programs (the eleven pre-WAVE-2C docs refer to, plus the six WAVE 2C programs):
//    ONE `FShaderProgramDesc` each, and the ONLY assembler that turns them to bytes
// ═══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT CHANGED (a data change, not a refactor)
//   Before this batch every one of these builders was a `+` chain plus a `find` per block: the `#version`
//   line was typed at each of the eleven sites, the math library was appended at each site (or, for the
//   TAA / TSR resolves, deliberately NOT appended -- which is exactly the freedom that produced this
//   plugin's three "the caller injected it again" bugs), and the block positions were whatever markers the
//   concatenation happened to produce. Now a source is DATA:
//
//     `[Preamble][SourceText]...[BlockDeclaration]...`, ONE ordered list, walked by
//     `AssembleShaderProgram` (`Render/ShaderProgramDesc.h`), which refuses a second `#version`, a second
//     copy of the same literal, a `Preamble` that is not the program's first part, and a block with no
//     text. Every desc below additionally `static_assert`s its own legality, so a malformed program fails
//     the BUILD of every consumer rather than the first frame that needs the kernel.
//
// WHY THE TABLES ARE `inline constexpr`
//   Every part of every one of these programs is an embedded literal (a `.glsl` body, the prologue, a
//   generated `K<Prefix>BlockGlsl`), so `MarkedParts` / `JoinParts` are constant expressions and the desc
//   is a BUILD-time fact. Nothing here generates GLSL text at run time -- that is what makes the
//   `static_assert`s possible at all.
//
// THE BYTE FOR BYTE RECONCILIATION
//   Each builder keeps a `...Legacy()` sibling holding the PRE-DESC code verbatim (DIAGNOSTIC-ONLY), and
//   `Samples/Sandbox/Private/B3_PostProcessTests.h` asserts -- for every one of the eleven -- that the two
//   paths produce the same LENGTH, the same BYTES and the same SHA-256, plus the digest the migration was
//   proved against offline. The oracle exists so the comparison is between two PATHS, not two spellings of
//   the desc.

// ── 1) `PostProcess.BloomPrefilter` ────────────────────────────────────────────────────────────────

/// @brief The parts of the Bloom prefilter, in byte order.
///
/// `[Preamble][math][snippet head][PostProcessBlock][snippet tail][downsample13][tent][body]`. The three
/// Bloom bodies call `PostProcessDownsample13` / `PostProcessUpsampleTent`, so both helpers are parts of
/// their own (they were a `std::string` concatenation before, i.e. the CALLER decided whether they were
/// present -- and a caller that forgot one got a `no matching function` from glslang instead of a build
/// failure).
inline constexpr auto KBloomPrefilterProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KDownsample13Glsl),
	PostProcessDetail::SourceParts(KUpsampleTentGlsl),
	PostProcessDetail::SourceParts(KBloomPrefilterBody));

/// @brief THE description of `PostProcess.BloomPrefilter` (compute, half resolution).
inline constexpr FShaderProgramDesc KBloomPrefilterProgramDesc = {
	"PostProcess.BloomPrefilter",
	EShaderStageType::Compute,
	KBloomPrefilterProgramParts,
};

static_assert(CheckShaderProgramDesc(KBloomPrefilterProgramDesc).IsLegal(),
	"`PostProcess.BloomPrefilter` must satisfy the assembly contract at BUILD time: ONE `Preamble` first, "
	"ONE `#version`, the math library once, and the frame block at its position");

/// @brief The Bloom prefilter source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildBloomPrefilterSource()
{
	return AssembleShaderProgram(KBloomPrefilterProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc Bloom prefilter (oracle of `B3.A1`).
[[nodiscard]] inline std::string BuildBloomPrefilterSourceLegacy()
{
	return BuildPostProcessGlslLegacy(std::string(KDownsample13Glsl) + KUpsampleTentGlsl
		+ KBloomPrefilterBody);
}

// ── 2) `PostProcess.BloomDownsample` ───────────────────────────────────────────────────────────────

/// @brief The parts of the Bloom downsample (`[Preamble][math][snippet][downsample13][tent][body]`).
inline constexpr auto KBloomDownsampleProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KDownsample13Glsl),
	PostProcessDetail::SourceParts(KUpsampleTentGlsl),
	PostProcessDetail::SourceParts(KBloomDownsampleBody));

/// @brief THE description of `PostProcess.BloomDownsample` (compute, one level per dispatch).
inline constexpr FShaderProgramDesc KBloomDownsampleProgramDesc = {
	"PostProcess.BloomDownsample",
	EShaderStageType::Compute,
	KBloomDownsampleProgramParts,
};

static_assert(CheckShaderProgramDesc(KBloomDownsampleProgramDesc).IsLegal(),
	"`PostProcess.BloomDownsample` must satisfy the assembly contract at BUILD time");

/// @brief The Bloom downsample source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildBloomDownsampleSource()
{
	return AssembleShaderProgram(KBloomDownsampleProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc Bloom downsample (oracle of `B3.A2`).
[[nodiscard]] inline std::string BuildBloomDownsampleSourceLegacy()
{
	return BuildPostProcessGlslLegacy(std::string(KDownsample13Glsl) + KUpsampleTentGlsl
		+ KBloomDownsampleBody);
}

// ── 3) `PostProcess.BloomUpsample` ─────────────────────────────────────────────────────────────────

/// @brief The parts of the Bloom upsample: the body's push constant is a `BlockDeclaration` PART.
///
/// This is the first program of the plugin whose body declares something: the per-level weight is a push
/// constant (`KBloomUpsampleBody`'s marker), so `MarkedParts` splits that body into
/// `[head][UpsamplePush][tail]` and the declaration sits between them -- at its position, decided by the
/// list, with no `find` anywhere in the assembled text.
inline constexpr auto KBloomUpsampleProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KDownsample13Glsl),
	PostProcessDetail::SourceParts(KUpsampleTentGlsl),
	PostProcessDetail::MarkedParts(KBloomUpsampleBody, KBloomUpsampleBodyBlocks));

/// @brief THE description of `PostProcess.BloomUpsample` (compute; frame block + push constant).
inline constexpr FShaderProgramDesc KBloomUpsampleProgramDesc = {
	"PostProcess.BloomUpsample",
	EShaderStageType::Compute,
	KBloomUpsampleProgramParts,
};

static_assert(CheckShaderProgramDesc(KBloomUpsampleProgramDesc).IsLegal(),
	"`PostProcess.BloomUpsample` must satisfy the assembly contract at BUILD time: two block declarations "
	"(the frame block from the snippet, the push constant from the body), each at its own position");

/// @brief The Bloom upsample source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildBloomUpsampleSource()
{
	return AssembleShaderProgram(KBloomUpsampleProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc Bloom upsample (oracle of `B3.A3`).
///
/// It passes the WHOLE-SOURCE manifest, in the order the old `BuildPostProcessGlsl(Body, Blocks)` consumed
/// it: the frame block for the snippet's marker, then the push constant for the body's.
[[nodiscard]] inline std::string BuildBloomUpsampleSourceLegacy()
{
	return BuildPostProcessGlslLegacy(std::string(KDownsample13Glsl) + KUpsampleTentGlsl
			+ KBloomUpsampleBody,
		std::span<const PostProcessDetail::FUboBlock>(KBloomUpsampleBlocks));
}

// ── 4) `PostProcess.LumHistogram` ──────────────────────────────────────────────────────────────────

/// @brief The parts of the 64-bin histogram (`[Preamble][math][snippet][body head][histogram][tail]`).
inline constexpr auto KHistogramProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KHistogramBody, KHistogramBodyBlocks));

/// @brief THE description of `PostProcess.LumHistogram` (compute).
inline constexpr FShaderProgramDesc KHistogramProgramDesc = {
	"PostProcess.LumHistogram",
	EShaderStageType::Compute,
	KHistogramProgramParts,
};

static_assert(CheckShaderProgramDesc(KHistogramProgramDesc).IsLegal(),
	"`PostProcess.LumHistogram` must satisfy the assembly contract at BUILD time");

/// @brief The histogram source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildHistogramSource()
{
	return AssembleShaderProgram(KHistogramProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc histogram (oracle of `B3.A4`).
[[nodiscard]] inline std::string BuildHistogramSourceLegacy()
{
	return BuildPostProcessGlslLegacy(KHistogramBody,
		std::span<const PostProcessDetail::FUboBlock>(KHistogramBlocks));
}

// ── 5) `PostProcess.ExposureAdapt` ─────────────────────────────────────────────────────────────────

/// @brief The parts of the adapt pass: its body declares TWO SSBOs, so it contributes FIVE parts.
///
/// `[Preamble][math][snippet][head][HistogramBuffer][\n][ExposureBuffer][tail]` -- the two declarations are
/// adjacent in the source, which is exactly what the two consecutive marker lines recorded. Neither the
/// order nor the adjacency is expressed by text any more: `KExposureAdaptBodyBlocks` is a two-entry list
/// and `MarkedParts` interleaves it.
inline constexpr auto KExposureAdaptProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KExposureAdaptBody, KExposureAdaptBodyBlocks));

/// @brief THE description of `PostProcess.ExposureAdapt` (compute; frame block + 2 SSBOs).
inline constexpr FShaderProgramDesc KExposureAdaptProgramDesc = {
	"PostProcess.ExposureAdapt",
	EShaderStageType::Compute,
	KExposureAdaptProgramParts,
};

static_assert(CheckShaderProgramDesc(KExposureAdaptProgramDesc).IsLegal(),
	"`PostProcess.ExposureAdapt` must satisfy the assembly contract at BUILD time: the frame block, the "
	"histogram (slot 12) and the exposure state (slot 13), all three at their positions");

/// @brief The adapt source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildExposureAdaptSource()
{
	return AssembleShaderProgram(KExposureAdaptProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc adapt pass (oracle of `B3.A5`).
[[nodiscard]] inline std::string BuildExposureAdaptSourceLegacy()
{
	return BuildPostProcessGlslLegacy(KExposureAdaptBody,
		std::span<const PostProcessDetail::FUboBlock>(KExposureAdaptBlocks));
}

// ── 6) `PostProcess.FullscreenVertex` ──────────────────────────────────────────────────────────────

/// @brief The fullscreen-triangle VERTEX stage: TWO parts, and the plugin's only block-free program.
///
/// There is no math library and no parameter block here -- the stage writes `gl_Position` from
/// `gl_VertexIndex` and nothing else -- so the desc is `[Preamble][body]` and the assembler's rule "the
/// `Preamble` is the first part" is the whole contract. Before the migration this builder spelled its own
/// `"#version 450\n"` inline, which is the exact pattern that let a second prologue appear elsewhere.
inline constexpr auto KFullscreenVertexProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KFullscreenVertexBody));

/// @brief THE description of `PostProcess.FullscreenVertex` (vertex stage, no descriptors).
inline constexpr FShaderProgramDesc KFullscreenVertexProgramDesc = {
	"PostProcess.FullscreenVertex",
	EShaderStageType::Vertex,
	KFullscreenVertexProgramParts,
};

static_assert(CheckShaderProgramDesc(KFullscreenVertexProgramDesc).IsLegal(),
	"`PostProcess.FullscreenVertex` must satisfy the assembly contract at BUILD time: two parts, the "
	"`Preamble` first and the body second");

/// @brief The fullscreen vertex source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildFullscreenVertexSource()
{
	return AssembleShaderProgram(KFullscreenVertexProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc fullscreen vertex stage (oracle of `B3.A6`).
[[nodiscard]] inline std::string BuildFullscreenVertexSourceLegacy()
{
	return std::string("#version 450\n") + KFullscreenVertexBody;
}

// ── 7) `PostProcess.ToneMap` ──────────────────────────────────────────────────────────────────────

/// @brief The parts of the tone-map FRAGMENT stage: the readonly exposure row is a part of its own.
inline constexpr auto KToneMapProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KToneMapFragmentBody, KToneMapBodyBlocks));

/// @brief THE description of `PostProcess.ToneMap` (FRAGMENT stage; the stage field is not cosmetic).
inline constexpr FShaderProgramDesc KToneMapProgramDesc = {
	"PostProcess.ToneMap",
	EShaderStageType::Fragment,
	KToneMapProgramParts,
};

static_assert(CheckShaderProgramDesc(KToneMapProgramDesc).IsLegal(),
	"`PostProcess.ToneMap` must satisfy the assembly contract at BUILD time, as a FRAGMENT stage: the "
	"fragment prologue is the `Preamble` part like any other program's");

/// @brief The tone-map fragment source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildToneMapFragmentSource()
{
	return AssembleShaderProgram(KToneMapProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc tone mapping stage (oracle of `B3.A7`).
[[nodiscard]] inline std::string BuildToneMapFragmentSourceLegacy()
{
	return BuildPostProcessGlslLegacy(KToneMapFragmentBody,
		std::span<const PostProcessDetail::FUboBlock>(KToneMapBlocks));
}

// ── 8) `PostProcess.FXAA` ─────────────────────────────────────────────────────────────────────────

/// @brief The parts of the FXAA FRAGMENT stage: the body declares NO block, so it is ONE `SourceText`.
///
/// That is the interesting case for the contract: this program's three parts are the prologue, the math
/// library and the snippet (with its frame block), plus one body -- so `KPostProcessGlsl`'s declaration is
/// the ONLY descriptor and it arrives through `KPostProcessSnippetParts`, never through a splice here.
inline constexpr auto KFxaaProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KFxaaFragmentBody));

/// @brief THE description of `PostProcess.FXAA` (FRAGMENT stage; one uniform block, no SSBO).
inline constexpr FShaderProgramDesc KFxaaProgramDesc = {
	"PostProcess.FXAA",
	EShaderStageType::Fragment,
	KFxaaProgramParts,
};

static_assert(CheckShaderProgramDesc(KFxaaProgramDesc).IsLegal(),
	"`PostProcess.FXAA` must satisfy the assembly contract at BUILD time");

/// @brief The FXAA fragment source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildFxaaFragmentSource()
{
	return AssembleShaderProgram(KFxaaProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc FXAA stage (oracle of `B3.A8`).
[[nodiscard]] inline std::string BuildFxaaFragmentSourceLegacy()
{
	return BuildPostProcessGlslLegacy(KFxaaFragmentBody);
}

// ── 9) `PostProcess.Taa` ──────────────────────────────────────────────────────────────────────────

/// @brief The TAA resolve: the plugin's ONE program that DELIBERATELY omits `KPostProcessGlsl`.
///
/// Its uniform block is its OWN (`FTaaGpuParams` at `binding 0`), because the frozen post-process block
/// cannot carry two 64-byte matrices and pinning it is what keeps every pre-existing consumer valid. That
/// decision is now VISIBLE in the parts list -- there is no `KPostProcessSnippetParts` element in it -- which
/// is precisely the property the three old builders lacked: the presence or absence of the shared snippet
/// was a property of a `+` chain that a reader had to reconstruct, and a caller that "helpfully" added the
/// snippet got a redeclaration of `uPost` (or a second marker) with no diagnosis.
///
/// `[Preamble][KTaaMathGlsl][body head][TaaBlock][body tail]`.
inline constexpr auto KTaaProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KTaaMathGlsl),
	PostProcessDetail::MarkedParts(KTaaComputeBody, KTaaBlocks));

/// @brief THE description of `PostProcess.Taa` (compute; its own uniform block only).
inline constexpr FShaderProgramDesc KTaaProgramDesc = {
	"PostProcess.Taa",
	EShaderStageType::Compute,
	KTaaProgramParts,
};

static_assert(CheckShaderProgramDesc(KTaaProgramDesc).IsLegal(),
	"`PostProcess.Taa` must satisfy the assembly contract at BUILD time: THREE parts, the `Preamble` first, "
	"and NO `KPostProcessGlsl` (its uniform block is its own, not the frozen post-process one)");

/// @brief The TAA resolve source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildTaaSource()
{
	return AssembleShaderProgram(KTaaProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc TAA resolve (oracle of `B3.A9`).
///
/// It keeps the old code's own `std::string`, its `reserve` and its manual `+=`, because that is what the
/// desc replaced; the `find`-based splice is the last line it ran.
[[nodiscard]] inline std::string BuildTaaSourceLegacy()
{
	std::string Source;
	Source.reserve(64u + std::char_traits<char>::length(KTaaMathGlsl)
		+ std::char_traits<char>::length(KTaaComputeBody));
	Source += "#version 450\n";
	Source += KTaaMathGlsl;
	Source += KTaaComputeBody;
	PostProcessDetail::SpliceUboBlocks(Source, std::span<const PostProcessDetail::FUboBlock>(KTaaBlocks));
	return Source;
}

// ── 10) `PostProcess.Tsr` ────────────────────────────────────────────────────────────────────────

/// @brief The TSR resolve: like TAA it omits `KPostProcessGlsl` (whose uniform block would collide with
///        this kernel's own), but it DOES need `KPostProcessMathGlsl` for the Rec.709 luminance the flicker
///        test measures and `KPostProcessTsrGlsl` for the reconstruction / rejection.
///
/// `[Preamble][math][KTaaMathGlsl][KPostProcessTsrGlsl][body head][TsrBlock][body tail]` -- the exact
/// byte order the old builder appended in, now one list. The three shared libraries are THREE parts, so
/// appending any of them twice is `DuplicatedPart` at assembly time (the redeclaration class this plugin
/// has already hit once).
inline constexpr auto KTsrProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	PostProcessDetail::SourceParts(KTaaMathGlsl),
	PostProcessDetail::SourceParts(KPostProcessTsrGlsl),
	PostProcessDetail::MarkedParts(KTsrComputeBody, KTsrBlocks));

/// @brief THE description of `PostProcess.Tsr` (compute; its own uniform block only).
inline constexpr FShaderProgramDesc KTsrProgramDesc = {
	"PostProcess.Tsr",
	EShaderStageType::Compute,
	KTsrProgramParts,
};

static_assert(CheckShaderProgramDesc(KTsrProgramDesc).IsLegal(),
	"`PostProcess.Tsr` must satisfy the assembly contract at BUILD time: the prologue, THREE shared "
	"libraries (each exactly once) and its own block at its position");

/// @brief The TSR resolve source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildTsrSource()
{
	return AssembleShaderProgram(KTsrProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc TSR resolve (oracle of `B3.A10`).
[[nodiscard]] inline std::string BuildTsrSourceLegacy()
{
	std::string Source;
	Source.reserve(64u + std::char_traits<char>::length(KPostProcessMathGlsl)
		+ std::char_traits<char>::length(KTaaMathGlsl)
		+ std::char_traits<char>::length(KPostProcessTsrGlsl)
		+ std::char_traits<char>::length(KTsrComputeBody));
	Source += "#version 450\n";
	Source += KPostProcessMathGlsl;
	Source += KTaaMathGlsl;
	Source += KPostProcessTsrGlsl;
	Source += KTsrComputeBody;
	PostProcessDetail::SpliceUboBlocks(Source, std::span<const PostProcessDetail::FUboBlock>(KTsrBlocks));
	return Source;
}

// ── 11) `PostProcess.Lens` ───────────────────────────────────────────────────────────────────────

/// @brief The lens composition source: `KPostProcessMathGlsl` + `KPostProcessGlsl` + `KPostProcessLensGlsl`
///        + the body, and the TWO uniform blocks it declares (`PostProcessBlock` at slot 0, `LensBlock` at
///        slot 1).
///
/// It is what a consumer (and the acceptance suite) compiles to prove the wiring. It is also the one
/// program of this plugin with two uniform slots -- which is why its desc is the longest list here and why
/// the two declarations are `BlockDeclaration` ELEMENTS at their positions instead of two `find` results
/// whose order a list had to match.
inline constexpr auto KLensProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KPostProcessLensGlsl),
	PostProcessDetail::MarkedParts(KLensComputeBody, KLensBodyBlocks));

/// @brief THE description of `PostProcess.Lens` (compute; TWO uniform slots, no SSBO).
inline constexpr FShaderProgramDesc KLensProgramDesc = {
	"PostProcess.Lens",
	EShaderStageType::Compute,
	KLensProgramParts,
};

static_assert(CheckShaderProgramDesc(KLensProgramDesc).IsLegal(),
	"`PostProcess.Lens` must satisfy the assembly contract at BUILD time: the frame block at slot 0 AND "
	"`LensBlock` at slot 1, both at their positions, and each of the three library snippets exactly once");

/// @brief The lens composition source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildLensSource()
{
	return AssembleShaderProgram(KLensProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc lens composition (oracle of `B3.A11`).
[[nodiscard]] inline std::string BuildLensSourceLegacy()
{
	return BuildPostProcessGlslLegacy(std::string(KPostProcessLensGlsl) + KLensComputeBody,
		std::span<const PostProcessDetail::FUboBlock>(KLensBlocks));
}

// ── 12) `PostProcess.BloomPrefilterPhysical` (WAVE 2C) ────────────────────────────────────────────

inline constexpr auto KBloomPrefilterPhysicalProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KBloomPrefilterPhysicalBody, KBloomPrefilterPhysicalBodyBlocks));

inline constexpr FShaderProgramDesc KBloomPrefilterPhysicalProgramDesc = {
	"PostProcess.BloomPrefilterPhysical",
	EShaderStageType::Compute,
	KBloomPrefilterPhysicalProgramParts,
};

static_assert(CheckShaderProgramDesc(KBloomPrefilterPhysicalProgramDesc).IsLegal(),
	"`PostProcess.BloomPrefilterPhysical` must satisfy the assembly contract at BUILD time");

[[nodiscard]] inline std::string BuildBloomPrefilterPhysicalSource()
{
	return AssembleShaderProgram(KBloomPrefilterPhysicalProgramDesc);
}

// ── 13) `PostProcess.BloomUpsamplePhysical` (WAVE 2C) ─────────────────────────────────────────────

inline constexpr auto KBloomUpsamplePhysicalProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::SourceParts(KUpsampleTentGlsl),
	PostProcessDetail::MarkedParts(KBloomUpsamplePhysicalBody, KBloomUpsamplePhysicalBodyBlocks));

inline constexpr FShaderProgramDesc KBloomUpsamplePhysicalProgramDesc = {
	"PostProcess.BloomUpsamplePhysical",
	EShaderStageType::Compute,
	KBloomUpsamplePhysicalProgramParts,
};

static_assert(CheckShaderProgramDesc(KBloomUpsamplePhysicalProgramDesc).IsLegal(),
	"`PostProcess.BloomUpsamplePhysical` must satisfy the assembly contract at BUILD time");

[[nodiscard]] inline std::string BuildBloomUpsamplePhysicalSource()
{
	return AssembleShaderProgram(KBloomUpsamplePhysicalProgramDesc);
}

// ── 14) `PostProcess.HistogramUe` (WAVE 2C) ───────────────────────────────────────────────────────

inline constexpr auto KHistogramUeProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KHistogramUeBody, KHistogramUeBodyBlocks));

inline constexpr FShaderProgramDesc KHistogramUeProgramDesc = {
	"PostProcess.HistogramUe",
	EShaderStageType::Compute,
	KHistogramUeProgramParts,
};

static_assert(CheckShaderProgramDesc(KHistogramUeProgramDesc).IsLegal(),
	"`PostProcess.HistogramUe` must satisfy the assembly contract at BUILD time");

[[nodiscard]] inline std::string BuildHistogramUeSource()
{
	return AssembleShaderProgram(KHistogramUeProgramDesc);
}

// ── 15) `PostProcess.ExposureAdaptUe` (WAVE 2C) ───────────────────────────────────────────────────

inline constexpr auto KExposureAdaptUeProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KExposureAdaptUeBody, KExposureAdaptUeBodyBlocks));

inline constexpr FShaderProgramDesc KExposureAdaptUeProgramDesc = {
	"PostProcess.ExposureAdaptUe",
	EShaderStageType::Compute,
	KExposureAdaptUeProgramParts,
};

static_assert(CheckShaderProgramDesc(KExposureAdaptUeProgramDesc).IsLegal(),
	"`PostProcess.ExposureAdaptUe` must satisfy the assembly contract at BUILD time");

[[nodiscard]] inline std::string BuildExposureAdaptUeSource()
{
	return AssembleShaderProgram(KExposureAdaptUeProgramDesc);
}

// ── 16) `PostProcess.CombineLut` (WAVE 2C) ────────────────────────────────────────────────────────

inline constexpr auto KCombineLutProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	PostProcessDetail::MarkedParts(KCombineLutBody, KCombineLutBodyBlocks));

inline constexpr FShaderProgramDesc KCombineLutProgramDesc = {
	"PostProcess.CombineLut",
	EShaderStageType::Compute,
	KCombineLutProgramParts,
};

static_assert(CheckShaderProgramDesc(KCombineLutProgramDesc).IsLegal(),
	"`PostProcess.CombineLut` must satisfy the assembly contract at BUILD time: the color-grading block "
	"at binding 0, no `uPost`");

[[nodiscard]] inline std::string BuildCombineLutSource()
{
	return AssembleShaderProgram(KCombineLutProgramDesc);
}

// ── 17) `PostProcess.ToneMapLut.Fragment` (WAVE 2C) ───────────────────────────────────────────────

inline constexpr auto KToneMapLutProgramParts = PostProcessDetail::JoinParts(
	PostProcessDetail::PreambleParts(),
	PostProcessDetail::SourceParts(KPostProcessMathGlsl),
	KPostProcessSnippetParts,
	PostProcessDetail::MarkedParts(KToneMapLutFragmentBody, KToneMapLutBodyBlocks));

inline constexpr FShaderProgramDesc KToneMapLutProgramDesc = {
	"PostProcess.ToneMapLut.Fragment",
	EShaderStageType::Fragment,
	KToneMapLutProgramParts,
};

static_assert(CheckShaderProgramDesc(KToneMapLutProgramDesc).IsLegal(),
	"`PostProcess.ToneMapLut.Fragment` must satisfy the assembly contract at BUILD time: the frame "
	"snippet, the physical-Bloom controls, the readonly exposure row and the 3D LUT sampler");

[[nodiscard]] inline std::string BuildToneMapLutFragmentSource()
{
	return AssembleShaderProgram(KToneMapLutProgramDesc);
}

// ═══════════════════════════════════════════════════════════════════════════════════════════════════
// C) The compile-time proofs: every marker run and every `#version` count is a BUILD-time fact
// ═══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each snippet owns EXACTLY the markers the manifest above declares for it, and the "binding-free" math
// snippets own NONE -- a declaration smuggled into one of those would be a descriptor no `.block`
// describes, which is the drift this mechanism exists to remove. A `.glsl` whose declaration was deleted
// without leaving the marker, or whose marker was duplicated, fails THIS build instead of becoming a
// `MarkedParts` slice that silently lost (or repeated) a declaration.
static_assert(PostProcessDetail::CountUboBlockMarkers(KPostProcessGlsl) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KBloomUpsampleBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KHistogramBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KExposureAdaptBody) == 2u
		&& PostProcessDetail::CountUboBlockMarkers(KToneMapFragmentBody) == 2u
		&& PostProcessDetail::CountUboBlockMarkers(KTaaComputeBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KTsrComputeBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KLensComputeBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KBloomPrefilterPhysicalBody) == 2u
		&& PostProcessDetail::CountUboBlockMarkers(KBloomUpsamplePhysicalBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KHistogramUeBody) == 2u
		&& PostProcessDetail::CountUboBlockMarkers(KExposureAdaptUeBody) == 3u
		&& PostProcessDetail::CountUboBlockMarkers(KCombineLutBody) == 1u
		&& PostProcessDetail::CountUboBlockMarkers(KToneMapLutFragmentBody) == 2u,
	"every post-process kernel keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per parameter block it "
	"declares (the adapt pass declares TWO: the histogram and the exposure state), and that line is the "
	"ONLY recorded position of a generated declaration");
static_assert(PostProcessDetail::CountUboBlockMarkers(KBloomPrefilterBody) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KBloomDownsampleBody) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KFxaaFragmentBody) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KFullscreenVertexBody) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KPostProcessMathGlsl) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KDownsample13Glsl) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KUpsampleTentGlsl) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KTaaMathGlsl) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KPostProcessTsrGlsl) == 0u
		&& PostProcessDetail::CountUboBlockMarkers(KPostProcessLensGlsl) == 0u,
	"the binding-free snippets declare NO parameter block: the prefilter / downsample / FXAA / fullscreen "
	"vertex bodies and the math halves must carry zero '//@MAHO_UBO_BLOCK@' markers, so no assembly point "
	"can leave one behind");

// The manifests and the marker runs AGREE -- the count version of the same proof, stated for the lists the
// descs actually pass, so a manifest that lost an entry is a mismatch here rather than a short `MarkedParts`
// table. (`MarkedParts` clamps a missing marker instead of underflowing, so this is the assert that turns
// "the list is too long" into a diagnosis.)
static_assert(PostProcessDetail::CountUboBlockMarkers(KBloomUpsampleBody) == KBloomUpsampleBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KHistogramBody) == KHistogramBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KExposureAdaptBody) == KExposureAdaptBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KToneMapFragmentBody) == KToneMapBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KTaaComputeBody) == KTaaBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KTsrComputeBody) == KTsrBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KLensComputeBody) == KLensBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KBloomPrefilterPhysicalBody)
			== KBloomPrefilterPhysicalBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KBloomUpsamplePhysicalBody)
			== KBloomUpsamplePhysicalBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KHistogramUeBody) == KHistogramUeBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KExposureAdaptUeBody) == KExposureAdaptUeBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KCombineLutBody) == KCombineLutBodyBlocks.size()
		&& PostProcessDetail::CountUboBlockMarkers(KToneMapLutFragmentBody) == KToneMapLutBodyBlocks.size(),
	"every PRODUCTION manifest has exactly one entry per marker of the source it describes");

// The `#version` proofs. The ONE directive of every program is its `Preamble` part
// (`KPostProcessVersionLine`); a `.glsl` that carried one too would be the exact defect this batch exists to
// remove, and these make "every body literal is a fragment" a compile-time fact of the literal itself --
// which is what lets a program compose it without re-checking at run time.
static_assert(CountVersionDirectives(KPostProcessMathGlsl) == 0u
		&& CountVersionDirectives(KPostProcessGlsl) == 0u
		&& CountVersionDirectives(KPostProcessTsrGlsl) == 0u
		&& CountVersionDirectives(KPostProcessLensGlsl) == 0u
		&& CountVersionDirectives(KTaaMathGlsl) == 0u
		&& CountVersionDirectives(KDownsample13Glsl) == 0u
		&& CountVersionDirectives(KUpsampleTentGlsl) == 0u,
	"the shared snippets are FRAGMENTS: the `#version` line belongs to the `Preamble` part of the program "
	"that composes them, never to the library");
static_assert(CountVersionDirectives(KBloomPrefilterBody) == 0u
		&& CountVersionDirectives(KBloomDownsampleBody) == 0u
		&& CountVersionDirectives(KBloomUpsampleBody) == 0u
		&& CountVersionDirectives(KHistogramBody) == 0u
		&& CountVersionDirectives(KExposureAdaptBody) == 0u
		&& CountVersionDirectives(KFullscreenVertexBody) == 0u
		&& CountVersionDirectives(KToneMapFragmentBody) == 0u
		&& CountVersionDirectives(KFxaaFragmentBody) == 0u
		&& CountVersionDirectives(KTaaComputeBody) == 0u
		&& CountVersionDirectives(KTsrComputeBody) == 0u
		&& CountVersionDirectives(KLensComputeBody) == 0u
		&& CountVersionDirectives(KBloomPrefilterPhysicalBody) == 0u
		&& CountVersionDirectives(KBloomUpsamplePhysicalBody) == 0u
		&& CountVersionDirectives(KHistogramUeBody) == 0u
		&& CountVersionDirectives(KExposureAdaptUeBody) == 0u
		&& CountVersionDirectives(KCombineLutBody) == 0u
		&& CountVersionDirectives(KToneMapLutFragmentBody) == 0u,
	"every kernel body is a FRAGMENT: its program's `Preamble` part owns the ONE `#version`, and a body "
	"that re-emitted one is the `MultipleVersionDirectives` defect");
static_assert(CountVersionDirectives(KPostProcessVersionLine) == 1u
		&& FirstLineOf(KPostProcessVersionLine).starts_with("#version"),
	"the ONE prologue literal must carry exactly one directive, on its FIRST line -- it IS the `Preamble` of "
	"every complete program of this plugin");

} // namespace Maho::PostProcessShaders