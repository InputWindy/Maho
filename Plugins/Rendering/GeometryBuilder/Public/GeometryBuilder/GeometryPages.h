/// Offline deployment of an authenticated hierarchy as a single GPAG
/// resource. See docs/ue_distill/GeometryPageLayout.md for the UE references.
#pragma once

#include <GeometryBuilder/GeometryPagesFormat.h>

namespace Maho::GeometryBuilder::Pages
{
namespace Packing
{
namespace Leaf = GeometryBuilder::Detail;
using Leaf::FBytes;
using BinaryData::AppendU32;

// Derive representable culling metrics from the exact decoded data. After
// rounding a child out, propagate the widened sphere before packing a parent.
inline bool Describe(const Hierarchy::FHierarchy& H, FDirectory& D)
{
	if (H.Clusters.empty() || H.Clusters.size() >= KNone || H.Nodes.size() != H.Clusters.size()
		|| !Index::ValidLayout(H.Leaves) || H.Leaves.ClusterCount > H.Clusters.size()
		|| H.Roots.empty() || H.Roots.size() > H.Leaves.ClusterCount
		|| H.Groups.size() > H.Clusters.size() - H.Leaves.ClusterCount) return false;
	D.Layout = H.Leaves;
	D.Layout.Pages.clear();
	D.PositionCount = H.Leaves.PositionCount;
	D.RootClusterCount = static_cast<U32>(H.Roots.size());
	D.Clusters.resize(H.Clusters.size());
	D.Groups.resize(H.Groups.size());
	for (U32 I = 0; I < H.Clusters.size(); ++I)
	{
		const auto& S = H.Clusters[I];
		const auto& N = H.Nodes[I];
		auto& C = D.Clusters[I];
		if (!ClusterCodec::Wire::Counts(S.Vertices.size(), S.Triangles.size(), H.Leaves.Settings)
			|| !ClusterCodec::Wire::Validate(S, H.Leaves, I < H.Leaves.ClusterCount)) return false;
		C.Level = N.Level;
		C.GeneratingGroup = N.GeneratingGroup;
		C.ConsumingGroup = N.ConsumingGroup;
		C.VertexCount = static_cast<U32>(S.Vertices.size());
		C.TriangleCount = static_cast<U32>(S.Triangles.size());
		C.Min = S.Bounds.Min;
		C.Max = S.Bounds.Max;
		C.MaxEdgeLength = Spatial::Upper(S.Bounds.MaxEdgeLength);
		C.Error = Spatial::Upper(N.Error);
		C.LodCenter = N.LodCenter;
		C.LodRadius = Spatial::Upper(N.LodRadius);
		if (!Leaf::Finite(C.LodCenter) || !Wire::MatchesBounds(C, S.Bounds)) return false;
		for (const auto& V : S.Vertices) D.PositionCount = (std::max)(D.PositionCount, V.PositionId + 1);
	}
	// Check complete set ownership before using any caller-provided index.
	std::vector<bool> Owned(H.Clusters.size());
	const auto Own = [&](U32 Id, U32 Group)
	{
		if (Id >= Owned.size() || Owned[Id] || D.Clusters[Id].ConsumingGroup != Group) return false;
		Owned[Id] = true;
		return true;
	};
	for (auto Root : H.Roots) if (!Own(Root, KNone)) return false;
	U32 Next = H.Leaves.ClusterCount;
	for (U32 I = 0; I < H.Groups.size(); ++I)
	{
		const auto& G = H.Groups[I];
		if (G.Parents.empty() || G.Parents.size() > G.Children.size()
			|| G.Children.size() > Hierarchy::Dag::KMaxChildren || G.Parents.size() > H.Nodes.size() - Next)
			return false;
		auto& Record = D.Groups[I];
		Record.FirstParent = Next;
		Record.ParentCount = static_cast<U32>(G.Parents.size());
		const auto& Ref = D.Clusters[Next];
		float Radius = Ref.LodRadius;
		for (auto Child : G.Children)
		{
			if (Child >= Next || !Own(Child, I)) return false;
			const auto& C = D.Clusters[Child];
			Radius = (std::max)(Radius, Spatial::Enclose(Ref.LodCenter, C.LodCenter, C.LodRadius));
		}
		for (auto P : G.Parents)
		{
			if (P != Next++ || D.Clusters[P].GeneratingGroup != I
				|| H.Nodes[P].LodRadius != H.Nodes[Record.FirstParent].LodRadius) return false;
			D.Clusters[P].LodRadius = Radius;
		}
	}
	return Next == H.Nodes.size() && std::find(Owned.begin(), Owned.end(), false) == Owned.end();
}

// UE 5.6 NaniteEncode.cpp:2042-2113. Alternate the Morton order by parent
// creation pass. A singleton or coincident set has the well-defined code 0.
inline bool OrderGroups(const FDirectory& D, std::vector<U32>& Order)
{
	if (D.Groups.empty()) return true;
	const auto Parent = [&](U32 Id) -> const FClusterInfo& { return D.Clusters[D.Groups[Id].FirstParent]; };
	auto Lo = Parent(0).LodCenter, Hi = Lo;
	for (U32 Id = 0; Id < D.Groups.size(); ++Id) Leaf::Include(Lo, Hi, Parent(Id).LodCenter);
	const auto Extent = Leaf::Wide(Hi) - Leaf::Wide(Lo);
	const double Width = (std::max)({ Extent.X, Extent.Y, Extent.Z });
	const auto Axis = [Width](double Value) { return Width ? static_cast<U32>(Value / Width * 1023. + 0.5) : 0u; };
	std::vector<U32> Codes(D.Groups.size());
	for (U32 Id = 0; Id < D.Groups.size(); ++Id)
	{
		const auto Delta = Leaf::Wide(Parent(Id).LodCenter) - Leaf::Wide(Lo);
		if (!BinaryData::EncodeMorton3D(Axis(Delta.X), Axis(Delta.Y), Axis(Delta.Z), Codes[Id])) return false;
		if (Parent(Id).Level % 2) Codes[Id] = ~Codes[Id];
		Order.push_back(Id);
	}
	std::sort(Order.begin(), Order.end(), [&](U32 A, U32 B)
	{
		if (Parent(A).Level != Parent(B).Level) return Parent(A).Level > Parent(B).Level;
		return std::tie(Codes[A], A) < std::tie(Codes[B], B);
	});
	return true;
}

// Charge the exact slot table and aligned codec length before committing
// each cluster. A root has no upper limit on the number of required pages.
inline bool Pack(const Hierarchy::FHierarchy& H, FDirectory& D, std::vector<FBytes>& Encoded)
{
	U32 Bytes = Index::KHeader, Page = 0, Slot = 0;
	Encoded.resize(D.Clusters.size());
	const auto Add = [&](std::vector<U32> Children, U32 Group)
	{
		const auto Key = [&](U32 Id)
		{
			const auto Center = Leaf::Wide(H.Clusters[Id].Bounds.Center);
			return std::pair(Center.X + Center.Y + Center.Z, Id);
		};
		std::sort(Children.begin(), Children.end(), [&](U32 A, U32 B) { return Key(A) < Key(B); });
		for (U32 Id : Children)
		{
			auto& C = D.Clusters[Id];
			if (!ClusterCodec::Encode(H.Clusters[Id], Encoded[Id]) || Encoded[Id].size() > KPageBytes) return false;
			C.Bytes = static_cast<U32>(Encoded[Id].size());
			if (!Index::Fits(Bytes, Slot, C.Bytes))
			{
				++Page;
				Bytes = Index::KHeader;
				Slot = 0;
				if (!Index::Fits(Bytes, Slot, C.Bytes)) return false;
			}
			if (!Slot || D.Parts.back().Group != Group) D.Parts.push_back({ Group, Page, Slot });
			++D.Parts.back().ClusterCount;
			C.Page = Page;
			C.Slot = Slot++;
			Bytes += Index::KEntry + C.Bytes;
		}
		return true;
	};
	std::vector<U32> Order;
	if (!Add(H.Roots, KNone) || !OrderGroups(D, Order)) return false;
	D.RootPageCount = Page + 1;
	for (auto Id : Order)
	{
		auto& G = D.Groups[Id];
		G.FirstPart = static_cast<U32>(D.Parts.size());
		if (!Add(H.Groups[Id].Children, Id)) return false;
		G.PartCount = static_cast<U32>(D.Parts.size()) - G.FirstPart;
	}
	D.Pages.resize(Page + 1);
	return Index::Link(D) && Spatial::BuildTree(D);
}

inline bool Write(const FDirectory& D, std::vector<FBytes>& Encoded, FBytes& Out)
{
	FVirtualResourceBuild Resource;
	if (!Identity(D.DagId, Resource.Identity)) return false;
	const auto Metadata = Wire::Metadata(D);
	Resource.Metadata = Metadata;
	std::vector<FBytes> Payloads(D.Pages.size());
	for (U32 I = 0; I < D.Pages.size(); ++I)
	{
		const auto& Page = D.Pages[I];
		auto& Bytes = Payloads[I];
		Bytes.reserve(Page.GpuBytes);
		const auto Count = static_cast<U32>(Page.Clusters.size());
		for (auto V : { Wire::KMagic, I, Count, Page.GpuBytes }) AppendU32(Bytes, V);
		U32 Offset = Index::KHeader + Index::KEntry * Count;
		for (U32 Id : Page.Clusters)
		{
			const auto Size = D.Clusters[Id].Bytes;
			for (auto V : { Id, Offset, Size, 0u }) AppendU32(Bytes, V);
			Offset += Size;
		}
		for (U32 Id : Page.Clusters)
		{
			auto& Body = Encoded[Id];
			Bytes.insert(Bytes.end(), Body.begin(), Body.end());
			FBytes{}.swap(Body);
		}
		if (Bytes.size() != Page.GpuBytes) return false;
		FVirtualPageInput Input{ I + 1, I + 1, Page.GpuBytes, Bytes, {} };
		for (U32 Dep : Page.Dependencies) Input.Dependencies.push_back(Dep + 1);
		Resource.Pages.push_back(std::move(Input));
	}
	return BuildVirtualResource(Resource, Out);
}
} // namespace Packing

/// The input is the result of Hierarchy::Verify. No re-simplification or
/// original project data required. Failure leaves the previous output intact.
[[nodiscard]] inline bool Build(const Hierarchy::FHierarchy& H, const FVirtualResourceId& DagId,
	std::vector<std::byte>& Out)
{
	FDirectory D;
	D.DagId = DagId;
	FVirtualResourceId Id;
	std::vector<Wire::FBytes> Encoded;
	return Identity(DagId, Id) && Packing::Describe(H, D) && Packing::Pack(H, D, Encoded)
		&& Packing::Write(D, Encoded, Out);
}

/// Check the opened revision against its authenticated offline input. The
/// reader was opened by the caller using Identity(DagId). Only one page of
/// decoded geometry is retained while comparing all leaf and parent fields.
[[nodiscard]] inline bool Verify(const Hierarchy::FHierarchy& H, const FVirtualResourceReader& Reader, FDirectory& Out)
{
	FDirectory D, Expected;
	const auto* Dir = Reader.GetDirectory();
	if (!Dir || !DecodeDirectory(*Dir, D) || !Packing::Describe(H, Expected)
		|| Expected.PositionCount != D.PositionCount || Expected.Clusters.size() != D.Clusters.size()
		|| Expected.Groups.size() != D.Groups.size() || Expected.RootClusterCount != D.RootClusterCount
		|| GeometryBuilder::Detail::Metadata(D.Layout) != GeometryBuilder::Detail::Metadata(Expected.Layout))
		return false;
	for (U32 I = 0; I < D.Clusters.size(); ++I)
	{
		const auto& C = D.Clusters[I];
		const auto& Ref = Expected.Clusters[I];
		if (C.Level != Ref.Level || C.GeneratingGroup != Ref.GeneratingGroup || C.ConsumingGroup != Ref.ConsumingGroup
			|| !Spatial::Equal(C.LodCenter, Ref.LodCenter) || C.LodRadius != Ref.LodRadius || C.Error != Ref.Error)
			return false;
	}
	Wire::FBytes Bytes;
	std::vector<FCluster> Page;
	for (U32 I = 0; I < D.Pages.size(); ++I)
	{
		if (!Reader.ReadPage(I + 1, Bytes) || !DecodePage(D, I, Bytes, Page)) return false;
		for (U32 J = 0; J < Page.size(); ++J)
			if (!ClusterCodec::Matches(H.Clusters[D.Pages[I].Clusters[J]], Page[J])) return false;
	}
	Out = std::move(D);
	return true;
}
} // namespace Maho::GeometryBuilder::Pages
