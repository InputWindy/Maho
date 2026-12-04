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
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces`. It names no `Terrain` /
///       `Foliage` / `Atmosphere` / `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` /
///       `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol -- every external texture (scene colour,
///       Reverse-Z depth, optional shoreline SDF, optional sky `TextureCube`) is a bare
///       `FRHITextureHandle` supplied by the caller. `Water.dll` therefore imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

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
inline constexpr std::uint32_t KWaterWaveRowBytes = 32;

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

static_assert(sizeof(FWaterGpuFrame) == 544,
	"the water frame block is 2 mat4 (128) + 10 vec4 (160) + 2 * 8 vec4 (256) = 544 bytes");
static_assert(offsetof(FWaterGpuFrame, CameraPosition) == 128 && offsetof(FWaterGpuFrame, Extent) == 272
		&& offsetof(FWaterGpuFrame, Waves) == 288 && offsetof(FWaterGpuFrame, WavePhase) == 416,
	"the GLSL block declares these exact std140 offsets");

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

static_assert(sizeof(FWaterPassPush) == 16u, "the water push block is one std430 vec4 row");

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
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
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
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Water.dll` is not installed).
[[nodiscard]] inline IWaterService* GetWater() noexcept
{
	return GetService<IWaterService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet (`KWaterGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The water model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing. The snippet declares the Set 0
/// uniform block itself (`binding = 0`, see `FWaterGpuFrame`). The per-stage resources it does NOT own --
/// `uSceneColor` / `uSceneDepth` / the optional `uShoreSdf` / the optional `uSkyCube` -- are declared by
/// the stage at bindings 4 upward, the same slots `BindSampledTexture` fills.
///
/// It provides:
///   - `WaterReconstructWorldPosition` (the Reverse-Z inverse projection);
///   - `WaterGerstnerSum` / `WaterGerstnerNormal` (the multi-train surface);
///   - `WaterFlowWeights` / `WaterDetailNormal` (the Vlachos dual-phase flowmap);
///   - `WaterBeerLambertRGB` / `WaterApplyAbsorption`;
///   - `WaterSchlickFresnel` / `WaterGgxDistribution` / `WaterGgxGeometry`;
///   - `WaterHash2` / `WaterCausticLayer` / `WaterVoronoiCaustics`.
inline constexpr const char* KWaterGlsl = R"GLSL(// Maho Water: Gerstner + Vlachos flow + Beer-Lambert optics (from <Water/IWater.h>)
// The uniform block mirrors `Maho::FWaterGpuFrame` field for field (std140, 544 bytes).
const uint  KWaterMaxWavesGLSL = 8u;
const float KWaterPiGLSL       = 3.14159265359;

layout(set = 0, binding = 0) uniform WaterFrame
{
  mat4 uViewProj;
  mat4 uInvViewProj;
  vec4 uCameraPosition;   // xyz = eye, w = time (seconds)
  vec4 uSunDirection;     // xyz = towards the sun, w = intensity
  vec4 uSurfaceParams;    // x = level Y, y = wave count, z = total steepness, w = mesh world size
  vec4 uAbsorption;       // rgb = absorption per metre, w = depth clamp
  vec4 uOptics;           // x = F0, y = roughness, z = refraction strength, w = foam depth
  vec4 uFoam;             // x = intensity, y = noise scale, z = SDF foam range, w = SDF extent
  vec4 uCaustics;         // x = strength, y = scale, z = time, w = depth falloff
  vec4 uFlow;             // x = speed, y = scale, z = phase 0, w = phase 1
  vec4 uScatter;          // rgb = deep in-scatter, w = flow normal strength
  vec4 uExtent;           // x,y = extent, z,w = 1 / extent
  vec4 uWaves[8];         // dir.xy, steepness, wavenumber
  vec4 uWavePhase[8];     // omega, amplitude, wavelength, speed
} uWater;

// The Reverse-Z contract in one line: `depth` is the STORED value (1.0 near, 0.0 far), so multiplying the
// inverse projection by it is the whole reconstruction -- no near / far constants, no log trick.
vec3 WaterReconstructWorldPosition(vec2 Uv, float DepthValue)
{
  vec4 Clip  = vec4(Uv * 2.0 - 1.0, DepthValue, 1.0);
  vec4 World = uWater.uInvViewProj * Clip;
  return (abs(World.w) > 1.0e-6) ? (World.xyz / World.w) : vec3(0.0);
}

vec3 WaterGerstnerNormal(vec3 Tangent, vec3 Bitangent)
{
  return normalize(cross(Bitangent, Tangent));
}

// The multi-train Gerstner sum, expression-for-expression identical to `EvaluateGerstnerCpu`.
void WaterGerstnerSum(vec2 WorldXZ, float Time, out vec3 OutDisplacement, out vec3 OutTangent,
  out vec3 OutBitangent, out float OutJacobian)
{
  vec3  Displacement = vec3(0.0);
  vec3  Tangent      = vec3(1.0, 0.0, 0.0);
  vec3  Bitangent    = vec3(0.0, 0.0, 1.0);
  uint  Count        = uint(clamp(uWater.uSurfaceParams.y, 0.0, float(KWaterMaxWavesGLSL)));
  for (uint Index = 0u; Index < Count; ++Index)
  {
    vec2  Dir        = uWater.uWaves[Index].xy;
    float Steepness  = uWater.uWaves[Index].z;
    float WaveNumber = uWater.uWaves[Index].w;
    float Omega      = uWater.uWavePhase[Index].x;
    float Amplitude  = uWater.uWavePhase[Index].y;
    if (Steepness <= 0.0)
    {
      continue;
    }
    float Phase = WaveNumber * dot(Dir, WorldXZ) - Omega * Time;
    float C     = cos(Phase);
    float S     = sin(Phase);

    Displacement.x += Amplitude * Dir.x * C;
    Displacement.z += Amplitude * Dir.y * C;
    Displacement.y += Amplitude * S;

    Tangent.x   += -Steepness * Dir.x * Dir.x * S;
    Tangent.y   +=  Steepness * Dir.x * C;
    Tangent.z   += -Steepness * Dir.x * Dir.y * S;

    Bitangent.x += -Steepness * Dir.x * Dir.y * S;
    Bitangent.y +=  Steepness * Dir.y * C;
    Bitangent.z += -Steepness * Dir.y * Dir.y * S;
  }

  OutDisplacement = Displacement;
  OutTangent      = Tangent;
  OutBitangent    = Bitangent;
  OutJacobian     = Tangent.x * Bitangent.z - Bitangent.x * Tangent.z;
}

// Vlachos 2010: the triangle weight of the SECOND layer. The layer about to wrap is the one whose weight
// has already reached zero, so the streaming detail never pops back to its start. `OutWeight1` IS the
// blend factor (`OutWeight0 == 1 - OutWeight1`), which is why the CPU mirror calls it `Blend`.
void WaterFlowWeights(out float OutWeight0, out float OutWeight1)
{
  float Blend = clamp(abs(2.0 * uWater.uFlow.z - 1.0), 0.0, 1.0);
  OutWeight1 = Blend;
  OutWeight0 = 1.0 - Blend;
}

// The analytic gradient of a three-octave directional wavelet field; the flowmap samples it twice.
vec2 WaterDetailGradient(vec2 P)
{
  vec2  Gradient = vec2(0.0);
  vec2  DirA = vec2(0.83, 0.31);
  vec2  DirB = vec2(-0.42, 0.91);
  vec2  DirC = vec2(0.66, -0.75);
  float PhaseA = dot(P, DirA) * 6.2832 + 1.7;
  float PhaseB = dot(P, DirB) * 12.566 + 4.1;
  float PhaseC = dot(P, DirC) * 25.133 + 0.6;
  Gradient += DirA * (6.2832 * 0.0300) * cos(PhaseA);
  Gradient += DirB * (12.566 * 0.0160) * cos(PhaseB);
  Gradient += DirC * (25.133 * 0.0075) * cos(PhaseC);
  return Gradient;
}

// The dual-phase flowmap detail normal: two copies of the same field, offset by their own phase and
// cross-faded by the Vlachos weights.
vec3 WaterDetailNormal(vec2 WorldXZ)
{
  float Weight0;
  float Weight1;
  WaterFlowWeights(Weight0, Weight1);
  float Scale = max(uWater.uFlow.y, 0.01);
  vec2  FlowA = vec2(0.75, 0.35) * uWater.uFlow.z;
  vec2  FlowB = vec2(-0.62, 0.55) * uWater.uFlow.w;
  vec2  GradientA = WaterDetailGradient(WorldXZ * Scale + FlowA);
  vec2  GradientB = WaterDetailGradient(WorldXZ * Scale * 1.37 + FlowB);
  // The Vlachos cross-fade itself: `w0 + w1 == 1`, so the detail never darkens or brightens as it streams.
  vec2  Gradient  = GradientA * Weight0 + GradientB * Weight1;
  return normalize(vec3(-Gradient.x, 1.0, -Gradient.y));
}

float WaterBeerLambert(float Absorption, float Depth)
{
  return exp(-max(Absorption, 0.0) * max(Depth, 0.0));
}

vec3 WaterBeerLambertRGB(vec3 Absorption, float Depth)
{
  return exp(-max(Absorption, vec3(0.0)) * max(Depth, 0.0));
}

vec3 WaterApplyAbsorption(vec3 Bottom, vec3 Scatter, vec3 Absorption, float Depth)
{
  vec3 T = WaterBeerLambertRGB(Absorption, Depth);
  return Bottom * T + Scatter * (1.0 - T);
}

float WaterSchlickFresnel(float CosTheta, float F0)
{
  float SafeF0  = clamp(F0, 0.0, 1.0);
  float Cos     = clamp(CosTheta, 0.0, 1.0);
  float OneMinus = 1.0 - Cos;
  float Squared  = OneMinus * OneMinus;
  return SafeF0 + (1.0 - SafeF0) * Squared * Squared * OneMinus;
}

float WaterGgxDistribution(float NdotH, float Roughness)
{
  float Alpha   = clamp(Roughness, 0.01, 1.0);
  Alpha         = Alpha * Alpha;
  float AlphaSq = Alpha * Alpha;
  float Cos     = clamp(NdotH, 0.0, 1.0);
  float D       = Cos * Cos * (AlphaSq - 1.0) + 1.0;
  return AlphaSq / (KWaterPiGLSL * D * D);
}

float WaterGgxGeometry(float NdotV, float NdotL, float Roughness)
{
  float R = clamp(Roughness, 0.01, 1.0);
  float K = (R + 1.0) * (R + 1.0) / 8.0;
  float V = clamp(NdotV, 0.0, 1.0);
  float L = clamp(NdotL, 0.0, 1.0);
  return (V / (V * (1.0 - K) + K)) * (L / (L * (1.0 - K) + K));
}

vec2 WaterHash2(vec2 P)
{
  vec3 P3 = fract(vec3(P.x, P.y, P.x) * vec3(0.1031, 0.1030, 0.0973));
  P3 += dot(P3, vec3(P3.y, P3.z, P3.x) + 33.33);
  return fract(vec2(P3.x + P3.y, P3.x + P3.z) * vec2(P3.z, P3.y));
}

// One Voronoi web layer: 1 exactly on a cell boundary (the caustic filament), 0 deep inside a cell.
float WaterCausticLayer(vec2 P)
{
  vec2  Cell  = floor(P);
  vec2  Local = P - Cell;
  float Nearest = 8.0;
  float Second  = 8.0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      vec2  Neighbor = vec2(float(OffsetX), float(OffsetY));
      vec2  Jitter   = WaterHash2(Cell + Neighbor);
      vec2  Delta    = Neighbor + Jitter - Local;
      float Distance = dot(Delta, Delta);
      if (Distance < Nearest)
      {
        Second  = Nearest;
        Nearest = Distance;
      }
      else if (Distance < Second)
      {
        Second = Distance;
      }
    }
  }
  float Edge  = sqrt(Second) - sqrt(Nearest);
  float T     = clamp(Edge / 0.55, 0.0, 1.0);
  float Smooth = T * T * (3.0 - 2.0 * T);
  return 1.0 - Smooth;
}

// The double-layer, counter-flowing caustic web (identical to `WaterVoronoiCaustics`).
float WaterVoronoiCaustics(vec2 WorldXZ, float Time, float Scale)
{
  float SafeScale = max(Scale, 0.01);
  float A = WaterCausticLayer(WorldXZ * SafeScale + vec2(Time * 0.060, Time * 0.037));
  float B = WaterCausticLayer(WorldXZ * SafeScale * 1.37 - vec2(Time * 0.045, Time * 0.071));
  return clamp(A * (0.65 + 0.35 * B), 0.0, 1.0);
}

// Three-sine break-up noise for the shoreline foam (deterministic on both sides).
float WaterFoamNoise(vec2 P, float Time)
{
  float A = sin(P.x * 1.7 + P.y * 2.3 + Time * 1.1);
  float B = sin(P.x * 4.1 - P.y * 3.3 - Time * 1.7 + 0.9);
  float C = sin(P.x * 8.3 + P.y * 7.1 + Time * 2.3 + 2.1);
  return clamp(0.5 + 0.25 * A + 0.15 * B + 0.10 * C, 0.0, 1.0);
}
)GLSL";

/// @brief `#version 450` + `KWaterGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a water-consuming stage: the CPU reference and every shader share the
/// snippet by text, so a buoyancy probe and a pixel can never disagree about the surface.
/// @param ExtraDefines Optional `#define` block inserted between the version line and the snippet (the
///        plugin uses it to build the SDF / cube shading variants from ONE source).
[[nodiscard]] inline std::string BuildWaterGlsl(std::string_view Body,
	std::string_view ExtraDefines = {}) noexcept
{
	std::string Source;
	Source.reserve(std::strlen(KWaterGlsl) + Body.size() + ExtraDefines.size() + 32u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KWaterGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
