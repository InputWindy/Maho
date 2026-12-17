/// GLC1. Direct GPU reads by column and row, without walking preceding
/// variable-length records. Layout and sources in docs/ue_distill/GeometryLossless.md.
#pragma once

#include <GeometryBuilder/GeometryBuilder.h>
#include <BinaryData/BitStream.h>

namespace Maho::GeometryBuilder::ClusterCodec
{
namespace Wire
{
using U32 = std::uint32_t;
inline constexpr U32 KTag = 0x31434c47u;
inline constexpr U32 KVertexColumns = 31;
inline constexpr U32 KTriangleColumns = 6;
inline constexpr U32 KColumns = KVertexColumns + KTriangleColumns;
inline constexpr U32 KHeaderBytes = 16 + 8 * KColumns;
inline constexpr U32 KMaxVertices = 256;
inline constexpr U32 KMaxTriangles = 128;
inline constexpr U32 KMaxBits = 32 * (KVertexColumns * KMaxVertices + KTriangleColumns * KMaxTriangles);
static_assert(KStaticMeshMaxAuxSlots == 4 && 8 * KHeaderBytes + KMaxBits < (1u << 24));

// NaniteEncode.cpp:1186-1192,1220-1223. Keep all exponent and mantissa bits.
// Mapping signed zero to distinct adjacent keys preserves authored attributes.
inline U32 Ordered(float Value)
{
	const U32 Bits = std::bit_cast<U32>(Value);
	return (Bits >> 31) ? ~Bits : (Bits ^ 0x80000000u);
}

inline float Float(U32 Key)
{
	return std::bit_cast<float>((Key >> 31) ? (Key ^ 0x80000000u) : ~Key);
}

inline bool Counts(std::size_t Vertices, std::size_t Faces, const FSettings& Limits)
{
	return Limits.IsValid() && Faces && Faces <= Limits.MaxTriangles
		&& Vertices && Vertices <= Limits.MaxVertices && Vertices <= Faces * 3;
}

// Bounded by KMaxBits. A two-word aligned load starting in the last live word
// may read the guard. A constant column returns its minimum without loading.
inline U32 WordBytes(U32 Bits) { return ((Bits + 31) / 32) * 4; }
inline U32 TotalBytes(U32 Bits) { return (KHeaderBytes + WordBytes(Bits) + 4 + 15) & ~15u; }

// Scratch columns occupy only one cluster. Use explicit component order to
// decouple the mesh ABI from storage and permit new host-side fields.
struct FColumns
{
	U32 Vertices;
	U32 Faces;
	std::array<std::array<U32, KMaxVertices>, KVertexColumns> V;
	std::array<std::array<U32, KMaxTriangles>, KTriangleColumns> T;

	FColumns(U32 InVertices, U32 InFaces) : Vertices(InVertices), Faces(InFaces) {}

	std::span<U32> Column(U32 I)
	{
		return I < KVertexColumns ? std::span<U32>(V[I].data(), Vertices)
			: std::span<U32>(T[I - KVertexColumns].data(), Faces);
	}

	bool Gather(const FCluster& Cluster)
	{
		for (U32 I = 0; I < Vertices; ++I)
		{
			const auto& A = Cluster.Vertices[I];
			V[0][I] = A.SectionIndex;
			V[1][I] = A.SourceVertex;
			V[2][I] = A.PositionId;
			U32 ColumnIndex = 3;
			const auto Write = [&](const auto& Vector)
			{
				for (float F : std::bit_cast<std::array<float, sizeof(Vector) / sizeof(float)>>(Vector))
				{
					if (!std::isfinite(F)) return false;
					V[ColumnIndex++][I] = Ordered(F);
				}
				return true;
			};
			if (!Write(A.Position) || !Write(A.Normal) || !Write(A.Tangent) || !Write(A.Uv0)) return false;
			for (const auto& Aux : A.Aux) if (!Write(Aux)) return false;
		}
		for (U32 I = 0; I < Faces; ++I)
		{
			const auto& Face = Cluster.Triangles[I];
			T[0][I] = Face.SectionIndex;
			T[1][I] = Face.SourceTriangle;
			for (U32 K = 0; K < 3; ++K) T[2 + K][I] = Face.Indices[K];
			T[5][I] = Face.bDegenerate ? 1u : 0u;
		}
		return true;
	}

	bool Scatter(FCluster& Cluster) const
	{
		Cluster.Vertices.resize(Vertices);
		Cluster.Triangles.resize(Faces);
		for (U32 I = 0; I < Vertices; ++I)
		{
			auto& A = Cluster.Vertices[I];
			A.SectionIndex = V[0][I];
			A.SourceVertex = V[1][I];
			A.PositionId = V[2][I];
			U32 ColumnIndex = 3;
			const auto Read = [&]<class TField>(TField& Vector)
			{
				std::array<float, sizeof(Vector) / sizeof(float)> Values;
				for (auto& F : Values)
				{
					F = Float(V[ColumnIndex++][I]);
					if (!std::isfinite(F)) return false;
				}
				Vector = std::bit_cast<TField>(Values);
				return true;
			};
			if (!Read(A.Position) || !Read(A.Normal) || !Read(A.Tangent) || !Read(A.Uv0)) return false;
			for (auto& Aux : A.Aux) if (!Read(Aux)) return false;
		}
		for (U32 I = 0; I < Faces; ++I)
		{
			if (T[5][I] > 1) return false;
			auto& Face = Cluster.Triangles[I];
			Face.SectionIndex = T[0][I];
			Face.SourceTriangle = T[1][I];
			for (U32 K = 0; K < 3; ++K) Face.Indices[K] = T[2 + K][I];
			Face.bDegenerate = T[5][I] != 0;
		}
		return true;
	}
};

inline bool Topology(const FCluster& Cluster)
{
	U32 Next = 0;
	for (const auto& T : Cluster.Triangles)
	{
		for (U32 Index : T.Indices)
		{
			if (Index > Next || Index >= Cluster.Vertices.size()
				|| Cluster.Vertices[Index].SectionIndex != T.SectionIndex) return false;
			if (Index == Next) ++Next;
		}
		const auto Point = [&](U32 I) { return Detail::Wide(Cluster.Vertices[T.Indices[I]].Position); };
		if ((Detail::AreaSquared4(Point(0), Point(1), Point(2)) == 0) != T.bDegenerate) return false;
	}
	return Next == Cluster.Vertices.size();
}

// Within the cluster, position equality and position identity must imply
// each other, including across section seams. Both sorts use bounded scratch.
inline bool Positions(const FCluster& Cluster)
{
	std::array<const FVertex*, KMaxVertices> Vertices;
	auto End = Vertices.begin();
	for (const auto& V : Cluster.Vertices) *End++ = &V;
	const auto Position = [](const FVertex* V) { return std::tie(V->Position.X, V->Position.Y, V->Position.Z); };
	const auto Id = [](const FVertex* V) { return V->PositionId; };
	const auto Check = [&](auto Key, auto Other)
	{
		std::sort(Vertices.begin(), End, [&](auto A, auto B) { return Key(A) < Key(B); });
		return std::adjacent_find(Vertices.begin(), End, [&](auto A, auto B)
		{
			return Key(A) == Key(B) && Other(A) != Other(B);
		}) == End;
	};
	return Check(Id, Position) && Check(Position, Id);
}

inline bool Validate(const FCluster& Cluster, const FDirectory& Layout, bool bLeaf)
{
	const FVertex Missing;
	const auto Same = [](const auto& A, const auto& B) { return std::memcmp(&A, &B, sizeof(A)) == 0; };
	for (U32 I = 0; I < Cluster.Vertices.size(); ++I)
	{
		const auto& V = Cluster.Vertices[I];
		if (V.SectionIndex >= Layout.Sections.size()) return false;
		const auto& S = Layout.Sections[V.SectionIndex];
		if (!Detail::Valid(S) || V.PositionId == UINT32_MAX
			|| (bLeaf ? V.SourceVertex >= S.VertexCount || V.PositionId >= Layout.PositionCount : V.SourceVertex != I)
			|| (!(S.StreamMask & 1) && !Same(V.Normal, Missing.Normal))
			|| (!(S.StreamMask & 2) && !Same(V.Tangent, Missing.Tangent))
			|| (!(S.StreamMask & 4) && !Same(V.Uv0, Missing.Uv0))) return false;
		for (U32 K = 0; K < KStaticMeshMaxAuxSlots; ++K)
			if (!S.AuxSlots[K].ComponentCount && !Same(V.Aux[K], Missing.Aux[K])) return false;
	}
	std::array<U32, 64> Slots{};
	U32 Used = 0;
	for (U32 I = 0; I < Cluster.Triangles.size(); ++I)
	{
		const auto& T = Cluster.Triangles[I];
		if (T.SectionIndex >= Layout.Sections.size()) return false;
		const auto& S = Layout.Sections[T.SectionIndex];
		if (bLeaf ? T.SourceTriangle >= S.TriangleCount : T.SourceTriangle != I) return false;
		if (std::find(Slots.begin(), Slots.begin() + Used, S.MaterialSlotIndex) == Slots.begin() + Used)
		{
			if (Used == Layout.Settings.MaxMaterials) return false;
			Slots[Used++] = S.MaterialSlotIndex;
		}
	}
	return Topology(Cluster) && Positions(Cluster);
}
} // namespace Wire

/// Build from the authenticated GCLF or GHIE cluster. No project or instance
/// identity enters the stream. The enclosing page carries bounds and LOD.
[[nodiscard]] inline bool Encode(const FCluster& Cluster, std::vector<std::byte>& Out)
{
	using namespace Wire;
	if (!Counts(Cluster.Vertices.size(), Cluster.Triangles.size(), {})) return false;
	FColumns Rows(static_cast<U32>(Cluster.Vertices.size()), static_cast<U32>(Cluster.Triangles.size()));
	if (!Rows.Gather(Cluster) || !Topology(Cluster)) return false;
	// NaniteEncode.cpp:1504-1567. bit_width(delta) avoids delta+1 overflow.
	std::array<U32, KColumns> Base, Width;
	U32 Bits = 0;
	for (U32 I = 0; I < KColumns; ++I)
	{
		const auto Column = Rows.Column(I);
		const auto [Low, High] = std::minmax_element(Column.begin(), Column.end());
		Base[I] = *Low;
		Width[I] = static_cast<U32>(std::bit_width(*High - *Low));
		Bits += Width[I] * static_cast<U32>(Column.size());
	}
	std::vector<std::byte> Bytes;
	Bytes.reserve(TotalBytes(Bits));
	for (U32 W : { KTag, Rows.Vertices, Rows.Faces, Bits }) BinaryData::AppendU32(Bytes, W);
	U32 Offset = KHeaderBytes * 8;
	for (U32 I = 0; I < KColumns; ++I)
	{
		BinaryData::AppendU32(Bytes, Base[I]);
		BinaryData::AppendU32(Bytes, (Width[I] << 24) | Offset);
		Offset += Width[I] * static_cast<U32>(Rows.Column(I).size());
	}
	Bytes.resize(TotalBytes(Bits));
	BinaryData::FBitWriter Writer(std::span<std::byte>(Bytes).subspan(KHeaderBytes, WordBytes(Bits)));
	for (U32 I = 0; I < KColumns; ++I)
		if (Width[I])
			for (U32 Value : Rows.Column(I))
				if (!Writer.WriteBits(Value - Base[I], Width[I])) return false;
	std::span<const std::byte> Written;
	if (Writer.BitCount() != Bits || !Writer.Finish(4, Written)) return false;
	Out = std::move(Bytes);
	return true;
}

/// Validate a complete cluster slice before publishing. Leaf references use
/// the original section limits, generated references are local to the cluster.
/// Global position identities and coverage are checked across pages separately.
[[nodiscard]] inline bool Decode(std::span<const std::byte> Bytes, const FDirectory& Layout,
	bool bLeaf, FCluster& Out)
{
	using namespace Wire;
	BinaryData::FByteReader Header(Bytes);
	U32 Tag{}, Vertices{}, Faces{}, Bits{};
	if (!Header.ReadU32(Tag) || Tag != KTag || !Header.ReadU32(Vertices) || !Header.ReadU32(Faces)
		|| !Counts(Vertices, Faces, Layout.Settings) || !Header.ReadU32(Bits) || Bits > KMaxBits
		|| Bytes.size() != TotalBytes(Bits)) return false;
	const auto Tail = Bytes.subspan(KHeaderBytes + WordBytes(Bits));
	if (!std::all_of(Tail.begin(), Tail.end(), [](auto B) { return B == std::byte{}; })) return false;
	BinaryData::FBitReader Reader(Bytes.subspan(KHeaderBytes, WordBytes(Bits)), Bits, 4);
	if (!Reader.IsValid()) return false;
	FColumns Rows(Vertices, Faces);
	for (U32 I = 0; I < KColumns; ++I)
	{
		U32 Base{}, Packed{};
		if (!Header.ReadU32(Base) || !Header.ReadU32(Packed)
			|| (Packed & 0xffffffu) != KHeaderBytes * 8 + Reader.Position()) return false;
		const U32 Width = Packed >> 24;
		if (Width > 32) return false;
		const auto Column = Rows.Column(I);
		if (!Width)
		{
			std::fill(Column.begin(), Column.end(), Base);
			continue;
		}
		bool FoundBase = false;
		U32 Largest = 0;
		for (auto& Key : Column)
		{
			std::uint64_t Delta{};
			if (!Reader.ReadBits(Width, Delta) || Delta > UINT32_MAX - Base) return false;
			Key = Base + static_cast<U32>(Delta);
			FoundBase |= Delta == 0;
			Largest = (std::max)(Largest, static_cast<U32>(Delta));
		}
		if (!FoundBase || static_cast<U32>(std::bit_width(Largest)) != Width) return false;
	}
	FCluster Cluster;
	if (Reader.Position() != Bits || !Rows.Scatter(Cluster) || !Validate(Cluster, Layout, bLeaf)) return false;
	Out = std::move(Cluster);
	return true;
}

/// Compare only deployable fields. Incidence belongs to the offline mesh.
[[nodiscard]] inline bool Matches(const FCluster& A, const FCluster& B)
{
	if (A.Vertices.size() != B.Vertices.size() || A.Triangles.size() != B.Triangles.size()) return false;
	for (std::size_t I = 0; I < A.Vertices.size(); ++I)
	{
		const auto& X = A.Vertices[I];
		const auto& Y = B.Vertices[I];
		if (X.SectionIndex != Y.SectionIndex || X.SourceVertex != Y.SourceVertex || !Detail::Matches(X, Y)) return false;
	}
	for (std::size_t I = 0; I < A.Triangles.size(); ++I)
	{
		const auto& X = A.Triangles[I];
		const auto& Y = B.Triangles[I];
		if (X.SectionIndex != Y.SectionIndex || X.SourceTriangle != Y.SourceTriangle
			|| X.Indices != Y.Indices || X.bDegenerate != Y.bDegenerate) return false;
	}
	return true;
}
} // namespace Maho::GeometryBuilder::ClusterCodec
