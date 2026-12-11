/// @file
/// @brief Implementation of `PhysicsNarrowPhase.h`: the support functions, the scalar GJK, the EPA
///        expansion, the clipping-based multi-point manifold and the closed-form mass properties.
///
/// Reading guide (the order below is the order the plan's acceptance criteria exercise):
///   1. construction and support mapping -- `MakeConvexShape` is the only validating door in;
///   2. GJK -- one loop, a brute-force closest-feature reduction (15 candidates at most) instead of the
///      usual hand-unrolled Voronoi cascades: the case analysis is where GJK implementations silently
///      lose the "no progress" exit, and a 4-point simplex is cheap enough that clarity wins;
///   3. EPA -- expanding polytope with a horizon rebuild and the Chaos degeneracy / convergence rules;
///   4. the manifold builder -- reference face vs incident face, Sutherland-Hodgman clipping, at most
///      four points, one shared normal;
///   5. mass properties -- the four closed forms.
#include "PhysicsNarrowPhase.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Maho::PhysicsNarrowPhase
{

namespace
{

/// @brief Absolute tolerance for "the same point" while deduplicating a support face (metres, squared).
inline constexpr float KPointMergeToleranceSq = 1.0e-10f;

/// @brief Absolute slop for "this clipped vertex is in contact" (metres).
inline constexpr float KManifoldContactSlop = 1.0e-3f;

/// @brief Absolute tolerance of the tetrahedron containment test (signed volume, m^3).
inline constexpr float KTetraContainmentEpsilon = 1.0e-7f;

/// @brief One vertex of the configuration-space obstacle (`W = A - B`) plus its two parents.
struct FSimplexVertex
{
	FVec3 A{};
	FVec3 B{};
	FVec3 W{};
};

/// @brief The closest feature of one simplex to the origin, as a reduced vertex set + barycentrics.
struct FClosestFeature
{
	FSimplexVertex Vertices[4]{};
	float          Bary[4]{};
	std::uint32_t  Count           = 0;
	FVec3          Closest{};
	float          DistanceSq      = 0.0f;
	bool           bContainsOrigin = false;
};

/// @brief The inverse (conjugate) of a unit quaternion: the local-space direction of a world direction.
[[nodiscard]] FVec3 InverseRotate(const FQuat& Rotation, const FVec3& Value) noexcept
{
	const FVec3 Axis = FVec3{ -Rotation.X, -Rotation.Y, -Rotation.Z };
	const FVec3 T    = Axis.Cross(Value) * 2.0f;
	return Value + (T * Rotation.W) + Axis.Cross(T);
}

[[nodiscard]] float Squared(const FVec3& Value) noexcept
{
	return Value.LengthSq();
}

/// @brief The closest point on the segment `A`..`B` to the ORIGIN, with its parameter.
void ClosestSegmentToOrigin(const FVec3& A, const FVec3& B, float& OutT, float& OutDistanceSq) noexcept
{
	const FVec3 AB       = B - A;
	const float LengthSq = AB.LengthSq();
	float       T        = 0.0f;
	if (LengthSq > KDegenerateSquaredLength)
	{
		T = -A.Dot(AB) / LengthSq;
	}
	T = std::clamp(T, 0.0f, 1.0f);
	OutT          = T;
	OutDistanceSq = Squared(A + (AB * T));
}

/// @brief Ericson (RTCD 5.1.5) closest point on a triangle to the ORIGIN, with barycentrics.
void ClosestTriangleToOrigin(const FVec3& A, const FVec3& B, const FVec3& C, FVec3& OutClosest,
	float& OutBaryA, float& OutBaryB, float& OutBaryC) noexcept
{
	const FVec3 AB = B - A;
	const FVec3 AC = C - A;
	const FVec3 AP = -A;

	const float D1 = AB.Dot(AP);
	const float D2 = AC.Dot(AP);
	if (D1 <= 0.0f && D2 <= 0.0f)
	{
		OutClosest = A;
		OutBaryA   = 1.0f;
		OutBaryB   = 0.0f;
		OutBaryC   = 0.0f;
		return;
	}

	const FVec3 BP = -B;
	const float D3 = AB.Dot(BP);
	const float D4 = AC.Dot(BP);
	if (D3 >= 0.0f && D4 <= D3)
	{
		OutClosest = B;
		OutBaryA   = 0.0f;
		OutBaryB   = 1.0f;
		OutBaryC   = 0.0f;
		return;
	}

	const float VC = (D1 * D4) - (D3 * D2);
	if (VC <= 0.0f && D1 >= 0.0f && D3 <= 0.0f)
	{
		const float V = D1 / (D1 - D3);
		OutClosest    = A + (AB * V);
		OutBaryA      = 1.0f - V;
		OutBaryB      = V;
		OutBaryC      = 0.0f;
		return;
	}

	const FVec3 CP = -C;
	const float D5 = AB.Dot(CP);
	const float D6 = AC.Dot(CP);
	if (D6 >= 0.0f && D5 <= D6)
	{
		OutClosest = C;
		OutBaryA   = 0.0f;
		OutBaryB   = 0.0f;
		OutBaryC   = 1.0f;
		return;
	}

	const float VB = (D5 * D2) - (D1 * D6);
	if (VB <= 0.0f && D2 >= 0.0f && D6 <= 0.0f)
	{
		const float W = D2 / (D2 - D6);
		OutClosest    = A + (AC * W);
		OutBaryA      = 1.0f - W;
		OutBaryB      = 0.0f;
		OutBaryC      = W;
		return;
	}

	const float VA = (D3 * D6) - (D5 * D4);
	if (VA <= 0.0f && (D4 - D3) >= 0.0f && (D5 - D6) >= 0.0f)
	{
		const float W = (D4 - D3) / ((D4 - D3) + (D5 - D6));
		OutClosest    = B + ((C - B) * W);
		OutBaryA      = 0.0f;
		OutBaryB      = 1.0f - W;
		OutBaryC      = W;
		return;
	}

	const float Denominator = VA + VB + VC;
	if (!(std::fabs(Denominator) > KDegenerateSquaredLength))
	{
		// A collinear triangle: the centroid is the only defensible answer, and it keeps the caller's
		// simplex valid (all three weights positive) instead of silently dropping the face.
		OutClosest = (A + B + C) / 3.0f;
		OutBaryA   = 1.0f / 3.0f;
		OutBaryB   = 1.0f / 3.0f;
		OutBaryC   = 1.0f / 3.0f;
		return;
	}

	const float V = VB / Denominator;
	const float W = VC / Denominator;
	OutClosest    = A + (AB * V) + (AC * W);
	OutBaryA      = 1.0f - V - W;
	OutBaryB      = V;
	OutBaryC      = W;
}

/// @brief Whether the origin lies inside the tetrahedron `V0 V1 V2 V3` (four signed-volume tests).
[[nodiscard]] bool TetraContainsOrigin(const FVec3& V0, const FVec3& V1, const FVec3& V2,
	const FVec3& V3) noexcept
{
	const FVec3  Vertices[4]{ V0, V1, V2, V3 };
	const int    Faces[4][3]{ { 0, 1, 2 }, { 0, 1, 3 }, { 0, 2, 3 }, { 1, 2, 3 } };
	const int    Opposite[4]{ 3, 2, 1, 0 };

	for (int FaceIndex = 0; FaceIndex < 4; ++FaceIndex)
	{
		const FVec3& P0     = Vertices[Faces[FaceIndex][0]];
		const FVec3& P1     = Vertices[Faces[FaceIndex][1]];
		const FVec3& P2     = Vertices[Faces[FaceIndex][2]];
		FVec3        Normal = (P1 - P0).Cross(P2 - P0);
		if (Normal.LengthSq() <= KDegenerateSquaredLength)
		{
			return false; // a zero-area face cannot enclose anything
		}
		if (Normal.Dot(Vertices[Opposite[FaceIndex]] - P0) > 0.0f)
		{
			Normal = -Normal; // orient the plane away from the opposite vertex
		}
		if (Normal.Dot(-P0) > KTetraContainmentEpsilon)
		{
			return false; // the origin is on the outer side of this face
		}
	}
	return true;
}

/// @brief The closest point of the simplex's own convex hull to the origin, as a reduced feature.
[[nodiscard]] FClosestFeature FindClosestFeature(const FSimplexVertex* Vertices,
	std::uint32_t Count) noexcept
{
	FClosestFeature Result;
	Result.DistanceSq = std::numeric_limits<float>::infinity();

	// 1. the vertices themselves.
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const float DistanceSq = Squared(Vertices[Index].W);
		if (DistanceSq < Result.DistanceSq)
		{
			Result.DistanceSq  = DistanceSq;
			Result.Count       = 1;
			Result.Vertices[0] = Vertices[Index];
			Result.Bary[0]     = 1.0f;
			Result.Closest     = Vertices[Index].W;
		}
	}

	// 2. the edges (endpoints are already covered; an interior hit is what changes the answer).
	for (std::uint32_t First = 0; First < Count; ++First)
	{
		for (std::uint32_t Second = First + 1; Second < Count; ++Second)
		{
			float T          = 0.0f;
			float DistanceSq = 0.0f;
			ClosestSegmentToOrigin(Vertices[First].W, Vertices[Second].W, T, DistanceSq);
			if (DistanceSq < Result.DistanceSq)
			{
				Result.DistanceSq  = DistanceSq;
				Result.Count       = 2;
				Result.Vertices[0] = Vertices[First];
				Result.Vertices[1] = Vertices[Second];
				Result.Bary[0]     = 1.0f - T;
				Result.Bary[1]     = T;
				Result.Closest     = (Vertices[First].W * (1.0f - T)) + (Vertices[Second].W * T);
			}
		}
	}

	// 3. the triangles.
	for (std::uint32_t First = 0; First < Count; ++First)
	{
		for (std::uint32_t Second = First + 1; Second < Count; ++Second)
		{
			for (std::uint32_t Third = Second + 1; Third < Count; ++Third)
			{
				FVec3 Closest;
				float BaryA    = 0.0f;
				float BaryB    = 0.0f;
				float BaryC    = 0.0f;
				ClosestTriangleToOrigin(Vertices[First].W, Vertices[Second].W, Vertices[Third].W,
					Closest, BaryA, BaryB, BaryC);
				const float DistanceSq = Squared(Closest);
				if (DistanceSq < Result.DistanceSq)
				{
					Result.DistanceSq  = DistanceSq;
					Result.Count       = 3;
					Result.Vertices[0] = Vertices[First];
					Result.Vertices[1] = Vertices[Second];
					Result.Vertices[2] = Vertices[Third];
					Result.Bary[0]     = BaryA;
					Result.Bary[1]     = BaryB;
					Result.Bary[2]     = BaryC;
					Result.Closest     = Closest;
				}
			}
		}
	}

	// 4. the tetrahedron: full containment is the ONLY case where the origin is inside the CSO.
	if (Count == 4
		&& TetraContainsOrigin(Vertices[0].W, Vertices[1].W, Vertices[2].W, Vertices[3].W))
	{
		Result.bContainsOrigin = true;
		Result.DistanceSq      = 0.0f;
		Result.Count           = 4;
		for (std::uint32_t Index = 0; Index < 4; ++Index)
		{
			Result.Vertices[Index] = Vertices[Index];
			Result.Bary[Index]     = 0.25f;
		}
		Result.Closest = FVec3{};
		return Result;
	}

	// 5. drop the vertices whose barycentric weight vanished: keeping the simplex MINIMAL is what makes
	//    the next iteration's added vertex legal (four points maximum, always).
	if (Result.Count > 1)
	{
		FSimplexVertex Kept[4];
		float          KeptBary[4];
		std::uint32_t  KeptCount = 0;
		for (std::uint32_t Index = 0; Index < Result.Count; ++Index)
		{
			if (Result.Bary[Index] > 1.0e-6f)
			{
				Kept[KeptCount]     = Result.Vertices[Index];
				KeptBary[KeptCount] = Result.Bary[Index];
				++KeptCount;
			}
		}
		if (KeptCount > 0)
		{
			Result.Count = KeptCount;
			for (std::uint32_t Index = 0; Index < KeptCount; ++Index)
			{
				Result.Vertices[Index] = Kept[Index];
				Result.Bary[Index]     = KeptBary[Index];
			}
		}
	}

	return Result;
}

/// @brief One EPA polytope vertex: the CSO point plus the two shape points that produced it.
struct FEpaVertex
{
	FVec3 W{};
	FVec3 A{};
	FVec3 B{};
};

/// @brief One EPA polytope face, oriented so its normal points AWAY from the interior.
struct FEpaFace
{
	FVec3        Normal{};
	float        Distance = 0.0f; ///< `dot(Normal, V[0])`, i.e. the plane's distance to the origin.
	std::int32_t Index[3]{ 0, 0, 0 };
	bool         bValid = true;
};

/// @brief Recomputes a face's plane from three polytope vertices; `false` when it is degenerate.
[[nodiscard]] bool MakeEpaFace(const FEpaVertex* Vertices, std::int32_t A, std::int32_t B,
	std::int32_t C, FEpaFace& OutFace) noexcept
{
	const FVec3& P0 = Vertices[A].W;
	const FVec3& P1 = Vertices[B].W;
	const FVec3& P2 = Vertices[C].W;

	const FVec3 Cross      = (P1 - P0).Cross(P2 - P0);
	const float CrossLenSq = Cross.LengthSq();
	// Chaos `EPA.h:63-74`: the threshold is the FOURTH power of the linear epsilon, because the value in
	// hand is the SQUARED length of a cross product (|cross|^2 < eps^4 <=> |cross| < eps^2).
	if (!(CrossLenSq > (1.0e-4f * 1.0e-4f * 1.0e-4f * 1.0e-4f)))
	{
		return false;
	}
	OutFace.Normal   = Cross / std::sqrt(CrossLenSq);
	OutFace.Distance = OutFace.Normal.Dot(P0);
	OutFace.Index[0] = A;
	OutFace.Index[1] = B;
	OutFace.Index[2] = C;
	OutFace.bValid   = true;
	return true;
}

/// @brief The support of the Minkowski difference `A - B` along `Direction`, with both parents.
[[nodiscard]] FSimplexVertex SupportDifference(const FConvexShape& ShapeA, const FVec3& PositionA,
	const FQuat& RotationA, const FConvexShape& ShapeB, const FVec3& PositionB,
	const FQuat& RotationB, const FVec3& Direction) noexcept
{
	FSimplexVertex Vertex;
	Vertex.A = SupportWorld(ShapeA, PositionA, RotationA, Direction);
	Vertex.B = SupportWorld(ShapeB, PositionB, RotationB, -Direction);
	Vertex.W = Vertex.A - Vertex.B;
	return Vertex;
}

/// @brief Pushes the reduced simplex into the outcome (the EPA seed).
void StoreSimplex(FGjkOutcome& Outcome, const FSimplexVertex* Simplex, std::uint32_t Count) noexcept
{
	Outcome.SimplexCount = static_cast<int>(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Outcome.Simplex[Index]  = Simplex[Index].W;
		Outcome.SimplexA[Index] = Simplex[Index].A;
		Outcome.SimplexB[Index] = Simplex[Index].B;
	}
}

/// @brief One clipped incident vertex plus its signed separation from the reference plane.
struct FIncidentPoint
{
	FVec3 Point{};
	float Separation = 0.0f; ///< `dot(Point - ReferencePoint, ReferenceNormal)`; `<= 0` is penetration.
};

} // namespace

// ── construction ────────────────────────────────────────────────────────────────────────────────

FConvexShape MakeBoxShape(const FVec3& HalfExtents)
{
	FConvexShape Shape;
	Shape.ShapeType   = EPhysicsShapeType::Box;
	Shape.HalfExtents = HalfExtents;
	Shape.Radius      = 0.0f;
	Shape.HalfHeight  = 0.0f;

	// The eight corners in a FIXED order (`sx` outermost, then `sy`, then `sz`): the support function is
	// "first maximum wins", so this order is part of the determinism contract.
	std::uint32_t Count = 0;
	for (int SignX = -1; SignX <= 1; SignX += 2)
	{
		for (int SignY = -1; SignY <= 1; SignY += 2)
		{
			for (int SignZ = -1; SignZ <= 1; SignZ += 2)
			{
				Shape.Vertices[Count] = FVec3{ HalfExtents.X * static_cast<float>(SignX),
					HalfExtents.Y * static_cast<float>(SignY),
					HalfExtents.Z * static_cast<float>(SignZ) };
				++Count;
			}
		}
	}
	Shape.VertexCount    = Count;
	Shape.BoundsMin      = -HalfExtents;
	Shape.BoundsMax      = HalfExtents;
	Shape.BoundingRadius = HalfExtents.Length();
	Shape.bValid         = true;
	return Shape;
}

FConvexShape MakeTriangleShape(const FVec3& A, const FVec3& B, const FVec3& C)
{
	FConvexShape Shape;
	Shape.ShapeType   = EPhysicsShapeType::ConvexHull;
	Shape.HalfExtents = FVec3{};
	Shape.Radius      = 0.0f;
	Shape.HalfHeight  = 0.0f;
	Shape.Vertices[0] = A;
	Shape.Vertices[1] = B;
	Shape.Vertices[2] = C;
	Shape.VertexCount = 3u;
	Shape.BoundsMin   = FVec3{ (std::min)((std::min)(A.X, B.X), C.X),
		(std::min)((std::min)(A.Y, B.Y), C.Y), (std::min)((std::min)(A.Z, B.Z), C.Z) };
	Shape.BoundsMax   = FVec3{ (std::max)((std::max)(A.X, B.X), C.X),
		(std::max)((std::max)(A.Y, B.Y), C.Y), (std::max)((std::max)(A.Z, B.Z), C.Z) };
	Shape.BoundingRadius = (std::max)((std::max)(A.Length(), B.Length()), C.Length());
	Shape.bValid      = true;
	return Shape;
}

bool MakeConvexShape(const FPhysicsShapeDesc& Desc, FConvexShape& OutShape)
{
	OutShape = FConvexShape{};

	if (!std::isfinite(Desc.Radius) || !std::isfinite(Desc.HalfHeight)
		|| !std::isfinite(Desc.HalfExtents.X) || !std::isfinite(Desc.HalfExtents.Y)
		|| !std::isfinite(Desc.HalfExtents.Z))
	{
		return false;
	}

	switch (Desc.ShapeType)
	{
	case EPhysicsShapeType::Box:
	{
		if (!(Desc.HalfExtents.X > 0.0f) || !(Desc.HalfExtents.Y > 0.0f)
			|| !(Desc.HalfExtents.Z > 0.0f))
		{
			return false;
		}
		OutShape = MakeBoxShape(Desc.HalfExtents);
		return true;
	}
	case EPhysicsShapeType::Sphere:
	{
		if (!(Desc.Radius > 0.0f))
		{
			return false;
		}
		OutShape.ShapeType      = EPhysicsShapeType::Sphere;
		OutShape.Radius         = Desc.Radius;
		OutShape.BoundsMin      = FVec3{ -Desc.Radius, -Desc.Radius, -Desc.Radius };
		OutShape.BoundsMax      = FVec3{ Desc.Radius, Desc.Radius, Desc.Radius };
		OutShape.BoundingRadius = Desc.Radius;
		OutShape.bValid         = true;
		return true;
	}
	case EPhysicsShapeType::Capsule:
	{
		if (!(Desc.Radius > 0.0f) || !(Desc.HalfHeight >= 0.0f))
		{
			return false;
		}
		OutShape.ShapeType  = EPhysicsShapeType::Capsule;
		OutShape.Radius     = Desc.Radius;
		OutShape.HalfHeight = Desc.HalfHeight;
		const float ExtentXZ = Desc.Radius;
		const float ExtentY  = Desc.HalfHeight + Desc.Radius;
		OutShape.BoundsMin   = FVec3{ -ExtentXZ, -ExtentY, -ExtentXZ };
		OutShape.BoundsMax   = FVec3{ ExtentXZ, ExtentY, ExtentXZ };
		OutShape.BoundingRadius = ExtentY;
		OutShape.bValid     = true;
		return true;
	}
	case EPhysicsShapeType::ConvexHull:
	{
		const std::size_t Count = Desc.ConvexVertices.size();
		// THREE is the minimum on purpose: a mesh / height-field triangle is the narrow phase's most
		// frequent "hull", and a triangle is a perfectly valid (degenerate) convex set for a support map.
		if (Count < 3u || Count > KMaxConvexHullVertices)
		{
			return false;
		}
		FVec3 Min{};
		FVec3 Max{};
		FVec3 Centroid{};
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FVec3& Vertex = Desc.ConvexVertices[Index];
			if (!std::isfinite(Vertex.X) || !std::isfinite(Vertex.Y) || !std::isfinite(Vertex.Z))
			{
				return false;
			}
			OutShape.Vertices[Index] = Vertex;
			Centroid += Vertex;
			if (Index == 0)
			{
				Min = Vertex;
				Max = Vertex;
			}
			else
			{
				Min.X = (std::min)(Min.X, Vertex.X);
				Min.Y = (std::min)(Min.Y, Vertex.Y);
				Min.Z = (std::min)(Min.Z, Vertex.Z);
				Max.X = (std::max)(Max.X, Vertex.X);
				Max.Y = (std::max)(Max.Y, Vertex.Y);
				Max.Z = (std::max)(Max.Z, Vertex.Z);
			}
		}
		Centroid /= static_cast<float>(Count);

		// A cloud with no spatial extent has no support function worth calling: reject it here instead of
		// letting GJK spin on a single CSO point.
		if (!(((Max.X - Min.X) + (Max.Y - Min.Y) + (Max.Z - Min.Z)) > 1.0e-6f))
		{
			return false;
		}

		OutShape.ShapeType   = EPhysicsShapeType::ConvexHull;
		OutShape.VertexCount = static_cast<std::uint32_t>(Count);
		OutShape.BoundsMin   = Min;
		OutShape.BoundsMax   = Max;
		float RadiusSq = 0.0f;
		for (std::uint32_t Index = 0; Index < OutShape.VertexCount; ++Index)
		{
			RadiusSq = (std::max)(RadiusSq, (OutShape.Vertices[Index] - Centroid).LengthSq());
		}
		OutShape.BoundingRadius = std::sqrt(RadiusSq);
		OutShape.bValid         = true;
		return true;
	}
	default:
		return false;
	}
}

void ComputeShapeBounds(const FConvexShape& Shape, const FVec3& Position, const FQuat& Rotation,
	FVec3& OutMin, FVec3& OutMax) noexcept
{
	if (Shape.ShapeType == EPhysicsShapeType::Sphere)
	{
		OutMin = Position - FVec3{ Shape.Radius, Shape.Radius, Shape.Radius };
		OutMax = Position + FVec3{ Shape.Radius, Shape.Radius, Shape.Radius };
		return;
	}
	if (Shape.ShapeType == EPhysicsShapeType::Capsule)
	{
		const FVec3 Axis = Rotation.RotateVector(FVec3{ 0.0f, Shape.HalfHeight, 0.0f });
		const FVec3 Low  = Position - Axis;
		const FVec3 High = Position + Axis;
		OutMin = FVec3{ (std::min)(Low.X, High.X) - Shape.Radius,
			(std::min)(Low.Y, High.Y) - Shape.Radius, (std::min)(Low.Z, High.Z) - Shape.Radius };
		OutMax = FVec3{ (std::max)(Low.X, High.X) + Shape.Radius,
			(std::max)(Low.Y, High.Y) + Shape.Radius, (std::max)(Low.Z, High.Z) + Shape.Radius };
		return;
	}

	bool bFirst = true;
	OutMin      = Position;
	OutMax      = Position;
	for (std::uint32_t Index = 0; Index < Shape.VertexCount; ++Index)
	{
		const FVec3 World = Position + Rotation.RotateVector(Shape.Vertices[Index]);
		if (bFirst)
		{
			OutMin = World;
			OutMax = World;
			bFirst = false;
		}
		else
		{
			OutMin.X = (std::min)(OutMin.X, World.X);
			OutMin.Y = (std::min)(OutMin.Y, World.Y);
			OutMin.Z = (std::min)(OutMin.Z, World.Z);
			OutMax.X = (std::max)(OutMax.X, World.X);
			OutMax.Y = (std::max)(OutMax.Y, World.Y);
			OutMax.Z = (std::max)(OutMax.Z, World.Z);
		}
	}
}

// ── support mapping ─────────────────────────────────────────────────────────────────────────────

FVec3 SupportLocal(const FConvexShape& Shape, const FVec3& Direction) noexcept
{
	switch (Shape.ShapeType)
	{
	case EPhysicsShapeType::Sphere:
	{
		return Direction.Normalized() * Shape.Radius;
	}
	case EPhysicsShapeType::Capsule:
	{
		const FVec3 End = (Direction.Y >= 0.0f) ? FVec3{ 0.0f, Shape.HalfHeight, 0.0f }
		                                        : FVec3{ 0.0f, -Shape.HalfHeight, 0.0f };
		return End + (Direction.Normalized() * Shape.Radius);
	}
	case EPhysicsShapeType::Box:
	case EPhysicsShapeType::ConvexHull:
	default:
	{
		if (Shape.VertexCount == 0)
		{
			return FVec3{};
		}
		float         BestDot   = -std::numeric_limits<float>::infinity();
		std::uint32_t BestIndex = 0;
		for (std::uint32_t Index = 0; Index < Shape.VertexCount; ++Index)
		{
			const float Dot = Shape.Vertices[Index].Dot(Direction);
			if (Dot > BestDot) // strict: the FIRST maximum wins (deterministic tie break)
			{
				BestDot   = Dot;
				BestIndex = Index;
			}
		}
		return Shape.Vertices[BestIndex];
	}
	}
}

FVec3 SupportWorld(const FConvexShape& Shape, const FVec3& Position, const FQuat& Rotation,
	const FVec3& Direction) noexcept
{
	if (!Shape.bValid)
	{
		return Position;
	}
	const FVec3 LocalDirection = InverseRotate(Rotation, Direction);
	return Position + Rotation.RotateVector(SupportLocal(Shape, LocalDirection));
}

FVec3 PerpendicularAxis(const FVec3& Axis) noexcept
{
	// Use the world axis the input is LEAST aligned with, then orthogonalize: deterministic, and never
	// near-parallel to the input (which is what makes a naive `cross(axis, X)` collapse on an X face).
	const FVec3 Unit = Axis.Normalized();
	const float AbsX = std::fabs(Unit.X);
	const float AbsY = std::fabs(Unit.Y);
	const float AbsZ = std::fabs(Unit.Z);

	FVec3 Reference{ 0.0f, 0.0f, 1.0f };
	if (AbsX <= AbsY && AbsX <= AbsZ)
	{
		Reference = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	else if (AbsY <= AbsX && AbsY <= AbsZ)
	{
		Reference = FVec3{ 0.0f, 1.0f, 0.0f };
	}

	const FVec3 Perpendicular = Reference.Cross(Unit).Normalized();
	if (Perpendicular.LengthSq() > KDegenerateSquaredLength)
	{
		return Perpendicular;
	}
	return FVec3{ 1.0f, 0.0f, 0.0f };
}

// ── GJK ────────────────────────────────────────────────────────────────────────────────────────

FGjkOutcome RunGjk(const FConvexShape& ShapeA, const FVec3& PositionA, const FQuat& RotationA,
	const FConvexShape& ShapeB, const FVec3& PositionB, const FQuat& RotationB) noexcept
{
	FGjkOutcome Outcome;

	if (!ShapeA.bValid || !ShapeB.bValid)
	{
		Outcome.bDegenerate = true;
		Outcome.Normal      = FVec3{ 0.0f, 1.0f, 0.0f };
		return Outcome;
	}

	// The first direction is the centre-to-centre axis (the classic warm start); a degenerate centre
	// separation falls back to a fixed axis, exactly like Chaos' `NormalizeSafe(V, (-1,0,0,0))`.
	FVec3 Direction = PositionA - PositionB;
	if (Direction.LengthSq() <= KDegenerateSquaredLength)
	{
		Direction = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	Direction = Direction.Normalized();

	FSimplexVertex Simplex[4];
	Simplex[0] = SupportDifference(ShapeA, PositionA, RotationA, ShapeB, PositionB, RotationB,
		Direction);
	std::uint32_t SimplexCount       = 1;
	FVec3         Closest            = Simplex[0].W;
	FVec3         LastNormal         = -Direction;
	float         PreviousDistanceSq = std::numeric_limits<float>::infinity();
	bool          bConverged         = false;

	StoreSimplex(Outcome, Simplex, SimplexCount);

	for (int Iteration = 0; Iteration < KMaxGjkIterations; ++Iteration)
	{
		Outcome.Iterations = Iteration + 1;
		const float DistanceSq = Closest.LengthSq();
		if (!(DistanceSq > 1.0e-12f))
		{
			// The origin is ON the CSO: the shapes touch. Keep the best normal we ever had (Chaos calls
			// out losing it exactly here as the classic bug).
			Outcome.bIntersecting = true;
			Outcome.Distance      = 0.0f;
			Outcome.Normal        = LastNormal;
			StoreSimplex(Outcome, Simplex, SimplexCount);
			bConverged = true;
			break;
		}

		LastNormal = -Closest.Normalized();
		const FSimplexVertex Support = SupportDifference(ShapeA, PositionA, RotationA, ShapeB,
			PositionB, RotationB, -Closest);

		// Convergence: the support plane is no further along -V than V itself, to 1e-4 RELATIVE.
		const float Progress = DistanceSq - Closest.Dot(Support.W);
		if (Progress <= KGjkRelativeTolerance * DistanceSq)
		{
			Outcome.bIntersecting = false;
			Outcome.Distance      = std::sqrt(DistanceSq);
			Outcome.Normal        = LastNormal;
			bConverged            = true;
			break;
		}

		if (SimplexCount >= 4)
		{
			// Cannot happen for a well-formed reduction, but a hostile shape must not overrun the array.
			Outcome.bIntersecting = false;
			Outcome.Distance      = std::sqrt(DistanceSq);
			Outcome.Normal        = LastNormal;
			Outcome.bDegenerate   = true;
			bConverged            = true;
			break;
		}
		Simplex[SimplexCount] = Support;
		++SimplexCount;

		const FClosestFeature Feature = FindClosestFeature(Simplex, SimplexCount);

		// Re-pack the reduced simplex (the reduction always returns an ascending-index subset).
		SimplexCount = Feature.Count;
		for (std::uint32_t Index = 0; Index < SimplexCount; ++Index)
		{
			Simplex[Index] = Feature.Vertices[Index];
		}

		if (Feature.bContainsOrigin)
		{
			Outcome.bIntersecting = true;
			Outcome.Distance      = 0.0f;
			Outcome.Normal        = LastNormal;
			StoreSimplex(Outcome, Simplex, SimplexCount);
			bConverged = true;
			break;
		}

		const float NewDistanceSq = Feature.DistanceSq;
		Closest                   = Feature.Closest;
		StoreSimplex(Outcome, Simplex, SimplexCount);

		if (Iteration > 0 && NewDistanceSq >= PreviousDistanceSq * (1.0f - KGjkRelativeTolerance))
		{
			// NO PROGRESS: a degenerate simplex (a coplanar / duplicated support point). Chaos treats this
			// as a legal answer -- the best estimate so far -- and so do we, flagged for the caller.
			Outcome.bIntersecting = false;
			Outcome.Distance      = std::sqrt(NewDistanceSq);
			Outcome.Normal        = LastNormal;
			Outcome.bDegenerate   = true;
			bConverged            = true;
			break;
		}
		PreviousDistanceSq = NewDistanceSq;
	}

	if (!bConverged)
	{
		// The iteration cap was hit: report the best estimate (a legal, flagged answer).
		Outcome.bIntersecting = false;
		Outcome.Distance      = Closest.Length();
		Outcome.Normal        = LastNormal;
		Outcome.bDegenerate   = true;
	}

	// Witness points from the surviving simplex barycentrics (recomputed here so the separated path, the
	// no-progress path and the capped path all report a coherent pair).
	if (!Outcome.bIntersecting)
	{
		const FClosestFeature Feature = FindClosestFeature(Simplex, SimplexCount);
		FVec3                 WitnessA{};
		FVec3                 WitnessB{};
		float                 WeightSum = 0.0f;
		for (std::uint32_t Index = 0; Index < Feature.Count; ++Index)
		{
			const float Weight = Feature.Bary[Index];
			if (!(Weight > 0.0f))
			{
				continue;
			}
			WitnessA += Feature.Vertices[Index].A * Weight;
			WitnessB += Feature.Vertices[Index].B * Weight;
			WeightSum += Weight;
		}
		if (WeightSum > 0.0f)
		{
			Outcome.WitnessA = WitnessA / WeightSum;
			Outcome.WitnessB = WitnessB / WeightSum;
		}
		else
		{
			Outcome.WitnessA = SupportWorld(ShapeA, PositionA, RotationA, Outcome.Normal);
			Outcome.WitnessB = SupportWorld(ShapeB, PositionB, RotationB, -Outcome.Normal);
		}
		if (!(Outcome.Distance > 0.0f))
		{
			Outcome.Distance = (Outcome.WitnessA - Outcome.WitnessB).Length();
		}
	}
	else
	{
		Outcome.WitnessA = (PositionA + PositionB) * 0.5f;
		Outcome.WitnessB = Outcome.WitnessA;
	}

	if (!std::isfinite(Outcome.Normal.X) || !std::isfinite(Outcome.Normal.Y)
		|| !std::isfinite(Outcome.Normal.Z)
		|| Outcome.Normal.LengthSq() <= KDegenerateSquaredLength)
	{
		Outcome.Normal      = FVec3{ 0.0f, 1.0f, 0.0f };
		Outcome.bDegenerate = true;
	}
	return Outcome;
}

// ── EPA ────────────────────────────────────────────────────────────────────────────────────────

FEpaOutcome RunEpa(const FConvexShape& ShapeA, const FVec3& PositionA, const FQuat& RotationA,
	const FConvexShape& ShapeB, const FVec3& PositionB, const FQuat& RotationB,
	const FGjkOutcome& Seed) noexcept
{
	FEpaOutcome Outcome;
	Outcome.ResultType = EEpaResultType::Degenerate;
	Outcome.Normal     = Seed.Normal;

	if (Seed.SimplexCount < 4)
	{
		// A touching contact whose simplex never grew to a tetrahedron: a legitimate "depth 0" answer,
		// which the manifold builder turns into a face-clipped contact patch.
		Outcome.ResultType = EEpaResultType::Degenerate;
		Outcome.WitnessA   = Seed.WitnessA;
		Outcome.WitnessB   = Seed.WitnessB;
		return Outcome;
	}

	FEpaVertex    Vertices[KMaxEpaVertices];
	FEpaFace      Faces[KMaxEpaFaces];
	std::int32_t  VertexCount = 0;
	std::int32_t  FaceCount   = 0;

	for (int Index = 0; Index < 4; ++Index)
	{
		FEpaVertex Vertex;
		Vertex.W = Seed.Simplex[Index];
		Vertex.A = Seed.SimplexA[Index];
		Vertex.B = Seed.SimplexB[Index];
		if ((Vertex.A - Vertex.B).LengthSq() > 1.0e-12f
			&& ((Vertex.A - Vertex.B) - Vertex.W).LengthSq() > 1.0e-6f)
		{
			// The seed's parents must reproduce `W`; when they do not (a caller-forged tetrahedron), fall
			// back to a support pair that does by construction.
			Vertex.A = SupportWorld(ShapeA, PositionA, RotationA, Vertex.W);
			Vertex.B = Vertex.A - Vertex.W;
		}
		Vertices[VertexCount++] = Vertex;
	}

	FVec3 InteriorCentre{};
	for (std::int32_t Index = 0; Index < VertexCount; ++Index)
	{
		InteriorCentre += Vertices[Index].W;
	}
	InteriorCentre /= static_cast<float>(VertexCount);

	const int SeedFaces[4][3]{ { 0, 1, 2 }, { 0, 1, 3 }, { 0, 2, 3 }, { 1, 2, 3 } };
	for (int FaceIndex = 0; FaceIndex < 4; ++FaceIndex)
	{
		FEpaFace Face;
		if (!MakeEpaFace(Vertices, SeedFaces[FaceIndex][0], SeedFaces[FaceIndex][1],
				SeedFaces[FaceIndex][2], Face))
		{
			Outcome.ResultType = EEpaResultType::Degenerate;
			Outcome.WitnessA   = Seed.WitnessA;
			Outcome.WitnessB   = Seed.WitnessB;
			return Outcome;
		}
		if (Face.Normal.Dot(InteriorCentre - Vertices[Face.Index[0]].W) > 0.0f)
		{
			Face.Normal   = -Face.Normal;
			Face.Distance = -Face.Distance;
			std::swap(Face.Index[1], Face.Index[2]);
		}
		Faces[FaceCount++] = Face;
	}

	float        BestDistance = std::numeric_limits<float>::infinity();
	std::int32_t BestFace     = -1;
	bool         bFinished    = false;

	for (int Iteration = 0; Iteration < KMaxEpaIterations && !bFinished; ++Iteration)
	{
		Outcome.Iterations = Iteration + 1;

		BestFace     = -1;
		BestDistance = std::numeric_limits<float>::infinity();
		for (std::int32_t FaceIndex = 0; FaceIndex < FaceCount; ++FaceIndex)
		{
			if (Faces[FaceIndex].bValid && Faces[FaceIndex].Distance < BestDistance)
			{
				BestDistance = Faces[FaceIndex].Distance;
				BestFace     = FaceIndex;
			}
		}
		if (BestFace < 0)
		{
			Outcome.ResultType = EEpaResultType::Degenerate;
			break;
		}

		const FEpaFace&     Best    = Faces[BestFace];
		const FSimplexVertex Support = SupportDifference(ShapeA, PositionA, RotationA, ShapeB,
			PositionB, RotationB, Best.Normal);
		const float SupportDistance = Best.Normal.Dot(Support.W);

		// Relative convergence (Chaos `EPA.h:503-566`): the gap between the support plane and the closest
		// face is small enough that the answer cannot improve meaningfully.
		const float Tolerance = (KEpaRelativeTolerance * (std::fabs(SupportDistance) + 1.0e-4f))
			+ 1.0e-6f;
		if (SupportDistance - Best.Distance <= Tolerance)
		{
			Outcome.ResultType = EEpaResultType::Ok;
			bFinished          = true;
			break;
		}

		// A duplicate support point means the polytope cannot grow: this is the "best we can do" exit.
		bool bDuplicate = false;
		for (std::int32_t Index = 0; Index < VertexCount; ++Index)
		{
			if ((Vertices[Index].W - Support.W).LengthSq() <= KPointMergeToleranceSq)
			{
				bDuplicate = true;
				break;
			}
		}
		if (bDuplicate || VertexCount >= KMaxEpaVertices)
		{
			Outcome.ResultType = EEpaResultType::MaxIterations;
			bFinished          = true;
			break;
		}

		Vertices[VertexCount].W = Support.W;
		Vertices[VertexCount].A = Support.A;
		Vertices[VertexCount].B = Support.B;
		++VertexCount;
		const std::int32_t NewVertexIndex = VertexCount - 1;

		// Remove every face the new vertex can see, and collect the horizon (the edges of the removed set
		// that no other removed face also owns in the opposite direction).
		bool Removed[KMaxEpaFaces]{};
		for (std::int32_t FaceIndex = 0; FaceIndex < FaceCount; ++FaceIndex)
		{
			if (!Faces[FaceIndex].bValid)
			{
				continue;
			}
			const FEpaFace& Face = Faces[FaceIndex];
			const float     Side = Face.Normal.Dot(Support.W - Vertices[Face.Index[0]].W);
			if (Side > 1.0e-6f)
			{
				Removed[FaceIndex] = true;
			}
		}

		int Horizon[KMaxEpaFaces * 3][2];
		int HorizonCount = 0;
		for (std::int32_t FaceIndex = 0; FaceIndex < FaceCount; ++FaceIndex)
		{
			if (!Removed[FaceIndex])
			{
				continue;
			}
			const FEpaFace& Face = Faces[FaceIndex];
			for (int Edge = 0; Edge < 3; ++Edge)
			{
				const int First  = Face.Index[Edge];
				const int Second = Face.Index[(Edge + 1) % 3];
				bool      bShared = false;
				for (std::int32_t Other = 0; Other < FaceCount && !bShared; ++Other)
				{
					if (!Removed[Other] || Other == FaceIndex)
					{
						continue;
					}
					const FEpaFace& Candidate = Faces[Other];
					for (int OtherEdge = 0; OtherEdge < 3; ++OtherEdge)
					{
						if (Candidate.Index[OtherEdge] == Second
							&& Candidate.Index[(OtherEdge + 1) % 3] == First)
						{
							bShared = true;
							break;
						}
					}
				}
				if (!bShared && HorizonCount < (KMaxEpaFaces * 3))
				{
					Horizon[HorizonCount][0] = First;
					Horizon[HorizonCount][1] = Second;
					++HorizonCount;
				}
			}
		}

		if (HorizonCount == 0)
		{
			Outcome.ResultType = EEpaResultType::Degenerate;
			break;
		}

		std::int32_t KeptCount = 0;
		for (std::int32_t FaceIndex = 0; FaceIndex < FaceCount; ++FaceIndex)
		{
			if (!Removed[FaceIndex])
			{
				Faces[KeptCount++] = Faces[FaceIndex];
			}
		}
		FaceCount = KeptCount;

		bool bOverflow = false;
		for (int EdgeIndex = 0; EdgeIndex < HorizonCount; ++EdgeIndex)
		{
			if (FaceCount >= KMaxEpaFaces)
			{
				bOverflow = true;
				break;
			}
			FEpaFace NewFace;
			if (!MakeEpaFace(Vertices, Horizon[EdgeIndex][0], Horizon[EdgeIndex][1],
					NewVertexIndex, NewFace))
			{
				continue; // a sliver: skip it rather than poison the polytope
			}
			if (NewFace.Normal.Dot(InteriorCentre - Vertices[NewFace.Index[0]].W) > 0.0f)
			{
				NewFace.Normal   = -NewFace.Normal;
				NewFace.Distance = -NewFace.Distance;
				std::swap(NewFace.Index[1], NewFace.Index[2]);
			}
			Faces[FaceCount++] = NewFace;
		}
		if (bOverflow)
		{
			Outcome.ResultType = EEpaResultType::MaxIterations;
			break;
		}
		BestFace = -1; // force a re-scan on the next iteration
	}

	if (FaceCount <= 0)
	{
		Outcome.ResultType = EEpaResultType::Degenerate;
		Outcome.WitnessA   = Seed.WitnessA;
		Outcome.WitnessB   = Seed.WitnessB;
		return Outcome;
	}

	// Report the closest face we ever had: a `MaxIterations` exit is still a usable contact.
	BestFace     = 0;
	BestDistance = Faces[0].Distance;
	for (std::int32_t FaceIndex = 1; FaceIndex < FaceCount; ++FaceIndex)
	{
		if (Faces[FaceIndex].bValid && Faces[FaceIndex].Distance < BestDistance)
		{
			BestDistance = Faces[FaceIndex].Distance;
			BestFace     = FaceIndex;
		}
	}

	const FEpaFace& Winner = Faces[BestFace];
	FVec3           WitnessA{};
	FVec3           WitnessB{};
	float           BaryA = 1.0f;
	float           BaryB = 0.0f;
	float           BaryC = 0.0f;
	FVec3           Closest;
	ClosestTriangleToOrigin(Vertices[Winner.Index[0]].W, Vertices[Winner.Index[1]].W,
		Vertices[Winner.Index[2]].W, Closest, BaryA, BaryB, BaryC);
	WitnessA = (Vertices[Winner.Index[0]].A * BaryA) + (Vertices[Winner.Index[1]].A * BaryB)
		+ (Vertices[Winner.Index[2]].A * BaryC);
	WitnessB = (Vertices[Winner.Index[0]].B * BaryA) + (Vertices[Winner.Index[1]].B * BaryB)
		+ (Vertices[Winner.Index[2]].B * BaryC);

	Outcome.Normal      = Winner.Normal;
	Outcome.Penetration = (std::max)(Winner.Distance, 0.0f);
	Outcome.WitnessA    = WitnessA;
	Outcome.WitnessB    = WitnessB;
	if (Outcome.ResultType == EEpaResultType::Degenerate)
	{
		// A degenerate exit still carries the best face: report it as an UNCERTAIN contact rather than
		// "no contact at all", which is a different (and much worse) answer for a resting stack.
		Outcome.ResultType = EEpaResultType::MaxIterations;
	}
	if (!std::isfinite(Outcome.Normal.X) || !std::isfinite(Outcome.Normal.Y)
		|| !std::isfinite(Outcome.Normal.Z)
		|| Outcome.Normal.LengthSq() <= KDegenerateSquaredLength)
	{
		Outcome.Normal     = Seed.Normal;
		Outcome.ResultType = EEpaResultType::Degenerate;
	}
	return Outcome;
}

// ── clipping ──────────────────────────────────────────────────────────────────────────────────

std::uint32_t ClipPolygonAgainstPlane(std::span<const FVec3> InPoints, const FVec3& PlaneNormal,
	float PlaneOffset, std::span<FVec3> OutPoints) noexcept
{
	std::uint32_t     OutCount = 0;
	const std::size_t Count    = InPoints.size();
	if (Count == 0 || OutPoints.empty())
	{
		return 0;
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec3& Current          = InPoints[Index];
		const FVec3& Previous         = InPoints[(Index + Count - 1) % Count];
		const float  CurrentDistance  = PlaneNormal.Dot(Current) - PlaneOffset;
		const float  PreviousDistance = PlaneNormal.Dot(Previous) - PlaneOffset;

		const bool bCurrentInside  = CurrentDistance <= 0.0f;
		const bool bPreviousInside = PreviousDistance <= 0.0f;

		if (bCurrentInside != bPreviousInside)
		{
			const float Denominator = PreviousDistance - CurrentDistance;
			if (std::fabs(Denominator) > KDegenerateSquaredLength && OutCount < OutPoints.size())
			{
				const float Alpha   = PreviousDistance / Denominator;
				OutPoints[OutCount] = Previous + ((Current - Previous) * Alpha);
				++OutCount;
			}
		}
		if (bCurrentInside && OutCount < OutPoints.size())
		{
			OutPoints[OutCount] = Current;
			++OutCount;
		}
	}
	return OutCount;
}

std::uint32_t CollectSupportFace(const FConvexShape& Shape, const FVec3& Position,
	const FQuat& Rotation, const FVec3& OutwardNormal, float Tolerance,
	std::span<FVec3> OutPoints) noexcept
{
	if (OutPoints.empty() || !Shape.bValid)
	{
		return 0;
	}

	const FVec3 Normal = OutwardNormal.Normalized();
	if (Normal.LengthSq() <= KDegenerateSquaredLength)
	{
		return 0;
	}

	if (Shape.ShapeType == EPhysicsShapeType::Sphere || Shape.ShapeType == EPhysicsShapeType::Capsule)
	{
		OutPoints[0] = SupportWorld(Shape, Position, Rotation, Normal);
		return 1;
	}

	if (Shape.ShapeType == EPhysicsShapeType::Box)
	{
		// A box HAS faces, so read them exactly instead of thresholding a dot product: pick the local axis
		// the normal is most aligned with, keep that side, and emit its four corners.
		const FVec3 LocalNormal = InverseRotate(Rotation, Normal);
		const float Abs[3]{ std::fabs(LocalNormal.X), std::fabs(LocalNormal.Y),
			std::fabs(LocalNormal.Z) };
		int Axis = 0;
		if (Abs[1] > Abs[Axis])
		{
			Axis = 1;
		}
		if (Abs[2] > Abs[Axis])
		{
			Axis = 2;
		}
		const float Component = (Axis == 0) ? LocalNormal.X
			: ((Axis == 1) ? LocalNormal.Y : LocalNormal.Z);
		const float Sign = (Component >= 0.0f) ? 1.0f : -1.0f;

		const float Extent[3]{ Shape.HalfExtents.X, Shape.HalfExtents.Y, Shape.HalfExtents.Z };
		const int   First  = (Axis + 1) % 3;
		const int   Second = (Axis + 2) % 3;
		const float Signs[4][2]{ { -1.0f, -1.0f }, { -1.0f, 1.0f }, { 1.0f, 1.0f }, { 1.0f, -1.0f } };

		for (int Corner = 0; Corner < 4; ++Corner)
		{
			float Local[3]{ 0.0f, 0.0f, 0.0f };
			Local[Axis]   = Extent[Axis] * Sign;
			Local[First]  = Extent[First] * Signs[Corner][0];
			Local[Second] = Extent[Second] * Signs[Corner][1];
			const FVec3 LocalPoint{ Local[0], Local[1], Local[2] };
			OutPoints[static_cast<std::size_t>(Corner)] = Position + Rotation.RotateVector(LocalPoint);
		}
		return 4;
	}

	// ConvexHull: every vertex within `Tolerance` of the support plane, ordered counter-clockwise around
	// the normal by a deterministic angular sort (ties broken by the vertex index).
	FVec3 World[KMaxConvexHullVertices];
	float Dots[KMaxConvexHullVertices];
	float MaxDot = -std::numeric_limits<float>::infinity();
	for (std::uint32_t Index = 0; Index < Shape.VertexCount; ++Index)
	{
		World[Index] = Position + Rotation.RotateVector(Shape.Vertices[Index]);
		Dots[Index]  = World[Index].Dot(Normal);
		MaxDot       = (std::max)(MaxDot, Dots[Index]);
	}

	std::uint32_t Candidates[KMaxConvexHullVertices];
	std::uint32_t CandidateCount = 0;
	FVec3         Centre{};
	for (std::uint32_t Index = 0; Index < Shape.VertexCount; ++Index)
	{
		if (Dots[Index] >= MaxDot - Tolerance)
		{
			Candidates[CandidateCount] = Index;
			Centre += World[Index];
			++CandidateCount;
		}
	}
	if (CandidateCount == 0)
	{
		return 0;
	}
	Centre /= static_cast<float>(CandidateCount);
	if (CandidateCount < 3)
	{
		OutPoints[0] = World[Candidates[0]];
		return 1;
	}

	// Angular order inside the face plane: `U` is a deterministic perpendicular, `V = N x U`.
	const FVec3 U = PerpendicularAxis(Normal);
	const FVec3 V = Normal.Cross(U);

	float Angles[KMaxConvexHullVertices];
	float Radii[KMaxConvexHullVertices];
	for (std::uint32_t Index = 0; Index < CandidateCount; ++Index)
	{
		const FVec3 Offset = World[Candidates[Index]] - Centre;
		Angles[Index]      = std::atan2(Offset.Dot(V), Offset.Dot(U));
		Radii[Index]       = Offset.LengthSq();
	}

	// Insertion sort (deterministic, and the candidate count is tiny): angle, then radius, then index.
	for (std::uint32_t Index = 1; Index < CandidateCount; ++Index)
	{
		const std::uint32_t KeyIndex  = Candidates[Index];
		const float         KeyAngle  = Angles[Index];
		const float         KeyRadius = Radii[Index];
		std::uint32_t       Slot      = Index;
		while (Slot > 0)
		{
			const std::uint32_t Previous  = Slot - 1;
			const bool          bMoveDown = (Angles[Previous] > KeyAngle)
				|| (Angles[Previous] == KeyAngle && Radii[Previous] > KeyRadius)
				|| (Angles[Previous] == KeyAngle && Radii[Previous] == KeyRadius
					&& Candidates[Previous] > KeyIndex);
			if (!bMoveDown)
			{
				break;
			}
			Candidates[Slot] = Candidates[Previous];
			Angles[Slot]     = Angles[Previous];
			Radii[Slot]      = Radii[Previous];
			--Slot;
		}
		Candidates[Slot] = KeyIndex;
		Angles[Slot]     = KeyAngle;
		Radii[Slot]      = KeyRadius;
	}

	std::uint32_t OutCount = 0;
	for (std::uint32_t Index = 0; Index < CandidateCount; ++Index)
	{
		const FVec3 Point = World[Candidates[Index]];
		if (OutCount > 0 && (Point - OutPoints[OutCount - 1]).LengthSq() <= KPointMergeToleranceSq)
		{
			continue;
		}
		if (OutCount < OutPoints.size())
		{
			OutPoints[OutCount] = Point;
			++OutCount;
		}
	}
	return OutCount;
}

// ── manifold ──────────────────────────────────────────────────────────────────────────────────

namespace
{

/// @brief Clips the incident face of one shape against the side planes of the reference face.
///
/// The side planes are rebuilt with a CENTROID test instead of trusting a winding: a box face and a hull
/// face may be wound either way depending on how the vertex cloud was authored, and an inverted side
/// plane would silently clip away the entire contact patch.
[[nodiscard]] std::uint32_t ClipIncidentAgainstReference(std::span<const FVec3> ReferenceFace,
	const FVec3& ReferenceNormal, std::span<const FVec3> IncidentFace, float ContactSlop,
	std::span<FIncidentPoint> OutPoints) noexcept
{
	if (IncidentFace.empty())
	{
		return 0;
	}

	const std::size_t ReferenceCount = ReferenceFace.size();
	if (ReferenceCount < 3)
	{
		// A round shape has no side planes: every incident point is a candidate.
		std::uint32_t Count = 0;
		for (const FVec3& Point : IncidentFace)
		{
			if (Count < OutPoints.size())
			{
				OutPoints[Count].Point      = Point;
				OutPoints[Count].Separation = ReferenceNormal.Dot(Point - ReferenceFace[0]);
				++Count;
			}
		}
		return Count;
	}

	FVec3 ReferenceCentre{};
	for (const FVec3& Point : ReferenceFace)
	{
		ReferenceCentre += Point;
	}
	ReferenceCentre /= static_cast<float>(ReferenceCount);

	FVec3           ClipBufferA[KMaxConvexHullVertices];
	FVec3           ClipBufferB[KMaxConvexHullVertices];
	std::span<FVec3> Current(ClipBufferA, KMaxConvexHullVertices);
	std::span<FVec3> Scratch(ClipBufferB, KMaxConvexHullVertices);

	std::size_t CurrentCount = 0;
	for (const FVec3& Point : IncidentFace)
	{
		if (CurrentCount < Current.size())
		{
			Current[CurrentCount] = Point;
			++CurrentCount;
		}
	}

	for (std::size_t Edge = 0; Edge < ReferenceCount && CurrentCount > 0; ++Edge)
	{
		const FVec3& From         = ReferenceFace[Edge];
		const FVec3& To           = ReferenceFace[(Edge + 1) % ReferenceCount];
		const FVec3  EdgeDirection = To - From;
		FVec3        SideNormal    = EdgeDirection.Cross(ReferenceNormal);
		if (SideNormal.LengthSq() <= KDegenerateSquaredLength)
		{
			continue;
		}
		SideNormal = SideNormal.Normalized();
		if (SideNormal.Dot(ReferenceCentre - From) > 0.0f)
		{
			SideNormal = -SideNormal; // point it OUT of the face
		}
		const float Offset = SideNormal.Dot(From);
		CurrentCount = ClipPolygonAgainstPlane(std::span<const FVec3>(Current.data(), CurrentCount),
			SideNormal, Offset, Scratch);
		std::swap(Current, Scratch);
	}

	std::uint32_t OutCount = 0;
	for (std::size_t Index = 0; Index < CurrentCount; ++Index)
	{
		const float Separation = ReferenceNormal.Dot(Current[Index] - ReferenceFace[0]);
		if (Separation > ContactSlop)
		{
			continue; // this clipped vertex floats above the reference face: not a contact
		}
		if (OutCount < OutPoints.size())
		{
			OutPoints[OutCount].Point      = Current[Index];
			OutPoints[OutCount].Separation = Separation;
			++OutCount;
		}
	}
	return OutCount;
}

/// @brief Reduces a candidate list to the `<= 4` deepest points, in a deterministic total order.
///
/// @param ReferenceIsA `true` when the clipped points live on shape B (A was the reference face).
[[nodiscard]] std::uint32_t SelectManifoldPoints(std::span<const FIncidentPoint> Candidates,
	const FVec3& Normal, bool ReferenceIsA, FPhysicsContactPoint* OutPoints) noexcept
{
	FIncidentPoint Sorted[KMaxConvexHullVertices];
	std::size_t    Count = 0;
	for (const FIncidentPoint& Candidate : Candidates)
	{
		if (Count >= KMaxConvexHullVertices)
		{
			break;
		}
		Sorted[Count] = Candidate;
		++Count;
	}

	// Deepest first, then lexicographic position: a total order, so two runs of the same query cannot
	// disagree about WHICH four points a five-point clip keeps.
	for (std::size_t Index = 1; Index < Count; ++Index)
	{
		const FIncidentPoint Key      = Sorted[Index];
		std::size_t          Position = Index;
		while (Position > 0)
		{
			const FIncidentPoint& Previous     = Sorted[Position - 1];
			const float           PreviousDepth = -Previous.Separation;
			const float           KeyDepth      = -Key.Separation;
			bool                  bMoveDown     = (PreviousDepth < KeyDepth);
			if (PreviousDepth == KeyDepth)
			{
				bMoveDown = (Previous.Point.X < Key.Point.X)
					|| (Previous.Point.X == Key.Point.X && Previous.Point.Y < Key.Point.Y)
					|| (Previous.Point.X == Key.Point.X && Previous.Point.Y == Key.Point.Y
						&& Previous.Point.Z < Key.Point.Z);
			}
			if (!bMoveDown)
			{
				break;
			}
			Sorted[Position] = Previous;
			--Position;
		}
		Sorted[Position] = Key;
	}

	std::uint32_t OutCount = 0;
	for (std::size_t Index = 0; Index < Count && OutCount < KMaxManifoldPoints; ++Index)
	{
		// `Separation <= 0` is penetration; the depth is its magnitude, clamped at zero so a touching
		// (separation `+slop`) contact never reports a negative depth.
		const float           Separation = Sorted[Index].Separation;
		const float           Depth      = (std::max)(-Separation, 0.0f);
		const FVec3&          Clipped    = Sorted[Index].Point;

		FPhysicsContactPoint& Point = OutPoints[OutCount];
		Point.Normal   = Normal;
		Point.Depth    = Depth;
		Point.FeatureId = OutCount;
		if (ReferenceIsA)
		{
			// `Clipped` sits on B's incident face; A's witness is its projection back along -Normal.
			Point.PointB   = Clipped;
			Point.PointA   = Clipped + (Normal * Depth);
		}
		else
		{
			// A's support face was clipped against B's side planes, so `Clipped` sits on A.
			Point.PointA   = Clipped;
			Point.PointB   = Clipped - (Normal * Depth);
		}
		Point.Position = (Point.PointA + Point.PointB) * 0.5f;
		++OutCount;
	}
	return OutCount;
}

} // namespace

bool BuildContactManifold(const FConvexShape& ShapeA, const FVec3& PositionA, const FQuat& RotationA,
	const FConvexShape& ShapeB, const FVec3& PositionB, const FQuat& RotationB,
	FContactManifold& OutManifold) noexcept
{
	// Zero the caller's storage and then fill the fields ONE BY ONE. A whole-struct assignment
	// (`OutManifold = FContactManifold{}`) would copy the temporary's PADDING with it on MSVC, and the
	// Sandbox determinism gate compares two answers byte for byte -- so the padding has to be a value the
	// kernel owns (zero), not a value the caller's stack happened to hold.
	std::memset(static_cast<void*>(&OutManifold), 0, sizeof(OutManifold));
	OutManifold.Normal        = FVec3{ 0.0f, 1.0f, 0.0f };
	OutManifold.Separation    = 0.0f;
	OutManifold.ContactCount  = 0;
	OutManifold.EpaResultType = EEpaResultType::NoValidContact;
	OutManifold.GjkIterations = 0;
	OutManifold.EpaIterations = 0;

	const FGjkOutcome Gjk     = RunGjk(ShapeA, PositionA, RotationA, ShapeB, PositionB, RotationB);
	OutManifold.GjkIterations = static_cast<std::uint32_t>(Gjk.Iterations);

	FVec3          Normal      = Gjk.Normal;
	float          Penetration = 0.0f;
	EEpaResultType ResultType  = EEpaResultType::NoValidContact;

	if (Gjk.bIntersecting)
	{
		const FEpaOutcome Epa = RunEpa(ShapeA, PositionA, RotationA, ShapeB, PositionB, RotationB, Gjk);
		OutManifold.EpaIterations = static_cast<std::uint32_t>(Epa.Iterations);
		Normal      = (Epa.Normal.LengthSq() > KDegenerateSquaredLength) ? Epa.Normal : Gjk.Normal;
		Penetration = (std::max)(Epa.Penetration, 0.0f);
		ResultType  = Epa.ResultType;
	}
	else
	{
		OutManifold.Separation = Gjk.Distance;
		if (Gjk.Distance > KManifoldContactSlop)
		{
			// Genuinely apart: no manifold, and the caller reads `Separation`.
			OutManifold.Normal        = Gjk.Normal;
			OutManifold.EpaResultType = EEpaResultType::NoValidContact;
			return false;
		}
		// Touching within the slop: the GJK normal already IS the contact normal, and the depth is the
		// (tiny) overlap measured against the slop, never a negative number.
		ResultType  = EEpaResultType::Ok;
		Penetration = (std::max)(KManifoldContactSlop - Gjk.Distance, 0.0f);
	}

	if (!std::isfinite(Normal.X) || !std::isfinite(Normal.Y) || !std::isfinite(Normal.Z)
		|| Normal.LengthSq() <= KDegenerateSquaredLength)
	{
		Normal     = FVec3{ 0.0f, 1.0f, 0.0f };
		ResultType = EEpaResultType::Degenerate;
	}
	Normal = Normal.Normalized();

	OutManifold.Normal        = Normal;
	OutManifold.EpaResultType = ResultType;

	// ── reference face vs incident face ────────────────────────────────────────────────────────────
	//
	// WHY THE REFERENCE FACE'S OWN NORMAL WINS
	//   An EPA normal is the exact minimum-translation direction of the SMOOTH shapes, but it is only
	//   accurate to the polytope's tessellation: for a sphere resting on a box it comes out tilted by a
	//   few milliradians. Measuring a contact's depth on a plane tilted by that much over a 4 m face
	//   costs millimetres of depth error -- and, worse, a normal that changes every frame (jitter).
	//   When the reference shape has a real, PLANAR face (a box face, a flat hull face), that face's own
	//   normal is the exact answer, so it replaces the EPA normal for the whole manifold. A non-planar
	//   support cluster (a hull's curved corner) keeps the EPA normal.
	FVec3         FaceA[KMaxConvexHullVertices];
	FVec3         FaceB[KMaxConvexHullVertices];
	const float   Tolerance = (std::max)(1.0e-3f, 1.0e-3f * ShapeA.BoundingRadius)
		+ (std::max)(1.0e-3f, 1.0e-3f * ShapeB.BoundingRadius);
	std::uint32_t FaceACount = CollectSupportFace(ShapeA, PositionA, RotationA, Normal, Tolerance,
		std::span<FVec3>(FaceA, KMaxConvexHullVertices));
	std::uint32_t FaceBCount = CollectSupportFace(ShapeB, PositionB, RotationB, -Normal, Tolerance,
		std::span<FVec3>(FaceB, KMaxConvexHullVertices));

	// Derives the exact plane normal of a support polygon, or reports it as "not planar enough".
	const auto FacePlaneNormal = [](std::span<const FVec3> Face, const FVec3& Reference,
		float PlanarityTolerance, FVec3& OutNormal) -> bool
	{
		if (Face.size() < 3)
		{
			return false;
		}
		FVec3 Candidate = (Face[1] - Face[0]).Cross(Face[2] - Face[0]);
		if (Candidate.LengthSq() <= KDegenerateSquaredLength)
		{
			return false;
		}
		Candidate = Candidate.Normalized();
		if (Candidate.Dot(Reference) < 0.0f)
		{
			Candidate = -Candidate;
		}
		for (const FVec3& Point : Face)
		{
			if (std::fabs((Point - Face[0]).Dot(Candidate)) > PlanarityTolerance)
			{
				return false;
			}
		}
		OutNormal = Candidate;
		return true;
	};

	const bool bReferenceIsA = (FaceACount >= 3) || (FaceBCount < 3);
	const float PlanarityTolerance = (std::max)(1.0e-3f, 1.0e-3f * (std::max)(
		ShapeA.BoundingRadius, ShapeB.BoundingRadius));
	FVec3 ReferenceNormal = Normal;
	if (bReferenceIsA && FaceACount >= 3)
	{
		FVec3 FaceNormal;
		if (FacePlaneNormal(std::span<const FVec3>(FaceA, FaceACount), Normal, PlanarityTolerance,
				FaceNormal))
		{
			ReferenceNormal = FaceNormal;
		}
	}
	else if (!bReferenceIsA && FaceBCount >= 3)
	{
		FVec3 FaceNormal;
		if (FacePlaneNormal(std::span<const FVec3>(FaceB, FaceBCount), -Normal, PlanarityTolerance,
				FaceNormal))
		{
			ReferenceNormal = -FaceNormal; // B's outward face normal, expressed in A -> B terms
		}
	}

	if (ReferenceNormal.Dot(Normal) < 0.0f)
	{
		ReferenceNormal = Normal; // never let the refinement flip the manifold
	}
	Normal = ReferenceNormal;
	OutManifold.Normal = Normal;

	// Re-collect the incident face against the FINAL normal (the refinement can be a few milliradians).
	if (bReferenceIsA)
	{
		FaceACount = CollectSupportFace(ShapeA, PositionA, RotationA, Normal, Tolerance,
			std::span<FVec3>(FaceA, KMaxConvexHullVertices));
		FaceBCount = CollectSupportFace(ShapeB, PositionB, RotationB, -Normal, Tolerance,
			std::span<FVec3>(FaceB, KMaxConvexHullVertices));
	}
	else
	{
		FaceBCount = CollectSupportFace(ShapeB, PositionB, RotationB, -Normal, Tolerance,
			std::span<FVec3>(FaceB, KMaxConvexHullVertices));
		FaceACount = CollectSupportFace(ShapeA, PositionA, RotationA, Normal, Tolerance,
			std::span<FVec3>(FaceA, KMaxConvexHullVertices));
	}

	FIncidentPoint Candidates[KMaxConvexHullVertices];
	std::uint32_t  CandidateCount = 0;

	if (bReferenceIsA && FaceACount >= 3 && FaceBCount > 0)
	{
		// A owns a real face facing B: clip B's support face into A's side planes.
		CandidateCount = ClipIncidentAgainstReference(std::span<const FVec3>(FaceA, FaceACount), Normal,
			std::span<const FVec3>(FaceB, FaceBCount), KManifoldContactSlop,
			std::span<FIncidentPoint>(Candidates, KMaxConvexHullVertices));
	}
	else if (!bReferenceIsA && FaceBCount >= 3 && FaceACount > 0)
	{
		// B owns the face: same clip with the normal reversed, and the roles swapped back afterwards.
		CandidateCount = ClipIncidentAgainstReference(std::span<const FVec3>(FaceB, FaceBCount),
			-Normal, std::span<const FVec3>(FaceA, FaceACount), KManifoldContactSlop,
			std::span<FIncidentPoint>(Candidates, KMaxConvexHullVertices));
	}

	if (CandidateCount == 0)
	{
		// Two round shapes (or a face whose clip threw everything away): ONE point at the midpoint of the
		// witnesses. This is the only single-point path, and for a sphere / capsule it is the correct
		// answer -- a round contact genuinely is a point contact.
		const FVec3 Midpoint = (Gjk.WitnessA.LengthSq() > 0.0f || Gjk.WitnessB.LengthSq() > 0.0f)
			? ((Gjk.WitnessA + Gjk.WitnessB) * 0.5f)
			: ((PositionA + PositionB) * 0.5f);
		FVec3 AnchorA = Gjk.WitnessA;
		FVec3 AnchorB = Gjk.WitnessB;
		if ((AnchorA - AnchorB).LengthSq() <= KPointMergeToleranceSq)
		{
			AnchorA = SupportWorld(ShapeA, PositionA, RotationA, Normal);
			AnchorB = SupportWorld(ShapeB, PositionB, RotationB, -Normal);
		}
		if (Penetration <= 0.0f)
		{
			Penetration = (std::max)((AnchorA - AnchorB).Dot(Normal), 0.0f);
		}
		OutManifold.Points[0].Normal    = Normal;
		OutManifold.Points[0].Depth     = Penetration;
		OutManifold.Points[0].PointA    = AnchorA;
		OutManifold.Points[0].PointB    = AnchorB;
		OutManifold.Points[0].Position  = Midpoint;
		OutManifold.Points[0].FeatureId = 0;
		OutManifold.ContactCount        = 1;
		OutManifold.Separation          = 0.0f;
		return true;
	}

	const std::uint32_t ContactCount = SelectManifoldPoints(
		std::span<const FIncidentPoint>(Candidates, CandidateCount), Normal, bReferenceIsA,
		OutManifold.Points);
	OutManifold.ContactCount = ContactCount;
	if (ContactCount == 0)
	{
		OutManifold.Separation = Gjk.Distance;
		return false;
	}
	OutManifold.Separation = 0.0f;
	return true;
}

// ── mass properties ───────────────────────────────────────────────────────────────────────────

FMassProperties ComputeMassProperties(const FConvexShape& Shape, float Density,
	float RequestedMass) noexcept
{
	FMassProperties Result;
	const float     SafeDensity = (std::isfinite(Density) && Density > 0.0f) ? Density : 1000.0f;

	switch (Shape.ShapeType)
	{
	case EPhysicsShapeType::Box:
	{
		const float ExtentX = 2.0f * Shape.HalfExtents.X;
		const float ExtentY = 2.0f * Shape.HalfExtents.Y;
		const float ExtentZ = 2.0f * Shape.HalfExtents.Z;
		Result.Volume = ExtentX * ExtentY * ExtentZ;
		Result.Mass   = (RequestedMass > 0.0f) ? RequestedMass : (Result.Volume * SafeDensity);
		const float Factor = Result.Mass / 12.0f;
		Result.InertiaDiagonal = FVec3{ Factor * ((ExtentY * ExtentY) + (ExtentZ * ExtentZ)),
			Factor * ((ExtentX * ExtentX) + (ExtentZ * ExtentZ)),
			Factor * ((ExtentX * ExtentX) + (ExtentY * ExtentY)) };
		break;
	}
	case EPhysicsShapeType::Sphere:
	{
		const float R = Shape.Radius;
		Result.Volume = (4.0f / 3.0f) * KPi * R * R * R;
		Result.Mass   = (RequestedMass > 0.0f) ? RequestedMass : (Result.Volume * SafeDensity);
		const float Moment = 0.4f * Result.Mass * R * R;
		Result.InertiaDiagonal = FVec3{ Moment, Moment, Moment };
		break;
	}
	case EPhysicsShapeType::Capsule:
	{
		const float R              = Shape.Radius;
		const float Length         = 2.0f * Shape.HalfHeight;
		const float CylinderVolume = KPi * R * R * Length;
		const float SphereVolume   = (4.0f / 3.0f) * KPi * R * R * R;
		Result.Volume = CylinderVolume + SphereVolume;
		Result.Mass   = (RequestedMass > 0.0f) ? RequestedMass : (Result.Volume * SafeDensity);

		const float CylinderMass = (Result.Volume > 0.0f)
			? (Result.Mass * (CylinderVolume / Result.Volume))
			: Result.Mass;
		const float SphereMass = (std::max)(Result.Mass - CylinderMass, 0.0f);
		// The two caps' centroid sits `3r/8` off the sphere centre, hence the parallel-axis term.
		const float CapOffset  = Shape.HalfHeight + (0.375f * R);
		const float AxisMoment = (0.5f * CylinderMass * R * R) + (0.4f * SphereMass * R * R);
		const float SideMoment = (CylinderMass * (((3.0f * R * R) + (Length * Length)) / 12.0f))
			+ (SphereMass * ((0.4f * R * R) + (CapOffset * CapOffset)));
		Result.InertiaDiagonal = FVec3{ SideMoment, AxisMoment, SideMoment };
		break;
	}
	case EPhysicsShapeType::ConvexHull:
	default:
	{
		const FVec3 Extent = Shape.BoundsMax - Shape.BoundsMin;
		// A hull has no face list here, so its VOLUME is the documented AABB half-fill estimate; the inertia
		// comes from the actual vertex cloud, which is what the solver consumes.
		Result.Volume = 0.5f * Extent.X * Extent.Y * Extent.Z;
		Result.Mass   = (RequestedMass > 0.0f) ? RequestedMass : (Result.Volume * SafeDensity);
		const float PerVertexMass = (Shape.VertexCount > 0)
			? (Result.Mass / static_cast<float>(Shape.VertexCount))
			: 0.0f;
		FVec3 Diagonal{};
		for (std::uint32_t Index = 0; Index < Shape.VertexCount; ++Index)
		{
			const FVec3& Point    = Shape.Vertices[Index];
			const float  LengthSq = Point.LengthSq();
			Diagonal.X += PerVertexMass * (LengthSq - (Point.X * Point.X));
			Diagonal.Y += PerVertexMass * (LengthSq - (Point.Y * Point.Y));
			Diagonal.Z += PerVertexMass * (LengthSq - (Point.Z * Point.Z));
		}
		Result.InertiaDiagonal = Diagonal;
		break;
	}
	}

	if (!(Result.Mass > 0.0f) || !std::isfinite(Result.Mass))
	{
		Result.Mass = 1.0f;
	}
	const float Floor = 1.0e-6f * Result.Mass;
	Result.InertiaDiagonal.X = (std::max)(Result.InertiaDiagonal.X, Floor);
	Result.InertiaDiagonal.Y = (std::max)(Result.InertiaDiagonal.Y, Floor);
	Result.InertiaDiagonal.Z = (std::max)(Result.InertiaDiagonal.Z, Floor);
	return Result;
}

} // namespace Maho::PhysicsNarrowPhase
