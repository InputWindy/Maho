/// @file
/// @brief The INCREMENTAL dynamic BVH of `SpatialAccel` (tasks SA-07 / SA-08): fat AABBs, best-sibling
///        insertion, node rotation rebalancing, stable slots with a free list and 64 KB dirty segments.
///
/// Why this exists at all: the static (SAH) and per-frame (LBVH) builders both produce a tree whose
/// TOPOLOGY is fixed forever, because `RefitBvh` only recomputes bounds over an unchanged preorder array.
/// That is the right trade for a BLAS built once, and the wrong one for a simulation in which a fraction of
/// the objects move every frame: a full refit is O(N) per frame, and after a thousand frames of drift the
/// leaf boxes have grown until the tree no longer prunes.
///
/// The structure here follows UE 5.6's Chaos dynamic AABB tree (`Chaos/AABBTree.h`), minus its payload
/// bookkeeping:
///   - **Fat bounds** (`:1390-1393`, `:232-236`, `:1454-1460`): every stored bound is the real bound grown by
///     `max(extent * 2%, MinMargin)` per axis. A move that stays inside the fat box touches NOTHING -- not
///     the tree, not a slot, not a byte of the node upload. This is the single biggest win of the design.
///   - **Best-sibling insertion** (`:1454-1539` `FindBestSibling`): a priority-queue descent that scores the
///     SAH cost increase of joining at every node it visits, pruned by the lower bound
///     `NewBoundsArea + accumulated delta`. Ported here to score every CHILD SLOT (not only every node),
///     which is the same cost function with a tighter set of join points.
///   - **Rotation** (`:1541-1600` `RotateNode`): after an insert, a grandchild may swap with its aunt when
///     that strictly lowers the tree's cost, which is what keeps the quality from decaying over a long run.
///   - **Stable slots + free list** (`:1335-1425`): a node index is never renumbered, so an edited node is a
///     64 B write at a known offset -- which is exactly what makes the 64 KB dirty-segment upload possible.
///   - **`GlobalPayloads`** (`PayloadToInfo->GlobalPayloadIdx`): a payload too large for the tree is kept in a
///     side list instead of destroying the root AABB (see `FSpatialBvh::GlobalPayloads`).
///
/// The node layout is UNCHANGED (`FSpatialBvhNode`, 64 B): half of it is the pair of child bounds, half is
/// the child indices / leaf counts / `MissLink`. `MissLink` is recomputed after every TOPOLOGY change (an
/// insert, a removal or a rotation) and never after a bounds-only change, because the link is a property of
/// the shape and not of the geometry -- which is why the fat-AABB steady state leaves it untouched.
///
/// Leaf occupancy: exactly ONE primitive per leaf. Chaos packs up to `DynamicTreeLeafCapacity` elements into
/// a leaf, but a multi-element leaf cannot be maintained in the 64 B node's `PrimIndices` band without
/// either compacting (which would renumber the permutation) or leaving holes inside a band. One primitive
/// per leaf keeps the exported tree byte-compatible with the dynamic LBVH -- and every query, the GPU
/// upload and the stackless walk of this plugin treat both trees identically.
#pragma once

#include "BvhBuilder.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Maho::SpatialAccel::Detail
{

/// @brief The fat-AABB padding of one box: `Pad = max(Extent * Ratio, MinMargin)` per axis, symmetric.
[[nodiscard]] inline FSpatialAabb FattenAabb(const FSpatialAabb& Box,
	const FSpatialFatAabbConfig& Config) noexcept
{
	const float Ratio = (Config.PaddingRatio > 0.0f) ? Config.PaddingRatio : KSpatialFatPaddingRatio;
	const float Floor = (Config.MinMargin > 0.0f) ? Config.MinMargin : KSpatialFatMinMargin;
	const float PadX  = (std::max)((Box.Max.X - Box.Min.X) * Ratio, Floor);
	const float PadY  = (std::max)((Box.Max.Y - Box.Min.Y) * Ratio, Floor);
	const float PadZ  = (std::max)((Box.Max.Z - Box.Min.Z) * Ratio, Floor);
	return FSpatialAabb{ FVec3{ Box.Min.X - PadX, Box.Min.Y - PadY, Box.Min.Z - PadZ },
		FVec3{ Box.Max.X + PadX, Box.Max.Y + PadY, Box.Max.Z + PadZ } };
}

/// @brief `true` when `Inner` lies entirely inside `Outer` (inclusive; NaN compares "not contained").
[[nodiscard]] inline bool AabbContains(const FSpatialAabb& Outer, const FSpatialAabb& Inner) noexcept
{
	return !(Inner.Min.X < Outer.Min.X) && !(Inner.Max.X > Outer.Max.X) && !(Inner.Min.Y < Outer.Min.Y)
		&& !(Inner.Max.Y > Outer.Max.Y) && !(Inner.Min.Z < Outer.Min.Z) && !(Inner.Max.Z > Outer.Max.Z);
}

/// @brief The AABB of child `Side` of a node (a read; the write side is `FDynamicBvh`'s own setter).
[[nodiscard]] inline FSpatialAabb GetSlotBounds(const FSpatialBvhNode& Node, std::uint32_t Side) noexcept
{
	return (Side == 0u) ? FSpatialAabb{ Node.LeftMin, Node.LeftMax } : FSpatialAabb{ Node.RightMin, Node.RightMax };
}

/// @brief Writes one child slot (index / leaf count / bounds) of a 64 B node.
inline void SetSlotContents(FSpatialBvhNode& Node, std::uint32_t Side, std::uint32_t Child,
	std::uint32_t Count, const FSpatialAabb& Bounds) noexcept
{
	if (Side == 0u)
	{
		Node.LeftChild = Child;
		Node.LeftMin   = Bounds.Min;
		Node.LeftMax   = Bounds.Max;
		Node.LeafCounts = (Node.LeafCounts & 0xFFFF0000u) | (Count & 0xFFFFu);
		return;
	}
	Node.RightChild  = Child;
	Node.RightMin    = Bounds.Min;
	Node.RightMax    = Bounds.Max;
	Node.LeafCounts  = (Node.LeafCounts & 0x0000FFFFu) | ((Count & 0xFFFFu) << 16u);
}

/// @brief The incremental dynamic tree (owned by the module, one per live handle).
///
/// Threading: every mutator is single-owner (the frame thread); the `const` accessors may be read from any
/// thread that does not race a mutation, exactly like the immutable trees the builders produce.
class FDynamicBvh
{
public:
	/// @brief Drops everything and marks the tree as a STABLE-SLOT layout.
	void Reset();

	/// @brief Builds a tree by inserting every bound in order (`false` on an invalid input).
	[[nodiscard]] bool Init(std::span<const FSpatialAabb> Bounds, const FSpatialFatAabbConfig& InConfig);

	/// @brief Inserts one primitive and answers its stable id (`KSpatialInvalidIndex` on failure).
	[[nodiscard]] std::uint32_t Insert(const FSpatialAabb& Bounds);

	/// @brief Moves one primitive; `false` for a dead id OR for the "still inside the fat box" fast path.
	[[nodiscard]] bool Update(std::uint32_t Primitive, const FSpatialAabb& Bounds);

	/// @brief Removes one primitive (sibling promotion + ancestor refit + slot recycle).
	[[nodiscard]] bool Remove(std::uint32_t Primitive);

	/// @brief `true` when the id names a live primitive.
	[[nodiscard]] bool IsLive(std::uint32_t Primitive) const noexcept
	{
		return Primitive < PrimAlive.size() && PrimAlive[Primitive] != 0u;
	}

	/// @brief The live tree view (the arrays an incremental edit maintains in place).
	[[nodiscard]] const FSpatialBvh& GetTree() const noexcept { return Tree; }
	[[nodiscard]] FSpatialBvh& GetTree() noexcept { return Tree; }

	/// @brief A value snapshot of the counters (`AllocatedNodes` / `MaxDepth` / dirty counts refreshed).
	[[nodiscard]] FSpatialDynamicBvhStats GetStats() const noexcept;

	/// @brief Recomputes what an incremental edit can leave stale: miss links, `MaxDepth`, `RootBounds`.
	void RefreshDerivedState();

	/// @brief Rebuilds every node's `MissLink` from the topology (O(N * depth); only on a shape change).
	void RecomputeMissLinks();

	/// @brief Proves every `MissLink` against the topology (refreshes the derived state first).
	[[nodiscard]] bool ValidateMissLinks(std::uint32_t* OutFirstBadNode);

	/// @brief The dirty 64 KB segments, each TRIMMED to the nodes that really changed (ascending order).
	[[nodiscard]] std::vector<FSpatialDirtySegmentSpan> CollectDirtySpans() const;

	[[nodiscard]] std::uint32_t GetDirtySegmentCount() const noexcept { return DirtySegmentCount; }
	[[nodiscard]] std::uint32_t GetDirtyNodeCount() const noexcept { return DirtyNodeCount; }
	[[nodiscard]] bool          HasDirtyNodes() const noexcept { return DirtyNodeCount != 0u; }

	/// @brief The primitive range the exact-AABB buffer must re-upload (`[First, Last]`, empty if none).
	[[nodiscard]] std::uint32_t GetFirstDirtyPrimitive() const noexcept { return FirstDirtyPrim; }
	[[nodiscard]] std::uint32_t GetLastDirtyPrimitive() const noexcept { return LastDirtyPrim; }

	/// @brief Forgets every dirty mark (called right after a successful upload).
	void ClearDirty() noexcept;

	/// @brief The byte size of a FULL upload of this tree (the denominator of the `<= 5%` gate).
	[[nodiscard]] std::uint64_t GetFullUploadBytes(bool bIncludePrimAabbs) const noexcept;

	[[nodiscard]] std::uint32_t GetRootNode() const noexcept { return RootNode; }
	[[nodiscard]] std::uint32_t GetLivePrimitiveCount() const noexcept { return LivePrimitives; }
	[[nodiscard]] bool          IsEmpty() const noexcept
	{
		return RootNode == KSpatialInvalidIndex && SinglePrim == KSpatialInvalidIndex;
	}

private:
	/// @brief A join point: `Node == KSpatialInvalidIndex` means "the root slot".
	struct FSlotRef
	{
		std::uint32_t Node = KSpatialInvalidIndex;
		std::uint32_t Side = 0;
	};

	/// @brief One best-sibling candidate (the UE `FNodeIndexAndCost`): the node plus the accumulated delta.
	struct FCandidate
	{
		std::uint32_t Node     = KSpatialInvalidIndex;
		float         SumDelta = 0.0f;
	};

	[[nodiscard]] FSpatialAabb NodeSubtreeBounds(std::uint32_t Node) const noexcept;

	[[nodiscard]] std::uint32_t AllocNode();
	void                        FreeNode(std::uint32_t Node);
	[[nodiscard]] std::uint32_t AllocPrimitive(const FSpatialAabb& Bounds, const FSpatialAabb& Fat);
	void                        FreePrimitive(std::uint32_t Primitive);

	void SetChildParent(std::uint32_t Child, std::uint32_t Count, std::uint32_t Parent) noexcept;

	/// @brief The side of `Parent` that names `Child` with `Count` (`KSpatialInvalidIndex` when it does not).
	///
	/// The count is part of the comparison on purpose: an internal child index and a leaf-band primitive id
	/// live in the same 32-bit field, so `Primitive == 5` and `NodeIndex == 5` can BOTH appear in one node.
	/// Matching on (child, count) is what makes "which side am I" unambiguous -- a lesson the static builder
	/// never had to learn because it never mutates.
	[[nodiscard]] std::uint32_t WhichSideOf(std::uint32_t Parent, std::uint32_t Child,
		std::uint32_t Count) const noexcept;

	[[nodiscard]] FSlotRef FindBestSibling(const FSpatialAabb& Fat);

	void AttachLeaf(std::uint32_t Primitive, const FSpatialAabb& Fat);
	[[nodiscard]] bool DetachLeaf(std::uint32_t Primitive);
	void UpdateAncestorBounds(std::uint32_t Node, bool bRotate);
	[[nodiscard]] bool RotateNode(std::uint32_t Node);
	[[nodiscard]] std::uint32_t ComputeMaxDepth();

	void MarkNodeDirty(std::uint32_t Node) noexcept;
	void MarkPrimitiveDirty(std::uint32_t Primitive) noexcept;

	FSpatialBvh           Tree;
	FSpatialFatAabbConfig Config;

	std::vector<FSpatialAabb>  PrimFatBounds; ///< per primitive: the FAT box it was last placed with
	std::vector<std::uint8_t>  PrimAlive;
	std::vector<std::uint32_t> PrimParent;    ///< per primitive: the node whose slot holds its leaf
	std::vector<std::uint8_t>  NodeUsed;
	std::vector<std::uint32_t> FreeNodes;     ///< LIFO, so recycling is deterministic
	std::vector<std::uint32_t> FreePrims;

	/// @brief The 1-bit-per-node dirty map (the input of the trimmed segment spans).
	std::vector<std::uint64_t> DirtyNodeBits;
	/// @brief The 1-bit-per-64-KB-segment map (the coalescing unit the upload iterates).
	std::vector<std::uint64_t> DirtySegmentBits;

	std::uint32_t RootNode      = KSpatialInvalidIndex;
	std::uint32_t SinglePrim    = KSpatialInvalidIndex; ///< the tree of exactly one primitive has no node
	std::uint32_t LivePrimitives = 0;
	std::uint32_t DirtySegmentCount = 0;
	std::uint32_t DirtyNodeCount    = 0;
	std::uint32_t FirstDirtyPrim    = KSpatialInvalidIndex;
	std::uint32_t LastDirtyPrim     = 0;
	bool          bMissLinksDirty   = false;

	FSpatialDynamicBvhStats Stats;

	// Reused scratch (never shared between threads: every mutator is single-owner).
	std::vector<FCandidate>                 Candidates;
	std::vector<std::pair<std::uint32_t, std::uint32_t>> DepthStack;
};

// ── Lifetime / reset ─────────────────────────────────────────────────────────────────────────

inline void FDynamicBvh::Reset()
{
	Tree.Clear();
	Tree.bStableSlotLayout = true;
	PrimFatBounds.clear();
	PrimAlive.clear();
	PrimParent.clear();
	NodeUsed.clear();
	FreeNodes.clear();
	FreePrims.clear();
	DirtyNodeBits.clear();
	DirtySegmentBits.clear();
	Candidates.clear();
	DepthStack.clear();
	RootNode          = KSpatialInvalidIndex;
	SinglePrim        = KSpatialInvalidIndex;
	LivePrimitives    = 0;
	DirtySegmentCount = 0;
	DirtyNodeCount    = 0;
	FirstDirtyPrim    = KSpatialInvalidIndex;
	LastDirtyPrim     = 0;
	bMissLinksDirty   = false;
	Stats             = FSpatialDynamicBvhStats{};
}

inline bool FDynamicBvh::Init(std::span<const FSpatialAabb> Bounds, const FSpatialFatAabbConfig& InConfig)
{
	Reset();
	Config = InConfig;
	for (const FSpatialAabb& Box : Bounds)
	{
		if (!IsFiniteAabb(Box) || IsEmptyAabb(Box))
		{
			Reset();
			return false;
		}
	}
	for (const FSpatialAabb& Box : Bounds)
	{
		if (Insert(Box) == KSpatialInvalidIndex)
		{
			Reset();
			return false;
		}
	}
	RefreshDerivedState();
	// The first upload of a fresh tree is a FULL one by definition, so starting clean is not a lie.
	ClearDirty();
	return true;
}

// ── Slots and primitives ────────────────────────────────────────────────────────────────────

inline FSpatialAabb FDynamicBvh::NodeSubtreeBounds(std::uint32_t Node) const noexcept
{
	const FSpatialBvhNode& Ref = Tree.Nodes[Node];
	return UnionAabb(GetSlotBounds(Ref, 0u), GetSlotBounds(Ref, 1u));
}

inline std::uint32_t FDynamicBvh::AllocNode()
{
	std::uint32_t Node = KSpatialInvalidIndex;
	if (!FreeNodes.empty())
	{
		Node = FreeNodes.back();
		FreeNodes.pop_back();
		if (Node >= Tree.Nodes.size())
		{
			FreeNodes.clear();
			Node = KSpatialInvalidIndex;
		}
	}
	if (Node == KSpatialInvalidIndex)
	{
		Node = static_cast<std::uint32_t>(Tree.Nodes.size());
		Tree.Nodes.push_back(FSpatialBvhNode{});
		Tree.ParentNode.push_back(KSpatialInvalidIndex);
		Tree.LeafBounds.push_back(EmptyAabb());
		NodeUsed.push_back(0u);
	}
	Tree.Nodes[Node]      = FSpatialBvhNode{};
	Tree.ParentNode[Node] = KSpatialInvalidIndex;
	Tree.LeafBounds[Node] = EmptyAabb();
	NodeUsed[Node]        = 1u;
	MarkNodeDirty(Node);
	return Node;
}

inline void FDynamicBvh::FreeNode(std::uint32_t Node)
{
	if (Node >= Tree.Nodes.size())
	{
		return;
	}
	Tree.Nodes[Node]      = FSpatialBvhNode{};
	Tree.ParentNode[Node] = KSpatialInvalidIndex;
	Tree.LeafBounds[Node] = EmptyAabb();
	NodeUsed[Node]        = 0u;
	FreeNodes.push_back(Node);
	MarkNodeDirty(Node);
}

inline std::uint32_t FDynamicBvh::AllocPrimitive(const FSpatialAabb& Bounds, const FSpatialAabb& Fat)
{
	std::uint32_t Primitive = KSpatialInvalidIndex;
	if (!FreePrims.empty())
	{
		Primitive = FreePrims.back();
		FreePrims.pop_back();
	}
	else
	{
		Primitive = static_cast<std::uint32_t>(PrimAlive.size());
		if (Primitive >= KSpatialInvalidIndex)
		{
			return KSpatialInvalidIndex;
		}
	}
	const std::size_t Required = static_cast<std::size_t>(Primitive) + 1u;
	if (PrimAlive.size() < Required)
	{
		// The permutation is the IDENTITY for a dynamic tree: leaf `p` addresses `PrimIndices[p] == p`, so a
		// primitive id is also its slot in the uploaded index buffer and a removal never has to compact.
		const std::size_t Old = Tree.PrimIndices.size();
		Tree.PrimIndices.resize(Required);
		for (std::size_t Index = Old; Index < Required; ++Index)
		{
			Tree.PrimIndices[Index] = static_cast<std::uint32_t>(Index);
		}
		Tree.PrimBounds.resize(Required);
		PrimFatBounds.resize(Required);
		PrimParent.resize(Required, KSpatialInvalidIndex);
		PrimAlive.resize(Required, 0u);
	}
	Tree.PrimBounds[Primitive]  = Bounds;
	PrimFatBounds[Primitive]    = Fat;
	PrimParent[Primitive]       = KSpatialInvalidIndex;
	PrimAlive[Primitive]        = 1u;
	++LivePrimitives;
	MarkPrimitiveDirty(Primitive);
	return Primitive;
}

inline void FDynamicBvh::FreePrimitive(std::uint32_t Primitive)
{
	if (Primitive >= PrimAlive.size() || PrimAlive[Primitive] == 0u)
	{
		return;
	}
	PrimAlive[Primitive]  = 0u;
	PrimParent[Primitive] = KSpatialInvalidIndex;
	FreePrims.push_back(Primitive);
	if (LivePrimitives > 0u)
	{
		--LivePrimitives;
	}
	MarkPrimitiveDirty(Primitive);
}

inline void FDynamicBvh::SetChildParent(std::uint32_t Child, std::uint32_t Count,
	std::uint32_t Parent) noexcept
{
	if (Child == KSpatialInvalidIndex)
	{
		return;
	}
	if (Count == 0u)
	{
		if (Child < Tree.ParentNode.size())
		{
			Tree.ParentNode[Child] = Parent;
		}
		return;
	}
	if (Child < PrimParent.size())
	{
		PrimParent[Child] = Parent;
	}
}

inline std::uint32_t FDynamicBvh::WhichSideOf(std::uint32_t Parent, std::uint32_t Child,
	std::uint32_t Count) const noexcept
{
	if (Parent >= Tree.Nodes.size())
	{
		return KSpatialInvalidIndex;
	}
	const FSpatialBvhNode& Ref = Tree.Nodes[Parent];
	if (Ref.LeftChild == Child && (Ref.LeafCounts & 0xFFFFu) == Count)
	{
		return 0u;
	}
	if (Ref.RightChild == Child && (Ref.LeafCounts >> 16u) == Count)
	{
		return 1u;
	}
	return KSpatialInvalidIndex;
}

// ── Dirty tracking (task SA-08) ────────────────────────────────────────────────────────────

inline void FDynamicBvh::MarkNodeDirty(std::uint32_t Node) noexcept
{
	if (Node == KSpatialInvalidIndex)
	{
		return;
	}
	const std::size_t Word = static_cast<std::size_t>(Node) >> 6;
	if (Word >= DirtyNodeBits.size())
	{
		DirtyNodeBits.resize(Word + 1u, 0ull);
	}
	const std::uint64_t Bit = 1ull << (Node & 63u);
	if ((DirtyNodeBits[Word] & Bit) != 0ull)
	{
		return; // already dirty: the segment bit and the counters are already set
	}
	DirtyNodeBits[Word] |= Bit;
	++DirtyNodeCount;

	const std::size_t Segment = static_cast<std::size_t>(Node) / KSpatialNodesPerDirtySegment;
	const std::size_t SegWord = Segment >> 6;
	if (SegWord >= DirtySegmentBits.size())
	{
		DirtySegmentBits.resize(SegWord + 1u, 0ull);
	}
	const std::uint64_t SegBit = 1ull << (Segment & 63u);
	if ((DirtySegmentBits[SegWord] & SegBit) == 0ull)
	{
		DirtySegmentBits[SegWord] |= SegBit;
		++DirtySegmentCount;
	}
}

inline void FDynamicBvh::MarkPrimitiveDirty(std::uint32_t Primitive) noexcept
{
	if (Primitive == KSpatialInvalidIndex)
	{
		return;
	}
	if (FirstDirtyPrim == KSpatialInvalidIndex || Primitive < FirstDirtyPrim)
	{
		FirstDirtyPrim = Primitive;
	}
	if (Primitive > LastDirtyPrim)
	{
		LastDirtyPrim = Primitive;
	}
}

inline void FDynamicBvh::ClearDirty() noexcept
{
	std::fill(DirtyNodeBits.begin(), DirtyNodeBits.end(), 0ull);
	std::fill(DirtySegmentBits.begin(), DirtySegmentBits.end(), 0ull);
	DirtySegmentCount = 0;
	DirtyNodeCount    = 0;
	FirstDirtyPrim    = KSpatialInvalidIndex;
	LastDirtyPrim     = 0;
}

inline std::vector<FSpatialDirtySegmentSpan> FDynamicBvh::CollectDirtySpans() const
{
	std::vector<FSpatialDirtySegmentSpan> Spans;
	const std::size_t NodeCount  = Tree.Nodes.size();
	const std::size_t SegWordCount = DirtySegmentBits.size();
	for (std::size_t SegWord = 0; SegWord < SegWordCount; ++SegWord)
	{
		std::uint64_t Word = DirtySegmentBits[SegWord];
		while (Word != 0ull)
		{
			const unsigned BitIndex = static_cast<unsigned>(std::countr_zero(Word));
			Word &= Word - 1ull;
			const std::size_t Segment = SegWord * 64u + BitIndex;
			const std::uint32_t First = static_cast<std::uint32_t>(Segment) * KSpatialNodesPerDirtySegment;
			if (First >= NodeCount)
			{
				continue;
			}
			const std::uint32_t Last = (std::min)(
				static_cast<std::uint32_t>(First + KSpatialNodesPerDirtySegment),
				static_cast<std::uint32_t>(NodeCount));
			std::uint32_t FirstDirty = KSpatialInvalidIndex;
			std::uint32_t LastDirty  = 0;
			for (std::uint32_t Node = First; Node < Last; ++Node)
			{
				const std::size_t NodeWord = static_cast<std::size_t>(Node) >> 6;
				if (NodeWord >= DirtyNodeBits.size())
				{
					break;
				}
				if ((DirtyNodeBits[NodeWord] & (1ull << (Node & 63u))) == 0ull)
				{
					continue;
				}
				if (FirstDirty == KSpatialInvalidIndex)
				{
					FirstDirty = Node;
				}
				LastDirty = Node;
			}
			if (FirstDirty == KSpatialInvalidIndex)
			{
				continue;
			}
			Spans.push_back(FSpatialDirtySegmentSpan{ static_cast<std::uint32_t>(Segment), FirstDirty,
				LastDirty });
		}
	}
	return Spans;
}

inline std::uint64_t FDynamicBvh::GetFullUploadBytes(bool bIncludePrimAabbs) const noexcept
{
	const std::uint64_t NodeBytes = static_cast<std::uint64_t>(Tree.Nodes.size()) * sizeof(FSpatialBvhNode);
	const std::uint64_t PrimBytes = static_cast<std::uint64_t>(Tree.PrimIndices.size()) * sizeof(std::uint32_t);
	const std::uint64_t AabbBytes =
		bIncludePrimAabbs ? static_cast<std::uint64_t>(Tree.PrimBounds.size()) * 32ull : 0ull;
	return NodeBytes + PrimBytes + AabbBytes;
}

// ── Insertion: best sibling + rotation (task SA-07) ──────────────────────────────────────────

inline auto FDynamicBvh::FindBestSibling(const FSpatialAabb& Fat) -> FSlotRef
{
	FSlotRef Best; // `Node == KSpatialInvalidIndex` means "join at the root slot"
	const float NewBoundsArea = SurfaceArea(Fat);

	// The root slot is the baseline: joining above the root costs the area of the grown root subtree.
	float BestCost = SurfaceArea(UnionAabb(Tree.LeafBounds[RootNode], Fat));

	Candidates.clear();
	Candidates.push_back(FCandidate{ RootNode, 0.0f });
	std::size_t Cursor = 0;
	while (Cursor < Candidates.size())
	{
		const FCandidate Candidate = Candidates[Cursor];
		++Cursor;
		if (Candidate.Node >= Tree.Nodes.size())
		{
			continue;
		}
		const FSpatialBvhNode& Ref = Tree.Nodes[Candidate.Node];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Ref, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count        = ChildLeafCount(Ref, Side);
			const FSpatialAabb  ChildBounds  = GetSlotBounds(Ref, Side);
			const float         ChildArea    = SurfaceArea(ChildBounds);
			const float         NewSlotArea  = SurfaceArea(UnionAabb(ChildBounds, Fat));
			const float         Cost         = NewSlotArea + Candidate.SumDelta;
			if (Cost < BestCost)
			{
				BestCost  = Cost;
				Best.Node = Candidate.Node;
				Best.Side = Side;
			}
			if (Count == 0u)
			{
				// The lower bound of everything below this child: UE's `NewDeltaCost + SumDelta`, pruned by
				// `NewBoundsArea + NewCost < BestCost` (`AABBTree.h:1525-1539`).
				const float NewSum = (NewSlotArea - ChildArea) + Candidate.SumDelta;
				if (NewBoundsArea + NewSum < BestCost && Candidates.size() < Tree.Nodes.size())
				{
					Candidates.push_back(FCandidate{ Child, NewSum });
				}
			}
		}
	}
	return Best;
}

inline void FDynamicBvh::AttachLeaf(std::uint32_t Primitive, const FSpatialAabb& Fat)
{
	if (RootNode == KSpatialInvalidIndex)
	{
		if (SinglePrim == KSpatialInvalidIndex)
		{
			SinglePrim = Primitive;
			return;
		}
		// Exactly two primitives: the first node of the tree, both sides a leaf band.
		const std::uint32_t Node    = AllocNode();
		FSpatialBvhNode&    NewNode = Tree.Nodes[Node];
		SetSlotContents(NewNode, 0u, SinglePrim, 1u, PrimFatBounds[SinglePrim]);
		SetSlotContents(NewNode, 1u, Primitive, 1u, Fat);
		PrimParent[SinglePrim]      = Node;
		PrimParent[Primitive]       = Node;
		Tree.ParentNode[Node]       = KSpatialInvalidIndex;
		Tree.LeafBounds[Node]       = UnionAabb(PrimFatBounds[SinglePrim], Fat);
		SinglePrim                  = KSpatialInvalidIndex;
		RootNode                    = Node;
		MarkNodeDirty(Node);
		return;
	}

	const FSlotRef      Best      = FindBestSibling(Fat);
	const std::uint32_t NewParent = AllocNode();
	FSpatialBvhNode&    NewNode   = Tree.Nodes[NewParent];

	if (Best.Node == KSpatialInvalidIndex)
	{
		// Join at the ROOT slot: the new parent becomes the root of the tree.
		const std::uint32_t OldRoot     = RootNode;
		const FSpatialAabb  OldRootFat  = Tree.LeafBounds[OldRoot];
		SetSlotContents(NewNode, 0u, OldRoot, 0u, OldRootFat);
		SetSlotContents(NewNode, 1u, Primitive, 1u, Fat);
		Tree.ParentNode[OldRoot]  = NewParent;
		PrimParent[Primitive]     = NewParent;
		Tree.ParentNode[NewParent] = KSpatialInvalidIndex;
		Tree.LeafBounds[NewParent] = UnionAabb(OldRootFat, Fat);
		RootNode                   = NewParent;
		MarkNodeDirty(NewParent);
		return;
	}

	const std::uint32_t ParentSide  = Best.Side;
	const std::uint32_t OldChild    = ChildIndex(Tree.Nodes[Best.Node], ParentSide);
	const std::uint32_t OldCount    = ChildLeafCount(Tree.Nodes[Best.Node], ParentSide);
	const FSpatialAabb  OldChildFat = GetSlotBounds(Tree.Nodes[Best.Node], ParentSide);

	SetSlotContents(NewNode, 0u, OldChild, OldCount, OldChildFat);
	SetSlotContents(NewNode, 1u, Primitive, 1u, Fat);
	SetChildParent(OldChild, OldCount, NewParent);
	PrimParent[Primitive]      = NewParent;
	Tree.ParentNode[NewParent] = Best.Node;
	Tree.LeafBounds[NewParent] = UnionAabb(OldChildFat, Fat);

	SetSlotContents(Tree.Nodes[Best.Node], ParentSide, NewParent, 0u, Tree.LeafBounds[NewParent]);
	Tree.LeafBounds[Best.Node] = NodeSubtreeBounds(Best.Node);
	MarkNodeDirty(Best.Node);

	// Exactly what UE does after an insert (`AABBTree.h:1697`): walk to the root updating every ancestor and
	// rotating where it strictly pays off.
	UpdateAncestorBounds(NewParent, true);
}

inline bool FDynamicBvh::DetachLeaf(std::uint32_t Primitive)
{
	if (SinglePrim == Primitive)
	{
		SinglePrim = KSpatialInvalidIndex;
		return true;
	}
	const std::uint32_t Parent = (Primitive < PrimParent.size()) ? PrimParent[Primitive]
																 : KSpatialInvalidIndex;
	if (Parent == KSpatialInvalidIndex || Parent >= Tree.Nodes.size())
	{
		return false;
	}
	const std::uint32_t Side = WhichSideOf(Parent, Primitive, 1u);
	if (Side > 1u)
	{
		return false;
	}
	const std::uint32_t OtherSide  = Side ^ 1u;
	const std::uint32_t OtherChild = ChildIndex(Tree.Nodes[Parent], OtherSide);
	const std::uint32_t OtherCount = ChildLeafCount(Tree.Nodes[Parent], OtherSide);
	if (OtherChild == KSpatialInvalidIndex)
	{
		return false;
	}
	const FSpatialAabb OtherFat = GetSlotBounds(Tree.Nodes[Parent], OtherSide);
	const std::uint32_t Grand   = Tree.ParentNode[Parent];

	if (Grand == KSpatialInvalidIndex)
	{
		// The parent was the root: the sibling is promoted to the root (or becomes the single leaf).
		if (OtherCount == 0u)
		{
			RootNode              = OtherChild;
			Tree.ParentNode[OtherChild] = KSpatialInvalidIndex;
		}
		else
		{
			RootNode   = KSpatialInvalidIndex;
			SinglePrim = OtherChild;
			PrimParent[OtherChild] = KSpatialInvalidIndex;
		}
	}
	else
	{
		const std::uint32_t GrandSide = WhichSideOf(Grand, Parent, 0u);
		if (GrandSide > 1u)
		{
			return false;
		}
		SetSlotContents(Tree.Nodes[Grand], GrandSide, OtherChild, OtherCount, OtherFat);
		Tree.LeafBounds[Grand] = NodeSubtreeBounds(Grand);
		MarkNodeDirty(Grand);
		SetChildParent(OtherChild, OtherCount, Grand);
		UpdateAncestorBounds(Grand, false);
	}
	FreeNode(Parent);
	PrimParent[Primitive] = KSpatialInvalidIndex;
	return true;
}

inline void FDynamicBvh::UpdateAncestorBounds(std::uint32_t Node, bool bRotate)
{
	std::uint32_t Current = Node;
	std::uint32_t Parent  = (Current < Tree.ParentNode.size()) ? Tree.ParentNode[Current]
															   : KSpatialInvalidIndex;
	std::uint32_t Guard   = 0;
	while (Parent != KSpatialInvalidIndex)
	{
		if (Parent >= Tree.Nodes.size() || ++Guard > Tree.Nodes.size())
		{
			return; // a corrupt parent chain stops here instead of looping forever
		}
		const std::uint32_t Side = WhichSideOf(Parent, Current, 0u);
		if (Side > 1u)
		{
			return;
		}
		SetSlotContents(Tree.Nodes[Parent], Side, Current, 0u, NodeSubtreeBounds(Current));
		Tree.LeafBounds[Parent] = NodeSubtreeBounds(Parent);
		MarkNodeDirty(Parent);
		if (bRotate)
		{
			(void)RotateNode(Parent);
		}
		Current = Parent;
		Parent  = Tree.ParentNode[Current];
	}
}

inline bool FDynamicBvh::RotateNode(std::uint32_t Node)
{
	if (Node >= Tree.Nodes.size())
	{
		return false;
	}
	{
		const FSpatialBvhNode& Ref = Tree.Nodes[Node];
		if ((Ref.LeafCounts & 0xFFFFu) != 0u || (Ref.LeafCounts >> 16u) != 0u)
		{
			return false; // not an internal node: nothing to rotate
		}
	}

	// Ported from UE 5.6 `AABBTree.h:1541-1600`: a grandchild may swap with its aunt, and the swap is taken
	// only when it STRICTLY lowers the mother's area (the only cost that changes).
	std::uint32_t BestMother = KSpatialInvalidIndex;
	std::uint32_t BestGrand  = 0u;
	std::uint32_t BestAuntSide = 0u;
	float         BestDelta    = 0.0f;

	for (std::uint32_t AuntSideRef = 0; AuntSideRef < 2u; ++AuntSideRef)
	{
		const std::uint32_t MotherSide = AuntSideRef ^ 1u;
		const std::uint32_t Aunt       = ChildIndex(Tree.Nodes[Node], AuntSideRef);
		const std::uint32_t Mother     = ChildIndex(Tree.Nodes[Node], MotherSide);
		if (Aunt == KSpatialInvalidIndex || Mother == KSpatialInvalidIndex)
		{
			continue;
		}
		if (ChildLeafCount(Tree.Nodes[Node], MotherSide) != 0u)
		{
			continue; // the mother is a leaf band: no grandchildren to swap
		}
		const FSpatialAabb AuntFat      = GetSlotBounds(Tree.Nodes[Node], AuntSideRef);
		const float        MotherBefore = SurfaceArea(GetSlotBounds(Tree.Nodes[Node], MotherSide));
		for (std::uint32_t GrandSide = 0; GrandSide < 2u; ++GrandSide)
		{
			const std::uint32_t Grand = ChildIndex(Tree.Nodes[Mother], GrandSide);
			if (Grand == KSpatialInvalidIndex)
			{
				continue;
			}
			const FSpatialAabb SiblingFat = GetSlotBounds(Tree.Nodes[Mother], GrandSide ^ 1u);
			const float        MotherAfter = SurfaceArea(UnionAabb(AuntFat, SiblingFat));
			const float        Delta       = MotherAfter - MotherBefore;
			if (Delta < BestDelta)
			{
				BestDelta    = Delta;
				BestMother   = Mother;
				BestGrand    = GrandSide;
				BestAuntSide = AuntSideRef;
			}
		}
	}
	if (BestMother == KSpatialInvalidIndex)
	{
		return false;
	}

	// Perform the swap (all values captured first: the writes below alias the same node array).
	const std::uint32_t MotherSide = BestAuntSide ^ 1u;
	const std::uint32_t Grand      = ChildIndex(Tree.Nodes[BestMother], BestGrand);
	const std::uint32_t GrandCount = ChildLeafCount(Tree.Nodes[BestMother], BestGrand);
	const FSpatialAabb  GrandFat   = GetSlotBounds(Tree.Nodes[BestMother], BestGrand);
	const std::uint32_t Aunt       = ChildIndex(Tree.Nodes[Node], BestAuntSide);
	const std::uint32_t AuntCount  = ChildLeafCount(Tree.Nodes[Node], BestAuntSide);
	const FSpatialAabb  AuntFat    = GetSlotBounds(Tree.Nodes[Node], BestAuntSide);

	SetSlotContents(Tree.Nodes[Node], BestAuntSide, Grand, GrandCount, GrandFat);
	SetChildParent(Grand, GrandCount, Node);

	SetSlotContents(Tree.Nodes[BestMother], BestGrand, Aunt, AuntCount, AuntFat);
	SetChildParent(Aunt, AuntCount, BestMother);
	Tree.LeafBounds[BestMother] = NodeSubtreeBounds(BestMother);
	MarkNodeDirty(BestMother);

	// The node's mother side keeps the mother, but the mother's own bounds just changed.
	SetSlotContents(Tree.Nodes[Node], MotherSide, BestMother, 0u, Tree.LeafBounds[BestMother]);
	Tree.LeafBounds[Node] = NodeSubtreeBounds(Node);
	MarkNodeDirty(Node);

	++Stats.Rotations;
	return true;
}

inline std::uint32_t FDynamicBvh::Insert(const FSpatialAabb& Bounds)
{
	if (!IsFiniteAabb(Bounds) || IsEmptyAabb(Bounds))
	{
		return KSpatialInvalidIndex;
	}
	const FSpatialAabb  Fat       = FattenAabb(Bounds, Config);
	const std::uint32_t Primitive = AllocPrimitive(Bounds, Fat);
	if (Primitive == KSpatialInvalidIndex)
	{
		return KSpatialInvalidIndex;
	}
	AttachLeaf(Primitive, Fat);
	++Stats.Inserted;
	bMissLinksDirty = true;
	return Primitive;
}

inline bool FDynamicBvh::Update(std::uint32_t Primitive, const FSpatialAabb& Bounds)
{
	if (!IsLive(Primitive) || !IsFiniteAabb(Bounds) || IsEmptyAabb(Bounds))
	{
		return false;
	}
	if (AabbContains(PrimFatBounds[Primitive], Bounds))
	{
		// THE fast path (task SA-07): the box is still inside its fat box, so the tree is untouched, no node
		// is dirtied and the node upload is ZERO bytes. The EXACT bound still moves -- an exact query (CPU or
		// the GPU per-primitive AABB path) must never answer a stale position -- so only the primitive's own
		// 32 B record is marked dirty.
		++Stats.SkippedByFatBounds;
		Tree.PrimBounds[Primitive] = Bounds;
		MarkPrimitiveDirty(Primitive);
		return false;
	}

	// It left its fat box: re-insert at the best sibling so the tree does not decay into a list, and give it
	// a fresh fat box around the new position.
	const FSpatialAabb Fat = FattenAabb(Bounds, Config);
	Tree.PrimBounds[Primitive] = Bounds;
	PrimFatBounds[Primitive]   = Fat;
	MarkPrimitiveDirty(Primitive);
	++Stats.Updated;
	++Stats.Reinserted;

	if (!DetachLeaf(Primitive))
	{
		// Cannot happen for a well-formed tree (a LIVE primitive is always attached to exactly one leaf).
		// Refusing is the safe answer: attaching a second leaf would make the primitive show up TWICE in
		// every overlap / pair query, which is far worse than a stale position on an already-corrupt tree.
		return false;
	}
	AttachLeaf(Primitive, Fat);
	bMissLinksDirty = true;
	return true;
}

inline bool FDynamicBvh::Remove(std::uint32_t Primitive)
{
	if (!IsLive(Primitive))
	{
		return false;
	}
	const bool bDetached = DetachLeaf(Primitive);
	FreePrimitive(Primitive);
	if (bDetached)
	{
		++Stats.Removed;
		bMissLinksDirty = true;
	}
	return bDetached;
}

// ── Derived state: miss links, depth, root bounds ───────────────────────────────────────────

inline void FDynamicBvh::RecomputeMissLinks()
{
	const std::uint32_t NodeCount = static_cast<std::uint32_t>(Tree.Nodes.size());
	for (std::uint32_t Node = 0; Node < NodeCount; ++Node)
	{
		if (Node >= NodeUsed.size() || NodeUsed[Node] == 0u)
		{
			continue;
		}
		std::uint32_t Link = KSpatialInvalidIndex;
		if (!ComputeMissLink(Tree, Node, Link))
		{
			Link = KSpatialInvalidIndex;
		}
		if (Tree.Nodes[Node].MissLink != Link)
		{
			Tree.Nodes[Node].MissLink = Link;
			MarkNodeDirty(Node);
		}
	}
}

inline std::uint32_t FDynamicBvh::ComputeMaxDepth()
{
	if (RootNode == KSpatialInvalidIndex)
	{
		return 0u;
	}
	std::uint32_t MaxDepth = 0u;
	DepthStack.clear();
	DepthStack.emplace_back(RootNode, 0u);
	while (!DepthStack.empty())
	{
		const std::pair<std::uint32_t, std::uint32_t> Item = DepthStack.back();
		DepthStack.pop_back();
		if (Item.first >= Tree.Nodes.size())
		{
			continue;
		}
		if (Item.second > MaxDepth)
		{
			MaxDepth = Item.second;
		}
		const FSpatialBvhNode& Ref = Tree.Nodes[Item.first];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			if (ChildIndex(Ref, Side) != KSpatialInvalidIndex && ChildLeafCount(Ref, Side) == 0u)
			{
				DepthStack.emplace_back(ChildIndex(Ref, Side), Item.second + 1u);
			}
		}
	}
	return MaxDepth;
}

inline void FDynamicBvh::RefreshDerivedState()
{
	if (bMissLinksDirty)
	{
		RecomputeMissLinks();
		bMissLinksDirty = false;
		++Stats.MissLinkRecomputes;
	}
	Tree.MaxDepth = ComputeMaxDepth();
	if (RootNode != KSpatialInvalidIndex)
	{
		Tree.RootBounds            = NodeSubtreeBounds(RootNode);
		Tree.LeafBounds[RootNode]  = Tree.RootBounds;
	}
	else if (SinglePrim != KSpatialInvalidIndex && SinglePrim < PrimFatBounds.size())
	{
		Tree.RootBounds = PrimFatBounds[SinglePrim];
	}
	else
	{
		Tree.RootBounds = EmptyAabb();
	}
	Tree.bStableSlotLayout = true;
}

inline bool FDynamicBvh::ValidateMissLinks(std::uint32_t* OutFirstBadNode)
{
	RefreshDerivedState();
	return Maho::SpatialAccel::Detail::ValidateMissLinks(Tree, OutFirstBadNode);
}

inline FSpatialDynamicBvhStats FDynamicBvh::GetStats() const noexcept
{
	FSpatialDynamicBvhStats Out   = Stats;
	Out.AllocatedNodes            = static_cast<std::uint32_t>(Tree.Nodes.size());
	Out.FreeNodes                 = static_cast<std::uint32_t>(FreeNodes.size());
	Out.LivePrimitives            = LivePrimitives;
	Out.MaxDepth                  = Tree.MaxDepth;
	Out.DirtySegments             = DirtySegmentCount;
	Out.DirtyNodes                = DirtyNodeCount;
	return Out;
}

} // namespace Maho::SpatialAccel::Detail
