/// @file
/// @brief The INDEPENDENT GPU grass-sea mechanism (`IFoliageService`): compute-generated blades with zero
///        CPU storage, one `DrawIndexedIndirect` (Mobile: a deterministic CPU fallback + `DrawIndexed`),
///        a multi-frequency rolling wind, a `128x128` `R16G16_SFloat` interaction bend field with elastic
///        recovery, a ground-colour seam and a back-lit subsurface term.
///
/// The six ideas this header has to get right, and why each one is not negotiable:
///
///   1. **No CPU blade array, ever.** The plan is a set of DENSITY LAYERS (near / mid / far rings around
///      the camera), not a list of plants. `FoliagePlanLayers` turns a configuration into at most three
///      `FFoliageLayerPlan` values whose `CountX * CountZ` products are bounded by
///      `FFoliageConfig::MaxVisibleBlades`, and `Foliage.Generate` walks those cells ON THE GPU: one
///      invocation per cell, a deterministic jitter, the filters, then an `atomicAdd` into a compact
///      32 B record array. A million-blade meadow therefore costs the same host memory as an empty one.
///      The bound is enforced at PLAN time (the dispatch itself can never emit more survivors than the
///      buffer holds), which is what makes the atomic counter safe without a second clamp pass.
///
///   2. **The CPU fallback is the SAME sea, not a lower quality mode.** `IRHICommandList::
///      DrawIndexedIndirect` is a documented no-op stub on the Vulkan 1.1 / Mobile track, so the plugin
///      places the blades on the CPU with the SAME hash, the SAME jitter, the SAME filters and the SAME
///      packing (`FoliageEvaluateBladePlacementCpu` is the shared kernel), uploads the identical 32 B
///      records and issues one `DrawIndexed`. `Stats::bGpuGeneration` says which path ran; nothing about
///      the vertex stage, the wind or the shading changes.
///
///   3. **The wind is `bend * h*h`, and the root is pinned to the ground.** The quadratic is applied as
///      the LAST operation of `FoliageWindBendCpu`, so `h == 0` returns exactly `(0, 0, 0)` in floating
///      point -- not "approximately zero". `FoliageWindBendCpu(.., 0.5, ..)` is exactly
///      `0.25 * FoliageWindBendCpu(.., 1.0, ..)`, which is the property the Sandbox grades.
///
///   4. **The interaction field is a world-space vector field, not a screen-space decal.** It stores the
///      bend VECTOR `(x, z)` per texel of a `Resolution x Resolution` `R16G16_SFloat` square, so its
///      LENGTH is the bend magnitude and its direction is the push direction: one half-float pair
///      carries both quantities the plan asks for. When the camera moves, the field is re-projected by a
///      whole-texel offset (`FieldScroll`) instead of being resampled, so a footprint stays where it was
///      put and the field never crawls.
///
///   5. **Elastic recovery is `exp(-dt * RecoverySpeed)` per frame.** That is the discrete solution of
///      `dy/dt = -k * y`, so twenty 0.1 s frames at `RecoverySpeed = 3.5` leave `exp(-7) ~ 9e-4` of the
///      original dent -- the "grass springs back" feel, expressed as arithmetic a test can assert.
///
///   6. **The ground seam and the translucency are one-liners with a physical reason.** The blade root
///      mixes towards the sampled ground colour (`mix(Ground, Tint, 1 - GroundBlend)`), and the pixel
///      stage adds `pow(max(dot(-ViewDir, SunDir), 0), 4) * Translucency`, which is the standard
///      cheap back-scatter approximation: a low sun BEHIND the meadow makes the tips glow.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces`. It names no `Terrain` /
///       `Water` / `Atmosphere` / `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF`
///       / `SurfaceCache` / `Projects/*` symbol -- the height map, the density mask and the optional
///       ground colour are bare `FRHITextureHandle`s supplied by the caller. `Foliage.dll` therefore
///       imports nothing but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process
///       with no device at all.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many density layers one meadow may stack (`3`: near / mid / far rings).
///
/// Three is the number that keeps the per-frame push-constant block one cache line per layer and the
/// generator's dispatch count at three, while still giving a 0..15 m / 15..45 m / 45..110 m ladder that
/// reads as continuous from a 1.7 m eye height.
inline constexpr std::uint32_t KFoliageMaxLayers = 3;

/// @brief How many dynamic interactors one frame may push into the bend field (`32`, the plan's number).
inline constexpr std::uint32_t KFoliageMaxInteractors = 32;

/// @brief The interaction field's edge length in texels (`128`, the plan's number).
inline constexpr std::uint32_t KFoliageInteractionResolution = 128;

/// @brief Bytes of one GPU blade record (`WorldPos(12) + Yaw/Scale(4) + RootTint(12) + BendFactor(4)`).
inline constexpr std::uint32_t KFoliageBladeGpuBytes = 32;

/// @brief The six frustum planes every cull uses (`left, right, bottom, top, near, far`).
inline constexpr std::uint32_t KFoliageFrustumPlaneCount = 6;

/// @brief Rows of a blade strip minus one: four segments, so `h*h` reads as a real arc, not a hinge.
inline constexpr std::uint32_t KFoliageBladeSegments = 4;

/// @brief Vertices of the static blade strip (`(Segments + 1) * 2`).
inline constexpr std::uint32_t KFoliageBladeVertexCount = (KFoliageBladeSegments + 1u) * 2u;

/// @brief Indices of the static blade strip (`Segments * 6`).
inline constexpr std::uint32_t KFoliageBladeIndexCount = KFoliageBladeSegments * 6u;

/// @brief The world height a packed `Scale` byte pair maps to (`Scale = 0 .. KFoliageMaxBladeScale`).
inline constexpr float KFoliageMaxBladeScale = 4.0f;

/// @brief Hard ceiling on `MaxVisibleBlades` (`1 << 20` = a million blades = 32 MiB of records).
inline constexpr std::uint32_t KFoliageMaxBladeCapacity = 1u << 20;

/// @brief Bytes of the indirect argument buffer (`FRHIDrawIndexedIndirectCommand` + slack).
inline constexpr std::uint32_t KFoliageIndirectArgsBytes = 64;

/// @brief Rejection reasons a placement can report (the Sandbox grades each one by name).
enum class EFoliageReject : std::uint8_t
{
	None = 0,
	SteepSlope,   ///< `1 - Normal.y > SlopeThreshold`: a cliff face grows no grass.
	Underwater,   ///< `Height < WaterLevel + WaterClearance`: a lake bed grows no grass.
	DensityMask,  ///< the external density / ecology mask said no at this cell.
	OutsideRing,  ///< the cell is outside the layer's `[InnerRadius, OuterRadius]` annulus.
	DistanceFade, ///< the deterministic fade-out hash rejected this cell.
	Frustum,      ///< the blade's bounding sphere is outside one of the six planes.

	/// @brief The cell is outside the caller's terrain rectangle `[-WorldSizeX/2, +WorldSizeX/2] x
	///        [-WorldSizeZ/2, +WorldSizeZ/2]`.
	///
	/// APPENDED, so every existing value keeps its number. `SampleHeight` CLAMPS an out-of-range query to
	/// the edge texel, which is the right answer for a gameplay probe -- and a disaster for a meadow,
	/// because past the terrain's edge the clamped height is whatever the last row was, so a camera flying
	/// off the map keeps growing grass in mid-air / over a cliff face. This rejection is what confines the
	/// meadow to the ground that actually exists.
	OutsideWorld,
};

/// @brief Human-readable name of a rejection reason (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EFoliageReject Reason) noexcept
{
	switch (Reason)
	{
	case EFoliageReject::None:         return "None";
	case EFoliageReject::SteepSlope:   return "SteepSlope";
	case EFoliageReject::Underwater:   return "Underwater";
	case EFoliageReject::DensityMask:  return "DensityMask";
	case EFoliageReject::OutsideRing:  return "OutsideRing";
	case EFoliageReject::DistanceFade: return "DistanceFade";
	case EFoliageReject::Frustum:      return "Frustum";
	case EFoliageReject::OutsideWorld: return "OutsideWorld";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One density layer: an annulus of cells around the camera at a fixed spacing.
///
/// The spacing ladder is what makes a meadow readable: a 0.25 m cell at the player's feet and a 2 m cell
/// at the horizon both resolve to roughly one blade per pixel, so the GPU spends its invocations where
/// the pixels are instead of on a uniform grid that is 100x too dense at 80 m and 10x too sparse at 2 m.
struct FFoliageLayer
{
	/// @brief Inner edge of the annulus (metres, measured from the camera in the XZ plane).
	float InnerRadius = 0.0f;

	/// @brief Outer edge of the annulus (metres). Cells beyond it are rejected.
	float OuterRadius = 40.0f;

	/// @brief Cell size (metres). One blade per cell at most.
	float Spacing = 0.25f;

	/// @brief Fraction of `OuterRadius` where the deterministic fade-out starts (`0..1`).
	float FadeStartRatio = 0.78f;

	/// @brief Multiplier on the external density mask for this layer (`0` disables the layer).
	float DensityScale = 1.0f;

	/// @brief Per-layer hash seed: two layers at the same cell coordinate must not jitter identically.
	std::uint32_t Seed = 1;
};

/// @brief The three default layers of the plan (`0..15 m @ 0.25`, `15..45 m @ 0.75`, `45..110 m @ 2.0`).
///
/// `sum(CountX * CountZ)` for this plan is ~156 000 cells at a 110 m horizon, i.e. the "million-blade"
/// regime once the density mask and the frustum cull have had their say -- and it is still zero bytes of
/// host-side blade storage.
[[nodiscard]] inline std::array<FFoliageLayer, KFoliageMaxLayers> MakeDefaultFoliageLayers() noexcept
{
	std::array<FFoliageLayer, KFoliageMaxLayers> Layers{};
	Layers[0] = FFoliageLayer{ 0.0f, 15.0f, 0.25f, 0.82f, 1.00f, 0x9E3779B9u };
	Layers[1] = FFoliageLayer{ 15.0f, 45.0f, 0.75f, 0.80f, 0.95f, 0x85EBCA6Bu };
	Layers[2] = FFoliageLayer{ 45.0f, 110.0f, 2.00f, 0.75f, 0.80f, 0xC2B2AE35u };
	return Layers;
}

/// @brief The multi-frequency wind: a travelling gust wave, a flutter octave and a lateral sway.
///
/// `GustFrequency` is in radians per metre along `Direction` (0.35 => an ~18 m wavelength, the "wheat
/// wave rolling over the hill" scale), and `GustSpeed` is in radians per second (1.15 => a crest crosses
/// a 10 m blade field in about nine seconds). The second octave (`0.37x` the phase, amplitude 0.40)
/// exists so the pattern never visibly repeats.
struct FFoliageWind
{
	/// @brief Travel direction in world XZ (normalised on use; a zero vector becomes `+X`).
	FVec2 Direction{ 0.82f, 0.57f };

	/// @brief Amplitude of the large gust wave at `h == 1` (metres of lateral bend).
	float GustAmplitude = 0.30f;

	/// @brief Spatial frequency of the gust wave (radians per metre).
	float GustFrequency = 0.35f;

	/// @brief Temporal frequency of the gust wave (radians per second).
	float GustSpeed = 1.15f;

	/// @brief Amplitude of the small flutter at `h == 1` (metres).
	float SwayAmplitude = 0.055f;

	/// @brief Spatial frequency of the lateral sway (radians per metre).
	float SwayFrequency = 0.90f;

	/// @brief Temporal frequency of the lateral sway (radians per second).
	float SwaySpeed = 3.10f;

	/// @brief How much of the bend is spent DROPPING the tip instead of pushing it (`0..1`).
	float Droop = 0.42f;
};

/// @brief The world-space interaction bend field.
///
/// `WorldSize` is the edge of the square the `Resolution x Resolution` field covers; the field follows the
/// camera but only in WHOLE TEXEL steps, which is why a footprint does not smear as the player walks.
struct FFoliageInteractionConfig
{
	/// @brief Edge length in texels (the plan fixes it at 128; the field is stored as `R16G16_SFloat`).
	std::uint32_t Resolution = KFoliageInteractionResolution;

	/// @brief World edge of the square the field covers (metres). 64 m at 128 texels = 0.5 m per texel.
	float WorldSize = 64.0f;

	/// @brief Elastic recovery rate (`exp(-dt * RecoverySpeed)` per frame).
	float RecoverySpeed = 3.5f;

	/// @brief Multiplier on every interactor's `Strength` before it lands in the field.
	float Strength = 1.0f;

	/// @brief Clamp on the stored bend magnitude (the direction is preserved, only the length is capped).
	float MaxBend = 1.0f;

	/// @brief When false the field is never written (the grass still draws, just without footprints).
	bool bEnabled = true;
};

/// @brief One dynamic interactor: a footstep, a galloping mount, a wind-ball skill.
///
/// 20 bytes of plain value math (`WorldPos(12) + Radius + Strength`), exactly the plan's shape, and mirrored
/// in the frame block as `(x, y, z, Radius)` + `(Strength, 0, 0, 0)` so the shader reads two `vec4`s.
struct FFoliageInteractor
{
	/// @brief World position of the thing pushing the grass.
	FVec3 WorldPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Radius of influence (metres); a zero / negative radius is ignored.
	float Radius = 3.0f;

	/// @brief How hard it pushes (`1` == the field's own clamp, i.e. fully flattened).
	float Strength = 1.0f;
};

static_assert(sizeof(FFoliageInteractor) == 20u,
	"an interactor is the plan's {WorldPos, Radius, Strength} triple with no padding");

/// @brief Everything the meadow, the wind, the field and the two pipelines are configured with.
struct FFoliageConfig
{
	/// @brief The density ladder; only the first `LayerCount` entries are live.
	std::array<FFoliageLayer, KFoliageMaxLayers> Layers = MakeDefaultFoliageLayers();

	/// @brief Live layer count (clamped to `[1, KFoliageMaxLayers]`).
	std::uint32_t LayerCount = KFoliageMaxLayers;

	/// @brief Capacity of the compact blade buffer -- also the ceiling on the plan's total cell count.
	std::uint32_t MaxVisibleBlades = 65536u;

	/// @brief World extent of the caller's height map (metres); must match the texture it supplies.
	float WorldSizeX = 256.0f;
	float WorldSizeZ = 256.0f;

	/// @brief Edge length of the caller's height map (`uHeightmap`'s texels); one texel of it is the step
	///        the slope normal is taken with, on BOTH the GPU and the CPU fallback.
	std::uint32_t HeightmapResolution = 256u;

	/// @brief Blade height at `Scale == 1` (metres).
	float BladeHeight = 0.85f;

	/// @brief Blade width at the root (metres); the tip tapers to `1 - 0.7` of it.
	float BladeWidth = 0.075f;

	/// @brief Multiplier on the total bend (wind + field) before it is applied as `bend * h*h`.
	float BendStrength = 1.0f;

	/// @brief Exponent of the root -> tip colour ramp (`mix(Root, Tip, pow(h, TipSharpness))`).
	float TipSharpness = 1.5f;

	/// @brief Root colour of a blade (`RootTint`; blended towards the ground colour, see below).
	FVec3 RootTint{ 0.135f, 0.235f, 0.085f };

	/// @brief Tip colour of a blade.
	FVec3 TipTint{ 0.470f, 0.735f, 0.255f };

	/// @brief Colour of the transmitted (back-lit) light.
	FVec3 TranslucencyColor{ 0.560f, 0.800f, 0.300f };

	/// @brief Strength of the back-lit term (`0` disables it).
	float TranslucencyStrength = 0.85f;

	/// @brief Exponent of the back-lit lobe (`4` == the standard cheap subsurface falloff).
	float TranslucencyPower = 4.0f;

	/// @brief How much of the sampled GROUND colour reaches the blade root (`0` = pure tint, `1` = pure
	///        ground). This is the "grass is not a sticker" seam.
	float GroundColorBlend = 0.55f;

	/// @brief Tiling of the ground-colour sample (a 1.0 UV sample over `WorldSizeX/Z` == 1).
	float GroundColorUvScale = 1.0f;

	/// @brief `1 - Normal.y` above which a cell grows no grass (0.42 ~ 50 degrees).
	float SlopeThreshold = 0.42f;

	/// @brief World Y below which the ground counts as a lake bed (default: effectively disabled).
	float WaterLevel = -1000.0f;

	/// @brief Metres of clearance above `WaterLevel` a blade needs.
	float WaterClearance = 0.05f;

	/// @brief Global multiplier on the external density mask.
	float DensityScale = 1.0f;

	/// @brief Cell jitter as a fraction of the spacing (`0.45` = the classic blue-noise-ish lattice).
	float Jitter = 0.45f;

	/// @brief Per-cell scale range (multiplied by `BladeHeight`).
	float BladeScaleMin = 0.80f;
	float BladeScaleMax = 1.25f;

	/// @brief The rolling wind.
	FFoliageWind Wind{};

	/// @brief The interaction bend field.
	FFoliageInteractionConfig Interaction{};

	/// @brief Colour format the draw pipeline is built for (must match the consumer's target).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Depth format the draw pipeline is built for (`Reverse-Z`: near == 1.0, far == 0.0).
	ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU-facing value types (frozen layouts: static_assert'ed here AND mirrored in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One compact GPU blade record (`32 B`, std430-safe as TWO `vec4` rows).
///
/// The layout is deliberately expressed as two 16-byte rows rather than a `vec3` + scalars: a `vec3`
/// inside an std430 STRUCT has 16-byte alignment, so a naive `{vec3, uint, vec3, float}` would be 48
/// bytes on the GPU and 32 in C++. `alignas(16)` plus "row 0 = position + packed yaw/scale, row 1 = tint +
/// bend" makes both sides agree field for field, and the shader decodes it as
/// `vec4 A = uBlades[Index * 2u]; vec4 B = uBlades[Index * 2u + 1u];`.
struct alignas(16) FFoliageBladeGpu
{
	/// @brief Root position in world space (the blade grows from here; `Y` is the terrain height).
	FVec3 WorldPos{ 0.0f, 0.0f, 0.0f };

	/// @brief `Yaw` (16 bits, `0..65535` == `0..2pi`) in the HIGH half, `Scale` in the LOW half.
	///
	/// Packing the pair into one 4-byte word is what buys the "32 bytes per blade" budget the plan asks
	/// for: `Scale` only needs `WorldHeight / 4 m` precision (6e-5), and `Yaw` only needs 1/65536 of a
	/// turn (0.0055 degrees), so neither loses anything a pixel could see.
	std::uint32_t PackedYawScale = 0u;

	/// @brief Per-blade colour multiplier (the hash tint), applied on top of `RootTint`.
	float TintR = 1.0f;
	float TintG = 1.0f;
	float TintB = 1.0f;

	/// @brief Per-blade wind phase offset (`0..1`), so a field of blades is not one rigid sheet.
	float BendFactor = 0.0f;
};

static_assert(sizeof(FFoliageBladeGpu) == KFoliageBladeGpuBytes,
	"the GPU blade record is exactly 32 bytes (two std430 vec4 rows)");
static_assert(offsetof(FFoliageBladeGpu, WorldPos) == 0 && offsetof(FFoliageBladeGpu, PackedYawScale) == 12
		&& offsetof(FFoliageBladeGpu, TintR) == 16 && offsetof(FFoliageBladeGpu, BendFactor) == 28,
	"the GLSL decodes uBlades[i * 2] / uBlades[i * 2 + 1] at exactly these offsets");

/// @brief The whole per-frame block (std140-compatible, field for field, with the GLSL mirror).
///
/// Layout: one `mat4` (64) + fourteen `vec4` (224) + `vec4 FrustumPlanes[6]` (96) +
/// `vec4 InteractorPositions[32]` (512) + `vec4 InteractorStrengths[32]` (512) = 1408... see the
/// static_assert: the block is 1392 bytes because the interactor tables are the LAST two groups and the
/// header is 272 bytes.
struct FFoliageGpuFrame
{
	/// @brief The frame's Reverse-Z `ViewProj`.
	FMat4 ViewProj;

	/// @brief `xyz` == eye position, `w` == time in seconds.
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` == unit vector TOWARDS the sun, `w` == sun intensity.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `x` / `y` == the height map's world extent, `z` / `w` == their reciprocals.
	FVec4 WorldParams{ 256.0f, 256.0f, 1.0f / 256.0f, 1.0f / 256.0f };

	/// @brief `x` / `y` == the interaction field's world centre, `z` == its edge, `w` == `1 / Resolution`.
	FVec4 FieldParams{ 0.0f, 0.0f, 64.0f, 1.0f / 128.0f };

	/// @brief `x` / `y` == the whole-texel scroll of this frame, `z` == `dt`, `w` == `RecoverySpeed`.
	FVec4 FieldScroll{ 0.0f, 0.0f, 0.0f, 3.5f };

	/// @brief `x` == blade height, `y` == blade width, `z` == tip exponent, `w` == field strength.
	FVec4 BladeParams{ 0.85f, 0.075f, 1.5f, 1.0f };

	/// @brief `x` == gust amplitude, `y` == gust frequency, `z` == gust speed, `w` == sway amplitude.
	FVec4 WindParams{ 0.30f, 0.35f, 1.15f, 0.055f };

	/// @brief `x` / `y` == wind direction, `z` == sway frequency, `w` == sway speed.
	FVec4 WindDirection{ 0.82f, 0.57f, 0.90f, 3.10f };

	/// @brief `rgb` == the root colour, `w` == translucency strength.
	FVec4 TintRoot{ 0.135f, 0.235f, 0.085f, 0.85f };

	/// @brief `rgb` == the tip colour, `w` == the tip droop.
	FVec4 TintTip{ 0.470f, 0.735f, 0.255f, 0.42f };

	/// @brief `rgb` == the back-lit (transmitted) colour, `w` == reserved.
	FVec4 Translucency{ 0.560f, 0.800f, 0.300f, 0.0f };

	/// @brief `x` == ground-colour blend, `y` == ground UV scale, `z` == translucency power,
	///        `w` == the field's bend clamp.
	FVec4 GroundBlend{ 0.55f, 1.0f, 4.0f, 1.0f };

	/// @brief `x` == live interactor count, `y` == the blade capacity, `z` == slope threshold,
	///        `w` == density scale.
	FVec4 Counts{ 0.0f, 65536.0f, 0.42f, 1.0f };

	/// @brief `x` == water level, `y` == water clearance, `z` == one height-map texel in metres,
	///        `w` == the bend multiplier.
	FVec4 TerrainParams{ -1000.0f, 0.05f, 1.0f, 1.0f };

	/// @brief The six frustum planes (`dot(normal, p) + d >= 0` == inside).
	std::array<FVec4, KFoliageFrustumPlaneCount> FrustumPlanes{};

	/// @brief Per interactor: `xyz` == world position, `w` == radius.
	std::array<FVec4, KFoliageMaxInteractors> InteractorPositions{};

	/// @brief Per interactor: `x` == strength (the rest is padding).
	std::array<FVec4, KFoliageMaxInteractors> InteractorStrengths{};
};

static_assert(sizeof(FFoliageGpuFrame) == 1408,
	"the foliage frame block is mat4 (64) + 14 vec4 (224) + 6 vec4 (96) + 2 * 32 vec4 (1024) = 1408");
static_assert(offsetof(FFoliageGpuFrame, CameraPosition) == 64
		&& offsetof(FFoliageGpuFrame, FrustumPlanes) == 288
		&& offsetof(FFoliageGpuFrame, InteractorPositions) == 384
		&& offsetof(FFoliageGpuFrame, InteractorStrengths) == 896,
	"the GLSL block declares these exact std140 offsets");

/// @brief The 80 B push block `Foliage.Generate` reads (one dispatch per density layer).
///
/// Five std430 rows: `ivec4` + three `vec4` + `ivec4`. The capacity travels in the LAST row so the four
/// numeric rows above it are a single flat record a capture tool can read without decoding a bit field.
struct FFoliageGeneratePush
{
	/// @brief `x` == layer index, `y` / `z` == the grid's cell counts, `w` == the layer's hash seed.
	std::int32_t LayerIndex = 0;
	std::int32_t CountX = 0;
	std::int32_t CountZ = 0;
	std::uint32_t Seed = 0u;

	/// @brief `x` / `y` == the grid centre (the camera's XZ), `z` == the cell size, `w` == the jitter.
	float CenterX = 0.0f;
	float CenterZ = 0.0f;
	float Spacing = 0.25f;
	float Jitter = 0.45f;

	/// @brief `x` / `y` == the annulus, `z` / `w` == the fade-out window (metres).
	float InnerRadius = 0.0f;
	float OuterRadius = 40.0f;
	float FadeStart = 0.0f;
	float FadeEnd = 40.0f;

	/// @brief `x` == this layer's density multiplier, `y` / `z` == the per-cell scale range, `w` reserved.
	float LayerDensity = 1.0f;
	float BladeScaleMin = 0.80f;
	float BladeScaleMax = 1.25f;
	float Reserved0 = 0.0f;

	/// @brief `x` == the blade capacity (the plan guarantees it is never exceeded), the rest reserved.
	std::int32_t MaxBlades = 0;
	std::int32_t Reserved1 = 0;
	std::int32_t Reserved2 = 0;
	std::int32_t Reserved3 = 0;
};

static_assert(sizeof(FFoliageGeneratePush) == 80u, "the generate push block is five std430 vec4 rows");

/// @brief The 64 B push block `Foliage.Interaction` reads.
///
/// Every field is here (rather than in the frame block) because the whole pass is a pure function of
/// these scalars plus the previous field contents: a demo can therefore re-run twenty decay frames without
/// touching a uniform buffer.
struct FFoliageInteractionPush
{
	/// @brief `x` == field edge in texels, `y` == interactor count, `z` == "also reset the draw args".
	std::int32_t Resolution = static_cast<std::int32_t>(KFoliageInteractionResolution);
	std::int32_t InteractorCount = 0;
	std::int32_t ResetArgs = 1;
	std::int32_t Reserved0 = 0;

	/// @brief `x` == seconds since the last step, `y` == the elastic recovery rate,
	///        `z` == the field's world edge, `w` == the magnitude clamp.
	float DeltaSeconds = 0.0f;
	float RecoverySpeed = 3.5f;
	float FieldWorldSize = 64.0f;
	float MaxBend = 1.0f;

	/// @brief `x` / `y` == the snapped field centre, `z` / `w` == the whole-texel scroll.
	float CenterX = 0.0f;
	float CenterZ = 0.0f;
	float TexelOffsetX = 0.0f;
	float TexelOffsetZ = 0.0f;

	/// @brief `x` == the multiplier on every interactor's strength, the rest reserved.
	float Strength = 1.0f;
	float Reserved1 = 0.0f;
	float Reserved2 = 0.0f;
	float Reserved3 = 0.0f;
};

static_assert(sizeof(FFoliageInteractionPush) == 64u, "the interaction push block is four std430 vec4 rows");

/// @brief One resolved layer: the configuration turned into a concrete grid the GPU can dispatch.
struct FFoliageLayerPlan
{
	/// @brief Index of the source layer.
	std::uint32_t Layer = 0;

	/// @brief Grid centre in world XZ (the camera position).
	float CenterX = 0.0f;
	float CenterZ = 0.0f;

	/// @brief Cell size in metres.
	float Spacing = 0.25f;

	/// @brief Cells per axis (a centred square grid).
	std::uint32_t CountX = 0;
	std::uint32_t CountZ = 0;

	/// @brief The annulus this layer keeps.
	float InnerRadius = 0.0f;
	float OuterRadius = 0.0f;

	/// @brief The fade-out window in metres.
	float FadeStart = 0.0f;
	float FadeEnd = 0.0f;

	/// @brief This layer's density multiplier.
	float DensityScale = 1.0f;

	/// @brief This layer's hash seed.
	std::uint32_t Seed = 0;
};

/// @brief Live counters; every field is an observable a regression can assert on.
struct FFoliageStats
{
	/// @brief `RecordFoliagePass` calls that reached the draw.
	std::uint64_t FoliagePasses = 0;

	/// @brief `Foliage.Interaction` dispatches recorded.
	std::uint64_t InteractionPasses = 0;

	/// @brief `Foliage.Generate` dispatches recorded (one per live layer per frame).
	std::uint64_t GeneratePasses = 0;

	/// @brief `DrawIndexedIndirect` calls issued (HighEnd).
	std::uint64_t IndirectDraws = 0;

	/// @brief `DrawIndexed` calls issued by the CPU fallback (Mobile 1.1).
	std::uint64_t CpuDraws = 0;

	/// @brief Blades the CPU fallback placed on the last frame (`0` on the GPU path).
	std::uint32_t CpuGeneratedBlades = 0;

	/// @brief Blades the CPU CROSS-CHECK plan placed when `bCpuPlanCrossCheck` was set.
	std::uint32_t CpuPlannedBlades = 0;

	/// @brief Capacity of the compact blade buffer.
	std::uint32_t MaxVisibleBlades = 0;

	/// @brief `sum(CountX * CountZ)` over the live layers (`Stats::TotalCells <= MaxVisibleBlades`).
	std::uint32_t TotalCells = 0;

	/// @brief Live interactors the last interaction pass consumed.
	std::uint32_t InteractorsApplied = 0;

	/// @brief `true` == the GPU compute generator is the authority; `false` == the CPU fallback is.
	bool bGpuGeneration = false;

	/// @brief `true` == the interaction field is written by a compute pass into the `R16G16_SFloat` RT.
	bool bGpuInteraction = false;

	/// @brief `Initialize` calls that produced a live GPU half.
	std::uint64_t GpuInitializations = 0;
};

/// @brief How many blades the plan can present (`sum` of the layers' cells, bounded by the capacity).
[[nodiscard]] inline std::uint32_t FoliageTotalCells(
	std::span<const FFoliageLayerPlan> Plans) noexcept
{
	std::uint64_t Total = 0;
	for (const FFoliageLayerPlan& Plan : Plans)
	{
		Total += static_cast<std::uint64_t>(Plan.CountX) * static_cast<std::uint64_t>(Plan.CountZ);
	}
	return static_cast<std::uint32_t>((Total > 0xFFFFFFFFull) ? 0xFFFFFFFFull : Total);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Pure CPU reference helpers (the SAME expression tree as the GLSL -- the Sandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `x - floor(x)`: the GLSL `fract`, identical for negative inputs.
[[nodiscard]] inline float FoliageFract(float Value) noexcept
{
	return Value - std::floor(Value);
}

/// @brief A deterministic, `sin`-free 3D -> 3D hash (Dave Hoskins' `hash33`, float only).
///
/// `sin` is deliberately avoided: a GPU's `sin` is a hardware approximation whose last bits differ
/// between vendors, so a hashed placement built on it would not be reproducible across machines. Every
/// operation below is `fract` / `+` / `*`, which IEEE-754 pins exactly on both sides of the DLL boundary.
[[nodiscard]] inline FVec3 FoliageHash3(FVec3 P) noexcept
{
	const float X = FoliageFract(P.X * 0.1031f);
	const float Y = FoliageFract(P.Y * 0.1030f);
	const float Z = FoliageFract(P.Z * 0.0973f);
	const float D = X * (Y + 33.33f) + Y * (Z + 33.33f) + Z * (X + 33.33f);
	const float Hx = X + D;
	const float Hy = Y + D;
	const float Hz = Z + D;
	return FVec3{ FoliageFract((Hx + Hy) * Hz), FoliageFract((Hx + Hz) * Hy),
		FoliageFract((Hy + Hz) * Hx) };
}

/// @brief Packs `(Yaw, Scale)` into the blade record's 4-byte word (see `FFoliageBladeGpu`).
[[nodiscard]] inline std::uint32_t FoliagePackYawScale(float YawRadians, float HeightScale) noexcept
{
	const float Turn = (2.0f * KPi);
	float Yaw01 = FoliageFract(YawRadians / Turn);
	if (!(Yaw01 >= 0.0f) || !(Yaw01 < 1.0f))
	{
		Yaw01 = 0.0f;
	}
	const float Scale01 = (HeightScale > 0.0f)
		? ((HeightScale < KFoliageMaxBladeScale) ? (HeightScale / KFoliageMaxBladeScale) : 1.0f)
		: 0.0f;
	const std::uint32_t YawBits = static_cast<std::uint32_t>(Yaw01 * 65535.0f + 0.5f);
	const std::uint32_t ScaleBits = static_cast<std::uint32_t>(Scale01 * 65535.0f + 0.5f);
	return (YawBits << 16) | (ScaleBits & 0xFFFFu);
}

/// @brief The yaw a packed word carries, in radians (`0 .. 2pi`).
[[nodiscard]] inline float FoliageUnpackYaw(std::uint32_t Packed) noexcept
{
	return (static_cast<float>((Packed >> 16) & 0xFFFFu) / 65535.0f) * (2.0f * KPi);
}

/// @brief The height scale a packed word carries (`0 .. KFoliageMaxBladeScale`).
[[nodiscard]] inline float FoliageUnpackScale(std::uint32_t Packed) noexcept
{
	return (static_cast<float>(Packed & 0xFFFFu) / 65535.0f) * KFoliageMaxBladeScale;
}

/// @brief `1 - Normal.y`: the slope measure the cull compares against `SlopeThreshold`.
[[nodiscard]] inline float FoliageSlopeFromNormal(FVec3 Normal) noexcept
{
	const float LengthSq = Normal.LengthSq();
	if (!(LengthSq > 1.0e-12f))
	{
		return 1.0f; // a degenerate normal is treated as a wall: a NaN must not grow grass
	}
	const float Inv = 1.0f / std::sqrt(LengthSq);
	return 1.0f - (Normal.Y * Inv);
}

/// @brief The travelling gust wave + flutter + lateral sway, scaled by `h * h`.
///
/// The exact arithmetic both sides run (`d` = wind direction, `p` = its perpendicular,
/// `f` = `dot(d, xz) * GustFrequency - Time * GustSpeed`):
/// @code
///   gust  = 0.5 + 0.5*sin(f)
///   oct   = 0.5 + 0.5*sin(f * 0.37 + 1.7)      // the second octave, so the pattern never repeats
///   gust *= 0.60 + 0.40*oct
///   sway  = 0.5 + 0.5*sin(dot(p, xz) * SwayFrequency + Time * SwaySpeed)
///   A     = GustAmplitude*gust + SwayAmplitude*sway
///   bend  = vec2(d.x*A + p.x*0.35*SwayAmplitude*sway, -A*Droop) scaled, and finally multiplied by h*h
/// @endcode
/// The `h * h` multiply is the LAST operation, which is what makes `h == 0` exactly zero and
/// `h == 0.5` exactly a quarter of `h == 1`.
[[nodiscard]] inline FVec3 FoliageWindBendCpu(FVec2 WorldXZ, float HeightFraction, float TimeSeconds,
	FVec2 Direction, float GustAmplitude, float GustFrequency, float GustSpeed, float SwayAmplitude,
	float SwayFrequency, float SwaySpeed, float Droop) noexcept
{
	FVec2 Dir = Direction;
	const float DirectionLengthSq = Dir.X * Dir.X + Dir.Y * Dir.Y;
	if (!(DirectionLengthSq > 1.0e-12f))
	{
		Dir = FVec2{ 1.0f, 0.0f };
	}
	else
	{
		const float Inv = 1.0f / std::sqrt(DirectionLengthSq);
		Dir = FVec2{ Dir.X * Inv, Dir.Y * Inv };
	}
	const FVec2 Perp{ -Dir.Y, Dir.X };

	const float Phase = (Dir.X * WorldXZ.X + Dir.Y * WorldXZ.Y) * GustFrequency - TimeSeconds * GustSpeed;
	float       Gust = 0.5f + 0.5f * std::sin(Phase);
	const float Octave = 0.5f + 0.5f * std::sin(Phase * 0.37f + 1.7f);
	Gust *= 0.60f + 0.40f * Octave;

	const float SwayPhase =
		(Perp.X * WorldXZ.X + Perp.Y * WorldXZ.Y) * SwayFrequency + TimeSeconds * SwaySpeed;
	const float Sway = 0.5f + 0.5f * std::sin(SwayPhase);

	const float Amplitude = GustAmplitude * Gust + SwayAmplitude * Sway;
	const float Lateral = 0.35f * SwayAmplitude * Sway;

	const float H2 = HeightFraction * HeightFraction;
	return FVec3{ (Dir.X * Amplitude + Perp.X * Lateral) * H2, (-Amplitude * Droop) * H2,
		(Dir.Y * Amplitude + Perp.Y * Lateral) * H2 };
}

/// @brief `FoliageWindBendCpu` with the wind taken from a configuration block.
[[nodiscard]] inline FVec3 FoliageWindBendCpu(FVec2 WorldXZ, float HeightFraction, float TimeSeconds,
	const FFoliageWind& Wind) noexcept
{
	return FoliageWindBendCpu(WorldXZ, HeightFraction, TimeSeconds, Wind.Direction, Wind.GustAmplitude,
		Wind.GustFrequency, Wind.GustSpeed, Wind.SwayAmplitude, Wind.SwayFrequency, Wind.SwaySpeed,
		Wind.Droop);
}

/// @brief Sphere vs the six planes: `false` as soon as one plane puts the sphere entirely outside.
[[nodiscard]] inline bool FoliageSphereInFrustum(std::span<const FVec4> Planes, FVec3 Center,
	float Radius) noexcept
{
	if (Planes.size() < KFoliageFrustumPlaneCount)
	{
		return true; // no frustum supplied == cull nothing, rather than cull everything
	}
	for (std::uint32_t Index = 0; Index < KFoliageFrustumPlaneCount; ++Index)
	{
		const FVec4& Plane = Planes[Index];
		const float Distance = Plane.X * Center.X + Plane.Y * Center.Y + Plane.Z * Center.Z + Plane.W;
		if (Distance < -Radius)
		{
			return false;
		}
	}
	return true;
}

/// @brief Extracts the six frustum planes of a `ViewProj` matrix as `(normal.xyz, d)`.
///
/// Inside test: `dot(normal, Point) + d >= 0`. Order: left, right, bottom, top, near, far -- matching the
/// `Reverse-Z` clip volume (`0 <= z_clip <= w`, so the NEAR plane is `z_clip >= 0`).
inline void FoliageExtractFrustumPlanes(const FMat4& ViewProj, std::span<FVec4> OutPlanes) noexcept
{
	if (OutPlanes.size() < KFoliageFrustumPlaneCount)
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

	for (std::uint32_t Index = 0; Index < KFoliageFrustumPlaneCount; ++Index)
	{
		FVec4&      Plane = OutPlanes[Index];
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

/// @brief What the caller's height map / density mask / analytic probe says about one cell.
struct FFoliagePlacementInput
{
	/// @brief Terrain height at the JITTERED cell position (metres).
	float Height = 0.0f;

	/// @brief Terrain normal at the jittered position (normalised on use).
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief External density / ecology mask at the jittered position (`0..1`).
	float Density = 1.0f;
};

/// @brief What `FoliageEvaluateBladePlacementCpu` answers for one grid cell.
struct FFoliageBladeCpu
{
	/// @brief The compact GPU record this cell produces (valid only when `bValid`).
	FFoliageBladeGpu Blade{};

	/// @brief The jittered world position (always filled, even when rejected: diagnostics).
	FVec3 WorldPosition{ 0.0f, 0.0f, 0.0f };

	/// @brief `true` when the cell produced a blade.
	bool bValid = false;

	/// @brief Why it did not, when `bValid == false`.
	EFoliageReject Reject = EFoliageReject::None;
};

/// @brief The integer WORLD lattice cell one grid cell of a layer maps to.
///
/// `X` / `Z` are GLOBAL integers (not the layer-local `0 .. Count-1` thread index), which is the whole
/// anchor: `floor(center / spacing)` changes only when the eye crosses a whole cell, so the world lattice
/// a camera sees is a STABLE set of world points, and a blade's jitter / yaw / scale / tint (which are all
/// hashed from these integers) can never slide or pop as the camera moves.
struct FFoliageWorldCell
{
	std::int32_t X = 0;
	std::int32_t Z = 0;
};

/// @brief The world lattice cell of grid cell `(CellX, CellZ)` of a plan centred on `Center`.
///
/// `CenterCell = floor(Center / Spacing)`, `WorldCell = CenterCell + Cell - Count / 2`. Both the CPU kernel
/// and the `Foliage.Generate` kernel evaluate exactly this (`FoliageWorldCellOf` in `KFoliageGlsl`), so a
/// cell has ONE world identity no matter which side of the DLL boundary computes it.
[[nodiscard]] inline FFoliageWorldCell FoliageWorldCellOf(FVec2 Center, std::uint32_t CellX,
	std::uint32_t CellZ, std::uint32_t CountX, std::uint32_t CountZ, float Spacing) noexcept
{
	const float SafeSpacing = (Spacing > 0.0f) ? Spacing : 0.25f;
	const std::int32_t CenterCellX = static_cast<std::int32_t>(std::floor(Center.X / SafeSpacing));
	const std::int32_t CenterCellZ = static_cast<std::int32_t>(std::floor(Center.Y / SafeSpacing));
	FFoliageWorldCell World{};
	World.X = CenterCellX + static_cast<std::int32_t>(CellX)
		- static_cast<std::int32_t>(((CountX > 0u) ? CountX : 1u) / 2u);
	World.Z = CenterCellZ + static_cast<std::int32_t>(CellZ)
		- static_cast<std::int32_t>(((CountZ > 0u) ? CountZ : 1u) / 2u);
	return World;
}

/// @brief The hash input of a world cell: `(worldX, worldZ, seed & 0xFFFF)`, the SAME triple the GLSL hashes.
///
/// Hashing the WORLD cell (never the local thread index) is what makes every blade's jitter, yaw, scale,
/// tint and density decision a pure function of world position -- i.e. what pins a blade to the ground.
[[nodiscard]] inline FVec3 FoliageCellSeed(FFoliageWorldCell World, std::uint32_t Seed) noexcept
{
	return FVec3{ static_cast<float>(World.X), static_cast<float>(World.Z),
		static_cast<float>(Seed & 0xFFFFu) };
}

/// @brief The WORLD position of one cell's lattice centre: `(WorldCell + 0.5) * Spacing`.
///
/// Both the CPU kernel and `Foliage.Generate` evaluate exactly this, so a cell has ONE world position no
/// matter which side of the DLL boundary computes it. It depends on the camera only through the whole-cell
/// snap of `FoliageWorldCellOf`: a 0.13 m step of the eye moves NO blade unless it crosses a cell edge,
/// and when it does the grid shifts by exactly one whole cell (a blade never slides part of the way).
[[nodiscard]] inline FVec2 FoliageCellCenter(FVec2 Center, std::uint32_t CellX, std::uint32_t CellZ,
	std::uint32_t CountX, std::uint32_t CountZ, float Spacing) noexcept
{
	const float SafeSpacing = (Spacing > 0.0f) ? Spacing : 0.0f;
	const FFoliageWorldCell World = FoliageWorldCellOf(Center, CellX, CellZ, CountX, CountZ, Spacing);
	return FVec2{ (static_cast<float>(World.X) + 0.5f) * SafeSpacing,
		(static_cast<float>(World.Z) + 0.5f) * SafeSpacing };
}

/// @brief `true` when `WorldXZ` is inside the caller's terrain rectangle (`Config.WorldSizeX / Z`).
///
/// The GLSL mirror is `FoliageInsideWorldExtent` in `KFoliageGlsl`. A NON-POSITIVE extent disables the test
/// (a caller that never published a world size keeps the old, unbounded meadow), and the boundary itself is
/// INCLUSIVE, so a blade exactly on the edge still grows.
[[nodiscard]] inline bool FoliageInsideWorldRect(const FFoliageConfig& Config, float WorldX,
	float WorldZ) noexcept
{
	const float HalfX = Config.WorldSizeX * 0.5f;
	const float HalfZ = Config.WorldSizeZ * 0.5f;
	if (!(HalfX > 0.0f) || !(HalfZ > 0.0f))
	{
		return true;
	}
	return (WorldX >= -HalfX) && (WorldX <= HalfX) && (WorldZ >= -HalfZ) && (WorldZ <= HalfZ);
}

/// @brief The shared placement kernel: jitter, ring test, slope / water / density filters, fade, frustum.
///
/// This is the CPU half of `Foliage.Generate`, and it runs the identical arithmetic:
/// @code
///   worldCell = floor(Center / Spacing) + cell - Count / 2      // the camera positions the WINDOW only
///   cellWorld = (worldCell + 0.5) * Spacing                     // ... the blade lives at a WORLD point
///   jitter    = (hash3(worldCell, seed).xy - 0.5) * 2 * Jitter * Spacing
///   reject if  |cellWorld - Center| outside [Inner, Outer]
///   reject if  1 - Normal.y > SlopeThreshold              (a cliff)
///   reject if  Height < WaterLevel + WaterClearance        (a lake bed)
///   reject if  hash3(worldCell + k2, seed + k3).x > Density * DensityScale
///   reject if  hash3(worldCell + k4, seed + k5).y > fade        (the distance fade)
///   reject if  !FoliageSphereInFrustum(root, 0.5 * height * scale)
///   keep:      yaw = hash.z * 2pi, scale = lerp(Min, Max, hash2.y), tint from hash2.z
/// @endcode
/// Every hash above takes the WORLD cell, never the layer-local index, which is exactly why the meadow is
/// anchored: the camera only decides which window of the world lattice is drawn, never where a blade is.
/// @param Config The meadow configuration.
/// @param Plan The resolved layer this cell belongs to.
/// @param CellX / CellZ The cell coordinate inside the layer's square grid.
/// @param Input The height / normal / density the caller sampled AT the jittered position.
/// @param FrustumPlanes The six planes (an empty span culls nothing).
/// @param CameraXZ The camera's world XZ (the ring / fade centre; it is NOT the lattice origin).
[[nodiscard]] inline FFoliageBladeCpu FoliageEvaluateBladePlacementCpu(const FFoliageConfig& Config,
	const FFoliageLayerPlan& Plan, std::uint32_t CellX, std::uint32_t CellZ,
	const FFoliagePlacementInput& Input, std::span<const FVec4> FrustumPlanes, FVec2 CameraXZ) noexcept
{
	FFoliageBladeCpu Out{};
	Out.Reject = EFoliageReject::None;

	const float Spacing = (Plan.Spacing > 0.0f) ? Plan.Spacing : 0.25f;
	const float Jitter = (Config.Jitter > 0.0f) ? ((Config.Jitter < 1.0f) ? Config.Jitter : 1.0f) : 0.0f;

	const FVec2 PlanCenter{ Plan.CenterX, Plan.CenterZ };
	const FFoliageWorldCell World = FoliageWorldCellOf(PlanCenter, CellX, CellZ, Plan.CountX,
		Plan.CountZ, Spacing);
	const FVec3 Cell = FoliageCellSeed(World, Plan.Seed);

	// The un-jittered lattice point of this cell (its centre), then the deterministic jitter.
	const FVec2 Lattice = FoliageCellCenter(PlanCenter, CellX, CellZ, Plan.CountX, Plan.CountZ, Spacing);

	const FVec3 JitterHash = FoliageHash3(Cell);
	const float WorldX = Lattice.X + (JitterHash.X - 0.5f) * 2.0f * Jitter * Spacing;
	const float WorldZ = Lattice.Y + (JitterHash.Y - 0.5f) * 2.0f * Jitter * Spacing;
	Out.WorldPosition = FVec3{ WorldX, Input.Height, WorldZ };

	const float DeltaX = WorldX - CameraXZ.X;
	const float DeltaZ = WorldZ - CameraXZ.Y;
	const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
	if (Distance < Plan.InnerRadius || Distance > Plan.OuterRadius)
	{
		Out.Reject = EFoliageReject::OutsideRing;
		return Out;
	}

	// The terrain rectangle. `SampleHeight` clamps an out-of-range query to the edge texel (the right answer
	// for a gameplay probe, a disaster for a meadow): past the map's edge that clamped height makes the
	// lattice look like continuous ground, so a camera flying beyond `+-WorldSize/2` kept growing grass in
	// mid-air and over the cliff that ends the world. This is the rejection that confines the meadow to the
	// ground that actually exists -- it runs BEFORE the slope test because the clamped height there is
	// meaningless, so reporting a slope would be inventing a reason.
	if (!FoliageInsideWorldRect(Config, WorldX, WorldZ))
	{
		Out.Reject = EFoliageReject::OutsideWorld;
		return Out;
	}

	if (FoliageSlopeFromNormal(Input.Normal) > Config.SlopeThreshold)
	{
		Out.Reject = EFoliageReject::SteepSlope;
		return Out;
	}
	if (Input.Height < Config.WaterLevel + Config.WaterClearance)
	{
		Out.Reject = EFoliageReject::Underwater;
		return Out;
	}

	// The density / ecology mask: a per-cell hash compares against the sampled weight so a mask with a
	// soft edge thins out gradually instead of terminating in a hard line.
	const FVec3 DensityHash = FoliageHash3(FVec3{ Cell.X + 17.3f, Cell.Y - 9.1f, Cell.Z + 71.7f });
	const float Density = (Input.Density > 0.0f) ? ((Input.Density < 1.0f) ? Input.Density : 1.0f) : 0.0f;
	const float DensityWeight = Density * Plan.DensityScale * Config.DensityScale;
	if (DensityHash.X > DensityWeight)
	{
		Out.Reject = EFoliageReject::DensityMask;
		return Out;
	}

	// The distance fade: probability 1 inside `FadeStart`, falling linearly to 0 at `FadeEnd`.
	float Fade = 1.0f;
	const float FadeRange = Plan.FadeEnd - Plan.FadeStart;
	if (FadeRange > 1.0e-4f)
	{
		const float Raw = (Distance - Plan.FadeStart) / FadeRange;
		Fade = 1.0f - ((Raw > 0.0f) ? ((Raw < 1.0f) ? Raw : 1.0f) : 0.0f);
	}
	if (DensityHash.Y > Fade)
	{
		Out.Reject = EFoliageReject::DistanceFade;
		return Out;
	}

	const float ScaleSpan = (Config.BladeScaleMax > Config.BladeScaleMin)
		? (Config.BladeScaleMax - Config.BladeScaleMin)
		: 0.0f;
	const float Scale = Config.BladeScaleMin + ScaleSpan * DensityHash.Z;
	const float Height = Config.BladeHeight * Scale;
	const float Yaw = DensityHash.Y * (2.0f * KPi);

	// The bounding sphere: the root pushed half a blade up, with a radius that covers the bend too.
	const FVec3 Center{ WorldX, Input.Height + Height * 0.5f, WorldZ };
	const float Radius = Height * 0.75f + Config.BladeWidth;
	if (!FoliageSphereInFrustum(FrustumPlanes, Center, Radius))
	{
		Out.Reject = EFoliageReject::Frustum;
		return Out;
	}

	// The hash tint: a +-18 % per-blade colour variation, which is what stops a meadow reading as a
	// single flat green sheet at a distance.
	const float TintSpan = 0.18f;
	const float TintScale = 1.0f + (DensityHash.Z - 0.5f) * 2.0f * TintSpan;

	Out.Blade.WorldPos = FVec3{ WorldX, Input.Height, WorldZ };
	Out.Blade.PackedYawScale = FoliagePackYawScale(Yaw, Scale);
	Out.Blade.TintR = TintScale;
	Out.Blade.TintG = 1.0f + (DensityHash.X - 0.5f) * 2.0f * (TintSpan * 0.75f);
	Out.Blade.TintB = 1.0f - (DensityHash.Z - 0.5f) * 2.0f * (TintSpan * 0.55f);
	Out.Blade.BendFactor = DensityHash.X;
	Out.bValid = true;
	return Out;
}

/// @brief The interaction field's bookkeeping: the resolution, the world edge and the SNAPPED centre.
struct FFoliageInteractionState
{
	/// @brief Edge length in texels.
	std::uint32_t Resolution = KFoliageInteractionResolution;

	/// @brief World edge of the square the field covers (metres).
	float WorldSize = 64.0f;

	/// @brief The SNAPPED centre the current field contents belong to.
	FVec2 Center{ 0.0f, 0.0f };

	/// @brief The integer texel index of the grid's lower corner (`Center` follows from it).
	std::int32_t OriginX = 0;
	std::int32_t OriginZ = 0;
};

/// @brief Snaps a target centre onto the field's whole-texel lattice and returns the state for it.
///
/// Snapping is the whole "scrolls with the world" argument: every texel keeps a fixed world position
/// until the camera has moved a whole texel, so a footprint written at world `p` keeps sitting at `p`
/// across thousands of frames instead of being resampled (and blurred) every frame.
///
/// `OriginX` is the GLOBAL texel index of the square's lower-left corner, and texel `i` covers the world
/// interval `[i * Texel, (i + 1) * Texel)` -- which is why the centre is `(Origin + Resolution / 2) *
/// Texel` and why a re-projection is an integer index difference.
[[nodiscard]] inline FFoliageInteractionState FoliageSnapInteractionState(FVec2 TargetCenter,
	float WorldSize, std::uint32_t Resolution) noexcept
{
	FFoliageInteractionState State{};
	State.Resolution = (Resolution > 0u) ? Resolution : KFoliageInteractionResolution;
	State.WorldSize = (WorldSize > 0.01f) ? WorldSize : 64.0f;

	const float Texel = State.WorldSize / static_cast<float>(State.Resolution);
	const float Half = static_cast<float>(State.Resolution) * 0.5f;
	const float OriginXf = std::floor(TargetCenter.X / Texel - Half);
	const float OriginZf = std::floor(TargetCenter.Y / Texel - Half);
	State.OriginX = static_cast<std::int32_t>(OriginXf);
	State.OriginZ = static_cast<std::int32_t>(OriginZf);
	State.Center = FVec2{ (OriginXf + Half) * Texel, (OriginZf + Half) * Texel };
	return State;
}

/// @brief Zeroes a field (`Resolution * Resolution` `FVec2`s).
inline void FoliageResetInteractionField(std::span<FVec2> Field) noexcept
{
	for (FVec2& Value : Field)
	{
		Value = FVec2{ 0.0f, 0.0f };
	}
}

/// @brief One elastic step of the interaction field, in place, re-projecting it by a whole-texel scroll.
///
/// The exact arithmetic `Foliage.Interaction` runs, per texel:
/// @code
///   prev = Field[(x + offsetX, y + offsetZ)]          // 0 outside the previous square
///   bend = prev * exp(-dt * RecoverySpeed)
///   for each interactor: bend += radialPush(texelWorld, interactor)
///   Field[x, y] = clampLength(bend, MaxBend)
/// @endcode
/// The offset is `newOrigin - previousOrigin` in TEXELS, i.e. exactly the amount the square moved.
/// @return `false` when the spans disagree with the state (nothing is written).
[[nodiscard]] inline bool FoliageStepInteractionFieldCpu(std::span<FVec2> InOutField,
	FFoliageInteractionState& InOutState, FVec2 TargetCenter, float DeltaSeconds,
	const FFoliageInteractionConfig& Config, std::span<const FFoliageInteractor> Interactors) noexcept
{
	const std::uint32_t Resolution =
		(InOutState.Resolution > 0u) ? InOutState.Resolution : KFoliageInteractionResolution;
	if (InOutField.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return false;
	}

	// The previous square, so the texeel scroll can be expressed as an integer re-projection.
	const std::int32_t PreviousOriginX = InOutState.OriginX;
	const std::int32_t PreviousOriginZ = InOutState.OriginZ;
	const FFoliageInteractionState Next = FoliageSnapInteractionState(TargetCenter,
		(InOutState.WorldSize > 0.01f) ? InOutState.WorldSize : Config.WorldSize, Resolution);
	const std::int32_t OffsetX = Next.OriginX - PreviousOriginX;
	const std::int32_t OffsetZ = Next.OriginZ - PreviousOriginZ;

	const float Texel = Next.WorldSize / static_cast<float>(Resolution);
	const float Decay = std::exp(-((DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f)
		* ((Config.RecoverySpeed > 0.0f) ? Config.RecoverySpeed : 0.0f));
	const float MaxBend = (Config.MaxBend > 0.0f) ? Config.MaxBend : 1.0f;
	const float Strength = (Config.Strength > 0.0f) ? Config.Strength : 0.0f;

	const std::size_t Res = static_cast<std::size_t>(Resolution);
	const float       Resf = static_cast<float>(Resolution);

	// The in-place update is a shift: texel `(x, y)` reads `(x + o, y + o)` (a fixed WORLD point sits at a
	// SMALLER local index once the square has moved towards it). Scanning AWAY from the source means the
	// source is only ever read BEFORE the destination that would overwrite it -- which is why this needs no
	// 128 KB scratch buffer and no second pass.
	for (std::uint32_t Row = 0; Row < Resolution; ++Row)
	{
		const std::uint32_t Y = (OffsetZ < 0) ? (Resolution - 1u - Row) : Row;
		for (std::uint32_t Column = 0; Column < Resolution; ++Column)
		{
			const std::uint32_t X = (OffsetX < 0) ? (Resolution - 1u - Column) : Column;

			const std::int32_t SourceX = static_cast<std::int32_t>(X) + OffsetX;
			const std::int32_t SourceZ = static_cast<std::int32_t>(Y) + OffsetZ;
			FVec2 Bend{ 0.0f, 0.0f };
			if (SourceX >= 0 && SourceZ >= 0 && SourceX < static_cast<std::int32_t>(Resolution)
				&& SourceZ < static_cast<std::int32_t>(Resolution))
			{
				const FVec2 Previous = InOutField[static_cast<std::size_t>(SourceZ) * Res
					+ static_cast<std::size_t>(SourceX)];
				Bend = FVec2{ Previous.X * Decay, Previous.Y * Decay };
			}

			// The texel's own world position (the snapped centre plus its lattice offset).
			const float WorldX = Next.Center.X
				+ (static_cast<float>(X) + 0.5f - Resf * 0.5f) * Texel;
			const float WorldZ = Next.Center.Y
				+ (static_cast<float>(Y) + 0.5f - Resf * 0.5f) * Texel;

			for (const FFoliageInteractor& Interactor : Interactors)
			{
				if (!(Interactor.Radius > 1.0e-4f) || !(Interactor.Strength > 0.0f))
				{
					continue;
				}
				const float DeltaX = WorldX - Interactor.WorldPos.X;
				const float DeltaZ = WorldZ - Interactor.WorldPos.Z;
				const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
				if (!(Distance < Interactor.Radius))
				{
					continue;
				}
				// `smoothstep(0, Radius, d)` inverted: 1 at the centre, 0 exactly at the rim.
				const float T = Distance / Interactor.Radius;
				const float Smooth = T * T * (3.0f - 2.0f * T);
				const float Weight = (1.0f - Smooth) * Interactor.Strength;
				const float Inv = (Distance > 1.0e-4f) ? (1.0f / Distance) : 0.0f;
				const float DirX = (Distance > 1.0e-4f) ? (DeltaX * Inv) : 1.0f;
				const float DirZ = (Distance > 1.0e-4f) ? (DeltaZ * Inv) : 0.0f;
				Bend.X += DirX * Weight;
				Bend.Y += DirZ * Weight;
			}

			Bend = FVec2{ Bend.X * Strength, Bend.Y * Strength };
			const float Length = std::sqrt(Bend.X * Bend.X + Bend.Y * Bend.Y);
			if (Length > MaxBend && Length > 1.0e-6f)
			{
				const float Scale = MaxBend / Length;
				Bend = FVec2{ Bend.X * Scale, Bend.Y * Scale };
			}
			InOutField[static_cast<std::size_t>(Y) * Res + static_cast<std::size_t>(X)] = Bend;
		}
	}

	InOutState.Resolution = Resolution;
	InOutState.WorldSize = Next.WorldSize;
	InOutState.Center = Next.Center;
	InOutState.OriginX = Next.OriginX;
	InOutState.OriginZ = Next.OriginZ;
	return true;
}

/// @brief Bilinear sample of the interaction field at a world XZ (the arithmetic the vertex stage runs).
///
/// Outside the square the value is `0`, exactly like the `ClampToBorder`-style behaviour the shader
/// emulates by clamping the uv and zeroing a sample whose uv left `[0, 1]`.
[[nodiscard]] inline FVec2 FoliageSampleBendFieldCpu(std::span<const FVec2> Field,
	const FFoliageInteractionState& State, FVec2 WorldXZ) noexcept
{
	const std::uint32_t Resolution = (State.Resolution > 0u) ? State.Resolution : 1u;
	if (Field.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return FVec2{ 0.0f, 0.0f };
	}
	const float Half = State.WorldSize * 0.5f;
	const float U = ((WorldXZ.X - State.Center.X) + Half) / State.WorldSize;
	const float V = ((WorldXZ.Y - State.Center.Y) + Half) / State.WorldSize;
	if (!(U >= 0.0f) || !(U <= 1.0f) || !(V >= 0.0f) || !(V <= 1.0f))
	{
		return FVec2{ 0.0f, 0.0f };
	}
	const float Res = static_cast<float>(Resolution);
	const float X = U * Res - 0.5f;
	const float Y = V * Res - 0.5f;
	const float X0 = std::floor(X);
	const float Y0 = std::floor(Y);
	const float Fx = X - X0;
	const float Fy = Y - Y0;

	const auto Fetch = [&Field, Resolution](std::int32_t Ix, std::int32_t Iy) noexcept
	{
		const std::int32_t Max = static_cast<std::int32_t>(Resolution) - 1;
		const std::int32_t Cx = (Ix < 0) ? 0 : ((Ix > Max) ? Max : Ix);
		const std::int32_t Cy = (Iy < 0) ? 0 : ((Iy > Max) ? Max : Iy);
		return Field[static_cast<std::size_t>(Cy) * Resolution + static_cast<std::size_t>(Cx)];
	};

	const std::int32_t Ix0 = static_cast<std::int32_t>(X0);
	const std::int32_t Iy0 = static_cast<std::int32_t>(Y0);
	const FVec2 A = Fetch(Ix0, Iy0);
	const FVec2 B = Fetch(Ix0 + 1, Iy0);
	const FVec2 C = Fetch(Ix0, Iy0 + 1);
	const FVec2 D = Fetch(Ix0 + 1, Iy0 + 1);
	const FVec2 Top{ A.X + (B.X - A.X) * Fx, A.Y + (B.Y - A.Y) * Fx };
	const FVec2 Bottom{ C.X + (D.X - C.X) * Fx, C.Y + (D.Y - C.Y) * Fx };
	return FVec2{ Top.X + (Bottom.X - Top.X) * Fy, Top.Y + (Bottom.Y - Top.Y) * Fy };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU pass description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One frame of the meadow: the simulation inputs, the external textures and the draw targets.
///
/// Every external texture is a PLAIN HANDLE: the mechanism knows nothing about who produced the height
/// map, the density mask or the ground colour. The caller owns their states on entry (`ShaderRead`) and
/// their barriers; the meadow only writes its own attachment pair.
struct FFoliageDrawDesc
{
	/// @brief The frame's Reverse-Z `ViewProj` (also the source of the six cull planes).
	FMat4 ViewProj;

	/// @brief Eye position in world space (the density grids are centred on its XZ).
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	/// @brief Unit vector TOWARDS the sun.
	FVec3 SunDirection{ 0.35f, 0.80f, 0.25f };

	/// @brief Sun radiance multiplier of the diffuse / back-lit terms.
	float SunIntensity = 3.0f;

	/// @brief Animation time in seconds (the wind phase).
	float TimeSeconds = 0.0f;

	/// @brief Seconds since the previous interaction step (`exp(-dt * RecoverySpeed)`).
	float DeltaSeconds = 0.0f;

	/// @brief The colour target the meadow is written into.
	FRHITextureHandle ColorTarget{};

	/// @brief The meadow's Reverse-Z depth target.
	FRHITextureHandle DepthTarget{};

	/// @brief Render area of the pass.
	FRHIExtent2D Extent{ 0, 0 };

	/// @brief Colour the target is cleared to (`Reverse-Z` depth is always cleared to `ClearDepth`).
	FRHIClearColor ClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief Reverse-Z clear: `0.0` == the far plane.
	float ClearDepth = 0.0f;

	bool bClearColor = true;
	bool bClearDepth = true;

	/// @brief The caller's height map (`R32_SFloat`, `ShaderRead`): the root height AND the slope normal.
	FRHITextureHandle HeightmapTexture{};

	/// @brief The caller's density / ecology mask (`R8_UNorm`, `ShaderRead`; the red channel is used).
	FRHITextureHandle DensityMaskTexture{};

	/// @brief OPTIONAL external ground colour (`R8G8B8A8_UNorm`: a terrain colour map or an RVT atlas).
	///
	/// Its presence selects the `+Ground` pipeline variant; the blade root mixes towards it, which is the
	/// whole "the grass belongs to this soil" seam.
	FRHITextureHandle GroundColorTexture{};

	/// @brief The dynamic interactors of this frame (at most `KFoliageMaxInteractors` are consumed).
	std::span<const FFoliageInteractor> Interactors{};

	/// @brief Asks the module to ALSO place the meadow on the CPU and publish `Stats::CpuPlannedBlades`.
	///
	/// A GPU-vs-CPU cross-check: the two generators share the hash, the filters and the packing, so the
	/// counts must agree to within a few cells (float bilinear sampling can flip a borderline slope).
	bool bCpuPlanCrossCheck = false;

	/// @brief State the colour target is in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;

	/// @brief State the depth target is in on entry.
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Culls back faces (`false` == both sides: a blade seen from behind must not vanish).
	bool bCullBackFaces = false;
};

/// @brief The caller's CPU copy of the height field, used by the Mobile (Vulkan 1.1) fallback.
///
/// The GPU path never needs it -- the height map arrives as a texture handle. The CPU generator, however,
/// has to SAMPLE the same field, and a `R32_SFloat` texture cannot be read back through
/// `IRHI::ReadbackTexture` (which is deliberately limited to the four RGBA8 formats). Handing the
/// generator the host-side copy it already owns is therefore the only honest way to make the fallback
/// produce the SAME meadow the GPU would have produced.
struct FFoliageCpuTerrainSource
{
	/// @brief `Resolution * Resolution` heights, row-major (Z rows of X texels), in metres.
	std::span<const float> Heightmap{};

	/// @brief `Resolution * Resolution` density samples (`R8`); empty == "fully dense everywhere".
	std::span<const std::uint8_t> DensityMask{};

	/// @brief Edge length of both arrays in texels.
	std::uint32_t Resolution = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The grass-sea mechanism (implemented by the anonymous `Foliage.dll`).
///
/// Everything in the "CPU half" works with NO device: the placement kernel, the wind, the interaction
/// field stepper, the packing and the frustum test are pure value math, so a cook / server / headless
/// process installs the DLL and grades a whole meadow with no `IRHI` at all. The "GPU half" is explicit
/// recording, never a hidden frame hook: the three recorders write into the CALLER's command list.
///
/// @note Threading: the frame block ring and the interaction state are reused across recorded passes, so
///       two meadow passes must not be recorded concurrently (record them from one thread, one pass at a
///       time). Everything else is `const` and safe to call from any thread.
class IFoliageService
{
public:
	virtual ~IFoliageService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Clamps the configuration, resolves the layer plan and, when an RHI + renderer are live,
	///        builds the blade mesh, the field texture, the two compute pipelines and the draw variants.
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FFoliageConfig& Config) = 0;

	/// @brief Installs the host-side copy of the height field the CPU fallback samples (it is COPIED).
	virtual void SetCpuTerrainSource(const FFoliageCpuTerrainSource& Source) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the clamped configuration alive.
	///
	/// Deliberately separate from `Shutdown`: a host may drop the device (or hot-reload the renderer) and
	/// keep planning a meadow / stepping the interaction field.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (mesh, field, pipelines, buffers) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief `true` when `Foliage.Generate` (compute + `DrawIndexedIndirect`) is the authority.
	///
	/// `false` means the CPU deterministic fallback is: the meadow is identical, the draw is one
	/// `DrawIndexed`. On the Vulkan 1.1 / Mobile track this is always `false`, because the RHI documents
	/// `DrawIndexedIndirect` as a no-op stub there.
	[[nodiscard]] virtual bool IsGpuGenerationActive() const noexcept = 0;

	/// @brief The CLAMPED configuration the meadow runs with.
	[[nodiscard]] virtual FFoliageConfig GetConfig() const noexcept = 0;

	/// @brief The resolved layer plan for the LAST recorded frame's camera (empty before any frame).
	[[nodiscard]] virtual std::span<const FFoliageLayerPlan> GetLayerPlan() const noexcept = 0;

	/// @brief `sum(CountX * CountZ)` of the live plan (`<= MaxVisibleBlades` by construction).
	[[nodiscard]] virtual std::uint32_t GetTotalCells() const noexcept = 0;

	/// @brief The live interactors (the span the next interaction pass will consume).
	[[nodiscard]] virtual std::span<const FFoliageInteractor> GetInteractors() const noexcept = 0;

	/// @brief Replaces the interactor set (`KFoliageMaxInteractors` entries are kept at most).
	virtual void SetInteractors(std::span<const FFoliageInteractor> Interactors) = 0;

	/// @brief The snapped centre of the current interaction field.
	[[nodiscard]] virtual FVec2 GetInteractionCenter() const noexcept = 0;

	/// @brief Fills the std140 frame block a consumer (or its own recorder) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(const FFoliageDrawDesc& Desc,
		FFoliageGpuFrame& OutFrame) = 0;

	/// @brief Plans `Desc.CameraPos`'s layers WITHOUT recording anything (a pure CPU query).
	[[nodiscard]] virtual std::uint32_t PlanLayers(FVec3 CameraPos,
		std::span<FFoliageLayerPlan> OutPlans) const = 0;

	/// @brief Places the whole meadow on the CPU into `Out` and returns the blade count.
	///
	/// This is the fallback the Mobile track draws AND the oracle the GPU path is cross-checked against:
	/// it uses `FoliageEvaluateBladePlacementCpu` cell for cell, so the only difference to
	/// `Foliage.Generate` is where the arithmetic runs.
	[[nodiscard]] virtual std::uint32_t PlaceBladesCpu(const FFoliageDrawDesc& Desc,
		std::span<FFoliageBladeGpu> Out) const = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Records `Foliage.Interaction`: the elastic decay, the radial pushes, the whole-texel
	///        re-projection and (on the GPU path) the indirect-argument reset.
	///
	/// Must be the frame's FIRST meadow dispatch; the reset lives here precisely so it can never race the
	/// atomic append that `RecordFoliagePass` performs afterwards.
	[[nodiscard]] virtual bool RecordInteractionPass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief Records `Foliage.Generate` (one dispatch per live layer) OR the CPU fallback's upload.
	[[nodiscard]] virtual bool RecordGeneratePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief Records the ONE draw (indirect on HighEnd, indexed on Mobile) into `Desc`'s targets.
	///
	/// When the interaction pass has not been recorded for this frame, it is recorded FIRST by this call,
	/// so a host that only ever calls `RecordFoliagePass` still gets a correctly reset accumulator.
	[[nodiscard]] virtual bool RecordFoliagePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) = 0;

	/// @brief The interaction field texture (`R16G16_SFloat`, `Storage | Sampled`, left in
	///        `StorageWrite` after an interaction pass and in `ShaderRead` after a draw).
	[[nodiscard]] virtual FRHITextureHandle GetInteractionTexture() const noexcept = 0;

	/// @brief The compact blade buffer (`Storage`; read by the vertex stage at Set 0 binding 12).
	[[nodiscard]] virtual FRHIBufferHandle GetBladeBuffer() const noexcept = 0;

	/// @brief The indirect argument buffer (`Storage | Indirect`; one `DrawIndexedIndirectCommand`).
	[[nodiscard]] virtual FRHIBufferHandle GetIndirectArgsBuffer() const noexcept = 0;

	[[nodiscard]] virtual FFoliageStats GetStats() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Foliage.dll` is not installed).
[[nodiscard]] inline IFoliageService* GetFoliage() noexcept
{
	return GetService<IFoliageService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet (`KFoliageGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The meadow model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing. The snippet declares the Set 0
/// uniform block itself (`binding = 0`, see `FFoliageGpuFrame`). The two resources it does NOT own --
/// the external height map / density mask / ground colour and the interaction field -- are declared by the
/// stage at bindings 4 upward, the same slots `BindSampledTexture` fills.
///
/// It provides:
///   - `FoliageBladeRecord` / `FoliageUnpackYaw` / `FoliageUnpackScale` (the 32 B record decode);
///   - `FoliageHash3` / `FoliageFract` (the placement hash);
///   - `FoliageTerrainHeight` / `FoliageTerrainNormal` (the height map + central differences);
///   - `FoliageWindBend` (the travelling gust + flutter + sway, scaled by `h*h`);
///   - `FoliageSampleBendField` (the bilinear interaction-field tap);
///   - `FoliageSphereVisible` (the six-plane test the generator runs).
inline constexpr const char* KFoliageGlsl = R"GLSL(// Maho Foliage: GPU grass-sea model (from <Foliage/IFoliage.h>)
// The uniform block mirrors `Maho::FFoliageGpuFrame` field for field (std140, 1392 bytes).
const uint  KFoliageMaxInteractorsGLSL = 32u;
const float KFoliagePiGLSL             = 3.14159265358979323846;
const float KFoliageMaxBladeScaleGLSL  = 4.0;

layout(set = 0, binding = 0) uniform FoliageFrame
{
  mat4 uViewProj;
  vec4 uCameraPosition;    // xyz = eye, w = time
  vec4 uSunDirection;      // xyz = towards the sun, w = intensity
  vec4 uWorldParams;       // x,y = height map extent, z,w = 1 / extent
  vec4 uFieldParams;       // x,y = field centre, z = field edge, w = 1 / resolution
  vec4 uFieldScroll;       // x,y = whole-texel scroll, z = dt, w = recovery speed
  vec4 uBladeParams;       // x = height, y = width, z = tip exponent, w = field strength
  vec4 uWindParams;        // x = gust amplitude, y = gust frequency, z = gust speed, w = sway amplitude
  vec4 uWindDirection;     // x,y = direction, z = sway frequency, w = sway speed
  vec4 uTintRoot;          // rgb = root colour, w = translucency strength
  vec4 uTintTip;           // rgb = tip colour, w = droop
  vec4 uTranslucency;      // rgb = the back-lit colour, w = reserved
  vec4 uGroundBlend;       // x = ground blend, y = ground uv scale, z = translucency power, w = bend clamp
  vec4 uCounts;            // x = interactor count, y = blade capacity, z = slope threshold, w = density
  vec4 uTerrainParams;     // x = water level, y = water clearance, z = texel metres, w = bend multiplier
  vec4 uFrustumPlanes[6];  // xyz = normal, w = d  (inside: dot(n, p) + d >= 0)
  vec4 uInteractorPositions[32];  // xyz = world position, w = radius
  vec4 uInteractorStrengths[32];  // x = strength
} uFoliage;

float FoliageFract(float Value)
{
  return Value - floor(Value);
}

// Dave Hoskins' `hash33`: pure fract / add / multiply, so the CPU mirror in <Foliage/IFoliage.h> agrees
// bit for bit (a `sin`-based hash would differ in the last bits between vendors).
vec3 FoliageHash3(vec3 P)
{
  float X = FoliageFract(P.x * 0.1031);
  float Y = FoliageFract(P.y * 0.1030);
  float Z = FoliageFract(P.z * 0.0973);
  float D = X * (Y + 33.33) + Y * (Z + 33.33) + Z * (X + 33.33);
  float Hx = X + D;
  float Hy = Y + D;
  float Hz = Z + D;
  return vec3(FoliageFract((Hx + Hy) * Hz), FoliageFract((Hx + Hz) * Hy),
    FoliageFract((Hy + Hz) * Hx));
}

// The integer WORLD lattice cell of one layer cell -- the CPU mirror is `FoliageWorldCellOf`.
//
// `floor(center / spacing)` only changes when the eye crosses a whole cell, so the world lattice a camera
// sees is a STABLE set of world points: a blade's jitter / yaw / scale / tint / density decision is hashed
// from these integers, so it can never slide or pop as the camera moves. Hashing the layer-LOCAL cell
// index instead would make the whole meadow translate rigidly with the eye -- the exact bug this fixes.
ivec2 FoliageWorldCellOf(vec2 CenterXZ, ivec2 Cell, ivec2 Count, float Spacing)
{
  float SafeSpacing = max(Spacing, 1.0e-3);
  ivec2 CenterCell  = ivec2(floor(CenterXZ / SafeSpacing));
  return CenterCell + Cell - (Count / 2);
}

// The world position of a world cell's lattice centre (`(worldCell + 0.5) * spacing`), the CPU mirror of
// `FoliageCellCenter`.
vec2 FoliageCellLattice(ivec2 WorldCell, float Spacing)
{
  return (vec2(WorldCell) + vec2(0.5)) * max(Spacing, 1.0e-3);
}

// The 32 B blade record, decoded from its EIGHT uint words.
//
// The buffer is shared by two shaders -- the generate kernel writes it, the vertex stage reads it -- and it
// is declared as integers rather than `vec4` rows on purpose: with a `vec4` declaration the packed
// yaw/scale word would travel as a float bit pattern, and a driver is free to canonicalise a signalling
// NaN on the way through a float register. Integers are never canonicalised, so the packing survives every
// vendor, and `uintBitsToFloat` is exact for the three real floats in the record.
struct FoliageBlade
{
  vec3  WorldPos;      // root position (world)
  float Yaw;           // radians
  float Scale;         // height multiplier
  vec3  Tint;          // per-blade colour multiplier
  float BendFactor;    // per-blade phase
};

uint FoliagePackYawScale(float Yaw, float Scale)
{
  float Yaw01 = FoliageFract(Yaw / (2.0 * KFoliagePiGLSL));
  Yaw01 = clamp(Yaw01, 0.0, 0.99999);
  float Scale01 = clamp(Scale / KFoliageMaxBladeScaleGLSL, 0.0, 1.0);
  uint YawBits   = uint(Yaw01 * 65535.0 + 0.5);
  uint ScaleBits = uint(Scale01 * 65535.0 + 0.5);
  return (YawBits << 16u) | (ScaleBits & 0xFFFFu);
}

float FoliageUnpackYaw(uint Packed)
{
  return (float((Packed >> 16u) & 0xFFFFu) / 65535.0) * (2.0 * KFoliagePiGLSL);
}

float FoliageUnpackScale(uint Packed)
{
  return (float(Packed & 0xFFFFu) / 65535.0) * KFoliageMaxBladeScaleGLSL;
}

FoliageBlade FoliageDecodeBlade(uint W0, uint W1, uint W2, uint W3, uint W4, uint W5, uint W6, uint W7)
{
  FoliageBlade Blade;
  Blade.WorldPos   = vec3(uintBitsToFloat(W0), uintBitsToFloat(W1), uintBitsToFloat(W2));
  Blade.Yaw        = FoliageUnpackYaw(W3);
  Blade.Scale      = FoliageUnpackScale(W3);
  Blade.Tint       = vec3(uintBitsToFloat(W4), uintBitsToFloat(W5), uintBitsToFloat(W6));
  Blade.BendFactor = uintBitsToFloat(W7);
  return Blade;
}

// `Uv = worldXZ / extent + 0.5`, the mapping the caller's height map was built with.
vec2 FoliageWorldToUv(vec2 WorldXZ)
{
  return vec2(WorldXZ.x * uFoliage.uWorldParams.z, WorldXZ.y * uFoliage.uWorldParams.w) + vec2(0.5);
}

// `true` when `WorldXZ` is inside the caller's terrain rectangle -- the CPU mirror is
// `FoliageInsideWorldRect`. `uWorldParams.xy` IS that rectangle's extent (the height map's world size), and
// a NON-POSITIVE one disables the test; the boundary itself is inclusive.
//
// Why it exists: the height sample below CLAMPS to the edge texel, so past the terrain's edge the kernel
// still gets a plausible "ground" height and happily grows blades in mid-air / over the cliff that ends the
// world. Rejecting here is what stops a meadow from spilling past the ground.
bool FoliageInsideWorldExtent(vec2 WorldXZ)
{
  vec2 HalfExtent = uFoliage.uWorldParams.xy * 0.5;
  if (HalfExtent.x <= 0.0 || HalfExtent.y <= 0.0)
  {
    return true;
  }
  return abs(WorldXZ.x) <= HalfExtent.x && abs(WorldXZ.y) <= HalfExtent.y;
}

float FoliageTerrainHeight(sampler2D Heightmap, vec2 WorldXZ)
{
  return texture(Heightmap, FoliageWorldToUv(WorldXZ)).r;
}

// The central-difference normal around the blade's XZ, so the slope measure is scale-free: sampling the
// four neighbours one height-map texel away and dividing by the world step is the same estimate the
// caller's own terrain shader makes.
vec3 FoliageTerrainNormal(sampler2D Heightmap, vec2 WorldXZ)
{
  float Step = max(uFoliage.uTerrainParams.z, 1.0e-4);
  float Left   = FoliageTerrainHeight(Heightmap, WorldXZ - vec2(Step, 0.0));
  float Right  = FoliageTerrainHeight(Heightmap, WorldXZ + vec2(Step, 0.0));
  float Down   = FoliageTerrainHeight(Heightmap, WorldXZ - vec2(0.0, Step));
  float Up     = FoliageTerrainHeight(Heightmap, WorldXZ + vec2(0.0, Step));
  return normalize(vec3(Left - Right, 2.0 * Step, Down - Up));
}

// The travelling gust wave + the flutter octave + the lateral sway, finally multiplied by h*h so the
// root is pinned to the ground. Identical to `FoliageWindBendCpu`.
vec3 FoliageWindBend(vec2 WorldXZ, float HeightFraction, float Time)
{
  vec2 Dir = uFoliage.uWindDirection.xy;
  float DirLengthSq = dot(Dir, Dir);
  Dir = (DirLengthSq > 1.0e-12) ? (Dir / sqrt(DirLengthSq)) : vec2(1.0, 0.0);
  vec2 Perp = vec2(-Dir.y, Dir.x);

  float Phase = dot(Dir, WorldXZ) * uFoliage.uWindParams.y - Time * uFoliage.uWindParams.z;
  float Gust  = 0.5 + 0.5 * sin(Phase);
  float Oct   = 0.5 + 0.5 * sin(Phase * 0.37 + 1.7);
  Gust *= 0.60 + 0.40 * Oct;

  float SwayPhase = dot(Perp, WorldXZ) * uFoliage.uWindDirection.z + Time * uFoliage.uWindDirection.w;
  float Sway      = 0.5 + 0.5 * sin(SwayPhase);

  float Amplitude = uFoliage.uWindParams.x * Gust + uFoliage.uWindParams.w * Sway;
  float Lateral   = 0.35 * uFoliage.uWindParams.w * Sway;

  float H2 = HeightFraction * HeightFraction;
  return vec3((Dir.x * Amplitude + Perp.x * Lateral) * H2, (-Amplitude * uFoliage.uTintTip.w) * H2,
    (Dir.y * Amplitude + Perp.y * Lateral) * H2);
}

// The bilinear interaction-field tap. Outside the square the field is zero (a footprint must not leak
// past the edge of the world square it belongs to).
vec2 FoliageSampleBendField(sampler2D Field, vec2 WorldXZ)
{
  vec2 Half = vec2(uFoliage.uFieldParams.z * 0.5);
  vec2 Uv   = (WorldXZ - uFoliage.uFieldParams.xy + Half) / max(uFoliage.uFieldParams.z, 1.0e-3);
  if (Uv.x < 0.0 || Uv.x > 1.0 || Uv.y < 0.0 || Uv.y > 1.0)
  {
    return vec2(0.0);
  }
  return texture(Field, Uv).rg;
}

bool FoliageSphereVisible(vec3 Center, float Radius)
{
  for (uint Index = 0u; Index < 6u; ++Index)
  {
    vec4 Plane = uFoliage.uFrustumPlanes[Index];
    if (dot(Plane.xyz, Center) + Plane.w < -Radius)
    {
      return false;
    }
  }
  return true;
}
)GLSL";

/// @brief `#version 450` + `KFoliageGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a foliage-consuming stage: the CPU reference and every shader share
/// the snippet by text, so a placement test and a rendered blade can never disagree about the wind, the
/// hash or the field.
/// @param ExtraDefines Optional `#define` block inserted between the version line and the snippet (the
///        plugin uses it to build the `+Ground` shading variant from ONE source).
[[nodiscard]] inline std::string BuildFoliageGlsl(std::string_view Body,
	std::string_view ExtraDefines = {}) noexcept
{
	std::string Source;
	Source.reserve(std::strlen(KFoliageGlsl) + Body.size() + ExtraDefines.size() + 32u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KFoliageGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
