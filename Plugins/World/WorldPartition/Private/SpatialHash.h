/// @file
/// @brief 多尺度空间哈希（内部机制）：格量化、格 AABB、范围查询。
///
/// 设计要点：
///   - **索引是 `std::map`**，键是 `FCellKey`（`GridIndex → Level → Y → X` 全序）。用有序容器而不是
///     哈希容器，是因为范围查询的遍历顺序必须与插入顺序无关 —— 这是"两次相同输入逐元素一致"的
///     前提，也是确定性测试能逐字节比较的基础。
///   - **多尺度**：每个网格有 `LevelCount` 层，层 `L` 的格边长是 `CellSize * 2^L`。一个 cell 只挂在
///     它自己的那一层上，查询按层分别量化范围，因此 64 m 的小物件层与 1024 m 的地标层共用同一张表。
///   - **不分配**：查询只向调用方给的 `std::vector` 追加，内部零临时容器。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace Maho::WorldPartitionDetail
{

/// @brief 一格在给定层上的整数坐标。
struct FCellCoord2
{
	std::int64_t X = 0;
	std::int64_t Y = 0;
};

/// @brief 把世界坐标量化到层 `L` 的格坐标（floor 语义，支持负坐标）。
[[nodiscard]] FCellCoord2 QuantizeToLevel(const FGridDesc& Grid, std::int32_t Level,
	double WorldX, double WorldY) noexcept;

/// @brief 层 `L` 上覆盖给定世界盒的闭区间格坐标范围。
void QuantizeRangeToLevel(const FGridDesc& Grid, std::int32_t Level, const FBox3d& Region,
	FCellCoord2& OutMin, FCellCoord2& OutMax) noexcept;

/// @brief 层 `L` 上格 `(X, Y)` 的世界 AABB。
[[nodiscard]] FBox3d CellBoundsOf(const FGridDesc& Grid, std::int32_t Level, std::int64_t X,
	std::int64_t Y) noexcept;

/// @brief 按 `FCellKey` 全序索引的多尺度网格表。
class CSpatialHash
{
public:
	void Reset();

	/// @brief 插入。重复 key 返回 `false`（不覆盖）。
	[[nodiscard]] bool Insert(const FCellKey& Key, const FBox3d& Bounds, const FGridDesc& Grid);

	/// @brief 精确移除（key 必须完全一致）。
	[[nodiscard]] bool Remove(const FCellKey& Key);

	[[nodiscard]] bool Contains(const FCellKey& Key) const;

	/// @brief 精确取出包围盒（`nullptr` 表示未注册）。
	[[nodiscard]] const FBox3d* FindBounds(const FCellKey& Key) const;

	/// @brief 与 `Region` 相交的 cell，按 `FCellKey` 全序追加到 `OutCells`（不清空调用方容器）。
	void Query(const FBox3d& Region, const std::vector<FGridDesc>& Grids,
		std::vector<FCellKey>& OutCells) const;

	/// @brief 每个网格的每一层各给出一个包含 `Position` 的 cell key（是否注册由调用方判定）。
	void QueryCoordsAt(const FVec3d& Position, const std::vector<FGridDesc>& Grids,
		std::vector<FCellKey>& OutCells) const;

	[[nodiscard]] std::size_t GetCellCount() const noexcept;

private:
	// Each cell belongs to one occupied band. Wide content only expands the
	// search window for cells with comparable reach on each axis.
	struct FBand
	{
		std::uint32_t GridIndex;
		std::int32_t Level;
		std::uint64_t ReachX = 0;
		std::uint64_t ReachY = 0;
		auto operator<=>(const FBand&) const = default;
	};

	std::map<FBand, std::map<FCellKey, FBox3d>> Bands;
	std::size_t CellCount = 0;
};

} // namespace Maho::WorldPartitionDetail
