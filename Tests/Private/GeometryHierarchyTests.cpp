/// Derived identity, DAG replay, geometric error witnesses and hostile bytes.
#include "TestFramework.h"

#include <GeometryBuilder/GeometryHierarchy.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <chrono>

namespace
{
using namespace Maho;
namespace GB = Maho::GeometryBuilder;
namespace GH = GB::Hierarchy;
using U32 = std::uint32_t;
using FBytes = std::vector<std::byte>;

struct FFixture
{
	std::filesystem::path Root;
	FVirtualResourceId FineId, Id;
	FVirtualResourceReader Fine, Dag;
	GH::FHierarchy H;
	FBytes Bytes;
	GH::FBuildOptions Options{};

	bool Open(const FStaticMeshAsset& Mesh, GB::FSettings Settings,
		const GH::FBuildOptions& InOptions = {})
	{
		Options = InOptions;
		std::error_code Error;
		const auto Parent = std::filesystem::temp_directory_path(Error);
		if (Error) return false;
		const auto Path = Parent / ("MahoHierarchy-" + std::to_string(
			std::chrono::steady_clock::now().time_since_epoch().count()));
		if (!std::filesystem::create_directory(Path, Error)) return false;
		Root = Path;
		const GB::FSourceSection Section{ &Mesh };
		const GB::FInput Input{ std::span(&Section, 1), Settings };
		FVirtualResourceCache Cache(Root);
		FBytes FineBytes;
		return GB::Identity(Input, FineId) && GB::Build(Input, FineBytes)
			&& Cache.Publish(FineId, FineBytes) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(FineId, Fine) && GB::Verify(Input, Fine)
			&& GH::Identity(FineId, Options, Id) && GH::Build(Fine, Bytes, Options)
			&& Cache.Publish(Id, Bytes) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(Id, Dag) && GH::Verify(Fine, Dag, H, Options);
	}

	~FFixture()
	{
		std::error_code Ignored;
		if (!Root.empty()) std::filesystem::remove_all(Root, Ignored);
	}
};

FStaticMeshAsset Grid(U32 N)
{
	FStaticMeshAsset G;
	for (U32 Y = 0; Y <= N; ++Y)
		for (U32 X = 0; X <= N; ++X)
		{
			G.Positions.push_back({ static_cast<float>(X), static_cast<float>(Y), 0 });
			G.Normals.push_back({ 0, 0, 1 });
			G.UV0.push_back({ static_cast<float>(X), static_cast<float>(Y) });
			if (!X || !Y) continue;
			const U32 I = (Y-1) * (N+1) + X-1;
			G.Indices.insert(G.Indices.end(), { I, I+1, I+N+1, I+N+1, I+1, I+N+2 });
		}
	return G;
}

FStaticMeshAsset OpenFan(U32 N)
{
	FStaticMeshAsset G;
	G.Positions.push_back({ 0, 0, 0 });
	G.Normals.push_back({ 0, 0, 1 });
	G.UV0.push_back({ 0.5f, 0.5f });
	for (U32 I = 0; I < N; ++I)
	{
		const float X = static_cast<float>(std::cos(2.0 * 3.141592653589793 * I / N));
		const float Y = static_cast<float>(std::sin(2.0 * 3.141592653589793 * I / N));
		G.Positions.push_back({ X, Y, 0 });
		G.Normals.push_back({ 0, 0, 1 });
		G.UV0.push_back({ 0.5f + 0.5f * X, 0.5f + 0.5f * Y });
	}
	for (U32 I = 0; I < N; ++I)
	{
		G.Indices.push_back(0);
		G.Indices.push_back(1 + I);
		G.Indices.push_back(1 + (I + 1) % N);
	}
	return G;
}

void RoundTrip(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context, F.Open(Grid(16), { 8, 20, 1 }));
	const auto& H = F.H;
	MAHO_TEST_REQUIRE(Context, H.Leaves.ClusterCount >= 64 && H.Groups.size() >= 3);
	MAHO_TEST_CHECK(Context, !H.Roots.empty() && H.Roots.size() < H.Leaves.ClusterCount);
	MAHO_TEST_CHECK(Context, H.Nodes.back().Level >= 2 && H.Nodes.back().Error > 0);
	FBytes Again;
	MAHO_TEST_CHECK(Context, GH::Build(F.Fine, Again) && Again == F.Bytes);

	std::size_t StoredFaces = 0;
	for (const auto& C : H.Clusters) StoredFaces += C.Triangles.size();
	// FitsBudget() now follows UE 5.6 ClusterDAG.cpp:713-743,798-801: every
	// group consumes more clusters and never more triangles than it consumed.
	MAHO_TEST_CHECK(Context, StoredFaces <= static_cast<std::uint64_t>(H.Leaves.TriangleCount)
		* (H.Nodes.back().Level + 1));
	std::vector<bool> Active(H.Clusters.size());
	for (auto I : H.Roots) Active[I] = true;
	std::size_t Locks = 0;
	for (std::size_t I = H.Groups.size(); I > 0; --I)
	{
		const auto& Group = H.Groups[I-1];
		Locks += Group.LockedPositions;
		const auto& Common = H.Nodes[Group.Parents.front()];
		std::vector<std::array<FVec3, 3>> Targets;
		for (auto P : Group.Parents)
		{
			MAHO_TEST_REQUIRE(Context, Active[P] && H.Nodes[P].GeneratingGroup == I-1);
			Active[P] = false;
			MAHO_TEST_CHECK(Context, H.Nodes[P].Error == Common.Error && H.Nodes[P].LodRadius == Common.LodRadius);
			const auto& Cluster = H.Clusters[P];
			for (const auto& Face : Cluster.Triangles)
			{
				auto& T = Targets.emplace_back();
				for (U32 K = 0; K < 3; ++K) T[K] = Cluster.Vertices[Face.Indices[K]].Position;
			}
		}
		MAHO_TEST_REQUIRE(Context, Targets.size() <= Group.Witnesses.size());
		MAHO_TEST_CHECK(Context, Group.Parents.size() < Group.Children.size());
		std::size_t Count = 0;
		std::vector<U32> Survivors(Targets.size());
		for (auto C : Group.Children)
		{
			MAHO_TEST_REQUIRE(Context, !Active[C] && H.Nodes[C].ConsumingGroup == I-1);
			Active[C] = true;
			const auto& Child = H.Nodes[C];
			MAHO_TEST_CHECK(Context, Child.Level < Common.Level && Child.Error + Group.LocalError <= Common.Error);
			const auto& Cluster = H.Clusters[C];
			for (const auto& Face : Cluster.Triangles)
			{
				MAHO_TEST_REQUIRE(Context, Count < Group.Witnesses.size());
				const auto& W = Group.Witnesses[Count++];
				MAHO_TEST_REQUIRE(Context, W.Triangle < Targets.size());
				if (W.Deleted)
				{
					MAHO_TEST_REQUIRE(Context, W.Corners[0] < 3 && W.Corners[0] == W.Corners[1]
						&& W.Corners[1] == W.Corners[2]);
					for (U32 K = 0; K < 3; ++K)
					{
						const auto A = Cluster.Vertices[Face.Indices[K]].Position;
						const auto B = Targets[W.Triangle][W.Corners[0]];
						const double D = std::hypot(double(A.X)-B.X, double(A.Y)-B.Y, double(A.Z)-B.Z);
						MAHO_TEST_CHECK(Context, D <= Group.LocalError);
					}
					continue;
				}
				if (W.Corners == std::array<U32, 3>{ 0, 1, 2 }) ++Survivors[W.Triangle];
				for (U32 K = 0; K < 3; ++K)
				{
					MAHO_TEST_REQUIRE(Context, W.Corners[K] < 3);
					const auto A = Cluster.Vertices[Face.Indices[K]].Position;
					const auto B = Targets[W.Triangle][W.Corners[K]];
					const double D = std::hypot(double(A.X)-B.X, double(A.Y)-B.Y, double(A.Z)-B.Z);
					MAHO_TEST_CHECK(Context, D <= Group.LocalError);
				}
			}
		}
		MAHO_TEST_CHECK(Context, Count == Group.Witnesses.size());
		for (auto N : Survivors) MAHO_TEST_CHECK(Context, N == 1);
	}
	MAHO_TEST_CHECK(Context, Locks > 0);
	for (U32 I = 0; I < Active.size(); ++I) MAHO_TEST_CHECK(Context, Active[I] == (I < H.Leaves.ClusterCount));

	// Independent open patches in one replacement. UE 5.6 ClusterDAG.cpp:
	// 710-748,798-801 has no AABB-growth rejection: spatial locality is only
	// a packing preference, so a parent may span far islands when capacity
	// requires it. Convergence and the zero-crack certificate are the hard
	// contracts.
	FStaticMeshAsset Patches;
	const auto Tile = Grid(3);
	for (U32 I = 0; I < 8; ++I)
	{
		const auto Base = static_cast<U32>(Patches.Positions.size());
		for (auto V : Tile.Positions)
		{
			V.X += static_cast<float>(I * 1024);
			Patches.Positions.push_back(V);
		}
		for (auto Ix : Tile.Indices) Patches.Indices.push_back(Base + Ix);
		Patches.UV0.insert(Patches.UV0.end(), Tile.UV0.begin(), Tile.UV0.end());
	}
	FFixture Islands;
	MAHO_TEST_REQUIRE(Context, Islands.Open(Patches, { 10, 20, 1 }) && !Islands.H.Groups.empty());
	MAHO_TEST_CHECK_MSG(Context, Islands.H.Roots.size() == 1,
		"roots=" + std::to_string(Islands.H.Roots.size())
		+ " stalled=" + std::to_string(Islands.H.StalledGroups));

	// A degenerate and a disjoint triangle now merge into one root through
	// the UE 5.6 MeshSimplify.cpp:1032-1056 target-reaching fallback.
	auto Single = Grid(1);
	Single.Positions.push_back({ 2, 0, 0 });
	Single.Normals.push_back({ 0, 0, 1 });
	Single.UV0.push_back({ 2, 0 });
	Single.Indices = { 0, 1, 2, 4, 4, 4 };
	FFixture Fixed;
	MAHO_TEST_REQUIRE(Context, Fixed.Open(Single, { 1, 3, 1 }));
	MAHO_TEST_CHECK_MSG(Context, Fixed.H.Groups.size() == 1 && Fixed.H.Roots.size() == 1
		&& Fixed.H.StalledGroups == 0,
		"groups=" + std::to_string(Fixed.H.Groups.size())
		+ " roots=" + std::to_string(Fixed.H.Roots.size())
		+ " stalled=" + std::to_string(Fixed.H.StalledGroups));
	MAHO_TEST_CHECK(Context, !GH::Verify(Fixed.Fine, F.Dag, Fixed.H) && Fixed.H.Roots.size() == 1);
}

void Validation(Test::FCaseContext& Context)
{
	FFixture F;
	auto Mesh = Grid(6);
	Mesh.Tangents.assign(Mesh.Positions.size(), FVec4{ 1, 0, 0, 1 });
	MAHO_TEST_REQUIRE(Context, F.Open(Mesh, { 4, 12, 1 }));
	MAHO_TEST_REQUIRE(Context, !F.H.Groups.empty());
	FVirtualResourceId Bad = F.FineId;
	++Bad.ProducerVersion;
	FVirtualResourceId Id = F.Id;
	MAHO_TEST_CHECK(Context, !GH::Identity(Bad, Id) && Id == F.Id);
	MAHO_TEST_CHECK(Context, !GH::Identity(F.Id, Id) && Id == F.Id);
	FVirtualResourceReader Empty;
	FBytes Marker{ std::byte{7} };
	MAHO_TEST_CHECK(Context, !GH::Build(Empty, Marker) && Marker.size() == 1);

	// Recompute every MVRS checksum after each semantic corruption. Rejection
	// must come from GHIE, not the transport. Verify preserves the old graph.
	const auto Rejects = [&](auto Change)
	{
		auto Damaged = F.H;
		Change(Damaged);
		FBytes Image;
		if (!GH::Dag::Encode(Damaged, F.FineId, Image)) return false;
		const auto Path = F.Root / "damaged";
		{
			std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
			if (!Stream.write(reinterpret_cast<const char*>(Image.data()),
				static_cast<std::streamsize>(Image.size()))) return false;
		}
		FVirtualResourceReader Reader;
		GH::FHierarchy Out;
		Out.Roots.push_back(UINT32_MAX);
		return Reader.OpenPhysical(Path, F.Id) && Reader.VerifyAll() && !GH::Verify(F.Fine, Reader, Out)
			&& Out.Roots == std::vector<U32>{ UINT32_MAX };
	};
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Roots.front() = 0; }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Groups.front().Children.back() = H.Groups.front().Children.front(); }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Groups.front().LocalError = 0; }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { ++H.Groups.front().Stats.Collapses; }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		H.Clusters[H.Groups.front().Parents.front()].Vertices.front().Normal = { 0, 0, 2 };
	}));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		H.Clusters[H.Groups.front().Parents.front()].Vertices.front().Tangent = { 0, 0, 1, 1 };
	}));
	// A pre-existing invalid frame can only be inherited at its image
	// position, in the same section and with the exact offending channels.
	GH::Dag::FFrameAudit Inherited;
	GB::FVertex Donor;
	Donor.Normal = { 0, 0, 2 };
	Donor.Tangent = { 0, 0, 1, 1 };
	Donor.PositionId = 12;
	Inherited.Check(Donor, F.H.Leaves.Sections.front());
	Inherited.Observe(Donor, 11);
	MAHO_TEST_CHECK(Context, !Inherited.Complete());
	Inherited.Observe(Donor, 12);
	MAHO_TEST_CHECK(Context, Inherited.Complete());
	// Even consistent images with the right union count do not authorize
	// welding two disconnected preimages to a single output point.
	GH::Dag::FContractions Weld;
	U32 PointA{}, PointB{}, PointC{};
	MAHO_TEST_REQUIRE(Context, Weld.Map(1, 12, PointA) && Weld.Map(2, 12, PointB) && Weld.Map(3, 12, PointC));
	Weld.Edge(PointA, PointB);
	MAHO_TEST_CHECK(Context, !Weld.Verify(1));
	Weld.Edge(PointB, PointC);
	MAHO_TEST_CHECK(Context, Weld.Verify(2) && !Weld.Verify(1));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Nodes[H.Groups.front().Parents.front()].LodRadius = 0; }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H) { H.Groups.front().Witnesses.front().Triangle = UINT32_MAX; }));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		for (auto& W : H.Groups.front().Witnesses)
			if (W.Corners != std::array<U32, 3>{ 0, 1, 2 })
			{
				for (auto& C : W.Corners) C = (C + 1) % 3;
				return;
			}
	}));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		auto& Parent = H.Clusters[H.Groups.front().Parents.front()];
		Parent.Vertices.front().PositionId ^= 1u;
	}));
	MAHO_TEST_CHECK(Context, Rejects([](auto& H)
	{
		auto& Parent = H.Clusters[H.Groups.front().Parents.front()];
		++Parent.Triangles.front().Edges.front().Incidence;
	}));
}
void PreserveArea(Test::FCaseContext& Context)
{
	const auto Mesh = OpenFan(32);
	const GB::FSettings Settings{ 8, 16, 1 };
	FFixture Off, On;
	MAHO_TEST_REQUIRE(Context, Off.Open(Mesh, Settings));
	MAHO_TEST_REQUIRE(Context, On.Open(Mesh, Settings, GH::FBuildOptions{ true }));
	MAHO_TEST_REQUIRE(Context, !Off.H.Groups.empty() && !On.H.Groups.empty());
	MAHO_TEST_CHECK(Context, !Off.H.Roots.empty() && !On.H.Roots.empty());

	FVirtualResourceId Old, FalseId, TrueId;
	MAHO_TEST_REQUIRE(Context, GH::Identity(Off.FineId, Old));
	MAHO_TEST_REQUIRE(Context, GH::Identity(Off.FineId, GH::FBuildOptions{}, FalseId));
	MAHO_TEST_REQUIRE(Context, GH::Identity(Off.FineId, GH::FBuildOptions{ true }, TrueId));
	MAHO_TEST_CHECK(Context, FalseId == Old);
	MAHO_TEST_CHECK(Context, TrueId != FalseId);
	MAHO_TEST_CHECK(Context, TrueId == On.Id);
	FBytes Again;
	MAHO_TEST_CHECK(Context, GH::Build(On.Fine, Again, GH::FBuildOptions{ true }) && Again == On.Bytes);
	GH::FHierarchy Decoded, Wrong;
	MAHO_TEST_CHECK(Context, GH::Verify(On.Fine, On.Dag, GH::FBuildOptions{ true }, Decoded));
	Wrong.Roots.push_back(UINT32_MAX);
	MAHO_TEST_CHECK(Context, !GH::Verify(On.Fine, On.Dag, GH::FBuildOptions{ false }, Wrong)
		&& Wrong.Roots == std::vector<U32>{ UINT32_MAX });
	Wrong = {};
	Wrong.Roots.push_back(UINT32_MAX);
	MAHO_TEST_CHECK(Context, !GH::Verify(Off.Fine, Off.Dag, GH::FBuildOptions{ true }, Wrong)
		&& Wrong.Roots == std::vector<U32>{ UINT32_MAX });

	// The outward pass must have changed at least one stored position.
	std::size_t Differences = 0;
	const std::size_t CommonClusters = On.H.Clusters.size() < Off.H.Clusters.size()
		? On.H.Clusters.size() : Off.H.Clusters.size();
	for (std::size_t I = 0; I < CommonClusters; ++I)
	{
		const auto& A = On.H.Clusters[I];
		const auto& B = Off.H.Clusters[I];
		if (A.Vertices.size() != B.Vertices.size()) continue;
		for (std::size_t J = 0; J < A.Vertices.size(); ++J)
		{
			const auto& X = A.Vertices[J].Position;
			const auto& Y = B.Vertices[J].Position;
			if (X.X != Y.X || X.Y != Y.Y || X.Z != Y.Z) ++Differences;
		}
	}
	MAHO_TEST_CHECK_MSG(Context, Differences > 0,
		"differences=" + std::to_string(Differences) + " clusters="
		+ std::to_string(CommonClusters) + " groups=" + std::to_string(On.H.Groups.size()));

	// SameBoundary/FPositions/Audit already ran inside Verify. Prove the
	// conservative bound over every witness, including the moved positions.
	double MaxDistance = 0;
	for (const auto& G : On.H.Groups)
	{
		MAHO_TEST_REQUIRE(Context, !G.Parents.empty() && G.Parents.front() < On.H.Nodes.size());
		const auto& Common = On.H.Nodes[G.Parents.front()];
		double Prior = 0;
		std::vector<std::array<FVec3, 3>> Targets;
		for (U32 P : G.Parents)
		{
			MAHO_TEST_REQUIRE(Context, P < On.H.Clusters.size());
			const auto& Cluster = On.H.Clusters[P];
			for (const auto& Face : Cluster.Triangles)
			{
				auto& Target = Targets.emplace_back();
				for (U32 K = 0; K < 3; ++K) Target[K] = Cluster.Vertices[Face.Indices[K]].Position;
			}
		}
		for (U32 C : G.Children)
		{
			MAHO_TEST_REQUIRE(Context, C < On.H.Nodes.size());
			Prior = (std::max)(Prior, On.H.Nodes[C].Error);
		}
		MAHO_TEST_CHECK(Context, Common.Error >= Prior + G.LocalError);
		std::size_t Index = 0;
		for (U32 C : G.Children)
		{
			const auto& Cluster = On.H.Clusters[C];
			for (const auto& Face : Cluster.Triangles)
			{
				MAHO_TEST_REQUIRE(Context, Index < G.Witnesses.size());
				const auto& W = G.Witnesses[Index++];
				MAHO_TEST_REQUIRE(Context, W.Triangle < Targets.size());
				if (W.Deleted)
				{
					MAHO_TEST_REQUIRE(Context, W.Corners[0] < 3);
					for (U32 K = 0; K < 3; ++K)
					{
						const auto& A = Cluster.Vertices[Face.Indices[K]].Position;
						const auto& B = Targets[W.Triangle][W.Corners[0]];
						const double D = std::hypot(double(A.X)-B.X, double(A.Y)-B.Y, double(A.Z)-B.Z);
						MAHO_TEST_CHECK(Context, D <= G.LocalError);
						MaxDistance = (std::max)(MaxDistance, D);
					}
					continue;
				}
				for (U32 K = 0; K < 3; ++K)
				{
					MAHO_TEST_REQUIRE(Context, W.Corners[K] < 3);
					const auto& A = Cluster.Vertices[Face.Indices[K]].Position;
					const auto& B = Targets[W.Triangle][W.Corners[K]];
					const double D = std::hypot(double(A.X)-B.X, double(A.Y)-B.Y, double(A.Z)-B.Z);
					MAHO_TEST_CHECK(Context, D <= G.LocalError);
					MaxDistance = (std::max)(MaxDistance, D);
				}
			}
		}
		MAHO_TEST_CHECK(Context, Index == G.Witnesses.size());
	}
	MAHO_TEST_CHECK(Context, MaxDistance > 0);
}
} // namespace

MAHO_TEST_CASE("GeometryHierarchy.RoundTrip", RoundTrip)
MAHO_TEST_CASE("GeometryHierarchy.Validation", Validation)
MAHO_TEST_CASE("GeometryHierarchy.PreserveArea", PreserveArea)
