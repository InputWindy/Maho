/// Deployment, streaming dependencies and the independent GPAG traversal tree.
#include "TestFramework.h"

#include <GeometryBuilder/GeometryHierarchy.h>
#include <GeometryBuilder/GeometryPages.h>
#include <VirtualResource/VirtualResourceCache.h>

namespace
{
using namespace Maho;
namespace GB = GeometryBuilder;
namespace GH = GB::Hierarchy;
namespace GP = GB::Pages;
using GP::U32;
using FBytes = std::vector<std::byte>;

// Generate authenticated resources and persist only the final GPAG in the
// deployed reader. No direct writes to an existing cache or project content.
struct FFixture
{
	GH::FHierarchy H;
	FVirtualResourceId DagId;
	FVirtualResourceReader Reader;
	GP::FDirectory D;
	std::filesystem::path Root;
	FBytes Image;

	bool Open(const FStaticMeshAsset& Mesh, GB::FSettings Settings)
	{
		std::error_code Error;
		const auto Parent = std::filesystem::temp_directory_path(Error);
		if (Error) return false;
		const auto Path = Parent / ("Maho-GPAG-" + std::to_string(
			std::chrono::steady_clock::now().time_since_epoch().count()));
		if (!std::filesystem::create_directory(Path, Error)) return false;
		Root = Path;
		FVirtualResourceCache Cache(Root);
		const GB::FSourceSection Section{ &Mesh };
		const GB::FInput Input{ std::span(&Section, 1), Settings };
		FVirtualResourceId FineId, Id;
		FVirtualResourceReader Fine, Dag;
		FBytes Bytes;
		return GB::Identity(Input, FineId) && GB::Build(Input, Bytes)
			&& Cache.Publish(FineId, Bytes) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(FineId, Fine) && GB::Verify(Input, Fine)
			&& GH::Identity(FineId, DagId) && GH::Build(Fine, Bytes)
			&& Cache.Publish(DagId, Bytes) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(DagId, Dag) && GH::Verify(Fine, Dag, H)
			&& GP::Identity(DagId, Id) && GP::Build(H, DagId, Image)
			&& Cache.Publish(Id, Image) == EVirtualResourcePublication::Published
			&& Cache.OpenVerified(Id, Reader) && GP::Verify(H, Reader, D);
	}

	~FFixture()
	{
		std::error_code Ignored;
		if (!Root.empty()) std::filesystem::remove_all(Root, Ignored);
	}
};

FStaticMeshAsset Grid(U32 N)
{
	FStaticMeshAsset Mesh;
	for (U32 Y = 0; Y <= N; ++Y)
		for (U32 X = 0; X <= N; ++X)
		{
			const float U = static_cast<float>(X), V = static_cast<float>(Y);
			Mesh.Positions.push_back({ U, V, 0 });
			Mesh.UV0.push_back({ -U, V });
			if (!X || !Y) continue;
			const auto I = (Y - 1) * (N + 1) + X - 1;
			Mesh.Indices.insert(Mesh.Indices.end(), { I, I+1, I+N+1, I+1, I+N+2, I+N+1 });
		}
	return Mesh;
}

void Decode(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context, F.Open(Grid(16), { 8, 20, 1 }));
	const auto& D = F.D;
	MAHO_TEST_REQUIRE(Context, D.DagId == F.DagId && D.Groups.size() >= 3 && D.Layout.Pages.empty());
	MAHO_TEST_CHECK(Context, D.Clusters.size() == F.H.Clusters.size() && D.RootClusterCount == F.H.Roots.size());
	FBytes Again;
	MAHO_TEST_CHECK(Context, GP::Build(F.H, F.DagId, Again) && Again == F.Image);
	std::vector<bool> Covered(512);
	for (U32 I = 0; I < D.Pages.size(); ++I)
	{
		FBytes Bytes;
		std::vector<GB::FCluster> Page;
		MAHO_TEST_REQUIRE(Context, F.Reader.ReadPage(I + 1, Bytes) && GP::DecodePage(D, I, Bytes, Page));
		const auto& P = D.Pages[I];
		MAHO_TEST_CHECK(Context, P.GpuBytes == Bytes.size() && P.GpuBytes <= GP::KPageBytes
			&& P.Clusters.size() == Page.size() && Page.size() <= GP::KMaxClusters);
		for (U32 J = 0; J < Page.size(); ++J)
		{
			const auto Id = P.Clusters[J];
			const auto& Node = F.H.Nodes[Id];
			const auto& C = D.Clusters[Id];
			MAHO_TEST_CHECK(Context, C.Page == I && C.Slot == J && C.Error >= Node.Error
				&& C.LodRadius >= Node.LodRadius && C.MaxEdgeLength >= Page[J].Bounds.MaxEdgeLength);
			if (Node.GeneratingGroup != GP::KNone) continue;
			for (const auto& Face : Page[J].Triangles)
			{
				MAHO_TEST_REQUIRE(Context, Face.SourceTriangle < Covered.size() && !Covered[Face.SourceTriangle]);
				Covered[Face.SourceTriangle] = true;
			}
		}
	}
	MAHO_TEST_CHECK(Context, std::ranges::find(Covered, false) == Covered.end());
}

void Packing(Test::FCaseContext& Context)
{
	// 129 distinct leaf triangle identities with identical geometry. The
	// cluster cap must break the page long before the byte budget runs out.
	FStaticMeshAsset Mesh;
	Mesh.Positions.push_back({ 0, 0, 0 });
	Mesh.Indices.resize(129 * 3);
	FFixture Many;
	MAHO_TEST_REQUIRE(Context, Many.Open(Mesh, { 1, 3, 1 }));
	const auto& D = Many.D;
	MAHO_TEST_REQUIRE(Context, D.Groups.empty() && D.Pages.size() == 2 && D.RootPageCount == 2);
	MAHO_TEST_CHECK(Context, D.Pages[0].Clusters.size() == 128 && D.Pages[1].Clusters.size() == 1
		&& D.Pages[0].GpuBytes + D.Pages[1].GpuBytes < GP::KPageBytes);
	Mesh.Indices.resize(3);
	FFixture Single;
	MAHO_TEST_REQUIRE(Context, Single.Open(Mesh, { 1, 3, 1 }));
	const auto& S = Single.D;
	MAHO_TEST_CHECK(Context, S.Pages.size() == 1 && S.Groups.empty() && S.RootClusterCount == 1
		&& S.Nodes.size() == 1 && S.Nodes[0][0].Part == 0 && S.Nodes[0][0].Node == GP::KNone
		&& S.Nodes[0][1].Part == GP::KNone && S.Nodes[0][1].Node == GP::KNone);
	MAHO_TEST_CHECK(Context, GP::Index::Fits(64000, 5, 1520) && !GP::Index::Fits(64000, 5, 1536)
		&& !GP::Index::Fits(16, 128, 320) && !GP::Index::Fits(16, 1, UINT32_MAX));
	const double Edge = std::nextafter(1., 2.);
	MAHO_TEST_CHECK(Context, GP::Spatial::Upper(Edge) == std::nextafter(1.f, 2.f));
	// Exercise the out-of-range conversion at runtime as well as the ULP boundary.
	const volatile double Oversized = (std::numeric_limits<double>::max)();
	MAHO_TEST_CHECK(Context, !std::isfinite(GP::Spatial::Upper(Oversized)));
}

// Isolate graph and placement from codec bytes. Two groups of 24 children
// and two shared-page roots. Eight slots exactly fill the first six pages.
// Part 1 begins on the last root page. Page 3 mixes two streaming groups.
GP::FDirectory Synthetic()
{
	GP::FDirectory D;
	auto& L = D.Layout;
	L.ClusterCount = 48;
	L.TriangleCount = 48 * 128;
	L.VertexCount = L.PositionCount = D.PositionCount = 128;
	auto& S = L.Sections.emplace_back();
	S.VertexCount = L.VertexCount;
	S.TriangleCount = L.TriangleCount;
	D.RootPageCount = 1;
	D.RootClusterCount = 2;
	D.Pages.resize(7);
	D.Groups = { { 48, 1, 1, 4 }, { 49, 1, 5, 4 } };
	D.Clusters.resize(50);
	for (U32 I = 0; I < 50; ++I)
	{
		auto& C = D.Clusters[(I + 48) % 50];
		C.VertexCount = C.TriangleCount = 128;
		C.Page = I / 8;
		C.Slot = I % 8;
		C.Bytes = C.Slot ? 8176 : 8160;
		if (I < 2)
		{
			C.Level = 1;
			C.GeneratingGroup = I;
			C.Error = 0.25f;
		}
		else C.ConsumingGroup = (I - 2) / 24;
		if (!C.Slot || D.Parts.back().Group != C.ConsumingGroup)
			D.Parts.push_back({ C.ConsumingGroup, C.Page, C.Slot });
		++D.Parts.back().ClusterCount;
	}
	return D;
}

void Traversal(Test::FCaseContext& Context)
{
	auto D = Synthetic();
	MAHO_TEST_REQUIRE(Context, GP::Index::Link(D) && GP::Spatial::BuildTree(D));
	MAHO_TEST_REQUIRE(Context, D.Nodes.size() > 1 && D.Parts.size() == 9 && D.Pages[3].Parts.size() == 2);
	for (U32 I = 0; I < 7; ++I)
	{
		if (I < 6) MAHO_TEST_CHECK(Context, D.Pages[I].GpuBytes == 65536);
		if (I) MAHO_TEST_CHECK(Context, D.Pages[I].Dependencies == std::vector<U32>{ 0 });
		else MAHO_TEST_CHECK(Context, D.Pages[I].Dependencies.empty());
	}
	for (U32 I = 0; I < D.Parts.size(); ++I)
	{
		const auto& P = D.Parts[I];
		const auto& S = D.Nodes[P.TreeSlot / 4][P.TreeSlot % 4];
		MAHO_TEST_CHECK(Context, S.Part == I && S.Node == GP::KNone);
		if (I == 0) MAHO_TEST_CHECK(Context, !S.RequestCount);
		else MAHO_TEST_CHECK(Context, S.MinError == 0 && S.MaxError == 0.25f
			&& S.FirstRequest == (I <= 4 ? 1u : 3u) && S.RequestCount == (I <= 4 ? 3u : 4u));
	}
	auto Bad = Synthetic();
	Bad.Groups[0].FirstPart = UINT32_MAX;
	MAHO_TEST_CHECK(Context, !GP::Index::Link(Bad));
	Bad = Synthetic();
	Bad.Clusters.front().Bytes += 16;
	MAHO_TEST_CHECK(Context, !GP::Index::Link(Bad));
	D.Nodes.front().front().Node = 0;
	MAHO_TEST_CHECK(Context, !GP::Spatial::CheckTree(D));
}

// Two branches independently refine subsets of the same root page.
// Page 5 straddles unrelated groups with distinct streaming parent pages.
// Root membership alone cannot expose either fine group.
GP::FDirectory Branches()
{
	GP::FDirectory D;
	auto& L = D.Layout;
	L.ClusterCount = 52; // 46 reducible, six stalled.
	L.TriangleCount = L.ClusterCount * 128;
	L.VertexCount = L.PositionCount = D.PositionCount = 128;
	auto& S = L.Sections.emplace_back();
	S.VertexCount = L.VertexCount;
	S.TriangleCount = L.TriangleCount;
	D.RootPageCount = 1;
	D.RootClusterCount = 8;
	D.Pages.resize(9);
	D.Groups = { { 52, 8, 3, 3 }, { 60, 8, 6, 4 }, { 68, 1, 1, 1 }, { 69, 1, 2, 1 } };
	D.Clusters.resize(70);
	for (U32 I = 0; I < 70; ++I)
	{
		// Slots 0..7 = 68,69,46..51. Slots 8..23 = 52..67. Then the 46 leaves.
		const U32 Id = I < 2 ? 68 + I : I < 24 ? 44 + I : I - 24;
		auto& C = D.Clusters[Id];
		C.VertexCount = C.TriangleCount = 128;
		C.Page = I / 8;
		C.Slot = I % 8;
		C.Bytes = C.Slot ? 8176 : 8160;
		if (Id >= 68)
		{
			C.Level = 2;
			C.GeneratingGroup = Id - 66;
		}
		else if (Id >= 52)
		{
			C.Level = 1;
			C.GeneratingGroup = (Id - 52) / 8;
			C.ConsumingGroup = C.GeneratingGroup + 2;
		}
		else if (Id < 46) C.ConsumingGroup = Id < 22 ? 0 : 1;
		if (!C.Slot || D.Parts.back().Group != C.ConsumingGroup)
			D.Parts.push_back({ C.ConsumingGroup, C.Page, C.Slot });
		++D.Parts.back().ClusterCount;
	}
	return D;
}

void Closure(Test::FCaseContext& Context)
{
	auto D = Branches();
	MAHO_TEST_REQUIRE(Context, GP::Index::Link(D) && GP::Spatial::BuildTree(D));
	MAHO_TEST_CHECK(Context, D.Pages[5].Parts.size() == 2 && D.Pages[5].Dependencies.empty());
	MAHO_TEST_CHECK(Context, D.Pages[3].Dependencies == std::vector<U32>{ 1 });
	MAHO_TEST_CHECK(Context, D.Pages[6].Dependencies == std::vector<U32>{ 2 });
	MAHO_TEST_CHECK(Context, D.Groups[0].ParentPages == std::vector<U32>{ 1 });
	MAHO_TEST_CHECK(Context, D.Groups[1].ParentPages == std::vector<U32>{ 2 });
	std::vector<U32> Out;
	const auto Check = [&](std::initializer_list<U32> Groups, std::initializer_list<U32> Expected)
	{
		return GP::RequestPages(D, Groups, Out) && std::ranges::equal(Out, Expected);
	};
	MAHO_TEST_CHECK(Context, Check({}, { 0 }));
	MAHO_TEST_CHECK(Context, Check({ 2 }, { 0, 1 }));
	MAHO_TEST_CHECK(Context, Check({ 0 }, { 0, 1, 3, 4, 5 }));
	MAHO_TEST_CHECK(Context, Check({ 1 }, { 0, 2, 5, 6, 7, 8 }));
	MAHO_TEST_CHECK(Context, Check({ 1, 0, 3, 0 }, { 0, 1, 2, 3, 4, 5, 6, 7, 8 }));
	const auto Previous = Out;
	MAHO_TEST_CHECK(Context, !GP::RequestPages(D, std::array{ UINT32_MAX }, Out) && Previous == Out);
}

void Corrupt(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context, F.Open(Grid(8), { 4, 10, 1 }) && !F.D.Groups.empty());
	const auto Reject = [&](auto Change)
	{
		auto D = F.D;
		Change(D);
		auto Directory = *F.Reader.GetDirectory();
		Directory.Metadata = GP::Wire::Metadata(D);
		GP::FDirectory Out;
		Out.RootPageCount = UINT32_MAX;
		return !GP::DecodeDirectory(Directory, Out) && Out.RootPageCount == UINT32_MAX;
	};
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.RootPageCount = 0; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Clusters[0].Slot = UINT32_MAX; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Groups[0].ParentCount = UINT32_MAX; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Groups[0].FirstPart = UINT32_MAX; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Parts[0].TreeSlot = UINT32_MAX; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Nodes.front()[0].Max.X += 1.f; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Nodes.front()[0].Node = 0; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Clusters.back().LodRadius = 0; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Clusters.front().Error = -1; }));
	MAHO_TEST_CHECK(Context, Reject([](auto& D) { D.Parts.front().ClusterCount = 0; }));
	auto Source = *F.Reader.GetDirectory();
	Source.Pages.front().Dependencies.push_back(1);
	GP::FDirectory Result;
	MAHO_TEST_CHECK(Context, !GP::DecodeDirectory(Source, Result));
	FBytes Page;
	MAHO_TEST_REQUIRE(Context, F.Reader.ReadPage(1, Page));
	std::vector<GB::FCluster> Out(3);
	MAHO_TEST_CHECK(Context, !GP::DecodePage(F.D, UINT32_MAX, Page, Out));
	MAHO_TEST_CHECK(Context, !GP::DecodePage(F.D, 0, std::span(Page).first(Page.size() - 1), Out));
	// Forged offset and recomputed logical hash bypass MVRS integrity checks.
	Page[20] ^= std::byte{ 16 };
	F.D.Pages[0].LogicalHash = ComputeSha256(Page);
	MAHO_TEST_CHECK(Context, !GP::DecodePage(F.D, 0, Page, Out) && Out.size() == 3);
	FVirtualResourceId Invalid;
	auto Preserved = F.Image;
	MAHO_TEST_CHECK(Context, !GP::Build(F.H, Invalid, Preserved) && Preserved == F.Image);
	F.H.Roots.front() = UINT32_MAX;
	MAHO_TEST_CHECK(Context, !GP::Build(F.H, F.DagId, Preserved) && Preserved == F.Image);
}
} // namespace

MAHO_TEST_CASE("GeometryPages.Decode", Decode)
MAHO_TEST_CASE("GeometryPages.Packing", Packing)
MAHO_TEST_CASE("GeometryPages.Traversal", Traversal)
MAHO_TEST_CASE("GeometryPages.Corrupt", Corrupt)
MAHO_TEST_CASE("GeometryPages.Closure", Closure)
