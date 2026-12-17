/// Offline geometry leaf producer. No project headers, device or installed services required.
/// Supplied spans and geometry are borrowed only for the duration of a call.
#pragma once

#include <GeometryBuilder/GeometryFormat.h>
#include <BinaryData/DerivedKey.h>

namespace Maho::GeometryBuilder
{
struct FStatistics
{
	std::uint64_t MaxTriangles = 0;
	std::uint64_t MaxVertices = 0;
	std::uint64_t MaxMaterials = 0;
	std::uint64_t LocalVertices = 0;
	std::uint64_t DegenerateTriangles = 0;
	std::uint64_t IsolatedTriangles = 0; // Nondegenerate, no reversed neighbor on any edge.
	std::uint64_t BoundaryEdges = 0; // One incident triangle.
	std::uint64_t NonManifoldEdges = 0; // More than two incident triangles.
	std::uint64_t OrientationConflicts = 0; // Exactly two, same direction.
	std::uint64_t ExternalEdges = 0; // Directed edges with any reverse neighbor outside the cluster.
	std::uint64_t OppositePairs = 0; // Unordered pairs of reversed directed edges.
};

namespace Detail
{
inline bool Describe(const FInput& Input, FDirectory& D, FVirtualResourceId& Out)
{
	if (Input.Sections.empty() || Input.Sections.size() > UINT32_MAX / 3 || !Input.Settings.IsValid())
		return false;
	D.Settings = Input.Settings;
	FContentHasher Source;
	Source.AppendU32(static_cast<U32>(Input.Sections.size()));
	FBytes Record;
	for (const auto& Section : Input.Sections)
	{
		if (!Section.Geometry) return false;
		const auto& G = *Section.Geometry;
		if (!G.IsValid() || G.Indices.size() % 3 || G.Indices.size() > UINT32_MAX - D.TriangleCount * 3
			|| G.Positions.size() > UINT32_MAX - D.VertexCount) return false;
		auto& S = D.Sections.emplace_back();
		S.NodeIndex = Section.NodeIndex;
		S.PrimitiveIndex = Section.PrimitiveIndex;
		S.MaterialSlotIndex = Section.MaterialSlotIndex;
		S.SourceFlags = Section.SourceFlags;
		S.VertexCount = static_cast<U32>(G.Positions.size());
		S.TriangleCount = static_cast<U32>(G.Indices.size() / 3);
		S.StreamMask = (G.Normals.empty() ? 0u : 1u) | (G.Tangents.empty() ? 0u : 2u) | (G.UV0.empty() ? 0u : 4u);
		D.VertexCount += S.VertexCount;
		D.TriangleCount += S.TriangleCount;
		for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
		{
			const auto& A = G.AuxSlots[I];
			if (A.IsPopulated()) S.AuxSlots[I] = { A.ComponentCount, A.InterpolationType, A.TransformType };
		}
		if (!Valid(S)) return false;

		// The record fixes every following stream length. Hash exact bytes even
		// for signed zero since the output preserves source attribute bits.
		Record.clear();
		WriteSection(S, Record);
		Source.AppendBytes(Record);
		const auto Stream = [&](const auto& Values)
		{
			for (const auto& V : Values) if (!Finite(V)) return false;
			Source.AppendBytes(std::as_bytes(std::span(Values)));
			return true;
		};
		if (!Stream(G.Positions) || !Stream(G.Normals) || !Stream(G.Tangents) || !Stream(G.UV0)) return false;
		for (const auto& A : G.AuxSlots) if (!Stream(A.Values)) return false;
		for (auto V : G.Indices) if (V >= S.VertexCount) return false;
		Source.AppendBytes(std::as_bytes(std::span(G.Indices)));
	}
	FContentHasher Settings;
	Settings.AppendU32(D.Settings.MaxTriangles);
	Settings.AppendU32(D.Settings.MaxVertices);
	Settings.AppendU32(D.Settings.MaxMaterials);
	Settings.AppendU32(KPageClusters);
	FVirtualResourceId Id{ KProducerType, KVersion, {} };
	if (!BinaryData::BuildDerivedKey({ "Maho.Geometry.Leaves", KVersion,
		"ExactEdges.ExactProjection.MortonNearestRegionGrowth.v3", "LE.IEEE754.f32.f64",
		Source.Finalize256(), Settings.Finalize256(), {} }, Id.BuildKey)) return false;
	Out = Id;
	return true;
}

// Geometry data is hot during partitioning, while the page consumer needs
// only serialized bytes. Release the topology before compression and hashing.
inline bool Partition(const FInput& Input, FDirectory& D, std::vector<FBytes>& Payloads)
{
	FTopology Topology;
	if (!Topology.Initialize(Input, D)) return false;
	D.PositionCount = Topology.PositionCount;
	FPartition Partitioning(Input, Topology);
	FCluster Cluster;
	Cluster.Vertices.reserve(D.Settings.MaxVertices);
	Cluster.Triangles.reserve(D.Settings.MaxTriangles);
	U32 Triangles = 0;
	while (Partitioning.Next(Cluster))
	{
		if (D.ClusterCount % KPageClusters == 0)
		{
			Payloads.emplace_back();
			auto& Page = D.Pages.emplace_back();
			Page.PageId = D.Pages.size();
			Page.FirstCluster = D.ClusterCount;
		}
		auto& Page = D.Pages.back();
		++Page.ClusterCount;
		++D.ClusterCount;
		Page.TriangleCount += static_cast<U32>(Cluster.Triangles.size());
		Page.VertexCount += static_cast<U32>(Cluster.Vertices.size());
		Triangles += static_cast<U32>(Cluster.Triangles.size());
		WriteCluster(D, Cluster, Payloads.back());
	}
	return Triangles == D.TriangleCount;
}

inline bool Matches(const FVertex& A, const FVertex& B)
{
	const auto Same = [](const auto& X, const auto& Y) { return std::memcmp(&X, &Y, sizeof(X)) == 0; };
	return A.PositionId == B.PositionId && Same(A.Position, B.Position) && Same(A.Normal, B.Normal)
		&& Same(A.Tangent, B.Tangent) && Same(A.Uv0, B.Uv0) && Same(A.Aux, B.Aux);
}

} // namespace Detail

/// Inputs are validated before a cache lookup. Arbitrary labels, world transforms,
/// default material assets and precomputed source bounds do not determine leaf bytes.
[[nodiscard]] inline bool Identity(const FInput& Input, FVirtualResourceId& Out)
{
	FDirectory Directory;
	return Detail::Describe(Input, Directory, Out);
}

[[nodiscard]] inline bool Build(const FInput& Input, std::vector<std::byte>& Out)
{
	FDirectory D;
	FVirtualResourceBuild Resource;
	std::vector<Detail::FBytes> Payloads;
	if (!Detail::Describe(Input, D, Resource.Identity) || !Detail::Partition(Input, D, Payloads)) return false;
	const auto Metadata = Detail::Metadata(D);
	Resource.Metadata = Metadata;
	for (std::size_t I = 0; I < Payloads.size(); ++I)
	{
		const auto Id = D.Pages[I].PageId;
		Resource.Pages.push_back({ Id, Id, Payloads[I].size(), Payloads[I], {} });
	}
	return BuildVirtualResource(Resource, Out);
}

/// Offline source-to-cache audit. Reconstruct topology from the unpartitioned mesh,
/// then account for every emitted source triangle, corner, material and external edge.
[[nodiscard]] inline bool Verify(const FInput& Input, const FVirtualResourceReader& Reader,
	FStatistics* Stats = nullptr)
{
	using namespace Detail;
	const auto* Source = Reader.GetDirectory();
	FDirectory D;
	FDirectory Expected;
	FVirtualResourceId Id;
	if (!Source || !DecodeDirectory(*Source, D) || !Describe(Input, Expected, Id)
		|| Id != Source->Identity) return false;
	FTopology Graph;
	if (!Graph.Initialize(Input, Expected)) return false;
	Expected.PositionCount = Graph.PositionCount;
	Expected.ClusterCount = D.ClusterCount;
	Expected.Pages = D.Pages;
	if (Metadata(Expected) != Source->Metadata) return false;

	FStatistics Result;
	for (const auto& G : Graph.Groups)
	{
		const auto Count = G.Total[0] + G.Total[1];
		if (Count == 1) ++Result.BoundaryEdges;
		if (Count > 2) ++Result.NonManifoldEdges;
		if (Count == 2 && (!G.Total[0] || !G.Total[1])) ++Result.OrientationConflicts;
		Result.OppositePairs += std::uint64_t{ G.Total[0] } * G.Total[1];
	}
	std::vector<U32> First;
	U32 Total = 0;
	for (const auto& S : D.Sections)
	{
		First.push_back(Total);
		Total += S.TriangleCount;
	}
	std::vector<std::uint8_t> Visited(Total);
	std::vector<U32> VertexStamp(D.VertexCount);
	U32 Stamp = 0;
	std::vector<U32> Materials;
	std::vector<FCluster> Clusters;
	FBytes Payload;
	for (const auto& Page : D.Pages)
	{
		if (!Reader.ReadPage(Page.PageId, Payload) || !DecodePage(D, Page.PageId, Payload, Clusters)) return false;
		for (const auto& Cluster : Clusters)
		{
			++Stamp;
			for (const auto& V : Cluster.Vertices)
			{
				const auto Idx = Graph.FirstVertex[V.SectionIndex] + V.SourceVertex;
				if (VertexStamp[Idx] == Stamp || !Matches(V, ReadVertex(Input,
					V.SectionIndex, V.SourceVertex, Graph.PositionIds[Idx]))) return false;
				VertexStamp[Idx] = Stamp;
			}
			Materials.clear();
			for (const auto& T : Cluster.Triangles)
			{
				const U32 Face = First[T.SectionIndex] + T.SourceTriangle;
				if (Visited[Face] || T.bDegenerate != Graph.Faces[Face].bDegenerate) return false;
				Visited[Face] = 1;
				const auto Slot = D.Sections[T.SectionIndex].MaterialSlotIndex;
				if (std::find(Materials.begin(), Materials.end(), Slot) == Materials.end()) Materials.push_back(Slot);
				for (U32 C = 0; C < 3; ++C)
				{
					const auto& V = Cluster.Vertices[T.Indices[C]];
					if (V.SourceVertex != Input.Sections[T.SectionIndex].Geometry->Indices[T.SourceTriangle * 3 + C])
						return false;
					const auto& L = Graph.Links[Face * 3 + C];
					if (L.Group != KNone) ++Graph.Groups[L.Group].Local[L.Side];
				}
			}
			for (const auto& T : Cluster.Triangles)
			{
				const U32 Face = First[T.SectionIndex] + T.SourceTriangle;
				bool HasNeighbor = false;
				for (U32 C = 0; C < 3; ++C)
				{
					const auto E = Graph.Counts(Graph.Links[Face * 3 + C]);
					const auto& Actual = T.Edges[C];
					if (E.Incidence != Actual.Incidence || E.OppositeCount != Actual.OppositeCount
						|| E.ExternalCount != Actual.ExternalCount) return false;
					HasNeighbor |= E.OppositeCount != 0;
					if (E.ExternalCount) ++Result.ExternalEdges;
				}
				if (T.bDegenerate) ++Result.DegenerateTriangles;
				else if (!HasNeighbor) ++Result.IsolatedTriangles;
			}
			for (const auto& T : Cluster.Triangles) Graph.ClearLocal(First[T.SectionIndex] + T.SourceTriangle);
			Result.MaxMaterials = (std::max<std::uint64_t>)(Result.MaxMaterials, Materials.size());
			Result.MaxTriangles = (std::max<std::uint64_t>)(Result.MaxTriangles, Cluster.Triangles.size());
			Result.MaxVertices = (std::max<std::uint64_t>)(Result.MaxVertices, Cluster.Vertices.size());
			Result.LocalVertices += Cluster.Vertices.size();
		}
	}
	if (std::find(Visited.begin(), Visited.end(), 0) != Visited.end()) return false;
	if (Stats) *Stats = Result;
	return true;
}

} // namespace Maho::GeometryBuilder
