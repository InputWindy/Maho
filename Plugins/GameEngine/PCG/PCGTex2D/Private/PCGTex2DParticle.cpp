/// @file
/// @brief `PCGTex2D.dll` particle/decal half: the 4x2 smoke/fire flipbook, the 4x2 additive FX atlas
///        and the 4x2 bullet-decal atlas (Albedo + ORM + height-gradient Normal).
///
/// The three generators share one idea: build a continuous `float` field per cell (density, emission or
/// height), then derive every derived channel from that ONE field. That is why a decal's normal always
/// matches the crater it was carved from and a smoke cell's thickness always matches its density -- there
/// is no second, independently authored pass that could disagree.
#include "PCGTex2DInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGTex2D
{

using namespace Maho::PCGTex2D::Detail;

namespace
{

/// @brief The frozen atlas layout: every generator in this file is a `4 x 2` grid of square cells.
constexpr std::uint32_t KAtlasCols = 4u;
constexpr std::uint32_t KAtlasRows = 2u;
constexpr std::uint32_t KAtlasCells = KAtlasCols * KAtlasRows;

/// @brief A sanity bound on one cell so a hostile `CellSize` cannot ask for a multi-hundred-MiB atlas
///        (1024 px cells already make a 4096 x 2048 tool atlas).
constexpr std::uint32_t KMaxCellSize = 1024u;

/// @brief `true` when the requested cell size is usable.
[[nodiscard]] bool IsUsableCellSize(std::uint32_t CellSize) noexcept
{
	return CellSize > 0u && CellSize <= KMaxCellSize;
}

/// @brief A cell-local coordinate in `[-1, 1]` (the centre of the cell is the origin).
[[nodiscard]] float CellAxis(std::uint32_t Pixel, std::uint32_t CellSize) noexcept
{
	return ((static_cast<float>(Pixel) + 0.5f) / static_cast<float>(CellSize)) * 2.0f - 1.0f;
}

/// @brief A cell-local coordinate in `[0, 1]` (top-left origin).
[[nodiscard]] float CellUnit(std::uint32_t Pixel, std::uint32_t CellSize) noexcept
{
	return (static_cast<float>(Pixel) + 0.5f) / static_cast<float>(CellSize);
}

// ---- smoke / fire ----------------------------------------------------------------------------------

/// @brief One smoke cell: RG = fluffy sphere normal, B = thickness, A = density.
void BakeSmokeCell(FImage4f& Atlas, std::uint32_t CellX, std::uint32_t CellY, std::uint32_t CellSize,
	std::uint32_t Frame, std::uint32_t Seed) noexcept
{
	const float T = static_cast<float>(Frame) / static_cast<float>(KAtlasCells - 1u);
	// The puff rises, widens and thins out over the eight frames.
	const float CenterX = 0.5f + 0.03f * std::sin(T * 5.0f);
	const float CenterY = 0.56f - 0.13f * T;
	const float Radius = 0.24f + 0.16f * T;
	const float Rise = T;

	for (std::uint32_t Y = 0; Y < CellSize; ++Y)
	{
		const float V = CellUnit(Y, CellSize);
		for (std::uint32_t X = 0; X < CellSize; ++X)
		{
			const float U = CellUnit(X, CellSize);
			const float DeltaX = U - CenterX;
			const float DeltaY = V - CenterY;
			const float Angle = std::atan2(DeltaY, DeltaX);
			const float Radial = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY) / Radius;

			// A two-octave angular/temporal warp turns the perfect ball into a curling plume.
			const float Warp = 0.20f * Fbm2D(U * 3.4f + static_cast<float>(Frame) * 0.37f, V * 3.4f,
				Seed + 13u, 3) + 0.10f * std::sin(Angle * 3.0f + Rise * 4.0f);
			const float Edge = Radial * (1.0f + Warp);

			const float Body = 1.0f - SmoothStepRange(0.52f, 1.0f, Edge);
			// The plume is densest at its core and lifts its skirt as it rises.
			const float Core = 1.0f - SmoothStepRange(0.0f, 1.0f, Edge);
			const float Breakup = 0.62f + 0.38f * (0.5f + 0.5f * Fbm2D(U * 6.1f, V * 6.1f,
				Seed + 29u, 3));
			const float Density = Saturate((0.62f * Body + 0.38f * Core) * Breakup
				* (0.55f + 0.45f * (1.0f - T * 0.55f)));

			// The "fluffy ball" normal: a hemisphere in cell space plus the density gradient tilt.
			const float SphereX = DeltaX / Radius;
			const float SphereY = DeltaY / Radius;
			const float SphereZ = std::sqrt(std::max(0.0f, 1.0f - SphereX * SphereX
				- SphereY * SphereY));
			const float TiltX = 0.30f * Fbm2D(U * 5.0f, V * 5.0f, Seed + 47u, 2);
			const float TiltY = 0.30f * Fbm2D(U * 5.0f + 17.0f, V * 5.0f, Seed + 53u, 2);
			const float NormalX = Clamp(SphereX * SphereZ * 1.15f + TiltX, -1.0f, 1.0f);
			// Cell V grows DOWNWARD while the engine's +Y grows up, so the stored Y is negated.
			const float NormalY = Clamp(-SphereY * SphereZ * 1.15f + TiltY, -1.0f, 1.0f);

			const std::uint32_t PixelX = CellX * CellSize + X;
			const std::uint32_t PixelY = CellY * CellSize + Y;
			Atlas.Set(PixelX, PixelY, EncodeSigned(NormalX), EncodeSigned(NormalY),
				Saturate(Density * (0.55f + 0.45f * SphereZ)), Density);
		}
	}
}

// ---- additive FX ------------------------------------------------------------------------------------

/// @brief One additive FX cell: RGB = emissive colour, A = intensity.
void BakeAdditiveCell(FImage4f& Atlas, std::uint32_t CellX, std::uint32_t CellY,
	std::uint32_t CellSize, std::uint32_t CellIndex, std::uint32_t Seed) noexcept
{
	const float T = static_cast<float>(CellIndex);
	for (std::uint32_t Y = 0; Y < CellSize; ++Y)
	{
		const float Q = CellAxis(Y, CellSize);
		for (std::uint32_t X = 0; X < CellSize; ++X)
		{
			const float P = CellAxis(X, CellSize);
			const float Radius = std::sqrt(P * P + Q * Q);
			const float Angle = std::atan2(Q, P);
			const float Jitter = 0.20f * Fbm2D(P * 2.7f + T, Q * 2.7f, Seed + 71u, 2);

			float Intensity = 0.0f;
			float Red = 1.0f;
			float Green = 1.0f;
			float Blue = 1.0f;

			switch (CellIndex)
			{
			case 0: // a six-armed spark star with a hot core
			{
				const float Core = std::exp(-Radius * Radius * 90.0f);
				const float Spikes = std::pow(std::fabs(std::cos(Angle * 3.0f + T)), 26.0f)
					* std::exp(-Radius * 3.1f);
				Intensity = Saturate(Core + 0.95f * Spikes);
				Red = 1.0f;
				Green = 0.90f;
				Blue = 0.62f;
				break;
			}
			case 1: // a soft cyan-white glow
			{
				Intensity = Saturate(std::exp(-Radius * Radius * 5.5f) * (0.85f + Jitter));
				Red = 0.72f;
				Green = 0.92f;
				Blue = 1.0f;
				break;
			}
			case 2: // a stretched horizontal beam
			{
				const float Band = std::exp(-Q * Q * 70.0f);
				Intensity = Saturate(Band * (1.0f - SmoothStepRange(0.45f, 1.0f, std::fabs(P)))
					* (0.8f + Jitter));
				Red = 1.0f;
				Green = 0.86f;
				Blue = 0.55f;
				break;
			}
			case 3: // an explosion flash with four rays
			{
				const float Core = std::exp(-Radius * Radius * 34.0f);
				const float Rays = 0.55f * std::pow(std::fabs(std::cos(Angle * 2.0f)), 44.0f)
					* std::exp(-Radius * 2.2f);
				Intensity = Saturate(Core + Rays);
				Red = 1.0f;
				Green = 0.72f;
				Blue = 0.36f;
				break;
			}
			case 4: // the star again, rotated and cooler (a second spark flavour)
			{
				const float Core = std::exp(-Radius * Radius * 110.0f);
				const float Spikes = std::pow(std::fabs(std::cos(Angle * 4.0f + 0.7f)), 30.0f)
					* std::exp(-Radius * 3.4f);
				Intensity = Saturate(Core + 0.9f * Spikes);
				Red = 0.78f;
				Green = 0.94f;
				Blue = 1.0f;
				break;
			}
			case 5: // a small cool glow
			{
				Intensity = Saturate(std::exp(-Radius * Radius * 14.0f) * (0.75f + Jitter));
				Red = 0.52f;
				Green = 0.78f;
				Blue = 1.0f;
				break;
			}
			case 6: // a vertical beam
			{
				const float Band = std::exp(-P * P * 70.0f);
				Intensity = Saturate(Band * (1.0f - SmoothStepRange(0.45f, 1.0f, std::fabs(Q)))
					* (0.8f + Jitter));
				Red = 1.0f;
				Green = 0.93f;
				Blue = 0.72f;
				break;
			}
			default: // 7: an expanding shock ring
			{
				const float Ring = std::exp(-((Radius - 0.62f) * (Radius - 0.62f)) * 90.0f);
				Intensity = Saturate(Ring * (0.85f + Jitter));
				Red = 1.0f;
				Green = 0.80f;
				Blue = 0.50f;
				break;
			}
			}

			// Additive atlases are authored PREMULTIPLIED: RGB already carries the intensity and A repeats
			// it, so an `(ONE, ONE)` additive pass is exact and the empty area of a cell is true black
			// (no coloured fringe for a mip chain to smear).
			const std::uint32_t PixelX = CellX * CellSize + X;
			const std::uint32_t PixelY = CellY * CellSize + Y;
			Atlas.Set(PixelX, PixelY, Red * Intensity, Green * Intensity, Blue * Intensity, Intensity);
		}
	}
}

// ---- bullet decals ----------------------------------------------------------------------------------

/// @brief One decal surface sample: everything the Albedo / ORM / Normal triple needs.
struct FDecalSample
{
	float Height  = 0.0f;
	float Red     = 0.0f;
	float Green   = 0.0f;
	float Blue    = 0.0f;
	float Alpha   = 0.0f;
	float Rough   = 0.80f;
	float Metal   = 0.0f;
	float AO      = 1.0f;
};

/// @brief The concrete crater family (also used for cell 6 with a second seed).
[[nodiscard]] FDecalSample SampleConcrete(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed, bool bVariant) noexcept
{
	const float Warp = 0.20f * Fbm2D(P * 3.0f, Q * 3.0f, Seed, 3);
	const float RimRadius = 0.56f + Warp;
	const float CraterDepth = (1.0f - SmoothStepRange(0.0f, RimRadius, Radius))
		* (1.0f - SmoothStepRange(0.0f, RimRadius, Radius));
	const float Rim = std::exp(-((Radius - RimRadius) * (Radius - RimRadius)) * 140.0f);
	const float Cracks = std::pow(std::fabs(std::cos(Angle * 5.5f + Warp * 4.0f)), 40.0f)
		* SmoothStepRange(RimRadius, 1.0f, Radius) * (1.0f - SmoothStepRange(0.92f, 1.0f, Radius));

	FDecalSample Sample;
	Sample.Height = -0.85f * CraterDepth + 0.30f * Rim - 0.22f * Cracks;
	const float Ash = 0.5f + 0.5f * Fbm2D(P * 7.0f, Q * 7.0f, Seed + 3u, 2);
	Sample.Red   = (bVariant ? 0.40f : 0.45f) * (1.0f - 0.80f * CraterDepth) + 0.16f * Rim * Ash;
	Sample.Green = Sample.Red * (bVariant ? 0.97f : 0.98f);
	Sample.Blue  = Sample.Red * 0.94f;
	Sample.Alpha = Saturate((1.0f - SmoothStepRange(0.78f, 1.0f, Radius + Warp * 0.4f))
		* (0.72f + 0.28f * Ash));
	Sample.Rough = 0.90f - 0.12f * Rim;
	Sample.Metal = 0.0f;
	Sample.AO    = Saturate(1.0f - 0.72f * CraterDepth);
	return Sample;
}

/// @brief The metal puncture family (a thin plate punched through, bright rolled rim).
[[nodiscard]] FDecalSample SampleMetal(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed, bool bVariant) noexcept
{
	const float Warp = 0.12f * Fbm2D(P * 4.0f, Q * 4.0f, Seed, 3);
	const float HoleRadius = (bVariant ? 0.26f : 0.22f) + Warp * 0.6f;
	const float Hole = 1.0f - SmoothStepRange(HoleRadius, HoleRadius + 0.06f, Radius);
	const float Rim = std::exp(-((Radius - HoleRadius - 0.06f) * (Radius - HoleRadius - 0.06f))
		* 420.0f);
	const float Scour = std::pow(std::fabs(std::cos(Angle * 3.0f + 0.4f)), 22.0f)
		* (1.0f - SmoothStepRange(HoleRadius, 1.0f, Radius)) * 0.35f;

	FDecalSample Sample;
	Sample.Height = -1.15f * Hole + 0.55f * Rim;
	const float Grime = 0.5f + 0.5f * Fbm2D(P * 9.0f, Q * 9.0f, Seed + 11u, 2);
	Sample.Red   = 0.52f * (1.0f - 0.92f * Hole) + 0.34f * Rim * (0.6f + 0.4f * Grime) + Scour;
	Sample.Green = 0.55f * (1.0f - 0.92f * Hole) + 0.34f * Rim * (0.6f + 0.4f * Grime) + Scour;
	Sample.Blue  = 0.58f * (1.0f - 0.92f * Hole) + 0.36f * Rim * (0.6f + 0.4f * Grime) + Scour;
	Sample.Alpha = Saturate(1.0f - SmoothStepRange(0.80f, 1.0f, Radius + Warp * 0.3f));
	Sample.Rough = 0.42f + 0.22f * Hole;
	Sample.Metal = 0.90f;
	Sample.AO    = Saturate(1.0f - 0.90f * Hole);
	return Sample;
}

/// @brief The wood splinter family (a long grain-aligned tear with pale fractured fibres).
[[nodiscard]] FDecalSample SampleWood(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed) noexcept
{
	// The grain runs along X: the tear is squashed on Y and stretched on X.
	const float SquashX = P * 0.72f;
	const float SquashY = Q * 1.85f;
	const float TearRadius = std::sqrt(SquashX * SquashX + SquashY * SquashY);
	const float Tear = 1.0f - SmoothStepRange(0.18f, 0.62f, TearRadius);
	const float Fibres = std::pow(std::fabs(std::cos(Q * 34.0f + std::sin(P * 6.0f))), 8.0f)
		* (1.0f - SmoothStepRange(0.25f, 0.95f, TearRadius));

	FDecalSample Sample;
	Sample.Height = -0.95f * Tear + 0.20f * Fibres * (1.0f - Tear);
	const float Grain = 0.5f + 0.5f * Fbm2D(P * 3.0f, Q * 22.0f, Seed + 5u, 3);
	Sample.Red   = 0.38f * (1.0f - 0.88f * Tear) + 0.22f * Fibres;
	Sample.Green = 0.26f * (1.0f - 0.88f * Tear) + 0.15f * Fibres + 0.04f * Grain;
	Sample.Blue  = 0.14f * (1.0f - 0.88f * Tear) + 0.07f * Fibres;
	Sample.Alpha = Saturate(1.0f - SmoothStepRange(0.46f, 0.86f, TearRadius));
	Sample.Rough = 0.86f;
	Sample.Metal = 0.0f;
	Sample.AO    = Saturate(1.0f - 0.80f * Tear);
	(void) Angle;
	(void) Radius;
	return Sample;
}

/// @brief The glass spiderweb family (radial fracture spokes plus concentric stress rings).
[[nodiscard]] FDecalSample SampleGlass(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed) noexcept
{
	const float Warp = 0.10f * Fbm2D(P * 5.0f, Q * 5.0f, Seed, 2);
	const float Core = 1.0f - SmoothStepRange(0.05f, 0.20f, Radius);
	// 13 spokes with slightly different weights: a real impact is never perfectly symmetric.
	const float SpokeField = std::cos(Angle * 13.0f + Warp * 9.0f);
	const float Spokes = std::pow(std::fabs(SpokeField), 90.0f)
		* (1.0f - SmoothStepRange(0.10f, 0.98f, Radius));
	const float Rings = std::exp(-((Radius - 0.44f) * (Radius - 0.44f)) * 260.0f)
		+ 0.6f * std::exp(-((Radius - 0.72f) * (Radius - 0.72f)) * 220.0f);

	FDecalSample Sample;
	Sample.Height = 0.40f * Spokes + 0.25f * Rings - 0.55f * Core;
	const float Frost = 0.5f + 0.5f * Fbm2D(P * 11.0f, Q * 11.0f, Seed + 9u, 2);
	Sample.Red   = 0.62f - 0.25f * Core + 0.30f * Spokes;
	Sample.Green = 0.70f - 0.25f * Core + 0.28f * Spokes;
	Sample.Blue  = 0.78f - 0.22f * Core + 0.22f * Spokes;
	Sample.Alpha = Saturate((0.30f + 0.70f * Saturate(Spokes + Rings + Core * 0.5f))
		* (0.60f + 0.40f * Frost) * (1.0f - SmoothStepRange(0.86f, 1.0f, Radius)));
	Sample.Rough = 0.10f + 0.25f * Frost;
	Sample.Metal = 0.0f;
	Sample.AO    = Saturate(1.0f - 0.35f * Core);
	return Sample;
}

/// @brief The explosion scorch family (a wide soot blast with a ragged, ember-tinted rim).
[[nodiscard]] FDecalSample SampleScorch(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed) noexcept
{
	const float Ragged = Radius * (1.0f + 0.34f * Fbm2D(P * 2.6f, Q * 2.6f, Seed, 3)
		+ 0.12f * std::cos(Angle * 7.0f));
	const float Body = 1.0f - SmoothStepRange(0.20f, 0.95f, Ragged);
	const float Ember = std::exp(-((Ragged - 0.92f) * (Ragged - 0.92f)) * 90.0f);

	FDecalSample Sample;
	Sample.Height = 0.10f * (0.5f + 0.5f * Fbm2D(P * 4.0f, Q * 4.0f, Seed + 21u, 2));
	Sample.Red   = 0.055f + 0.020f * Ember;
	Sample.Green = 0.050f + 0.012f * Ember;
	Sample.Blue  = 0.048f;
	Sample.Alpha = Saturate(Body * (0.80f + 0.20f * (0.5f + 0.5f * Fbm2D(P * 8.0f, Q * 8.0f,
		Seed + 23u, 2))));
	Sample.Rough = 0.96f;
	Sample.Metal = 0.0f;
	Sample.AO    = Saturate(1.0f - 0.25f * Body);
	return Sample;
}

/// @brief The soot-stain family (a soft, low-contrast deposit with a drifting edge).
[[nodiscard]] FDecalSample SampleSoot(float P, float Q, float Radius, float Angle,
	std::uint32_t Seed) noexcept
{
	const float Drift = Radius * (1.0f + 0.40f * Fbm2D(P * 1.9f, Q * 1.9f, Seed, 3));
	const float Stain = 1.0f - SmoothStepRange(0.10f, 0.98f, Drift);
	const float Speckle = 0.5f + 0.5f * Fbm2D(P * 13.0f, Q * 13.0f, Seed + 27u, 2);

	FDecalSample Sample;
	Sample.Height = 0.02f * Speckle;
	Sample.Red   = 0.075f * (0.75f + 0.25f * Speckle);
	Sample.Green = 0.070f * (0.75f + 0.25f * Speckle);
	Sample.Blue  = 0.068f * (0.75f + 0.25f * Speckle);
	Sample.Alpha = Saturate(Stain * (0.55f + 0.45f * Speckle));
	Sample.Rough = 0.94f;
	Sample.Metal = 0.0f;
	Sample.AO    = Saturate(1.0f - 0.12f * Stain);
	(void) Angle;
	return Sample;
}

} // namespace

// ---- 4) the smoke / fire flipbook --------------------------------------------------------------------

FPCGImage2D FPCGTex2DService::GenerateSmokeFireFlipbook(std::uint32_t CellSize,
	std::uint32_t Seed) const
{
	if (!IsUsableCellSize(CellSize))
	{
		return FPCGImage2D{};
	}
	FImage4f Atlas;
	Atlas.Resize(KAtlasCols * CellSize, KAtlasRows * CellSize);
	for (std::uint32_t Cell = 0; Cell < KAtlasCells; ++Cell)
	{
		BakeSmokeCell(Atlas, Cell % KAtlasCols, Cell / KAtlasCols, CellSize, Cell, Seed);
	}
	return Atlas.ToRgba8();
}

// ---- 5) the additive FX atlas ------------------------------------------------------------------------

FPCGImage2D FPCGTex2DService::GenerateAdditiveFxAtlas(std::uint32_t CellSize, std::uint32_t Seed) const
{
	if (!IsUsableCellSize(CellSize))
	{
		return FPCGImage2D{};
	}
	FImage4f Atlas;
	Atlas.Resize(KAtlasCols * CellSize, KAtlasRows * CellSize);
	for (std::uint32_t Cell = 0; Cell < KAtlasCells; ++Cell)
	{
		BakeAdditiveCell(Atlas, Cell % KAtlasCols, Cell / KAtlasCols, CellSize, Cell, Seed);
	}
	return Atlas.ToRgba8();
}

// ---- 6) the bullet-decal atlas -----------------------------------------------------------------------

FPCGDecalAtlas FPCGTex2DService::GenerateDecalAtlas(std::uint32_t CellSize, std::uint32_t Seed) const
{
	FPCGDecalAtlas Result;
	if (!IsUsableCellSize(CellSize))
	{
		return Result;
	}

	const std::uint32_t Width = KAtlasCols * CellSize;
	const std::uint32_t Height = KAtlasRows * CellSize;
	FImage4f Albedo;
	FImage4f Orm;
	FImage4f Normal;
	Albedo.Resize(Width, Height);
	Orm.Resize(Width, Height);
	Normal.Resize(Width, Height);

	// One height scratch buffer per cell: the normal is a difference of the SAME field the albedo was
	// shaded from, so a crater's slope and its dark centre can never drift apart.
	std::vector<float> HeightField(static_cast<std::size_t>(CellSize) * CellSize, 0.0f);
	std::vector<float> Rough(HeightField.size(), 0.0f);
	std::vector<float> Metal(HeightField.size(), 0.0f);
	std::vector<float> Occlusion(HeightField.size(), 0.0f);

	for (std::uint32_t Cell = 0; Cell < KAtlasCells; ++Cell)
	{
		const std::uint32_t CellX = Cell % KAtlasCols;
		const std::uint32_t CellY = Cell / KAtlasCols;
		const std::uint32_t Family = Cell % 6u;
		const bool bVariant = Cell >= 6u;
		const std::uint32_t CellSeed = Seed + Cell * 0x9E3779B9u;

		for (std::uint32_t Y = 0; Y < CellSize; ++Y)
		{
			const float Q = CellAxis(Y, CellSize);
			for (std::uint32_t X = 0; X < CellSize; ++X)
			{
				const float P = CellAxis(X, CellSize);
				const float Radius = std::sqrt(P * P + Q * Q);
				const float Angle = std::atan2(Q, P);

				FDecalSample Sample;
				switch (Family)
				{
				case 0u:
					Sample = SampleConcrete(P, Q, Radius, Angle, CellSeed, bVariant);
					break;
				case 1u:
					Sample = SampleMetal(P, Q, Radius, Angle, CellSeed, bVariant);
					break;
				case 2u:
					Sample = SampleWood(P, Q, Radius, Angle, CellSeed);
					break;
				case 3u:
					Sample = SampleGlass(P, Q, Radius, Angle, CellSeed);
					break;
				case 4u:
					Sample = SampleScorch(P, Q, Radius, Angle, CellSeed);
					break;
				default:
					Sample = SampleSoot(P, Q, Radius, Angle, CellSeed);
					break;
				}

				const std::size_t Local = static_cast<std::size_t>(Y) * CellSize + X;
				HeightField[Local] = Sample.Height;
				Rough[Local] = Sample.Rough;
				Metal[Local] = Sample.Metal;
				Occlusion[Local] = Sample.AO;
				Albedo.Set(CellX * CellSize + X, CellY * CellSize + Y, Saturate(Sample.Red),
					Saturate(Sample.Green), Saturate(Sample.Blue), Saturate(Sample.Alpha));
			}
		}

		// Height -> tangent-space normal, with a clamped central difference (the cell border must not
		// borrow a texel from its neighbour cell, or every cell would gain a fake seam).
		const auto HeightAt = [&](std::int32_t X, std::int32_t Y) -> float
		{
			const auto Limit = static_cast<std::int32_t>(CellSize) - 1;
			const std::int32_t ClampedX = (X < 0) ? 0 : ((X > Limit) ? Limit : X);
			const std::int32_t ClampedY = (Y < 0) ? 0 : ((Y > Limit) ? Limit : Y);
			return HeightField[static_cast<std::size_t>(ClampedY) * CellSize
				+ static_cast<std::uint32_t>(ClampedX)];
		};

		for (std::uint32_t Y = 0; Y < CellSize; ++Y)
		{
			for (std::uint32_t X = 0; X < CellSize; ++X)
			{
				const auto SignedX = static_cast<std::int32_t>(X);
				const auto SignedY = static_cast<std::int32_t>(Y);
				const float DeltaX = (HeightAt(SignedX + 1, SignedY) - HeightAt(SignedX - 1, SignedY))
					* 0.5f;
				const float DeltaY = (HeightAt(SignedX, SignedY + 1) - HeightAt(SignedX, SignedY - 1))
					* 0.5f;

				// The bump scale is expressed per texel, so the same decal reads correctly at 64 or 512.
				const float Strength = 26.0f * (128.0f / static_cast<float>(CellSize));
				const float NormalX = -DeltaX * Strength;
				const float NormalY = -DeltaY * Strength;
				const float InverseLength = 1.0f / std::sqrt(NormalX * NormalX + NormalY * NormalY
					+ 1.0f);

				const std::uint32_t PixelX = CellX * CellSize + X;
				const std::uint32_t PixelY = CellY * CellSize + Y;
				Normal.Set(PixelX, PixelY, EncodeSigned(NormalX * InverseLength),
					EncodeSigned(NormalY * InverseLength),
					EncodeSigned(InverseLength), 1.0f);

				const std::size_t Local = static_cast<std::size_t>(Y) * CellSize + X;
				// ORM: R = ambient occlusion, G = roughness, B = metallic (glTF's packing).
				Orm.Set(PixelX, PixelY, Saturate(Occlusion[Local]), Saturate(Rough[Local]),
					Saturate(Metal[Local]), 1.0f);
			}
		}
	}

	Result.Albedo = Albedo.ToRgba8();
	Result.Orm = Orm.ToRgba8();
	Result.Normal = Normal.ToRgba8();
	Result.Cols = KAtlasCols;
	Result.Rows = KAtlasRows;
	return Result;
}

} // namespace Maho::PCGTex2D