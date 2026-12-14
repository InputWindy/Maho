/// @file
/// @brief 绝对世界、分区网格、相对原点与局部资产之间的无状态转换。约定见 docs/ME03_WORLD_SPACE.md。
#pragma once

#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Maho
{

struct FWorldGrid3d
{
	FVec3d Origin{};
	double CellSize = 256.0;
};

struct FWorldCell3d
{
	std::int64_t X{};
	std::int64_t Y{};
	std::int64_t Z{};

	[[nodiscard]] constexpr bool operator==(const FWorldCell3d&) const noexcept = default;
};

/// @brief 旧 XY 分区键的饱和规则。索引和流送桥必须在两个极端都产生相同的键。
[[nodiscard]] inline std::int64_t QuantizePartitionAxis(double Coordinate, double CellSize,
	double Origin) noexcept
{
	constexpr double KMaxExtent = 1.0e15;
	constexpr double KMaxIndex  = 4.0e15;
	if (!std::isfinite(Coordinate) || !std::isfinite(Origin) || !(CellSize > 0.0))
	{
		return 0;
	}
	const double Relative = std::clamp(Coordinate - Origin, -KMaxExtent, KMaxExtent);
	const double Index = std::floor(Relative / CellSize);
	if (Index == 0.0 && Relative < 0.0)
	{
		return -1; // 负侧非零位移除以大格宽可能下溢到 -0。
	}
	return static_cast<std::int64_t>(std::clamp(Index, -KMaxIndex, KMaxIndex));
}

namespace WorldSpaceDetail
{

inline constexpr std::int64_t KCellLimit = std::int64_t{ 1 } << 50;
inline constexpr double KMaxRoundTripError = 0.0005;

[[nodiscard]] inline bool ValidGrid(const FWorldGrid3d& Grid) noexcept
{
	return Grid.CellSize > 0.0 && std::isfinite(Grid.CellSize) && Grid.Origin.IsFinite();
}

[[nodiscard]] inline bool AxisBounds(std::int64_t Index, double Size, double Origin,
	double& Lower, double& Upper) noexcept
{
	if (Index < -KCellLimit || Index >= KCellLimit)
	{
		return false;
	}
	Lower = std::fma(static_cast<double>(Index), Size, Origin);
	Upper = std::fma(static_cast<double>(Index + 1), Size, Origin);
	return std::isfinite(Lower) && std::isfinite(Upper) && Lower < Upper;
}

[[nodiscard]] inline bool AxisCell(double Value, double Size, double Origin,
	std::int64_t& Index) noexcept
{
	// 极端异号坐标可能在相减时溢出，此时先缩放再相减。
	const double Offset = Value - Origin;
	const double Approx = std::floor(std::isfinite(Offset) ? Offset / Size : Value / Size - Origin / Size);
	// 容许初估在键域外一格，按实际共享面校正后再验证。收窄前排除非有限值。
	if (!(Approx >= -KCellLimit - 1 && Approx <= KCellLimit))
	{
		return false;
	}
	Index = static_cast<std::int64_t>(Approx);
	double Lower = std::fma(Approx, Size, Origin);
	double Upper = std::fma(Approx + 1.0, Size, Origin);
	if (Lower == Upper)
	{
		return false;
	}
	if (Value < Lower)
	{
		Upper = Lower;
		--Index;
		Lower = std::fma(static_cast<double>(Index), Size, Origin);
	}
	else if (Value >= Upper)
	{
		Lower = Upper;
		++Index;
		Upper = std::fma(static_cast<double>(Index + 1), Size, Origin);
	}
	return Index >= -KCellLimit && Index < KCellLimit && std::isfinite(Lower) && std::isfinite(Upper)
		&& Lower <= Value && Value < Upper;
}

[[nodiscard]] inline bool Within(const FVec3d& Value, double Limit) noexcept
{
	return std::abs(Value.X) <= Limit && std::abs(Value.Y) <= Limit && std::abs(Value.Z) <= Limit;
}

/// @brief 线性变化的一个面与静止平面的闭半空间裁剪。两个端点同侧时免除法。
struct FSweepInterval
{
	double Enter = 0.0;
	double Exit  = 1.0;

	[[nodiscard]] bool Clip(double From, double To, double Plane) noexcept
	{
		// 统一为有向约束 Face(t) >= Plane。
		if (From >= Plane && To >= Plane)
		{
			return true;
		}
		if (From < Plane && To < Plane)
		{
			return false;
		}
		double Distance = std::abs(Plane - From);
		double Travel = std::abs(To - From);
		if (!std::isfinite(Travel))
		{
			Distance = std::abs(Plane * 0.5 - From * 0.5);
			Travel = std::abs(To * 0.5 - From * 0.5);
		}
		// 对两次相减和一次相除分别向外取界，避免瞬时贴面被舍入成空区间。
		constexpr double KInfinity = std::numeric_limits<double>::infinity();
		if (From < Plane)
		{
			const double Lower = std::nextafter(Distance, 0.0) / std::nextafter(Travel, KInfinity);
			Enter = (std::max)(Enter, std::nextafter(Lower, 0.0));
		}
		else
		{
			const double LowerTravel = std::nextafter(Travel, 0.0);
			if (LowerTravel > 0.0)
			{
				const double Upper = std::nextafter(Distance, KInfinity) / LowerTravel;
				Exit = (std::min)(Exit, std::nextafter(Upper, KInfinity));
			}
		}
		return Enter <= Exit;
	}
};

[[nodiscard]] inline bool SweptIntersects(const FBox3d& Start, const FBox3d& End,
	const FBox3d& Bounds) noexcept
{
	FSweepInterval Time;
	return Time.Clip(Start.Max.X, End.Max.X, Bounds.Min.X)
		&& Time.Clip(-Start.Min.X, -End.Min.X, -Bounds.Max.X)
		&& Time.Clip(Start.Max.Y, End.Max.Y, Bounds.Min.Y)
		&& Time.Clip(-Start.Min.Y, -End.Min.Y, -Bounds.Max.Y)
		&& Time.Clip(Start.Max.Z, End.Max.Z, Bounds.Min.Z)
		&& Time.Clip(-Start.Min.Z, -End.Min.Z, -Bounds.Max.Z);
}

} // namespace WorldSpaceDetail

/// @brief 按三轴下闭上开格面确定唯一归属。所有 Try 接口失败时保持输出不变。
[[nodiscard]] inline bool TryWorldCell(const FWorldGrid3d& Grid, const FVec3d& Point,
	FWorldCell3d& Out) noexcept
{
	FWorldCell3d Cell;
	if (!WorldSpaceDetail::ValidGrid(Grid) || !Point.IsFinite()
		|| !WorldSpaceDetail::AxisCell(Point.X, Grid.CellSize, Grid.Origin.X, Cell.X)
		|| !WorldSpaceDetail::AxisCell(Point.Y, Grid.CellSize, Grid.Origin.Y, Cell.Y)
		|| !WorldSpaceDetail::AxisCell(Point.Z, Grid.CellSize, Grid.Origin.Z, Cell.Z))
	{
		return false;
	}
	Out = Cell;
	return true;
}

[[nodiscard]] inline bool TryWorldCellBounds(const FWorldGrid3d& Grid, const FWorldCell3d& Cell,
	FBox3d& Out) noexcept
{
	FBox3d Box;
	if (!WorldSpaceDetail::ValidGrid(Grid)
		|| !WorldSpaceDetail::AxisBounds(Cell.X, Grid.CellSize, Grid.Origin.X, Box.Min.X, Box.Max.X)
		|| !WorldSpaceDetail::AxisBounds(Cell.Y, Grid.CellSize, Grid.Origin.Y, Box.Min.Y, Box.Max.Y)
		|| !WorldSpaceDetail::AxisBounds(Cell.Z, Grid.CellSize, Grid.Origin.Z, Box.Min.Z, Box.Max.Z))
	{
		return false;
	}
	Out = Box;
	return true;
}

[[nodiscard]] inline bool TryWorldRelative(const FWorldOriginState& State, const FVec3d& Absolute,
	FVec3& Out) noexcept
{
	if (!WorldSpaceDetail::Within(Absolute - State.Origin, KWorldPartitionMaxRelativeOffset))
	{
		return false;
	}
	const FVec3 Relative = State.ToRelativeFloat(Absolute);
	if (!WorldSpaceDetail::Within(State.ToAbsoluteDouble(Relative) - Absolute,
		WorldSpaceDetail::KMaxRoundTripError))
	{
		return false;
	}
	Out = Relative;
	return true;
}

[[nodiscard]] inline bool TryWorldAbsolute(const FWorldOriginState& State, const FVec3& Relative,
	FVec3d& Out) noexcept
{
	const FVec3d Offset = FVec3d::FromFloat(Relative);
	if (!WorldSpaceDetail::Within(Offset, KWorldPartitionMaxRelativeOffset))
	{
		return false;
	}
	const FVec3d Absolute = State.ToAbsoluteDouble(Relative);
	if (!WorldSpaceDetail::Within((Absolute - State.Origin) - Offset, WorldSpaceDetail::KMaxRoundTripError))
	{
		return false;
	}
	Out = Absolute;
	return true;
}

/// @brief 按列向量计算局部仿射变换，最后在双精度域加绝对锚点。
[[nodiscard]] inline bool TryAssetPoint(const FVec3d& Anchor, const FMat4& LocalToAnchor,
	const FVec3& Point, FVec3d& Out) noexcept
{
	if (LocalToAnchor.At(0, 3) != 0.0f || LocalToAnchor.At(1, 3) != 0.0f
		|| LocalToAnchor.At(2, 3) != 0.0f || LocalToAnchor.At(3, 3) != 1.0f)
	{
		return false;
	}
	const FVec3d Local = FVec3d::FromFloat(Point);
	const auto Component = [&](int Row) noexcept
	{
		return LocalToAnchor.At(0, Row) * Local.X + LocalToAnchor.At(1, Row) * Local.Y
			+ LocalToAnchor.At(2, Row) * Local.Z + LocalToAnchor.At(3, Row);
	};
	const FVec3d Absolute = Anchor + FVec3d{ Component(0), Component(1), Component(2) };
	if (!Absolute.IsFinite())
	{
		return false;
	}
	Out = Absolute;
	return true;
}

[[nodiscard]] inline bool TrySweptBounds(const FBox3d& Start, const FBox3d& End, FBox3d& Out) noexcept
{
	if (!Start.IsValid() || !End.IsValid())
	{
		return false;
	}
	Out = FBox3d{
		FVec3d{ (std::min)(Start.Min.X, End.Min.X), (std::min)(Start.Min.Y, End.Min.Y),
			(std::min)(Start.Min.Z, End.Min.Z) },
		FVec3d{ (std::max)(Start.Max.X, End.Max.X), (std::max)(Start.Max.Y, End.Max.Y),
			(std::max)(Start.Max.Z, End.Max.Z) } };
	return true;
}

/// @brief 服务在调用期间保持稳定。复用输出容量，按现有键序原地筛选六个面线性变化时的接触。
[[nodiscard]] inline bool QuerySweptCells(const IWorldPartitionService& Service,
	const FBox3d& Start, const FBox3d& End, std::vector<FCellKey>& Out)
{
	Out.clear();
	FBox3d Envelope;
	if (!TrySweptBounds(Start, End, Envelope))
	{
		return false;
	}
	Service.QueryIntersectingCells(Envelope, Out);
	std::size_t Count = 0;
	for (const FCellKey& Key : Out)
	{
		const FCellDescriptor* Cell = Service.FindCell(Key);
		if (!Cell || !Cell->Bounds.IsValid())
		{
			Out.clear();
			return false;
		}
		if (WorldSpaceDetail::SweptIntersects(Start, End, Cell->Bounds))
		{
			Out[Count++] = Key;
		}
	}
	Out.resize(Count);
	return true;
}

} // namespace Maho
