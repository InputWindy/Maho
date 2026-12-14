/// @file
/// @brief LWC 原点跟踪器（内部机制）：重定基准判定、吸附、往返精度可测。
///
/// 判定条件（对齐契约 §5.5）：
///   `|Focus - Origin|` 的任一 XYZ 分量 > `RebaseThreshold` 时尝试向下吸附，位移有限且非零才重定。
/// 本类不做"跳变超限拒绝"：那是装配层（第 4 层）的策略。第 3 层只负责数学与计数，因此它可以在无
/// 任何引擎状态的条件下被完全确定地测试。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstdint>

namespace Maho::WorldPartitionDetail
{

/// @brief 原点跟踪器。
class CWorldOriginTracker
{
public:
	void Reset();

	/// @brief 配置。非法值被忽略（保持原配置）。
	void Configure(double TileSize, double RebaseThreshold, double InSnapCellSize = 256.0);

	/// @brief 按视点推进。返回 `true` 表示本次调用真的重定基准了。
	[[nodiscard]] bool Update(const FVec3d& FocusWorldPos);

	[[nodiscard]] FWorldOriginState GetState() const noexcept;

	/// @brief 直接设置原点（装载世界时的一次性初始化；不计数）。
	void SetOrigin(const FVec3d& Origin) noexcept;

	[[nodiscard]] double GetTileSize() const noexcept;

	[[nodiscard]] double GetSnapCellSize() const noexcept;

private:
	FWorldOriginState State{};
	double            SnapCellSize = 256.0;
};

} // namespace Maho::WorldPartitionDetail
