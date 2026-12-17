/// GCLF v1 wire format. MVRS authenticates individual pages. All fields are LE.
/// A page carries up to 64 complete clusters for sequential offline reads.
/// GpuBytes measures a byte-exact diagnostic storage buffer, not an A6 upload.
#pragma once

#include <GeometryBuilder/GeometryTopology.h>

#include <bit>
#include <type_traits>

namespace Maho::GeometryBuilder
{
namespace Detail
{
using namespace BinaryData;
using FBytes = std::vector<std::byte>;
inline constexpr U32 KPageClusters = 64;
static_assert(KStaticMeshMaxAuxSlots == 4);
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4
	&& sizeof(double) == 8 && std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559);
static_assert(std::is_trivially_copyable_v<FVec2> && sizeof(FVec2) == 8
	&& offsetof(FVec2, X) == 0 && offsetof(FVec2, Y) == 4);
static_assert(std::is_trivially_copyable_v<FVec3> && sizeof(FVec3) == 12
	&& offsetof(FVec3, X) == 0 && offsetof(FVec3, Y) == 4 && offsetof(FVec3, Z) == 8);
static_assert(std::is_trivially_copyable_v<FVec4> && sizeof(FVec4) == 16
	&& offsetof(FVec4, X) == 0 && offsetof(FVec4, Y) == 4 && offsetof(FVec4, Z) == 8 && offsetof(FVec4, W) == 12);

inline bool Valid(const FSection& Section)
{
	if (!Section.VertexCount || !Section.TriangleCount || Section.StreamMask > 7
		|| Section.SourceFlags > 63 || (Section.SourceFlags & 7u & ~Section.StreamMask)) return false;
	for (const auto& Slot : Section.AuxSlots)
	{
		const U32 I = static_cast<U32>(Slot.InterpolationType);
		const U32 T = static_cast<U32>(Slot.TransformType);
		const U32 C = Slot.ComponentCount;
		if (C > 4 || I > 3 || T > 2 || (!C && (I || T))
			|| ((I == 1 || T == 1) && C < 3) || ((I == 2 || T == 2) && C != 4)) return false;
	}
	return true;
}

inline void WriteSection(const FSection& S, FBytes& Out)
{
	for (const auto Value : { S.NodeIndex, S.PrimitiveIndex, S.MaterialSlotIndex, S.SourceFlags,
		S.VertexCount, S.TriangleCount, S.StreamMask }) AppendU32(Out, Value);
	for (const auto& Slot : S.AuxSlots)
	{
		AppendU32(Out, Slot.ComponentCount);
		AppendU32(Out, static_cast<U32>(Slot.InterpolationType));
		AppendU32(Out, static_cast<U32>(Slot.TransformType));
	}
}

inline bool ReadSection(FByteReader& R, FSection& S)
{
	for (auto* Word : { &S.NodeIndex, &S.PrimitiveIndex, &S.MaterialSlotIndex, &S.SourceFlags,
		&S.VertexCount, &S.TriangleCount, &S.StreamMask }) if (!R.ReadU32(*Word)) return false;
	for (auto& Slot : S.AuxSlots)
	{
		U32 I{}, T{};
		if (!R.ReadU32(Slot.ComponentCount) || !R.ReadU32(I) || !R.ReadU32(T) || I > 3 || T > 2) return false;
		Slot.InterpolationType = static_cast<EStaticMeshAuxSlotInterpolationType>(I);
		Slot.TransformType = static_cast<EStaticMeshAuxSlotTransformType>(T);
	}
	return Valid(S);
}

inline FBytes Metadata(const FDirectory& D)
{
	FBytes Out;
	for (const auto N : { D.Settings.MaxTriangles, D.Settings.MaxVertices, D.Settings.MaxMaterials,
		D.TriangleCount, D.VertexCount, D.PositionCount, D.ClusterCount, static_cast<U32>(D.Sections.size()) })
		AppendU32(Out, N);
	for (const auto& S : D.Sections) WriteSection(S, Out);
	for (const auto& P : D.Pages)
	{
		AppendU32(Out, P.ClusterCount);
		AppendU32(Out, P.TriangleCount);
		AppendU32(Out, P.VertexCount);
	}
	return Out;
}

template<typename T>
inline bool Finite(const T& V)
{
	for (float F : std::bit_cast<std::array<float, sizeof(T) / sizeof(float)>>(V))
		if (!std::isfinite(F)) return false;
	return true;
}

template<typename T>
inline void WriteVector(FBytes& Out, const T& V)
{
	const auto Bytes = std::as_bytes(std::span(&V, 1));
	Out.insert(Out.end(), Bytes.begin(), Bytes.end());
}

template<typename T>
inline bool ReadVector(FByteReader& Reader, T& V)
{
	std::span<const std::byte> Bytes;
	if (!Reader.ReadBytes(sizeof(T), Bytes)) return false;
	std::memcpy(&V, Bytes.data(), sizeof(T));
	return Finite(V);
}

// A cluster begins with two counts, three float3 bounds and three double metrics.
// The vertex stride varies only by section. Triangle records always span 15 words.
inline void WriteCluster(const FDirectory& D, const FCluster& Cluster, FBytes& Out)
{
	AppendU32(Out, static_cast<U32>(Cluster.Vertices.size()));
	AppendU32(Out, static_cast<U32>(Cluster.Triangles.size()));
	const auto& B = Cluster.Bounds;
	WriteVector(Out, B.Min);
	WriteVector(Out, B.Max);
	WriteVector(Out, B.Center);
	for (double Metric : { B.Radius, B.MaxEdgeLength, B.SurfaceArea })
		AppendU64(Out, std::bit_cast<std::uint64_t>(Metric));
	for (const auto& V : Cluster.Vertices)
	{
		const auto& S = D.Sections[V.SectionIndex];
		AppendU32(Out, V.SectionIndex);
		AppendU32(Out, V.SourceVertex);
		AppendU32(Out, V.PositionId);
		WriteVector(Out, V.Position);
		if (S.StreamMask & 1) WriteVector(Out, V.Normal);
		if (S.StreamMask & 2) WriteVector(Out, V.Tangent);
		if (S.StreamMask & 4) WriteVector(Out, V.Uv0);
		for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
			if (S.AuxSlots[I].ComponentCount) WriteVector(Out, V.Aux[I]);
	}
	for (const auto& T : Cluster.Triangles)
	{
		AppendU32(Out, T.SectionIndex);
		AppendU32(Out, T.SourceTriangle);
		for (auto V : T.Indices) AppendU32(Out, V);
		AppendU32(Out, T.bDegenerate ? 1u : 0u);
		for (const auto& E : T.Edges)
		{
			AppendU32(Out, E.Incidence);
			AppendU32(Out, E.OppositeCount);
			AppendU32(Out, E.ExternalCount);
		}
	}
}

inline bool ReadCluster(FByteReader& R, const FDirectory& D, FCluster& Cluster)
{
	U32 Vertices{}, Triangles{};
	if (!R.ReadU32(Vertices) || !R.ReadU32(Triangles) || !Triangles || !Vertices
		|| Triangles > D.Settings.MaxTriangles || Vertices > D.Settings.MaxVertices
		|| Vertices > Triangles * 3) return false;
	auto& B = Cluster.Bounds;
	if (!ReadVector(R, B.Min) || !ReadVector(R, B.Max) || !ReadVector(R, B.Center)) return false;
	for (auto* Metric : { &B.Radius, &B.MaxEdgeLength, &B.SurfaceArea })
	{
		std::uint64_t Raw{};
		if (!R.ReadU64(Raw)) return false;
		*Metric = std::bit_cast<double>(Raw);
	}
	Cluster.Vertices.resize(Vertices);
	Cluster.Triangles.resize(Triangles);
	for (auto& V : Cluster.Vertices)
	{
		if (!R.ReadU32(V.SectionIndex) || V.SectionIndex >= D.Sections.size()) return false;
		const auto& S = D.Sections[V.SectionIndex];
		if (!R.ReadU32(V.SourceVertex) || V.SourceVertex >= S.VertexCount
			|| !R.ReadU32(V.PositionId) || V.PositionId >= D.PositionCount || !ReadVector(R, V.Position)
			|| ((S.StreamMask & 1) && !ReadVector(R, V.Normal))
			|| ((S.StreamMask & 2) && !ReadVector(R, V.Tangent))
			|| ((S.StreamMask & 4) && !ReadVector(R, V.Uv0))) return false;
		for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
			if (S.AuxSlots[I].ComponentCount && !ReadVector(R, V.Aux[I])) return false;
	}
	std::array<U32, 64> Slots{};
	U32 Used = 0;
	U32 NextVertex = 0;
	for (auto& T : Cluster.Triangles)
	{
		if (!R.ReadU32(T.SectionIndex) || T.SectionIndex >= D.Sections.size()
			|| !R.ReadU32(T.SourceTriangle) || T.SourceTriangle >= D.Sections[T.SectionIndex].TriangleCount)
			return false;
		const U32 Slot = D.Sections[T.SectionIndex].MaterialSlotIndex;
		if (std::find(Slots.begin(), Slots.begin() + Used, Slot) == Slots.begin() + Used)
		{
			if (Used == D.Settings.MaxMaterials) return false;
			Slots[Used++] = Slot;
		}
		for (auto& V : T.Indices)
		{
			if (!R.ReadU32(V) || V >= Vertices || V > NextVertex
				|| Cluster.Vertices[V].SectionIndex != T.SectionIndex) return false;
			if (V == NextVertex) ++NextVertex;
		}
		const auto P = [&](U32 I) { return Wide(Cluster.Vertices[T.Indices[I]].Position); };
		T.bDegenerate = AreaSquared4(P(0), P(1), P(2)) == 0;
		U32 Flags{};
		if (!R.ReadU32(Flags) || Flags != (T.bDegenerate ? 1u : 0u)) return false;
		for (auto& E : T.Edges)
		{
			if (!R.ReadU32(E.Incidence) || !R.ReadU32(E.OppositeCount) || !R.ReadU32(E.ExternalCount)
				|| E.Incidence > D.TriangleCount || E.ExternalCount > E.OppositeCount
				|| (T.bDegenerate ? E.Incidence || E.OppositeCount : E.Incidence <= E.OppositeCount))
				return false;
		}
	}
	const auto Expected = Measure(Cluster);
	const auto Equal = [](FVec3 A, FVec3 C) { return A.X == C.X && A.Y == C.Y && A.Z == C.Z; };
	return NextVertex == Vertices && Equal(B.Min, Expected.Min) && Equal(B.Max, Expected.Max)
		&& Equal(B.Center, Expected.Center) && B.Radius == Expected.Radius
		&& B.MaxEdgeLength == Expected.MaxEdgeLength && B.SurfaceArea == Expected.SurfaceArea;
}

} // namespace Detail

/// Directory-only decode. Validate counts before allocating any variable data.
[[nodiscard]] inline bool DecodeDirectory(const FVirtualResourceDirectory& Source, FDirectory& Out)
{
	using namespace Detail;
	if (Source.Identity.ProducerType != KProducerType || Source.Identity.ProducerVersion != KVersion
		|| !Source.Identity.IsValid() || Source.Pages.empty()) return false;
	FDirectory D;
	FByteReader R(Source.Metadata);
	U32 Sections{};
	for (auto* N : { &D.Settings.MaxTriangles, &D.Settings.MaxVertices, &D.Settings.MaxMaterials,
		&D.TriangleCount, &D.VertexCount, &D.PositionCount, &D.ClusterCount, &Sections })
		if (!R.ReadU32(*N)) return false;
	if (!D.Settings.IsValid() || !D.TriangleCount || D.TriangleCount > UINT32_MAX / 3
		|| !Sections || Sections > D.TriangleCount || !D.PositionCount || D.PositionCount > D.VertexCount
		|| !D.ClusterCount || D.ClusterCount > D.TriangleCount
		|| (D.ClusterCount + KPageClusters - 1) / KPageClusters != Source.Pages.size()
		|| R.Remaining() != Sections * 76ull + Source.Pages.size() * 12ull) return false;
	D.Sections.resize(Sections);
	std::uint64_t Vertices = 0;
	std::uint64_t Triangles = 0;
	for (auto& S : D.Sections)
	{
		if (!ReadSection(R, S)) return false;
		Vertices += S.VertexCount;
		Triangles += S.TriangleCount;
	}
	if (Vertices != D.VertexCount || Triangles != D.TriangleCount) return false;
	Triangles = 0;
	for (const auto& Page : Source.Pages)
	{
		auto& P = D.Pages.emplace_back();
		P.PageId = D.Pages.size();
		P.FirstCluster = static_cast<U32>(P.PageId - 1) * KPageClusters;
		P.LogicalBytes = Page.LogicalBytes;
		P.LogicalHash = Page.LogicalHash;
		if (!R.ReadU32(P.ClusterCount) || !R.ReadU32(P.TriangleCount) || !R.ReadU32(P.VertexCount)
			|| P.ClusterCount != (std::min)(KPageClusters, D.ClusterCount - P.FirstCluster)
			|| P.TriangleCount < P.ClusterCount || P.TriangleCount > D.Settings.MaxTriangles * P.ClusterCount
			|| P.VertexCount < P.ClusterCount || P.VertexCount > D.Settings.MaxVertices * P.ClusterCount
			|| P.VertexCount > P.TriangleCount * 3
			|| Page.Id != P.PageId || !Page.Dependencies.empty() || Page.GpuBytes != P.LogicalBytes
			|| !P.LogicalHash.IsValid()) return false;
		const auto Base = P.ClusterCount * 68ull + P.TriangleCount * 60ull;
		if (P.LogicalBytes < Base + P.VertexCount * 24ull || P.LogicalBytes > Base + P.VertexCount * 124ull)
			return false;
		Triangles += P.TriangleCount;
	}
	if (R.Remaining() || Triangles != D.TriangleCount) return false;
	Out = std::move(D);
	return true;
}

/// Local checks do not require any other page. Verify also checks all original
/// source corners, full mesh coverage, position classes and cross-page topology.
[[nodiscard]] inline bool DecodePage(const FDirectory& D, std::uint64_t PageId,
	std::span<const std::byte> Bytes, std::vector<FCluster>& Out)
{
	using namespace Detail;
	if (!D.Settings.IsValid() || !PageId || PageId > D.Pages.size()) return false;
	const auto& P = D.Pages[static_cast<std::size_t>(PageId - 1)];
	if (P.PageId != PageId || !P.ClusterCount || P.ClusterCount > KPageClusters
		|| Bytes.size() != P.LogicalBytes || ComputeSha256(Bytes) != P.LogicalHash) return false;
	FByteReader R(Bytes);
	std::vector<FCluster> Result(P.ClusterCount);
	U32 Vertices = 0;
	U32 Triangles = 0;
	for (auto& Cluster : Result)
	{
		if (!ReadCluster(R, D, Cluster)) return false;
		Vertices += static_cast<U32>(Cluster.Vertices.size());
		Triangles += static_cast<U32>(Cluster.Triangles.size());
	}
	if (R.Remaining() || Vertices != P.VertexCount || Triangles != P.TriangleCount) return false;
	Out = std::move(Result);
	return true;
}

} // namespace Maho::GeometryBuilder
