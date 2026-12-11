/// @file
/// @brief The BUILD-TIME half of the v3 page encoder: how many bits a page needs, how many bytes it will
///        cost, and whether the Root Page fits the caller's budget (NM-03 / NM-06 / NM-15 / NM-17).
///
/// Why this is a separate private header, and what it is NOT:
///   - it does **not** write a single payload byte. `TAssetCodec<FNanoMeshAsset>` (public) owns the format and
///     is the authority for every encoded byte;
///   - it DOES own the two decisions the builder has to make before it can even lay out a page table:
///       1. **the quantization plan** -- the grid precision (ported `Cluster.cpp:466-482` intent, expressed as
///          a target reconstruction error), the per-axis bit widths and the automatic downgrade loop
///          (`NaniteEncode.cpp:1004-1147`), the UV bit widths (`NaniteEncode.cpp:1150-1232`) and the
///          per-cluster index width (`CeilLogTwo(V) + 1`, i.e. UE's 8 bits for a 128-vertex cluster);
///       2. **the byte accounting** -- the exact size the codec will produce for one page block, so
///          `FNanoMeshPageDesc::DiskBytes` / `GpuBytes` can be filled in at BUILD time (a streaming pool can
///          then size itself without opening the `.masset`) and so the Root Page budget below is a real
///          number and not a guess.
///
/// Its inputs are the finished `FNanoMeshAsset`, so it must be called AFTER the DAG and the page table exist.
///
/// Why the planner and the writer cannot drift: both derive every number from the same two places -- the
/// public `NanoMeshCodecDetail` layout constants and the page's own vertex set -- and the writer RE-derives
/// (never trusts) what it emits, while the payload's own page directory is what a reader validates against.
/// A drift would therefore show up as a `Decode` rejection, not as a silently corrupt page.
#pragma once

#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshCodec.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Maho
{
namespace NanoMeshEncoder
{

/// @brief The Root Page budget floor: below it not even one 128-triangle cluster fits.
inline constexpr std::uint64_t KMinRootPageBytes = 16u * 1024u;

/// @brief The uncompressed GPU cost of one vertex in a streaming page (8 B position + 4 B normal + 4 B UV).
///
/// This is the metric the Root Page budget is expressed in: it is an UPPER bound on the v3 page's own
/// `GpuBytes` (a v3 vertex run is 12..14 B, and its indices are 1 B instead of 4), so a page that fits the
/// budget in this metric also fits it after encoding.
/// @note 外部格式/预算: a METRIC (uncompressed bytes per vertex), not the layout of a structure.
inline constexpr std::uint64_t KGpuBytesPerVertex = 16u;

/// @brief The uncompressed GPU cost of one index (a `u32` vertex reference in the flat asset).
/// @note 外部格式/预算: a METRIC (the width of one `u32` reference), not a record size.
inline constexpr std::uint64_t KGpuBytesPerIndex = 4u;

/// @brief The `float`-level reconstruction error the position grid is chosen for (0.5 mm grid step).
///
/// `NanoMeshCodecDetail::KTargetPositionErrorMeters` is the single source of truth for this number; this
/// wrapper exists only to turn it into the integer exponent the planner starts from.
[[nodiscard]] inline std::int32_t DefaultPositionPrecision() noexcept
{
	const double Target = 1.0 / static_cast<double>(NanoMeshCodecDetail::KTargetPositionErrorMeters);
	std::int32_t Precision = static_cast<std::int32_t>(std::ceil(std::log2(Target)));
	Precision = (std::max)(Precision, 4);
	Precision = (std::min)(Precision, NanoMeshCodecDetail::KMaxPositionPrecision);
	return Precision;
}

/// @brief The measured shape of one page, which is what every byte count below is derived from.
struct FPagePlan
{
	bool          bPlanned             = false;
	std::uint32_t VertexCount          = 0; ///< Page-local de-duplicated vertices.
	std::uint32_t TotalClusterVertices = 0; ///< Sum of the per-cluster reference tables.
	std::uint32_t TotalClusterIndices  = 0; ///< Sum of the per-cluster index counts.
	std::uint32_t ClusterCount         = 0;

	std::int32_t  Precision = 0;                              ///< `2^Precision` grid steps per unit.
	std::int64_t  Min[3]    = { 0, 0, 0 };                    ///< The page's integer grid origin.
	std::uint32_t Bits[3]   = { 1u, 1u, 1u };                 ///< Per-axis position bit widths (<= 21).
	std::uint32_t UvBitsU   = 1u;
	std::uint32_t UvBitsV   = 1u;
	std::uint32_t StrideBytes = 0;                            ///< Bytes per page-local vertex run.

	std::uint64_t VertexBytes  = 0;
	std::uint64_t TableBytes   = 0;
	std::uint64_t ClusterBytes = 0;
	std::uint64_t IndexBytes   = 0;
	std::uint64_t AuxBytes     = 0;
	std::uint64_t DiskBytes    = 0; ///< The exact size of the page's v3 block.
	std::uint64_t GpuBytes     = 0; ///< The installed footprint (16 B/vertex + 2 B/reference).
};

/// @brief Quantizes one axis onto the page grid.
[[nodiscard]] inline std::int64_t QuantizeAxis(float Value, float Scale) noexcept
{
	return static_cast<std::int64_t>(std::llround(
		static_cast<double>(Value) * static_cast<double>(Scale)));
}

/// @brief Plans one page: its vertex set, its quantization grid and its exact v3 byte counts.
///
/// @param StreamCount  How many AUXILIARY streams the payload will carry (i.e. every `Asset.Attributes` entry
///                     that is not a 3-wide `Normal` / 2-wide `UV0`). Each one costs `Components * 8` header
///                     bytes plus `VertexCount * Components * 2` data bytes per page.
/// @return `false` when the page cannot be encoded at all (more than 65535 vertices, or a grid that still
///         overflows 21 bits after the downgrade loop).
[[nodiscard]] inline bool PlanPage(const FNanoMeshAsset& Asset, const FNanoMeshPageDesc& Page,
	std::uint32_t StreamCount, FPagePlan& Out)
{
	Out = FPagePlan{};
	if (Page.ClusterCount == 0u || Page.IndexCount == 0u)
	{
		return false;
	}
	const std::uint64_t PageEnd = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
	if (PageEnd > Asset.Clusters.size())
	{
		return false;
	}

	// ── the page's de-duplicated vertex set (identical to the writer's: ascending unique global ids) ──
	std::vector<std::uint32_t> Globals;
	Globals.reserve(static_cast<std::size_t>(Page.IndexCount));
	for (std::uint32_t Slot = Page.FirstCluster; Slot < PageEnd; ++Slot)
	{
		const FNanoCluster& Cluster = Asset.Clusters[Slot];
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			Globals.push_back(Asset.Indices[Cluster.FirstIndex + Corner]);
		}
	}
	std::sort(Globals.begin(), Globals.end());
	Globals.erase(std::unique(Globals.begin(), Globals.end()), Globals.end());
	if (Globals.empty() || Globals.size() > KNanoMeshMaxPageVertices)
	{
		return false;
	}

	// ── the quantization grid (`NaniteEncode.cpp:1004-1147`) ─────────────────────────────────
	std::int32_t Precision = DefaultPositionPrecision();
	const std::int64_t MaxQuantized = static_cast<std::int64_t>(
		(1u << KNanoMeshMaxPositionQuantizationBits) - 1u);
	bool bGridFound = false;
	for (int Iteration = 0; Iteration < NanoMeshCodecDetail::KMaxQuantizationDowngrades; ++Iteration)
	{
		const float Scale = std::exp2(static_cast<float>(Precision));
		if (!(Scale > 0.0f) || !std::isfinite(Scale))
		{
			return false;
		}
		std::int64_t IntMin[3] = { 0, 0, 0 };
		std::int64_t IntMax[3] = { 0, 0, 0 };
		bool         bFits     = true;
		bool         bFirst    = true;
		for (const std::uint32_t Global : Globals)
		{
			const FVec3& Position = Asset.Positions[Global];
			const float  Coordinates[3] = { Position.X, Position.Y, Position.Z };
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				if (!std::isfinite(Coordinates[Axis])
					|| std::fabs(Coordinates[Axis]) > NanoMeshCodecDetail::KMaxCoordinateValue)
				{
					return false;
				}
				const std::int64_t Quantized = QuantizeAxis(Coordinates[Axis], Scale);
				if (Quantized < -2147483648LL || Quantized > 2147483647LL)
				{
					bFits = false;
					break;
				}
				IntMin[Axis] = bFirst ? Quantized : (std::min)(IntMin[Axis], Quantized);
				IntMax[Axis] = bFirst ? Quantized : (std::max)(IntMax[Axis], Quantized);
			}
			if (!bFits)
			{
				break;
			}
			bFirst = false;
		}
		if (bFits)
		{
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				const std::int64_t Extent = IntMax[Axis] - IntMin[Axis];
				if (Extent < 0 || Extent > MaxQuantized)
				{
					bFits = false;
					break;
				}
			}
		}
		if (bFits)
		{
			Out.Precision = Precision;
			Out.ClusterCount = Page.ClusterCount;
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				Out.Min[Axis] = IntMin[Axis];
				const std::uint32_t Count = static_cast<std::uint32_t>(IntMax[Axis] - IntMin[Axis] + 1);
				Out.Bits[Axis] = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo(Count));
			}
			bGridFound = true;
			break;
		}
		--Precision;
		if (Precision < NanoMeshCodecDetail::KAbsoluteMinPrecisionV3)
		{
			return false;
		}
	}
	if (!bGridFound)
	{
		return false;
	}

	// ── the UV bit widths (`EncodeUVFloat` inside one page, delta coded) ─────────────────────
	const FNanoAttributeStream* UvStream = Asset.FindAttribute(ENanoAttributeType::UV0);
	if (UvStream != nullptr && UvStream->ComponentCount == 2u)
	{
		std::uint32_t MinU = 0xFFFFFFFFu;
		std::uint32_t MaxU = 0u;
		std::uint32_t MinV = 0xFFFFFFFFu;
		std::uint32_t MaxV = 0u;
		for (const std::uint32_t Global : Globals)
		{
			const std::size_t Base = static_cast<std::size_t>(Global) * 2u;
			const std::uint32_t EncodedU = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 0u],
				NanoMeshCodecDetail::KUvMantissaBitsV3);
			const std::uint32_t EncodedV = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 1u],
				NanoMeshCodecDetail::KUvMantissaBitsV3);
			MinU = (std::min)(MinU, EncodedU);
			MaxU = (std::max)(MaxU, EncodedU);
			MinV = (std::min)(MinV, EncodedV);
			MaxV = (std::max)(MaxV, EncodedV);
		}
		Out.UvBitsU = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxU - MinU) + 1u));
		Out.UvBitsV = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxV - MinV) + 1u));
		Out.UvBitsU = (std::min)(Out.UvBitsU, NanoMeshCodecDetail::KUvBitsV3);
		Out.UvBitsV = (std::min)(Out.UvBitsV, NanoMeshCodecDetail::KUvBitsV3);
	}

	// ── the per-cluster reference widths and the index bit stream ───────────────────────────
	std::uint32_t TotalClusterVertices = 0u;
	std::uint64_t IndexBytes           = 0u;
	for (std::uint32_t Slot = Page.FirstCluster; Slot < PageEnd; ++Slot)
	{
		const FNanoCluster& Cluster = Asset.Clusters[Slot];
		std::vector<std::uint32_t> Seen;
		Seen.reserve(static_cast<std::size_t>(Cluster.IndexCount));
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			Seen.push_back(Asset.Indices[Cluster.FirstIndex + Corner]);
		}
		std::sort(Seen.begin(), Seen.end());
		Seen.erase(std::unique(Seen.begin(), Seen.end()), Seen.end());
		if (Seen.empty() || Seen.size() > 0xFFFFu)
		{
			return false;
		}
		const std::uint32_t ClusterVertices = static_cast<std::uint32_t>(Seen.size());
		const std::uint32_t IndexBits =
			(std::min)(NanoMeshCodecDetail::CeilLogTwo(ClusterVertices) + 1u, 21u);
		const std::uint64_t BitsNeeded =
			static_cast<std::uint64_t>(Cluster.IndexCount) * static_cast<std::uint64_t>(IndexBits);
		IndexBytes += (BitsNeeded + 7u) / 8u;
		TotalClusterVertices += ClusterVertices;
	}

	Out.VertexCount          = static_cast<std::uint32_t>(Globals.size());
	Out.TotalClusterVertices = TotalClusterVertices;
	Out.TotalClusterIndices  = Page.IndexCount;
	Out.StrideBytes          = (Out.Bits[0] + Out.Bits[1] + Out.Bits[2]
                         + 2u * NanoMeshCodecDetail::KNormalBitsV3 + Out.UvBitsU + Out.UvBitsV + 7u)
		/ 8u;

	Out.VertexBytes  = static_cast<std::uint64_t>(Out.VertexCount) * Out.StrideBytes;
	Out.TableBytes   = static_cast<std::uint64_t>(Out.TotalClusterVertices) * 2u;
	Out.ClusterBytes = static_cast<std::uint64_t>(Page.ClusterCount)
		* NanoMeshCodecDetail::KPageClusterHeaderBytesV3;
	Out.IndexBytes = IndexBytes;

	// The auxiliary blocks are the page's own descriptors (`StreamCount * 8`) plus, per stream, a
	// `Components * 8` header and `VertexCount * Components * 2` payload bytes.
	std::uint64_t AuxComponentTotal = 0u;
	for (const FNanoAttributeStream& Stream : Asset.Attributes)
	{
		if (!NanoMeshCodecDetail::IsBakedStreamV3(Stream.AttributeType, Stream.ComponentCount))
		{
			AuxComponentTotal += Stream.ComponentCount;
		}
	}
	Out.AuxBytes = static_cast<std::uint64_t>(StreamCount)
			* NanoMeshCodecDetail::KStreamDescBytesV3
		+ AuxComponentTotal * 8u
		+ static_cast<std::uint64_t>(Out.VertexCount) * AuxComponentTotal * 2u;

	Out.DiskBytes = NanoMeshCodecDetail::KPageBlockHeaderBytesV3 + Out.VertexBytes + Out.TableBytes
		+ Out.ClusterBytes + Out.IndexBytes + Out.AuxBytes;
	Out.GpuBytes = static_cast<std::uint64_t>(Out.VertexCount) * KGpuBytesPerVertex + Out.TableBytes;
	Out.bPlanned = true;
	return true;
}

/// @brief The ROOT-PAGE BUDGET metric of one page: an upper bound on what it costs to keep resident.
///
/// `IndexCount * 4 B + VertexCount * 16 B`, where `VertexCount` is the page's de-duplicated vertex count. This
/// is exactly the v2 GPU footprint and a strict upper bound on the v3 one, so a page that fits the caller's
/// `MaxRootPageBytes` in this metric also fits it after encoding -- which is what makes the budget a promise
/// rather than an estimate.
[[nodiscard]] inline std::uint64_t EstimateResidentBytes(const FNanoMeshAsset& Asset,
	const FNanoMeshPageDesc& Page)
{
	const std::uint64_t PageEnd = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
	if (PageEnd > Asset.Clusters.size() || Page.ClusterCount == 0u)
	{
		return 0u;
	}
	std::vector<std::uint32_t> Globals;
	Globals.reserve(static_cast<std::size_t>(Page.IndexCount));
	for (std::uint32_t Slot = Page.FirstCluster; Slot < PageEnd; ++Slot)
	{
		const FNanoCluster& Cluster = Asset.Clusters[Slot];
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			Globals.push_back(Asset.Indices[Cluster.FirstIndex + Corner]);
		}
	}
	std::sort(Globals.begin(), Globals.end());
	Globals.erase(std::unique(Globals.begin(), Globals.end()), Globals.end());

	return static_cast<std::uint64_t>(Page.IndexCount) * KGpuBytesPerIndex
		+ static_cast<std::uint64_t>(Globals.size()) * KGpuBytesPerVertex;
}

/// @brief The number of auxiliary streams a v3 payload will carry for `Asset`.
[[nodiscard]] inline std::uint32_t CountAuxStreams(const FNanoMeshAsset& Asset) noexcept
{
	std::uint32_t Count = 0u;
	for (const FNanoAttributeStream& Stream : Asset.Attributes)
	{
		if (!NanoMeshCodecDetail::IsBakedStreamV3(Stream.AttributeType, Stream.ComponentCount))
		{
			++Count;
		}
	}
	return Count;
}

/// @brief The exact size a v3 payload of `Asset` will have (the number a cook log / test asserts on).
///
/// Layout: the fixed v3 header + the page directory + the cluster / group / part / stream tables + one page
/// block per page. `0` means "this asset cannot be encoded as v3" (see `PlanPage`).
[[nodiscard]] inline std::uint64_t EstimatePayloadV3Bytes(const FNanoMeshAsset& Asset)
{
	if (Asset.Clusters.empty() || Asset.Positions.empty() || Asset.Indices.empty())
	{
		return 0u;
	}
	const std::vector<FNanoMeshPageDesc> Pages = Asset.Pages.empty()
		? std::vector<FNanoMeshPageDesc>{ NanoMeshCodecDetail::MakeWholeAssetRootPage(Asset) }
		: Asset.Pages;

	const std::uint32_t AuxStreams = CountAuxStreams(Asset);
	const std::uint64_t PartCount  = Asset.GroupParts.empty() ? Asset.Groups.size() : Asset.GroupParts.size();

	std::uint64_t Total = NanoMeshCodecDetail::KPayloadHeaderBytesV3
		+ static_cast<std::uint64_t>(Pages.size()) * NanoMeshCodecDetail::KPageRecordBytesV3
		+ static_cast<std::uint64_t>(Asset.Clusters.size()) * NanoMeshCodecDetail::KClusterRecordBytesV3
		+ static_cast<std::uint64_t>(Asset.Groups.size()) * NanoMeshCodecDetail::KGroupRecordBytesV3
		+ PartCount * NanoMeshCodecDetail::KGroupPartBytesV3
		+ static_cast<std::uint64_t>(AuxStreams) * NanoMeshCodecDetail::KStreamDescBytesV3;

	for (const FNanoMeshPageDesc& Page : Pages)
	{
		FPagePlan Plan;
		if (!PlanPage(Asset, Page, AuxStreams, Plan))
		{
			return 0u;
		}
		Total += Plan.DiskBytes;
	}
	return Total;
}

} // namespace NanoMeshEncoder
} // namespace Maho
