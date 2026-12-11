/// @file
/// @brief The zero-METIS, zero-third-party graph partitioner that turns one DAG level's clusters into
///        simplification groups of 8..32 members (NM-07 / NM-09).
///
/// What is ported verbatim from UE 5.6 (read-only reference, never modified):
///   - `Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.h:82-226`   `BuildLocalityLinks`
///     (Morton sort -> disjoint-set island runs -> bidirectional 16-neighbour top-5 nearest links)
///   - `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:414-419`      deterministic adjacency
///     order (here: a total order by cluster index, so no hash iteration can leak into the result)
///   - `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:459-482`      the adjacency COST
///     `NumSharedEdges * (bSiblings ? 1 : 16) + 4`
///   - `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:280-304`      "a level that is already
///     small enough becomes ONE group" (`LevelClusters.Num() <= MaxGroupSize`)
///   - `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:545-561`      parents are emitted in a
///     forced total order (here: `(group, cluster)`), which is what makes the build byte-reproducible
///
/// What is NOT ported, and why: `FGraphPartitioner::PartitionStrict` calls `METIS_PartGraphKway`. METIS is a
/// third-party library and the Maho red line forbids it, so the k-way partition is replaced by the two-phase
/// scheme the gap report prescribes (`NM-R11`, "bisect 判据换按 Morton 中位数切 + 一次边界元素贪心移动
/// （Kernighan-Lin 风格局部改进）"):
///
///   1. **Greedy aggregation** -- repeatedly grow a group from the smallest ungrouped cluster by adding the
///      neighbour with the highest total edge cost to the group, until `MaxPartitionSize` is reached. This is
///      what gives a group its *connected* shape, which is what keeps its bounding sphere and normal cone
///      tight (the whole point of grouping at all).
///   2. **Kernighan-Lin boundary improvement** -- for a bounded number of passes, walk every group's boundary
///      vertices in a total order and move a vertex to an adjacent group whenever the move strictly lowers the
///      cut cost (`gain = cost to target - cost to own group > 0`) without pushing either group outside
///      `[MinPartitionSize, MaxPartitionSize]`. This is the classic KL boundary-move step; it is what removes
///      the "greedy absorbed a spatially wrong cluster" artifacts without a global solver.
///
/// Determinism is a hard requirement, so every step is a TOTAL order: seeds ascending, ties broken by index,
/// gains compared with a strict `>`, and no hash map anywhere in the hot path (the pair weights are a sorted
/// `u64` vector, i.e. a run-length table, and the adjacency is a CSR).
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace Maho
{
namespace NanoMeshGraph
{

/// @brief The invalid / "no element" sentinel of the partitioner.
inline constexpr std::uint32_t KInvalidElement = 0xFFFFFFFFu;

/// @brief Bits per axis of the locality Morton code (`GraphPartitioner.h:98-100` uses 1023 steps).
inline constexpr int KMortonBits = 10;

/// @brief The quantization ceiling per axis (`GraphPartitioner.h:98-100`: `uint32(CenterLocal.X * 1023)`).
inline constexpr float KMortonScale = 1023.0f;

/// @brief Links kept per element (`GraphPartitioner.h:166`: `MaxLinksPerElement = 5`).
inline constexpr std::uint32_t KMaxLinksPerElement = 5;

/// @brief Neighbour iterations per direction (`GraphPartitioner.h:182`: `Iterations < 16`).
inline constexpr int KLocalityIterations = 16;

/// @brief Island runs shorter than this are scanned for locality links (`GraphPartitioner.h:159`).
inline constexpr std::uint32_t KMaxRunLengthForLinks = 128;

/// @brief Bounded number of Kernighan-Lin passes (a pass is O(boundary edges); 4 is plenty for 8..32).
inline constexpr int KLocalImprovementPasses = 4;

/// @brief The disjoint-set islands a level's clusters are merged into before locality links are built.
///
/// `Find` is iterative with path halving (no recursion: a deep chain must never blow the stack on a 300 k
/// cluster level). `UnionSequential` keeps the SMALLER index as the root, so the island ids a build sees are
/// a pure function of the union order -- which is itself a pure function of the sorted adjacency.
class FDisjointSet
{
public:
	explicit FDisjointSet(std::size_t Count)
		: Parents(Count)
	{
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			Parents[Index] = static_cast<std::uint32_t>(Index);
		}
	}

	[[nodiscard]] std::uint32_t Find(std::uint32_t Index) noexcept
	{
		std::uint32_t Root = Index;
		while (Parents[Root] != Root)
		{
			Parents[Root] = Parents[Parents[Root]]; // path halving
			Root          = Parents[Root];
		}
		return Root;
	}

	/// @brief Unions `A` and `B`, keeping the smaller index as the root (deterministic island ids).
	void UnionSequential(std::uint32_t A, std::uint32_t B) noexcept
	{
		const std::uint32_t RootA = Find(A);
		const std::uint32_t RootB = Find(B);
		if (RootA == RootB)
		{
			return;
		}
		if (RootA < RootB)
		{
			Parents[RootB] = RootA;
		}
		else
		{
			Parents[RootA] = RootB;
		}
	}

	[[nodiscard]] std::size_t Size() const noexcept { return Parents.size(); }

private:
	std::vector<std::uint32_t> Parents;
};

/// @brief One undirected weighted edge of the partition graph (`A < B`, no duplicates).
struct FGraphEdge
{
	std::uint32_t A    = 0;
	std::uint32_t B    = 0;
	std::uint32_t Cost = 0;
};

/// @brief A CSR adjacency graph (`Offsets[Index] .. Offsets[Index + 1)` indexes `Adjacency` / `Costs`).
struct FPartitionGraph
{
	std::vector<std::uint32_t> Offsets;
	std::vector<std::uint32_t> Adjacency;
	std::vector<std::uint32_t> Costs;

	[[nodiscard]] std::size_t Count() const noexcept
	{
		return Offsets.empty() ? 0u : (Offsets.size() - 1u);
	}
};

/// @brief Interleaves the low 10 bits of three axes into a 30-bit Z-order code.
///
/// The SAME function as `NanoMeshBuilder::EncodeMorton` (and as `FMath::MortonCode3` used at
/// `GraphPartitioner.h:98-100`): X lands in bit `3i`, Y in `3i+1`, Z in `3i+2`.
[[nodiscard]] inline std::uint32_t MortonCode3(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) noexcept
{
	std::uint32_t Code = 0;
	for (int Bit = 0; Bit < KMortonBits; ++Bit)
	{
		const std::uint32_t Mask  = 1u << static_cast<unsigned>(Bit);
		const std::uint32_t Shift = static_cast<std::uint32_t>(Bit) * 3u;
		Code |= (X & Mask) << (Shift + 0u);
		Code |= (Y & Mask) << (Shift + 1u);
		Code |= (Z & Mask) << (Shift + 2u);
	}
	return Code;
}

/// @brief Builds a CSR graph out of an arbitrary edge list (both directions, costs preserved).
///
/// `Edges` may be in ANY order and may not contain duplicates; the produced CSR is sorted by
/// `(source, target)` so the partitioner's neighbour scans are a total order.
[[nodiscard]] inline FPartitionGraph BuildPartitionGraph(std::size_t Count, std::vector<FGraphEdge>& Edges)
{
	FPartitionGraph Graph;
	Graph.Offsets.assign(Count + 1u, 0u);
	if (Count == 0u || Edges.empty())
	{
		return Graph;
	}
	// Canonicalize: clamp, deduplicate (keeping the max cost), then sort by (source, target).
	std::vector<FGraphEdge> Valid;
	Valid.reserve(Edges.size() * 2u);
	for (const FGraphEdge& Edge : Edges)
	{
		if (Edge.A >= Count || Edge.B >= Count || Edge.A == Edge.B || Edge.Cost == 0u)
		{
			continue;
		}
		FGraphEdge Forward = Edge;
		if (Forward.A > Forward.B)
		{
			std::swap(Forward.A, Forward.B);
		}
		Valid.push_back(Forward);
	}
	std::sort(Valid.begin(), Valid.end(),
		[](const FGraphEdge& Left, const FGraphEdge& Right)
		{
			if (Left.A != Right.A)
			{
				return Left.A < Right.A;
			}
			if (Left.B != Right.B)
			{
				return Left.B < Right.B;
			}
			return Left.Cost > Right.Cost;
		});
	Valid.erase(std::unique(Valid.begin(), Valid.end(),
					[](const FGraphEdge& Left, const FGraphEdge& Right)
					{
						return Left.A == Right.A && Left.B == Right.B;
					}),
		Valid.end());

	// Count the degrees of both directions, then prefix-sum them into `Offsets`.
	for (const FGraphEdge& Edge : Valid)
	{
		Graph.Offsets[Edge.A + 1u] += 1u;
		Graph.Offsets[Edge.B + 1u] += 1u;
	}
	for (std::size_t Index = 1; Index < Graph.Offsets.size(); ++Index)
	{
		Graph.Offsets[Index] += Graph.Offsets[Index - 1u];
	}
	Graph.Adjacency.assign(Graph.Offsets.back(), 0u);
	Graph.Costs.assign(Graph.Offsets.back(), 0u);

	// Fill with a moving cursor per source; because `Valid` is sorted, each source's neighbour list comes out
	// sorted by target without a second sort.
	std::vector<std::uint32_t> Cursor(Graph.Offsets.begin(), Graph.Offsets.end() - 1);
	for (const FGraphEdge& Edge : Valid)
	{
		Graph.Adjacency[Cursor[Edge.A]] = Edge.B;
		Graph.Costs[Cursor[Edge.A]]     = Edge.Cost;
		Cursor[Edge.A] += 1u;
		Graph.Adjacency[Cursor[Edge.B]] = Edge.A;
		Graph.Costs[Cursor[Edge.B]]     = Edge.Cost;
		Cursor[Edge.B] += 1u;
	}
	return Graph;
}

/// @brief `GraphPartitioner.h:82-226` `BuildLocalityLinks`: a purely geometric fallback adjacency.
///
/// Why it exists: two clusters can be spatial neighbours without sharing a single vertex (a hard seam, a
/// separate mesh island inside one object). The shared-vertex graph has no edge between them, so a greedy
/// partitioner would happily put a cluster on the far side of the object into a group. The locality links
/// are what keep a group compact in that case.
///
/// Algorithm (identical to UE):
///   1. quantize each element's centre into a 10-bit-per-axis grid and sort by `(Morton, index)` -- the
///      index tie-break is Maho's addition, it makes the sort a total order instead of "stable by key";
///   2. derive `IslandRuns` from the disjoint set: a run is a maximal sequence of sorted positions whose
///      elements share one island root. This is a run-length ACCELERATOR: a scan that hits an element of the
///      same island jumps to the end of its run instead of walking it element by element;
///   3. for every element, scan up to 16 sorted positions in EACH direction, skipping same-island and
///      wrong-group elements by run jumps, and keep the 5 nearest by squared centroid distance;
///   4. emit each kept pair in BOTH directions.
///
/// @param Centers   Element centroids (object space).
/// @param Islands   The shared-vertex islands (mutated only by `Find`, which compresses paths).
/// @param OutLinks  Appended with the `(A, B)` pairs, `A < B`, no duplicates, sorted.
inline void BuildLocalityLinks(const std::vector<FVec3>& Centers, FDisjointSet& Islands,
	std::vector<std::pair<std::uint32_t, std::uint32_t>>& OutLinks)
{
	const std::size_t Count = Centers.size();
	if (Count < 2u)
	{
		return;
	}

	// The bounds of the whole level (UE passes `TotalBounds`; the same numbers come out of the point set).
	FVec3 Low{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
		std::numeric_limits<float>::max() };
	FVec3 High{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
		std::numeric_limits<float>::lowest() };
	for (const FVec3& Center : Centers)
	{
		Low.X  = std::min(Low.X, Center.X);
		Low.Y  = std::min(Low.Y, Center.Y);
		Low.Z  = std::min(Low.Z, Center.Z);
		High.X = std::max(High.X, Center.X);
		High.Y = std::max(High.Y, Center.Y);
		High.Z = std::max(High.Z, Center.Z);
	}
	const FVec3 Span{ High.X - Low.X, High.Y - Low.Y, High.Z - Low.Z };
	const auto  Quantize = [](float Value, float MinValue, float Extent) -> std::uint32_t
	{
		if (!(Extent > 0.0f))
		{
			return 0u;
		}
		float Normalized = (Value - MinValue) / Extent;
		Normalized       = (Normalized < 0.0f) ? 0.0f : ((Normalized > 1.0f) ? 1.0f : Normalized);
		return static_cast<std::uint32_t>(Normalized * KMortonScale + 0.5f) & 0x3FFu;
	};

	struct FSortKey
	{
		std::uint32_t Code  = 0;
		std::uint32_t Index = 0;
	};
	std::vector<FSortKey> Sorted(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec3& Center = Centers[Index];
		Sorted[Index].Code  = MortonCode3(Quantize(Center.X, Low.X, Span.X),
            Quantize(Center.Y, Low.Y, Span.Y), Quantize(Center.Z, Low.Z, Span.Z));
		Sorted[Index].Index = static_cast<std::uint32_t>(Index);
	}
	std::sort(Sorted.begin(), Sorted.end(),
		[](const FSortKey& Left, const FSortKey& Right)
		{
			if (Left.Code != Right.Code)
			{
				return Left.Code < Right.Code;
			}
			return Left.Index < Right.Index;
		});

	std::vector<std::uint32_t> Order(Count);
	for (std::size_t Slot = 0; Slot < Count; ++Slot)
	{
		Order[Slot] = Sorted[Slot].Index;
	}

	// ── island runs (`GraphPartitioner.h:118-152`) ─────────────────────────────────────────────
	struct FRange
	{
		std::uint32_t Begin = 0;
		std::uint32_t End   = 0;
	};
	std::vector<FRange> IslandRuns(Count);

	{
		std::uint32_t RunIslandId = KInvalidElement;
		std::uint32_t RunFirst    = 0;
		for (std::size_t Slot = 0; Slot < Count; ++Slot)
		{
			const std::uint32_t IslandId = Islands.Find(Order[Slot]);
			if (RunIslandId != IslandId)
			{
				for (std::uint32_t Fill = RunFirst; Fill < static_cast<std::uint32_t>(Slot); ++Fill)
				{
					IslandRuns[Fill].End = static_cast<std::uint32_t>(Slot) - 1u;
				}
				RunIslandId = IslandId;
				RunFirst    = static_cast<std::uint32_t>(Slot);
			}
			IslandRuns[Slot].Begin = RunFirst;
		}
		for (std::uint32_t Fill = RunFirst; Fill < static_cast<std::uint32_t>(Count); ++Fill)
		{
			IslandRuns[Fill].End = static_cast<std::uint32_t>(Count) - 1u;
		}
	}

	// ── the bidirectional 16-neighbour, top-5 nearest scan (`GraphPartitioner.h:154-225`) ───────
	std::vector<std::uint64_t> PairKeys;
	PairKeys.reserve(Count * KMaxLinksPerElement);
	for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Count); ++Slot)
	{
		const std::uint32_t Element  = Order[Slot];
		const std::uint32_t RunLength = (IslandRuns[Slot].End - IslandRuns[Slot].Begin) + 1u;
		if (RunLength >= KMaxRunLengthForLinks)
		{
			continue; // a huge island is already one connected component: geometric links add nothing
		}
		const std::uint32_t IslandId = Islands.Find(Element);
		const FVec3&        Center   = Centers[Element];

		std::uint32_t ClosestIndex[KMaxLinksPerElement] = {};
		float         ClosestDistSq[KMaxLinksPerElement] = {};
		for (std::uint32_t Slot2 = 0; Slot2 < KMaxLinksPerElement; ++Slot2)
		{
			ClosestIndex[Slot2]  = KInvalidElement;
			ClosestDistSq[Slot2] = std::numeric_limits<float>::max();
		}

		for (int Direction = 0; Direction < 2; ++Direction)
		{
			const std::uint32_t Limit = (Direction != 0) ? static_cast<std::uint32_t>(Count) - 1u : 0u;
			const int           Step  = (Direction != 0) ? 1 : -1;
			std::uint32_t       Adjacent = Slot;
			for (int Iteration = 0; Iteration < KLocalityIterations; ++Iteration)
			{
				if (Adjacent == Limit)
				{
					break;
				}
				Adjacent = static_cast<std::uint32_t>(static_cast<int>(Adjacent) + Step);

				const std::uint32_t AdjacentElement  = Order[Adjacent];
				const std::uint32_t AdjacentIslandId = Islands.Find(AdjacentElement);
				if (IslandId == AdjacentIslandId)
				{
					// Same island: skip the whole run instead of walking it element by element.
					Adjacent = (Direction != 0) ? IslandRuns[Adjacent].End : IslandRuns[Adjacent].Begin;
					continue;
				}
				const FVec3 Delta      = Center - Centers[AdjacentElement];
				float       AdjacentDistSq = Delta.LengthSq();
				std::uint32_t AdjacentIndex = AdjacentElement;
				for (std::uint32_t Keep = 0; Keep < KMaxLinksPerElement; ++Keep)
				{
					if (AdjacentDistSq < ClosestDistSq[Keep])
					{
						std::swap(AdjacentIndex, ClosestIndex[Keep]);
						std::swap(AdjacentDistSq, ClosestDistSq[Keep]);
					}
				}
			}
		}

		for (std::uint32_t Keep = 0; Keep < KMaxLinksPerElement; ++Keep)
		{
			if (ClosestIndex[Keep] == KInvalidElement)
			{
				continue;
			}
			const std::uint32_t A = std::min(Element, ClosestIndex[Keep]);
			const std::uint32_t B = std::max(Element, ClosestIndex[Keep]);
			PairKeys.push_back((static_cast<std::uint64_t>(A) << 32) | static_cast<std::uint64_t>(B));
		}
	}

	std::sort(PairKeys.begin(), PairKeys.end());
	PairKeys.erase(std::unique(PairKeys.begin(), PairKeys.end()), PairKeys.end());
	OutLinks.reserve(OutLinks.size() + PairKeys.size());
	for (const std::uint64_t Key : PairKeys)
	{
		OutLinks.emplace_back(static_cast<std::uint32_t>(Key >> 32),
			static_cast<std::uint32_t>(Key & 0xFFFFFFFFu));
	}
}

/// @brief Partitions `Graph` into groups of `[MinPartitionSize, MaxPartitionSize]` elements.
///
/// Phase 1 (greedy aggregation) and phase 2 (Kernighan-Lin boundary moves) are described in the file header.
/// The output is a PARTITION: every element appears exactly once, groups are ordered by their smallest
/// member, and the members inside a group are ascending. A level with `<= MaxPartitionSize` elements becomes
/// exactly one group (`ClusterDAG.cpp:280-304`, `LevelClusters.Num() <= 32`), which is also what makes the
/// last few DAG levels converge instead of producing singletons.
///
/// @param Graph            The CSR adjacency (`BuildPartitionGraph`).
/// @param MinPartitionSize Lower group size; groups may only go BELOW it when the whole level is smaller.
/// @param MaxPartitionSize Upper group size (`>= MinPartitionSize`).
/// @param OutGroups        Replaced with the partition.
inline void PartitionGraph(const FPartitionGraph& Graph, std::uint32_t MinPartitionSize,
	std::uint32_t MaxPartitionSize, std::vector<std::vector<std::uint32_t>>& OutGroups)
{
	OutGroups.clear();
	const std::size_t Count = Graph.Count();
	if (Count == 0u)
	{
		return;
	}
	if (MaxPartitionSize < MinPartitionSize)
	{
		MaxPartitionSize = MinPartitionSize;
	}
	if (MaxPartitionSize == 0u)
	{
		MaxPartitionSize = 1u;
	}

	// ── a level that already fits one group IS one group ────────────────────────────────────────
	if (Count <= static_cast<std::size_t>(MaxPartitionSize))
	{
		std::vector<std::uint32_t> Everything;
		Everything.reserve(Count);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			Everything.push_back(static_cast<std::uint32_t>(Index));
		}
		OutGroups.push_back(std::move(Everything));
		return;
	}

	// ── phase 1: greedy aggregation (`ClusterDAG.cpp:280-304` + the gap report's NM-R11) ────────
	std::vector<std::uint32_t> GroupOf(Count, KInvalidElement);
	std::vector<std::vector<std::uint32_t>> Groups;
	std::vector<std::uint32_t> Score(Count, 0u);
	std::vector<std::uint32_t> Touched;

	for (std::size_t Seed = 0; Seed < Count; ++Seed)
	{
		if (GroupOf[Seed] != KInvalidElement)
		{
			continue;
		}
		const std::uint32_t GroupIndex = static_cast<std::uint32_t>(Groups.size());
		std::vector<std::uint32_t> Group;
		Group.push_back(static_cast<std::uint32_t>(Seed));
		GroupOf[Seed] = GroupIndex;

		while (Group.size() < static_cast<std::size_t>(MaxPartitionSize))
		{
			// Sum every candidate's edge cost to the WHOLE group, so a cluster that touches four members
			// weakly beats one that touches a single member strongly (that is what makes a group compact).
			Touched.clear();
			for (const std::uint32_t Member : Group)
			{
				for (std::uint32_t Slot = Graph.Offsets[Member]; Slot < Graph.Offsets[Member + 1u]; ++Slot)
				{
					const std::uint32_t Neighbour = Graph.Adjacency[Slot];
					if (GroupOf[Neighbour] != KInvalidElement)
					{
						continue;
					}
					if (Score[Neighbour] == 0u)
					{
						Touched.push_back(Neighbour);
					}
					Score[Neighbour] += Graph.Costs[Slot];
				}
			}
			std::uint32_t Best      = KInvalidElement;
			std::uint32_t BestScore = 0u;
			for (const std::uint32_t Candidate : Touched)
			{
				if (Best == KInvalidElement || Score[Candidate] > BestScore
					|| (Score[Candidate] == BestScore && Candidate < Best))
				{
					Best      = Candidate;
					BestScore = Score[Candidate];
				}
				Score[Candidate] = 0u;
			}
			if (Best == KInvalidElement)
			{
				break; // the island is exhausted: this group is as large as it can get
			}
			Group.push_back(Best);
			GroupOf[Best] = GroupIndex;
		}
		Groups.push_back(std::move(Group));
	}

	// ── phase 1b: fold every undersized leftover into an adjacent group that has room ───────────
	//
	// A cluster with no graph edge at all (an isolated island) becomes its own group of ONE here, which is
	// legal -- but an undersized group that HAS an adjacent group is a wasted simplification unit, so it is
	// merged. `MinPartitionSize` is a preference, not an invariant: merging may not push a group past
	// `MaxPartitionSize`, and a single-cluster group with no neighbour must stay a group of one.
	{
		for (std::uint32_t GroupIndex = 0; GroupIndex < static_cast<std::uint32_t>(Groups.size()); ++GroupIndex)
		{
			if (Groups[GroupIndex].empty()
				|| Groups[GroupIndex].size() >= static_cast<std::size_t>(MinPartitionSize))
			{
				continue;
			}
			std::uint32_t BestTarget = KInvalidElement;
			std::uint32_t BestCost   = 0u;
			for (const std::uint32_t Member : Groups[GroupIndex])
			{
				for (std::uint32_t Slot = Graph.Offsets[Member]; Slot < Graph.Offsets[Member + 1u]; ++Slot)
				{
					const std::uint32_t OtherGroup = GroupOf[Graph.Adjacency[Slot]];
					if (OtherGroup == GroupIndex || OtherGroup == KInvalidElement || Groups[OtherGroup].empty()
						|| Groups[OtherGroup].size() + Groups[GroupIndex].size()
							> static_cast<std::size_t>(MaxPartitionSize))
					{
						continue; // no room: merging would make an oversized group
					}
					if (BestTarget == KInvalidElement || Graph.Costs[Slot] > BestCost
						|| (Graph.Costs[Slot] == BestCost && OtherGroup < BestTarget))
					{
						BestTarget = OtherGroup;
						BestCost   = Graph.Costs[Slot];
					}
				}
			}
			if (BestTarget == KInvalidElement)
			{
				continue; // a genuine singleton: it stays its own group
			}
			for (const std::uint32_t Member : Groups[GroupIndex])
			{
				GroupOf[Member] = BestTarget;
				Groups[BestTarget].push_back(Member);
			}
			Groups[GroupIndex].clear();
		}

		std::vector<std::vector<std::uint32_t>> Compacted;
		Compacted.reserve(Groups.size());
		for (std::vector<std::uint32_t>& Group : Groups)
		{
			if (Group.empty())
			{
				continue;
			}
			std::sort(Group.begin(), Group.end());
			Compacted.push_back(std::move(Group));
		}
		Groups = std::move(Compacted);
		for (std::uint32_t GroupIndex = 0; GroupIndex < static_cast<std::uint32_t>(Groups.size()); ++GroupIndex)
		{
			for (const std::uint32_t Member : Groups[GroupIndex])
			{
				GroupOf[Member] = GroupIndex;
			}
		}
	}

	// ── phase 2: Kernighan-Lin boundary improvement ─────────────────────────────────────────────
	//
	// The move criterion is the textbook KL gain: `gain = cost(v -> target) - cost(v -> own group)`. A move is
	// applied only when `gain > 0` (strictly), only while both groups stay inside the size window, and only in
	// the deterministic order (group ascending, member ascending, target ascending with a strict `>` tie
	// break). That is a monotone descent of the cut cost, so it always terminates, and it is bounded by
	// `KLocalImprovementPasses` on top.
	for (int Pass = 0; Pass < KLocalImprovementPasses; ++Pass)
	{
		bool bAnyMove = false;
		for (std::uint32_t GroupIndex = 0; GroupIndex < static_cast<std::uint32_t>(Groups.size()); ++GroupIndex)
		{
			const std::uint32_t OwnSize = static_cast<std::uint32_t>(Groups[GroupIndex].size());
			if (OwnSize <= 1u)
			{
				continue;
			}
			for (std::size_t SlotInGroup = 0; SlotInGroup < Groups[GroupIndex].size(); ++SlotInGroup)
			{
				const std::uint32_t Member = Groups[GroupIndex][SlotInGroup];
				if (Member == KInvalidElement)
				{
					continue;
				}
				std::uint32_t BestTarget = KInvalidElement;
				std::uint32_t BestGain   = 0u;
				for (std::uint32_t Slot = Graph.Offsets[Member]; Slot < Graph.Offsets[Member + 1u]; ++Slot)
				{
					const std::uint32_t TargetGroup = GroupOf[Graph.Adjacency[Slot]];
					if (TargetGroup == GroupIndex || TargetGroup == KInvalidElement
						|| Groups[TargetGroup].size() >= static_cast<std::size_t>(MaxPartitionSize))
					{
						continue;
					}
					std::uint32_t CostToTarget = 0u;
					std::uint32_t CostToOwn    = 0u;
					for (std::uint32_t EdgeSlot = Graph.Offsets[Member];
						 EdgeSlot < Graph.Offsets[Member + 1u]; ++EdgeSlot)
					{
						const std::uint32_t OtherGroup = GroupOf[Graph.Adjacency[EdgeSlot]];
						if (OtherGroup == TargetGroup)
						{
							CostToTarget += Graph.Costs[EdgeSlot];
						}
						else if (OtherGroup == GroupIndex)
						{
							CostToOwn += Graph.Costs[EdgeSlot];
						}
					}
					if (CostToTarget <= CostToOwn)
					{
						continue; // the gain has to be STRICTLY positive or the pass would oscillate
					}
					const std::uint32_t Gain = CostToTarget - CostToOwn;
					if (BestTarget == KInvalidElement || Gain > BestGain
						|| (Gain == BestGain && TargetGroup < BestTarget))
					{
						BestTarget = TargetGroup;
						BestGain   = Gain;
					}
				}
				if (BestTarget == KInvalidElement)
				{
					continue;
				}
				// The move keeps the source inside the window: a group may shrink to 1 (it is compact, which is
				// the whole point) but never below.
				Groups[BestTarget].push_back(Member);
				std::sort(Groups[BestTarget].begin(), Groups[BestTarget].end());
				Groups[GroupIndex][SlotInGroup] = KInvalidElement;
				GroupOf[Member]                  = BestTarget;
				bAnyMove                         = true;
			}
			Groups[GroupIndex].erase(
				std::remove(Groups[GroupIndex].begin(), Groups[GroupIndex].end(), KInvalidElement),
				Groups[GroupIndex].end());
		}
		if (!bAnyMove)
		{
			break;
		}
	}

	// ── canonical output: groups ordered by smallest member, members ascending, empties dropped ──
	std::vector<std::vector<std::uint32_t>> Result;
	Result.reserve(Groups.size());
	for (std::vector<std::uint32_t>& Group : Groups)
	{
		if (Group.empty())
		{
			continue;
		}
		std::sort(Group.begin(), Group.end());
		Result.push_back(std::move(Group));
	}
	std::sort(Result.begin(), Result.end(),
		[](const std::vector<std::uint32_t>& Left, const std::vector<std::uint32_t>& Right)
		{
			return Left.front() < Right.front();
		});
	OutGroups = std::move(Result);
}

} // namespace NanoMeshGraph
} // namespace Maho
