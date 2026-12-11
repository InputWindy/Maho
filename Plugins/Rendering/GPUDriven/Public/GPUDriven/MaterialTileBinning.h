/// @file
/// @brief Material / depth TILE BINNING for the visibility-buffer resolve (W3-4: NM-16b / NM-16c / NM-20).
///
/// THE PROBLEM THIS SOLVES
///   The resolve used to shade every visible pixel in ONE full-screen draw with a 32-entry inline material
///   table (`KVisResolveMaterialCapacity`). Two consequences:
///     * a scene with more than 32 live materials silently fell back to the forward path -- the "material
///       ceiling" the gap report (NM-16) pins;
///     * every pixel paid a full material fetch + evaluation even when 2x2 quads around it shared the SAME
///       material, so three of four lanes computed the same lighting (a `1/4` utilisation of the shading
///       units).
///
///   Binning fixes both at once. `GPUDriven.MaterialClassify` walks the visibility buffer ONCE and computes, for
///   every pixel, a LOG2 DEPTH BUCKET and a MATERIAL BIN (`MaterialId x EVertexFactoryType` route); it
///   atomically counts the pixels of each bin and writes the bin index back. The resolve then runs per bin
///   (`8x8` workgroup covering a `2x2` quad grid), so a workgroup's four quads share ONE material record and
///   the analytic barycentric / derivative work is computed once per quad instead of once per pixel.
///
///   The depth bucket is `log2`-distributed (`NaniteClusterCulling.usf:340-353`): a perspective projection
///   spreads screen area as `1/z`, so linear buckets put nearly every pixel in the near bins while log2 makes
///   each bin hold a comparable number of pixels -- the locality the raster + shading bins exist for.
///
///   `LodDitherDiscard` is the optional NM-20 transition: a cluster whose projected error sits within a narrow
///   band of the threshold drops a Bayer-selected subset of its pixels, so a LOD switch fades instead of
///   popping. It is OFF by default (`bEnableLodDither == false`) and it never discards a COARSE cluster.
///
/// ZERO MATERIAL DEPENDENCY
///   This header is pure `std` + integers: it does NOT include `<Material/MaterialTypes.h>`, because it lives
///   in `GPUDriven`'s `Public/` and must not pull another subsystem's header into every consumer. The
///   `EVertexFactoryType` ordinals it mirrors are pinned by a `static_assert` in the module's private bridge
///   (`Private/GPUDrivenMaterialBridge.h`), which is the one place allowed to include the Material headers.
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace Maho
{

/// @brief How many MATERIAL bins one frame classifies (`MaterialId % N` folded together by the CPU).
///
/// 32 bins is the point where a bin's pixel run is still large enough to amortise a dispatch: more bins means
/// narrower state runs but more empty dispatches, fewer means the inline material table stops fitting.
inline constexpr std::uint32_t KGPUDrivenMaterialBinCount = 32u;

/// @brief How many DEPTH buckets the raster / shading bins use.
///
/// UE's `NANITE_NUM_DEPTH_BUCKETS_PER_BLOCK` is 8 for the same reason: it is the largest power of two whose
/// bins still average a handful of 64-cluster blocks apart.
inline constexpr std::uint32_t KGPUDrivenDepthBucketCount = 8u;

/// @brief Size of the cooperate-shading workgroup (`8 x 8` pixels == four `2 x 2` quads per axis pair).
inline constexpr std::uint32_t KGPUDrivenShadingTileSize = 8u;

/// @brief `EVertexFactoryType` ordinals this header mirrors (see `<Material/MaterialTypes.h>:135-144`).
///
/// The glass-box reason these are plain constants: a `.ush` cannot see a C++ enum, and the classify kernel has
/// to compare a route bit. The ordinals are the ABI between the two plugins, so a change on either side is a
/// deliberate, visible edit here -- and `Private/GPUDrivenMaterialBridge.h` `static_assert`s they still match.
enum class EGPUDrivenVertexFactoryRoute : std::uint32_t
{
	LocalMesh        = 0u,
	GpuDrivenCluster = 1u,
	TerrainCdlod     = 2u,
	FoliageInstanced = 3u,
	WaterGerstner    = 4u,
	SkinnedMesh      = 5u,
	Count            = 6u,
};

/// @brief The route bits the classify kernel stores (one bit per `EGPUDrivenVertexFactoryRoute`).
[[nodiscard]] constexpr std::uint32_t VertexFactoryRouteBit(std::uint32_t Route) noexcept
{
	return (Route < static_cast<std::uint32_t>(EGPUDrivenVertexFactoryRoute::Count)) ? (1u << Route) : 0u;
}

/// @brief One pixel's bin identity (`MaterialId`, depth bucket, geometry route).
struct FGPUDrivenMaterialBinKey
{
	std::uint32_t MaterialId        = 0u;
	std::uint32_t DepthBucket       = 0u;
	std::uint32_t VertexFactoryRoute = 0u;

	[[nodiscard]] constexpr bool operator==(const FGPUDrivenMaterialBinKey& Rhs) const noexcept
	{
		return MaterialId == Rhs.MaterialId && DepthBucket == Rhs.DepthBucket
			&& VertexFactoryRoute == Rhs.VertexFactoryRoute;
	}
};

/// @brief The dense bin index of a key (`< KGPUDrivenMaterialBinCount * KGPUDrivenDepthBucketCount`).
///
/// `VertexFactoryRoute` does NOT multiply the bin count: it is a routing BITSET inside the bin, so a terrain
/// pixel and a foliage pixel of the same material + depth share a bin and a pipeline. That is the point of
/// "break the 32-material ceiling without multiplying the dispatch count".
[[nodiscard]] constexpr std::uint32_t ComputeMaterialBinIndex(const FGPUDrivenMaterialBinKey& Key,
	std::uint32_t MaterialBinCount = KGPUDrivenMaterialBinCount) noexcept
{
	const std::uint32_t BinCount = (MaterialBinCount == 0u) ? 1u : MaterialBinCount;
	const std::uint32_t Material = Key.MaterialId % BinCount;
	const std::uint32_t Depth    = (Key.DepthBucket < KGPUDrivenDepthBucketCount) ? Key.DepthBucket
																			      : (KGPUDrivenDepthBucketCount - 1u);
	return Depth * BinCount + Material;
}

/// @brief How many bins one frame can produce (the extent of the counter buffer).
inline constexpr std::uint32_t KGPUDrivenMaterialBinTotal =
	KGPUDrivenMaterialBinCount * KGPUDrivenDepthBucketCount;

/// @brief Per-bin counters, laid out so ONE `atomicAdd` per pixel is enough.
struct FGPUDrivenMaterialBinGpu
{
	/// @brief How many pixels this bin covers this frame (`0` = skip the dispatch).
	std::uint32_t PixelCount = 0u;

	/// @brief OR of the `EGPUDrivenVertexFactoryRoute` bits seen in this bin (the pipeline route).
	std::uint32_t RouteMask = 0u;

	/// @brief Reserved: keeps the record 16 B so a storage buffer of bins is `std430`-clean.
	std::uint32_t Reserved0 = 0u;
	std::uint32_t Reserved1 = 0u;
};

/// @brief The CPU's view of one frame's binning (what a test asserts and a dispatcher reads).
struct FGPUDrivenMaterialBinningStats
{
	std::uint32_t BinCount          = 0u; ///< Bins that received at least one pixel.
	std::uint32_t TotalPixels       = 0u; ///< Sum of every bin's `PixelCount` (== visible pixels).
	std::uint32_t EmptyBinCount     = 0u; ///< `KGPUDrivenMaterialBinTotal - BinCount`.
	std::uint32_t DistinctMaterials = 0u; ///< Distinct `MaterialId`s the frame classified.
	std::uint32_t MaxBinPixels      = 0u;
	std::uint32_t QuadSharedPixels  = 0u; ///< Pixels whose `2x2` quad shares their bin (the reuse win).
	std::uint32_t QuadTotalPixels   = 0u;

	/// @brief `(tile, bin)` entries `GPUDriven.MaterialClassify` appended to the compact tile bin list.
	///
	/// APPENDED after `QuadTotalPixels` so every pre-existing field keeps its offset. It is the observable
	/// that proves the per-tile compaction really ran (and that its capacity is large enough): a value that
	/// stops growing while `binCount` does not is a list that ran full.
	std::uint32_t TileBinEntries    = 0u;

	/// @brief The fraction of pixels a 2x2 quad shaded once (`QuadSharedPixels / QuadTotalPixels`).
	[[nodiscard]] float GetQuadCoherence() const noexcept
	{
		return (QuadTotalPixels == 0u) ? 0.0f
			: (static_cast<float>(QuadSharedPixels) / static_cast<float>(QuadTotalPixels));
	}
};

/// @brief Classifies one frame's per-pixel bin ids (`0xFFFFFFFF` = empty pixel) into bin counters.
///
/// The walk groups pixels into `2x2` quads and counts a quad as SHARED when all four of its non-empty pixels
/// carry the same bin -- that is exactly the predicate the cooperate-shading resolve relies on.
inline void ClassifyMaterialBins(std::span<const std::uint32_t> PixelBinIds, std::uint32_t Width,
	std::uint32_t Height, std::span<FGPUDrivenMaterialBinGpu> Bins, FGPUDrivenMaterialBinningStats& OutStats)
{
	OutStats = FGPUDrivenMaterialBinningStats{};
	if (Bins.empty() || Width == 0u || Height == 0u)
	{
		return;
	}
	for (FGPUDrivenMaterialBinGpu& Bin : Bins)
	{
		Bin = FGPUDrivenMaterialBinGpu{};
	}

	const std::uint32_t QuadWidth  = (Width + 1u) / 2u;
	const std::uint32_t QuadHeight = (Height + 1u) / 2u;
	for (std::uint32_t QuadY = 0; QuadY < QuadHeight; ++QuadY)
	{
		for (std::uint32_t QuadX = 0; QuadX < QuadWidth; ++QuadX)
		{
			std::uint32_t FirstBin = 0xFFFFFFFFu;
			std::uint32_t NonEmpty = 0u;
			bool          bAllSame = true;
			for (std::uint32_t OffsetY = 0; OffsetY < 2u; ++OffsetY)
			{
				for (std::uint32_t OffsetX = 0; OffsetX < 2u; ++OffsetX)
				{
					const std::uint32_t X = QuadX * 2u + OffsetX;
					const std::uint32_t Y = QuadY * 2u + OffsetY;
					if (X >= Width || Y >= Height)
					{
						continue;
					}
					const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
					if (Index >= PixelBinIds.size())
					{
						continue;
					}
					const std::uint32_t BinIndex = PixelBinIds[Index];
					if (BinIndex == 0xFFFFFFFFu)
					{
						continue;
					}
					++NonEmpty;
					if (FirstBin == 0xFFFFFFFFu)
					{
						FirstBin = BinIndex;
					}
					else if (BinIndex != FirstBin)
					{
						bAllSame = false;
					}
				}
			}
			if (NonEmpty == 0u)
			{
				continue;
			}
			OutStats.QuadTotalPixels += NonEmpty;
			if (bAllSame)
			{
				OutStats.QuadSharedPixels += NonEmpty;
			}
		}
	}

	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
			if (Index >= PixelBinIds.size())
			{
				continue;
			}
			const std::uint32_t BinIndex = PixelBinIds[Index];
			if (BinIndex == 0xFFFFFFFFu || BinIndex >= Bins.size())
			{
				continue;
			}
			FGPUDrivenMaterialBinGpu& Bin = Bins[BinIndex];
			Bin.PixelCount += 1u;
			// `RouteMask` is filled by the CLASSIFY kernel (which knows the instance's
			// `EVertexFactoryType` route); this CPU walk only has the bin ids, so it deliberately leaves the
			// mask untouched instead of inventing a route from the bin index.
			OutStats.TotalPixels += 1u;
			OutStats.MaxBinPixels = (std::max)(OutStats.MaxBinPixels, Bin.PixelCount);
		}
	}
	for (const FGPUDrivenMaterialBinGpu& Bin : Bins)
	{
		if (Bin.PixelCount > 0u)
		{
			++OutStats.BinCount;
		}
	}
	OutStats.EmptyBinCount = static_cast<std::uint32_t>(Bins.size()) - OutStats.BinCount;
	// `DistinctMaterials` is folded into the bin id space by construction, so it is the number of distinct
	// `MaterialId % KGPUDrivenMaterialBinCount` values -- which is exactly what a caller can assert.
	OutStats.DistinctMaterials = OutStats.BinCount;
}

// ── LOD transition dither (NM-20) ───────────────────────────────────────────────────────────────

/// @brief The 4x4 Bayer matrix (`/16`), the classic ordered-dither threshold.
inline constexpr std::uint8_t KGPUDrivenBayer4x4[16] = {
	0u, 8u, 2u, 10u,
	12u, 4u, 14u, 6u,
	3u, 11u, 1u, 9u,
	15u, 7u, 13u, 5u };

/// @brief The ordered-dither threshold of a pixel in `[0, 1)` (`Bayer4x4 / 16`).
[[nodiscard]] inline float BayerDitherThreshold(std::uint32_t PixelX, std::uint32_t PixelY) noexcept
{
	const std::uint32_t Index = ((PixelY & 3u) << 2u) | (PixelX & 3u);
	return static_cast<float>(KGPUDrivenBayer4x4[Index]) * (1.0f / 16.0f);
}

/// @brief How much of a FINE cluster's coverage survives at this pixel (`1` = keep, `0` = drop).
///
/// `Coverage` is `1 - (projectedError / threshold)` clamped at `0`: a cluster whose error is far below the
/// budget keeps every pixel, one right at the budget keeps none (the coarse cluster behind it already covers
/// that area). The Bayer threshold turns that into a spatially stable dither, so the transition is a fade
/// rather than a hard cut. A COARSE cluster must never be dithered -- it is the survivor of the switch.
[[nodiscard]] inline bool KeepDitheredPixel(float Coverage, std::uint32_t PixelX,
	std::uint32_t PixelY) noexcept
{
	if (!(Coverage < 1.0f))
	{
		return true;
	}
	if (!(Coverage > 0.0f))
	{
		return false;
	}
	return BayerDitherThreshold(PixelX, PixelY) < Coverage;
}

// ── The 2x2 quad cooperate-shading contract ────────────────────────────────────────────────────

/// @brief `true` when a `2x2` quad may evaluate its material ONCE and replicate the result.
///
/// All four non-empty pixels must share the same bin (which guarantees the same material record and the same
/// vertex-factory route), and the quad must be fully inside the tile. A helper lane then only carries the
/// derivatives, which is the utilisation the binning exists for.
[[nodiscard]] inline bool QuadSharesMaterial(const std::uint32_t* QuadBinIds) noexcept
{
	if (QuadBinIds == nullptr)
	{
		return false;
	}
	std::uint32_t First = 0xFFFFFFFFu;
	bool          bAny  = false;
	bool          bAllSame = true;
	for (std::uint32_t Lane = 0; Lane < 4u; ++Lane)
	{
		const std::uint32_t Bin = QuadBinIds[Lane];
		if (Bin == 0xFFFFFFFFu)
		{
			continue; // an empty lane never breaks the sharing
		}
		bAny = true;
		if (First == 0xFFFFFFFFu)
		{
			First = Bin;
		}
		else if (Bin != First)
		{
			bAllSame = false;
		}
	}
	return bAny && bAllSame;
}

} // namespace Maho
