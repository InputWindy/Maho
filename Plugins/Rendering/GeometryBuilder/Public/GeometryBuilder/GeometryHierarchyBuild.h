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

// UE 5.6 ClusterDAG.cpp:306-490 supplies the shared-edge priority and
// 8..32 range. Use the A4 spatial index and connected-region growth instead
// of adding an external graph partitioner. Spatial links never create edges.
inline bool MakeGroups(const FHierarchy& H, const FIndices& Cut, const FAdjacency& Adj,
	bool Retry, std::vector<FJob>& Jobs)
{
	FVec3 Min = H.Clusters[Cut.front()].Bounds.Center, Max = Min;
	for (U32 I : Cut) Leaf::Include(Min, Max, H.Clusters[I].Bounds.Center);
	const auto Extent = Wide(Max) - Wide(Min);
	const double Size = (std::max)({ Extent.X, Extent.Y, Extent.Z });
	const auto Axis = [Size](double X) { return Size ? static_cast<U32>(X / Size * 1023.0) : 0u; };
	std::vector<Leaf::FFace> Points(Cut.size());
	for (U32 I = 0; I < Cut.size(); ++I)
	{
		const auto V = Wide(H.Clusters[Cut[I]].Bounds.Center);
		const auto D = Retry ? Wide(Max) - V : V - Wide(Min);
		Points[I].Center = D;
		if (!BinaryData::EncodeMorton3D(Axis(D.X), Axis(D.Y), Axis(D.Z), Points[I].Morton)) return false;
	}
	Leaf::FSeedIndex Seeds(Points);
	FIndices Weights(Cut.size());
	FIndices Frontier;
	U32 Remaining = static_cast<U32>(Cut.size());
	// A stalled pass retries from the opposite spatial extreme with a
	// different balanced group count to release previously locked seams.
	U32 Batches = (Remaining + KMaxChildren - 1) / KMaxChildren;
	if (Retry && Batches > 1) ++Batches;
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
			for (U32 Neighbor : Adj[Choice])
			{
				if (Weights[Neighbor] == KNone) continue;
				if (!Weights[Neighbor]) Frontier.push_back(Neighbor);
				++Weights[Neighbor];
			}
		}
		for (U32 T : Frontier) if (Weights[T] != KNone) Weights[T] = 0;
	}
	return true;
}

// A4's locality test can leave a sparse island in its own cluster. Aim
// for two children per parent, respecting the capacity AND occupied area.
// BVHCluster.h:72-147 uses squared extent as a projected-work proxy.
// Preserve the original density: given K parent slots, a merge can use
// at most N/K child footprints. Never fill a remote hole to meet a quota.
inline void PackIslands(const FDirectory& D, std::span<const FCluster> Children, FJob& Job)
{
	auto& Clusters = Job.Output;
	const auto Budget = (Children.size() + 1) / 2;
	if (Clusters.size() <= Budget) return;
	double MaxExtent2 = 0;
	for (const auto& C : Children)
		MaxExtent2 = (std::max)(MaxExtent2, (Wide(C.Bounds.Max) - Wide(C.Bounds.Min)).LengthSquared());
	const double Limit = MaxExtent2 * static_cast<double>(Children.size()) / static_cast<double>(Budget);
	std::size_t Remaining = Clusters.size();
	const auto& S = D.Settings;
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
			if (Extent2 > Limit) continue;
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

inline bool Reduce(const FHierarchy& H, const FOwnership& Owners, FJob& Job)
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
	// Triangle budget and actual cluster budget are independent. A hard
	// seam may need three attribute vertices per surviving triangle.
	G.TargetTriangles = Total / 2;
	FReduction Result;
	if (!Simplify(H.Leaves, Children, Locks, G.TargetTriangles, Result)
		|| Result.Witnesses.size() != Total || Result.Mesh.Triangles.empty()
		|| Result.Mesh.Triangles.size() > Total) return false;
	G.Stats = Result.Stats;
	if (Result.Mesh.Triangles.size() == Total) return !G.Stats.Collapses;
	if (!FitsBudget(Total, Result.Mesh.Triangles.size(), Children.size(), 1)) return true;
	G.Witnesses = std::move(Result.Witnesses);
	if (!PartitionParents(H.Leaves, Children, Result.Mesh, Job)) return false;
	if (!FitsBudget(Total, Result.Mesh.Triangles.size(), Children.size(), Job.Output.size())) Job.Output.clear();
	return true;
}

inline bool Dispatch(const FHierarchy& H, const FOwnership& Owners, std::vector<FJob>& Jobs)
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
			J.Success = Reduce(H, Owners, J);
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

inline bool Generate(FHierarchy& H)
{
	FPositions Positions;
	if (!Positions.Initialize(H)) return false;
	FIndices Cut(H.Leaves.ClusterCount);
	std::iota(Cut.begin(), Cut.end(), 0u);
	FAdjacency Adj;
	if (!Topology(H, Cut, KNone, &Adj)) return false;

	U32 Level = 1;
	bool Retry = false;
	while (Cut.size() > 1)
	{
		std::vector<FJob> Jobs;
		if (!MakeGroups(H, Cut, Adj, Retry, Jobs)) return false;
		FOwnership Owners;
		for (U32 J = 0; J < Jobs.size(); ++J)
			for (U32 I : Jobs[J].Group.Children) Owners.Add(H.Clusters[I], J);
		if (!Dispatch(H, Owners, Jobs)) return false;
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
			if (!Positions.Install(Job.Output, H, G.Children, true))
			{
				if (Positions.Next == KNone) return false;
				++G.Stats.Topology;
				RecordStall(H, G.Stats);
				continue;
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
			if (Retry || Cut.size() <= KMaxChildren) break;
			Retry = true;
			continue;
		}
		// Every accepted group strictly decreases face count. Stalled
		// clusters retain their identities and may rejoin different neighbors.
		std::erase_if(Cut, [&](auto I) { return H.Nodes[I].ConsumingGroup != KNone; });
		for (U32 I = First; I < H.Clusters.size(); ++I) Cut.push_back(I);
		if (!Topology(H, Cut, First, &Adj)) return false;
		++Level;
		Retry = false;
	}
	H.Roots = std::move(Cut);
	return true;
}
} // namespace Maho::GeometryBuilder::Hierarchy::Dag
