/// @file
/// @brief The plugin-internal CPU reference: the periodic Perlin / Worley kernels the GPU bake mirrors, the
///        clamped-and-resolved configuration, the density function and the sun-ray integral.
///
/// Why this file exists at all, given that the light model lives in the public header: the PUBLIC header can
/// only carry what a consumer (and `MahoSandbox`) needs to grade the physics WITHOUT the DLL -- Beer-Powder,
/// the dual-lobe HG, the multiple-scattering sum, the height envelope, the shell intersection and the Bayer
/// schedule. Everything here is the module's own machinery:
///
///   1. **The periodic noise kernels.** `CloudPerlin3D` / `CloudWorleyFbm3D` / `CloudValueNoise2D` are the
///      exact expression trees of the GLSL bake kernels in `VolumetricCloudShaders.h`, including the
///      `mod(cell, period)` wrap that makes every asset a seamless infinite tile. Because the CPU can
///      therefore reproduce any BAKED TEXEL bit for bit, `MahoRHIDemo` can fetch texels back off the GPU and
///      compare them against this reference -- a real GPU-vs-CPU agreement check rather than a "the dispatch
///      did not crash" check.
///
///   2. **The clamp/resolve step.** `ResolveConfig` is where a nonsensical configuration (an inverted layer,
///      a zero tile, a 4000-step march) is repaired ONCE, so no downstream expression has to defend itself.
///
///   3. **The density function and the sun-ray integral.** `CloudDensityAtCpu` and
///      `CloudIntegrateShadowRayCpu` are the CPU mirrors of the shaders' `CloudDensityAt` / the shadow
///      dispatch, which is what lets a probe grade one shadow texel on the host.
///
/// NOTE on the plan's file list: the six public CPU references (`EvaluateBeerPowderCpu`,
/// `EvaluateMultiScatteringCpu`, `EvaluateDualLobeHgCpu`, `EvaluateCloudHeightProfileCpu`,
/// `ComputeRaySphereShellIntersectionCpu`, `ComputeBayer4x4OffsetCpu`) are DEFINED `inline` in
/// `Public/VolumetricCloud/IVolumetricCloud.h` -- a public header is the only place `MahoSandbox` can reach
/// them without linking `VolumetricCloud.lib`, and defining them twice would be two expression trees
/// pretending to be one. They are RE-EXPORTED below, so the names are visible from this header exactly as
/// the plan asks, with a single source of truth.
#pragma once

#include <VolumetricCloud/IVolumetricCloud.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::CloudDetail
{

// ── The plan's CPU references, re-exported (defined inline in the public header) ────────────────────
using Maho::CloudBayerRankCpu;
using Maho::CloudHeightRampsCpu;
using Maho::ComputeBayer4x4OffsetCpu;
using Maho::ComputeRaySphereShellIntersectionCpu;
using Maho::EvaluateBeerPowderCpu;
using Maho::EvaluateCloudHeightProfileCpu;
using Maho::EvaluateDualLobeHgCpu;
using Maho::EvaluateMultiScatteringCpu;
using Maho::FCloudBayerOffset;
using Maho::FCloudHeightRamps;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen seeds / frequencies of the three baked assets
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Seed of the base-shape volume (fixed so the bake is deterministic across processes).
inline constexpr std::uint32_t KCloudBaseShapeSeed = 0x9E3779B9u;

/// @brief Seed of the detail volume.
inline constexpr std::uint32_t KCloudDetailSeed = 0x68BC21EBu;

/// @brief Seed of the weather map.
inline constexpr std::uint32_t KCloudWeatherSeed = 0x02E5BE93u;

/// @brief The base-shape tile's first Worley frequency (`4 / 8 / 16` cells across the 64^3 tile).
inline constexpr std::int32_t KCloudBaseShapeFrequency = 4;

/// @brief The detail tile's first Worley frequency (`8 / 16 / 32` cells across the 32^3 tile).
inline constexpr std::int32_t KCloudDetailFrequency = 8;

/// @brief The weather map's first value-noise frequency (`4` cells across the 256^2 tile).
inline constexpr std::int32_t KCloudWeatherFrequency = 4;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The periodic noise kernels (the GLSL bake's expression tree, operation for operation)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The integer `mod` the shader's `CloudWrapCell` uses (`((c % p) + p) % p`).
[[nodiscard]] inline constexpr std::int32_t CloudWrapCellCpu(std::int32_t Cell,
	std::int32_t Period) noexcept
{
	const std::int32_t SafePeriod = (Period > 0) ? Period : 1;
	return ((Cell % SafePeriod) + SafePeriod) % SafePeriod;
}

/// @brief The 32-bit avalanche both sides use (`x ^= x >> 16; x *= 0x7feb352d; ...`).
[[nodiscard]] inline constexpr std::uint32_t CloudHashUintCpu(std::uint32_t X) noexcept
{
	X ^= X >> 16;
	X *= 0x7FEB352Du;
	X ^= X >> 15;
	X *= 0x846CA68Bu;
	X ^= X >> 16;
	return X;
}

/// @brief A hash word -> `[0, 1]` float (24 significand bits, so the shader and the CPU agree exactly).
[[nodiscard]] inline constexpr float CloudHashFloatCpu(std::uint32_t Hash) noexcept
{
	return static_cast<float>(Hash & 0x00FFFFFFu) / 16777215.0f;
}

/// @brief The lattice hash of one (already wrapped) cell.
[[nodiscard]] inline constexpr std::uint32_t CloudCellHashCpu(std::int32_t X, std::int32_t Y,
	std::int32_t Z, std::uint32_t Seed) noexcept
{
	return CloudHashUintCpu(static_cast<std::uint32_t>(X) * 0x9E3779B1u
		^ static_cast<std::uint32_t>(Y) * 0x85EBCA77u
		^ static_cast<std::uint32_t>(Z) * 0xC2B2AE3Du ^ Seed);
}

/// @brief The three jitter channels of one cell (`[0, 1)^3`).
[[nodiscard]] inline FVec3 CloudCellJitterCpu(std::int32_t X, std::int32_t Y, std::int32_t Z,
	std::uint32_t Seed) noexcept
{
	const std::uint32_t H = CloudCellHashCpu(X, Y, Z, Seed);
	return FVec3{ CloudHashFloatCpu(H), CloudHashFloatCpu(CloudHashUintCpu(H ^ 0x68BC21EBu)),
		CloudHashFloatCpu(CloudHashUintCpu(H ^ 0x02E5BE93u)) };
}

/// @brief The 12 edge gradients of the classic Perlin field, selected by `hash % 12`.
///
/// NOT normalised on purpose: `normalize` would go through a reciprocal square root, and the shader's
/// `inversesqrt` is not bit-identical to the CPU's `1 / sqrt` on every driver. The 12 edge vectors are
/// exact rationals on both sides, so the two fields agree to the last float.
[[nodiscard]] inline FVec3 CloudGradientCpu(std::uint32_t Hash) noexcept
{
	static constexpr std::array<FVec3, 12> KGradients{ FVec3{ 1.0f, 1.0f, 0.0f }, FVec3{ -1.0f, 1.0f, 0.0f },
		FVec3{ 1.0f, -1.0f, 0.0f }, FVec3{ -1.0f, -1.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 1.0f },
		FVec3{ -1.0f, 0.0f, 1.0f }, FVec3{ 1.0f, 0.0f, -1.0f }, FVec3{ -1.0f, 0.0f, -1.0f },
		FVec3{ 0.0f, 1.0f, 1.0f }, FVec3{ 0.0f, -1.0f, 1.0f }, FVec3{ 0.0f, 1.0f, -1.0f },
		FVec3{ 0.0f, -1.0f, -1.0f } };
	return KGradients[Hash % 12u];
}

/// @brief Periodic 3D Perlin noise in roughly `[-1, 1]` (quintic fade, 8 hash-wrapped corners).
///
/// The periodicity lives in `CloudWrapCellCpu`: the corner at lattice `Period` hashes to the SAME cell as the
/// corner at `0`, so `CloudPerlin3D(0, P) == CloudPerlin3D(P, P)` exactly -- the tile is a true torus and a
/// repeated sample has no seam.
[[nodiscard]] inline float CloudPerlin3D(FVec3 P, std::int32_t Period, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(P.X);
	const float FloorY = std::floor(P.Y);
	const float FloorZ = std::floor(P.Z);
	const std::int32_t BaseX = static_cast<std::int32_t>(FloorX);
	const std::int32_t BaseY = static_cast<std::int32_t>(FloorY);
	const std::int32_t BaseZ = static_cast<std::int32_t>(FloorZ);

	const FVec3 Frac{ P.X - FloorX, P.Y - FloorY, P.Z - FloorZ };
	// The quintic fade `6t^5 - 15t^4 + 10t^3`: C2-continuous, so the lattice leaves no crease.
	const auto Fade = [](float T) noexcept { return T * T * T * (T * (T * 6.0f - 15.0f) + 10.0f); };
	const float Ux = Fade(Frac.X);
	const float Uy = Fade(Frac.Y);
	const float Uz = Fade(Frac.Z);

	float Sum = 0.0f;
	for (std::int32_t Corner = 0; Corner < 8; ++Corner)
	{
		const std::int32_t Ox = Corner & 1;
		const std::int32_t Oy = (Corner >> 1) & 1;
		const std::int32_t Oz = (Corner >> 2) & 1;

		const std::uint32_t Hash = CloudCellHashCpu(CloudWrapCellCpu(BaseX + Ox, Period),
			CloudWrapCellCpu(BaseY + Oy, Period), CloudWrapCellCpu(BaseZ + Oz, Period), Seed);
		const FVec3 Gradient = CloudGradientCpu(Hash);

		const FVec3 Delta{ Frac.X - static_cast<float>(Ox), Frac.Y - static_cast<float>(Oy),
			Frac.Z - static_cast<float>(Oz) };
		const float Weight = ((Ox != 0) ? Ux : (1.0f - Ux)) * ((Oy != 0) ? Uy : (1.0f - Uy))
			* ((Oz != 0) ? Uz : (1.0f - Uz));
		Sum += Gradient.Dot(Delta) * Weight;
	}
	return Sum;
}

/// @brief Periodic 3D Worley (cellular) F1 distance, in `[0, ~1.75]`.
///
/// The 27 neighbours are hashed AFTER the wrap, which is what makes a point at `Period - 1e-4` see the same
/// cells as a point at `0`: the two tiles are the same field, so the volume is one seamless 3D torus.
[[nodiscard]] inline float CloudWorley3D(FVec3 P, std::int32_t Period, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(P.X);
	const float FloorY = std::floor(P.Y);
	const float FloorZ = std::floor(P.Z);
	const std::int32_t BaseX = static_cast<std::int32_t>(FloorX);
	const std::int32_t BaseY = static_cast<std::int32_t>(FloorY);
	const std::int32_t BaseZ = static_cast<std::int32_t>(FloorZ);
	const FVec3 Frac{ P.X - FloorX, P.Y - FloorY, P.Z - FloorZ };

	float Best = 1.0e9f;
	for (std::int32_t Oz = -1; Oz <= 1; ++Oz)
	{
		for (std::int32_t Oy = -1; Oy <= 1; ++Oy)
		{
			for (std::int32_t Ox = -1; Ox <= 1; ++Ox)
			{
				const FVec3 Jitter = CloudCellJitterCpu(CloudWrapCellCpu(BaseX + Ox, Period),
					CloudWrapCellCpu(BaseY + Oy, Period), CloudWrapCellCpu(BaseZ + Oz, Period), Seed);
				const float Dx = static_cast<float>(Ox) - Frac.X + Jitter.X;
				const float Dy = static_cast<float>(Oy) - Frac.Y + Jitter.Y;
				const float Dz = static_cast<float>(Oz) - Frac.Z + Jitter.Z;
				const float DistanceSq = Dx * Dx + Dy * Dy + Dz * Dz;
				if (DistanceSq < Best)
				{
					Best = DistanceSq;
				}
			}
		}
	}
	return std::sqrt((Best > 0.0f) ? Best : 0.0f);
}

/// @brief `1 - F1` clamped: `1` at a cell centre, `0` on a cell boundary (the "cloud blob" reading).
[[nodiscard]] inline float CloudWorleyBlob3D(FVec3 P, std::int32_t Period, std::uint32_t Seed) noexcept
{
	return 1.0f - CloudSaturate(CloudWorley3D(P, Period, Seed));
}

/// @brief One periodic Worley FBM: three octaves at `F0`, `2 F0`, `4 F0` (`0.625 / 0.25 / 0.125`).
[[nodiscard]] inline float CloudWorleyFbm3D(FVec3 Uv, std::int32_t F0, std::uint32_t Seed) noexcept
{
	const std::int32_t F1 = F0 * 2;
	const std::int32_t F2 = F0 * 4;
	return 0.625f
			* CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F0), Uv.Y * static_cast<float>(F0),
				  Uv.Z * static_cast<float>(F0) }, F0, Seed)
		+ 0.25f
			* CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F1), Uv.Y * static_cast<float>(F1),
				  Uv.Z * static_cast<float>(F1) }, F1, Seed)
		+ 0.125f
			* CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F2), Uv.Y * static_cast<float>(F2),
				  Uv.Z * static_cast<float>(F2) }, F2, Seed);
}

/// @brief Periodic 2D value noise in `[0, 1]` (bilinear + smoothstep, hash-wrapped lattice).
[[nodiscard]] inline float CloudValueNoise2D(FVec2 P, std::int32_t Period, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(P.X);
	const float FloorY = std::floor(P.Y);
	const std::int32_t BaseX = static_cast<std::int32_t>(FloorX);
	const std::int32_t BaseY = static_cast<std::int32_t>(FloorY);
	const float FracX = P.X - FloorX;
	const float FracY = P.Y - FloorY;
	const float Ux = FracX * FracX * (3.0f - 2.0f * FracX);
	const float Uy = FracY * FracY * (3.0f - 2.0f * FracY);

	const auto At = [Period, Seed](std::int32_t X, std::int32_t Y) noexcept
	{
		return CloudHashFloatCpu(
			CloudCellHashCpu(CloudWrapCellCpu(X, Period), CloudWrapCellCpu(Y, Period), 0, Seed));
	};

	const float V00 = At(BaseX, BaseY);
	const float V10 = At(BaseX + 1, BaseY);
	const float V01 = At(BaseX, BaseY + 1);
	const float V11 = At(BaseX + 1, BaseY + 1);
	const float Bottom = V00 + (V10 - V00) * Ux;
	const float Top = V01 + (V11 - V01) * Ux;
	return Bottom + (Top - Bottom) * Uy;
}

/// @brief The three-octave periodic 2D FBM the weather map is built from (`0.5 / 0.25 / 0.125`).
[[nodiscard]] inline float CloudFbm2D(FVec2 Uv, std::int32_t F0, std::uint32_t Seed) noexcept
{
	const float A = CloudValueNoise2D(
		FVec2{ Uv.X * static_cast<float>(F0), Uv.Y * static_cast<float>(F0) }, F0, Seed);
	const std::int32_t F1 = F0 * 2;
	const float B = CloudValueNoise2D(
		FVec2{ Uv.X * static_cast<float>(F1), Uv.Y * static_cast<float>(F1) }, F1, Seed ^ 0x68BC21EBu);
	const std::int32_t F2 = F0 * 4;
	const float C = CloudValueNoise2D(
		FVec2{ Uv.X * static_cast<float>(F2), Uv.Y * static_cast<float>(F2) }, F2, Seed ^ 0x02E5BE93u);
	return 0.5f * A + 0.25f * B + 0.125f * C;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The three baked assets, texel for texel (the GPU bake's CPU oracle)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The base-shape field at an arbitrary tile coordinate (`Uv` in `[0, 1)^3` = one 64^3 tile).
///
/// `R` = the Perlin field dilated by the Worley FBM (the cumulus silhouette), `G / B / A` = the three
/// Worley octaves at `4 / 8 / 16` cells across the tile.
[[nodiscard]] inline FVec4 CloudBaseShapeAtUvCpu(FVec3 Uv) noexcept
{
	const std::int32_t F0 = KCloudBaseShapeFrequency;
	const FVec3        P0{ Uv.X * static_cast<float>(F0), Uv.Y * static_cast<float>(F0),
		   Uv.Z * static_cast<float>(F0) };

	const float Perlin = CloudSaturate(0.5f + 0.5f * CloudPerlin3D(P0, F0, KCloudBaseShapeSeed));
	const std::int32_t F1 = F0 * 2;
	const float        Octave0 = CloudWorleyBlob3D(P0, F0, KCloudBaseShapeSeed);
	const float        Octave1 = CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F1),
			   Uv.Y * static_cast<float>(F1), Uv.Z * static_cast<float>(F1) }, F1, KCloudBaseShapeSeed);
	const std::int32_t F2 = F0 * 4;
	const float        Octave2 = CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F2),
			   Uv.Y * static_cast<float>(F2), Uv.Z * static_cast<float>(F2) }, F2, KCloudBaseShapeSeed);

	// The Schneider dilate: the Perlin is remapped through the Worley FBM it must swell into a cumulus.
	const float ShapeFbm = 0.625f * Octave0 + 0.25f * Octave1 + 0.125f * Octave2;
	const float Shape = CloudRemapCpu(Perlin, ShapeFbm - 1.0f, 1.0f, 0.0f, 1.0f);
	return FVec4{ Shape, Octave0, Octave1, Octave2 };
}

/// @brief The detail-erosion field at an arbitrary tile coordinate (`Uv` in `[0, 1)^3` = one 32^3 tile).
[[nodiscard]] inline FVec4 CloudDetailAtUvCpu(FVec3 Uv) noexcept
{
	const std::int32_t F0 = KCloudDetailFrequency;
	const float        Octave0 = CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F0),
			   Uv.Y * static_cast<float>(F0), Uv.Z * static_cast<float>(F0) }, F0, KCloudDetailSeed);
	const std::int32_t F1 = F0 * 2;
	const float        Octave1 = CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F1),
			   Uv.Y * static_cast<float>(F1), Uv.Z * static_cast<float>(F1) }, F1, KCloudDetailSeed);
	const std::int32_t F2 = F0 * 4;
	const float        Octave2 = CloudWorleyBlob3D(FVec3{ Uv.X * static_cast<float>(F2),
			   Uv.Y * static_cast<float>(F2), Uv.Z * static_cast<float>(F2) }, F2, KCloudDetailSeed);

	const float Fbm = 0.625f * Octave0 + 0.25f * Octave1 + 0.125f * Octave2;
	return FVec4{ Fbm, Octave0, Octave1, Octave2 };
}

/// @brief The weather field at an arbitrary tile coordinate (`Uv` in `[0, 1)^2` = one 256^2 tile).
///
/// `R` = coverage (`0.04..0.96`, so a frame always has both clear sky and an opaque core), `G` = rain /
/// absorption, `B` = cloud type (stratus .. cumulonimbus), `A` = spare.
[[nodiscard]] inline FVec4 CloudWeatherAtUvCpu(FVec2 Uv) noexcept
{
	const std::int32_t F0 = KCloudWeatherFrequency;
	const float CoverageNoise = CloudFbm2D(Uv, F0, KCloudWeatherSeed);
	const float Coverage = CloudRemapCpu(CoverageNoise, 0.10f, 0.62f, 0.04f, 0.96f);

	const float AbsorptionNoise = CloudFbm2D(Uv, F0, KCloudWeatherSeed ^ 0x7F4A7C15u);
	const float Absorption = CloudRemapCpu(AbsorptionNoise, 0.18f, 0.70f, 0.05f, 0.95f);

	const float TypeNoise = CloudValueNoise2D(FVec2{ Uv.X * 2.0f, Uv.Y * 2.0f }, 2,
		KCloudWeatherSeed ^ 0x1B56C4E9u);
	const float CloudType = CloudSaturate(CloudRemapCpu(TypeNoise, 0.15f, 0.85f, 0.0f, 1.0f));
	return FVec4{ Coverage, Absorption, CloudType, 1.0f };
}

/// @brief Quantises one channel the way an `R8G8B8A8_UNorm` store does (`round(v * 255)`).
[[nodiscard]] inline std::uint8_t CloudQuantizeUnorm8(float Value) noexcept
{
	const float Scaled = CloudSaturate(Value) * 255.0f + 0.5f;
	const int   Rounded = static_cast<int>(Scaled);
	return static_cast<std::uint8_t>((Rounded < 0) ? 0 : ((Rounded > 255) ? 255 : Rounded));
}

/// @brief One BAKED base-shape texel (the exact value `Cloud.BakeVolume` mode 0 stores there).
[[nodiscard]] inline FVec4 CloudBaseShapeTexelCpu(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Z) noexcept
{
	const float Res = static_cast<float>(KCloudBaseShapeResolution);
	return CloudBaseShapeAtUvCpu(FVec3{ (static_cast<float>(X) + 0.5f) / Res,
		(static_cast<float>(Y) + 0.5f) / Res, (static_cast<float>(Z) + 0.5f) / Res });
}

/// @brief One BAKED detail texel.
[[nodiscard]] inline FVec4 CloudDetailTexelCpu(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Z) noexcept
{
	const float Res = static_cast<float>(KCloudDetailResolution);
	return CloudDetailAtUvCpu(FVec3{ (static_cast<float>(X) + 0.5f) / Res,
		(static_cast<float>(Y) + 0.5f) / Res, (static_cast<float>(Z) + 0.5f) / Res });
}

/// @brief One BAKED weather texel.
[[nodiscard]] inline FVec4 CloudWeatherTexelCpu(std::uint32_t X, std::uint32_t Y) noexcept
{
	const float Res = static_cast<float>(KCloudWeatherMapResolution);
	return CloudWeatherAtUvCpu(FVec2{ (static_cast<float>(X) + 0.5f) / Res,
		(static_cast<float>(Y) + 0.5f) / Res });
}

/// @brief Fills `Out` (`64^3 * 4` bytes) with the whole base-shape volume.
[[nodiscard]] inline bool BuildBaseShapeNoiseCpu(std::span<std::uint8_t> Out) noexcept
{
	const std::size_t Texels = static_cast<std::size_t>(KCloudBaseShapeResolution)
		* KCloudBaseShapeResolution * KCloudBaseShapeResolution;
	if (Out.size() < Texels * KCloudNoiseTexelBytes)
	{
		return false;
	}
	std::size_t Cursor = 0;
	for (std::uint32_t Z = 0; Z < KCloudBaseShapeResolution; ++Z)
	{
		for (std::uint32_t Y = 0; Y < KCloudBaseShapeResolution; ++Y)
		{
			for (std::uint32_t X = 0; X < KCloudBaseShapeResolution; ++X)
			{
				const FVec4 Value = CloudBaseShapeTexelCpu(X, Y, Z);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.X);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.Y);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.Z);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.W);
			}
		}
	}
	return true;
}

/// @brief Fills `Out` (`32^3 * 4` bytes) with the whole detail volume.
[[nodiscard]] inline bool BuildDetailNoiseCpu(std::span<std::uint8_t> Out) noexcept
{
	const std::size_t Texels = static_cast<std::size_t>(KCloudDetailResolution) * KCloudDetailResolution
		* KCloudDetailResolution;
	if (Out.size() < Texels * KCloudNoiseTexelBytes)
	{
		return false;
	}
	std::size_t Cursor = 0;
	for (std::uint32_t Z = 0; Z < KCloudDetailResolution; ++Z)
	{
		for (std::uint32_t Y = 0; Y < KCloudDetailResolution; ++Y)
		{
			for (std::uint32_t X = 0; X < KCloudDetailResolution; ++X)
			{
				const FVec4 Value = CloudDetailTexelCpu(X, Y, Z);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.X);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.Y);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.Z);
				Out[Cursor++] = CloudQuantizeUnorm8(Value.W);
			}
		}
	}
	return true;
}

/// @brief Fills `Out` (`256^2 * 4` bytes) with the whole weather map.
[[nodiscard]] inline bool BuildWeatherMapCpu(std::span<std::uint8_t> Out) noexcept
{
	const std::size_t Texels = static_cast<std::size_t>(KCloudWeatherMapResolution)
		* KCloudWeatherMapResolution;
	if (Out.size() < Texels * KCloudNoiseTexelBytes)
	{
		return false;
	}
	std::size_t Cursor = 0;
	for (std::uint32_t Y = 0; Y < KCloudWeatherMapResolution; ++Y)
	{
		for (std::uint32_t X = 0; X < KCloudWeatherMapResolution; ++X)
		{
			const FVec4 Value = CloudWeatherTexelCpu(X, Y);
			Out[Cursor++] = CloudQuantizeUnorm8(Value.X);
			Out[Cursor++] = CloudQuantizeUnorm8(Value.Y);
			Out[Cursor++] = CloudQuantizeUnorm8(Value.Z);
			Out[Cursor++] = CloudQuantizeUnorm8(Value.W);
		}
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The resolved configuration (everything invalid repaired ONCE)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The clamped configuration plus the derived constants the frame block is filled from.
struct FResolvedCloudParams
{
	/// @brief The clamped copy of the caller's configuration.
	FCloudConfig Config{};

	/// @brief Thickness of the layer, metres (`>= 50`).
	float Thickness = 1200.0f;

	/// @brief Planet centre Y (`-PlanetRadius`).
	float PlanetCenterY = -100000.0f;

	/// @brief Radius of the shell's inner surface (`PlanetRadius + LayerBottomY`).
	float InnerRadius = 101200.0f;

	/// @brief Radius of the shell's outer surface (`PlanetRadius + LayerTopY`).
	float OuterRadius = 102400.0f;

	/// @brief `1 / Thickness`, what the shader maps a radius through.
	float InvThickness = 1.0f / 1200.0f;

	/// @brief The normalised wind direction.
	FVec2 WindDirection{ 1.0f, 0.0f };

	/// @brief `true` when the caller's configuration had to be repaired (logged once on `Initialize`).
	bool bClamped = false;
};

/// @brief Repairs a configuration: an inverted layer, a zero tile, an absurd step count, a NaN wind.
[[nodiscard]] inline FResolvedCloudParams ResolveConfig(const FCloudConfig& In) noexcept
{
	FResolvedCloudParams Out{};
	FCloudConfig         Config = In;
	bool                 bClamped = false;

	const auto ClampFloat = [&bClamped](float Value, float Min, float Max) noexcept
	{
		if (!(Value == Value))
		{
			bClamped = true;
			return Min;
		}
		if (Value < Min)
		{
			bClamped = true;
			return Min;
		}
		if (Value > Max)
		{
			bClamped = true;
			return Max;
		}
		return Value;
	};

	Config.LayerBottomY = ClampFloat(Config.LayerBottomY, -50000.0f, 50000.0f);
	Config.LayerTopY = ClampFloat(Config.LayerTopY, Config.LayerBottomY + 50.0f,
		Config.LayerBottomY + 20000.0f);
	Config.PlanetRadius = ClampFloat(Config.PlanetRadius, 1000.0f, 100000000.0f);
	Config.BaseShapeTileMetres = ClampFloat(Config.BaseShapeTileMetres, 100.0f, 200000.0f);
	Config.DetailTileMetres = ClampFloat(Config.DetailTileMetres, 10.0f, 50000.0f);
	Config.WeatherTileMetres = ClampFloat(Config.WeatherTileMetres, 500.0f, 1000000.0f);
	Config.DetailErosionStrength = ClampFloat(Config.DetailErosionStrength, 0.0f, 1.0f);
	Config.CoverageBias = ClampFloat(Config.CoverageBias, -1.0f, 1.0f);
	Config.DensityScale = ClampFloat(Config.DensityScale, 0.0f, 10.0f);
	Config.Absorption = ClampFloat(Config.Absorption, 0.0f, 10.0f);
	Config.WindSpeed = ClampFloat(Config.WindSpeed, -500.0f, 500.0f);
	Config.AmbientStrength = ClampFloat(Config.AmbientStrength, 0.0f, 1.0f);
	Config.PowderStrength = ClampFloat(Config.PowderStrength, 0.0f, 1.0f);
	Config.Exposure = ClampFloat(Config.Exposure, 0.0f, 64.0f);
	Config.MaxMarchDistance = ClampFloat(Config.MaxMarchDistance, 200.0f, 200000.0f);
	Config.HistoryClampStrength = ClampFloat(Config.HistoryClampStrength, 0.0f, 1.0f);
	Config.ShadowWorldSize = ClampFloat(Config.ShadowWorldSize, 100.0f, 200000.0f);

	std::uint32_t Steps = (Config.StepCount < 16u)
		? 16u
		: ((Config.StepCount > 256u) ? 256u : Config.StepCount);
	if (Steps != Config.StepCount)
	{
		bClamped = true;
	}
	Config.StepCount = Steps;

	std::uint32_t LightSteps = (Config.LightStepCount < 2u)
		? 2u
		: ((Config.LightStepCount > 16u) ? 16u : Config.LightStepCount);
	if (LightSteps != Config.LightStepCount)
	{
		bClamped = true;
	}
	Config.LightStepCount = LightSteps;

	std::uint32_t ShadowSteps = (Config.ShadowStepCount < 4u)
		? 4u
		: ((Config.ShadowStepCount > 64u) ? 64u : Config.ShadowStepCount);
	if (ShadowSteps != Config.ShadowStepCount)
	{
		bClamped = true;
	}
	Config.ShadowStepCount = ShadowSteps;

	Config.MultiScatter.A = ClampFloat(Config.MultiScatter.A, 0.0f, 1.0f);
	Config.MultiScatter.B = ClampFloat(Config.MultiScatter.B, 0.0f, 1.0f);
	Config.MultiScatter.C = ClampFloat(Config.MultiScatter.C, 0.0f, 1.0f);
	Config.MultiScatter.ForwardG = ClampFloat(Config.MultiScatter.ForwardG, -0.99f, 0.99f);
	Config.MultiScatter.BackG = ClampFloat(Config.MultiScatter.BackG, -0.99f, 0.99f);
	Config.MultiScatter.ForwardWeight = ClampFloat(Config.MultiScatter.ForwardWeight, 0.0f, 1.0f);
	if (Config.MultiScatter.Octaves < 1u)
	{
		Config.MultiScatter.Octaves = 1u;
		bClamped = true;
	}
	if (Config.MultiScatter.Octaves > KCloudMaxMultiScatterOctaves)
	{
		Config.MultiScatter.Octaves = KCloudMaxMultiScatterOctaves;
		bClamped = true;
	}

	const float WindLengthSq = Config.WindDirection.X * Config.WindDirection.X
		+ Config.WindDirection.Y * Config.WindDirection.Y;
	if (WindLengthSq > 1.0e-8f)
	{
		const float Inv = 1.0f / std::sqrt(WindLengthSq);
		Out.WindDirection = FVec2{ Config.WindDirection.X * Inv, Config.WindDirection.Y * Inv };
	}
	else
	{
		Out.WindDirection = FVec2{ 1.0f, 0.0f };
		bClamped = true;
	}
	// The NORMALISED direction is what the resolved configuration carries: a caller reading `GetConfig()`
	// back must see the same vector the frame block uploads, or the two would disagree about the advection.
	Config.WindDirection = Out.WindDirection;

	Out.Config = Config;
	Out.Thickness = Config.LayerTopY - Config.LayerBottomY;
	Out.PlanetCenterY = -Config.PlanetRadius;
	Out.InnerRadius = Config.PlanetRadius + Config.LayerBottomY;
	Out.OuterRadius = Config.PlanetRadius + Config.LayerTopY;
	Out.InvThickness = 1.0f / Out.Thickness;
	Out.bClamped = bClamped;
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The density function and the sun-ray integral (the shaders' CPU mirrors)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The noise values one density probe needs (the shader's three `texture()` fetches).
struct FCloudNoiseValues
{
	/// @brief `x` = Perlin-Worley shape, `y` / `z` / `w` = the three Worley FBM octaves.
	FVec4 BaseShape{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = the erosion FBM, `y` / `z` / `w` = its three octaves.
	FVec4 Detail{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = coverage, `y` = absorption, `z` = cloud type, `w` = spare.
	FVec4 Weather{ 0.0f, 0.0f, 0.5f, 1.0f };
};

/// @brief Samples the three noise FIELDS at a world position the way the shader's `repeat` sampler does.
///
/// `Uv = fract(WorldPos / Tile)`, exactly the addressing the GPU relies on for its seamless tiling.
/// @param WeatherUvOffset The wind advection the weather map accumulates (in tile units).
[[nodiscard]] inline FCloudNoiseValues CloudSampleNoiseValuesCpu(const FResolvedCloudParams& Params,
	FVec3 WorldPos, FVec2 WeatherUvOffset = FVec2{ 0.0f, 0.0f }) noexcept
{
	const auto Fract = [](float V) noexcept { return V - std::floor(V); };
	const FCloudConfig& Config = Params.Config;

	const FVec3 BaseUv{ Fract(WorldPos.X / Config.BaseShapeTileMetres),
		Fract(WorldPos.Y / Config.BaseShapeTileMetres), Fract(WorldPos.Z / Config.BaseShapeTileMetres) };
	const FVec3 DetailUv{ Fract(WorldPos.X / Config.DetailTileMetres),
		Fract(WorldPos.Y / Config.DetailTileMetres), Fract(WorldPos.Z / Config.DetailTileMetres) };
	const FVec2 WeatherUv{ Fract(WorldPos.X / Config.WeatherTileMetres + WeatherUvOffset.X),
		Fract(WorldPos.Z / Config.WeatherTileMetres + WeatherUvOffset.Y) };

	FCloudNoiseValues Out{};
	Out.BaseShape = CloudBaseShapeAtUvCpu(BaseUv);
	Out.Detail = CloudDetailAtUvCpu(DetailUv);
	Out.Weather = CloudWeatherAtUvCpu(WeatherUv);
	return Out;
}

/// @brief The shader's `CloudDensityAt` in C++: the same remaps, in the same order.
///
/// 1. the coverage remap `remap(shape * profile, 1 - coverage, 1, 0, 1)` (Schneider);
/// 2. the detail erosion `remap(density, erosion * strength, 1, 0, 1)`, biased so the top of the layer is
///    wispy and its base billowy (`mix(erosion, 1 - erosion, clamp(h * 4))`);
/// 3. the extinction multiply and the weather map's rain thickening.
/// @param HeightFraction Normalised height in the shell (`0` base, `1` top).
[[nodiscard]] inline float CloudDensityAtCpu(const FResolvedCloudParams& Params,
	const FCloudNoiseValues& Noise, float HeightFraction) noexcept
{
	const FCloudConfig& Config = Params.Config;

	const float Profile = EvaluateCloudHeightProfileCpu(HeightFraction, Noise.Weather.Z);
	const float Coverage = CloudSaturate(Noise.Weather.X + Config.CoverageBias);
	const float RainWeight = CloudSaturate(Noise.Weather.Y);

	const float ShapeFbm = Noise.BaseShape.Y * 0.625f + Noise.BaseShape.Z * 0.25f
		+ Noise.BaseShape.W * 0.125f;
	const float Shape = CloudRemapCpu(Noise.BaseShape.X, ShapeFbm - 1.0f, 1.0f, 0.0f, 1.0f);

	// The coverage remap is where the weather map meets the shape: a low-coverage texel erodes the field from
	// the OUTSIDE in, which is why one noise volume describes both a clear sky and an overcast one.
	float Density = CloudThresholdRemapCpu(Shape * Profile, 1.0f - Coverage);
	if (!(Density > 0.0f))
	{
		return 0.0f;
	}

	// Erosion: weak at the base (a flat, solid cloud foot) and strong at the top (a wispy crown).
	const float TopBias = CloudSaturate(HeightFraction * 4.0f);
	const float ErosionMod = CloudMix(Noise.Detail.X, 1.0f - Noise.Detail.X, TopBias);
	Density = CloudThresholdRemapCpu(Density, ErosionMod * Config.DetailErosionStrength);
	if (!(Density > 0.0f))
	{
		return 0.0f;
	}

	// The rainy core is both denser and darker: the weather map's green channel thickens the extinction.
	return Density * Config.DensityScale * (1.0f + RainWeight * 1.6f);
}

/// @brief The transmittance a sun ray keeps after crossing the layer from `GroundPoint`.
///
/// The shadow dispatch's CPU mirror: intersect the shell along `SunDirection`, march `StepCount` samples and
/// return `exp(-sum(density * ds * Absorption))`. `1.0` means "the sun reached the ground untouched", which
/// is what makes the map's `min < 0.85 && max > 0.90` a meaningful grade.
/// @tparam TSampler Callable `FCloudNoiseValues(FVec3 WorldPos, float HeightFraction)`.
template <typename TSampler>
[[nodiscard]] inline float CloudIntegrateShadowRayCpu(const FResolvedCloudParams& Params,
	TSampler&& Sampler, FVec3 GroundPoint, FVec3 SunDirection, std::uint32_t StepCount) noexcept
{
	const FVec3 Center{ 0.0f, Params.PlanetCenterY, 0.0f };
	float       T0 = 0.0f;
	float       T1 = 0.0f;
	if (!ComputeRaySphereShellIntersectionCpu(GroundPoint, SunDirection, Center, Params.InnerRadius,
			Params.OuterRadius, T0, T1))
	{
		return 1.0f;
	}
	const std::uint32_t Steps = (StepCount < 1u) ? 1u : StepCount;
	const float         StepLength = (T1 - T0) / static_cast<float>(Steps);
	float               OpticalDepth = 0.0f;
	for (std::uint32_t Step = 0; Step < Steps; ++Step)
	{
		const float T = T0 + (static_cast<float>(Step) + 0.5f) * StepLength;
		const FVec3 P{ GroundPoint.X + SunDirection.X * T, GroundPoint.Y + SunDirection.Y * T,
			GroundPoint.Z + SunDirection.Z * T };
		const FVec3 Radial{ P.X - Center.X, P.Y - Center.Y, P.Z - Center.Z };
		const float HeightFraction = CloudSaturate(
			(Radial.Length() - Params.InnerRadius) * Params.InvThickness);
		OpticalDepth += CloudDensityAtCpu(Params, Sampler(P, HeightFraction), HeightFraction) * StepLength;
	}
	// `CloudDensityAtCpu` already returns an EXTINCTION per metre, so the integral IS the optical depth.
	return std::exp(-OpticalDepth);
}

} // namespace Maho::CloudDetail
