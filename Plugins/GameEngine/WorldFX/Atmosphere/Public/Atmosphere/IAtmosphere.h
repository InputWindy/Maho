/// @file
/// @brief The INDEPENDENT physical-atmosphere mechanism (`IAtmosphereService`): Bruneton / Hillaire
///        multiple-scattering sky LUTs (Rayleigh + Mie + OZONE absorption), an analytic exponential
///        height fog, a native `Texture3D` Froxel volume fog (scatter/extinction + Beer-Lambert forward
///        integration) and a 4-cascade texel-snapped PSSM sun CSM -- plus the standard GLSL snippet a
///        consumer pass includes (`KAtmosphereGlsl`: cascade select + transition blend + 9-tap Poisson
///        PCF + height fog + Froxel sampling).
///
/// Why the sky is a PRECOMPUTE and not a gradient:
///   - The radiance arriving from a direction is `integral(sigma_s * T(x) * P(theta) * L_sun)` along the
///     view ray, where `T` is the transmittance through Rayleigh + Mie + ozone. That integral depends on
///     the planet radius, the scale heights and the sun angle, so it cannot be authored -- it has to be
///     evaluated. Three LUTs make it O(1) per pixel:
///       1. `TransmittanceLUT`   `(256x64)` `T(r, mu)` -- the optical depth to the top of the atmosphere;
///       2. `MultiScatteringLUT` `(32x32)`  Hillaire-2020 isotropic multiple scattering, which is what
///          removes the black horizon a single-scatter sky has;
///       3. `SkyViewLUT`         `(192x108)` the view-dependent sky radiance, horizon-dense mapping.
///   - Ozone is the detail that makes a fantasy dusk read as TEAL-BLUE overhead and WARM-PURPLE at the
///     horizon instead of a flat orange: its 550-600 nm band absorbs the green the Rayleigh tail leaves.
///
/// Why the fog is EXACT and the volume is a `Texture3D`:
///   - A height fog's optical depth along a ray has a closed form
///     (`rho0 * d * (1 - exp(-k*dy)) / (k*dy)`), so the CPU reference and the shader agree to float
///     precision -- except at `k*dy -> 0`, where the expression is `0/0`. The `|k*dy| < 1e-4` Taylor
///     branch (`1 - x/2 + x^2/6`) is that limit, and a horizontal ray through a valley is exactly the
///     case that would otherwise produce NaN.
///   - Homogeneous fog cannot make god rays. The Froxel volume evaluates the fog PER VOXEL with the
///     Henyey-Greenstein phase and the CSM shadow map, then integrates forward once per column -- so a
///     tree line carves real light shafts into the air, at a fixed 80x45x64 cost independent of the
///     screen resolution.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `VoxelSDF` /
///       `SurfaceCache` symbol, so `Atmosphere.dll` imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all
///       (the whole CPU reference math needs no `IRHI`).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Physical constants and the atmosphere parameter block (ALL in SI / km, never "tweak units")
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Mean planetary radius of the modelled world (`6360 km`, Earth's volumetric mean).
inline constexpr float KAtmospherePlanetRadiusKm = 6360.0f;

/// @brief Radius of the top of the atmosphere (`6460 km`, i.e. a 100 km shell).
inline constexpr float KAtmosphereTopRadiusKm = 6460.0f;

/// @brief Rayleigh scale height (`8 km`): the e-folding altitude of the molecular density.
inline constexpr float KAtmosphereRayleighScaleHeightKm = 8.0f;

/// @brief Mie scale height (`1.2 km`): the e-folding altitude of the aerosol density.
inline constexpr float KAtmosphereMieScaleHeightKm = 1.2f;

/// @brief Centre of the ozone layer (`25 km`).
inline constexpr float KAtmosphereOzoneCenterKm = 25.0f;

/// @brief Half width of the ozone layer's tent profile (`15 km`).
inline constexpr float KAtmosphereOzoneHalfWidthKm = 15.0f;

/// @brief Largest supported cascade count of the sun CSM (`4`).
inline constexpr std::uint32_t KCsmMaxCascades = 4;

/// @brief The three precomputed LUT extents (frozen: the GPU mapping constants assume them).
inline constexpr std::uint32_t KAtmosphereTransmittanceWidth  = 256;
inline constexpr std::uint32_t KAtmosphereTransmittanceHeight = 64;
inline constexpr std::uint32_t KAtmosphereMultiScatteringWidth  = 32;
inline constexpr std::uint32_t KAtmosphereMultiScatteringHeight = 32;
inline constexpr std::uint32_t KAtmosphereSkyViewWidth  = 192;
inline constexpr std::uint32_t KAtmosphereSkyViewHeight = 108;

/// @brief The Froxel volume the plan freezes: `80 x 45 x 64` (`1920x1080` / 24 x 24, 64 exponential
///        depth slices). One voxel therefore covers a 24x24 pixel tile, which is what keeps the scatter
///        pass under a millisecond at 1080p.
inline constexpr std::uint32_t KAtmosphereFroxelWidth  = 80;
inline constexpr std::uint32_t KAtmosphereFroxelHeight = 45;
inline constexpr std::uint32_t KAtmosphereFroxelDepth  = 64;

/// @brief How many directions the `MultiScatteringLUT` integrates per texel (Fibonacci sphere).
inline constexpr std::uint32_t KAtmosphereMultiScatteringDirections = 64;

/// @brief Everything the physical sky needs, in physical units.
///
/// The defaults are the plan's: an Earth-like planet at noon. `SunDirection` points TOWARDS the sun (a
/// direction, not a position), and `SunIlluminance` is the HDR radiance that arrives at the top of the
/// atmosphere -- not a display colour.
struct FAtmosphereParams
{
	/// @brief Planet radius (`km`).
	float PlanetRadiusKm = KAtmospherePlanetRadiusKm;
	/// @brief Top-of-atmosphere radius (`km`).
	float AtmosphereRadiusKm = KAtmosphereTopRadiusKm;
	/// @brief Camera altitude above the ground (`km`). The sky LUTs are baked for this altitude.
	float CameraAltitudeKm = 0.2f;

	/// @brief Rayleigh volume scattering coefficient per channel (`km^-1`) at sea level.
	///        `1/lambda^4`, hence the blue >> red ratio that makes a sky blue at all.
	FVec3 RayleighScattering{ 5.802e-3f, 13.558e-3f, 33.1e-3f };
	/// @brief Rayleigh density e-folding altitude (`km`).
	float RayleighScaleHeightKm = KAtmosphereRayleighScaleHeightKm;

	/// @brief Mie (aerosol) volume scattering coefficient (`km^-1`, grey).
	float MieScattering = 3.996e-3f;
	/// @brief Mie volume extinction coefficient (`km^-1`, grey; >= scattering because of absorption).
	float MieExtinction = 4.40e-3f;
	/// @brief Henyey-Greenstein anisotropy of the aerosol lobe (`0.8` = a strong forward glow).
	float MieAnisotropyG = 0.8f;
	/// @brief Mie density e-folding altitude (`km`).
	float MieScaleHeightKm = KAtmosphereMieScaleHeightKm;

	/// @brief OZONE absorption per channel (`km^-1`) at the layer's peak.
	///
	/// This is the detail that separates a real dusk from a gradient: ozone's Chappuis band eats the
	/// 550-600 nm green, which is why a physically-lit twilight zenith is TEAL while the horizon is warm.
	FVec3 OzoneAbsorption{ 0.650e-3f, 1.881e-3f, 0.085e-3f };

	/// @brief Unit vector TOWARDS the sun (never normalized implicitly: the CPU and GPU must agree).
	FVec3 SunDirection{ 0.0f, 0.70710678f, 0.70710678f };
	/// @brief HDR sun illuminance that arrives at the top of the atmosphere (`rgb`).
	FVec3 SunIlluminance{ 18.0f, 15.5f, 12.5f };
	/// @brief Angular radius of the sun disc (`rad`; `0.00935` = the real 0.53 deg).
	float SunAngularRadiusRad = 0.00935f;
	/// @brief Diffuse albedo of the ground (used by the multiple-scattering estimate).
	FVec3 GroundAlbedo{ 0.18f, 0.22f, 0.28f };
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Analytic exponential height fog (world units: METERS, unlike the atmosphere's km)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The analytic height-fog / aerial-perspective parameters.
///
/// Density at world height `y` is `BaseDensity * exp(-HeightFalloff * (y - ReferenceHeight))`. A ray from
/// `Eye` to `WorldPos` therefore has the CLOSED-FORM optical depth
/// `rho0 * d * (1 - exp(-k*dy)) / (k*dy)`, which is what `ComputeHeightFogCpu` and the GLSL snippet both
/// evaluate -- with the `|k*dy| < 1e-4` Taylor branch for the horizontal-ray limit.
struct FHeightFogParams
{
	/// @brief Sea-level density (`m^-1`). `0.02` is a thick valley morning.
	float BaseDensity = 0.02f;
	/// @brief Density e-folding rate (`m^-1`). `0.08` means /12.5 m.
	float HeightFalloff = 0.08f;
	/// @brief World height (`m`) where the density equals `BaseDensity`.
	float ReferenceHeight = 0.0f;
	/// @brief No fog inside this camera distance (`m`) -- keeps the player's hands clear.
	float StartDistance = 10.0f;
	/// @brief Upper bound on how much of the background the fog may hide (`0..1`).
	float MaxOpacity = 1.0f;
	/// @brief Ambient (sky-tinted) inscattering colour, applied as `InscatteringColor * (1 - T)`.
	FVec3 InscatteringColor{ 0.32f, 0.42f, 0.58f };
	/// @brief Sun-facing (warm) inscattering tint -- the back-lit gold a fantasy dusk needs.
	FVec3 DirectionalInscatteringColor{ 1.45f, 1.05f, 0.62f };
	/// @brief Cosine exponent of the directional lobe (`12` = a tight halo around the sun).
	float DirectionalInscatteringExponent = 12.0f;
	/// @brief Unit vector TOWARDS the light, used by the directional lobe.
	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
};

/// @brief The exact result of the analytic height-fog integral at one world position.
struct FHeightFogSample
{
	/// @brief Per-channel transmittance of the fog between `Eye` and `WorldPos` (`1` = clear).
	FVec3 Transmittance{ 1.0f, 1.0f, 1.0f };
	/// @brief Per-channel inscattered radiance (`InscatteringColor * (1 - T)` + the directional lobe).
	FVec3 Inscattering{ 0.0f, 0.0f, 0.0f };
	/// @brief The scalar optical depth `tau` (channel-independent, since the density is grey).
	float OpticalDepth = 0.0f;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The 3D Froxel volume fog
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Froxel grid: a view-frustum-aligned `Texture3D` with EXPONENTIAL depth slices.
///
/// Slice `s` sits at `z(s) = Near * (Far/Near)^(s/Slices)`, so slice 0 is a fraction of a metre from the
/// camera and slice 63 is kilometres away: the near field (where a player sees individual light shafts)
/// gets density, the far field only needs a coarse aerial-perspective tint.
struct FFroxelFogConfig
{
	/// @brief Grid width in voxels (`80`).
	std::uint32_t GridWidth = KAtmosphereFroxelWidth;
	/// @brief Grid height in voxels (`45`).
	std::uint32_t GridHeight = KAtmosphereFroxelHeight;
	/// @brief Number of depth slices (`64`).
	std::uint32_t GridDepth = KAtmosphereFroxelDepth;
	/// @brief Distance of slice 0 (`m`).
	float NearMeters = 0.5f;
	/// @brief Distance of the last slice (`m`).
	float FarMeters = 2000.0f;
	/// @brief `false` = the plugin allocates no volume and every consumer path degrades to height fog.
	bool bEnable = true;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The 4-cascade PSSM sun CSM
// ═════════════════════════════════════════════════��════════════════════════════════════════════════

/// @brief The practical-split sun cascade configuration.
struct FCsmConfig
{
	/// @brief Number of cascades (`1..KCsmMaxCascades`; `4` is the industrial default).
	std::uint32_t CascadeCount = KCsmMaxCascades;
	/// @brief Shadow map edge in texels (`1024` or `2048`). The atlas is a 2x2 tile grid of this size.
	std::uint32_t ShadowMapResolution = 1024;
	/// @brief Log-linear blend (`0` = pure linear, `1` = pure logarithmic; `0.72` is the sweet spot).
	float SplitLambda = 0.72f;
	/// @brief Distance the last cascade must cover (`m`).
	float MaxShadowDistance = 400.0f;
	/// @brief Width of the cascade transition band as a fraction of the cascade (`0.1` = 10%).
	float FadeFraction = 0.1f;
};

/// @brief One cascade's CPU-computed matrices and derived constants.
///
/// `static_assert`-locked to the ABI a GPU uniform block reads: `mat4` + six `vec4` planes + one `vec4`
/// split row. A consumer may copy the array straight into a UBO, which is exactly what this plugin's own
/// kernels and `KAtmosphereGlsl` do.
struct FCsmCascadeData
{
	/// @brief World -> light clip (`[0, 1]` depth, standard `Less` compare -- NOT Reverse-Z).
	FMat4 LightViewProj{};
	/// @brief The six world-space frustum planes (`xyz` = inward normal, `w` = plane offset).
	FVec4 Planes[6]{};
	/// @brief `x = SplitNear`, `y = SplitFar`, `z = WorldTexelSize`, `w = BlendStart`.
	///
	/// `WorldTexelSize` is the ONE number a normal-offset bias needs: offsetting a receiver by
	/// `WorldTexelSize * (1 + 2*(1 - |N.L|))` along its normal pushes it out of its own shadow footprint by
	/// a texel, which is what removes both shadow acne and the Peter-Panning a constant depth bias causes.
	FVec4 SplitNearFar{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FCsmCascadeData) == 176,
	"one cascade is mat4 (64) + six vec4 planes (96) + one vec4 split row (16) = 176 bytes, std140-clean");
static_assert(alignof(FCsmCascadeData) == alignof(float),
	"the cascade array is copied verbatim into a uniform block, so it may carry no padding");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU-side service configuration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything `IAtmosphereService::Initialize` needs.
struct FAtmosphereConfig
{
	/// @brief `TransmittanceLUT` extent (clamped to `64..1024` x `16..256`).
	std::uint32_t TransmittanceWidth  = KAtmosphereTransmittanceWidth;
	std::uint32_t TransmittanceHeight = KAtmosphereTransmittanceHeight;
	/// @brief `MultiScatteringLUT` extent (clamped to `8..128` square-ish).
	std::uint32_t MultiScatteringWidth  = KAtmosphereMultiScatteringWidth;
	std::uint32_t MultiScatteringHeight = KAtmosphereMultiScatteringHeight;
	/// @brief `SkyViewLUT` extent (clamped to `32..1024` x `16..512`).
	std::uint32_t SkyViewWidth  = KAtmosphereSkyViewWidth;
	std::uint32_t SkyViewHeight = KAtmosphereSkyViewHeight;

	/// @brief The Froxel grid.
	FFroxelFogConfig Froxel{};

	/// @brief The physical sky.
	FAtmosphereParams Params{};
	/// @brief The analytic fog.
	FHeightFogParams Fog{};
	/// @brief The sun CSM.
	FCsmConfig Csm{};

	/// @brief Renderer target names the `Setup`-stage feature contributes its passes to.
	///
	/// `nullptr` (the default) means "the host drives the passes explicitly through `RecordSkyPass` /
	/// `RecordApplyFog`", which is what a CLI / cook process and the numerical tests do. When a host
	/// registers these named targets the feature also records them inside its own `BuildFrame`, so a
	/// game gets the same code path without any extra plumbing.
	const char* SkyColorTargetName = nullptr;
	const char* SkyDepthTargetName = nullptr;
	const char* FogSourceTargetName = nullptr;
	const char* FogColorTargetName = nullptr;
};

/// @brief One frame's camera / sun / fog / cascade state, shared by the sky, fog and Froxel passes.
struct FAtmosphereFrameDesc
{
	/// @brief World -> clip (the engine's **Reverse-Z** perspective: near = 1.0, far = 0.0).
	FMat4 ViewProj{};

	/// @brief Camera position in world meters (the atmosphere LUTs assume `y` is "up").
	FVec3 CameraPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief Camera right axis; `TanHalfFovX` is carried separately.
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	/// @brief Camera up axis; `TanHalfFovY` is carried separately.
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	/// @brief Camera forward axis.
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	/// @brief `tan(FovX / 2)` (`Aspect * tan(FovY / 2)`).
	float TanHalfFovX = 1.0f;
	/// @brief `tan(FovY / 2)`.
	float TanHalfFovY = 1.0f;
	/// @brief Reverse-Z near plane distance (`m`).
	float NearZ = 0.1f;
	/// @brief Reverse-Z far plane distance (`m`).
	float FarZ = 10000.0f;
	/// @brief Target extent (`0` = derive from the target texture the pass writes).
	std::uint32_t ViewportWidth  = 0;
	std::uint32_t ViewportHeight = 0;

	/// @brief Unit vector TOWARDS the sun.
	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
	/// @brief HDR sun illuminance (`rgb`), folded into the volumetric inscattering.
	FVec3 SunIlluminance{ 18.0f, 15.5f, 12.5f };
	/// @brief The analytic fog (its `SunDirection` is overwritten by the field above).
	FHeightFogParams Fog{};

	/// @brief The cascades `ComputeCsmCascades` produced for THIS frame.
	FCsmCascadeData Cascades[KCsmMaxCascades]{};
	/// @brief How many of `Cascades` are valid (`0` = the volume runs unshadowed).
	std::uint32_t CascadeCount = 0;
	/// @brief The CSM shadow atlas (`2x2` tiles). Invalid = unshadowed (the plugin binds its own white
	///        1x1 fallback, so the descriptor is always bound and Validation never sees a null image).
	FRHITextureHandle ShadowMap{};
	/// @brief Henyey-Greenstein anisotropy the Froxel scatter uses (`0.8` = the Mie default).
	float MieAnisotropyG = 0.8f;
};

/// @brief `Atmosphere.SkyPass`: a fullscreen Reverse-Z sky draw into a caller-owned target pair.
struct FAtmosphereSkyPassDesc
{
	FAtmosphereFrameDesc Frame{};
	/// @brief The HDR colour target the sky is written into.
	FRHITextureHandle ColorTarget{};
	/// @brief The Reverse-Z depth target the sky is depth-tested against (cleared to `0.0` = far).
	FRHITextureHandle DepthTarget{};
	/// @brief `ColorTarget`'s format (selects / creates the matching pipeline).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
};

/// @brief `Atmosphere.ApplyFog`: reads the Reverse-Z depth and composites aerial perspective + Froxel.
struct FAtmosphereFogPassDesc
{
	FAtmosphereFrameDesc Frame{};
	/// @brief The scene colour the fog reads (must NOT be the same texture as `ColorTarget`).
	FRHITextureHandle SceneColor{};
	/// @brief The Reverse-Z depth the pass linearizes (`0.0` = sky, and sky pixels skip foreground fog).
	FRHITextureHandle DepthTexture{};
	/// @brief Where the fogged image is written.
	FRHITextureHandle ColorTarget{};
	/// @brief `ColorTarget`'s format (selects / creates the matching pipeline).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
};

/// @brief The GPU uniform block `KAtmosphereGlsl` declares at `set 0, binding 0`.
///
/// All members are 16-byte rows in the same order as the GLSL block, so `std140` and this struct are the
/// same bytes: `static_assert` below pins the size, and every consumer copies it verbatim.
struct FAtmosphereGpuFrame
{
	FMat4 ViewProj{};
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 CameraRight{ 1.0f, 0.0f, 0.0f, 1.0f };
	FVec4 CameraUp{ 0.0f, 1.0f, 0.0f, 1.0f };
	FVec4 CameraForward{ 0.0f, 0.0f, -1.0f, 0.0f };
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 0.0f };
	FVec4 SunIlluminance{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 HeightFog{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 HeightFogColor{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 DirectionalColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 FroxelParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 FroxelGrid{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CsmParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 CsmSplits[KCsmMaxCascades]{};
	FMat4 CsmViewProj[KCsmMaxCascades]{};
	FVec4 Viewport{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 DepthParams{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereGpuFrame) == 608,
	"the atmosphere frame block is mat4 + 13 vec4 + 4 vec4 + 4 mat4 + 2 vec4 = 608 bytes (std140)");

/// @brief The uniform block the three LUT precompute kernels declare at `set 0, binding 0`.
struct FAtmosphereLutUniforms
{
	/// @brief `rgb` = Rayleigh scattering, `w` = scale height (`km`).
	FVec4 RayleighScattering{ 0.0f, 0.0f, 0.0f, KAtmosphereRayleighScaleHeightKm };
	/// @brief `x` = Mie scattering, `y` = Mie extinction, `z` = anisotropy `g`, `w` = scale height.
	FVec4 Mie{ 0.0f, 0.0f, 0.0f, KAtmosphereMieScaleHeightKm };
	/// @brief `rgb` = ozone absorption.
	FVec4 OzoneAbsorption{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = unit direction towards the sun, `w` = sun angular radius (`rad`).
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 0.00935f };
	/// @brief `x` = planet radius, `y` = top radius, `z` = camera altitude (`km`), `w` = ground albedo
	///        luminance (the multiple-scattering ground bounce).
	FVec4 Geometry{ KAtmospherePlanetRadiusKm, KAtmosphereTopRadiusKm, 0.2f, 0.2f };
	/// @brief `rgb` = HDR sun illuminance.
	FVec4 SunIlluminance{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = reserved, `y` = the number of Fibonacci directions, `z` = the march step count,
	///        `w` = reserved.
	FVec4 MultiScattering{ 1.0f, 64.0f, 32.0f, 0.0f };
};

static_assert(sizeof(FAtmosphereLutUniforms) == 112,
	"the LUT uniform block is seven vec4 rows: std140 pads a block to 16 bytes, 112 is already legal");

/// @brief The "does the plugin actually work" counters (never a timing, always a count).
struct FAtmosphereStats
{
	std::uint64_t LutUpdateBatches = 0;   ///< how many times the three LUTs were re-baked
	std::uint64_t TransmittanceUpdates = 0;
	std::uint64_t MultiScatteringUpdates = 0;
	std::uint64_t SkyViewUpdates = 0;
	std::uint64_t FroxelUpdates = 0;      ///< how many scatter + integrate pairs were recorded
	std::uint64_t SkyPasses = 0;
	std::uint64_t FogPasses = 0;
	std::uint64_t FeatureFrames = 0;      ///< `BuildFrame` calls the `Setup` feature participated in
	std::uint32_t FroxelVoxelCount = 0;
	std::uint32_t FroxelSliceCount = 0;
};

/// @brief The Reverse-Z contract of `Atmosphere.SkyPass`, reported so a test can assert it instead of
///        trusting a comment.
struct FAtmospherePassState
{
	bool            bHasSkyPass    = false;
	bool            bDepthTest     = true;
	bool            bDepthWrite    = false;
	ERHICompareOp   DepthCompareOp = ERHICompareOp::GreaterOrEqual;
	float           SkyClipZ       = 0.0f;   ///< the `z` a sky vertex writes (`0.0` = the far plane)
	ERHITextureState DepthState    = ERHITextureState::DepthStencilAttachment;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The atmosphere mechanism: a CPU reference half that needs no device, and a GPU half.
class IAtmosphereService
{
public:
	virtual ~IAtmosphereService() = default;

	// ── The CPU reference half (deterministic, no device, usable from a cook / CLI process) ───────

	/// @brief `T(altitude, cosZenith)` through Rayleigh + Mie + ozone, integrated in 32 exact steps.
	///
	/// This is the number the `TransmittanceLUT` bakes and the number the CPU tests grade, from ONE
	/// formula. A ray that hits the ground is integrated only up to the ground.
	[[nodiscard]] virtual FVec3 ComputeTransmittanceCpu(const FAtmosphereParams& Params,
		float AltitudeKm, float CosZenith) const = 0;

	/// @brief The normalised Henyey-Greenstein phase `(1-g^2) / (4*pi*(1+g^2-2g*cos)^1.5)`.
	///
	/// Integrating it over the sphere yields exactly `1`; that is the property the CPU test asserts, and
	/// it is what makes the phase a distribution instead of an arbitrary glow curve.
	[[nodiscard]] virtual float EvaluateHenyeyGreensteinCpu(float CosTheta, float G) const = 0;

	/// @brief The EXACT analytic height-fog integral between two world positions (`m`).
	///
	/// The horizontal-ray index (the only point where it is ill-defined) uses the `|k*dy| < 1e-4` Taylor
	/// branch and therefore never produces NaN: `ComputeHeightFogCpu(Fog, Eye, Eye + {d, 0, 0})` is the
	/// `T = exp(-rho0 * d * exp(-k*(y0 - yref)))` limit exactly.
	[[nodiscard]] virtual FHeightFogSample ComputeHeightFogCpu(const FHeightFogParams& Fog, FVec3 Eye,
		FVec3 WorldPos) const = 0;

	/// @brief The distance (`m`) of Froxel slice boundary `Slice` (`0` = near, `GridDepth` = far).
	///
	/// `z(s) = Near * (Far/Near)^(s/Slices)`; the CPU and GPU evaluate the identical expression, so a test
	/// can assert the near slices really are dense.
	[[nodiscard]] virtual float ComputeFroxelSliceDistanceCpu(const FFroxelFogConfig& Config,
		float Slice) const = 0;

	/// @brief Log-linear PSSM splits + per-cascade light matrices with LIGHT-SPACE TEXEL SNAPPING.
	///
	/// @param CameraView The world -> view matrix (`FMat4::LookAt` convention; the camera position is
	///                   recovered from its translation, so the caller does not pass it twice).
	/// @param OutCascades Receives exactly `min(Config.CascadeCount, KCsmMaxCascades)` entries; the span
	///                    must be at least that large. Returns `false` (and writes nothing) otherwise.
	///
	/// The snapping is the whole point: every cascade's orthographic centre is rounded to WHOLE shadow
	/// texels in light space, so a camera translating by less than a texel leaves the matrix bit-identical
	/// and a translating camera quantises its shadow motion to texels instead of shimmering continuously.
	[[nodiscard]] virtual bool ComputeCsmCascades(const FMat4& CameraView, float FovYRadians,
		float Aspect, float NearZ, float FarZ, FVec3 SunDirection, const FCsmConfig& Config,
		std::span<FCsmCascadeData> OutCascades) const = 0;

	// ── The GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Creates the 5 textures, the 2 uniform rings and the 5 compute pipelines.
	virtual bool Initialize(const FAtmosphereConfig& Config) = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Replaces the physical sky parameters (the next `UpdatePrecomputedLuts` re-bakes).
	virtual void SetParams(const FAtmosphereParams& Params) = 0;
	[[nodiscard]] virtual FAtmosphereParams GetParams() const noexcept = 0;

	/// @brief Replaces the height-fog parameters (no bake needed: the fog is analytic).
	virtual void SetHeightFogParams(const FHeightFogParams& Fog) = 0;
	[[nodiscard]] virtual FHeightFogParams GetHeightFogParams() const noexcept = 0;

	/// @brief Records `TransmittanceLUT` -> `MultiScatteringLUT` -> `SkyViewLUT` into `List`, in order.
	///
	/// THREE dispatches, ~0.05 ms each: the sky is re-baked only when the sun / parameters changed, which
	/// is why a static-sun frame pays nothing. The caller owns the submit; the plugin owns the barriers.
	[[nodiscard]] virtual bool UpdatePrecomputedLuts(IRHI& RHI, IRHICommandList& List) = 0;

	/// @brief Records the Froxel `scatter` + `integrate` pair into `List` (one column per invocation).
	///
	/// Reads the CSM shadow atlas named by `Frame.ShadowMap` (or the plugin's white fallback), so the
	/// volume really carries light shafts instead of a uniform grey. Requires `bEnable` on the Froxel
	/// config and `Initialize`.
	[[nodiscard]] virtual bool RenderFroxelVolume(const FAtmosphereFrameDesc& Frame, IRHI& RHI,
		IRHICommandList& List) = 0;

	/// @brief The `Atmosphere.SkyPass` facts (Reverse-Z compare / no depth write / `z = 0`).
	[[nodiscard]] virtual FAtmospherePassState GetSkyPassState() const noexcept = 0;

	/// @brief Records a fullscreen `Atmosphere.SkyPass` into `Desc.ColorTarget` against `Desc.DepthTarget`.
	///
	/// The pipeline state is the Reverse-Z contract: `DepthCompareOp == GreaterOrEqual`, `bDepthWrite ==
	/// false`, and the vertex stage writes `z = 0.0` (the FAR plane), so the sky passes on the cleared
	/// depth and is rejected wherever geometry already wrote a nearer (larger) value. The caller owns the
	/// target layout transitions and the render-pass scope.
	[[nodiscard]] virtual bool RecordSkyPass(IRHI& RHI, IRHICommandList& List,
		const FAtmosphereSkyPassDesc& Desc) = 0;

	/// @brief Records a fullscreen `Atmosphere.ApplyFog` from `Desc.SceneColor` into `Desc.ColorTarget`.
	///
	/// Reads the Reverse-Z depth: `depth == 0.0` is the sky, which SKIPS the foreground fog (the sky pass
	/// already carries the aerial perspective); every other pixel gets the analytic height fog plus the
	/// Froxel volume sample, composited with `Color * T + Inscattering`.
	[[nodiscard]] virtual bool RecordApplyFog(IRHI& RHI, IRHICommandList& List,
		const FAtmosphereFogPassDesc& Desc) = 0;

	/// @brief Fills `OutFrame` from the current parameters + `Desc` (the exact block the shaders read).
	///
	/// Exposed so a host that records its own passes uses the SAME uniform layout the plugin's kernels do
	/// instead of re-deriving a 608-byte block.
	[[nodiscard]] virtual bool BuildGpuFrame(const FAtmosphereFrameDesc& Desc,
		FAtmosphereGpuFrame& OutFrame) const = 0;

	/// @brief Publishes this frame's camera / sun / cascade state to the `Setup`-stage feature.
	///
	/// The host calls it once per frame (after its own `ComputeCsmCascades`); the feature then records the
	/// Froxel scatter + integrate on its own, and the sky / fog passes when the named targets are
	/// configured. Without a published frame the feature stays idle, so a host that drives the explicit
	/// recording API pays nothing.
	virtual void SetFrameDesc(const FAtmosphereFrameDesc& Frame) = 0;

	// ── Accessors ────────────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHITextureHandle GetTransmittanceLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetMultiScatteringLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetSkyViewLut() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetFroxelScatterExtinction() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetFroxelIntegrated() const noexcept = 0;
	/// @brief The `1x1` white fallback the Froxel scatter binds when no shadow atlas is supplied.
	[[nodiscard]] virtual FRHITextureHandle GetShadowFallback() const noexcept = 0;

	[[nodiscard]] virtual FAtmosphereStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FAtmosphereConfig GetConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the atmosphere service (`nullptr` when not installed).
[[nodiscard]] inline IAtmosphereService* GetAtmosphere() noexcept
{
	return GetService<IAtmosphereService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL a consumer pass prepends
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Binding-free GLSL: constants, LUT mappings, phase functions and the analytic fog.
///
/// Nothing here declares a descriptor, so this half can be prepended to a compute kernel, a fragment
/// stage or the plugin's own LUT bakers without dragging a binding along. The functions are the SAME text
/// the CPU reference implements (`Private/AtmosphereMath.h`), which is what keeps the two halves honest.
inline constexpr const char* KAtmosphereLutGlsl = R"glsl(
// ── Maho Atmosphere: physical constants + LUT mappings + analytic fog (no bindings) ───────────────
const float KATM_PLANET_RADIUS_KM          = 6360.0;
const float KATM_TOP_RADIUS_KM             = 6460.0;
const float KATM_RAYLEIGH_SCALE_HEIGHT_KM  = 8.0;
const float KATM_MIE_SCALE_HEIGHT_KM       = 1.2;
const float KATM_OZONE_CENTER_KM           = 25.0;
const float KATM_OZONE_HALF_WIDTH_KM       = 15.0;
const float KATM_PI                        = 3.141592653589793;

// ── The three LUT coordinate mappings (the CPU mirror lives in AtmosphereMath.h) ──────────────────

// (altitude, cosZenith) -> [0,1]^2. The altitude axis is sqrt-compressed so the ground boundary layer
// (where the optical depth actually doubles) gets half the texels; the zenith axis is sqrt-compressed so
// the horizon lands at v == 0.5 with the density of samples a sunset needs.
vec2 AtmosphereTransmittanceUv(float AltitudeKm, float CosZenith)
{
  float Span = max(KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM, 1.0e-3);
  float H = clamp(AltitudeKm / Span, 0.0, 1.0);
  float C = clamp(CosZenith, -1.0, 1.0);
  return vec2(sqrt(H), 0.5 + 0.5 * sign(C) * sqrt(abs(C)));
}

float AtmosphereTransmittanceAltitudeKm(float U)
{
  float H = clamp(U, 0.0, 1.0);
  return H * H * (KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM);
}

float AtmosphereTransmittanceCosZenith(float V)
{
  float S = clamp((V - 0.5) * 2.0, -1.0, 1.0);
  return sign(S) * S * S;
}

vec2 AtmosphereMultiScatteringUv(float AltitudeKm, float CosZenith)
{
  float Span = max(KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM, 1.0e-3);
  return vec2(clamp(AltitudeKm / Span, 0.0, 1.0), clamp(CosZenith, -1.0, 1.0) * 0.5 + 0.5);
}

// A view direction -> the sky-view LUT uv. The LUT lives in the camera's local frame with +Y as the
// planet zenith, so the mapping is a horizon-densified (azimuth, elevation) atlas.
vec2 AtmosphereSkyViewUv(vec3 Direction)
{
  vec3 D = normalize(Direction);
  float C = clamp(D.y, -1.0, 1.0);
  float V = 0.5 + 0.5 * sign(C) * sqrt(abs(C));
  return vec2(atan(D.z, D.x) / (2.0 * KATM_PI) + 0.5, V);
}

vec3 AtmosphereSkyViewDirection(vec2 Uv)
{
  float C = sign(Uv.y - 0.5) * pow(abs(Uv.y - 0.5) * 2.0, 2.0);
  float Horizon = sqrt(max(1.0 - C * C, 0.0));
  float Azimuth = (Uv.x - 0.5) * 2.0 * KATM_PI;
  return vec3(Horizon * cos(Azimuth), C, Horizon * sin(Azimuth));
}

// ── Phase functions ─────────────────────────────────────────────────────────────────────────────

// Normalised Henyey-Greenstein: integral over the sphere is exactly 1 for every g in (-1, 1).
float AtmosphereHenyeyGreenstein(float CosTheta, float G)
{
  float G2 = G * G;
  float D  = max(1.0 + G2 - 2.0 * G * clamp(CosTheta, -1.0, 1.0), 1.0e-6);
  return (1.0 - G2) / (4.0 * KATM_PI * pow(D, 1.5));
}

// Rayleigh phase: also normalised (integral = 1).
float AtmosphereRayleighPhase(float CosTheta)
{
  float C = clamp(CosTheta, -1.0, 1.0);
  return 3.0 / (16.0 * KATM_PI) * (1.0 + C * C);
}

// ── Atmospheric media densities (1/km) ──────────────────────────────────────────────────────────

vec3 AtmosphereRayleighDensity(float AltitudeKm, vec3 RayleighScattering)
{
  return RayleighScattering * exp(-max(AltitudeKm, 0.0) / KATM_RAYLEIGH_SCALE_HEIGHT_KM);
}

vec3 AtmosphereMieDensity(float AltitudeKm, float MieExtinction)
{
  return vec3(MieExtinction * exp(-max(AltitudeKm, 0.0) / KATM_MIE_SCALE_HEIGHT_KM));
}

// The ozone layer is a TENT, not an exponential: it is a finite band (10..40 km) and that band is what
// makes the twilight zenith teal instead of a washed-out orange.
vec3 AtmosphereOzoneDensity(float AltitudeKm, vec3 OzoneAbsorption)
{
  float Tent = 1.0 - abs(AltitudeKm - KATM_OZONE_CENTER_KM) / KATM_OZONE_HALF_WIDTH_KM;
  return OzoneAbsorption * max(Tent, 0.0);
}

// ── Ray / atmosphere intersection ──────────────────────────────────────────────────────────────

// Distance (km) from a point at `RadiusKm` on the +Y axis along a direction with this cos-zenith, up to
// the ground hit (when the ray points down and the planet blocks it) or the top of the atmosphere.
float AtmosphereRayLength(float RadiusKm, float CosZenith, out bool bHitGround)
{
  float B = RadiusKm * CosZenith;
  float C = RadiusKm * RadiusKm - KATM_TOP_RADIUS_KM * KATM_TOP_RADIUS_KM;
  float Disc = B * B - C;
  bHitGround = false;
  if (Disc < 0.0)
  {
    return 0.0;
  }
  float ToTop = -B + sqrt(Disc);
  float GroundC = RadiusKm * RadiusKm - KATM_PLANET_RADIUS_KM * KATM_PLANET_RADIUS_KM;
  float DiscG = B * B - GroundC;
  if (B < 0.0 && DiscG >= 0.0)
  {
    float ToGround = -B - sqrt(DiscG);
    if (ToGround > 0.0 && ToGround < ToTop)
    {
      bHitGround = true;
      return ToGround;
    }
  }
  return max(ToTop, 0.0);
}

// ── Analytic exponential height fog (world units: METERS) ──────────────────────────────────────

// The CLOSED-FORM optical depth of `rho0 * exp(-k*(y - yref))` along the segment [Eye, WorldPos]:
//   rho0 * d * (1 - exp(-k*dy)) / (k*dy)
// `|x| < 1e-4` uses the limit (Taylor: 1 - x/2 + x^2/6), which is what keeps a HORIZONTAL ray (dy == 0)
// from turning into 0/0 and producing NaN. `|x| < 1e-2` uses the four-term series instead, because
// `1 - exp(-x)` CANCELLATES there (both operands are ~1 while the difference is ~1e-4, so a float keeps
// barely two digits and the density would seam by ~3e-4). The CPU mirror implements the same three bands.
float AtmosphereHeightFogOpticalDepth(vec3 Eye, vec3 WorldPos, float BaseDensity, float HeightFalloff,
  float ReferenceHeight)
{
  vec3 Delta = WorldPos - Eye;
  float Distance = length(Delta);
  if (!(Distance > 0.0))
  {
    return 0.0;
  }
  float K = max(HeightFalloff, 0.0);
  float Rho0 = max(BaseDensity, 0.0) * exp(-K * (Eye.y - ReferenceHeight));
  float X = K * Delta.y;
  float AbsX = abs(X);
  float Factor;
  if (AbsX < 1.0e-4)
  {
    Factor = 1.0 - 0.5 * X + X * X / 6.0;
  }
  else if (AbsX < 1.0e-2)
  {
    Factor = 1.0 - 0.5 * X + X * X / 6.0 - X * X * X / 24.0 + X * X * X * X / 120.0;
  }
  else
  {
    Factor = (1.0 - exp(-X)) / X;
  }
  return Rho0 * Distance * Factor;
}

// `FogParams` = { base density, height falloff, reference height, max opacity }.
float AtmosphereHeightFogTransmittance(vec3 Eye, vec3 WorldPos, vec4 FogParams, float StartDistance)
{
  vec3 Delta = WorldPos - Eye;
  float Distance = length(Delta);
  if (!(Distance > 1.0e-4))
  {
    return 1.0;
  }
  float Start = clamp(StartDistance, 0.0, Distance);
  vec3 Begin = Eye + (Delta / Distance) * Start;
  float Tau = AtmosphereHeightFogOpticalDepth(Begin, WorldPos, FogParams.x, FogParams.y, FogParams.z);
  return clamp(exp(-Tau), 1.0 - clamp(FogParams.w, 0.0, 1.0), 1.0);
}

// ── Froxel slice mapping + Reverse-Z depth linearisation ───────────────────────────────────────

// Slice boundary `Slice` (0 .. SliceCount) -> distance in meters, exponential (near-dense).
float AtmosphereFroxelSliceDistance(float NearZ, float FarZ, float SliceCount, float Slice)
{
  float Ratio = max(FarZ, 1.0e-3) / max(NearZ, 1.0e-3);
  return NearZ * pow(Ratio, clamp(Slice, 0.0, SliceCount) / max(SliceCount, 1.0));
}

// A view distance -> the CONTINUOUS slice coordinate (0 .. SliceCount).
float AtmosphereFroxelSliceCoordinate(float NearZ, float FarZ, float SliceCount, float Distance)
{
  float Ratio = max(FarZ, 1.0e-3) / max(NearZ, 1.0e-3);
  float NearSafe = max(NearZ, 1.0e-3);
  return log(max(Distance, NearSafe) / NearSafe) / log(Ratio) * max(SliceCount, 1.0);
}

// A view distance -> the normalized `w` the integrated volume is sampled at (texel-centre aligned).
float AtmosphereFroxelDepthCoordinate(float NearZ, float FarZ, float SliceCount, float Distance)
{
  float Slices = max(SliceCount, 1.0);
  float Slice = AtmosphereFroxelSliceCoordinate(NearZ, FarZ, Slices, Distance);
  return clamp((Slice + 0.5) / Slices, 0.5 / Slices, 1.0 - 0.5 / Slices);
}

// Reverse-Z (near -> 1.0, far -> 0.0) depth buffer value -> linear view distance.
//   v = (near * far) / (d * (far - near) + near)
float AtmosphereLinearizeDepth(float Depth, float NearZ, float FarZ)
{
  return (NearZ * FarZ) / max(Depth * (FarZ - NearZ) + NearZ, 1.0e-9);
}

// The i-th direction of an N-direction Fibonacci sphere (the MultiScatteringLUT quadrature).
vec3 AtmosphereFibonacciDirection(int Index, int Count)
{
  float I = float(Index) + 0.5;
  float N = float(max(Count, 1));
  float Z = 1.0 - 2.0 * I / N;
  float R = sqrt(max(1.0 - Z * Z, 0.0));
  float Phi = 2.399963229728653 * I; // the golden angle
  return vec3(cos(Phi) * R, Z, sin(Phi) * R);
}
)glsl";

/// @brief The frame uniform block + the cascade / PCF / fog / Froxel SAMPLING helpers.
///
/// Declares ONE `std140` block at `set 0, binding 0` (the `FAtmosphereGpuFrame` mirror) and NOTHING else,
/// so a consumer binds one uniform buffer plus whichever textures its own pass wants and calls these
/// functions with those samplers as ARGUMENTS (never as a hidden global binding).
///
/// What it encodes:
///   - the 4-cascade selection with a transition band (`mix` between two cascades prevents the visible
///     seam every PSSM has at a split);
///   - the 9-tap Poisson-disc PCF with a NORMAL-OFFSET bias driven by `WorldTexelSize`;
///   - the analytic height fog (`AtmosphereApplyHeightFog`), including the "sky has no foreground fog"
///     rule the Reverse-Z depth enables;
///   - the Froxel volume sample (`AtmosphereSampleFroxelIntegrated`) that turns the integrated
///     `{rgb = inscattering, a = transmittance}` column into a compositable colour.
inline constexpr const char* KAtmosphereGlsl = R"glsl(
// ── Maho Atmosphere: the frame block + cascade / PCF / height-fog / Froxel sampling ──────────────
layout(std140, binding = 0) uniform AtmosphereFrameBlock
{
  mat4  uAtmosphereViewProj;          // world -> clip (Reverse-Z)
  vec4  uAtmosphereCameraPosition;    // xyz = world position (m)
  vec4  uAtmosphereCameraRight;       // xyz = right,   w = tan(FovX/2)
  vec4  uAtmosphereCameraUp;          // xyz = up,      w = tan(FovY/2)
  vec4  uAtmosphereCameraForward;     // xyz = forward
  vec4  uAtmosphereSunDirection;      // xyz = towards the sun, w = angular radius
  vec4  uAtmosphereSunIlluminance;    // rgb = HDR sun
  vec4  uAtmosphereHeightFog;         // base density, falloff, reference height, max opacity
  vec4  uAtmosphereHeightFogColor;    // rgb = inscattering, w = start distance
  vec4  uAtmosphereDirectionalColor;  // rgb = sun-side tint, w = cosine exponent
  vec4  uAtmosphereFroxelParams;      // x = near (m), y = far (m), z = HG g, w = enabled
  vec4  uAtmosphereFroxelGrid;        // x = width, y = height, z = depth
  vec4  uAtmosphereCsmParams;         // x = cascade count, y = atlas tiles, z = resolution, w = fade
  vec4  uAtmosphereCsmSplits[4];      // x = near, y = far, z = world texel, w = blend start
  mat4  uAtmosphereCsmViewProj[4];    // world -> light clip ([0,1], standard Less compare)
  vec4  uAtmosphereViewport;          // width, height, 1/width, 1/height
  vec4  uAtmosphereDepthParams;       // near, far, 1/near, 1/far
} uAtmosphere;

const vec2 KATMOSPHERE_POISSON_9[9] = vec2[9](
  vec2(-0.6136,  0.3145), vec2(-0.2248, -0.7046), vec2( 0.2265,  0.6602),
  vec2( 0.6419, -0.3531), vec2(-0.6822, -0.3328), vec2( 0.1084, -0.0080),
  vec2(-0.1140,  0.9628), vec2( 0.8955,  0.3238), vec2( 0.0345,  0.9132));

vec3 AtmosphereSunVector() { return normalize(uAtmosphere.uAtmosphereSunDirection.xyz); }

// A NDC position (Vulkan convention: x right, y DOWN) -> the world-space view ray.
vec3 AtmosphereViewRay(vec2 Ndc)
{
  return normalize(uAtmosphere.uAtmosphereCameraForward.xyz
    + uAtmosphere.uAtmosphereCameraRight.xyz * (Ndc.x * uAtmosphere.uAtmosphereCameraRight.w)
    - uAtmosphere.uAtmosphereCameraUp.xyz * (Ndc.y * uAtmosphere.uAtmosphereCameraUp.w));
}

// ── Cascade selection + transition blending ────────────────────────────────────────────────────

// The cascade a view distance belongs to; `OutBlend` is the 0..1 weight of the NEXT cascade.
int AtmosphereSelectCascade(float ViewDepth, out float OutBlend)
{
  int Count = int(uAtmosphere.uAtmosphereCsmParams.x);
  OutBlend = 0.0;
  if (Count <= 0)
  {
    return -1;
  }
  for (int Index = 0; Index < 4; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    vec4 Split = uAtmosphere.uAtmosphereCsmSplits[Index];
    if (ViewDepth < Split.y)
    {
      float BlendStart = Split.w;
      if (BlendStart > 0.0 && ViewDepth > BlendStart && (Index + 1) < Count)
      {
        OutBlend = clamp((ViewDepth - BlendStart) / max(Split.y - BlendStart, 1.0e-4), 0.0, 1.0);
      }
      return Index;
    }
  }
  return Count - 1;
}

// Cascade tile inside the 2x2 atlas (the atlas keeps ONE sampler2D for all four cascades).
vec2 AtmosphereShadowAtlasUv(int Cascade, vec2 Uv)
{
  int Tiles = max(int(uAtmosphere.uAtmosphereCsmParams.y), 1);
  vec2 Tile = vec2(float(Cascade % Tiles), float(Cascade / Tiles));
  return (Tile + clamp(Uv, vec2(0.0), vec2(1.0))) / float(Tiles);
}

// The normal-offset bias a PSSM needs: push the receiver out of its own shadow footprint by ONE shadow
// texel (scaled up as the surface turns away from the light), which removes acne AND the peter-panning a
// constant depth bias would trade it for.
vec3 AtmosphereNormalOffsetPosition(vec3 WorldPos, vec3 Normal, int Cascade, vec3 SunVector)
{
  float Texel = uAtmosphere.uAtmosphereCsmSplits[Cascade].z;
  float Slope = 1.0 + 2.0 * (1.0 - abs(dot(normalize(Normal), SunVector)));
  return WorldPos + normalize(Normal) * Texel * Slope;
}

// 9-tap Poisson-disc PCF for ONE cascade. Returns 1 = fully lit, 0 = fully shadowed.
float AtmosphereSampleCsmCascade(sampler2D ShadowAtlas, int Cascade, vec3 WorldPos, vec3 Normal)
{
  vec3 SunVector = AtmosphereSunVector();
  vec3 SamplePos = AtmosphereNormalOffsetPosition(WorldPos, Normal, Cascade, SunVector);
  vec4 Clip = uAtmosphere.uAtmosphereCsmViewProj[Cascade] * vec4(SamplePos, 1.0);
  if (!(Clip.w > 1.0e-6))
  {
    return 1.0;
  }
  vec3 Ndc = Clip.xyz / Clip.w;
  vec2 Uv = Ndc.xy * 0.5 + 0.5;
  if (any(lessThan(Uv, vec2(0.0))) || any(greaterThan(Uv, vec2(1.0))) || Ndc.z > 1.0 || Ndc.z < 0.0)
  {
    return 1.0; // outside the cascade: lit, never shadowed by a neighbour's texels
  }
  float Resolution = max(uAtmosphere.uAtmosphereCsmParams.z, 1.0);
  float Radius = 1.5 / Resolution;
  float Sum = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    vec2 Offset = KATMOSPHERE_POISSON_9[Tap] * Radius;
    float Stored = texture(ShadowAtlas, AtmosphereShadowAtlasUv(Cascade, Uv + Offset)).r;
    // A standard (non-Reverse-Z) shadow map: the stored depth is the NEAREST surface, so the receiver is
    // lit when it is not behind it.
    Sum += (Ndc.z <= Stored + 1.0e-4) ? 1.0 : 0.0;
  }
  return Sum / 9.0;
}

// The blended 4-cascade shadow factor a surface at `WorldPos` receives.
float AtmosphereCsmShadow(sampler2D ShadowAtlas, vec3 WorldPos, vec3 Normal, float ViewDepth)
{
  int Count = int(uAtmosphere.uAtmosphereCsmParams.x);
  float Blend = 0.0;
  int Cascade = AtmosphereSelectCascade(ViewDepth, Blend);
  if (Cascade < 0)
  {
    return 1.0;
  }
  float Primary = AtmosphereSampleCsmCascade(ShadowAtlas, Cascade, WorldPos, Normal);
  if (Blend <= 0.0 || (Cascade + 1) >= Count)
  {
    return Primary;
  }
  float Secondary = AtmosphereSampleCsmCascade(ShadowAtlas, Cascade + 1, WorldPos, Normal);
  return mix(Primary, Secondary, Blend);
}

// ── Height fog / aerial perspective ───────────────────────────────────────────────────────────

// Composites the analytic fog over an already-lit surface colour.
vec3 AtmosphereApplyHeightFog(vec3 SceneColor, vec3 WorldPos)
{
  vec3 Eye = uAtmosphere.uAtmosphereCameraPosition.xyz;
  float Transmittance = AtmosphereHeightFogTransmittance(Eye, WorldPos, uAtmosphere.uAtmosphereHeightFog,
    uAtmosphere.uAtmosphereHeightFogColor.w);
  vec3 Delta = WorldPos - Eye;
  float Length2 = dot(Delta, Delta);
  vec3 Ray = (Length2 > 1.0e-12) ? (Delta * inversesqrt(Length2)) : uAtmosphere.uAtmosphereCameraForward.xyz;
  float CosTheta = max(dot(Ray, AtmosphereSunVector()), 0.0);
  float Directional = pow(CosTheta, max(uAtmosphere.uAtmosphereDirectionalColor.w, 1.0));
  float Occlusion = 1.0 - Transmittance;
  vec3 Inscattering = uAtmosphere.uAtmosphereHeightFogColor.rgb * Occlusion
    + uAtmosphere.uAtmosphereDirectionalColor.rgb * Directional * Occlusion;
  return SceneColor * Transmittance + Inscattering;
}

// ── Froxel volume sampling ────────────────────────────────────────────────────────────────────

// The integrated column at a world position: `rgb` = accumulated inscattering, `a` = transmittance.
vec4 AtmosphereSampleFroxelIntegrated(sampler3D FroxelIntegrated, vec3 WorldPos)
{
  if (uAtmosphere.uAtmosphereFroxelParams.w <= 0.0)
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  vec3 Eye = uAtmosphere.uAtmosphereCameraPosition.xyz;
  vec3 Delta = WorldPos - Eye;
  float ViewDepth = dot(Delta, normalize(uAtmosphere.uAtmosphereCameraForward.xyz));
  float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
  float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
  if (!(ViewDepth > NearZ))
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  float Depth = max(uAtmosphere.uAtmosphereFroxelGrid.z, 1.0);
  float W = AtmosphereFroxelDepthCoordinate(NearZ, FarZ, Depth, ViewDepth);
  vec4 Clip = uAtmosphere.uAtmosphereViewProj * vec4(WorldPos, 1.0);
  if (!(Clip.w > 1.0e-6))
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  vec2 Uv = clamp((Clip.xy / Clip.w) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  return texture(FroxelIntegrated, vec3(Uv, W));
}

// The full fogged surface. THE MEDIUM IS APPLIED EXACTLY ONCE, which is the entire difference between
// "clear air with depth" and "the whole frame behind a sheet of milk":
//
//   - INSIDE the Froxel volume every voxel already evaluates the SAME height-fog density the analytic
//     integral uses (`AtmosphereFroxelScatter`: `Fog.x * exp(-Fog.y * (y - Fog.z))`, gated by the fog's
//     start distance and by the CSM), and the integrate pass turns it into `rgb = in-scatter`,
//     `a = transmittance` along the exact view ray. Compositing that and THEN running the analytic
//     height-fog integral over the same metres counts one column of air TWICE: the transmittances multiply
//     (`0.4 * 0.4 = 0.16`) and the two in-scatter terms add, so a scene that should be crisp 20 m away
//     comes out bright, low-contrast and washed out -- the "透明白膜" symptom, and it gets worse the higher
//     the sun's illuminance is because both terms are lit by it.
//   - BEYOND the volume's far plane (or with the volume disabled) the analytic integral IS the medium.
//
// A sky pixel (Reverse-Z depth == 0) gets nothing: the sky pass already carries its own aerial perspective.
vec3 AtmosphereCompositeFog(vec3 SceneColor, vec3 WorldPos, vec4 Froxel, float RawDepth)
{
  if (!(RawDepth > 0.0))
  {
    return SceneColor;
  }

  const bool  bVolume   = uAtmosphere.uAtmosphereFroxelParams.w > 0.0;
  const float VolumeFar = uAtmosphere.uAtmosphereFroxelParams.y;
  const vec3  Volumetric = SceneColor * clamp(Froxel.a, 0.0, 1.0) + max(Froxel.rgb, vec3(0.0));

  // The volume owns the pixels it covers -- one medium, one integration.
  if (bVolume && length(WorldPos - uAtmosphere.uAtmosphereCameraPosition.xyz) <= VolumeFar)
  {
    return Volumetric;
  }

  // Past the volume (or without one): the analytic aerial perspective, and never a second copy of it.
  return AtmosphereApplyHeightFog(bVolume && VolumeFar > 0.0 ? Volumetric : SceneColor, WorldPos);
}
)glsl";

/// @brief `#version 450` + `KAtmosphereLutGlsl` + `KAtmosphereGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a consumer stage: the two snippets share the mapping / physics
/// functions by TEXT, so a kernel that calls `AtmosphereSkyViewUv` and one that calls
/// `AtmosphereSampleFroxelIntegrated` can never disagree about the atlas layout.
[[nodiscard]] inline std::string BuildAtmosphereGlsl(std::string_view Body)
{
	std::string Source;
	Source.reserve(std::strlen(KAtmosphereLutGlsl) + std::strlen(KAtmosphereGlsl) + Body.size() + 16u);
	Source += "#version 450\n";
	Source += KAtmosphereLutGlsl;
	Source += KAtmosphereGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
