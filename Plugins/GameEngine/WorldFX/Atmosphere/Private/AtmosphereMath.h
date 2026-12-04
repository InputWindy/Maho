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
	const float Anisotropy = (std::max)(-0.999f, (std::min)(G, 0.999f));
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
// The 4-cascade PSSM fit (log-linear splits + LIGHT-SPACE TEXEL SNAPPING)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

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
[[nodiscard]] inline FMat4 MakeOrtho(float HalfWidth, float HalfHeight, float NearZ, float FarZ) noexcept
{
	const float SafeHalfWidth  = (HalfWidth > 1.0e-4f) ? HalfWidth : 1.0e-4f;
	const float SafeHalfHeight = (HalfHeight > 1.0e-4f) ? HalfHeight : 1.0e-4f;
	const float SafeNear = (NearZ > 0.0f) ? NearZ : 0.0f;
	const float SafeFar  = (FarZ > SafeNear + 1.0e-4f) ? FarZ : (SafeNear + 1.0f);

	FMat4 Result{};
	Result.At(0, 0) = 1.0f / SafeHalfWidth;
	Result.At(1, 1) = 1.0f / SafeHalfHeight;
	Result.At(2, 2) = -1.0f / (SafeFar - SafeNear);
	Result.At(3, 2) = -SafeNear / (SafeFar - SafeNear);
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

/// @brief `ComputeCsmCascades`: log-linear PSSM splits + a light-space TEXEL-SNAPPED orthographic fit.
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

		// The final light view: from just outside the bounding sphere towards the snapped centre.
		const float EyeDistance = Radius + 1.0f;
		const FMat4 LightView = FMat4::LookAt(SnappedCenter + Sun * EyeDistance, SnappedCenter, LightUp);
		const float NearPlane = 0.05f;
		const float FarPlane  = EyeDistance + Radius + 1.0f;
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

} // namespace Maho::AtmosphereDetail
