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
	if (!(Snap > 0.0) || !std::isfinite(Value))
	{
		return Value;
	}
	return std::floor(Value / Snap) * Snap;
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

	// XY 是分区维度；Z 也参与重定（高度可以到 4 km，但同样不该溢出 f32 的相对精度）。
	const double DeltaX = FocusWorldPos.X - State.Origin.X;
	const double DeltaY = FocusWorldPos.Y - State.Origin.Y;
	const double DeltaZ = FocusWorldPos.Z - State.Origin.Z;
	const double Limit  = (State.RebaseThreshold > 0.0) ? State.RebaseThreshold : 0.0;

	if (std::abs(DeltaX) <= Limit && std::abs(DeltaY) <= Limit && std::abs(DeltaZ) <= Limit)
	{
		return false;
	}

	State.Origin = FVec3d{ SnapComponent(FocusWorldPos.X, SnapCellSize),
		SnapComponent(FocusWorldPos.Y, SnapCellSize),
		SnapComponent(FocusWorldPos.Z, SnapCellSize) };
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
	State.Origin = FVec3d{ SnapComponent(Origin.X, SnapCellSize),
		SnapComponent(Origin.Y, SnapCellSize),
		SnapComponent(Origin.Z, SnapCellSize) };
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
