/// @file
/// @brief The cloud GLSL stages: the `Cloud.BakeVolume` / `Cloud.BakeWeather` noise kernels, the
///        `Cloud.CloudShadow` ground transmittance dispatch, the `Cloud.Raymarch` accumulation stage, the
///        `Cloud.Composite` resolve and the fullscreen-triangle vertex stage they share -- plus the SIX
///        `constexpr` `FShaderProgramDesc`s that assemble them (plan item **F2**).
///
/// Every screen-space / shadow stage is assembled from the PUBLIC snippet `KVolumetricCloudGlsl`, so the CPU
/// reference in `Public/VolumetricCloud/IVolumetricCloud.h` and the GPU implementation are the same
/// expression tree by construction. The noise kernels are the one exception, and for a good reason: they have
/// no public consumer. Their CPU mirror lives in `Private/VolumetricCloudMath.h` (`CloudPerlin3D`,
/// `CloudWorley3D`, `CloudBaseShapeAtUvCpu`, ...), written operation for operation against the GLSL below so
/// that a texel fetched back off the GPU must equal the CPU value to within one UNORM8 step.
///
/// Three structural decisions are worth spelling out:
///
///   1. **The bake is THREE dispatches into THREE native textures, not one shader with a mode switch over
///      a shared descriptor set.** A `uvec4` push selects base-shape vs detail inside the SAME pipeline
///      because both write one `image3D` with the same layout; the weather map is a separate `image2D`
///      pipeline because a descriptor set cannot leave a declared binding unwritten.
///
///   2. **The raymarch writes a HISTORY texture, not the final colour.** The history is
///      `R16G16B16A16_SFloat` (linear radiance + coverage), which is what makes the 4x4 Bayer amortization
///      possible at all: the previous frame is sampleable at full precision, and only the composite resolves
///      to the caller's (possibly 8-bit) target.
///
///   3. **The month of work is in `CloudDensityAt`.** Coverage remap -> height envelope -> detail erosion,
///      in the Schneider order, with the erosion biased towards the top of the layer so a cumulus has a flat
///      foot and a wispy crown.
///
/// ## What the F2 migration changed (and what it did NOT)
///
/// Before this batch every stage was a `std::string` built by an append sequence plus a marker splice:
///
///     Source += "#version 450\n";                     // the caller decided where `#version` goes
///     Source += KCloudNoiseGlsl;                      // ... and which shared snippets are injected
///     Source += Stage;                                // ... and the stage body, its marker inside it
///     CloudDetail::SpliceUboBlocks(Source, Blocks);   // Source.find("//@MAHO_UBO_BLOCK@"), once per block
///
/// Each stage is a `FShaderProgramDesc` now -- ONE ordered part table, walked by the renderer's ONE assembler
/// (`Render/ShaderProgramDesc.h`) -- so:
///   - the `#version` line is the ONE `Preamble` part and a body can never re-emit it;
///   - every shared snippet is a `SourceText` part, so one spliced twice is a REFUSED `DuplicatedPart`
///     instead of a GLSL redeclaration;
///   - every generated block is a `BlockDeclaration` part AT ITS POSITION. Nothing searches the text, and
///     a block can neither be dropped nor land where a different marker used to be.
///
/// The `.glsl` literals are BYTE-FROZEN, so they keep their `//@MAHO_UBO_BLOCK@` lines; the SHARED
/// primitives of `Render/ShaderProgramDesc.h` (`MakeMarkedProgramParts` / `JoinProgramParts` /
/// `MakeSourceParts` / `MakePreambleParts`) convert each marker into a part index ONCE, at COMPILE time,
/// which is why no builder below appends a `std::string` any more. The pre-desc builders survive as the
/// `...Legacy()` oracles at the bottom (marked DIAGNOSTIC-ONLY), and
/// `Samples/Sandbox/Private/B4_VolumetricCloudTests.h` asserts that each desc path and its oracle produce
/// the same LENGTH, the same BYTES and the same SHA-256.
///
/// ## The four blocks, four marker-carrying sources, SIX programs
///
///   | block (`.block` -> generated text)                | bytes | declared by                            |
///   |--------------------------------------------------|-------|----------------------------------------|
///   | `CloudFrame`       (`KCloudFrameBlockGlsl`)       | 400   | the PUBLIC `KVolumetricCloudGlsl`      |
///   | `CloudBakePush`    (`KCloudBakePushBlockGlsl`)    | 16    | `KCloudBakeVolumeStageGlsl` (push)     |
///   | `CloudWeatherPush` (`KCloudWeatherPushBlockGlsl`) | 16    | `KCloudBakeWeatherStageGlsl` (push)    |
///   | `CloudShadowPush`  (`KCloudShadowPushBlockGlsl`)  | 32    | `KCloudShadowStageMainGlsl` (push)     |
///
/// Every cloud block spells its OWN slot inside its `.block` (`CloudFrame` a literal `binding = 0`, each
/// push constant neither `set` nor `binding`), so a cloud `BlockDeclaration` carries NO `GD_UBO_BINDING`
/// token and the assembler emits no `#undef` / `#define` line for it: the spliced bytes are exactly the
/// generated text, which is what the pre-desc `SpliceUboBlocks` produced. (Atmosphere's blocks are
/// macro-backed and therefore use the token form of the part; the assembler owns both shapes, each plugin
/// picks one.)
#pragma once

#include <VolumetricCloud/IVolumetricCloud.h>

#include <array>
#include <span>
#include <string>
#include <string_view>

namespace Maho::VolumetricCloudShaders
{

// ── The ELEVEN embedded literals: pure `.glsl`, byte-frozen ──────────────────────────────────────
//
// `maho_embed_shaders(TARGET VolumetricCloud)` (see this plugin's `CMakeLists.txt`) turns each `.glsl` into
// `Shaders/<VarName>.glsl.h` at BUILD time, so the variable NAME is the file stem. The literals are
// byte-frozen: the F2 reconciliation compares the assembled text of the desc path against the pre-desc
// oracle, so editing a comment inside one of them would change the very bytes the oracle protects.

/// @brief The shared periodic-noise preamble: hash, lattice wrap, gradient, Perlin, Worley, value noise.
///
/// Bit-for-bit the same arithmetic as `CloudDetail::CloudHashUintCpu` and friends: the 32-bit avalanche, the
/// `((c % p) + p) % p` wrap, the 12 exact edge gradients (never normalised -- `inversesqrt` is not bit-equal
/// to `1 / sqrt` on every driver) and the 24-bit float extraction.
#include "Shaders/KCloudNoiseGlsl.glsl.h"

/// @brief `Cloud.BakeVolume`: one of the two `Texture3D` assets, `4 x 4 x 4` invocations per group.
///
/// Mode `0` writes the base shape (`R` = Perlin dilated by the Worley FBM, `G/B/A` = the `4 / 8 / 16` Worley
/// octaves); mode `1` writes the detail erosion volume (`R` = the `8 / 16 / 32` FBM, `G/B/A` = its octaves).
/// Both are periodic, so a `repeat` sampler tiles them with no seam.
///
/// Bindings: `16` = the volume (`rgba8` storage image). Push constants: `FCloudBakePush` (16 B, the
/// generated `KCloudBakePushBlockBytes`).
#include "Shaders/KCloudBakeVolumeStageGlsl.glsl.h"

/// @brief `Cloud.BakeWeather`: the `256^2` `WeatherMap2D` (`R` coverage, `G` absorption, `B` cloud type).
///
/// Bindings: `16` = the map (`rgba8` storage image). Push constants: `FCloudWeatherPush` (16 B, the
/// generated `KCloudWeatherPushBlockBytes`).
#include "Shaders/KCloudBakeWeatherStageGlsl.glsl.h"

/// @brief The density function BOTH the raymarch and the shadow dispatch call.
///
/// The order is the Schneider order and it matters:
///   1. the height envelope (`CloudHeightProfile`, driven by the weather map's cloud type) kills the sample
///      outside the layer before a single texture fetch is spent on it;
///   2. the coverage remap erodes the shape from the outside in;
///   3. the detail erosion is biased by height: weak at the base (a flat solid foot), strong at the top (a
///      wispy crown);
///   4. the extinction multiply and the weather map's rain thickening.
/// `OutShapeDensity` reports the pre-extinction 0..1 value, which is what the Beer-Powder curve is fed (the
/// powder term is a property of the DENSITY FIELD, not of the per-metre extinction).
#include "Shaders/KCloudDensityGlsl.glsl.h"

/// @brief The five samplers of the raymarch, declared BEFORE the density function.
///
/// GLSL has no forward declarations, which is why the samplers of a stage are a separate literal: the
/// density function is the first thing that reads them, so they must precede `KCloudDensityGlsl` in the
/// part list.
#include "Shaders/KCloudRaymarchStageSamplersGlsl.glsl.h"

/// @brief The `Cloud.Raymarch` march itself: adaptive step, Wrenninge octaves, Beer-Powder, 3x3 clamp.
///
/// Per pixel:
///   1. build the world ray from `InvViewProj` (Reverse-Z: the near plane is `depth == 1.0`);
///   2. clamp the march to the scene depth (`0.0` == sky -> the whole shell), which is the contract that
///      keeps a cloud from ever drawing in front of geometry;
///   3. march the shell interval with an ADAPTIVE step: `x1.6` while the sample is empty, snapping back to
///      the fine step the moment a sample hits (the plan's "大步空跳 + 命中细步");
///   4. light every hit with the sun-ray optical depth, the Wrenninge octaves, the Beer-Powder curve and the
///      dual-lobe phase;
///   5. apply the alpha schedule: `rank == frameIndex % 16` marches, everything else re-projects `PrevViewProj`
///      and clamps to the 3x3 neighbourhood of the previous history.
///
/// Bindings: `0` = the frame block, `4` / `5` / `6` = base shape / detail / weather, `7` = the scene depth,
/// `8` = the previous history.
#include "Shaders/KCloudRaymarchStageMainGlsl.glsl.h"

/// @brief The three noise samplers of the ground shadow dispatch, declared BEFORE the density function.
#include "Shaders/KCloudShadowStageSamplersGlsl.glsl.h"

/// @brief The `Cloud.CloudShadow` dispatch: shell interval + `N` sun samples of `CloudDensityAt`.
///
/// Bindings: `0` = the frame block, `4` / `5` / `6` = base shape / detail / weather, `16` = the `r8` map.
/// Push constants: `FCloudShadowPush` (32 B, the generated `KCloudShadowPushBlockBytes`). This is the ONE
/// stage that splices TWO blocks (the frame block and its push), hence `KCloudShadowBlocks`.
#include "Shaders/KCloudShadowStageMainGlsl.glsl.h"

/// @brief The fullscreen-triangle vertex stage both screen-space passes share (no vertex buffer at all).
///
/// This is the plugin's ONE single-file COMPLETE stage: the `.glsl` itself starts with `#version 450`, so
/// its desc is a single `Preamble` part holding the whole literal (see `KCloudFullscreenVertexDesc` below).
#include "Shaders/KCloudFullscreenVertexGlsl.glsl.h"

/// @brief `Cloud.Composite`: the history is resolved into the caller's target with a soft shoulder.
///
/// `1 - exp(-radiance * Exposure)` compresses an HDR in-scatter into an LDR target WITHOUT clipping the
/// silver lining to flat white, and the premultiplied blend (`One / OneMinusSrcAlpha`) means a pixel with
/// zero coverage adds exactly nothing -- so the pass composes over whatever the caller already drew.
///
/// Bindings: `0` = the frame block, `4` = the history (`R16G16B16A16_SFloat`).
#include "Shaders/KCloudCompositeStageGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The block manifests -- the DIAGNOSTIC-ONLY oracle's input, one list per source
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin binds.
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits each of them at BUILD time, from ONE
// std140 / std430 pass, as three things at once: the C++ offsets `IVolumetricCloud.h` pins against
// `offsetof`, the `K<Prefix>Binding` / `K<Prefix>BlockBytes` numbers the module's bind and push calls read,
// and the `K<Prefix>BlockGlsl` text spliced below.
//
// The lists are PER SOURCE because the stages do not declare the same blocks: the two bake kernels declare
// ONLY their push constant (they do not splice `KVolumetricCloudGlsl` at all -- they read no uniform block),
// the shadow dispatch declares the frame block AND its push, and the raymarch / composite stages declare the
// frame block alone.
//
// The lists are `CloudDetail::FUboBlock` tables because that is what the DIAGNOSTIC-ONLY
// `CloudDetail::SpliceUboBlocks` oracle consumes. The PRODUCTION part tables below spell the same generated
// texts as `BlockPart`s, and the `static_assert`s pin both to the same marker counts -- so a `.glsl` that
// gained or lost a marker fails the build of either path.

/// @brief The blocks `KCloudBakeVolumeStageGlsl` declares: its push constant, and nothing else.
inline constexpr std::array<CloudDetail::FUboBlock, 1> KCloudBakeVolumeBlocks = {{
	{ CloudDetail::KCloudBakePushBlockGlsl },
}};

/// @brief The blocks `KCloudBakeWeatherStageGlsl` declares: its push constant, and nothing else.
inline constexpr std::array<CloudDetail::FUboBlock, 1> KCloudWeatherBlocks = {{
	{ CloudDetail::KCloudWeatherPushBlockGlsl },
}};

/// @brief The blocks the ground shadow dispatch declares: the frame block FIRST, then its push constant.
///
/// The frame block marker comes from `KVolumetricCloudGlsl` (which the assembler splices before the body)
/// and the push marker from `KCloudShadowStageMainGlsl` (the last snippet of that body) -- source order,
/// which is the ONLY order a list of blocks may have.
inline constexpr std::array<CloudDetail::FUboBlock, 2> KCloudShadowBlocks = {{
	{ CloudDetail::KCloudFrameBlockGlsl },
	{ CloudDetail::KCloudShadowPushBlockGlsl },
}};

// ── The marker counts: a COMPILE-TIME property of every embedded `.glsl` ─────────────────────────
//
// Each snippet owns EXACTLY the markers the part tables above convert, and the "binding-free" snippets own
// NONE -- a declaration smuggled into one of those would be a descriptor no `.block` describes, which is
// the drift this mechanism exists to remove. A `.glsl` whose declaration was deleted without leaving the
// marker, or whose marker was duplicated, fails THIS build instead of splicing the wrong text on the first
// frame that needs the stage.
static_assert(CloudDetail::CountUboBlockMarkers(KVolumetricCloudGlsl) == 1u
		&& CloudDetail::CountUboBlockMarkers(KCloudBakeVolumeStageGlsl) == 1u
		&& CloudDetail::CountUboBlockMarkers(KCloudBakeWeatherStageGlsl) == 1u
		&& CloudDetail::CountUboBlockMarkers(KCloudShadowStageMainGlsl) == 1u,
	"each cloud stage keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per parameter block it declares (the "
	"frame snippet one, each bake stage one push, the shadow stage one push), and that line is the ONLY "
	"place a builder may splice a generated declaration");
static_assert(CloudDetail::CountUboBlockMarkers(KCloudNoiseGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudDensityGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudShadowStageSamplersGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudRaymarchStageSamplersGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudRaymarchStageMainGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudFullscreenVertexGlsl) == 0u
		&& CloudDetail::CountUboBlockMarkers(KCloudCompositeStageGlsl) == 0u,
	"the binding-free cloud snippets (noise, density, the two sampler prologues, the raymarch body, the "
	"fullscreen vertex stage and the composite body) declare NO parameter block: they must carry zero "
	"'//@MAHO_UBO_BLOCK@' markers, so the default `BuildVolumetricCloudGlsl` list can never leave one "
	"behind or consume one that belongs to a stage");

// ── The `#version` proofs: a body that re-emits a header is a BUILD failure ──────────────────────
//
// The ONE `#version` of every complete cloud stage is the `Preamble` part -- except the vertex stage, whose
// LITERAL is the complete program (it starts with the directive). A body or a snippet that carried a second
// one would be the exact defect F2 exists to kill (glslang accepts the directive only as the FIRST token),
// and `CheckShaderProgramDesc` would report `MultipleVersionDirectives` -- but only for a desc it can see.
// These asserts make "every body literal is a fragment" a compile-time fact of the literal itself.
static_assert(CountVersionDirectives(KVolumetricCloudGlsl) == 0u
		&& CountVersionDirectives(KCloudNoiseGlsl) == 0u
		&& CountVersionDirectives(KCloudBakeVolumeStageGlsl) == 0u
		&& CountVersionDirectives(KCloudBakeWeatherStageGlsl) == 0u
		&& CountVersionDirectives(KCloudDensityGlsl) == 0u
		&& CountVersionDirectives(KCloudRaymarchStageSamplersGlsl) == 0u
		&& CountVersionDirectives(KCloudRaymarchStageMainGlsl) == 0u
		&& CountVersionDirectives(KCloudShadowStageSamplersGlsl) == 0u
		&& CountVersionDirectives(KCloudShadowStageMainGlsl) == 0u
		&& CountVersionDirectives(KCloudCompositeStageGlsl) == 0u,
	"ten of the eleven cloud literals are FRAGMENTS: the `#version 450\\n` of a complete program belongs to "
	"the `Preamble` part of its desc, never to a body or a snippet");
static_assert(CountVersionDirectives(KCloudFullscreenVertexGlsl) == 1u
		&& KCloudFullscreenVertexGlsl[0] == '#',
	"`KCloudFullscreenVertexGlsl.glsl` is the ONE complete single-file stage: its literal IS the program, "
	"starting with the directive at byte 0, so its desc is a single `Preamble` part");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The SIX program descriptions -- the assembly of every cloud stage, as DATA
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The five complete stages are `[Preamble][shared snippets][the body's marker sequence]`; the vertex stage
// is its own complete literal. Every table below is `constexpr`, so the part ORDER and the position of each
// generated declaration are BUILD-time facts, and each desc is pinned by a `static_assert` next to it.

/// @brief `[Preamble]` -- the ONE `#version 450\n` part every complete cloud stage starts with.
///
/// The vertex stage is the exception: `KCloudFullscreenVertexGlsl` IS a complete single-file stage, so its
/// prologue is the whole literal and there is no separate preamble part to join.
inline constexpr auto KCloudPreambleParts = MakePreambleParts(KCloudVersionLine);

static_assert(KCloudPreambleParts.size() == 1u
		&& KCloudPreambleParts[0].Type == EShaderProgramPartType::Preamble
		&& KCloudPreambleParts[0].Text == KCloudVersionLine
		&& KCloudPreambleParts[0].Binding.empty(),
	"the cloud preamble is ONE `Preamble` part holding `#version 450\\n`, with no `Binding`");

// ── 2.1 `Cloud.BakeVolume` / `Cloud.BakeWeather` -- the two noise kernels ───────────────────────
//
// `[Preamble][KCloudNoiseGlsl][head][PUSH BLOCK][tail]` -- five parts. The kernels declare NO uniform block
// at all (they run before the frame exists), so their ONE block is the push constant their own body carries
// and `KVolumetricCloudGlsl` is not part of the program.

/// @brief The parts of `Cloud.BakeVolume` (5).
inline constexpr auto KCloudBakeVolumeProgramParts = JoinProgramParts(KCloudPreambleParts,
	MakeSourceParts(KCloudNoiseGlsl),
	MakeMarkedProgramParts(KCloudBakeVolumeStageGlsl,
		std::array<FShaderProgramPart, 1u>{ BlockPart(CloudDetail::KCloudBakePushBlockGlsl) }));

/// @brief THE description of the base-shape / detail-erosion noise bake (`Cloud.BakeVolume`).
inline constexpr FShaderProgramDesc KCloudBakeVolumeProgramDesc = {
	"Cloud.BakeVolume",
	EShaderStageType::Compute,
	KCloudBakeVolumeProgramParts,
};

static_assert(CheckShaderProgramDesc(KCloudBakeVolumeProgramDesc).IsLegal(),
	"`Cloud.BakeVolume` must satisfy the assembly contract at BUILD time: one `Preamble` carrying the ONE "
	"`#version` line, first, and the push constant at its position");
static_assert(KCloudBakeVolumeProgramParts.size() == 5u,
	"`Cloud.BakeVolume` is FIVE parts: [Preamble][noise][body head][PUSH BLOCK][body tail]");

/// @brief The parts of `Cloud.BakeWeather` (5).
inline constexpr auto KCloudBakeWeatherProgramParts = JoinProgramParts(KCloudPreambleParts,
	MakeSourceParts(KCloudNoiseGlsl),
	MakeMarkedProgramParts(KCloudBakeWeatherStageGlsl,
		std::array<FShaderProgramPart, 1u>{ BlockPart(CloudDetail::KCloudWeatherPushBlockGlsl) }));

/// @brief THE description of the weather-map bake (`Cloud.BakeWeather`).
inline constexpr FShaderProgramDesc KCloudBakeWeatherProgramDesc = {
	"Cloud.BakeWeather",
	EShaderStageType::Compute,
	KCloudBakeWeatherProgramParts,
};

static_assert(CheckShaderProgramDesc(KCloudBakeWeatherProgramDesc).IsLegal(),
	"`Cloud.BakeWeather` must satisfy the assembly contract at BUILD time");
static_assert(KCloudBakeWeatherProgramParts.size() == 5u,
	"`Cloud.BakeWeather` is FIVE parts, the same shape as the volume bake");

// ── 2.2 `Cloud.CloudShadow` -- the ONE stage with TWO declarations ──────────────────────────────
//
// `[Preamble][snippet head][FRAME BLOCK][snippet tail][samplers][density][main head][PUSH BLOCK][main tail]`
// -- nine parts. The two `BlockDeclaration` elements are what make the two declarations unambiguous: the
// frame block at slot 0 (from the shared snippet) and the shadow push (from the dispatch body). The old path
// spliced the frame block inside `BuildVolumetricCloudGlsl` and then searched the RESULT for the push
// marker; a part list has no "the result", so neither splice can be applied twice or in the wrong source.

/// @brief The parts of `Cloud.CloudShadow` (9).
inline constexpr auto KCloudShadowProgramParts = JoinProgramParts(KCloudPreambleParts,
	KVolumetricCloudSnippetParts, MakeSourceParts(KCloudShadowStageSamplersGlsl),
	MakeSourceParts(KCloudDensityGlsl),
	MakeMarkedProgramParts(KCloudShadowStageMainGlsl,
		std::array<FShaderProgramPart, 1u>{ BlockPart(CloudDetail::KCloudShadowPushBlockGlsl) }));

/// @brief THE description of the ground cloud-shadow dispatch (`Cloud.CloudShadow`).
inline constexpr FShaderProgramDesc KCloudShadowProgramDesc = {
	"Cloud.CloudShadow",
	EShaderStageType::Compute,
	KCloudShadowProgramParts,
};

static_assert(CheckShaderProgramDesc(KCloudShadowProgramDesc).IsLegal(),
	"`Cloud.CloudShadow` must satisfy the assembly contract at BUILD time: TWO blocks -- the frame block of "
	"the shared snippet and its own push constant -- each a `BlockDeclaration` at its position");
static_assert(KCloudShadowProgramParts.size() == 9u,
	"`Cloud.CloudShadow` is NINE parts: [Preamble][snippet head][FRAME BLOCK][snippet tail][samplers]"
	"[density][main head][PUSH BLOCK][main tail]");

// ── 2.3 `Cloud.Raymarch` / `Cloud.Composite` -- the two screen-space passes ─────────────────────
//
// Both declare the frame block of the shared snippet (marker index 1 of `KVolumetricCloudGlsl`) and nothing
// else, so their bodies are ordinary `SourceText` parts with NO marker of their own.

/// @brief The parts of `Cloud.Raymarch` (7).
inline constexpr auto KCloudRaymarchProgramParts = JoinProgramParts(KCloudPreambleParts,
	KVolumetricCloudSnippetParts, MakeSourceParts(KCloudRaymarchStageSamplersGlsl),
	MakeSourceParts(KCloudDensityGlsl), MakeSourceParts(KCloudRaymarchStageMainGlsl));

/// @brief THE description of the 4x4-Bayer accumulation stage (`Cloud.Raymarch`).
inline constexpr FShaderProgramDesc KCloudRaymarchProgramDesc = {
	"Cloud.Raymarch",
	EShaderStageType::Fragment,
	KCloudRaymarchProgramParts,
};

static_assert(CheckShaderProgramDesc(KCloudRaymarchProgramDesc).IsLegal(),
	"`Cloud.Raymarch` must satisfy the assembly contract at BUILD time: the frame block of the shared "
	"snippet, then three binding-free bodies");
static_assert(KCloudRaymarchProgramParts.size() == 7u,
	"`Cloud.Raymarch` is SEVEN parts: [Preamble][snippet head][FRAME BLOCK][snippet tail][samplers]"
	"[density][march]");

/// @brief The parts of `Cloud.Composite` (5).
inline constexpr auto KCloudCompositeProgramParts = JoinProgramParts(KCloudPreambleParts,
	KVolumetricCloudSnippetParts, MakeSourceParts(KCloudCompositeStageGlsl));

/// @brief THE description of the history resolve (`Cloud.Composite`).
inline constexpr FShaderProgramDesc KCloudCompositeProgramDesc = {
	"Cloud.Composite",
	EShaderStageType::Fragment,
	KCloudCompositeProgramParts,
};

static_assert(CheckShaderProgramDesc(KCloudCompositeProgramDesc).IsLegal(),
	"`Cloud.Composite` must satisfy the assembly contract at BUILD time");
static_assert(KCloudCompositeProgramParts.size() == 5u,
	"`Cloud.Composite` is FIVE parts -- the four-part prologue plus the ONE body part");

// ── 2.4 `Cloud.FullscreenVertex` -- the single-file COMPLETE stage ──────────────────────────────
//
// The `.glsl` of this stage starts with `#version 450`, so the literal IS the program: the degenerate
// `MakeMarkedProgramParts` call (ZERO blocks, `bFirstSliceIsPreamble = true`) turns the whole literal into
// the ONE `Preamble` part, which is byte for byte the text the pre-desc module handed to
// `IRenderService::CompileGlslStageToSpirv`.

/// @brief The parts of `Cloud.FullscreenVertex` (1): the whole literal, as the `Preamble`.
inline constexpr auto KCloudFullscreenVertexParts = MakeMarkedProgramParts(KCloudFullscreenVertexGlsl,
	std::array<FShaderProgramPart, 0u>{}, true);

/// @brief THE description of the fullscreen-triangle vertex stage (`Cloud.FullscreenVertex`).
inline constexpr FShaderProgramDesc KCloudFullscreenVertexDesc = {
	"Cloud.FullscreenVertex",
	EShaderStageType::Vertex,
	KCloudFullscreenVertexParts,
};

static_assert(CheckShaderProgramDesc(KCloudFullscreenVertexDesc).IsLegal(),
	"`Cloud.FullscreenVertex` must satisfy the assembly contract at BUILD time (ONE part: the literal, "
	"which carries the ONE `#version` on its first line)");
static_assert(KCloudFullscreenVertexParts.size() == 1u
		&& KCloudFullscreenVertexParts[0].Type == EShaderProgramPartType::Preamble
		&& KCloudFullscreenVertexParts[0].Text == std::string_view(KCloudFullscreenVertexGlsl),
	"the vertex program is ONE `Preamble` part holding the whole `.glsl`: zero markers, so the primitive "
	"keeps the literal intact and nothing is added to it");

/// @brief How many `BlockDeclaration` parts `Desc`'s part table carries (the assembler's only block concept).
///
/// A DIAGNOSTIC helper, not an assembly one: the Sandbox uses it to prove that every desc carries exactly
/// the number of generated declarations its sources are known to need, so "a block was dropped while the
/// append sequence became a table" is measurable instead of assumed.
template <std::size_t Count>
[[nodiscard]] constexpr std::size_t CloudCountBlockParts(
	const std::array<FShaderProgramPart, Count>& Parts) noexcept
{
	std::size_t Blocks = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++Blocks;
		}
	}
	return Blocks;
}

static_assert(CloudCountBlockParts(KCloudBakeVolumeProgramParts) == 1u
		&& CloudCountBlockParts(KCloudBakeWeatherProgramParts) == 1u,
	"each noise bake declares exactly ONE block: its own push constant (the kernels read no uniform block)");
static_assert(CloudCountBlockParts(KCloudShadowProgramParts) == 2u,
	"the shadow dispatch declares TWO blocks: the frame block of the shared snippet AND its push constant");
static_assert(CloudCountBlockParts(KCloudRaymarchProgramParts) == 1u
		&& CloudCountBlockParts(KCloudCompositeProgramParts) == 1u,
	"the two screen-space passes declare exactly ONE block: the frame block of the shared snippet");
static_assert(CloudCountBlockParts(KCloudFullscreenVertexParts) == 0u,
	"the fullscreen vertex stage declares NOTHING: it writes `gl_Position` / `vUv` and reads no descriptor");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The assemblers -- one desc each, `AssembleShaderProgram`, no append sequence
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each returns the COMPLETE GLSL the compiler is handed (the `std::string` the module already stores), so no
// consumer changes. What changed is where the bytes come from: `AssembleShaderProgram` walks the static part
// table above -- it validates the desc first (ONE `Preamble` first, the ONE `#version`, no duplicated text)
// and is FATAL on a violation, so a malformed desc is caught at assembly time with a part index instead of
// as a glslang error that reads like a shader bug.

[[nodiscard]] inline std::string BuildBakeVolumeGlsl()
{
	return AssembleShaderProgram(KCloudBakeVolumeProgramDesc);
}

[[nodiscard]] inline std::string BuildWeatherGlsl()
{
	return AssembleShaderProgram(KCloudBakeWeatherProgramDesc);
}

[[nodiscard]] inline std::string BuildShadowGlsl()
{
	return AssembleShaderProgram(KCloudShadowProgramDesc);
}

[[nodiscard]] inline std::string BuildRaymarchGlsl()
{
	return AssembleShaderProgram(KCloudRaymarchProgramDesc);
}

[[nodiscard]] inline std::string BuildCompositeGlsl()
{
	return AssembleShaderProgram(KCloudCompositeProgramDesc);
}

/// @brief The fullscreen-triangle vertex stage, assembled from `KCloudFullscreenVertexDesc`.
///
/// `FVolumetricCloudModule` currently hands the LITERAL to `CompileGlslStageToSpirv` directly; both spellings
/// produce the same bytes (the desc's ONE part IS the literal), so wiring this function in is a one-line
/// change with no shader-text risk -- and the Sandbox reconciles the two.
[[nodiscard]] inline std::string BuildFullscreenVertexGlsl()
{
	return AssembleShaderProgram(KCloudFullscreenVertexDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The DIAGNOSTIC-ONLY oracles -- the pre-desc builders, VERBATIM
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the code the descs REPLACED, kept byte for byte:
// `Samples/Sandbox/Private/B4_VolumetricCloudTests.h` asserts that, for every one of the six programs, the
// desc path and its oracle produce the same LENGTH, the same BYTES and the same SHA-256. An oracle that had
// been "tidied up" would prove nothing, which is why they still spell the prologue, still append in the old
// order and still splice through `CloudDetail::SpliceUboBlocks` (the plugin's last run-time marker search --
// and it lives HERE, in the diagnostic layer, not in any production path).
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes these together
// with them, at which point there is no text left to reconcile against.

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of ONE noise bake stage.
///
/// This used to be the PRODUCTION helper (`BuildNoiseBakeStageSource`) both noise kernels called. It is the
/// oracle of `Cloud.BakeVolume` / `Cloud.BakeWeather` now, and it stays parameterized on purpose: one piece of
/// code served two stages, so one piece of code reconciles two.
[[nodiscard]] inline std::string BuildNoiseBakeStageSourceLegacy(std::string_view Stage,
	std::span<const CloudDetail::FUboBlock> Blocks)
{
	std::string Source;
	Source.reserve(32u + std::char_traits<char>::length(KCloudNoiseGlsl) + Stage.size());
	Source += "#version 450\n";
	Source += KCloudNoiseGlsl;
	Source += Stage;
	CloudDetail::SpliceUboBlocks(Source, Blocks);
	return Source;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.BakeVolume` (B4.A1).
[[nodiscard]] inline std::string BuildBakeVolumeGlslLegacy()
{
	return BuildNoiseBakeStageSourceLegacy(KCloudBakeVolumeStageGlsl,
		std::span<const CloudDetail::FUboBlock>(KCloudBakeVolumeBlocks));
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.BakeWeather` (B4.A2).
[[nodiscard]] inline std::string BuildWeatherGlslLegacy()
{
	return BuildNoiseBakeStageSourceLegacy(KCloudBakeWeatherStageGlsl,
		std::span<const CloudDetail::FUboBlock>(KCloudWeatherBlocks));
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc `Cloud.CloudShadow` BODY: samplers + density + dispatch.
///
/// The `std::string` concatenation is exactly what the desc replaced: the three literals are three
/// `SourceText` parts now, in the same order, and the `SpliceUboBlocks` that followed it on the assembled
/// source is the shadow push's `BlockDeclaration` part now.
[[nodiscard]] inline std::string BuildCloudShadowStageGlslLegacy()
{
	// The three noise samplers MUST be declared before `KCloudDensityGlsl`: GLSL has no forward
	// declarations, and the density function is the first thing that reads them.
	return std::string(KCloudShadowStageSamplersGlsl) + KCloudDensityGlsl + KCloudShadowStageMainGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.CloudShadow` (B4.A3).
[[nodiscard]] inline std::string BuildShadowGlslLegacy()
{
	return BuildVolumetricCloudGlslLegacy(BuildCloudShadowStageGlslLegacy(), std::string_view{},
		std::span<const CloudDetail::FUboBlock>(KCloudShadowBlocks));
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc `Cloud.Raymarch` BODY: five samplers + density + the march.
[[nodiscard]] inline std::string BuildCloudRaymarchStageGlslLegacy()
{
	// The five samplers come BEFORE the density function: GLSL has no forward declarations.
	return std::string(KCloudRaymarchStageSamplersGlsl) + KCloudDensityGlsl + KCloudRaymarchStageMainGlsl;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.Raymarch` (B4.A4).
[[nodiscard]] inline std::string BuildRaymarchGlslLegacy()
{
	return BuildVolumetricCloudGlslLegacy(BuildCloudRaymarchStageGlslLegacy());
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.Composite` (B4.A5).
[[nodiscard]] inline std::string BuildCompositeGlslLegacy()
{
	return BuildVolumetricCloudGlslLegacy(KCloudCompositeStageGlsl);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Cloud.FullscreenVertex` (B4.A6).
///
/// The pre-desc path had no builder for this stage at all: the module handed the LITERAL to
/// `CompileGlslStageToSpirv`, which is why the oracle is the literal itself.
[[nodiscard]] inline std::string BuildFullscreenVertexGlslLegacy()
{
	return std::string(KCloudFullscreenVertexGlsl);
}

} // namespace Maho::VolumetricCloudShaders