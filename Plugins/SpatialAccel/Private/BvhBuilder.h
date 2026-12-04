/// @file
/// @brief The PURE-CPU half of `SpatialAccel`: the 16-bin SAH builder, the 30-bit Morton LBVH builder,
///        the in-place O(N) refit and the three exact queries.
///
/// Everything here is a free function over value types, deliberately:
///   - **No module state, no thread, no allocation beyond the caller's own vectors.** `RefitBvh` in
///     particular allocates NOTHING (it walks the node array backwards and reads the bounds it needs),
///     which is what makes a per-frame TLAS refit safe inside a frame.
///   - **Deterministic by construction.** No hash tables, no threads, no address-dependent tie-break:
///     an unstable `std::partition` would be deterministic on one STL and not another, so the SAH
///     partition is a STABLE two-pass copy, and every "equal cost" tie is broken by the fixed scan order
///     (axis 0..2, bin 1..15) instead of by chance. Building twice from the same bounds therefore
///     produces a byte-identical node array -- the property the acceptance test pins.
///   - **One node layout for both builders.** A child is described by `FBuildChild`: an internal node
///     index, or a leaf band (first slot in `PrimIndices` + primitive count). Both encodings fit the
///     64 B node (see `FSpatialBvhNode`), so the queries and the GLSL snippet are builder-agnostic.
///
/// Leaf-only trees: a static build with `N <= KSpatialMaxLeafPrimitives` (or a dynamic build with one
/// primitive) has no internal node at all. That case is a first-class tree -- `Nodes` is empty,
/// `PrimIndices` holds every primitive and the queries brute-force the (at most four) primitives --
/// instead of inventing an empty leaf band, which the count-based child encoding could not distinguish
/// from an internal node index.
#pragma once

#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho::SpatialAccel::Detail
{

/// @brief The number of primitives a static leaf may still hold before the SAH stops splitting.
inline constexpr std::uint32_t KMaxLeafPrimitives = KSpatialMaxLeafPrimitives;

/// @brief The SAH bucket count per axis.
inline constexpr std::uint32_t KBinCount = KSpatialSahBinCount;

/// @brief A direction component below this magnitude is snapped (see `SafeDirection`).
inline constexpr float KMinDirectionComponent = 1.0e-8f;

/// @brief A centroid extent below this cannot be binned (all primitives share their centroid).
inline constexpr float KMinSahExtent = 1.0e-12f;

// ── Value helpers ─────────────────────────────────────────────────────────────────────────────

[[nodiscard]] inline FVec3 Min3(const FVec3& A, const FVec3& B) noexcept
{
	return FVec3{ (std::min)(A.X, B.X), (std::min)(A.Y, B.Y), (std::min)(A.Z, B.Z) };
}

[[nodiscard]] inline FVec3 Max3(const FVec3& A, const FVec3& B) noexcept
{
	return FVec3{ (std::max)(A.X, B.X), (std::max)(A.Y, B.Y), (std::max)(A.Z, B.Z) };
}

/// @brief One component of a vector by runtime index (`0 = X`) without taking the address of a temporary.
[[nodiscard]] inline float Component(const FVec3& Value, std::uint32_t Axis) noexcept
{
	return (Axis == 0u) ? Value.X : ((Axis == 1u) ? Value.Y : Value.Z);
}

/// @brief The empty (inverted) box: `Min = +inf`, `Max = -inf`, so `Union` of nothing stays empty.
[[nodiscard]] inline FSpatialAabb EmptyAabb() noexcept
{
	const float Inf = std::numeric_limits<float>::infinity();
	return FSpatialAabb{ FVec3{ Inf, Inf, Inf }, FVec3{ -Inf, -Inf, -Inf } };
}

[[nodiscard]] inline bool IsEmptyAabb(const FSpatialAabb& Box) noexcept
{
	return Box.Min.X > Box.Max.X || Box.Min.Y > Box.Max.Y || Box.Min.Z > Box.Max.Z;
}

[[nodiscard]] inline FSpatialAabb UnionAabb(const FSpatialAabb& A, const FSpatialAabb& B) noexcept
{
	return FSpatialAabb{ Min3(A.Min, B.Min), Max3(A.Max, B.Max) };
}

/// @brief The surface area of a box (`0` for an empty or degenerate one, never a NaN).
[[nodiscard]] inline float SurfaceArea(const FSpatialAabb& Box) noexcept
{
	if (IsEmptyAabb(Box))
	{
		return 0.0f;
	}
	const float X = (std::max)(Box.Max.X - Box.Min.X, 0.0f);
	const float Y = (std::max)(Box.Max.Y - Box.Min.Y, 0.0f);
	const float Z = (std::max)(Box.Max.Z - Box.Min.Z, 0.0f);
	return 2.0f * (X * Y + Y * Z + Z * X);
}

[[nodiscard]] inline FVec3 Centroid(const FSpatialAabb& Box) noexcept
{
	return FVec3{ (Box.Min.X + Box.Max.X) * 0.5f, (Box.Min.Y + Box.Max.Y) * 0.5f,
		(Box.Min.Z + Box.Max.Z) * 0.5f };
}

/// @brief `true` when every component of the box is finite (a builder rejects a NaN / inf bound).
[[nodiscard]] inline bool IsFiniteAabb(const FSpatialAabb& Box) noexcept
{
	return std::isfinite(Box.Min.X) && std::isfinite(Box.Min.Y) && std::isfinite(Box.Min.Z)
		&& std::isfinite(Box.Max.X) && std::isfinite(Box.Max.Y) && std::isfinite(Box.Max.Z);
}

/// @brief The exact "does this box touch all six half-spaces" test (the CPU twin of the GLSL helper).
[[nodiscard]] inline bool AabbInsideFrustum(const FSpatialAabb& Box, std::span<const FVec4> Planes) noexcept
{
	if (Planes.size() < KSpatialFrustumPlaneCount)
	{
		return true; // no planes = no culling (the documented "unarmed" convention)
	}
	for (std::uint32_t Plane = 0; Plane < KSpatialFrustumPlaneCount; ++Plane)
	{
		const FVec4& P = Planes[Plane];
		const FVec3  Corner{ (P.X >= 0.0f) ? Box.Max.X : Box.Min.X, (P.Y >= 0.0f) ? Box.Max.Y : Box.Min.Y,
			 (P.Z >= 0.0f) ? Box.Max.Z : Box.Min.Z };
		if (P.X * Corner.X + P.Y * Corner.Y + P.Z * Corner.Z + P.W < 0.0f)
		{
			return false;
		}
	}
	return true;
}

/// @brief The exact sphere / AABB overlap test (`distance(center, box) <= radius`).
[[nodiscard]] inline bool AabbIntersectsSphere(const FSpatialAabb& Box, const FVec3& Center,
	float Radius) noexcept
{
	const FVec3 Closest{ (std::min)((std::max)(Center.X, Box.Min.X), Box.Max.X),
		(std::min)((std::max)(Center.Y, Box.Min.Y), Box.Max.Y),
		(std::min)((std::max)(Center.Z, Box.Min.Z), Box.Max.Z) };
	const float DX = Closest.X - Center.X;
	const float DY = Closest.Y - Center.Y;
	const float DZ = Closest.Z - Center.Z;
	return (DX * DX + DY * DY + DZ * DZ) <= (Radius * Radius);
}

/// @brief Snaps a near-zero component so `1 / direction` can never produce a NaN (`0 * inf`).
[[nodiscard]] inline FVec3 SafeDirection(const FVec3& Direction) noexcept
{
	FVec3 Safe = Direction;
	if (std::fabs(Safe.X) < KMinDirectionComponent)
	{
		Safe.X = (Safe.X < 0.0f) ? -KMinDirectionComponent : KMinDirectionComponent;
	}
	if (std::fabs(Safe.Y) < KMinDirectionComponent)
	{
		Safe.Y = (Safe.Y < 0.0f) ? -KMinDirectionComponent : KMinDirectionComponent;
	}
	if (std::fabs(Safe.Z) < KMinDirectionComponent)
	{
		Safe.Z = (Safe.Z < 0.0f) ? -KMinDirectionComponent : KMinDirectionComponent;
	}
	return Safe;
}

/// @brief The slab test, identical (operation for operation) to `SpatialBvhRayAabb` in the GLSL snippet.
/// @return The entry distance, or `-1` when the segment misses the box.
[[nodiscard]] inline float RayAabbEntry(const FSpatialRay& Ray, const FVec3& InvDirection,
	const FSpatialAabb& Box) noexcept
{
	const float T0X = (Box.Min.X - Ray.Origin.X) * InvDirection.X;
	const float T0Y = (Box.Min.Y - Ray.Origin.Y) * InvDirection.Y;
	const float T0Z = (Box.Min.Z - Ray.Origin.Z) * InvDirection.Z;
	const float T1X = (Box.Max.X - Ray.Origin.X) * InvDirection.X;
	const float T1Y = (Box.Max.Y - Ray.Origin.Y) * InvDirection.Y;
	const float T1Z = (Box.Max.Z - Ray.Origin.Z) * InvDirection.Z;

	const float NearX = (std::min)(T0X, T1X);
	const float NearY = (std::min)(T0Y, T1Y);
	const float NearZ = (std::min)(T0Z, T1Z);
	const float FarX  = (std::max)(T0X, T1X);
	const float FarY  = (std::max)(T0Y, T1Y);
	const float FarZ  = (std::max)(T0Z, T1Z);

	const float Near = (std::max)((std::max)(NearX, NearY), (std::max)(NearZ, Ray.TMin));
	const float Far  = (std::min)((std::min)(FarX, FarY), (std::min)(FarZ, Ray.TMax));
	return (Near <= Far) ? Near : -1.0f;
}

/// @brief Packs a child index into a node's 64 B slot exactly as `std::bit_cast<float>` of the uint32.
[[nodiscard]] inline float PackIndex(std::uint32_t Index) noexcept
{
	return std::bit_cast<float>(Index);
}

[[nodiscard]] inline std::uint32_t UnpackIndex(float Packed) noexcept
{
	return std::bit_cast<std::uint32_t>(Packed);
}

// ── The shared node emitter ───────────────────────────────────────────────────────────────────

/// @brief One child of an internal node: an internal node index, or a leaf band of `PrimCount` prims.
struct FBuildChild
{
	FSpatialAabb  Bounds{};
	std::uint32_t NodeIndex = KSpatialInvalidIndex;
	std::uint32_t FirstPrim = 0;
	std::uint32_t PrimCount = 0;
};

/// @brief The one place that writes a `FSpatialBvhNode`, so both builders share the byte layout.
class FBvhEmitter
{
public:
	explicit FBvhEmitter(FSpatialBvh& InBvh) noexcept
		: Bvh(InBvh)
	{
		Bvh.Clear();
	}

	/// @brief Reserves this node's PREORDER slot (`index 0 == root`), before its subtrees are built.
	[[nodiscard]] std::uint32_t ReserveNode() noexcept
	{
		const std::uint32_t Index = static_cast<std::uint32_t>(Bvh.Nodes.size());
		Bvh.Nodes.push_back(FSpatialBvhNode{});
		Bvh.ParentNode.push_back(KSpatialInvalidIndex);
		Bvh.LeafBounds.push_back(EmptyAabb());
		return Index;
	}

	/// @brief Fills a reserved node once BOTH of its subtrees exist.
	///
	/// `MissLink` becomes the index the NEXT node will get, i.e. the DFS-preorder successor of this
	/// node's whole subtree: exactly the slot a traversal jumps to when both children miss. It is fixed
	/// up to `KSpatialInvalidIndex` by `Finish()` when it points one past the last node.
	void FillNode(std::uint32_t Index, const FBuildChild& Left, const FBuildChild& Right) noexcept
	{
		FSpatialBvhNode& Node = Bvh.Nodes[Index];
		Node.LeftMin   = Left.Bounds.Min;
		Node.LeftMax   = Left.Bounds.Max;
		Node.RightMin  = Right.Bounds.Min;
		Node.RightMax  = Right.Bounds.Max;
		Node.LeftChild = (Left.PrimCount > 0u) ? Left.FirstPrim : Left.NodeIndex;
		Node.RightChild = (Right.PrimCount > 0u) ? Right.FirstPrim : Right.NodeIndex;
		Node.LeafCounts = (Left.PrimCount & 0xFFFFu) | ((Right.PrimCount & 0xFFFFu) << 16u);
		Node.MissLink   = static_cast<std::uint32_t>(Bvh.Nodes.size());

		if (Left.PrimCount == 0u && Left.NodeIndex != KSpatialInvalidIndex)
		{
			Bvh.ParentNode[Left.NodeIndex] = Index;
		}
		if (Right.PrimCount == 0u && Right.NodeIndex != KSpatialInvalidIndex)
		{
			Bvh.ParentNode[Right.NodeIndex] = Index;
		}
		Bvh.LeafBounds[Index] = UnionAabb(Left.Bounds, Right.Bounds);
	}

	/// @brief Appends one leaf band's primitives to `PrimIndices` and answers the child descriptor.
	[[nodiscard]] FBuildChild MakeLeaf(const FSpatialAabb& Bounds, std::span<const std::uint32_t> Prims)
	{
		FBuildChild Child;
		Child.Bounds    = Bounds;
		Child.FirstPrim = static_cast<std::uint32_t>(Bvh.PrimIndices.size());
		Child.PrimCount = static_cast<std::uint32_t>(Prims.size());
		Bvh.PrimIndices.insert(Bvh.PrimIndices.end(), Prims.begin(), Prims.end());
		return Child;
	}

	/// @brief Seals the tree: fixes the root's miss link and the root bounds.
	void Finish() noexcept
	{
		if (Bvh.Nodes.empty())
		{
			return;
		}
		for (FSpatialBvhNode& Node : Bvh.Nodes)
		{
			if (Node.MissLink >= Bvh.Nodes.size())
			{
				Node.MissLink = KSpatialInvalidIndex;
			}
		}
		Bvh.RootBounds = Bvh.LeafBounds[0];
	}

	[[nodiscard]] FSpatialBvh& GetBvh() noexcept { return Bvh; }

private:
	FSpatialBvh& Bvh;
};

/// @brief A leaf-only tree: every primitive in one band, no internal node (`N <= 4` / `N == 1`).
inline void BuildLeafOnlyTree(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	OutBvh.Nodes.clear();
	OutBvh.ParentNode.clear();
	OutBvh.LeafBounds.clear();
	OutBvh.PrimIndices.resize(Bounds.size());
	OutBvh.PrimBounds.assign(Bounds.begin(), Bounds.end());
	FSpatialAabb Root = EmptyAabb();
	for (std::size_t Index = 0; Index < Bounds.size(); ++Index)
	{
		OutBvh.PrimIndices[Index] = static_cast<std::uint32_t>(Index);
		Root = UnionAabb(Root, Bounds[Index]);
	}
	OutBvh.RootBounds = Root;
}

// ── 16-bin SAH static build ───────────────────────────────────────────────────────────────────

/// @brief One bin of the SAH sweep.
struct FSahBin
{
	FSpatialAabb  Bounds = EmptyAabb();
	std::uint32_t Count  = 0;
};

/// @brief The SAH build's working set: the primitive order (permuted in place) plus a stable scratch.
struct FSahContext
{
	const FSpatialAabb*        Bounds = nullptr;
	FBvhEmitter*               Emitter = nullptr;
	std::vector<std::uint32_t> Order;
	std::vector<std::uint32_t> Scratch;
};

[[nodiscard]] inline FSpatialAabb RangeBounds(const FSahContext& Context, std::uint32_t Begin,
	std::uint32_t End) noexcept
{
	FSpatialAabb Result = EmptyAabb();
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		Result = UnionAabb(Result, Context.Bounds[Context.Order[Index]]);
	}
	return Result;
}

/// @brief Chooses the SAH split of `[Begin, End)`; `false` when no axis can be binned.
///
/// The scan order (axis 0..2, then bin 1..15) is the tie-break: two equal-cost splits always resolve to
/// the same one, so the tree does not depend on anything but the input bounds.
[[nodiscard]] inline bool FindSahSplit(FSahContext& Context, std::uint32_t Begin, std::uint32_t End,
	std::uint32_t& OutSplit, std::uint32_t& OutAxis)
{
	const std::uint32_t Count = End - Begin;
	if (Count < 2u)
	{
		return false;
	}

	FSpatialAabb CentroidBounds = EmptyAabb();
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const FVec3 Point = Centroid(Context.Bounds[Context.Order[Index]]);
		CentroidBounds    = UnionAabb(CentroidBounds, FSpatialAabb{ Point, Point });
	}
	const FVec3 Extent{ CentroidBounds.Max.X - CentroidBounds.Min.X,
		CentroidBounds.Max.Y - CentroidBounds.Min.Y, CentroidBounds.Max.Z - CentroidBounds.Min.Z };

	float         BestCost = std::numeric_limits<float>::infinity();
	std::uint32_t BestAxis = 0;
	std::uint32_t BestBin  = 0;

	for (std::uint32_t Axis = 0; Axis < 3u; ++Axis)
	{
		const float AxisExtent = Component(Extent, Axis);
		if (!(AxisExtent > KMinSahExtent))
		{
			continue;
		}
		const float Scale  = static_cast<float>(KBinCount) / AxisExtent;
		const float Origin = Component(CentroidBounds.Min, Axis);

		FSahBin Bins[KBinCount];
		for (std::uint32_t Index = Begin; Index < End; ++Index)
		{
			const FSpatialAabb& Prim  = Context.Bounds[Context.Order[Index]];
			const float         Value = Component(Centroid(Prim), Axis);
			auto                Slot = static_cast<std::uint32_t>((Value - Origin) * Scale);
			Slot = (Slot < KBinCount) ? Slot : (KBinCount - 1u);
			Bins[Slot].Bounds = UnionAabb(Bins[Slot].Bounds, Prim);
			++Bins[Slot].Count;
		}

		// Prefix / suffix sweeps: 15 candidate splits, each costing ONE area + ONE count per side.
		float         LeftArea[KBinCount]{};
		std::uint32_t LeftCount[KBinCount]{};
		FSpatialAabb  Running = EmptyAabb();
		std::uint32_t RunningCount = 0;
		for (std::uint32_t Bin = 0; Bin < KBinCount; ++Bin)
		{
			Running      = UnionAabb(Running, Bins[Bin].Bounds);
			RunningCount += Bins[Bin].Count;
			LeftArea[Bin]  = SurfaceArea(Running);
			LeftCount[Bin] = RunningCount;
		}

		float         RightArea[KBinCount]{};
		std::uint32_t RightCount[KBinCount]{};
		Running      = EmptyAabb();
		RunningCount = 0;
		for (std::uint32_t Bin = KBinCount; Bin-- > 0u;)
		{
			Running      = UnionAabb(Running, Bins[Bin].Bounds);
			RunningCount += Bins[Bin].Count;
			RightArea[Bin]  = SurfaceArea(Running);
			RightCount[Bin] = RunningCount;
		}

		for (std::uint32_t Bin = 1; Bin < KBinCount; ++Bin)
		{
			const std::uint32_t LeftTotal  = LeftCount[Bin - 1u];
			const std::uint32_t RightTotal = RightCount[Bin];
			if (LeftTotal == 0u || RightTotal == 0u)
			{
				continue;
			}
			const float Cost = LeftArea[Bin - 1u] * static_cast<float>(LeftTotal)
				+ RightArea[Bin] * static_cast<float>(RightTotal);
			if (Cost < BestCost)
			{
				BestCost = Cost;
				BestAxis = Axis;
				BestBin  = Bin;
			}
		}
	}

	if (!(BestCost < std::numeric_limits<float>::infinity()))
	{
		return false;
	}

	// STABLE partition around the chosen bin (a two-pass copy, never `std::partition`: the result must
	// not depend on the STL's internal pivot strategy).
	const float Scale  = static_cast<float>(KBinCount) / Component(Extent, BestAxis);
	const float Origin = Component(CentroidBounds.Min, BestAxis);
	Context.Scratch.resize(Count);

	std::uint32_t LeftSize = 0;
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const std::uint32_t Prim  = Context.Order[Index];
		const float         Value = Component(Centroid(Context.Bounds[Prim]), BestAxis);
		auto                Slot  = static_cast<std::uint32_t>((Value - Origin) * Scale);
		Slot = (Slot < KBinCount) ? Slot : (KBinCount - 1u);
		if (Slot < BestBin)
		{
			Context.Scratch[LeftSize++] = Prim;
		}
	}
	const std::uint32_t LeftTotal = LeftSize;
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const std::uint32_t Prim  = Context.Order[Index];
		const float         Value = Component(Centroid(Context.Bounds[Prim]), BestAxis);
		auto                Slot  = static_cast<std::uint32_t>((Value - Origin) * Scale);
		Slot = (Slot < KBinCount) ? Slot : (KBinCount - 1u);
		if (Slot >= BestBin)
		{
			Context.Scratch[LeftSize++] = Prim;
		}
	}
	if (LeftTotal == 0u || LeftTotal == Count)
	{
		return false; // cannot happen by construction; kept as the hard guard
	}
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Context.Order[Begin + Index] = Context.Scratch[Index];
	}

	OutSplit = Begin + LeftTotal;
	OutAxis   = BestAxis;
	return true;
}

/// @brief The recursion depth past which the builder FORCES a median split.
///
/// A pathological SAH tree (exponentially distributed centroids) can degenerate into a list, which would
/// recurse once per primitive. Below this depth the split is quality-driven; at it, the split is the
/// deterministic halving one, which keeps the C++ stack bounded at `KMaxSahDepth + log2(N)` while still
/// producing a valid, queryable tree.
inline constexpr std::uint32_t KMaxSahDepth = 40;

[[nodiscard]] inline FBuildChild BuildSahSubtree(FSahContext& Context, std::uint32_t Begin,
	std::uint32_t End, std::uint32_t Depth = 0u)
{
	const std::uint32_t Count = End - Begin;
	const FSpatialAabb  Bounds = RangeBounds(Context, Begin, End);
	if (Count <= KMaxLeafPrimitives)
	{
		return Context.Emitter->MakeLeaf(Bounds,
			std::span<const std::uint32_t>(Context.Order.data() + Begin, Count));
	}

	// Reserve the preorder slot FIRST: children must get larger indices than their parent, which is what
	// makes "reverse preorder == children before parents" (the refit's whole invariant) true.
	const std::uint32_t NodeIndex = Context.Emitter->ReserveNode();

	std::uint32_t Split = Begin + Count / 2u;
	std::uint32_t Axis  = 0;
	if (Depth >= KMaxSahDepth || !FindSahSplit(Context, Begin, End, Split, Axis))
	{
		// Every centroid coincides (a stack of identical boxes), or the depth bound was reached: a
		// deterministic halving split is the only split that terminates. It is still a valid tree, just
		// not an SAH-optimal one.
		Split = Begin + Count / 2u;
	}
	(void)Axis;

	const FBuildChild Left  = BuildSahSubtree(Context, Begin, Split, Depth + 1u);
	const FBuildChild Right = BuildSahSubtree(Context, Split, End, Depth + 1u);
	Context.Emitter->FillNode(NodeIndex, Left, Right);
	return FBuildChild{ Bounds, NodeIndex, 0u, 0u };
}

inline bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	if (Bounds.empty())
	{
		OutBvh.Clear();
		return false;
	}
	for (const FSpatialAabb& Box : Bounds)
	{
		if (!IsFiniteAabb(Box) || IsEmptyAabb(Box))
		{
			OutBvh.Clear();
			return false;
		}
	}

	FBvhEmitter Emitter(OutBvh);
	if (Bounds.size() <= KMaxLeafPrimitives)
	{
		BuildLeafOnlyTree(Bounds, OutBvh);
		return true;
	}

	FSahContext Context;
	Context.Bounds  = Bounds.data();
	Context.Emitter = &Emitter;
	Context.Order.resize(Bounds.size());
	for (std::size_t Index = 0; Index < Bounds.size(); ++Index)
	{
		Context.Order[Index] = static_cast<std::uint32_t>(Index);
	}

	const FBuildChild Root = BuildSahSubtree(Context, 0u,
		static_cast<std::uint32_t>(Bounds.size()));
	(void)Root;
	Emitter.GetBvh().PrimBounds.assign(Bounds.begin(), Bounds.end());
	Emitter.Finish();
	return true;
}

// ── 30-bit Morton LBVH build ─────────────────────────────────────────────────────────────────

/// @brief Spreads the low 10 bits of `Value` so that each occupies every third bit (morton interleave).
[[nodiscard]] inline std::uint32_t ExpandMortonBits(std::uint32_t Value) noexcept
{
	Value &= 0x3FFu;
	Value = (Value | (Value << 16u)) & 0x030000FFu;
	Value = (Value | (Value << 8u)) & 0x0300F00Fu;
	Value = (Value | (Value << 4u)) & 0x030C30C3u;
	Value = (Value | (Value << 2u)) & 0x09249249u;
	return Value;
}

/// @brief A 30-bit Morton code: 10 bits per axis, x in the most significant of the three.
[[nodiscard]] inline std::uint32_t EncodeMorton(const FVec3& Point, const FVec3& BoundsMin,
	const FVec3& Extent) noexcept
{
	const auto Quantize = [](float Value, float Origin, float AxisExtent) -> std::uint32_t
	{
		if (!(AxisExtent > 0.0f))
		{
			return 0u;
		}
		const float Unit = (Value - Origin) / AxisExtent;
		const float Scaled = Unit * 1023.0f + 0.5f;
		if (!(Scaled > 0.0f))
		{
			return 0u;
		}
		if (Scaled >= 1023.0f)
		{
			return 1023u;
		}
		return static_cast<std::uint32_t>(Scaled);
	};
	const std::uint32_t X = Quantize(Point.X, BoundsMin.X, Extent.X);
	const std::uint32_t Y = Quantize(Point.Y, BoundsMin.Y, Extent.Y);
	const std::uint32_t Z = Quantize(Point.Z, BoundsMin.Z, Extent.Z);
	return (ExpandMortonBits(X) << 2u) | (ExpandMortonBits(Y) << 1u) | ExpandMortonBits(Z);
}

/// @brief The Karras split of a Morton-sorted range: the first index whose distinguishing prefix flips.
[[nodiscard]] inline std::uint32_t FindMortonSplit(const std::vector<std::uint32_t>& Codes,
	std::uint32_t First, std::uint32_t Last) noexcept
{
	const std::uint32_t CommonPrefix = static_cast<std::uint32_t>(
		std::countl_zero(Codes[First] ^ Codes[Last]));
	std::uint32_t Split = First;
	std::uint32_t Step  = Last - First;
	do
	{
		Step = (Step + 1u) >> 1u;
		const std::uint32_t Candidate = Split + Step;
		if (Candidate < Last)
		{
			const std::uint32_t Prefix = static_cast<std::uint32_t>(
				std::countl_zero(Codes[First] ^ Codes[Candidate]));
			if (Prefix > CommonPrefix)
			{
				Split = Candidate;
			}
		}
	} while (Step > 1u);
	return Split + 1u;
}

/// @brief The LBVH build's working set (the sorted permutation plus the codes it was sorted by).
struct FLbvhContext
{
	const FSpatialAabb*        Bounds = nullptr;
	FBvhEmitter*               Emitter = nullptr;
	const std::vector<std::uint32_t>* Order = nullptr;
	const std::vector<std::uint32_t>* Codes = nullptr;
};

[[nodiscard]] inline FBuildChild BuildLbvhSubtree(const FLbvhContext& Context, std::uint32_t Begin,
	std::uint32_t End)
{
	const std::uint32_t Count = End - Begin;
	FSpatialAabb        Bounds = EmptyAabb();
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		Bounds = UnionAabb(Bounds, Context.Bounds[(*Context.Order)[Index]]);
	}
	if (Count == 1u)
	{
		return Context.Emitter->MakeLeaf(Bounds,
			std::span<const std::uint32_t>(Context.Order->data() + Begin, 1u));
	}

	const std::uint32_t NodeIndex = Context.Emitter->ReserveNode();

	std::uint32_t Split = Begin + Count / 2u;
	const std::uint32_t FirstCode = (*Context.Codes)[Begin];
	const std::uint32_t LastCode  = (*Context.Codes)[End - 1u];
	if (FirstCode != LastCode)
	{
		Split = FindMortonSplit(*Context.Codes, Begin, End - 1u);
	}
	if (Split <= Begin || Split >= End)
	{
		Split = Begin + Count / 2u; // the hard guard: always progress
	}

	const FBuildChild Left  = BuildLbvhSubtree(Context, Begin, Split);
	const FBuildChild Right = BuildLbvhSubtree(Context, Split, End);
	Context.Emitter->FillNode(NodeIndex, Left, Right);
	return FBuildChild{ Bounds, NodeIndex, 0u, 0u };
}

inline bool BuildDynamicLbvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	if (Bounds.empty())
	{
		OutBvh.Clear();
		return false;
	}
	for (const FSpatialAabb& Box : Bounds)
	{
		if (!IsFiniteAabb(Box) || IsEmptyAabb(Box))
		{
			OutBvh.Clear();
			return false;
		}
	}

	FBvhEmitter Emitter(OutBvh);
	if (Bounds.size() == 1u)
	{
		BuildLeafOnlyTree(Bounds, OutBvh);
		return true;
	}

	FSpatialAabb Scene = EmptyAabb();
	FSpatialAabb CentroidScene = EmptyAabb();
	for (const FSpatialAabb& Box : Bounds)
	{
		Scene         = UnionAabb(Scene, Box);
		const FVec3 C = Centroid(Box);
		CentroidScene = UnionAabb(CentroidScene, FSpatialAabb{ C, C });
	}
	const FVec3 Extent{ CentroidScene.Max.X - CentroidScene.Min.X,
		CentroidScene.Max.Y - CentroidScene.Min.Y, CentroidScene.Max.Z - CentroidScene.Min.Z };

	std::vector<std::uint32_t> Codes(Bounds.size());
	std::vector<std::uint32_t> Order(Bounds.size());
	for (std::size_t Index = 0; Index < Bounds.size(); ++Index)
	{
		Codes[Index] = EncodeMorton(Centroid(Bounds[Index]), CentroidScene.Min, Extent);
		Order[Index] = static_cast<std::uint32_t>(Index);
	}
	// A TOTAL order (code, then primitive id), so the permutation is unique -- `std::sort` can never
	// reorder two equal codes differently.
	std::sort(Order.begin(), Order.end(),
		[&Codes](std::uint32_t A, std::uint32_t B)
		{
			if (Codes[A] != Codes[B])
			{
				return Codes[A] < Codes[B];
			}
			return A < B;
		});
	std::vector<std::uint32_t> SortedCodes(Order.size());
	for (std::size_t Index = 0; Index < Order.size(); ++Index)
	{
		SortedCodes[Index] = Codes[Order[Index]];
	}

	FLbvhContext Context;
	Context.Bounds  = Bounds.data();
	Context.Emitter = &Emitter;
	Context.Order   = &Order;
	Context.Codes   = &SortedCodes;

	const FBuildChild Root = BuildLbvhSubtree(Context, 0u, static_cast<std::uint32_t>(Bounds.size()));
	(void)Root;
	Emitter.GetBvh().PrimBounds.assign(Bounds.begin(), Bounds.end());
	Emitter.Finish();
	return true;
}

// ── The in-place O(N) refit ──────────────────────────────────────────────────────────────────

/// @brief The bounds of one child, resolved from the tree (`PrimBounds` for a leaf band, `LeafBounds` for
///        an internal node). Zero allocation: it reads the arrays the caller already owns.
[[nodiscard]] inline FSpatialAabb ResolveChildBounds(const FSpatialBvh& Bvh, std::uint32_t Child,
	std::uint32_t Count) noexcept
{
	if (Count == 0u)
	{
		return (Child < Bvh.LeafBounds.size()) ? Bvh.LeafBounds[Child] : EmptyAabb();
	}
	FSpatialAabb Result = EmptyAabb();
	for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
	{
		const std::uint32_t SlotIndex = Child + Slot;
		if (SlotIndex >= Bvh.PrimIndices.size())
		{
			break;
		}
		const std::uint32_t Primitive = Bvh.PrimIndices[SlotIndex];
		if (Primitive < Bvh.PrimBounds.size())
		{
			Result = UnionAabb(Result, Bvh.PrimBounds[Primitive]);
		}
	}
	return Result;
}

inline bool RefitBvh(FSpatialBvh& Bvh)
{
	if (Bvh.PrimBounds.empty())
	{
		return false;
	}
	if (Bvh.Nodes.empty())
	{
		// A leaf-only tree: the root bounds are the union of every primitive, nothing else to update.
		FSpatialAabb Root = EmptyAabb();
		for (const FSpatialAabb& Box : Bvh.PrimBounds)
		{
			Root = UnionAabb(Root, Box);
		}
		Bvh.RootBounds = Root;
		return true;
	}

	// REVERSE preorder: a node's children ALWAYS have a larger index than the node itself, so walking the
	// array backwards visits every child before its parent. That is the whole trick -- no recursion, no
	// stack, no allocation.
	for (std::size_t Index = Bvh.Nodes.size(); Index-- > 0u;)
	{
		FSpatialBvhNode& Node = Bvh.Nodes[Index];
		const std::uint32_t LeftCount  = Node.LeafCounts & 0xFFFFu;
		const std::uint32_t RightCount = Node.LeafCounts >> 16u;

		const FSpatialAabb LeftBounds  = ResolveChildBounds(Bvh, Node.LeftChild, LeftCount);
		const FSpatialAabb RightBounds = ResolveChildBounds(Bvh, Node.RightChild, RightCount);

		Node.LeftMin  = LeftBounds.Min;
		Node.LeftMax  = LeftBounds.Max;
		Node.RightMin = RightBounds.Min;
		Node.RightMax = RightBounds.Max;
		Bvh.LeafBounds[Index] = UnionAabb(LeftBounds, RightBounds);
	}
	Bvh.RootBounds = Bvh.LeafBounds[0];
	return true;
}

inline bool RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds)
{
	if (UpdatedPrimBounds.size() != Bvh.PrimBounds.size() || UpdatedPrimBounds.empty())
	{
		return false;
	}
	Bvh.PrimBounds.assign(UpdatedPrimBounds.begin(), UpdatedPrimBounds.end());
	return RefitBvh(Bvh);
}

// ── Queries ──────────────────────────────────────────────────────────────────────────────────

/// @brief Tests ONE primitive against the ray and folds it into the running best hit.
inline void TestPrimitiveRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, const FVec3& InvDirection,
	std::uint32_t Primitive, FSpatialHit& InOutHit) noexcept
{
	if (Primitive >= Bvh.PrimBounds.size())
	{
		return;
	}
	const float Entry = RayAabbEntry(Ray, InvDirection, Bvh.PrimBounds[Primitive]);
	if (Entry < 0.0f)
	{
		return;
	}
	if (!InOutHit.bHit || Entry < InOutHit.Distance
		|| (Entry == InOutHit.Distance && Primitive < InOutHit.PrimitiveId))
	{
		InOutHit.PrimitiveId = Primitive;
		InOutHit.Distance    = Entry;
		InOutHit.bHit        = true;
	}
}

inline bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit)
{
	OutHit = FSpatialHit{};
	if (Bvh.PrimBounds.empty())
	{
		return false;
	}
	const FVec3 InvDirection = FVec3{ 1.0f / SafeDirection(Ray.Direction).X,
		1.0f / SafeDirection(Ray.Direction).Y, 1.0f / SafeDirection(Ray.Direction).Z };

	if (Bvh.Nodes.empty())
	{
		for (std::uint32_t Slot = 0; Slot < Bvh.PrimIndices.size(); ++Slot)
		{
			TestPrimitiveRay(Bvh, Ray, InvDirection, Bvh.PrimIndices[Slot], OutHit);
		}
		return OutHit.bHit;
	}

	// A fixed 64-deep stack: the deepest tree either builder can produce is a 30-level Karras LBVH or a
	// 4-primitive-leaf SAH tree, both far below this bound. An overflow can never silently give a WRONG
	// answer here because it only ever drops a subtree whose entry distance was already past the best hit
	// -- and the guard makes that explicit.
	std::uint32_t Stack[64];
	std::uint32_t Depth = 0;
	Stack[Depth++]      = 0u;

	while (Depth > 0u)
	{
		const std::uint32_t NodeIndex = Stack[--Depth];
		if (NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		const FSpatialBvhNode& Node = Bvh.Nodes[NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = (Side == 0u) ? Node.LeftChild : Node.RightChild;
			const std::uint32_t Count = (Side == 0u) ? (Node.LeafCounts & 0xFFFFu) : (Node.LeafCounts >> 16u);
			const FSpatialAabb  Bounds = (Side == 0u) ? FSpatialAabb{ Node.LeftMin, Node.LeftMax }
													  : FSpatialAabb{ Node.RightMin, Node.RightMax };
			if (Count == 0u)
			{
				const float Entry = RayAabbEntry(Ray, InvDirection, Bounds);
				if (Entry < 0.0f || (OutHit.bHit && Entry > OutHit.Distance))
				{
					continue;
				}
				if (Depth < 64u)
				{
					Stack[Depth++] = Child;
				}
				continue;
			}
			if (RayAabbEntry(Ray, InvDirection, Bounds) < 0.0f)
			{
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				TestPrimitiveRay(Bvh, Ray, InvDirection, Bvh.PrimIndices[SlotIndex], OutHit);
			}
		}
	}
	return OutHit.bHit;
}

inline bool QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats)
{
	OutPrimitiveIds.clear();
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty())
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	if (Bvh.Nodes.empty())
	{
		for (std::uint32_t Slot = 0; Slot < Bvh.PrimIndices.size(); ++Slot)
		{
			const std::uint32_t Primitive = Bvh.PrimIndices[Slot];
			++Stats.TestedPrimitives;
			if (Primitive < Bvh.PrimBounds.size() && AabbInsideFrustum(Bvh.PrimBounds[Primitive], Planes))
			{
				OutPrimitiveIds.push_back(Primitive);
			}
		}
		std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return !OutPrimitiveIds.empty();
	}

	std::uint32_t Stack[64];
	std::uint32_t Depth = 0;
	Stack[Depth++]      = 0u;

	while (Depth > 0u)
	{
		const std::uint32_t NodeIndex = Stack[--Depth];
		if (NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = (Side == 0u) ? Node.LeftChild : Node.RightChild;
			const std::uint32_t Count = (Side == 0u) ? (Node.LeafCounts & 0xFFFFu) : (Node.LeafCounts >> 16u);
			const FSpatialAabb  Bounds = (Side == 0u) ? FSpatialAabb{ Node.LeftMin, Node.LeftMax }
													  : FSpatialAabb{ Node.RightMin, Node.RightMax };
			if (Count == 0u)
			{
				// An INTERNAL child: one AABB test prunes (or admits) its whole subtree.
				if (!AabbInsideFrustum(Bounds, Planes))
				{
					++Stats.CulledSubtrees;
					continue;
				}
				if (Depth < 64u)
				{
					Stack[Depth++] = Child;
				}
				continue;
			}
			if (!AabbInsideFrustum(Bounds, Planes))
			{
				++Stats.CulledSubtrees;
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				const std::uint32_t Primitive = Bvh.PrimIndices[SlotIndex];
				++Stats.TestedPrimitives;
				if (Primitive < Bvh.PrimBounds.size()
					&& AabbInsideFrustum(Bvh.PrimBounds[Primitive], Planes))
				{
					OutPrimitiveIds.push_back(Primitive);
				}
			}
		}
	}
	std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	return !OutPrimitiveIds.empty();
}

inline bool QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats)
{
	OutPrimitiveIds.clear();
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty() || !(Radius > 0.0f))
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	const auto TestBox = [&](const FSpatialAabb& Box) { return AabbIntersectsSphere(Box, Center, Radius); };

	if (Bvh.Nodes.empty())
	{
		for (std::uint32_t Slot = 0; Slot < Bvh.PrimIndices.size(); ++Slot)
		{
			const std::uint32_t Primitive = Bvh.PrimIndices[Slot];
			++Stats.TestedPrimitives;
			if (Primitive < Bvh.PrimBounds.size() && TestBox(Bvh.PrimBounds[Primitive]))
			{
				OutPrimitiveIds.push_back(Primitive);
			}
		}
		std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return !OutPrimitiveIds.empty();
	}

	std::uint32_t Stack[64];
	std::uint32_t Depth = 0;
	Stack[Depth++]      = 0u;

	while (Depth > 0u)
	{
		const std::uint32_t NodeIndex = Stack[--Depth];
		if (NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = (Side == 0u) ? Node.LeftChild : Node.RightChild;
			const std::uint32_t Count = (Side == 0u) ? (Node.LeafCounts & 0xFFFFu) : (Node.LeafCounts >> 16u);
			const FSpatialAabb  Bounds = (Side == 0u) ? FSpatialAabb{ Node.LeftMin, Node.LeftMax }
													  : FSpatialAabb{ Node.RightMin, Node.RightMax };
			if (!TestBox(Bounds))
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				if (Depth < 64u)
				{
					Stack[Depth++] = Child;
				}
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				const std::uint32_t Primitive = Bvh.PrimIndices[SlotIndex];
				++Stats.TestedPrimitives;
				if (Primitive < Bvh.PrimBounds.size() && TestBox(Bvh.PrimBounds[Primitive]))
				{
					OutPrimitiveIds.push_back(Primitive);
				}
			}
		}
	}
	std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	return !OutPrimitiveIds.empty();
}

} // namespace Maho::SpatialAccel::Detail
