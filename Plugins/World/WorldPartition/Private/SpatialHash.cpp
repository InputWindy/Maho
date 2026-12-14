#include "SpatialHash.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief 量化时把世界坐标夹在一个安全区间内：`floor` 之后再转 `int64` 绝不溢出。
/// @note 1e15 m 是 1 拍米（约 105 光年），远超任何"大世界"；夹紧只是为了让一个恶意 / 损坏文档
///       里的 `1e308` 不能引发未定义行为。
constexpr double KMaxQuantizeExtent = 1.0e15;

/// @brief 量化结果的绝对值上限。
constexpr double KMaxQuantizeIndex = 4.0e15;

[[nodiscard]] std::int64_t QuantizeComponent(double Coordinate, double CellSize,
	double Origin) noexcept
{
	if (!std::isfinite(Coordinate) || !(CellSize > 0.0))
	{
		return 0;
	}
	const double Relative = std::clamp(Coordinate - Origin, -KMaxQuantizeExtent, KMaxQuantizeExtent);
	const double Index    = std::floor(Relative / CellSize);
	// Division by a very small positive size may overflow. Saturate both tails
	// to keep the mapping monotone for all finite input positions.
	return static_cast<std::int64_t>(std::clamp(Index, -KMaxQuantizeIndex, KMaxQuantizeIndex));
}

// Distances between signed keys can need all 64 bits. Unsigned arithmetic
// represents that difference exactly even when the interval crosses zero.
[[nodiscard]] constexpr std::uint64_t Distance(std::int64_t A, std::int64_t B) noexcept
{
	const auto X = static_cast<std::uint64_t>(A);
	const auto Y = static_cast<std::uint64_t>(B);
	return A < B ? Y - X : X - Y;
}

// Round the furthest displacement up to 0, 1, 3, 7, ... (65 possible bands).
[[nodiscard]] constexpr std::uint64_t Reach(std::int64_t Key, std::int64_t Min, std::int64_t Max) noexcept
{
	const auto D = (std::max)(Distance(Key, Min), Distance(Key, Max));
	return D == 0 ? 0 : (std::numeric_limits<std::uint64_t>::max)() >> std::countl_zero(D);
}

[[nodiscard]] constexpr std::int64_t Lower(std::int64_t X, std::uint64_t Radius) noexcept
{
	constexpr auto Limit = (std::numeric_limits<std::int64_t>::min)();
	return Radius >= Distance(X, Limit) ? Limit : static_cast<std::int64_t>(static_cast<std::uint64_t>(X) - Radius);
}

[[nodiscard]] constexpr std::int64_t Upper(std::int64_t X, std::uint64_t Radius) noexcept
{
	constexpr auto Limit = (std::numeric_limits<std::int64_t>::max)();
	return Radius >= Distance(X, Limit) ? Limit : static_cast<std::int64_t>(static_cast<std::uint64_t>(X) + Radius);
}

} // namespace

FCellCoord2 QuantizeToLevel(const FGridDesc& Grid, std::int32_t Level, double WorldX,
	double WorldY) noexcept
{
	const double CellSize = GridCellSizeAtLevel(Grid, Level);
	return FCellCoord2{ QuantizeComponent(WorldX, CellSize, Grid.OriginX),
		QuantizeComponent(WorldY, CellSize, Grid.OriginY) };
}

void QuantizeRangeToLevel(const FGridDesc& Grid, std::int32_t Level, const FBox3d& Region,
	FCellCoord2& OutMin, FCellCoord2& OutMax) noexcept
{
	OutMin = QuantizeToLevel(Grid, Level, Region.Min.X, Region.Min.Y);
	OutMax = QuantizeToLevel(Grid, Level, Region.Max.X, Region.Max.Y);
	if (OutMax.X < OutMin.X)
	{
		std::swap(OutMin.X, OutMax.X);
	}
	if (OutMax.Y < OutMin.Y)
	{
		std::swap(OutMin.Y, OutMax.Y);
	}
}

FBox3d CellBoundsOf(const FGridDesc& Grid, std::int32_t Level, std::int64_t X,
	std::int64_t Y) noexcept
{
	const double CellSize = GridCellSizeAtLevel(Grid, Level);
	const double MinX     = Grid.OriginX + static_cast<double>(X) * CellSize;
	const double MinY     = Grid.OriginY + static_cast<double>(Y) * CellSize;
	// 顶层（最粗的层）覆盖全部高度；Z 不是分区维度。
	constexpr double KLowZ  = -1.0e9;
	constexpr double KHighZ = 1.0e9;
	return FBox3d{ FVec3d{ MinX, MinY, KLowZ }, FVec3d{ MinX + CellSize, MinY + CellSize, KHighZ } };
}

void CSpatialHash::Reset()
{
	Bands.clear();
	CellCount = 0;
}

bool CSpatialHash::Insert(const FCellKey& Key, const FBox3d& Bounds, const FGridDesc& Grid)
{
	if (!Bounds.IsValid() || Contains(Key))
	{
		return false;
	}
	FCellCoord2 Min{}, Max{};
	QuantizeRangeToLevel(Grid, Key.Level, Bounds, Min, Max);
	const FBand Band{ Key.GridIndex, Key.Level, Reach(Key.CoordX, Min.X, Max.X), Reach(Key.CoordY, Min.Y, Max.Y) };
	Bands[Band].emplace(Key, Bounds);
	++CellCount;
	return true;
}

bool CSpatialHash::Remove(const FCellKey& Key)
{
	for (auto I = Bands.lower_bound({ Key.GridIndex, Key.Level }); I != Bands.end()
		&& I->first.GridIndex == Key.GridIndex && I->first.Level == Key.Level; ++I)
	{
		if (I->second.erase(Key))
		{
			--CellCount;
			if (I->second.empty())
			{
				Bands.erase(I);
			}
			return true;
		}
	}
	return false;
}

bool CSpatialHash::Contains(const FCellKey& Key) const
{
	return FindBounds(Key) != nullptr;
}

const FBox3d* CSpatialHash::FindBounds(const FCellKey& Key) const
{
	for (auto I = Bands.lower_bound({ Key.GridIndex, Key.Level }); I != Bands.end()
		&& I->first.GridIndex == Key.GridIndex && I->first.Level == Key.Level; ++I)
	{
		const auto Found = I->second.find(Key);
		if (Found != I->second.end())
		{
			return &Found->second;
		}
	}
	return nullptr;
}

void CSpatialHash::Query(const FBox3d& Region, const std::vector<FGridDesc>& Grids,
	std::vector<FCellKey>& OutCells) const
{
	if (!Region.IsValid())
	{
		return;
	}

	// Monotone quantization maps intersecting closed intervals to intersecting
	// integer intervals. The home key of any match is therefore within Reach
	// of the query interval. Only the original 3D bounds decide membership.
	bool bOrdered = true;
	for (const auto& [Band, Cells] : Bands)
	{
		FCellCoord2 Min{}, Max{};
		QuantizeRangeToLevel(Grids[Band.GridIndex], Band.Level, Region, Min, Max);
		const auto X0 = Lower(Min.X, Band.ReachX), X1 = Upper(Max.X, Band.ReachX);
		const auto Y0 = Lower(Min.Y, Band.ReachY), Y1 = Upper(Max.Y, Band.ReachY);
		auto I = Cells.lower_bound({ Band.GridIndex, Band.Level, X0, Y0 });
		while (I != Cells.end() && I->first.CoordY <= Y1)
		{
			const auto& Key = I->first;
			if (Key.CoordX < X0)
			{
				// A lower_bound can land on the first entry of a later row.
				I = Cells.lower_bound({ Band.GridIndex, Band.Level, X0, Key.CoordY });
				continue;
			}
			if (Key.CoordX > X1)
			{
				if (Key.CoordY == Y1)
				{
					break;
				}
				I = Cells.lower_bound({ Band.GridIndex, Band.Level, X0, Key.CoordY + 1 });
				continue;
			}
			if (I->second.Intersects(Region))
			{
				bOrdered = bOrdered && (OutCells.empty() || !(Key < OutCells.back()));
				OutCells.push_back(Key);
			}
			++I;
		}
	}
	if (!bOrdered)
	{
		std::sort(OutCells.begin(), OutCells.end());
	}
}

void CSpatialHash::QueryCoordsAt(const FVec3d& Position, const std::vector<FGridDesc>& Grids,
	std::vector<FCellKey>& OutCells) const
{
	for (std::uint32_t GridIndex = 0; GridIndex < static_cast<std::uint32_t>(Grids.size()); ++GridIndex)
	{
		const FGridDesc& Grid = Grids[GridIndex];
		for (std::int32_t Level = 0; Level < std::max<std::int32_t>(Grid.LevelCount, 0); ++Level)
		{
			const FCellCoord2 Coord = QuantizeToLevel(Grid, Level, Position.X, Position.Y);
			FCellKey          Key;
			Key.GridIndex = GridIndex;
			Key.Level     = Level;
			Key.CoordX    = Coord.X;
			Key.CoordY    = Coord.Y;
			OutCells.push_back(Key);
		}
	}
	std::sort(OutCells.begin(), OutCells.end());
}

std::size_t CSpatialHash::GetCellCount() const noexcept
{
	return CellCount;
}

} // namespace Maho::WorldPartitionDetail
