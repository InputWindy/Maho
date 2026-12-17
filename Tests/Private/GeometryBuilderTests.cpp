/// Real MVRS round trips. Expected topology and corner values come from the source fixture.
#include "TestFramework.h"

#include <GeometryBuilder/GeometryBuilder.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <chrono>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::GeometryBuilder;
using U32 = std::uint32_t;

struct FArtifact
{
	std::filesystem::path Root;
	std::vector<std::byte> Bytes;
	FVirtualResourceId Id;
	FVirtualResourceReader Reader;
	FDirectory Directory;
	FStatistics Stats;

	bool Open(const FInput& Input)
	{
		if (!Identity(Input, Id) || !Build(Input, Bytes)) return false;
		std::error_code Error;
		const auto Parent = std::filesystem::temp_directory_path(Error);
		if (Error) return false;
		const auto Path = Parent / ("MahoLeaf-" + Id.BuildKey.ToHexString().substr(0, 12) + "-"
			+ std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		if (!std::filesystem::create_directory(Path, Error)) return false;
		Root = Path;
		FVirtualResourceCache Cache(Root);
		return Cache.Publish(Id, Bytes) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(Id, Reader) && DecodeDirectory(*Reader.GetDirectory(), Directory)
			&& Verify(Input, Reader, &Stats);
	}

	~FArtifact()
	{
		std::error_code Ignored;
		if (!Root.empty()) std::filesystem::remove_all(Root, Ignored);
	}
};

void CheckTopology(Test::FCaseContext& Context)
{
	// Three faces on one edge through sections and hard attribute seams,
	// two with the same winding, plus an exactly collinear face.
	const FVec3 A{ 0, 0, 0 }, B{ 1, 0, 0 }, X{ 10, 0, 0 }, Y{ 11, 0, 0 };
	std::array<FStaticMeshAsset, 6> Meshes;
	Meshes[0].Positions = { A, B, { 0, 1, 0 } };
	Meshes[1].Positions = { B, { -0.0f, 0, 0 }, { 0, -1, 0 } };
	Meshes[2].Positions = { B, A, { 0, 0, 1 } };
	Meshes[3].Positions = { X, Y, { 10, 2, 1 } };
	Meshes[4].Positions = { X, Y, { 10, 2, 2 } };
	Meshes[5].Positions = { A, B, { 2, 0, 0 } };
	std::array<FSourceSection, 6> Sections;
	for (U32 S = 0; S < Sections.size(); ++S)
	{
		auto& G = Meshes[S];
		G.Indices = { 0, 1, 2 };
		const float Sign = S ? -1.0f : 1.0f;
		G.Normals.assign(3, FVec3{ 0, 0, Sign });
		G.Tangents.assign(3, FVec4{ 1, 0, 0, Sign });
		G.UV0.assign(3, FVec2{ 0, static_cast<float>(S) });
		auto& Slot = G.AuxSlots[3];
		Slot.ComponentCount = 1;
		Slot.InterpolationType = EStaticMeshAuxSlotInterpolationType::Discrete;
		Slot.Values.assign(3, FVec4{ static_cast<float>(S), 2, 3, 4 });
		Sections[S] = { &G, 2, S, 9 - S, 31 };
	}
	const FInput Input{ Sections, { 1, 3, 1 } };
	FArtifact Artifact;
	MAHO_TEST_REQUIRE(Context, Artifact.Open(Input));
	const auto& D = Artifact.Directory;
	const auto& Stats = Artifact.Stats;
	MAHO_TEST_CHECK(Context, D.ClusterCount == 6 && D.PositionCount == 10 && D.VertexCount == 18);
	MAHO_TEST_CHECK(Context, Stats.OppositePairs == 2 && Stats.ExternalEdges == 3);
	MAHO_TEST_CHECK(Context, Stats.NonManifoldEdges == 1 && Stats.OrientationConflicts == 1);
	MAHO_TEST_CHECK(Context, Stats.DegenerateTriangles == 1 && Stats.IsolatedTriangles == 2);
	MAHO_TEST_CHECK(Context, Stats.BoundaryEdges == 10 && Stats.LocalVertices == 18);

	std::vector<std::byte> Page;
	std::vector<FCluster> Clusters;
	MAHO_TEST_REQUIRE(Context, Artifact.Reader.ReadPage(1, Page) && DecodePage(D, 1, Page, Clusters));
	std::array<U32, 6> Seen{};
	for (const auto& Cluster : Clusters)
	{
		MAHO_TEST_REQUIRE(Context, Cluster.Triangles.size() == 1 && Cluster.Vertices.size() == 3);
		const auto& T = Cluster.Triangles.front();
		const auto S = T.SectionIndex;
		++Seen[S];
		MAHO_TEST_CHECK(Context, D.Sections[S].MaterialSlotIndex == 9 - S && D.Sections[S].SourceFlags == 31);
		MAHO_TEST_CHECK(Context, T.SourceTriangle == 0 && T.bDegenerate == (S == 5));
		MAHO_TEST_CHECK(Context, T.Edges[0].Incidence == (S < 3 ? 3u : S < 5 ? 2u : 0u));
		MAHO_TEST_CHECK(Context, T.Edges[0].OppositeCount == (S == 0 ? 2u : S < 3 ? 1u : 0u));
		MAHO_TEST_CHECK(Context, T.Edges[0].ExternalCount == T.Edges[0].OppositeCount);
		for (U32 C = 0; C < 3; ++C)
		{
			const auto& V = Cluster.Vertices[T.Indices[C]];
			const auto& P = Meshes[S].Positions[C];
			MAHO_TEST_CHECK(Context, V.SourceVertex == C && V.SectionIndex == S);
			MAHO_TEST_CHECK(Context, !std::memcmp(&V.Position, &P, sizeof(P)));
			MAHO_TEST_CHECK(Context, V.Normal.Z == Meshes[S].Normals[C].Z && V.Tangent.W == V.Normal.Z);
			MAHO_TEST_CHECK(Context, V.Uv0.Y == static_cast<float>(S) && V.Aux[3].X == V.Uv0.Y);
			const auto& Bounds = Cluster.Bounds;
			const double DX = static_cast<double>(P.X) - Bounds.Center.X;
			const double DY = static_cast<double>(P.Y) - Bounds.Center.Y;
			const double DZ = static_cast<double>(P.Z) - Bounds.Center.Z;
			MAHO_TEST_CHECK(Context, DX * DX + DY * DY + DZ * DZ <= Bounds.Radius * Bounds.Radius);
		}
		if (S == 0)
		{
			MAHO_TEST_CHECK(Context, Cluster.Bounds.SurfaceArea == 0.5);
			MAHO_TEST_CHECK(Context, std::abs(Cluster.Bounds.MaxEdgeLength - std::sqrt(2.0)) < 1e-12);
		}
	}
	for (auto Count : Seen) MAHO_TEST_CHECK(Context, Count == 1);
	FArtifact Merged;
	MAHO_TEST_REQUIRE(Context, Merged.Open({ Sections, { 128, 256, 2 } }));
	MAHO_TEST_CHECK(Context, Merged.Stats.MaxMaterials == 2 && Merged.Stats.ExternalEdges < Stats.ExternalEdges);
}

void CheckCapacity(Test::FCaseContext& Context)
{
	FStaticMeshAsset Mesh;
	for (U32 I = 0; I < 300; ++I)
	{
		const float Y = static_cast<float>(I + 1);
		const U32 Start = I * 3;
		Mesh.Positions.insert(Mesh.Positions.end(), { { 0, 0, 0 }, { 1, 0, 0 }, { 0, Y, 0 } });
		Mesh.Indices.insert(Mesh.Indices.end(), { Start + I % 2, Start + 1 - I % 2, Start + 2 });
	}
	FSourceSection Section{ &Mesh };
	const FInput Input{ std::span(&Section, 1) };
	FArtifact Fan;
	MAHO_TEST_REQUIRE(Context, Fan.Open(Input));
	MAHO_TEST_CHECK(Context, Fan.Stats.MaxVertices == 255 && Fan.Stats.MaxTriangles == 85);
	MAHO_TEST_CHECK(Context, Fan.Stats.OppositePairs == 150 * 150 && Fan.Stats.ExternalEdges == 300);
	MAHO_TEST_CHECK(Context, Fan.Stats.NonManifoldEdges == 1 && Fan.Directory.ClusterCount == 4);

	// A connected indexed strip with shared corners should reach the triangle limit.
	Mesh = {};
	for (U32 I = 0; I <= 128; ++I)
	{
		const float X = static_cast<float>(I);
		Mesh.Positions.insert(Mesh.Positions.end(), { { X, 0, 0 }, { X, 1, 0 } });
		if (!I) continue;
		const U32 A = (I - 1) * 2;
		Mesh.Indices.insert(Mesh.Indices.end(), { A, A + 2, A + 1, A + 2, A + 3, A + 1 });
	}
	FArtifact Strip;
	MAHO_TEST_REQUIRE(Context, Strip.Open(Input));
	MAHO_TEST_CHECK(Context, Strip.Directory.ClusterCount == 2 && Strip.Stats.MaxTriangles == 128);
	MAHO_TEST_CHECK(Context, Strip.Stats.LocalVertices == 260 && Strip.Stats.MaxVertices == 130);
	MAHO_TEST_CHECK(Context, Strip.Stats.ExternalEdges == 2 && Strip.Stats.OppositePairs == 255);
	MAHO_TEST_CHECK(Context, Strip.Stats.BoundaryEdges == 258);

	// Two sheets of tiny isolated triangles at widely separated origins.
	// At 256 attribute vertices per cluster there must be at least four
	// clusters per 16x16 sheet. No cluster may straddle the large gap.
	Mesh = {};
	for (U32 Sheet = 0; Sheet < 2; ++Sheet)
	{
		for (U32 I = 0; I < 256; ++I)
		{
			const auto X = static_cast<float>(I % 16 + Sheet * 4096);
			const auto Y = static_cast<float>(I / 16);
			const auto V = static_cast<U32>(Mesh.Positions.size());
			Mesh.Positions.insert(Mesh.Positions.end(),
				{ { X, Y, 0 }, { X + 0.0009765625f, Y, 0 }, { X, Y + 0.0009765625f, 0 } });
			Mesh.Indices.insert(Mesh.Indices.end(), { V, V + 1, V + 2 });
		}
	}
	FArtifact Islands;
	MAHO_TEST_REQUIRE(Context, Islands.Open(Input));
	MAHO_TEST_CHECK(Context, Islands.Stats.IsolatedTriangles == 512 && Islands.Stats.OppositePairs == 0);
	MAHO_TEST_CHECK(Context, Islands.Directory.ClusterCount >= 8 && Islands.Directory.ClusterCount <= 16);
	std::vector<FCluster> Clusters;
	std::vector<std::byte> Page;
	MAHO_TEST_REQUIRE(Context, Islands.Reader.ReadPage(1, Page) && DecodePage(Islands.Directory, 1, Page, Clusters));
	for (const auto& Cluster : Clusters)
		MAHO_TEST_CHECK(Context, Cluster.Bounds.Max.X - Cluster.Bounds.Min.X < 16.0f);

	// Identical centroids and no eligible opposite edge. A stable source
	// rank breaks all nearest-neighbor ties even across leaf-block boundaries.
	Mesh.Positions.resize(3);
	Mesh.Indices.clear();
	for (U32 I = 0; I < 4096; ++I) Mesh.Indices.insert(Mesh.Indices.end(), { 0, 1, 2 });
	FArtifact Coincident;
	MAHO_TEST_REQUIRE(Context, Coincident.Open(Input));
	MAHO_TEST_CHECK(Context, Coincident.Stats.IsolatedTriangles == 4096 && Coincident.Directory.ClusterCount == 32);
	MAHO_TEST_REQUIRE(Context, Coincident.Reader.ReadPage(1, Page) && DecodePage(Coincident.Directory, 1, Page, Clusters));
	U32 Rank = 0;
	for (const auto& Cluster : Clusters)
		for (const auto& T : Cluster.Triangles) MAHO_TEST_CHECK(Context, T.SourceTriangle == Rank++);

	// Point geometry and very large finite positions must not divide by zero or overflow.
	Mesh.Positions = { { 0, 0, 0 } };
	Mesh.Indices = { 0, 0, 0 };
	FArtifact Point;
	MAHO_TEST_REQUIRE(Context, Point.Open(Input));
	MAHO_TEST_CHECK(Context, Point.Stats.DegenerateTriangles == 1 && Point.Directory.PositionCount == 1);
	const float Limit = (std::numeric_limits<float>::max)();
	Mesh.Positions = { { -Limit, 0, 0 }, { Limit, 0, 0 }, { 0, Limit, 0 } };
	Mesh.Indices = { 0, 1, 2 };
	FArtifact Large;
	MAHO_TEST_REQUIRE(Context, Large.Open(Input));
	MAHO_TEST_CHECK(Context, Large.Stats.DegenerateTriangles == 0);

	// Subtracting the distant first corner from the two near corners
	// would round both edges to exactly the same vector, even in double.
	const float Far = 1.0e20f;
	Mesh.Positions = { { Far, Far, 0 }, { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 } };
	Mesh.Indices = { 0, 1, 2, 1, 0, 3 };
	FArtifact Thin;
	MAHO_TEST_REQUIRE(Context, Thin.Open(Input));
	MAHO_TEST_CHECK(Context, Thin.Stats.DegenerateTriangles == 1 && Thin.Stats.OppositePairs == 0);
	MAHO_TEST_CHECK(Context, Thin.Stats.BoundaryEdges == 3 && Thin.Stats.IsolatedTriangles == 1);
	MAHO_TEST_REQUIRE(Context, Thin.Reader.ReadPage(1, Page) && DecodePage(Thin.Directory, 1, Page, Clusters));
	MAHO_TEST_REQUIRE(Context, Clusters.size() == 1);
	MAHO_TEST_CHECK(Context, Clusters[0].Bounds.SurfaceArea == 0.5 * static_cast<double>(Far));

	// The exact signed determinant has unit magnitude. Its unit term is
	// lost by ordinary summation of the six projected products.
	Mesh.Positions = { { Far, Far, 0 }, { 1, 0, 0 }, { 2, 1, 0 } };
	Mesh.Indices = { 0, 1, 2 };
	FArtifact Cancellation;
	MAHO_TEST_REQUIRE(Context, Cancellation.Open(Input));
	MAHO_TEST_REQUIRE(Context, Cancellation.Reader.ReadPage(1, Page)
		&& DecodePage(Cancellation.Directory, 1, Page, Clusters));
	MAHO_TEST_CHECK(Context, Cancellation.Stats.DegenerateTriangles == 0 && Clusters[0].Bounds.SurfaceArea == 0.5);
}

void CheckStorage(Test::FCaseContext& Context)
{
	FStaticMeshAsset G;
	G.Positions = { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 } };
	G.UV0 = { { 0, 0 }, { 1, 0 }, { 0, 1 } };
	G.AuxSlots[2].Values.assign(3, FVec4{ 1, 2, 3, 4 });
	for (U32 I = 0; I < 65; ++I)
		G.Indices.insert(G.Indices.end(), { I % 2, 1 - I % 2, 2 });
	FSourceSection Source{ &G, 2, 3, 4, 4 };
	FInput Input{ std::span(&Source, 1), { 1, 3, 1 } };
	FArtifact A;
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	MAHO_TEST_CHECK(Context, A.Directory.Pages.size() == 2 && A.Stats.OppositePairs == 3 * 33 * 32);
	std::vector<std::byte> Again;
	MAHO_TEST_REQUIRE(Context, Build(Input, Again));
	MAHO_TEST_CHECK(Context, Again == A.Bytes);

	FDirectory D;
	auto SourceDir = *A.Reader.GetDirectory();
	MAHO_TEST_REQUIRE(Context, DecodeDirectory(SourceDir, D));
	SourceDir.Metadata.pop_back();
	MAHO_TEST_CHECK(Context, !DecodeDirectory(SourceDir, D));
	SourceDir = *A.Reader.GetDirectory();
	++SourceDir.Identity.ProducerVersion;
	MAHO_TEST_CHECK(Context, !DecodeDirectory(SourceDir, D));
	std::vector<FCluster> Decoded;
	std::vector<std::byte> Tail;
	MAHO_TEST_REQUIRE(Context, A.Reader.ReadPage(2, Tail) && DecodePage(D, 2, Tail, Decoded));
	MAHO_TEST_CHECK(Context, !DecodePage(D, 0, Tail, Decoded) && !DecodePage(D, 1, Tail, Decoded));
	MAHO_TEST_REQUIRE(Context, Decoded.size() == 1 && Tail.size() == 68 + 3 * 48 + 60);
	// Tamper with the first source vertex even under a matching page hash.
	Tail[72] = std::byte{ 99 };
	MAHO_TEST_CHECK(Context, !DecodePage(D, 2, Tail, Decoded));
	D.Pages.back().LogicalHash = ComputeSha256(Tail);
	MAHO_TEST_CHECK(Context, !DecodePage(D, 2, Tail, Decoded));
	Tail.pop_back();
	D.Pages.back().LogicalHash = ComputeSha256(Tail);
	D.Pages.back().LogicalBytes = Tail.size();
	MAHO_TEST_CHECK(Context, !DecodePage(D, 2, Tail, Decoded));

	FVirtualResourceId Changed;
	G.BoundsMin.X = 2;
	MAHO_TEST_CHECK(Context, Identity(Input, Changed) && Changed == A.Id);
	++Source.MaterialSlotIndex;
	MAHO_TEST_CHECK(Context, Identity(Input, Changed) && Changed != A.Id && !Verify(Input, A.Reader));
	--Source.MaterialSlotIndex;
	G.UV0[0].X = -0.0f;
	MAHO_TEST_CHECK(Context, Identity(Input, Changed) && Changed != A.Id);
	G.UV0[0].X = 0;
	G.AuxSlots[2].InterpolationType = EStaticMeshAuxSlotInterpolationType::Discrete;
	MAHO_TEST_CHECK(Context, Identity(Input, Changed) && Changed != A.Id);
	G.AuxSlots[2].InterpolationType = EStaticMeshAuxSlotInterpolationType::Linear;
	++Input.Settings.MaxTriangles;
	MAHO_TEST_CHECK(Context, Identity(Input, Changed) && Changed != A.Id);
	Input.Settings.MaxTriangles = 129;
	MAHO_TEST_CHECK(Context, !Build(Input, Again) && Again == A.Bytes);
	Input.Settings.MaxTriangles = 1;
	G.Indices[0] = 3;
	MAHO_TEST_CHECK(Context, !Identity(Input, Changed) && !Build(Input, Again) && Again == A.Bytes);
	G.Indices[0] = 0;
	G.Positions[1].X = (std::numeric_limits<float>::quiet_NaN)();
	MAHO_TEST_CHECK(Context, !Identity(Input, Changed));
	G.Positions[1].X = 1;
	G.Indices.pop_back();
	MAHO_TEST_CHECK(Context, !Identity(Input, Changed));
}

} // namespace

MAHO_TEST_CASE("GeometryBuilder.Topology", CheckTopology)
MAHO_TEST_CASE("GeometryBuilder.Capacity", CheckCapacity)
MAHO_TEST_CASE("GeometryBuilder.Storage", CheckStorage)
