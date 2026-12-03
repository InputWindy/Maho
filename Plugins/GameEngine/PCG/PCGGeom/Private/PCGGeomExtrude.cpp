/// @file
/// @brief The polygon half of `IPCGGeomService`: `MakeExtrudedPolygon`.
///
/// The triangulator is written from scratch here -- there is no earcut / libtess / CGAL include behind
/// this file -- and it is deliberately the classic two-stage algorithm:
///
///   1. **Hole elimination by bridging.** Every hole is spliced into the outer loop with a zero-width
///      bridge (the standard earcut construction: take the hole's rightmost vertex `M`, shoot a ray
///      along `+X`, hit the closest outer edge, take the endpoint of that edge with the larger `X`, and
///      -- because that endpoint may not actually see `M` -- retarget the bridge onto the reflex vertex
///      of minimal ray angle inside the `(M, hit, endpoint)` triangle). The result is ONE weakly simple
///      polygon: the outer loop plus a degenerate "slit" per hole.
///   2. **Ear clipping.** Repeatedly cut a convex corner whose triangle contains no other reflex vertex.
///      A full revolution without finding one is a hard stop (the remainder is emitted as a fan), so a
///      hostile or self-intersecting contour can never hang the builder.
///
/// Because the bridge is a zero-area slit, the hole interiors are never covered by a triangle -- which
/// is exactly the property the sandbox asserts numerically (it point-tests the hole centres against
/// every emitted cap triangle).
///
/// The bevel is a real chamfer, not a scaled copy: every loop is offset toward the MATERIAL by
/// `BevelSize` (the left-hand side of a CCW outer loop and of a CW hole loop is the same material side),
/// the caps use the inset loops, and three bands close the rim (inset -> outer, straight wall,
/// outer -> inset).
#include "PCGGeomInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace Maho::PCGGeom
{

namespace
{

using Maho::PCGGeom::Detail::AppendQuad;
using Maho::PCGGeom::Detail::AppendTriangle;
using Maho::PCGGeom::Detail::AppendVertex;
using Maho::PCGGeom::Detail::FinalizeMesh;
using Maho::PCGGeom::Detail::SafeUnit;

/// @brief The 2D cross product (the `Z` of the 3D cross, i.e. the signed area of the parallelogram).
[[nodiscard]] float Cross2(const FVec2& A, const FVec2& B) noexcept
{
	return A.X * B.Y - A.Y * B.X;
}

/// @brief Twice the signed area of a closed loop (`> 0` for a counter-clockwise loop).
[[nodiscard]] float SignedArea(const std::vector<FVec2>& Loop) noexcept
{
	float Sum = 0.0f;
	const std::size_t Count = Loop.size();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec2& Current = Loop[Index];
		const FVec2& Next = Loop[(Index + 1u) % Count];
		Sum += (Current.X * Next.Y) - (Next.X * Current.Y);
	}
	return Sum * 0.5f;
}

/// @brief Drops consecutive (and wrapping) duplicate points, so a loop is a set of distinct corners.
[[nodiscard]] std::vector<FVec2> CleanLoop(const std::vector<FVec2>& Loop)
{
	constexpr float KDuplicateEpsilon = 1.0e-6f;
	std::vector<FVec2> Result;
	Result.reserve(Loop.size());
	for (const FVec2& Point : Loop)
	{
		if (!std::isfinite(Point.X) || !std::isfinite(Point.Y))
		{
			continue;
		}
		if (!Result.empty() && (Result.back() - Point).LengthSq() <= KDuplicateEpsilon * KDuplicateEpsilon)
		{
			continue;
		}
		Result.push_back(Point);
	}
	while (Result.size() >= 2u
		&& (Result.front() - Result.back()).LengthSq() <= KDuplicateEpsilon * KDuplicateEpsilon)
	{
		Result.pop_back();
	}
	return Result;
}

/// @brief `true` when `Point` lies inside (or exactly on) the triangle `(A, B, C)`.
[[nodiscard]] bool PointInTriangle(const FVec2& Point, const FVec2& A, const FVec2& B,
	const FVec2& C) noexcept
{
	const float D1 = Cross2(B - A, Point - A);
	const float D2 = Cross2(C - B, Point - B);
	const float D3 = Cross2(A - C, Point - C);
	const bool bHasNegative = (D1 < 0.0f) || (D2 < 0.0f) || (D3 < 0.0f);
	const bool bHasPositive = (D1 > 0.0f) || (D2 > 0.0f) || (D3 > 0.0f);
	return !(bHasNegative && bHasPositive);
}

/// @brief Offsets a loop toward its LEFT side by `Delta` (a miter join, clamped against spikes).
///
/// For a CCW outer loop the left side is the interior; for a CW hole loop the left side is *also* the
/// material, which is exactly why one rule bevels both kinds of loop correctly.
[[nodiscard]] std::vector<FVec2> OffsetLoopLeft(const std::vector<FVec2>& Loop, float Delta)
{
	const std::size_t Count = Loop.size();
	std::vector<FVec2> Result(Count);
	if (Count < 3u)
	{
		return Result;
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec2& Previous = Loop[(Index + Count - 1u) % Count];
		const FVec2& Current = Loop[Index];
		const FVec2& Next = Loop[(Index + 1u) % Count];

		const FVec2 DirectionIn = (Current - Previous).Normalized();
		const FVec2 DirectionOut = (Next - Current).Normalized();
		const FVec2 NormalIn{ -DirectionIn.Y, DirectionIn.X };
		const FVec2 NormalOut{ -DirectionOut.Y, DirectionOut.X };

		FVec2 Miter = NormalIn + NormalOut;
		const float MiterLengthSq = Miter.LengthSq();
		if (!(MiterLengthSq > 1.0e-12f))
		{
			Result[Index] = Current + NormalOut * Delta;
			continue;
		}
		Miter = Miter / std::sqrt(MiterLengthSq);

		// `1 / cos(half angle)` keeps the two offset edges meeting exactly; a very sharp corner would
		// shoot the miter point to infinity, so its length is clamped to five times the offset.
		const float Cosine = Miter.Dot(NormalOut);
		const float Scale = (Cosine > 0.2f) ? (Delta / Cosine) : (Delta * 5.0f);
		Result[Index] = Current + Miter * Scale;
	}
	return Result;
}

/// @brief `true` when an inset loop is still a usable, non-degenerate loop of the same orientation.
[[nodiscard]] bool IsUsableInset(const std::vector<FVec2>& Original, const std::vector<FVec2>& Inset,
	float ExpectedSign) noexcept
{
	if (Inset.size() != Original.size())
	{
		return false;
	}
	const float Area = SignedArea(Inset);
	if (!std::isfinite(Area) || (Area * ExpectedSign) <= 1.0e-7f)
	{
		return false;
	}
	return true;
}

/// @brief The result of the hole-bridging + ear-clipping pipeline.
struct FPolygonMesh
{
	/// @brief The outer loop followed by every hole, all in one array (the bridge reuses these points).
	std::vector<FVec2> Points;

	/// @brief Counter-clockwise triangles indexing `Points`.
	std::vector<std::uint32_t> Indices;
};

/// @brief Splices every hole into the outer loop, then ear-clips the resulting weakly simple polygon.
[[nodiscard]] FPolygonMesh TriangulateWithHoles(const std::vector<FVec2>& Outer,
	const std::vector<std::vector<FVec2>>& Holes)
{
	FPolygonMesh Result;
	Result.Points.reserve(Outer.size() + Holes.size());
	for (const FVec2& Point : Outer)
	{
		Result.Points.push_back(Point);
	}

	// The working ring is a list of INDICES into `Result.Points`, in polygon order.
	std::vector<std::uint32_t> Ring(Outer.size());
	for (std::size_t Index = 0; Index < Outer.size(); ++Index)
	{
		Ring[Index] = static_cast<std::uint32_t>(Index);
	}

	for (const std::vector<FVec2>& Hole : Holes)
	{
		if (Hole.size() < 3u || Ring.size() < 3u)
		{
			continue;
		}
		const std::uint32_t HoleStart = static_cast<std::uint32_t>(Result.Points.size());
		for (const FVec2& Point : Hole)
		{
			Result.Points.push_back(Point);
		}
		const auto HoleCount = static_cast<std::uint32_t>(Hole.size());

		// (a) the hole's rightmost vertex is the one a `+X` ray from the hole can never miss.
		std::uint32_t RightmostOffset = 0;
		for (std::uint32_t Offset = 1; Offset < HoleCount; ++Offset)
		{
			const FVec2& Candidate = Result.Points[HoleStart + Offset];
			const FVec2& Best = Result.Points[HoleStart + RightmostOffset];
			if ((Candidate.X > Best.X) || ((Candidate.X == Best.X) && (Candidate.Y > Best.Y)))
			{
				RightmostOffset = Offset;
			}
		}
		const std::uint32_t HoleVertex = HoleStart + RightmostOffset;
		const FVec2 HolePoint = Result.Points[HoleVertex];

		// (b) cast the `+X` ray and keep the closest outer edge it crosses.
		bool bHitFound = false;
		float ClosestX = 0.0f;
		std::size_t HitEdge = 0;
		for (std::size_t Edge = 0; Edge < Ring.size(); ++Edge)
		{
			const FVec2& A = Result.Points[Ring[Edge]];
			const FVec2& B = Result.Points[Ring[(Edge + 1u) % Ring.size()]];
			if ((A.Y > HolePoint.Y) == (B.Y > HolePoint.Y))
			{
				continue; // this edge does not straddle the ray's height
			}
			const float Fraction = (HolePoint.Y - A.Y) / (B.Y - A.Y);
			const float CrossX = A.X + Fraction * (B.X - A.X);
			if (!(CrossX >= HolePoint.X) || !std::isfinite(CrossX))
			{
				continue; // behind the ray origin, or numerically unusable
			}
			if (!bHitFound || CrossX < ClosestX)
			{
				bHitFound = true;
				ClosestX = CrossX;
				HitEdge = Edge;
			}
		}
		if (!bHitFound)
		{
			continue; // an unbridgeable (e.g. fully outside) hole is skipped instead of corrupting the ring
		}

		// (c) the bridge partner is the hit edge's endpoint with the larger `X` (earcut's rule).
		const std::uint32_t EndA = Ring[HitEdge];
		const std::uint32_t EndB = Ring[(HitEdge + 1u) % Ring.size()];
		std::uint32_t BridgeVertex = (Result.Points[EndA].X > Result.Points[EndB].X) ? EndA : EndB;

		// (d) that endpoint may not SEE the hole; retarget onto the reflex vertex of minimal ray angle.
		const FVec2 HitPoint{ ClosestX, HolePoint.Y };
		const FVec2 BridgePoint = Result.Points[BridgeVertex];
		float BestTangent = std::numeric_limits<float>::max();
		std::uint32_t ImprovedBridge = BridgeVertex;
		for (const std::uint32_t Candidate : Ring)
		{
			if (Candidate == EndA || Candidate == EndB)
			{
				continue;
			}
			const FVec2& Point = Result.Points[Candidate];
			if (!PointInTriangle(Point, HolePoint, HitPoint, BridgePoint))
			{
				continue;
			}
			const float DeltaX = Point.X - HolePoint.X;
			if (!(DeltaX > 0.0f))
			{
				continue;
			}
			const float Tangent = std::fabs(Point.Y - HolePoint.Y) / DeltaX;
			if (Tangent < BestTangent)
			{
				BestTangent = Tangent;
				ImprovedBridge = Candidate;
			}
		}
		BridgeVertex = ImprovedBridge;

		// (e) splice: outer up to the bridge, the whole hole loop, the bridge again, the rest.
		std::size_t BridgePosition = 0;
		for (std::size_t Position = 0; Position < Ring.size(); ++Position)
		{
			if (Ring[Position] == BridgeVertex)
			{
				BridgePosition = Position;
				break;
			}
		}

		std::vector<std::uint32_t> Spliced;
		Spliced.reserve(Ring.size() + Hole.size() + 2u);
		Spliced.insert(Spliced.end(), Ring.begin(),
			Ring.begin() + static_cast<std::ptrdiff_t>(BridgePosition) + 1);
		for (std::uint32_t Step = 0; Step <= HoleCount; ++Step)
		{
			Spliced.push_back(HoleStart + ((RightmostOffset + Step) % HoleCount));
		}
		Spliced.push_back(BridgeVertex);
		Spliced.insert(Spliced.end(), Ring.begin() + static_cast<std::ptrdiff_t>(BridgePosition) + 1,
			Ring.end());
		Ring = std::move(Spliced);
	}

	if (Ring.size() < 3u)
	{
		return Result;
	}

	// ── ear clipping over the (weakly simple) bridged ring ────────────────────────────────────
	const std::size_t RingSize = Ring.size();
	std::vector<std::uint32_t> Previous(RingSize);
	std::vector<std::uint32_t> Next(RingSize);
	for (std::size_t Index = 0; Index < RingSize; ++Index)
	{
		Previous[Index] = static_cast<std::uint32_t>((Index + RingSize - 1u) % RingSize);
		Next[Index] = static_cast<std::uint32_t>((Index + 1u) % RingSize);
	}

	const auto IsReflex = [&Result, &Ring, &Previous, &Next](std::size_t Index) noexcept
	{
		const FVec2& Current = Result.Points[Ring[Index]];
		const FVec2& Prev = Result.Points[Ring[Previous[Index]]];
		const FVec2& NextPoint = Result.Points[Ring[Next[Index]]];
		return Cross2(Current - Prev, NextPoint - Current) < 0.0f;
	};

	std::size_t Ear = 0;
	std::size_t Remaining = RingSize;
	std::size_t Failures = 0;
	Result.Indices.reserve((RingSize - 2u) * 3u);

	while (Remaining > 3u && Failures <= RingSize)
	{
		const std::size_t PrevIndex = Previous[Ear];
		const std::size_t NextIndex = Next[Ear];
		const std::uint32_t I0 = Ring[PrevIndex];
		const std::uint32_t I1 = Ring[Ear];
		const std::uint32_t I2 = Ring[NextIndex];
		const FVec2& A = Result.Points[I0];
		const FVec2& B = Result.Points[I1];
		const FVec2& C = Result.Points[I2];

		bool bIsEar = Cross2(B - A, C - B) > 0.0f; // convex in a CCW ring
		if (bIsEar)
		{
			// Any remaining REFLEX vertex inside would make this cut overlap the polygon.
			std::size_t Walk = Next[NextIndex];
			while (Walk != PrevIndex && bIsEar)
			{
				if (IsReflex(Walk))
				{
					const FVec2& Point = Result.Points[Ring[Walk]];
					const bool bSharesPosition = (Point - A).LengthSq() <= 1.0e-12f
						|| (Point - B).LengthSq() <= 1.0e-12f || (Point - C).LengthSq() <= 1.0e-12f;
					if (!bSharesPosition && PointInTriangle(Point, A, B, C))
					{
						bIsEar = false;
					}
				}
				Walk = Next[Walk];
			}
		}

		if (bIsEar)
		{
			Result.Indices.push_back(I0);
			Result.Indices.push_back(I1);
			Result.Indices.push_back(I2);
			Next[PrevIndex] = static_cast<std::uint32_t>(NextIndex);
			Previous[NextIndex] = static_cast<std::uint32_t>(PrevIndex);
			--Remaining;
			Failures = 0;
			Ear = NextIndex;
		}
		else
		{
			Ear = NextIndex;
			++Failures;
		}
	}

	if (Remaining == 3u)
	{
		Result.Indices.push_back(Ring[Previous[Ear]]);
		Result.Indices.push_back(Ring[Ear]);
		Result.Indices.push_back(Ring[Next[Ear]]);
	}
	else if (Remaining > 3u)
	{
		// Defensive: a self-intersecting contour can defeat ear clipping. Emitting a fan keeps the mesh
		// closed-ish and, more importantly, keeps the builder total (no hang, no crash).
		std::size_t Walk = Ear;
		for (std::size_t Step = 0; Step + 2u < Remaining; ++Step)
		{
			Result.Indices.push_back(Ring[Ear]);
			Result.Indices.push_back(Ring[Next[Walk]]);
			Result.Indices.push_back(Ring[Next[Next[Walk]]]);
			Walk = Next[Walk];
		}
	}

	return Result;
}

} // namespace

FPCGMeshData FPCGGeomService::MakeExtrudedPolygon(const FPCGExtrudeDesc& Desc) const
{
	// ── 1) sanitize the loops: outer CCW, every hole CW (so "left" is always the material side).
	std::vector<FVec2> Outer = CleanLoop(Desc.Contour);
	if (Outer.size() < 3u)
	{
		return FPCGMeshData{};
	}
	if (SignedArea(Outer) < 0.0f)
	{
		std::reverse(Outer.begin(), Outer.end());
	}

	std::vector<std::vector<FVec2>> Holes;
	Holes.reserve(Desc.Holes.size());
	for (const std::vector<FVec2>& RawHole : Desc.Holes)
	{
		std::vector<FVec2> Hole = CleanLoop(RawHole);
		if (Hole.size() < 3u)
		{
			continue;
		}
		if (SignedArea(Hole) > 0.0f)
		{
			std::reverse(Hole.begin(), Hole.end());
		}
		Holes.push_back(std::move(Hole));
	}

	const float Depth = std::isfinite(Desc.Depth) ? Desc.Depth : 0.0f;
	if (!(Depth > 1.0e-5f))
	{
		return FPCGMeshData{};
	}

	float BevelSize = std::isfinite(Desc.BevelSize) ? Desc.BevelSize : 0.0f;
	BevelSize = std::clamp(BevelSize, 0.0f, Depth * 0.49f);

	// ── 2) the inset loops the caps and the chamfer share (validated, and dropped as a whole if bad).
	std::vector<FVec2> CapOuter = Outer;
	std::vector<std::vector<FVec2>> CapHoles = Holes;
	if (BevelSize > 1.0e-5f)
	{
		bool bInsetUsable = true;
		const std::vector<FVec2> InsetOuter = OffsetLoopLeft(Outer, BevelSize);
		if (!IsUsableInset(Outer, InsetOuter, 1.0f))
		{
			bInsetUsable = false;
		}
		std::vector<std::vector<FVec2>> InsetHoles;
		InsetHoles.reserve(Holes.size());
		for (const std::vector<FVec2>& Hole : Holes)
		{
			std::vector<FVec2> Inset = OffsetLoopLeft(Hole, BevelSize);
			if (!IsUsableInset(Hole, Inset, -1.0f))
			{
				bInsetUsable = false;
				break;
			}
			InsetHoles.push_back(std::move(Inset));
		}
		if (bInsetUsable)
		{
			CapOuter = InsetOuter;
			CapHoles = std::move(InsetHoles);
		}
		else
		{
			BevelSize = 0.0f; // a shape too thin to inset is extruded unbevelled instead of malformed
		}
	}

	FPCGMeshData Mesh;

	// ── 3) the two caps (flat `-Z` at `z = 0`, flat `+Z` at `z = Depth`).
	const auto EmitCap = [&Mesh, &CapOuter, &CapHoles](float Z, bool bFlip)
	{
		const FPolygonMesh Polygon = TriangulateWithHoles(CapOuter, CapHoles);
		if (Polygon.Indices.empty())
		{
			return;
		}
		const FVec3 Normal{ 0.0f, 0.0f, bFlip ? -1.0f : 1.0f };
		std::vector<std::uint32_t> Emitted;
		Emitted.reserve(Polygon.Points.size());
		for (const FVec2& Point : Polygon.Points)
		{
			Emitted.push_back(AppendVertex(Mesh, FVec3{ Point.X, Point.Y, Z }, Normal, Point));
		}
		for (std::size_t Triangle = 0; (Triangle + 2u) < Polygon.Indices.size(); Triangle += 3u)
		{
			const std::uint32_t I0 = Emitted[Polygon.Indices[Triangle + 0u]];
			const std::uint32_t I1 = Emitted[Polygon.Indices[Triangle + 1u]];
			const std::uint32_t I2 = Emitted[Polygon.Indices[Triangle + 2u]];
			if (bFlip)
			{
				AppendTriangle(Mesh, I0, I2, I1); // the triangulator is CCW, and the back cap faces -Z
			}
			else
			{
				AppendTriangle(Mesh, I0, I1, I2);
			}
		}
	};

	// ── 4) one band of quads between two loops at two heights (the wall and the two chamfers).
	const auto EmitBand = [&Mesh](const std::vector<FVec2>& Lower, float LowerZ,
		const std::vector<FVec2>& Upper, float UpperZ, bool bHardNormals)
	{
		const std::size_t Count = Lower.size();
		if (Count < 3u || Upper.size() != Count)
		{
			return;
		}

		// `(dy, -dx)` is the outward normal of a CCW edge -- and of a CW hole edge, whose outward face
		// points INTO the hole. One formula, both loop kinds.
		std::vector<FVec3> FaceNormals(Count);
		std::vector<float> Arc(Count + 1u, 0.0f);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FVec2& A = Lower[Index];
			const FVec2& B = Lower[(Index + 1u) % Count];
			const FVec3 P0{ A.X, A.Y, LowerZ };
			const FVec3 P1{ B.X, B.Y, LowerZ };
			const FVec3 P3{ A.X, A.Y, UpperZ };
			FaceNormals[Index] = SafeUnit((P1 - P0).Cross(P3 - P0), FVec3{ 0.0f, 0.0f, 1.0f });
			Arc[Index + 1u] = Arc[Index] + (B - A).Length();
		}

		if (bHardNormals)
		{
			for (std::size_t Index = 0; Index < Count; ++Index)
			{
				const std::size_t NextIndex = (Index + 1u) % Count;
				const FVec3& Normal = FaceNormals[Index];
				const FVec2& A = Lower[Index];
				const FVec2& B = Lower[NextIndex];
				const FVec2& C = Upper[NextIndex];
				const FVec2& D = Upper[Index];
				const std::uint32_t I0 = AppendVertex(Mesh, FVec3{ A.X, A.Y, LowerZ }, Normal,
					FVec2{ Arc[Index], LowerZ });
				const std::uint32_t I1 = AppendVertex(Mesh, FVec3{ B.X, B.Y, LowerZ }, Normal,
					FVec2{ Arc[Index + 1u], LowerZ });
				const std::uint32_t I2 = AppendVertex(Mesh, FVec3{ C.X, C.Y, UpperZ }, Normal,
					FVec2{ Arc[Index + 1u], UpperZ });
				const std::uint32_t I3 = AppendVertex(Mesh, FVec3{ D.X, D.Y, UpperZ }, Normal,
					FVec2{ Arc[Index], UpperZ });
				AppendQuad(Mesh, I0, I1, I2, I3);
			}
			return;
		}

		// Smooth: one vertex per loop point, its normal the average of the two adjacent faces.
		std::vector<std::uint32_t> LowerIndices(Count);
		std::vector<std::uint32_t> UpperIndices(Count);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FVec3 Smooth = SafeUnit(FaceNormals[(Index + Count - 1u) % Count] + FaceNormals[Index],
				FVec3{ 0.0f, 0.0f, 1.0f });
			const FVec2& Point = Lower[Index];
			const FVec2& Top = Upper[Index];
			LowerIndices[Index] = AppendVertex(Mesh, FVec3{ Point.X, Point.Y, LowerZ }, Smooth,
				FVec2{ Arc[Index], LowerZ });
			UpperIndices[Index] = AppendVertex(Mesh, FVec3{ Top.X, Top.Y, UpperZ }, Smooth,
				FVec2{ Arc[Index], UpperZ });
		}
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const std::size_t NextIndex = (Index + 1u) % Count;
			AppendQuad(Mesh, LowerIndices[Index], LowerIndices[NextIndex], UpperIndices[NextIndex],
				UpperIndices[Index]);
		}
	};

	const bool bHardNormals = Desc.bHardEdgeNormals;
	const float StraightTop = Depth - BevelSize;

	// Loop list: the outer boundary first, then every hole (cw), each with the same point count.
	std::vector<const std::vector<FVec2>*> Loops;
	std::vector<const std::vector<FVec2>*> CapLoops;
	Loops.push_back(&Outer);
	CapLoops.push_back(&CapOuter);
	for (const std::vector<FVec2>& Hole : Holes)
	{
		Loops.push_back(&Hole);
	}
	for (const std::vector<FVec2>& Hole : CapHoles)
	{
		CapLoops.push_back(&Hole);
	}

	if (Desc.bCapEnds)
	{
		EmitCap(0.0f, true);
		EmitCap(Depth, false);
	}

	for (std::size_t LoopIndex = 0; LoopIndex < Loops.size(); ++LoopIndex)
	{
		const std::vector<FVec2>& Loop = *Loops[LoopIndex];
		const std::vector<FVec2>& CapLoop = *CapLoops[LoopIndex];
		if (BevelSize > 1.0e-5f)
		{
			EmitBand(CapLoop, 0.0f, Loop, BevelSize, bHardNormals);      // bottom chamfer
			EmitBand(Loop, BevelSize, Loop, StraightTop, bHardNormals);   // straight wall
			EmitBand(Loop, StraightTop, CapLoop, Depth, bHardNormals);    // top chamfer
		}
		else
		{
			EmitBand(Loop, 0.0f, Loop, Depth, bHardNormals);              // straight wall only
		}
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

} // namespace Maho::PCGGeom