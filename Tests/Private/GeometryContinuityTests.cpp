#include "TestFramework.h"

#include <GeometryBuilder/GeometryCut.h>
#include <GeometryBuilder/GeometryHierarchy.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <map>

#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
namespace GB = GeometryBuilder;
namespace GH = GeometryBuilder::Hierarchy;

// A smooth paraboloid with alternating UV orientation at each column. Every
// source position has a single attribute tuple. Adjacent charts share values
// along the fold even though their gradients point in opposite directions.
FStaticMeshAsset FoldedChart()
{
	using Interpolation = EStaticMeshAuxSlotInterpolationType;
	FStaticMeshAsset G;
	G.AuxSlots[1].ComponentCount = 2;
	G.AuxSlots[2].InterpolationType = Interpolation::NormalizedDirection;
	G.AuxSlots[3].InterpolationType = Interpolation::Discrete;
	constexpr unsigned N = 12;
	for (unsigned Y = 0; Y <= N; ++Y)
		for (unsigned X = 0; X <= N; ++X)
		{
			const float U = float(X) / N;
			const float V = float(Y) / N;
			const float A = U - 0.5f;
			const float B = V - 0.5f;
			const auto Normal = FVec3{ -A, -B, 1 }.Normalized();
			const auto Tangent = FVec3{ 1, 0, A }.Normalized();
			G.Positions.push_back({ A, B, 0.5f * (A*A + B*B) });
			G.Normals.push_back(Normal);
			G.Tangents.push_back({ Tangent.X, Tangent.Y, Tangent.Z, 1 });
			G.UV0.push_back({ float(X % 2), V });
			G.AuxSlots[0].Values.push_back({ U*V, V*V, U*U, 1 });
			G.AuxSlots[1].Values.push_back({ U, V, 0, 0 });
			G.AuxSlots[2].Values.push_back({ Normal.X, Normal.Y, Normal.Z, 1 });
			G.AuxSlots[3].Values.push_back({ float(Y % 3), 0, 0, 0 });
			if (!X || !Y) continue;
			const unsigned I = (Y - 1) * (N + 1) + X - 1;
			G.Indices.insert(G.Indices.end(), { I, I+1, I+N+1, I+N+1, I+1, I+N+2 });
		}
	return G;
}

void Continuity(Test::FCaseContext& Context)
{
	Test::PlayerProcess::FScopedTempDirectory Temp;
	MAHO_TEST_REQUIRE(Context, !Temp.Get().empty());
	FVirtualResourceCache Cache(Temp.Get());
	const auto G = FoldedChart();
	const GB::FSourceSection Section{ &G };
	const GB::FInput Input{ std::span(&Section, 1), { 16, 36, 1 } };
	FVirtualResourceId LeafId, HierarchyId;
	FVirtualResourceReader Leaves, Reader;
	std::vector<std::byte> Bytes;
	MAHO_TEST_REQUIRE(Context, GB::Identity(Input, LeafId) && GB::Build(Input, Bytes));
	MAHO_TEST_REQUIRE(Context, Cache.Publish(LeafId, Bytes) == EVirtualResourcePublication::Published
		&& Cache.OpenVerified(LeafId, Leaves) && GB::Verify(Input, Leaves));
	MAHO_TEST_REQUIRE(Context, GH::Identity(LeafId, HierarchyId) && GH::Build(Leaves, Bytes));
	MAHO_TEST_REQUIRE(Context, Cache.Publish(HierarchyId, Bytes) == EVirtualResourcePublication::Published
		&& Cache.OpenVerified(HierarchyId, Reader));
	GH::FHierarchy H;
	MAHO_TEST_REQUIRE(Context, GH::Verify(Leaves, Reader, H));
	MAHO_TEST_REQUIRE(Context, !H.Groups.empty() && H.Nodes.size() > H.Leaves.ClusterCount);
	GH::FCut Cut(H);
	for (std::size_t I = H.Groups.size(); ; --I)
	{
		// Rebuild equivalence classes from decoded positions, independent of
		// assigned vertex labels. Check each mixed cut as well as the two ends.
		std::map<std::tuple<float, float, float>, const GB::FVertex*> First;
		unsigned Positive{}, Negative{}, Matches{};
		for (std::size_t C = 0; C < H.Clusters.size(); ++C)
		{
			if (!Cut.ActiveMask()[C]) continue;
			const auto& Cluster = H.Clusters[C];
			for (const auto& T : Cluster.Triangles)
			{
				const auto A = Cluster.Vertices[T.Indices[0]].Uv0;
				const auto B = Cluster.Vertices[T.Indices[1]].Uv0;
				const auto D = Cluster.Vertices[T.Indices[2]].Uv0;
				const double Area = (double(B.X) - A.X) * (double(D.Y) - A.Y) - (double(B.Y) - A.Y) * (double(D.X) - A.X);
				MAHO_TEST_REQUIRE(Context, Area != 0);
				if (Area > 0) ++Positive;
				else ++Negative;
				for (auto J : T.Indices)
				{
					const auto& V = Cluster.Vertices[J];
					const auto P = V.Position;
					const auto [It, New] = First.try_emplace(std::tuple(P.X, P.Y, P.Z), &V);
					if (New || It->second == &V) continue;
					++Matches;
					const auto& W = *It->second;
					MAHO_TEST_REQUIRE(Context, V.PositionId == W.PositionId && V.SectionIndex == W.SectionIndex);
					MAHO_TEST_REQUIRE(Context, std::memcmp(&V.Uv0, &W.Uv0, sizeof(V.Uv0)) == 0);
					MAHO_TEST_REQUIRE(Context, std::memcmp(&V.Normal, &W.Normal, sizeof(V.Normal)) == 0);
					MAHO_TEST_REQUIRE(Context, std::memcmp(&V.Tangent, &W.Tangent, sizeof(V.Tangent)) == 0);
					MAHO_TEST_REQUIRE(Context, std::memcmp(&V.Aux, &W.Aux, sizeof(V.Aux)) == 0);
				}
			}
		}
		MAHO_TEST_CHECK(Context, Positive && Negative);
		if (!I)
		{
			MAHO_TEST_CHECK(Context, Matches && First.size() == G.Positions.size());
			break;
		}
		MAHO_TEST_REQUIRE(Context, Cut.TryRefine(I - 1, [](auto) { return true; }));
	}
}
} // namespace

MAHO_TEST_CASE("GeometryHierarchy.Continuity", Continuity)
