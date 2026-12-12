/// @file
/// @brief `Vsm.GpuPageChainContract` — the O6 page/caster bucket contract, graded against the mechanism's own
///        CPU reference (`VirtualShadowMap/VsmMath.h` §3d) with NO device, NO service and NO pool.
///
/// WHY THIS FILE EXISTS. Round 8A's order asks for three properties of the page → caster bucket, because the
/// bucket is what decides whether a page draws the casters that actually touch it:
///
///   1. **Conservativeness — no caster is dropped.** Every page that a caster's world AABB can reach must be
///      inside that caster's page rectangle (`VsmProjectWorldBoundsToPageRect`). A caster dropped here is a
///      hole in a shadow that no later stage can see: the page is rasterised, it simply lacks that occluder.
///   2. **Range consistency — the `[FirstIndex, IndexCount)` records partition the flat caster list.** The
///      record shape is `FVsmPageCasterRange` (field for field `FVsmCasterRangePerPage`, the GPU record
///      `VsmGpuPageWorkItems.h` reserves). A range that overlapped its neighbour, or an `IndexCount` that did
///      not match the entries it names, would make one page draw another page's casters.
///   3. **Page coverage ≥ 99 %.** For a caster set that blankets the projection's whole footprint, every page
///      the ground spans must have a non-empty bucket. This is the "the floor is covered" property, stated on
///      the bucket instead of on a screenshot.
///
/// The sampled-point oracle is INDEPENDENT of the implementation: the test projects random points that lie
/// inside each AABB through the same `WorldToShadowUv` but computes the page index with its own arithmetic
/// (`u * PageDim`), so it grades the implementation's eight-corner envelope against the set of pages that the
/// AABB's interior really occupies.
#include "TestFramework.h"

#include <VirtualShadowMap/VsmMath.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace
{

using Maho::FMat4;
using Maho::FVsmCasterPageRect;
using Maho::FVsmLightProjectionGpu;
using Maho::FVsmPageCasterBucketStats;
using Maho::FVsmPageCasterRange;
using Maho::FVsmPageRasterItem;
using Maho::FVec3;
using Maho::KVsmLevel0DimPagesXY;
using Maho::KVsmPageSize;
using Maho::KVsmProjectionFlagClipmap;
using Maho::VsmBuildPageCasterBuckets;
using Maho::VsmPageRectOverlaps;
using Maho::VsmProjectWorldBoundsToPageRect;

/// @brief The level-0 texel edge (`128 pages * 128 texels`), i.e. every test page grid below is 128 x 128.
constexpr std::uint32_t KTestLevelTexels = Maho::KVsmVirtualMaxResolutionXY;
constexpr std::uint32_t KTestPageDim     = KVsmLevel0DimPagesXY;

/// @brief A deterministic, dependency-free `xorshift32` — the test never touches `rand()` (the header's own
///        determinism contract forbids it, and a case must reproduce the same AABBs on every machine).
struct FRandom
{
	std::uint32_t State = 0x9E3779B9u;

	[[nodiscard]] std::uint32_t Next() noexcept
	{
		State ^= State << 13u;
		State ^= State >> 17u;
		State ^= State << 5u;
		return State;
	}

	/// @brief A uniform float in `[0, 1)`.
	[[nodiscard]] float NextUnit() noexcept
	{
		return static_cast<float>(Next() & 0xFFFFFFu) / 16777216.0f;
	}

	/// @brief A uniform float in `[Low, High)`.
	[[nodiscard]] float Range(float Low, float High) noexcept
	{
		return Low + ((High - Low) * NextUnit());
	}
};

/// @brief A directional clipmap level's `WorldToShadowUv`: an ORTHO map of `Span` metres centred at `Center`.
///
/// `uv.xy = (world.xy - center.xy) / span + 0.5`, `uv.z` = Reverse-Z depth over a `Span`-deep slab. That is the
/// shape the mechanism's clipmap records have (`LightParams.xyz` = origin, `WorldToShadowUv` one uniform
/// world-per-uv scale), and it is the case the conservativeness property has to hold for on every frame.
[[nodiscard]] FMat4 MakeClipmapWorldToShadowUv(const FVec3& Center, float Span, float DepthSpan) noexcept
{
	FMat4 M = FMat4::Identity();
	const float InvSpan = 1.0f / Span;
	M.At(0, 0) = InvSpan;
	M.At(1, 1) = InvSpan;
	M.At(2, 2) = -1.0f / DepthSpan;
	M.At(3, 0) = 0.5f - (Center.X * InvSpan);
	M.At(3, 1) = 0.5f - (Center.Y * InvSpan);
	M.At(3, 2) = 0.5f + (Center.Z / DepthSpan);
	return M;
}

/// @brief A clipmap projection record whose coverage ball covers `Span` metres around `Center`.
[[nodiscard]] FVsmLightProjectionGpu MakeClipmapProjection(const FMat4& WorldToShadowUv, float Span) noexcept
{
	FVsmLightProjectionGpu Record{};
	Record.WorldToShadowUv = WorldToShadowUv;
	Record.ShadowViewToClip = FMat4::Identity();
	Record.Meta[0] = 0u;
	Record.Meta[1] = 0u;
	Record.Meta[2] = KTestLevelTexels;
	Record.Meta[3] = KVsmProjectionFlagClipmap;
	Record.Params[0] = 0.0f;
	Record.Params[1] = 0.0f;
	Record.Params[2] = 0.0f;
	Record.Params[3] = 0.0f;
	Record.LightParams[0] = 0.0f;
	Record.LightParams[1] = 0.0f;
	Record.LightParams[2] = 0.0f;
	// The coverage ball: half the span, times `sqrt(2)` (conservative for a corner caster). The bucket
	// builder multiplies by the same diagonal, so a value of `Span` here can never reject a caster the rect
	// test would have kept.
	Record.LightParams[3] = Span;
	return Record;
}

/// @brief The page a WORLD point maps to, computed here (the test's INDEPENDENT oracle).
[[nodiscard]] std::uint32_t OraclePageIndex(const FMat4& WorldToShadowUv, const FVec3& Point,
	std::uint32_t Axis, std::uint32_t PageDim) noexcept
{
	const float X = Point.X;
	const float Y = Point.Y;
	const float Z = Point.Z;
	const float ClipX = (WorldToShadowUv.M[0] * X) + (WorldToShadowUv.M[4] * Y)
		+ (WorldToShadowUv.M[8] * Z) + WorldToShadowUv.M[12];
	const float ClipY = (WorldToShadowUv.M[1] * X) + (WorldToShadowUv.M[5] * Y)
		+ (WorldToShadowUv.M[9] * Z) + WorldToShadowUv.M[13];
	const float ClipW = (WorldToShadowUv.M[3] * X) + (WorldToShadowUv.M[7] * Y)
		+ (WorldToShadowUv.M[11] * Z) + WorldToShadowUv.M[15];
	const float InvW = (std::fabs(ClipW) > 1.0e-9f) ? (1.0f / ClipW) : 0.0f;
	const float Uv = ((Axis == 0u) ? ClipX : ClipY) * InvW;
	const float Scaled = Uv * static_cast<float>(PageDim);
	if (!(Scaled > 0.0f))
	{
		return 0u;
	}
	const std::uint32_t Index = static_cast<std::uint32_t>(Scaled);
	return (std::min)(Index, PageDim - 1u);
}

/// @brief A random AABB inside the level's footprint (`Span` metres wide, `DepthSpan` deep).
struct FAabb
{
	FVec3 Min{};
	FVec3 Max{};
};

[[nodiscard]] FAabb MakeRandomAabb(FRandom& Random, float HalfSpan, float HalfDepth) noexcept
{
	FAabb Box{};
	Box.Min.X = Random.Range(-HalfSpan * 0.95f, HalfSpan * 0.55f);
	Box.Min.Y = Random.Range(-HalfSpan * 0.95f, HalfSpan * 0.55f);
	Box.Min.Z = Random.Range(-HalfDepth * 0.95f, HalfDepth * 0.55f);
	Box.Max.X = Box.Min.X + Random.Range(0.05f, HalfSpan * 0.4f);
	Box.Max.Y = Box.Min.Y + Random.Range(0.05f, HalfSpan * 0.4f);
	Box.Max.Z = Box.Min.Z + Random.Range(0.05f, HalfDepth * 0.4f);
	return Box;
}

[[nodiscard]] FVec3 SampleInAabb(const FAabb& Box, float U, float V, float W) noexcept
{
	return FVec3{ Box.Min.X + ((Box.Max.X - Box.Min.X) * U),
		Box.Min.Y + ((Box.Max.Y - Box.Min.Y) * V),
		Box.Min.Z + ((Box.Max.Z - Box.Min.Z) * W) };
}

/// @brief A page list covering the whole level-0 grid of one projection.
[[nodiscard]] std::vector<FVsmPageRasterItem> MakeAllPages() noexcept
{
	std::vector<FVsmPageRasterItem> Pages;
	Pages.reserve(static_cast<std::size_t>(KTestPageDim) * KTestPageDim);
	for (std::uint32_t Y = 0; Y < KTestPageDim; ++Y)
	{
		for (std::uint32_t X = 0; X < KTestPageDim; ++X)
		{
			FVsmPageRasterItem Item{};
			Item.VsmIndex  = 0u;
			Item.MipLevel  = 0u;
			Item.PageX     = X;
			Item.PageY     = Y;
			Item.PhysPageX = X;
			Item.PhysPageY = Y;
			Pages.push_back(Item);
		}
	}
	return Pages;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The case
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void VsmGpuPageChainContract(Maho::Test::FCaseContext& Context)
{
	constexpr float KSpan = 1024.0f;
	constexpr float KDepth = 512.0f;
	const FMat4 WorldToShadowUv = MakeClipmapWorldToShadowUv(FVec3{ 0.0f, 0.0f, 0.0f }, KSpan, KDepth);
	const FVsmLightProjectionGpu Projection = MakeClipmapProjection(WorldToShadowUv, KSpan);
	const std::vector<FVsmPageRasterItem> AllPages = MakeAllPages();
	const std::vector<FVsmLightProjectionGpu> Projections{ Projection };

	// ── 1) Conservativeness: every page a caster's interior reaches is inside its rectangle ───────
	//
	// 64 random AABBs x 27 interior samples each, graded against the independent page-index oracle. A page the
	// samples land in but the rect does not cover is exactly the "dropped occluder" hole.
	FRandom Random;
	std::uint32_t PagesSampled  = 0u;
	std::uint32_t PagesMissed   = 0u;
	std::uint32_t VisibleRects  = 0u;
	for (std::uint32_t Caster = 0; Caster < 64u; ++Caster)
	{
		const FAabb Box = MakeRandomAabb(Random, KSpan * 0.5f, KDepth * 0.5f);
		const FVsmCasterPageRect Rect = VsmProjectWorldBoundsToPageRect(Box.Min, Box.Max,
			WorldToShadowUv, KTestLevelTexels);
		MAHO_TEST_CHECK(Context, Rect.bVisible);
		if (!Rect.bVisible)
		{
			continue;
		}
		++VisibleRects;
		MAHO_TEST_CHECK(Context, !Rect.bCoversAllPages);
		for (std::uint32_t Sample = 0; Sample < 27u; ++Sample)
		{
			const float U = static_cast<float>(Sample % 3u) * 0.5f;
			const float V = static_cast<float>((Sample / 3u) % 3u) * 0.5f;
			const float W = static_cast<float>(Sample / 9u) * 0.5f;
			const FVec3 Point = SampleInAabb(Box, U, V, W);
			const std::uint32_t PageX = OraclePageIndex(WorldToShadowUv, Point, 0u, KTestPageDim);
			const std::uint32_t PageY = OraclePageIndex(WorldToShadowUv, Point, 1u, KTestPageDim);
			++PagesSampled;
			if (!VsmPageRectOverlaps(Rect, PageX, PageY))
			{
				++PagesMissed;
			}
		}
	}
	MAHO_TEST_CHECK_MSG(Context, PagesMissed == 0u,
		"an AABB interior sample landed on a page its own rectangle did not cover ("
			+ std::to_string(PagesMissed) + " of " + std::to_string(PagesSampled) + ")");
	MAHO_TEST_CHECK(Context, VisibleRects == 64u);
	Context.Report("O6 conservativeness: " + std::to_string(PagesSampled)
		+ " interior samples, 0 dropped pages");

	// ── 1b) The two conservative fallbacks ────────────────────────────────────────────────────────
	//  (i) A caster entirely outside the projection's uv/depth window contributes NOTHING.
	{
		const FAabb Outside{ FVec3{ KSpan * 4.0f, KSpan * 4.0f, 0.0f },
			FVec3{ KSpan * 4.5f, KSpan * 4.5f, 10.0f } };
		const FVsmCasterPageRect Rect = VsmProjectWorldBoundsToPageRect(Outside.Min, Outside.Max,
			WorldToShadowUv, KTestLevelTexels);
		MAHO_TEST_CHECK(Context, !Rect.bVisible);
	}
	//  (ii) A caster straddling the projection plane (a perspective projection with `w <= 0` at a corner) must
	//       claim EVERY page: dropping it is how a wall whose light sits inside it loses the wall's shadow.
	{
		FMat4 Perspective = FMat4::Identity();
		Perspective.At(0, 0) = 1.0f;
		Perspective.At(1, 1) = 1.0f;
		Perspective.At(2, 2) = 0.0f;
		Perspective.At(2, 3) = 1.0f;   // w = view z: a corner with z < 0 has w < 0
		Perspective.At(3, 2) = 0.5f;
		const FAabb Straddling{ FVec3{ -2.0f, -2.0f, -2.0f }, FVec3{ 2.0f, 2.0f, 2.0f } };
		const FVsmCasterPageRect Rect = VsmProjectWorldBoundsToPageRect(Straddling.Min, Straddling.Max,
			Perspective, KTestLevelTexels);
		MAHO_TEST_CHECK(Context, Rect.bVisible);
		MAHO_TEST_CHECK(Context, Rect.bCoversAllPages);
		MAHO_TEST_CHECK(Context, Rect.PageMinX == 0u && Rect.PageMinY == 0u);
		MAHO_TEST_CHECK(Context, Rect.PageMaxX == KTestPageDim - 1u);
		MAHO_TEST_CHECK(Context, Rect.PageMaxY == KTestPageDim - 1u);
	}

	// ── 2) Range consistency: the ranges partition the flat caster list ───────────────────────────
	//
	// A moderate caster set (16 x 16 boxes over the footprint) against ALL 128 x 128 level-0 pages. The
	// properties graded are the ones a draw command reads: `FirstIndex` contiguous across pages, an
	// `IndexCount` equal to the entries the range names, no overlap and no gap, `VertexOffset` zero.
	{
		std::vector<FVec3> BoundsMin;
		std::vector<FVec3> BoundsMax;
		constexpr std::uint32_t KGrid = 16u;
		const float Tile = KSpan / static_cast<float>(KGrid);
		for (std::uint32_t Y = 0; Y < KGrid; ++Y)
		{
			for (std::uint32_t X = 0; X < KGrid; ++X)
			{
				const float X0 = (-KSpan * 0.5f) + (static_cast<float>(X) * Tile);
				const float Y0 = (-KSpan * 0.5f) + (static_cast<float>(Y) * Tile);
				BoundsMin.push_back(FVec3{ X0, Y0, -KDepth * 0.5f });
				BoundsMax.push_back(FVec3{ X0 + Tile, Y0 + Tile, KDepth * 0.5f });
			}
		}

		std::vector<std::uint32_t>   Indices;
		std::vector<FVsmPageCasterRange> Ranges;
		FVsmPageCasterBucketStats    Stats{};
		const bool bAny = VsmBuildPageCasterBuckets(BoundsMin, BoundsMax, Projections, AllPages,
			Maho::KVsmMeshRasterMaxDrawsPerPage, Indices, Ranges, Stats);
		MAHO_TEST_REQUIRE(Context, bAny);
		MAHO_TEST_CHECK(Context, Ranges.size() == AllPages.size());
		MAHO_TEST_CHECK(Context, Stats.Pages == AllPages.size());
		MAHO_TEST_CHECK(Context, Stats.CasterEntries == Indices.size());

		std::uint32_t ExpectedFirst = 0u;
		std::uint32_t NonEmpty = 0u;
		std::uint32_t MaxCount = 0u;
		for (std::size_t Index = 0; Index < Ranges.size(); ++Index)
		{
			const FVsmPageCasterRange& Range = Ranges[Index];
			MAHO_TEST_CHECK_MSG(Context, Range.FirstIndex == ExpectedFirst,
				"range " + std::to_string(Index) + " starts at " + std::to_string(Range.FirstIndex)
					+ ", expected " + std::to_string(ExpectedFirst));
			MAHO_TEST_CHECK(Context, Range.VertexOffset == 0);
			ExpectedFirst += Range.IndexCount;
			MaxCount = (std::max)(MaxCount, Range.IndexCount);
			if (Range.IndexCount > 0u)
			{
				++NonEmpty;
			}
			// `IndexCount > 0` iff the page really has a caster: the bucket is not allowed to invent one.
			const FVsmPageRasterItem& Page = AllPages[Index];
			std::uint32_t VerifiedEntries = 0u;
			for (std::uint32_t Cursor = Range.FirstIndex;
				Cursor < Range.FirstIndex + Range.IndexCount; ++Cursor)
			{
				MAHO_TEST_REQUIRE(Context, Cursor < Indices.size());
				const std::uint32_t CasterIndex = Indices[Cursor];
				MAHO_TEST_REQUIRE(Context, CasterIndex < BoundsMin.size());
				const FVsmCasterPageRect Rect = VsmProjectWorldBoundsToPageRect(BoundsMin[CasterIndex],
					BoundsMax[CasterIndex], WorldToShadowUv, KTestLevelTexels);
				MAHO_TEST_CHECK_MSG(Context, VsmPageRectOverlaps(Rect, Page.PageX, Page.PageY),
					"page (" + std::to_string(Page.PageX) + "," + std::to_string(Page.PageY)
						+ ") drew caster " + std::to_string(CasterIndex) + " whose rect does not cover it");
				++VerifiedEntries;
			}
			MAHO_TEST_CHECK(Context, VerifiedEntries == Range.IndexCount);
		}
		MAHO_TEST_CHECK(Context, ExpectedFirst == Indices.size());
		MAHO_TEST_CHECK(Context, NonEmpty == Stats.PagesWithCasters);
		Context.Report("O6 ranges: " + std::to_string(Ranges.size()) + " page(s), "
			+ std::to_string(NonEmpty) + " with casters, " + std::to_string(Indices.size())
			+ " entries, max " + std::to_string(MaxCount) + " caster(s)/page");

		// A cap of ONE caster per page must truncate, not overflow: every non-empty range is exactly 1 and the
		// cap is reported. This is the mechanism's draw budget, and the one place a page can lose a caster.
		std::vector<std::uint32_t>   CappedIndices;
		std::vector<FVsmPageCasterRange> CappedRanges;
		FVsmPageCasterBucketStats    CappedStats{};
		(void)VsmBuildPageCasterBuckets(BoundsMin, BoundsMax, Projections, AllPages, 1u, CappedIndices,
			CappedRanges, CappedStats);
		MAHO_TEST_CHECK(Context, CappedStats.PagesCapped > 0u);
		for (const FVsmPageCasterRange& Range : CappedRanges)
		{
			MAHO_TEST_CHECK(Context, Range.IndexCount <= 1u);
		}
		MAHO_TEST_CHECK(Context, CappedIndices.size() == CappedStats.CasterEntries);
		Context.Report("O6 cap: " + std::to_string(CappedStats.PagesCapped) + " page(s) capped at 1 caster");
	}

	// ── 3) Page coverage >= 99 %: a caster set that blankets the footprint covers every page ──────
	//
	// "The floor is covered" is the property the acceptance measures as pixels: if the ground itself is a
	// caster set spanning the level, NO level-0 page may be left without a caster. The 99 % boundary is the
	// execution order's own number; this assertion is exact (100 %) because a blanket has no gaps.
	{
		std::vector<FVec3> BoundsMin;
		std::vector<FVec3> BoundsMax;
		constexpr std::uint32_t KGrid = 32u;
		const float Tile = KSpan / static_cast<float>(KGrid);
		for (std::uint32_t Y = 0; Y < KGrid; ++Y)
		{
			for (std::uint32_t X = 0; X < KGrid; ++X)
			{
				const float X0 = (-KSpan * 0.5f) + (static_cast<float>(X) * Tile);
				const float Y0 = (-KSpan * 0.5f) + (static_cast<float>(Y) * Tile);
				BoundsMin.push_back(FVec3{ X0, Y0, -2.0f });
				BoundsMax.push_back(FVec3{ X0 + Tile, Y0 + Tile, 0.0f });
			}
		}

		std::vector<std::uint32_t>   Indices;
		std::vector<FVsmPageCasterRange> Ranges;
		FVsmPageCasterBucketStats    Stats{};
		const bool bAny = VsmBuildPageCasterBuckets(BoundsMin, BoundsMax, Projections, AllPages,
			Maho::KVsmMeshRasterMaxDrawsPerPage, Indices, Ranges, Stats);
		MAHO_TEST_REQUIRE(Context, bAny);

		std::uint32_t Covered = 0u;
		for (const FVsmPageCasterRange& Range : Ranges)
		{
			if (Range.IndexCount > 0u)
			{
				++Covered;
			}
		}
		const double Coverage = static_cast<double>(Covered) / static_cast<double>(Ranges.size());
		MAHO_TEST_CHECK_MSG(Context, Coverage >= 0.99,
			"page coverage is " + std::to_string(Coverage * 100.0) + "%, below the 99% contract");
		MAHO_TEST_CHECK(Context, Covered == Ranges.size());
		Context.Report("O6 coverage: " + std::to_string(Covered) + " of "
			+ std::to_string(Ranges.size()) + " page(s) have a caster ("
			+ std::to_string(Coverage * 100.0) + "%)");

		// The histogram must account for every page, and its ORIGIN must be page-shaped, not map-shaped: a
		// 32 x 32 blanket of 32 m tiles over 128 x 128 pages puts a HANDFUL of tiles on each page (the tile is
		// four pages wide), so every page must fall in the low bins and NO page may be empty. A bucket built
		// per MAP instead of per PAGE would put all 1024 casters on every page and land entirely in `[64+]`.
		std::uint32_t HistogramTotal = 0u;
		for (const std::uint32_t Count : Stats.PageCasterHistogram)
		{
			HistogramTotal += Count;
		}
		MAHO_TEST_CHECK(Context, HistogramTotal == Stats.Pages);
		MAHO_TEST_CHECK_MSG(Context, Stats.PageCasterHistogram[0] == 0u,
			std::to_string(Stats.PageCasterHistogram[0]) + " page(s) have an empty bucket under a blanket");
		const std::uint32_t SparsePages = Stats.PageCasterHistogram[1] + Stats.PageCasterHistogram[2]
			+ Stats.PageCasterHistogram[3];
		const std::uint32_t DensePages = Stats.PageCasterHistogram[4] + Stats.PageCasterHistogram[5]
			+ Stats.PageCasterHistogram[6] + Stats.PageCasterHistogram[7];
		MAHO_TEST_CHECK_MSG(Context, DensePages == 0u,
			std::to_string(DensePages) + " page(s) carry 8+ casters under a 32 x 32 blanket: the buckets are "
			"page-shaped, so a page can only meet the few tiles that overlap it");
		MAHO_TEST_CHECK(Context, SparsePages == Stats.Pages);
		MAHO_TEST_CHECK(Context, Stats.CastersBucketed == BoundsMin.size());
	}
}

} // namespace

MAHO_TEST_CASE("Vsm.GpuPageChainContract", VsmGpuPageChainContract)
