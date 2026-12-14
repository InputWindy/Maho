/// @file
/// @brief Analytic translation-only casts in relative coordinates. All intermediate
/// vectors are double to preserve small features and long segment parameterization.
#pragma once

#include <GameWorld/SimulationSpatialTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace Maho::Simulation::SpatialDetail
{

using V = FVec3d;
using Box = FBox3d;

[[nodiscard]] constexpr V Cross(V A, V B) noexcept
{
	return { A.Y * B.Z - A.Z * B.Y, A.Z * B.X - A.X * B.Z, A.X * B.Y - A.Y * B.X };
}

[[nodiscard]] constexpr double Axis(V A, int I) noexcept
{
	return I == 0 ? A.X : (I == 1 ? A.Y : A.Z);
}

[[nodiscard]] inline Box Bounds(const FSpatialShape& Shape) noexcept
{
	Box Result(V::FromFloat(Shape.A), V::FromFloat(Shape.B));
	if (Shape.Type == ESpatialShapeType::Triangle)
	{
		const V B = Result.Max;
		const V C = V::FromFloat(Shape.C);
		Result.Max = Result.Min;
		Result.Encapsulate({ B, B });
		Result.Encapsulate({ C, C });
	}
	return Result;
}

[[nodiscard]] inline bool Usable(const FSpatialShape& Shape) noexcept
{
	const V A = V::FromFloat(Shape.A), B = V::FromFloat(Shape.B);
	if (!Shape.Id.IsValid() || !A.IsFinite() || !B.IsFinite())
	{
		return false;
	}
	if (Shape.Type == ESpatialShapeType::Box)
	{
		return A.X < B.X && A.Y < B.Y && A.Z < B.Z;
	}
	const V C = V::FromFloat(Shape.C);
	return Shape.Type == ESpatialShapeType::Triangle && C.IsFinite() && Cross(B - A, C - A).LengthSq() > 0.0;
}

/// Segment against expanded slabs. Chaos/Public/Chaos/AABB.h:216-261 (UE 5.6).
/// Broad-phase only for rounded casts: expansion by radius includes empty corners.
struct FSegment
{
	V Start;
	V Delta;
	V Extent;

	[[nodiscard]] double Entry(const Box& B, int* FaceAxis = nullptr) const noexcept
	{
		double Lo = 0.0, Hi = 1.0;
		for (int I = 0; I < 3; ++I)
		{
			const double A = Axis(B.Min - Start - Extent, I);
			const double Z = Axis(B.Max - Start + Extent, I);
			const double D = Axis(Delta, I);
			if (D == 0.0)
			{
				if (A > 0.0 || Z < 0.0)
				{
					return 2.0;
				}
				continue;
			}
			const double Near = (D > 0.0 ? A : Z) / D;
			if (Near > Lo)
			{
				Lo = Near;
				if (FaceAxis)
				{
					*FaceAxis = I;
				}
			}
			Hi = (std::min)(Hi, (D > 0.0 ? Z : A) / D);
			if (Hi < Lo)
			{
				return 2.0;
			}
		}
		return Lo;
	}
};

struct FContact
{
	double Time = std::numeric_limits<double>::infinity();
	double Depth = 0.0;
	V Normal{};
	V Point{};
};

/// Minkowski sum with the upright capsule's centre segment. A box stays a box;
/// a triangle becomes a triangular prism (possibly flat). A face uses the basis
/// (B-A,C-A). For quads the fourth corner is B+C-A. Mapping a contact through
/// the same affine weights recovers a point on the original, unexpanded obstacle.
struct FVertex
{
	V P;
	V Source;
};
struct FFace
{
	int A, B, C, Opposite;
	bool bTriangle;
};
struct FEdge
{
	int A, B;
};

/// First entry into a sphere, or into a cylinder after projection perpendicular
/// to the edge. UE 5.6 Chaos/Public/Chaos/Capsule.h:239-324. Use closest approach
/// instead of subtracting two large squared distances in the discriminant.
[[nodiscard]] inline double RoundEntry(V Offset, V Motion, double RadiusSq) noexcept
{
	const double SpeedSq = Motion.LengthSq();
	if (SpeedSq == 0.0)
	{
		return std::numeric_limits<double>::infinity();
	}
	const double T = -Offset.Dot(Motion) / SpeedSq;
	const double Gap = RadiusSq - (Offset + Motion * T).LengthSq();
	return Gap < 0.0 ? std::numeric_limits<double>::infinity() : T - std::sqrt(Gap / SpeedSq);
}

/// Boundary of a convex polytope offset by a sphere: shifted faces, edge
/// cylinders and vertex spheres. UE 5.6 Chaos/Private/Chaos/AABB.cpp:112-263
/// (rounded box). The same feature union works for the prism, with no marching.
template<std::size_t N, std::size_t F, std::size_t E>
[[nodiscard]] FContact CastHull(const FSegment& Path, double Radius,
	const FVertex (&Vertices)[N], const FFace (&Faces)[F], const FEdge (&Edges)[E], bool bFlat) noexcept
{
	FContact Best;
	double DistanceSq = std::numeric_limits<double>::infinity();
	V Closest{}, Witness{}, ClosestNormal{};
	bool bInterior = !bFlat;

	const auto Consider = [&](V Relative, V Point, V Normal)
	{
		const double D = Relative.LengthSq();
		if (D < DistanceSq)
		{
			DistanceSq = D;
			Closest = Relative;
			Witness = Point;
			ClosestNormal = Normal;
		}
	};
	for (const FFace& Face : Faces)
	{
		const auto& A = Vertices[Face.A];
		const auto& B = Vertices[Face.B];
		const auto& C = Vertices[Face.C];
		const V U = B.P - A.P, W = C.P - A.P;
		const V Plane = Cross(U, W);
		const double AreaSq = Plane.LengthSq();
		if (AreaSq == 0.0)
		{
			continue;
		}
		V Normal = Plane / std::sqrt(AreaSq);
		const V FromA = Path.Start - A.P;
		const double Side = bFlat ? 0.0 : (Vertices[Face.Opposite].P - A.P).Dot(Normal);
		if (Side > 0.0 || (bFlat && (FromA.Dot(Normal) < 0.0 ||
			(FromA.Dot(Normal) == 0.0 && Path.Delta.Dot(Normal) > 0.0))))
		{
			Normal = -Normal;
		}
		const double Distance = FromA.Dot(Normal);
		bInterior = bInterior && !bFlat && Distance <= 0.0;
		const auto Project = [&](V Point, V& Source)
		{
			const double X = Cross(Point, W).Dot(Plane) / AreaSq;
			const double Y = Cross(U, Point).Dot(Plane) / AreaSq;
			if (X < 0.0 || Y < 0.0 || X > 1.0 || Y > 1.0 || (Face.bTriangle && X + Y > 1.0))
			{
				return false;
			}
			Source = A.Source + (B.Source - A.Source) * X + (C.Source - A.Source) * Y;
			return true;
		};
		V Point;
		if (Project(FromA, Point))
		{
			Consider(-Normal * Distance, Point, Normal);
		}
		const double Speed = Path.Delta.Dot(Normal);
		if (Speed < 0.0)
		{
			const double T = (Radius - Distance) / Speed;
			if (T >= 0.0 && T <= 1.0 && T < Best.Time && Project(FromA + Path.Delta * T, Point))
			{
				Best = { T, 0.0, Normal, Point };
			}
		}
	}

	const double RadiusSq = Radius * Radius;
	for (const FEdge& Edge : Edges)
	{
		const auto& A = Vertices[Edge.A];
		const auto& B = Vertices[Edge.B];
		const V D = B.P - A.P;
		const double LengthSq = D.LengthSq();
		if (LengthSq == 0.0)
		{
			continue;
		}
		const V Offset = Path.Start - A.P;
		const double StartAlong = Offset.Dot(D) / LengthSq;
		const double Alpha = std::clamp(StartAlong, 0.0, 1.0);
		Consider(D * Alpha - Offset, A.Source + (B.Source - A.Source) * Alpha, {});
		if (Radius == 0.0)
		{
			continue;
		}
		const double Rate = Path.Delta.Dot(D) / LengthSq;
		const V Radial = Offset - D * StartAlong;
		const V Velocity = Path.Delta - D * Rate;
		const double T = RoundEntry(Radial, Velocity, RadiusSq);
		if (T >= 0.0 && T <= 1.0 && T < Best.Time)
		{
			const double Along = StartAlong + Rate * T;
			if (Along >= 0.0 && Along <= 1.0)
			{
				Best = { T, 0.0, (Radial + Velocity * T).Normalized(),
					A.Source + (B.Source - A.Source) * Along };
			}
		}
	}
	if (bInterior || DistanceSq <= RadiusSq)
	{
		const double Distance = std::sqrt(DistanceSq);
		const double Depth = Radius + (bInterior ? Distance : -Distance);
		const V Normal = Distance > 0.0
			? Closest * ((bInterior ? 1.0 : -1.0) / Distance) : ClosestNormal;
		// A moving tangent or a separating surface cannot block motion along a convex shape.
		if (Depth == 0.0 && Path.Delta.LengthSq() > 0.0 && Normal.Dot(Path.Delta) >= 0.0)
		{
			return {};
		}
		return { 0.0, Depth, Normal, Witness };
	}
	if (Radius > 0.0)
	{
		for (const auto& Vertex : Vertices)
		{
			const V Offset = Path.Start - Vertex.P;
			const double T = RoundEntry(Offset, Path.Delta, RadiusSq);
			if (T >= 0.0 && T <= 1.0 && T < Best.Time)
			{
				Best = { T, 0.0, (Offset + Path.Delta * T).Normalized(), Vertex.Source };
			}
		}
	}
	return Best;
}

[[nodiscard]] inline FContact Cast(const FSegment& Path, const FSpatialShape& Shape,
	double Radius, double HalfSegment, double Entry, int FaceAxis) noexcept
{
	const V A = V::FromFloat(Shape.A);
	const V B = V::FromFloat(Shape.B);
	const V Offset{ 0, HalfSegment, 0 };
	if (Shape.Type == ESpatialShapeType::Triangle)
	{
		const V C = V::FromFloat(Shape.C);
		const FVertex Vertices[] = {
			{ A - Offset, A }, { B - Offset, B }, { C - Offset, C },
			{ A + Offset, A }, { B + Offset, B }, { C + Offset, C }
		};
		constexpr FFace Faces[] = { {0,1,2,3,true}, {3,4,5,0,true},
			{0,1,3,2,false}, {1,2,4,0,false}, {2,0,5,1,false} };
		constexpr FEdge Edges[] = { {0,1},{1,2},{2,0}, {3,4},{4,5},{5,3}, {0,3},{1,4},{2,5} };
		return CastHull(Path, Radius, Vertices, Faces, Edges,
			HalfSegment == 0.0 || Cross(B - A, C - A).Y == 0.0);
	}
	// Reuse the slab entry on planar patches. Inside the expanded slabs, use
	// the signed box distance and nearest face (Chaos/Public/Chaos/AABB.h:165-213).
	const V Min = A - Offset, Max = B + Offset;
	constexpr V AxisVectors[] = { {1,0,0}, {0,1,0}, {0,0,1} };
	const auto Source = [&](V P)
	{
		return V{ std::clamp(P.X, A.X, B.X), std::clamp(P.Y, A.Y, B.Y), std::clamp(P.Z, A.Z, B.Z) };
	};
	if (Entry > 0.0)
	{
		const V Center = Path.Start + Path.Delta * Entry;
		const V Normal = AxisVectors[FaceAxis] * (Axis(Path.Delta, FaceAxis) > 0.0 ? -1.0 : 1.0);
		bool bOnFace = true;
		for (int I = 0; I < 3; ++I)
		{
			if (I != FaceAxis && (Axis(Center, I) < Axis(Min, I) || Axis(Center, I) > Axis(Max, I)))
			{
				bOnFace = false;
			}
		}
		if (bOnFace || Radius == 0.0)
		{
			return { Entry, 0.0, Normal, Source(Center - Normal * Radius) };
		}
	}
	else
	{
		const V P = Path.Start;
		const V Closest{ std::clamp(P.X, Min.X, Max.X), std::clamp(P.Y, Min.Y, Max.Y),
			std::clamp(P.Z, Min.Z, Max.Z) };
		const V Separation = P - Closest;
		if (Separation.LengthSq() <= Radius * Radius)
		{
			const double Distance = Separation.Length();
			double Depth = Radius - Distance;
			V Normal;
			if (Distance > 0.0)
			{
				Normal = Separation / Distance;
			}
			else
			{
				Depth = std::numeric_limits<double>::infinity();
				for (int I = 0; I < 3; ++I)
				{
					const double Low = Axis(P - Min, I), High = Axis(Max - P, I);
					const double D = Radius + (std::min)(Low, High);
					const V Out = Low <= High ? -AxisVectors[I] : AxisVectors[I];
					// At a sharp edge every active plane has to be entered.
					if (D == 0.0 && Path.Delta.LengthSq() > 0.0 && Out.Dot(Path.Delta) >= 0.0)
					{
						return {};
					}
					if (D < Depth)
					{
						Normal = Out;
						Depth = D;
					}
				}
			}
			if (Depth == 0.0 && Path.Delta.LengthSq() > 0.0 && Normal.Dot(Path.Delta) >= 0.0)
			{
				return {};
			}
			return { 0.0, Depth, Normal, Source(P + Normal * (Depth - Radius)) };
		}
	}

	// The expanded slab was struck outside its face. Test the rounded features.
	FVertex Vertices[8];
	for (int I = 0; I < 8; ++I)
	{
		const V Corner{ (I & 1) ? B.X : A.X, (I & 2) ? B.Y : A.Y, (I & 4) ? B.Z : A.Z };
		Vertices[I] = { Corner + ((I & 2) ? Offset : -Offset), Corner };
	}
	constexpr FFace Faces[] = { {0,2,4,1,false}, {1,3,5,0,false}, {0,1,4,2,false},
		{2,3,6,0,false}, {0,1,2,4,false}, {4,5,6,0,false} };
	constexpr FEdge Edges[] = { {0,1},{2,3},{4,5},{6,7}, {0,2},{1,3},{4,6},{5,7},
		{0,4},{1,5},{2,6},{3,7} };
	return CastHull(Path, Radius, Vertices, Faces, Edges, false);
}

/// Sutherland-Hodgman convex clipping, adapted from 4743f94
/// Plugins/World/Physics/Private/PhysicsNarrowPhase.cpp:1162-1198.
/// Four near-plane corners clipped by six slabs can have at most ten vertices.
struct FPolygon
{
	std::array<V, 10> Points{};
	std::size_t Count = 0;

	void Clip(V Anchor, V Normal) noexcept
	{
		if (Count == 0)
		{
			return;
		}
		FPolygon Out;
		V Prev = Points[Count - 1];
		double D0 = (Prev - Anchor).Dot(Normal);
		for (std::size_t I = 0; I < Count; ++I)
		{
			const V Cur = Points[I];
			const double D1 = (Cur - Anchor).Dot(Normal);
			if ((D0 > 0.0 && D1 < 0.0) || (D0 < 0.0 && D1 > 0.0))
			{
				Out.Points[Out.Count++] = Prev + (Cur - Prev) * (D0 / (D0 - D1));
			}
			if (D1 <= 0.0)
			{
				Out.Points[Out.Count++] = Cur;
			}
			Prev = Cur;
			D0 = D1;
		}
		*this = Out;
	}
};

/// Clip the rectangle to an AABB, or a triangle to the rectangle's four side
/// planes and intersect its remaining polygon with the rectangle's plane.
[[nodiscard]] inline FContact NearPlane(const FSpatialShape& Shape, V Origin, V U, V W) noexcept
{
	const V A = V::FromFloat(Shape.A), B = V::FromFloat(Shape.B);
	const V N = Cross(U, W).Normalized();
	if (Shape.Type == ESpatialShapeType::Box)
	{
		FPolygon P{ { Origin - U - W, Origin + U - W, Origin + U + W, Origin - U + W }, 4 };
		for (const V AxisVector : { V{1,0,0}, V{0,1,0}, V{0,0,1} })
		{
			P.Clip(A, -AxisVector);
			P.Clip(B, AxisVector);
		}
		return P.Count > 0 ? FContact{ 0, 0, N, P.Points.front() } : FContact{};
	}
	const V C = V::FromFloat(Shape.C);
	FPolygon P{ { A, B, C }, 3 };
	const V X = Cross(W, N), Y = Cross(N, U);
	P.Clip(Origin + U, X);
	P.Clip(Origin - U, -X);
	P.Clip(Origin + W, Y);
	P.Clip(Origin - W, -Y);
	if (P.Count > 0)
	{
		V Prev = P.Points[P.Count - 1];
		double D0 = (Prev - Origin).Dot(N);
		for (std::size_t I = 0; I < P.Count; ++I)
		{
			const V Cur = P.Points[I];
			const double D1 = (Cur - Origin).Dot(N);
			if (D1 == 0.0 || (D1 < 0.0) != (D0 < 0.0))
			{
				const V Point = D1 == 0.0 ? Cur : Prev + (Cur - Prev) * (D0 / (D0 - D1));
				return { 0, 0, Cross(B - A, C - A).Normalized(), Point };
			}
			Prev = Cur;
			D0 = D1;
		}
	}
	return {};
}

} // namespace Maho::Simulation::SpatialDetail
