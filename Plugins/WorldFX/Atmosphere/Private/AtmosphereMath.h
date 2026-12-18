/// @file
/// @brief The CPU half of the atmosphere mechanism: the deterministic reference implementation of every
///        formula the GPU half runs (transmittance, Henyey-Greenstein phase, the exact analytic height
///        fog, the Froxel slice mapping and the texel-snapped 4-cascade PSSM fit).
///
/// Why a CPU mirror at all:
///   - A shader can only be graded against something. These functions are that something: `MahoSandbox`
///     installs `Atmosphere.dll` with NO device and asserts the physics (`T(zenith) > T(horizon)`, the
///     ozone green notch, `integral(HG) == 1`, the horizontal-ray fog limit as `dy -> 0`), while
///     `MahoRHIDemo` asserts the GPU LUTs reproduce the same TRENDS. If the two halves ever disagree the
///     sandbox says so instead of a screenshot looking "a bit off".
///   - A cook / server process has no `IRHI`. The cascade fit and the fog integral are pure value math,
///     so the whole lighting rig can be authored, validated and exported headlessly.
///
/// Nothing here allocates and nothing throws: every function is `noexcept` value plumbing.
#pragma once

#include <Atmosphere/IAtmosphere.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace Maho::AtmosphereDetail
{

/// @brief `pi` (kept local so this header depends on nothing but `<cmath>` + the public contract).
inline constexpr float KPi = 3.14159265358979323846f;

/// @brief The 32-step midpoint optical depth the `TransmittanceLUT` bakes, per channel.
///
/// The ray starts at `r = Rg + AltitudeKm` on the `+Y` axis with the given cos-zenith, and is integrated
/// to the FIRST intersection: the ground when the planet blocks it (the physically important case -- a
/// sunset's warmth is the ground-shadowed path), the top of the atmosphere otherwise.
[[nodiscard]] inline FVec3 ComputeTransmittance(const FAtmosphereParams& Params, float AltitudeKm,
	float CosZenith) noexcept
{
	const float Rg = (std::max)(Params.PlanetRadiusKm, 1.0f);
	const float Rt = (std::max)(Params.AtmosphereRadiusKm, Rg + 1.0f);
	const float R  = Rg + (std::max)(AltitudeKm, 0.0f);
	const float Mu = (std::max)(-1.0f, (std::min)(CosZenith, 1.0f));

	// |origin + t*dir| = radius  ->  t^2 + 2*t*(R*Mu) + (R^2 - radius^2) = 0
	const float B    = R * Mu;
	const float Disc = B * B - (R * R - Rt * Rt);
	if (!(Disc >= 0.0f))
	{
		return FVec3{ 1.0f, 1.0f, 1.0f };
	}
	float Length = -B + std::sqrt(Disc);
	const float DiscGround = B * B - (R * R - Rg * Rg);
	if (B < 0.0f && DiscGround >= 0.0f)
	{
		const float ToGround = -B - std::sqrt(DiscGround);
		if (ToGround > 0.0f && ToGround < Length)
		{
			Length = ToGround;
		}
	}
	if (!(Length > 0.0f))
	{
		return FVec3{ 1.0f, 1.0f, 1.0f };
	}

	constexpr std::uint32_t KSteps = 32;
	const float             Step   = Length / static_cast<float>(KSteps);
	const float             RayleighScale = (Params.RayleighScaleHeightKm > 0.0f)
		? Params.RayleighScaleHeightKm
		: KAtmosphereRayleighScaleHeightKm;
	const float             MieScale = (Params.MieScaleHeightKm > 0.0f) ? Params.MieScaleHeightKm
																		 : KAtmosphereMieScaleHeightKm;

	FVec3 Optical{ 0.0f, 0.0f, 0.0f };
	for (std::uint32_t Index = 0; Index < KSteps; ++Index)
	{
		const float T   = (static_cast<float>(Index) + 0.5f) * Step;
		// |origin + t*dir|^2 with origin on the +Y axis and |dir| = 1.
		const float Sq  = (std::max)(T * T + 2.0f * T * B + R * R, 0.0f);
		const float Altitude = std::sqrt(Sq) - Rg;
		const float SafeAltitude = (std::max)(Altitude, 0.0f);
		const float RayleighDensity = std::exp(-SafeAltitude / RayleighScale);
		const float MieDensity = std::exp(-SafeAltitude / MieScale);
		// The ozone layer is a TENT centered on 25 km with a 15 km half width.
		const float OzoneTent = (std::max)(
			1.0f - std::fabs(Altitude - KAtmosphereOzoneCenterKm) / KAtmosphereOzoneHalfWidthKm, 0.0f);

		const FVec3 SigmaR = Params.RayleighScattering * RayleighDensity;
		const FVec3 SigmaM = FVec3{ Params.MieExtinction, Params.MieExtinction, Params.MieExtinction }
			* MieDensity;
		const FVec3 SigmaO = Params.OzoneAbsorption * OzoneTent;
		Optical += (SigmaR + SigmaM + SigmaO) * Step;
	}

	return FVec3{ std::exp(-Optical.X), std::exp(-Optical.Y), std::exp(-Optical.Z) };
}

/// @brief The normalized Henyey-Greenstein phase `(1-g^2) / (4*pi*(1+g^2-2g*cos)^1.5)`.
///
/// The integral over the sphere is exactly `1` for every `|g| < 1` -- that is what makes it a phase
/// function instead of an arbitrary glow curve, and it is what the sandbox asserts by quadrature.
[[nodiscard]] inline float HenyeyGreenstein(float CosTheta, float G) noexcept
{
	const float Anisotropy = (std::max)(-0.99f, (std::min)(G, 0.99f));
	const float G2         = Anisotropy * Anisotropy;
	const float Cos        = (std::max)(-1.0f, (std::min)(CosTheta, 1.0f));
	const float Denom      = (std::max)(1.0f + G2 - 2.0f * Anisotropy * Cos, 1.0e-6f);
	return (1.0f - G2) / (4.0f * KPi * std::pow(Denom, 1.5f));
}

/// @brief The exact optical depth of `rho0 * exp(-k*(y - yref))` along `[Eye, WorldPos]`.
///
/// `rho0 * d * (1 - exp(-k*dy)) / (k*dy)`, evaluated in three numerical bands because the expression is
/// treacherous at BOTH ends of its domain:
///   - `|x| < 1e-4` (the plan's guard): `1 - x/2 + x^2/6`. This is the limit of the expression, and it is
///     what keeps a perfectly horizontal ray (`dy == 0`, the most common camera pose in a game) from
///     becoming `0/0`. It is not cosmetic -- without it the fog is NaN the moment a player looks level.
///   - `|x| < 1e-2`: the four-term series. `1 - exp(-x)` loses precision to CANCELLATION here (both
///     operands are ~1 and the difference is ~1e-4, so a float keeps barely two digits), which shows up
///     as a ~3e-4 relative seam in the density. The series is exact to `x^5/720 = 1e-13` at the cutoff.
///   - otherwise: the closed form, where the subtraction is harmless.
[[nodiscard]] inline float HeightFogOpticalDepth(const FHeightFogParams& Fog, FVec3 Eye,
	FVec3 WorldPos) noexcept
{
	const FVec3  Delta   = WorldPos - Eye;
	const float  Distance = Delta.Length();
	if (!(Distance > 0.0f))
	{
		return 0.0f;
	}
	const float K     = (std::max)(Fog.HeightFalloff, 0.0f);
	const float Rho0  = (std::max)(Fog.BaseDensity, 0.0f) * std::exp(-K * (Eye.Y - Fog.ReferenceHeight));
	const float X     = K * Delta.Y;
	const float AbsX  = std::fabs(X);
	float       Factor = 0.0f;
	if (AbsX < 1.0e-4f)
	{
		Factor = 1.0f - 0.5f * X + X * X / 6.0f;
	}
	else if (AbsX < 1.0e-2f)
	{
		Factor = 1.0f - 0.5f * X + X * X / 6.0f - X * X * X / 24.0f + X * X * X * X / 120.0f;
	}
	else
	{
		Factor = (1.0f - std::exp(-X)) / X;
	}
	return Rho0 * Distance * Factor;
}

/// @brief `ComputeHeightFogCpu`: the transmittance, the inscattering and the scalar optical depth.
[[nodiscard]] inline FHeightFogSample ComputeHeightFog(const FHeightFogParams& Fog, FVec3 Eye,
	FVec3 WorldPos) noexcept
{
	FHeightFogSample Sample{};
	const FVec3      Delta    = WorldPos - Eye;
	const float      Distance = Delta.Length();
	if (!(Distance > 1.0e-4f))
	{
		return Sample;
	}

	// The fog starts at `StartDistance`: integrate from there, so `T` is exactly 1 inside the bubble.
	const float Start = (std::max)(0.0f, (std::min)(Fog.StartDistance, Distance));
	FVec3       Begin = Eye + (Delta / Distance) * Start;
	const float Tau   = HeightFogOpticalDepth(Fog, Begin, WorldPos);
	const float Transmittance = (std::max)(std::exp(-Tau), 1.0f - (std::max)(0.0f, (std::min)(
		Fog.MaxOpacity, 1.0f)));

	Sample.OpticalDepth = Tau;
	Sample.Transmittance = FVec3{ Transmittance, Transmittance, Transmittance };

	const float Occlusion = 1.0f - Transmittance;
	const FVec3 Ray       = Delta / Distance;
	FVec3       LightDirection = Fog.SunDirection;
	if (!(LightDirection.LengthSq() > 1.0e-8f))
	{
		LightDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	LightDirection = LightDirection.Normalized();
	const float CosTheta = (std::max)(0.0f, Ray.Dot(LightDirection));
	const float Directional = std::pow(CosTheta,
		(std::max)(Fog.DirectionalInscatteringExponent, 1.0f));

	Sample.Inscattering = Fog.InscatteringColor * Occlusion
		+ Fog.DirectionalInscatteringColor * (Directional * Occlusion);
	return Sample;
}

/// @brief Slice boundary `Slice` of the exponential Froxel depth allocation, in meters.
[[nodiscard]] inline float FroxelSliceDistance(const FFroxelFogConfig& Config, float Slice) noexcept
{
	const float Near = (std::max)(Config.NearMeters, 1.0e-3f);
	const float Far  = (std::max)(Config.FarMeters, Near * 1.001f);
	const float Count = (std::max)(static_cast<float>(Config.GridDepth), 1.0f);
	const float Ratio = Far / Near;
	return Near * std::pow(Ratio, (std::max)(0.0f, (std::min)(Slice, Count)) / Count);
}

/// @brief A view distance -> the CONTINUOUS slice coordinate (`0 .. GridDepth`), the mirror of the GLSL.
[[nodiscard]] inline float FroxelSliceCoordinate(const FFroxelFogConfig& Config, float Distance) noexcept
{
	const float Near = (std::max)(Config.NearMeters, 1.0e-3f);
	const float Far  = (std::max)(Config.FarMeters, Near * 1.001f);
	const float Count = (std::max)(static_cast<float>(Config.GridDepth), 1.0f);
	const float Ratio = Far / Near;
	return std::log((std::max)(Distance, Near) / Near) / std::log(Ratio) * Count;
}

/// @brief A view distance -> the NORMALIZED slice `w` (`0..1`, texel-centre aligned) the volume is
///        sampled at. The mirror of the GLSL `AtmosphereFroxelDepthCoordinate`.
[[nodiscard]] inline float FroxelDepthCoordinate(const FFroxelFogConfig& Config, float Distance) noexcept
{
	const float Count = (std::max)(static_cast<float>(Config.GridDepth), 1.0f);
	const float Slice = FroxelSliceCoordinate(Config, Distance);
	return (std::max)((std::min)((Slice + 0.5f) / Count, 1.0f - (0.5f / Count)), 0.5f / Count);
}


// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 1D -- the Camera Aerial Perspective volume's distance mapping (the CPU mirror of
// `AtmosphereAerialPerspectiveW` / `AtmosphereAerialPerspectiveWeight` in KAtmosphereLutGlsl.glsl).
//
// UE 5.6 `SkyAtmosphereCommon.ush:65-108`: the volume addresses distance with the SQUARE ROOT of the
// normalised depth (`NonLinW = sqrt(tDepth / TotalDepth)`), and fades the first two slices in with
// `saturate(NonLinSlice^2 * 2)` plus a 1 cm `saturate(tDepth * 1e5)` fade-out. Everything is a function
// of the RAY DISTANCE in metres, so it is independent of the projection / depth convention.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `W` texture coordinate of the AP volume for a camera distance (`m`).
[[nodiscard]] inline float AerialPerspectiveW(float DistanceMeters, float StartDepthKm,
	float SliceLengthKm, float DepthResolution) noexcept
{
	return AtmosphereAerialPerspectiveW(DistanceMeters, StartDepthKm, SliceLengthKm, DepthResolution);
}

/// @brief The near-fade weight the AP sample is scaled by (UE `SkyAtmosphereCommon.ush:64-66`).
[[nodiscard]] inline float AerialPerspectiveWeight(float DistanceMeters, float StartDepthKm,
	float SliceLengthKm, float DepthResolution) noexcept
{
	return AtmosphereAerialPerspectiveWeight(DistanceMeters, StartDepthKm, SliceLengthKm, DepthResolution);
}

/// @brief The full CPU mapping result for one camera distance (`m`).
[[nodiscard]] inline FAerialPerspectiveMapping ComputeAerialPerspectiveMapping(float DistanceMeters,
	const FAerialPerspectiveConfig& Config) noexcept
{
	FAerialPerspectiveMapping Mapping{};
	const float Resolution   = (std::max)(static_cast<float>(Config.GridDepth), 1.0f);
	const float SliceLength  = (std::max)(Config.DepthSliceLengthKm, 0.001f);
	const float StartDepth   = (std::max)(Config.StartDepthKm, 0.0f);
	const float TotalDepthKm = SliceLength * Resolution;
	const float TDepthKm     = (std::max)(DistanceMeters * 0.001f - StartDepth, 0.0f);
	const float LinearW      = (std::max)((std::min)(TDepthKm / (std::max)(TotalDepthKm, 1.0e-4f), 1.0f), 0.0f);
	const float NonLinearW   = std::sqrt(LinearW);
	Mapping.TDepthKm       = TDepthKm;
	Mapping.TotalDepthKm   = TotalDepthKm;
	Mapping.LinearW        = LinearW;
	Mapping.NonLinearW     = NonLinearW;
	Mapping.NonLinearSlice = NonLinearW * Resolution;
	Mapping.Weight         = AerialPerspectiveWeight(DistanceMeters, Config.StartDepthKm,
		Config.DepthSliceLengthKm, Resolution);
	return Mapping;
}

/// @brief The three LUT mappings, mirrored from `KAtmosphereLutGlsl` so a CPU test can address a LUT.
[[nodiscard]] inline void TransmittanceUv(float AltitudeKm, float CosZenith, float& OutU,
	float& OutV) noexcept
{
	const float Span = (std::max)(KAtmosphereTopRadiusKm - KAtmospherePlanetRadiusKm, 1.0e-3f);
	const float H    = (std::max)(0.0f, (std::min)(AltitudeKm / Span, 1.0f));
	const float C    = (std::max)(-1.0f, (std::min)(CosZenith, 1.0f));
	const float Sign = (C > 0.0f) ? 1.0f : ((C < 0.0f) ? -1.0f : 0.0f);
	OutU = std::sqrt(H);
	OutV = 0.5f + 0.5f * Sign * std::sqrt(std::fabs(C));
}

[[nodiscard]] inline void SkyViewUv(FVec3 Direction, float& OutU, float& OutV) noexcept
{
	FVec3 Unit = Direction.Normalized();
	if (!(Unit.LengthSq() > 1.0e-8f))
	{
		Unit = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const float C    = (std::max)(-1.0f, (std::min)(Unit.Y, 1.0f));
	const float Sign = (C > 0.0f) ? 1.0f : ((C < 0.0f) ? -1.0f : 0.0f);
	const float Azimuth = std::atan2(Unit.Z, Unit.X);
	OutU = Azimuth / (2.0f * KPi) + 0.5f;
	OutV = 0.5f + 0.5f * Sign * std::sqrt(std::fabs(C));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The 4-cascade PSSM fit (log-linear splits + LIGHT-SPACE TEXEL SNAPPING + symmetric depth clamp)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief UE 5.6's `DepthRangeClamp`: the FLOOR on a cascade's orthographic depth range (`m`).
///
/// `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059` (`SetupWholeSceneProjection`):
/// @code
///     // Limit how small the depth range can be for smaller cascades
///     // This is needed for shadow modes like subsurface shadows which need depth information
///     // outside of the smaller cascade depth range
///     //@todo - expose this value to the ini
///     const float DepthRangeClamp = 5000;
///     MaxSubjectZ = FMath::Max(MaxSubjectZ, DepthRangeClamp);
///     MinSubjectZ = FMath::Min(MinSubjectZ, -DepthRangeClamp);
/// @endcode
/// Two facts decide how it lands here, and both are `[原文]`:
///   1. It is HARD-CODED in UE, with the source itself asking for an ini hook that was never added
///      (`:1056`), and no `r.Shadow.*` CVar carries it (the full CVar table is report §3.6). Maho
///      therefore hard-codes it too -- no `FCsmConfig` knob is invented for a value UE does not expose.
///   2. It is a LOWER bound, never an upper one: `max(+Radius, +Clamp)` / `min(-Radius, -Clamp)` can
///      only WIDEN a small cascade (a `32 m` cascade keeps a `100 m` deep slab, so casters and receivers
///      just outside its own `2*Radius` still have depth), and leaves a large cascade (`Radius > Clamp`)
///      exactly at `+/-Radius`. It never shrinks anything.
/// The number is CENTIMETRES in UE because that is UE's world unit. Maho's world unit is the METRE
/// (`FAtmosphereFrameDesc::CameraPosition` is documented as "world meters", and
/// `FCsmConfig::MaxShadowDistance == 400` is UE's `40000 cm`), so the same physical constant is
/// `5000 cm = 50 m` -- report §6.2 换算点 8: `DepthRangeClamp_maho = 50 m / unitScale`, `unitScale = 1`.
/// It is an empirical constant, NOT a camera-dependent magic number: do not re-tune it per scene
/// (report 附录 A 第 4 条).
inline constexpr float KCsmDepthRangeClamp = 50.0f;

/// @brief Transforms a point by a matrix (`M * vec4(p, 1)`), returning the homogeneous result.
[[nodiscard]] inline FVec4 TransformPoint(const FMat4& Matrix, FVec3 Point) noexcept
{
	return FVec4{
		Matrix.At(0, 0) * Point.X + Matrix.At(1, 0) * Point.Y + Matrix.At(2, 0) * Point.Z
			+ Matrix.At(3, 0),
		Matrix.At(0, 1) * Point.X + Matrix.At(1, 1) * Point.Y + Matrix.At(2, 1) * Point.Z
			+ Matrix.At(3, 1),
		Matrix.At(0, 2) * Point.X + Matrix.At(1, 2) * Point.Y + Matrix.At(2, 2) * Point.Z
			+ Matrix.At(3, 2),
		Matrix.At(0, 3) * Point.X + Matrix.At(1, 3) * Point.Y + Matrix.At(2, 3) * Point.Z
			+ Matrix.At(3, 3)
	};
}

/// @brief A standard (`[0, 1]`, `Less`) orthographic projection -- NOT Reverse-Z, because a light matrix
///        has no reason to spend its precision on the near plane.
///
/// `NearZ` / `FarZ` are VIEW-SPACE DEPTHS (`d = -z_view`, i.e. the RH `FMat4::LookAt` "distance in front
/// of the eye"), and `NearZ` MAY BE NEGATIVE: an orthographic light projection legitimately puts its near
/// plane BEHIND the light's eye once the cascade's depth slab is clamped symmetrically (a `Radius = 1 m`
/// cascade with `KCsmDepthRangeClamp = 50 m` has `NearZ = 2 - 50 = -48`). An orthographic projection is
/// affine in `z`, so a negative near is exact -- clamping it to `0` would silently cut away half of the
/// clamped depth slab and break the very symmetry the clamp exists to create, which is why there is no
/// `max(NearZ, 0)` here.
///
/// The z row is the Maho-convention twin of UE's `FShadowProjectionMatrix(MinZ, MaxZ, WAxis)`
/// (`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1703-1712`), whose z row is the Reversed-Z
/// map `clip.z = (MaxZ - z)/(MaxZ - MinZ)` in LIGHT-SPACE `z` (origin at the cascade's sphere centre).
/// Maho compares `Less` and this routine takes view DEPTH `d = EyeDistance + z`, so the same two planes
/// enter as `NearZ = EyeDistance + MinZ` / `FarZ = EyeDistance + MaxZ` and the row becomes the complement
/// `clip.z = (d - NearZ)/(FarZ - NearZ)`, i.e. `(z - MinZ)/(MaxZ - MinZ)`, with `clip.w = 1`.
[[nodiscard]] inline FMat4 MakeOrtho(float HalfWidth, float HalfHeight, float NearZ, float FarZ) noexcept
{
	const float SafeHalfWidth  = (HalfWidth > 1.0e-4f) ? HalfWidth : 1.0e-4f;
	const float SafeHalfHeight = (HalfHeight > 1.0e-4f) ? HalfHeight : 1.0e-4f;
	// `FarZ - NearZ` is the depth slab, and the ONLY caller makes it `2 * max(Radius, KCsmDepthRangeClamp)`
	// (`NearPlane` / `FarPlane` in `ComputeCsmCascades`), which is `>= 2 * 50 m > 0` because `Radius >= 1e-3`
	// is already enforced when the cascade sphere is built. So the range can be divided by without a
	// degenerate-case fallback.
	const float DepthRange = FarZ - NearZ;

	FMat4 Result{};
	Result.At(0, 0) = 1.0f / SafeHalfWidth;
	Result.At(1, 1) = 1.0f / SafeHalfHeight;
	Result.At(2, 2) = -1.0f / DepthRange;
	Result.At(3, 2) = -NearZ / DepthRange;
	Result.At(3, 3) = 1.0f;
	return Result;
}

/// @brief Builds a world-space plane (`xyz` = inward unit normal, `w` = offset) from three points.
///
/// The orientation is resolved by testing the fourth point (a known interior point): a plane that faces
/// away from the frustum centre is flipped. This is exact and has no case analysis to get wrong.
[[nodiscard]] inline FVec4 MakePlane(FVec3 A, FVec3 B, FVec3 C, FVec3 Interior) noexcept
{
	FVec3 Normal = (B - A).Cross(C - A);
	if (Normal.LengthSq() > 1.0e-12f)
	{
		Normal = Normal.Normalized();
	}
	else
	{
		Normal = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	float Offset = -Normal.Dot(A);
	if (Normal.Dot(Interior) + Offset < 0.0f)
	{
		Normal = FVec3{ -Normal.X, -Normal.Y, -Normal.Z };
		Offset = -Offset;
	}
	return FVec4{ Normal.X, Normal.Y, Normal.Z, Offset };
}

/// @brief `ComputeCsmCascades`: log-linear PSSM splits + a light-space TEXEL-SNAPPED orthographic fit
///        whose depth slab is symmetrically clamped to a `KCsmDepthRangeClamp` floor (UE's
///        `DepthRangeClamp`, `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1053-1059`).
[[nodiscard]] inline bool ComputeCsmCascades(const FMat4& CameraView, float FovYRadians, float Aspect,
	float NearZ, float FarZ, FVec3 SunDirection, const FCsmConfig& Config,
	std::span<FCsmCascadeData> OutCascades) noexcept
{
	const std::uint32_t Count = (std::min)(Config.CascadeCount, KCsmMaxCascades);
	if (Count == 0u || OutCascades.size() < static_cast<std::size_t>(Count))
	{
		return false;
	}
	if (!(FovYRadians > 0.01f) || !(FovYRadians < (KPi - 0.01f)) || !(Aspect > 0.0f))
	{
		return false;
	}
	if (!(NearZ > 0.0f) || !(FarZ > NearZ + 1.0e-3f))
	{
		return false;
	}
	FVec3 Sun = SunDirection.Normalized();
	if (!(Sun.LengthSq() > 0.5f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const std::uint32_t Resolution = (std::max)(Config.ShadowMapResolution, 16u);

	// ── The camera basis and eye position, recovered from the orthonormal view matrix ──────────────
	const FVec3 Right{ CameraView.At(0, 0), CameraView.At(1, 0), CameraView.At(2, 0) };
	const FVec3 Up{ CameraView.At(0, 1), CameraView.At(1, 1), CameraView.At(2, 1) };
	const FVec3 Back{ CameraView.At(0, 2), CameraView.At(1, 2), CameraView.At(2, 2) };
	const FVec3 Forward = FVec3{ -Back.X, -Back.Y, -Back.Z };
	const FVec3 Translation{ CameraView.At(3, 0), CameraView.At(3, 1), CameraView.At(3, 2) };
	const FVec3 Eye = FVec3{ -Right.Dot(Translation), -Up.Dot(Translation), -Back.Dot(Translation) };

	const float TanHalfFovY = std::tan(0.5f * FovYRadians);
	const float TanHalfFovX = TanHalfFovY * Aspect;
	float       MaxDistance = (std::max)(NearZ + 1.0f, (std::min)(Config.MaxShadowDistance, FarZ));
	if (!(MaxDistance > NearZ + 1.0e-2f))
	{
		MaxDistance = FarZ;
	}

	// ── Log-linear (practical split) distances ────────────────────────────────────────────────────
	const float Lambda = (std::max)(0.0f, (std::min)(Config.SplitLambda, 1.0f));
	float       Splits[KCsmMaxCascades + 1u] = {};
	Splits[0] = NearZ;
	for (std::uint32_t Index = 1; Index <= Count; ++Index)
	{
		const float Ratio = static_cast<float>(Index) / static_cast<float>(Count);
		const float LogSplit = NearZ * std::pow(MaxDistance / NearZ, Ratio);
		const float LinearSplit = NearZ + (MaxDistance - NearZ) * Ratio;
		const float Blended = Lambda * LogSplit + (1.0f - Lambda) * LinearSplit;
		Splits[Index] = (std::max)(Blended, Splits[Index - 1u] + 1.0e-3f);
	}
	Splits[Count] = (std::max)(Splits[Count], MaxDistance);

	// ── One fit per cascade ───────────────────────────────────────────────────────────────────────
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const float SplitNear = Splits[Index];
		const float SplitFar  = Splits[Index + 1u];

		FVec3 Corners[8];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const float Distance = (Side == 0u) ? SplitNear : SplitFar;
			const FVec3 Center = Eye + Forward * Distance;
			const float HalfHeight = Distance * TanHalfFovY;
			const float HalfWidth  = Distance * TanHalfFovX;
			const FVec3 Left  = Center - Right * HalfWidth;
			const FVec3 RightEdge = Center + Right * HalfWidth;
			Corners[Side * 4u + 0u] = Left - Up * HalfHeight;
			Corners[Side * 4u + 1u] = RightEdge - Up * HalfHeight;
			Corners[Side * 4u + 2u] = RightEdge + Up * HalfHeight;
			Corners[Side * 4u + 3u] = Left + Up * HalfHeight;
		}

		FVec3 Center{ 0.0f, 0.0f, 0.0f };
		for (const FVec3& Corner : Corners)
		{
			Center += Corner;
		}
		Center = Center * 0.125f;

		float Radius = 0.0f;
		for (const FVec3& Corner : Corners)
		{
			Radius = (std::max)(Radius, (Corner - Center).Length());
		}
		Radius = (std::max)(Radius, 1.0e-3f);

		// ── TEXEL SNAPPING: quantize the light-space centre to WHOLE shadow texels ─────────────────
		//
		// The orthographic box is centred on `LightCenter` in light space and spans `+/- Radius`, so a
		// world point's shadow texel is `(x_light - center_light)/(2*Radius) * Resolution`. Rounding
		// `center_light` to a multiple of `2*Radius/Resolution` therefore makes a sub-texel camera move
		// leave the matrix BIT-IDENTICAL, which is the difference between a shadow that swims and one
		// that is rock steady.
		const FVec3 LightUp = (std::fabs(Sun.Y) > 0.99f) ? FVec3{ 0.0f, 0.0f, 1.0f }
														 : FVec3{ 0.0f, 1.0f, 0.0f };
		const float WorldTexelSize = (2.0f * Radius) / static_cast<float>(Resolution);

		// A pure rotation light view (eye at `Sun * d`, looking at the origin) only to MEASURE the centre.
		const FMat4 LightRotation = FMat4::LookAt(Sun * (Radius * 4.0f + 1.0f), FVec3{ 0.0f, 0.0f, 0.0f },
			LightUp);
		const FVec4 CenterLight = TransformPoint(LightRotation, Center);
		const float SnappedX = std::floor(CenterLight.X / WorldTexelSize + 0.5f) * WorldTexelSize;
		const float SnappedY = std::floor(CenterLight.Y / WorldTexelSize + 0.5f) * WorldTexelSize;

		// Rebuild the world-space centre from the snapped light-space pair: the rotation is orthonormal,
		// so its inverse is its transpose (row 0/1 of the light basis are the snapped axes).
		const FVec3 LightRowX{ LightRotation.At(0, 0), LightRotation.At(1, 0), LightRotation.At(2, 0) };
		const FVec3 LightRowY{ LightRotation.At(0, 1), LightRotation.At(1, 1), LightRotation.At(2, 1) };
		const FVec3 LightRowZ{ LightRotation.At(0, 2), LightRotation.At(1, 2), LightRotation.At(2, 2) };
		const FVec3 SnappedCenter = LightRowX * (SnappedX - CenterLight.X)
			+ LightRowY * (SnappedY - CenterLight.Y) + Center;

		// ── The final light view: from just outside the bounding sphere towards the snapped centre ────
		//
		// The eye point stays at `Radius + 1.0f`. It is NOT pushed out to `max(Radius + 1, 300)` to buy
		// depth: UE 5.6 keeps the light view a PURE ROTATION (`TranslatedWorldToView = WorldToLight *
		// FaceMatrix`, `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1030`) and puts the whole
		// depth range in the projection instead (`:1090-1093`). Pushing the eye back was a stand-in for
		// the clamp below; with the clamp in place it is gone for good.
		const float EyeDistance = Radius + 1.0f;
		const FMat4 LightView = FMat4::LookAt(SnappedCenter + Sun * EyeDistance, SnappedCenter, LightUp);

		// ── The symmetric depth-range clamp (UE's `DepthRangeClamp`) ─────────────────────────────────
		//
		// UE 5.6 first derives the cascade's light-space z extents from the bounding sphere and then
		// clamps them around the sphere centre:
		//   MaxSubjectZ = transform(SubjectBounds.Origin).Z + SphereRadius          `:1032`
		//   MinSubjectZ = max(MaxSubjectZ - 2 * SphereRadius, MinLightW)            `:1033`
		//   MaxSubjectZ = min(MaxSubjectZ, MaxDistanceToCastInLightW)               `:1034`
		//   MaxSubjectZ = max(MaxSubjectZ,  DepthRangeClamp)                        `:1058`
		//   MinSubjectZ = min(MinSubjectZ, -DepthRangeClamp)                        `:1059`
		// A directional-light CSM has `SubjectBounds.Origin = FVector::ZeroVector`
		// (`Engine/Source/Runtime/Engine/Private/Components/DirectionalLightComponent.cpp:531`), so
		// `transform(Origin).Z == 0` and `MinLightW` / `MaxDistanceToCastInLightW` are far outside any
		// cascade (`.../DirectionalLightComponent.cpp:1164, 1167`): the pre-clamp pair is exactly
		// `MaxSubjectZ = +Radius`, `MinSubjectZ = -Radius`. Hence, in light space with the origin at the
		// sphere centre:
		//   MaxZ = max(+Radius, +DepthRangeClamp),  MinZ = min(-Radius, -DepthRangeClamp)
		// -- report §3.1/§3.2's closed form. This is a FLOOR, not a ceiling: taking `max` of the far
		// plane and `min` of the near plane can only ENLARGE a small cascade's depth slab (`Radius < 50 m`
		// gets the full `100 m`), and a `Radius > 50 m` cascade keeps `+/-Radius` untouched. No cascade is
		// ever narrowed.
		//
		// ONLY THE PROJECTION'S z ROW MOVES. UE's clamp feeds the two planes into
		// `FShadowProjectionMatrix(MinSubjectZ, MaxSubjectZ, WAxis)` (`ShadowSetup.cpp:1058-1059,
		// 1090-1091`), whose z row is `clip.z = (MaxZ - z)/(MaxZ - MinZ)`
		// (`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1703-1712`);
		// `TranslatedWorldToView` (`:1030`) is not touched by it. The `LightView` above is built BEFORE
		// these planes and never sees them, which is the same separation.
		//
		// Maho's light view puts the sphere centre at VIEW DEPTH `EyeDistance` (RH `-Z` forward), so the
		// light-space plane `Z` is the view-depth plane `EyeDistance + Z`, which is what `MakeOrtho`'s
		// `NearZ`/`FarZ` mean. `Radius = 32 m` therefore yields the view-depth slab `[-17, +83]` (i.e.
		// `[-50, +50] m` around the sphere centre, `100 m` wide -- the floor), while `Radius = 64 m` is
		// already above the floor and keeps its own `[+1, +129]` (`[-64, +64] m`, unshrunk).
		const float MinZ = (std::min)(-Radius, -KCsmDepthRangeClamp);
		const float MaxZ = (std::max)(Radius, KCsmDepthRangeClamp);
		const float NearPlane = EyeDistance + MinZ;
		const float FarPlane  = EyeDistance + MaxZ;
		const FMat4 Projection = MakeOrtho(Radius, Radius, NearPlane, FarPlane);

		FCsmCascadeData& Cascade = OutCascades[Index];
		Cascade.LightViewProj = Projection * LightView;

		// The six world-space frustum planes, faces-of-the-box order: near, far, left, right, bottom, top.
		const FVec3 Interior = Center;
		Cascade.Planes[0] = MakePlane(Corners[0], Corners[1], Corners[2], Interior);
		Cascade.Planes[1] = MakePlane(Corners[4], Corners[5], Corners[6], Interior);
		Cascade.Planes[2] = MakePlane(Corners[0], Corners[3], Corners[7], Interior);
		Cascade.Planes[3] = MakePlane(Corners[1], Corners[5], Corners[6], Interior);
		Cascade.Planes[4] = MakePlane(Corners[0], Corners[4], Corners[5], Interior);
		Cascade.Planes[5] = MakePlane(Corners[3], Corners[2], Corners[6], Interior);

		const float Fade = (std::max)(0.0f, (std::min)(Config.FadeFraction, 0.5f));
		const float BlendStart = SplitFar - (SplitFar - SplitNear) * Fade;
		Cascade.SplitNearFar = FVec4{ SplitNear, SplitFar, WorldTexelSize, BlendStart };
	}

	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2B.2 -- the volumetric-fog three-piece CPU reference half
//
// Three functions the GPU passes mirror EXACTLY, because a fog volume cannot be graded by eye:
//   - `FroxelViewRay` / `ComputeFroxelReprojection`: the temporal resolve's voxel -> previous-frame
//     mapping (the thing a ghost, a smear or a teleport artefact comes from);
//   - `LocalLightWindow` / `LocalLightCone` / `EvaluateLocalLight`: the local light injection;
//   - `Maho::AtmosphereHaltonZJitterCpu` (public header): the per-frame sub-slice stratification.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The world-space view ray of one Froxel voxel (the mirror of the GLSL `AtmosphereViewRay`).
///
/// The NDC is built from the voxel INDEX exactly as the scatter kernel builds it (`y` is not flipped:
/// the minus on `CameraUp` is the Vulkan Y-down conversion), so a CPU test and the GPU kernel address the
/// same ray for the same voxel.
[[nodiscard]] inline FVec3 FroxelViewRay(const FAtmosphereFrameDesc& Frame, std::uint32_t VoxelX,
	std::uint32_t VoxelY, const FFroxelFogConfig& Config) noexcept
{
	const float Width  = static_cast<float>((std::max)(Config.GridWidth, 1u));
	const float Height = static_cast<float>((std::max)(Config.GridHeight, 1u));
	const float NdcX = 2.0f * (static_cast<float>(VoxelX) + 0.5f) / Width - 1.0f;
	const float NdcY = 2.0f * (static_cast<float>(VoxelY) + 0.5f) / Height - 1.0f;
	const FVec3 Ray = Frame.CameraForward
		+ Frame.CameraRight * (NdcX * (std::max)(Frame.TanHalfFovX, 1.0e-4f))
		- Frame.CameraUp * (NdcY * (std::max)(Frame.TanHalfFovY, 1.0e-4f));
	return Ray.Normalized();
}

/// @brief The world position a Froxel voxel's centre maps to (`m`), at the slice's midpoint depth.
[[nodiscard]] inline FVec3 FroxelVoxelWorldPosition(const FAtmosphereFrameDesc& Frame,
	const FFroxelFogConfig& Config, std::uint32_t VoxelX, std::uint32_t VoxelY,
	std::uint32_t VoxelZ) noexcept
{
	const float Z0 = FroxelSliceDistance(Config, static_cast<float>(VoxelZ));
	const float Z1 = FroxelSliceDistance(Config, static_cast<float>(VoxelZ) + 1.0f);
	const float ZCenter = 0.5f * (Z0 + Z1);
	return Frame.CameraPosition + FroxelViewRay(Frame, VoxelX, VoxelY, Config) * ZCenter;
}

/// @brief The temporal resolve's reprojection of one voxel into the PREVIOUS frame.
///
/// @param PrevViewProj The previous frame's world -> clip. The exact expression the GPU evaluates:
///        `uv = (PrevViewProj * vec4(World, 1)).xy / w * 0.5 + 0.5`, and the previous frame's LINEAR view
///        distance is `w` (a Reverse-Z perspective projection makes `w == -z_view`), which the slice
///        mapping turns into a `w` texture coordinate.
///
/// @note `bValid == false` (an off-screen / behind-the-camera / outside-the-slice-range reprojection)
///       makes the kernel ADOPT THE CURRENT FRAME. That is the whole reason a camera cut cannot ghost.
[[nodiscard]] inline FFroxelReprojection ComputeFroxelReprojection(const FAtmosphereFrameDesc& Frame,
	const FFroxelFogConfig& Config, const FMat4& PrevViewProj, std::uint32_t VoxelX, std::uint32_t VoxelY,
	std::uint32_t VoxelZ) noexcept
{
	FFroxelReprojection Result{};

	const std::uint32_t GridWidth  = (std::max)(Config.GridWidth, 1u);
	const std::uint32_t GridHeight = (std::max)(Config.GridHeight, 1u);
	const std::uint32_t GridDepth  = (std::max)(Config.GridDepth, 1u);
	const std::uint32_t ClampedX = (std::min)(VoxelX, GridWidth - 1u);
	const std::uint32_t ClampedY = (std::min)(VoxelY, GridHeight - 1u);
	const std::uint32_t ClampedZ = (std::min)(VoxelZ, GridDepth - 1u);

	const FVec3 Ray = FroxelViewRay(Frame, ClampedX, ClampedY, Config);
	const float Z0 = FroxelSliceDistance(Config, static_cast<float>(ClampedZ));
	const float Z1 = FroxelSliceDistance(Config, static_cast<float>(ClampedZ) + 1.0f);
	Result.ViewDepth     = 0.5f * (Z0 + Z1);
	Result.WorldPosition = Frame.CameraPosition + Ray * Result.ViewDepth;

	const FVec4 Clip = TransformPoint(PrevViewProj, Result.WorldPosition);
	if (!(Clip.W > 1.0e-4f))
	{
		return Result;
	}
	Result.HistoryUv.X = (Clip.X / Clip.W) * 0.5f + 0.5f;
	Result.HistoryUv.Y = (Clip.Y / Clip.W) * 0.5f + 0.5f;
	Result.HistorySliceCoordinate = FroxelSliceCoordinate(Config, Clip.W);
	Result.HistoryDepthCoordinate = FroxelDepthCoordinate(Config, Clip.W);
	Result.bValid = Result.HistoryUv.X >= 0.0f && Result.HistoryUv.X <= 1.0f
		&& Result.HistoryUv.Y >= 0.0f && Result.HistoryUv.Y <= 1.0f
		&& Result.HistorySliceCoordinate >= 0.0f
		&& Result.HistorySliceCoordinate <= static_cast<float>(GridDepth);
	return Result;
}

/// @brief The local light distance window `(1 - (d/R)^4)^2 / max(d^2, 1e-4)`, `0` outside `Radius`.
[[nodiscard]] inline float LocalLightWindow(FVec3 Delta, float Radius) noexcept
{
	const float Squared    = Delta.LengthSq();
	const float SafeRadius = (std::max)(Radius, 1.0e-4f);
	const float Normalized = Squared / (SafeRadius * SafeRadius);
	const float Window     = (std::max)(1.0f - Normalized * Normalized, 0.0f);
	return (Window * Window) / (std::max)(Squared, 1.0e-4f);
}

/// @brief The local light cone mask (linear from the outer half angle to the inner one; `1` for a point).
[[nodiscard]] inline float LocalLightCone(FVec3 Delta, FVec3 Direction, float CosInner, float CosOuter,
	bool bSpotLight) noexcept
{
	if (!bSpotLight)
	{
		return 1.0f;
	}
	const float Length2 = Delta.LengthSq();
	if (!(Length2 > 1.0e-8f))
	{
		return 1.0f;
	}
	const FVec3 Unit = Delta / std::sqrt(Length2);
	FVec3 Axis = Direction.Normalized();
	if (!(Axis.LengthSq() > 1.0e-8f))
	{
		Axis = FVec3{ 0.0f, -1.0f, 0.0f };
	}
	const float CosTheta = Unit.Dot(Axis);
	return (std::max)(0.0f, (std::min)((CosTheta - CosOuter) / (std::max)(CosInner - CosOuter, 1.0e-4f),
		1.0f));
}

/// @brief The full CPU reference of one local light's contribution at one world position.
[[nodiscard]] inline FAtmosphereLocalLightSample EvaluateLocalLight(const FAtmosphereLocalLightDesc& Light,
	FVec3 WorldPosition, FVec3 EyeWorld, float AnisotropyG) noexcept
{
	FAtmosphereLocalLightSample Sample{};
	const FVec3 Delta   = WorldPosition - Light.Position;
	const float Squared = Delta.LengthSq();
	const float Radius  = (std::max)(Light.Radius, 1.0e-4f);
	if (!(Squared < Radius * Radius))
	{
		return Sample; // outside the influence radius: exactly zero
	}

	// The phase's reference direction is `dot(view-ray, towards-light)`, the SAME convention the sun
	// in-scatter uses (`dot(Direction, SunVector)` in the scatter kernel).
	const FVec3 ViewRay = WorldPosition - EyeWorld;
	FVec3 ToLight = -Delta;
	const float ToLightLength2 = ToLight.LengthSq();
	if (!(ToLightLength2 > 1.0e-8f))
	{
		return Sample; // the sample sits ON the light: no direction, no phase, no contribution
	}
	ToLight = ToLight / std::sqrt(ToLightLength2);
	FVec3 Ray = ViewRay.Normalized();
	if (!(Ray.LengthSq() > 1.0e-8f))
	{
		Ray = FVec3{ 0.0f, 0.0f, -1.0f };
	}

	Sample.Attenuation = LocalLightWindow(Delta, Radius);
	const float CosInner = std::cos((std::max)((std::min)(Light.InnerConeAngleRad, KPi), 0.0f));
	const float CosOuter = std::cos((std::max)((std::min)(Light.OuterConeAngleRad, KPi), 0.0f));
	Sample.Cone = LocalLightCone(Delta, Light.Direction, CosInner, CosOuter, Light.bSpotLight);
	Sample.CosTheta = Ray.Dot(ToLight);
	Sample.Phase = HenyeyGreenstein(Sample.CosTheta, AnisotropyG);
	Sample.bInside = Sample.Cone > 0.0f;

	const float Weight = Sample.Attenuation * Sample.Cone * Sample.Phase
		* (std::max)(Light.ProjectionWeight, 0.0f) * (std::max)(Light.Intensity, 0.0f);
	Sample.Inscattering = Light.Color * Weight;
	return Sample;
}

/// @brief The CPU packer of the four `FAtmosphereLocalLightGpu` rows (a thin forwarder).
///
/// The packing itself lives in the PUBLIC header (`Maho::AtmospherePackLocalLight`) because it IS the
/// descriptor <-> SSBO ABI, and a device-less consumer has to be able to reproduce it byte for byte.
[[nodiscard]] inline FAtmosphereLocalLightGpu PackLocalLight(const FAtmosphereLocalLightDesc& Light) noexcept
{
	return AtmospherePackLocalLight(Light);
}


} // namespace Maho::AtmosphereDetail
