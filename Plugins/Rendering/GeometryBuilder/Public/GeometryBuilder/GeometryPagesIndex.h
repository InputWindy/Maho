/// Reconstruct page membership, check both directions of the reduction graph
/// and derive only the strictly earlier coarse page dependencies.
#pragma once

#include <GeometryBuilder/GeometryPagesTree.h>
#include <GeometryBuilder/GeometryClusterCodec.h>

namespace Maho::GeometryBuilder::Pages::Index
{
namespace Leaf = GeometryBuilder::Detail;
namespace Dag = Hierarchy::Dag;
namespace Codec = ClusterCodec::Wire;
using Spatial::Equal;

inline constexpr U32 KHeader = 16;
inline constexpr U32 KEntry = 16;
static_assert(KHeader + KEntry + Codec::KHeaderBytes + Codec::KMaxBits / 8 + 4 + 15 <= KPageBytes);

inline bool Fits(U32 Bytes, std::size_t Count, U32 Additional)
{
	return Count < KMaxClusters && Bytes <= KPageBytes - KEntry && Additional <= KPageBytes - KEntry - Bytes;
}

inline bool ValidLayout(const GeometryBuilder::FDirectory& L)
{
	if (!L.Settings.IsValid() || !L.TriangleCount || L.TriangleCount > KNone / 3
		|| !L.ClusterCount || L.ClusterCount > L.TriangleCount || !L.PositionCount
		|| L.PositionCount > L.VertexCount || L.Sections.empty() || L.Sections.size() > L.TriangleCount) return false;
	std::uint64_t Vertices = 0, Triangles = 0;
	for (const auto& S : L.Sections)
	{
		if (!Leaf::Valid(S)) return false;
		Vertices += S.VertexCount;
		Triangles += S.TriangleCount;
	}
	return Vertices == L.VertexCount && Triangles == L.TriangleCount;
}

inline bool Valid(const FClusterInfo& C, const FSettings& Settings)
{
	if (!Codec::Counts(C.VertexCount, C.TriangleCount, Settings)) return false;
	const auto MaxBits = (C.VertexCount * Codec::KVertexColumns + C.TriangleCount * Codec::KTriangleColumns) * 32;
	const auto Metric = [](float V) { return V >= 0 && std::isfinite(V); };
	return C.Bytes >= Codec::TotalBytes(0) && C.Bytes <= Codec::TotalBytes(MaxBits) && C.Bytes % 16 == 0
		&& Leaf::Finite(C.Min) && Leaf::Finite(C.Max) && Leaf::Finite(C.LodCenter)
		&& C.Min.X <= C.Max.X && C.Min.Y <= C.Max.Y && C.Min.Z <= C.Max.Z
		&& Metric(C.LodRadius) && Metric(C.Error) && Metric(C.MaxEdgeLength);
}

inline bool MapClusters(FDirectory& D)
{
	const auto& L = D.Layout;
	if (!ValidLayout(L) || D.PositionCount < L.PositionCount || !D.RootClusterCount
		|| D.RootClusterCount > L.ClusterCount || !D.RootPageCount || D.RootPageCount > D.Pages.size()
		|| D.Pages.size() > D.Clusters.size() || L.ClusterCount > D.Clusters.size()
		|| D.Clusters.size() >= KNone || D.Groups.size() > D.Clusters.size() - L.ClusterCount
		|| D.Parts.size() > D.Clusters.size() || D.Parts.size() < D.Pages.size()) return false;

	std::uint64_t LeafFaces = 0, ParentVertices = 0;
	std::vector<U32> Counts(D.Pages.size());
	for (U32 Id = 0; Id < D.Clusters.size(); ++Id)
	{
		const auto& C = D.Clusters[Id];
		if (!Valid(C, L.Settings) || C.Page >= Counts.size() || ++Counts[C.Page] > KMaxClusters) return false;
		if (Id < L.ClusterCount)
		{
			if (C.GeneratingGroup != KNone || C.Level || C.Error != 0) return false;
			LeafFaces += C.TriangleCount;
		}
		else ParentVertices += C.VertexCount;
	}
	if (LeafFaces != L.TriangleCount || D.PositionCount > L.PositionCount + ParentVertices) return false;
	for (U32 I = 0; I < Counts.size(); ++I)
	{
		if (!Counts[I]) return false;
		auto& Page = D.Pages[I];
		Page.Clusters.assign(Counts[I], KNone);
		Page.GpuBytes = KHeader;
	}
	for (U32 Id = 0; Id < D.Clusters.size(); ++Id)
	{
		const auto& C = D.Clusters[Id];
		auto& P = D.Pages[C.Page];
		if (C.Slot >= P.Clusters.size() || P.Clusters[C.Slot] != KNone) return false;
		P.Clusters[C.Slot] = Id;
		P.GpuBytes += KEntry + C.Bytes; // At most 128 independently bounded terms.
		if (P.GpuBytes > KPageBytes) return false;
	}
	// A page boundary is canonical only if the next whole cluster cannot fit.
	for (U32 I = 1; I < D.Pages.size(); ++I)
	{
		const auto& Prev = D.Pages[I - 1];
		if (Fits(Prev.GpuBytes, Prev.Clusters.size(), D.Clusters[D.Pages[I].Clusters.front()].Bytes)) return false;
	}
	return true;
}

// Parts must partition page slots in order. Each pinned page starts with
// roots. Only the final pinned page can also contain a streaming group.
inline bool MapParts(FDirectory& D)
{
	U32 Page = 0, Slot = 0, Roots = 0;
	for (U32 Id = 0; Id < D.Parts.size(); ++Id)
	{
		const auto& Part = D.Parts[Id];
		if (Part.Page != Page || Page >= D.Pages.size() || Part.FirstCluster != Slot || !Part.ClusterCount)
			return false;
		auto& P = D.Pages[Page];
		if (Part.ClusterCount > P.Clusters.size() - Slot) return false;
		if (Part.Group == KNone)
		{
			if (Id >= D.RootPageCount || Id != Page || Slot) return false;
			Roots += Part.ClusterCount;
		}
		else if (Id < D.RootPageCount || Part.Group >= D.Groups.size()) return false;
		P.Parts.push_back(Id);
		for (U32 J = 0; J < Part.ClusterCount; ++J)
			if (D.Clusters[P.Clusters[Slot++]].ConsumingGroup != Part.Group) return false;
		if (Slot == P.Clusters.size())
		{
			++Page;
			Slot = 0;
		}
	}
	return Roots == D.RootClusterCount && Page == D.Pages.size();
}

// UE 5.6 NaniteEncode.cpp:420-453,2529-2554,2587-2667. One group owns both
// target ranges. Member pages are a visibility condition, never inserted
// as mutual read dependencies. Each coarser target precedes every child.
inline bool Link(FDirectory& D)
{
	if (!MapClusters(D) || !MapParts(D)) return false;
	U32 Parent = D.Layout.ClusterCount, LastLevel = 0;
	std::size_t TotalParts = D.RootPageCount;
	for (U32 Id = 0; Id < D.Groups.size(); ++Id)
	{
		auto& G = D.Groups[Id];
		if (G.FirstParent != Parent || !G.ParentCount || G.ParentCount > Dag::KMaxChildren
			|| G.ParentCount > D.Clusters.size() - Parent || G.FirstPart >= D.Parts.size()
			|| !G.PartCount || G.PartCount > Dag::KMaxChildren || G.PartCount > D.Parts.size() - G.FirstPart)
			return false;
		const auto& Ref = D.Clusters[Parent];
		if (!Ref.Level || Ref.Level < LastLevel || Ref.Level > LastLevel + 1) return false;
		LastLevel = Ref.Level;
		U32 Coarse = 0, Fine = 0, Children = 0;
		for (U32 I = 0; I < G.ParentCount; ++I)
		{
			const auto& C = D.Clusters[Parent++];
			if (C.GeneratingGroup != Id || C.Level != Ref.Level || C.Error != Ref.Error
				|| C.LodRadius != Ref.LodRadius || !Equal(C.LodCenter, Ref.LodCenter)) return false;
			Coarse += C.TriangleCount;
			G.ParentPages.push_back(C.Page);
		}
		auto& Targets = G.ParentPages;
		std::sort(Targets.begin(), Targets.end());
		Targets.erase(std::unique(Targets.begin(), Targets.end()), Targets.end());
		const auto FirstPage = D.Parts[G.FirstPart].Page;
		for (U32 I = 0; I < G.PartCount; ++I)
		{
			const auto& Part = D.Parts[G.FirstPart + I];
			if (Part.Group != Id || Part.Page != FirstPage + I) return false;
			auto& Page = D.Pages[Part.Page];
			Children += Part.ClusterCount;
			if (Children > Dag::KMaxChildren) return false;
			for (U32 J = 0; J < Part.ClusterCount; ++J)
			{
				const auto& Child = D.Clusters[Page.Clusters[Part.FirstCluster + J]];
				if (Child.Level >= Ref.Level || Child.Error > Ref.Error
					|| Spatial::Enclose(Ref.LodCenter, Child.LodCenter, Child.LodRadius) > Ref.LodRadius)
					return false;
				Fine += Child.TriangleCount;
			}
			for (U32 J = 0; J < G.ParentCount; ++J)
			{
				const auto& C = D.Clusters[G.FirstParent + J];
				if (C.Page > FirstPage || (C.Page == FirstPage && C.Slot >= D.Parts[G.FirstPart].FirstCluster))
					return false;
			}
		}
		if (!Dag::FitsBudget(Fine, Coarse, Children, G.ParentCount)) return false;
		TotalParts += G.PartCount;
	}
	// Disjointness follows from the unique group label checked on every part.
	if (Parent != D.Clusters.size() || TotalParts != D.Parts.size()) return false;
	// Direct columns have no transcode references. A page is blocked only
	// by prerequisites shared by ALL its parts. Taking a union here would
	// force every refinement to stream unrelated co-packed branches.
	for (U32 I = 0; I < D.Pages.size(); ++I)
	{
		auto& Page = D.Pages[I];
		auto& Deps = Page.Dependencies;
		const auto First = D.Parts[Page.Parts.front()].Group;
		if (First == KNone) continue;
		Deps = D.Groups[First].ParentPages;
		std::erase(Deps, I);
		for (auto Part : Page.Parts)
		{
			if (Deps.empty()) break;
			const auto& Required = D.Groups[D.Parts[Part].Group].ParentPages;
			std::erase_if(Deps, [&](U32 P) { return !std::binary_search(Required.begin(), Required.end(), P); });
		}
	}
	return true;
}
} // namespace Maho::GeometryBuilder::Pages::Index
