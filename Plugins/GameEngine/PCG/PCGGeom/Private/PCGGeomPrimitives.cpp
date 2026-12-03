/// @file
/// @brief The hard-surface primitive half of `IPCGGeomService`: box, rounded box, cylinder/cone,
///        sphere, Catmull-Rom tube, oriented strut and lathe (body of revolution).
///
/// Every builder follows the same three-step shape, which is why the whole file is uniform:
///   1. emit positions + EXPLICIT normals + world-scale UVs with the outward winding,
///   2. hand the mesh to `Detail::FinalizeMesh` (which derives the Mikk tangent frame),
///   3. return it -- no builder ever touches a tangent by hand.
///
/// Winding is derived, never guessed: for a surface `P(s, t)` the quad order `(s then t)` produces the
/// normal `cross(dP/ds, dP/dt)`, and each primitive below states which parameter pair that is. The
/// sandbox proves the result the only way that cannot lie: it integrates the signed volume of every
/// closed primitive and requires it to be strictly positive.
#include "PCGGeomInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGGeom
{

namespace
{

using Maho::PCGGeom::Detail::AppendQuad;
using Maho::PCGGeom::Detail::AppendTriangle;
using Maho::PCGGeom::Detail::AppendVertex;
using Maho::PCGGeom::Detail::BuildBasis;
using Maho::PCGGeom::Detail::FinalizeMesh;
using Maho::PCGGeom::Detail::IsFinite3;
using Maho::PCGGeom::Detail::KSmoothAngleCosine;
using Maho::PCGGeom::Detail::SafeUnit;

/// @brief A positive, finite size (a zero or hostile dimension becomes one tenth of a millimetre).
[[nodiscard]] float PositiveSize(float Value) noexcept
{
	return std::max(std::isfinite(Value) ? Value : 0.0f, 1.0e-4f);
}

/// @brief A non-negative, finite radius (`0` is legal: a cone tip or a collapsed ring).
[[nodiscard]] float NonNegative(float Value) noexcept
{
	return std::max(std::isfinite(Value) ? Value : 0.0f, 0.0f);
}

/// @brief The half extent of an axis-aligned box along a unit axis direction.
[[nodiscard]] float HalfExtentAlong(const FVec3& UnitAxis, const FVec3& HalfSize) noexcept
{
	return std::fabs(UnitAxis.X) * HalfSize.X + std::fabs(UnitAxis.Y) * HalfSize.Y
		+ std::fabs(UnitAxis.Z) * HalfSize.Z;
}

/// @brief Applies a PURE ROTATION plus a translation in place (determinant `+1`, so winding survives).
void ApplyRigidTransform(FPCGMeshData& Mesh, const FMat4& Rotation, const FVec3& Translation) noexcept
{
	for (FVec3& Position : Mesh.Positions)
	{
		const FVec4 Rotated = Rotation * FVec4{ Position, 0.0f };
		Position = FVec3{ Rotated.X, Rotated.Y, Rotated.Z } + Translation;
	}
	for (FVec3& Normal : Mesh.Normals)
	{
		const FVec4 Rotated = Rotation * FVec4{ Normal, 0.0f };
		Normal = FVec3{ Rotated.X, Rotated.Y, Rotated.Z };
	}
	for (FVec4& Tangent : Mesh.Tangents)
	{
		const FVec4 Rotated = Rotation * FVec4{ Tangent.X, Tangent.Y, Tangent.Z, 0.0f };
		Tangent = FVec4{ Rotated.X, Rotated.Y, Rotated.Z, Tangent.W };
	}
}

/// @brief The six box faces as `(outward normal, in-plane tangent)` pairs; `B = N x T` completes them.
struct FBoxFace
{
	FVec3 Normal;
	FVec3 Tangent;
};

constexpr FBoxFace KBoxFaces[6] = {
	{ { 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, -1.0f } },
	{ { -1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } },
	{ { 0.0f, 1.0f, 0.0f }, { 1.0f, 0.0f, 0.0f } },
	{ { 0.0f, -1.0f, 0.0f }, { 1.0f, 0.0f, 0.0f } },
	{ { 0.0f, 0.0f, 1.0f }, { 1.0f, 0.0f, 0.0f } },
	{ { 0.0f, 0.0f, -1.0f }, { -1.0f, 0.0f, 0.0f } },
};

/// @brief One sampled centreline point of a Catmull-Rom tube sweep.
struct FTubeSample
{
	FVec3 Position{};
	float ArcLength = 0.0f;
};

/// @brief One ring of a lathe: a radius/height on the profile plus the normal of the surface there.
struct FLatheRing
{
	float Radius = 0.0f;
	float Height = 0.0f;
	float NormalR = 1.0f;
	float NormalH = 0.0f;
	float Arc = 0.0f;
	bool bHardEdge = false;
};

} // namespace

// ── box ─────────────────────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeBox(float Width, float Height, float Depth,
	EPCGPivotType Pivot) const
{
	const float W = PositiveSize(Width);
	const float H = PositiveSize(Height);
	const float D = PositiveSize(Depth);
	const FVec3 HalfSize{ W * 0.5f, H * 0.5f, D * 0.5f };
	const float PivotY = (Pivot == EPCGPivotType::Bottom) ? HalfSize.Y : 0.0f;

	FPCGMeshData Mesh;
	Mesh.Positions.reserve(24);
	Mesh.Normals.reserve(24);
	Mesh.UV0.reserve(24);
	Mesh.Indices.reserve(36);

	for (const FBoxFace& Face : KBoxFaces)
	{
		const FVec3 Normal = Face.Normal;
		const FVec3 Tangent = Face.Tangent;
		const FVec3 Bitangent = Normal.Cross(Tangent); // (T, B, N) right-handed -> the quad is outward

		const float HalfT = HalfExtentAlong(Tangent, HalfSize);
		const float HalfB = HalfExtentAlong(Bitangent, HalfSize);
		const FVec3 Center = Normal * HalfExtentAlong(Normal, HalfSize) + FVec3{ 0.0f, PivotY, 0.0f };

		const FVec3 Corners[4] = {
			Center - Tangent * HalfT - Bitangent * HalfB,
			Center + Tangent * HalfT - Bitangent * HalfB,
			Center + Tangent * HalfT + Bitangent * HalfB,
			Center - Tangent * HalfT + Bitangent * HalfB,
		};

		std::uint32_t CornerIndices[4] = { 0u, 0u, 0u, 0u };
		for (int Corner = 0; Corner < 4; ++Corner)
		{
			const FVec3& Position = Corners[Corner];
			const FVec2 UV{ Position.Dot(Tangent), Position.Dot(Bitangent) };
			CornerIndices[Corner] = AppendVertex(Mesh, Position, Normal, UV);
		}
		AppendQuad(Mesh, CornerIndices[0], CornerIndices[1], CornerIndices[2], CornerIndices[3]);
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

// ── rounded (bevelled) box ──────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeBeveledBox(float Width, float Height, float Depth,
	float BevelRadius, EPCGPivotType Pivot) const
{
	const float W = PositiveSize(Width);
	const float H = PositiveSize(Height);
	const float D = PositiveSize(Depth);

	const float Requested = std::isfinite(BevelRadius) ? BevelRadius : 0.0f;
	if (!(Requested > 1.0e-4f))
	{
		return MakeBox(W, H, D, Pivot); // an unbevelled box IS the rounded box with a zero radius
	}

	// A radius that eats more than half of the smallest dimension has no arclength left to live on.
	const float Radius = std::min(Requested, 0.49f * std::min({ W, H, D }));
	const FVec3 HalfSize{ W * 0.5f, H * 0.5f, D * 0.5f };
	const FVec3 InnerHalf{ std::max(HalfSize.X - Radius, 1.0e-4f),
		std::max(HalfSize.Y - Radius, 1.0e-4f), std::max(HalfSize.Z - Radius, 1.0e-4f) };
	const float PivotY = (Pivot == EPCGPivotType::Bottom) ? HalfSize.Y : 0.0f;

	// Four cells per face is the sweet spot: the flat centre, the three rounded bands and the corner
	// patch are each represented, and the face centre lands EXACTLY on the bounding plane (so the
	// bounding box of a bevelled box is still exactly Width x Height x Depth).
	constexpr int KSubdivisions = 4;
	constexpr int KGridSize = KSubdivisions + 1;

	FPCGMeshData Mesh;
	Mesh.Positions.reserve(6u * static_cast<std::size_t>(KGridSize) * static_cast<std::size_t>(KGridSize));
	Mesh.Normals.reserve(Mesh.Positions.capacity());

	for (const FBoxFace& Face : KBoxFaces)
	{
		const FVec3 Normal = Face.Normal;
		const FVec3 Tangent = Face.Tangent;
		const FVec3 Bitangent = Normal.Cross(Tangent);
		const float HalfT = HalfExtentAlong(Tangent, HalfSize);
		const float HalfB = HalfExtentAlong(Bitangent, HalfSize);
		const FVec3 Center = Normal * HalfExtentAlong(Normal, HalfSize) + FVec3{ 0.0f, PivotY, 0.0f };

		std::uint32_t Grid[KGridSize][KGridSize] = {};
		for (int Row = 0; Row < KGridSize; ++Row)
		{
			const float FractionB = static_cast<float>(Row) / static_cast<float>(KSubdivisions);
			const float AlongB = -HalfB + (2.0f * HalfB) * FractionB;
			for (int Column = 0; Column < KGridSize; ++Column)
			{
				const float FractionT = static_cast<float>(Column) / static_cast<float>(KSubdivisions);
				const float AlongT = -HalfT + (2.0f * HalfT) * FractionT;
				const FVec3 OnPlane = Center + Tangent * AlongT + Bitangent * AlongB;

				// Clamp onto the inner box, then push back out by the radius: the exact rounded solid.
				const FVec3 Clamped{ std::clamp(OnPlane.X, -InnerHalf.X, InnerHalf.X),
					std::clamp(OnPlane.Y, -InnerHalf.Y, InnerHalf.Y),
					std::clamp(OnPlane.Z, -InnerHalf.Z, InnerHalf.Z) };
				const FVec3 RoundedNormal = SafeUnit(OnPlane - Clamped, Normal);
				const FVec3 Position = Clamped + RoundedNormal * Radius;
				const FVec2 UV{ Position.Dot(Tangent), Position.Dot(Bitangent) };

				Grid[Row][Column] = AppendVertex(Mesh, Position, RoundedNormal, UV);
			}
		}

		for (int Row = 0; Row < KSubdivisions; ++Row)
		{
			for (int Column = 0; Column < KSubdivisions; ++Column)
			{
				AppendQuad(Mesh, Grid[Row][Column], Grid[Row][Column + 1], Grid[Row + 1][Column + 1],
					Grid[Row + 1][Column]);
			}
		}
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

// ── cylinder / cone ────────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeCylinder(float RadiusTop, float RadiusBottom, float Height,
	std::uint32_t RadialSegments, bool bOpenEnded, EPCGPivotType Pivot, EPCGAxisType Axis) const
{
	const float RadiusAtTop = NonNegative(RadiusTop);
	const float RadiusAtBottom = NonNegative(RadiusBottom);
	const float H = PositiveSize(Height);
	const int Segments = static_cast<int>(std::max<std::uint32_t>(RadialSegments, 3u));
	const float Y0 = (Pivot == EPCGPivotType::Bottom) ? 0.0f : (H * -0.5f);
	const float Y1 = Y0 + H;
	const float Slope = (RadiusAtTop - RadiusAtBottom) / H; // the outward normal's Y component is -Slope
	const float AverageRadius = (RadiusAtTop + RadiusAtBottom) * 0.5f;

	FPCGMeshData Mesh;

	// ── side wall: the profile direction (bottom -> top) is `s`, the circumference is `t`, and the
	//    quad order (s then t) yields `cross(ds, dt)`, which points OUT of the solid.
	const float RingHeights[2] = { Y0, Y1 };
	const float RingRadii[2] = { RadiusAtBottom, RadiusAtTop };

	std::vector<std::uint32_t> SideIndices[2];
	for (int Ring = 0; Ring < 2; ++Ring)
	{
		const float Radius = RingRadii[Ring];
		const float Y = RingHeights[Ring];
		if (Radius <= 1.0e-6f)
		{
			// A collapsed ring is a single apex: the quads that reference it degenerate into the
			// triangles a cone tip needs, and `AppendTriangle` drops the zero-area remainder.
			const FVec3 ApexNormal{ 0.0f, (Ring == 1) ? 1.0f : -1.0f, 0.0f };
			const std::uint32_t Apex = AppendVertex(Mesh, FVec3{ 0.0f, Y, 0.0f }, ApexNormal, FVec2{});
			SideIndices[Ring].assign(static_cast<std::size_t>(Segments) + 1u, Apex);
			continue;
		}
		SideIndices[Ring].reserve(static_cast<std::size_t>(Segments) + 1u);
		for (int Segment = 0; Segment <= Segments; ++Segment)
		{
			const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Segments));
			const float Cos = std::cos(Theta);
			const float Sin = std::sin(Theta);
			const FVec3 Position{ Radius * Cos, Y, Radius * Sin };
			const FVec3 Normal = SafeUnit(FVec3{ Cos, -Slope, Sin });
			const FVec2 UV{ Theta * AverageRadius, Y - Y0 };
			SideIndices[Ring].push_back(AppendVertex(Mesh, Position, Normal, UV));
		}
	}

	for (int Segment = 0; Segment < Segments; ++Segment)
	{
		const auto SegmentIndex = static_cast<std::size_t>(Segment);
		AppendQuad(Mesh, SideIndices[0][SegmentIndex], SideIndices[1][SegmentIndex],
			SideIndices[1][SegmentIndex + 1u], SideIndices[0][SegmentIndex + 1u]);
	}

	// ── caps: flat normals, so each cap owns its own ring of vertices.
	if (!bOpenEnded)
	{
		if (RadiusAtBottom > 1.0e-6f)
		{
			std::vector<std::uint32_t> Cap;
			Cap.reserve(static_cast<std::size_t>(Segments) + 1u);
			for (int Segment = 0; Segment <= Segments; ++Segment)
			{
				const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Segments));
				const FVec3 Position{ RadiusAtBottom * std::cos(Theta), Y0,
					RadiusAtBottom * std::sin(Theta) };
				Cap.push_back(AppendVertex(Mesh, Position, FVec3{ 0.0f, -1.0f, 0.0f },
					FVec2{ Position.X, Position.Z }));
			}
			const std::uint32_t Center = AppendVertex(Mesh, FVec3{ 0.0f, Y0, 0.0f },
				FVec3{ 0.0f, -1.0f, 0.0f }, FVec2{});
			for (int Segment = 0; Segment < Segments; ++Segment)
			{
				AppendTriangle(Mesh, Center, Cap[static_cast<std::size_t>(Segment)],
					Cap[static_cast<std::size_t>(Segment) + 1u]);
			}
		}
		if (RadiusAtTop > 1.0e-6f)
		{
			std::vector<std::uint32_t> Cap;
			Cap.reserve(static_cast<std::size_t>(Segments) + 1u);
			for (int Segment = 0; Segment <= Segments; ++Segment)
			{
				const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Segments));
				const FVec3 Position{ RadiusAtTop * std::cos(Theta), Y1, RadiusAtTop * std::sin(Theta) };
				Cap.push_back(AppendVertex(Mesh, Position, FVec3{ 0.0f, 1.0f, 0.0f },
					FVec2{ Position.X, -Position.Z }));
			}
			const std::uint32_t Center = AppendVertex(Mesh, FVec3{ 0.0f, Y1, 0.0f },
				FVec3{ 0.0f, 1.0f, 0.0f }, FVec2{});
			for (int Segment = 0; Segment < Segments; ++Segment)
			{
				AppendTriangle(Mesh, Center, Cap[static_cast<std::size_t>(Segment) + 1u],
					Cap[static_cast<std::size_t>(Segment)]);
			}
		}
	}

	FinalizeMesh(Mesh);
	RotateOntoAxis(Mesh, Axis);
	return Mesh;
}

// ── sphere ────────────────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeSphere(float Radius, std::uint32_t WidthSegments,
	std::uint32_t HeightSegments) const
{
	const float R = PositiveSize(Radius);
	const int Around = static_cast<int>(std::max<std::uint32_t>(WidthSegments, 3u));
	const int Rows = static_cast<int>(std::max<std::uint32_t>(HeightSegments, 2u));

	FPCGMeshData Mesh;
	std::vector<std::vector<std::uint32_t>> RowIndices(static_cast<std::size_t>(Rows) + 1u);

	for (int Row = 0; Row <= Rows; ++Row)
	{
		const float Phi = KPi * (static_cast<float>(Row) / static_cast<float>(Rows));
		const float RingRadius = R * std::sin(Phi);

		if (Row == 0 || Row == Rows)
		{
			// A pole is ONE vertex shared by the whole fan: no degenerate triangle is ever emitted.
			const FVec3 PoleNormal{ 0.0f, (Row == 0) ? 1.0f : -1.0f, 0.0f };
			const std::uint32_t Pole = AppendVertex(Mesh, PoleNormal * R, PoleNormal, FVec2{ 0.0f, Phi * R });
			RowIndices[static_cast<std::size_t>(Row)].assign(static_cast<std::size_t>(Around) + 1u, Pole);
			continue;
		}

		RowIndices[static_cast<std::size_t>(Row)].reserve(static_cast<std::size_t>(Around) + 1u);
		for (int Segment = 0; Segment <= Around; ++Segment)
		{
			const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Around));
			const FVec3 Normal{ std::sin(Phi) * std::cos(Theta), std::cos(Phi),
				std::sin(Phi) * std::sin(Theta) };
			const FVec2 UV{ Theta * RingRadius, Phi * R };
			RowIndices[static_cast<std::size_t>(Row)].push_back(AppendVertex(Mesh, Normal * R, Normal, UV));
		}
	}

	// `theta` then `phi` (phi running downwards) yields `cross(dtheta, dphi)`, which points outward.
	for (int Row = 0; Row < Rows; ++Row)
	{
		for (int Segment = 0; Segment < Around; ++Segment)
		{
			AppendQuad(Mesh, RowIndices[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Segment)],
				RowIndices[static_cast<std::size_t>(Row)][static_cast<std::size_t>(Segment) + 1u],
				RowIndices[static_cast<std::size_t>(Row) + 1u][static_cast<std::size_t>(Segment) + 1u],
				RowIndices[static_cast<std::size_t>(Row) + 1u][static_cast<std::size_t>(Segment)]);
		}
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

// ── Catmull-Rom tube ───────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeTube(std::span<const FVec3> ControlPoints, float Radius,
	std::uint32_t RadialSegments, bool bClosed, float Tension) const
{
	if (ControlPoints.size() < 2u)
	{
		return FPCGMeshData{}; // a sweep needs at least one segment
	}

	const float R = PositiveSize(Radius);
	const int Around = static_cast<int>(std::max<std::uint32_t>(RadialSegments, 3u));
	const float Cardinal = std::clamp(std::isfinite(Tension) ? Tension : 0.5f, 0.0f, 1.0f);
	const bool bLoop = bClosed && ControlPoints.size() >= 3u;
	const auto PointCount = static_cast<long long>(ControlPoints.size());

	const auto ControlPointAt = [&ControlPoints, bLoop, PointCount](long long Index) -> FVec3
	{
		long long Wrapped = Index;
		if (bLoop)
		{
			Wrapped = ((Index % PointCount) + PointCount) % PointCount;
		}
		else
		{
			Wrapped = std::clamp(Index, 0LL, PointCount - 1);
		}
		return ControlPoints[static_cast<std::size_t>(Wrapped)];
	};

	// ── 1) sample every Hermite span: `m1 / m2` are the cardinal tangents (`0.5` == Catmull-Rom).
	std::vector<FTubeSample> Samples;
	const long long SpanCount = bLoop ? PointCount : (PointCount - 1);
	for (long long Span = 0; Span < SpanCount; ++Span)
	{
		const FVec3 P0 = ControlPointAt(Span - 1);
		const FVec3 P1 = ControlPointAt(Span);
		const FVec3 P2 = ControlPointAt(Span + 1);
		const FVec3 P3 = ControlPointAt(Span + 2);
		const FVec3 M1 = (P2 - P0) * Cardinal;
		const FVec3 M2 = (P3 - P1) * Cardinal;

		const float SpanLength = (P2 - P1).Length();
		const float TargetStep = std::max(R * 2.0f, 0.02f);
		const int Steps = std::clamp(static_cast<int>(std::ceil(SpanLength / TargetStep)), 3, 24);

		for (int Step = 0; Step <= Steps; ++Step)
		{
			if (Span > 0 && Step == 0)
			{
				continue; // the span start IS the previous span's end
			}
			if (bLoop && Span == (SpanCount - 1) && Step == Steps)
			{
				continue; // a closed spline's last sample IS its first
			}
			const float U = static_cast<float>(Step) / static_cast<float>(Steps);
			const float U2 = U * U;
			const float U3 = U2 * U;
			const float H00 = (2.0f * U3) - (3.0f * U2) + 1.0f;
			const float H10 = U3 - (2.0f * U2) + U;
			const float H01 = (-2.0f * U3) + (3.0f * U2);
			const float H11 = U3 - U2;

			FTubeSample Sample;
			Sample.Position = P1 * H00 + M1 * H10 + P2 * H01 + M2 * H11;
			Samples.push_back(Sample);
		}
	}

	const std::size_t SampleCount = Samples.size();
	if (SampleCount < 2u)
	{
		return FPCGMeshData{};
	}

	Samples[0].ArcLength = 0.0f;
	for (std::size_t Index = 1; Index < SampleCount; ++Index)
	{
		Samples[Index].ArcLength = Samples[Index - 1].ArcLength
			+ (Samples[Index].Position - Samples[Index - 1].Position).Length();
	}

	// ── 2) centreline tangents, then a rotation-minimizing (parallel transport) frame.
	std::vector<FVec3> Directions(SampleCount);
	for (std::size_t Index = 0; Index < SampleCount; ++Index)
	{
		FVec3 Delta;
		if (bLoop)
		{
			Delta = Samples[(Index + 1u) % SampleCount].Position
				- Samples[(Index + SampleCount - 1u) % SampleCount].Position;
		}
		else if (Index == 0u)
		{
			Delta = Samples[1].Position - Samples[0].Position;
		}
		else if (Index + 1u == SampleCount)
		{
			Delta = Samples[SampleCount - 1u].Position - Samples[SampleCount - 2u].Position;
		}
		else
		{
			Delta = Samples[Index + 1u].Position - Samples[Index - 1u].Position;
		}
		Directions[Index] = SafeUnit(Delta);
	}

	std::vector<FVec3> FrameNormals(SampleCount);
	{
		FVec3 BasisU{};
		FVec3 BasisV{};
		BuildBasis(Directions[0], BasisU, BasisV);
		FrameNormals[0] = BasisU;
	}
	for (std::size_t Index = 1; Index < SampleCount; ++Index)
	{
		FVec3 Projected = FrameNormals[Index - 1u]
			- Directions[Index] * Directions[Index].Dot(FrameNormals[Index - 1u]);
		if (!(Projected.LengthSq() > KMathEpsilonSq))
		{
			FVec3 BasisU{};
			FVec3 BasisV{};
			BuildBasis(Directions[Index], BasisU, BasisV);
			Projected = BasisU;
		}
		FrameNormals[Index] = SafeUnit(Projected);
	}

	// ── 3) rings and quads: the circumference is `t`, the sweep is `s`, and (s then t) is outward.
	FPCGMeshData Mesh;
	std::vector<std::vector<std::uint32_t>> RingIndices(SampleCount);
	for (std::size_t Index = 0; Index < SampleCount; ++Index)
	{
		const FVec3 Bitangent = Directions[Index].Cross(FrameNormals[Index]);
		RingIndices[Index].reserve(static_cast<std::size_t>(Around) + 1u);
		for (int Segment = 0; Segment <= Around; ++Segment)
		{
			const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Around));
			const FVec3 Radial = FrameNormals[Index] * std::cos(Theta) + Bitangent * std::sin(Theta);
			const FVec3 Position = Samples[Index].Position + Radial * R;
			const FVec2 UV{ Samples[Index].ArcLength, Theta * R };
			RingIndices[Index].push_back(AppendVertex(Mesh, Position, Radial, UV));
		}
	}

	const std::size_t QuadCount = bLoop ? SampleCount : (SampleCount - 1u);
	for (std::size_t Index = 0; Index < QuadCount; ++Index)
	{
		const std::size_t Next = (Index + 1u) % SampleCount;
		for (int Segment = 0; Segment < Around; ++Segment)
		{
			const auto SegmentIndex = static_cast<std::size_t>(Segment);
			AppendQuad(Mesh, RingIndices[Index][SegmentIndex], RingIndices[Index][SegmentIndex + 1u],
				RingIndices[Next][SegmentIndex + 1u], RingIndices[Next][SegmentIndex]);
		}
	}

	// ── 4) an open sweep is capped so it stays a closed solid (and therefore volume-checkable).
	if (!bLoop)
	{
		// `cross(radial_i, radial_i+1)` follows the ring's tangent, i.e. the sweep direction, so the
		// start cap (which faces BACKWARDS) takes the reversed fan and the end cap takes the direct one.
		const auto EmitCap = [&Mesh, Around](const FVec3& Center, const FVec3& Normal,
			const FVec3& FrameNormal, const FVec3& Bitangent, float SweepRadius, bool bReverse)
		{
			const std::uint32_t CenterIndex = AppendVertex(Mesh, Center, Normal, FVec2{});
			std::vector<std::uint32_t> Ring;
			Ring.reserve(static_cast<std::size_t>(Around) + 1u);
			for (int Segment = 0; Segment <= Around; ++Segment)
			{
				const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Around));
				const FVec3 Radial = FrameNormal * std::cos(Theta) + Bitangent * std::sin(Theta);
				Ring.push_back(AppendVertex(Mesh, Center + Radial * SweepRadius, Normal, FVec2{}));
			}
			for (int Segment = 0; Segment < Around; ++Segment)
			{
				const std::size_t First = static_cast<std::size_t>(Segment);
				if (bReverse)
				{
					AppendTriangle(Mesh, CenterIndex, Ring[First + 1u], Ring[First]);
				}
				else
				{
					AppendTriangle(Mesh, CenterIndex, Ring[First], Ring[First + 1u]);
				}
			}
		};

		const FVec3 StartBitangent = Directions[0].Cross(FrameNormals[0]);
		EmitCap(Samples[0].Position, -Directions[0], FrameNormals[0], StartBitangent, R, true);

		const std::size_t Last = SampleCount - 1u;
		const FVec3 EndBitangent = Directions[Last].Cross(FrameNormals[Last]);
		EmitCap(Samples[Last].Position, Directions[Last], FrameNormals[Last], EndBitangent, R, false);
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

// ── oriented strut ────────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeStrut(const FVec3& From, const FVec3& To, float Radius,
	std::uint32_t RadialSegments, bool bCapped) const
{
	if (!IsFinite3(From) || !IsFinite3(To))
	{
		return FPCGMeshData{};
	}
	const FVec3 Delta = To - From;
	const float Length = Delta.Length();
	if (!(Length > 1.0e-5f))
	{
		return FPCGMeshData{}; // a zero-length strut has no axis to sweep
	}
	const FVec3 Direction = Delta / Length;

	FPCGMeshData Mesh = MakeCylinder(Radius, Radius, Length, RadialSegments, !bCapped,
		EPCGPivotType::Center, EPCGAxisType::Y);
	if (Mesh.Positions.empty())
	{
		return Mesh;
	}

	// Rotate `+Y` onto `Direction` (a proper rotation: the winding and every tangent survive).
	const float Alignment = std::clamp(Direction.Y, -1.0f, 1.0f);
	FMat4 Rotation = FMat4::Identity();
	if (Alignment < -0.999999f)
	{
		Rotation = FMat4::RotationX(KPi);
	}
	else if (Alignment < 0.999999f)
	{
		const FVec3 Axis = SafeUnit(FVec3{ 0.0f, 1.0f, 0.0f }.Cross(Direction));
		Rotation = FQuat::FromAxisAngle(Axis, std::acos(Alignment)).ToMat4();
	}

	ApplyRigidTransform(Mesh, Rotation, (From + To) * 0.5f);
	return Mesh;
}

// ── lathe (body of revolution) ────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MakeLathe(std::span<const FPCGLathePoint> Profile,
	std::uint32_t RadialSegments, float EdgeWearStrength) const
{
	return BuildLathe(Profile, RadialSegments, EdgeWearStrength);
}

FPCGMeshData FPCGGeomService::BuildLathe(std::span<const FPCGLathePoint> Profile,
	std::uint32_t RadialSegments, float EdgeWearStrength)
{
	if (Profile.size() < 2u)
	{
		return FPCGMeshData{};
	}
	const int Around = static_cast<int>(std::max<std::uint32_t>(RadialSegments, 3u));
	const float Wear = std::clamp(std::isfinite(EdgeWearStrength) ? EdgeWearStrength : 0.0f, 0.0f, 4.0f);
	const int PointCount = static_cast<int>(Profile.size());

	// ── 1) per-segment 2D normals: the profile tangent `(dr, dh)` rotated by -90 deg is `(dh, -dr)`,
	//       which points away from the material for any traversal direction.
	struct FProfileSegment
	{
		float NormalR = 1.0f;
		float NormalH = 0.0f;
		float Length = 0.0f;
	};
	std::vector<FProfileSegment> Segments(static_cast<std::size_t>(PointCount - 1));
	std::vector<float> ArcLength(static_cast<std::size_t>(PointCount), 0.0f);
	for (int Point = 0; Point + 1 < PointCount; ++Point)
	{
		const float Radius0 = NonNegative(Profile[static_cast<std::size_t>(Point)].Radius);
		const float Height0 = Profile[static_cast<std::size_t>(Point)].Height;
		const float Radius1 = NonNegative(Profile[static_cast<std::size_t>(Point) + 1u].Radius);
		const float Height1 = Profile[static_cast<std::size_t>(Point) + 1u].Height;
		const float DeltaR = Radius1 - Radius0;
		const float DeltaH = Height1 - Height0;
		const float Length = std::sqrt(DeltaR * DeltaR + DeltaH * DeltaH);

		FProfileSegment& Segment = Segments[static_cast<std::size_t>(Point)];
		Segment.Length = Length;
		if (Length > 1.0e-6f)
		{
			Segment.NormalR = DeltaH / Length;
			Segment.NormalH = -DeltaR / Length;
		}
		else
		{
			Segment.NormalR = 1.0f;
			Segment.NormalH = 0.0f;
		}
		ArcLength[static_cast<std::size_t>(Point) + 1u] = ArcLength[static_cast<std::size_t>(Point)] + Length;
	}

	// ── 2) ring plan: a corner sharper than 30 degrees stays HARD (two rings, per-face normals);
	//       anything smoother shares one ring with the averaged normal.
	std::vector<FLatheRing> Rings;
	std::vector<int> IncomingRing(static_cast<std::size_t>(PointCount), -1);
	std::vector<int> OutgoingRing(static_cast<std::size_t>(PointCount), -1);

	for (int Point = 0; Point < PointCount; ++Point)
	{
		const auto PointIndex = static_cast<std::size_t>(Point);
		const bool bHasIncoming = (Point > 0) && (Segments[PointIndex - 1u].Length > 1.0e-6f);
		const bool bHasOutgoing = (Point + 1 < PointCount) && (Segments[PointIndex].Length > 1.0e-6f);
		if (!bHasIncoming && !bHasOutgoing)
		{
			continue; // a duplicated profile point contributes no surface at all
		}

		FLatheRing Base;
		Base.Radius = NonNegative(Profile[PointIndex].Radius);
		Base.Height = Profile[PointIndex].Height;
		Base.Arc = ArcLength[PointIndex];

		if (bHasIncoming && bHasOutgoing)
		{
			const FProfileSegment& Incoming = Segments[PointIndex - 1u];
			const FProfileSegment& Outgoing = Segments[PointIndex];
			const float CornerDot = Incoming.NormalR * Outgoing.NormalR
				+ Incoming.NormalH * Outgoing.NormalH;

			if (CornerDot >= KSmoothAngleCosine)
			{
				float NormalR = Incoming.NormalR + Outgoing.NormalR;
				float NormalH = Incoming.NormalH + Outgoing.NormalH;
				const float Length = std::sqrt(NormalR * NormalR + NormalH * NormalH);
				if (Length > 1.0e-6f)
				{
					NormalR /= Length;
					NormalH /= Length;
				}
				else
				{
					NormalR = Outgoing.NormalR;
					NormalH = Outgoing.NormalH;
				}
				Base.NormalR = NormalR;
				Base.NormalH = NormalH;
				Base.bHardEdge = false;
				const int Index = static_cast<int>(Rings.size());
				Rings.push_back(Base);
				IncomingRing[PointIndex] = Index;
				OutgoingRing[PointIndex] = Index;
			}
			else
			{
				FLatheRing HardIn = Base;
				HardIn.NormalR = Incoming.NormalR;
				HardIn.NormalH = Incoming.NormalH;
				HardIn.bHardEdge = true;
				const int InIndex = static_cast<int>(Rings.size());
				Rings.push_back(HardIn);

				FLatheRing HardOut = Base;
				HardOut.NormalR = Outgoing.NormalR;
				HardOut.NormalH = Outgoing.NormalH;
				HardOut.bHardEdge = true;
				const int OutIndex = static_cast<int>(Rings.size());
				Rings.push_back(HardOut);

				IncomingRing[PointIndex] = InIndex;
				OutgoingRing[PointIndex] = OutIndex;
			}
		}
		else if (bHasIncoming)
		{
			Base.NormalR = Segments[PointIndex - 1u].NormalR;
			Base.NormalH = Segments[PointIndex - 1u].NormalH;
			const int Index = static_cast<int>(Rings.size());
			Rings.push_back(Base);
			IncomingRing[PointIndex] = Index;
			OutgoingRing[PointIndex] = Index;
		}
		else
		{
			Base.NormalR = Segments[PointIndex].NormalR;
			Base.NormalH = Segments[PointIndex].NormalH;
			const int Index = static_cast<int>(Rings.size());
			Rings.push_back(Base);
			IncomingRing[PointIndex] = Index;
			OutgoingRing[PointIndex] = Index;
		}
	}

	if (Rings.empty())
	{
		return FPCGMeshData{};
	}

	// ── 3) vertices: one ring of `Around + 1` vertices (the `+ 1` is the UV seam duplicate).
	FPCGMeshData Mesh;
	std::vector<std::vector<std::uint32_t>> RingIndices(Rings.size());
	for (std::size_t RingIndex = 0; RingIndex < Rings.size(); ++RingIndex)
	{
		const FLatheRing& Ring = Rings[RingIndex];
		if (Ring.Radius <= 1.0e-6f)
		{
			const FVec3 ApexNormal{ 0.0f, (Ring.NormalH >= 0.0f) ? 1.0f : -1.0f, 0.0f };
			const std::uint32_t Apex = AppendVertex(Mesh, FVec3{ 0.0f, Ring.Height, 0.0f }, ApexNormal,
				FVec2{ 0.0f, Ring.Arc });
			RingIndices[RingIndex].assign(static_cast<std::size_t>(Around) + 1u, Apex);
			continue;
		}
		RingIndices[RingIndex].reserve(static_cast<std::size_t>(Around) + 1u);
		for (int Segment = 0; Segment <= Around; ++Segment)
		{
			const float Theta = KTwoPi * (static_cast<float>(Segment) / static_cast<float>(Around));
			const float Cos = std::cos(Theta);
			const float Sin = std::sin(Theta);
			const FVec3 Position{ Ring.Radius * Cos, Ring.Height, Ring.Radius * Sin };
			const FVec3 Normal = SafeUnit(FVec3{ Ring.NormalR * Cos, Ring.NormalH, Ring.NormalR * Sin },
				FVec3{ 0.0f, 1.0f, 0.0f });
			const FVec2 UV{ Theta * Ring.Radius, Ring.Arc };
			RingIndices[RingIndex].push_back(AppendVertex(Mesh, Position, Normal, UV));
		}
	}

	// ── 4) quads: the profile arc is `s` and the circumference is `t`, so (s then t) is outward.
	for (int Point = 0; Point + 1 < PointCount; ++Point)
	{
		if (Segments[static_cast<std::size_t>(Point)].Length <= 1.0e-6f)
		{
			continue;
		}
		const int RingA = OutgoingRing[static_cast<std::size_t>(Point)];
		const int RingB = IncomingRing[static_cast<std::size_t>(Point) + 1u];
		if (RingA < 0 || RingB < 0)
		{
			continue;
		}
		const std::vector<std::uint32_t>& RingAVertices = RingIndices[static_cast<std::size_t>(RingA)];
		const std::vector<std::uint32_t>& RingBVertices = RingIndices[static_cast<std::size_t>(RingB)];
		for (int Segment = 0; Segment < Around; ++Segment)
		{
			const auto SegmentIndex = static_cast<std::size_t>(Segment);
			AppendQuad(Mesh, RingAVertices[SegmentIndex], RingBVertices[SegmentIndex],
				RingBVertices[SegmentIndex + 1u], RingAVertices[SegmentIndex + 1u]);
		}
	}

	// ── 5) optional wear colour: a hard profile corner is exposed, a smooth one is not.
	if (Wear > 0.0f)
	{
		Mesh.Colors.assign(Mesh.Positions.size(), FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
		for (std::size_t RingIndex = 0; RingIndex < Rings.size(); ++RingIndex)
		{
			const float Gain = Rings[RingIndex].bHardEdge ? (1.0f + 0.30f * Wear) : 1.0f;
			const FVec4 Color{ Gain, Gain, Gain, 1.0f };
			for (const std::uint32_t Vertex : RingIndices[RingIndex])
			{
				Mesh.Colors[Vertex] = Color;
			}
		}
	}

	FinalizeMesh(Mesh);
	return Mesh;
}

// ── axis remap ────────────────────────────────────────────────────────────────────────────────

void FPCGGeomService::RotateOntoAxis(FPCGMeshData& Mesh, EPCGAxisType Axis)
{
	if (Axis == EPCGAxisType::Y)
	{
		return;
	}

	// Both remaps below are PROPER rotations (determinant +1), so the outward winding and every
	// tangent's handedness survive untouched: only the component order is permuted.
	const auto Remap = [Axis](const FVec3& Value) -> FVec3
	{
		if (Axis == EPCGAxisType::X)
		{
			return FVec3{ Value.Y, -Value.X, Value.Z }; // Rz(-90 deg): +Y -> +X
		}
		return FVec3{ Value.X, -Value.Z, Value.Y }; // Rx(+90 deg): +Y -> +Z
	};

	for (FVec3& Position : Mesh.Positions)
	{
		Position = Remap(Position);
	}
	for (FVec3& Normal : Mesh.Normals)
	{
		Normal = Remap(Normal);
	}
	for (FVec4& Tangent : Mesh.Tangents)
	{
		const FVec3 Remapped = Remap(FVec3{ Tangent.X, Tangent.Y, Tangent.Z });
		Tangent = FVec4{ Remapped.X, Remapped.Y, Remapped.Z, Tangent.W };
	}
}

} // namespace Maho::PCGGeom