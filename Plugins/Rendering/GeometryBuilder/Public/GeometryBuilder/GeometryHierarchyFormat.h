/// GHIE v1, a separate derived resource keyed by the GCLF identity. Integers
/// and IEEE fields are little-endian. One logical page per replacement with
/// independent authentication. These pages do not constrain GPU placement.
#pragma once

#include <GeometryBuilder/GeometryHierarchyValidation.h>

#include <algorithm>
#include <vector>

namespace Maho::GeometryBuilder::Hierarchy
{
[[nodiscard]] inline bool Identity(const FVirtualResourceId& Leaves, const FBuildOptions& Options,
	FVirtualResourceId& Out)
{
	if (!Leaves.IsValid() || Leaves.ProducerType != GeometryBuilder::KProducerType
		|| Leaves.ProducerVersion != GeometryBuilder::KVersion) return false;
	FContentHasher Settings;
	Settings.AppendU32(Leaves.ProducerType);
	Settings.AppendU32(Leaves.ProducerVersion);
	Settings.AppendU32(Dag::KMaxChildren);
	// The disabled path keeps the pre-existing byte stream exactly. The
	// enabled path appends an explicit marker so GHIE identities and cache
	// keys can never alias each other.
	if (Options.bPreserveArea) Settings.AppendU32(1u);
	// The external lock set is part of the graph contract: two otherwise
	// identical leaf sets with different tile-border lock lists must never
	// share an identity. Default options stay byte-identical to the historic
	// stream because nothing is appended for an empty list.
	if (!Options.ExternalLockedPositions.empty())
	{
		std::vector<std::uint32_t> Sorted = Options.ExternalLockedPositions;
		std::sort(Sorted.begin(), Sorted.end());
		Sorted.erase(std::unique(Sorted.begin(), Sorted.end()), Sorted.end());
		Settings.AppendU32(KExternalLockIdentityTag);
		Settings.AppendU32(static_cast<std::uint32_t>(Sorted.size()));
		for (const std::uint32_t Position : Sorted) Settings.AppendU32(Position);
	}
	FVirtualResourceId Id{ KProducerType, KVersion, {} };
	if (!BinaryData::BuildDerivedKey({ "Maho.Geometry.Hierarchy", KVersion,
		"SharedEdgeGrowth.AttributeQEM.ConvexWitness.v6", "LE.IEEE754.f32.f64",
		Leaves.BuildKey, Settings.Finalize256(), {} }, Id.BuildKey)) return false;
	Out = Id;
	return true;
}

[[nodiscard]] inline bool Identity(const FVirtualResourceId& Leaves, FVirtualResourceId& Out)
{
	return Identity(Leaves, FBuildOptions{}, Out);
}

namespace Dag
{
using BinaryData::AppendU32;
using BinaryData::AppendU64;
using BinaryData::FByteReader;

inline void WriteStats(FBytes& Bytes, const FRejectionStats& S)
{
	for (auto V : { S.Collapses, S.Locked, S.Topology, S.Material, S.Attribute, S.Fold, S.Numerical })
		AppendU64(Bytes, V);
}

inline bool ReadStats(FByteReader& R, FRejectionStats& S)
{
	for (auto* V : { &S.Collapses, &S.Locked, &S.Topology, &S.Material, &S.Attribute, &S.Fold, &S.Numerical })
		if (!R.ReadU64(*V)) return false;
	return true;
}

inline bool Encode(const FHierarchy& H, const FVirtualResourceId& Source, const FBuildOptions& Options,
	FBytes& Out)
{
	FVirtualResourceBuild Resource;
	if (!Identity(Source, Options, Resource.Identity)) return false;
	FBytes Metadata;
	AppendU32(Metadata, Source.ProducerType);
	AppendU32(Metadata, Source.ProducerVersion);
	for (auto W : Source.BuildKey.Words) AppendU64(Metadata, W);
	AppendU32(Metadata, H.Leaves.ClusterCount);
	AppendU32(Metadata, static_cast<U32>(H.Clusters.size()));
	AppendU32(Metadata, static_cast<U32>(H.Groups.size()));
	AppendU32(Metadata, static_cast<U32>(H.Roots.size()));
	AppendU32(Metadata, H.StalledGroups);
	WriteStats(Metadata, H.StalledStats);
	for (auto I : H.Roots) AppendU32(Metadata, I);
	Resource.Metadata = Metadata;

	// MVRS requires non-empty payloads. A leaf-only hierarchy is identified
	// unambiguously by a zero group count and its single four-byte terminator.
	std::vector<FBytes> Payloads((std::max)(H.Groups.size(), std::size_t{1}));
	if (H.Groups.empty()) AppendU32(Payloads.front(), 0);
	for (U32 I = 0; I < H.Groups.size(); ++I)
	{
		const auto& G = H.Groups[I];
		const auto& N = H.Nodes[G.Parents.front()];
		auto& B = Payloads[I];
		AppendU32(B, N.Level);
		AppendU32(B, static_cast<U32>(G.Children.size()));
		AppendU32(B, static_cast<U32>(G.Parents.size()));
		AppendU32(B, static_cast<U32>(G.Witnesses.size()));
		AppendU32(B, G.TargetTriangles);
		AppendU32(B, G.LockedPositions);
		WriteStats(B, G.Stats);
		Leaf::WriteVector(B, N.LodCenter);
		for (double Metric : { N.LodRadius, N.Error, G.LocalError })
			AppendU64(B, std::bit_cast<std::uint64_t>(Metric));
		for (auto Id : G.Children) AppendU32(B, Id);
		for (auto Id : G.Parents) AppendU32(B, Id);
		for (const auto& W : G.Witnesses)
		{
			AppendU32(B, W.Triangle);
			for (auto C : W.Corners) AppendU32(B, C);
			BinaryData::AppendByte(B, W.Deleted ? 1u : 0u);
		}
		for (auto P : G.Parents) Leaf::WriteCluster(H.Leaves, H.Clusters[P], B);
	}
	for (std::size_t I = 0; I < Payloads.size(); ++I)
		Resource.Pages.push_back({ I + 1, I + 1, Payloads[I].size(), Payloads[I], {} });
	return BuildVirtualResource(Resource, Out);
}

inline bool Encode(const FHierarchy& H, const FVirtualResourceId& Source, FBytes& Out)
{
	return Encode(H, Source, FBuildOptions{}, Out);
}

inline bool Encode(const FHierarchy& H, const FVirtualResourceId& Source, FBytes& Out,
	const FBuildOptions& Options)
{
	return Encode(H, Source, Options, Out);
}

inline bool ReadGroup(FByteReader& R, const FDirectory& Layout, FHierarchy& H, U32 ClusterCount)
{
	const U32 Index = static_cast<U32>(H.Groups.size());
	auto& Group = H.Groups.emplace_back();
	FNode Parent;
	Parent.GeneratingGroup = Index;
	U32 Children{}, Parents{}, Witnesses{};
	if (!R.ReadU32(Parent.Level) || Parent.Level == 0 || Parent.Level > Index + 1
		|| !R.ReadU32(Children) || !Children || Children > KMaxChildren
		|| !R.ReadU32(Parents) || !Parents || Parents > Children
		|| (Children >= 2 && Parents >= Children) || H.Nodes.size() + Parents > ClusterCount
		|| !R.ReadU32(Witnesses) || Witnesses > Children * Layout.Settings.MaxTriangles || Witnesses <= Parents
		|| !R.ReadU32(Group.TargetTriangles) || !Group.TargetTriangles || Group.TargetTriangles >= Witnesses
		|| !R.ReadU32(Group.LockedPositions) || Group.LockedPositions > Witnesses * 3
		|| !ReadStats(R, Group.Stats) || !Leaf::ReadVector(R, Parent.LodCenter)) return false;
	for (auto* Metric : { &Parent.LodRadius, &Parent.Error, &Group.LocalError })
	{
		std::uint64_t Word{};
		if (!R.ReadU64(Word)) return false;
		*Metric = std::bit_cast<double>(Word);
		if (!std::isfinite(*Metric) || *Metric < 0) return false;
	}

	Group.Children.resize(Children);
	U32 Count = 0;
	for (auto& C : Group.Children)
	{
		if (!R.ReadU32(C) || C >= H.Nodes.size() || H.Nodes[C].ConsumingGroup != KNone
			|| H.Nodes[C].Level >= Parent.Level) return false;
		H.Nodes[C].ConsumingGroup = Index;
		Count += static_cast<U32>(H.Clusters[C].Triangles.size());
	}
	if (Count != Witnesses) return false;
	// UE 5.6 ClusterDAG.cpp:290,798-801,906-926: the parent budget and the
	// target triangle budget derive from the consumed triangle count. A
	// tightening retry may only lower the stored target; it can never exceed
	// the canonical budget or half the consumed faces.
	const auto MaxTriangles = Layout.Settings.MaxTriangles;
	const auto Margin = MaxTriangles > 2 ? MaxTriangles - 2 : (std::max)(1u, MaxTriangles);
	U32 Budget = static_cast<U32>((static_cast<std::uint64_t>(Count) + 2ull * MaxTriangles - 1)
		/ (2ull * MaxTriangles));
	Budget = (std::min)(Budget, Children);
	if (Children >= 2) Budget = (std::min)(Budget, Children - 1);
	Budget = (std::max)(Budget, 1u);
	const U32 MaxTarget = (std::max)(1u, (std::min)(Count / 2, Budget * Margin));
	if (Group.TargetTriangles > MaxTarget) return false;
	Group.Parents.resize(Parents);
	U32 Id = static_cast<U32>(H.Nodes.size());
	for (auto& P : Group.Parents) if (!R.ReadU32(P) || P != Id++) return false;
	Group.Witnesses.resize(Witnesses);
	for (auto& W : Group.Witnesses)
	{
		if (!R.ReadU32(W.Triangle)) return false;
		for (auto& K : W.Corners) if (!R.ReadU32(K) || K > 2) return false;
		std::uint8_t Flags{};
		if (!R.ReadByte(Flags) || Flags > 1) return false;
		W.Deleted = Flags != 0;
	}
	for (U32 I = 0; I < Parents; ++I)
	{
		auto& Cluster = H.Clusters.emplace_back();
		if (!Leaf::ReadCluster(R, Layout, Cluster)) return false;
		for (U32 J = 0; J < Cluster.Triangles.size(); ++J)
			if (Cluster.Triangles[J].SourceTriangle != J) return false;
		for (U32 J = 0; J < Cluster.Vertices.size(); ++J)
			if (Cluster.Vertices[J].SourceVertex != J) return false;
		H.Nodes.push_back(Parent);
	}
	return R.Remaining() == 0;
}

inline bool Decode(const FVirtualResourceReader& Leaves, const FVirtualResourceReader& Reader,
	const FBuildOptions& Options, FHierarchy& H)
{
	const auto* Source = Leaves.GetDirectory();
	const auto* D = Reader.GetDirectory();
	FVirtualResourceId Expected;
	if (!Source || !D || !Identity(Source->Identity, Options, Expected) || D->Identity != Expected)
		return false;
	FByteReader R(D->Metadata);
	FVirtualResourceId Id;
	if (!R.ReadU32(Id.ProducerType) || !R.ReadU32(Id.ProducerVersion)) return false;
	for (auto& W : Id.BuildKey.Words) if (!R.ReadU64(W)) return false;
	U32 Fine{}, Count{}, Groups{}, Roots{};
	if (Id != Source->Identity || !R.ReadU32(Fine) || !Fine || !R.ReadU32(Count) || Count < Fine
		|| !R.ReadU32(Groups) || D->Pages.size() != (std::max)(1u, Groups) || Groups > Count - Fine
		|| Count - Fine > Groups * std::uint64_t{KMaxChildren} || !R.ReadU32(Roots) || !Roots || Roots > Fine
		|| !R.ReadU32(H.StalledGroups) || !ReadStats(R, H.StalledStats)
		|| R.Remaining() != 4ull * Roots || !LoadLeaves(Leaves, H) || H.Leaves.ClusterCount != Fine) return false;
	H.Roots.resize(Roots);
	for (auto& I : H.Roots) if (!R.ReadU32(I) || I >= Count) return false;
	// Reuse the fully checked cluster codec with *local* parent identity
	// limits. Canonical position classes are verified during cut replay.
	FDirectory Layout = H.Leaves;
	Layout.PositionCount = KNone;
	for (auto& S : Layout.Sections)
	{
		S.VertexCount = Layout.Settings.MaxVertices;
		S.TriangleCount = Layout.Settings.MaxTriangles;
	}
	FBytes Payload;
	for (std::size_t I = 0; I < D->Pages.size(); ++I)
	{
		const auto& P = D->Pages[I];
		if (P.Id != I + 1 || !P.Dependencies.empty() || P.LogicalBytes != P.GpuBytes
			|| !Reader.ReadPage(P.Id, Payload)) return false;
		FByteReader Page(Payload);
		if (Groups == 0)
		{
			U32 End{};
			if (!Page.ReadU32(End) || End || Page.Remaining()) return false;
		}
		else if (!ReadGroup(Page, Layout, H, Count)) return false;
	}
	return H.Nodes.size() == Count && Audit(H, Options);
}

inline bool Decode(const FVirtualResourceReader& Leaves, const FVirtualResourceReader& Reader, FHierarchy& H)
{
	return Decode(Leaves, Reader, FBuildOptions{}, H);
}

inline bool Decode(const FVirtualResourceReader& Leaves, const FVirtualResourceReader& Reader,
	FHierarchy& H, const FBuildOptions& Options)
{
	return Decode(Leaves, Reader, Options, H);
}
} // namespace Dag

/// Decode and verify without the original project, device or simplifier.
/// On failure no partial graph or geometry is published to the caller.
[[nodiscard]] inline bool Verify(const FVirtualResourceReader& Leaves,
	const FVirtualResourceReader& Reader, const FBuildOptions& Options, FHierarchy& Out)
{
	FHierarchy H;
	if (!Dag::Decode(Leaves, Reader, Options, H)) return false;
	Out = std::move(H);
	return true;
}

[[nodiscard]] inline bool Verify(const FVirtualResourceReader& Leaves,
	const FVirtualResourceReader& Reader, FHierarchy& Out)
{
	return Verify(Leaves, Reader, FBuildOptions{}, Out);
}

[[nodiscard]] inline bool Verify(const FVirtualResourceReader& Leaves,
	const FVirtualResourceReader& Reader, FHierarchy& Out, const FBuildOptions& Options)
{
	return Verify(Leaves, Reader, Options, Out);
}

} // namespace Maho::GeometryBuilder::Hierarchy
