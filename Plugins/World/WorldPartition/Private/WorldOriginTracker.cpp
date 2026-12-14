#include "WorldOriginTracker.h"

#include <cmath>

namespace Maho::WorldPartitionDetail
{
namespace
{

[[nodiscard]] bool IsUsableTileSize(double TileSize) noexcept
{
	return std::isfinite(TileSize) && TileSize >= 1024.0;
}

/// @brief `floor(Value / Snap) * Snap`：向 -inf 吸附，保证原点在负坐标侧也对称。
[[nodiscard]] double SnapComponent(double Value, double Snap) noexcept
{
	const double Index = std::floor(Value / Snap);
	return (Index == 0.0 && Value < 0.0) ? -Snap : Index * Snap;
}

/// @brief 配置已保证吸附步长有限且为正。只有可表示的实际位移才变更原点。
bool MoveOrigin(const FVec3d& Target, double Snap, FVec3d& Origin) noexcept
{
	const FVec3d Next{ SnapComponent(Target.X, Snap), SnapComponent(Target.Y, Snap),
		SnapComponent(Target.Z, Snap) };
	if (Next == Origin || !Next.IsFinite() || !(Next - Origin).IsFinite())
	{
		return false;
	}
	Origin = Next;
	return true;
}

} // namespace

void CWorldOriginTracker::Reset()
{
	State        = FWorldOriginState{};
	SnapCellSize = 256.0;
}

void CWorldOriginTracker::Configure(double TileSize, double RebaseThreshold, double InSnapCellSize)
{
	if (IsUsableTileSize(TileSize))
	{
		State.TileSize = TileSize;
	}
	if (std::isfinite(RebaseThreshold) && RebaseThreshold >= 0.0)
	{
		State.RebaseThreshold = RebaseThreshold;
	}
	if (std::isfinite(InSnapCellSize) && InSnapCellSize > 0.0)
	{
		SnapCellSize = InSnapCellSize;
	}
}

bool CWorldOriginTracker::Update(const FVec3d& FocusWorldPos)
{
	if (!FocusWorldPos.IsFinite())
	{
		return false;
	}

	// 原点重定独立于旧 XY 分区，三轴共用同一相对精度预算。
	const double DeltaX = FocusWorldPos.X - State.Origin.X;
	const double DeltaY = FocusWorldPos.Y - State.Origin.Y;
	const double DeltaZ = FocusWorldPos.Z - State.Origin.Z;
	const double Limit  = (State.RebaseThreshold > 0.0) ? State.RebaseThreshold : 0.0;

	if (std::abs(DeltaX) <= Limit && std::abs(DeltaY) <= Limit && std::abs(DeltaZ) <= Limit)
	{
		return false;
	}

	if (!MoveOrigin(FocusWorldPos, SnapCellSize, State.Origin))
	{
		return false;
	}
	++State.RebaseCount;
	return true;
}

FWorldOriginState CWorldOriginTracker::GetState() const noexcept
{
	return State;
}

void CWorldOriginTracker::SetOrigin(const FVec3d& Origin) noexcept
{
	if (!Origin.IsFinite())
	{
		return;
	}
	MoveOrigin(Origin, SnapCellSize, State.Origin);
}

double CWorldOriginTracker::GetTileSize() const noexcept
{
	return State.TileSize;
}

double CWorldOriginTracker::GetSnapCellSize() const noexcept
{
	return SnapCellSize;
}

} // namespace Maho::WorldPartitionDetail
