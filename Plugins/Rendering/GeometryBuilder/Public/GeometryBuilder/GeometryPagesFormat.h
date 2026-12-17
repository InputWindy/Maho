/// GPAG v1. Directory-only access and independent authenticated GPU pages.
/// The directory and page streams are little-endian. All offsets on a page
/// are relative to its first byte. Cluster-local offsets restart at each GLC1.
#pragma once

#include <GeometryBuilder/GeometryPagesIndex.h>

namespace Maho::GeometryBuilder::Pages
{
[[nodiscard]] inline bool Identity(const FVirtualResourceId& DagId, FVirtualResourceId& Out)
{
	if (!DagId.IsValid() || DagId.ProducerType != Hierarchy::KProducerType
		|| DagId.ProducerVersion != Hierarchy::KVersion) return false;
	FContentHasher Settings;
	for (auto V : { DagId.ProducerType, DagId.ProducerVersion, KPageBytes, KMaxClusters, ClusterCodec::Wire::KTag })
		Settings.AppendU32(V);
	FVirtualResourceId Id{ KProducerType, KVersion, {} };
	if (!BinaryData::BuildDerivedKey({ "Maho.Geometry.Pages", KVersion,
		"ExactColumns.GroupParts.CommonPrerequisites.LevelSAH4.v2", "LE.u32.f32.SSBO",
		DagId.BuildKey, Settings.Finalize256(), {} }, Id.BuildKey)) return false;
	Out = Id;
	return true;
}

namespace Wire
{
namespace Leaf = GeometryBuilder::Detail;
using Leaf::FBytes;
using BinaryData::AppendU32;
using BinaryData::AppendU64;
using BinaryData::AppendF32;
using BinaryData::FByteReader;
inline constexpr U32 KMagic = 0x31475047; // GPG1

// Header 112, section 80 (GCLF + zero), cluster 80, group 16, part 16,
// node 4*64. The ordering is also the GPU uint-buffer ABI. No host padding.
inline FBytes Metadata(const FDirectory& D)
{
	const auto& L = D.Layout;
	FBytes Out;
	AppendU32(Out, D.DagId.ProducerType);
	AppendU32(Out, D.DagId.ProducerVersion);
	for (auto Word : D.DagId.BuildKey.Words) AppendU64(Out, Word);
	for (auto V : { L.Settings.MaxTriangles, L.Settings.MaxVertices, L.Settings.MaxMaterials, L.TriangleCount,
		L.VertexCount, L.PositionCount, L.ClusterCount, static_cast<U32>(L.Sections.size()), D.PositionCount,
		D.RootPageCount, D.RootClusterCount, static_cast<U32>(D.Clusters.size()), static_cast<U32>(D.Groups.size()),
		static_cast<U32>(D.Parts.size()), static_cast<U32>(D.Nodes.size()), static_cast<U32>(D.Pages.size()),
		KPageBytes, KMaxClusters }) AppendU32(Out, V);
	for (const auto& S : L.Sections)
	{
		Leaf::WriteSection(S, Out);
		AppendU32(Out, 0);
	}
	for (const auto& C : D.Clusters)
	{
		for (auto V : { C.Page, C.Slot, C.Level, C.GeneratingGroup, C.ConsumingGroup,
			C.VertexCount, C.TriangleCount, C.Bytes }) AppendU32(Out, V);
		Leaf::WriteVector(Out, C.Min);
		AppendF32(Out, C.MaxEdgeLength);
		Leaf::WriteVector(Out, C.Max);
		AppendF32(Out, C.Error);
		Leaf::WriteVector(Out, C.LodCenter);
		AppendF32(Out, C.LodRadius);
	}
	for (const auto& G : D.Groups)
		for (auto V : { G.FirstParent, G.ParentCount, G.FirstPart, G.PartCount }) AppendU32(Out, V);
	for (const auto& P : D.Parts)
		for (auto V : { P.Group, P.Page, P.FirstCluster | (P.ClusterCount << 16), P.TreeSlot }) AppendU32(Out, V);
	for (const auto& Node : D.Nodes)
		for (const auto& S : Node)
		{
			Leaf::WriteVector(Out, S.Min);
			AppendF32(Out, S.MinError);
			Leaf::WriteVector(Out, S.Max);
			AppendF32(Out, S.MaxError);
			Leaf::WriteVector(Out, S.LodCenter);
			AppendF32(Out, S.LodRadius);
			for (auto V : { S.Part, S.Node, S.FirstRequest, S.RequestCount }) AppendU32(Out, V);
		}
	return Out;
}

inline bool ReadMetadata(const FVirtualResourceDirectory& Source, FDirectory& D)
{
	FByteReader R(Source.Metadata);
	auto& L = D.Layout;
	FVirtualResourceId Id;
	if (!R.ReadU32(D.DagId.ProducerType) || !R.ReadU32(D.DagId.ProducerVersion)) return false;
	for (auto& Word : D.DagId.BuildKey.Words) if (!R.ReadU64(Word)) return false;
	if (!Identity(D.DagId, Id) || Id != Source.Identity) return false;
	U32 Sections{}, Clusters{}, Groups{}, Parts{}, Nodes{}, Count{}, Budget{}, Limit{};
	for (auto* V : { &L.Settings.MaxTriangles, &L.Settings.MaxVertices, &L.Settings.MaxMaterials, &L.TriangleCount,
		&L.VertexCount, &L.PositionCount, &L.ClusterCount, &Sections, &D.PositionCount, &D.RootPageCount,
		&D.RootClusterCount, &Clusters, &Groups, &Parts, &Nodes, &Count, &Budget, &Limit })
		if (!R.ReadU32(*V)) return false;
	if (Budget != KPageBytes || Limit != KMaxClusters || !Count || Count != Source.Pages.size()
		|| Parts < Count || Parts > Clusters || Groups > Parts || !Nodes || Nodes > Parts
		|| R.Remaining() != 80ull * Sections + 80ull * Clusters + 16ull * Groups + 16ull * Parts + 256ull * Nodes)
		return false;
	L.Sections.resize(Sections);
	for (auto& S : L.Sections)
	{
		U32 Reserved{};
		if (!Leaf::ReadSection(R, S) || !R.ReadU32(Reserved) || Reserved) return false;
	}
	D.Clusters.resize(Clusters);
	for (auto& C : D.Clusters)
	{
		for (auto* V : { &C.Page, &C.Slot, &C.Level, &C.GeneratingGroup, &C.ConsumingGroup,
			&C.VertexCount, &C.TriangleCount, &C.Bytes }) if (!R.ReadU32(*V)) return false;
		if (!Leaf::ReadVector(R, C.Min) || !R.ReadF32(C.MaxEdgeLength)
			|| !Leaf::ReadVector(R, C.Max) || !R.ReadF32(C.Error)
			|| !Leaf::ReadVector(R, C.LodCenter) || !R.ReadF32(C.LodRadius)) return false;
	}
	D.Groups.resize(Groups);
	for (auto& G : D.Groups)
		for (auto* V : { &G.FirstParent, &G.ParentCount, &G.FirstPart, &G.PartCount }) if (!R.ReadU32(*V)) return false;
	D.Parts.resize(Parts);
	for (auto& P : D.Parts)
	{
		U32 Range{};
		if (!R.ReadU32(P.Group) || !R.ReadU32(P.Page) || !R.ReadU32(Range) || !R.ReadU32(P.TreeSlot)) return false;
		P.FirstCluster = Range & 0xffffu;
		P.ClusterCount = Range >> 16;
	}
	D.Nodes.resize(Nodes);
	for (auto& Node : D.Nodes)
		for (auto& S : Node)
		{
			if (!Leaf::ReadVector(R, S.Min) || !R.ReadF32(S.MinError)
				|| !Leaf::ReadVector(R, S.Max) || !R.ReadF32(S.MaxError)
				|| !Leaf::ReadVector(R, S.LodCenter) || !R.ReadF32(S.LodRadius)) return false;
			for (auto* V : { &S.Part, &S.Node, &S.FirstRequest, &S.RequestCount }) if (!R.ReadU32(*V)) return false;
		}
	D.Pages.resize(Count);
	if (R.Remaining() || !Index::Link(D) || !Spatial::CheckTree(D)) return false;
	for (U32 I = 0; I < Count; ++I)
	{
		auto& P = D.Pages[I];
		const auto& Entry = Source.Pages[I];
		if (Entry.Id != I + 1 || Entry.LogicalBytes != P.GpuBytes || Entry.GpuBytes != P.GpuBytes
			|| !Entry.LogicalHash.IsValid() || Entry.Dependencies.size() != P.Dependencies.size()) return false;
		for (std::size_t J = 0; J < P.Dependencies.size(); ++J)
			if (Entry.Dependencies[J] != P.Dependencies[J] + 1) return false;
		P.LogicalHash = Entry.LogicalHash;
	}
	return true;
}

inline bool MatchesBounds(const FClusterInfo& C, const FBounds& B)
{
	using Spatial::Equal;
	if (!Equal(C.Min, B.Min) || !Equal(C.Max, B.Max) || C.MaxEdgeLength != Spatial::Upper(B.MaxEdgeLength))
		return false;
	if (!C.Level) return Equal(C.LodCenter, B.Center) && C.LodRadius == Spatial::Upper(B.Radius);
	return Hierarchy::Dag::Up(Hierarchy::Dag::Distance(C.LodCenter, B.Center) + B.Radius) <= C.LodRadius;
}
} // namespace Wire

/// Source must be an opened MVRS directory. Checks all metadata but performs
/// no page I/O and does not require a leaf or hierarchy resource to be present.
[[nodiscard]] inline bool DecodeDirectory(const FVirtualResourceDirectory& Source, FDirectory& Out)
{
	FDirectory D;
	if (!Wire::ReadMetadata(Source, D)) return false;
	Out = std::move(D);
	return true;
}

/// Diagnostic decoder. PageIndex is a zero-based resource-local index. Normal
/// uploads use the authenticated payload directly. Incidence is offline only.
[[nodiscard]] inline bool DecodePage(const FDirectory& D, U32 PageIndex,
	std::span<const std::byte> Bytes, std::vector<FCluster>& Out)
{
	if (PageIndex >= D.Pages.size()) return false;
	const auto& P = D.Pages[PageIndex];
	if (P.Clusters.empty() || P.Clusters.size() > KMaxClusters || P.GpuBytes > KPageBytes
		|| Bytes.size() != P.GpuBytes || ComputeSha256(Bytes) != P.LogicalHash) return false;
	BinaryData::FByteReader R(Bytes);
	const auto Expect = [&](U32 Expected)
	{
		U32 Value{};
		return R.ReadU32(Value) && Value == Expected;
	};
	const auto Count = static_cast<U32>(P.Clusters.size());
	if (!Expect(Wire::KMagic) || !Expect(PageIndex) || !Expect(Count) || !Expect(P.GpuBytes)) return false;
	U32 Offset = Index::KHeader + Index::KEntry * Count;
	std::vector<FCluster> Decoded(Count);
	for (U32 I = 0; I < Count; ++I)
	{
		const auto Id = P.Clusters[I];
		if (Id >= D.Clusters.size()) return false;
		const auto& C = D.Clusters[Id];
		auto& Geometry = Decoded[I];
		if (C.Page != PageIndex || C.Slot != I || !Expect(Id) || !Expect(Offset) || !Expect(C.Bytes) || !Expect(0)
			|| Offset > Bytes.size() || C.Bytes > Bytes.size() - Offset
			|| !ClusterCodec::Decode(Bytes.subspan(Offset, C.Bytes), D.Layout, Id < D.Layout.ClusterCount, Geometry)
			|| Geometry.Vertices.size() != C.VertexCount || Geometry.Triangles.size() != C.TriangleCount) return false;
		for (const auto& V : Geometry.Vertices) if (V.PositionId >= D.PositionCount) return false;
		Geometry.Bounds = GeometryBuilder::Detail::Measure(Geometry);
		if (!Wire::MatchesBounds(C, Geometry.Bounds)) return false;
		Offset += C.Bytes;
	}
	if (Offset != Bytes.size()) return false;
	Out = std::move(Decoded);
	return true;
}
} // namespace Maho::GeometryBuilder::Pages
