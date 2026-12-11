#include "SpatialHash.h"

#include <algorithm>
#include <cmath>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief 量化时把世界坐标夹在一个安全区间内：`floor` 之后再转 `int64` 绝不溢出。
/// @note 1e15 m 是 1 拍米（约 105 光年），远超任何"大世界"；夹紧只是为了让一个恶意 / 损坏文档
///       里的 `1e308` 不能引发未定义行为。
constexpr double KMaxQuantizeExtent = 1.0e15;

/// @brief 量化结果的绝对值上限：远小于 `int64` 上限，使 `int64` 减法（行数统计）不会溢出。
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
	if (!std::isfinite(Index))
	{
		return 0;
	}
	return static_cast<std::int64_t>(std::clamp(Index, -KMaxQuantizeIndex, KMaxQuantizeIndex));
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
	Cells.clear();
}

bool CSpatialHash::Insert(const FCellKey& Key, const FBox3d& Bounds)
{
	if (!Bounds.IsValid())
	{
		return false;
	}
	// `std::map::insert` 对已存在的键不覆盖：这正是"重复 key 返回 false，覆盖必须走 Revision"。
	const auto Result = Cells.emplace(Key, Bounds);
	return Result.second;
}

bool CSpatialHash::Remove(const FCellKey& Key)
{
	return Cells.erase(Key) != 0;
}

bool CSpatialHash::Contains(const FCellKey& Key) const
{
	return Cells.find(Key) != Cells.end();
}

const FBox3d* CSpatialHash::FindBounds(const FCellKey& Key) const
{
	const auto Found = Cells.find(Key);
	return (Found != Cells.end()) ? &Found->second : nullptr;
}

void CSpatialHash::Query(const FBox3d& Region, const std::vector<FGridDesc>& Grids,
	std::vector<FCellKey>& OutCells) const
{
	if (!Region.IsValid() || Cells.empty())
	{
		return;
	}

	// 逐网格、逐层做范围扫描。`std::map` 的键序是 `(GridIndex, Level, Y, X)`，所以一次 `lower_bound`
	// 之后可以顺序走完整个 (Grid, Level, Y) 行，命中顺序天然确定。
	for (std::uint32_t GridIndex = 0; GridIndex < static_cast<std::uint32_t>(Grids.size()); ++GridIndex)
	{
		const FGridDesc& Grid = Grids[GridIndex];
		if (!(Grid.CellSize > 0.0))
		{
			continue;
		}
		for (std::int32_t Level = 0; Level < std::max<std::int32_t>(Grid.LevelCount, 0); ++Level)
		{
			FCellCoord2 Min{};
			FCellCoord2 Max{};
			QuantizeRangeToLevel(Grid, Level, Region, Min, Max);

			// 行数上限：一个损坏的查询范围（例如整条 ±1e15 的宽度）不能把这里变成一个死循环。
			constexpr std::int64_t KMaxRowsPerQuery = 1 << 20;
			if (Max.Y - Min.Y > KMaxRowsPerQuery)
			{
				Max.Y = Min.Y + KMaxRowsPerQuery;
			}

			for (std::int64_t Y = Min.Y; Y <= Max.Y; ++Y)
			{
				FCellKey Cursor;
				Cursor.GridIndex = GridIndex;
				Cursor.Level     = Level;
				Cursor.CoordY    = Y;
				Cursor.CoordX    = Min.X;

				auto Iterator = Cells.lower_bound(Cursor);
				while (Iterator != Cells.end())
				{
					const FCellKey& Key = Iterator->first;
					if (Key.GridIndex != GridIndex || Key.Level != Level || Key.CoordY != Y)
					{
						break;
					}
					if (Key.CoordX > Max.X)
					{
						break;
					}
					// 键坐标覆盖区间之后再用真实 AABB 复核一次：注册时允许 `Bounds` 大于一格
					// （内容跨格），此时只有真正相交的 cell 才会被返回。
					if (Iterator->second.Intersects(Region))
					{
						OutCells.push_back(Key);
					}
					++Iterator;
				}
			}
		}
	}

	// 全序收尾（`GridIndex, Level, Y, X`）：与插入顺序、查询顺序完全无关。
	std::sort(OutCells.begin(), OutCells.end());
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
	return Cells.size();
}

} // namespace Maho::WorldPartitionDetail
