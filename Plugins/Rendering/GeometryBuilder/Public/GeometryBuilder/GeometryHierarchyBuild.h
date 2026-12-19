/// Bottom-up deterministic grouping, simplification and re-partitioning.
/// Industrial references in docs/ue_distill/GeometryHierarchy.md.
#pragma once

#include <GeometryBuilder/GeometryHierarchyFormat.h>
#include <GeometryBuilder/GeometrySimplify.h>

#include <atomic>
#include <thread>

namespace Maho::GeometryBuilder::Hierarchy::Dag
{
struct FJob
{
	FReductionGroup Group;
	std::vector<FCluster> Output;
	bool Success = false;
};

// UE 5.6 ClusterDAG.cpp:306-490 and GraphPartitioner.h:82-226. Shared
// edges pay NumSharedEdges * (siblings ? 1 : 16) + 4, where siblings were
// produced by the same previous-generation group. Sibling discount breaks
// old group boundaries so their locks can be dissolved in the next pass.
// Distinct islands also receive up to five Morton spatial locality links of
// weight 1. Locality never enters the geometric adjacency used elsewhere.
inline bool MakeGroups(const FHierarchy& H, const FIndices& Cut, const FAdjacency& Adj,
	U32 Variant, std::vector<FJob>& Jobs)
{
	const U32 N = static_cast<U32>(Cut.size());
	if (!N) return false;
	FVec3 Min = H.Clusters[Cut.front()].Bounds.Center, Max = Min;
	for (U32 I : Cut) Leaf::Include(Min, Max, H.Clusters[I].Bounds.Center);
	const auto Extent = Wide(Max) - Wide(Min);
	const double Size = (std::max)({ Extent.X, Extent.Y, Extent.Z });
	const auto Axis = [Size](double X) { return Size ? static_cast<U32>(X / Size * 1023.0) : 0u; };
	const bool Reverse = (Variant & 1u) != 0;
	std::vector<Leaf::FFace> Points(N);
	for (U32 I = 0; I < N; ++I)
	{
		const auto V = Wide(H.Clusters[Cut[I]].Bounds.Center);
		const auto D = Reverse ? Wide(Max) - V : V - Wide(Min);
		Points[I].Center = D;
		if (!BinaryData::EncodeMorton3D(Axis(D.X), Axis(D.Y), Axis(D.Z), Points[I].Morton)) return false;
	}
	Leaf::FSeedIndex Seeds(Points);

	// Connected islands from the geometric adjacency only.
	std::vector<U32> Component(N);
	std::iota(Component.begin(), Component.end(), 0u);
	const auto Find = [&](U32 X)
	{
		while (Component[X] != X)
		{
			Component[X] = Component[Component[X]];
			X = Component[X];
		}
		return X;
	};
	for (U32 I = 0; I < N; ++I)
		for (U32 J : Adj[I])
		{
			if (J >= N) continue;
			const U32 A = Find(I), B = Find(J);
			if (A != B) Component[B] = A;
		}

	// Three-dimensional Morton neighbourhood links between distinct islands.
	// The 16-step scan and five-nearest cap follow GraphPartitioner.h:158-223.
	std::vector<FIndices> Local(N);
	{
		std::vector<U32> Order(N);
		std::iota(Order.begin(), Order.end(), 0u);
		std::sort(Order.begin(), Order.end(), [&](U32 A, U32 B)
		{
			return std::tie(Points[A].Morton, A) < std::tie(Points[B].Morton, B);
		});
		struct FCandidate { double Distance; U32 Morton; U32 Index; };
		for (U32 Position = 0; Position < N; ++Position)
		{
			const U32 I = Order[Position];
			std::vector<FCandidate> Nearest;
			const auto Consider = [&](U32 Other)
			{
				const U32 J = Order[Other];
				if (Find(I) == Find(J)) return;
				const auto A = Points[I].Center, B = Points[J].Center;
				const double DX = A.X - B.X, DY = A.Y - B.Y, DZ = A.Z - B.Z;
				Nearest.push_back({ DX*DX + DY*DY + DZ*DZ, Points[J].Morton, J });
			};
			for (U32 Step = 1; Step <= 16; ++Step)
			{
				if (Position >= Step) Consider(Position - Step);
				if (Position + Step < N) Consider(Position + Step);
			}
			std::sort(Nearest.begin(), Nearest.end(), [](const FCandidate& A, const FCandidate& B)
			{
				return std::tie(A.Distance, A.Morton, A.Index) < std::tie(B.Distance, B.Morton, B.Index);
			});
			if (Nearest.size() > 5) Nearest.resize(5);
			for (const auto& Candidate : Nearest)
			{
				auto& To = Local[I];
				if (std::find(To.begin(), To.end(), Candidate.Index) == To.end())
					To.push_back(Candidate.Index);
				auto& Back = Local[Candidate.Index];
				if (std::find(Back.begin(), Back.end(), I) == Back.end())
					Back.push_back(I);
			}
		}
	}

	FIndices Weights(N, 0);
	FIndices Frontier;
	U32 Remaining = N;
	// A stalled pass tries the opposite spatial extreme and progressively
	// more balanced batches to release previously locked seams.
	U32 Batches = (Remaining + KMaxChildren - 1) / KMaxChildren;
	Batches += Variant / 2;
	Batches = (std::clamp)(Batches, 1u, (std::max)(1u, Remaining / 2));
	while (Remaining)
	{
		const U32 Capacity = (Remaining + Batches - 1) / Batches;
		Remaining -= Capacity;
		--Batches;
		auto& Children = Jobs.emplace_back().Group.Children;
		Frontier.clear();
		Leaf::FPoint Sum{};
		for (U32 J = 0; J < Capacity; ++J)
		{
			U32 Choice = KNone;
			if (J == 0) Choice = Seeds.First();
			else
			{
				const Leaf::FPoint Center{ Sum.X / J, Sum.Y / J, Sum.Z / J };
				std::tuple<U32, double, U32, U32> Best{};
				for (U32 T : Frontier)
				{
					if (Weights[T] == KNone) continue;
					const auto Key = std::tuple(KNone - Weights[T],
						(Points[T].Center - Center).LengthSquared(), Points[T].Morton, T);
					if (Choice == KNone || Key < Best)
					{
						Best = Key;
						Choice = T;
					}
				}
				if (Choice == KNone) Choice = Seeds.Nearest(Center);
			}
			if (Choice == KNone) return false;
			Children.push_back(Cut[Choice]);
			Seeds.Remove(Choice);
			const auto C = Points[Choice].Center;
			Sum.X += C.X;
			Sum.Y += C.Y;
			Sum.Z += C.Z;
			Weights[Choice] = KNone;
			const U32 Sibling = H.Nodes[Cut[Choice]].GeneratingGroup;
			for (U32 Neighbor : Adj[Choice])
			{
				if (Neighbor >= N || Weights[Neighbor] == KNone) continue;
				if (!Weights[Neighbor])
				{
					Weights[Neighbor] = 4;
					Frontier.push_back(Neighbor);
				}
				const bool SameGroup = H.Nodes[Cut[Neighbor]].GeneratingGroup == Sibling;
				Weights[Neighbor] += SameGroup ? 1u : 16u;
			}
			for (U32 Neighbor : Local[Choice])
			{
				if (Weights[Neighbor] == KNone) continue;
				if (!Weights[Neighbor])
				{
					Weights[Neighbor] = 1;
					Frontier.push_back(Neighbor);
				}
				else ++Weights[Neighbor];
			}
		}
		for (U32 T : Frontier) if (Weights[T] != KNone) Weights[T] = 0;
	}
	return true;
}

// UE 5.6 ClusterDAG.cpp:290,710-748,798-801,906-926. The parent budget is
// NumParents = ceil(Total / (2 * MaxTriangles)), strictly below the child
// count for two or more children. AABB growth is only a sorting preference
// (BVHCluster.h:72-147 proxy), never a rejection: when Remaining exceeds the
// budget the nearest capacity-legal slot is still merged so a fragmented
// group can converge. A slot that cannot reach the budget is left for
// Reduce()'s tighter-target retry.
inline void PackIslands(const FDirectory& D, std::span<const FCluster> Children, FJob& Job)
{
	auto& Clusters = Job.Output;
	const auto& S = D.Settings;
	std::size_t TotalTriangles = 0;
	for (const auto& C : Children) TotalTriangles += C.Triangles.size();
	const auto Two = 2ull * S.MaxTriangles;
	std::size_t Budget = (TotalTriangles + Two - 1) / Two;
	Budget = (std::clamp)(Budget, std::size_t{1}, Children.size());
	if (Children.size() >= 2) Budget = (std::min)(Budget, Children.size() - 1);
	if (Clusters.size() <= Budget) return;
	std::size_t Remaining = Clusters.size();
	std::vector<FCluster> Packed;
	std::vector<FIndices> Slots;
	for (auto& C : Clusters)
	{
		FIndices Used;
		for (const auto& T : C.Triangles)
		{
			const U32 Slot = D.Sections[T.SectionIndex].MaterialSlotIndex;
			if (std::find(Used.begin(), Used.end(), Slot) == Used.end()) Used.push_back(Slot);
		}
		U32 Nearest = KNone;
		double Best = 0;
		for (U32 I = 0; Remaining > Budget && I < Packed.size(); ++I)
		{
			const auto& P = Packed[I];
			if (P.Triangles.size() + C.Triangles.size() > S.MaxTriangles
				|| P.Vertices.size() + C.Vertices.size() > S.MaxVertices) continue;
			std::size_t Total = Slots[I].size();
			for (auto Slot : Used)
				if (std::find(Slots[I].begin(), Slots[I].end(), Slot) == Slots[I].end()) ++Total;
			if (Total > S.MaxMaterials) continue;
			FVec3 Lo = P.Bounds.Min, Hi = P.Bounds.Max;
			Leaf::Include(Lo, Hi, C.Bounds.Min);
			Leaf::Include(Lo, Hi, C.Bounds.Max);
			const double Extent2 = (Wide(Hi) - Wide(Lo)).LengthSquared();
			const double Growth = Extent2 - (Wide(P.Bounds.Max) - Wide(P.Bounds.Min)).LengthSquared();
			if (Nearest == KNone || Growth < Best)
			{
				Nearest = I;
				Best = Growth;
			}
		}
		if (Nearest == KNone)
		{
			Packed.push_back(std::move(C));
			Slots.push_back(std::move(Used));
			continue;
		}
		--Remaining;
		auto& P = Packed[Nearest];
		auto& Materials = Slots[Nearest];
		for (auto Slot : Used)
			if (std::find(Materials.begin(), Materials.end(), Slot) == Materials.end()) Materials.push_back(Slot);
		for (auto& T : C.Triangles)
		{
			for (auto& I : T.Indices) I += static_cast<U32>(P.Vertices.size());
			P.Triangles.push_back(T);
		}
		P.Vertices.insert(P.Vertices.end(), C.Vertices.begin(), C.Vertices.end());
		P.Bounds = Leaf::Measure(P);
	}
	Clusters.swap(Packed);
}

// A4's topology and capacity checks apply unchanged. Only occupied sections
// are materialized. Preserve every corner class produced by the simplifier.
inline bool PartitionParents(const FDirectory& D, std::span<const FCluster> Children, const FCluster& Mesh, FJob& Job)
{
	std::unordered_map<U32, U32> Local;
	FIndices Sections;
	FIndices Remap;
	std::vector<FStaticMeshAsset> Meshes;
	for (const auto& V : Mesh.Vertices)
	{
		if (V.SectionIndex >= D.Sections.size()) return false;
		const auto [It, New] = Local.try_emplace(V.SectionIndex, static_cast<U32>(Sections.size()));
		if (New)
		{
			Sections.push_back(V.SectionIndex);
			Meshes.emplace_back();
		}
		auto& G = Meshes[It->second];
		Remap.push_back(static_cast<U32>(G.Positions.size()));
		const auto& S = D.Sections[V.SectionIndex];
		G.Positions.push_back(V.Position);
		if (S.StreamMask & 1) G.Normals.push_back(V.Normal);
		if (S.StreamMask & 2) G.Tangents.push_back(V.Tangent);
		if (S.StreamMask & 4) G.UV0.push_back(V.Uv0);
		for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
			if (S.AuxSlots[I].ComponentCount) G.AuxSlots[I].Values.push_back(V.Aux[I]);
	}
	std::vector<FIndices> Origins(Sections.size());
	for (U32 I = 0; I < Mesh.Triangles.size(); ++I)
	{
		const auto& T = Mesh.Triangles[I];
		const auto Entry = Local.find(T.SectionIndex);
		if (Entry == Local.end()) return false;
		auto& G = Meshes[Entry->second];
		for (U32 V : T.Indices)
		{
			if (V >= Remap.size() || Mesh.Vertices[V].SectionIndex != T.SectionIndex) return false;
			G.Indices.push_back(Remap[V]);
		}
		Origins[Entry->second].push_back(I);
	}
	std::vector<FSourceSection> Source;
	FDirectory Layout;
	for (U32 I = 0; I < Sections.size(); ++I)
	{
		auto& S = Layout.Sections.emplace_back(D.Sections[Sections[I]]);
		S.VertexCount = static_cast<U32>(Meshes[I].Positions.size());
		S.TriangleCount = static_cast<U32>(Origins[I].size());
		Layout.VertexCount += S.VertexCount;
		Layout.TriangleCount += S.TriangleCount;
		Source.push_back({ &Meshes[I], S.NodeIndex, S.PrimitiveIndex, S.MaterialSlotIndex, S.SourceFlags });
	}
	const FInput Input{ Source, D.Settings };
	Leaf::FTopology Graph;
	if (Meshes.empty() || !Graph.Initialize(Input, Layout)) return false;
	Leaf::FPartition Split(Input, Graph);
	FCluster Part;
	while (Split.Next(Part))
	{
		for (auto& V : Part.Vertices) V.SectionIndex = Sections[V.SectionIndex];
		for (auto& T : Part.Triangles)
		{
			T.SourceTriangle = Origins[T.SectionIndex][T.SourceTriangle];
			T.SectionIndex = Sections[T.SectionIndex];
		}
		Job.Output.push_back(std::move(Part));
	}
	PackIslands(D, Children, Job);
	// Reorder the witness targets exactly once, after final parent order.
	FIndices Ordinal(Mesh.Triangles.size(), KNone);
	U32 Next = 0;
	for (auto& C : Job.Output)
	{
		for (U32 I = 0; I < C.Triangles.size(); ++I)
		{
			auto& Face = C.Triangles[I].SourceTriangle;
			Ordinal[Face] = Next++;
			Face = I;
		}
		for (U32 I = 0; I < C.Vertices.size(); ++I) C.Vertices[I].SourceVertex = I;
	}
	if (Next != Mesh.Triangles.size()) return false;
	for (auto& W : Job.Group.Witnesses)
	{
		if (W.Triangle >= Ordinal.size() || Ordinal[W.Triangle] == KNone) return false;
		W.Triangle = Ordinal[W.Triangle];
	}
	return true;
}

inline bool Reduce(const FHierarchy& H, const FOwnership& Owners, FJob& Job,
	const FBuildOptions& Options = {})
{
	auto& G = Job.Group;
	std::vector<FCluster> Children;
	U32 Total = 0;
	for (U32 Id : G.Children)
	{
		Children.push_back(H.Clusters[Id]);
		Total += static_cast<U32>(Children.back().Triangles.size());
	}
	if (Total <= 1) return true;
	const auto Locks = Owners.Locks(H, G.Children);
	G.LockedPositions = static_cast<U32>(Locks.size());
	// UE 5.6 ClusterDAG.cpp:290,504,529,798-801. Parent and triangle budgets
	// come from the consumed triangle count, not the child count.
	const U32 MaxTriangles = H.Leaves.Settings.MaxTriangles;
	const U32 Margin = MaxTriangles > 2 ? MaxTriangles - 2 : (std::max)(1u, MaxTriangles);
	U32 NumParents = static_cast<U32>((static_cast<std::uint64_t>(Total)
		+ 2ull * MaxTriangles - 1) / (2ull * MaxTriangles));
	NumParents = (std::clamp)(NumParents, 1u, static_cast<U32>(Children.size()));
	if (Children.size() >= 2) NumParents = (std::min)(NumParents, static_cast<U32>(Children.size()) - 1);
	U32 PerParent = Margin;
	U32 Target = (std::min)(Total / 2, NumParents * PerParent);
	if (!Target) Target = 1;
	U32 Coarse = 0;
	// UE 5.6 ClusterDAG.cpp:906-926: when the split still exceeds the parent
	// budget, discard the simplification, tighten the target and retry from
	// the original children.
	for (U32 Attempt = 0; ; ++Attempt)
	{
		FReduction Result;
		FSimplifyOptions SimplifyOptions;
		SimplifyOptions.bPreserveArea = Options.bPreserveArea;
		if (!Simplify(H.Leaves, Children, Locks, Target, SimplifyOptions, Result)
			|| Result.Witnesses.size() != Total || Result.Mesh.Triangles.empty()
			|| Result.Mesh.Triangles.size() > Total) return false;
		Coarse = static_cast<U32>(Result.Mesh.Triangles.size());
		G.Stats = Result.Stats;
		G.TargetTriangles = Target;
		G.Witnesses = std::move(Result.Witnesses);
		Job.Output.clear();
		if (!PartitionParents(H.Leaves, Children, Result.Mesh, Job)) return false;
		if (Job.Output.size() <= NumParents || Target <= 1) break;
		const U32 Floor = (std::max)(1u, MaxTriangles / 2);
		if (PerParent > Floor) PerParent = (std::max)(Floor, PerParent - 2);
		else PerParent = (std::max)(1u, PerParent / 2);
		U32 NewTarget = (std::min)(Total / 2, NumParents * PerParent);
		if (NewTarget >= Target) NewTarget = (std::max)(1u, Target / 2);
		Target = NewTarget;
		if (Attempt >= 64) break;
	}
	if (!FitsBudget(Total, Coarse, Children.size(), Job.Output.size())) Job.Output.clear();
	return true;
}

inline bool Dispatch(const FHierarchy& H, const FOwnership& Owners, std::vector<FJob>& Jobs,
	const FBuildOptions& Options = {})
{
	// UE 5.6 ClusterDAG.cpp:494-562. Only independent reductions execute
	// concurrently. Each worker writes to its own result slot, and the
	// calling thread participates. Joining precedes any graph mutation.
	const auto Workers = (std::min)(Jobs.size(), static_cast<std::size_t>(
		(std::max)(1u, std::thread::hardware_concurrency())));
	std::atomic_size_t Cursor{0};
	const auto Work = [&]()
	{
		for (;;)
		{
			const auto I = Cursor.fetch_add(1, std::memory_order_relaxed);
			if (I >= Jobs.size()) return;
			auto& J = Jobs[I];
			J.Success = Reduce(H, Owners, J, Options);
		}
	};
	{
		std::vector<std::jthread> Threads;
		for (std::size_t I = 1; I < Workers; ++I) Threads.emplace_back(Work);
		Work();
	}
	return std::all_of(Jobs.begin(), Jobs.end(), [](const auto& J) { return J.Success; });
}

inline void RecordStall(FHierarchy& H, const FRejectionStats& S)
{
	++H.StalledGroups;
	auto& T = H.StalledStats;
	T.Collapses += S.Collapses;
	T.Locked += S.Locked;
	T.Topology += S.Topology;
	T.Material += S.Material;
	T.Attribute += S.Attribute;
	T.Fold += S.Fold;
	T.Numerical += S.Numerical;
}

inline bool Generate(FHierarchy& H, const FBuildOptions& Options = {})
{
	FPositions Positions;
	if (!Positions.Initialize(H)) return false;
	FIndices Cut(H.Leaves.ClusterCount);
	std::iota(Cut.begin(), Cut.end(), 0u);
	FAdjacency Adj;
	if (!Topology(H, Cut, KNone, &Adj)) return false;

	U32 Level = 1;
	U32 Variant = 0;
	while (Cut.size() > 1)
	{
		std::vector<FJob> Jobs;
		if (!MakeGroups(H, Cut, Adj, Variant, Jobs)) return false;
		FOwnership Owners;
		Owners.AddExternalLocks(Options.ExternalLockedPositions);
		for (U32 J = 0; J < Jobs.size(); ++J)
			for (U32 I : Jobs[J].Group.Children) Owners.Add(H.Clusters[I], J);
		if (!Dispatch(H, Owners, Jobs, Options)) return false;
		const auto First = static_cast<U32>(H.Clusters.size());
		for (auto& Job : Jobs)
		{
			auto& G = Job.Group;
			if (H.Clusters.size() + Job.Output.size() >= KNone || H.StalledGroups == KNone) return false;
			if (Job.Output.empty() || Job.Output.size() > G.Children.size())
			{
				RecordStall(H, G.Stats);
				continue;
			}
			bool Installed = Positions.Install(Job.Output, H, G.Children, true);
			if (!Installed)
			{
				if (Positions.Next == KNone) return false;
				// The outward pass can move a parent position onto a point
				// owned by another group. Fall back to the established
				// no-preserve reduction so the group does not stall.
				if (Options.bPreserveArea)
				{
					if (!Reduce(H, Owners, Job, FBuildOptions{})) return false;
					if (Job.Output.empty() || Job.Output.size() > G.Children.size())
					{
						RecordStall(H, G.Stats);
						continue;
					}
					Installed = Positions.Install(Job.Output, H, G.Children, true);
					if (!Installed && Positions.Next == KNone) return false;
				}
				if (!Installed)
				{
					++G.Stats.Topology;
					RecordStall(H, G.Stats);
					continue;
				}
			}
			for (auto& Parent : Job.Output)
			{
				G.Parents.push_back(static_cast<U32>(H.Clusters.size()));
				H.Clusters.push_back(std::move(Parent));
			}
			FNode Node;
			Node.Level = Level;
			Node.GeneratingGroup = static_cast<U32>(H.Groups.size());
			const auto Locks = Owners.Locks(H, G.Children);
			if (!SameBoundary(H, G, Locks) || !Metrics(H, G, Locks, Node, G.LocalError)) return false;
			for (auto I : G.Children) H.Nodes[I].ConsumingGroup = Node.GeneratingGroup;
			H.Nodes.insert(H.Nodes.end(), G.Parents.size(), Node);
			H.Groups.push_back(std::move(G));
		}
		if (First == H.Clusters.size())
		{
			// A pass without any accepted replacement retries with the
			// opposite Morton extreme and more balanced group counts. The UE
			// loop always installs parents; Maho's hard cross-group locks can
			// still reject one grouping, so a bounded deterministic sequence
			// of regroupings is the last resort before leaving roots.
			if (Variant >= 7) break;
			++Variant;
			continue;
		}
		// Every accepted group strictly decreases the cut. Stalled clusters
		// retain their identities and may rejoin different neighbors.
		std::erase_if(Cut, [&](auto I) { return H.Nodes[I].ConsumingGroup != KNone; });
		for (U32 I = First; I < H.Clusters.size(); ++I) Cut.push_back(I);
		if (!Topology(H, Cut, First, &Adj)) return false;
		++Level;
		Variant = 0;
	}
	H.Roots = std::move(Cut);
	return true;
}
} // namespace Maho::GeometryBuilder::Hierarchy::Dag
