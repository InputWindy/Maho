/// Group-local half-edge incidence, contractions and provenance.
#pragma once

#include <GeometryBuilder/GeometrySimplify.h>
#include <GeometryBuilder/GeometrySimplifyQuadric.h>

#include <algorithm>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Maho::GeometryBuilder::Hierarchy::Reduction
{

// Corner IDs are dense and stable from import to compaction. Each live
// position owns its incident corners and unique outgoing/incoming spokes.
inline U32 Next(U32 C) { return C % 3 == 2 ? C - 2 : C + 1; }
inline U32 Prev(U32 C) { return C % 3 == 0 ? C + 2 : C - 1; }
inline auto Key(FVec3 V) { return std::tuple(V.X, V.Y, V.Z); }

inline bool Equal(const FVertex& A, const FVertex& B)
{
	return A.SectionIndex == B.SectionIndex
		&& !std::memcmp(&A.Position, &B.Position, sizeof(A.Position))
		&& !std::memcmp(&A.Normal, &B.Normal, sizeof(A.Normal))
		&& !std::memcmp(&A.Tangent, &B.Tangent, sizeof(A.Tangent))
		&& !std::memcmp(&A.Uv0, &B.Uv0, sizeof(A.Uv0))
		&& !std::memcmp(A.Aux.data(), B.Aux.data(), sizeof(A.Aux));
}

struct FSpoke
{
	U32 Other;
	U32 Out = None;  // local corner of the face traversing this -> Other
	U32 In = None;   // local corner of the face traversing Other -> this
	bool Seam = false;
	bool Open() const { return Out == None || In == None; }
};

struct FNode
{
	FVec3 Position{};
	U32 Id{};
	bool Locked{}, Open{}, Pinned{}, SplitUv{}, MultiSection{}, Invalid{};
	U32 Revision = 0;
	std::vector<U32> Corners;
	std::vector<FSpoke> Spokes;

	FSpoke* Find(U32 Other)
	{
		for (auto& E : Spokes) if (E.Other == Other) return &E;
		return nullptr;
	}
};

struct FFace
{
	FVertex V[3];
	U32 Nodes[3];
	bool Degenerate{}, Usable{}, Removed{};
	// A fallback-deleted face (UE 5.6 MeshSimplify.cpp:1032-1056) never
	// enters the topology: its vertices, spokes and positions are absent.
	bool Deleted{};
	double SignedUv{};
	FMetric Metric;
	U32 Row{};
	FWitness Link{};
};

struct FRow
{
	U32 Face, Parent;
	U32 Ends[2]{ None, None };
	U32 Wedge = None;
	bool Vanishes() const { return Ends[0] != None && Ends[1] != None; }
	U32 Corner() const { return Ends[0] == None ? Ends[1] : Ends[0]; }
};

struct FLine
{
	FVec Direction, Offset;
	double Weight;
};

struct FCandidate
{
	double Error, Length2;
	U32 A, B, RevisionA, RevisionB;
	bool operator<(const FCandidate& C) const
	{
		return std::tie(Error, Length2, A, B) > std::tie(C.Error, C.Length2, C.A, C.B);
	}
};

// UE 5.6 MeshSimplifier/Private/MeshSimplify.cpp:6-98,183-341,
// 572-700,943-1030. One priority queue per reduction. Updating the rings of
// both endpoints invalidates every queued pair touching them or a neighbor.
// The short-lived ring and wedge tables reuse storage between evaluations.
class FReducer
{
	const GeometryBuilder::FDirectory& Dir;
	FRejectionStats Stats;
	FPreserveAreaStats PreserveStats;
	FSimplifyOptions Options{};
	std::vector<FFace> Faces;
	std::vector<FNode> Nodes;
	std::vector<FWeights> Weights;
	std::map<std::tuple<float,float,float>, U32> Positions;
	std::priority_queue<FCandidate> Queue;
	std::vector<U32> RemovalOrder, Dirty;
	std::vector<FRow> Ring;
	std::vector<FWedge> Wedges, Moments;
	FWedge Chart;
	std::vector<FLine> Lines;
	std::vector<double> SectionArea, SectionAreaDelta;
	double Scale = 1;
	std::size_t Skipped = 0;

	U32 Node(U32 Corner) const { return Faces[Corner / 3].Nodes[Corner % 3]; }
	const FVertex& Vertex(U32 Corner) const { return Faces[Corner / 3].V[Corner % 3]; }

	bool Initialize(std::span<const FCluster> Children, std::span<const U32> Locks,
		std::span<const std::uint8_t> Skip)
	{
		Faces.clear();
		Nodes.clear();
		Weights.clear();
		Positions.clear();
		Queue = {};
		RemovalOrder.clear();
		Dirty.clear();
		Ring.clear();
		Wedges.clear();
		Moments.clear();
		Lines.clear();
		Stats = {};
		PreserveStats = {};
		SectionArea.assign(Dir.Sections.size(), 0.0);
		SectionAreaDelta.assign(Dir.Sections.size(), 0.0);
		ActiveWedges = 0;
		Scale = 1;
		Skipped = 0;
		std::size_t Total = 0;
		for (const auto& C : Children)
		{
			if (C.Triangles.empty() || C.Triangles.size() > UINT32_MAX / 3 - Total) return false;
			Total += C.Triangles.size();
		}
		if (!Total || Skip.size() != Total) return false;
		Faces.resize(Total);
		std::unordered_map<U32,U32> Local;
		double Area = 0;
		std::vector<double> AreaUv(Dir.Sections.size());
		std::vector<U32> Count(Dir.Sections.size());
		U32 Index = 0;
		for (const auto& Cluster : Children)
		{
			for (const auto& T : Cluster.Triangles)
			{
				if (T.SectionIndex >= Dir.Sections.size()) return false;
				auto& F = Faces[Index];
				for (U32 J = 0; J < 3; ++J)
				{
					if (T.Indices[J] >= Cluster.Vertices.size()) return false;
					const auto& V = Cluster.Vertices[T.Indices[J]];
					if (V.SectionIndex != T.SectionIndex || !Leaf::Finite(V.Position)
						|| !Leaf::Finite(V.Normal) || !Leaf::Finite(V.Uv0)
						|| !Leaf::Finite(V.Tangent) || !Leaf::Finite(V.Aux)) return false;
					F.V[J] = V;
				}
				const FVec Normal2 = Normal(F.V[0].Position, F.V[1].Position, F.V[2].Position);
				F.Degenerate = Normal2.Size2() == 0;
				if (T.bDegenerate != F.Degenerate) return false;
				const double FaceArea = std::sqrt(Normal2.Size2()) * 0.5;
				if (Skip[Index])
				{
					// Fallback-deleted faces keep their source corners for anchor
					// selection but contribute no nodes, spokes or position.
					F.Removed = true;
					F.Deleted = true;
					++Skipped;
					++Index;
					continue;
				}
				SectionArea[T.SectionIndex] += FaceArea;
				for (U32 J = 0; J < 3; ++J)
				{
					const auto& V = F.V[J];
					const auto [It, New] = Local.try_emplace(V.PositionId, static_cast<U32>(Nodes.size()));
					const U32 N = It->second;
					if (New)
					{
						auto& P = Nodes.emplace_back();
						P.Id = V.PositionId;
						P.Position = V.Position;
						if (!Positions.emplace(Key(V.Position), N).second) return false;
					}
					else if (Key(Nodes[N].Position) != Key(V.Position)) return false;
					F.Nodes[J] = N;
					Nodes[N].Corners.push_back(Index*3 + J);
				}
				F.Metric.UnitNormal = Normal2;
				Area += FaceArea;
				F.SignedUv = UvArea2(F.V[0].Uv0, F.V[1].Uv0, F.V[2].Uv0);
				AreaUv[T.SectionIndex] += std::abs(F.SignedUv) * 0.5;
				++Count[T.SectionIndex];
				++Index;
			}
		}
		for (U32 Id : Locks)
		{
			auto It = Local.find(Id);
			if (It != Local.end()) Nodes[It->second].Locked = true;
		}
		// NaniteBuilder/Private/Cluster.cpp:463-482. Local binary64 allows
		// lossless exponent scaling even for subnormal binary32 input.
		if (Area > 0) Scale = std::ldexp(1.0, -2 - std::ilogb(std::sqrt(Area / (Faces.size() - Skipped))));
		Weights.resize(Dir.Sections.size());
		for (U32 I = 0; I < Count.size(); ++I)
		{
			if (!Count[I]) continue;
			if (!Leaf::Valid(Dir.Sections[I])) return false;
			Weights[I].Set(Dir.Sections[I], AreaUv[I] / Count[I]);
		}
		for (auto& F : Faces)
			if (!F.Deleted)
				F.Usable = F.Metric.Build(F.V, F.Metric.UnitNormal, Scale, Weights[F.V[0].SectionIndex]);
		return true;
	}

	// Verify the vertex link is one oriented cycle or one boundary chain.
	// Preserve conflicting orientation, multiple fans, coincident faces
	// and degenerates exactly by leaving those stars out of contractions.
	void Refresh(U32 N)
	{
		auto& P = Nodes[N];
		++P.Revision;
		P.Spokes.clear();
		P.Open = P.MultiSection = P.SplitUv = false;
		P.Pinned = P.Locked;
		P.Invalid = true;
		if (P.Corners.empty()) return;
		const auto& First = Vertex(P.Corners.front());
		for (U32 C : P.Corners)
		{
			if (Faces[C/3].Degenerate) return;
			if (Vertex(C).SectionIndex != First.SectionIndex) P.MultiSection = true;
			for (U32 Other : { Node(Next(C)), Node(Prev(C)) })
			{
				auto* Spoke = P.Find(Other);
				if (!Spoke) Spoke = &P.Spokes.emplace_back(FSpoke{ Other });
				auto& Slot = Other == Node(Next(C)) ? Spoke->Out : Spoke->In;
				if (Slot != None) return;
				Slot = C;
			}
		}
		U32 Start = None, End = None;
		for (auto& E : P.Spokes)
		{
			if (E.Open())
			{
				auto& Slot = E.In == None ? Start : End;
				if (Slot != None) return;
				Slot = E.In == None ? E.Out : E.In;
			}
			else
			{
				if (Node(Prev(E.Out)) == Node(Next(E.In))) return;
				const bool Mirror = (Faces[E.Out/3].SignedUv < 0) != (Faces[E.In/3].SignedUv < 0);
				E.Seam = Mirror || !Equal(Vertex(E.Out), Vertex(E.In))
					|| !Equal(Vertex(Next(E.Out)), Vertex(Prev(E.In)));
				// A chart break permits only a one-to-one correspondence
				// along the seam. A mirror alone splits the frame wedge.
				const auto U = Vertex(E.Out).Uv0, V = Vertex(E.In).Uv0;
				if (U.X != V.X || U.Y != V.Y) P.SplitUv = true;
			}
		}
		if ((Start == None) != (End == None)) return;
		P.Open = Start != None;
		// UE 5.6 MeshSimplify.cpp:117-181: an open boundary is never pinned
		// by its UV silhouette. Constrain() applies its edge line quadric and
		// Candidate() keeps the open endpoint as the survivor.
		if (!P.Open) Start = P.Corners.front();

		U32 C = Start;
		std::size_t Visited = 0;
		do
		{
			++Visited;
			C = P.Find(Node(Prev(C)))->Out;
		} while (C != Start && C != None && Visited < P.Corners.size());
		if (Visited != P.Corners.size() || C != (P.Open ? None : Start)) return;
		P.Pinned |= P.MultiSection;
		P.Invalid = false;
	}

	U32 Root(U32 I)
	{
		while (Ring[I].Parent != I)
		{
			Ring[I].Parent = Ring[Ring[I].Parent].Parent;
			I = Ring[I].Parent;
		}
		return I;
	}

	void Join(const FNode& P)
	{
		for (const auto& E : P.Spokes)
		{
			if (E.Open() || !Equal(Vertex(E.Out), Vertex(E.In))) continue;
			const U32 A = Root(Faces[E.In/3].Row), B = Root(Faces[E.Out/3].Row);
			Ring[B].Parent = A;
		}
	}

	void Gather(U32 A, U32 B)
	{
		Ring.clear();
		for (U32 I : { 0u, 1u })
		{
			for (U32 C : Nodes[I ? B : A].Corners)
			{
				auto& F = Faces[C/3];
				if (!I || (Node(Next(C)) != A && Node(Prev(C)) != A))
				{
					F.Row = static_cast<U32>(Ring.size());
					Ring.push_back({ C/3, F.Row });
				}
				Ring[F.Row].Ends[I] = C;
			}
		}
	}

	// The links of A and B must intersect precisely in the link of AB.
	// This includes the edge test (a tetrahedron cannot contract to two
	// opposite, overlapping triangles) and the boundary subcomplex.
	bool Link(U32 A, U32 B)
	{
		auto& P = Nodes[A];
		auto& Q = Nodes[B];
		const FSpoke* Pair = P.Find(B);
		if (!Pair || (!Pair->Open() && P.Open && Q.Open)) return false;
		U32 Opposite[2]{ None, None };
		if (Pair->Out != None) Opposite[0] = Node(Prev(Pair->Out));
		if (Pair->In != None) Opposite[1] = Node(Next(Pair->In));
		for (const auto& E : P.Spokes)
			if (E.Other != Opposite[0] && E.Other != Opposite[1] && Q.Find(E.Other)) return false;
		if (!Pair->Open())
		{
			auto Connects = [&](const FNode& X)
			{
				for (U32 C : X.Corners)
				{
					const auto L = Node(Next(C)), R = Node(Prev(C));
					if ((L == Opposite[0] && R == Opposite[1]) || (L == Opposite[1] && R == Opposite[0]))
						return true;
				}
				return false;
			};
			if (Connects(P) && Connects(Q)) return false;
		}
		else if (P.Spokes.size() == 2 && Q.Spokes.size() == 2) return false;
		return true;
	}

	// A disappearing face must retract onto a surviving edge of the same
	// section. Compose these maps in reverse contraction order at export.
	bool Retract()
	{
		for (const auto& Row : Ring)
		{
			if (!Row.Vanishes()) continue;
			auto& F = Faces[Row.Face];
			const U32 A = Row.Ends[0] % 3, B = Row.Ends[1] % 3, C = 3-A-B;
			bool Found = false;
			for (const auto& Target : Ring)
			{
				if (Target.Vanishes()) continue;
				const auto& G = Faces[Target.Face];
				if (G.V[0].SectionIndex != F.V[0].SectionIndex) continue;
				for (U32 I = 0; I < 3; ++I)
				{
					if (G.Nodes[I] != F.Nodes[C]) continue;
					F.Link.Triangle = Target.Face;
					F.Link.Corners[A] = F.Link.Corners[B] = Target.Corner() % 3;
					F.Link.Corners[C] = I;
					Found = true;
					break;
				}
				if (Found) break;
			}
			if (!Found) return false;
		}
		return true;
	}

	// MeshSimplifier/Private/MeshSimplify.cpp:117-181. Open edges
	// contribute once at full weight. Two opposite seam copies contribute
	// two halves of the same line metric, combined here per spoke.
	void Constrain(FQuadric& Q, const FNode& P, U32 Skip, FVec Offset)
	{
		for (const auto& E : P.Spokes)
		{
			if (E.Other == Skip || (!E.Open() && !E.Seam)) continue;
			const auto V = (Load(Nodes[E.Other].Position) - Load(P.Position)) * Scale;
			const double L = std::sqrt(V.Size2());
			const auto U = V * (1.0 / L);
			Lines.push_back({ U, Offset, 2 * L });
			Q.AddLine(U, Offset, 2 * L);
		}
	}

	static bool EqualField(const FVertex& A, const FVertex& B, U32 K)
	{
		if (A.SectionIndex != B.SectionIndex) return false;
		if (K == 0) return !std::memcmp(&A.Normal, &B.Normal, sizeof(A.Normal));
		// A tangent belongs to its normal plane. Equal tangent vectors
		// across two different normal classes cannot transfer a frame.
		// W=0 is also scoped to a normal plane: two absent tangents
		// must not spread a valid counterpart across a hard edge.
		if (K == 1) return !std::memcmp(&A.Tangent, &B.Tangent, sizeof(A.Tangent))
			&& !std::memcmp(&A.Normal, &B.Normal, sizeof(A.Normal));
		return !std::memcmp(&A.Aux[K-2], &B.Aux[K-2], sizeof(FVec4));
	}

	// A frame wedge may be split by any attribute discontinuity. Quotient
	// that partition per field before eliminating its scalar variables.
	// A mirrored chart cannot manufacture a normal seam, and a hard
	// normal boundary does not permit two different color samples.
	bool Fields()
	{
		const auto Id = [&](U32 I, U32 K) { return I * Bands + K; };
		const auto RootField = [&](U32 I, U32 K)
		{
			while (Wedges[I].Class[K] != I) I = Wedges[I].Class[K];
			return I;
		};
		if (Moments.size() < ActiveWedges * Bands) Moments.resize(ActiveWedges * Bands);
		for (U32 I = 0; I < ActiveWedges; ++I)
		{
			auto& W = Wedges[I];
			for (U32 K = 0; K < Bands; ++K)
			{
				W.Class[K] = I;
				auto& M = Moments[Id(I,K)];
				M.First[0] = M.First[1] = None;
				M.Area = 0;
			}
			for (U32 J = 0; J < I; ++J)
				for (U32 Side : { 0u, 1u })
				{
					const auto L = W.First[Side], R = Wedges[J].First[Side];
					if (L == None || R == None) continue;
					for (U32 K = 0; K < Bands; ++K)
						if (EqualField(Vertex(L), Vertex(R), K))
							Wedges[RootField(I,K)].Class[K] = RootField(J,K);
				}
		}
		for (U32 I = 0; I < ActiveWedges; ++I)
			for (U32 K = 0; K < Bands; ++K)
			{
				const U32 Owner = RootField(I,K);
				auto& M = Moments[Id(Owner,K)];
				for (U32 Side : { 0u, 1u })
				{
					const auto C = Wedges[I].First[Side];
					if (C == None) continue;
					if (M.First[Side] != None && !EqualField(Vertex(C), Vertex(M.First[Side]), K)) return false;
					M.First[Side] = C;
				}
			}
		// Resolve all representatives before turning them into moment indices.
		for (U32 I = 0; I < ActiveWedges; ++I)
			for (U32 K = 0; K < Bands; ++K) Wedges[I].Class[K] = RootField(I,K);
		for (U32 I = 0; I < ActiveWedges; ++I)
			for (U32 K = 0; K < Bands; ++K) Wedges[I].Class[K] = Id(Wedges[I].Class[K],K);
		return true;
	}

	bool Accumulate(FQuadric& Q, U32 A, U32 B, FVec Origin, FVec End)
	{
		Join(Nodes[A]);
		Join(Nodes[B]);
		if (Wedges.size() < Ring.size()) Wedges.resize(Ring.size());
		U32 Count = 0;
		Chart.Area = 0;
		for (U32 I = 0; I < Ring.size(); ++I)
		{
			auto& Row = Ring[I];
			const auto& F = Faces[Row.Face];
			if (!F.Usable) return false;
			auto& Index = Ring[Root(I)].Wedge;
			if (Index == None)
			{
				Index = Count++;
				Wedges[Index].Area = 0;
				Wedges[Index].First[0] = Wedges[Index].First[1] = None;
			}
			Row.Wedge = Index;
			auto& W = Wedges[Index];
			for (U32 J = 0; J < 2; ++J)
			{
				if (Row.Ends[J] == None) continue;
				if (W.First[J] != None && !Equal(Vertex(W.First[J]), Vertex(Row.Ends[J]))) return false;
				W.First[J] = Row.Ends[J];
			}
		}
		ActiveWedges = Count;
		if (ActiveWedges > 1 && !Fields()) return false;
		for (const auto& Row : Ring)
		{
			const auto& F = Faces[Row.Face];
			auto& W = Wedges[Row.Wedge];
			const FVec Offset = (Load(F.V[0].Position) - Origin) * Scale;
			const auto& M = F.Metric;
			const double D = -M.UnitNormal.Dot(Offset);
			Q.Add(M.UnitNormal, D, M.Area);
			Q.Volume = Q.Volume + M.UnitNormal * (2*M.Area);
			Q.VolumeRight -= D * (2*M.Area);
			// A hard normal or opposite tangent sign splits the frame,
			// not the UV value. Every movable endpoint has a single
			// continuous UV chart in one section. A seam contraction
			// uses existing per-side samples at its retained endpoint.
			const auto& Layout = Weights[F.V[0].SectionIndex];
			if (ActiveWedges == 1) W.Add(Q, M, 0, (std::min)(Layout.UvFirst, Layout.Count), Offset);
			else for (U32 J = 0; J < Layout.ActiveFields; ++J)
			{
				const auto& Field = Layout.Fields[J];
				Moments[W.Class[Field.Index]].Add(Q, M, Field.Begin, Field.End, Offset);
			}
			if (Layout.UvFirst != None && !Nodes[A].Pinned && !Nodes[A].SplitUv && !Nodes[B].SplitUv)
				Chart.Add(Q, M, Layout.UvFirst, Layout.Count, Offset);
		}
		Lines.clear();
		Constrain(Q, Nodes[A], None, {});
		Constrain(Q, Nodes[B], A, End);
		return true;
	}

	U32 ActiveWedges = 0;

	static bool SameUv(FVec2 U, FVec2 V) { return U.X == V.X && U.Y == V.Y; }

	static bool SameOrientation(double A, double B)
	{
		return (A > 0) == (B > 0) && (A < 0) == (B < 0);
	}

	// A UV class is independent of the normal/tangent split. The two
	// vanishing faces describe at most two correspondences B -> A.
	// Neither original endpoint may gain a split or lose a UV seam.
	struct FUvPairs
	{
		FVec2 From[2], To[2];
		U32 Count = 0;

		bool Add(FVec2 B, FVec2 A)
		{
			for (U32 I = 0; I < Count; ++I)
			{
				const bool MatchB = SameUv(From[I], B), MatchA = SameUv(To[I], A);
				if (MatchB || MatchA) return MatchB && MatchA;
			}
			if (Count == 2) return false;
			From[Count] = B;
			To[Count++] = A;
			return true;
		}

		bool Transfer(FVec2& B) const
		{
			for (U32 I = 0; I < Count; ++I)
				if (SameUv(From[I], B))
				{
					B = To[I];
					return true;
				}
			for (U32 I = 0; I < Count; ++I)
				if (SameUv(To[I], B)) return false;
			return true;
		}
	};

	bool FeasibleUv(FVec2 Uv) const
	{
		for (const auto& Row : Ring)
		{
			if (Row.Vanishes()) continue;
			const U32 C = Row.Corner();
			if (!SameOrientation(Faces[Row.Face].SignedUv,
				UvArea2(Uv, Vertex(Next(C)).Uv0, Vertex(Prev(C)).Uv0))) return false;
		}
		return true;
	}

	// The free chart term is Area * ||uv - mean||^2 plus a constant.
	// When the stored optimum reverses a face or departs a zero-area UV
	// line, compare the two exact endpoint samples in this same metric.
	// This preserves collapsed palette coordinates without an epsilon.
	bool SelectUv(FVec2& Uv) const
	{
		if (FeasibleUv(Uv)) return true;
		for (const auto& Row : Ring)
		{
			if (!Row.Vanishes()) continue;
			auto A = Vertex(Row.Ends[0]).Uv0, B = Vertex(Row.Ends[1]).Uv0;
			const auto Distance = [&](FVec2 V)
			{
				const double X = double(V.X) - Uv.X, Y = double(V.Y) - Uv.Y;
				return X*X + Y*Y;
			};
			if (Distance(B) < Distance(A)) std::swap(A,B);
			if (FeasibleUv(A)) Uv = A;
			else if (!SameUv(A,B) && FeasibleUv(B)) Uv = B;
			else return false;
			return true;
		}
		return false;
	}

	// MeshSimplifier/Private/Quadric.cpp:598-689. The nearest endpoint
	// supplies discrete fields only within its own connected wedge.
	bool Recover(U32 A, FVec3 Position, FVec X, FVec End, bool Fixed)
	{
		const U32 Nearest = X.Size2() <= (End - X).Size2() ? 0u : 1u;
		FVec2 Uv{};
		FUvPairs Pairs;
		if (Fixed)
		{
			for (const auto& Row : Ring)
				if (Row.Vanishes() && !Pairs.Add(Vertex(Row.Ends[1]).Uv0, Vertex(Row.Ends[0]).Uv0)) return false;
		}
		else if (Chart.Area > 0)
		{
			const auto& Layout = Weights[Vertex(Ring.front().Corner()).SectionIndex];
			const auto J = Layout.UvFirst;
			Uv = { static_cast<float>(Chart.Means[J].Eval(X) / Layout.Scalars[J].Weight),
				static_cast<float>(Chart.Means[J+1].Eval(X) / Layout.Scalars[J+1].Weight) };
			if (!Leaf::Finite(Uv) || !SelectUv(Uv)) return false;
		}
		for (U32 I = 0; I < ActiveWedges; ++I)
		{
			auto& W = Wedges[I];
			const U32 Source = W.First[Nearest] != None ? W.First[Nearest] : W.First[1-Nearest];
			auto& V = W.Vertex;
			V = Vertex(Source);
			V.PositionId = Nodes[A].Id;
			if (Fixed && W.First[0] != None) continue;
			V.Position = Position;
			const auto& Layout = Weights[V.SectionIndex];
			if (ActiveWedges > 1)
				for (U32 J = 0; J < Layout.ActiveFields; ++J)
				{
					const auto K = Layout.Fields[J].Index;
					const auto& M = Moments[W.Class[K]];
					const auto& Base = Vertex(M.First[Nearest] != None ? M.First[Nearest] : M.First[1-Nearest]);
					if (K == 0) V.Normal = Base.Normal;
					else if (K == 1) V.Tangent = Base.Tangent;
					else V.Aux[K-2] = Base.Aux[K-2];
				}
			if (Fixed)
			{
				if (!Pairs.Transfer(V.Uv0)) return false;
				// Either half of the frame can have changed as a result
				// of the correspondence. Locked corners bypass this path.
				if ((Dir.Sections[V.SectionIndex].StreamMask & 3u) == 3u
					&& !EqualField(V, Vertex(Source), 1)
					&& !Orthogonalize(V.Tangent, V.Normal)) return false;
				continue;
			}
			auto Values = Unpack(V);
			Values[7] = Uv.X;
			Values[8] = Uv.Y;
			for (U32 IField = 0; IField < Layout.ActiveFields; ++IField)
			{
				const auto& Field = Layout.Fields[IField];
				const auto& M = ActiveWedges == 1 ? W : Moments[W.Class[Field.Index]];
				for (U32 J = Field.Begin; J < Field.End; ++J)
				{
					const auto [K, Weight] = Layout.Scalars[J];
					const double Value = M.Means[J].Eval(X) / Weight;
					if (!(std::abs(Value) <= (std::numeric_limits<float>::max)())) return false;
					Values[K] = static_cast<float>(Value);
				}
			}
			if (!Correct(Dir.Sections[V.SectionIndex], Values, V)) return false;
		}
		return true;
	}

	// With A fixed, any surviving B-C half-edge to another locked position
	// C has to replace a vanishing A-C half-edge, bit for bit, in the same
	// orientation. Conversely each removed locked edge has a replacement.
	bool LockedEdges(U32 A, U32 B)
	{
		if (!Nodes[A].Locked) return true;
		for (const auto& E : Nodes[B].Spokes)
		{
			if (E.Other == A || !Nodes[E.Other].Locked) continue;
			const auto* Existing = Nodes[A].Find(E.Other);
			if (!Existing) return false;
			for (bool Forward : { true, false })
			{
				const U32 Old = Forward ? Existing->Out : Existing->In;
				const U32 Now = Forward ? E.Out : E.In;
				const bool Lost = Old != None && Ring[Faces[Old/3].Row].Vanishes();
				const bool Added = Now != None && !Ring[Faces[Now/3].Row].Vanishes();
				if (Lost != Added) return false;
				if (!Lost) continue;
				const auto& R = Ring[Faces[Now/3].Row];
				if (!Equal(Vertex(Old), Wedges[R.Wedge].Vertex)
					|| !Equal(Vertex(Forward ? Next(Old) : Prev(Old)),
						Vertex(Forward ? Next(Now) : Prev(Now)))) return false;
			}
		}
		return true;
	}

	// Evaluate the residuals at stored precision after direction correction.
	// Recheck winding, zero area, orientation in the UV chart and any
	// originally front-facing interpolated normal. A rejected trial leaves
	// all topology, corner values and published witnesses untouched.
	bool Evaluate(U32 A, U32 B, FVec Origin, FVec End, FVec Trial, bool Fixed, double& Error)
	{
		const auto Position = Fixed ? Nodes[A].Position : (Origin + Trial*(1/Scale)).Store();
		if (!Leaf::Finite(Position)) return false;
		const FVec X = (Load(Position) - Origin) * Scale;
		// UE 5.6 MeshSimplify.cpp:383-394,552-570 has no equal-area square
		// displacement rejection. The neighbor AABB test in Candidate() and
		// the per-triangle position normal check below replace the old
		// RingArea gate that stalled thin leaves and strips.
		if (!Recover(A, Position, X, End, Fixed))
		{
			++Stats.Attribute;
			return false;
		}
		if (!LockedEdges(A,B))
		{
			++Stats.Locked;
			return false;
		}
		double Cost = 0;
		for (const auto& L : Lines)
		{
			const FVec Delta = X - L.Offset;
			Cost += (Delta - L.Direction * Delta.Dot(L.Direction)).Size2() * L.Weight;
		}
		for (const auto& Row : Ring)
		{
			const auto& F = Faces[Row.Face];
			const auto& V = Wedges[Row.Wedge].Vertex;
			const auto& M = F.Metric;
			if (!Row.Vanishes())
			{
				const U32 C = Row.Corner();
				const auto& S = Vertex(Next(C));
				const auto& T = Vertex(Prev(C));
				const auto N = Normal(Position, S.Position, T.Position);
				if (!(N.Dot(M.UnitNormal) > 0))
				{
					++Stats.Fold;
					return false;
				}
				const auto Sum = Load(S.Normal) + Load(T.Normal);
				if (M.UnitNormal.Dot(Sum + Load(Vertex(C).Normal)) > 0
					&& N.Dot(Sum + Load(V.Normal)) <= 0)
				{
					++Stats.Fold;
					return false;
				}
				if (Fixed && !SameOrientation(F.SignedUv, UvArea2(V.Uv0, S.Uv0, T.Uv0)))
				{
					++Stats.Attribute;
					return false;
				}
			}
			const FVec Delta = (Load(Position) - Load(F.V[0].Position)) * Scale;
			const auto& Layout = Weights[V.SectionIndex];
			const auto Values = Unpack(V);
			const double Plane = M.UnitNormal.Dot(Delta);
			double Sum = Plane * Plane;
			for (U32 J = 0; J < Layout.Count; ++J)
			{
				const auto [K, Weight] = Layout.Scalars[J];
				const double Residual = M.Functions[J].Eval(Delta) - Values[K] * Weight;
				Sum += Residual * Residual;
			}
			Cost += Sum * M.Area;
		}
		if (!std::isfinite(Cost))
		{
			++Stats.Numerical;
			return false;
		}
		const auto It = Positions.find(Key(Position));
		if (It != Positions.end() && It->second != A && It->second != B)
		{
			++Stats.Topology;
			return false;
		}
		// MeshSimplifier/Private/MeshSimplify.h:70-71 and .cpp:288-291.
		const auto Degree = Nodes[A].Corners.size() + Nodes[B].Corners.size();
		Error = Cost + (Degree > 24 ? 0.5 * static_cast<double>(Degree - 24) : 0);
		return true;
	}

	bool Candidate(U32 A, U32 B, double& Error)
	{
		auto& P = Nodes[A];
		auto& Q = Nodes[B];
		if (P.Locked && Q.Locked)
		{
			++Stats.Locked;
			return false;
		}
		if (P.Invalid || Q.Invalid || !Link(A,B))
		{
			++Stats.Topology;
			return false;
		}
		if (Q.Pinned || (Q.Open && !P.Open))
		{
			if (Q.Locked) ++Stats.Locked;
			else if (Q.MultiSection) ++Stats.Material;
			else ++Stats.Attribute;
			return false;
		}
		Gather(A,B);
		for (const auto& Row : Ring)
		{
			if (Row.Vanishes())
			{
				const U32 Third = 3 - Row.Ends[0]%3 - Row.Ends[1]%3;
				if (Nodes[Faces[Row.Face].Nodes[Third]].Invalid)
				{
					++Stats.Topology;
					return false;
				}
			}
			if (!Faces[Row.Face].Usable)
			{
				++Stats.Numerical;
				return false;
			}
		}
		if (!Retract())
		{
			++Stats.Material;
			return false;
		}
		const FVec Origin = Load(P.Position);
		const FVec End = (Load(Q.Position) - Origin) * Scale;
		FQuadric Metric;
		if (!Accumulate(Metric, A, B, Origin, End))
		{
			++Stats.Attribute;
			return false;
		}
		if (P.Pinned || P.SplitUv || Q.SplitUv || (P.Open && !Q.Open))
			return Evaluate(A,B,Origin,End,{},true,Error);

		// MeshSimplifier/Private/MeshSimplify.cpp:383-460. Condition the
		// unconstrained solve with the actual neighborhood's bounding box.
		FVec3 Min = P.Position, Max = P.Position;
		for (const auto& Row : Ring)
			for (const auto& V : Faces[Row.Face].V) Leaf::Include(Min, Max, V.Position);
		const auto Lo = (Load(Min) - Origin) * Scale;
		const auto Hi = (Load(Max) - Origin) * Scale;
		const auto Accept = [&](FVec X)
		{
			if (!std::isfinite(X.Size2())) return false;
			const auto Closest = FVec{ std::clamp(X.X, Lo.X, Hi.X), std::clamp(X.Y, Lo.Y, Hi.Y),
				std::clamp(X.Z, Lo.Z, Hi.Z) };
			return (X - Closest).Size2() <= 4*(Hi - Lo).Size2() && Evaluate(A,B,Origin,End,X,false,Error);
		};
		FVec X{};
		return (Metric.Optimize<4>(X) && Accept(X)) || (Metric.Optimize<3>(X) && Accept(X))
			|| (Metric.Linear(End,X) && Accept(X)) || Accept(End * 0.5);
	}

	void Schedule(U32 A, U32 B)
	{
		const auto Rank = [&](U32 I)
		{
			const auto& P = Nodes[I];
			return std::tuple(!P.Locked, !P.MultiSection, !P.Pinned, !P.Open, !P.SplitUv, P.Id);
		};
		if (Rank(B) < Rank(A)) std::swap(A,B);
		double Error = 0;
		bool Valid = Candidate(A,B,Error);
		if ((Nodes[A].SplitUv || Nodes[B].SplitUv) && !Nodes[A].Pinned && !Nodes[B].Pinned
			&& Nodes[A].Open == Nodes[B].Open)
		{
			// Both orientations can have different admissible UV classes.
			double Other = 0;
			if (Candidate(B,A,Other) && (!Valid || Other < Error))
			{
				std::swap(A,B);
				Error = Other;
				Valid = true;
			}
		}
		if (!Valid) return;
		const double Length2 = (Load(Nodes[A].Position) - Load(Nodes[B].Position)).Size2();
		Queue.push({ Error, Length2, A, B, Nodes[A].Revision, Nodes[B].Revision });
	}

	void Commit(U32 A, U32 B)
	{
		++Stats.Collapses;
		// UE 5.6 MeshSimplify.cpp:659-678. Only committed contractions enter
		// the section area ledger; fallback deletions never do.
		for (const auto& Row : Ring)
		{
			const auto& F = Faces[Row.Face];
			if (F.Deleted) continue;
			const double OldArea = 0.5 * std::sqrt(Normal(F.V[0].Position, F.V[1].Position, F.V[2].Position).Size2());
			SectionArea[F.V[0].SectionIndex] -= OldArea;
			SectionAreaDelta[F.V[0].SectionIndex] -= OldArea;
		}
		auto& P = Nodes[A];
		auto& Q = Nodes[B];
		Positions.erase(Key(P.Position));
		Positions.erase(Key(Q.Position));
		P.Position = Wedges[0].Vertex.Position;
		Positions.emplace(Key(P.Position), A);
		Dirty.clear();
		Dirty.push_back(A);
		for (const auto& E : P.Spokes) if (E.Other != B) Dirty.push_back(E.Other);
		for (const auto& E : Q.Spokes) if (E.Other != A && !P.Find(E.Other)) Dirty.push_back(E.Other);
		P.Corners.clear();
		Q.Corners.clear();
		Q.Spokes.clear();
		++Q.Revision;
		for (const auto& Row : Ring)
		{
			auto& F = Faces[Row.Face];
			if (Row.Vanishes())
			{
				F.Removed = true;
				RemovalOrder.push_back(Row.Face);
				const U32 C = 3 - Row.Ends[0]%3 - Row.Ends[1]%3;
				auto& Corners = Nodes[F.Nodes[C]].Corners;
				Corners.erase(std::find(Corners.begin(), Corners.end(), Row.Face*3+C));
			}
			else
			{
				P.Corners.push_back(Row.Corner());
				const U32 C = Row.Corner() % 3;
				F.Nodes[C] = A;
				F.V[C] = Wedges[Row.Wedge].Vertex;
				const auto* V = F.V;
				F.SignedUv = UvArea2(V[0].Uv0, V[1].Uv0, V[2].Uv0);
				const FVec N = Normal(V[0].Position, V[1].Position, V[2].Position);
				F.Usable = F.Metric.Build(V, N, Scale, Weights[V[0].SectionIndex]);
			}
		}
		for (const auto& Row : Ring)
		{
			const auto& F = Faces[Row.Face];
			if (F.Deleted || F.Removed) continue;
			const double NewArea = 0.5 * std::sqrt(Normal(F.V[0].Position, F.V[1].Position, F.V[2].Position).Size2());
			SectionArea[F.V[0].SectionIndex] += NewArea;
			SectionAreaDelta[F.V[0].SectionIndex] += NewArea;
		}
		std::sort(Dirty.begin(), Dirty.end());
		for (U32 N : Dirty) Refresh(N);
		for (U32 N : Dirty)
			for (const auto& E : Nodes[N].Spokes)
				if (N < E.Other || !std::binary_search(Dirty.begin(), Dirty.end(), E.Other))
					Schedule(N, E.Other);
	}

	bool Export(FReduction& Out)
	{
		FReduction Result;
		Result.Stats = Stats;
		Result.PreserveArea = PreserveStats;
		Result.Mesh.Triangles.reserve(Faces.size() - RemovalOrder.size() - Skipped);
		Result.Witnesses.resize(Faces.size());
		std::vector<std::vector<U32>> ByPoint(Nodes.size());
		for (U32 I = 0; I < Faces.size(); ++I)
		{
			const auto& F = Faces[I];
			if (F.Removed) continue;
			Result.Witnesses[I] = { static_cast<U32>(Result.Mesh.Triangles.size()), {0,1,2} };
			auto& T = Result.Mesh.Triangles.emplace_back();
			T.SectionIndex = F.V[0].SectionIndex;
			T.SourceTriangle = None;
			T.bDegenerate = F.Degenerate;
			for (U32 J = 0; J < 3; ++J)
			{
				const auto& V = F.V[J];
				auto& Indices = ByPoint[F.Nodes[J]];
				auto& Vertices = Result.Mesh.Vertices;
				const auto It = std::find_if(Indices.begin(), Indices.end(),
					[&](U32 Idx) { return Equal(V, Vertices[Idx]); });
				if (It == Indices.end())
				{
					T.Indices[J] = static_cast<U32>(Vertices.size());
					Indices.push_back(T.Indices[J]);
					Vertices.push_back(V);
					Vertices.back().SourceVertex = None;
				}
				else T.Indices[J] = *It;
			}
		}
		for (auto It = RemovalOrder.rbegin(); It != RemovalOrder.rend(); ++It)
		{
			const auto& Link = Faces[*It].Link;
			const auto& Target = Result.Witnesses[Link.Triangle];
			auto& Witness = Result.Witnesses[*It];
			Witness.Triangle = Target.Triangle;
			for (U32 J = 0; J < 3; ++J) Witness.Corners[J] = Target.Corners[Link.Corners[J]];
		}
		if (Skipped)
		{
			// UE 5.6 MeshSimplify.cpp:1032-1056 removes faces once the queue
			// cannot reach the target. A Maho witness still needs a surviving
			// same-section anchor; take the nearest centroid deterministically.
			struct FAnchor
			{
				U32 Section{};
				U32 Face{};
				double X{}, Y{}, Z{};
			};
			std::vector<FAnchor> Anchors;
			Anchors.reserve(Result.Mesh.Triangles.size());
			for (U32 T = 0; T < Result.Mesh.Triangles.size(); ++T)
			{
				const auto& Tri = Result.Mesh.Triangles[T];
				FAnchor A;
				A.Section = Tri.SectionIndex;
				A.Face = T;
				for (U32 J = 0; J < 3; ++J)
				{
					const auto& P = Result.Mesh.Vertices[Tri.Indices[J]].Position;
					A.X += P.X / 3.0;
					A.Y += P.Y / 3.0;
					A.Z += P.Z / 3.0;
				}
				Anchors.push_back(A);
			}
			for (U32 I = 0; I < Faces.size(); ++I)
			{
				const auto& F = Faces[I];
				if (!F.Deleted) continue;
				double X = 0, Y = 0, Z = 0;
				for (U32 J = 0; J < 3; ++J)
				{
					X += F.V[J].Position.X / 3.0;
					Y += F.V[J].Position.Y / 3.0;
					Z += F.V[J].Position.Z / 3.0;
				}
				U32 Best = None;
				double BestDistance = 0;
				for (const auto& A : Anchors)
				{
					if (A.Section != F.V[0].SectionIndex) continue;
					const double DX = A.X - X, DY = A.Y - Y, DZ = A.Z - Z;
					const double Distance = DX*DX + DY*DY + DZ*DZ;
					if (Best == None || Distance < BestDistance)
					{
						Best = A.Face;
						BestDistance = Distance;
					}
				}
				if (Best == None) return false;
				const auto& Target = Result.Mesh.Triangles[Best];
				U32 Corner = 0;
				double CornerDistance = 0;
				for (U32 J = 0; J < 3; ++J)
				{
					const auto& P = Result.Mesh.Vertices[Target.Indices[J]].Position;
					const double DX = double(P.X) - X, DY = double(P.Y) - Y, DZ = double(P.Z) - Z;
					const double Distance = DX*DX + DY*DY + DZ*DZ;
					if (J == 0 || Distance < CornerDistance)
					{
						Corner = J;
						CornerDistance = Distance;
					}
				}
				auto& Witness = Result.Witnesses[I];
				Witness = {};
				Witness.Triangle = Best;
				Witness.Corners = { Corner, Corner, Corner };
				Witness.Deleted = true;
			}
		}
		Out = std::move(Result);
		return true;
	}

	// UE 5.6 MeshSimplify.cpp:1187-1320. A deterministic post-pass that
	// dilates the open boundary of the section with the largest net area
	// loss. Every trial is validated before any position is published; a
	// failure rolls the whole pass back. Nodes locked across groups never
	// move, preserving the exact SameBoundary certificate.
	void PreserveSurfaceArea()
	{
		PreserveStats = {};
		U32 DilateSection = None;
		double DilateSurfaceArea = 0;
		for (U32 I = 0; I < SectionAreaDelta.size(); ++I)
			if (SectionAreaDelta[I] < DilateSurfaceArea)
			{
				DilateSurfaceArea = SectionAreaDelta[I];
				DilateSection = I;
			}
		if (DilateSection == None) return;
		PreserveStats.AppliedSection = DilateSection;
		PreserveStats.AreaDelta = DilateSurfaceArea;

		using FDirectedEdge = std::tuple<float, float, float, float, float, float>;
		std::set<FDirectedEdge> Edges;
		for (const auto& F : Faces)
		{
			if (F.Removed || F.Degenerate) continue;
			for (U32 J = 0; J < 3; ++J)
			{
				const FVec3 A = F.V[J].Position;
				const FVec3 B = F.V[(J + 1) % 3].Position;
				Edges.emplace(A.X, A.Y, A.Z, B.X, B.Y, B.Z);
			}
		}

		double ThisArea = 0, Perimeter = 0;
		std::vector<FVec> EdgeNormals(Nodes.size(), FVec{ 0, 0, 0 });
		std::vector<double> EdgeWeights(Nodes.size(), 0.0);
		for (const auto& F : Faces)
		{
			if (F.Removed || F.Degenerate) continue;
			const FVec FaceNormal = Normal(F.V[0].Position, F.V[1].Position, F.V[2].Position);
			if (F.V[0].SectionIndex == DilateSection)
				ThisArea += 0.5 * std::sqrt(FaceNormal.Size2());
			if (F.V[0].SectionIndex != DilateSection) continue;
			for (U32 J = 0; J < 3; ++J)
			{
				const U32 K = (J + 1) % 3;
				const FVec A = Load(F.V[J].Position);
				const FVec B = Load(F.V[K].Position);
				const FVec Edge = B - A;
				const double EdgeLength = std::sqrt(Edge.Size2());
				if (!std::isfinite(EdgeLength) || !(EdgeLength > 0)) continue;
				// Only a reversed geometric edge in any live nondegenerate
				// face closes the boundary. Position matching ignores section
				// and attributes, so UV and material seams are not perimeter.
				const FVec3 A3 = F.V[J].Position, B3 = F.V[K].Position;
				if (Edges.contains(FDirectedEdge{ B3.X, B3.Y, B3.Z, A3.X, A3.Y, A3.Z })) continue;
				const FVec EdgeNormal = Edge.Cross(FaceNormal);
				const double Len2 = EdgeNormal.Size2();
				if (!std::isfinite(Len2) || !(Len2 > 0)) continue;
				const FVec UnitEdgeNormal = EdgeNormal * (1.0 / std::sqrt(Len2));
				Perimeter += EdgeLength;
				for (U32 Endpoint : { F.Nodes[J], F.Nodes[K] })
				{
					if (Nodes[Endpoint].Locked) continue;
					EdgeNormals[Endpoint] = EdgeNormals[Endpoint] + UnitEdgeNormal * EdgeLength;
					EdgeWeights[Endpoint] += EdgeLength;
				}
			}
		}
		PreserveStats.RemainingArea = ThisArea;
		PreserveStats.Perimeter = Perimeter;
		if (!std::isfinite(DilateSurfaceArea) || !std::isfinite(ThisArea) || !std::isfinite(Perimeter)
			|| !(ThisArea > 0) || !(Perimeter > 1e-12))
		{
			PreserveStats.bRejected = true;
			return;
		}
		// UE 5.6 MeshSimplify.cpp:1294-1296.
		if (-DilateSurfaceArea > 4.0 * ThisArea)
		{
			PreserveStats.bRejected = true;
			return;
		}
		const double DilateDistance = -DilateSurfaceArea / Perimeter;
		PreserveStats.DilateDistance = DilateDistance;
		if (!std::isfinite(DilateDistance))
		{
			PreserveStats.bRejected = true;
			return;
		}

		std::vector<FVec3> Final(Nodes.size());
		std::vector<bool> Moved(Nodes.size(), false);
		for (U32 N = 0; N < Nodes.size(); ++N)
		{
			Final[N] = Nodes[N].Position;
			if (Nodes[N].Corners.empty() || Nodes[N].Locked) continue;
			if (!(EdgeWeights[N] > 1e-6)) continue;
			const FVec Avg = EdgeNormals[N] * (1.0 / EdgeWeights[N]);
			const double Len2 = Avg.Size2();
			if (!(Len2 > 0.1)) continue;
			const FVec Candidate = Load(Nodes[N].Position) + Avg * (DilateDistance / Len2);
			if (!std::isfinite(Candidate.X) || !std::isfinite(Candidate.Y) || !std::isfinite(Candidate.Z))
			{
				PreserveStats.bRejected = true;
				return;
			}
			const FVec3 Stored = Candidate.Store();
			if (!Leaf::Finite(Stored))
			{
				PreserveStats.bRejected = true;
				return;
			}
			Final[N] = Stored;
			Moved[N] = true;
		}
		U32 MovedCount = 0;
		for (const bool Flag : Moved) if (Flag) ++MovedCount;
		if (!MovedCount) return;

		// Every moved position must stay distinct from every surviving node,
		// including nodes this pass does not move. Also guard against moving a
		// node onto a pre-existing collapsed/initial position key in this group
		// (which would collide with FPositions during hierarchy Install).
		std::map<std::tuple<float, float, float>, U32> FinalKeys;
		for (U32 N = 0; N < Nodes.size(); ++N)
		{
			if (Nodes[N].Corners.empty()) continue;
			if (!FinalKeys.emplace(Key(Final[N]), N).second)
			{
				PreserveStats.bRejected = true;
				return;
			}
		}
		for (U32 N = 0; N < Nodes.size(); ++N)
		{
			if (!Moved[N]) continue;
			const auto MovedKey = Key(Final[N]);
			for (U32 Other = 0; Other < Nodes.size(); ++Other)
			{
				if (Other == N) continue;
				if (Nodes[Other].Corners.empty() && Key(Nodes[Other].Position) == MovedKey)
				{
					PreserveStats.bRejected = true;
					return;
				}
			}
		}

		struct FPendingMetric
		{
			U32 Face;
			FMetric Metric;
		};
		std::vector<FPendingMetric> Pending;
		for (U32 I = 0; I < Faces.size(); ++I)
		{
			const auto& F = Faces[I];
			if (F.Removed || F.Degenerate) continue;
			bool bAffected = false;
			for (U32 J = 0; J < 3; ++J) bAffected = bAffected || Moved[F.Nodes[J]];
			if (!bAffected) continue;
			const FVec NewN = Normal(Final[F.Nodes[0]], Final[F.Nodes[1]], Final[F.Nodes[2]]);
			if (!(NewN.Size2() > 0))
			{
				PreserveStats.bRejected = true;
				return;
			}
			const FVec OldUnitNormal = F.Metric.UnitNormal;
			if (!(NewN.Dot(OldUnitNormal) > 0))
			{
				PreserveStats.bRejected = true;
				return;
			}
			const FVec Sum = Load(F.V[0].Normal) + Load(F.V[1].Normal) + Load(F.V[2].Normal);
			if (OldUnitNormal.Dot(Sum) > 0 && !(NewN.Dot(Sum) > 0))
			{
				PreserveStats.bRejected = true;
				return;
			}
			FMetric Metric = F.Metric;
			FVertex V[3] = { F.V[0], F.V[1], F.V[2] };
			for (U32 J = 0; J < 3; ++J) V[J].Position = Final[F.Nodes[J]];
			if (!Metric.Build(V, NewN, Scale, Weights[V[0].SectionIndex]))
			{
				PreserveStats.bRejected = true;
				return;
			}
			Pending.push_back({ I, Metric });
		}

		for (U32 N = 0; N < Nodes.size(); ++N)
			if (Moved[N]) Positions.erase(Key(Nodes[N].Position));
		for (U32 N = 0; N < Nodes.size(); ++N)
			if (Moved[N])
			{
				Nodes[N].Position = Final[N];
				Positions[Key(Final[N])] = N;
			}
		for (auto& F : Faces)
		{
			if (F.Removed) continue;
			for (U32 J = 0; J < 3; ++J) F.V[J].Position = Final[F.Nodes[J]];
		}
		for (const auto& P : Pending)
		{
			Faces[P.Face].Metric = P.Metric;
			Faces[P.Face].Usable = true;
		}
		PreserveStats.MovedNodes = MovedCount;
		PreserveStats.bApplied = true;
	}

	struct FInputFace
	{
		U32 Section{};
		std::array<U32, 3> Positions{};
		double Area{};
	};

	bool RunOnce(std::span<const FCluster> Children, std::span<const U32> Locked,
		U32 Target, std::span<const std::uint8_t> Skip, FReduction& Out)
	{
		if (!Initialize(Children, Locked, Skip)) return false;
		if (Target < Faces.size() - Skipped)
		{
			for (U32 I = 0; I < Nodes.size(); ++I) Refresh(I);
			for (U32 I = 0; I < Nodes.size(); ++I)
				for (const auto& E : Nodes[I].Spokes)
					if (I < E.Other) Schedule(I, E.Other);
			while (Faces.size() - RemovalOrder.size() - Skipped > Target && !Queue.empty())
			{
				const auto Pair = Queue.top();
				Queue.pop();
				if (Nodes[Pair.A].Revision != Pair.RevisionA || Nodes[Pair.B].Revision != Pair.RevisionB) continue;
				double Error = 0;
				if (Candidate(Pair.A, Pair.B, Error)) Commit(Pair.A, Pair.B);
			}
		}
		if (Options.bPreserveArea) PreserveSurfaceArea();
		return Export(Out);
	}

public:
	explicit FReducer(const GeometryBuilder::FDirectory& Directory) : Dir(Directory) {}

	bool Run(std::span<const FCluster> Children, std::span<const U32> Locked, U32 Target,
		const FSimplifyOptions& InOptions, FReduction& Out)
	{
		Options = InOptions;
		if (!Target) Target = 1;
		std::size_t Total = 0;
		for (const auto& C : Children)
		{
			if (C.Triangles.empty() || C.Triangles.size() > UINT32_MAX / 3 - Total) return false;
			Total += C.Triangles.size();
		}
		if (!Total) return false;
		std::vector<FInputFace> Info(Total);
		std::size_t Index = 0;
		for (const auto& Cluster : Children)
			for (const auto& T : Cluster.Triangles)
			{
				if (T.SectionIndex >= Dir.Sections.size()) return false;
				auto& Face = Info[Index++];
				Face.Section = T.SectionIndex;
				FVec3 P[3];
				for (U32 J = 0; J < 3; ++J)
				{
					if (T.Indices[J] >= Cluster.Vertices.size()) return false;
					const auto& V = Cluster.Vertices[T.Indices[J]];
					if (V.SectionIndex != T.SectionIndex) return false;
					Face.Positions[J] = V.PositionId;
					P[J] = V.Position;
				}
				Face.Area = 0.5 * std::sqrt(Normal(P[0], P[1], P[2]).Size2());
			}
		const std::unordered_set<U32> LockedSet(Locked.begin(), Locked.end());
		std::vector<std::uint8_t> Skip(Total, 0);
		FReduction Trial;
		for (;;)
		{
			if (!RunOnce(Children, Locked, Target, Skip, Trial)) return false;
			if (Trial.Mesh.Triangles.size() <= Target) { Out = std::move(Trial); return true; }
			std::vector<std::uint8_t> Survivor(Total, 0);
			std::unordered_map<U32, U32> Sections;
			for (std::size_t I = 0; I < Total; ++I)
			{
				const auto& W = Trial.Witnesses[I];
				if (Skip[I] || W.Deleted || W.Corners != std::array<U32, 3>{ 0, 1, 2 }) continue;
				Survivor[I] = 1;
				++Sections[Info[I].Section];
			}
			std::vector<U32> Candidates;
			for (std::size_t I = 0; I < Total; ++I)
			{
				if (!Survivor[I] || Sections[Info[I].Section] <= 1) continue;
				if (LockedSet.contains(Info[I].Positions[0]) || LockedSet.contains(Info[I].Positions[1])
					|| LockedSet.contains(Info[I].Positions[2])) continue;
				Candidates.push_back(static_cast<U32>(I));
			}
			std::sort(Candidates.begin(), Candidates.end(), [&](U32 A, U32 B)
			{
				return std::tie(Info[A].Area, A) < std::tie(Info[B].Area, B);
			});
			const auto Need = Trial.Mesh.Triangles.size() - Target;
			std::size_t Selected = 0;
			for (U32 I : Candidates)
			{
				if (Selected >= Need) break;
				auto& Count = Sections[Info[I].Section];
				if (Count <= 1) continue;
				--Count;
				Skip[I] = 1;
				++Selected;
			}
			if (!Selected) { Out = std::move(Trial); return true; }
		}
	}
};
} // namespace Maho::GeometryBuilder::Hierarchy::Reduction

namespace Maho::GeometryBuilder::Hierarchy
{
inline bool Simplify(const GeometryBuilder::FDirectory& Leaves, std::span<const FCluster> Children,
	std::span<const std::uint32_t> LockedPositions, std::uint32_t TargetTriangles, FReduction& Out)
{
	return Simplify(Leaves, Children, LockedPositions, TargetTriangles, FSimplifyOptions{}, Out);
}

inline bool Simplify(const GeometryBuilder::FDirectory& Leaves, std::span<const FCluster> Children,
	std::span<const std::uint32_t> LockedPositions, std::uint32_t TargetTriangles,
	const FSimplifyOptions& Options, FReduction& Out)
{
	return Reduction::FReducer(Leaves).Run(Children, LockedPositions, TargetTriangles, Options, Out);
}
} // namespace Maho::GeometryBuilder::Hierarchy
