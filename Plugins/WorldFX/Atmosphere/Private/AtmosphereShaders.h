/// @file
/// @brief The GLSL bodies of the ELEVEN atmosphere stages: the three LUT bakers, the Camera Aerial
///        Perspective volume, the Froxel scatter / temporal / spatial / integrate chain, the
///        `Atmosphere.SkyPass` fullscreen pair and the `Atmosphere.ApplyFog` fragment -- plus the
///        ELEVEN `FShaderProgramDesc`s that assemble them.
///
/// Every source is assembled from the PUBLIC snippets in `Atmosphere/IAtmosphere.h` (`KAtmosphereLutGlsl`
/// + `KAtmosphereGlsl` + `KAtmosphereLocalLightGlsl`), so the mapping / phase / fog functions a consumer
/// kernel calls are the exact bytes the plugin's own kernels call. A change to a LUT mapping therefore
/// cannot desynchronise the baker from a consumer -- they are literally the same text.
///
/// The plugin ships NO shader compiler and no third-party header: `IRenderService::CompileGlslStageToSpirv`
/// turns these strings into SPIR-V 1.3 at run time, which is why both device tracks (Mobile Vulkan 1.1
/// and Desktop/HighEnd) accept the bytecode.
///
/// ## What the F2 migration changed (and what it did NOT)
///
/// Before this batch every stage was a `std::string` built by one of TWO helper functions plus a
/// per-stage one-liner:
///
///     Source += "#version 450\n";                    // the caller decided where `#version` goes
///     Source += KAtmosphereLutGlsl;                  // the caller decided to inject the math library
///     Source += Body;                                // ... and the body, with its marker inside it
///     SubstituteBlockMarker(Source, 0u, KAtmosLutBlockGlsl);   // a TEXT SEARCH decided where the block goes
///
/// Each source is now a `FShaderProgramDesc` -- ONE ordered part table, walked by the renderer's ONE
/// assembler (`Render/ShaderProgramDesc.h`, plan item F2) -- so:
///   - the `#version` line is the ONE `Preamble` part and can never be re-emitted by a body;
///   - the shared snippets are `SourceText` parts, so one of them spliced twice is a REFUSED
///     `DuplicatedPart` instead of a GLSL redeclaration;
///   - every uniform block is a `BlockDeclaration` part AT ITS POSITION, carrying the `GD_UBO_BINDING`
///     token of the slot the descriptor bind call reads. Nothing searches the text.
///
/// The `.glsl` bodies are BYTE-FROZEN (plan §1.4 / `docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md`), so each
/// one still keeps its `//@MAHO_UBO_BLOCK@` marker at the position its hand-written `layout(...)` occupied
/// -- and `AtmosphereDetail::AtmosphereMarkedParts` converts that marker into a part INDEX once, at
/// COMPILE time. That conversion is the only reader left in the production path: there is no run-time
/// `find`, no `MAHO_CHECKF` about a marker count and no second append sequence in any stage builder below.
///
/// ## The three blocks, seven marker-carrying sources, twelve block parts
///
///   | block (`.block` -> generated)           | bytes | token | declared by                                    |
///   |-----------------------------------------|-------|-------|------------------------------------------------|
///   | `AtmosphereFrameBlock`  (`AtmosphereFrame`)  | 608 | `"0"` | the PUBLIC `KAtmosphereGlsl` snippet       |
///   | `AtmosphereLutBlock`    (`AtmosphereLut`)    | 112 | `"0"` | the three LUT bodies                      |
///   | `AtmosphereVolumeBlock` (`AtmosphereVolume`) | 112 | `"1"` | the three Wave 2B.2 Froxel bodies         |
///
/// A Froxel scatter / temporal / spatial source therefore declares TWO blocks (frame at 0, volume at 1);
/// the `#undef GD_UBO_BINDING` the assembler emits before each declaration is what makes one source able
/// to carry both, and the assembler derives it from the part, never from a count of markers.
///
/// @note THREE `.glsl` BODIES STILL NAME A PRE-DESC ASSEMBLER IN A COMMENT. `KTransmittanceBody.glsl` /
///       `KMultiScatteringBody.glsl` / `KSkyViewBody.glsl` say "spliced at this marker by
///       `AtmosphereShaders::BuildLutKernelSource`", and `KFroxelScatterBody.glsl` /
///       `KFroxelTemporalBody.glsl` / `KFroxelSpatialBody.glsl` say `...BuildFroxelVolumeKernelSource`.
///       Those two functions are the DIAGNOSTIC-ONLY `...Legacy()` oracles at the bottom of this header
///       now, and the bodies are BYTE-FROZEN (the reconciliation compares the assembled text of the two
///       paths, so editing a comment in them would silently change the very bytes the oracle exists to
///       protect). The references are therefore corrected HERE, in the header that owns the assemblers,
///       and not in the frozen shader text.
#pragma once

#include <Atmosphere/IAtmosphere.h>

#include <array>
#include <cstring>
#include <string>
#include <string_view>

namespace Maho::AtmosphereShaders
{

/// @brief `TransmittanceLUT` (256x64): `T(r, mu)` through Rayleigh + Mie + ozone, 32 exact steps.
#include "Shaders/KTransmittanceBody.glsl.h"

/// @brief `MultiScatteringLUT` (32x32): Hillaire's isotropic multiple-scattering estimate.
///
/// For every `(altitude, mu)` texel it integrates the SECOND-order scattered radiance over a 64-direction
/// Fibonacci sphere (each direction itself ray-marched against the transmittance LUT), then closes the
/// geometric series `Psi_ms = L_2nd / (1 - f_ms)` with `f_ms` measured as the ratio of that integral to
/// the first-order term. This is the term whose absence leaves a single-scattering sky with a black
/// horizon band.
///
/// Every one of those rays is marched with `Ground` ON: a ray that ends on the planet contributes the
/// ground's diffuse bounce (`uGeometry.w`, the albedo luminance) instead of terminating at zero. That is
/// the difference between "the sky above a point" and "the sky plus the light the planet reflects back",
/// and it is why `Geometry.w` is a live channel rather than documentation.
#include "Shaders/KMultiScatteringBody.glsl.h"

/// @brief `SkyViewLUT` (192x108): the view-dependent sky radiance a screen pass samples.
///
/// The one kernel whose output is a RADIANCE rather than a transfer, and therefore the one that has to
/// apply the sun's illuminance: everything its march accumulates is `radiance per unit sun illuminance`
/// (`KMultiScatteringBody` bakes `Psi` against a unit sun for the same reason), so the store multiplies by
/// `uLut.uSunIlluminance.rgb` -- UE's `RenderSkyViewLutCS` passes exactly that quantity in
/// (`Engine/Shaders/Private/SkyAtmosphere.usf:1333`) and multiplies both the single- and the
/// multiple-scattered term by it (`:697`). The contract is stated once, in
/// `AtmosphereScaleSkyRadianceBySunIlluminance`, and the `static_assert` below pins this literal to it.
///
/// It also owns the LUT's LOWER HEMISPHERE: its V axis maps the whole sphere, so the texels below the
/// horizon are rays that end on the planet, and the kernel terminates each of them on the ground's own
/// Lambertian bounce (`KAtmosphereSkyViewGroundBounceToken`, UE `SkyAtmosphere.usf:766-777`). The two
/// `static_assert`s below pin that term and its position relative to the illuminance multiply.
#include "Shaders/KSkyViewBody.glsl.h"

/// @brief `CameraAerialPerspectiveVolume` (32x32x16): the per-view physical AIR between the camera and
///        every opaque / sky pixel (UE 5.6 Hillaire 2020, `SkyAtmosphere.usf:1465-1640`).
///
/// Square-slice depth, `Ground = false`, Mie SCATTERING (not extinction) and the energy-conserving
/// segment integral; stores `(radiance, average transmittance)`. It declares the `AtmosphereLutBlock`
/// at binding 1 (the frozen frame block is at 0) and reads the transmittance / multi-scattering LUTs.
#include "Shaders/KAerialPerspectiveBody.glsl.h"

static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KAerialPerspectiveBody) == 1u,
	"`KAerialPerspectiveBody.glsl` keeps exactly one marker: its `AtmosphereLutBlock as uLut` at binding 1");
static_assert(CountVersionDirectives(KAerialPerspectiveBody) == 0u,
	"`KAerialPerspectiveBody.glsl` is a body: `KAerialPerspectiveProgramDesc` owns its `#version`");

static_assert(std::string_view(KSkyViewBody).find(KAtmosphereSkyRadianceSunIlluminanceToken)
		!= std::string_view::npos,
	"`KSkyViewBody.glsl` MUST scale the radiance it stores by `uLut.uSunIlluminance.rgb`: the march "
	"accumulates a transfer (radiance per unit sun illuminance), so a kernel that omits the factor writes a "
	"sky whose brightness does not depend on the sun at all -- plausible at the demo's 3.14 intensity, and "
	"3..24/255 of pure black in a world authored in real lux (D3). The factor is "
	"`AtmosphereScaleSkyRadianceBySunIlluminance` in `Atmosphere/IAtmosphere.h`.");

// ── The GROUND HEMISPHERE: the lower half of the sky-view LUT is the planet, not a void ──────────
//
// The LUT's V axis maps the whole sphere, so every texel below v == 0.5 is a ray that ends on the ground.
// A kernel that leaves those texels at the march's aerial perspective alone stores 1e-4..1e-3 of the sun's
// illuminance there -- EXACTLY ZERO in 8 bits under any authored exposure window -- and a camera that sees
// past the end of the level's geometry renders a hard black hole under a bright sky (measured: DuskMarket
// `V01_Final` at 1368x632, `cam_closeup` 8.5e5 of its 8.6e5 below-horizon pixels at pure (0,0,0)).
//
// The term is UE's ground bounce (`Engine/Shaders/Private/SkyAtmosphere.usf:766-777`), and it must precede
// the illuminance multiply: it is a transfer PER UNIT SUN ILLUMINANCE, so adding it afterwards would light
// the planet with a squared sun (and adding it before is what makes the horizon continuous with the ground
// the pass hands over to). Both facts are pinned here, at BUILD time.
static_assert(std::string_view(KSkyViewBody).find(KAtmosphereSkyViewGroundBounceToken)
		!= std::string_view::npos,
	"`KSkyViewBody.glsl` MUST terminate a ground-hitting view ray on the planet's own Lambertian bounce "
	"(`uLut.uGeometry.w / KATM_PI`, UE `SkyAtmosphere.usf:766-777`): without it the LUT's whole lower "
	"hemisphere is the aerial perspective of a few hundred metres of air, i.e. pure black after any "
	"authored exposure window, and every pixel a level's geometry does not reach renders as a hole.");
static_assert(std::string_view(KSkyViewBody).find(KAtmosphereSkyViewGroundBounceToken)
		< std::string_view(KSkyViewBody).find(KAtmosphereSkyRadianceSunIlluminanceToken),
	"`KSkyViewBody.glsl` MUST add the ground bounce BEFORE it multiplies by `uLut.uSunIlluminance.rgb`: "
	"the bounce is a transfer per unit sun illuminance like the rest of the accumulation, so a kernel that "
	"adds it after the multiply lights the ground with the sun squared.");

/// @brief The Froxel `scatter` pass: one invocation per voxel.
///
/// Each voxel evaluates the height-fog density at its own world position, the Henyey-Greenstein phase
/// towards the sun and the CSM shadow factor, and stores `rgb = sigma_s * L` and `a = sigma_t`. That
/// split is what lets the integrate pass be an analytic Beer-Lambert sweep instead of a guess.
///
/// Wave 2B.2 appends two things to that same voxel:
///   - **local light injection**: the `binding = 12` SSBO is walked with a uniform count, and every point /
///     spot light is evaluated with its inverse-square window, cone mask and HG phase -- this is what
///     makes a torch illuminate the fog instead of being swallowed by it;
///   - **Halton Z jitter**: the voxel's depth sample is stratified WITHIN its exponential slice, so the
///     temporal resolve accumulates a different sub-slice position each frame and the slice banding the
///     eye reads as "layers of fog" is averaged away.
#include "Shaders/KFroxelScatterBody.glsl.h"

/// @brief The Froxel TEMPORAL resolve: reproject last frame's resolved volume and blend it in.
///
/// One invocation per voxel of the CURRENT grid. Three things happen, in this order, and the order is the
/// algorithm:
///   1. the CURRENT frame's 3x3 (x/y) min/max box is measured around the voxel -- the anti-ghost bound;
///   2. the voxel's world position is recomputed from the grid indices and reprojected with
///      `PrevViewProj`; an out-of-volume result `adopts the current frame` (a camera cut never ghosts);
///   3. the history is CLAMPED into that box and blended with `TemporalBlendWeight`.
///
/// The clamp is why a torch that is switched off does not smear: the moment the current neighbourhood is
/// dark, the box is dark, and a bright history has nowhere to hide.
#include "Shaders/KFroxelTemporalBody.glsl.h"

/// @brief The 3x3x1 SPATIAL filter: the pass that removes the slice banding before the integration.
///
/// A raw Froxel scatter volume is one sample per voxel, so the depth slicing is visible as flat plates and
/// a single bright voxel (a light's caustic, an aliased shadow edge) stays a point. A 3x3 neighbourhood in
/// x/y -- deliberately NOT in z, because z is the direction the medium is INTEGRATED along and smoothing
/// it would smear the light shafts of a near light into the far field -- mixed by `SpatialFilterStrength`.
#include "Shaders/KFroxelSpatialBody.glsl.h"


/// @brief The Froxel `integrate` pass: one invocation per `(x, y)` column, sweeping all depth slices.
///
/// The Beer-Lambert forward integration of a homogeneous slab:
///   `L += T * S * (1 - exp(-sigma*dz)) / max(sigma, 1e-6)`
///   `T *= exp(-sigma*dz)`
/// `S` is the per-unit-length in-scatter the scatter pass stored, so the fraction is exactly the energy
/// the slab contributes -- nothing is invented and nothing is lost.
#include "Shaders/KFroxelIntegrateBody.glsl.h"

/// @brief The `Atmosphere.SkyPass` vertex stage: a fullscreen triangle at `z = 0.0`.
///
/// `z = 0.0` is the FAR plane under the engine's Reverse-Z contract, which is what makes the sky pass
/// correct with `DepthCompareOp = GreaterOrEqual` and `bDepthWrite = false`: it fills the cleared depth
/// and is rejected wherever geometry already wrote a nearer (larger) value.
#include "Shaders/KSkyPassVertexBody.glsl.h"

/// @brief The `Atmosphere.SkyPass` fragment stage: the `SkyViewLUT` fetch for this pixel's view ray.
#include "Shaders/KSkyPassFragmentBody.glsl.h"

/// @brief The `Atmosphere.ApplyFog` fragment stage: the Reverse-Z depth read + the fog composite.
#include "Shaders/KApplyFogFragmentBody.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The per-source marker manifests and the static part tables (F2)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each list below is that `.glsl`'s declarations in SOURCE ORDER, and each text is the SAME generated one
// the C++ constants come from -- so the slot, the access qualifier and the member list cannot disagree.
// `AtmosphereDetail::AtmosphereMarkedParts` turns `(literal, list, token)` into typed parts ONCE, at
// COMPILE time: `[head][block][tail]`. After that, the position of a declaration is a LIST INDEX.

/// @brief The block each of the three LUT bodies declares, in marker order (`AtmosphereLutBlock`, slot 0).
inline constexpr std::array<std::string_view, 1u> KLutBlockTexts = { {
	AtmosphereDetail::KAtmosLutBlockGlsl,
} };

/// @brief The block each of the three Wave 2B.2 Froxel bodies declares (`AtmosphereVolumeBlock`, slot 1).
inline constexpr std::array<std::string_view, 1u> KVolumeBlockTexts = { {
	AtmosphereDetail::KAtmosVolumeBlockGlsl,
} };

/// @brief `[Preamble][KAtmosphereLutGlsl]` -- the prefix of the three LUT bakers.
///
/// Two parts, and that is the whole prologue of a baker: the LUT kernels declare NO frame block (they run
/// before the frame exists), so their block is the LUT-bake block their own body carries.
inline constexpr auto KLutKernelPrefixParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::AtmospherePreambleParts(), AtmosphereDetail::AtmosphereSourceParts(KAtmosphereLutGlsl));

static_assert(KLutKernelPrefixParts.size() == 2u
		&& KLutKernelPrefixParts[0].Type == EShaderProgramPartType::Preamble
		&& KLutKernelPrefixParts[1].Text == std::string_view(KAtmosphereLutGlsl),
	"a LUT baker is [Preamble][the shared binding-free snippet][its own body with the LUT block at its "
	"position] -- the prologue is two parts, never a `std::string +` chain");

// ── The marker-count proofs: a lost or duplicated marker is a BUILD failure ──────────────────────
//
// The marker count of an embedded literal is a COMPILE-TIME fact, so it is pinned here instead of being
// left to the run-time `MAHO_CHECKF` in `SubstituteBlockMarker` (which only the DIAGNOSTIC-ONLY oracles
// call now): a `.glsl` whose declaration was deleted without leaving the marker -- or whose marker was
// duplicated -- fails the build, not the first frame. It is also the number of texts each part table
// consumes, which proves the table can neither run out of markers nor leave one.
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KTransmittanceBody) == KLutBlockTexts.size(),
	"`KTransmittanceBody.glsl` keeps exactly one marker: its `AtmosphereLutBlock as uLut` (112 B, slot 0)");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KMultiScatteringBody) == KLutBlockTexts.size(),
	"`KMultiScatteringBody.glsl` keeps exactly one marker: the same `AtmosphereLutBlock`");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KSkyViewBody) == KLutBlockTexts.size(),
	"`KSkyViewBody.glsl` keeps exactly one marker: the same `AtmosphereLutBlock`");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KFroxelScatterBody) == KVolumeBlockTexts.size(),
	"`KFroxelScatterBody.glsl` keeps exactly one marker: its `AtmosphereVolumeBlock as uVolume` (slot 1)");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KFroxelTemporalBody) == KVolumeBlockTexts.size(),
	"`KFroxelTemporalBody.glsl` keeps exactly one marker: the same `AtmosphereVolumeBlock`");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KFroxelSpatialBody) == KVolumeBlockTexts.size(),
	"`KFroxelSpatialBody.glsl` keeps exactly one marker: the same `AtmosphereVolumeBlock`");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KFroxelIntegrateBody) == 0u,
	"`KFroxelIntegrateBody.glsl` declares NO block of its own: it reads the frame block the shared prefix "
	"declares, and a second declaration would be a GLSL redeclaration");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KSkyPassVertexBody) == 0u,
	"`KSkyPassVertexBody.glsl` is a fullscreen triangle: no descriptor at all");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KSkyPassFragmentBody) == 0u,
	"`KSkyPassFragmentBody.glsl` declares no block: it reads the frame block of the shared prefix");
static_assert(AtmosphereDetail::AtmosphereCountBlockMarkers(KApplyFogFragmentBody) == 0u,
	"`KApplyFogFragmentBody.glsl` declares no block: it reads the frame block of the shared prefix");

// ── The `#version` proofs: a body that re-emits a header is a BUILD failure ─────────────────────
//
// The ONE `#version` of every complete source is the `Preamble` part. A body that carried one too would
// be the exact defect F2 exists to kill (glslang only accepts the directive as the FIRST token of the
// stage), and `CheckShaderProgramDesc` would report `MultipleVersionDirectives` -- but only for a desc it
// can see. These asserts make "every body literal is a fragment" a compile-time fact of the literal
// itself, on the `constexpr` `CountVersionDirectives` counter.
static_assert(CountVersionDirectives(KTransmittanceBody) == 0u,
	"`KTransmittanceBody.glsl` is a body: `KTransmittanceProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KMultiScatteringBody) == 0u,
	"`KMultiScatteringBody.glsl` is a body: `KMultiScatteringProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KSkyViewBody) == 0u,
	"`KSkyViewBody.glsl` is a body: `KSkyViewProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KFroxelScatterBody) == 0u,
	"`KFroxelScatterBody.glsl` is a body: `KFroxelScatterProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KFroxelTemporalBody) == 0u,
	"`KFroxelTemporalBody.glsl` is a body: `KFroxelTemporalProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KFroxelSpatialBody) == 0u,
	"`KFroxelSpatialBody.glsl` is a body: `KFroxelSpatialProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KFroxelIntegrateBody) == 0u,
	"`KFroxelIntegrateBody.glsl` is a body: `KFroxelIntegrateProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KSkyPassVertexBody) == 0u,
	"`KSkyPassVertexBody.glsl` is a body: `KSkyPassVertexProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KSkyPassFragmentBody) == 0u,
	"`KSkyPassFragmentBody.glsl` is a body: `KSkyPassFragmentProgramDesc` owns its `#version`");
static_assert(CountVersionDirectives(KApplyFogFragmentBody) == 0u,
	"`KApplyFogFragmentBody.glsl` is a body: `KApplyFogFragmentProgramDesc` owns its `#version`");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The three LUT bakers — `[Preamble][KAtmosphereLutGlsl][head][LUT BLOCK][tail]`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The LUT block is the `set 0, binding 0` block the three kernels bind (`KAtmosphereLutUniformBinding`),
// so its `BlockDeclaration` carries the `"0"` token and the assembler emits the `#undef` / `#define`
// pair the hand-written splice emitted -- byte for byte.

/// @brief The parts of `Atmosphere.Transmittance` (5): the LUT prefix + the body's three.
inline constexpr auto KTransmittanceProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	KLutKernelPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KTransmittanceBody, KLutBlockTexts,
		AtmosphereDetail::KAtmosphereLutBindingToken));

/// @brief THE description of the transmittance LUT bake (`Atmosphere.Transmittance`).
inline constexpr FShaderProgramDesc KTransmittanceProgramDesc = {
	"Atmosphere.Transmittance",
	EShaderStageType::Compute,
	KTransmittanceProgramParts,
};

static_assert(CheckShaderProgramDesc(KTransmittanceProgramDesc).IsLegal(),
	"`Atmosphere.Transmittance` must satisfy the assembly contract at BUILD time: one `Preamble` carrying "
	"the ONE `#version` line, first, and the LUT block at its position");

/// @brief The parts of `Atmosphere.MultiScattering` (5).
inline constexpr auto KMultiScatteringProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	KLutKernelPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KMultiScatteringBody, KLutBlockTexts,
		AtmosphereDetail::KAtmosphereLutBindingToken));

/// @brief THE description of the multiple-scattering LUT bake (`Atmosphere.MultiScattering`).
inline constexpr FShaderProgramDesc KMultiScatteringProgramDesc = {
	"Atmosphere.MultiScattering",
	EShaderStageType::Compute,
	KMultiScatteringProgramParts,
};

static_assert(CheckShaderProgramDesc(KMultiScatteringProgramDesc).IsLegal(),
	"`Atmosphere.MultiScattering` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Atmosphere.SkyView` (5).
inline constexpr auto KSkyViewProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	KLutKernelPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KSkyViewBody, KLutBlockTexts,
		AtmosphereDetail::KAtmosphereLutBindingToken));

/// @brief THE description of the sky-view LUT bake (`Atmosphere.SkyView`).
inline constexpr FShaderProgramDesc KSkyViewProgramDesc = {
	"Atmosphere.SkyView",
	EShaderStageType::Compute,
	KSkyViewProgramParts,
};

static_assert(CheckShaderProgramDesc(KSkyViewProgramDesc).IsLegal(),
	"`Atmosphere.SkyView` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Atmosphere.AerialPerspective` (9): the consumer prefix + the body's three.
///
/// The consumer prefix declares the frozen frame block at slot 0; the body's marker becomes a
/// `BlockDeclaration` for the `AtmosphereLutBlock` at slot 1 (the AP kernel's `KAtmosphereAerialLutBinding`).
inline constexpr auto KAerialPerspectiveProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KAerialPerspectiveBody, KLutBlockTexts,
		AtmosphereDetail::KAtmosphereAerialLutBindingToken));

/// @brief THE description of the Camera Aerial Perspective volume bake (`Atmosphere.AerialPerspective`).
inline constexpr FShaderProgramDesc KAerialPerspectiveProgramDesc = {
	"Atmosphere.AerialPerspective",
	EShaderStageType::Compute,
	KAerialPerspectiveProgramParts,
};

static_assert(CheckShaderProgramDesc(KAerialPerspectiveProgramDesc).IsLegal(),
	"`Atmosphere.AerialPerspective` must satisfy the assembly contract at BUILD time: one `Preamble`, "
	"the frame block at slot 0 and the LUT block at slot 1");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The Wave 2B.2 Froxel chain — TWO declarations (frame 0, volume 1) in ONE source
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `[Preamble][LUT][frame head][FRAME BLOCK][frame tail][local light][body head][VOLUME BLOCK][body tail]`
// -- nine parts, and the two `BlockDeclaration` elements are what make the two slots unambiguous. The old
// path spliced the frame block inside `BuildAtmosphereGlsl` and then searched the RESULT for the volume
// marker; the desc has no "the result", only the list, so the two splices cannot be applied to the wrong
// source and neither can run twice.

/// @brief The parts of `Atmosphere.FroxelScatter` (9): the consumer prefix + the body's three.
inline constexpr auto KFroxelScatterProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KFroxelScatterBody, KVolumeBlockTexts,
		AtmosphereDetail::KAtmosphereVolumeBindingToken));

/// @brief THE description of the Froxel scatter pass (`Atmosphere.FroxelScatter`).
inline constexpr FShaderProgramDesc KFroxelScatterProgramDesc = {
	"Atmosphere.FroxelScatter",
	EShaderStageType::Compute,
	KFroxelScatterProgramParts,
};

static_assert(CheckShaderProgramDesc(KFroxelScatterProgramDesc).IsLegal(),
	"`Atmosphere.FroxelScatter` must satisfy the assembly contract at BUILD time: TWO blocks (frame at 0, "
	"volume at 1), each a `BlockDeclaration` at its position");

/// @brief The parts of `Atmosphere.FroxelTemporal` (9).
inline constexpr auto KFroxelTemporalProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KFroxelTemporalBody, KVolumeBlockTexts,
		AtmosphereDetail::KAtmosphereVolumeBindingToken));

/// @brief THE description of the Froxel temporal resolve (`Atmosphere.FroxelTemporal`).
inline constexpr FShaderProgramDesc KFroxelTemporalProgramDesc = {
	"Atmosphere.FroxelTemporal",
	EShaderStageType::Compute,
	KFroxelTemporalProgramParts,
};

static_assert(CheckShaderProgramDesc(KFroxelTemporalProgramDesc).IsLegal(),
	"`Atmosphere.FroxelTemporal` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Atmosphere.FroxelSpatial` (9).
inline constexpr auto KFroxelSpatialProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereMarkedParts(KFroxelSpatialBody, KVolumeBlockTexts,
		AtmosphereDetail::KAtmosphereVolumeBindingToken));

/// @brief THE description of the 3x3x1 spatial filter (`Atmosphere.FroxelSpatial`).
inline constexpr FShaderProgramDesc KFroxelSpatialProgramDesc = {
	"Atmosphere.FroxelSpatial",
	EShaderStageType::Compute,
	KFroxelSpatialProgramParts,
};

static_assert(CheckShaderProgramDesc(KFroxelSpatialProgramDesc).IsLegal(),
	"`Atmosphere.FroxelSpatial` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Atmosphere.FroxelIntegrate` (7): the consumer prefix + ONE body part.
///
/// This kernel declares no block of its own -- it reads the frame block the prefix declares and the two
/// images its body names by literal `binding` -- so its desc is the prefix plus exactly one `SourceText`.
inline constexpr auto KFroxelIntegrateProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereSourceParts(KFroxelIntegrateBody));

/// @brief THE description of the Froxel integration (`Atmosphere.FroxelIntegrate`).
inline constexpr FShaderProgramDesc KFroxelIntegrateProgramDesc = {
	"Atmosphere.FroxelIntegrate",
	EShaderStageType::Compute,
	KFroxelIntegrateProgramParts,
};

static_assert(CheckShaderProgramDesc(KFroxelIntegrateProgramDesc).IsLegal(),
	"`Atmosphere.FroxelIntegrate` must satisfy the assembly contract at BUILD time");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The two fullscreen stages — `Atmosphere.SkyPass` (vertex + fragment) and `Atmosphere.ApplyFog`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The parts of `Atmosphere.SkyPassVertex` (2): the `Preamble` + the triangle.
///
/// The vertex stage declares nothing at all, so its program is exactly two parts -- and it is the one
/// stage whose old assembly was the bare line `std::string("#version 450\n") + KSkyPassVertexBody`, i.e.
/// the caller spelling the prologue. Now the prologue is a `Preamble` part like every other stage's.
inline constexpr auto KSkyPassVertexProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::AtmospherePreambleParts(),
	AtmosphereDetail::AtmosphereSourceParts(KSkyPassVertexBody));

/// @brief THE description of the fullscreen-triangle vertex stage (`Atmosphere.SkyPassVertex`).
inline constexpr FShaderProgramDesc KSkyPassVertexProgramDesc = {
	"Atmosphere.SkyPassVertex",
	EShaderStageType::Vertex,
	KSkyPassVertexProgramParts,
};

static_assert(CheckShaderProgramDesc(KSkyPassVertexProgramDesc).IsLegal(),
	"`Atmosphere.SkyPassVertex` must satisfy the assembly contract at BUILD time (two parts: the ONE "
	"`Preamble` and a body that declares nothing)");

/// @brief The parts of `Atmosphere.SkyPassFragment` (7): the consumer prefix + ONE body part.
inline constexpr auto KSkyPassFragmentProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereSourceParts(KSkyPassFragmentBody));

/// @brief THE description of the sky-pass fragment stage (`Atmosphere.SkyPassFragment`).
inline constexpr FShaderProgramDesc KSkyPassFragmentProgramDesc = {
	"Atmosphere.SkyPassFragment",
	EShaderStageType::Fragment,
	KSkyPassFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KSkyPassFragmentProgramDesc).IsLegal(),
	"`Atmosphere.SkyPassFragment` must satisfy the assembly contract at BUILD time");

/// @brief The parts of `Atmosphere.ApplyFogFragment` (7): the consumer prefix + ONE body part.
inline constexpr auto KApplyFogFragmentProgramParts = AtmosphereDetail::AtmosphereJoinParts(
	AtmosphereDetail::KAtmosphereConsumerPrefixParts,
	AtmosphereDetail::AtmosphereSourceParts(KApplyFogFragmentBody));

/// @brief THE description of the fog-composite fragment stage (`Atmosphere.ApplyFogFragment`).
inline constexpr FShaderProgramDesc KApplyFogFragmentProgramDesc = {
	"Atmosphere.ApplyFogFragment",
	EShaderStageType::Fragment,
	KApplyFogFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KApplyFogFragmentProgramDesc).IsLegal(),
	"`Atmosphere.ApplyFogFragment` must satisfy the assembly contract at BUILD time");

/// @brief The number of `BlockDeclaration` parts `Desc` carries (the assembler's only block concept).
///
/// A helper of the DIAGNOSTIC layer, not of assembly: the Sandbox uses it to prove that every desc has
/// exactly the number of declarations its sources carry, so "a block was dropped while the append sequence
/// became a table" is measurable instead of assumed.
template <std::size_t Count>
[[nodiscard]] constexpr std::size_t AtmosphereCountBlockParts(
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

static_assert(AtmosphereCountBlockParts(KTransmittanceProgramParts) == 1u
		&& AtmosphereCountBlockParts(KMultiScatteringProgramParts) == 1u
		&& AtmosphereCountBlockParts(KSkyViewProgramParts) == 1u,
	"each of the three LUT bakers declares exactly ONE block (the LUT-bake block at slot 0)");
static_assert(AtmosphereCountBlockParts(KAerialPerspectiveProgramParts) == 2u,
	"`Atmosphere.AerialPerspective` declares TWO blocks (the frame block at 0 and the LUT block at 1)");
static_assert(AtmosphereCountBlockParts(KFroxelScatterProgramParts) == 2u
		&& AtmosphereCountBlockParts(KFroxelTemporalProgramParts) == 2u
		&& AtmosphereCountBlockParts(KFroxelSpatialProgramParts) == 2u,
	"each Wave 2B.2 Froxel resolve declares TWO blocks (the FROZEN frame block at 0 and the volume block "
	"at 1) -- the pair the `#undef GD_UBO_BINDING` shape exists to make legal in one source");
static_assert(AtmosphereCountBlockParts(KFroxelIntegrateProgramParts) == 1u
		&& AtmosphereCountBlockParts(KSkyPassFragmentProgramParts) == 1u
		&& AtmosphereCountBlockParts(KApplyFogFragmentProgramParts) == 1u,
	"the three frame-only stages declare exactly ONE block (the frame block inside the shared prefix)");
static_assert(AtmosphereCountBlockParts(KSkyPassVertexProgramParts) == 0u,
	"`Atmosphere.SkyPassVertex` declares nothing: it writes `gl_Position` and reads no descriptor");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The assemblers — one entry point, one desc each, no append sequence
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each returns the COMPLETE GLSL the compiler is handed (the `std::string` the module already stores), so
// no consumer changes. What changed is where the bytes come from: `AssembleShaderProgram` walks the static
// part table above -- it validates the desc first (ONE `Preamble` first, the ONE `#version`, no duplicated
// text) and is FATAL on a violation, so a malformed desc is caught at assembly time with a part index
// instead of as a glslang error that reads like a shader bug.

[[nodiscard]] inline std::string BuildTransmittanceSource()
{
	return AssembleShaderProgram(KTransmittanceProgramDesc);
}

[[nodiscard]] inline std::string BuildMultiScatteringSource()
{
	return AssembleShaderProgram(KMultiScatteringProgramDesc);
}

[[nodiscard]] inline std::string BuildSkyViewSource()
{
	return AssembleShaderProgram(KSkyViewProgramDesc);
}

/// @brief Wave 1D: the Camera Aerial Perspective volume (square-slice raymarch).
[[nodiscard]] inline std::string BuildAerialPerspectiveSource()
{
	return AssembleShaderProgram(KAerialPerspectiveProgramDesc);
}

[[nodiscard]] inline std::string BuildFroxelScatterSource()
{
	return AssembleShaderProgram(KFroxelScatterProgramDesc);
}

/// @brief Wave 2B.2: the temporal resolve (reproject + 3x3 clamp + blend).
[[nodiscard]] inline std::string BuildFroxelTemporalSource()
{
	return AssembleShaderProgram(KFroxelTemporalProgramDesc);
}

/// @brief Wave 2B.2: the 3x3x1 spatial filter that runs BEFORE the integration.
[[nodiscard]] inline std::string BuildFroxelSpatialSource()
{
	return AssembleShaderProgram(KFroxelSpatialProgramDesc);
}

[[nodiscard]] inline std::string BuildFroxelIntegrateSource()
{
	return AssembleShaderProgram(KFroxelIntegrateProgramDesc);
}

[[nodiscard]] inline std::string BuildSkyPassVertexSource()
{
	return AssembleShaderProgram(KSkyPassVertexProgramDesc);
}

[[nodiscard]] inline std::string BuildSkyPassFragmentSource()
{
	return AssembleShaderProgram(KSkyPassFragmentProgramDesc);
}

[[nodiscard]] inline std::string BuildApplyFogFragmentSource()
{
	return AssembleShaderProgram(KApplyFogFragmentProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The DIAGNOSTIC-ONLY oracles — the pre-desc builders, verbatim
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the code the descs REPLACED, kept byte for byte: `Samples/Sandbox/Private/B3_AtmosphereTests.h`
// asserts that, for every one of the ten stages, the desc path and its oracle produce the same LENGTH, the
// same BYTES and the same SHA-256. An oracle that had been "tidied up" would prove nothing, which is why
// they still spell the prologue, still append in the old order, and still splice through
// `AtmosphereDetail::SubstituteBlockMarker` (the plugin's last runtime marker search -- and it lives HERE,
// not in any production path).
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes these together
// with them, at which point there is no text to reconcile against.

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of a LUT baker.
///
/// This used to be the PRODUCTION entry point (`BuildLutKernelSource`) that all three LUT stage builders
/// called. It is now the oracle of `Atmosphere.Transmittance` / `.MultiScattering` / `.SkyView`, and it is
/// a parameterized function on purpose: the same code that served three stages then reconciles three.
[[nodiscard]] inline std::string BuildLutKernelSourceLegacy(std::string_view Body)
{
	std::string Source;
	Source.reserve(std::strlen(KAtmosphereLutGlsl) + Body.size()
		+ std::strlen(AtmosphereDetail::KAtmosLutBlockGlsl) + 96u);
	Source += "#version 450\n";
	Source += KAtmosphereLutGlsl;
	Source += Body;
	AtmosphereDetail::SubstituteBlockMarker(Source, KAtmosphereLutUniformBinding,
		AtmosphereDetail::KAtmosLutBlockGlsl);
	return Source;
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of a Froxel volume kernel.
///
/// It is `BuildAtmosphereGlslLegacy(Body)` and then the SECOND marker search (the volume block at slot 1),
/// i.e. exactly the two-step splice the Froxel descs replaced. The intermediate string it builds is the
/// step the desc form no longer has: with a part list there is no "the assembled result so far" to search.
[[nodiscard]] inline std::string BuildFroxelVolumeKernelSourceLegacy(std::string_view Body)
{
	std::string Source = BuildAtmosphereGlslLegacy(Body);
	AtmosphereDetail::SubstituteBlockMarker(Source, KAtmosphereVolumeUniformBinding,
		AtmosphereDetail::KAtmosVolumeBlockGlsl);
	return Source;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.Transmittance` (`B3.A1`).
[[nodiscard]] inline std::string BuildTransmittanceSourceLegacy()
{
	return BuildLutKernelSourceLegacy(KTransmittanceBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.MultiScattering` (`B3.A2`).
[[nodiscard]] inline std::string BuildMultiScatteringSourceLegacy()
{
	return BuildLutKernelSourceLegacy(KMultiScatteringBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.SkyView` (`B3.A3`).
[[nodiscard]] inline std::string BuildSkyViewSourceLegacy()
{
	return BuildLutKernelSourceLegacy(KSkyViewBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.AerialPerspective`.
///
/// The pre-desc assembly was `BuildAtmosphereGlslLegacy(Body)` (frame block at slot 0) followed by the
/// second marker splice for the LUT block at slot 1 -- the same two-splice shape as the Froxel volume
/// kernels, only with the LUT block (not the volume block) as the second declaration.
[[nodiscard]] inline std::string BuildAerialPerspectiveSourceLegacy()
{
	std::string Source = BuildAtmosphereGlslLegacy(KAerialPerspectiveBody);
	AtmosphereDetail::SubstituteBlockMarker(Source, KAtmosphereAerialLutBinding,
		AtmosphereDetail::KAtmosLutBlockGlsl);
	return Source;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.FroxelScatter` (`B3.A4`).
[[nodiscard]] inline std::string BuildFroxelScatterSourceLegacy()
{
	return BuildFroxelVolumeKernelSourceLegacy(KFroxelScatterBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.FroxelTemporal` (`B3.A5`).
[[nodiscard]] inline std::string BuildFroxelTemporalSourceLegacy()
{
	return BuildFroxelVolumeKernelSourceLegacy(KFroxelTemporalBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.FroxelSpatial` (`B3.A6`).
[[nodiscard]] inline std::string BuildFroxelSpatialSourceLegacy()
{
	return BuildFroxelVolumeKernelSourceLegacy(KFroxelSpatialBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.FroxelIntegrate` (`B3.A7`).
[[nodiscard]] inline std::string BuildFroxelIntegrateSourceLegacy()
{
	return BuildAtmosphereGlslLegacy(KFroxelIntegrateBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.SkyPassVertex` (`B3.A8`).
[[nodiscard]] inline std::string BuildSkyPassVertexSourceLegacy()
{
	return std::string("#version 450\n") + KSkyPassVertexBody;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.SkyPassFragment` (`B3.A9`).
[[nodiscard]] inline std::string BuildSkyPassFragmentSourceLegacy()
{
	return BuildAtmosphereGlslLegacy(KSkyPassFragmentBody);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Atmosphere.ApplyFogFragment` (`B3.A10`).
[[nodiscard]] inline std::string BuildApplyFogFragmentSourceLegacy()
{
	return BuildAtmosphereGlslLegacy(KApplyFogFragmentBody);
}

} // namespace Maho::AtmosphereShaders