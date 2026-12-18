/// Independent contraction, attribute continuity and witness contracts.
#include "TestFramework.h"

#include <GeometryBuilder/GeometrySimplify.h>

namespace
{
using namespace Maho;
using namespace Maho::GeometryBuilder;
using namespace Maho::GeometryBuilder::Hierarchy;
using U32 = std::uint32_t;

FDirectory Directory(U32 Faces, U32 Streams)
{
	FDirectory D;
	D.Sections.resize(1);
	D.Sections.front().TriangleCount = Faces;
	D.Sections.front().VertexCount = Faces * 3;
	D.Sections.front().StreamMask = Streams;
	return D;
}

void Append(FCluster& C, const FVertex& A, const FVertex& B, const FVertex& D)
{
	auto& T = C.Triangles.emplace_back();
	const U32 V = static_cast<U32>(C.Vertices.size());
	T.SectionIndex = A.SectionIndex;
	T.Indices = { V, V+1, V+2 };
	C.Vertices.insert(C.Vertices.end(), { A, B, D });
}

// One chart with a four-sided open silhouette, split across clusters.
std::array<FCluster,2> Fan(float Offset, float Size)
{
	std::array<FCluster,2> Clusters;
	const std::array<FVec2,5> Uv{ { {0,0}, {1,0}, {1,1}, {0,1}, {0.5f,0.5f} } };
	FVertex V[5];
	for (U32 I = 0; I < 5; ++I)
	{
		V[I].PositionId = I;
		V[I].Position = { Offset + Size*Uv[I].X, Offset + Size*Uv[I].Y, Offset };
		V[I].Uv0 = Uv[I];
		V[I].Normal = { 0,0,1 };
	}
	for (U32 I = 0; I < 4; ++I) Append(Clusters[I/2], V[I], V[(I+1)%4], V[4]);
	return Clusters;
}

void CheckWitnesses(Test::FCaseContext& Context, std::span<const FCluster> Input, const FReduction& Result)
{
	std::vector<U32> Survivors(Result.Mesh.Triangles.size());
	std::map<U32,U32> Positions;
	U32 I = 0;
	for (const auto& C : Input)
		for (const auto& T : C.Triangles)
		{
			MAHO_TEST_REQUIRE(Context, I < Result.Witnesses.size());
			const auto& W = Result.Witnesses[I++];
			MAHO_TEST_REQUIRE(Context, W.Triangle < Result.Mesh.Triangles.size());
			const auto& Parent = Result.Mesh.Triangles[W.Triangle];
			MAHO_TEST_CHECK(Context, Parent.SectionIndex == T.SectionIndex);
			if (W.Deleted)
			{
				// Fallback deletion: the corners collapse to one anchor
				// corner and no per-corner image is claimed.
				MAHO_TEST_CHECK(Context, W.Corners[0] == W.Corners[1] && W.Corners[1] == W.Corners[2]);
				continue;
			}
			const std::array<U32,3> Identity{0,1,2};
			if (W.Corners == Identity) ++Survivors[W.Triangle];
			for (U32 K = 0; K < 3; ++K)
			{
				MAHO_TEST_REQUIRE(Context, W.Corners[K] < 3);
				const U32 J = Parent.Indices[W.Corners[K]];
				MAHO_TEST_REQUIRE(Context, J < Result.Mesh.Vertices.size());
				const U32 Id = Result.Mesh.Vertices[J].PositionId;
				const auto [It, Inserted] = Positions.emplace(C.Vertices[T.Indices[K]].PositionId, Id);
				MAHO_TEST_CHECK(Context, Inserted || It->second == Id);
			}
		}
	MAHO_TEST_CHECK(Context, I == Result.Witnesses.size());
	for (auto N : Survivors) MAHO_TEST_CHECK(Context, N == 1);
}

void Topology(Test::FCaseContext& Context)
{
	FReduction Result;
	auto Input = Fan(0,1);
	const std::array<U32,4> All{0,1,2,3};
	const std::array<U32,2> Locks{0,1};
	const FDirectory D = Directory(4,5);
	// Both possible diagonals would introduce a new locked edge.
	MAHO_TEST_REQUIRE(Context, Simplify(D, Input, All, 1, Result));
	MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == 4 && Result.Stats.Locked > 0);
	CheckWitnesses(Context, Input, Result);
	MAHO_TEST_REQUIRE(Context, Simplify(D, Input, Locks, 2, Result));
	MAHO_TEST_CHECK(Context, Result.Stats.Collapses == 1 && Result.Stats.Locked > 0);
	MAHO_TEST_REQUIRE(Context, Result.Mesh.Triangles.size() == 2);
	CheckWitnesses(Context, Input, Result);
	std::array<U32,4> Edges{};
	for (const auto& T : Result.Mesh.Triangles)
	{
		for (U32 I = 0; I < 3; ++I)
		{
			const auto& A = Result.Mesh.Vertices[T.Indices[I]];
			const auto& B = Result.Mesh.Vertices[T.Indices[(I+1)%3]];
			MAHO_TEST_REQUIRE(Context, A.PositionId < 4);
			if ((A.PositionId + 1)%4 == B.PositionId) ++Edges[A.PositionId];
			const auto& Source = Input[A.PositionId/2].Vertices[3*(A.PositionId%2)];
			MAHO_TEST_CHECK(Context, !std::memcmp(&Source.Position, &A.Position, sizeof(A.Position)));
			MAHO_TEST_CHECK(Context, !std::memcmp(&Source.Uv0, &A.Uv0, sizeof(A.Uv0)));
		}
	}
	for (U32 N : Edges) MAHO_TEST_CHECK(Context, N == 1);

	// A triangular fan needs no new diagonal. Its last face must preserve
	// the exact corner wedges of all three edges.
	FCluster Patch;
	FVertex Corner[4];
	const FVec2 Chart[] = { {0,0}, {1,0}, {0,1}, {0.25f,0.25f} };
	for (U32 I = 0; I < 4; ++I)
	{
		Corner[I].PositionId = I;
		Corner[I].Position = { Chart[I].X,Chart[I].Y,0 };
		Corner[I].Uv0 = Chart[I];
		Corner[I].Normal = {0,0,1};
	}
	for (U32 I = 0; I < 3; ++I) Append(Patch,Corner[I],Corner[(I+1)%3],Corner[3]);
	const std::array<U32,3> Border{0,1,2};
	const auto PatchInput = std::span(&Patch,1);
	MAHO_TEST_REQUIRE(Context, Simplify(D, PatchInput, Border, 1, Result));
	MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == 1 && Result.Stats.Collapses == 1);
	CheckWitnesses(Context, PatchInput, Result);
	for (U32 I = 0; I < Patch.Vertices.size(); I += 3) Patch.Vertices[I].Normal = {1,0,0};
	MAHO_TEST_REQUIRE(Context, Simplify(D, PatchInput, Border, 1, Result));
	MAHO_TEST_CHECK_MSG(Context, Result.Mesh.Triangles.size() == 3 && Result.Stats.Locked > 0,
		"triangles=" + std::to_string(Result.Mesh.Triangles.size())
		+ " locked=" + std::to_string(Result.Stats.Locked)
		+ " collapses=" + std::to_string(Result.Stats.Collapses));
	CheckWitnesses(Context, PatchInput, Result);

	// The same topology in a thin strip. Deleting a central spoke
	// now moves a corner farther than the whole equal-area square.
	for (auto& V : Patch.Vertices)
	{
		V.Position.Y *= 1.0f/1024;
		V.Normal = {0,0,1};
	}
	// With the UE 5.6 MeshSimplify.cpp:383-394,552-570 displacement rule
	// there is no RingArea hard rejection, so this thin fan reaches its
	// target instead of stalling with a Fold rejection.
	MAHO_TEST_REQUIRE(Context, Simplify(D, PatchInput, Border, 1, Result));
	MAHO_TEST_CHECK_MSG(Context, Result.Mesh.Triangles.size() == 1 && Result.Stats.Collapses == 1,
		"triangles=" + std::to_string(Result.Mesh.Triangles.size())
		+ " collapses=" + std::to_string(Result.Stats.Collapses));
	CheckWitnesses(Context, PatchInput, Result);

	// Same-direction overlaps, non-manifold spoke, repeated face, zero area.
	FCluster Bad;
	FVertex V[5];
	for (U32 I = 0; I < 5; ++I) V[I].PositionId = I;
	V[1].Position = {1,0,0};
	V[2].Position = {0,1,0};
	V[3].Position = {0,-1,0};
	V[4].Position = {2,0,0};
	Append(Bad,V[0],V[1],V[2]);
	Append(Bad,V[0],V[1],V[2]);
	Append(Bad,V[1],V[0],V[3]);
	Append(Bad,V[1],V[0],V[4]);
	Bad.Triangles.back().bDegenerate = true;
	const auto Selection = std::span(&Bad,1);
	MAHO_TEST_REQUIRE(Context, Simplify(Directory(4,0), Selection, {}, 1, Result));
	// The UE 5.6 MeshSimplify.cpp:1032-1056 fallback removes unlocked faces
	// until the target is reached. A zero-area face is no longer preserved
	// merely because no collapse could touch it.
	MAHO_TEST_CHECK_MSG(Context, Result.Mesh.Triangles.size() == 1,
		"triangles=" + std::to_string(Result.Mesh.Triangles.size())
		+ " collapses=" + std::to_string(Result.Stats.Collapses));
	CheckWitnesses(Context, Selection, Result);
	// Locked vertices keep the fallback from deleting every face, so the
	// non-manifold rejection counters remain observable here.
	const std::array<U32, 2> Kept{ 0, 1 };
	MAHO_TEST_REQUIRE(Context, Simplify(Directory(4,0), Selection, Kept, 1, Result));
	MAHO_TEST_CHECK_MSG(Context, Result.Mesh.Triangles.size() == 4 && Result.Stats.Topology > 0,
		"triangles=" + std::to_string(Result.Mesh.Triangles.size())
		+ " topology=" + std::to_string(Result.Stats.Topology)
		+ " collapses=" + std::to_string(Result.Stats.Collapses));
	CheckWitnesses(Context, Selection, Result);
}

FCluster Octahedron(bool Hard)
{
	const FVec3 Points[] = { {1,0,0}, {0,1,0}, {-1,0,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };
	FVertex V[6];
	for (U32 I = 0; I < 6; ++I)
	{
		V[I].Position = V[I].Normal = Points[I];
		V[I].Tangent = {0,0,0,0};
		V[I].PositionId = I;
		V[I].Aux[0] = { -4, 5, 6, 0 };
		V[I].Aux[1] = { Points[I].X, Points[I].Y, Points[I].Z, 2 };
		V[I].Aux[2] = { 1, 0, 0, -1 };
		V[I].Aux[3] = { static_cast<float>(I*I + 11), 0, 0, 0 };
	}
	FCluster C;
	for (U32 I = 0; I < 4; ++I)
	{
		Append(C,V[I],V[(I+1)%4],V[4]);
		Append(C,V[(I+1)%4],V[I],V[5]);
		if (Hard)
		{
			const float X = (I == 1 || I == 2) ? -1.f : 1.f;
			const float Y = I >= 2 ? -1.f : 1.f;
			for (U32 J = 0; J < 6; ++J)
				C.Vertices[6*I+J].Normal = { X/std::sqrt(3.f), Y/std::sqrt(3.f), (J >= 3 ? -1.f : 1.f)/std::sqrt(3.f) };
		}
	}
	return C;
}

void Attributes(Test::FCaseContext& Context)
{
	using E = EStaticMeshAuxSlotInterpolationType;
	FDirectory D = Directory(8,3);
	auto& Aux = D.Sections[0].AuxSlots;
	Aux[0] = { 3, E::Linear, {} };
	Aux[1] = { 4, E::NormalizedDirection, {} };
	Aux[2] = { 4, E::TangentVec4, {} };
	Aux[3] = { 1, E::Discrete, {} };
	FReduction Result;
	for (bool Hard : { false, true })
	{
		const auto Mesh = Octahedron(Hard);
		auto Input = std::span(&Mesh,1);
		MAHO_TEST_REQUIRE(Context, Simplify(D, Input, {}, 4, Result));
		MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == 4 && Result.Stats.Collapses == 2);
		CheckWitnesses(Context, Input, Result);
		MAHO_TEST_CHECK(Context, Result.Mesh.Vertices.size() == (Hard ? 12u : 4u));
		for (const auto& V : Result.Mesh.Vertices)
		{
			MAHO_TEST_CHECK(Context, V.Aux[0].X == -4 && V.Aux[0].Y == 5 && V.Aux[0].Z == 6);
			MAHO_TEST_CHECK(Context, V.Tangent.W == 0 && V.Aux[2].W == -1 && V.Aux[2].X == 1);
			const auto& U = V.Aux[1];
			MAHO_TEST_CHECK(Context, std::abs(U.X*U.X+U.Y*U.Y+U.Z*U.Z-1.f) < 1e-6f && U.W == 2);
			bool Found = false;
			for (const auto& X : Mesh.Vertices) Found |= V.Aux[3].X == X.Aux[3].X;
			MAHO_TEST_CHECK(Context, Found);
		}
	}

	// Normal and tangent frames split per face while the UV chart stays
	// continuous through folds. A contraction must keep one UV per point
	// and preserve the sign of every surviving face, including zeros.
	auto Chart = Octahedron(true);
	for (auto& V : Chart.Vertices) V.Uv0 = { V.Position.X + V.Position.Y, V.Position.Z };
	D.Sections[0].StreamMask |= 4;
	const auto Folded = std::span(&Chart,1);
	MAHO_TEST_REQUIRE(Context, Simplify(D, Folded, {}, 6, Result));
	MAHO_TEST_REQUIRE(Context, Result.Mesh.Triangles.size() == 6);
	CheckWitnesses(Context, Folded, Result);
	std::map<U32,FVec2> Uvs;
	for (const auto& V : Result.Mesh.Vertices)
	{
		const auto [It, New] = Uvs.emplace(V.PositionId, V.Uv0);
		MAHO_TEST_CHECK(Context, New || (V.Uv0.X == It->second.X && V.Uv0.Y == It->second.Y));
	}
	MAHO_TEST_CHECK(Context, Uvs.size() == 5 && Result.Mesh.Vertices.size() == 18);
	const auto Sign = [](const FCluster& C, U32 I)
	{
		auto Uv = [&](U32 K) { return C.Vertices[C.Triangles[I].Indices[K]].Uv0; };
		const auto A = Uv(0), B = Uv(1), E = Uv(2);
		const auto Area = (double(B.X) - A.X)*(double(E.Y) - A.Y) - (double(B.Y) - A.Y)*(double(E.X) - A.X);
		return (Area > 0) - (Area < 0);
	};
	const std::array<U32,3> Identity{0,1,2};
	for (U32 I = 0; I < Result.Witnesses.size(); ++I)
	{
		const auto& W = Result.Witnesses[I];
		if (W.Corners == Identity)
			MAHO_TEST_CHECK(Context, Sign(Chart,I) == Sign(Result.Mesh,W.Triangle));
	}

	// A hard-normal wedge absorbed into an open boundary point must transfer
	// its tangents into the surviving normal plane and preserve W. Open
	// boundaries are line-constrained, not pinned (UE 5.6 MeshSimplify.cpp:
	// 117-181), so the surviving normal itself may be the optimized interior
	// normal rather than the old +Z silhouette.
	auto Frames = Fan(0,1);
	const FVec4 BorderT[] = {{1,0,0,1},{0,1,0,1},{-1,0,0,1},{0,-1,0,1}};
	const float H = std::sqrt(0.5f);
	const FVec4 CenterT[] = {{0,H,H,-1},{0,-H,H,-1},{0,H,-H,-1},{0,-H,-H,-1}};
	for (U32 I = 0; I < 4; ++I)
	{
		auto* V = Frames[I/2].Vertices.data() + 3*(I%2);
		V[0].Tangent = V[1].Tangent = BorderT[I];
		V[2].Normal = {1,0,0};
		V[2].Tangent = CenterT[I];
	}
	MAHO_TEST_REQUIRE(Context, Simplify(Directory(4,7), Frames, {}, 2, Result));
	// UE 5.6 treats the open boundary as a line constraint rather than Pinned
	// (MeshSimplify.cpp:117-181), so an open border edge may collapse as well;
	// one centre-to-border collapse can then overshoot the target.
	MAHO_TEST_REQUIRE_MSG(Context, !Result.Mesh.Triangles.empty() && Result.Mesh.Triangles.size() <= 2,
		"triangles=" + std::to_string(Result.Mesh.Triangles.size())
		+ " collapses=" + std::to_string(Result.Stats.Collapses));
	CheckWitnesses(Context, Frames, Result);
	bool Transported = false;
	for (const auto& V : Result.Mesh.Vertices)
	{
		const auto& N = V.Normal;
		const auto& T = V.Tangent;
		const double NormalLength2 = double(N.X)*N.X + double(N.Y)*N.Y + double(N.Z)*N.Z;
		const double TangentLength2 = double(T.X)*T.X + double(T.Y)*T.Y + double(T.Z)*T.Z;
		const double Dot = double(N.X)*T.X + double(N.Y)*T.Y + double(N.Z)*T.Z;
		MAHO_TEST_CHECK_MSG(Context, std::abs(NormalLength2 - 1) < 1e-5
			&& std::abs(TangentLength2 - 1) < 1e-5 && std::abs(Dot) < 1e-5,
			"normal=(" + std::to_string(N.X) + "," + std::to_string(N.Y) + ","
			+ std::to_string(N.Z) + ") tangent=(" + std::to_string(T.X) + ","
			+ std::to_string(T.Y) + "," + std::to_string(T.Z) + "," + std::to_string(T.W) + ")");
		MAHO_TEST_CHECK(Context, T.W == 1 || T.W == -1);
		if (T.W == -1) Transported = true;
	}
	MAHO_TEST_CHECK(Context, Transported);

	// Missing tangents belong to the frame's own normal class too.
	// A valid tangent from a disappearing face must not leak into a
	// different hard-normal wedge that also had W=0.
	auto Missing = Fan(0,1);
	for (U32 I = 0; I < 4; ++I)
	{
		auto* V = Missing[I/2].Vertices.data() + 3*(I%2);
		V[0].Tangent = V[1].Tangent = {1,0,0,1};
		if (I == 1 || I == 2) V[2].Normal = {1,0,0};
		V[2].Tangent = {0,0,0,0};
	}
	MAHO_TEST_REQUIRE(Context, Simplify(Directory(4,7), Missing, {}, 2, Result));
	MAHO_TEST_REQUIRE(Context, Result.Mesh.Triangles.size() == 2);
	CheckWitnesses(Context, Missing, Result);
	bool Absent = false;
	for (const auto& V : Result.Mesh.Vertices)
	{
		const auto& T = V.Tangent;
		if (T.W == 0) Absent = true;
		MAHO_TEST_CHECK(Context, V.Normal.X*T.X + V.Normal.Y*T.Y + V.Normal.Z*T.Z == 0);
	}
	MAHO_TEST_CHECK(Context, Absent);

	// Two one-face sections sharing an edge cannot absorb one another.
	auto Two = Fan(0,1);
	D = Directory(1,5);
	D.Sections.push_back(D.Sections[0]);
	D.Sections[1].MaterialSlotIndex = 1;
	auto& Mesh = Two.front();
	Mesh.Triangles[1].SectionIndex = 1;
	for (U32 J = 3; J < 6; ++J) Mesh.Vertices[J].SectionIndex = 1;
	Mesh.Vertices[4].Uv0 = {0,-1};
	const auto Input = std::span(&Mesh,1);
	MAHO_TEST_REQUIRE(Context, Simplify(D, Input, {}, 1, Result));
	MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == 2);
	CheckWitnesses(Context, Input, Result);
}

void Numerics(Test::FCaseContext& Context)
{
	// The same contraction must survive lossless scaling and translations.
	const auto D = Directory(4,5);
	FReduction Result;
	for (auto Input : { Fan(0, std::ldexp(1.f,-120)), Fan(std::ldexp(1.f,100),std::ldexp(1.f,80)),
		Fan(-2048, 0.5f) })
	{
		MAHO_TEST_REQUIRE(Context, Simplify(D, Input, {}, 2, Result));
		MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == 2 && Result.Stats.Collapses == 1);
		CheckWitnesses(Context, Input, Result);
	}
	const auto Count = Result.Mesh.Triangles.size();
	auto Corrupt = Fan(0,1);
	Corrupt[0].Vertices.front().Normal.X = (std::numeric_limits<float>::infinity)();
	MAHO_TEST_CHECK(Context, !Simplify(D, Corrupt, {}, 2, Result));
	Corrupt = Fan(0,1);
	Corrupt[0].Vertices.front().PositionId = 1;
	MAHO_TEST_CHECK(Context, !Simplify(D, Corrupt, {}, 2, Result));
	MAHO_TEST_CHECK(Context, Result.Mesh.Triangles.size() == Count);

	// Singular attribute and volume system falls back to a segment
	// solution, never to an unconstrained invalid position.
	using namespace Maho::GeometryBuilder::Hierarchy::Reduction;
	FQuadric Q;
	Q.Add({1,0,0}, -0.25, 1);
	FVec Point{};
	MAHO_TEST_CHECK(Context, !Q.Optimize<4>(Point) && !Q.Optimize<3>(Point));
	MAHO_TEST_REQUIRE(Context, Q.Linear({1,0,0}, Point));
	MAHO_TEST_CHECK(Context, Point.X == 0.25 && Point.Y == 0 && Point.Z == 0);
	Q.Add({0,1,0}, 2, 1);
	Q.Add({0,0,1}, -3, 1);
	Q.Volume = {0,1,0};
	Q.VolumeRight = 5;
	MAHO_TEST_REQUIRE(Context, Q.Optimize<4>(Point));
	MAHO_TEST_CHECK(Context, Point.X == 0.25 && Point.Y == 5 && Point.Z == 3);
}
} // namespace

MAHO_TEST_CASE("GeometrySimplify.Topology", Topology)
MAHO_TEST_CASE("GeometrySimplify.Attributes", Attributes)
MAHO_TEST_CASE("GeometrySimplify.Numerics", Numerics)
