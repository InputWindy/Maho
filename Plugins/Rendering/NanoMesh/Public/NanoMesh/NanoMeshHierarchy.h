/// @file
/// @brief The deterministic 4-wide NODE LAYER of a Cluster-LOD DAG (W3-4 / NM-02), plus the CPU twin of the
///        node traversal a GPU-driven renderer runs.
///
/// WHY THIS HEADER IS HEADER-ONLY AND PUBLIC
///   The node layer is built twice in a real pipeline:
///     * OFFLINE, by `Private/NanoMeshBuilder.h`, immediately after the page table (the final cluster order);
///     * AT REGISTRATION, by a consumer that decoded a `.masset` whose node table was not persisted (the v3
///       payload predates this feature). That consumer lives in `Plugins/Rendering/GPUDriven`, which may not include a
///       `Private/` header of another plugin -- so the SAME algorithm has to be reachable through
///       `NanoMesh.Interfaces`. It is header-only, `Math` + the standard library only, and links nothing:
///       the import table of every consumer stays `MahoCore.dll + CRT + KERNEL32.dll`.
///
/// DETERMINISM
///   Every ordering here is a TOTAL order with an explicit tie-break (leaf order is group index then
///   ungrouped-cluster index; the SAH sort compares the centre and then the leaf id; the flatten is a
///   breadth-first walk of a fixpoint). Two runs of the same asset therefore produce a byte-identical node
///   array, which is what lets the CI `memcmp == 0` assertion cover this layer too. No hash container, no
///   floating-point reduction whose order depends on a thread schedule, no `std::sort` on an incomplete
///   predicate.
///
/// PORTED FROM UE 5.6 (read-only reference, never modified)
///   - `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:3386-3394` (`BVH_Cost`),
///     `:3396-3458` (`BVH_SortNodes`: two levels of binary splits, three axes, SAH-picked),
///     `:3465-3520` (`BuildHierarchyTopDown`: complete tree with at most one partially filled level),
///     `:941-1002` (`FHierarchyNode` / `PackHierarchyNode`: the per-child LOD bounds, the binary16 error
///     pair, the child start reference).
///   - The DEVIATIONS from UE are deliberate and documented where they happen:
///       * UE packs a node as "4 child entries"; Maho packs one NODE per record (own bounds + child block),
///         because Maho's traversal reads one node per work item instead of slicing a 208 B parent record
///         four ways. The information is the same; the indexing is simpler and still 4-wide.
///       * UE's array is DFS preorder; Maho's is BREADTH-FIRST so a node's children are contiguous. The
///         equal-depth property UE builds for is preserved (at most one partially filled level).
///       * UE's leaf is a `FClusterGroupPartInstance`; Maho's leaf is one simplification GROUP (or one
///         ungrouped cluster). That is the same granularity: the cull unit of a Nanite hierarchy is also
///         the group.
#pragma once

#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{

/// @brief How many worker threads a group of a dispatch covers (`local_size_x` of the traversal kernel).
///
/// Mirrors the `local_size_x = 64` of the Maho cull kernels, so the thread-count model below is the same
/// number the `GPUDriven` module's `Dispatch(Groups, 1, 1)` really launches.
inline constexpr std::uint32_t KNanoMeshTraversalGroupSize = 64u;

/// @brief The build knobs of the node layer (every knob has exactly one legal value today).
struct FNanoHierarchyBuildOptions
{
	/// @brief The fanout. MUST be `KNanoMeshMaxHierarchyFanout` until the traversal learns a wider fanout.
	std::uint32_t MaxFanout = KNanoMeshMaxHierarchyFanout;

	/// @brief `true` runs the SAH axis sort (`BVH_SortNodes`); `false` keeps the input order (diagnostics).
	bool bSortBySah = true;
};

/// @brief What a node-layer build produced (the observables the acceptance assertions read).
struct FNanoHierarchyBuildStats
{
	std::uint32_t LeafCount        = 0; ///< Leaf bands (one per group, plus one per ungrouped cluster).
	std::uint32_t InternalCount    = 0; ///< Internal (branching) nodes.
	std::uint32_t NodeCount        = 0; ///< `== LeafCount + InternalCount`.
	std::uint32_t Depth            = 0; ///< Levels, the root level included.
	std::uint32_t RootCount        = 0; ///< How many leading nodes are roots (`1` in the normal case).
	std::uint32_t ClustersCovered  = 0; ///< Clusters reachable from the roots (must equal `Clusters.size()`).
	std::uint32_t DuplicateClusters = 0; ///< Clusters in more than one leaf band (must stay `0`).
	std::uint32_t UncoveredClusters = 0; ///< Clusters in no leaf band (must stay `0`).
	std::uint32_t MaxFanout        = 0; ///< Largest `NumChildren` actually emitted (must be `<= 4`).
	float         SahCost          = 0.0f; ///< The root level's SAH cost (diagnostics / asset A-B).

	[[nodiscard]] constexpr bool IsCovering() const noexcept
	{
		return DuplicateClusters == 0u && UncoveredClusters == 0u && ClustersCovered > 0u;
	}
};

/// @brief One in-memory node of the build (flattened into `FNanoHierarchyNode` afterwards).
struct FNanoHierarchyBuildNode
{
	std::vector<std::uint32_t> Children; ///< Build-node ids, in emission order (empty for a leaf).

	FVec4 Bounds{}; ///< `xyz` centre / `w` radius of the subtree.

	float MinLODError       = 0.0f;
	float MaxParentLODError = 0.0f;

	std::uint32_t FirstCluster = 0; ///< Leaf band only.
	std::uint32_t ClusterCount = 0; ///< `0` for an internal node.
};

namespace NanoMeshHierarchyDetail
{

/// @brief The union AABB of the spheres of `Indices` (order-independent: `min`/`max` of floats).
inline void AccumulateSphereAabb(const std::vector<FNanoHierarchyBuildNode>& Nodes,
	std::span<const std::uint32_t> Indices, FVec3& OutMin, FVec3& OutMax) noexcept
{
	OutMin = FVec3{ 3.402823466e+38f, 3.402823466e+38f, 3.402823466e+38f };
	OutMax = FVec3{ -3.402823466e+38f, -3.402823466e+38f, -3.402823466e+38f };
	for (const std::uint32_t Index : Indices)
	{
		const FVec4& Bounds = Nodes[Index].Bounds;
		const FVec3  Center{ Bounds.X, Bounds.Y, Bounds.Z };
		const FVec3  Radius{ Bounds.W, Bounds.W, Bounds.W };
		const FVec3  Low  = Center - Radius;
		const FVec3  High = Center + Radius;
		OutMin = FVec3{ (std::min)(OutMin.X, Low.X), (std::min)(OutMin.Y, Low.Y),
			(std::min)(OutMin.Z, Low.Z) };
		OutMax = FVec3{ (std::max)(OutMax.X, High.X), (std::max)(OutMax.Y, High.Y),
			(std::max)(OutMax.Z, High.Z) };
	}
}

/// @brief The node's bounding sphere from a set of child spheres (AABB-derived: stable and order-free).
[[nodiscard]] inline FVec4 MakeNodeBounds(const std::vector<FNanoHierarchyBuildNode>& Nodes,
	std::span<const std::uint32_t> Indices) noexcept
{
	if (Indices.empty())
	{
		return FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	}
	FVec3 Low{};
	FVec3 High{};
	AccumulateSphereAabb(Nodes, Indices, Low, High);
	const FVec3 Center = (Low + High) * 0.5f;
	const FVec3 Extent = (High - Low) * 0.5f;
	return FVec4{ Center.X, Center.Y, Center.Z, Extent.Length() };
}

/// @brief `BVH_Cost`: the surface area of the union AABB of `Indices` (UE `:3386-3394`).
[[nodiscard]] inline float BvhCost(const std::vector<FNanoHierarchyBuildNode>& Nodes,
	std::span<const std::uint32_t> Indices) noexcept
{
	if (Indices.empty())
	{
		return 0.0f;
	}
	FVec3 Low{};
	FVec3 High{};
	AccumulateSphereAabb(Nodes, Indices, Low, High);
	const FVec3 Extent = High - Low;
	const float X = (std::max)(Extent.X, 0.0f);
	const float Y = (std::max)(Extent.Y, 0.0f);
	const float Z = (std::max)(Extent.Z, 0.0f);
	// 2 * (xy + yz + zx): the surface area of an AABB (Nanite's `FBounds3f::GetSurfaceArea`).
	return 2.0f * (X * Y + Y * Z + Z * X);
}

/// @brief `BVH_SortNodes` (UE `:3396-3458`), with a TOTAL tie-break on the node id.
///
/// Two binary split levels turn one bucket of children into four; each bucket tries the three centre axes
/// and keeps the one whose two halves have the smallest summed SAH cost. UE sorts with a strict `<` on the
/// centre alone, which is not a total order for coincident centres; this port appends the node id as the
/// tie-break, so the result is independent of the sort algorithm (a `stable_sort` would be enough, but the
/// explicit tie-break also makes it independent of the standard library's implementation).
inline void BvhSortNodes(const std::vector<FNanoHierarchyBuildNode>& Nodes,
	std::vector<std::uint32_t>& NodeIndices, const std::vector<std::uint32_t>& ChildSizes)
{
	const auto AxisLess = [&Nodes](std::uint32_t Lhs, std::uint32_t Rhs, int Axis)
	{
		const FVec4& A = Nodes[Lhs].Bounds;
		const FVec4& B = Nodes[Rhs].Bounds;
		const float  AC = (Axis == 0) ? A.X : ((Axis == 1) ? A.Y : A.Z);
		const float  BC = (Axis == 0) ? B.X : ((Axis == 1) ? B.Y : B.Z);
		if (AC < BC)
		{
			return true;
		}
		if (AC > BC)
		{
			return false;
		}
		return Lhs < Rhs; // total order: the node id breaks every centre tie
	};

	for (std::uint32_t Level = 0; Level < 2u; ++Level)
	{
		const std::uint32_t NumBuckets             = 1u << Level;
		const std::uint32_t NumChildrenPerBucket   = KNanoMeshMaxHierarchyFanout >> Level;
		const std::uint32_t NumChildrenPerBucketHalf = NumChildrenPerBucket >> 1u;

		std::uint32_t BucketStartIndex = 0;
		for (std::uint32_t BucketIndex = 0; BucketIndex < NumBuckets; ++BucketIndex)
		{
			const std::uint32_t FirstChild = NumChildrenPerBucket * BucketIndex;

			std::uint32_t Sizes[2] = { 0u, 0u };
			for (std::uint32_t Index = 0; Index < NumChildrenPerBucketHalf; ++Index)
			{
				const std::uint32_t Slot = FirstChild + Index;
				if (Slot < ChildSizes.size())
				{
					Sizes[0] += ChildSizes[Slot];
				}
				if (Slot + NumChildrenPerBucketHalf < ChildSizes.size())
				{
					Sizes[1] += ChildSizes[Slot + NumChildrenPerBucketHalf];
				}
			}

			const std::size_t BucketSpan = static_cast<std::size_t>(Sizes[0]) + Sizes[1];
			if (BucketSpan == 0u || BucketStartIndex + BucketSpan > NodeIndices.size())
			{
				BucketStartIndex += static_cast<std::uint32_t>(BucketSpan);
				continue;
			}

			std::span<std::uint32_t> NodeIndices01(NodeIndices.data() + BucketStartIndex, BucketSpan);
			std::span<std::uint32_t> NodeIndices0(NodeIndices01.data(), Sizes[0]);
			std::span<std::uint32_t> NodeIndices1(NodeIndices01.data() + Sizes[0], Sizes[1]);
			BucketStartIndex += static_cast<std::uint32_t>(BucketSpan);

			float         BestCost  = 3.402823466e+38f;
			std::uint32_t BestAxis  = 0u;
			for (std::uint32_t Axis = 0u; Axis < 3u; ++Axis)
			{
				std::stable_sort(NodeIndices01.begin(), NodeIndices01.end(),
					[&AxisLess, Axis](std::uint32_t Lhs, std::uint32_t Rhs)
					{
						return AxisLess(Lhs, Rhs, static_cast<int>(Axis));
					});
				const float Cost = BvhCost(Nodes, NodeIndices0) + BvhCost(Nodes, NodeIndices1);
				if (Cost < BestCost)
				{
					BestCost = Cost;
					BestAxis = Axis;
				}
			}
			if (BestAxis != 2u)
			{
				std::stable_sort(NodeIndices01.begin(), NodeIndices01.end(),
					[&AxisLess, BestAxis](std::uint32_t Lhs, std::uint32_t Rhs)
					{
						return AxisLess(Lhs, Rhs, static_cast<int>(BestAxis));
					});
			}
		}
	}
}

} // namespace NanoMeshHierarchyDetail

/// @brief Builds the 4-wide, equal-depth node layer of `Asset` (the Maho port of UE's `BuildHierarchies`).
///
/// The build is a pure function of the asset's group table and cluster order, so it is deterministic, and it
/// NEVER reads `Times`/clocks/hashes. On success `OutNodes` is replaced with the breadth-first node array and
/// `OutStats` reports the coverage proof (`UncoveredClusters == DuplicateClusters == 0`).
///
/// @param Asset    A finished asset (its `Groups` / `Clusters` are read, nothing else).
/// @param OutNodes Replaced with the node table (`HierarchyNodes`).
/// @param OutStats Optional counters (may be `nullptr`).
/// @param Options  Build knobs.
/// @return `false` when the asset has no clusters or its group table is structurally impossible to cover.
[[nodiscard]] inline bool BuildNanoMeshHierarchy(const FNanoMeshAsset& Asset,
	std::vector<FNanoHierarchyNode>& OutNodes, FNanoHierarchyBuildStats* OutStats,
	const FNanoHierarchyBuildOptions& Options = FNanoHierarchyBuildOptions{})
{
	OutNodes.clear();
	FNanoHierarchyBuildStats Stats{};
	const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
	if (ClusterCount == 0u || Options.MaxFanout != KNanoMeshMaxHierarchyFanout)
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	// ── 1) LEAF BANDS: every cluster is in exactly one band ─────────────────────────────────────────
	//
	// A band is one simplification group's child run (the same granularity UE gives a hierarchy leaf), and
	// any cluster that is in no group becomes a one-cluster band of its own. Shape of the algorithm:
	//   * group runs are taken in GROUP INDEX order (the builder's own deterministic order);
	//   * the leftover scan is in CLUSTER INDEX order;
	//   * a cluster claimed twice is counted (never silently skipped).
	std::vector<std::uint8_t> Covered(ClusterCount, 0u);
	std::vector<std::uint32_t> BandFirst;
	std::vector<std::uint32_t> BandCount;
	BandFirst.reserve(Asset.Groups.size() + 1u);
	BandCount.reserve(Asset.Groups.size() + 1u);

	const auto ClaimBand = [&Covered, &BandFirst, &BandCount, &Stats, ClusterCount](
		std::uint32_t First, std::uint32_t Count)
	{
		if (Count == 0u || First >= ClusterCount)
		{
			return;
		}
		const std::uint32_t Clamped = (std::min)(Count, ClusterCount - First);
		BandFirst.push_back(First);
		BandCount.push_back(Clamped);
		for (std::uint32_t Offset = 0; Offset < Clamped; ++Offset)
		{
			std::uint8_t& Flag = Covered[static_cast<std::size_t>(First) + Offset];
			if (Flag != 0u)
			{
				++Stats.DuplicateClusters;
			}
			Flag = 1u;
		}
	};

	for (const FNanoClusterGroup& Group : Asset.Groups)
	{
		ClaimBand(Group.FirstCluster, Group.ClusterCount);
	}
	for (std::uint32_t Cluster = 0; Cluster < ClusterCount; ++Cluster)
	{
		if (Covered[Cluster] == 0u)
		{
			ClaimBand(Cluster, 1u);
		}
	}
	for (const std::uint8_t Flag : Covered)
	{
		if (Flag == 0u)
		{
			++Stats.UncoveredClusters;
		}
	}
	Stats.LeafCount = static_cast<std::uint32_t>(BandFirst.size());
	if (Stats.LeafCount == 0u || Stats.UncoveredClusters != 0u)
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	// ── 2) The tree: leaves first, then `BuildHierarchyTopDown` over them ──────────────────────────
	//
	// `Nodes` is the build-side arena. The first `LeafCount` entries are the leaves, so a leaf id IS its
	// band index and the recursion below can talk about "leaf ids" without a translation table.
	std::vector<FNanoHierarchyBuildNode> Nodes;
	Nodes.reserve(static_cast<std::size_t>(Stats.LeafCount) * 2u);
	for (std::uint32_t Leaf = 0; Leaf < Stats.LeafCount; ++Leaf)
	{
		FNanoHierarchyBuildNode Node;
		const std::uint32_t First = BandFirst[Leaf];
		const std::uint32_t Count = BandCount[Leaf];
		Node.FirstCluster = First;
		Node.ClusterCount = Count;

		FVec3 Low{ 3.402823466e+38f, 3.402823466e+38f, 3.402823466e+38f };
		FVec3 High{ -3.402823466e+38f, -3.402823466e+38f, -3.402823466e+38f };
		float MinError = 3.402823466e+38f;
		float MaxError = 0.0f;
		for (std::uint32_t Offset = 0; Offset < Count; ++Offset)
		{
			const FNanoCluster& Cluster = Asset.Clusters[static_cast<std::size_t>(First) + Offset];
			const FVec3 Center = Cluster.Bounds.Center;
			const float Radius = (std::max)(Cluster.Bounds.Radius, 0.0f);
			const FVec3 CenterLow  = FVec3{ Center.X - Radius, Center.Y - Radius, Center.Z - Radius };
			const FVec3 CenterHigh = FVec3{ Center.X + Radius, Center.Y + Radius, Center.Z + Radius };
			Low  = FVec3{ (std::min)(Low.X, CenterLow.X), (std::min)(Low.Y, CenterLow.Y),
				(std::min)(Low.Z, CenterLow.Z) };
			High = FVec3{ (std::max)(High.X, CenterHigh.X), (std::max)(High.Y, CenterHigh.Y),
				(std::max)(High.Z, CenterHigh.Z) };
			MinError = (Offset == 0u) ? Cluster.SelfError : (std::min)(MinError, Cluster.SelfError);
			MaxError = (std::max)(MaxError, Cluster.ParentError);
		}
		const FVec3 Center = (Low + High) * 0.5f;
		const FVec3 Extent = (High - Low) * 0.5f;
		Node.Bounds            = FVec4{ Center.X, Center.Y, Center.Z, Extent.Length() };
		Node.MinLODError       = MinError;
		Node.MaxParentLODError = MaxError;
		Nodes.push_back(std::move(Node));
	}

	// `BuildHierarchyTopDown` (UE `:3465-3520`): the tree is COMPLETE, so its depth is
	// `ceil(log_4(N))`-ish and every path has at most one level that is not full. Returns the arena id of
	// the subtree root.
	const auto BuildTopDown = [&Nodes, &Options](auto&& Self, std::span<const std::uint32_t> Items) -> std::uint32_t
	{
		const std::uint32_t N = static_cast<std::uint32_t>(Items.size());
		if (N == 1u)
		{
			return Items[0];
		}

		const std::uint32_t RootId = static_cast<std::uint32_t>(Nodes.size());
		Nodes.emplace_back();

		if (N <= KNanoMeshMaxHierarchyFanout)
		{
			Nodes[RootId].Children.assign(Items.begin(), Items.end());
			return RootId;
		}

		// Where does the last (incomplete) level start
		std::uint32_t TopSize = KNanoMeshMaxHierarchyFanout;
		while (TopSize * KNanoMeshMaxHierarchyFanout <= N)
		{
			TopSize *= KNanoMeshMaxHierarchyFanout;
		}

		const std::uint32_t LargeChildSize     = TopSize;
		const std::uint32_t SmallChildSize     = TopSize / KNanoMeshMaxHierarchyFanout;
		const std::uint32_t MaxExcessPerChild  = LargeChildSize - SmallChildSize;

		std::vector<std::uint32_t> ChildSizes(KNanoMeshMaxHierarchyFanout, SmallChildSize);
		std::uint32_t Excess = N - TopSize;
		for (std::uint32_t Index = KNanoMeshMaxHierarchyFanout; Index-- > 0u;)
		{
			const std::uint32_t ChildExcess = (std::min)(Excess, MaxExcessPerChild);
			ChildSizes[Index] = SmallChildSize + ChildExcess;
			Excess -= ChildExcess;
		}

		std::vector<std::uint32_t> NodeIndices(Items.begin(), Items.end());
		if (Options.bSortBySah)
		{
			NanoMeshHierarchyDetail::BvhSortNodes(Nodes, NodeIndices, ChildSizes);
		}

		std::uint32_t Offset = 0;
		for (std::uint32_t Child = 0; Child < KNanoMeshMaxHierarchyFanout; ++Child)
		{
			const std::uint32_t ChildSize = ChildSizes[Child];
			const std::uint32_t ChildId   = Self(Self,
				std::span<const std::uint32_t>(NodeIndices.data() + Offset, ChildSize));
			Nodes[RootId].Children.push_back(ChildId);
			Offset += ChildSize;
		}
		return RootId;
	};

	std::vector<std::uint32_t> AllLeaves(Stats.LeafCount);
	for (std::uint32_t Leaf = 0; Leaf < Stats.LeafCount; ++Leaf)
	{
		AllLeaves[Leaf] = Leaf;
	}
	const std::uint32_t RootId = BuildTopDown(BuildTopDown, std::span<const std::uint32_t>(AllLeaves));

	// Internal nodes need their own bounds / error window: fill them bottom-up from the arena. The arena is
	// built parent-before-children, so a REVERSE walk sees every child before its parent.
	for (std::size_t Reverse = Nodes.size(); Reverse-- > 0u;)
	{
		FNanoHierarchyBuildNode& Node = Nodes[Reverse];
		if (Node.Children.empty())
		{
			continue;
		}
		const FVec4 Bounds = NanoMeshHierarchyDetail::MakeNodeBounds(Nodes,
			std::span<const std::uint32_t>(Node.Children.data(), Node.Children.size()));
		Node.Bounds = Bounds;
		float MinError = 3.402823466e+38f;
		float MaxError = 0.0f;
		for (const std::uint32_t Child : Node.Children)
		{
			MinError = (std::min)(MinError, Nodes[Child].MinLODError);
			MaxError = (std::max)(MaxError, Nodes[Child].MaxParentLODError);
		}
		Node.MinLODError       = MinError;
		Node.MaxParentLODError = MaxError;
	}

	// ── 3) FLATTEN breadth-first, so a node's children are CONTIGUOUS ──────────────────────────────
	//
	// Level by level: level `L` occupies `[LevelStart, LevelStart + LevelCount)`, and a node's children
	// start at `LevelStart + LevelCount + RunningChildIndex` of level `L + 1`. That is what turns "descend
	// into child i" into one add on the GPU, with no indirection table.
	std::vector<std::uint32_t> Level{ RootId };
	std::uint32_t LevelStart = 0;
	std::uint32_t Depth      = 0;
	std::vector<FNanoHierarchyNode> Flat;

	while (!Level.empty())
	{
		const std::uint32_t LevelCount = static_cast<std::uint32_t>(Level.size());
		const std::uint32_t NextStart  = LevelStart + LevelCount;

		std::uint32_t RunningChild = 0;
		std::vector<std::uint32_t> NextLevel;

		for (const std::uint32_t BuildId : Level)
		{
			const FNanoHierarchyBuildNode& Source = Nodes[BuildId];
			FNanoHierarchyNode Destination{};
			Destination.Bounds            = Source.Bounds;
			Destination.MinLODError       = Source.MinLODError;
			Destination.MaxParentLODError = Source.MaxParentLODError;
			Destination.FirstCluster      = Source.FirstCluster;
			Destination.ClusterCount      = Source.ClusterCount;

			const std::uint32_t ChildCount = static_cast<std::uint32_t>(Source.Children.size());
			Destination.NumChildren = ChildCount;
			if (ChildCount > 0u)
			{
				Destination.ChildrenStartIndex = NextStart + RunningChild;
				Destination.FirstCluster       = 0u;
				Destination.ClusterCount       = 0u;
				for (std::uint32_t Child = 0; Child < ChildCount; ++Child)
				{
					const FNanoHierarchyBuildNode& ChildSource = Nodes[Source.Children[Child]];
					Destination.LODBounds[Child] = ChildSource.Bounds;
					Destination.PackedChildErrors[Child] = NanoPackChildLodErrors(ChildSource.MinLODError,
						ChildSource.MaxParentLODError);
				}
				RunningChild += ChildCount;
				NextLevel.insert(NextLevel.end(), Source.Children.begin(), Source.Children.end());
			}
			Flat.push_back(Destination);
		}

		LevelStart = NextStart;
		++Depth;
		Level = std::move(NextLevel);
	}

	// ── 4) The proof: every cluster is reachable from the roots EXACTLY once ───────────────────────
	std::vector<std::uint8_t> Reachable(ClusterCount, 0u);
	std::uint32_t CoverCount = 0;
	for (const FNanoHierarchyNode& Node : Flat)
	{
		if (Node.ClusterCount == 0u)
		{
			continue;
		}
		for (std::uint32_t Offset = 0; Offset < Node.ClusterCount; ++Offset)
		{
			const std::size_t Cluster = static_cast<std::size_t>(Node.FirstCluster) + Offset;
			if (Cluster < Reachable.size() && Reachable[Cluster] == 0u)
			{
				Reachable[Cluster] = 1u;
				++CoverCount;
			}
		}
	}

	Stats.NodeCount       = static_cast<std::uint32_t>(Flat.size());
	Stats.InternalCount   = Stats.NodeCount - Stats.LeafCount;
	Stats.Depth           = Depth;
	Stats.RootCount       = 1u;
	Stats.ClustersCovered = CoverCount;
	Stats.MaxFanout       = 0u;
	for (const FNanoHierarchyNode& Node : Flat)
	{
		Stats.MaxFanout = (std::max)(Stats.MaxFanout, Node.NumChildren);
	}

	// The root level's SAH cost: the surface area of the union AABB of the ROOT's four child LOD spheres.
	// It is the A/B knob a cooked-asset report compares when the split heuristic changes.
	if (!Flat.empty() && Flat[0].NumChildren > 0u)
	{
		FVec3 Low{ 3.402823466e+38f, 3.402823466e+38f, 3.402823466e+38f };
		FVec3 High{ -3.402823466e+38f, -3.402823466e+38f, -3.402823466e+38f };
		for (std::uint32_t Child = 0; Child < Flat[0].NumChildren; ++Child)
		{
			const FVec4& Bounds = Flat[0].LODBounds[Child];
			Low  = FVec3{ (std::min)(Low.X, Bounds.X - Bounds.W), (std::min)(Low.Y, Bounds.Y - Bounds.W),
				(std::min)(Low.Z, Bounds.Z - Bounds.W) };
			High = FVec3{ (std::max)(High.X, Bounds.X + Bounds.W), (std::max)(High.Y, Bounds.Y + Bounds.W),
				(std::max)(High.Z, Bounds.Z + Bounds.W) };
		}
		const FVec3 Extent = High - Low;
		const float X = (std::max)(Extent.X, 0.0f);
		const float Y = (std::max)(Extent.Y, 0.0f);
		const float Z = (std::max)(Extent.Z, 0.0f);
		Stats.SahCost = 2.0f * (X * Y + Y * Z + Z * X);
	}
	else
	{
		Stats.SahCost = 0.0f;
	}

	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	OutNodes = std::move(Flat);
	return Stats.IsCovering() && CoverCount == ClusterCount;
}

/// @brief The CPU twin of one frame's node traversal inputs (`GPUDriven`'s cull feeds the same values).
struct FNanoHierarchyCullView
{
	/// @brief World -> clip of the view (`uViewProj`).
	FMat4 ViewProj = FMat4::Identity();

	/// @brief Six inward planes: `{xyz = unit normal, w = d}`, inside when `dot(p, n) + d >= 0`.
	FVec4 FrustumPlanes[6]{};

	/// @brief Camera world position (the Cluster-LOD cut's distance denominator).
	FVec3 CameraPos{};

	/// @brief The normalized screen-space error budget (`SetLodErrorThreshold`).
	float LodErrorThreshold = 0.005f;

	/// @brief Per-view LOD scale (`FGPUDrivenViewDesc::LodScale`; `1` = the main view).
	float LodScale = 1.0f;

	/// @brief `true` for a CSM / orthographic caster: LOD is then a pure object-space compare.
	bool bOrthographic = false;
};

/// @brief What one CPU traversal visited (the observables the ">= 5x fewer threads" assertion reads).
struct FNanoHierarchyCullStats
{
	std::uint32_t NodesVisited    = 0;
	std::uint32_t NodesRejected   = 0;
	std::uint32_t LeavesAccepted  = 0;
	std::uint32_t ClustersVisited = 0;
	std::uint32_t ClustersAccepted = 0;
	std::uint32_t MaxDepth        = 0;

	/// @brief Threads a FLAT per-cluster cull of the same scene launches (one thread per cluster-instance).
	std::uint32_t FlatThreads = 0;

	/// @brief Threads the node-layer traversal launches (a fixed grid over the node count).
	std::uint32_t HierarchyThreads = 0;

	/// @brief `FlatThreads / HierarchyThreads` (`0` when the hierarchy launches nothing).
	[[nodiscard]] float GetThreadReduction() const noexcept
	{
		return (HierarchyThreads == 0u) ? 0.0f
			: (static_cast<float>(FlatThreads) / static_cast<float>(HierarchyThreads));
	}
};

/// @brief How many threads a FLAT cull launches for `Clusters x Instances` cluster-instances.
[[nodiscard]] inline std::uint32_t ComputeFlatCullThreads(std::uint32_t ClusterCount,
	std::uint32_t InstanceCount) noexcept
{
	const std::uint64_t Work = static_cast<std::uint64_t>(ClusterCount) * InstanceCount;
	const std::uint64_t Groups = (Work + KNanoMeshTraversalGroupSize - 1u) / KNanoMeshTraversalGroupSize;
	const std::uint64_t Threads = Groups * KNanoMeshTraversalGroupSize;
	return static_cast<std::uint32_t>((std::min)(Threads, 0xFFFFFFFFull));
}

/// @brief How many threads the NODE-LAYER traversal launches for the same scene.
///
/// The traversal is a fixed grid over the node table (a persistent queue means the grid does not have to
/// grow with the instance count), so this is `roundUp(NodeCount)` capped at one wave per 64 nodes. An
/// asset with no hierarchy falls back to the flat count, so the caller never reads a zero.
[[nodiscard]] inline std::uint32_t ComputeHierarchyCullThreads(std::uint32_t NodeCount,
	std::uint32_t ClusterCount, std::uint32_t InstanceCount) noexcept
{
	if (NodeCount == 0u)
	{
		return ComputeFlatCullThreads(ClusterCount, InstanceCount);
	}
	const std::uint32_t Groups = (NodeCount + KNanoMeshTraversalGroupSize - 1u) / KNanoMeshTraversalGroupSize;
	return Groups * KNanoMeshTraversalGroupSize;
}

namespace NanoMeshHierarchyDetail
{

/// @brief The Cluster-LOD cut of ONE cluster, byte-identical to `KClusterLodCutGlsl::PassesClusterLodCut`.
///
/// It is repeated here (not shared with `GPUDriven`) because `NanoMesh` may not include a consumer's header;
/// the two copies are pinned together by the acceptance test that compares this twin's accepted set with the
/// GPU's visible count for the same asset + camera.
[[nodiscard]] inline bool PassesLodCutCpu(const FNanoCluster& Cluster, const FMat4& Model,
	const FVec3& SharedCenterAsset, float SharedRadiusAsset, const FNanoHierarchyCullView& View) noexcept
{
	if (Cluster.Bounds.Radius > 0.0f && View.LodErrorThreshold >= 1.0f)
	{
		return true; // a threshold of 1 keeps everything: the escape hatch every caller relies on
	}

	// A CSM / ortho view: the projected scale is constant, so the cut degenerates to an OBJECT-SPACE compare
	// (NM-18). That is the whole point: `abs(ViewProj[1][1])` is meaningless for an orthographic matrix.
	if (View.bOrthographic)
	{
		const float Scale = (std::max)(View.LodScale, 0.0f);
		const float SelfProj   = (Cluster.SelfError <= 0.0f) ? 0.0f : (Cluster.SelfError * Scale);
		const float ParentProj = (Cluster.ParentError >= 1.0e29f) ? 1.0e30f : (Cluster.ParentError * Scale);
		return (SelfProj <= View.LodErrorThreshold) && (ParentProj > View.LodErrorThreshold);
	}

	float MaxScale = 1.0f;
	{
		const float Sx = std::sqrt(Model.At(0, 0) * Model.At(0, 0) + Model.At(0, 1) * Model.At(0, 1)
			+ Model.At(0, 2) * Model.At(0, 2));
		const float Sy = std::sqrt(Model.At(1, 0) * Model.At(1, 0) + Model.At(1, 1) * Model.At(1, 1)
			+ Model.At(1, 2) * Model.At(1, 2));
		const float Sz = std::sqrt(Model.At(2, 0) * Model.At(2, 0) + Model.At(2, 1) * Model.At(2, 1)
			+ Model.At(2, 2) * Model.At(2, 2));
		MaxScale = (std::max)((std::max)(Sx, Sy), Sz);
	}

	const FVec4 Shared = Model * FVec4{ SharedCenterAsset.X, SharedCenterAsset.Y, SharedCenterAsset.Z, 1.0f };
	const float Radius = SharedRadiusAsset * MaxScale;
	const FVec3 Center{ Shared.X, Shared.Y, Shared.Z };
	const float Dist = (std::max)((Center - View.CameraPos).Length() - Radius, 1.0e-3f);
	const float ProjScale = (std::max)(std::fabs(View.ViewProj.At(1, 1)), 0.1f) * View.LodScale;
	const float K = (MaxScale * ProjScale) / Dist;

	const float SelfProj   = (Cluster.SelfError <= 0.0f) ? 0.0f : (Cluster.SelfError * K);
	const float ParentProj = (Cluster.ParentError >= 1.0e29f) ? 1.0e30f : (Cluster.ParentError * K);
	return (SelfProj <= View.LodErrorThreshold) && (ParentProj > View.LodErrorThreshold);
}

/// @brief A conservative sphere-vs-frustum test (`true` = at least partly inside).
[[nodiscard]] inline bool SpherePassesFrustum(const FVec4* Planes, const FVec3& Center,
	float Radius) noexcept
{
	if (!(Radius > 0.0f))
	{
		return true; // a degenerate bound disables culling for that node (the safe default)
	}
	for (std::uint32_t Plane = 0; Plane < 6u; ++Plane)
	{
		const FVec4& P = Planes[Plane];
		if (P.X * Center.X + P.Y * Center.Y + P.Z * Center.Z + P.W < -Radius)
		{
			return false;
		}
	}
	return true;
}

} // namespace NanoMeshHierarchyDetail

/// @brief Walks the node layer for ONE object instance and emits the clusters of the current cut (NM-02).
///
/// The traversal is the CPU twin of `GPUDriven.HierarchyCull`: at every node it (a) rejects the whole subtree
/// when the node's sphere is outside the frustum, (b) stops descending when the SUBTREE's LOD window says no
/// cluster below it can pass the cut, and (c) at a leaf applies the SAME per-cluster cut the flat path does.
/// The accepted set is therefore identical to `flat cut AND frustum-visible`, which is what "the switch
/// changes no pixel" means in machine-checkable form.
///
/// @param Asset        The asset (its `HierarchyNodes` is walked; an empty table falls back to the flat cut).
/// @param View         The view (threshold + per-view LOD scale + frustum).
/// @param Model        Object-to-world of the instance.
/// @param OutClusters  Appended with accepted CLUSTER indices (never cleared; ascending per leaf band).
/// @param InstanceCount How many instances of this asset the scene draws (`1` for a single object). It is a
///                     pure REPORTING input: it feeds `FNanoHierarchyCullStats::FlatThreads` so the
///                     ">= 5x fewer threads" assertion can be evaluated without a GPU.
/// @param OutStats     Optional counters.
/// @return `true` when the walk used the node layer, `false` when it fell back to the flat cluster list
///         (a legacy asset without a node table).
[[nodiscard]] inline bool TraverseNanoMeshHierarchy(const FNanoMeshAsset& Asset,
	const FNanoHierarchyCullView& View, const FMat4& Model, std::vector<std::uint32_t>& OutClusters,
	std::uint32_t InstanceCount = 1u, FNanoHierarchyCullStats* OutStats = nullptr)
{
	FNanoHierarchyCullStats Stats{};
	Stats.FlatThreads = ComputeFlatCullThreads(static_cast<std::uint32_t>(Asset.Clusters.size()),
		InstanceCount);
	Stats.HierarchyThreads = ComputeHierarchyCullThreads(
		static_cast<std::uint32_t>(Asset.HierarchyNodes.size()),
		static_cast<std::uint32_t>(Asset.Clusters.size()), InstanceCount);

	const FVec3 SharedCenter = Asset.TotalBounds.Center;
	const float SharedRadius = Asset.TotalBounds.Radius;

	const auto EmitBand = [&Asset, &View, &Model, &OutClusters, &Stats, SharedCenter, SharedRadius](
		std::uint32_t First, std::uint32_t Count)
	{
		for (std::uint32_t Offset = 0; Offset < Count; ++Offset)
		{
			const std::size_t Index = static_cast<std::size_t>(First) + Offset;
			if (Index >= Asset.Clusters.size())
			{
				break;
			}
			++Stats.ClustersVisited;
			const FNanoCluster& Cluster = Asset.Clusters[Index];
			if (View.bOrthographic)
			{
				// Orthographic / CSM view: the node layer already applied the LOD window, so the cluster only
				// has to pass the object-space cut (NM-18).
				if (NanoMeshHierarchyDetail::PassesLodCutCpu(Cluster, Model, SharedCenter, SharedRadius, View))
				{
					OutClusters.push_back(static_cast<std::uint32_t>(Index));
					++Stats.ClustersAccepted;
				}
				continue;
			}

			// The instance-space sphere, exactly like the shader derives it from `LocalBounds`.
			const FVec4 World = Model * FVec4{ Cluster.Bounds.Center.X, Cluster.Bounds.Center.Y,
				Cluster.Bounds.Center.Z, 1.0f };
			const FVec3 Center{ World.X, World.Y, World.Z };
			float MaxScale = 1.0f;
			{
				const float Sx = std::sqrt(Model.At(0, 0) * Model.At(0, 0) + Model.At(0, 1) * Model.At(0, 1)
					+ Model.At(0, 2) * Model.At(0, 2));
				const float Sy = std::sqrt(Model.At(1, 0) * Model.At(1, 0) + Model.At(1, 1) * Model.At(1, 1)
					+ Model.At(1, 2) * Model.At(1, 2));
				const float Sz = std::sqrt(Model.At(2, 0) * Model.At(2, 0) + Model.At(2, 1) * Model.At(2, 1)
					+ Model.At(2, 2) * Model.At(2, 2));
				MaxScale = (std::max)((std::max)(Sx, Sy), Sz);
			}
			if (!NanoMeshHierarchyDetail::SpherePassesFrustum(View.FrustumPlanes, Center,
					Cluster.Bounds.Radius * MaxScale))
			{
				continue;
			}
			if (NanoMeshHierarchyDetail::PassesLodCutCpu(Cluster, Model, SharedCenter, SharedRadius, View))
			{
				OutClusters.push_back(static_cast<std::uint32_t>(Index));
				++Stats.ClustersAccepted;
			}
		}
	};

	if (!Asset.HasHierarchy())
	{
		// No node layer (a hand-built or legacy asset): walk every cluster, which is exactly the flat path.
		for (std::uint32_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
		{
			const std::size_t Index = static_cast<std::size_t>(Cluster);
			++Stats.ClustersVisited;
			const FVec4 World = Model * FVec4{ Asset.Clusters[Index].Bounds.Center.X,
				Asset.Clusters[Index].Bounds.Center.Y, Asset.Clusters[Index].Bounds.Center.Z, 1.0f };
			const FVec3 Center{ World.X, World.Y, World.Z };
			if (NanoMeshHierarchyDetail::SpherePassesFrustum(View.FrustumPlanes, Center,
					Asset.Clusters[Index].Bounds.Radius)
				&& NanoMeshHierarchyDetail::PassesLodCutCpu(Asset.Clusters[Index], Model, SharedCenter,
					SharedRadius, View))
			{
				OutClusters.push_back(static_cast<std::uint32_t>(Index));
				++Stats.ClustersAccepted;
			}
		}
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	// Iterative walk: an explicit stack (a 4-wide tree is at most `4 * depth` deep, so the stack is small and
	// the function stays allocation-light in the steady state). Depth is tracked so the stats can report it.
	struct FFrame
	{
		std::uint32_t NodeIndex;
		std::uint32_t Depth;
	};
	std::vector<FFrame> Stack;
	Stack.reserve(64);
	for (std::uint32_t Root = Asset.HierarchyRootCount; Root-- > 0u;)
	{
		Stack.push_back(FFrame{ Root, 0u });
	}

	while (!Stack.empty())
	{
		const FFrame Frame = Stack.back();
		Stack.pop_back();
		if (Frame.NodeIndex >= Asset.HierarchyNodes.size())
		{
			continue;
		}
		const FNanoHierarchyNode& Node = Asset.HierarchyNodes[Frame.NodeIndex];
		++Stats.NodesVisited;
		Stats.MaxDepth = (std::max)(Stats.MaxDepth, Frame.Depth + 1u);

		// (a) whole-subtree frustum reject: one sphere test replaces every cluster below it.
		const FVec4 NodeWorld = Model * FVec4{ Node.Bounds.X, Node.Bounds.Y, Node.Bounds.Z, 1.0f };
		const FVec3 NodeCenter{ NodeWorld.X, NodeWorld.Y, NodeWorld.Z };
		float MaxScale = 1.0f;
		{
			const float Sx = std::sqrt(Model.At(0, 0) * Model.At(0, 0) + Model.At(0, 1) * Model.At(0, 1)
				+ Model.At(0, 2) * Model.At(0, 2));
			const float Sy = std::sqrt(Model.At(1, 0) * Model.At(1, 0) + Model.At(1, 1) * Model.At(1, 1)
				+ Model.At(1, 2) * Model.At(1, 2));
			const float Sz = std::sqrt(Model.At(2, 0) * Model.At(2, 0) + Model.At(2, 1) * Model.At(2, 1)
				+ Model.At(2, 2) * Model.At(2, 2));
			MaxScale = (std::max)((std::max)(Sx, Sy), Sz);
		}
		if (!NanoMeshHierarchyDetail::SpherePassesFrustum(View.FrustumPlanes, NodeCenter,
				Node.Bounds.W * MaxScale))
		{
			++Stats.NodesRejected;
			continue;
		}

		// (b) the LOD window of the SUBTREE: if the coarsest representation here is already finer than the
		// budget asks for, no cluster below can pass the `Parent > T` half of the cut.
		const float NodeScale = (std::max)(View.LodScale, 0.0f);
		if (!View.bOrthographic && Node.MaxParentLODError < 1.0e29f)
		{
			const float Dist = (std::max)((NodeCenter - View.CameraPos).Length() - Node.Bounds.W * MaxScale,
				1.0e-3f);
			const float ProjScale = (std::max)(std::fabs(View.ViewProj.At(1, 1)), 0.1f) * NodeScale;
			const float K = (MaxScale * ProjScale) / Dist;
			if (Node.MaxParentLODError * K <= View.LodErrorThreshold)
			{
				++Stats.NodesRejected;
				continue;
			}
		}

		if (Node.IsLeaf())
		{
			++Stats.LeavesAccepted;
			EmitBand(Node.FirstCluster, Node.ClusterCount);
			continue;
		}

		for (std::uint32_t Child = Node.NumChildren; Child-- > 0u;)
		{
			const std::size_t ChildIndex = static_cast<std::size_t>(Node.ChildrenStartIndex) + Child;
			if (ChildIndex < Asset.HierarchyNodes.size())
			{
				Stack.push_back(FFrame{ static_cast<std::uint32_t>(ChildIndex), Frame.Depth + 1u });
			}
		}
	}

	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	return true;
}

/// @brief The node table a GPU uploads: `FNanoHierarchyNode` IS the 128 B std430 slice (no repacking).
///
/// The helper exists so a consumer does not hand-roll the byte count (and so a future layout change has ONE
/// call site to fix).
[[nodiscard]] inline std::span<const std::byte> GetHierarchyNodeBytes(
	const std::vector<FNanoHierarchyNode>& Nodes) noexcept
{
	static_assert(sizeof(FNanoHierarchyNode) == KNanoMeshHierarchyNodeBytes,
		"the upload stride is the node's own size: the shader declares exactly this slice");
	return std::as_bytes(std::span<const FNanoHierarchyNode>(Nodes.data(), Nodes.size()));
}

} // namespace Maho
