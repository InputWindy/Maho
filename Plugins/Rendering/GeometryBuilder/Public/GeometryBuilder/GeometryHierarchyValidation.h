/// Independent cut and metric checks for GHIE. No calls to Simplify or its
/// candidate evaluator. See docs/ue_distill/GeometryHierarchy.md.
#pragma once

#include <GeometryBuilder/GeometryHierarchyTypes.h>

#include <numeric>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace Maho::GeometryBuilder::Hierarchy::Dag
{
namespace Leaf = GeometryBuilder::Detail;
using Leaf::U32;
using Leaf::KNone;
using Leaf::Wide;
using Leaf::FBytes;
using FIndices = std::vector<U32>;
inline constexpr U32 KMaxChildren = 32; // UE 5.6 ClusterDAG.cpp:202-205

inline bool LoadLeaves(const FVirtualResourceReader& Source, FHierarchy& H)
{
	const auto* D = Source.GetDirectory();
	if (!D || !GeometryBuilder::DecodeDirectory(*D, H.Leaves)) return false;
	std::vector<FCluster> Clusters;
	FBytes Bytes;
	for (const auto& Page : H.Leaves.Pages)
	{
		if (!Source.ReadPage(Page.PageId, Bytes) || !GeometryBuilder::DecodePage(H.Leaves, Page.PageId, Bytes, Clusters))
			return false;
		for (auto& C : Clusters)
		{
			auto& N = H.Nodes.emplace_back();
			N.LodCenter = C.Bounds.Center;
			N.LodRadius = C.Bounds.Radius;
			H.Clusters.push_back(std::move(C));
		}
	}
	return H.Nodes.size() == H.Leaves.ClusterCount;
}

// Preserve all leaf classes even if the source contains unused positions.
// New IDs are issued by canonical parent order, never by worker completion.
struct FPositions
{
	struct FKey
	{
		float X, Y, Z;
		explicit FKey(FVec3 V) : X(V.X), Y(V.Y), Z(V.Z) {}
		bool operator==(const FKey&) const = default;
	};
	struct FHash
	{
		std::size_t operator()(const FKey& P) const
		{
			const std::hash<float> Hash;
			return (Hash(P.X) * 31 + Hash(P.Y)) * 31 + Hash(P.Z);
		}
	};
	std::unordered_map<FKey, U32, FHash> Ids;
	U32 Next = 0;

	bool Initialize(const FHierarchy& H)
	{
		Next = H.Leaves.PositionCount;
		// Check both directions without allocating by the number of unused
		// source vertices declared by an untrusted directory.
		std::unordered_set<U32> Used;
		for (U32 I = 0; I < H.Leaves.ClusterCount; ++I)
			for (const auto& V : H.Clusters[I].Vertices)
			{
				const auto [It, New] = Ids.try_emplace(FKey(V.Position), V.PositionId);
				if (New ? !Used.insert(V.PositionId).second : It->second != V.PositionId) return false;
			}
		return true;
	}

	// Check every position shared with any other pass or replacement. Never
	// introduce a new coincidence with a different component of a mixed cut.
	bool Install(std::span<FCluster> Parents, const FHierarchy& H, const FIndices& Children, bool Write)
	{
		std::unordered_set<U32> Local;
		for (U32 I : Children)
			for (const auto& V : H.Clusters[I].Vertices) Local.insert(V.PositionId);
		for (const auto& C : Parents)
			for (const auto& V : C.Vertices)
			{
				const auto It = Ids.find(FKey(V.Position));
				if (It != Ids.end() && !Local.contains(It->second)) return false;
			}
		for (auto& C : Parents)
			for (auto& V : C.Vertices)
			{
				const auto [It, New] = Ids.try_emplace(FKey(V.Position), Next);
				if (New)
				{
					if (Next == KNone) return false;
					++Next;
				}
				if (Write) V.PositionId = It->second;
				else if (V.PositionId != It->second) return false;
			}
		return true;
	}
};

// Every position incident to two owners is locked, including point contacts.
// A skipped cluster has its own owner. Pass-local IDs are sparse.
struct FOwnership
{
	std::unordered_map<U32, U32> Owner;
	/// Position IDs locked by an external tenant (for example the shared
	/// border of a neighbouring terrain tile). They are treated as owned by
	/// nobody, exactly like a cross-group seam, at every reduction level.
	std::unordered_set<U32> ExternalLocks;

	void Add(const FCluster& Cluster, U32 Group)
	{
		for (const auto& V : Cluster.Vertices)
		{
			const auto [It, New] = Owner.try_emplace(V.PositionId, Group);
			if (!New && It->second != Group) It->second = KNone;
		}
	}

	/// Record the external lock set once per pass. Duplicates are harmless.
	void AddExternalLocks(std::span<const U32> Locks)
	{
		for (U32 Id : Locks) ExternalLocks.insert(Id);
	}

	[[nodiscard]] FIndices Locks(const FHierarchy& H, const FIndices& Children) const
	{
		FIndices Output;
		for (U32 I : Children)
			for (const auto& V : H.Clusters[I].Vertices)
				if (Owner.at(V.PositionId) == KNone || ExternalLocks.contains(V.PositionId))
					Output.push_back(V.PositionId);
		std::sort(Output.begin(), Output.end());
		Output.erase(std::unique(Output.begin(), Output.end()), Output.end());
		return Output;
	}
};

// Rebuild counts over the entire live cut. Ordered runs give the two
// directional totals and the two local totals even for a nonmanifold fan.
// Never allocate a quadratic table of opposite pairs.
using FAdjacency = std::vector<std::vector<U32>>;
inline bool Topology(FHierarchy& H, const FIndices& Cut, U32 WriteFrom = KNone, FAdjacency* Adj = nullptr)
{
	struct FEntry
	{
		U32 Low, High, Slot, Index;
		bool Reverse;
	};
	std::vector<FEntry> Entries;
	std::size_t Count = 0;
	for (auto I : Cut) Count += H.Clusters[I].Triangles.size();
	Entries.reserve(Count * 3);
	if (Adj) Adj->assign(Cut.size(), {});
	for (U32 I = 0; I < Cut.size(); ++I)
	{
		auto& C = H.Clusters[Cut[I]];
		for (U32 J = 0; J < C.Triangles.size(); ++J)
		{
			auto& T = C.Triangles[J];
			if (T.bDegenerate)
			{
				for (auto& E : T.Edges)
				{
					if (Cut[I] >= WriteFrom) E = {};
					if (E.Incidence || E.OppositeCount || E.ExternalCount) return false;
				}
				continue;
			}
			for (U32 K = 0; K < 3; ++K)
			{
				const auto A = C.Vertices[T.Indices[K]].PositionId;
				const auto B = C.Vertices[T.Indices[(K + 1) % 3]].PositionId;
				Entries.push_back({ (std::min)(A,B), (std::max)(A,B), I, J * 3 + K, A > B });
			}
		}
	}
	std::sort(Entries.begin(), Entries.end(), [](const auto& A, const auto& B)
	{
		return std::tie(A.Low, A.High, A.Slot, A.Index) < std::tie(B.Low, B.High, B.Slot, B.Index);
	});
	for (std::size_t I = 0; I < Entries.size(); )
	{
		std::size_t End = I;
		U32 Total[2]{};
		while (End < Entries.size() && Entries[End].Low == Entries[I].Low && Entries[End].High == Entries[I].High)
		{
			++Total[Entries[End].Reverse];
			++End;
		}
		// Only ordinary two-sided incidence should influence geometric
		// partition affinity. Ambiguous fans still participate in locking.
		if (Adj && Total[0] == 1 && Total[1] == 1 && Entries[I].Slot != Entries[I+1].Slot)
		{
			(*Adj)[Entries[I].Slot].push_back(Entries[I+1].Slot);
			(*Adj)[Entries[I+1].Slot].push_back(Entries[I].Slot);
		}
		while (I < End)
		{
			std::size_t J = I;
			U32 Local[2]{};
			while (J < End && Entries[J].Slot == Entries[I].Slot)
			{
				++Local[Entries[J].Reverse];
				++J;
			}
			for (; I < J; ++I)
			{
				const auto& E = Entries[I];
				const U32 Id = Cut[E.Slot];
				auto& A = H.Clusters[Id].Triangles[E.Index / 3].Edges[E.Index % 3];
				const auto Other = !E.Reverse;
				const FEdge Expected{ Total[0] + Total[1], Total[Other], Total[Other] - Local[Other] };
				if (Id >= WriteFrom) A = Expected;
				if (A.Incidence != Expected.Incidence || A.OppositeCount != Expected.OppositeCount
					|| A.ExternalCount != Expected.ExternalCount) return false;
			}
		}
	}
	return true;
}

// Exact seam certificate, including orientation, multiplicity, material
// section and every corner byte. Signed zeros of attributes are significant.
inline bool SameBoundary(const FHierarchy& H, const FReductionGroup& G, const FIndices& Locks)
{
	if (Locks.size() != G.LockedPositions) return false;
	if (Locks.empty()) return true;
	struct FBoundary
	{
		FIndices Points;
		std::vector<FBytes> Edges;
	};
	const std::unordered_set<U32> Shared(Locks.begin(), Locks.end());
	const auto Gather = [&](const FIndices& Ids)
	{
		FBoundary Result;
		for (U32 I : Ids)
		{
			const auto& C = H.Clusters[I];
			for (const auto& V : C.Vertices)
				if (Shared.contains(V.PositionId)) Result.Points.push_back(V.PositionId);
			for (const auto& T : C.Triangles)
			{
				for (U32 J = 0; J < 3; ++J)
				{
					const auto& A = C.Vertices[T.Indices[J]];
					const auto& B = C.Vertices[T.Indices[(J + 1) % 3]];
					if (!Shared.contains(A.PositionId) || !Shared.contains(B.PositionId)) continue;
					auto& E = Result.Edges.emplace_back();
					E.reserve(256);
					BinaryData::AppendU32(E, T.SectionIndex);
					BinaryData::AppendU32(E, T.bDegenerate ? 1u : 0u);
					for (const auto* V : { &A, &B })
					{
						Leaf::WriteVector(E, V->Position);
						Leaf::WriteVector(E, V->Normal);
						Leaf::WriteVector(E, V->Tangent);
						Leaf::WriteVector(E, V->Uv0);
						Leaf::WriteVector(E, V->Aux);
					}
				}
			}
		}
		std::sort(Result.Edges.begin(), Result.Edges.end());
		std::sort(Result.Points.begin(), Result.Points.end());
		Result.Points.erase(std::unique(Result.Points.begin(), Result.Points.end()), Result.Points.end());
		return Result;
	};
	const auto Before = Gather(G.Children);
	const auto After = Gather(G.Parents);
	return Before.Points == Locks && After.Points == Locks && Before.Edges == After.Edges;
}

inline double Up(double V)
{
	return V > 0 ? std::nextafter(V, (std::numeric_limits<double>::infinity)()) : 0;
}

// Outward intervals through every operation, including the subtraction
// of binary32 inputs with widely different exponents.
inline double Distance(FVec3 A, FVec3 B)
{
	const auto Sqr = [](double X, double Y)
	{
		const double D = Up(std::abs(X - Y));
		return Up(D * D);
	};
	return Up(std::sqrt(Up(Up(Sqr(A.X,B.X) + Sqr(A.Y,B.Y)) + Sqr(A.Z,B.Z))));
}

// UE 5.6 ClusterDAG.cpp:290,504,529,713-743,798-801. A replacement must
// consume strictly more clusters than it produces whenever it has two or more
// children, and must never add triangles. The simplifier reaches the UE
// NumParents/TargetTriangles budget (via the target-reaching fallback), but a
// group whose whole boundary is locked may legitimately stop above target:
// face-preserving packing still shrinks the cut and is accepted here instead
// of discarding the whole group (the old 3/4 rule was the stall gate). The
// stored face total is bounded by leaf faces times the DAG depth because every
// group satisfies Coarse <= Fine.
inline bool FitsBudget(std::size_t Fine, std::size_t Coarse, std::size_t Children, std::size_t Parents)
{
	if (!Parents || !Children || Parents > Children) return false;
	if (Children >= 2 && Parents >= Children) return false;
	return Coarse <= Fine;
}

// A valid edge-collapse history maps each input position to exactly one
// output position. The preimage of each output must also be connected by
// contracted input edges. Otherwise two unrelated points could be welded
// even with consistent face witnesses. Count successful unions to verify
// the reported number of contractions independently of face valence.
class FContractions
{
	struct FPoint
	{
		U32 Image;
		U32 Parent;
	};
	std::unordered_map<U32, U32> Index;
	std::vector<FPoint> Points;
	U32 Merges = 0;

	U32 Find(U32 I)
	{
		while (I != Points[I].Parent)
		{
			Points[I].Parent = Points[Points[I].Parent].Parent;
			I = Points[I].Parent;
		}
		return I;
	}

public:
	bool Map(U32 From, U32 To, U32& Ordinal)
	{
		const auto [It, Added] = Index.try_emplace(From, static_cast<U32>(Points.size()));
		Ordinal = It->second;
		if (Added) Points.push_back({ To, Ordinal });
		return Points[Ordinal].Image == To;
	}

	void Edge(U32 A, U32 B)
	{
		if (Points[A].Image != Points[B].Image) return;
		const U32 X = Find(A), Y = Find(B);
		if (X == Y) return;
		Points[Y].Parent = X;
		++Merges;
	}

	bool Verify(std::uint64_t Collapses)
	{
		if (Collapses != Merges) return false;
		std::unordered_set<U32> Images;
		for (U32 I = 0; I < Points.size(); ++I)
			if (Points[I].Parent == I && !Images.insert(Points[I].Image).second) return false;
		return true;
	}
};

// Newly computed unit vectors are rounded to binary32. Two normalized
// vectors introduce at most two relative component roundings in a dot
// product, plus the product of those roundings. Allow two binary32 epsilons
// including the preceding binary64 arithmetic. A zero W is an absent frame.
// An invalid inherited channel (or pair for orthogonality) must have an
// exact donor in the same section and point preimage. Missing tangents cannot
// authorize an invalid pair. The usual all-valid case allocates no records.
class FFrameAudit
{
	using FKey = std::array<U32, 10>;
	std::set<FKey> Pending;
	static constexpr U32 Normal = 1, Tangent = 2;

	static FKey Key(const FVertex& V, U32 Image, U32 Mask)
	{
		FKey Record{ Image, V.SectionIndex, Mask };
		if (Mask & Normal) std::memcpy(Record.data() + 3, &V.Normal, sizeof(FVec3));
		if (Mask & Tangent) std::memcpy(Record.data() + 6, &V.Tangent, sizeof(FVec4));
		return Record;
	}

public:
	void Check(const FVertex& V, const FSection& S)
	{
		constexpr double Tolerance = 2.0 * std::numeric_limits<float>::epsilon();
		const auto N = Wide(V.Normal);
		if ((S.StreamMask & 1) && std::abs(std::sqrt(N.LengthSquared()) - 1) > Tolerance)
			Pending.insert(Key(V, V.PositionId, Normal));
		if (!(S.StreamMask & 2) || V.Tangent.W == 0) return;
		const Leaf::FPoint T{ V.Tangent.X, V.Tangent.Y, V.Tangent.Z };
		if (std::abs(std::sqrt(T.LengthSquared()) - 1) > Tolerance || std::abs(V.Tangent.W) != 1)
			Pending.insert(Key(V, V.PositionId, Tangent));
		if ((S.StreamMask & 1) && std::abs(N.X*T.X + N.Y*T.Y + N.Z*T.Z) > Tolerance)
			Pending.insert(Key(V, V.PositionId, Normal | Tangent));
	}

	void Observe(const FVertex& V, U32 Image)
	{
		if (Pending.empty()) return;
		for (auto Mask : { Normal, Tangent, Normal | Tangent }) Pending.erase(Key(V, Image, Mask));
	}

	[[nodiscard]] bool Complete() const { return Pending.empty(); }
};

// Triangle convexity: the distance under a barycentric correspondence
// is at most the maximum corner displacement. Require one surjective
// (identity) correspondence per parent face for the reverse bound.
inline bool Metrics(const FHierarchy& H, const FReductionGroup& G, const FIndices& Locks, FNode& Node, double& Local)
{
	struct FFaceRef
	{
		const FCluster* Cluster;
		const FTriangle* Triangle;
		bool Survives = false;
	};
	FFrameAudit Frames;
	std::vector<FFaceRef> Output;
	FVec3 Lo = H.Clusters[G.Parents.front()].Bounds.Min, Hi = Lo;
	for (U32 I : G.Parents)
	{
		const auto& C = H.Clusters[I];
		Leaf::Include(Lo, Hi, C.Bounds.Min);
		Leaf::Include(Lo, Hi, C.Bounds.Max);
		for (const auto& V : C.Vertices) Frames.Check(V, H.Leaves.Sections[V.SectionIndex]);
		for (const auto& T : C.Triangles) Output.push_back({ &C, &T });
	}
	if (!FitsBudget(G.Witnesses.size(), Output.size(), G.Children.size(), G.Parents.size())) return false;
	const auto Removed = G.Witnesses.size() - Output.size();
	// Every occurrence of a geometric point, across sections, corners and
	// collapsed faces, must agree on its survivor. Locks are fixed points.
	FContractions Contractions;
	for (auto I : Locks)
	{
		U32 Ordinal{};
		if (!Contractions.Map(I, I, Ordinal)) return false;
	}
	Local = 0;
	std::size_t Index = 0;
	std::size_t Deleted = 0;
	double Prior = 0;
	for (U32 I : G.Children)
	{
		const auto& C = H.Clusters[I];
		const auto& N = H.Nodes[I];
		Prior = (std::max)(Prior, N.Error);
		Leaf::Include(Lo, Hi, N.LodCenter);
		for (const auto& T : C.Triangles)
		{
			if (Index >= G.Witnesses.size()) return false;
			const auto& W = G.Witnesses[Index++];
			if (W.Triangle >= Output.size()) return false;
			auto& Target = Output[W.Triangle];
			const auto& Face = *Target.Triangle;
			if (W.Deleted)
			{
				// UE 5.6 MeshSimplify.cpp:1032-1056 fallback deletion. The
				// witness anchors the gone face to one surviving corner of
				// the same section. Deletion never touches a locked point, so
				// SameBoundary() stays an exact zero-crack certificate.
				if (W.Corners[0] > 2 || W.Corners[0] != W.Corners[1]
					|| W.Corners[1] != W.Corners[2] || T.SectionIndex != Face.SectionIndex) return false;
				const auto& B = Target.Cluster->Vertices[Face.Indices[W.Corners[0]]];
				bool NextToLock = false;
				for (U32 K = 0; K < 3; ++K)
				{
					const auto& A = C.Vertices[T.Indices[K]];
					if (std::binary_search(Locks.begin(), Locks.end(), A.PositionId)) NextToLock = true;
					Local = (std::max)(Local, Distance(A.Position, B.Position));
				}
				if (NextToLock) return false;
				++Deleted;
				continue;
			}
			if (T.SectionIndex != Face.SectionIndex || T.bDegenerate != Face.bDegenerate) return false;
			const bool IdentityMap = W.Corners == std::array<U32, 3>{ 0, 1, 2 };
			if (IdentityMap)
			{
				if (Target.Survives) return false;
				Target.Survives = true;
			}
			else if (T.bDegenerate || (W.Corners[0] != W.Corners[1] && W.Corners[1] != W.Corners[2]
				&& W.Corners[2] != W.Corners[0])) return false;
			U32 Points[3]{};
			for (U32 K = 0; K < 3; ++K)
			{
				if (W.Corners[K] > 2) return false;
				const auto& A = C.Vertices[T.Indices[K]];
				const auto& B = Target.Cluster->Vertices[Face.Indices[W.Corners[K]]];
				if (!Contractions.Map(A.PositionId, B.PositionId, Points[K])) return false;
				Frames.Observe(A, B.PositionId);
				if (T.bDegenerate && !Leaf::Matches(A, B)) return false;
				Local = (std::max)(Local, Distance(A.Position, B.Position));
			}
			if (!T.bDegenerate && !IdentityMap)
				for (U32 K = 0; K < 3; ++K) Contractions.Edge(Points[K], Points[(K + 1) % 3]);
		}
	}
	if (Index != G.Witnesses.size() || Deleted > Removed
		|| !Contractions.Verify(G.Stats.Collapses) || !Frames.Complete()) return false;
	// Every collapse removes one or two faces and contributes one union. A
	// face-preserving packing group has no collapse unions and no deletions,
	// but still strictly reduces the cut (FitsBudget requires Parents <
	// Children); it is a real replacement and must not be discarded.
	const auto Collapsed = Removed - Deleted;
	if (G.Stats.Collapses > Collapsed || Collapsed > 2 * G.Stats.Collapses) return false;
	for (const auto& Face : Output) if (!Face.Survives) return false;

	const auto Mid = [](double A, double B) { return static_cast<float>((A+B) / 2.0); };
	Node.LodCenter = { Mid(Lo.X,Hi.X), Mid(Lo.Y,Hi.Y), Mid(Lo.Z,Hi.Z) };
	Node.LodRadius = 0;
	const auto Enclose = [&](FVec3 Center, double Radius)
	{
		Node.LodRadius = (std::max)(Node.LodRadius, Up(Distance(Node.LodCenter, Center) + Radius));
	};
	for (U32 I : G.Children) Enclose(H.Nodes[I].LodCenter, H.Nodes[I].LodRadius);
	for (U32 I : G.Parents) Enclose(H.Clusters[I].Bounds.Center, H.Clusters[I].Bounds.Radius);
	Node.Error = Up(Prior + Local);
	return std::isfinite(Node.LodRadius) && std::isfinite(Node.Error);
}

// Replay accepted replacements by creation pass. The pass starts with
// exactly one live owner for each child. Every replaced cluster leaves
// the cut once, and all remaining owners at the end must be listed roots.
// The external lock set is replayed identically to Generate(), so a
// tampered border chain or attribute fails the certificate.
inline bool Audit(FHierarchy& H, const FBuildOptions& Options = {})
{
	FPositions Positions;
	if (!Positions.Initialize(H)) return false;
	FIndices Cut(H.Leaves.ClusterCount);
	std::iota(Cut.begin(), Cut.end(), 0u);
	if (!Topology(H, Cut)) return false;
	U32 Level = 0;
	for (U32 First = 0; First < H.Groups.size(); )
	{
		const auto LevelOf = [&](U32 I) { return H.Nodes[H.Groups[I].Parents.front()].Level; };
		++Level;
		if (LevelOf(First) != Level) return false;
		U32 End = First + 1;
		while (End < H.Groups.size() && LevelOf(End) == Level) ++End;
		FOwnership Owners;
		Owners.AddExternalLocks(Options.ExternalLockedPositions);
		FIndices Next;
		for (U32 Id : Cut)
		{
			const U32 Group = H.Nodes[Id].ConsumingGroup;
			if (Group < First) return false;
			Owners.Add(H.Clusters[Id], Group < End ? Group : KNone);
			if (Group >= End) Next.push_back(Id);
		}
		for (U32 I = First; I < End; ++I)
		{
			const auto& G = H.Groups[I];
			const auto Parents = std::span(H.Clusters).subspan(G.Parents.front(), G.Parents.size());
			const auto Locks = Owners.Locks(H, G.Children);
			if (!Positions.Install(Parents, H, G.Children, false) || !SameBoundary(H, G, Locks)) return false;
			FNode Expected;
			double Error{};
			if (!Metrics(H, G, Locks, Expected, Error) || Error != G.LocalError) return false;
			for (U32 P : G.Parents)
			{
				const auto& N = H.Nodes[P];
				if (N.Error != Expected.Error || N.LodRadius != Expected.LodRadius
					|| std::memcmp(&N.LodCenter, &Expected.LodCenter, sizeof(FVec3))) return false;
				Next.push_back(P);
			}
		}
		Cut.swap(Next);
		if (!Topology(H, Cut)) return false;
		First = End;
	}
	return Cut == H.Roots;
}

} // namespace Maho::GeometryBuilder::Hierarchy::Dag
