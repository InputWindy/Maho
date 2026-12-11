/// @file
/// @brief LWC 原点跟踪器（内部机制）：重定基准判定、吸附、往返精度可测。
///
/// 判定条件（对齐契约 §5.5）：
///   `|Focus - Origin|` 的任一 XY 分量 > `RebaseThreshold` ⇒ 重定基准。
/// 新原点吸附到 `SnapCellSize` 的整数倍（`floor`），因此原点本身永远是"整齐"的 double：这一点让
/// 200 km 处的相对坐标不需要和尾数噪声搏斗。
///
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

	/// @brief 配置。非法值被忽略（保持原配置），`SnapCellSize <= 0` 时吸附退化为"不吸附"。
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
