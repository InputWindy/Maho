/// GPAG v1. The immutable resource contains logical indices only. Page index
/// zero is valid, MVRS page IDs are index+1. The pinned prefix can include fine
/// parts. All parent and child IDs refer to the original hierarchy numbering.
#pragma once

#include <GeometryBuilder/GeometryTypes.h>

namespace Maho::GeometryBuilder::Pages
{
using U32 = std::uint32_t;
inline constexpr U32 KProducerType = 0x47415047; // GPAG
inline constexpr U32 KVersion = 1;
inline constexpr U32 KPageBytes = 64 * 1024;
inline constexpr U32 KMaxClusters = 128;
inline constexpr U32 KNone = UINT32_MAX;

struct FClusterInfo
{
	U32 Page{}, Slot{}, Level{};
	U32 GeneratingGroup = KNone;
	U32 ConsumingGroup = KNone;
	U32 VertexCount{}, TriangleCount{}, Bytes{};
	FVec3 Min{};
	float MaxEdgeLength{};
	FVec3 Max{};
	float Error{};
	FVec3 LodCenter{};
	float LodRadius{};
};

/// Two complementary fixup spans. Parents map to coarse page/slot targets.
/// Parts map to traversal slots. Both spans change visibility together.
struct FGroup
{
	U32 FirstParent{}, ParentCount{}, FirstPart{}, PartCount{};
	// Derived from the parent span, retaining same-page targets. Never
	// union sibling parent lists into an unconditional page dependency.
	std::vector<U32> ParentPages{};
};

struct FPart
{
	U32 Group = KNone; // Roots are outside the reduction groups.
	U32 Page{}, FirstCluster{}, ClusterCount{}; // Range of slots on one page.
	U32 TreeSlot = KNone; // Flattened node*4 + lane, derived from the tree.
};

/// Exactly one of Part and Node is valid in an occupied lane. An uninstalled
/// part still has a valid part ID so it can generate a page request.
struct FTreeSlot
{
	FVec3 Min{};
	float MinError{};
	FVec3 Max{};
	float MaxError{};
	FVec3 LodCenter{};
	float LodRadius{};
	U32 Part = KNone;
	U32 Node = KNone;
	U32 FirstRequest{}, RequestCount{}; // Complete group excluding pinned pages.
};

struct FPage
{
	U32 GpuBytes{}; // Upload length. The physical allocation is KPageBytes.
	FContentHash256 LogicalHash{};
	std::vector<U32> Clusters;
	std::vector<U32> Dependencies; // Unique, strictly earlier pages.
	std::vector<U32> Parts;
};

struct FDirectory
{
	FVirtualResourceId DagId;
	GeometryBuilder::FDirectory Layout; // Leaf counts and sections, no GCLF pages.
	U32 PositionCount{}; // All passes.
	U32 RootPageCount{}, RootClusterCount{};
	std::vector<FClusterInfo> Clusters;
	std::vector<FGroup> Groups; // Increasing creation pass. Expand in reverse order.
	std::vector<FPart> Parts; // Roots first, then contiguous ranges by group.
	std::vector<std::array<FTreeSlot, 4>> Nodes; // Node 0 is always the root.
	std::vector<FPage> Pages;
};
/// Minimal logical page closure for a set of requested refinements. Follow
/// every parent cluster's consumer up to the roots. A co-packed group adds no
/// requests of its own. Ancestors are visited at most once even at a DAG join.
/// Dir is an already validated GPAG directory. Empty input requests roots only.
[[nodiscard]] inline bool RequestPages(const FDirectory& Dir, std::span<const U32> Groups,
	std::vector<U32>& Out)
{
	if (!Dir.RootPageCount || Dir.RootPageCount > Dir.Pages.size()) return false;
	std::vector<bool> Visited(Dir.Groups.size());
	std::vector<U32> Stack;
	const auto Enqueue = [&](U32 Id)
	{
		if (Id >= Visited.size()) return false;
		if (!Visited[Id])
		{
			Visited[Id] = true;
			Stack.push_back(Id);
		}
		return true;
	};
	for (auto Id : Groups) if (!Enqueue(Id)) return false;
	std::vector<U32> Pages;
	for (U32 I = 0; I < Dir.RootPageCount; ++I) Pages.push_back(I);
	while (!Stack.empty())
	{
		const auto Id = Stack.back();
		Stack.pop_back();
		const auto& G = Dir.Groups[Id];
		for (U32 I = 0; I < G.PartCount; ++I) Pages.push_back(Dir.Parts[G.FirstPart + I].Page);
		for (U32 I = 0; I < G.ParentCount; ++I)
		{
			const auto Coarser = Dir.Clusters[G.FirstParent + I].ConsumingGroup;
			if (Coarser != KNone && (Coarser <= Id || !Enqueue(Coarser))) return false;
		}
	}
	std::sort(Pages.begin(), Pages.end());
	Pages.erase(std::unique(Pages.begin(), Pages.end()), Pages.end());
	Out = std::move(Pages);
	return true;
}
} // namespace Maho::GeometryBuilder::Pages
