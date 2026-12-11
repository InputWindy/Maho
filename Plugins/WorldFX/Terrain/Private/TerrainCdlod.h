/// @file
/// @brief The PURE-CPU half of the terrain mechanism: the deterministic fantasy height generator, the
///        bilinear height / normal sampler, the CDLOD quadtree selector and the Height-Lerp + triplanar
///        surface reference.
///
/// Nothing here touches the RHI, the renderer or a GPU handle, which is what lets `MahoSandbox` install
/// `Terrain.dll` ALONE (no `Platform`, no `RHI`, no `Render`) and grade the whole algorithm. The GPU half
/// in `TerrainModule.cpp` is a thin recording layer over these exact functions, so "the CPU reference"
/// is not a second implementation that could silently drift -- it is the specification.
///
/// Determinism: every octave of noise comes from `HashUint`, an integer avalanche mix, so the same
/// `FTerrainConfig` produces a bit-identical height field on every machine, every run and every compiler
/// (/fp:precise is enough because there is no reduction across threads).
#pragma once

#include <Terrain/ITerrain.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::TerrainDetail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Deterministic noise
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Integer avalanche mix: the ONLY source of randomness in the whole generator.
///
/// A 32-bit finaliser (xor-shift / multiply / xor-shift), not `std::rand`: the height field must not
/// depend on a global PRNG's state, or a test that generates twice could never be an equality.
[[nodiscard]] inline std::uint32_t HashUint(std::uint32_t X, std::uint32_t Y, std::uint32_t Seed) noexcept
{
	std::uint32_t H = (X * 0x9E3779B1u) ^ (Y * 0x85EBCA77u) ^ (Seed * 0xC2B2AE3Du);
	H ^= H >> 15;
	H *= 0x27D4EB2Fu;
	H ^= H >> 13;
	H *= 0x165667B1u;
	H ^= H >> 16;
	return H;
}

/// @brief `HashUint` mapped into `[0, 1]` (24 significant bits, so a float keeps every bit).
[[nodiscard]] inline float HashFloat01(std::uint32_t X, std::uint32_t Y, std::uint32_t Seed) noexcept
{
	return static_cast<float>(HashUint(X, Y, Seed) & 0x00FFFFFFu) * (1.0f / 16777215.0f);
}

/// @brief Smooth Hermite ramp, exactly the GLSL `smoothstep`.
[[nodiscard]] inline float SmoothStep(float Edge0, float Edge1, float X) noexcept
{
	const float Range = Edge1 - Edge0;
	if (!(Range > 1.0e-9f) && !(Range < -1.0e-9f))
	{
		return (X >= Edge1) ? 1.0f : 0.0f;
	}
	const float T = (X - Edge0) / Range;
	const float Clamped = (T > 0.0f) ? ((T < 1.0f) ? T : 1.0f) : 0.0f;
	return Clamped * Clamped * (3.0f - 2.0f * Clamped);
}

/// @brief Bilinear value noise with a smoothstep fade: continuous, deterministic, no lattice texture.
[[nodiscard]] inline float ValueNoise2D(float X, float Y, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(X);
	const float FloorY = std::floor(Y);
	const std::int32_t BaseX = static_cast<std::int32_t>(FloorX);
	const std::int32_t BaseY = static_cast<std::int32_t>(FloorY);
	const float Fx = X - FloorX;
	const float Fy = Y - FloorY;
	const float Ux = Fx * Fx * (3.0f - 2.0f * Fx);
	const float Uy = Fy * Fy * (3.0f - 2.0f * Fy);

	const auto At = [Seed](std::int32_t X0, std::int32_t Y0) noexcept
	{
		return HashFloat01(static_cast<std::uint32_t>(X0), static_cast<std::uint32_t>(Y0), Seed);
	};

	const float N00 = At(BaseX, BaseY);
	const float N10 = At(BaseX + 1, BaseY);
	const float N01 = At(BaseX, BaseY + 1);
	const float N11 = At(BaseX + 1, BaseY + 1);
	const float Bottom = TerrainMix(N00, N10, Ux);
	const float Top = TerrainMix(N01, N11, Ux);
	return TerrainMix(Bottom, Top, Uy);
}

/// @brief Five-octave RIDGED multifractal: the classic `sum((1 - |2n - 1|)^2 * amp)` mountain range.
///
/// Absolute-value inversion is what turns ordinary fbm's rounded hills into knife-edge ridgelines, and
/// squaring the ridge sharpens the crest. This is the shape a fantasy skyline needs.
[[nodiscard]] inline float RidgedFbm(float X, float Y, std::uint32_t Seed) noexcept
{
	constexpr int   KOctaves = 5;
	float           Sum = 0.0f;
	float           Normalisation = 0.0f;
	float           Amplitude = 1.0f;
	float           Frequency = 1.0f;
	for (int Octave = 0; Octave < KOctaves; ++Octave)
	{
		const std::uint32_t OctaveSeed = Seed + static_cast<std::uint32_t>(Octave) * 8191u;
		const float Noise = ValueNoise2D(X * Frequency, Y * Frequency, OctaveSeed);
		const float Ridge = 1.0f - std::fabs(2.0f * Noise - 1.0f);
		Sum += Ridge * Ridge * Amplitude;
		Normalisation += Amplitude;
		Frequency *= 2.03f;
		Amplitude *= 0.5f;
	}
	return (Normalisation > 0.0f) ? (Sum / Normalisation) : 0.0f;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The generated height field + its eight-channel ecology splat map
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The CPU-side terrain data the GPU textures are uploaded from.
struct FGeneratedHeightfield
{
	/// @brief `Resolution * Resolution` heights in metres, row-major (`Z * Resolution + X`).
	std::vector<float> Heights;

	/// @brief `Resolution * Resolution * 8` splat bytes (`channel == ETerrainEcologyLayer`).
	std::vector<std::uint8_t> Splat;

	/// @brief The height field's resolved resolution (`ConfiguredResolution` clamped to `[17, 2049]`).
	std::uint32_t Resolution = 0;

	/// @brief Lowest / highest generated height in metres.
	float MinHeight = 0.0f;
	float MaxHeight = 0.0f;

	/// @brief `true` once both vectors are sized and filled.
	bool bValid = false;

	// ── M7 Phase 1: the local CDLOD height-envelope cache (Tile Min/Max pyramid) ────────────────────
	//
	// WHY THIS EXISTS
	//   `NodeHeightRange` used to scan EVERY texel a quadtree node covers, and the root node of a
	//   `2049 x 2049` field alone is 4.2 million texels -- per frame, before a single patch is emitted.
	//   The cache below turns the interior of a node into one `min`/`max` lookup per `TileSize x TileSize`
	//   block, while the node's four ragged edges still scan texels one by one. The result is therefore
	//   BIT-IDENTICAL to the old full scan (not an approximation): the tiles partition the field, so
	//   `min(all tiles)` == `min(all texels)`.
	//
	// The cache is REBUILT, never incrementally patched with rounding: `RebuildAllTileBounds` after
	// generation and `RebuildTileBoundsForRect` after a partial edit both recompute whole tiles from
	// `Heights`, so the two paths cannot drift.

	/// @brief Edge length (texels) of one min/max acceleration tile.
	std::uint32_t TileSize = KTerrainEditTileSize;

	/// @brief Number of tiles along X / Z: `(Resolution + TileSize - 1) / TileSize` (the field is square).
	std::uint32_t TileCountX = 0;
	std::uint32_t TileCountZ = 0;

	/// @brief `TileCountX * TileCountZ` exact per-tile minima / maxima, row-major (`Z * TileCountX + X`).
	std::vector<float> TileMinHeights;
	std::vector<float> TileMaxHeights;
};

/// @brief Tile count of one axis for a resolution + tile size (`0` for a degenerate input).
[[nodiscard]] inline std::uint32_t TileCountFor(std::uint32_t Resolution, std::uint32_t TileSize) noexcept
{
	const std::uint32_t Size = (TileSize == 0u) ? KTerrainEditTileSize : TileSize;
	return (Resolution == 0u) ? 0u : ((Resolution + Size - 1u) / Size);
}

/// @brief Recomputes ONE tile's exact min/max from `Heights`, clamping the tile to the field's edge.
inline void RebuildTileBoundsAt(FGeneratedHeightfield& Field, std::uint32_t TileX,
	std::uint32_t TileZ) noexcept
{
	if (!Field.bValid || Field.TileCountX == 0u || Field.TileCountZ == 0u
		|| TileX >= Field.TileCountX || TileZ >= Field.TileCountZ)
	{
		return;
	}
	const std::size_t Index = static_cast<std::size_t>(TileZ) * Field.TileCountX + TileX;
	if (Index >= Field.TileMinHeights.size() || Index >= Field.TileMaxHeights.size())
	{
		return;
	}
	const std::uint32_t Size = (Field.TileSize == 0u) ? KTerrainEditTileSize : Field.TileSize;
	const std::uint32_t Res  = Field.Resolution;
	const std::uint32_t X0   = (std::min)(TileX * Size, Res - 1u);
	const std::uint32_t X1   = (std::min)(X0 + Size, Res); // exclusive
	const std::uint32_t Z0   = (std::min)(TileZ * Size, Res - 1u);
	const std::uint32_t Z1   = (std::min)(Z0 + Size, Res);

	float MinHeight = Field.Heights[static_cast<std::size_t>(Z0) * Res + X0];
	float MaxHeight = MinHeight;
	for (std::uint32_t J = Z0; J < Z1; ++J)
	{
		const std::size_t Row = static_cast<std::size_t>(J) * Res;
		for (std::uint32_t I = X0; I < X1; ++I)
		{
			const float Height = Field.Heights[Row + I];
			MinHeight = (Height < MinHeight) ? Height : MinHeight;
			MaxHeight = (Height > MaxHeight) ? Height : MaxHeight;
		}
	}
	Field.TileMinHeights[Index] = MinHeight;
	Field.TileMaxHeights[Index] = MaxHeight;
}

/// @brief Reduces the per-tile cache into the field's global `MinHeight` / `MaxHeight` (O(TileCount^2)).
inline void RecomputeGlobalHeightRange(FGeneratedHeightfield& Field) noexcept
{
	if (!Field.bValid || Field.TileMinHeights.empty() || Field.TileMaxHeights.empty())
	{
		return;
	}
	float MinHeight = Field.TileMinHeights[0];
	float MaxHeight = Field.TileMaxHeights[0];
	for (std::size_t Index = 1; Index < Field.TileMinHeights.size(); ++Index)
	{
		MinHeight = (Field.TileMinHeights[Index] < MinHeight) ? Field.TileMinHeights[Index] : MinHeight;
		MaxHeight = (Field.TileMaxHeights[Index] > MaxHeight) ? Field.TileMaxHeights[Index] : MaxHeight;
	}
	Field.MinHeight = MinHeight;
	Field.MaxHeight = MaxHeight;
}

/// @brief (Re)builds the WHOLE tile min/max cache and the global range from `Heights`.
///
/// Called after `GenerateHeightfield` (and by any full regeneration), i.e. once per field, never per frame.
inline void RebuildAllTileBounds(FGeneratedHeightfield& Field) noexcept
{
	Field.TileSize = (Field.TileSize == 0u) ? KTerrainEditTileSize : Field.TileSize;
	Field.TileCountX = TileCountFor(Field.Resolution, Field.TileSize);
	Field.TileCountZ = Field.TileCountX; // the height field is square by construction
	if (!Field.bValid || Field.TileCountX == 0u || Field.Resolution < 2u)
	{
		Field.TileCountX = 0u;
		Field.TileCountZ = 0u;
		Field.TileMinHeights.clear();
		Field.TileMaxHeights.clear();
		return;
	}
	const std::size_t TileCount = static_cast<std::size_t>(Field.TileCountX) * Field.TileCountZ;
	Field.TileMinHeights.assign(TileCount, 0.0f);
	Field.TileMaxHeights.assign(TileCount, 0.0f);
	for (std::uint32_t TileZ = 0; TileZ < Field.TileCountZ; ++TileZ)
	{
		for (std::uint32_t TileX = 0; TileX < Field.TileCountX; ++TileX)
		{
			RebuildTileBoundsAt(Field, TileX, TileZ);
		}
	}
	RecomputeGlobalHeightRange(Field);
}

/// @brief Recomputes ONLY the tiles a partial edit touched, then the global range.
///
/// O(edited area + TileCount^2): a `64 x 64` brush on a `2049 x 2049` field refreshes at most `5 x 5`
/// tiles (1600 float reads) plus a 16 641-entry reduction, instead of re-scanning 4.2 million texels.
inline void RebuildTileBoundsForRect(FGeneratedHeightfield& Field,
	const FTerrainTexelRect& Rect) noexcept
{
	if (!Field.bValid || Field.TileCountX == 0u || Field.TileCountZ == 0u || Rect.IsEmpty())
	{
		return;
	}
	const std::uint32_t Size = (Field.TileSize == 0u) ? KTerrainEditTileSize : Field.TileSize;
	const std::uint32_t MaxIndex = (Field.Resolution == 0u) ? 0u : (Field.Resolution - 1u);
	const std::uint32_t LastX = (std::min)(Rect.OffsetX + Rect.Width - 1u, MaxIndex);
	const std::uint32_t LastZ = (std::min)(Rect.OffsetZ + Rect.Height - 1u, MaxIndex);
	const std::uint32_t TileX0 = (std::min)(Rect.OffsetX / Size, Field.TileCountX - 1u);
	const std::uint32_t TileX1 = (std::min)(LastX / Size, Field.TileCountX - 1u);
	const std::uint32_t TileZ0 = (std::min)(Rect.OffsetZ / Size, Field.TileCountZ - 1u);
	const std::uint32_t TileZ1 = (std::min)(LastZ / Size, Field.TileCountZ - 1u);
	for (std::uint32_t TileZ = TileZ0; TileZ <= TileZ1; ++TileZ)
	{
		for (std::uint32_t TileX = TileX0; TileX <= TileX1; ++TileX)
		{
			RebuildTileBoundsAt(Field, TileX, TileZ);
		}
	}
	RecomputeGlobalHeightRange(Field);
}

/// @brief Generates the deterministic fantasy height field and its ecology splat map.
///
/// The recipe, in order (each step is what makes the result read as a FANTASY landscape rather than noise):
///   1. **Ridged multifractal mountains** -- five octaves of `(1 - |2n - 1|)^2`, which builds sharp peaks.
///   2. **Eroded river valley** -- a meandering channel (`sin` pair) carves a trough and lowers its banks,
///      so the water table lives in a real valley instead of a random depression.
///   3. **Grass-shelf terraces** -- the low ground is quantised into shelves with a smooth riser, which is
///      the fantasy "plateau meadow" silhouette; the mask keeps it off the peaks and off the cliffs.
///   4. **Ecology weights** -- grass / moss / rock / flowers / sand / snow / dirt / gravel derived from
///      normalised height + slope + curvature + two noise gates, normalised and quantised to bytes so the
///      CPU reference and the GPU (which reads the SAME bytes) can never disagree about a weight.
[[nodiscard]] inline bool GenerateHeightfield(
	const FTerrainConfig& Config, FGeneratedHeightfield& Out) noexcept
{
	const std::uint32_t Requested = (Config.HeightmapResolution < 17u) ? 17u
		: ((Config.HeightmapResolution > 2049u) ? 2049u : Config.HeightmapResolution);
	const std::uint32_t Resolution = Requested;

	Out.Heights.assign(static_cast<std::size_t>(Resolution) * Resolution, 0.0f);
	Out.Splat.assign(static_cast<std::size_t>(Resolution) * Resolution * KTerrainMaxMaterialLayers,
		static_cast<std::uint8_t>(0));
	Out.Resolution = Resolution;
	Out.bValid = false;
	Out.TileSize = KTerrainEditTileSize;
	Out.TileCountX = 0u;
	Out.TileCountZ = 0u;
	Out.TileMinHeights.clear();
	Out.TileMaxHeights.clear();

	if (!(Config.WorldSizeX > 1.0f) || !(Config.WorldSizeZ > 1.0f) || !(Config.HeightScale > 0.0f))
	{
		return false;
	}

	const float InvDenominator = 1.0f / static_cast<float>(Resolution - 1u);
	const float HeightScale = Config.HeightScale;
	const std::uint32_t Seed = Config.RngSeed;
	constexpr float KTerraces = 0.055f;

	// ── Pass 1: the shape ────────────────────────────────────────────────────────────────────────
	for (std::uint32_t J = 0; J < Resolution; ++J)
	{
		const float V = static_cast<float>(J) * InvDenominator;
		for (std::uint32_t I = 0; I < Resolution; ++I)
		{
			const float U = static_cast<float>(I) * InvDenominator;

			// 1) Mountains: two scales, ridges dominant, a little broad undulation underneath.
			const float Ridge = RidgedFbm(U * 3.1f, V * 3.1f, Seed);
			const float Broad = ValueNoise2D(U * 1.7f + 11.3f, V * 1.7f + 4.9f, Seed ^ 0x51u);
			const float Detail = ValueNoise2D(U * 13.0f, V * 13.0f, Seed ^ 0x9Du);
			float H = Ridge * 0.80f + Broad * 0.12f + Detail * 0.08f;
			H = std::pow(H, 1.25f);

			// 2) Eroded river: a meandering centre line, a trough at the centre, lowered banks around it.
			const float RiverCentre = 0.5f + 0.145f * std::sin(V * 5.7f) + 0.045f * std::sin(V * 17.3f + 1.1f);
			const float RiverDistance = std::fabs(U - RiverCentre);
			const float RiverCore = 1.0f - SmoothStep(0.0f, 0.070f, RiverDistance);
			H *= (1.0f - 0.72f * RiverCore);
			H *= 0.62f + 0.38f * SmoothStep(0.070f, 0.180f, RiverDistance);

			// 3) Grass-shelf terraces on the low ground only.
			const float Scaled = H / KTerraces;
			const float Shelf = std::floor(Scaled);
			const float Fraction = Scaled - Shelf;
			const float Riser = SmoothStep(0.55f, 0.95f, Fraction);
			const float Terraced = (Shelf + Riser) * KTerraces;
			const float TerraceMask = (1.0f - SmoothStep(0.10f, 0.42f, H)) * 0.72f;
			H = TerrainMix(H, Terraced, TerraceMask);

			H = (H > 0.0f) ? ((H < 1.0f) ? H : 1.0f) : 0.0f;
			Out.Heights[static_cast<std::size_t>(J) * Resolution + I] = H * HeightScale;
		}
	}

	// ── Pass 2: slope / curvature driven ecology weights ────────────────────────────────────────
	const float StepX = Config.WorldSizeX / static_cast<float>(Resolution);
	const float StepZ = Config.WorldSizeZ / static_cast<float>(Resolution);
	float       MinHeight = Out.Heights[0];
	float       MaxHeight = Out.Heights[0];

	std::array<float, KTerrainMaxMaterialLayers> Weights{};
	for (std::uint32_t J = 0; J < Resolution; ++J)
	{
		const float V = static_cast<float>(J) * InvDenominator;
		const std::uint32_t JM = (J == 0u) ? 0u : (J - 1u);
		const std::uint32_t JP = (J + 1u < Resolution) ? (J + 1u) : (Resolution - 1u);
		for (std::uint32_t I = 0; I < Resolution; ++I)
		{
			const std::uint32_t IM = (I == 0u) ? 0u : (I - 1u);
			const std::uint32_t IP = (I + 1u < Resolution) ? (I + 1u) : (Resolution - 1u);
			const float U = static_cast<float>(I) * InvDenominator;

			const std::size_t Centre = static_cast<std::size_t>(J) * Resolution + I;
			const float       H = Out.Heights[Centre];
			if (H < MinHeight)
			{
				MinHeight = H;
			}
			if (H > MaxHeight)
			{
				MaxHeight = H;
			}

			const float HeightNormalised = (HeightScale > 0.0f) ? (H / HeightScale) : 0.0f;
			const float HeightLeft = Out.Heights[static_cast<std::size_t>(J) * Resolution + IM];
			const float HeightRight = Out.Heights[static_cast<std::size_t>(J) * Resolution + IP];
			const float HeightDown = Out.Heights[static_cast<std::size_t>(JM) * Resolution + I];
			const float HeightUp = Out.Heights[static_cast<std::size_t>(JP) * Resolution + I];

			const float DhDx = (HeightRight - HeightLeft) / ((2.0f * StepX > 1.0e-5f) ? (2.0f * StepX) : 1.0e-5f);
			const float DhDz = (HeightUp - HeightDown) / ((2.0f * StepZ > 1.0e-5f) ? (2.0f * StepZ) : 1.0e-5f);
			const float InvLength = 1.0f / std::sqrt(DhDx * DhDx + 1.0f + DhDz * DhDz);
			const float NormalY = InvLength;
			const float Slope = 1.0f - NormalY;

			// Positive curvature == a local bump (a crest), negative == a hollow (a gully). Erosion scars
			// and scree follow the crests, moss and damp follow the hollows.
			const float Curvature = (HeightLeft + HeightRight + HeightDown + HeightUp) * 0.25f - H;
			const float Crest = SmoothStep(0.0f, 2.5f, Curvature);

			const float GateA = ValueNoise2D(U * 9.0f, V * 9.0f, Seed ^ 0x1Fu);
			const float GateB = ValueNoise2D(U * 23.0f + 3.7f, V * 23.0f + 8.1f, Seed ^ 0x77u);

			const float LowGround = 1.0f - SmoothStep(0.015f, 0.115f, HeightNormalised);
			const float HighGround = SmoothStep(0.66f, 0.90f, HeightNormalised);
			const float Flatness = 1.0f - SmoothStep(0.10f, 0.55f, Slope);
			const float Steepness = SmoothStep(0.16f, 0.55f, Slope);

			// 0 Grass: the low, flat, sunlit meadow.
			Weights[0] = Flatness * (1.0f - HighGround) * (0.55f + 0.45f * GateA);
			// 1 Moss: the damp hollows of the mid ground.
			Weights[1] = Flatness * (1.0f - SmoothStep(0.30f, 0.68f, HeightNormalised))
				* (0.30f + 0.70f * GateB) * (1.0f - Crest) * 0.85f;
			// 2 Rock: the cliffs, plus the high scree where even a gentle slope is bare stone.
			Weights[2] = Steepness * (0.70f + 0.30f * GateB) * 1.30f + HighGround * 0.35f
				+ Crest * Steepness * 0.35f;
			// 3 Flowers: a patchy fantasy wash on flat, mid-height grass.
			Weights[3] = SmoothStep(0.58f, 0.86f, GateB) * Flatness
				* (1.0f - SmoothStep(0.10f, 0.30f, Slope)) * 0.95f;
			// 4 Sand: the river banks and the lowest sediment.
			Weights[4] = LowGround * (0.55f + 0.45f * GateB) * (1.0f - 0.5f * Steepness);
			// 5 Snow: the caps, but not on a wall too steep to hold it.
			Weights[5] = HighGround * (1.0f - SmoothStep(0.42f, 0.80f, Slope));
			// 6 Dirt: the erosion band between the meadow and the stone.
			Weights[6] = SmoothStep(0.10f, 0.32f, Slope) * (1.0f - SmoothStep(0.45f, 0.78f, Slope))
				* (0.45f + 0.55f * GateA);
			// 7 Gravel: the river bed itself, plus crest scree.
			Weights[7] = (1.0f - SmoothStep(0.010f, 0.060f, HeightNormalised)) * (0.50f + 0.50f * GateB)
				+ Crest * 0.18f;

			float Sum = 0.0f;
			for (std::uint32_t Layer = 0; Layer < KTerrainMaxMaterialLayers; ++Layer)
			{
				Weights[Layer] = (Weights[Layer] > 0.0f) ? Weights[Layer] : 0.0f;
				Sum += Weights[Layer];
			}
			if (!(Sum > 1.0e-6f))
			{
				Weights[0] = 1.0f;
				Sum = 1.0f;
			}
			const float InvSum = 1.0f / Sum;
			for (std::uint32_t Layer = 0; Layer < KTerrainMaxMaterialLayers; ++Layer)
			{
				const float Normalised = Weights[Layer] * InvSum;
				const long  Quantised = std::lround(Normalised * 255.0f);
				const long  Clamped = (Quantised < 0) ? 0 : ((Quantised > 255) ? 255 : Quantised);
				Out.Splat[Centre * KTerrainMaxMaterialLayers + Layer] =
					static_cast<std::uint8_t>(Clamped);
			}
		}
	}

	Out.MinHeight = MinHeight;
	Out.MaxHeight = MaxHeight;
	Out.bValid = true;

	// M7 Phase 1: build the CDLOD min/max tile cache HERE, once per generated field, so every consumer of
	// `NodeHeightRange` (the quadtree walk, the depth pass, the material route) is accelerated by the SAME
	// table -- and so a field that was never edited already has a fully populated cache.
	RebuildAllTileBounds(Out);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Sampling (bit-for-bit the fetch the shader performs)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `(TexelX, Fx)` of a world X inside the height field, mirroring `TerrainWorldToUv` + `texelFetch`.
struct FTexelAddress
{
	std::uint32_t Base0 = 0; ///< The unclamped `floor(Texel)` texel, already wrapped into the image.
	std::uint32_t Base1 = 0; ///< `Base0 + 1`, clamped to the last texel.
	float         Fraction = 0.0f;
};

/// @brief Maps one world coordinate to a texel pair + a bilinear fraction.
///
/// The UNCLAMPED floor defines the fraction (exactly like the shader's `F = Texel - vec2(Base)`), while the
/// texel indices are clamped: that is what makes a query outside the world answer the edge height instead
/// of wrapping around or reading out of bounds.
[[nodiscard]] inline FTexelAddress AddressAxis(float World, float WorldSize, std::uint32_t Resolution) noexcept
{
	const float Uv = World / WorldSize + 0.5f;
	const float Texel = Uv * static_cast<float>(Resolution) - 0.5f;
	const float FloorValue = std::floor(Texel);
	const std::int64_t Base = static_cast<std::int64_t>(FloorValue);
	const std::int64_t MaxIndex = static_cast<std::int64_t>(Resolution) - 1;
	FTexelAddress Address;
	Address.Fraction = Texel - FloorValue;
	const std::int64_t Clamped0 = (Base < 0) ? 0 : ((Base > MaxIndex) ? MaxIndex : Base);
	const std::int64_t Clamped1 = (Base + 1 < 0) ? 0 : ((Base + 1 > MaxIndex) ? MaxIndex : (Base + 1));
	Address.Base0 = static_cast<std::uint32_t>(Clamped0);
	Address.Base1 = static_cast<std::uint32_t>(Clamped1);
	return Address;
}

/// @brief Bilinear height at a world position (metres), matching `TerrainHeightAt` in the GLSL snippet.
[[nodiscard]] inline float SampleHeightBilinear(const FGeneratedHeightfield& Field,
	const FTerrainConfig& Config, float WorldX, float WorldZ) noexcept
{
	if (!Field.bValid || Field.Resolution < 2u)
	{
		return 0.0f;
	}
	const FTexelAddress AX = AddressAxis(WorldX, Config.WorldSizeX, Field.Resolution);
	const FTexelAddress AZ = AddressAxis(WorldZ, Config.WorldSizeZ, Field.Resolution);
	const std::uint32_t Res = Field.Resolution;

	const auto At = [&Field, Res](std::uint32_t X, std::uint32_t Z) noexcept
	{
		return Field.Heights[static_cast<std::size_t>(Z) * Res + X];
	};

	const float T00 = At(AX.Base0, AZ.Base0);
	const float T10 = At(AX.Base1, AZ.Base0);
	const float T01 = At(AX.Base0, AZ.Base1);
	const float T11 = At(AX.Base1, AZ.Base1);
	return TerrainMix(TerrainMix(T00, T10, AX.Fraction), TerrainMix(T01, T11, AX.Fraction), AZ.Fraction);
}

/// @brief Bilinear splat sample (8 channels) at a world position, matching `TerrainSplatAt`.
inline void SampleSplatBilinear(const FGeneratedHeightfield& Field, const FTerrainConfig& Config,
	float WorldX, float WorldZ, std::span<float> OutWeights) noexcept
{
	for (float& Weight : OutWeights)
	{
		Weight = 0.0f;
	}
	if (!Field.bValid || Field.Resolution < 2u || OutWeights.size() < KTerrainMaxMaterialLayers)
	{
		return;
	}
	const FTexelAddress AX = AddressAxis(WorldX, Config.WorldSizeX, Field.Resolution);
	const FTexelAddress AZ = AddressAxis(WorldZ, Config.WorldSizeZ, Field.Resolution);
	const std::uint32_t Res = Field.Resolution;
	const float InvByte = 1.0f / 255.0f;

	const auto At = [&Field, Res, InvByte](std::uint32_t X, std::uint32_t Z, std::uint32_t Layer) noexcept
	{
		const std::size_t Index =
			(static_cast<std::size_t>(Z) * Res + X) * KTerrainMaxMaterialLayers + Layer;
		return static_cast<float>(Field.Splat[Index]) * InvByte;
	};

	for (std::uint32_t Layer = 0; Layer < KTerrainMaxMaterialLayers; ++Layer)
	{
		const float T00 = At(AX.Base0, AZ.Base0, Layer);
		const float T10 = At(AX.Base1, AZ.Base0, Layer);
		const float T01 = At(AX.Base0, AZ.Base1, Layer);
		const float T11 = At(AX.Base1, AZ.Base1, Layer);
		const float Bottom = TerrainMix(T00, T10, AX.Fraction);
		const float Top = TerrainMix(T01, T11, AX.Fraction);
		OutWeights[Layer] = TerrainMix(Bottom, Top, AZ.Fraction);
	}
}

/// @brief Bilinear height + the central-difference normal, matching `TerrainNormalAt`.
[[nodiscard]] inline bool SampleHeightAndNormal(const FGeneratedHeightfield& Field, const FTerrainConfig& Config,
	float WorldX, float WorldZ, float& OutHeight, FVec3& OutNormal) noexcept
{
	if (!Field.bValid || Field.Resolution < 2u)
	{
		OutHeight = 0.0f;
		OutNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		return false;
	}
	const float StepX = Config.WorldSizeX / static_cast<float>(Field.Resolution);
	const float StepZ = Config.WorldSizeZ / static_cast<float>(Field.Resolution);
	const float SafeStepX = (2.0f * StepX > 1.0e-5f) ? StepX : 5.0e-6f;
	const float SafeStepZ = (2.0f * StepZ > 1.0e-5f) ? StepZ : 5.0e-6f;

	OutHeight = SampleHeightBilinear(Field, Config, WorldX, WorldZ);
	const float Left = SampleHeightBilinear(Field, Config, WorldX - SafeStepX, WorldZ);
	const float Right = SampleHeightBilinear(Field, Config, WorldX + SafeStepX, WorldZ);
	const float Down = SampleHeightBilinear(Field, Config, WorldX, WorldZ - SafeStepZ);
	const float Up = SampleHeightBilinear(Field, Config, WorldX, WorldZ + SafeStepZ);
	const float DenominatorX = (2.0f * SafeStepX > 1.0e-5f) ? (2.0f * SafeStepX) : 1.0e-5f;
	const float DenominatorZ = (2.0f * SafeStepZ > 1.0e-5f) ? (2.0f * SafeStepZ) : 1.0e-5f;
	const float DhDx = (Right - Left) / DenominatorX;
	const float DhDz = (Up - Down) / DenominatorZ;
	const float Length = std::sqrt(DhDx * DhDx + 1.0f + DhDz * DhDz);
	const float Inv = (Length > 1.0e-9f) ? (1.0f / Length) : 1.0f;
	OutNormal = FVec3{ -DhDx * Inv, Inv, -DhDz * Inv };
	return std::isfinite(OutHeight) && std::isfinite(OutNormal.X);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The CPU surface reference (Height-Lerp + triplanar), mirroring the GLSL expression by expression
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Evaluates the whole terrain surface at one world position.
///
/// This is the specification the GPU fragment stage implements: the same bilinear fetch, the same
/// Height-Lerp, the same triplanar weights, the same detail sines and the same accumulation ORDER (which
/// matters at float precision). `MahoSandbox` and the RHIDemo's RVT pixel check both grade against it.
[[nodiscard]] inline bool EvaluateSurface(const FTerrainConfig& Config,
	std::span<const FTerrainMaterialLayer> Layers, const FGeneratedHeightfield& Field, float WorldX,
	float WorldZ, FTerrainSurfaceSample& Out) noexcept
{
	Out = FTerrainSurfaceSample{};
	if (!Field.bValid || Layers.empty())
	{
		return false;
	}

	if (!SampleHeightAndNormal(Field, Config, WorldX, WorldZ, Out.Height, Out.Normal))
	{
		return false;
	}

	SampleSplatBilinear(Field, Config, WorldX, WorldZ,
		std::span<float>(Out.SplatWeights.data(), Out.SplatWeights.size()));

	if (!TerrainHeightLerpWeights(Layers, std::span<const float>(Out.SplatWeights.data(),
									   Out.SplatWeights.size()),
			Config.BlendDepth,
			std::span<float>(Out.EffectiveWeights.data(), Out.EffectiveWeights.size())))
	{
		return false;
	}

	Out.TriplanarWeights = TerrainTriplanarWeights(Out.Normal, Config.TriplanarSharpness);
	Out.SlopeBlend = TerrainSlopeBlend(Out.Normal, Config.SlopeThreshold);
	Out.bTriplanar = ((1.0f - Out.Normal.Y) > Config.SlopeThreshold);

	const std::size_t LayerCount =
		(Layers.size() < KTerrainMaxMaterialLayers) ? Layers.size() : KTerrainMaxMaterialLayers;

	FVec3 Albedo{ 0.0f, 0.0f, 0.0f };
	float Roughness = 0.0f;
	for (std::size_t Index = 0; Index < LayerCount; ++Index)
	{
		const FTerrainMaterialLayer& Layer = Layers[Index];
		const float Weight = Out.EffectiveWeights[Index];
		const float Tiling = Layer.TilingScale;
		const float Strength = Layer.SlopeTriplanarStrength;

		const float DetailXZ = TerrainDetailSample(
			FVec2{ WorldX * Tiling, WorldZ * Tiling });
		const float DetailYZ = TerrainDetailSample(
			FVec2{ WorldZ * Tiling, Out.Height * Tiling });
		const float DetailXY = TerrainDetailSample(
			FVec2{ WorldX * Tiling, Out.Height * Tiling });
		const float Tri = Out.TriplanarWeights.Y * DetailXZ + Out.TriplanarWeights.X * DetailYZ
			+ Out.TriplanarWeights.Z * DetailXY;
		const float Blend = (Out.SlopeBlend * Strength > 0.0f)
			? ((Out.SlopeBlend * Strength < 1.0f) ? (Out.SlopeBlend * Strength) : 1.0f)
			: 0.0f;
		const float Detail = TerrainMix(DetailXZ, Tri, Blend);

		Albedo.X += (Weight * Layer.BaseColor.X) * Detail;
		Albedo.Y += (Weight * Layer.BaseColor.Y) * Detail;
		Albedo.Z += (Weight * Layer.BaseColor.Z) * Detail;
		Roughness += Weight * Layer.Roughness;
	}

	Out.Albedo = Albedo;
	Out.Roughness = (Roughness > 0.0f) ? ((Roughness < 1.0f) ? Roughness : 1.0f) : 0.0f;
	for (std::size_t Index = LayerCount; Index < KTerrainMaxMaterialLayers; ++Index)
	{
		Out.EffectiveWeights[Index] = 0.0f;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The CDLOD quadtree selector
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One node of the quadtree walk (a stack entry, never stored long term).
struct FCdlodStackEntry
{
	float         MinX = 0.0f;
	float         MinZ = 0.0f;
	float         Size = 0.0f;
	float         MinHeight = 0.0f;
	float         MaxHeight = 0.0f;
	std::uint32_t Level = 0;
};

/// @brief Distance from a point to an axis-aligned XZ rectangle (`0` when inside).
[[nodiscard]] inline float RectDistanceXZ(FVec3 Point, float MinX, float MinZ, float MaxX, float MaxZ) noexcept
{
	const float DeltaX = (Point.X < MinX) ? (MinX - Point.X) : ((Point.X > MaxX) ? (Point.X - MaxX) : 0.0f);
	const float DeltaZ = (Point.Z < MinZ) ? (MinZ - Point.Z) : ((Point.Z > MaxZ) ? (Point.Z - MaxZ) : 0.0f);
	return std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);
}

/// @brief Conservative frustum test of one node's AABB (`false` == provably outside, so it is culled).
[[nodiscard]] inline bool NodeVisible(std::span<const FVec4> Planes, float MinX, float MinY, float MinZ,
	float MaxX, float MaxY, float MaxZ) noexcept
{
	for (std::size_t Index = 0; Index < KTerrainFrustumPlaneCount && Index < Planes.size(); ++Index)
	{
		const FVec4& Plane = Planes[Index];
		// The AABB's "positive vertex": the corner furthest along the plane normal.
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

/// @brief The height range a node's UV rect covers (the texels the rect touches, clamped to the field).
///
/// M7 Phase 1: EXACT, but no longer O(texels). The covered texel range is partitioned by the tile cache,
/// so every tile that lies COMPLETELY inside the node contributes its precomputed min/max (four float
/// reads per 16x16 block) and only the node's ragged border -- the sub-blocks the tiles only partially
/// cover -- is scanned texel by texel. Because the tiles partition the field, the answer is identical to
/// the old full scan for EVERY node (a root node on `2049 x 2049` drops from ~4.2 M texel reads to ~16 K).
inline void NodeHeightRange(const FGeneratedHeightfield& Field, const FTerrainConfig& Config, float MinX,
	float MinZ, float Size, float& OutMinHeight, float& OutMaxHeight) noexcept
{
	OutMinHeight = 0.0f;
	OutMaxHeight = 0.0f;
	if (!Field.bValid || Field.Resolution < 2u)
	{
		return;
	}
	const std::uint32_t Res = Field.Resolution;
	const float U0 = MinX / Config.WorldSizeX + 0.5f;
	const float U1 = (MinX + Size) / Config.WorldSizeX + 0.5f;
	const float V0 = MinZ / Config.WorldSizeZ + 0.5f;
	const float V1 = (MinZ + Size) / Config.WorldSizeZ + 0.5f;

	const auto ClampIndex = [Res](float Value) noexcept
	{
		const std::int64_t Index = static_cast<std::int64_t>(std::floor(Value));
		const std::int64_t MaxIndex = static_cast<std::int64_t>(Res) - 1;
		return static_cast<std::uint32_t>((Index < 0) ? 0 : ((Index > MaxIndex) ? MaxIndex : Index));
	};

	const std::uint32_t I0 = ClampIndex(U0 * static_cast<float>(Res));
	const std::uint32_t I1 = ClampIndex(U1 * static_cast<float>(Res));
	const std::uint32_t J0 = ClampIndex(V0 * static_cast<float>(Res));
	const std::uint32_t J1 = ClampIndex(V1 * static_cast<float>(Res));

	float MinHeight = Field.Heights[static_cast<std::size_t>(J0) * Res + I0];
	float MaxHeight = MinHeight;

	// The cache is valid whenever the field is valid (`RebuildAllTileBounds` runs at generation time and
	// `RebuildTileBoundsForRect` after every edit). A field constructed by hand without it falls back to the
	// exact scan below instead of reading a stale table.
	const std::uint32_t TileSize = (Field.TileSize == 0u) ? KTerrainEditTileSize : Field.TileSize;
	const bool bTileCache = Field.TileCountX > 0u && Field.TileCountZ > 0u
		&& Field.TileMinHeights.size() == static_cast<std::size_t>(Field.TileCountX) * Field.TileCountZ
		&& Field.TileMaxHeights.size() == Field.TileMinHeights.size();

	const auto ScanBlock = [&Field, Res, &MinHeight, &MaxHeight](std::uint32_t Col0, std::uint32_t Col1,
		std::uint32_t Row0, std::uint32_t Row1) noexcept
	{
		for (std::uint32_t J = Row0; J <= Row1; ++J)
		{
			const std::size_t Row = static_cast<std::size_t>(J) * Res;
			for (std::uint32_t I = Col0; I <= Col1; ++I)
			{
				const float Height = Field.Heights[Row + I];
				MinHeight = (Height < MinHeight) ? Height : MinHeight;
				MaxHeight = (Height > MaxHeight) ? Height : MaxHeight;
			}
		}
	};

	if (!bTileCache)
	{
		ScanBlock(I0, I1, J0, J1);
		OutMinHeight = MinHeight;
		OutMaxHeight = MaxHeight;
		return;
	}

	// Partition the covered texel range into `(tile intersection)` blocks. A block whose rows AND columns
	// both equal the tile's own extent is fully covered by that tile, so its precomputed pair is exact;
	// every other block (the border) is scanned. The blocks tile the range exactly, so no texel is missed
	// and none is visited twice.
	const std::uint32_t TileZ0 = J0 / TileSize;
	const std::uint32_t TileZ1 = J1 / TileSize;
	const std::uint32_t TileX0 = I0 / TileSize;
	const std::uint32_t TileX1 = I1 / TileSize;
	for (std::uint32_t TileZ = TileZ0; TileZ <= TileZ1; ++TileZ)
	{
		const std::uint32_t TileRow0 = TileZ * TileSize;
		const std::uint32_t TileRow1 = (std::min)(TileRow0 + TileSize, Res) - 1u;
		const std::uint32_t Row0 = (std::max)(J0, TileRow0);
		const std::uint32_t Row1 = (std::min)(J1, TileRow1);
		const bool bFullRows = (Row0 == TileRow0) && (Row1 == TileRow1);
		for (std::uint32_t TileX = TileX0; TileX <= TileX1; ++TileX)
		{
			const std::uint32_t TileCol0 = TileX * TileSize;
			const std::uint32_t TileCol1 = (std::min)(TileCol0 + TileSize, Res) - 1u;
			const std::uint32_t Col0 = (std::max)(I0, TileCol0);
			const std::uint32_t Col1 = (std::min)(I1, TileCol1);
			const bool bFullCols = (Col0 == TileCol0) && (Col1 == TileCol1);
			if (bFullRows && bFullCols)
			{
				const std::size_t TileIndex =
					static_cast<std::size_t>(TileZ) * Field.TileCountX + TileX;
				const float TileMin = Field.TileMinHeights[TileIndex];
				const float TileMax = Field.TileMaxHeights[TileIndex];
				MinHeight = (TileMin < MinHeight) ? TileMin : MinHeight;
				MaxHeight = (TileMax > MaxHeight) ? TileMax : MaxHeight;
				continue;
			}
			ScanBlock(Col0, Col1, Row0, Row1);
		}
	}

	OutMinHeight = MinHeight;
	OutMaxHeight = MaxHeight;
}

/// @brief Walks the quadtree and fills `OutNodes` with the CDLOD cut for one camera + frustum.
///
/// Subdivision rule (one line, and the whole reason the LOD switch is crack-free):
/// a node at level `L` splits while `XZ distance < TerrainLevelSplitRadius(Config, L)`, which is exactly
/// `MorphEnd[L + 1]`. A child therefore reaches `t == 1` (parent lattice) at the same distance its parent
/// becomes active, and its parent is still at `t == 0` (its own natural lattice) there.
/// @param OutDropped When non-null, receives how many frontier nodes the capacity could not hold (`0` in
///        every normal frame). It exists because a silently truncated frontier is the ONE way this
///        function can produce a HOLE in the terrain -- the exact symptom "the ground stopped existing
///        out there" -- so the caller must be able to observe it instead of guessing.
/// @return How many patches were written (`<= OutNodes.size()`).
[[nodiscard]] inline std::uint32_t SelectCdlodNodes(const FTerrainConfig& Config,
	const FGeneratedHeightfield& Field, FVec3 CameraPos, std::span<const FVec4> FrustumPlanes,
	std::span<FTerrainPatchInstance> OutNodes, std::uint32_t* OutDropped = nullptr) noexcept
{
	if (OutDropped != nullptr)
	{
		*OutDropped = 0u;
	}
	if (OutNodes.empty())
	{
		return 0u;
	}
	const std::uint32_t LodLevels = (Config.LodLevels < 1u) ? 1u : ((Config.LodLevels > 16u) ? 16u : Config.LodLevels);
	const float WorldMinX = -0.5f * Config.WorldSizeX;
	const float WorldMinZ = -0.5f * Config.WorldSizeZ;
	const float WorldMaxX = 0.5f * Config.WorldSizeX;
	const float WorldMaxZ = 0.5f * Config.WorldSizeZ;
	const float RootSize = (Config.WorldSizeX > Config.WorldSizeZ) ? Config.WorldSizeX : Config.WorldSizeZ;
	if (!(RootSize > 0.0f) || !Field.bValid)
	{
		return 0u;
	}

	const float RootMinX = -0.5f * RootSize;
	const float RootMinZ = -0.5f * RootSize;

	FTerrainPatchInstance* Scratch = OutNodes.data();
	const std::size_t      Capacity = OutNodes.size();
	std::size_t            Count = 0u;

	// The explicit stack never exceeds four entries per level (a quadtree frontier).
	std::vector<FCdlodStackEntry> Stack;
	Stack.reserve(static_cast<std::size_t>(LodLevels) * 4u + 8u);

	FCdlodStackEntry Root;
	Root.MinX = RootMinX;
	Root.MinZ = RootMinZ;
	Root.Size = RootSize;
	Root.Level = 0u;
	NodeHeightRange(Field, Config, Root.MinX, Root.MinZ, Root.Size, Root.MinHeight, Root.MaxHeight);
	Stack.push_back(Root);

	const float Padding = (Config.CullBoundsPadding > 0.0f) ? Config.CullBoundsPadding : 0.0f;

	while (!Stack.empty() && Count < Capacity)
	{
		const FCdlodStackEntry Node = Stack.back();
		Stack.pop_back();

		const float MaxX = Node.MinX + Node.Size;
		const float MaxZ = Node.MinZ + Node.Size;

		// Outside the world rectangle entirely -> nothing to draw there (no phantom skirt patches).
		if (MaxX <= WorldMinX || Node.MinX >= WorldMaxX || MaxZ <= WorldMinZ || Node.MinZ >= WorldMaxZ)
		{
			continue;
		}

		if (!NodeVisible(FrustumPlanes, Node.MinX, Node.MinHeight - Padding, Node.MinZ, MaxX,
				Node.MaxHeight + Padding, MaxZ))
		{
			continue;
		}

		const bool bCanSplit = (Node.Level + 1u) < LodLevels;
		const float SplitRadius = TerrainLevelSplitRadius(Config, Node.Level);
		const float Distance = RectDistanceXZ(CameraPos, Node.MinX, Node.MinZ, MaxX, MaxZ);

		if (bCanSplit && Distance < SplitRadius)
		{
			const float ChildSize = Node.Size * 0.5f;
			const std::uint32_t ChildLevel = Node.Level + 1u;
			for (std::uint32_t Child = 0; Child < 4u; ++Child)
			{
				FCdlodStackEntry Entry;
				Entry.MinX = Node.MinX + ((Child & 1u) != 0u ? ChildSize : 0.0f);
				Entry.MinZ = Node.MinZ + ((Child & 2u) != 0u ? ChildSize : 0.0f);
				Entry.Size = ChildSize;
				Entry.Level = ChildLevel;
				NodeHeightRange(Field, Config, Entry.MinX, Entry.MinZ, Entry.Size, Entry.MinHeight,
					Entry.MaxHeight);
				Stack.push_back(Entry);
			}
			continue;
		}

		FTerrainPatchInstance& Patch = Scratch[Count];
		Patch = FTerrainPatchInstance{};
		Patch.UvRect = FVec4{ Node.MinX / Config.WorldSizeX + 0.5f, Node.MinZ / Config.WorldSizeZ + 0.5f,
			MaxX / Config.WorldSizeX + 0.5f, MaxZ / Config.WorldSizeZ + 0.5f };
		Patch.WorldOffset = FVec2{ Node.MinX, Node.MinZ };
		Patch.ScaleXZ = Node.Size;
		Patch.MorphStart = TerrainLevelMorphStart(Config, Node.Level);
		Patch.MorphEnd = TerrainLevelMorphEnd(Config, Node.Level);
		Patch.MinHeight = Node.MinHeight;
		Patch.MaxHeight = Node.MaxHeight;
		Patch.LodLevel = Node.Level;
		Patch.WorldCenter = FVec2{ Node.MinX + Node.Size * 0.5f, Node.MinZ + Node.Size * 0.5f };
		const float HalfSize = Node.Size * 0.5f;
		const float HalfHeight = (Node.MaxHeight - Node.MinHeight) * 0.5f;
		Patch.BoundingRadius = std::sqrt(HalfSize * HalfSize * 2.0f + HalfHeight * HalfHeight);
		Patch.Flags = 0u;
		++Count;
	}

	// The capacity ran out before the frontier did: report the nodes that were never emitted, so a caller
	// sees "the cut was truncated" instead of a hole it cannot explain. Every normal frame reports 0 (the
	// frontier of a bounded quadtree is a few dozen patches).
	if (OutDropped != nullptr && !Stack.empty())
	{
		*OutDropped = static_cast<std::uint32_t>(Stack.size());
	}
	return static_cast<std::uint32_t>(Count);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The vertex-stage morph, evaluable on the CPU (the Sandbox grades the zero-crack property with it)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One patch vertex after the continuous morph, exactly as the vertex shader computes it.
///
/// @param LocalX / LocalZ The vertex's normalised patch-local position in `[0, 1]`.
/// @param OutPosition Receives the morphed world position (Y == the sampled height).
/// @return `false` when the patch or the field is invalid.
[[nodiscard]] inline bool MorphPatchVertex(const FTerrainConfig& Config, const FGeneratedHeightfield& Field,
	const FTerrainPatchInstance& Patch, float LocalX, float LocalZ, FVec3 CameraPos,
	FVec3& OutPosition) noexcept
{
	if (!Field.bValid || !(Patch.ScaleXZ > 0.0f))
	{
		return false;
	}
	const float GridSize = static_cast<float>((Config.PatchGridSize > 0u) ? Config.PatchGridSize : 16u);
	const float UnmorphedX = Patch.WorldOffset.X + LocalX * Patch.ScaleXZ;
	const float UnmorphedZ = Patch.WorldOffset.Y + LocalZ * Patch.ScaleXZ;

	const float DeltaX = UnmorphedX - CameraPos.X;
	const float DeltaZ = UnmorphedZ - CameraPos.Z;
	const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

	const float Factor = TerrainMorphFactor(Distance, Patch.MorphStart, Patch.MorphEnd);
	const float MorphedX = TerrainMorphLocalCoordinate(LocalX * GridSize, Factor) / GridSize;
	const float MorphedZ = TerrainMorphLocalCoordinate(LocalZ * GridSize, Factor) / GridSize;

	OutPosition.X = Patch.WorldOffset.X + MorphedX * Patch.ScaleXZ;
	OutPosition.Z = Patch.WorldOffset.Y + MorphedZ * Patch.ScaleXZ;
	OutPosition.Y = SampleHeightBilinear(Field, Config, OutPosition.X, OutPosition.Z);
	return true;
}

} // namespace Maho::TerrainDetail
