/// @file
/// @brief The INDEPENDENT water-optics mechanism (`IWaterService`): multiple Gerstner waves, the Vlachos
///        dual-phase flowmap, Beer-Lambert depth absorption, depth-gated screen refraction, two-source
///        shoreline foam, Schlick Fresnel + `TextureCube` reflection, a GGX sun lobe and double-layer
///        Voronoi seabed caustics.
///
/// The five ideas this header has to get right, and why each one is not negotiable:
///
///   1. **`sum(Steepness) <= 0.95` is the anti-knot condition, not a taste knob.** A Gerstner train
///      displaces horizontally by `Steepness / k`, so the horizontal map's Jacobian is
///      `1 - sum(Steepness_i * sin(f_i))` plus cross terms: the moment the total exceeds 1 the surface
///      folds through itself and the crests visibly knot into loops. `WaterClampWaves` scales the whole
///      stack so the total can never reach 0.95, which is why `EvaluateGerstnerCpu` can promise a positive
///      Jacobian at every world position and every time.
///
///   2. **The CPU reference and the shader are the same expression tree.** `EvaluateGerstnerCpu` returns
///      the DISPLACEMENT plus the tangent `T` / bitangent `B` / normal `N = normalize(cross(B, T))`, and
///      `KWaterGlsl` evaluates the identical sum. A buoyancy probe, a boat riding the surface, a wading
///      character and the pixel stage therefore cannot disagree about where the water is.
///
///   3. **Vlachos dual-phase flow.** `Phase0 = fract(Time * FlowSpeed)`, `Phase1 = fract(... + 0.5)`,
///      `Blend = |2 * Phase0 - 1|`, weights `w0 = 1 - Blend` / `w1 = Blend`. The triangle wave is chosen so
///      that the layer about to WRAP is exactly the one whose weight has already reached zero: the detail
///      pattern streams instead of popping back to its start every cycle.
///
///   4. **Beer-Lambert is per channel.** `T = exp(-AbsorptionRGB * WaterDepth)` with the plan's
///      `{0.42, 0.14, 0.06}`: red dies first, so a shallow bank reads cyan-green and 12 m of water is a
///      deep gem blue -- and the transmittance is exactly `1` at zero depth, so the shoreline is not tinted
///      by an invented constant.
///
///   5. **Reverse-Z is the depth contract.** The seabed world position is reconstructed by multiplying the
///      stored depth (near == 1.0, far == 0.0) through the INVERSE `ViewProj`, which is why
///      `WaterReconstructWorldPositionCpu` and the shader's reconstruction agree at every depth including
///      the far plane, and why the water pass depth-tests with `Greater` against a clear of `0.0`.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` + the header-only
///       `Render.Interfaces` (the program-assembly contract `Render/ShaderProgramDesc.h`, see §10/§11). It
///       names no `Terrain` /
///       `Foliage` / `Atmosphere` / `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` /
///       `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol -- every external texture (scene colour,
///       Reverse-Z depth, optional shoreline SDF, optional sky `TextureCube`) is a bare
///       `FRHITextureHandle` supplied by the caller. `Water.dll` therefore imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all.
///
/// @note W2C.5 APPENDS three more mechanisms to the five above. All of them are pure value math plus
///       OPTIONAL GPU recording, and none of them adds a GPU block: the screen-space ADAPTIVE WATER QUAD
///       TREE (section 6, with the instanced node-table stage in `Private/WaterShaders.h`), the
///       whole-system shared `WaterInfoTexture` (section 7) and the wave-sampled UNDERWATER optics with
///       its standard GLSL snippet (sections 8 and 11). `FWaterGpuFrame` is still exactly 544 B and every
///       pre-existing virtual keeps its vtable slot: the new methods are strictly appended.
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

// The PROGRAM ASSEMBLY CONTRACT (F2): `FShaderProgramDesc` + `AssembleShaderProgram`, the renderer's ONE
// shader assembler (`Plugins/Rendering/Render/Public/Render/ShaderProgramDesc.h`). It is a PUBLIC dependency of this
// header because `BuildWaterGlsl` / `BuildWaterUnderwaterGlsl` are spelled as part lists, not as `+=`
// chains: a consumer that includes `Water/IWater.h` compiles the same desc types the renderer validates.
#include <Render/ShaderProgramDesc.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0a) THE GENERATED SOURCE OF TRUTH of the three water parameter blocks (+ the ONE marker splice)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A water parameter block used to be declared THREE times by hand -- the C++ mirror struct below, the
// `layout(...)` declaration inside a `.glsl`, and a written-in byte count (`544` / `16` / `64`, or
// `sizeof(...)`) in the module. Nothing compared the three, so a field inserted in the middle of one of
// them shifted the others silently: a frame block that is silently 16 B longer than the shader believes
// displaces every Gerstner train, and the surface height a buoyancy probe predicts stops matching the one
// the shader draws -- with no validation error pointing at it.
//
// The declarative `Private/Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET Water BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE std140 pass
// (std430 for the push constant and the node-table SSBO) at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block -- for `pushconstant` exactly the `VkPushConstantRange::size`
//                             / `IRHICommandList::PushConstants` SizeBytes; for the node-table SSBO, the
//                             fixed header (0: its runtime-sized array is the whole block)
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span (0 for the runtime-sized array)
//   K<Prefix>Binding / Set    the `binding` / `set` a LITERAL declaration carries
//   K<Prefix>BlockGlsl        the GLSL declaration (records first), every member `layout(offset = N)`
//
// The `layout(offset = N)` of the GLSL text and the C++ constants below are the SAME arithmetic from the
// SAME process, so the CPU and the GPU halves cannot disagree about a byte; the `static_assert`s next to
// each mirror struct pin the compiler's own `offsetof` against them, which turns a reorder into a BUILD
// failure in every translation unit that includes this header.
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in inside
// `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are what they
// need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `Water.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `WaterDetail` is this plugin's `Detail` namespace for the GENERATED layout facts, deliberately separate
// from `Maho::WaterMath` (`Private/WaterMath.h`, the CPU reference of the Gerstner / optics math): one
// namespace holds build-generated numbers, the other hand-written reference code, and neither can shadow
// the other's names.
namespace WaterDetail
{
#include "WaterFrame.generated.h"
#include "WaterPassPush.generated.h"
#include "WaterQuadTreeNodeTable.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (it must sit at FILE SCOPE, before every function that reads its
/// instance), so each `.glsl` keeps this marker at exactly the position its hand-written
/// `layout(...) <Block> { ... } <instance>;` used to occupy.
///
/// WHO READS IT (after the F2 migration): `WaterDetail::KWaterSnippetParts` and the per-stage part tables in
/// `Private/WaterShaders.h` -- ONCE each, at COMPILE time, through `MakeMarkedProgramParts` -- plus the
/// `DIAGNOSTIC-ONLY` oracle below, which still searches for it at run time. From the moment the part table
/// exists the declared position is a LIST INDEX, and `AssembleShaderProgram` never sees this token again.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded stage is a BUILD-time fact, so the
/// `static_assert`s in `WaterShaders.h` pin it instead of leaving it to a run-time scan.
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

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 marker splice, retained as the byte-level ORACLE of the
///        `...Legacy()` builders (`Samples/Sandbox/Private/B4_WaterTests.h`).
///
/// Replaces a stage's `KUboBlockMarker` lines, in source order, with generated declarations.
///
/// NOTHING IN PRODUCTION CALLS THIS ANY MORE. After F2 a stage's declaration position is a
/// `BlockDeclaration` INDEX in an `FShaderProgramDesc` part list (`WaterDetail::KWaterSnippetParts` here,
/// the per-stage tables in `Private/WaterShaders.h`), converted from these markers ONCE, at compile time,
/// by `MakeMarkedProgramParts` / `AppendMarkedProgramParts`. This function is the run-time text search the
/// migration removed, kept byte for byte so the Sandbox can prove the desc path assembles the SAME bytes:
/// a `Source.find(KUboBlockMarker)` per splice is exactly the "no self-written text parsing" defect
/// (plan item G4) that F2 deletes.
///
/// One marker per parameter block the stage declares, and the i-th marker receives the i-th text. Both
/// directions of a mismatch are FATAL here, at source-assembly time: a marker left over means a `.glsl`
/// declares a block no builder splices, an exhausted list means a block declaration went missing from the
/// list -- in either case the shader would otherwise fail inside `glslang` with an error that reads like
/// a GLSL bug on the first frame that needs the stage.
///
/// WHY A SEQUENCE: the three stages do NOT declare the same blocks -- the fragment stage reads the frame
/// block only, the constant-patch vertex stage adds the pass push constant, and the quad-tree vertex stage
/// adds the node table BEFORE that push constant. The sequence is a property of each stage and its LENGTH
/// is pinned at build time by `CountUboBlockMarkers` (see `WaterShaders.h`).
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together with
/// them (and with the `...Legacy()` builders it serves).
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in marker order.
inline void SubstituteBlockMarkers(std::string& Source, std::span<const std::string_view> Blocks)
{
	std::string Replacement;
	for (const std::string_view Glsl : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"a water stage declares MORE parameter blocks than its generated-block list has texts: a "
			"'.glsl' carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			return;
		}
		Replacement.assign(Glsl.data(), Glsl.size());
		Source.replace(At, KUboBlockMarker.size(), Replacement);
	}
	MAHO_CHECKF(Source.find(KUboBlockMarker) == std::string::npos,
		"a water stage carries MORE '//@MAHO_UBO_BLOCK@' markers than its generated-block list splices: "
		"every marker must be matched by exactly one generated text");
}

} // namespace WaterDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many Gerstner trains one water body may stack (`8`, the plan's upper bound).
///
/// Eight is the number that fits ONE `vec4[8]` direction/steepness row plus one `vec4[8]` phase row, i.e.
/// 256 bytes of the frame block -- small enough that the whole per-frame block stays a single `memcpy`.
inline constexpr std::uint32_t KWaterMaxGerstnerWaves = 8;

/// @brief The hard ceiling `WaterClampWaves` enforces on `sum(Steepness)`.
///
/// Deliberately BELOW 1.0: the loop-closing condition of a Gerstner stack is `sum(Q_i * k_i * A_i) < 1`,
/// and 0.95 leaves the 5 % headroom a float-precision shader needs at a crest.
inline constexpr float KWaterMaxTotalSteepness = 0.95f;

/// @brief Gravity the deep-water dispersion relation uses (`omega = sqrt(g * k) * Speed`).
inline constexpr float KWaterGravity = 9.81f;

/// @brief Bytes of one GPU wave row pair (`Waves[i]` + `WavePhase[i]`), mirrored by the GLSL block.
///
/// The pair is `WaterFrame.block`'s `vec4 Waves[8]` / `vec4 WavePhase[8]`, i.e. TWO `FVec4` rows -- the C++
/// vector the frame fill and the CPU reference already use -- so the 32 is `2 * sizeof(FVec4)` rather than a
/// counted literal.
inline constexpr std::uint32_t KWaterWaveRowBytes =
	static_cast<std::uint32_t>(2u * sizeof(FVec4));
static_assert(KWaterWaveRowBytes == 32u,
	"one wave is a `vec4` direction row plus a `vec4` phase row: 2 x 16 B");

/// @brief The physical Fresnel reflectance of a water / air interface at normal incidence.
inline constexpr float KWaterFresnelF0 = 0.02f;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One directional Gerstner train.
///
/// `Steepness` is the dimensionless `Q * k * A` product: a train displaces horizontally by
/// `Steepness / k` metres and vertically by the same amount, so the amplitude is a function of the
/// wavelength and the steepness alone. Keeping it that way is what makes `sum(Steepness)` the exact
/// anti-knot budget instead of an empirical weight.
struct FGerstnerWave
{
	/// @brief Horizontal travel direction in world XZ (normalised on use; a zero vector becomes `+X`).
	FVec2 Direction{ 1.0f, 0.0f };

	/// @brief Dimensionless steepness (`0..1`); the clamp budget is the SUM over the stack.
	float Steepness = 0.10f;

	/// @brief Crest-to-crest wavelength in metres (`k = 2 * pi / Wavelength`).
	float Wavelength = 24.0f;

	/// @brief Phase-speed multiplier on the deep-water `sqrt(g * k)` dispersion.
	float Speed = 1.0f;
};

/// @brief The eight default fantasy-ocean trains (`sum(Steepness) == 0.83`, so nothing is clamped).
///
/// Four long swell trains carry the silhouette, three mid-scale trains break it up, and one short train
/// supplies the sparkle the sun lobe glints off. Directions are spread over the compass so the surface
/// never reads as a corduroy pattern, and the wavelengths are geometrically spaced so the spectrum is
/// continuous rather than three discrete notes.
[[nodiscard]] inline std::array<FGerstnerWave, KWaterMaxGerstnerWaves> MakeDefaultGerstnerWaves() noexcept
{
	std::array<FGerstnerWave, KWaterMaxGerstnerWaves> Waves{};

	// 0..2: the long swell. Amplitude = Steepness * Wavelength / (2 * pi) ~ 1.0 m / 0.60 m / 0.37 m.
	Waves[0] = FGerstnerWave{ FVec2{ 1.00f, 0.15f }, 0.150f, 42.0f, 1.00f };
	Waves[1] = FGerstnerWave{ FVec2{ 0.80f, -0.60f }, 0.140f, 27.0f, 1.10f };
	Waves[2] = FGerstnerWave{ FVec2{ 0.35f, 1.00f }, 0.130f, 18.0f, 1.20f };

	// 3..5: the mid band that turns the swell into a sea.
	Waves[3] = FGerstnerWave{ FVec2{ -0.70f, 0.70f }, 0.120f, 11.0f, 1.35f };
	Waves[4] = FGerstnerWave{ FVec2{ 1.00f, 0.40f }, 0.100f, 7.5f, 1.50f };
	Waves[5] = FGerstnerWave{ FVec2{ -0.30f, 1.00f }, 0.080f, 5.0f, 1.60f };

	// 6..7: the capillary sparkle the GGX lobe glints off.
	Waves[6] = FGerstnerWave{ FVec2{ 0.60f, 1.00f }, 0.060f, 3.2f, 1.80f };
	Waves[7] = FGerstnerWave{ FVec2{ -1.00f, 0.20f }, 0.050f, 2.2f, 2.00f };

	return Waves;
}

/// @brief Everything the wave stack, the optics, the foam, the caustics and the mesh are configured with.
///
/// The defaults are the plan's fantasy defaults: a 256 m water patch centred on the camera, eight Gerstner
/// trains, the `{0.42, 0.14, 0.06}` absorption triple, `F0 = 0.02` and a 1.5 m foam band.
struct FWaterConfig
{
	/// @brief World Y of the (flat) mean water surface, in metres.
	float WaterLevelY = 0.0f;

	/// @brief The eight Gerstner trains; only the first `WaveCount` are live.
	std::array<FGerstnerWave, KWaterMaxGerstnerWaves> Waves = MakeDefaultGerstnerWaves();

	/// @brief Live train count (clamped to `[1, KWaterMaxGerstnerWaves]`; the plan asks for 4..8).
	std::uint32_t WaveCount = KWaterMaxGerstnerWaves;

	/// @brief Ceiling `WaterClampWaves` enforces on the total steepness (clamped to `(0, 0.95]`).
	float MaxTotalSteepness = KWaterMaxTotalSteepness;

	/// @brief Beer-Lambert absorption per metre, per channel (`{0.42, 0.14, 0.06}` is the plan's tuning).
	FVec3 AbsorptionRGB{ 0.42f, 0.14f, 0.06f };

	/// @brief The in-scattering radiance deep water converges to (`T -> 0`).
	FVec3 ScatterColor{ 0.020f, 0.085f, 0.155f };

	/// @brief Schlick normal-incidence reflectance (clamped to `[0, 1]`; the physical value is `0.02`).
	float F0 = KWaterFresnelF0;

	/// @brief GGX roughness of the water surface (clamped to `[0.01, 1]`).
	float Roughness = 0.08f;

	/// @brief Screen-space refraction offset in UV units, divided by the water depth on the way in.
	float RefractionStrength = 0.020f;

	/// @brief Water depth (metres) below which the depth source of the shoreline foam starts to appear.
	float FoamDepth = 1.5f;

	/// @brief Foam coverage multiplier (`0` disables the foam entirely).
	float FoamIntensity = 1.0f;

	/// @brief Frequency (cycles per metre) of the foam's break-up noise.
	float FoamNoiseScale = 0.85f;

	/// @brief Strength of the double-layer Voronoi caustic web on the seabed.
	float CausticsStrength = 0.85f;

	/// @brief Spatial frequency (cycles per metre) of the caustic cells.
	float CausticsScale = 0.65f;

	/// @brief Per-metre extinction of the caustic web with depth (deeper water is calmer).
	float CausticsDepthFalloff = 0.09f;

	/// @brief Flow animation rate (cycles per second) of the dual-phase flowmap.
	float FlowSpeed = 0.11f;

	/// @brief Spatial frequency (cycles per metre) of the flowmap's detail normal.
	float FlowScale = 0.35f;

	/// @brief How strongly the flow detail perturbs the Gerstner normal (`0 .. 1`).
	float FlowNormalStrength = 0.35f;

	/// @brief Water depth clamp (metres): beyond this the water is treated as infinitely deep.
	float MaxWaterDepth = 64.0f;

	/// @brief Quads per mesh edge (the water patch is a `MeshResolution x MeshResolution` grid).
	std::uint32_t MeshResolution = 96;

	/// @brief World extent (metres) of the camera-centred water patch.
	float MeshWorldSize = 256.0f;

	/// @brief Colour format the water pipeline is built for (must match the target the consumer draws to).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Depth format the water pipeline is built for (`Reverse-Z`: near == 1.0, far == 0.0).
	ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU-facing value types (frozen layouts: static_assert'ed here AND mirrored in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The whole per-frame water block (`544 B`, std140-compatible field for field).
///
/// Layout: `2 mat4` (128) + ten `vec4` (160) + `vec4 Waves[8]` (128) + `vec4 WavePhase[8]` (128) = 544.
/// Every member after the matrices is a `vec4`, so the std140 offsets are the C++ offsets with no padding
/// to reason about -- which is what lets `KWaterGlsl` name the same members in the same order.
struct FWaterGpuFrame
{
	/// @brief The frame's Reverse-Z `ViewProj` (the water mesh is projected with it).
	FMat4 ViewProj;

	/// @brief `inverse(ViewProj)`: the Reverse-Z inverse projection the depth reconstruction needs.
	FMat4 InvViewProj;

	/// @brief `xyz` == eye position, `w` == time in seconds.
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` == unit vector TOWARDS the sun, `w` == sun intensity.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `x` == water level Y, `y` == live wave count, `z` == total steepness, `w` == mesh world size.
	FVec4 SurfaceParams{ 0.0f, 0.0f, 0.0f, 256.0f };

	/// @brief `rgb` == absorption per metre, `w` == the water depth clamp.
	FVec4 Absorption{ 0.42f, 0.14f, 0.06f, 64.0f };

	/// @brief `x` == F0, `y` == roughness, `z` == refraction strength, `w` == foam depth.
	FVec4 Optics{ 0.02f, 0.08f, 0.02f, 1.5f };

	/// @brief `x` == foam intensity, `y` == foam noise scale, `z` == SDF foam range (m), `w` == SDF extent.
	FVec4 Foam{ 1.0f, 0.85f, 4.0f, 256.0f };

	/// @brief `x` == caustic strength, `y` == caustic scale, `z` == caustic time, `w` == depth falloff.
	FVec4 Caustics{ 0.85f, 0.65f, 0.0f, 0.09f };

	/// @brief `x` == flow speed, `y` == flow scale, `z` == phase 0, `w` == phase 1.
	FVec4 Flow{ 0.11f, 0.35f, 0.0f, 0.5f };

	/// @brief `rgb` == deep-water in-scattering colour, `w` == flow normal strength.
	FVec4 Scatter{ 0.02f, 0.085f, 0.155f, 0.35f };

	/// @brief `x` / `y` == target extent, `z` / `w` == its reciprocal (the shader's pixel -> uv mapping).
	FVec4 Extent{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Per train: `x` / `y` == direction, `z` == steepness, `w` == wavenumber `k`.
	std::array<FVec4, KWaterMaxGerstnerWaves> Waves{};

	/// @brief Per train: `x` == angular frequency `omega`, `y` == amplitude, `z` == wavelength, `w` == speed.
	std::array<FVec4, KWaterMaxGerstnerWaves> WavePhase{};
};

static_assert(sizeof(FWaterGpuFrame) == WaterDetail::KWaterBlockBytes,
	"the water frame block must be the generated std140 size of `WaterFrame.block` (544 B)");
static_assert(offsetof(FWaterGpuFrame, ViewProj) == WaterDetail::KWaterOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, InvViewProj) == WaterDetail::KWaterOffset_InvViewProj,
	"InvViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, CameraPosition) == WaterDetail::KWaterOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, SunDirection) == WaterDetail::KWaterOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, SurfaceParams) == WaterDetail::KWaterOffset_SurfaceParams,
	"SurfaceParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Absorption) == WaterDetail::KWaterOffset_Absorption,
	"Absorption: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Optics) == WaterDetail::KWaterOffset_Optics,
	"Optics: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Foam) == WaterDetail::KWaterOffset_Foam,
	"Foam: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Caustics) == WaterDetail::KWaterOffset_Caustics,
	"Caustics: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Flow) == WaterDetail::KWaterOffset_Flow,
	"Flow: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Scatter) == WaterDetail::KWaterOffset_Scatter,
	"Scatter: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Extent) == WaterDetail::KWaterOffset_Extent,
	"Extent: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, Waves) == WaterDetail::KWaterOffset_Waves,
	"Waves: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FWaterGpuFrame, WavePhase) == WaterDetail::KWaterOffset_WavePhase,
	"WavePhase: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FWaterGpuFrame::Waves) == WaterDetail::KWaterSpan_Waves
		&& sizeof(FWaterGpuFrame::WavePhase) == WaterDetail::KWaterSpan_WavePhase,
	"each std140 `vec4[8]` train table spans exactly the generated span (128 B)");

/// @brief The 16 B push-constant block the water mesh's vertex stage reads (`uMeshParams` in GLSL).
///
/// A push constant (not a UBO member) because the mesh granularity is a PASS property: the same frame
/// block serves a coarse far-field patch and a fine near-field one, and switching it costs no upload.
///
/// `MeshCenterX` / `MeshCenterZ` fill what used to be two reserved words and are the ONLY thing that
/// decides where the patch sits (the vertex stage is `BaseXZ = uMeshParams.zw + (Local - 0.5) * Size`):
///   - an ANCHORED body (a lake / a river / a valley basin, `bAnchorMeshToWorld == true`) puts the patch
///     on its own world centre, so the shoreline, the mesh boundary and every vertex are pinned to the
///     world and never move when the eye does;
///   - the open ocean (`false`) puts it on the eye SNAPPED to a whole cell (`floor(eye / cell) * cell`),
///     which follows the eye and still produces zero per-vertex swimming once the eye moves a fraction
///     of a cell (the offsets stay on the same lattice).
struct FWaterPassPush
{
	/// @brief Quads per mesh edge (`gl_VertexIndex / 6` decodes the cell from it).
	float MeshResolution = 96.0f;

	/// @brief World extent of the patch, in metres.
	float MeshWorldSize = 256.0f;

	/// @brief World `X` of the patch centre (`FWaterDrawDesc::MeshCenterXZ.X` when anchored).
	float MeshCenterX = 0.0f;

	/// @brief World `Z` of the patch centre (`FWaterDrawDesc::MeshCenterXZ.Y` when anchored).
	float MeshCenterZ = 0.0f;
};

// The C++ mirror stays FLAT (the module fills four floats) while the stage reads one `vec4`: the `.block`
// owns the row, and every float is pinned against the generated offset, so "flat scalar N" and
// "component N of `uMeshParams`" are the SAME byte by proof.
static_assert(sizeof(FWaterPassPush) == WaterDetail::KWaterPassBlockBytes,
	"the water push block must be the generated std430 range of `WaterPassPush.block` (16 B)");
static_assert(offsetof(FWaterPassPush, MeshResolution) == WaterDetail::KWaterPassOffset_MeshParams
		&& offsetof(FWaterPassPush, MeshWorldSize) == WaterDetail::KWaterPassOffset_MeshParams + 4u
		&& offsetof(FWaterPassPush, MeshCenterX) == WaterDetail::KWaterPassOffset_MeshParams + 8u
		&& offsetof(FWaterPassPush, MeshCenterZ) == WaterDetail::KWaterPassOffset_MeshParams + 12u,
	"the four mesh floats must fill the generated `uMeshParams` row");

/// @brief What `EvaluateGerstnerCpu` answers for one undisplaced world position.
struct FWaterSurfaceSample
{
	/// @brief The Gerstner displacement (metres): add it to the flat `(x, WaterLevelY, z)` point.
	FVec3 Displacement{ 0.0f, 0.0f, 0.0f };

	/// @brief The displaced surface point `(x + D.x, WaterLevelY + D.y, z + D.z)`.
	FVec3 Position{ 0.0f, 0.0f, 0.0f };

	/// @brief `dP/dx`: the tangent along world +X.
	FVec3 Tangent{ 1.0f, 0.0f, 0.0f };

	/// @brief `dP/dz`: the bitangent along world +Z.
	FVec3 Bitangent{ 0.0f, 0.0f, 1.0f };

	/// @brief `normalize(cross(Bitangent, Tangent))`: the shading normal (unit, +Y for a flat surface).
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief Determinant of the horizontal map `(x, z) -> (P.x, P.z)`; positive == no fold / no knot.
	float Jacobian = 1.0f;
};

/// @brief The Vlachos dual-phase flow state for one instant.
struct FWaterFlowPhases
{
	/// @brief `fract(Time * FlowSpeed)`.
	float Phase0 = 0.0f;

	/// @brief `fract(Time * FlowSpeed + 0.5)`: exactly half a cycle behind `Phase0`.
	float Phase1 = 0.0f;

	/// @brief `|2 * Phase0 - 1|`: the triangle weight of the SECOND layer (`0` at mid-cycle, `1` at the wrap).
	float Blend = 0.0f;
};

/// @brief Live counters; every field is an observable a regression can assert on.
struct FWaterStats
{
	/// @brief Total water passes recorded.
	std::uint64_t WaterPasses = 0;

	/// @brief Vertices the last recorded pass submitted.
	std::uint32_t DrawnVertices = 0;

	/// @brief Triangles the last recorded pass submitted (`MeshResolution^2 * 2`).
	std::uint32_t DrawnTriangles = 0;

	/// @brief Live Gerstner trains (after the clamp).
	std::uint32_t LiveWaveCount = 0;

	/// @brief `sum(Steepness)` of the live stack (`<= KWaterMaxTotalSteepness` by construction).
	float TotalSteepness = 0.0f;

	/// @brief Total `Initialize` calls that produced a live GPU half.
	std::uint64_t GpuInitializations = 0;

	// ── Stage 3A counters (appended: every pre-existing field keeps its offset) ────────────────────

	/// @brief Passes recorded through the `Plugins/Rendering/Material` route (live PSO + bound instance).
	std::uint64_t MaterialPasses = 0;

	/// @brief Passes that ASKED for the material route and fell back to the native optics path.
	std::uint64_t MaterialFallbacks = 0;

	/// @brief `true` == the last material PSO resolution succeeded (mirrors `IsUsingMaterialPipeline`).
	bool bUsingMaterialPipeline = false;

	// ── W2C.5 counters (appended: every pre-existing field keeps its offset) ─────────────────────

	/// @brief `BuildWaterQuadTree` calls served (one per quad-tree pass plus every explicit build).
	std::uint64_t QuadTreeBuilds = 0;

	/// @brief Nodes the LAST build emitted.
	std::uint32_t QuadTreeNodeCount = 0;

	/// @brief Quad-tree passes that actually recorded a draw.
	std::uint64_t QuadTreePasses = 0;

	/// @brief Quad-tree passes that fell back to the fixed patch (no quad-tree pipeline on this device).
	std::uint64_t QuadTreeFallbacks = 0;

	/// @brief Water-info bakes (`BakeWaterInfoCpu`).
	std::uint64_t WaterInfoBakes = 0;

	/// @brief Water-info uploads (both the blocking and the frame-recorded flavour).
	std::uint64_t WaterInfoUploads = 0;

	/// @brief How many of those uploaded the WHOLE image (the rest were partial rectangles).
	std::uint64_t WaterInfoFullUploads = 0;

	/// @brief `SampleWaterInfoCpu` queries served (swimming / foliage / foam consumers).
	std::uint64_t WaterInfoQueries = 0;

	/// @brief `EvaluateUnderwaterState` calls served.
	std::uint64_t UnderwaterEvaluations = 0;

	// ── The optics-energy counter (appended: every pre-existing field keeps its offset) ───────────

	/// @brief Passes shaded with NO sky producer installed, i.e. reflecting the neutral unit-radiance
	///        placeholder instead of a real sky (`WaterShaders::BuildFragmentGlsl`'s `#else` branch).
	///
	/// This is the caller's marker that the reflection has no producer behind it: a frame with a non-zero
	/// value here is showing a unit sky, not the project's atmosphere. The plugin deliberately carries no
	/// invented sky colour to hide that state (see `WaterSkyRadiance`).
	std::uint64_t SkyPlaceholderPasses = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Pure CPU reference helpers (the SAME expression tree as the GLSL -- the Sandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A safe `Direction`: a (near-)zero vector becomes `+X` instead of poisoning the wave.
[[nodiscard]] inline FVec2 WaterSafeDirection(FVec2 Direction) noexcept
{
	const float LengthSq = Direction.X * Direction.X + Direction.Y * Direction.Y;
	if (!(LengthSq > 1.0e-12f))
	{
		return FVec2{ 1.0f, 0.0f };
	}
	const float Inv = 1.0f / std::sqrt(LengthSq);
	return FVec2{ Direction.X * Inv, Direction.Y * Inv };
}

/// @brief `k = 2 * pi / Wavelength` (a non-positive wavelength is treated as `0.05 m`).
[[nodiscard]] inline float WaterWaveNumber(float Wavelength) noexcept
{
	const float Safe = (Wavelength > 0.05f) ? Wavelength : 0.05f;
	return (2.0f * KPi) / Safe;
}

/// @brief The deep-water angular frequency `omega = sqrt(g * k) * Speed` the shader also computes.
[[nodiscard]] inline float WaterWaveAngularFrequency(float Wavelength, float Speed) noexcept
{
	const float SafeSpeed = (Speed > 1.0e-4f) ? Speed : 1.0e-4f;
	return std::sqrt(KWaterGravity * WaterWaveNumber(Wavelength)) * SafeSpeed;
}

/// @brief The vertical (== horizontal) amplitude of a train: `A = Steepness / k`.
[[nodiscard]] inline float WaterWaveAmplitude(float Steepness, float Wavelength) noexcept
{
	const float SafeSteepness = (Steepness > 0.0f) ? Steepness : 0.0f;
	return SafeSteepness / WaterWaveNumber(Wavelength);
}

/// @brief `sum(max(Steepness, 0))` over the first `Count` trains of a span.
[[nodiscard]] inline float WaterTotalSteepness(std::span<const FGerstnerWave> Waves) noexcept
{
	float Total = 0.0f;
	for (const FGerstnerWave& Wave : Waves)
	{
		Total += (Wave.Steepness > 0.0f) ? Wave.Steepness : 0.0f;
	}
	return Total;
}

/// @brief Copies `In` into `Out` (up to `KWaterMaxGerstnerWaves`), normalising directions and scaling the
///        whole stack so `sum(Steepness) <= MaxTotalSteepness`.
///
/// Scaling (rather than dropping trains) is what keeps the SHAPE of the sea: the relative weight of the
/// long swell and the capillary sparkle is preserved, only the overall steepness budget is honoured.
/// @return The number of live trains written (`0` for an empty input).
[[nodiscard]] inline std::uint32_t WaterClampWaves(std::span<const FGerstnerWave> In, float MaxTotalSteepness,
	std::span<FGerstnerWave> Out) noexcept
{
	const std::size_t Count = (In.size() < KWaterMaxGerstnerWaves) ? In.size() : KWaterMaxGerstnerWaves;
	const std::size_t Room = (Out.size() < Count) ? Out.size() : Count;

	const float Ceiling = (MaxTotalSteepness > 0.0f)
		? ((MaxTotalSteepness < KWaterMaxTotalSteepness) ? MaxTotalSteepness : KWaterMaxTotalSteepness)
		: KWaterMaxTotalSteepness;

	std::size_t Live = 0;
	float       Total = 0.0f;
	for (std::size_t Index = 0; Index < Room; ++Index)
	{
		FGerstnerWave Wave = In[Index];
		Wave.Direction = WaterSafeDirection(Wave.Direction);
		Wave.Steepness = (Wave.Steepness > 0.0f) ? Wave.Steepness : 0.0f;
		Wave.Wavelength = (Wave.Wavelength > 0.05f) ? Wave.Wavelength : 0.05f;
		Wave.Speed = (Wave.Speed > 1.0e-4f) ? Wave.Speed : 1.0e-4f;
		Out[Index] = Wave;
		Total += Wave.Steepness;
		++Live;
	}
	for (std::size_t Index = Live; Index < Out.size(); ++Index)
	{
		Out[Index] = FGerstnerWave{ FVec2{ 1.0f, 0.0f }, 0.0f, 24.0f, 1.0f };
	}
	if (!(Total > 0.0f))
	{
		return static_cast<std::uint32_t>(Live);
	}
	if (Total > Ceiling)
	{
		// The anti-knot clamp: `sum(Steepness)` is the horizontal Jacobian's budget, so scaling every
		// steepness by the same factor preserves the spectrum's shape and still guarantees `J > 0`.
		const float Scale = Ceiling / Total;
		for (std::size_t Index = 0; Index < Live; ++Index)
		{
			Out[Index].Steepness *= Scale;
		}
	}
	return static_cast<std::uint32_t>(Live);
}

/// @brief The per-train constants BOTH the CPU reference and the shader evaluate.
///
/// `Omega` is computed here (not in the shader) so the two sides cannot disagree by one ULP of `sqrt`.
struct FWaterWaveConstants
{
	FVec2 Direction{ 1.0f, 0.0f };
	float Steepness = 0.0f;
	float WaveNumber = 1.0f;
	float Omega = 0.0f;
	float Amplitude = 0.0f;
};

/// @brief Resolves one train into the constants the sum needs.
[[nodiscard]] inline FWaterWaveConstants WaterResolveWave(const FGerstnerWave& Wave) noexcept
{
	FWaterWaveConstants Out{};
	Out.Direction = WaterSafeDirection(Wave.Direction);
	Out.Steepness = (Wave.Steepness > 0.0f) ? Wave.Steepness : 0.0f;
	Out.WaveNumber = WaterWaveNumber(Wave.Wavelength);
	Out.Omega = WaterWaveAngularFrequency(Wave.Wavelength, Wave.Speed);
	Out.Amplitude = WaterWaveAmplitude(Out.Steepness, Wave.Wavelength);
	return Out;
}

/// @brief The multi-train Gerstner sum: displacement, tangent `dP/dx`, bitangent `dP/dz`, normal, Jacobian.
///
/// The exact arithmetic both sides run, train by train (`S` = steepness, `k` = wavenumber,
/// `f = k * dot(d, xz) - omega * t`, `C = cos f`, `N = sin f`):
/// @code
///   D  += (A * d.x * C,  A * N,  A * d.y * C)
///   T  += (-S * d.x * d.x * N,  S * d.x * C,  -S * d.x * d.y * N)
///   B  += (-S * d.x * d.y * N,  S * d.y * C,  -S * d.y * d.y * N)
///   normal = normalize(cross(B, T))
/// @endcode
/// Because `A * k == S`, the horizontal derivative terms are the steepness itself -- which is exactly why
/// the Jacobian `T.x * B.z - B.x * T.z` stays positive while `sum(S) < 1`.
/// @return `false` only for an empty stack (the outputs then describe calm water).
[[nodiscard]] inline bool EvaluateGerstnerCpu(std::span<const FGerstnerWave> Waves, float WorldX, float WorldZ,
	float TimeSeconds, float WaterLevelY, FWaterSurfaceSample& OutSample) noexcept
{
	FVec3 Displacement{ 0.0f, 0.0f, 0.0f };
	FVec3 Tangent{ 1.0f, 0.0f, 0.0f };
	FVec3 Bitangent{ 0.0f, 0.0f, 1.0f };

	std::size_t Live = 0;
	for (const FGerstnerWave& Wave : Waves)
	{
		if (Live >= KWaterMaxGerstnerWaves)
		{
			break;
		}
		++Live;
		if (!(Wave.Steepness > 0.0f))
		{
			continue;
		}
		const FWaterWaveConstants Constants = WaterResolveWave(Wave);
		const float Phase = Constants.WaveNumber * (Constants.Direction.X * WorldX + Constants.Direction.Y * WorldZ)
			- Constants.Omega * TimeSeconds;
		const float CosPhase = std::cos(Phase);
		const float SinPhase = std::sin(Phase);

		const float Dx = Constants.Direction.X;
		const float Dz = Constants.Direction.Y;
		const float S  = Constants.Steepness;

		Displacement.X += Constants.Amplitude * Dx * CosPhase;
		Displacement.Z += Constants.Amplitude * Dz * CosPhase;
		Displacement.Y += Constants.Amplitude * SinPhase;

		Tangent.X += -S * Dx * Dx * SinPhase;
		Tangent.Y += S * Dx * CosPhase;
		Tangent.Z += -S * Dx * Dz * SinPhase;

		Bitangent.X += -S * Dx * Dz * SinPhase;
		Bitangent.Y += S * Dz * CosPhase;
		Bitangent.Z += -S * Dz * Dz * SinPhase;
	}

	OutSample.Displacement = Displacement;
	OutSample.Tangent = Tangent;
	OutSample.Bitangent = Bitangent;
	OutSample.Normal = Bitangent.Cross(Tangent).Normalized();
	if (!(OutSample.Normal.Y > 0.0f))
	{
		// A folded surface would give a downward normal; the clamp makes this unreachable, and the fallback
		// keeps a NaN out of a buoyancy query if a caller bypassed `WaterClampWaves`.
		OutSample.Normal = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutSample.Jacobian = Tangent.X * Bitangent.Z - Bitangent.X * Tangent.Z;
	OutSample.Position = FVec3{ WorldX + Displacement.X, WaterLevelY + Displacement.Y, WorldZ + Displacement.Z };
	return Live > 0u;
}

/// @brief The Vlachos dual-phase flow state at `TimeSeconds` (`Phase0` / `Phase1` / `Blend`).
///
/// `Phase1` is `Phase0 + 0.5` wrapped by the SAME fractional part, so the two phases are always exactly
/// half a cycle apart and the second layer is at mid-cycle when the first one wraps.
[[nodiscard]] inline FWaterFlowPhases WaterFlowPhasesCpu(float TimeSeconds, float FlowSpeed) noexcept
{
	const float Speed = (FlowSpeed > 0.0f) ? FlowSpeed : 0.0f;
	const float Raw = TimeSeconds * Speed;
	const float Phase0 = Raw - std::floor(Raw);

	FWaterFlowPhases Out{};
	Out.Phase0 = Phase0;
	const float Half = Phase0 + 0.5f;
	Out.Phase1 = Half - std::floor(Half);
	Out.Blend = std::fabs(2.0f * Phase0 - 1.0f);
	return Out;
}

/// @brief The two layer weights for a flow state: `w0 = 1 - Blend`, `w1 = Blend` (they sum to exactly 1).
///
/// The triangle wave is the whole trick: as `Phase0 -> 1` (the moment `fract` wraps) `Blend -> 1`, so the
/// WRAPPING layer's weight reaches zero exactly when its offset jumps back to the start.
[[nodiscard]] inline FVec2 WaterFlowWeights(const FWaterFlowPhases& Phases) noexcept
{
	const float Blend = (Phases.Blend > 0.0f) ? ((Phases.Blend < 1.0f) ? Phases.Blend : 1.0f) : 0.0f;
	return FVec2{ 1.0f - Blend, Blend };
}

/// @brief Beer-Lambert transmittance at one depth: `exp(-Absorption * max(Depth, 0))`, per channel.
///
/// Exactly `1` at `Depth == 0` (the shoreline is not tinted by a constant), strictly decreasing in depth,
/// and per channel: with `{0.42, 0.14, 0.06}` red dies ~7x faster than blue, which is the shallow-cyan ->
/// deep-gem-blue gradient.
[[nodiscard]] inline FVec3 WaterBeerLambert(FVec3 Absorption, float Depth) noexcept
{
	const float SafeDepth = (Depth > 0.0f) ? Depth : 0.0f;
	const float R = (Absorption.X > 0.0f) ? Absorption.X : 0.0f;
	const float G = (Absorption.Y > 0.0f) ? Absorption.Y : 0.0f;
	const float B = (Absorption.Z > 0.0f) ? Absorption.Z : 0.0f;
	return FVec3{ std::exp(-R * SafeDepth), std::exp(-G * SafeDepth), std::exp(-B * SafeDepth) };
}

/// @brief The transmitted-plus-in-scattered water colour: `Bottom * T + Scatter * (1 - T)`.
[[nodiscard]] inline FVec3 WaterApplyAbsorption(FVec3 BottomColor, FVec3 ScatterColor, FVec3 Absorption,
	float Depth) noexcept
{
	const FVec3 T = WaterBeerLambert(Absorption, Depth);
	return FVec3{ BottomColor.X * T.X + ScatterColor.X * (1.0f - T.X),
		BottomColor.Y * T.Y + ScatterColor.Y * (1.0f - T.Y),
		BottomColor.Z * T.Z + ScatterColor.Z * (1.0f - T.Z) };
}

/// @brief Schlick's Fresnel: `F = F0 + (1 - F0) * (1 - cos)^5`, with `cos` the clamped `N dot V`.
///
/// `F(cos == 1) == F0` and `F(cos == 0) == 1` EXACTLY, which is what the Sandbox grades: the physical
/// `F0 = 0.02` at normal incidence and total reflection at grazing incidence.
[[nodiscard]] inline float WaterSchlickFresnel(float CosTheta, float F0) noexcept
{
	const float SafeF0 = (F0 > 0.0f) ? ((F0 < 1.0f) ? F0 : 1.0f) : 0.0f;
	const float Cos = (CosTheta > 0.0f) ? ((CosTheta < 1.0f) ? CosTheta : 1.0f) : 0.0f;
	const float OneMinus = 1.0f - Cos;
	const float Squared = OneMinus * OneMinus;
	return SafeF0 + (1.0f - SafeF0) * Squared * Squared * OneMinus;
}

/// @brief The GGX / Trowbridge-Reitz normal distribution `D(NdotH, roughness)`.
[[nodiscard]] inline float WaterGgxDistribution(float NdotH, float Roughness) noexcept
{
	const float SafeRoughness = (Roughness > 0.01f) ? ((Roughness < 1.0f) ? Roughness : 1.0f) : 0.01f;
	const float Alpha = SafeRoughness * SafeRoughness;
	const float AlphaSq = Alpha * Alpha;
	const float Cos = (NdotH > 0.0f) ? ((NdotH < 1.0f) ? NdotH : 1.0f) : 0.0f;
	const float Denominator = Cos * Cos * (AlphaSq - 1.0f) + 1.0f;
	return AlphaSq / (KPi * Denominator * Denominator);
}

/// @brief The Smith-Schlick masking-shadowing term `G(NdotV, NdotL, roughness)`.
[[nodiscard]] inline float WaterGgxGeometry(float NdotV, float NdotL, float Roughness) noexcept
{
	const float SafeRoughness = (Roughness > 0.01f) ? ((Roughness < 1.0f) ? Roughness : 1.0f) : 0.01f;
	const float K = (SafeRoughness + 1.0f) * (SafeRoughness + 1.0f) / 8.0f;
	const float V = (NdotV > 0.0f) ? ((NdotV < 1.0f) ? NdotV : 1.0f) : 0.0f;
	const float L = (NdotL > 0.0f) ? ((NdotL < 1.0f) ? NdotL : 1.0f) : 0.0f;
	const float Gv = V / (V * (1.0f - K) + K);
	const float Gl = L / (L * (1.0f - K) + K);
	return Gv * Gl;
}

/// @brief The Hash used by the Voronoi caustic, mirrored bit for bit by the GLSL `WaterHash2`.
[[nodiscard]] inline float WaterFract(float Value) noexcept
{
	return Value - std::floor(Value);
}

/// @brief A deterministic 2D -> 2D hash (`float` arithmetic only, so the CPU and the GPU agree).
[[nodiscard]] inline FVec2 WaterHash2(FVec2 P) noexcept
{
	const float X = WaterFract(P.X * 0.1031f);
	const float Y = WaterFract(P.Y * 0.1030f);
	const float Z = WaterFract(P.X * 0.0973f);
	const float D = X * (Y + 33.33f) + Y * (Z + 33.33f) + Z * (X + 33.33f);
	const float Hx = X + D;
	const float Hy = Y + D;
	const float Hz = Z + D;
	return FVec2{ WaterFract((Hx + Hy) * Hz), WaterFract((Hx + Hz) * Hy) };
}

/// @brief One Voronoi layer of the caustic web: `1` exactly on a cell boundary, `0` deep inside a cell.
///
/// The `F2 - F1` distance difference is the standard "web" construction: it is what makes light focus into
/// thin bright filaments along the cell edges instead of into blobs at the cell centres.
[[nodiscard]] inline float WaterCausticLayer(FVec2 P) noexcept
{
	const FVec2 Cell{ std::floor(P.X), std::floor(P.Y) };
	const FVec2 Local{ P.X - Cell.X, P.Y - Cell.Y };

	float Nearest = 8.0f;
	float Second = 8.0f;
	for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
	{
		for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
		{
			const FVec2 Neighbor{ static_cast<float>(OffsetX), static_cast<float>(OffsetY) };
			const FVec2 Jitter = WaterHash2(FVec2{ Cell.X + Neighbor.X, Cell.Y + Neighbor.Y });
			const float DeltaX = Neighbor.X + Jitter.X - Local.X;
			const float DeltaY = Neighbor.Y + Jitter.Y - Local.Y;
			const float Distance = DeltaX * DeltaX + DeltaY * DeltaY;
			if (Distance < Nearest)
			{
				Second = Nearest;
				Nearest = Distance;
			}
			else if (Distance < Second)
			{
				Second = Distance;
			}
		}
	}

	const float Edge = std::sqrt(Second) - std::sqrt(Nearest);
	// `1 - smoothstep(0, 0.55, Edge)`: the filament is ~0.55 cell units wide, which is what a caustic
	// looks like after the water lens has spread it.
	const float T = (Edge > 0.0f) ? ((Edge < 0.55f) ? (Edge / 0.55f) : 1.0f) : 0.0f;
	const float Smooth = T * T * (3.0f - 2.0f * T);
	return 1.0f - Smooth;
}

/// @brief The double-layer, counter-flowing Voronoi caustic the seabed receives.
///
/// Two copies of the web travel in OPPOSITE directions at different scales, which is the cheapest honest
/// approximation of the interference pattern a real moving surface produces: the two layers periodically
/// reinforce (a bright knot) and cancel (a quiet patch) instead of sliding rigidly across the sand.
[[nodiscard]] inline float WaterVoronoiCaustics(FVec2 WorldXZ, float TimeSeconds, float Scale) noexcept
{
	const float SafeScale = (Scale > 0.01f) ? Scale : 0.01f;
	const FVec2 LayerA{ WorldXZ.X * SafeScale + TimeSeconds * 0.06f, WorldXZ.Y * SafeScale + TimeSeconds * 0.037f };
	const float A = WaterCausticLayer(LayerA);
	const FVec2 LayerB{ WorldXZ.X * SafeScale * 1.37f - TimeSeconds * 0.045f,
		WorldXZ.Y * SafeScale * 1.37f - TimeSeconds * 0.071f };
	const float B = WaterCausticLayer(LayerB);
	const float Combined = A * (0.65f + 0.35f * B);
	return (Combined > 0.0f) ? ((Combined < 1.0f) ? Combined : 1.0f) : 0.0f;
}

/// @brief The inverse of a 4x4 matrix (column-major, MESA's cofactor formulation).
///
/// The plugin needs `inverse(ViewProj)` to undo a Reverse-Z projection, and `FMat4` deliberately ships no
/// inverse: an engine-wide one would invite consumers to invert a matrix per frame. Inverting ONCE per
/// pass and handing the result in `FWaterGpuFrame::InvViewProj` is the honest cost model.
/// @return `false` for a singular matrix (the outputs are then left untouched).
[[nodiscard]] inline bool WaterInvertMat4(const FMat4& In, FMat4& Out) noexcept
{
	const float* m = In.M;
	float        Inv[16];

	Inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14]
		+ m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	Inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14]
		- m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	Inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13]
		+ m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	Inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13]
		- m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	Inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14]
		- m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	Inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14]
		+ m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	Inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13]
		- m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	Inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13]
		+ m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	Inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14]
		+ m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	Inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14]
		- m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	Inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13]
		+ m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	Inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13]
		- m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	Inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10]
		- m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	Inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10]
		+ m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	Inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9]
		- m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	Inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9]
		+ m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

	const float Determinant = m[0] * Inv[0] + m[1] * Inv[4] + m[2] * Inv[8] + m[3] * Inv[12];
	if (!(std::fabs(Determinant) > 1.0e-12f))
	{
		return false;
	}
	const float Reciprocal = 1.0f / Determinant;
	for (int Index = 0; Index < 16; ++Index)
	{
		Out.M[Index] = Inv[Index] * Reciprocal;
	}
	return true;
}

/// @brief Reconstructs the world position of a pixel from the Reverse-Z depth, on the CPU.
///
/// The exact operation the fragment stage performs: `clip = (uv * 2 - 1, depth, 1)`, then
/// `world = InvViewProj * clip`, divided by `w`. `depth` is the STORED value: `1.0` at the near plane and
/// `0.0` at the far plane, which is what `FMat4::Perspective` writes and what `Greater` compares.
/// @return `false` for a degenerate `w` (a depth outside the projection's range).
[[nodiscard]] inline bool WaterReconstructWorldPositionCpu(const FMat4& InvViewProj, float UvX, float UvY,
	float DepthValue, FVec3& OutWorld) noexcept
{
	const FVec4 Clip{ UvX * 2.0f - 1.0f, UvY * 2.0f - 1.0f, DepthValue, 1.0f };
	const FVec4 World = InvViewProj * Clip;
	if (!(std::fabs(World.W) > 1.0e-6f))
	{
		return false;
	}
	const float Reciprocal = 1.0f / World.W;
	OutWorld = FVec3{ World.X * Reciprocal, World.Y * Reciprocal, World.Z * Reciprocal };
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU pass description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One water pass into a colour + depth target pair, over a caller-owned opaque scene snapshot.
///
/// Every external texture is a PLAIN HANDLE: the water mechanism knows nothing about who produced the
/// scene colour, the Reverse-Z depth, the shoreline distance field or the sky cube. The caller owns their
/// states on entry (`ShaderRead`) and their barriers; the pass only writes its own attachment pair.
struct FWaterDrawDesc
{
	/// @brief The frame's Reverse-Z `ViewProj`.
	FMat4 ViewProj;

	/// @brief `inverse(ViewProj)` (see `WaterInvertMat4`); the depth reconstruction needs it.
	FMat4 InvViewProj;

	/// @brief Eye position in world space (the water patch is centred on its XZ).
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Unit vector TOWARDS the sun (normalised on use).
	FVec3 SunDirection{ 0.35f, 0.80f, 0.25f };

	/// @brief Animation time in seconds (drives the waves, the flow, the foam and the caustics).
	float TimeSeconds = 0.0f;

	/// @brief Sun radiance multiplier of the GGX glitter lobe.
	float SunIntensity = 4.0f;

	/// @brief The colour target the water is written into.
	FRHITextureHandle ColorTarget{};

	/// @brief The water's OWN Reverse-Z depth target (never the scene depth it samples).
	FRHITextureHandle DepthTarget{};

	/// @brief Render area of the pass.
	FRHIExtent2D Extent{ 0, 0 };

	/// @brief Colour the target is cleared to (`Reverse-Z` depth is always cleared to `ClearDepth`).
	FRHIClearColor ClearColor{ 0.05f, 0.09f, 0.16f, 1.0f };

	/// @brief Reverse-Z clear: `0.0` == the far plane (the whole point of the contract).
	float ClearDepth = 0.0f;

	bool bClearColor = true;
	bool bClearDepth = true;

	/// @brief The opaque scene colour snapshot, sampled for the refraction (`ShaderRead`).
	FRHITextureHandle SceneColorTexture{};

	/// @brief The opaque scene's Reverse-Z depth (`D32_SFloat`, sampled, `ShaderRead`).
	FRHITextureHandle SceneDepthTexture{};

	/// @brief OPTIONAL world-space shoreline distance field (`R8_UNorm`, 0 == shoreline).
	///
	/// Its texel value is `distance_metres / ShoreSdfWorldSize`, and it covers the centred square of
	/// `ShoreSdfWorldSize` metres around the world origin -- the convention the demo's fixture bakes.
	FRHITextureHandle ShoreDistanceSdf{};

	/// @brief OPTIONAL sky / distant-hill `TextureCube` the Fresnel reflection samples.
	FRHITextureHandle SkyReflectionCube{};

	/// @brief World extent (metres) of the square the shoreline SDF covers.
	float ShoreSdfWorldSize = 256.0f;

	/// @brief Distance (metres) from the shoreline inside which the SDF source of the foam appears.
	float ShoreSdfFoamRange = 4.0f;

	/// @brief State the colour target is in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;

	/// @brief State the depth target is in on entry.
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Culls back faces (`false` == draw both sides: a wave trough seen from inside must not vanish).
	bool bCullBackFaces = false;

	/// @brief When `true`, the water mesh is anchored at `MeshCenterXZ` in WORLD space (for lakes,
	///        rivers, valleys -- never follows the camera!). When `false`, the ocean patch follows the
	///        camera SNAPPED to integer grid cells so vertices never swim.
	bool  bAnchorMeshToWorld = false;

	/// @brief World XZ the anchored mesh is centred on (`bAnchorMeshToWorld == true` only).
	FVec2 MeshCenterXZ{ 0.0f, 0.0f };

	// ── APPENDED ABI (Stage 3A): the `Plugins/Rendering/Material` frame-slot selector ─────────────────────────

	/// @brief Which frame slot of the Material service's `MaterialParamSSBO` ring a material pass reads.
	///
	/// Ignored entirely unless a material instance is bound (`SetMaterialInstance`); the native optics stage
	/// reads no material parameter at all, so the default `0` is byte-for-byte the pre-existing behaviour.
	std::size_t MaterialFrameSlot = 0;

	// ── APPENDED ABI (W2C.5): the adaptive quadtree cut selector ──────────────────────────────────

	/// @brief `true` == draw the adaptive quadtree cut instead of the fixed `MeshResolution^2` patch.
	///
	/// The default `false` keeps the pre-existing single-patch path byte for byte, which is what makes this
	/// an APPEND and not a migration: a consumer that never sets it cannot tell W2C.5 happened.
	///
	/// The cut's own configuration (world size, depth, tessellation, skirt) is a BODY property, not a pass
	/// property, so it lives on the service (`SetQuadTreeConfig` / `GetQuadTreeConfig`) exactly like
	/// `FWaterConfig` does -- a pass only chooses between the two meshes.
	bool bUseQuadTree = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5b) The `Plugins/Rendering/Material` bridge: a PACKED 4-BYTE instance id + the clustered-light hook
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Same argument as `Terrain/ITerrain.h`: this header must stay include-able by a consumer that never sees
// `Material/MaterialTypes.h`, so the material instance travels as the two numbers a
// `FMaterialInstanceHandle` carries -- `{Index, Generation}` -- packed into one `uint32`:
//
//     id = (Generation << 16) | (Index & 0xFFFF)          Generation == 0  <=>  unbound

/// @brief How many low bits of a packed water material id carry the instance index (`16`).
inline constexpr std::uint32_t KWaterMaterialInstanceIndexBits = 16u;

/// @brief The index field mask of a packed water material id (`0xFFFF`).
inline constexpr std::uint32_t KWaterMaterialIndexMask = 0xFFFFu;

/// @brief The value that means "no material is bound": the native `DirectDraw` optics path keeps rendering.
inline constexpr std::uint32_t KWaterNoMaterialInstance = 0u;

/// @brief Packs an `{Index, Generation}` pair (a `FMaterialInstanceHandle`'s two fields) into one id.
[[nodiscard]] constexpr std::uint32_t MakeWaterMaterialInstanceId(std::uint32_t Index,
	std::uint32_t Generation) noexcept
{
	return ((Generation & KWaterMaterialIndexMask) << KWaterMaterialInstanceIndexBits)
		| (Index & KWaterMaterialIndexMask);
}

/// @brief The instance index of a packed id.
[[nodiscard]] constexpr std::uint32_t WaterMaterialInstanceIndex(std::uint32_t Id) noexcept
{
	return Id & KWaterMaterialIndexMask;
}

/// @brief The generation of a packed id (`0` == unbound).
[[nodiscard]] constexpr std::uint32_t WaterMaterialInstanceGeneration(std::uint32_t Id) noexcept
{
	return (Id >> KWaterMaterialInstanceIndexBits) & KWaterMaterialIndexMask;
}

/// @brief `true` when the id names a live binding (its generation is non-zero).
[[nodiscard]] constexpr bool IsWaterMaterialInstanceIdBound(std::uint32_t Id) noexcept
{
	return WaterMaterialInstanceGeneration(Id) != 0u;
}

/// @brief The OPTIONAL clustered-light publication (see `IWaterService::SetClusteredLightSources`).
///
/// Two plain handles plus the froxel parameters -- deliberately NOT `GPUDriven`'s `FClusteredLightGpu` and
/// NOT its header: whoever owns the grid (`GPUDriven`, a project, the demo) publishes, and whoever owns
/// the forward-translucent lighting pass reads. `LightGrid.IsValid()` is the "something is published" test.
struct FWaterClusteredLightSources
{
	/// @brief The froxel grid buffer (the owner's layout: froxel -> `(offset, count)` rows).
	FRHIBufferHandle LightGrid{};

	/// @brief The flattened local-light record list the grid's rows index into.
	FRHIBufferHandle LightList{};

	/// @brief `x` / `y` / `z` = the grid's froxel dimensions, `w` = the light count.
	FVec4 GridParams{ 0.0f, 0.0f, 0.0f, 0.0f };

	[[nodiscard]] bool IsValid() const noexcept { return LightGrid.IsValid(); }
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) W2C.5 -- the SCREEN-SPACE ADAPTIVE WATER QUAD TREE (replaces the fixed `96^2` patch)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY: ONE `MeshResolution x MeshResolution` patch spends the SAME vertex budget 40 m in front of the eye
// and 400 m away, so a `96 x 96` patch is either faceted at the player's feet or a hundred thousand wasted
// triangles at the horizon -- and a large lake or an open sea cannot be covered by it at all. The quadtree
// below spends the budget where the eye can SEE the difference: the root spans the whole water body
// (`>= 2048 m`) and a node subdivides only while the eye is inside its own split radius, so the near field
// reaches `PatchesPerEdge^2` quads across a few metres while the far field is four quads across hundreds.
//
// CRACK-FREE BY CONSTRUCTION -- three mechanisms, and every one of them is load-bearing:
//
//   1. **NESTED LATTICES.** The root's minimum corner is snapped to a whole LEAF cell and every child is
//      exactly half of its parent, so every node's grid vertices land on GLOBAL lattice points and a
//      level-`L + 1` node's vertex set is a strict superset of its level-`L` parent's. This is what makes
//      "the coarse neighbour's vertices" a definable set the fine node can snap onto.
//
//   2. **THE CONTINUOUS MORPH.** A node at level `L` is emitted only while
//      `SplitRadius(L) <= distance < SplitRadius(L - 1)` (see `BuildWaterQuadTree`), and
//      `WaterQuadTreeMorphFactor` maps exactly that interval onto `0 -> 1`:
//        - at the FAR end (`t == 1`) every vertex snaps onto the level-`L - 1` lattice, i.e. onto the
//          coarse neighbour's vertices -- and because the Gerstner height is a pure function of the world
//          XZ, the heights match EXACTLY, not approximately;
//        - at the NEAR end (`t == 0`) the node sits on its own natural lattice, which is exactly where its
//          children sit (`t == 1` for them).
//      Two neighbours of different levels therefore agree on their shared edge at the hand-over distance,
//      and the surface never pops: the lattice slides continuously between the two densities.
//
//   3. **THE SKIRT.** A coarse/fine pair that is NOT at its hand-over distance still has a T-junction: the
//      fine node's interior vertices bulge off the coarse chord between two of its vertices. Every node
//      border therefore extrudes a downward skirt of `SkirtHeight` metres (the GPU stage does it in the
//      vertex shader, so it costs no memory), and `SkirtHeight` is dimensioned against the stack's OWN
//      amplitude: the deviation of one coarse chord from the fine surface is bounded by the amplitude sum
//      of the trains a coarse cell cannot resolve, and for the shipped 8-train stack (total amplitude
//      ~3.5 m) the MEASURED worst chord deviation is ~3.1 m -- so the default is `4 m`, not a round guess.

/// @brief Hard ceiling on the quadtree depth (`8`).
///
/// `8` keeps the node record's level field and the `1u << Level` lattice arithmetic in a byte-sized
/// range and bounds the frontier: a depth-8 cut is at most `4 * 9` nodes.
inline constexpr std::uint32_t KWaterQuadTreeMaxDepthLimit = 8u;

/// @brief Floor on the quadtree depth (`6`, the plan's lower bound).
///
/// Below `6` a `2048 m` root would end at `32 m` leaves, which is visibly faceted under the eye.
inline constexpr std::uint32_t KWaterQuadTreeMinDepthLimit = 6u;

/// @brief Floor on the quadtree's root extent (`2048 m`, i.e. the plan's "2 km+ lake / ocean" reach).
inline constexpr float KWaterQuadTreeMinWorldSize = 2048.0f;

/// @brief Ceiling on the quadtree's root extent (metres).
inline constexpr float KWaterQuadTreeMaxWorldSize = 65536.0f;

/// @brief Bytes of one `FWaterQuadTreeNode` -- the GENERATED `WaterQuadTreeNodeTable.block` record size.
///
/// `WaterDetail::KWaterNodeTableStructBytes_Nodes` comes from the SAME std430 pass that writes the
/// `layout(offset = N)` of the declaration `KWaterQuadTreeVertexStageGlsl` splices, so the buffer size the
/// module binds (`Nodes * this`) and the record the vertex stage indexes are one number, not two.
/// `sizeof(FWaterQuadTreeNode)` is pinned against it further down, beside the per-field offset asserts.
inline constexpr std::uint32_t KWaterQuadTreeNodeBytes =
	WaterDetail::KWaterNodeTableStructBytes_Nodes;

/// @brief How many planes `WaterExtractFrustumPlanes` writes (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KWaterQuadTreeFrustumPlaneCount = 6u;

/// @brief Ceiling on `FWaterQuadTreeConfig::PatchesPerEdge` (`32` quads per node edge).
inline constexpr std::uint32_t KWaterQuadTreeMaxPatchesPerEdge = 32u;

/// @brief Ceiling on `FWaterQuadTreeConfig::MaxNodes` (`8192` nodes == 512 KiB of node table).
inline constexpr std::uint32_t KWaterQuadTreeMaxNodesLimit = 8192u;

/// @brief Everything the adaptive water quadtree is configured with.
///
/// The defaults are the shipping fantasy-ocean values: a `4096 m` root (a 2 km+ lake or an open sea with a
/// 6 km view), `MaxDepth = 8` levels (level 7 leaves are `32 m` wide, and `8 x 8` quads over one of them is
/// a `4 m` quad under the eye), a `48 m` near-field refine radius and a `3 m` anti-crack skirt.
struct FWaterQuadTreeConfig
{
	/// @brief Extent (metres) of the root square (clamped to `[2048, 65536]`).
	float WorldSize = 4096.0f;

	/// @brief Maximum subdivision depth (clamped to `[6, 8]`).
	std::uint32_t MaxDepth = 8u;

	/// @brief Quads per node edge (clamped to an EVEN `[2, 32]`; even because the morph parity is exact
	///        only when the parent's lattice is every second vertex of the child's).
	std::uint32_t PatchesPerEdge = 8u;

	/// @brief Split radius (metres) of the FINEST level: a node splits while the eye is closer than its
	///        own level's radius (see `WaterQuadTreeLevelSplitRadius`).
	float NearRefineDistance = 48.0f;

	/// @brief Geometric growth of the split radius per coarser level (clamped to `[1.25, 8]`).
	float SplitRatio = 2.0f;

	/// @brief Downward skirt (metres) extruded along every node border (`0` disables the skirt).
	///
	/// Must exceed the worst chord deviation between a coarse cell and the fine surface it spans: for the
	/// shipped 8-train stack that measured value is `3.07 m`, so the default carries a little headroom.
	float SkirtHeight = 4.0f;

	/// @brief Nodes farther than this (rect distance, metres) are not emitted (`0` == no distance cut).
	float MaxViewDistance = 6144.0f;

	/// @brief Capacity of the emitted cut (clamped to `[1, KWaterQuadTreeMaxNodesLimit]`).
	std::uint32_t MaxNodes = 2048u;

	/// @brief Padding (metres) added above/below a node's culling AABB (a conservative wave allowance).
	float CullBoundsPadding = 2.0f;

	/// @brief World Y of the (mean) water surface; used ONLY for the culling AABB.
	float CullSurfaceY = 0.0f;

	/// @brief Vertical half-extent (metres) of the culling AABB around `CullSurfaceY` (the wave amplitude).
	float CullAmplitude = 2.0f;

	/// @brief `true` == the root follows the eye (snapped to a whole leaf); `false` == it is pinned to
	///        `WorldOriginXZ` (an authored lake / river whose extent is known at cook time).
	bool bFollowCamera = true;

	/// @brief World XZ of the root's centre when `bFollowCamera == false`.
	FVec2 WorldOriginXZ{ 0.0f, 0.0f };
};

/// @brief Clamps every field of a quadtree configuration into its documented bound (NaN -> the default).
[[nodiscard]] inline FWaterQuadTreeConfig NormalizeWaterQuadTreeConfig(
	const FWaterQuadTreeConfig& In) noexcept
{
	FWaterQuadTreeConfig Out = In;

	Out.WorldSize = (In.WorldSize > KWaterQuadTreeMinWorldSize)
		? ((In.WorldSize < KWaterQuadTreeMaxWorldSize) ? In.WorldSize : KWaterQuadTreeMaxWorldSize)
		: KWaterQuadTreeMinWorldSize;
	Out.MaxDepth = (In.MaxDepth < KWaterQuadTreeMinDepthLimit) ? KWaterQuadTreeMinDepthLimit
		: ((In.MaxDepth > KWaterQuadTreeMaxDepthLimit) ? KWaterQuadTreeMaxDepthLimit : In.MaxDepth);

	std::uint32_t Grid = (In.PatchesPerEdge < 2u) ? 2u
		: ((In.PatchesPerEdge > KWaterQuadTreeMaxPatchesPerEdge)
				? KWaterQuadTreeMaxPatchesPerEdge
				: In.PatchesPerEdge);
	if ((Grid & 1u) != 0u)
	{
		Grid = (Grid + 1u <= KWaterQuadTreeMaxPatchesPerEdge) ? (Grid + 1u) : (Grid - 1u);
	}
	Out.PatchesPerEdge = Grid;

	Out.NearRefineDistance = (In.NearRefineDistance > 0.5f)
		? ((In.NearRefineDistance < 4096.0f) ? In.NearRefineDistance : 4096.0f)
		: 0.5f;
	Out.SplitRatio = (In.SplitRatio > 1.25f) ? ((In.SplitRatio < 8.0f) ? In.SplitRatio : 8.0f) : 1.25f;
	Out.SkirtHeight = (In.SkirtHeight > 0.0f) ? ((In.SkirtHeight < 128.0f) ? In.SkirtHeight : 128.0f) : 0.0f;
	Out.MaxViewDistance = (In.MaxViewDistance > 0.0f)
		? ((In.MaxViewDistance < KWaterQuadTreeMaxWorldSize) ? In.MaxViewDistance
														   : KWaterQuadTreeMaxWorldSize)
		: 0.0f;
	Out.MaxNodes = (In.MaxNodes < 1u) ? 1u
		: ((In.MaxNodes > KWaterQuadTreeMaxNodesLimit) ? KWaterQuadTreeMaxNodesLimit : In.MaxNodes);
	Out.CullBoundsPadding = (In.CullBoundsPadding > 0.0f)
		? ((In.CullBoundsPadding < 1024.0f) ? In.CullBoundsPadding : 1024.0f)
		: 0.0f;
	Out.CullSurfaceY = (In.CullSurfaceY == In.CullSurfaceY) ? In.CullSurfaceY : 0.0f;
	Out.CullAmplitude = (In.CullAmplitude > 0.0f)
		? ((In.CullAmplitude < 1024.0f) ? In.CullAmplitude : 1024.0f)
		: 0.0f;
	const float OriginX = (In.WorldOriginXZ.X == In.WorldOriginXZ.X) ? In.WorldOriginXZ.X : 0.0f;
	const float OriginZ = (In.WorldOriginXZ.Y == In.WorldOriginXZ.Y) ? In.WorldOriginXZ.Y : 0.0f;
	Out.WorldOriginXZ = FVec2{ OriginX, OriginZ };
	return Out;
}

/// @brief `WorldSize / 2^Level`: the edge length (metres) of one node at `Level`.
[[nodiscard]] inline float WaterQuadTreeLevelEdgeSize(const FWaterQuadTreeConfig& Config,
	std::uint32_t Level) noexcept
{
	const std::uint32_t Depth = (Level > KWaterQuadTreeMaxDepthLimit) ? KWaterQuadTreeMaxDepthLimit : Level;
	return Config.WorldSize / static_cast<float>(1u << Depth);
}

/// @brief The distance (metres) below which a node of `Level` subdivides.
///
/// The FINEST parent level (`MaxDepth - 1`) splits at exactly `NearRefineDistance`, and every coarser level
/// is `SplitRatio` times wider -- that single geometric ladder is what makes the near field dense and the
/// far field cheap while keeping the LOD rings a fixed ratio apart.
/// @return `0` for a level at or beyond `MaxDepth` (a leaf never splits).
[[nodiscard]] inline float WaterQuadTreeLevelSplitRadius(const FWaterQuadTreeConfig& Config,
	std::uint32_t Level) noexcept
{
	if (Level >= Config.MaxDepth)
	{
		return 0.0f;
	}
	const std::uint32_t Steps = (Config.MaxDepth - 1u) - Level;
	return Config.NearRefineDistance * std::pow(Config.SplitRatio, static_cast<float>(Steps));
}

/// @brief The distance (metres) where a node of `Level` STARTS morphing towards its parent's lattice.
///
/// Exactly `SplitRadius(Level)`: the node is emitted only while it is farther than that (inside it, its
/// children take over), so the morph begins at the very distance where the node appears.
[[nodiscard]] inline float WaterQuadTreeLevelMorphStart(const FWaterQuadTreeConfig& Config,
	std::uint32_t Level) noexcept
{
	return (Level == 0u) ? 0.0f : WaterQuadTreeLevelSplitRadius(Config, Level);
}

/// @brief The distance (metres) where a node of `Level` COMPLETES the morph onto its parent's lattice.
///
/// Exactly `SplitRadius(Level - 1)`: the distance at which the COARSER neighbour is still a leaf. That
/// equality is the whole crack-free proof (see the section comment).
[[nodiscard]] inline float WaterQuadTreeLevelMorphEnd(const FWaterQuadTreeConfig& Config,
	std::uint32_t Level) noexcept
{
	return (Level == 0u) ? 0.0f : WaterQuadTreeLevelSplitRadius(Config, Level - 1u);
}

/// @brief The continuous morph factor at `Distance` metres, inside `[0, 1]`.
[[nodiscard]] inline float WaterQuadTreeMorphFactor(float Distance, float MorphStart,
	float MorphEnd) noexcept
{
	const float Range = MorphEnd - MorphStart;
	if (!(Range > 1.0e-4f))
	{
		return 0.0f;
	}
	const float T = (Distance - MorphStart) / Range;
	return (T > 0.0f) ? ((T < 1.0f) ? T : 1.0f) : 0.0f;
}

/// @brief Snaps one local grid coordinate towards the PARENT lattice (the even lattice rows).
///
/// `mix(Local, floor(Local * 0.5 + 0.5) * 2, Factor)`: at `Factor == 1` every vertex sits on an even grid
/// index, which is exactly where the parent's (`PatchesPerEdge / 2`) vertices are.
[[nodiscard]] inline float WaterQuadTreeMorphCoordinate(float Local, float Factor) noexcept
{
	const float Snapped = std::floor(Local * 0.5f + 0.5f) * 2.0f;
	return Local + (Snapped - Local) * Factor;
}

/// @brief Vertices ONE node submits: `(Grid^2 + 4 * Grid)` quads of six vertices each (grid + skirt).
[[nodiscard]] inline std::uint32_t WaterQuadTreeVertexCount(const FWaterQuadTreeConfig& Config) noexcept
{
	const std::uint32_t Grid = Config.PatchesPerEdge;
	return (Grid * Grid + 4u * Grid) * 6u;
}

/// @brief One node of the emitted quadtree cut -- `64 B` POD, one std430 node of the GPU node table.
///
/// The field order is chosen so the std430 mirror offsets are the C++ offsets with no padding:
/// two `vec4` (0 / 16), one `vec2` (32), four `uint` (40 / 44 / 48 / 52) and two `float` (56 / 60).
struct FWaterQuadTreeNode
{
	/// @brief `(MinX, MinZ, MaxX, MaxZ)` of the node's world rectangle, in metres.
	FVec4 Rect{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` == morph start (m), `y` == morph end (m), `z` == skirt height (m), `w` == edge (m).
	FVec4 Morph{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief World XZ of the node's centre (diagnostics / sort key).
	FVec2 CenterXZ{ 0.0f, 0.0f };

	/// @brief Quadtree level (`0` == the root).
	std::uint32_t LodLevel = 0;

	/// @brief Quads per edge of this node's grid (always `FWaterQuadTreeConfig::PatchesPerEdge`).
	std::uint32_t PatchGrid = 0;

	/// @brief Index inside the emitted cut (== the GPU's `gl_InstanceIndex`).
	std::uint32_t NodeIndex = 0;

	/// @brief Reserved flags: `bit 0` == "this node is at the deepest level" (a leaf with no children).
	std::uint32_t Flags = 0;

	/// @brief Highest world Y the node's surface can reach (metres): the culling AABB's top.
	float MaxWaveHeight = 0.0f;

	/// @brief Radius (metres) of the node's bounding sphere.
	float BoundingRadius = 0.0f;
};

static_assert(sizeof(FWaterQuadTreeNode) == KWaterQuadTreeNodeBytes,
	"a water quadtree node must be exactly 64 bytes (one std430 node of the GPU node table)");
static_assert(KWaterQuadTreeNodeBytes == 64u,
	"`KWaterQuadTreeNodeBytes` IS the generated record size (a FROZEN 64 B) -- the buffer size the module "
	"binds is `Nodes * this`, so a drift here would make the shader read past the last node");
static_assert(sizeof(FWaterQuadTreeNode) == WaterDetail::KWaterNodeTableStride_Nodes,
	"one node is one std430 array element: the record size and the array stride are the same 64 B");
static_assert(offsetof(FWaterQuadTreeNode, Rect) == WaterDetail::KWaterNodeTableOffset_Nodes_Rect
		&& offsetof(FWaterQuadTreeNode, Morph) == WaterDetail::KWaterNodeTableOffset_Nodes_Morph
		&& offsetof(FWaterQuadTreeNode, CenterXZ) == WaterDetail::KWaterNodeTableOffset_Nodes_CenterXZ
		&& offsetof(FWaterQuadTreeNode, LodLevel) == WaterDetail::KWaterNodeTableOffset_Nodes_LodLevel
		&& offsetof(FWaterQuadTreeNode, PatchGrid) == WaterDetail::KWaterNodeTableOffset_Nodes_PatchGrid
		&& offsetof(FWaterQuadTreeNode, NodeIndex) == WaterDetail::KWaterNodeTableOffset_Nodes_NodeIndex
		&& offsetof(FWaterQuadTreeNode, Flags) == WaterDetail::KWaterNodeTableOffset_Nodes_Flags
		&& offsetof(FWaterQuadTreeNode, MaxWaveHeight)
		== WaterDetail::KWaterNodeTableOffset_Nodes_MaxWaveHeight
		&& offsetof(FWaterQuadTreeNode, BoundingRadius)
		== WaterDetail::KWaterNodeTableOffset_Nodes_BoundingRadius,
	"every `FWaterQuadTreeNode` field must sit at the offset `WaterQuadTreeNodeTable.block` generated");
static_assert(WaterDetail::KWaterNodeTableOffset_Nodes == 0u
		&& WaterDetail::KWaterNodeTableSpan_Nodes == 0u,
	"the node table is a runtime-sized array at byte 0 of its block: the bound is the buffer's size");

/// @brief The observables of ONE `BuildWaterQuadTree` call (every field is assertable).
struct FWaterQuadTreeBuildStats
{
	/// @brief Nodes written into the caller's span.
	std::uint32_t TotalNodes = 0;

	/// @brief Nodes at the deepest level (`Flags & 1`), i.e. the finest patches actually used.
	std::uint32_t DeepestLevelNodes = 0;

	/// @brief Deepest level any emitted node reached.
	std::uint32_t MaxLevelReached = 0;

	/// @brief Nodes rejected by the view-frustum test.
	std::uint32_t FrustumCulledNodes = 0;

	/// @brief Nodes rejected by `MaxViewDistance`.
	std::uint32_t DistanceCulledNodes = 0;

	/// @brief Smallest / largest emitted edge length (metres); the LOD dynamic range.
	float MinNodeEdge = 0.0f;
	float MaxNodeEdge = 0.0f;
};

/// @brief Extracts the six frustum planes of a `ViewProj` matrix as `(normal.xyz, d)`, inside `>= 0`.
///
/// Order: left, right, bottom, top, near, far -- the SAME order the terrain CDLOD cut uses, adapted to
/// Vulkan's `0 <= z_clip <= w` clip volume (so the near plane is `R2`, not `R3 + R2`).
inline void WaterExtractFrustumPlanes(const FMat4& ViewProj, std::span<FVec4> OutPlanes) noexcept
{
	if (OutPlanes.size() < KWaterQuadTreeFrustumPlaneCount)
	{
		return;
	}
	const auto Row = [&ViewProj](int Index) noexcept
	{
		return FVec4{ ViewProj.At(0, Index), ViewProj.At(1, Index), ViewProj.At(2, Index),
			ViewProj.At(3, Index) };
	};

	const FVec4 R0 = Row(0);
	const FVec4 R1 = Row(1);
	const FVec4 R2 = Row(2);
	const FVec4 R3 = Row(3);

	OutPlanes[0] = FVec4{ R0.X + R3.X, R0.Y + R3.Y, R0.Z + R3.Z, R0.W + R3.W }; // left  ( x >= -w )
	OutPlanes[1] = FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W }; // right ( x <=  w )
	OutPlanes[2] = FVec4{ R1.X + R3.X, R1.Y + R3.Y, R1.Z + R3.Z, R1.W + R3.W }; // bottom( y >= -w )
	OutPlanes[3] = FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W }; // top   ( y <=  w )
	OutPlanes[4] = FVec4{ R2.X, R2.Y, R2.Z, R2.W };                            // near  ( z >=  0 )
	OutPlanes[5] = FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W }; // far   ( z <=  w )

	for (std::uint32_t Index = 0; Index < KWaterQuadTreeFrustumPlaneCount; ++Index)
	{
		FVec4& Plane = OutPlanes[Index];
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (Length > 1.0e-6f)
		{
			const float Inv = 1.0f / Length;
			Plane.X *= Inv;
			Plane.Y *= Inv;
			Plane.Z *= Inv;
			Plane.W *= Inv;
		}
	}
}

/// @brief The distance from a point to an axis-aligned XZ rectangle (`0` when inside).
[[nodiscard]] inline float WaterRectDistanceXZ(FVec3 Point, float MinX, float MinZ, float MaxX,
	float MaxZ) noexcept
{
	const float DeltaX = (Point.X < MinX) ? (MinX - Point.X) : ((Point.X > MaxX) ? (Point.X - MaxX) : 0.0f);
	const float DeltaZ = (Point.Z < MinZ) ? (MinZ - Point.Z) : ((Point.Z > MaxZ) ? (Point.Z - MaxZ) : 0.0f);
	return std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
}

/// @brief Conservative frustum test of one node AABB (`false` == provably outside).
[[nodiscard]] inline bool WaterNodeVisible(std::span<const FVec4> Planes, float MinX, float MinY,
	float MinZ, float MaxX, float MaxY, float MaxZ) noexcept
{
	for (std::size_t Index = 0; Index < KWaterQuadTreeFrustumPlaneCount && Index < Planes.size(); ++Index)
	{
		const FVec4& Plane = Planes[Index];
		// The AABB's "positive vertex": the corner furthest along the plane's normal.
		const float Px = (Plane.X >= 0.0f) ? MaxX : MinX;
		const float Py = (Plane.Y >= 0.0f) ? MaxY : MinY;
		const float Pz = (Plane.Z >= 0.0f) ? MaxZ : MinZ;
		if (Plane.X * Px + Plane.Y * Py + Plane.Z * Pz + Plane.W < 0.0f)
		{
			return false;
		}
	}
	return true;
}

/// @brief The deterministic screen-space adaptive cut for one camera + frustum.
///
/// The walk is a plain depth-first quadtree traversal with an EXPLICIT fixed-capacity stack (no heap, no
/// recursion: this runs per frame, and `noexcept` matters because it is called from a recording path).
///
/// Subdivision rule, in one line: **a node splits while the eye is strictly closer to its rectangle than
/// `SplitRadius(Level)`**. Because `SplitRadius` grows geometrically with coarseness, the near field
/// subdivides all the way to `MaxDepth` and the far field stops at whatever level its distance allows --
/// which IS the "near dense, far sparse" property rather than an impression of it.
///
/// The cut is a COMPLETE partition of the root rectangle minus the culled nodes, and that is a structural
/// guarantee rather than a tuning: a node either splits into exactly its four children or is emitted
/// itself, never both and never neither, so no region can be missing and no region can be drawn twice.
/// The capacity guard keeps `Count + StackCount <= Capacity` as an invariant, which is why a small
/// `MaxNodes` costs detail (coarser patches) and never a hole.
///
/// Emitted nodes are sorted NEAR -> FAR (deterministic tie-break on level then rectangle), so the GPU
/// draws the patches the eye is looking at first and `NodeIndex` is the instance index.
/// @param OutNodes  The cut, in emission order (`NodeIndex` is reassigned after the sort).
/// @param OutStats  Optional observables (see `FWaterQuadTreeBuildStats`).
/// @return How many nodes were written (`<= min(OutNodes.size(), MaxNodes)`).
[[nodiscard]] inline std::uint32_t BuildWaterQuadTree(FVec3 CameraPos,
	std::span<const FVec4> FrustumPlanes, const FWaterQuadTreeConfig& Config,
	std::span<FWaterQuadTreeNode> OutNodes, FWaterQuadTreeBuildStats* OutStats = nullptr) noexcept
{
	if (OutStats != nullptr)
	{
		*OutStats = FWaterQuadTreeBuildStats{};
	}
	if (OutNodes.empty())
	{
		return 0u;
	}

	const FWaterQuadTreeConfig Cfg = NormalizeWaterQuadTreeConfig(Config);
	const std::size_t Capacity = (OutNodes.size() < static_cast<std::size_t>(Cfg.MaxNodes))
		? OutNodes.size()
		: static_cast<std::size_t>(Cfg.MaxNodes);

	const float RootSize = Cfg.WorldSize;
	// The snapping cell is the DEEPEST EMITTED level's edge (level `MaxDepth - 1`), not `2^MaxDepth`: the
	// latter would offset the whole tree by half a leaf relative to the finest patches it produces.
	const float LeafSize = WaterQuadTreeLevelEdgeSize(Cfg, (Cfg.MaxDepth > 0u) ? (Cfg.MaxDepth - 1u) : 0u);
	const float HalfRoot = RootSize * 0.5f;

	// The root's minimum corner is snapped to a WHOLE LEAF, so every node boundary in the tree is a
	// multiple of `LeafSize` away from the world origin. That is what makes two builds for the same camera
	// bit-identical AND what makes the morph's parity argument land on real world lattice points.
	const FVec2 FollowCentre = Cfg.bFollowCamera
		? FVec2{ CameraPos.X, CameraPos.Z }
		: Cfg.WorldOriginXZ;
	const float RootMinX = std::floor((FollowCentre.X - HalfRoot) / LeafSize + 0.5f) * LeafSize;
	const float RootMinZ = std::floor((FollowCentre.Y - HalfRoot) / LeafSize + 0.5f) * LeafSize;

	/// One frontier entry (a stack record, never stored long term).
	struct FStackEntry
	{
		float         MinX = 0.0f;
		float         MinZ = 0.0f;
		float         Size = 0.0f;
		std::uint32_t Level = 0u;
	};

	// A quadtree frontier holds at most four nodes per level, so `4 * (MaxDepth + 2)` is an exact bound;
	// the +2 leaves room for the four children of a popped node while its siblings are still queued.
	std::array<FStackEntry, 4u * (KWaterQuadTreeMaxDepthLimit + 2u)> Stack{};
	std::size_t StackCount = 0u;
	Stack[StackCount++] = FStackEntry{ RootMinX, RootMinZ, RootSize, 0u };

	const float AabbBottom =
		Cfg.CullSurfaceY - Cfg.CullAmplitude - Cfg.SkirtHeight - Cfg.CullBoundsPadding;
	const float AabbTop = Cfg.CullSurfaceY + Cfg.CullAmplitude + Cfg.CullBoundsPadding;

	std::size_t Count = 0u;
	float       MinEdge = 0.0f;
	float       MaxEdge = 0.0f;
	std::uint32_t Deepest = 0u;
	std::uint32_t MaxLevelReached = 0u;
	std::uint32_t FrustumCulled = 0u;
	std::uint32_t DistanceCulled = 0u;

	while (StackCount > 0u)
	{
		const FStackEntry Node = Stack[--StackCount];
		const float        MaxX = Node.MinX + Node.Size;
		const float        MaxZ = Node.MinZ + Node.Size;

		// 1) The distance cut (a view-distance-limited body does not pay for water it cannot show).
		const float Distance = WaterRectDistanceXZ(CameraPos, Node.MinX, Node.MinZ, MaxX, MaxZ);
		if (Cfg.MaxViewDistance > 0.0f && Distance > Cfg.MaxViewDistance)
		{
			++DistanceCulled;
			continue;
		}

		// 2) The view-frustum cut. An empty plane span means "no culling" (the CPU fixtures rely on it).
		if (!WaterNodeVisible(FrustumPlanes, Node.MinX, AabbBottom, Node.MinZ, MaxX, AabbTop, MaxZ))
		{
			++FrustumCulled;
			continue;
		}

		// 3) Split, or emit. The capacity guard keeps the invariant `Count + StackCount <= Capacity`, which
		//    is what makes the cut a COMPLETE partition even when the caller's capacity is tiny: a node is
		//    only subdivided when its four children still leave room for the whole remaining frontier, so
		//    the walk always ends by EMITTING every frontier node -- a small `MaxNodes` costs detail and
		//    never a hole.
		const bool bCanSplit = (Node.Level + 1u) < Cfg.MaxDepth;
		if (bCanSplit && Distance < WaterQuadTreeLevelSplitRadius(Cfg, Node.Level)
			&& (Count + StackCount + 4u) <= Capacity && (StackCount + 4u) <= Stack.size())
		{
			const float         ChildSize = Node.Size * 0.5f;
			const std::uint32_t ChildLevel = Node.Level + 1u;
			for (std::uint32_t Child = 0; Child < 4u; ++Child)
			{
				FStackEntry Entry;
				Entry.MinX = Node.MinX + (((Child & 1u) != 0u) ? ChildSize : 0.0f);
				Entry.MinZ = Node.MinZ + (((Child & 2u) != 0u) ? ChildSize : 0.0f);
				Entry.Size = ChildSize;
				Entry.Level = ChildLevel;
				Stack[StackCount++] = Entry;
			}
			continue;
		}

		// Unreachable by the invariant above; kept so a future change cannot turn a capacity bug into an
		// out-of-bounds write.
		if (Count >= Capacity)
		{
			StackCount = 0u;
			break;
		}

		FWaterQuadTreeNode& Out = OutNodes[Count];
		Out = FWaterQuadTreeNode{};
		Out.Rect = FVec4{ Node.MinX, Node.MinZ, MaxX, MaxZ };
		Out.Morph = FVec4{ WaterQuadTreeLevelMorphStart(Cfg, Node.Level),
			WaterQuadTreeLevelMorphEnd(Cfg, Node.Level), Cfg.SkirtHeight, Node.Size };
		Out.CenterXZ = FVec2{ Node.MinX + Node.Size * 0.5f, Node.MinZ + Node.Size * 0.5f };
		Out.LodLevel = Node.Level;
		Out.PatchGrid = Cfg.PatchesPerEdge;
		Out.NodeIndex = static_cast<std::uint32_t>(Count);
		Out.Flags = ((Node.Level + 1u) >= Cfg.MaxDepth) ? 1u : 0u;
		Out.MaxWaveHeight = Cfg.CullSurfaceY + Cfg.CullAmplitude;
		const float HalfEdge = Node.Size * 0.5f;
		Out.BoundingRadius =
			std::sqrt(HalfEdge * HalfEdge * 2.0f + Cfg.CullAmplitude * Cfg.CullAmplitude);

		++Count;
		if (MinEdge == 0.0f || Node.Size < MinEdge)
		{
			MinEdge = Node.Size;
		}
		if (Node.Size > MaxEdge)
		{
			MaxEdge = Node.Size;
		}
		if (Node.Level > MaxLevelReached)
		{
			MaxLevelReached = Node.Level;
		}
		if ((Node.Level + 1u) >= Cfg.MaxDepth)
		{
			++Deepest;
		}
	}

	// NEAR -> FAR: the eye's own patches are submitted first, so the GPU's early-z rejects the far water
	// behind them. The comparator is a total order (distance, then level, then rectangle), which is what
	// keeps the whole cut bit-identical for a repeated build.
	const auto Nearer = [CameraPos](const FWaterQuadTreeNode& Lhs,
						 const FWaterQuadTreeNode& Rhs) noexcept
	{
		const float LhsDistance = WaterRectDistanceXZ(CameraPos, Lhs.Rect.X, Lhs.Rect.Y, Lhs.Rect.Z,
			Lhs.Rect.W);
		const float RhsDistance = WaterRectDistanceXZ(CameraPos, Rhs.Rect.X, Rhs.Rect.Y, Rhs.Rect.Z,
			Rhs.Rect.W);
		if (LhsDistance != RhsDistance)
		{
			return LhsDistance < RhsDistance;
		}
		if (Lhs.LodLevel != Rhs.LodLevel)
		{
			return Lhs.LodLevel > Rhs.LodLevel;
		}
		if (Lhs.Rect.X != Rhs.Rect.X)
		{
			return Lhs.Rect.X < Rhs.Rect.X;
		}
		return Lhs.Rect.Y < Rhs.Rect.Y;
	};
	std::sort(OutNodes.begin(), OutNodes.begin() + static_cast<std::ptrdiff_t>(Count), Nearer);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutNodes[Index].NodeIndex = static_cast<std::uint32_t>(Index);
	}

	if (OutStats != nullptr)
	{
		OutStats->TotalNodes = static_cast<std::uint32_t>(Count);
		OutStats->DeepestLevelNodes = Deepest;
		OutStats->MaxLevelReached = MaxLevelReached;
		OutStats->FrustumCulledNodes = FrustumCulled;
		OutStats->DistanceCulledNodes = DistanceCulled;
		OutStats->MinNodeEdge = MinEdge;
		OutStats->MaxNodeEdge = MaxEdge;
	}
	return static_cast<std::uint32_t>(Count);
}

/// @brief One network vertex of a node AFTER the continuous morph, exactly as the vertex stage computes it.
///
/// `LocalX` / `LocalZ` are the vertex's normalised node-local coordinates in `[0, 1]`. The morph is a
/// function of the vertex's own UNMORPHED distance to the eye (the standard CDLOD parameterisation), so
/// two nodes that share an edge compute the same factor for the same shared vertex and can never disagree.
/// @return `false` for a degenerate node (`Edge <= 0`).
[[nodiscard]] inline bool EvaluateWaterQuadTreeVertex(const FWaterQuadTreeNode& Node, float LocalX,
	float LocalZ, std::span<const FGerstnerWave> Waves, float WaterLevelY, float TimeSeconds,
	FVec3 CameraPos, FVec3& OutWorld) noexcept
{
	const float Edge = Node.Morph.W;
	if (!(Edge > 0.0f))
	{
		return false;
	}
	const float Grid = static_cast<float>((Node.PatchGrid == 0u) ? 1u : Node.PatchGrid);
	const float ClampedX = (LocalX > 0.0f) ? ((LocalX < 1.0f) ? LocalX : 1.0f) : 0.0f;
	const float ClampedZ = (LocalZ > 0.0f) ? ((LocalZ < 1.0f) ? LocalZ : 1.0f) : 0.0f;

	const float UnmorphedX = Node.Rect.X + ClampedX * Edge;
	const float UnmorphedZ = Node.Rect.Y + ClampedZ * Edge;
	const float DeltaX = UnmorphedX - CameraPos.X;
	const float DeltaZ = UnmorphedZ - CameraPos.Z;
	const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

	const float Factor = WaterQuadTreeMorphFactor(Distance, Node.Morph.X, Node.Morph.Y);
	const float MorphedX = WaterQuadTreeMorphCoordinate(ClampedX * Grid, Factor) / Grid;
	const float MorphedZ = WaterQuadTreeMorphCoordinate(ClampedZ * Grid, Factor) / Grid;

	const float WorldX = Node.Rect.X + MorphedX * Edge;
	const float WorldZ = Node.Rect.Y + MorphedZ * Edge;

	FWaterSurfaceSample Sample{};
	(void)EvaluateGerstnerCpu(Waves, WorldX, WorldZ, TimeSeconds, WaterLevelY, Sample);
	OutWorld = FVec3{ WorldX + Sample.Displacement.X, WaterLevelY + Sample.Displacement.Y,
		WorldZ + Sample.Displacement.Z };
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) W2C.5 -- the SHARED WATER INFO TEXTURE (surface height / water depth / 2D flow)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY AN IMAGE AND NOT A FUNCTION: `WaterLevelY` is a constant, so every consumer that needed "where is
// the water, exactly" -- swimming, foliage clearance, shoreline foam, the underwater test, floating decals
// -- had to re-derive it, and a lake bed therefore grew grass at the FLAT level while the wave crests above
// it moved. Baking ONE image per water body answers that once, for every system, with a single bilinear
// fetch:
//
//   R = the DISPLACED surface height (metres)      -> buoyancy / swimming / crest foam
//   G = the water depth above the terrain (metres) -> shoreline foam, wading, vegetation clearance
//   B = the flow X velocity (metres / second)      -> foam advection, floating leaves, decals
//   A = the flow Z velocity (metres / second)
//
// The image is a CPU-BAKED MIRROR plus a GPU upload: `BakeWaterInfoCpu` fills the mirror with the exact
// same expression tree a cook process with no device would run, and the service then uploads either the
// whole image or just the dirty rectangle. No consumer ever has to know how the terrain was produced --
// an authored height field is an OPTIONAL span, and the analytic bowl is the fallback a test / cook uses.

/// @brief Ceiling on the water-info resolution (`2048^2` texels == 32 MiB of RGBA16F).
inline constexpr std::uint32_t KWaterInfoMaxResolution = 2048u;

/// @brief Bytes of one GPU water-info texel (`R16G16B16A16_SFloat` == four binary16 channels).
///
/// DELIBERATELY NOT a `sizeof` of a C++ record: this is an RHI IMAGE FORMAT's byte stride (see
/// `KWaterInfoTextureFormat` right below), which no C++ type describes -- `GetFormatBytesPerPixel` lives in
/// `Plugins/Rendering/RHI/Private/VulkanTypes.h`, is private to `RHI.dll` and is not `constexpr`. The CPU mirror
/// `FWaterInfoSample` is 16 B (four `float`s), so a `sizeof` here would be exactly the wrong number. The
/// expression is therefore "four binary16 channels", and the pin below keeps the 8 B the format declares.
inline constexpr std::uint32_t KWaterInfoGpuTexelBytes =
	static_cast<std::uint32_t>(4u * sizeof(std::uint16_t));
static_assert(KWaterInfoGpuTexelBytes == 8u, "RGBA16F is four binary16 channels per texel");

/// @brief The frozen GPU format of the water-info image (the plan's `R16G16B16A16_SFloat`).
inline constexpr ERHIFormat KWaterInfoTextureFormat = ERHIFormat::R16G16B16A16_SFloat;

/// @brief One water-info texel (16 B POD on the CPU; the GPU texel is the same four floats in binary16).
struct FWaterInfoSample
{
	/// @brief Displaced water surface Y at the texel's world position, in metres.
	float SurfaceHeight = 0.0f;

	/// @brief Water depth above the terrain at the texel (`0` on dry land), in metres.
	float TerrainDepth = 0.0f;

	/// @brief Flow velocity X, in metres per second.
	float FlowX = 0.0f;

	/// @brief Flow velocity Z, in metres per second.
	float FlowZ = 0.0f;
};

static_assert(sizeof(FWaterInfoSample) == 16u,
	"one water-info sample is four floats, i.e. one CPU texel of the R16G16B16A16_SFloat image");

/// @brief Everything the water-info image is configured with (the frozen geometry + the bake tuning).
struct FWaterInfoDesc
{
	/// @brief World XZ of texel `(0, 0)`'s CENTRE, in metres.
	///
	/// Deliberately the CENTRE and not the corner: the CPU sampler and the shader's bilinear fetch then
	/// agree texel for texel with `Uv = ((World - Origin) / TexelSize + 0.5) / Resolution`.
	FVec2 WorldOriginXZ{ 0.0f, 0.0f };

	/// @brief World extent (metres) the `Resolution` texels span (one axis; the image is square).
	float WorldSize = 4096.0f;

	/// @brief Texels per axis (clamped to `[2, KWaterInfoMaxResolution]`).
	std::uint32_t Resolution = 512u;

	/// @brief Clamp of the depth channel, in metres (a deeper sample saturates instead of overflowing).
	float MaxDepth = 256.0f;

	/// @brief Peak speed (metres / second) of the analytic flow field.
	float FlowMagnitude = 1.5f;

	/// @brief Deepest point of the analytic seabed bowl, in metres below the mean water level.
	float AnalyticSeabedDepth = 12.0f;

	/// @brief The GPU format (frozen to `R16G16B16A16_SFloat`; a mismatch is rejected, never reinterpreted).
	ERHIFormat Format = KWaterInfoTextureFormat;
};

/// @brief Clamps every field of a water-info description into its documented bound.
[[nodiscard]] inline FWaterInfoDesc NormalizeWaterInfoDesc(const FWaterInfoDesc& In) noexcept
{
	FWaterInfoDesc Out = In;

	const float OriginX = (In.WorldOriginXZ.X == In.WorldOriginXZ.X) ? In.WorldOriginXZ.X : 0.0f;
	const float OriginZ = (In.WorldOriginXZ.Y == In.WorldOriginXZ.Y) ? In.WorldOriginXZ.Y : 0.0f;
	Out.WorldOriginXZ = FVec2{ OriginX, OriginZ };

	Out.WorldSize = (In.WorldSize > 1.0f)
		? ((In.WorldSize < KWaterQuadTreeMaxWorldSize) ? In.WorldSize : KWaterQuadTreeMaxWorldSize)
		: 1.0f;
	Out.Resolution = (In.Resolution < 2u) ? 2u
		: ((In.Resolution > KWaterInfoMaxResolution) ? KWaterInfoMaxResolution : In.Resolution);
	Out.MaxDepth = (In.MaxDepth > 0.01f) ? ((In.MaxDepth < 65536.0f) ? In.MaxDepth : 65536.0f) : 0.01f;
	Out.FlowMagnitude = (In.FlowMagnitude > 0.0f)
		? ((In.FlowMagnitude < 256.0f) ? In.FlowMagnitude : 256.0f)
		: 0.0f;
	Out.AnalyticSeabedDepth = (In.AnalyticSeabedDepth > 0.0f)
		? ((In.AnalyticSeabedDepth < 65536.0f) ? In.AnalyticSeabedDepth : 65536.0f)
		: 0.0f;
	// The format is a CONTRACT, not a preference: anything but the frozen RGBA16F is replaced by it rather
	// than silently reinterpreted at upload time.
	Out.Format = (In.Format == KWaterInfoTextureFormat) ? In.Format : KWaterInfoTextureFormat;
	return Out;
}

/// @brief World size (metres) of one water-info texel.
[[nodiscard]] inline float WaterInfoTexelSize(const FWaterInfoDesc& Desc) noexcept
{
	return Desc.WorldSize / static_cast<float>((Desc.Resolution == 0u) ? 1u : Desc.Resolution);
}

/// @brief World XZ of texel `(TexelX, TexelZ)`'s centre (`Desc.WorldOriginXZ + Tile * TexelSize`).
[[nodiscard]] inline FVec2 WaterInfoTexelWorld(const FWaterInfoDesc& Desc, std::uint32_t TexelX,
	std::uint32_t TexelZ) noexcept
{
	const float Size = WaterInfoTexelSize(Desc);
	return FVec2{ Desc.WorldOriginXZ.X + static_cast<float>(TexelX) * Size,
		Desc.WorldOriginXZ.Y + static_cast<float>(TexelZ) * Size };
}

/// @brief A rectangular TEXEL region of the water-info image (`{0, 0, 0, 0}` == "not specified").
struct FWaterInfoRect
{
	std::uint32_t OffsetX = 0;
	std::uint32_t OffsetZ = 0;
	std::uint32_t Width = 0;
	std::uint32_t Height = 0;

	[[nodiscard]] bool IsEmpty() const noexcept { return Width == 0u || Height == 0u; }
};

/// @brief Clamps a rectangle into `[0, Resolution)^2` (`{0,0,0,0}` still means "not specified").
[[nodiscard]] inline FWaterInfoRect NormalizeWaterInfoRect(const FWaterInfoRect& Rect,
	std::uint32_t Resolution) noexcept
{
	FWaterInfoRect Out = Rect;
	if (Out.IsEmpty() || Resolution == 0u)
	{
		return FWaterInfoRect{};
	}
	Out.OffsetX = (Out.OffsetX < Resolution) ? Out.OffsetX : (Resolution - 1u);
	Out.OffsetZ = (Out.OffsetZ < Resolution) ? Out.OffsetZ : (Resolution - 1u);
	Out.Width = (Out.OffsetX + Out.Width <= Resolution) ? Out.Width : (Resolution - Out.OffsetX);
	Out.Height = (Out.OffsetZ + Out.Height <= Resolution) ? Out.Height : (Resolution - Out.OffsetZ);
	return Out;
}

/// @brief The union of two rectangles (`{0,0,0,0}` acts as the identity, so a dirty tracker is one line).
[[nodiscard]] inline FWaterInfoRect UnionWaterInfoRect(const FWaterInfoRect& Lhs,
	const FWaterInfoRect& Rhs) noexcept
{
	if (Lhs.IsEmpty())
	{
		return Rhs;
	}
	if (Rhs.IsEmpty())
	{
		return Lhs;
	}
	const std::uint32_t MinX = (Lhs.OffsetX < Rhs.OffsetX) ? Lhs.OffsetX : Rhs.OffsetX;
	const std::uint32_t MinZ = (Lhs.OffsetZ < Rhs.OffsetZ) ? Lhs.OffsetZ : Rhs.OffsetZ;
	const std::uint32_t MaxX = ((Lhs.OffsetX + Lhs.Width) > (Rhs.OffsetX + Rhs.Width))
		? (Lhs.OffsetX + Lhs.Width)
		: (Rhs.OffsetX + Rhs.Width);
	const std::uint32_t MaxZ = ((Lhs.OffsetZ + Lhs.Height) > (Rhs.OffsetZ + Rhs.Height))
		? (Lhs.OffsetZ + Lhs.Height)
		: (Rhs.OffsetZ + Rhs.Height);
	return FWaterInfoRect{ MinX, MinZ, MaxX - MinX, MaxZ - MinZ };
}

/// @brief What one water-info bake reads from the caller (every input is OPTIONAL).
///
/// The three spans are the ONLY coupling to the terrain / water-authoring systems, and all three may be
/// empty -- which is exactly why a cook process, a unit test and a game can share one baker.
struct FWaterInfoBakeDesc
{
	/// @brief The terrain height field (row-major `Z * TerrainResolution + X`, metres). Empty == analytic.
	std::span<const float> TerrainHeights{};

	/// @brief Edge length of `TerrainHeights` (`0` == "no height field": the analytic bowl is used).
	std::uint32_t TerrainResolution = 0u;

	/// @brief World extent (metres) `TerrainHeights` covers (`0` == the water-info region's own size).
	float TerrainWorldSize = 0.0f;

	/// @brief World XZ of terrain texel `(0, 0)`'s CENTRE.
	FVec2 TerrainOriginXZ{ 0.0f, 0.0f };

	/// @brief Per-texel flow override (`Resolution^2` entries, row-major). Empty == the analytic flow.
	std::span<const FVec2> FlowField{};

	/// @brief Time (seconds) the surface displacement and the analytic flow are sampled at.
	float TimeSeconds = 0.0f;

	/// @brief `true` == bake the DISPLACED Gerstner surface; `false` == bake the flat mean level.
	bool bIncludeWaves = true;
};

/// @brief Bilinear fetch of a terrain height from the caller's optional height field (clamped to edge).
[[nodiscard]] inline float WaterInfoTerrainHeightAt(const FWaterInfoBakeDesc& Source, float WorldX,
	float WorldZ) noexcept
{
	const std::uint32_t Resolution = Source.TerrainResolution;
	if (Resolution < 2u || Source.TerrainHeights.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return 0.0f;
	}
	const float Extent = (Source.TerrainWorldSize > 1.0f) ? Source.TerrainWorldSize : 1.0f;
	const float Uv = (WorldX - Source.TerrainOriginXZ.X) / Extent + 0.5f;
	const float Vv = (WorldZ - Source.TerrainOriginXZ.Y) / Extent + 0.5f;
	const float TexelX = Uv * static_cast<float>(Resolution) - 0.5f;
	const float TexelZ = Vv * static_cast<float>(Resolution) - 0.5f;
	const float FloorX = std::floor(TexelX);
	const float FloorZ = std::floor(TexelZ);
	const float FracX = TexelX - FloorX;
	const float FracZ = TexelZ - FloorZ;

	const auto ClampIndex = [Resolution](float Value) noexcept
	{
		const float Clamped = (Value < 0.0f) ? 0.0f
			: ((Value > static_cast<float>(Resolution - 1u)) ? static_cast<float>(Resolution - 1u) : Value);
		return static_cast<std::uint32_t>(Clamped);
	};
	const std::uint32_t X0 = ClampIndex(FloorX);
	const std::uint32_t X1 = ClampIndex(FloorX + 1.0f);
	const std::uint32_t Z0 = ClampIndex(FloorZ);
	const std::uint32_t Z1 = ClampIndex(FloorZ + 1.0f);

	const auto At = [&Source, Resolution](std::uint32_t X, std::uint32_t Z) noexcept
	{
		return Source.TerrainHeights[static_cast<std::size_t>(Z) * Resolution + X];
	};
	const float T00 = At(X0, Z0);
	const float T10 = At(X1, Z0);
	const float T01 = At(X0, Z1);
	const float T11 = At(X1, Z1);
	const float Bottom = T00 + (T10 - T00) * FracX;
	const float Top = T01 + (T11 - T01) * FracX;
	return Bottom + (Top - Bottom) * FracZ;
}

/// @brief The analytic seabed the baker falls back to when no height field is supplied.
///
/// A deterministic two-sine bowl: `0.55 + 0.45 * sin(...) * cos(...)` in `[0.1, 1]`, scaled by
/// `Desc.AnalyticSeabedDepth`. It is not terrain -- it exists so a cook process, a unit test and a demo
/// without a height field still get a shoreline, a shallow bank and a deep middle to grade against.
[[nodiscard]] inline float WaterInfoAnalyticSeabedHeight(const FWaterInfoDesc& Desc, float WaterLevelY,
	float WorldX, float WorldZ) noexcept
{
	const float Bowl = 0.55f
		+ 0.45f * std::sin(WorldX * 0.0047f + 1.7f) * std::cos(WorldZ * 0.0053f - 0.4f);
	const float Clamped = (Bowl > 0.10f) ? ((Bowl < 1.0f) ? Bowl : 1.0f) : 0.10f;
	return WaterLevelY - Desc.AnalyticSeabedDepth * Clamped;
}

/// @brief The analytic 2D flow field the baker falls back to (deterministic, divergence-free-ish).
[[nodiscard]] inline FVec2 WaterInfoAnalyticFlow(const FWaterInfoDesc& Desc, float WorldX, float WorldZ,
	float TimeSeconds) noexcept
{
	const float Magnitude = (Desc.FlowMagnitude > 0.0f) ? Desc.FlowMagnitude : 0.0f;
	return FVec2{ Magnitude * std::cos(WorldX * 0.0130f + WorldZ * 0.0090f + TimeSeconds * 0.11f),
		Magnitude * std::sin(WorldZ * 0.0110f - WorldX * 0.0070f + TimeSeconds * 0.07f) };
}

/// @brief Bakes a rectangular region of the water-info image (the CPU half of the shared image).
///
/// Per texel, with `World = WaterInfoTexelWorld(Desc, X, Z)`:
///   - `SurfaceHeight = WaterLevelY + EvaluateGerstnerCpu(Waves, World, Time).Displacement.Y`
///     (or exactly `WaterLevelY` when `bIncludeWaves == false`);
///   - `TerrainDepth = clamp(WaterLevelY - TerrainHeight(World), 0, Desc.MaxDepth)`, where the terrain is
///     the caller's height field when one is supplied and the analytic bowl otherwise -- DRY LAND is
///     `0`, never a negative depth;
///   - `(FlowX, FlowZ)` is the caller's per-texel override when supplied, else the analytic field.
///
/// @param Rect       The region to bake (`{0,0,0,0}` == the whole image).
/// @param OutTexels  The DESTINATION IMAGE the region is written INTO, row-major with `OutStride` samples
///                   per row. The rectangle keeps its own `(OffsetX, OffsetZ)` inside that image, so a
///                   partial bake can never be mistaken for a rect-local one (an off-by-offset copy is the
///                   classic way a "local update" corrupts an atlas).
/// @param OutStride  Samples per destination row (`0` == `Desc.Resolution`, i.e. the full image).
/// @return `false` for an empty / mis-sized destination (nothing is written then).
[[nodiscard]] inline bool BakeWaterInfoCpu(const FWaterInfoDesc& Desc,
	std::span<const FGerstnerWave> Waves, float WaterLevelY, const FWaterInfoBakeDesc& Source,
	const FWaterInfoRect& Rect, std::span<FWaterInfoSample> OutTexels,
	std::uint32_t OutStride = 0u) noexcept
{
	const FWaterInfoDesc BakeDesc = NormalizeWaterInfoDesc(Desc);
	const FWaterInfoRect BakeRect = Rect.IsEmpty()
		? FWaterInfoRect{ 0u, 0u, BakeDesc.Resolution, BakeDesc.Resolution }
		: NormalizeWaterInfoRect(Rect, BakeDesc.Resolution);
	if (BakeRect.IsEmpty())
	{
		return false;
	}
	const std::uint32_t Stride = (OutStride == 0u) ? BakeDesc.Resolution : OutStride;
	if (Stride < BakeRect.OffsetX + BakeRect.Width)
	{
		return false;
	}
	const std::size_t Needed = static_cast<std::size_t>(BakeRect.OffsetZ + BakeRect.Height - 1u) * Stride
		+ BakeRect.OffsetX + BakeRect.Width;
	if (OutTexels.size() < Needed)
	{
		return false;
	}

	const float TexelSize = WaterInfoTexelSize(BakeDesc);
	const bool bTerrainField = Source.TerrainResolution >= 2u
		&& Source.TerrainHeights.size()
			>= static_cast<std::size_t>(Source.TerrainResolution) * Source.TerrainResolution;
	const bool bFlowField = Source.FlowField.size()
		>= static_cast<std::size_t>(BakeDesc.Resolution) * BakeDesc.Resolution;

	for (std::uint32_t Row = 0; Row < BakeRect.Height; ++Row)
	{
		const std::uint32_t TexelZ = BakeRect.OffsetZ + Row;
		const float WorldZ = BakeDesc.WorldOriginXZ.Y + static_cast<float>(TexelZ) * TexelSize;
		for (std::uint32_t Column = 0; Column < BakeRect.Width; ++Column)
		{
			const std::uint32_t TexelX = BakeRect.OffsetX + Column;
			const float WorldX = BakeDesc.WorldOriginXZ.X + static_cast<float>(TexelX) * TexelSize;

			FWaterInfoSample Sample{};
			Sample.SurfaceHeight = WaterLevelY;
			if (Source.bIncludeWaves)
			{
				FWaterSurfaceSample Surface{};
				if (EvaluateGerstnerCpu(Waves, WorldX, WorldZ, Source.TimeSeconds, WaterLevelY, Surface))
				{
					Sample.SurfaceHeight = Surface.Position.Y;
				}
			}

			const float TerrainHeight = bTerrainField
				? WaterInfoTerrainHeightAt(Source, WorldX, WorldZ)
				: WaterInfoAnalyticSeabedHeight(BakeDesc, WaterLevelY, WorldX, WorldZ);
			const float RawDepth = WaterLevelY - TerrainHeight;
			const float ClampedDepth = (RawDepth > 0.0f)
				? ((RawDepth < BakeDesc.MaxDepth) ? RawDepth : BakeDesc.MaxDepth)
				: 0.0f;
			Sample.TerrainDepth = ClampedDepth;

			if (bFlowField)
			{
				const FVec2 Flow = Source.FlowField[static_cast<std::size_t>(TexelZ) * BakeDesc.Resolution
					+ TexelX];
				Sample.FlowX = Flow.X;
				Sample.FlowZ = Flow.Y;
			}
			else
			{
				const FVec2 Flow = WaterInfoAnalyticFlow(BakeDesc, WorldX, WorldZ, Source.TimeSeconds);
				Sample.FlowX = Flow.X;
				Sample.FlowZ = Flow.Y;
			}

			OutTexels[static_cast<std::size_t>(TexelZ) * Stride + TexelX] = Sample;
		}
	}
	return true;
}

/// @brief The bilinear water-info fetch the shader's `WaterInfoFetch` mirrors, texel for texel.
///
/// `Texel = (World - Origin) / TexelSize`, so the fractional part is the bilinear weight and the clamped
/// integer part is the texel -- exactly the `Uv = (Texel + 0.5) / Resolution` a `LinearClamp` sampler does.
/// Outside the region the edge texel is repeated (the sampler's clamp-to-edge).
[[nodiscard]] inline FWaterInfoSample SampleWaterInfoTexels(const FWaterInfoDesc& Desc,
	std::span<const FWaterInfoSample> Texels, std::uint32_t Stride, float WorldX,
	float WorldZ) noexcept
{
	FWaterInfoSample Out{};
	const std::uint32_t Resolution = (Desc.Resolution == 0u) ? 1u : Desc.Resolution;
	if (Texels.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return Out;
	}
	const std::uint32_t RowStride = (Stride == 0u) ? Resolution : Stride;
	const float TexelSize = (WaterInfoTexelSize(Desc) > 1.0e-6f) ? WaterInfoTexelSize(Desc) : 1.0e-6f;

	const float TexelX = (WorldX - Desc.WorldOriginXZ.X) / TexelSize;
	const float TexelZ = (WorldZ - Desc.WorldOriginXZ.Y) / TexelSize;
	const float FloorX = std::floor(TexelX);
	const float FloorZ = std::floor(TexelZ);
	const float FracX = TexelX - FloorX;
	const float FracZ = TexelZ - FloorZ;

	const auto ClampIndex = [Resolution](float Value) noexcept
	{
		const float Clamped = (Value < 0.0f) ? 0.0f
			: ((Value > static_cast<float>(Resolution - 1u)) ? static_cast<float>(Resolution - 1u) : Value);
		return static_cast<std::uint32_t>(Clamped);
	};
	const std::uint32_t X0 = ClampIndex(FloorX);
	const std::uint32_t X1 = ClampIndex(FloorX + 1.0f);
	const std::uint32_t Z0 = ClampIndex(FloorZ);
	const std::uint32_t Z1 = ClampIndex(FloorZ + 1.0f);

	const auto At = [&Texels, RowStride](std::uint32_t X, std::uint32_t Z) noexcept
	{
		return Texels[static_cast<std::size_t>(Z) * RowStride + X];
	};
	const FWaterInfoSample T00 = At(X0, Z0);
	const FWaterInfoSample T10 = At(X1, Z0);
	const FWaterInfoSample T01 = At(X0, Z1);
	const FWaterInfoSample T11 = At(X1, Z1);

	const auto Lerp = [FracX, FracZ](float A00, float A10, float A01, float A11) noexcept
	{
		const float Bottom = A00 + (A10 - A00) * FracX;
		const float Top = A01 + (A11 - A01) * FracX;
		return Bottom + (Top - Bottom) * FracZ;
	};
	Out.SurfaceHeight = Lerp(T00.SurfaceHeight, T10.SurfaceHeight, T01.SurfaceHeight, T11.SurfaceHeight);
	Out.TerrainDepth = Lerp(T00.TerrainDepth, T10.TerrainDepth, T01.TerrainDepth, T11.TerrainDepth);
	Out.FlowX = Lerp(T00.FlowX, T10.FlowX, T01.FlowX, T11.FlowX);
	Out.FlowZ = Lerp(T00.FlowZ, T10.FlowZ, T01.FlowZ, T11.FlowZ);
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) W2C.5 -- the UNDERWATER optical state and its post-process parameters
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY A WAVE-SAMPLED STATE AND NOT A LEVEL COMPARE: `CameraY < WaterLevelY` is wrong twice a second on any
// animated sea -- a crest passes over the eye while a trough uncovers it -- and the visual jump that
// produces (the whole screen snapping into the underwater fog) is the single most recognisable "water is a
// height plane, not a volume" artifact. `EvaluateUnderwaterState` therefore evaluates the SAME Gerstner sum
// the surface and the buoyancy probe use at the eye's own XZ, and reports the SIGNED submersion depth.
//
// The rest of the block is the standard single-layer-water decomposition, exposed as parameters instead of
// baked constants so the post-process pass owns its own look:
//   - `Transmittance`      = `exp(-AbsorptionRGB * depth)`  (Beer-Lambert, per channel);
//   - `FogDensity`         = `1 - exp(-FogExtinction * depth)` (the exponential absorption fog's weight);
//   - `CausticAttenuation` = `exp(-CausticFalloff * depth)` (focused light dies with the column);
//   - `WaterlineBand`      = `1` exactly at the surface, `0` beyond `WaterlineBandHeight` -- the meniscus /
//                            refraction band the waterline pass uses on BOTH sides of the surface;
//   - `SunTransmittance`   = `exp(-SunAttenuation * depth / 10)` (the direct sun's own extinction).

/// @brief Clamps one colour channel into `[0, 1]`, mapping a NaN to `0` (the fog-colour bound).
[[nodiscard]] inline float WaterUnitClamp(float Value) noexcept
{
	if (!(Value == Value))
	{
		return 0.0f;
	}
	return (Value > 0.0f) ? ((Value < 1.0f) ? Value : 1.0f) : 0.0f;
}

/// @brief Everything the underwater evaluation is configured with (all defaults are the fantasy tuning).
struct FWaterUnderwaterConfig
{
	/// @brief Thickness (metres) of the waterline refraction band, measured from the surface both ways.
	float WaterlineBandHeight = 0.60f;

	/// @brief Per-metre extinction of the caustic web (`exp(-Falloff * depth)`; `0` == no attenuation).
	float CausticFalloff = 0.18f;

	/// @brief Per-metre extinction of the underwater absorption fog (`1 - exp(-k * depth)`; `0` == none).
	float FogExtinction = 0.40f;

	/// @brief Screen-space refraction scale (UV units) inside the waterline band.
	float RefractionStrength = 0.06f;

	/// @brief Per-10-metre extinction of the direct sun (`exp(-k * depth / 10)`).
	float SunAttenuation = 0.85f;

	/// @brief Depth (metres) the eye must exceed before `bUnderwater` latches (a debounce dead band).
	float UnderwaterThreshold = 0.0f;

	/// @brief Colour the underwater fog converges to (the deep in-scatter radiance).
	FVec3 FogColor{ 0.020f, 0.085f, 0.155f };
};

/// @brief Clamps every field of an underwater configuration into its documented bound.
[[nodiscard]] inline FWaterUnderwaterConfig NormalizeWaterUnderwaterConfig(
	const FWaterUnderwaterConfig& In) noexcept
{
	FWaterUnderwaterConfig Out = In;
	Out.WaterlineBandHeight = (In.WaterlineBandHeight > 0.0f)
		? ((In.WaterlineBandHeight < 64.0f) ? In.WaterlineBandHeight : 64.0f)
		: 0.0f;
	Out.CausticFalloff = (In.CausticFalloff > 0.0f)
		? ((In.CausticFalloff < 64.0f) ? In.CausticFalloff : 64.0f)
		: 0.0f;
	Out.FogExtinction = (In.FogExtinction > 0.0f)
		? ((In.FogExtinction < 64.0f) ? In.FogExtinction : 64.0f)
		: 0.0f;
	Out.RefractionStrength = (In.RefractionStrength > 0.0f)
		? ((In.RefractionStrength < 1.0f) ? In.RefractionStrength : 1.0f)
		: 0.0f;
	Out.SunAttenuation = (In.SunAttenuation > 0.0f)
		? ((In.SunAttenuation < 64.0f) ? In.SunAttenuation : 64.0f)
		: 0.0f;
	Out.UnderwaterThreshold = (In.UnderwaterThreshold > 0.0f)
		? ((In.UnderwaterThreshold < 64.0f) ? In.UnderwaterThreshold : 64.0f)
		: 0.0f;
	Out.FogColor = FVec3{ WaterUnitClamp(In.FogColor.X), WaterUnitClamp(In.FogColor.Y),
		WaterUnitClamp(In.FogColor.Z) };
	return Out;
}

/// @brief What the underwater evaluation answers for one eye position and one instant.
///
/// Every field is an observable a regression can assert on, and every one of them is EXACTLY the identity
/// above water (`Transmittance == 1`, `FogDensity == 0`, `CausticAttenuation == 1`), so a camera that never
/// enters the water produces a byte-identical post-process to the pre-W2C.5 pipeline.
struct FWaterUnderwaterState
{
	/// @brief `true` when `SubmersionDepth > UnderwaterThreshold`.
	bool bUnderwater = false;

	/// @brief World Y of the DISPLACED wave surface at the eye's own XZ, in metres.
	float SurfaceHeight = 0.0f;

	/// @brief The eye's own Y (echoed, so a log / HUD line is one print).
	float CameraHeight = 0.0f;

	/// @brief `SurfaceHeight - CameraHeight`: POSITIVE == the eye is under the surface, in metres.
	float SubmersionDepth = 0.0f;

	/// @brief The absorption triple the state was evaluated with (per metre, per channel).
	FVec3 AbsorptionRGB{ 0.42f, 0.14f, 0.06f };

	/// @brief `exp(-AbsorptionRGB * max(SubmersionDepth, 0))`, per channel (exactly `1` above water).
	FVec3 Transmittance{ 1.0f, 1.0f, 1.0f };

	/// @brief Colour the underwater fog converges to.
	FVec3 FogColor{ 0.020f, 0.085f, 0.155f };

	/// @brief `1 - exp(-FogExtinction * depth)` in `[0, 1]` (`0` above water, monotone in depth).
	float FogDensity = 0.0f;

	/// @brief `exp(-CausticFalloff * depth)` in `(0, 1]` (monotone DECREASING with depth).
	float CausticAttenuation = 1.0f;

	/// @brief Meniscus / refraction band weight: `1` exactly at the surface, `0` beyond the band.
	float WaterlineBand = 0.0f;

	/// @brief `WaterlineBand * RefractionStrength`: the screen-space refraction scale to use right now.
	float RefractionStrength = 0.0f;

	/// @brief `exp(-SunAttenuation * depth / 10)`: how much of the direct sun reaches the eye.
	float SunTransmittance = 1.0f;
};

/// @brief Evaluates the whole underwater state at one eye position and one instant.
///
/// The surface height is the SAME `EvaluateGerstnerCpu` sum the mesh, the buoyancy probe and the shader
/// evaluate, sampled at `CameraPos.XZ` -- so a crest that lifts the surface above the eye flips the state
/// exactly when the pixel above the eye would show water.
/// @return `false` only for a non-finite result (a NaN camera); the outputs are still filled then.
[[nodiscard]] inline bool EvaluateUnderwaterStateCpu(std::span<const FGerstnerWave> Waves,
	float WaterLevelY, FVec3 CameraPos, float TimeSeconds, const FWaterUnderwaterConfig& Config,
	FVec3 AbsorptionRGB, FWaterUnderwaterState& OutState) noexcept
{
	const FWaterUnderwaterConfig Cfg = NormalizeWaterUnderwaterConfig(Config);

	OutState = FWaterUnderwaterState{};
	OutState.CameraHeight = CameraPos.Y;

	// The surface at the eye's XZ. An empty stack is NOT an error: a calm body still has a waterline, and
	// a cook process may grade the flat case.
	float SurfaceHeight = WaterLevelY;
	if (!Waves.empty())
	{
		FWaterSurfaceSample Surface{};
		if (EvaluateGerstnerCpu(Waves, CameraPos.X, CameraPos.Z, TimeSeconds, WaterLevelY, Surface))
		{
			SurfaceHeight = Surface.Position.Y;
		}
	}
	OutState.SurfaceHeight = SurfaceHeight;
	OutState.SubmersionDepth = SurfaceHeight - CameraPos.Y;

	const float Depth = (OutState.SubmersionDepth > 0.0f) ? OutState.SubmersionDepth : 0.0f;
	OutState.bUnderwater = OutState.SubmersionDepth > Cfg.UnderwaterThreshold;

	OutState.AbsorptionRGB = FVec3{ (AbsorptionRGB.X > 0.0f) ? AbsorptionRGB.X : 0.0f,
		(AbsorptionRGB.Y > 0.0f) ? AbsorptionRGB.Y : 0.0f,
		(AbsorptionRGB.Z > 0.0f) ? AbsorptionRGB.Z : 0.0f };
	OutState.Transmittance = WaterBeerLambert(OutState.AbsorptionRGB, Depth);
	OutState.FogColor = Cfg.FogColor;
	OutState.FogDensity = 1.0f - std::exp(-Cfg.FogExtinction * Depth);
	OutState.CausticAttenuation = std::exp(-Cfg.CausticFalloff * Depth);

	// The waterline band is symmetric around the surface: `1` AT it and `0` one band-height away, on either
	// side. A smoothstep (not a linear ramp) is what makes the meniscus fade instead of ending on an edge.
	const float BandRange = (Cfg.WaterlineBandHeight > 1.0e-3f) ? Cfg.WaterlineBandHeight : 1.0e-3f;
	const float BandT = std::fabs(OutState.SubmersionDepth) / BandRange;
	const float BandClamped = (BandT > 0.0f) ? ((BandT < 1.0f) ? BandT : 1.0f) : 0.0f;
	const float BandSmooth = BandClamped * BandClamped * (3.0f - 2.0f * BandClamped);
	OutState.WaterlineBand = 1.0f - BandSmooth;
	OutState.RefractionStrength = Cfg.RefractionStrength * OutState.WaterlineBand;

	OutState.SunTransmittance = std::exp(-Cfg.SunAttenuation * Depth / 10.0f);

	return std::isfinite(OutState.SubmersionDepth) && std::isfinite(OutState.SurfaceHeight);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The water mechanism (implemented by the anonymous `Water.dll`).
///
/// Everything in the "CPU half" works with NO device: `EvaluateGerstnerCpu`, the Beer-Lambert / Fresnel /
/// caustic references and the Reverse-Z reconstruction are pure value math, so a cook / server / headless
/// process installs the DLL and grades a buoyancy rig with no `IRHI` at all. The "GPU half" is explicit
/// recording, never a hidden frame hook: `RecordWaterPass` writes into the CALLER's command list.
///
/// @note Threading: the uniform ring is reused across recorded passes, so two water passes must not be
///       recorded concurrently (record them from one thread, one pass at a time). Everything else is
///       `const` and safe to call from any thread.
class IWaterService
{
public:
	virtual ~IWaterService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Clamps the configuration, resolves the wave stack and, when an RHI and a renderer are
	///        installed, creates the pipelines and the uniform ring on top of it.
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FWaterConfig& Config) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the clamped configuration alive.
	///
	/// Deliberately separate from `Shutdown`: a host may drop the device (or hot-reload the renderer) and
	/// keep querying the wave stack / evaluating the surface.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (pipelines and the uniform ring) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief The CLAMPED configuration the water body runs with.
	[[nodiscard]] virtual FWaterConfig GetConfig() const noexcept = 0;

	/// @brief The live Gerstner stack AFTER `WaterClampWaves` (`sum(Steepness) <= 0.95`).
	[[nodiscard]] virtual std::span<const FGerstnerWave> GetWaves() const noexcept = 0;

	/// @brief `sum(Steepness)` of the live stack.
	[[nodiscard]] virtual float GetTotalSteepness() const noexcept = 0;

	/// @brief The CPU Gerstner reference at a world XZ (buoyancy, wading, boat riding, unit tests).
	[[nodiscard]] virtual bool EvaluateGerstnerCpu(
		float WorldX, float WorldZ, float TimeSeconds, FWaterSurfaceSample& OutSample) const = 0;

	/// @brief Fills the std140 frame block a consumer (or its own recorder) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Records one water pass into the caller's command list.
	/// @return `true` when the mesh was drawn (the GPU half is live and the inputs are valid).
	[[nodiscard]] virtual bool RecordWaterPass(
		IRHI& Rhi, IRHICommandList& List, const FWaterDrawDesc& Desc) = 0;

	[[nodiscard]] virtual FWaterStats GetStats() const noexcept = 0;

	// ── The `Plugins/Rendering/Material` bridge (Stage 3A; APPENDED -- no existing vtable slot moved) ────

	/// @brief Binds (or clears) the `Plugins/Rendering/Material` instance this water body shades with.
	///
	/// With a live binding the surface becomes a standard `FWaterGerstnerVertexFactory` consumer in the
	/// `ForwardTranslucent` sub-phase: the generated material stage is queried as
	/// `EVertexFactoryType::WaterGerstner x EMaterialPassType::ForwardTranslucent`, the `.mmat`'s
	/// `WaterOptical` shading model owns the Beer-Lambert extinction, the analytic in-scatter, the 2 cm
	/// shoreline fade and the Schlick phase, and the result lands in the linear HDR `SceneColor` straight
	/// out of the material -- this plugin neither re-encodes, tonemaps nor gamma-corrects it.
	///
	/// The id is the PACKED `{Index, Generation}` pair (`MakeWaterMaterialInstanceId`), never a `Material`
	/// type: this header keeps zero external header dependency and the plugin keeps zero `Material.lib`.
	///
	/// Degradation is automatic and counted: no `Material.dll`, no GPU half, a stale generation or a
	/// `UsageFlags`-pruned `WaterGerstner` permutation all fall straight back to the pre-existing
	/// `DirectDraw` optics path and increment `FWaterStats::MaterialFallbacks`.
	virtual void SetMaterialInstance(std::uint32_t MaterialInstanceId) = 0;

	/// @brief The packed id last handed to `SetMaterialInstance` (`0` == nothing bound).
	[[nodiscard]] virtual std::uint32_t GetMaterialInstanceId() const noexcept = 0;

	/// @brief `true` once a material PSO was actually resolved for the bound instance and this body.
	[[nodiscard]] virtual bool IsUsingMaterialPipeline() const noexcept = 0;

	// ── OPTIONAL: the clustered-light publication hook (Stage 3A) ─────────────────────────────

	/// @brief Publishes the frame's clustered light grid / light list so a lighting pass can light water
	///        from the SAME froxel partition the opaque pass uses.
	///
	/// WHY THIS IS A HOOK AND NOT A BINDING THE WATER STAGE READS ITSELF: the frozen Material Set 0 layout
	/// spends its one storage slot on the unified `MaterialParamSSBO`, and this plugin's own fragment stage
	/// is the pre-existing Beer-Lambert optics (which reads no light list at all). So the grid is
	/// PUBLISHED here -- two plain `FRHIBufferHandle`s plus the grid parameters, i.e. no `GPUDriven` header,
	/// no `FClusteredLightGpu`, no `.lib` -- and whoever owns the forward-translucent lighting pass consumes
	/// it. A host that never calls this gets exactly the pre-existing behaviour.
	///
	/// This plugin deliberately does NOT define the grid's layout: `Plugins/Rendering/GPUDriven`'s
	/// `ClusteredLightGrid.h` is its owner, and naming it here would make `Water.dll` depend on
	/// `GPUDriven` -- the one thing the independence red line forbids.
	virtual void SetClusteredLightSources(FRHIBufferHandle LightGridBuffer,
		FRHIBufferHandle LightListBuffer, FVec4 GridParams) = 0;

	/// @brief The published clustered-light handles (`IsValid()` on the grid == something is published).
	[[nodiscard]] virtual FWaterClusteredLightSources GetClusteredLightSources() const noexcept = 0;

	// ── W2C.5: the adaptive quadtree cut (APPENDED -- no existing vtable slot moved) ────────────

	/// @brief Sets the quadtree cut configuration (a BODY property, normalised on the way in).
	///
	/// The module fills `CullSurfaceY` / `CullAmplitude` from its own `FWaterConfig` when they are left at
	/// their defaults, so a caller usually sets only `WorldSize` / `MaxDepth` / `PatchesPerEdge`.
	/// Calling this does NOT rebuild any GPU object: the node table is a ring of `MaxNodes * 64` bytes that
	/// is created on the first quad-tree pass that needs it.
	virtual void SetQuadTreeConfig(const FWaterQuadTreeConfig& Config) = 0;

	/// @brief The live (normalised) quadtree configuration.
	[[nodiscard]] virtual FWaterQuadTreeConfig GetQuadTreeConfig() const noexcept = 0;

	/// @brief `true` once the quad-tree pipelines (vertex stage + node SSBO) were created on the device.
	///
	/// A `false` here is a LEGAL degradation, not an error: `RecordWaterPass` falls back to the fixed patch
	/// and counts it in `FWaterStats::QuadTreeFallbacks`. The CPU cut below is unaffected either way, so a
	/// cook / CLI process still builds and grades the whole quadtree.
	[[nodiscard]] virtual bool IsQuadTreeReady() const noexcept = 0;

	/// @brief The deterministic adaptive cut for one camera + frustum (delegates to `BuildWaterQuadTree`).
	///
	/// The service's own configuration supplies the wave stack, the water level and the culling AABB, so the
	/// caller can never build a cut that disagrees with the surface it will shade.
	[[nodiscard]] virtual std::uint32_t BuildWaterQuadTree(FVec3 CameraPos,
		std::span<const FVec4> FrustumPlanes, const FWaterQuadTreeConfig& Config,
		std::span<FWaterQuadTreeNode> OutNodes, FWaterQuadTreeBuildStats* OutStats = nullptr) = 0;

	/// @brief One morphed node vertex (the CPU twin of the quad-tree vertex stage).
	[[nodiscard]] virtual bool EvaluateWaterQuadTreeVertex(const FWaterQuadTreeNode& Node, float LocalX,
		float LocalZ, float TimeSeconds, FVec3 CameraPos, FVec3& OutWorld) const = 0;

	// ── W2C.5: the shared water-info image (APPENDED) ───────────────────────────────────────────

	/// @brief Creates (or re-creates) the CPU mirror and, with a device, the `R16G16B16A16_SFloat` image.
	///
	/// Works with NO device: a cook process gets the CPU mirror and `GetWaterInfoTexture()` stays invalid,
	/// which is exactly what lets the baker be graded headlessly.
	[[nodiscard]] virtual bool ConfigureWaterInfo(const FWaterInfoDesc& Desc) = 0;

	/// @brief The live (normalised) water-info description.
	[[nodiscard]] virtual FWaterInfoDesc GetWaterInfoDesc() const noexcept = 0;

	/// @brief Bakes a region of the CPU mirror (`Rect` empty == the whole image) and marks it dirty.
	[[nodiscard]] virtual bool BakeWaterInfoCpu(const FWaterInfoBakeDesc& Source,
		const FWaterInfoRect& Rect) = 0;

	/// @brief Blocking one-shot upload of the mirror to the GPU image (full image or the dirty rectangle).
	///
	/// Call it at a frame boundary: it is an `IRHI::UploadTexture` (staging + submit + fence wait), i.e. the
	/// bake path, never the per-frame path.
	[[nodiscard]] virtual bool UploadWaterInfoTexture(bool bFullUpload) = 0;

	/// @brief Frame-recorded PARTIAL upload: copies `Rect` of the mirror into the image inside the caller's
	///        command list, PRESERVING every texel outside it (`CopyBufferToTexture` + explicit barriers).
	///
	/// This is the incremental-update path (an eroded bank, a rising tide): it never blocks, never bumps
	/// `IRHI::GetBlockingUploadCount()` and is the one to use once the image is resident.
	[[nodiscard]] virtual bool RecordWaterInfoUpload(IRHI& Rhi, IRHICommandList& List,
		const FWaterInfoRect& Rect) = 0;

	/// @brief The GPU water-info image (`IsValid() == false` without a device).
	[[nodiscard]] virtual FRHITextureHandle GetWaterInfoTexture() const noexcept = 0;

	/// @brief Bilinear CPU fetch at a world XZ (the exact mirror of the shader's `WaterInfoFetch`).
	[[nodiscard]] virtual FWaterInfoSample SampleWaterInfoCpu(float WorldX, float WorldZ) const = 0;

	/// @brief Copies the whole CPU mirror out (row-major), for a cook export or a round-trip test.
	/// @return How many samples were written (`<= OutTexels.size()`).
	[[nodiscard]] virtual std::uint32_t CopyWaterInfoTexels(std::span<FWaterInfoSample> OutTexels) const = 0;

	/// @brief The region baked since the last upload (`IsEmpty()` == the mirror is clean).
	[[nodiscard]] virtual FWaterInfoRect GetWaterInfoDirtyRect() const noexcept = 0;

	// ── W2C.5: the underwater optics (APPENDED) ─────────────────────────────────────────────────

	/// @brief Sets the underwater tuning (normalised on the way in).
	virtual void SetUnderwaterConfig(const FWaterUnderwaterConfig& Config) = 0;

	/// @brief The live (normalised) underwater tuning.
	[[nodiscard]] virtual FWaterUnderwaterConfig GetUnderwaterConfig() const noexcept = 0;

	/// @brief The underwater state at one eye position and one instant (wave-sampled submersion depth).
	///
	/// This is the ONE call the post-process pass, the audio low-pass filter and the swimming controller
	/// need: it answers the signed submersion depth, the per-channel transmittance, the exponential fog's
	/// weight and colour, the caustic attenuation, the waterline band and the sun's own transmittance.
	[[nodiscard]] virtual FWaterUnderwaterState EvaluateUnderwaterState(FVec3 CameraPos,
		float TimeSeconds) const = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Water.dll` is not installed).
[[nodiscard]] inline IWaterService* GetWater() noexcept
{
	return GetService<IWaterService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 10) The standard GLSL snippet (`KWaterGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The water model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing. The snippet carries the
/// `//@MAHO_UBO_BLOCK@` marker of the Set 0 frame block (`binding = 0`, see `FWaterGpuFrame`), which
/// `WaterDetail::KWaterSnippetParts` below turns into a `BlockDeclaration` part at COMPILE time (the
/// generated `WaterFrame` declaration takes the marker's position) -- `BuildWaterGlsl` then splices it by
/// list traversal, never by text search. The per-stage resources it does
/// NOT own -- `uSceneColor` / `uSceneDepth` / the optional `uShoreSdf` / the optional `uSkyCube` -- are
/// declared by the stage at bindings 4 upward, the same slots `BindSampledTexture` fills, and stay in the
/// stage: a sampler is an image binding, not a parameter block, so no `.block` describes it.
///
/// It provides:
///   - `WaterReconstructWorldPosition` (the Reverse-Z inverse projection);
///   - `WaterGerstnerSum` / `WaterGerstnerNormal` (the multi-train surface);
///   - `WaterFlowWeights` / `WaterDetailNormal` (the Vlachos dual-phase flowmap);
///   - `WaterBeerLambertRGB` / `WaterApplyAbsorption` / `WaterApplyAbsorptionSplit`;
///   - `WaterSchlickFresnel` / `WaterGgxDistribution` / `WaterGgxGeometry`;
///   - `WaterHash2` / `WaterCausticLayer` / `WaterVoronoiCaustics`.
#include "Shaders/KWaterGlsl.glsl.h"

/// @brief The ONE `#version` line a water program starts with (`13` bytes, `'#version 450\n'`).
///
/// glslang accepts the directive only as the FIRST token of a stage, so this text is the whole body of the
/// `Preamble` part of every water desc -- the snippet, the two vertex stages, the four fragment variants and
/// the underwater composite all spell it through this ONE constant, and
/// `Render/ShaderProgramDesc.h`'s `CheckShaderProgramDesc` is what proves a desc places it first and only
/// once. A stage that needs its own `#define`s appends them to THIS text inside the same `Preamble` part
/// (`BuildWaterGlsl`'s `ExtraDefines`, `WaterShaders::KWaterFragmentPreamble*`), never as a second
/// `Preamble` and never as a part of its own: the contract allows exactly one, and a `#define` AFTER the
/// snippet would be too late for the snippet's own `#if`.
inline constexpr std::string_view KWaterVersionLine = "#version 450\n";

static_assert(CountVersionDirectives(KWaterVersionLine) == 1u
		&& FirstLineOf(KWaterVersionLine) == "#version 450",
	"the single spelling of the water prologue must stay exactly '#version 450\\n' -- one directive, on the "
	"Preamble's first line");

namespace WaterDetail
{

/// @brief The parts of `KWaterGlsl`: `[head][FRAME BLOCK][tail]` -- positions from its ONE marker.
///
/// This is the PUBLIC snippet's contribution to every water program (the two vertex stages, the four optics
/// variants, and any consumer body passed to `BuildWaterGlsl`), and it is the ONLY place the 544 B frame
/// block reaches a shader. `MakeMarkedProgramParts` scans the embedded literal ONCE, here, at compile time:
/// the marker is consumed and the generated declaration becomes element 1, so `AssembleShaderProgram` walks
/// a list index and never a `find`.
///
/// The block part carries NO `Binding`: the generated `WaterFrame` declaration spells
/// `layout(std140, set = 0, binding = 0)` LITERALLY (see `WaterFrame.block`), so emitting an
/// `#undef` / `#define GD_UBO_BINDING` pair here would CHANGE the bytes -- and the pre-F2 splice emitted
/// none. The `static_assert`s below pin that, because it is a property of the generated text, not a choice.
///
/// NOTE the absence of a `Preamble` part: a snippet is a FRAGMENT. The version line belongs to whoever
/// assembles a complete stage (`BuildWaterGlsl`, `WaterShaders::KWater*ProgramDesc`).
inline constexpr auto KWaterSnippetParts = MakeMarkedProgramParts(KWaterGlsl,
	std::array<FShaderProgramPart, 1u>{ { BlockPart(KWaterBlockGlsl) } });

static_assert(CountShaderBlockMarkers(KWaterGlsl) == 1u
		&& CountUboBlockMarkers(KWaterGlsl) == 1u,
	"`KWaterGlsl.glsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker -- the 544 B frame block every water "
	"stage declares -- so its part table is [head][FRAME BLOCK][tail]");
static_assert(KWaterSnippetParts.size() == 3u
		&& KWaterSnippetParts[0].Type == EShaderProgramPartType::SourceText
		&& KWaterSnippetParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KWaterSnippetParts[1].Text == std::string_view(KWaterBlockGlsl)
		&& KWaterSnippetParts[1].Binding.empty() && KWaterSnippetParts[1].BindingMacro.empty()
		&& KWaterSnippetParts[2].Type == EShaderProgramPartType::SourceText,
	"part 1 of the frame snippet IS the generated `WaterFrame` declaration, and it carries NO "
	"`GD_UBO_BINDING` token: the declaration's `binding` is a literal, which is why the assembled bytes have "
	"no `#undef` pair for it");
static_assert(CountVersionDirectives(KWaterSnippetParts[0].Text) == 0u
		&& CountVersionDirectives(KWaterSnippetParts[2].Text) == 0u,
	"`KWaterGlsl.glsl` is a SNIPPET, not a stage: no slice of it may carry a `#version` line (the "
	"`Preamble` part of the program that consumes it owns the directive)");

} // namespace WaterDetail

/// @brief `#version 450` + `KWaterGlsl` + `Body`, with every parameter block spliced in -- through the
///        renderer's ONE assembler.
///
/// The one canonical way to assemble a water-consuming stage: the CPU reference and every shader share the
/// snippet by text, so a buoyancy probe and a pixel can never disagree about the surface.
///
/// HOW IT IS ASSEMBLED (after F2): the part list is
///
///   [Preamble "#version 450\n" + ExtraDefines]
///   [snippet head][FRAME BLOCK][snippet tail]        <- `WaterDetail::KWaterSnippetParts`
///   [Body head][BodyBlocks[0]][Body slice]...[tail]  <- `AppendMarkedProgramParts`
///
/// i.e. EXACTLY the byte order the pre-F2 `+=` chain produced (`#version`, the extra defines, the snippet
/// with its frame block spliced, then the body with its own blocks spliced in source order). `Body` is
/// appended ONCE, at the END: `AppendMarkedProgramParts` already slices it into its marker-separated pieces
/// and appends all of them (for a body with no marker that is exactly one `SourceText` carrying the whole
/// body), so this function must NOT push a `SourcePart(Body)` of its own -- that would duplicate the body,
/// which is the defect this migration exists to make impossible.
///
/// The generated block texts still replace the `//@MAHO_UBO_BLOCK@` markers of the assembled source IN
/// ORDER: the snippet's own marker (the frame block) first, then `BodyBlocks` in the order the body declares
/// them (`{}` for the fragment variants, `{ KWaterPassBlockGlsl }` for the constant-patch vertex stage,
/// `{ KWaterNodeTableBlockGlsl, KWaterPassBlockGlsl }` for the adaptive quad-tree stage).
/// `WaterShaders.h` pins every stage's marker count with a `static_assert`, and
/// `AppendMarkedProgramParts` re-checks it fatally for a body that only exists at run time.
///
/// The plugin's own stages do NOT go through here any more: each one is a `constexpr` part table in
/// `Private/WaterShaders.h` (`KWater*ProgramDesc`), so its shape is a build-time fact. This entry point
/// stays for the CONSUMER whose body is not the plugin's (a game pass, RHIDemo), which is why it is the one
/// assembly point that has to accept a `std::string_view` at run time.
///
/// @param Body         the stage body (its own markers included).
/// @param ExtraDefines Optional `#define` block inserted between the version line and the snippet (the
///        plugin uses it to build the SDF / cube shading variants from ONE source). It is appended INSIDE
///        the `Preamble` part, because a second `Preamble` part is refused by the contract.
/// @param BodyBlocks   the generated blocks of `Body`'s markers, in source order.
///
/// NOT `noexcept` on purpose: the marker-count check in `AppendMarkedProgramParts` and the contract check in
/// `AssembleShaderProgram` report a FATAL error, and a `noexcept` frame would turn that into an anonymous
/// `std::terminate` instead of the message that names the broken `.glsl`.
[[nodiscard]] inline std::string BuildWaterGlsl(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const std::string_view> BodyBlocks = {})
{
	// ONE `Preamble` part = the directive + the stage's own defines. `#version` must be its FIRST line, so
	// the defines are appended to it and never emitted as a part of their own.
	std::string Preamble{ KWaterVersionLine };
	Preamble.append(ExtraDefines);

	// The body's blocks, as typed parts (all of them LITERAL-binding `.block`s, hence no token).
	std::vector<FShaderProgramPart> BlockParts;
	BlockParts.reserve(BodyBlocks.size());
	for (const std::string_view Glsl : BodyBlocks)
	{
		BlockParts.push_back(BlockPart(Glsl));
	}

	std::vector<FShaderProgramPart> Parts;
	// 1 preamble + 3 snippet parts + (2 x blocks + 1) body slices, exactly.
	Parts.reserve(5u + 2u * BlockParts.size());
	Parts.push_back(PreamblePart(Preamble));
	for (const FShaderProgramPart& Part : WaterDetail::KWaterSnippetParts)
	{
		Parts.push_back(Part);
	}
	// Appends EVERY slice of `Body` (and its blocks) -- the body enters the list here and NOWHERE else.
	AppendMarkedProgramParts(Parts, Body, BlockParts);

	return AssembleShaderProgram(
		FShaderProgramDesc{ "Water.DynamicStage", EShaderStageType::Fragment, Parts });
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildWaterGlsl`, kept VERBATIM as the byte-level
///        ORACLE of `Samples/Sandbox/Private/B4_WaterTests.h` (`B4.B*`).
///
/// It is the code the desc replaced, down to the `reserve`, the append order and the marker splice
/// (`WaterDetail::SubstituteBlockMarkers`, the plugin's last runtime marker search). The Sandbox asserts
/// that `BuildWaterGlsl(Body, Defines, Blocks)` and this function produce the same LENGTH, the same BYTES
/// and the same SHA-256 for the same arguments, which is how "moving the assembly onto a
/// `FShaderProgramDesc` changed no shader text" is a CI result instead of a claim.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together with
/// them.
/// @param Body         the same body `BuildWaterGlsl` appends.
/// @param ExtraDefines the same defines `BuildWaterGlsl` prepends.
/// @param BodyBlocks   the same generated blocks `BuildWaterGlsl` splices.
[[nodiscard]] inline std::string BuildWaterGlslLegacy(std::string_view Body,
	std::string_view ExtraDefines = {},
	std::span<const std::string_view> BodyBlocks = {})
{
	std::string Source;
	Source.reserve(std::strlen(KWaterGlsl) + Body.size() + ExtraDefines.size()
		+ std::strlen(WaterDetail::KWaterBlockGlsl) + 64u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KWaterGlsl;
	Source += Body;

	// The frame block always comes first: its marker is the snippet's, i.e. it precedes every body marker
	// in the assembled text. The quad-tree stage declares two blocks of its own, so three entries is the
	// exact upper bound; the check keeps the fixed-size list honest if a stage ever needs a fourth.
	std::array<std::string_view, 3> Blocks{ std::string_view{ WaterDetail::KWaterBlockGlsl }, {}, {} };
	MAHO_CHECKF(BodyBlocks.size() < Blocks.size(),
		"BuildWaterGlsl: a water stage may declare at most two blocks besides the frame block");
	for (std::size_t Index = 0; Index < BodyBlocks.size(); ++Index)
	{
		Blocks[Index + 1u] = BodyBlocks[Index];
	}
	WaterDetail::SubstituteBlockMarkers(Source,
		std::span<const std::string_view>(Blocks.data(), 1u + BodyBlocks.size()));
	return Source;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 11) The standard UNDERWATER GLSL snippet (`KWaterUnderwaterGlsl`) + the water-info fetch
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The underwater optical model and the water-info fetch as GLSL, identical to the CPU helpers.
///
/// What a consuming stage must declare BEFORE this snippet: **nothing**. Every entry point takes its
/// parameters (including the water-info `sampler2D`), so the snippet composes with the water surface stage,
/// a single-layer-water composite or a fullscreen post-process pass without ever touching the Set 0 binding
/// table -- which is exactly why it cannot collide with the frozen `0..3 / 4..11 / 12..19 / 20..23` groups.
///
/// It provides:
///   - `WaterUnderwaterFogDensity` / `WaterUnderwaterCaustics` / `WaterUnderwaterBand` /
///     `WaterUnderwaterSun` -- the four scalar attenuations, each the exact mirror of one CPU expression;
///   - `WaterUnderwaterTransmittanceRGB` / `WaterUnderwaterApply` -- Beer-Lambert + the exponential fog,
///     over an OPTICAL PATH rather than a vertical column;
///   - `WaterEvaluateUnderwater` -- the whole `FWaterUnderwaterState`, field for field;
///   - `WaterInfoFetch` / `WaterInfoSurfaceHeight` / `WaterInfoDepth` / `WaterInfoFlow` -- the shared
///     `WaterInfoTexture` lookup (`R` = surface height, `G` = water depth, `BA` = flow).
#include "Shaders/KWaterUnderwaterGlsl.glsl.h"

/// @brief `#version 450` + `KWaterUnderwaterGlsl` + `Body`, ready to compile -- through the renderer's ONE
///        assembler.
///
/// The underwater counterpart of `BuildWaterGlsl`: the same assembly rule, so a post-process stage and the
/// water surface stage share one snippet by text instead of by convention.
///
/// The list is exactly three parts -- `[Preamble "#version 450\n" + ExtraDefines][KWaterUnderwaterGlsl]
/// [Body]` -- which is the byte order the pre-F2 `+=` chain produced. The snippet declares NO block (it is
/// parameter-driven), so this program has no `BlockDeclaration` at all, and `Body` is ONE `SourceText`
/// appended last: this entry point does not own the body and must not scan it for markers.
///
/// The `noexcept` is retained from the pre-F2 signature for source compatibility (existing callers, e.g.
/// `Samples/Sandbox/Private/Wave2C_WaterUpgradeTests.h`, are unchanged). The contract check inside
/// `AssembleShaderProgram` cannot fire for this shape -- one `Preamble` first, one `#version`, no duplicate
/// text -- unless a caller's `Body` smuggles in a `#version` of its own, which is a programming error whose
/// FATAL message is worth more than the `noexcept` it would cost.
[[nodiscard]] inline std::string BuildWaterUnderwaterGlsl(std::string_view Body,
	std::string_view ExtraDefines = {}) noexcept
{
	std::string Preamble{ KWaterVersionLine };
	Preamble.append(ExtraDefines);

	const std::array<FShaderProgramPart, 3u> Parts{ {
		PreamblePart(Preamble),
		SourcePart(KWaterUnderwaterGlsl),
		SourcePart(Body),
	} };
	return AssembleShaderProgram(
		FShaderProgramDesc{ "Water.UnderwaterStage", EShaderStageType::Fragment, Parts });
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `BuildWaterUnderwaterGlsl`, kept VERBATIM as its
///        byte-level ORACLE (`Samples/Sandbox/Private/B4_WaterTests.h`, `B4.B3`).
///
/// The same `+=` chain (`#version`, the extra defines, the snippet, the body) the desc replaced, so the
/// Sandbox can grade the migrated entry point by LENGTH, by BYTES and by SHA-256.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines (this snippet carries
/// none, so in practice: the batch that removes the last `...Legacy()` oracle of the F2 migration).
/// @param Body         the same body `BuildWaterUnderwaterGlsl` appends.
/// @param ExtraDefines the same defines it prepends.
[[nodiscard]] inline std::string BuildWaterUnderwaterGlslLegacy(std::string_view Body,
	std::string_view ExtraDefines = {}) noexcept
{
	std::string Source;
	Source.reserve(std::strlen(KWaterUnderwaterGlsl) + Body.size() + ExtraDefines.size() + 32u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KWaterUnderwaterGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
