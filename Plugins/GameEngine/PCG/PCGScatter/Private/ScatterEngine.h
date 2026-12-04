/// @file
/// @brief The deterministic ecology scatter engine behind `IPCGScatterService::ScatterWorld`.
///
/// Two halves, and the split is load-bearing:
///   - **`FSurfaceSampler`** is the ONLY thing that reads the height grid. It answers a bilinear height,
///     a central-difference normal, the slope in degrees and the distance from the water plane -- all pure
///     value math on a borrowed `std::span`, with no `Terrain` symbol anywhere.
///   - **`RunScatterWorld`** is one whole scatter job: the per-layer Bridson Poisson-disk sampler, the
///     dominant-layer exclusion index, the exclusion-spline distance query and the deterministic output
///     ordering.
///
/// Why Bridson (and not a jittered grid / not `rand()` + rejection):
///   - a jittered grid is NOT blue noise -- its nearest-neighbour distance varies by 2x, which is exactly
///     what makes a forest look "planted";
///   - `rand()` + "retry while too close" has no termination proof and no memory of what it accepted, so it
///     either thins out or silently allows a violation once the domain fills up;
///   - Bridson's algorithm keeps an ACTIVE list plus a `r / sqrt(2)` cell grid of the ACCEPTED samples and
///     rejects a candidate with `dist^2 < r^2`, which makes "no two same-layer instances are closer than
///     `r`" an invariant of the data structure instead of a statistical property.
///
/// Determinism (the whole point of an offline bake):
///   - every random decision comes from ONE `FSplitMix64` stream seeded by `FPCGBiomeLayerDesc::Seed`;
///   - the active list is an array with a deterministic swap-remove, so "pick an active sample" is a total
///     function of the stream;
///   - the output is emitted in a total order (`LayerId`, `Z`, `X`, `SeedHash`), so two runs of the same
///     description produce byte-identical arrays even if the sampler's internal visit order changed.
#pragma once

#include <PCGScatter/IPCGScatter.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho::PCGScatter::Detail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Deterministic random stream + small numeric helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `V` clamped into `[0, 1]` (a NaN becomes `0`, so a hostile input can never poison a filter).
[[nodiscard]] inline float Saturate(float V) noexcept
{
	if (!(V > 0.0f))
	{
		return 0.0f;
	}
	return (V < 1.0f) ? V : 1.0f;
}

/// @brief SplitMix64: the deterministic random stream every layer seeds its sampler from.
///
/// Chosen over `std::mt19937` on purpose: it is four lines, it is bit-identical on every platform and
/// standard library, and its output is a pure function of the 64-bit state -- which is what makes the
/// baked layout reproducible across machines and across a compiler upgrade.
struct FSplitMix64
{
	std::uint64_t State = 0;

	/// @brief The raw 64-bit step (`State += 0x9E3779B97F4A7C15` then the two avalanche multiplies).
	[[nodiscard]] std::uint64_t Next() noexcept
	{
		State += 0x9E3779B97F4A7C15ull;
		std::uint64_t Value = State;
		Value = (Value ^ (Value >> 30u)) * 0xBF58476D1CE4E5B9ull;
		Value = (Value ^ (Value >> 27u)) * 0x94D049BB133111EBull;
		return Value ^ (Value >> 31u);
	}

	/// @brief One uniform float in `[0, 1)` (24 bits of mantissa, never exactly `1`).
	[[nodiscard]] float NextUnit() noexcept
	{
		return static_cast<float>(Next() >> 40u) * (1.0f / 16777216.0f);
	}

	/// @brief One uniform float in `[Min, Max)` (`Max <= Min` degenerates to `Min`).
	[[nodiscard]] float NextRange(float Min, float Max) noexcept
	{
		if (!(Max > Min))
		{
			return Min;
		}
		return Min + (Max - Min) * NextUnit();
	}

	/// @brief One uniform 32-bit value.
	[[nodiscard]] std::uint32_t NextUint() noexcept
	{
		return static_cast<std::uint32_t>(Next() >> 32u);
	}
};

/// @brief Mixes two 32-bit values into one (the per-instance `SeedHash`).
[[nodiscard]] inline std::uint32_t MixHash(std::uint32_t A, std::uint32_t B) noexcept
{
	std::uint32_t Hash = A ^ (B + 0x9E3779B9u + (A << 6u) + (A >> 2u));
	Hash ^= Hash >> 16u;
	Hash *= 0x7FEB352Du;
	Hash ^= Hash >> 15u;
	Hash *= 0x846CA68Bu;
	Hash ^= Hash >> 16u;
	return Hash;
}

/// @brief A deterministic hash of a world position (millimetre-quantized, so it is stable).
[[nodiscard]] inline std::uint32_t HashPosition(float WorldX, float WorldZ) noexcept
{
	const auto QuantizedX = static_cast<std::uint32_t>(
		static_cast<std::int32_t>(std::lround(WorldX * 1000.0f)) ^ 0x5F3759DF);
	const auto QuantizedZ = static_cast<std::uint32_t>(
		static_cast<std::int32_t>(std::lround(WorldZ * 1000.0f)) ^ 0x27D4EB2F);
	return MixHash(QuantizedX, QuantizedZ);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The surface sampler (the only reader of the height grid)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bilinear / central-difference queries over one `FPCGScatterSurfaceView`.
///
/// The texel convention matches the `Terrain` shader exactly: texel `(x, z)` is the height at the CENTRE
/// of its cell, so the continuous texel coordinate of a world position is
/// `(World - Origin) / Extent * Resolution - 0.5`. Outside the rectangle the coordinate is clamped, so an
/// edge query answers the nearest edge texel instead of garbage.
struct FSurfaceSampler
{
	/// @brief The borrowed grid (the caller owns it for the whole scatter run).
	const FPCGScatterSurfaceView* View = nullptr;

	FSurfaceSampler() = default;

	explicit FSurfaceSampler(const FPCGScatterSurfaceView& InView) noexcept : View(&InView) {}

	/// @brief The height of one CLAMPED texel, in metres.
	[[nodiscard]] float TexelHeight(std::int32_t X, std::int32_t Z) const noexcept
	{
		const FPCGScatterSurfaceView& Surface = *View;
		const std::int32_t MaxX = static_cast<std::int32_t>(Surface.GridWidth) - 1;
		const std::int32_t MaxZ = static_cast<std::int32_t>(Surface.GridHeight) - 1;
		const std::int32_t ClampedX = (X < 0) ? 0 : ((X > MaxX) ? MaxX : X);
		const std::int32_t ClampedZ = (Z < 0) ? 0 : ((Z > MaxZ) ? MaxZ : Z);
		const std::size_t Index = static_cast<std::size_t>(ClampedZ)
			* static_cast<std::size_t>(Surface.GridWidth) + static_cast<std::size_t>(ClampedX);
		return Surface.Heights[Index];
	}

	/// @brief The bilinear height at a world `XZ` position (clamped to the grid edges), in metres.
	[[nodiscard]] float BilinearHeight(float WorldX, float WorldZ) const noexcept
	{
		const FPCGScatterSurfaceView& Surface = *View;
		const float SizeX = (Surface.WorldSizeX > 0.0f) ? Surface.WorldSizeX : 1.0f;
		const float SizeZ = (Surface.WorldSizeZ > 0.0f) ? Surface.WorldSizeZ : 1.0f;

		const float U = (WorldX - Surface.WorldOriginX) / SizeX
				* static_cast<float>(Surface.GridWidth) - 0.5f;
		const float V = (WorldZ - Surface.WorldOriginZ) / SizeZ
				* static_cast<float>(Surface.GridHeight) - 0.5f;

		const std::int32_t MaxX = static_cast<std::int32_t>(Surface.GridWidth) - 2;
		const std::int32_t MaxZ = static_cast<std::int32_t>(Surface.GridHeight) - 2;

		const float        FloorX = std::floor(U);
		const float        FloorZ = std::floor(V);
		const std::int32_t BaseX = (FloorX < 0.0f)
			? 0
			: ((FloorX > static_cast<float>(MaxX)) ? MaxX : static_cast<std::int32_t>(FloorX));
		const std::int32_t BaseZ = (FloorZ < 0.0f)
			? 0
			: ((FloorZ > static_cast<float>(MaxZ)) ? MaxZ : static_cast<std::int32_t>(FloorZ));

		const float FracX = Saturate(U - static_cast<float>(BaseX));
		const float FracZ = Saturate(V - static_cast<float>(BaseZ));

		const float H00 = TexelHeight(BaseX, BaseZ);
		const float H10 = TexelHeight(BaseX + 1, BaseZ);
		const float H01 = TexelHeight(BaseX, BaseZ + 1);
		const float H11 = TexelHeight(BaseX + 1, BaseZ + 1);

		const float LerpX0 = H00 + (H10 - H00) * FracX;
		const float LerpX1 = H01 + (H11 - H01) * FracX;
		return LerpX0 + (LerpX1 - LerpX0) * FracZ;
	}

	/// @brief `true` when a world `XZ` position is inside the grid rectangle.
	[[nodiscard]] bool IsInside(float WorldX, float WorldZ) const noexcept
	{
		const FPCGScatterSurfaceView& Surface = *View;
		return WorldX >= Surface.WorldOriginX && WorldX <= Surface.WorldOriginX + Surface.WorldSizeX
			&& WorldZ >= Surface.WorldOriginZ && WorldZ <= Surface.WorldOriginZ + Surface.WorldSizeZ;
	}

	/// @brief The full surface sample at a world `XZ`: height, normal, slope and water distance.
	///
	/// @param Radius Half-extent of the central difference, in metres (clamped to `>= 1e-3`).
	[[nodiscard]] FPCGScatterSurfaceSample Sample(float WorldX, float WorldZ, float Radius) const noexcept
	{
		FPCGScatterSurfaceSample      Out;
		const FPCGScatterSurfaceView& Surface = *View;

		Out.Height = BilinearHeight(WorldX, WorldZ);
		Out.bInsideWorld = IsInside(WorldX, WorldZ);
		Out.DistanceFromWater = Out.Height - Surface.WaterLevel;

		const float SafeRadius = (Radius > 1.0e-3f) ? Radius : 1.0e-3f;
		const float HeightLeft = BilinearHeight(WorldX - SafeRadius, WorldZ);
		const float HeightRight = BilinearHeight(WorldX + SafeRadius, WorldZ);
		const float HeightBack = BilinearHeight(WorldX, WorldZ - SafeRadius);
		const float HeightFront = BilinearHeight(WorldX, WorldZ + SafeRadius);

		const float SlopeX = (HeightRight - HeightLeft) / (2.0f * SafeRadius);
		const float SlopeZ = (HeightFront - HeightBack) / (2.0f * SafeRadius);

		// The normal of `y = h(x, z)` is `normalize(-dh/dx, 1, -dh/dz)`.
		const FVec3 Normal = FVec3{ -SlopeX, 1.0f, -SlopeZ }.Normalized();
		Out.Normal = (Normal.LengthSq() > KMathEpsilonSq) ? Normal : FVec3{ 0.0f, 1.0f, 0.0f };

		const float CosSlope = (Out.Normal.Y < 0.0f) ? 0.0f : ((Out.Normal.Y > 1.0f) ? 1.0f : Out.Normal.Y);
		Out.SlopeDegrees = std::acos(CosSlope) * KRadToDeg;
		return Out;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The exclusion splines (roads, rivers, plazas) and the dominant-instance index
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Squared `XZ` distance from `P` to the segment `A -> B`.
[[nodiscard]] inline float SquaredDistanceToSegment(const FVec2& P, const FVec2& A, const FVec2& B) noexcept
{
	const float AbX = B.X - A.X;
	const float AbZ = B.Y - A.Y;
	const float ApX = P.X - A.X;
	const float ApZ = P.Y - A.Y;
	const float LengthSq = AbX * AbX + AbZ * AbZ;
	float       T = 0.0f;
	if (LengthSq > KMathEpsilonSq)
	{
		T = Saturate((ApX * AbX + ApZ * AbZ) / LengthSq);
	}
	const float Dx = ApX - AbX * T;
	const float Dz = ApZ - AbZ * T;
	return Dx * Dx + Dz * Dz;
}

/// @brief The `XZ` distance from `P` to ONE exclusion spline, in metres (`+inf` for an empty spline).
///
/// A one-point spline is a disc; a multi-point one is the polyline through its points.
[[nodiscard]] inline float DistanceToSpline(const FPCGExclusionSpline& Spline, float WorldX,
	float WorldZ) noexcept
{
	if (Spline.Points.empty())
	{
		return std::numeric_limits<float>::infinity();
	}
	const FVec2 P{ WorldX, WorldZ };
	if (Spline.Points.size() == 1u)
	{
		const float Dx = P.X - Spline.Points[0].X;
		const float Dz = P.Y - Spline.Points[0].Y;
		return std::sqrt(Dx * Dx + Dz * Dz);
	}
	float Best = std::numeric_limits<float>::infinity();
	for (std::size_t Index = 0; (Index + 1u) < Spline.Points.size(); ++Index)
	{
		Best = (std::min)(Best,
			std::sqrt(SquaredDistanceToSegment(P, Spline.Points[Index], Spline.Points[Index + 1u])));
	}
	return Best;
}

/// @brief `true` when `(WorldX, WorldZ)` sits INSIDE the half width of any exclusion spline.
[[nodiscard]] inline bool IsInsideExclusionSplines(std::span<const FPCGExclusionSpline> Splines,
	float WorldX, float WorldZ) noexcept
{
	for (const FPCGExclusionSpline& Spline : Splines)
	{
		if (!(Spline.HalfWidth > 0.0f))
		{
			continue;
		}
		if (DistanceToSpline(Spline, WorldX, WorldZ) <= Spline.HalfWidth)
		{
			return true;
		}
	}
	return false;
}

/// @brief One accepted instance of a DOMINANT layer (the suppression index's payload).
struct FDominantRecord
{
	float         X = 0.0f;
	float         Z = 0.0f;
	float         Radius = 0.0f;
	std::uint32_t LayerId = 0;
};

/// @brief A uniform hash grid over the accepted dominant instances (a 3x3 cell query).
///
/// `Radius` is the radius of the record's OWN layer, so one grid can hold several dominant layers with
/// different radii: the cell size is the largest radius any of them uses, and a query looks at the 3x3
/// neighbourhood (enough, because a record can only reach one cell that far).
struct FDominantIndex
{
	/// @brief Edge of one grid cell, in metres (`>= 1e-3`).
	float CellSize = 1.0f;

	/// @brief World origin the cell (0, 0) starts at.
	float OriginX = 0.0f;
	float OriginZ = 0.0f;

	std::uint32_t CellsX = 1u;
	std::uint32_t CellsZ = 1u;

	/// @brief `CellsX * CellsZ` buckets, each holding the record indices inside that cell.
	std::vector<std::vector<std::uint32_t>> Buckets;

	/// @brief Every accepted dominant record (the buckets index into this array).
	std::vector<FDominantRecord> Records;

	/// @brief Prepares the grid for a world rectangle and the largest exclusion radius in use.
	void Reset(float WorldOriginX, float WorldOriginZ, float WorldSizeX, float WorldSizeZ,
		float MaximumRadius)
	{
		CellSize = (MaximumRadius > 1.0e-3f) ? MaximumRadius : 1.0f;
		OriginX = WorldOriginX;
		OriginZ = WorldOriginZ;
		const float SafeSizeX = (WorldSizeX > 0.0f) ? WorldSizeX : 1.0f;
		const float SafeSizeZ = (WorldSizeZ > 0.0f) ? WorldSizeZ : 1.0f;
		const auto Width = static_cast<std::uint32_t>(std::ceil(SafeSizeX / CellSize)) + 1u;
		const auto Height = static_cast<std::uint32_t>(std::ceil(SafeSizeZ / CellSize)) + 1u;
		CellsX = (Width > 0u) ? Width : 1u;
		CellsZ = (Height > 0u) ? Height : 1u;
		Buckets.assign(static_cast<std::size_t>(CellsX) * CellsZ, std::vector<std::uint32_t>{});
		Records.clear();
	}

	/// @brief The clamped cell coordinate of a world position, and whether it landed inside the grid.
	[[nodiscard]] std::uint32_t CellOf(float WorldX, float WorldZ, bool& bOutInside) const noexcept
	{
		const float LocalX = (WorldX - OriginX) / CellSize;
		const float LocalZ = (WorldZ - OriginZ) / CellSize;
		bOutInside = !(LocalX < 0.0f) && !(LocalZ < 0.0f) && (LocalX < static_cast<float>(CellsX))
			&& (LocalZ < static_cast<float>(CellsZ));
		if (!bOutInside)
		{
			return 0u;
		}
		const auto X = static_cast<std::uint32_t>(LocalX);
		const auto Z = static_cast<std::uint32_t>(LocalZ);
		return Z * CellsX + X;
	}

	/// @brief Appends a record and its bucket entry (the cell is clamped, never out of range).
	void Add(float WorldX, float WorldZ, float Radius, std::uint32_t LayerId)
	{
		bool                bInside = false;
		const std::uint32_t Cell = CellOf(WorldX, WorldZ, bInside);
		const auto          Index = static_cast<std::uint32_t>(Records.size());
		Records.push_back(FDominantRecord{ WorldX, WorldZ, Radius, LayerId });
		if (Cell < Buckets.size())
		{
			Buckets[Cell].push_back(Index);
		}
	}

	/// @brief The record that suppresses `(WorldX, WorldZ)` for layer `LayerId`, or `nullptr`.
	///
	/// A record suppresses when it belongs to a DIFFERENT layer and its own radius reaches the query
	/// point. The grid is only a neighbourhood accelerator: the exact distance test is what decides.
	[[nodiscard]] const FDominantRecord* FindSuppressor(float WorldX, float WorldZ,
		std::uint32_t LayerId) const noexcept
	{
		if (Buckets.empty())
		{
			return nullptr;
		}
		bool                bInside = false;
		const std::uint32_t Cell = CellOf(WorldX, WorldZ, bInside);
		if (!bInside)
		{
			return nullptr;
		}
		const std::uint32_t CellX = Cell % CellsX;
		const std::uint32_t CellZ = Cell / CellsX;

		const std::int32_t MinX = static_cast<std::int32_t>(CellX) - 1;
		const std::int32_t MaxX = static_cast<std::int32_t>(CellX) + 1;
		const std::int32_t MinZ = static_cast<std::int32_t>(CellZ) - 1;
		const std::int32_t MaxZ = static_cast<std::int32_t>(CellZ) + 1;

		for (std::int32_t Z = MinZ; Z <= MaxZ; ++Z)
		{
			if (Z < 0 || Z >= static_cast<std::int32_t>(CellsZ))
			{
				continue;
			}
			for (std::int32_t X = MinX; X <= MaxX; ++X)
			{
				if (X < 0 || X >= static_cast<std::int32_t>(CellsX))
				{
					continue;
				}
				const std::uint32_t BucketIndex =
					static_cast<std::uint32_t>(Z) * CellsX + static_cast<std::uint32_t>(X);
				for (const std::uint32_t RecordIndex : Buckets[BucketIndex])
				{
					const FDominantRecord& Record = Records[RecordIndex];
					if (Record.LayerId == LayerId)
					{
						continue; // the same layer is governed by `MinSpacing`, not by suppression
					}
					const float Dx = WorldX - Record.X;
					const float Dz = WorldZ - Record.Z;
					if ((Dx * Dx + Dz * Dz) < (Record.Radius * Record.Radius))
					{
						return &Record;
					}
				}
			}
		}
		return nullptr;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Rotation helpers (the `MakeTRS` Euler convention)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The deterministic `Rz * Ry * Rx` Euler angles of a rotation matrix (the `MakeTRS` convention).
///
/// Derived from `R = Rz * Ry * Rx`, whose elements are `R[2][0] = -sin(y)`, `R[2][1] = cos(y) sin(x)`,
/// `R[2][2] = cos(y) cos(x)`, `R[1][0] = cos(y) sin(z)`, `R[0][0] = cos(y) cos(z)`; at the gimbal pole
/// (`|cos y| ~ 0`) the Z angle is folded into X, which is the standard, total answer.
[[nodiscard]] inline FVec3 EulerFromRotationMatrix(const FMat4& Rotation) noexcept
{
	const float R20 = Rotation.At(0, 2);
	const float R21 = Rotation.At(1, 2);
	const float R22 = Rotation.At(2, 2);
	const float R10 = Rotation.At(0, 1);
	const float R00 = Rotation.At(0, 0);
	const float R01 = Rotation.At(1, 0);
	const float R11 = Rotation.At(1, 1);

	const float SinY = (R20 < -1.0f) ? -1.0f : ((R20 > 1.0f) ? 1.0f : R20);
	const float CosY = std::sqrt((std::max)(0.0f, 1.0f - SinY * SinY));

	FVec3 Euler{};
	Euler.Y = std::asin(-SinY);
	if (CosY > 1.0e-4f)
	{
		Euler.X = std::atan2(R21, R22);
		Euler.Z = std::atan2(R10, R00);
	}
	else
	{
		// Gimbal lock: everything is a rotation about X, so fold Z into it.
		Euler.X = std::atan2(-R01, R11);
		Euler.Z = 0.0f;
	}
	return Euler;
}

/// @brief The quaternion that rotates `+Y` towards `Target` (identity when they already agree).
[[nodiscard]] inline FQuat QuatFromUpTo(const FVec3& Target) noexcept
{
	const FVec3 Unit = (Target.LengthSq() > KMathEpsilonSq) ? Target.Normalized()
														   : FVec3{ 0.0f, 1.0f, 0.0f };
	const float Dot = (std::max)(-1.0f, (std::min)(1.0f, Unit.Y));
	if (Dot > 0.999999f)
	{
		return FQuat::Identity();
	}
	if (Dot < -0.999999f)
	{
		// Exactly upside down: any horizontal axis is a valid 180-degree hinge.
		return FQuat::FromAxisAngle(FVec3{ 1.0f, 0.0f, 0.0f }, KPi);
	}
	const FVec3 Axis = FVec3{ 0.0f, 1.0f, 0.0f }.Cross(Unit);
	return FQuat::FromAxisAngle(Axis, std::acos(Dot));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The per-layer Bridson Poisson-disk sampler
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One layer's sampler: the cell grid of ACCEPTED samples plus its active list.
///
/// The invariant that makes the whole mechanism sound: `Cells` holds exactly the accepted samples (never
/// a rejected candidate), so the neighbour test `dist^2 < r^2` is a true statement about the output. A
/// filter-rejected candidate is therefore dropped BEFORE it can block its neighbours.
class FDiskSampler
{
public:
	FDiskSampler(float InMinX, float InMinZ, float InSizeX, float InSizeZ, float InSpacing) noexcept
		: MinX(InMinX)
		, MinZ(InMinZ)
		, SizeX((InSizeX > 0.0f) ? InSizeX : 1.0f)
		, SizeZ((InSizeZ > 0.0f) ? InSizeZ : 1.0f)
		, Spacing((InSpacing > 1.0e-3f) ? InSpacing : 1.0e-3f)
	{
		CellSize = Spacing / 1.41421356237f;
		CellsX = (std::max)(1u, static_cast<std::uint32_t>(std::ceil(SizeX / CellSize)) + 1u);
		CellsZ = (std::max)(1u, static_cast<std::uint32_t>(std::ceil(SizeZ / CellSize)) + 1u);
		Cells.assign(static_cast<std::size_t>(CellsX) * CellsZ, -1);
		Samples.reserve(static_cast<std::size_t>(CellsX) * CellsZ);
		Active.reserve(64);
	}

	/// @brief `true` when the candidate is at least `Spacing` away from every accepted sample.
	[[nodiscard]] bool IsFarEnough(float X, float Z) const noexcept
	{
		const float        LocalX = (X - MinX) / CellSize;
		const float        LocalZ = (Z - MinZ) / CellSize;
		const std::int32_t BaseX = static_cast<std::int32_t>(std::floor(LocalX));
		const std::int32_t BaseZ = static_cast<std::int32_t>(std::floor(LocalZ));
		const float        RadiusSq = Spacing * Spacing;

		for (std::int32_t OffsetZ = -2; OffsetZ <= 2; ++OffsetZ)
		{
			const std::int32_t CellZ = BaseZ + OffsetZ;
			if (CellZ < 0 || CellZ >= static_cast<std::int32_t>(CellsZ))
			{
				continue;
			}
			for (std::int32_t OffsetX = -2; OffsetX <= 2; ++OffsetX)
			{
				const std::int32_t CellX = BaseX + OffsetX;
				if (CellX < 0 || CellX >= static_cast<std::int32_t>(CellsX))
				{
					continue;
				}
				const std::int32_t Occupant =
					Cells[static_cast<std::size_t>(CellZ) * CellsX + static_cast<std::size_t>(CellX)];
				if (Occupant < 0)
				{
					continue;
				}
				const FVec2& Sample = Samples[static_cast<std::size_t>(Occupant)];
				const float  Dx = Sample.X - X;
				const float  Dz = Sample.Y - Z;
				if ((Dx * Dx + Dz * Dz) < RadiusSq)
				{
					return false;
				}
			}
		}
		return true;
	}

	/// @brief Records an accepted sample (the grid cell and the active list both learn about it).
	void Accept(float X, float Z) noexcept
	{
		const auto Index = static_cast<std::int32_t>(Samples.size());
		Samples.push_back(FVec2{ X, Z });
		Active.push_back(Index);

		const std::int32_t CellX = (std::min)(static_cast<std::int32_t>(CellsX) - 1,
			(std::max)(0, static_cast<std::int32_t>((X - MinX) / CellSize)));
		const std::int32_t CellZ = (std::min)(static_cast<std::int32_t>(CellsZ) - 1,
			(std::max)(0, static_cast<std::int32_t>((Z - MinZ) / CellSize)));
		Cells[static_cast<std::size_t>(CellZ) * CellsX + static_cast<std::size_t>(CellX)] = Index;
	}

	/// @brief The active-list size (Bridson stops when every seed has exhausted its candidate ring).
	[[nodiscard]] std::size_t GetActiveCount() const noexcept
	{
		return Active.size();
	}

	/// @brief The active seed at `Index` (the caller chooses the index from its RNG).
	[[nodiscard]] FVec2 GetActive(std::size_t Index) const noexcept
	{
		return Samples[static_cast<std::size_t>(Active[Index])];
	}

	/// @brief Removes one active seed with a deterministic swap-remove.
	void RemoveActive(std::size_t Index) noexcept
	{
		const std::size_t Last = Active.size() - 1u;
		if (Index != Last)
		{
			Active[Index] = Active[Last];
		}
		Active.pop_back();
	}

	/// @brief Every accepted sample, in acceptance order.
	[[nodiscard]] const std::vector<FVec2>& GetSamples() const noexcept
	{
		return Samples;
	}

private:
	float MinX = 0.0f;
	float MinZ = 0.0f;
	float SizeX = 1.0f;
	float SizeZ = 1.0f;
	float Spacing = 1.0f;
	float CellSize = 1.0f;

	std::uint32_t CellsX = 1u;
	std::uint32_t CellsZ = 1u;

	std::vector<std::int32_t>  Cells;
	std::vector<FVec2>         Samples;
	std::vector<std::int32_t>  Active;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) One whole scatter job
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The hard ceilings that keep a hostile description from running for minutes.
///
/// They are deliberately generous (a 4 km forest at a 1 m spacing still fits) but finite, and a run that
/// hits one stops DETERMINISTICALLY: `FPCGScatterStats::CandidateAttempts` then sits at the cap, which a
/// regression can tell apart from "the domain simply filled up".
inline constexpr std::uint64_t KScatterMaxCandidateAttempts = 8000000ull;

/// @brief How many candidates ONE active seed tries before it retires (Bridson's `k`).
inline constexpr std::uint32_t KScatterCandidatesPerSeed = 30u;

/// @brief Runs one complete scatter job into `OutInstances` (which is cleared first).
///
/// @param Desc         The job (surface + layers + splines).
/// @param OutInstances Replaced with the accepted instances, in the documented total order.
/// @param OutStats     Optional counters.
/// @return `false` (with `OutInstances` cleared) for an invalid surface or an empty layer list.
[[nodiscard]] inline bool RunScatterWorld(const FPCGScatterWorldDesc& Desc,
	std::vector<FPCGScatterInstance>& OutInstances, FPCGScatterStats* OutStats)
{
	OutInstances.clear();
	if (OutStats != nullptr)
	{
		*OutStats = FPCGScatterStats{};
	}
	if (!Desc.Surface.IsValid() || Desc.Layers.empty())
	{
		return false;
	}

	const FSurfaceSampler Sampler(Desc.Surface);
	const float SlopeRadius = (Desc.SlopeSampleRadius > 1.0e-3f) ? Desc.SlopeSampleRadius : 0.5f;

	// The dominant index is sized from the LARGEST exclusion radius any dominant layer declares, so one
	// grid serves every dominant layer (each record carries its own radius).
	float MaximumExclusion = 0.0f;
	for (const FPCGBiomeLayerDesc& Layer : Desc.Layers)
	{
		if (Layer.bDominant)
		{
			MaximumExclusion = (std::max)(MaximumExclusion, Layer.ExclusionRadius);
		}
	}
	FDominantIndex Dominants;
	Dominants.Reset(Desc.Surface.WorldOriginX, Desc.Surface.WorldOriginZ, Desc.Surface.WorldSizeX,
		Desc.Surface.WorldSizeZ, (MaximumExclusion > 1.0e-3f) ? MaximumExclusion : 1.0f);

	FPCGScatterStats Stats;
	Stats.LayersProcessed = static_cast<std::uint32_t>(Desc.Layers.size());

	for (const FPCGBiomeLayerDesc& Layer : Desc.Layers)
	{
		if (Layer.MaxInstances == 0u)
		{
			continue;
		}

		// The layer's own domain (the surface rectangle shrunk by its border margin).
		const float Margin = (Layer.EdgeMargin > 0.0f) ? Layer.EdgeMargin : 0.0f;
		const float DomainMinX = Desc.Surface.WorldOriginX + Margin;
		const float DomainMinZ = Desc.Surface.WorldOriginZ + Margin;
		const float DomainSizeX = Desc.Surface.WorldSizeX - 2.0f * Margin;
		const float DomainSizeZ = Desc.Surface.WorldSizeZ - 2.0f * Margin;
		if (!(DomainSizeX > 1.0e-3f) || !(DomainSizeZ > 1.0e-3f))
		{
			continue;
		}

		const float  Spacing = (Layer.MinSpacing > 1.0e-3f) ? Layer.MinSpacing : 1.0e-3f;
		FDiskSampler Disk(DomainMinX, DomainMinZ, DomainSizeX, DomainSizeZ, Spacing);

		FSplitMix64 Rng{ static_cast<std::uint64_t>(Layer.Seed) * 0x9E3779B97F4A7C15ull
			+ static_cast<std::uint64_t>(Layer.LayerId) * 0xD1B54A32D192ED03ull + 0x1234567ull };

		const float MinScale = (std::min)(Layer.MinScale, Layer.MaxScale);
		const float MaxScale = (std::max)(Layer.MinScale, Layer.MaxScale);
		const float Density = Saturate(Layer.Density);
		const float UnderstoryBoost = (Layer.UnderstoryBoost > 0.0f) ? Layer.UnderstoryBoost : 0.0f;
		const float AlignToNormal = Saturate(Layer.AlignToNormalFactor);
		const float Sink = (Layer.SinkIntoGround > -1.0e6f && Layer.SinkIntoGround < 1.0e6f)
			? Layer.SinkIntoGround
			: 0.0f;

		std::uint32_t LayerAccepted = 0;

		/// Evaluates one candidate and, when every rule accepts it, records an instance.
		const auto TryCandidate = [&](float X, float Z) -> bool
		{
			++Stats.CandidateAttempts;
			if (Stats.CandidateAttempts > KScatterMaxCandidateAttempts || LayerAccepted >= Layer.MaxInstances)
			{
				return false;
			}
			if (!Disk.IsFarEnough(X, Z))
			{
				++Stats.SpacingRejections;
				return false;
			}

			const FPCGScatterSurfaceSample Surface = Sampler.Sample(X, Z, SlopeRadius);
			if (!Surface.bInsideWorld)
			{
				++Stats.FilterRejections;
				return false;
			}

			// Height / slope / water: inclusive ranges, exactly the values the audit re-measures.
			if (Surface.Height < Layer.MinHeight || Surface.Height > Layer.MaxHeight
				|| Surface.SlopeDegrees < Layer.MinSlopeDeg || Surface.SlopeDegrees > Layer.MaxSlopeDeg
				|| Surface.DistanceFromWater < Layer.MinDistanceFromWater
				|| Surface.DistanceFromWater > Layer.MaxDistanceFromWater)
			{
				++Stats.FilterRejections;
				return false;
			}

			// Roads / rivers / plazas: a hard rejection inside the spline's half width.
			if (IsInsideExclusionSplines(Desc.ExclusionSplines, X, Z))
			{
				++Stats.SplineRejections;
				return false;
			}

			// Cross-layer suppression: a DIFFERENT dominant layer's radius rejects the candidate unless the
			// layer asked for an understory boost (then it is only re-weighted, never waved through).
			const FDominantRecord* Suppressor = Dominants.FindSuppressor(X, Z, Layer.LayerId);
			if (Suppressor != nullptr && UnderstoryBoost <= 0.0f)
			{
				++Stats.ExclusionRejections;
				return false;
			}

			// The (possibly boosted) acceptance probability.
			float Probability = Density;
			if (Suppressor != nullptr)
			{
				Probability = Saturate(Density * (1.0f + UnderstoryBoost));
				++Stats.UnderstoryBoosts;
			}
			if (!(Probability >= 1.0f) && Rng.NextUnit() > Probability)
			{
				++Stats.DensityRejections;
				return false;
			}

			// ── Accepted ────────────────────────────────────────────────────────────────────────
			Disk.Accept(X, Z);

			const FQuat Yaw = FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f },
				Rng.NextRange(0.0f, KTwoPi));
			const FVec3 TiltTarget = FVec3{ 0.0f, 1.0f, 0.0f } * (1.0f - AlignToNormal)
				+ Surface.Normal * AlignToNormal;
			const FQuat Tilt = QuatFromUpTo((TiltTarget.LengthSq() > KMathEpsilonSq) ? TiltTarget
																					: FVec3{ 0.0f, 1.0f, 0.0f });
			const FQuat Rotation = (Tilt * Yaw).Normalized();
			const float Scale = Rng.NextRange(MinScale, MaxScale);

			FPCGScatterInstance Instance;
			Instance.Position = FVec3{ X, Surface.Height - Sink, Z };
			Instance.RotationEuler = EulerFromRotationMatrix(Rotation.ToMat4());
			Instance.Scale = FVec3{ Scale, Scale, Scale };
			Instance.ModelMatrix = FMat4::MakeTRS(Instance.Position, Instance.RotationEuler,
				Instance.Scale);
			Instance.LayerId = Layer.LayerId;
			Instance.ArchetypeId = Layer.AssetArchetypeId;
			Instance.SeedHash = MixHash(Layer.Seed ^ 0x9E3779B9u,
				MixHash(HashPosition(X, Z), Layer.LayerId));
			Instance.GroundHeight = Surface.Height;
			Instance.GroundSlopeDeg = Surface.SlopeDegrees;

			if (Layer.bDominant && Layer.ExclusionRadius > 0.0f)
			{
				Dominants.Add(X, Z, Layer.ExclusionRadius, Layer.LayerId);
			}
			OutInstances.push_back(Instance);
			++LayerAccepted;
			++Stats.AcceptedInstances;
			return true;
		};

		// ── The Bridson loop ────────────────────────────────────────────────────────────────────
		//
		// One seed (near the domain centre, jittered) fills the whole domain: every accepted sample joins
		// the active list, and each active sample tries `KScatterCandidatesPerSeed` candidates in a ring of
		// `[Spacing, 2 * Spacing]`. The list empties exactly when the domain can take no more.
		const float SeedX = DomainMinX + DomainSizeX * Rng.NextRange(0.35f, 0.65f);
		const float SeedZ = DomainMinZ + DomainSizeZ * Rng.NextRange(0.35f, 0.65f);
		(void)TryCandidate(SeedX, SeedZ);
		if (Disk.GetSamples().empty())
		{
			// The one seed was filtered out: a deterministic 5x5 sweep keeps a legal layer from answering
			// "empty" merely because its centre landed in a lake.
			for (std::uint32_t GridZ = 0; GridZ < 5u && Disk.GetSamples().empty(); ++GridZ)
			{
				for (std::uint32_t GridX = 0; GridX < 5u && Disk.GetSamples().empty(); ++GridX)
				{
					const float X = DomainMinX + DomainSizeX * (0.1f + 0.2f * static_cast<float>(GridX));
					const float Z = DomainMinZ + DomainSizeZ * (0.1f + 0.2f * static_cast<float>(GridZ));
					(void)TryCandidate(X, Z);
				}
			}
		}

		while (Disk.GetActiveCount() > 0u && LayerAccepted < Layer.MaxInstances
			&& Stats.CandidateAttempts <= KScatterMaxCandidateAttempts)
		{
			const std::size_t ActiveIndex = static_cast<std::size_t>(
				Rng.NextUint() % static_cast<std::uint32_t>(Disk.GetActiveCount()));
			const FVec2 Origin = Disk.GetActive(ActiveIndex);
			bool        bSpawned = false;

			for (std::uint32_t Attempt = 0; Attempt < KScatterCandidatesPerSeed; ++Attempt)
			{
				const float Angle = Rng.NextRange(0.0f, KTwoPi);
				const float Distance = Spacing * std::sqrt(Rng.NextRange(1.0f, 4.0f));
				const float X = Origin.X + std::cos(Angle) * Distance;
				const float Z = Origin.Y + std::sin(Angle) * Distance;
				if (X < DomainMinX || X > DomainMinX + DomainSizeX || Z < DomainMinZ
					|| Z > DomainMinZ + DomainSizeZ)
				{
					continue;
				}
				if (TryCandidate(X, Z))
				{
					bSpawned = true;
				}
				if (LayerAccepted >= Layer.MaxInstances)
				{
					break;
				}
			}

			if (!bSpawned)
			{
				Disk.RemoveActive(ActiveIndex);
			}
		}
	}

	// The total order: `LayerId`, then `Z`, then `X`, then `SeedHash`. A stable sort on a total order makes
	// the emitted array byte-identical across runs, machines and standard libraries.
	std::stable_sort(OutInstances.begin(), OutInstances.end(),
		[](const FPCGScatterInstance& A, const FPCGScatterInstance& B) noexcept
		{
			if (A.LayerId != B.LayerId)
			{
				return A.LayerId < B.LayerId;
			}
			if (A.Position.Z != B.Position.Z)
			{
				return A.Position.Z < B.Position.Z;
			}
			if (A.Position.X != B.Position.X)
			{
				return A.Position.X < B.Position.X;
			}
			return A.SeedHash < B.SeedHash;
		});

	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	return true;
}

/// @brief Re-measures a finished layout against every rule (the brute-force "0 violations" oracle).
///
/// @param Desc      The job the layout was generated from (the rules live here).
/// @param Instances The layout to audit.
/// @param OutAudit  Replaced with the counters (see `FPCGScatterAudit`).
inline void AuditScatterWorld(const FPCGScatterWorldDesc& Desc,
	std::span<const FPCGScatterInstance> Instances, FPCGScatterAudit& OutAudit)
{
	OutAudit = FPCGScatterAudit{};
	if (!Desc.Surface.IsValid())
	{
		return;
	}
	const FSurfaceSampler Sampler(Desc.Surface);
	const float SlopeRadius = (Desc.SlopeSampleRadius > 1.0e-3f) ? Desc.SlopeSampleRadius : 0.5f;

	/// The layer a layer id names (`nullptr` when the layout holds an instance of an unknown layer).
	const auto FindLayer = [&Desc](std::uint32_t LayerId) -> const FPCGBiomeLayerDesc*
	{
		for (const FPCGBiomeLayerDesc& Candidate : Desc.Layers)
		{
			if (Candidate.LayerId == LayerId)
			{
				return &Candidate;
			}
		}
		return nullptr;
	};

	/// The POSITION of a layer id inside the layer array (`-1` for an unknown id). The position is the
	/// suppression priority: only a layer that was processed EARLIER can suppress a later one.
	const auto IndexOf = [&Desc](std::uint32_t LayerId) -> std::int32_t
	{
		for (std::size_t Index = 0; Index < Desc.Layers.size(); ++Index)
		{
			if (Desc.Layers[Index].LayerId == LayerId)
			{
				return static_cast<std::int32_t>(Index);
			}
		}
		return -1;
	};

	/// `true` when layer `SuppressorIndex` really suppresses layer `SuppressedIndex`.
	///
	/// Three conditions, and they are exactly the ones the sampler applies at candidate time: the
	/// suppressor must be dominant with a positive radius, it must come EARLIER in the layer array (a prop
	/// that was already placed cannot be retro-suppressed), and the suppressed layer must not declare an
	/// understory boost (the documented "the forest floor grows under the canopy" exception).
	const auto Suppresses = [&Desc](std::int32_t SuppressorIndex, std::int32_t SuppressedIndex) noexcept
	{
		if (SuppressorIndex < 0 || SuppressedIndex < 0 || SuppressorIndex >= SuppressedIndex)
		{
			return false;
		}
		const FPCGBiomeLayerDesc& Suppressor = Desc.Layers[static_cast<std::size_t>(SuppressorIndex)];
		const FPCGBiomeLayerDesc& Suppressed = Desc.Layers[static_cast<std::size_t>(SuppressedIndex)];
		return Suppressor.bDominant && Suppressor.ExclusionRadius > 0.0f
			&& !(Suppressed.UnderstoryBoost > 0.0f);
	};

	// 1) The per-instance filters (height / slope / water / spline) against the surface itself.
	for (const FPCGScatterInstance& Instance : Instances)
	{
		const FPCGBiomeLayerDesc* Layer = FindLayer(Instance.LayerId);
		if (Layer == nullptr)
		{
			continue;
		}

		const FPCGScatterSurfaceSample Surface =
			Sampler.Sample(Instance.Position.X, Instance.Position.Z, SlopeRadius);
		if (Surface.Height < Layer->MinHeight || Surface.Height > Layer->MaxHeight)
		{
			++OutAudit.HeightViolations;
		}
		if (Surface.SlopeDegrees < Layer->MinSlopeDeg || Surface.SlopeDegrees > Layer->MaxSlopeDeg)
		{
			++OutAudit.SlopeViolations;
		}
		if (Surface.DistanceFromWater < Layer->MinDistanceFromWater
			|| Surface.DistanceFromWater > Layer->MaxDistanceFromWater)
		{
			++OutAudit.WaterViolations;
		}
		if (IsInsideExclusionSplines(Desc.ExclusionSplines, Instance.Position.X, Instance.Position.Z))
		{
			++OutAudit.SplineViolations;
		}
	}

	// 2) Every same-layer pair (the spacing invariant) and every cross-layer dominant pair.
	for (std::size_t IndexA = 0; IndexA < Instances.size(); ++IndexA)
	{
		const FPCGScatterInstance& A = Instances[IndexA];
		const FPCGBiomeLayerDesc*  LayerA = FindLayer(A.LayerId);
		const std::int32_t         OrderA = IndexOf(A.LayerId);
		if (LayerA == nullptr)
		{
			continue;
		}
		for (std::size_t IndexB = IndexA + 1u; IndexB < Instances.size(); ++IndexB)
		{
			const FPCGScatterInstance& B = Instances[IndexB];
			const float Dx = A.Position.X - B.Position.X;
			const float Dz = A.Position.Z - B.Position.Z;
			const float DistanceSq = Dx * Dx + Dz * Dz;

			if (B.LayerId == A.LayerId)
			{
				++OutAudit.TestedPairs;
				const float Distance = std::sqrt(DistanceSq);
				OutAudit.WorstSpacing = (std::min)(OutAudit.WorstSpacing, Distance);
				if (Distance < LayerA->MinSpacing)
				{
					++OutAudit.SpacingViolations;
				}
				continue;
			}

			// Cross-layer: the layer processed EARLIER dominates the one processed later.
			const std::int32_t OrderB = IndexOf(B.LayerId);
			if (Suppresses(OrderA, OrderB)
				&& DistanceSq < LayerA->ExclusionRadius * LayerA->ExclusionRadius)
			{
				++OutAudit.ExclusionViolations;
				continue;
			}
			const FPCGBiomeLayerDesc* LayerB = FindLayer(B.LayerId);
			if (LayerB != nullptr && Suppresses(OrderB, OrderA)
				&& DistanceSq < LayerB->ExclusionRadius * LayerB->ExclusionRadius)
			{
				++OutAudit.ExclusionViolations;
			}
		}
	}
}

} // namespace Maho::PCGScatter::Detail
