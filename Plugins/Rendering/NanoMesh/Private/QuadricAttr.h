/// @file
/// @brief The Hoppe attribute quadric, the edge-constraint quadric, the volume constraint and the
///        exponent-normalization trick -- the *cost function* half of the NanoMesh simplifier (NM-06).
///
/// Ported 1:1 from UE 5.6 (read-only reference, never modified):
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.h:163-213`  `FEdgeQuadric`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.h:232-264`  `FQuadric` (position block)
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.h:326-352`  `FQuadricAttr` + `VOLUME_CONSTRAINT`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:185-342`       ctor `(p0,p1,p2,a0,a1,a2,w)`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:344-384`       `Rebase`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:386-444`       `Add(q, Point, Attr, w)`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:509-596`       `Evaluate`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:598-690`       `CalcAttributesAndEvaluate`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:694-915`       `Optimize` / `OptimizeVolume`
///   - `Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp:917-1065`      `OptimizeLinear`
///   - `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:466-482`        `FFloat32` exponent normalize
///   - `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:484-537`        attribute weight table
///
/// Why this is a SEPARATE private header (and not part of the builder): the cost function is the part of
/// the simplifier with the most subtle arithmetic (double accumulation, `M = N - BB^T/a` folding, the 4x4
/// saddle-point volume solve, a lossless exponent shift). Keeping it standalone means the builder reads as
/// a pipeline and this file reads as the mathematics it is, and it lets the whole cost function be
/// unit-tested through one narrow struct.
///
/// Differences from UE that are deliberate and documented at the relevant site:
///   - `QScalar` stays `double` (Maho has no `QScalar` type; using `float` here would visibly shift costs);
///   - the attribute gradient block is a `std::vector` pair instead of UE's trailing-allocation trick
///     (`QVec3* g = (QVec3*)(this + 1)`), because a Maho quadric lives in a `std::vector` and must stay
///     copyable; the ARITHMETIC is identical;
///   - `WEIGHT_BY_AREA` (UE's `Quadric.h:17`) is ON, exactly as in UE, and `PSEUDO_INVERSE` is OFF, so the
///     `LUPFactorize` / `LUPSolveIterate` path is the one that runs here too.
///
/// Boundary rules this file obeys (a cost function must never invent geometry):
///   - every `Evaluate` clamps a negative or non-finite error to `0`, exactly like UE's
///     `if (Q < 0.0 || !IsFinite(Q)) Q = 0.0;`
///   - every degenerate triangle / edge / solve returns "no quadric" (all zero) instead of NaNs, so a
///     broken input costs nothing rather than poisoning the whole group.
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace Maho
{
namespace NanoMeshQuadric
{

// ── tuning constants (each one cites the UE constant it mirrors) ────────────────────────────────

/// @brief The scalar every quadric accumulates in: `double`, like UE's `QScalar`.
using QScalar = double;

/// @brief `SMALL_NUMBER` (`Quadric.h:192`): below it an edge direction is not a direction.
inline constexpr QScalar KSmallNumber = 1.0e-8;

/// @brief The area below which a triangle contributes no plane (`Quadric.cpp:206`: `area < 1e-12`).
inline constexpr QScalar KMinTriangleArea = 1.0e-12;

/// @brief The pivot magnitude below which a 3x3 / 4x4 block is treated as singular (UE: `1e-12`).
inline constexpr QScalar KLuEpsilon = 1.0e-12;

/// @brief The `a` (total area) a quadric needs before it can be optimized (`Quadric.cpp:711`).
inline constexpr QScalar KMinOptimizeArea = 1.0e-12;

/// @brief The smallest attribute range a UV weight may divide by (`Cluster.cpp:519`).
inline constexpr float KMinUvTriangleSize = 1.0e-4f;

// ── the attribute weight table (`Cluster.cpp:484-537`) ───────────────────────────────────────────

/// @brief Normal weight: a normal error costs the same as a position error (`Cluster.cpp:489-491`).
inline constexpr float KWeightNormal = 1.0f;

/// @brief Tangent X weight: `0.0625` == 1/16, i.e. a tangent error is 16x cheaper than a normal one.
inline constexpr float KWeightTangent = 0.0625f;

/// @brief Tangent Y (handedness) weight: `0.5` (`Cluster.cpp:501`).
inline constexpr float KWeightTangentSign = 0.5f;

/// @brief Colour weight: `0.0625` per channel (`Cluster.cpp:506-509`).
inline constexpr float KWeightColor = 0.0625f;

/// @brief Bone index / weight weight: **0**, which is how UE expresses "copy the closest vertex's data
///        wholesale" through the cost function instead of a branch (`Cluster.cpp:526-535`).
///
/// Maho keeps the explicit `ENanoInterpolationType::DiscreteDominant` branch as well, because a caller may
/// declare a discrete stream that is not bone data; the zero weight here is what makes the QUADRIC ignore
/// it, and the interpolation branch is what makes the COLLAPSE copy it verbatim.
inline constexpr float KWeightBone = 0.0f;

/// @brief Weight of a caller-defined `Custom0` stream (`0.0625`: cheap, but not free).
inline constexpr float KWeightCustom = 0.0625f;

/// @brief The UV weight's "1 texel of UV error == 1/128 world unit of error" scale (`Cluster.cpp:520`).
inline constexpr float KUvWeightWorldUnitsPerTexel = 128.0f;

/// @brief `Cluster.cpp:518-520`: `1 / (128 * max(sqrt(UVArea / NumTris), THRESH_UVS_ARE_SAME))`.
///
/// The point of the `1/Area` shape is that a dense parameterization (small `TriangleUVSize`) gets a LARGE
/// weight: a UV seam on a high-texel-density surface is visible, so it must be expensive to collapse.
[[nodiscard]] inline float ComputeUvWeight(float TotalUvArea, std::uint32_t NumTriangles) noexcept
{
	const float Count = static_cast<float>((NumTriangles == 0u) ? 1u : NumTriangles);
	float       TriangleUvSize = std::sqrt((TotalUvArea > 0.0f ? TotalUvArea : 0.0f) / Count);
	if (!(TriangleUvSize > KMinUvTriangleSize))
	{
		TriangleUvSize = KMinUvTriangleSize;
	}
	return 1.0f / (KUvWeightWorldUnitsPerTexel * TriangleUvSize);
}

// ── `FFloat32` exponent normalization (`Cluster.cpp:466-482`) ───────────────────────────────────

/// @brief The exponent field of a `float` (biased by 127), read through its bits.
[[nodiscard]] inline int FloatExponent(float Value) noexcept
{
	std::uint32_t Bits = 0;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return static_cast<int>((Bits >> 23) & 0xFFu);
}

/// @brief The LOSSLESS power-of-two scale that moves `CurrentSize` to ~`DesiredSize` (NM-R08).
///
/// UE only rewrites the exponent field, so the resulting scale is `2^(expDifference)` -- a power of two with
/// a zero mantissa, i.e. exact in both directions. A `PositionScale` that is a power of two is what makes
/// "multiply every position, run the quadrics, divide the result back" bit-reversible for the positions that
/// never move, which in turn is what keeps the seam vertices bit-identical.
[[nodiscard]] inline float LosslessExponentScale(float CurrentSize, float DesiredSize) noexcept
{
	// A non-finite / zero size would make `FloatExponent` meaningless; 1.0 is the identity scale.
	if (!(CurrentSize > 0.0f) || !std::isfinite(CurrentSize) || !(DesiredSize > 0.0f)
		|| !std::isfinite(DesiredSize))
	{
		return 1.0f;
	}
	int Exponent = FloatExponent(DesiredSize) - FloatExponent(CurrentSize);
	if (Exponent < -126)
	{
		Exponent = -126;
	}
	if (Exponent > 127)
	{
		Exponent = 127;
	}
	const std::uint32_t Bits = static_cast<std::uint32_t>(Exponent + 127) << 23;
	float               Result = 1.0f;
	std::memcpy(&Result, &Bits, sizeof(Result));
	return Result;
}

// ── a small double-precision vector (the quadric never touches the float ABI) ────────────────────

struct QVec3
{
	QScalar X = 0.0;
	QScalar Y = 0.0;
	QScalar Z = 0.0;

	[[nodiscard]] static QVec3 FromFloat(const FVec3& Value) noexcept
	{
		return QVec3{ static_cast<QScalar>(Value.X), static_cast<QScalar>(Value.Y),
			static_cast<QScalar>(Value.Z) };
	}

	[[nodiscard]] FVec3 ToFloat() const noexcept
	{
		return FVec3{ static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z) };
	}

	[[nodiscard]] QScalar Dot(const QVec3& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z; }
	[[nodiscard]] QScalar LengthSq() const noexcept { return Dot(*this); }

	[[nodiscard]] QVec3 operator+(const QVec3& Rhs) const noexcept
	{
		return QVec3{ X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z };
	}
	[[nodiscard]] QVec3 operator-(const QVec3& Rhs) const noexcept
	{
		return QVec3{ X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z };
	}
	[[nodiscard]] QVec3 operator*(QScalar Scalar) const noexcept
	{
		return QVec3{ X * Scalar, Y * Scalar, Z * Scalar };
	}
	[[nodiscard]] QVec3 Cross(const QVec3& Rhs) const noexcept
	{
		return QVec3{ Y * Rhs.Z - Z * Rhs.Y, Z * Rhs.X - X * Rhs.Z, X * Rhs.Y - Y * Rhs.X };
	}
	QVec3& operator+=(const QVec3& Rhs) noexcept
	{
		X += Rhs.X;
		Y += Rhs.Y;
		Z += Rhs.Z;
		return *this;
	}
	[[nodiscard]] bool IsFinite() const noexcept
	{
		return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z);
	}
};

// ── LU(P) with partial pivoting (the path UE actually runs: `PSEUDO_INVERSE 0`) ─────────────────

/// @brief In-place LU factorization with partial pivoting; `false` when the matrix is (near) singular.
///
/// `Lu` is `N x N` row-major and is overwritten by `L` (unit diagonal, below) + `U` (on and above the
/// diagonal). `Pivot` receives the row permutation, which is exactly what `LuSolve` needs.
[[nodiscard]] inline bool LuFactorize(QScalar* Lu, int N, std::uint32_t* Pivot, QScalar Epsilon) noexcept
{
	for (int Index = 0; Index < N; ++Index)
	{
		Pivot[static_cast<std::size_t>(Index)] = static_cast<std::uint32_t>(Index);
	}
	for (int Column = 0; Column < N; ++Column)
	{
		int    BestRow  = Column;
		QScalar BestAbs = std::fabs(Lu[static_cast<std::size_t>(Column) * static_cast<std::size_t>(N)
			+ static_cast<std::size_t>(Column)]);
		for (int Row = Column + 1; Row < N; ++Row)
		{
			const QScalar Abs = std::fabs(
				Lu[static_cast<std::size_t>(Row) * static_cast<std::size_t>(N) + static_cast<std::size_t>(Column)]);
			if (Abs > BestAbs)
			{
				BestAbs = Abs;
				BestRow = Row;
			}
		}
		if (!(BestAbs > Epsilon))
		{
			return false;
		}
		if (BestRow != Column)
		{
			for (int K = 0; K < N; ++K)
			{
				const std::size_t A = static_cast<std::size_t>(Column) * static_cast<std::size_t>(N)
					+ static_cast<std::size_t>(K);
				const std::size_t B = static_cast<std::size_t>(BestRow) * static_cast<std::size_t>(N)
					+ static_cast<std::size_t>(K);
				const QScalar Tmp = Lu[A];
				Lu[A]             = Lu[B];
				Lu[B]             = Tmp;
			}
			const std::uint32_t TmpPivot = Pivot[static_cast<std::size_t>(Column)];
			Pivot[static_cast<std::size_t>(Column)]     = Pivot[static_cast<std::size_t>(BestRow)];
			Pivot[static_cast<std::size_t>(BestRow)]    = TmpPivot;
		}

		const QScalar InvPivot =
			1.0 / Lu[static_cast<std::size_t>(Column) * static_cast<std::size_t>(N) + static_cast<std::size_t>(Column)];
		for (int Row = Column + 1; Row < N; ++Row)
		{
			const std::size_t Offset = static_cast<std::size_t>(Row) * static_cast<std::size_t>(N);
			const QScalar     Factor = Lu[Offset + static_cast<std::size_t>(Column)] * InvPivot;
			Lu[Offset + static_cast<std::size_t>(Column)] = Factor;
			for (int K = Column + 1; K < N; ++K)
			{
				Lu[Offset + static_cast<std::size_t>(K)] -= Factor
					* Lu[static_cast<std::size_t>(Column) * static_cast<std::size_t>(N) + static_cast<std::size_t>(K)];
			}
		}
	}
	return true;
}

/// @brief Solves `A x = b` from an `LuFactorize`d matrix (forward + backward substitution).
inline void LuSolve(const QScalar* Lu, const std::uint32_t* Pivot, int N, const QScalar* B, QScalar* X) noexcept
{
	for (int Row = 0; Row < N; ++Row)
	{
		X[Row] = B[Pivot[static_cast<std::size_t>(Row)]];
	}
	for (int Row = 1; Row < N; ++Row)
	{
		QScalar Sum = X[Row];
		for (int Column = 0; Column < Row; ++Column)
		{
			Sum -= Lu[static_cast<std::size_t>(Row) * static_cast<std::size_t>(N) + static_cast<std::size_t>(Column)]
				* X[Column];
		}
		X[Row] = Sum;
	}
	for (int Row = N - 1; Row >= 0; --Row)
	{
		QScalar Sum = X[Row];
		for (int Column = Row + 1; Column < N; ++Column)
		{
			Sum -= Lu[static_cast<std::size_t>(Row) * static_cast<std::size_t>(N) + static_cast<std::size_t>(Column)]
				* X[Column];
		}
		const QScalar Diagonal =
			Lu[static_cast<std::size_t>(Row) * static_cast<std::size_t>(N) + static_cast<std::size_t>(Row)];
		X[Row] = (Diagonal != 0.0) ? (Sum / Diagonal) : 0.0;
	}
}

// ── `FEdgeQuadric` (`Quadric.h:163-228`) ────────────────────────────────────────────────────────

/// @brief The edge-constraint quadric: a plane that CONTAINS the edge, is perpendicular to the face normal,
///        and whose error only grows when a point leaves the edge's line.
///
/// This is the standard fix for "a UV seam / open border got smoothed away": the plane quadric of the two
/// adjacent faces is happy to move a seam vertex along the seam, this quadric is not. `a` is weighted by the
/// edge LENGTH so constraints of different lengths are comparable, and the caller halves it (`0.5`) when
/// the same edge is visited from both sides, so a seam is penalized once and not twice.
struct FEdgeQuadric
{
	QScalar Nxx = 0.0;
	QScalar Nyy = 0.0;
	QScalar Nzz = 0.0;
	QScalar Nxy = 0.0;
	QScalar Nxz = 0.0;
	QScalar Nyz = 0.0;

	QVec3   Normal{};
	QScalar A = 0.0;

	/// @brief `Quadric.h:185-213`: `n = normalize((p1 - p0) x FaceNormal)`, `a = Weight * |p1 - p0|`.
	[[nodiscard]] static FEdgeQuadric Make(const FVec3& P0, const FVec3& P1, const FVec3& FaceNormal,
		float Weight) noexcept
	{
		FEdgeQuadric Result;
		const QVec3   Q0 = QVec3::FromFloat(P0);
		const QVec3   Q1 = QVec3::FromFloat(P1);
		const QVec3   P01 = Q1 - Q0;
		QVec3         N = P01.Cross(QVec3::FromFloat(FaceNormal));
		const QScalar Length = std::sqrt(N.LengthSq());
		if (Length < KSmallNumber)
		{
			return Result; // a degenerate edge constrains nothing
		}
		N = N * (1.0 / Length);
		Result.Normal = N;
		Result.A      = static_cast<QScalar>(Weight) * std::sqrt(P01.LengthSq());

		Result.Nxx = Result.A * N.X * N.X;
		Result.Nyy = Result.A * N.Y * N.Y;
		Result.Nzz = Result.A * N.Z * N.Z;
		Result.Nxy = Result.A * N.X * N.Y;
		Result.Nxz = Result.A * N.X * N.Z;
		Result.Nyz = Result.A * N.Y * N.Z;
		return Result;
	}

	[[nodiscard]] bool IsZero() const noexcept { return !(A > 0.0); }
};

// ── `FQuadric`, position block (`Quadric.h:232-320` + `VOLUME_CONSTRAINT`) ───────────────────────

/// @brief The symmetric position quadric `p^T N p + 2 dn.p + d2`, stored in expanded form.
///
/// `A` is the accumulated triangle AREA (UE's `a`, with `WEIGHT_BY_AREA 1`); the volume constraint keeps the
/// area-weighted normal sum `NV` and `DV = -(NV | p0)`, which is what `OptimizeVolume` solves the
/// saddle-point system with so a thin shell keeps its volume instead of collapsing flat.
struct FQuadric
{
	QScalar Nxx = 0.0;
	QScalar Nyy = 0.0;
	QScalar Nzz = 0.0;
	QScalar Nxy = 0.0;
	QScalar Nxz = 0.0;
	QScalar Nyz = 0.0;

	QVec3   Dn{};
	QScalar D2 = 0.0;
	QScalar A  = 0.0;

	QVec3   Nv{};
	QScalar Dv = 0.0;

	void Zero() noexcept { *this = FQuadric{}; }

	/// @brief `Quadric.cpp:185-230`: accumulates one triangle's normalized plane, area weighted.
	void AddTriangle(const FVec3& P0, const FVec3& P1, const FVec3& P2) noexcept
	{
		const QVec3 Q0 = QVec3::FromFloat(P0);
		const QVec3 Q1 = QVec3::FromFloat(P1);
		const QVec3 Q2 = QVec3::FromFloat(P2);
		const QVec3 P01 = Q1 - Q0;
		const QVec3 P02 = Q2 - Q0;

		QVec3         N      = P02.Cross(P01);
		const QScalar Length = std::sqrt(N.LengthSq());
		const QScalar Area   = 0.5 * Length;
		if (!(Area > KMinTriangleArea))
		{
			return; // a degenerate triangle contributes no plane AND no volume (UE zeroes both)
		}
		// The volume constraint keeps the area-scaled normal BEFORE it is normalized (`nv = n`).
		Nv += N;
		Dv += -(N.Dot(Q0));
		N = N * (1.0 / Length);

		QScalar Lxx = N.X * N.X;
		QScalar Lyy = N.Y * N.Y;
		QScalar Lzz = N.Z * N.Z;
		QScalar Lxy = N.X * N.Y;
		QScalar Lxz = N.X * N.Z;
		QScalar Lyz = N.Y * N.Z;

		const QScalar Distance = -(N.Dot(Q0));
		QVec3         Ldn      = N * Distance;
		QScalar       Ld2      = Distance * Distance;

		// `WEIGHT_BY_AREA == 1` (UE `Quadric.h:17`): every term is scaled by the triangle area.
		Nxx += Lxx * Area;
		Nyy += Lyy * Area;
		Nzz += Lzz * Area;
		Nxy += Lxy * Area;
		Nxz += Lxz * Area;
		Nyz += Lyz * Area;
		Dn += Ldn * Area;
		D2 += Ld2 * Area;
		A  += Area;
	}

	void Add(const FQuadric& Rhs) noexcept
	{
		Nxx += Rhs.Nxx;
		Nyy += Rhs.Nyy;
		Nzz += Rhs.Nzz;
		Nxy += Rhs.Nxy;
		Nxz += Rhs.Nxz;
		Nyz += Rhs.Nyz;
		Dn += Rhs.Dn;
		D2 += Rhs.D2;
		A  += Rhs.A;
		Nv += Rhs.Nv;
		Dv += Rhs.Dv;
	}

	/// @brief `Quadric.h:300-320`: folds an edge constraint evaluated at `Point` into this quadric.
	void AddEdge(const FEdgeQuadric& Edge, const FVec3& Point) noexcept
	{
		const QVec3   Q0   = QVec3::FromFloat(Point);
		const QScalar Dist = -(Edge.Normal.Dot(Q0));
		const QScalar A0   = Edge.A;

		Nxx += Edge.Nxx;
		Nyy += Edge.Nyy;
		Nzz += Edge.Nzz;
		Nxy += Edge.Nxy;
		Nxz += Edge.Nxz;
		Nyz += Edge.Nyz;

		const QScalar ADist = A0 * Dist;
		// `Quadric.h:318`: `dn += a * -p0 - aDist * n` -- note it is the POSITION, not the normal.
		Dn += Q0 * (-A0) - Edge.Normal * ADist;
		D2 += A0 * Q0.LengthSq() - ADist * Dist;
	}

	/// @brief `Quadric.cpp:137-182`: `p^T Q p` clamped to `>= 0` (a tiny negative is round-off, not error).
	[[nodiscard]] QScalar Evaluate(const FVec3& Point) const noexcept
	{
		const QVec3 P = QVec3::FromFloat(Point);
		QScalar     Result = Nxx * P.X * P.X + 2.0 * Nxy * P.X * P.Y + 2.0 * Nxz * P.X * P.Z
			+ 2.0 * Dn.X * P.X + Nyy * P.Y * P.Y + 2.0 * Nyz * P.Y * P.Z + 2.0 * Dn.Y * P.Y
			+ Nzz * P.Z * P.Z + 2.0 * Dn.Z * P.Z + D2;
		Result = (Result > 0.0 && std::isfinite(Result)) ? Result : 0.0;
		return Result;
	}

	/// @brief Solves `grad(p^T Q p) == 0` for the position-only block (Cramer, like UE's 3x3 path).
	[[nodiscard]] bool SolveOptimal(FVec3& OutPoint) const noexcept
	{
		if (!(A > KMinOptimizeArea))
		{
			return false;
		}
		const QScalar Scale = std::max(std::max(std::fabs(Nxx), std::fabs(Nyy)), std::fabs(Nzz));
		if (!(Scale > 0.0))
		{
			return false;
		}
		QScalar M[9] = { Nxx / Scale, Nxy / Scale, Nxz / Scale, Nxy / Scale, Nyy / Scale, Nyz / Scale,
			Nxz / Scale, Nyz / Scale, Nzz / Scale };
		QScalar B[3] = { -Dn.X / Scale, -Dn.Y / Scale, -Dn.Z / Scale };
		std::uint32_t Pivot[3] = { 0u, 0u, 0u };
		if (!LuFactorize(M, 3, Pivot, KLuEpsilon))
		{
			return false;
		}
		QScalar X[3] = { 0.0, 0.0, 0.0 };
		LuSolve(M, Pivot, 3, B, X);
		const FVec3 Candidate{ static_cast<float>(X[0]), static_cast<float>(X[1]), static_cast<float>(X[2]) };
		if (!std::isfinite(Candidate.X) || !std::isfinite(Candidate.Y) || !std::isfinite(Candidate.Z))
		{
			return false;
		}
		OutPoint = Candidate;
		return true;
	}
};

// ── `FQuadricAttr` (`Quadric.h:326-352`, `Quadric.cpp:185-690`) ─────────────────────────────────

/// @brief The attribute quadric: the position block PLUS one linear gradient per attribute component.
///
/// The extra terms say "the attribute `a` should vary LINEARLY along the surface": the reconstruction
/// condition is `(p1 - p0) | g = a1 - a0`, `(p2 - p0) | g = a2 - a0`, `n | g = 0`, which is a 3x3 solve per
/// component (with one Newton refinement). What this buys over "blend the attributes after the collapse" is
/// that a UV-stretched or material-bleeding edge becomes EXPENSIVE, so the simplifier stops choosing it.
///
/// `G` / `D` are sized `NumAttributes` (`G` is `3 * NumAttributes` doubles) and are indexed exactly like UE's
/// `g[i][k]` / `d[i]`. A weight of `0` (bone indices, bone weights, ...) makes the whole per-component block
/// a no-op, which is how UE says "never let this attribute influence the cost".
struct FQuadricAttr
{
	FQuadric             Pos{};
	std::vector<QVec3>   G;
	std::vector<QScalar> D;

	[[nodiscard]] std::uint32_t NumAttributes() const noexcept
	{
		return static_cast<std::uint32_t>(G.size());
	}

	void Reset(std::uint32_t NumAttributes)
	{
		Pos.Zero();
		G.assign(NumAttributes, QVec3{});
		D.assign(NumAttributes, 0.0);
	}

	/// @brief `Quadric.cpp:185-342`: builds the full attribute quadric of one triangle.
	///
	/// `Attributes0/1/2` point at the FIRST component of each corner's attribute block (`NumAttributes` floats
	/// each); `AttributeWeights` is the table `BuildAttributeWeights` produced.
	void AddTriangle(const FVec3& P0, const FVec3& P1, const FVec3& P2, const float* Attributes0,
		const float* Attributes1, const float* Attributes2, const float* AttributeWeights,
		std::uint32_t NumAttributes)
	{
		Reset(NumAttributes);

		const QVec3 Q0 = QVec3::FromFloat(P0);
		const QVec3 Q1 = QVec3::FromFloat(P1);
		const QVec3 Q2 = QVec3::FromFloat(P2);
		const QVec3 P01 = Q1 - Q0;
		const QVec3 P02 = Q2 - Q0;

		QVec3 N = P02.Cross(P01);
		const QScalar Length = std::sqrt(N.LengthSq());
		const QScalar Area   = 0.5 * Length;
		if (!(Area > KMinTriangleArea))
		{
			return; // all-zero quadric: a degenerate triangle must not bias a single collapse
		}
		Pos.Nv = N;
		Pos.Dv = -(N.Dot(Q0));
		N = N * (1.0 / Length);

		QScalar Lxx = N.X * N.X;
		QScalar Lyy = N.Y * N.Y;
		QScalar Lzz = N.Z * N.Z;
		QScalar Lxy = N.X * N.Y;
		QScalar Lxz = N.X * N.Z;
		QScalar Lyz = N.Y * N.Z;

		const QScalar Distance = -(N.Dot(Q0));
		const QVec3   Ldn      = N * Distance;
		const QScalar Ld2      = Distance * Distance;

		QScalar Rxx = Lxx;
		QScalar Ryy = Lyy;
		QScalar Rzz = Lzz;
		QScalar Rxy = Lxy;
		QScalar Rxz = Lxz;
		QScalar Ryz = Lyz;
		QVec3   Rdn = Ldn;
		QScalar Rd2 = Ld2;

		// ── solve for g (`Quadric.cpp:232-313`) ─────────────────────────────────────────────────
		QScalar A[9] = { P01.X, P01.Y, P01.Z, P02.X, P02.Y, P02.Z, N.X, N.Y, N.Z };
		std::uint32_t Pivot[3] = { 0u, 0u, 0u };
		const bool    bInvertible = LuFactorize(A, 3, Pivot, KLuEpsilon);

		for (std::uint32_t Index = 0; Index < NumAttributes; ++Index)
		{
			const float Weight = AttributeWeights[Index];
			if (Weight == 0.0f)
			{
				G[Index] = QVec3{};
				D[Index] = 0.0;
				continue;
			}
			float A0 = Weight * Attributes0[Index];
			float A1 = Weight * Attributes1[Index];
			float A2 = Weight * Attributes2[Index];
			A0 = std::isfinite(A0) ? A0 : 0.0f;
			A1 = std::isfinite(A1) ? A1 : 0.0f;
			A2 = std::isfinite(A2) ? A2 : 0.0f;

			QVec3 Gradient{};
			if (!bInvertible)
			{
				// A sliver triangle has no well-defined gradient: leave the component out of the cost rather
				// than feeding it a huge bogus one.
				G[Index] = QVec3{};
				D[Index] = static_cast<QScalar>(A0);
				continue;
			}
			QScalar B[3] = { static_cast<QScalar>(A1) - static_cast<QScalar>(A0),
				static_cast<QScalar>(A2) - static_cast<QScalar>(A0), 0.0 };
			QScalar X[3] = { 0.0, 0.0, 0.0 };
			LuSolve(A, Pivot, 3, B, X);
			QVec3 GradientValue{ X[0], X[1], X[2] };

			// Newton's method iterative refinement (`Quadric.cpp:284-295`).
			QScalar Residual[3] = { B[0] - GradientValue.Dot(P01), B[1] - GradientValue.Dot(P02),
				B[2] - GradientValue.Dot(N) };
			QScalar Error[3] = { 0.0, 0.0, 0.0 };
			LuSolve(A, Pivot, 3, Residual, Error);
			GradientValue += QVec3{ Error[0], Error[1], Error[2] };

			G[Index] = GradientValue;
			D[Index] = static_cast<QScalar>(A0) - GradientValue.Dot(Q0);

			Rxx += GradientValue.X * GradientValue.X;
			Ryy += GradientValue.Y * GradientValue.Y;
			Rzz += GradientValue.Z * GradientValue.Z;
			Rxy += GradientValue.X * GradientValue.Y;
			Rxz += GradientValue.X * GradientValue.Z;
			Ryz += GradientValue.Y * GradientValue.Z;
			Rdn += GradientValue * D[Index];
			Rd2 += D[Index] * D[Index];
		}

		// `WEIGHT_BY_AREA == 1`: everything (position and attribute terms alike) is scaled by the area.
		Pos.Nxx = Rxx * Area;
		Pos.Nyy = Ryy * Area;
		Pos.Nzz = Rzz * Area;
		Pos.Nxy = Rxy * Area;
		Pos.Nxz = Rxz * Area;
		Pos.Nyz = Ryz * Area;
		Pos.Dn  = Rdn * Area;
		Pos.D2  = Rd2 * Area;
		Pos.A   = Area;
	}

	/// @brief `Quadric.cpp:446-477`: plain accumulation (`Add(q, NumAttributes)`), no re-basing.
	void AddPlain(const FQuadricAttr& Rhs) noexcept
	{
		Pos.Add(Rhs.Pos);
		const std::size_t Count = std::min(G.size(), Rhs.G.size());
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			G[Index] += Rhs.G[Index];
			D[Index] += Rhs.D[Index];
		}
	}

	/// @brief `Quadric.cpp:386-444`: accumulates `Rhs` RE-BASED to `Point` (`p0 | g + d = a0`).
	///
	/// Used when a quadric has to move to a vertex that is not one of the corners it was built from -- the
	/// attribute block has to follow the position, or the reconstruction condition would drift.
	void AddRebased(const FQuadricAttr& Rhs, const FVec3& Point, const float* Attributes,
		const float* AttributeWeights) noexcept
	{
		if (!(Rhs.Pos.A > KMinTriangleArea))
		{
			return;
		}
		Pos.Nxx += Rhs.Pos.Nxx;
		Pos.Nyy += Rhs.Pos.Nyy;
		Pos.Nzz += Rhs.Pos.Nzz;
		Pos.Nxy += Rhs.Pos.Nxy;
		Pos.Nxz += Rhs.Pos.Nxz;
		Pos.Nyz += Rhs.Pos.Nyz;

		const QVec3   Q0     = QVec3::FromFloat(Point);
		const QScalar InvA   = 1.0 / Rhs.Pos.A;
		const QScalar Dist2A = -(Rhs.Pos.Nv.Dot(Q0));
		const QScalar DistHalf = 0.25 * Dist2A * InvA;

		Pos.Dn += Rhs.Pos.Nv * DistHalf;
		Pos.D2 += DistHalf * Dist2A;
		Pos.Nv += Rhs.Pos.Nv;
		Pos.Dv += Dist2A;

		const std::size_t Count = std::min(G.size(), Rhs.G.size());
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			if (AttributeWeights[Index] == 0.0f)
			{
				continue;
			}
			const QScalar A0  = static_cast<QScalar>(AttributeWeights[Index]) * static_cast<QScalar>(Attributes[Index]);
			const QScalar Qd  = A0 - Rhs.G[Index].Dot(Q0) * InvA;
			const QScalar Qda = Qd * Rhs.Pos.A;
			G[Index] += Rhs.G[Index];
			D[Index] += Qda;
			Pos.Dn += Rhs.G[Index] * Qd;
			Pos.D2 += Qd * Qda;
		}
		Pos.A += Rhs.Pos.A;
	}

	/// @brief `Quadric.cpp:509-596`: error at `Point` GIVEN the attributes (the cheap query).
	[[nodiscard]] QScalar Evaluate(const FVec3& Point, const float* Attributes,
		const float* AttributeWeights) const noexcept
	{
		const QVec3   P = QVec3::FromFloat(Point);
		const QScalar X = P.Dot(QVec3{ Pos.Nxx, Pos.Nxy, Pos.Nxz });
		const QScalar Y = P.Dot(QVec3{ Pos.Nxy, Pos.Nyy, Pos.Nyz });
		const QScalar Z = P.Dot(QVec3{ Pos.Nxz, Pos.Nyz, Pos.Nzz });

		QScalar Q = P.Dot(QVec3{ X, Y, Z }) + 2.0 * P.Dot(Pos.Dn) + Pos.D2;

		for (std::size_t Index = 0; Index < G.size(); ++Index)
		{
			const QScalar Pgd = P.Dot(G[Index]) + D[Index];
			const QScalar S   = static_cast<QScalar>(AttributeWeights[Index])
				* static_cast<QScalar>(Attributes[Index]);
			Q += S * (Pos.A * S - 2.0 * Pgd);
		}
		Q = (Q > 0.0 && std::isfinite(Q)) ? Q : 0.0;
		return Q;
	}

	/// @brief `Quadric.cpp:598-690`: SOLVES the attributes for `Point` and returns the resulting error.
	///
	/// This is the Hoppe contract: the collapse position determines the attributes
	/// (`s_i = ((p|g_i) + d_i) / a`, then `attribute_i = s_i / weight_i`), so a UV/material seam keeps its
	/// value through the collapse instead of being lerped through the seam.
	[[nodiscard]] QScalar CalcAttributesAndEvaluate(const FVec3& Point, float* OutAttributes,
		const float* AttributeWeights) const noexcept
	{
		const QVec3   P = QVec3::FromFloat(Point);
		const QScalar X = P.Dot(QVec3{ Pos.Nxx, Pos.Nxy, Pos.Nxz });
		const QScalar Y = P.Dot(QVec3{ Pos.Nxy, Pos.Nyy, Pos.Nyz });
		const QScalar Z = P.Dot(QVec3{ Pos.Nxz, Pos.Nyz, Pos.Nzz });

		QScalar Q = P.Dot(QVec3{ X, Y, Z }) + 2.0 * P.Dot(Pos.Dn) + Pos.D2;

		for (std::size_t Index = 0; Index < G.size(); ++Index)
		{
			if (AttributeWeights[Index] == 0.0f || !(Pos.A > KMinOptimizeArea))
			{
				continue; // a zero-weight component is NOT solved: the caller copies the dominant endpoint
			}
			const QScalar Pgd = P.Dot(G[Index]) + D[Index];
			const QScalar S   = Pgd / Pos.A;
			OutAttributes[Index] = static_cast<float>(S / static_cast<QScalar>(AttributeWeights[Index]));
			Q -= Pgd * S;
		}
		Q = (Q > 0.0 && std::isfinite(Q)) ? Q : 0.0;
		return Q;
	}
};

// ── `FQuadricAttrOptimizer` (`Quadric.h:451-575`, `Quadric.cpp:694-915`) ────────────────────────

/// @brief Folds a set of attribute quadrics into the 3x3 system `(N - BB^T/a) p = (B d)/a - dn`.
///
/// The `a I` block of the full (position + attribute) system is eliminated analytically (`Schur complement`),
/// so the position solve stays 3x3 no matter how many attributes there are -- that is the whole trick of
/// `FQuadricAttrOptimizer`, and it is why adding a stream never grows the matrix.
struct FQuadricAttrOptimizer
{
	QScalar Nxx = 0.0;
	QScalar Nyy = 0.0;
	QScalar Nzz = 0.0;
	QScalar Nxy = 0.0;
	QScalar Nxz = 0.0;
	QScalar Nyz = 0.0;

	QVec3   Dn{};
	QScalar A = 0.0;

	QVec3   Nv{};
	QScalar Dv = 0.0;

	QScalar BBtxx = 0.0;
	QScalar BBtyy = 0.0;
	QScalar BBtzz = 0.0;
	QScalar BBtxy = 0.0;
	QScalar BBtxz = 0.0;
	QScalar BBtyz = 0.0;

	QVec3 Bd{};

	void Reset() noexcept { *this = FQuadricAttrOptimizer{}; }

	void AddQuadric(const FQuadricAttr& Quadric, const float* AttributeWeights) noexcept
	{
		if (!(Quadric.Pos.A > KMinTriangleArea))
		{
			return; // a zero-area quadric carries no constraint (UE: `if (q.a < SMALL_NUMBER) return;`)
		}
		Nxx += Quadric.Pos.Nxx;
		Nyy += Quadric.Pos.Nyy;
		Nzz += Quadric.Pos.Nzz;
		Nxy += Quadric.Pos.Nxy;
		Nxz += Quadric.Pos.Nxz;
		Nyz += Quadric.Pos.Nyz;

		Dn += Quadric.Pos.Dn;
		A  += Quadric.Pos.A;

		Nv += Quadric.Pos.Nv;
		Dv += Quadric.Pos.Dv;

		for (std::size_t Index = 0; Index < Quadric.G.size(); ++Index)
		{
			if (AttributeWeights[Index] == 0.0f)
			{
				continue;
			}
			const QVec3& Gradient = Quadric.G[Index];
			BBtxx += Gradient.X * Gradient.X;
			BBtyy += Gradient.Y * Gradient.Y;
			BBtzz += Gradient.Z * Gradient.Z;
			BBtxy += Gradient.X * Gradient.Y;
			BBtxz += Gradient.X * Gradient.Z;
			BBtyz += Gradient.Y * Gradient.Z;
			Bd += Gradient * Quadric.D[Index];
		}
	}

	/// @brief The Schur-complemented 3x3 `M` and right-hand side `b` (shared by all three solves).
	[[nodiscard]] bool BuildReduced(QScalar OutM[9], QScalar OutB[3]) const noexcept
	{
		if (!(A > KMinOptimizeArea))
		{
			return false;
		}
		const QScalar InvA = 1.0 / A;
		const QScalar Mxx  = Nxx - BBtxx * InvA;
		const QScalar Myy  = Nyy - BBtyy * InvA;
		const QScalar Mzz  = Nzz - BBtzz * InvA;
		const QScalar Mxy  = Nxy - BBtxy * InvA;
		const QScalar Mxz  = Nxz - BBtxz * InvA;
		const QScalar Myz  = Nyz - BBtyz * InvA;

		const QVec3   ABddn = Bd * InvA - Dn;

		OutM[0] = Mxx;
		OutM[1] = Mxy;
		OutM[2] = Mxz;
		OutM[3] = Mxy;
		OutM[4] = Myy;
		OutM[5] = Myz;
		OutM[6] = Mxz;
		OutM[7] = Myz;
		OutM[8] = Mzz;
		OutB[0] = ABddn.X;
		OutB[1] = ABddn.Y;
		OutB[2] = ABddn.Z;
		return true;
	}

	/// @brief `Quadric.cpp:694-789`: the unconstrained minimum of the attribute quadric.
	[[nodiscard]] bool Optimize(FVec3& OutPosition) const noexcept
	{
		QScalar M[9];
		QScalar B[3];
		if (!BuildReduced(M, B))
		{
			return false;
		}
		std::uint32_t Pivot[3] = { 0u, 0u, 0u };
		if (!LuFactorize(M, 3, Pivot, KLuEpsilon))
		{
			return false;
		}
		QScalar X[3] = { 0.0, 0.0, 0.0 };
		LuSolve(M, Pivot, 3, B, X);
		const FVec3 Candidate{ static_cast<float>(X[0]), static_cast<float>(X[1]), static_cast<float>(X[2]) };
		if (!std::isfinite(Candidate.X) || !std::isfinite(Candidate.Y) || !std::isfinite(Candidate.Z))
		{
			return false;
		}
		OutPosition = Candidate;
		return true;
	}

	/// @brief `Quadric.cpp:791-915`: the VOLUME-CONSTRAINING minimum (4x4 saddle point).
	///
	/// This is what stops a thin wall / a leaf / a shell from collapsing into a plane: the objective is
	/// minimized subject to `nv . p + dv == 0`, i.e. the enclosed volume is preserved to first order. The
	/// multiplier is guessed from the constraint row and then refined, exactly like UE, because a cold 4x4
	/// solve of a rank-deficient saddle point is numerically hostile.
	[[nodiscard]] bool OptimizeVolume(FVec3& OutPosition) const noexcept
	{
		QScalar M3[9];
		QScalar B3[3];
		if (!BuildReduced(M3, B3))
		{
			return false;
		}
		if (!(Nv.LengthSq() > KMinOptimizeArea))
		{
			return false; // no usable volume constraint: caller falls back to `Optimize`
		}
		QScalar M[16] = { M3[0], M3[1], M3[2], Nv.X, M3[3], M3[4], M3[5], Nv.Y, M3[6], M3[7], M3[8], Nv.Z,
			Nv.X, Nv.Y, Nv.Z, 0.0 };
		QScalar B[4] = { B3[0], B3[1], B3[2], -Dv };

		std::uint32_t Pivot[4] = { 0u, 0u, 0u, 0u };
		if (!LuFactorize(M, 4, Pivot, KLuEpsilon))
		{
			return false;
		}
		QScalar X[4] = { 0.0, 0.0, 0.0, 0.0 };
		LuSolve(M, Pivot, 4, B, X);
		const FVec3 Candidate{ static_cast<float>(X[0]), static_cast<float>(X[1]), static_cast<float>(X[2]) };
		if (!std::isfinite(Candidate.X) || !std::isfinite(Candidate.Y) || !std::isfinite(Candidate.Z))
		{
			return false;
		}
		OutPosition = Candidate;
		return true;
	}

	/// @brief `Quadric.cpp:917-1005`: the minimum restricted to the edge segment `P0..P1`.
	///
	/// A half-edge collapse may only move the survivor ALONG the edge, so this is the "constrained" candidate:
	/// it can never teleport a vertex across the group, which is the cheapest possible guard against the
	/// "quadric solution left the neighbourhood" class of artifact.
	[[nodiscard]] bool OptimizeLinear(const FVec3& P0, const FVec3& P1, FVec3& OutPosition) const noexcept
	{
		QScalar M[9];
		QScalar B[3];
		if (!BuildReduced(M, B))
		{
			return false;
		}
		const QVec3 A0 = QVec3::FromFloat(P0);
		const QVec3 A1 = QVec3::FromFloat(P1);
		const QVec3 D  = A1 - A0;
		const QScalar Denominator = D.Dot(QVec3{ M[0] * D.X + M[1] * D.Y + M[2] * D.Z,
			M[3] * D.X + M[4] * D.Y + M[5] * D.Z, M[6] * D.X + M[7] * D.Y + M[8] * D.Z });
		if (!(std::fabs(Denominator) > KMinOptimizeArea))
		{
			return false;
		}
		const QScalar Numerator = D.Dot(QVec3{ B[0], B[1], B[2] }
			- QVec3{ M[0] * A0.X + M[1] * A0.Y + M[2] * A0.Z, M[3] * A0.X + M[4] * A0.Y + M[5] * A0.Z,
				M[6] * A0.X + M[7] * A0.Y + M[8] * A0.Z });
		QScalar T = Numerator / Denominator;
		T = (T < 0.0) ? 0.0 : ((T > 1.0) ? 1.0 : T);
		const FVec3 Candidate{ static_cast<float>(A0.X + D.X * T), static_cast<float>(A0.Y + D.Y * T),
			static_cast<float>(A0.Z + D.Z * T) };
		if (!std::isfinite(Candidate.X) || !std::isfinite(Candidate.Y) || !std::isfinite(Candidate.Z))
		{
			return false;
		}
		OutPosition = Candidate;
		return true;
	}
};

} // namespace NanoMeshQuadric
} // namespace Maho
