/// Nanite-style DAG root-cut convergence contracts: fragmented open micro
/// islands, seam/mirror attribute stress, cross-group locked boundaries,
/// determinism and hostile-byte rejection.
#include "TestFramework.h"

#include <GeometryBuilder/GeometryHierarchy.h>
#include <GeometryBuilder/GeometryPages.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <utility>

namespace
{
using namespace Maho;
namespace GB = Maho::GeometryBuilder;
namespace GH = Maho::GeometryBuilder::Hierarchy;
using U32 = std::uint32_t;
using FBytes = std::vector<std::byte>;

struct FFixture
{
	std::filesystem::path Root;
	FVirtualResourceId FineId, Id, PageId;
	FVirtualResourceReader Fine, Dag, PagesReader;
	GH::FHierarchy H;
	FBytes Bytes;

	bool Open(const FStaticMeshAsset& Mesh, GB::FSettings Settings)
	{
		std::error_code Error;
		const auto Parent = std::filesystem::temp_directory_path(Error);
		if (Error) return false;
		const auto Path = Parent / ("MahoDagConvergence-" + std::to_string(
			std::chrono::steady_clock::now().time_since_epoch().count()));
		if (!std::filesystem::create_directory(Path, Error)) return false;
		Root = Path;
		const GB::FSourceSection Section{ &Mesh };
		const GB::FInput Input{ std::span(&Section, 1), Settings };
		FVirtualResourceCache Cache(Root);
		FBytes FineBytes;
		if (!GB::Identity(Input, FineId) || !GB::Build(Input, FineBytes)
			|| Cache.Publish(FineId, FineBytes) != EVirtualResourcePublication::Published
			|| !Cache.OpenVerified(FineId, Fine) || !GB::Verify(Input, Fine)
			|| !GH::Identity(FineId, Id) || !GH::Build(Fine, Bytes)
			|| Cache.Publish(Id, Bytes) != EVirtualResourcePublication::Published
			|| !Cache.OpenVerified(Id, Dag) || !GH::Verify(Fine, Dag, H)) return false;
		if (!GB::Pages::Identity(Id, PageId)) return false;
		FBytes PageBytes;
		if (!GB::Pages::Build(H, Id, PageBytes)
			|| Cache.Publish(PageId, PageBytes) != EVirtualResourcePublication::Published
			|| !Cache.OpenVerified(PageId, PagesReader)) return false;
		GB::Pages::FDirectory Directory;
		return GB::Pages::Verify(H, PagesReader, Directory);
	}

	~FFixture()
	{
		std::error_code Ignored;
		if (!Root.empty()) std::filesystem::remove_all(Root, Ignored);
	}
};

FVec3 Unit(FVec3 V)
{
	const double Length = std::sqrt(double(V.X)*V.X + double(V.Y)*V.Y + double(V.Z)*V.Z);
	if (!(Length > 0) || !std::isfinite(Length)) return { 0, 0, 1 };
	return { static_cast<float>(V.X / Length), static_cast<float>(V.Y / Length),
		static_cast<float>(V.Z / Length) };
}

// Each face receives its own attribute vertices (hard normals and UV seams)
// while positions stay shared, which is the 2a85fa53 / 7b0d9128 stress shape.
void AddFace(FStaticMeshAsset& Mesh, const FVec3 P[3], FVec3 Normal, const FVec2 Uv[3])
{
	const U32 Base = static_cast<U32>(Mesh.Positions.size());
	for (U32 K = 0; K < 3; ++K)
	{
		Mesh.Positions.push_back(P[K]);
		Mesh.Normals.push_back(Normal);
		Mesh.UV0.push_back(Uv[K]);
	}
	Mesh.Indices.insert(Mesh.Indices.end(), { Base, Base + 1, Base + 2 });
}

// Many disjoint five-triangle open strips. 2a85fa53f56b has 224,208 of them.
FStaticMeshAsset MicroIslands(U32 Count)
{
	const FVec3 Base[] = { {0,0,0}, {1,0,0}, {1,1,0}, {2,1,0}, {2,2,0}, {3,2,0}, {3,3,0} };
	const U32 Faces[5][3] = { {0,1,2}, {1,3,2}, {2,3,4}, {3,5,4}, {4,5,6} };
	FStaticMeshAsset Mesh;
	for (U32 I = 0; I < Count; ++I)
	{
		const float OffsetX = static_cast<float>((I % 8) * 16);
		const float OffsetY = static_cast<float>((I / 8) * 16);
		for (U32 F = 0; F < 5; ++F)
		{
			FVec3 P[3];
			FVec2 Uv[3];
			for (U32 K = 0; K < 3; ++K)
			{
				const auto& V = Base[Faces[F][K]];
				P[K] = { V.X + OffsetX, V.Y + OffsetY, V.Z };
				Uv[K] = { V.X + 0.125f * static_cast<float>(F),
					V.Y + 0.0625f * static_cast<float>(I % 7) };
			}
			const FVec3 Normal = Unit({ 0.05f * static_cast<float>(F + 1),
				0.03f * static_cast<float>(I % 5), 1 });
			AddFace(Mesh, P, Normal, Uv);
		}
	}
	return Mesh;
}

// Many disjoint twelve-triangle open fragments. 7b0d91288103 is 105,576 of them.
FStaticMeshAsset Fragments(U32 Count)
{
	FStaticMeshAsset Mesh;
	for (U32 I = 0; I < Count; ++I)
	{
		const float OffsetX = static_cast<float>((I % 6) * 8);
		const float OffsetY = static_cast<float>((I / 6) * 8);
		U32 Face = 0;
		for (U32 Y = 0; Y < 2; ++Y)
			for (U32 X = 0; X < 3; ++X)
			{
				const auto At = [&](U32 U, U32 V)
				{
					return FVec3{ OffsetX + static_cast<float>(X + U),
						OffsetY + static_cast<float>(Y + V), 0 };
				};
				const FVec3 A = At(0, 0), B = At(1, 0), C = At(0, 1), D = At(1, 1);
				for (U32 Half = 0; Half < 2; ++Half)
				{
					FVec3 P[3];
					FVec2 Uv[3];
					if (!Half)
					{
						P[0] = A; P[1] = B; P[2] = D;
					}
					else
					{
						P[0] = A; P[1] = D; P[2] = C;
					}
					for (U32 K = 0; K < 3; ++K)
						Uv[K] = { P[K].X + 0.25f * static_cast<float>(Face),
							P[K].Y + 0.125f * static_cast<float>(I % 5) };
					const FVec3 Normal = Unit({ 0.04f * static_cast<float>(Face + 1),
						0.02f * static_cast<float>(I % 3), 1 });
					AddFace(Mesh, P, Normal, Uv);
					++Face;
				}
			}
	}
	return Mesh;
}

// One dense connected mesh carrying hard normals, UV seams and mirrored UVs
// on every face, which is the af7d88e9 stress shape.
FStaticMeshAsset DenseSeams(U32 N)
{
	FStaticMeshAsset Mesh;
	U32 Face = 0;
	for (U32 Y = 0; Y < N; ++Y)
		for (U32 X = 0; X < N; ++X)
		{
			const auto At = [&](U32 U, U32 V)
			{
				return FVec3{ static_cast<float>(X + U), static_cast<float>(Y + V), 0 };
			};
			const FVec3 A = At(0, 0), B = At(1, 0), C = At(0, 1), D = At(1, 1);
			for (U32 Half = 0; Half < 2; ++Half)
			{
				FVec3 P[3];
				FVec2 Uv[3];
				if (!Half)
				{
					P[0] = A; P[1] = B; P[2] = D;
				}
				else
				{
					P[0] = A; P[1] = D; P[2] = C;
				}
				for (U32 K = 0; K < 3; ++K)
					Uv[K] = { P[K].X + 0.063f * static_cast<float>(Face % 17),
						P[K].Y + 0.047f * static_cast<float>(Face % 11) };
				// Flip the UV winding on every other face: signed UV area
				// changes sign across shared positions while the position
				// triangles keep one orientation.
				if (Face & 1u) std::swap(Uv[1], Uv[2]);
				const FVec3 Normal = Unit({ 0.02f * static_cast<float>(Face % 13),
					0.015f * static_cast<float>(Face % 7), 1 });
				AddFace(Mesh, P, Normal, Uv);
				++Face;
			}
		}
	return Mesh;
}

// A dense connected grid with one attribute vertex per position, so leaf
// clusters share positions and the cut carries real cross-group locks.
FStaticMeshAsset SharedGrid(U32 N)
{
	FStaticMeshAsset Mesh;
	for (U32 Y = 0; Y <= N; ++Y)
		for (U32 X = 0; X <= N; ++X)
		{
			Mesh.Positions.push_back({ static_cast<float>(X), static_cast<float>(Y), 0 });
			Mesh.Normals.push_back({ 0, 0, 1 });
			Mesh.UV0.push_back({ static_cast<float>(X) / static_cast<float>(N),
				static_cast<float>(Y) / static_cast<float>(N) });
		}
	for (U32 Y = 0; Y < N; ++Y)
		for (U32 X = 0; X < N; ++X)
		{
			const U32 A = Y * (N + 1) + X;
			const U32 B = A + 1;
			const U32 C = A + (N + 1);
			const U32 D = C + 1;
			Mesh.Indices.insert(Mesh.Indices.end(), { A, B, D, A, D, C });
		}
	return Mesh;
}

void Converge(Test::FCaseContext& Context, const FStaticMeshAsset& Mesh, GB::FSettings Settings,
	const char* Name)
{
	FFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Open(Mesh, Settings),
		std::string(Name) + ": leaf/hierarchy/page build failed");
	MAHO_TEST_CHECK_MSG(Context, !Fixture.H.Groups.empty(),
		std::string(Name) + ": no replacement");
	MAHO_TEST_CHECK_MSG(Context, Fixture.H.Roots.size() == 1,
		std::string(Name) + ": roots=" + std::to_string(Fixture.H.Roots.size())
		+ " groups=" + std::to_string(Fixture.H.Groups.size())
		+ " stalled=" + std::to_string(Fixture.H.StalledGroups));
	MAHO_TEST_CHECK_MSG(Context, Fixture.H.Nodes.back().Level >= 2,
		std::string(Name) + ": level=" + std::to_string(Fixture.H.Nodes.back().Level));
}

void Budget(Test::FCaseContext& Context)
{
	// UE 5.6 ClusterDAG.cpp:713-743,798-801: a replacement must strictly
	// reduce the cluster count for two or more children and never add faces.
	// Face-preserving packing (Coarse == Fine) is accepted; growth is not.
	MAHO_TEST_CHECK(Context, GH::Dag::FitsBudget(100, 100, 4, 3));
	MAHO_TEST_CHECK(Context, GH::Dag::FitsBudget(100, 50, 4, 1));
	MAHO_TEST_CHECK(Context, GH::Dag::FitsBudget(100, 50, 2, 1));
	MAHO_TEST_CHECK(Context, !GH::Dag::FitsBudget(100, 101, 4, 3));
	MAHO_TEST_CHECK(Context, !GH::Dag::FitsBudget(100, 50, 4, 4));
	MAHO_TEST_CHECK(Context, !GH::Dag::FitsBudget(100, 50, 1, 2));
}

void MicroIslands(Test::FCaseContext& Context)
{
	Converge(Context, MicroIslands(64), { 8, 20, 1 }, "micro-islands");
}

void Fragments(Test::FCaseContext& Context)
{
	Converge(Context, Fragments(48), { 16, 36, 1 }, "fragments");
}

void Seams(Test::FCaseContext& Context)
{
	Converge(Context, DenseSeams(20), { 16, 36, 1 }, "seams");
}

void LockedHierarchy(Test::FCaseContext& Context)
{
	FFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Open(SharedGrid(24), { 16, 36, 1 }));
	const auto& H = Fixture.H;
	MAHO_TEST_CHECK_MSG(Context, H.Roots.size() == 1,
		"roots=" + std::to_string(H.Roots.size()) + " stalled=" + std::to_string(H.StalledGroups));
	MAHO_TEST_CHECK(Context, H.Groups.size() >= 2);

	// Rebuild ownership per creation pass exactly like Audit() and confirm
	// every cross-group boundary is byte-exact.
	std::vector<U32> Cut(H.Leaves.ClusterCount);
	std::iota(Cut.begin(), Cut.end(), 0u);
	const auto LevelOf = [&](U32 G) { return H.Nodes[H.Groups[G].Parents.front()].Level; };
	std::size_t Locked = 0, Boundaries = 0;
	U32 LockedPosition = UINT32_MAX, LockedParent = UINT32_MAX, LockedVertex = UINT32_MAX;
	U32 Level = 0;
	for (U32 First = 0; First < H.Groups.size(); )
	{
		++Level;
		MAHO_TEST_REQUIRE(Context, LevelOf(First) == Level);
		U32 End = First + 1;
		while (End < H.Groups.size() && LevelOf(End) == Level) ++End;
		GH::Dag::FOwnership Owners;
		std::vector<U32> Next;
		for (U32 Id : Cut)
		{
			const U32 Group = H.Nodes[Id].ConsumingGroup;
			MAHO_TEST_REQUIRE(Context, Group >= First);
			Owners.Add(H.Clusters[Id], Group < End ? Group : UINT32_MAX);
			if (Group >= End) Next.push_back(Id);
		}
		for (U32 G = First; G < End; ++G)
		{
			const auto Locks = Owners.Locks(H, H.Groups[G].Children);
			MAHO_TEST_CHECK(Context, GH::Dag::SameBoundary(H, H.Groups[G], Locks));
			Locked += Locks.size();
			Boundaries += !Locks.empty();
			if (!Locks.empty() && LockedPosition == UINT32_MAX)
			{
				LockedPosition = Locks.front();
				for (U32 P : H.Groups[G].Parents)
					for (U32 V = 0; V < H.Clusters[P].Vertices.size(); ++V)
						if (H.Clusters[P].Vertices[V].PositionId == LockedPosition)
						{
							LockedParent = P;
							LockedVertex = V;
							break;
						}
			}
			for (U32 P : H.Groups[G].Parents) Next.push_back(P);
		}
		Cut.swap(Next);
		First = End;
	}
	MAHO_TEST_CHECK(Context, Cut == H.Roots);
	MAHO_TEST_CHECK(Context, Locked > 0 && Boundaries > 0);
	MAHO_TEST_REQUIRE(Context, LockedPosition != UINT32_MAX && LockedParent != UINT32_MAX
		&& LockedVertex != UINT32_MAX);

	// Byte-identical determinism.
	FBytes Again;
	MAHO_TEST_CHECK(Context, GH::Build(Fixture.Fine, Again) && Again == Fixture.Bytes);

	// Semantic tampering must be rejected from GHIE itself, with the old
	// graph retained by Verify.
	const auto Rejects = [&](auto Change)
	{
		auto Damaged = Fixture.H;
		Change(Damaged);
		FBytes Image;
		if (!GH::Dag::Encode(Damaged, Fixture.FineId, Image)) return false;
		const auto Path = Fixture.Root / "damaged";
		{
			std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
			if (!Stream.write(reinterpret_cast<const char*>(Image.data()),
				static_cast<std::streamsize>(Image.size()))) return false;
		}
		FVirtualResourceReader Reader;
		GH::FHierarchy Out;
		Out.Roots.push_back(UINT32_MAX);
		return Reader.OpenPhysical(Path, Fixture.Id) && Reader.VerifyAll()
			&& !GH::Verify(Fixture.Fine, Reader, Out)
			&& Out.Roots == std::vector<U32>{ UINT32_MAX };
	};
	// Dropping an identity witness breaks the surviving-face coverage.
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		for (auto& W : H.Groups.front().Witnesses)
			if (!W.Deleted && W.Corners == std::array<U32, 3>{ 0, 1, 2 })
			{
				W.Deleted = true;
				W.Corners = { 0, 0, 0 };
				return;
			}
	}));
	// Changing one locked boundary vertex breaks SameBoundary().
	MAHO_TEST_CHECK(Context, Rejects([&](auto& H)
	{
		H.Clusters[LockedParent].Vertices[LockedVertex].Normal = { 0, 0, 2 };
	}));
	// Tampering the stored local error is rejected by Metrics().
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Groups.front().LocalError = 0; }));
}
} // namespace

MAHO_TEST_CASE("GeometryDag.MicroIslands", MicroIslands)
MAHO_TEST_CASE("GeometryDag.Fragments", Fragments)
MAHO_TEST_CASE("GeometryDag.Seams", Seams)
MAHO_TEST_CASE("GeometryDag.LockedHierarchy", LockedHierarchy)
MAHO_TEST_CASE("GeometryDag.Budget", Budget)
