/// Mesh-wide position topology and deterministic, capacity-constrained region growing.
/// See docs/ue_distill/GeometryClustering.md for the distinction between geometry and corners.
#pragma once

#include <GeometryBuilder/GeometryTypes.h>
#include <BinaryData/Morton.h>

#include <array>
#include <bit>
#include <cmath>
#include <tuple>

namespace Maho::GeometryBuilder::Detail
{

using U32 = std::uint32_t;
inline constexpr U32 KNone = UINT32_MAX;

struct FPoint
{
	double X, Y, Z;
	FPoint operator-(FPoint B) const { return { X - B.X, Y - B.Y, Z - B.Z }; }
	[[nodiscard]] double LengthSquared() const { return X * X + Y * Y + Z * Z; }
};

inline FPoint Wide(FVec3 V) { return { V.X, V.Y, V.Z }; }

// Shewchuk orient2dexact / grow_expansion_zeroelim, UE 5.6 GeometryCore/
// Private/CompGeom/ThirdParty/Predicates.inl:182-191,748-771,1389-1431.
// Input components are widened binary32. Each product is exact in binary64,
// so the six signed products need at most six expansion terms. Use IEEE
// round-to-nearest and preserve the stated order of the TwoSum operations.
inline double ProjectedArea2(double Ax, double Ay, double Bx, double By, double Cx, double Cy)
{
	static_assert(std::numeric_limits<double>::round_style == std::round_to_nearest);
	double Expansion[6]{};
	U32 Length = 0;
	for (double Term : { Ax * By, -Ax * Cy, Bx * Cy, -Bx * Ay, Cx * Ay, -Cx * By })
	{
		U32 Written = 0;
		for (U32 I = 0; I < Length; ++I)
		{
			const double Other = Expansion[I];
			const double Sum = Term + Other;
			const double RoundedOther = Sum - Term;
			const double RoundedTerm = Sum - RoundedOther;
			const double Error = (Term - RoundedTerm) + (Other - RoundedOther);
			if (Error != 0.0) Expansion[Written++] = Error;
			Term = Sum;
		}
		if (Term != 0.0) Expansion[Written++] = Term;
		Length = Written;
	}
	double Value = 0;
	for (U32 I = 0; I < Length; ++I) Value += Expansion[I];
	return Value;
}

inline double AreaSquared4(FPoint A, FPoint B, FPoint C)
{
	return FPoint{ ProjectedArea2(A.Y, A.Z, B.Y, B.Z, C.Y, C.Z),
		ProjectedArea2(A.Z, A.X, B.Z, B.X, C.Z, C.X),
		ProjectedArea2(A.X, A.Y, B.X, B.Y, C.X, C.Y) }.LengthSquared();
}

inline void Include(FVec3& Min, FVec3& Max, FVec3 P)
{
	Min = { (std::min)(Min.X, P.X), (std::min)(Min.Y, P.Y), (std::min)(Min.Z, P.Z) };
	Max = { (std::max)(Max.X, P.X), (std::max)(Max.Y, P.Y), (std::max)(Max.Z, P.Z) };
}

// UE 5.6 NaniteBuilder/Private/Cluster.cpp:911-948. Measure distances from the
// actual stored center, in binary64 so finite binary32 endpoints cannot overflow.
inline FBounds Measure(const FCluster& Cluster)
{
	FBounds B;
	B.Min = B.Max = Cluster.Vertices.front().Position;
	for (const auto& Vertex : Cluster.Vertices) Include(B.Min, B.Max, Vertex.Position);
	const auto Mid = [](double A, double C) { return static_cast<float>((A + C) * 0.5); };
	B.Center = { Mid(B.Min.X, B.Max.X), Mid(B.Min.Y, B.Max.Y), Mid(B.Min.Z, B.Max.Z) };
	double Radius2 = 0;
	double Edge2 = 0;
	for (const auto& Vertex : Cluster.Vertices)
		Radius2 = (std::max)(Radius2, (Wide(Vertex.Position) - Wide(B.Center)).LengthSquared());
	for (const auto& T : Cluster.Triangles)
	{
		const auto Point = [&](U32 Corner) { return Wide(Cluster.Vertices[T.Indices[Corner]].Position); };
		for (U32 I = 0; I < 3; ++I)
			Edge2 = (std::max)(Edge2, (Point(I) - Point((I + 1) % 3)).LengthSquared());
		B.SurfaceArea += 0.5 * std::sqrt(AreaSquared4(Point(0), Point(1), Point(2)));
	}
	const auto Outward = [](double Squared)
	{
		return Squared > 0 ? std::nextafter(std::sqrt(Squared), (std::numeric_limits<double>::infinity)()) : 0.0;
	};
	B.Radius = Outward(Radius2);
	B.MaxEdgeLength = Outward(Edge2);
	return B;
}

struct FFace
{
	U32 Section = 0;
	U32 Source = 0;
	std::array<U32, 3> Vertices{}; // Flat source attribute indices.
	bool bDegenerate = false;
	FPoint Center{};
	U32 Morton = 0;
};

struct FLink
{
	U32 Group = KNone;
	U32 Side = 0;
	U32 Next = KNone;
	U32 Prev = KNone;
};

struct FGroup
{
	U32 Head[2]{ KNone, KNone };
	U32 Total[2]{};
	U32 Local[2]{};
};

struct FTopology
{
	std::vector<U32> PositionIds;
	std::vector<U32> FirstVertex;
	std::vector<FFace> Faces;
	std::vector<FLink> Links;
	std::vector<FGroup> Groups;
	U32 PositionCount = 0;

	// Sort exact positions once. Signed zero belongs to one position class,
	// while the individual attribute records keep their input bytes.
	void Positions(const FInput& Input, const FDirectory& Dir, FVec3& Min, FVec3& Max)
	{
		struct FEntry
		{
			FVec3 P;
			U32 Index;
		};
		std::vector<FEntry> Order;
		Order.reserve(Dir.VertexCount);
		Min = Max = Input.Sections.front().Geometry->Positions.front();
		for (const auto& Section : Input.Sections)
		{
			FirstVertex.push_back(static_cast<U32>(Order.size()));
			for (const auto& P : Section.Geometry->Positions)
			{
				Include(Min, Max, P);
				Order.push_back({ P, static_cast<U32>(Order.size()) });
			}
		}
		const auto Key = [](FVec3 P) { return std::tuple(P.X, P.Y, P.Z); };
		std::sort(Order.begin(), Order.end(), [&](const FEntry& A, const FEntry& B)
		{
			return Key(A.P) < Key(B.P);
		});
		PositionIds.resize(Order.size());
		for (std::size_t I = 0; I < Order.size(); ++I)
		{
			if (!I || Key(Order[I].P) != Key(Order[I - 1].P)) ++PositionCount;
			PositionIds[Order[I].Index] = PositionCount - 1;
		}
	}

	// Build two incidence lists per undirected edge. A high-valence edge
	// takes one link per corner, even when it represents O(valence^2) pairs.
	void Edges()
	{
		struct FEntry
		{
			U32 Low, High, Edge;
		};
		std::vector<FEntry> Order;
		Links.resize(Faces.size() * 3);
		Order.reserve(Links.size());
		for (U32 I = 0; I < Faces.size(); ++I)
		{
			const auto& T = Faces[I];
			if (T.bDegenerate) continue;
			for (U32 C = 0; C < 3; ++C)
			{
				const U32 A = PositionIds[T.Vertices[C]];
				const U32 B = PositionIds[T.Vertices[(C + 1) % 3]];
				const U32 Edge = I * 3 + C;
				Links[Edge].Side = A > B ? 1u : 0u;
				Order.push_back({ (std::min)(A, B), (std::max)(A, B), Edge });
			}
		}
		std::sort(Order.begin(), Order.end(), [](const FEntry& A, const FEntry& B)
		{
			return std::tie(A.Low, A.High, A.Edge) < std::tie(B.Low, B.High, B.Edge);
		});
		Groups.reserve(Order.size() / 2);
		for (std::size_t I = Order.size(); I > 0; --I)
		{
			const auto& E = Order[I - 1];
			if (I == Order.size() || E.Low != Order[I].Low || E.High != Order[I].High)
				Groups.emplace_back();
			auto& Link = Links[E.Edge];
			Link.Group = static_cast<U32>(Groups.size() - 1);
			auto& Group = Groups.back();
			auto& Head = Group.Head[Link.Side];
			if (Head != KNone) Links[Head].Prev = E.Edge;
			Link.Next = Head;
			Head = E.Edge;
			++Group.Total[Link.Side];
		}
	}

	bool Initialize(const FInput& Input, const FDirectory& Dir)
	{
		FVec3 Min{}, Max{};
		Positions(Input, Dir, Min, Max);
		const FPoint Span = Wide(Max) - Wide(Min);
		const double Longest = (std::max)({ Span.X, Span.Y, Span.Z });
		// UE 5.6 GraphPartitioner.h:83-106. Work relative to Min to
		// avoid loss of low bits on translated meshes; a point has code 0.
		const auto Axis = [Longest](double C)
		{
			return Longest > 0 ? static_cast<U32>(C / Longest * 1023.0) : 0u;
		};
		Faces.reserve(Dir.TriangleCount);
		for (U32 S = 0; S < Dir.Sections.size(); ++S)
		{
			const auto& G = *Input.Sections[S].Geometry;
			for (U32 I = 0; I < Dir.Sections[S].TriangleCount; ++I)
			{
				auto& Face = Faces.emplace_back();
				Face.Section = S;
				Face.Source = I;
				FPoint P[3]{};
				for (U32 C = 0; C < 3; ++C)
				{
					const auto V = G.Indices[I * 3 + C];
					Face.Vertices[C] = FirstVertex[S] + V;
					P[C] = Wide(G.Positions[V]);
				}
				Face.bDegenerate = AreaSquared4(P[0], P[1], P[2]) == 0;
				for (const auto V : P)
				{
					const auto D = V - Wide(Min);
					Face.Center.X += D.X / 3.0;
					Face.Center.Y += D.Y / 3.0;
					Face.Center.Z += D.Z / 3.0;
				}
				if (!BinaryData::EncodeMorton3D(Axis(Face.Center.X), Axis(Face.Center.Y),
					Axis(Face.Center.Z), Face.Morton)) return false;
			}
		}
		Edges();
		return true;
	}

	[[nodiscard]] FEdge Counts(const FLink& Link) const
	{
		if (Link.Group == KNone) return {};
		const auto& G = Groups[Link.Group];
		const U32 Other = 1 - Link.Side;
		return { G.Total[0] + G.Total[1], G.Total[Other], G.Total[Other] - G.Local[Other] };
	}

	// Remove one assigned edge in O(1). The opposite head remains a
	// deterministic representative of unassigned neighbors for the frontier.
	void Consume(U32 Index, std::vector<U32>& Frontier)
	{
		const auto& L = Links[Index];
		if (L.Group == KNone) return;
		auto& G = Groups[L.Group];
		if (L.Prev == KNone) G.Head[L.Side] = L.Next;
		else Links[L.Prev].Next = L.Next;
		if (L.Next != KNone) Links[L.Next].Prev = L.Prev;
		if (++G.Local[L.Side] == 1 && G.Head[1 - L.Side] != KNone) Frontier.push_back(Index);
	}

	void ClearLocal(U32 Face)
	{
		for (U32 C = 0; C < 3; ++C)
		{
			const auto& L = Links[Face * 3 + C];
			if (L.Group != KNone) Groups[L.Group].Local[L.Side] = 0;
		}
	}
};

inline FVertex ReadVertex(const FInput& Input, U32 Section, U32 V, U32 PositionId)
{
	const auto& G = *Input.Sections[Section].Geometry;
	FVertex Vertex;
	Vertex.SectionIndex = Section;
	Vertex.SourceVertex = V;
	Vertex.PositionId = PositionId;
	Vertex.Position = G.Positions[V];
	if (!G.Normals.empty()) Vertex.Normal = G.Normals[V];
	if (!G.Tangents.empty()) Vertex.Tangent = G.Tangents[V];
	if (!G.UV0.empty()) Vertex.Uv0 = G.UV0[V];
	for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
		if (G.AuxSlots[I].IsPopulated()) Vertex.Aux[I] = G.AuxSlots[I].Values[V];
	return Vertex;
}

// Morton order groups the leaves, but the nearest surviving centroid is
// chosen by true squared distance. One 32-bit activity mask per leaf.
// Bounds refit on removal. The earliest surviving rank is also a lower
// bound on the tie-break, including for arbitrarily many coincident faces.
class FSeedIndex
{
	struct FNode
	{
		FPoint Min{}, Max{};
		U32 First = KNone;
		U32 Mask = 0;

		[[nodiscard]] double LowerBound(FPoint P) const
		{
			const auto Gap = [](double V, double Lo, double Hi)
			{
				return V < Lo ? Lo - V : V > Hi ? V - Hi : 0.0;
			};
			return FPoint{ Gap(P.X, Min.X, Max.X), Gap(P.Y, Min.Y, Max.Y), Gap(P.Z, Min.Z, Max.Z) }.LengthSquared();
		}

		void Extend(FPoint P)
		{
			Min = { (std::min)(Min.X, P.X), (std::min)(Min.Y, P.Y), (std::min)(Min.Z, P.Z) };
			Max = { (std::max)(Max.X, P.X), (std::max)(Max.Y, P.Y), (std::max)(Max.Z, P.Z) };
		}
	};

	static constexpr U32 KBlock = std::numeric_limits<U32>::digits;
	const std::vector<FFace>& Faces;
	std::vector<U32> Order;
	std::vector<U32> Rank;
	U32 LeafBase;
	std::vector<FNode> Nodes;

	void RefitLeaf(U32 I)
	{
		auto& Leaf = Nodes[I];
		Leaf.First = KNone;
		const U32 Base = (I - LeafBase) * KBlock;
		for (U32 Bits = Leaf.Mask; Bits; Bits &= Bits - 1)
		{
			const U32 R = Base + static_cast<U32>(std::countr_zero(Bits));
			const auto Point = Faces[Order[R]].Center;
			if (Leaf.First == KNone)
			{
				Leaf.First = R;
				Leaf.Min = Leaf.Max = Point;
			}
			else Leaf.Extend(Point);
		}
	}

	void RefitParent(U32 I)
	{
		auto& Node = Nodes[I];
		const auto& Left = Nodes[I * 2];
		const auto& Right = Nodes[I * 2 + 1];
		Node = Left.First != KNone ? Left : Right;
		if (Left.First != KNone && Right.First != KNone)
		{
			Node.Extend(Right.Min);
			Node.Extend(Right.Max);
		}
	}

	using FKey = std::pair<double, U32>;

	void Search(U32 I, FPoint P, U32 Exclude, FKey& Best) const
	{
		if (I >= LeafBase)
		{
			const U32 Base = (I - LeafBase) * KBlock;
			for (U32 Bits = Nodes[I].Mask; Bits; Bits &= Bits - 1)
			{
				const U32 R = Base + static_cast<U32>(std::countr_zero(Bits));
				const U32 T = Order[R];
				if (T != Exclude) Best = (std::min)(Best, FKey{ (Faces[T].Center - P).LengthSquared(), R });
			}
			return;
		}
		const auto Key = [&](U32 Child)
		{
			const auto& N = Nodes[Child];
			return FKey{ N.First == KNone ? (std::numeric_limits<double>::infinity)() : N.LowerBound(P), N.First };
		};
		U32 A = I * 2, B = A + 1;
		auto KA = Key(A), KB = Key(B);
		if (KB < KA)
		{
			std::swap(KA, KB);
			std::swap(A, B);
		}
		if (KA < Best) Search(A, P, Exclude, Best);
		if (KB < Best) Search(B, P, Exclude, Best);
	}

public:
	explicit FSeedIndex(const std::vector<FFace>& InFaces)
		: Faces(InFaces), Order(Faces.size()), Rank(Faces.size()),
		LeafBase(std::bit_ceil((static_cast<U32>(Order.size()) + KBlock - 1) / KBlock)), Nodes(LeafBase * 2)
	{
		for (U32 I = 0; I < Order.size(); ++I) Order[I] = I;
		std::sort(Order.begin(), Order.end(), [&](U32 A, U32 B)
		{
			return std::tie(Faces[A].Morton, A) < std::tie(Faces[B].Morton, B);
		});
		for (U32 I = 0; I < Order.size(); ++I)
		{
			Rank[Order[I]] = I;
			Nodes[LeafBase + I / KBlock].Mask |= 1u << (I % KBlock);
		}
		for (U32 I = LeafBase; I < Nodes.size(); ++I) RefitLeaf(I);
		for (U32 I = LeafBase - 1; I; --I) RefitParent(I);
	}

	void Remove(U32 T)
	{
		const U32 R = Rank[T];
		U32 I = LeafBase + R / KBlock;
		Nodes[I].Mask &= ~(1u << (R % KBlock));
		RefitLeaf(I);
		for (I /= 2; I; I /= 2) RefitParent(I);
	}

	[[nodiscard]] U32 First() const
	{
		return Nodes[1].First == KNone ? KNone : Order[Nodes[1].First];
	}

	[[nodiscard]] U32 Nearest(FPoint P, U32 Exclude = KNone) const
	{
		FKey Best{ (std::numeric_limits<double>::infinity)(), KNone };
		Search(1, P, Exclude, Best);
		return Best.second == KNone ? KNone : Order[Best.second];
	}
};

// Constrained meshlet region growth. Prefer closing true shared edges, then
// reuse attribute vertices and minimize spatial spread. Stable ties use the
// Morton code and source order. No synthetic edge is added between islands.
class FPartition
{
public:
	FPartition(const FInput& In, FTopology& Graph)
		: Input(In), Topology(Graph), LocalIndex(Graph.PositionIds.size(), KNone),
		Seeds(Graph.Faces)
	{
		Frontier.reserve(Input.Settings.MaxTriangles * 3);
		Members.reserve(Input.Settings.MaxTriangles);
		Materials.reserve(Input.Settings.MaxMaterials);
	}

	[[nodiscard]] bool Next(FCluster& Out)
	{
		if (Seeds.First() == KNone) return false;
		Out.Vertices.clear();
		Out.Triangles.clear();
		Frontier.clear();
		Members.clear();
		Materials.clear();
		Sum = {};
		while (Members.size() < Input.Settings.MaxTriangles)
		{
			U32 Chosen = Neighbor(Out);
			if (Chosen == KNone)
			{
				Chosen = Members.empty() ? Seeds.First() : Seeds.Nearest(CenterOfMass());
				if (Chosen == KNone || !Fits(Out, Chosen, NewVertices(Chosen))
					|| (!Members.empty() && !Local(Out, Chosen))) break;
			}
			Add(Out, Chosen);
		}

		for (std::size_t I = 0; I < Members.size(); ++I)
		{
			const U32 T = Members[I];
			for (U32 C = 0; C < 3; ++C)
			{
				Out.Triangles[I].Edges[C] = Topology.Counts(Topology.Links[T * 3 + C]);
				LocalIndex[Topology.Faces[T].Vertices[C]] = KNone;
			}
		}
		for (U32 T : Members) Topology.ClearLocal(T);
		Out.Bounds = Measure(Out);
		return true;
	}

private:
	const FInput& Input;
	FTopology& Topology;
	std::vector<U32> LocalIndex;
	FSeedIndex Seeds;
	FVec3 RegionMin{}, RegionMax{};
	std::vector<U32> Frontier;
	std::vector<U32> Members;
	std::vector<U32> Materials;
	FPoint Sum{};

	FPoint CenterOfMass() const
	{
		const double N = static_cast<double>(Members.size());
		return { Sum.X / N, Sum.Y / N, Sum.Z / N };
	}

	bool IsIsolated(U32 Face) const
	{
		for (U32 C = 0; C < 3; ++C)
		{
			const auto& L = Topology.Links[Face * 3 + C];
			if (L.Group != KNone && Topology.Groups[L.Group].Total[1 - L.Side]) return false;
		}
		return true;
	}

	// The squared extent proxy follows UE 5.6 BVHCluster.h:72-147.
	// Estimate a full cluster's footprint from the occupied region and its
	// observed vertex reuse. A distant island need not fill the last slots.
	bool Local(const FCluster& Out, U32 T) const
	{
		const auto& Face = Topology.Faces[T];
		const auto& G = *Input.Sections[Face.Section].Geometry;
		const auto At = [&](U32 I) { return G.Positions[Face.Vertices[I] - Topology.FirstVertex[Face.Section]]; };
		FVec3 Lo = At(0), Hi = Lo;
		Include(Lo, Hi, At(1));
		Include(Lo, Hi, At(2));
		const double Extra = (Wide(Hi) - Wide(Lo)).LengthSquared();
		Include(Lo, Hi, RegionMin);
		Include(Lo, Hi, RegionMax);
		const auto Extent2 = (Wide(Hi) - Wide(Lo)).LengthSquared();
		const double Area = (Wide(RegionMax) - Wide(RegionMin)).LengthSquared();
		const double CapacityScale = (std::min)(
			static_cast<double>(Input.Settings.MaxTriangles) / static_cast<double>(Members.size()),
			static_cast<double>(Input.Settings.MaxVertices) / static_cast<double>(Out.Vertices.size()));
		if (Extent2 <= Area * CapacityScale + Extra) return true;
		// A lone triangle's size cannot describe the density of sparse
		// disconnected points. Estimate spacing from another local neighbor.
		if (Members.size() != 1 || !IsIsolated(Members.front()) || !IsIsolated(T)) return false;
		const auto NextFace = Seeds.Nearest(Face.Center, T);
		if (NextFace == KNone) return false;
		const double Spacing2 = (Topology.Faces[NextFace].Center - Face.Center).LengthSquared();
		return Extent2 <= Spacing2 * CapacityScale + Extra;
	}

	U32 NewVertices(U32 T) const
	{
		const auto& V = Topology.Faces[T].Vertices;
		return (LocalIndex[V[0]] == KNone ? 1u : 0u)
			+ (V[1] != V[0] && LocalIndex[V[1]] == KNone ? 1u : 0u)
			+ (V[2] != V[0] && V[2] != V[1] && LocalIndex[V[2]] == KNone ? 1u : 0u);
	}

	bool HasMaterial(U32 Slot) const
	{
		return std::find(Materials.begin(), Materials.end(), Slot) != Materials.end();
	}

	bool Fits(const FCluster& Out, U32 T, U32 Added) const
	{
		return Out.Vertices.size() + Added <= Input.Settings.MaxVertices
			&& (Materials.size() < Input.Settings.MaxMaterials
				|| HasMaterial(Input.Sections[Topology.Faces[T].Section].MaterialSlotIndex));
	}

	U32 Neighbor(const FCluster& Out)
	{
		if (Frontier.empty()) return KNone;
		const auto Center = CenterOfMass();
		std::tuple<U32, U32, double, U32, U32> Best{};
		U32 Chosen = KNone;
		std::size_t Count = 0;
		for (U32 Index : Frontier)
		{
			const auto& L = Topology.Links[Index];
			const U32 Head = Topology.Groups[L.Group].Head[1 - L.Side];
			if (Head == KNone) continue;
			Frontier[Count++] = Index;
			const U32 T = Head / 3;
			const U32 Added = NewVertices(T);
			if (!Fits(Out, T, Added)) continue;
			const auto& Face = Topology.Faces[T];
			U32 Open = 0;
			for (U32 C = 0; C < 3; ++C)
			{
				const auto& Candidate = Topology.Links[T * 3 + C];
				if (!Topology.Groups[Candidate.Group].Local[1 - Candidate.Side]) ++Open;
			}
			const auto Rank = std::tuple(Open, Added, (Face.Center - Center).LengthSquared(), Face.Morton, T);
			if (Chosen == KNone || Rank < Best)
			{
				Chosen = T;
				Best = Rank;
			}
		}
		Frontier.resize(Count);
		return Chosen;
	}

	void Add(FCluster& Out, U32 T)
	{
		const auto& Face = Topology.Faces[T];
		Seeds.Remove(T);
		Members.push_back(T);
		const U32 Slot = Input.Sections[Face.Section].MaterialSlotIndex;
		if (!HasMaterial(Slot)) Materials.push_back(Slot);
		Sum.X += Face.Center.X;
		Sum.Y += Face.Center.Y;
		Sum.Z += Face.Center.Z;
		auto& Tri = Out.Triangles.emplace_back();
		Tri.SectionIndex = Face.Section;
		Tri.SourceTriangle = Face.Source;
		Tri.bDegenerate = Face.bDegenerate;
		for (U32 C = 0; C < 3; ++C)
		{
			const U32 V = Face.Vertices[C];
			if (LocalIndex[V] == KNone)
			{
				LocalIndex[V] = static_cast<U32>(Out.Vertices.size());
				Out.Vertices.push_back(ReadVertex(Input, Face.Section,
					V - Topology.FirstVertex[Face.Section], Topology.PositionIds[V]));
				const auto P = Out.Vertices.back().Position;
				if (Out.Vertices.size() == 1) RegionMin = RegionMax = P;
				else Include(RegionMin, RegionMax, P);
			}
			Tri.Indices[C] = LocalIndex[V];
			Topology.Consume(T * 3 + C, Frontier);
		}
	}
};

} // namespace Maho::GeometryBuilder::Detail
