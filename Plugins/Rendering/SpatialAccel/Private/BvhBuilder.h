/// @file
/// @brief The PURE-CPU half of `SpatialAccel`: the 16-bin SAH builder, the 30-bit Morton LBVH builder,
///        the in-place O(N) refit and the three exact queries.
///
/// Everything here is a free function over value types, deliberately:
///   - **No module state, no thread, no allocation beyond the caller's own vectors.** `RefitBvh` in
///     particular allocates NOTHING (it walks the node array backwards and reads the bounds it needs),
///     which is what makes a per-frame TLAS refit safe inside a frame. The queries keep their stack in a
///     dual-segment container whose 64-entry inline segment covers every tree these builders produce, so
///     the ordinary query path allocates nothing either.
///   - **Deterministic by construction.** No hash tables, no threads, no address-dependent tie-break:
///     an unstable `std::partition` would be deterministic on one STL and not another, so the SAH
///     partition is a STABLE two-pass copy, and every "equal cost" tie is broken by the fixed scan order
///     (axis 0..2, bin 1..15) instead of by chance. Building twice from the same bounds therefore
///     produces a byte-identical node array -- the property the acceptance test pins.
///   - **One node layout for both builders.** A child is described by `FBuildChild`: an internal node
///     index, or a leaf band (first slot in `PrimIndices` + primitive count). Both encodings fit the
///     64 B node (see `FSpatialBvhNode`), so the queries and the GLSL snippet are builder-agnostic.
///   - **Zero UB on the way in.** Every float -> unsigned conversion in the builders goes through one
///     guarded entry point (`ComputeSahBin`) that proves the value is in range first: an out-of-range
///     conversion is undefined behaviour and would let the compiler emit a different tree per
///     optimisation level, which is exactly what SA-01 was.
///
/// Leaf-only trees: a static build with `N <= KSpatialMaxLeafPrimitives` (or a dynamic build with one
/// primitive) has no internal node at all. That case is a first-class tree -- `Nodes` is empty,
/// `PrimIndices` holds every primitive and the queries brute-force the (at most four) primitives --
/// instead of inventing an empty leaf band, which the count-based child encoding could not distinguish
/// from an internal node index.
#pragma once

#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho::SpatialAccel::Detail
{

/// @brief The number of primitives a static leaf may still hold before the SAH stops splitting.
inline constexpr std::uint32_t KMaxLeafPrimitives = KSpatialMaxLeafPrimitives;

/// @brief The SAH bucket count per axis.
inline constexpr std::uint32_t KBinCount = KSpatialSahBinCount;

/// @brief `|direction|` at or below which a ray component is PARALLEL to that slab (`1e-12`).
///
/// This replaces the old `1e-8` snap of the DIRECTION itself. The snap treated a parallel ray as a
/// slightly tilted one, so a ray whose direction component was genuinely shorter than the epsilon (a
/// near-axis ray from a wide FOV, or a caller passing a scaled direction) silently changed direction. The
/// masked slab below handles the parallel case exactly instead of approximating it.
inline constexpr float KParallelDirectionEpsilon = 1.0e-12f;

/// @brief The centroid extent below which an axis is NOT binned (`1e-3`).
///
/// Binning needs `Scale = KBinCount / AxisExtent`; with `AxisExtent` near zero the scale explodes
/// (`1e-12` extent -> `1.6e13` scale) and `(Value - Origin) * Scale` can exceed the float range. Gating
/// the axis at `1e-3` removes that overflow at the source, and the deterministic MEDIAN split below is a
/// perfectly good tree for a set of coincident centroids.
inline constexpr float KMinSahBinExtent = 1.0e-3f;

/// @brief The recursion depth past which the SAH builder FORCES a median split (quality bound, `40`).
///
/// A pathological SAH tree (exponentially distributed centroids) can degenerate into a list, which would
/// recurse once per primitive. Below this depth the split is quality-driven; at it, the split is the
/// deterministic halving one.
inline constexpr std::uint32_t KMaxSahDepth = 40;

/// @brief The recursion depth past which the LBVH builder FORCES a median split (task SA-02, `48`).
///
/// The Karras split peels one primitive at a time when the Morton codes are degenerate (a thousand
/// coincident instances plus one outlier), which would recurse once per primitive and produce a
/// GPU-hostile list. At this depth the split becomes the deterministic halving one, which terminates the
/// degenerate recursion in `log2(N)` extra levels.
inline constexpr std::uint32_t KMaxLbvhDepth = 48;

/// @brief The HARD node-depth cap of both builders (`== KSpatialMaxGpuDepth`, the upload gate).
///
/// A node is never created at this depth: the range becomes a LEAF BAND instead. That makes
/// `FSpatialBvh::MaxDepth <= KSpatialMaxGpuDepth` a property of every tree these builders produce (so
/// the standard 64-slot GLSL stack can always hold it) instead of a hope, while `UploadBvhToGpu` still
/// validates it for a tree that came from somewhere else (a file, a hand-built test fixture).
inline constexpr std::uint32_t KMaxBvhDepth = KSpatialMaxGpuDepth;

/// @brief The inline segment of `FTraversalStack` (`== KSpatialTraversalStackCapacity`).
inline constexpr std::uint32_t KInlineStackCapacity = KSpatialTraversalStackCapacity;

/// @brief Work items between two wall-clock reads (`== KSpatialTimeSliceNodesPerClockCheck`, `250`).
inline constexpr std::uint32_t KTimeSliceNodesPerClockCheck = KSpatialTimeSliceNodesPerClockCheck;

/// @brief The element batch of one SERIAL time-sliced step (one clock check per batch).
inline constexpr std::uint32_t KSerialBatchElements = KSpatialTimeSliceNodesPerClockCheck;

/// @brief The element batch of one PARALLEL time-sliced step (a slice big enough to pay for the launch).
///
/// 2^18 = 262 144 elements is ~6 MB of bounds: on eight workers a batch costs tens of microseconds, so the
/// budget is still re-checked long before a frame could notice, while the task submission cost is amortised
/// over enough work to be free.
inline constexpr std::uint32_t KParallelBatchElements = 1u << 18;

static_assert(KInlineStackCapacity > KMaxBvhDepth,
	"the inline stack segment must hold one pending sibling per level of the deepest BUILT tree");

// ── The optional parallel executor (task SA-04) ──────────────────────────────────────────────

/// @brief One slice body: `Body(BodyUser, ChunkIndex)` for `ChunkIndex` in `[0, ChunkCount)`.
using FSpatialParallelChunkFn = void (*)(void* BodyUser, std::size_t ChunkIndex);

/// @brief Runs every chunk concurrently and returns only once EVERY chunk has finished.
///
/// Deliberately a raw function pointer pair and not `std::function`: this header is the PURE-CPU half of
/// the plugin and must not pull a Core/Task header (or an allocation) into the build path. The module
/// adapts the host `FTaskSystem` to it with a two-line lambda; a unit test adapts a serial loop, a
/// fixed-order loop or a deliberately REVERSED loop to it -- which is exactly how "the merge order does
/// not depend on the execution order" is testable.
using FSpatialParallelLaunchFn = void (*)(void* LaunchUser, std::size_t ChunkCount,
	FSpatialParallelChunkFn Body, void* BodyUser);

/// @brief The caller-supplied parallel launcher (`Launch == nullptr` means "run everything serially").
struct FSpatialParallelExecutor
{
	FSpatialParallelLaunchFn Launch = nullptr;
	void*                    User   = nullptr;

	[[nodiscard]] bool IsValid() const noexcept { return Launch != nullptr; }
};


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

/// @brief Writes one component of a vector by runtime index (`0 = X`).
inline void SetComponent(FVec3& Value, std::uint32_t Axis, float NewValue) noexcept
{
	switch (Axis)
	{
	case 0u: Value.X = NewValue; break;
	case 1u: Value.Y = NewValue; break;
	default: Value.Z = NewValue; break;
	}
}

// `EmptyAabb` / `IsEmptyAabb` / `Centroid` are declared in the PUBLIC header
// (`SpatialAccel/ISpatialAccel.h`), next to the `FSpatialAabb` value they operate on: they are the
// numerically safe core the builders are made of, and the W0-4 acceptance test asserts them directly, so
// keeping a private copy here is exactly how the two would drift apart. Unqualified calls below resolve to
// `Maho::EmptyAabb` / `Maho::IsEmptyAabb` / `Maho::Centroid` through the enclosing namespace.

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

// `Centroid` is public too (see the note above): the empty-box guard is asserted by the W0-4 test.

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

// ── The parallel-axis masked slab test (SA-R01 / SA-R02) ──────────────────────────────────────

/// @brief A ray pre-processed for slab tests: the reciprocal and the PARALLEL mask per axis.
///
/// One conversion per query instead of a per-box `1/dir`: the mask is what makes the slab test exact on
/// an axis the ray never crosses, and it removes the `0 * inf` NaN at the same time (a parallel axis
/// stores `0` in `InvDirection`, never `inf`).
struct FSpatialRayState
{
	FVec3               Origin{};
	FVec3               Direction{};
	FVec3               InvDirection{};
	std::array<bool, 3> Parallel{ false, false, false };
	float               TMin = 0.0f;
	float               TMax = 0.0f;
};

/// @brief Builds the slab-test state of a ray (the CPU twin of `SpatialBvhMakeRay` in the GLSL snippet).
[[nodiscard]] inline FSpatialRayState MakeRayState(const FSpatialRay& Ray) noexcept
{
	FSpatialRayState State;
	State.Origin    = Ray.Origin;
	State.Direction = Ray.Direction;
	State.TMin      = Ray.TMin;
	State.TMax      = Ray.TMax;
	for (std::uint32_t Axis = 0; Axis < 3u; ++Axis)
	{
		const float Direction = Component(Ray.Direction, Axis);
		// `!(fabs > eps)` is true for a tiny component AND for a NaN one: a NaN direction is treated as
		// parallel (a hard miss / containment test) instead of propagating a NaN comparison result.
		const bool bParallel = !(std::fabs(Direction) > KParallelDirectionEpsilon);
		State.Parallel[Axis] = bParallel;
		SetComponent(State.InvDirection, Axis, bParallel ? 0.0f : (1.0f / Direction));
	}
	return State;
}

/// @brief The exact segment / AABB entry distance, or `-1` when the segment misses the box.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBVectorized.h:44-78`
/// (`FAABBVectorized::RaycastFast`). The UE form is SIMD and reduces the three axes with two swizzles:
///   `Parallel = abs(Dir) <= SmallNumber`;  a parallel axis OUTSIDE its slab is an immediate miss;
///   `Time1 = NotAnd(Parallel, (Min - Start) * InvDir)`  -> 0 on a parallel axis;
///   `Time2 = Select(Parallel, Length, (Max - Start) * InvDir)` -> Length on a parallel axis;
///   `LatestStartTime = max3(min(Time1, Time2), 0)`, `EarliestEndTime = min3(max(Time1, Time2), Length)`,
///   hit iff `!any(LatestStartTime > EarliestEndTime)`.
/// The scalar loop below is the same arithmetic in the same order, with `TMin` folded into the start
/// (`max(..., TMin)` instead of `max(..., 0)`) and `TMax` into the length. Operation for operation
/// identical to `SpatialBvhRaySlab`, so the CPU and GPU answers cannot drift.
[[nodiscard]] inline float RayAabbEntry(const FSpatialRayState& Ray, const FSpatialAabb& Box) noexcept
{
	float LatestStart = Ray.TMin;
	float EarliestEnd = Ray.TMax;
	for (std::uint32_t Axis = 0; Axis < 3u; ++Axis)
	{
		const float Origin = Component(Ray.Origin, Axis);
		const float BoxMin = Component(Box.Min, Axis);
		const float BoxMax = Component(Box.Max, Axis);
		if (Ray.Parallel[Axis])
		{
			// Parallel AND outside the slab: this axis can never be entered, so the box is a hard miss.
			if (Origin < BoxMin || Origin > BoxMax)
			{
				return -1.0f;
			}
			continue; // parallel and inside: contributes [0, TMax] and cannot narrow the interval
		}
		const float Inv   = Component(Ray.InvDirection, Axis);
		const float Time1 = (BoxMin - Origin) * Inv;
		const float Time2 = (BoxMax - Origin) * Inv;
		LatestStart = (std::max)(LatestStart, (std::min)(Time1, Time2));
		EarliestEnd = (std::min)(EarliestEnd, (std::max)(Time1, Time2));
	}
	return (LatestStart <= EarliestEnd) ? LatestStart : -1.0f;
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

/// @brief Writes the running query statistics back to the caller (a `nullptr` is the "no stats" path).
inline void PublishStats(FSpatialQueryStats* OutStats, const FSpatialQueryStats& Stats) noexcept
{
	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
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
		Reset();
	}

	/// @brief Drops the tree AND the recorded depth, so the emitter can be reused for a second build.
	///
	/// The time-sliced state machine (task SA-04) owns one emitter for its whole lifetime, so `Begin`
	/// resets it instead of constructing a new one; without the depth reset a second build would inherit
	/// the first build's `MaxDepth` and could be refused by the GPU depth gate for no reason.
	void Reset() noexcept
	{
		Bvh.Clear();
		MaxDepth = 0;
	}

	/// @brief Reserves this node's PREORDER slot (`index 0 == root`), before its subtrees are built.
	///
	/// `Depth` is the node's own tree depth (the root reserves at `0`): it is folded into `MaxDepth`,
	/// which the upload gate and every consumer's stack sizing read.
	[[nodiscard]] std::uint32_t ReserveNode(std::uint32_t Depth) noexcept
	{
		const std::uint32_t Index = static_cast<std::uint32_t>(Bvh.Nodes.size());
		Bvh.Nodes.push_back(FSpatialBvhNode{});
		Bvh.ParentNode.push_back(KSpatialInvalidIndex);
		Bvh.LeafBounds.push_back(EmptyAabb());
		if (Depth > MaxDepth)
		{
			MaxDepth = Depth;
		}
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

	/// @brief Seals the tree: fixes the root's miss link, the root bounds and the recorded `MaxDepth`.
	void Finish() noexcept
	{
		for (FSpatialBvhNode& Node : Bvh.Nodes)
		{
			if (Node.MissLink >= Bvh.Nodes.size())
			{
				Node.MissLink = KSpatialInvalidIndex;
			}
		}
		if (!Bvh.Nodes.empty())
		{
			Bvh.RootBounds = Bvh.LeafBounds[0];
		}
		Bvh.MaxDepth = MaxDepth;
	}

	[[nodiscard]] FSpatialBvh& GetBvh() noexcept { return Bvh; }

private:
	FSpatialBvh&  Bvh;
	std::uint32_t MaxDepth = 0;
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
	OutBvh.MaxDepth   = 0;
}

// ── 16-bin SAH static build ───────────────────────────────────────────────────────────────────

/// @brief One bin of the SAH sweep.
struct FSahBin
{
	FSpatialAabb  Bounds = EmptyAabb();
	std::uint32_t Count  = 0;
};

// `ComputeSahBin` is declared in the PUBLIC header (`SpatialAccel/ISpatialAccel.h`): the binned sweep and
// the STABLE partition below call that one definition, and the W0-4 test asserts its clamping directly.

// ── The parallel slice helpers (task SA-04) ──────────────────────────────────────────────────
//
// Every helper below is a PURE function of its slice: it reads `Bounds` / `Order` and writes ONLY its own
// chunk slot of a caller-preallocated output array. Nothing is shared, nothing is atomic, and the caller
// merges the chunk slots in INDEX order afterwards -- which is why a parallel build is byte-for-byte
// identical to a serial one (a union of unions, a count sum and a stable scatter are all order-preserving
// when replayed in index order). That is the "thread-private buffer + deterministic total-order merge"
// rule of the task plan §0.5, applied to the one place in this plugin that has a `for` long enough to
// matter.

/// @brief One slice of "the union of the bounds (or of the centroids) of `[Begin, End)`".
struct FParallelBoundsJob
{
	const FSpatialAabb*  Bounds      = nullptr;
	const std::uint32_t* Order       = nullptr;
	FSpatialAabb*        ChunkBounds = nullptr; ///< one output entry per chunk
	std::uint32_t        Begin       = 0;
	std::uint32_t        End         = 0;
	std::uint32_t        ChunkSize   = 0;
	bool                 bCentroids  = false;
};

inline void RunParallelBoundsSlice(void* User, std::size_t ChunkIndex) noexcept
{
	const FParallelBoundsJob& Job = *static_cast<const FParallelBoundsJob*>(User);
	const std::uint32_t Begin = Job.Begin + static_cast<std::uint32_t>(ChunkIndex) * Job.ChunkSize;
	const std::uint32_t End   = (std::min)(Begin + Job.ChunkSize, Job.End);
	FSpatialAabb        Result = EmptyAabb();
	if (Job.bCentroids)
	{
		for (std::uint32_t Index = Begin; Index < End; ++Index)
		{
			const FVec3 Point = Centroid(Job.Bounds[Job.Order[Index]]);
			Result            = UnionAabb(Result, FSpatialAabb{ Point, Point });
		}
	}
	else
	{
		for (std::uint32_t Index = Begin; Index < End; ++Index)
		{
			Result = UnionAabb(Result, Job.Bounds[Job.Order[Index]]);
		}
	}
	Job.ChunkBounds[ChunkIndex] = Result;
}

/// @brief One slice of the 16-bin sweep of ONE SAH axis.
struct FParallelBinJob
{
	const FSpatialAabb*  Bounds    = nullptr;
	const std::uint32_t* Order     = nullptr;
	FSahBin*             ChunkBins = nullptr; ///< `KBinCount` entries per chunk
	std::uint32_t        Begin     = 0;
	std::uint32_t        End       = 0;
	std::uint32_t        ChunkSize = 0;
	std::uint32_t        Axis      = 0;
	float                Origin    = 0.0f;
	float                Scale     = 0.0f;
};

inline void RunParallelBinSlice(void* User, std::size_t ChunkIndex) noexcept
{
	const FParallelBinJob& Job  = *static_cast<const FParallelBinJob*>(User);
	FSahBin* const         Bins = Job.ChunkBins + ChunkIndex * KBinCount;
	const std::uint32_t    Begin = Job.Begin + static_cast<std::uint32_t>(ChunkIndex) * Job.ChunkSize;
	const std::uint32_t    End   = (std::min)(Begin + Job.ChunkSize, Job.End);
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const FSpatialAabb& Prim  = Job.Bounds[Job.Order[Index]];
		const float         Value = Component(Centroid(Prim), Job.Axis);
		const std::uint32_t Slot  = ComputeSahBin(Value, Job.Origin, Job.Scale, KBinCount);
		Bins[Slot].Bounds         = UnionAabb(Bins[Slot].Bounds, Prim);
		++Bins[Slot].Count;
	}
}

/// @brief One slice of the STABLE partition: how many of its elements go LEFT (`bin < SplitBin`).
struct FParallelPartitionCountJob
{
	const FSpatialAabb*  Bounds    = nullptr;
	const std::uint32_t* Order     = nullptr;
	std::uint32_t*       Counts    = nullptr; ///< one output entry per chunk
	std::uint32_t        Begin     = 0;
	std::uint32_t        End       = 0;
	std::uint32_t        ChunkSize = 0;
	std::uint32_t        Axis      = 0;
	std::uint32_t        SplitBin  = 0;
	float                Origin    = 0.0f;
	float                Scale     = 0.0f;
};

inline void RunParallelPartitionCountSlice(void* User, std::size_t ChunkIndex) noexcept
{
	const FParallelPartitionCountJob& Job = *static_cast<const FParallelPartitionCountJob*>(User);
	const std::uint32_t Begin = Job.Begin + static_cast<std::uint32_t>(ChunkIndex) * Job.ChunkSize;
	const std::uint32_t End   = (std::min)(Begin + Job.ChunkSize, Job.End);
	std::uint32_t       Count = 0;
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const std::uint32_t Prim  = Job.Order[Index];
		const float         Value = Component(Centroid(Job.Bounds[Prim]), Job.Axis);
		if (ComputeSahBin(Value, Job.Origin, Job.Scale, KBinCount) < Job.SplitBin)
		{
			++Count;
		}
	}
	Job.Counts[ChunkIndex] = Count;
}

/// @brief One slice of the stable scatter (the LEFT pass and the RIGHT pass share this job shape).
struct FParallelPartitionScatterJob
{
	const FSpatialAabb*  Bounds    = nullptr;
	const std::uint32_t* Order     = nullptr;
	const std::uint32_t* Starts    = nullptr; ///< per chunk: the output slot that chunk begins at
	std::uint32_t*       Out       = nullptr;
	std::uint32_t        Begin     = 0;
	std::uint32_t        End       = 0;
	std::uint32_t        ChunkSize = 0;
	std::uint32_t        Axis      = 0;
	std::uint32_t        SplitBin  = 0;
	float                Origin    = 0.0f;
	float                Scale     = 0.0f;
	bool                 bLeft     = true;
};

inline void RunParallelPartitionScatterSlice(void* User, std::size_t ChunkIndex) noexcept
{
	const FParallelPartitionScatterJob& Job = *static_cast<const FParallelPartitionScatterJob*>(User);
	const std::uint32_t Begin = Job.Begin + static_cast<std::uint32_t>(ChunkIndex) * Job.ChunkSize;
	const std::uint32_t End   = (std::min)(Begin + Job.ChunkSize, Job.End);
	std::uint32_t       Out   = Job.Starts[ChunkIndex];
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		const std::uint32_t Prim     = Job.Order[Index];
		const float         Value    = Component(Centroid(Job.Bounds[Prim]), Job.Axis);
		const bool          bLeftSide = ComputeSahBin(Value, Job.Origin, Job.Scale, KBinCount) < Job.SplitBin;
		if (bLeftSide == Job.bLeft)
		{
			Job.Out[Out++] = Prim;
		}
	}
}

/// @brief The centroid-bounds extent of a range (the SAH domain); `{0,0,0}` for an empty box.
[[nodiscard]] inline FVec3 CentroidExtent(const FSpatialAabb& CentroidBounds) noexcept
{
	if (IsEmptyAabb(CentroidBounds))
	{
		return FVec3{};
	}
	return FVec3{ CentroidBounds.Max.X - CentroidBounds.Min.X,
		CentroidBounds.Max.Y - CentroidBounds.Min.Y, CentroidBounds.Max.Z - CentroidBounds.Min.Z };
}

/// @brief One step of Welford's ONLINE mean / variance update, per axis.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3524-3532`
/// (`FindBestBounds`):
///   `CenterDelta = ElemCenter - AverageCenter;`
///   `AverageCenter += CenterDelta / NumElems;`
///   `ScaledCenterVariance += (ElemCenter - AverageCenter) * CenterDelta;`
/// and consumed at `:3690-3693` (`SplitNode`'s axis choice): the axis with the greatest
/// `ScaledCenterVariance` is the one the elements are actually spread along, and the scale factor (the
/// element count) is irrelevant because only the comparison matters.
///
/// Why Welford and not `E[x^2] - E[x]^2`: the naive second moment catastrophically cancels for a tight
/// cluster far from the origin (a 10 m scene at x = 50 km), which is exactly a large-world spatial tree.
/// Welford is one pass, numerically stable, and needs no second moment of the data.
[[nodiscard]] inline FVec3 AccumulateWelford(const FVec3& Center, std::uint32_t Count, FVec3& InOutAverage,
	FVec3& InOutScaledVariance) noexcept
{
	const float Inv = 1.0f / static_cast<float>((std::max)(Count, 1u));
	const FVec3 Delta{ Center.X - InOutAverage.X, Center.Y - InOutAverage.Y, Center.Z - InOutAverage.Z };
	InOutAverage = FVec3{ InOutAverage.X + Delta.X * Inv, InOutAverage.Y + Delta.Y * Inv,
		InOutAverage.Z + Delta.Z * Inv };
	InOutScaledVariance = FVec3{
		InOutScaledVariance.X + (Center.X - InOutAverage.X) * Delta.X,
		InOutScaledVariance.Y + (Center.Y - InOutAverage.Y) * Delta.Y,
		InOutScaledVariance.Z + (Center.Z - InOutAverage.Z) * Delta.Z };
	return InOutScaledVariance;
}

/// @brief The squared spread of one axis, i.e. the Welford tie-break key (`ScaledCenterVariance[axis]`).
[[nodiscard]] inline float VarianceAlongAxis(const FVec3& ScaledCenterVariance, std::uint32_t Axis) noexcept
{
	return Component(ScaledCenterVariance, Axis);
}

/// @brief Folds ONE axis' 16 bins into the running best split (the scan of the pre-Wave-2 builder).
///
/// The scan order (axis 0..2, then bin 1..15 with a STRICT `Cost < BestCost`) is the primary tie-break, so
/// two equal-cost splits always resolve to the same one and the tree never depends on anything but the
/// input bounds. An EXACT cost tie is then broken by the Welford center variance of the axis (the axis the
/// elements are really spread along wins), which is a strictly better tree at no measurable cost; when the
/// variance ties too, the scan order decides. `InOutBestCost` starts at `+inf` and stays there when no axis
/// can be binned, which is how the caller knows to take the deterministic median split.
inline void EvaluateSahAxisBins(const std::array<FSahBin, KBinCount>& Bins, std::uint32_t Axis,
	float AxisVariance, float& InOutBestCost, float& InOutBestVariance, std::uint32_t& InOutBestAxis,
	std::uint32_t& InOutBestBin) noexcept
{
	// Prefix / suffix sweeps: 15 candidate splits, each costing ONE area + ONE count per side.
	float         LeftArea[KBinCount]{};
	std::uint32_t LeftCount[KBinCount]{};
	FSpatialAabb  Running      = EmptyAabb();
	std::uint32_t RunningCount = 0;
	for (std::uint32_t Bin = 0; Bin < KBinCount; ++Bin)
	{
		Running        = UnionAabb(Running, Bins[Bin].Bounds);
		RunningCount   += Bins[Bin].Count;
		LeftArea[Bin]  = SurfaceArea(Running);
		LeftCount[Bin] = RunningCount;
	}

	float         RightArea[KBinCount]{};
	std::uint32_t RightCount[KBinCount]{};
	Running      = EmptyAabb();
	RunningCount = 0;
	for (std::uint32_t Bin = KBinCount; Bin-- > 0u;)
	{
		Running         = UnionAabb(Running, Bins[Bin].Bounds);
		RunningCount    += Bins[Bin].Count;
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
		if (Cost < InOutBestCost || (Cost == InOutBestCost && AxisVariance > InOutBestVariance))
		{
			InOutBestCost     = Cost;
			InOutBestVariance = AxisVariance;
			InOutBestAxis     = Axis;
			InOutBestBin      = Bin;
		}
	}
}

// ── The time-sliced SAH build state machine (task SA-04) ─────────────────────────────────────

/// @brief One unit of the explicit build work stack.
///
/// The equivalent of UE 5.6's `FWorkSnapshot` (`AABBTree.h:3406-3431`): everything a suspended slice needs
/// in order to resume at the exact element it stopped on. The pre-Wave-2 recursion became this frame
/// vector, and `Progress` can return anywhere -- after one element, one axis, one partition pass -- and
/// continue on the next call with no rework and no different result.
struct FSahBuildFrame
{
	std::uint32_t Begin = 0;
	std::uint32_t End   = 0;
	std::uint32_t Depth = 0;

	/// @brief The preorder slot reserved for this frame (`KSpatialInvalidIndex` until `EmitNode`).
	std::uint32_t NodeIndex = KSpatialInvalidIndex;

	/// @brief The frame that consumes this frame's result (`KSpatialInvalidIndex` for the root).
	std::uint32_t ParentFrame = KSpatialInvalidIndex;

	/// @brief `0` when this frame is the parent's LEFT child, `1` for the right one.
	std::uint32_t ParentSide = 0;

	/// @brief Which stage of the machine the frame is sitting in (this IS the resume point).
	ESpatialBuildPhaseType Phase = ESpatialBuildPhaseType::RangeBounds;

	/// @brief Element cursor inside the current stage.
	std::uint32_t Cursor = 0;

	/// @brief The SAH axis being swept (`AxisBins`).
	std::uint32_t Axis = 0;

	/// @brief The stable-partition pass: `0` = left sweep, `1` = right sweep.
	std::uint32_t PartitionPass = 0;

	/// @brief How many primitives the left side took (captured at the end of the LEFT sweep).
	std::uint32_t LeftCount = 0;

	/// @brief The write cursor into the scratch permutation (survives across both sweeps).
	std::uint32_t LeftTotal = 0;

	/// @brief The chosen split index (`Begin <= SplitIndex <= End`).
	std::uint32_t SplitIndex = 0;

	/// @brief The best SAH cost found so far (`+inf` == "no axis could be binned" -> median split).
	float BestCost = std::numeric_limits<float>::infinity();

	/// @brief The Welford center variance of the axis `BestAxis` (the SA-04 tie-break key).
	float BestVariance = -1.0f;

	std::uint32_t BestAxis = 0;
	std::uint32_t BestBin  = 0;

	/// @brief `KBinCount / AxisExtent` and `CentroidBounds.Min[axis]` of the chosen axis (partition).
	float PartitionOrigin = 0.0f;
	float PartitionScale  = 1.0f;

	/// @brief The running Welford state of the range's centroids (average + variance * count).
	FVec3         AverageCenter{};
	FVec3         ScaledCenterVariance{};
	std::uint32_t CenterCount = 0;

	FSpatialAabb                    Bounds         = EmptyAabb();
	FSpatialAabb                    CentroidBounds = EmptyAabb();
	std::array<FSahBin, KBinCount>  Bins{};

	FBuildChild Left{};
	FBuildChild Right{};
	FBuildChild Result{};
};

/// @brief The resumable 16-bin SAH build (the ONE implementation; the sync builder drives it to the end).
///
/// Why a class and not free functions: the state (work stack, permutation, scratch, partial node array)
/// has to survive between calls. Why the SAME code serves the synchronous `BuildStaticBvh`: two builders
/// that "should" agree are two builders that eventually will not -- this way `BuildStaticBvh` IS the
/// time-sliced builder with an unlimited budget, so "async == sync, byte for byte" is true by
/// construction and the test that asserts it can only fail if the state machine itself is broken.
class FStaticBvhBuild
{
public:
	FStaticBvhBuild() noexcept
		: Emitter(Tree)
	{
	}

	~FStaticBvhBuild()                             = default;
	FStaticBvhBuild(const FStaticBvhBuild&)        = delete;
	FStaticBvhBuild& operator=(const FStaticBvhBuild&) = delete;
	FStaticBvhBuild(FStaticBvhBuild&&)             = delete;
	FStaticBvhBuild& operator=(FStaticBvhBuild&&)  = delete;

	/// @brief Copies the bounds and pushes the root work item (`false` for an empty / invalid input).
	[[nodiscard]] bool Begin(std::span<const FSpatialAabb> Bounds);

	/// @brief Runs at most `BudgetMs` ( `<= 0` == unlimited) and reports where it stopped.
	[[nodiscard]] bool Progress(double BudgetMs, FSpatialBuildProgress& OutProgress);

	/// @brief Moves the finished tree out (`false` while the build is still incomplete).
	[[nodiscard]] bool Finalize(FSpatialBvh& OutBvh);

	/// @brief Drops everything this build owns (the handle can then be reused or destroyed).
	void Abort() noexcept;

	/// @brief Attaches the optional parallel launcher (see `FSpatialParallelExecutor`).
	void SetExecutor(const FSpatialParallelExecutor& InExecutor) noexcept { Executor = InExecutor; }

	[[nodiscard]] bool IsComplete() const noexcept { return bComplete; }
	[[nodiscard]] bool IsFinalized() const noexcept { return bFinalized; }
	[[nodiscard]] std::uint32_t GetPrimCount() const noexcept
	{
		return static_cast<std::uint32_t>(Prims.size());
	}
	[[nodiscard]] std::uint32_t GetEmittedNodes() const noexcept
	{
		return static_cast<std::uint32_t>(Tree.Nodes.size());
	}
	[[nodiscard]] std::uint32_t GetPendingItems() const noexcept
	{
		return static_cast<std::uint32_t>(Frames.size());
	}
	[[nodiscard]] ESpatialBuildPhaseType GetPhase() const noexcept
	{
		if (bFinalized)
		{
			return ESpatialBuildPhaseType::Idle;
		}
		return Frames.empty() ? ESpatialBuildPhaseType::Complete : Frames.back().Phase;
	}

private:
	/// @brief How many elements the next slice of a range scan may cover (parallel vs serial budget).
	[[nodiscard]] std::uint32_t ChooseBatch(std::uint32_t Cursor, std::uint32_t End) const noexcept;

	void PushFrame(std::uint32_t Begin, std::uint32_t End, std::uint32_t Depth,
		std::uint32_t ParentFrame, std::uint32_t ParentSide);

	/// @brief Pops the top frame and hands its result to its parent (or stores it as the root result).
	void DeliverTopFrame();

	/// @brief Turns the top frame into a leaf band and delivers it.
	void EmitLeaf(const FSahBuildFrame& Frame);

	void AccumulateRangeBounds(FSahBuildFrame& Frame, std::uint32_t Last);
	void AccumulateCentroidBounds(FSahBuildFrame& Frame, std::uint32_t Last);
	void AccumulateAxisBins(FSahBuildFrame& Frame, std::uint32_t Last);

	/// @brief Picks the next binnable axis, or moves the frame to `ChooseSplit` when none is left.
	void SelectNextAxis(FSahBuildFrame& Frame);

	/// @brief Runs the whole stable partition of a big range through the parallel executor (one shot).
	void RunPartitionParallel(FSahBuildFrame& Frame);

	/// @brief Turns a finished partition into `SplitIndex` (with the always-progress hard guard).
	void FinishPartition(FSahBuildFrame& Frame) noexcept;

	/// @brief The chunk count / chunk size of one parallel slice of `Count` elements.
	[[nodiscard]] static std::uint32_t GetParallelChunkCount(std::uint32_t Count) noexcept;
	[[nodiscard]] static std::uint32_t GetParallelChunkSize(std::uint32_t Count,
		std::uint32_t ChunkCount) noexcept;

	FSpatialBvh                 Tree;
	FBvhEmitter                 Emitter;
	std::vector<FSpatialAabb>   Prims;
	std::vector<std::uint32_t>  Order;
	std::vector<std::uint32_t>  Scratch;
	std::vector<FSahBuildFrame> Frames;
	FSpatialParallelExecutor    Executor;

	// Thread-private slice outputs, allocated once per call site (never shared between workers).
	std::vector<FSpatialAabb> ChunkBounds;
	std::vector<FSahBin>      ChunkBins;
	std::vector<std::uint32_t> ChunkCounts;
	std::vector<std::uint32_t> ChunkStarts;

	FBuildChild             RootResult{};
	bool                    bComplete  = false;
	bool                    bFinalized = false;
};

// ── FStaticBvhBuild: the small helpers ───────────────────────────────────────────────────────

inline std::uint32_t FStaticBvhBuild::GetParallelChunkCount(std::uint32_t Count) noexcept
{
	// 16 K elements per chunk, at most 32 chunks: the launch cost of a task system is microseconds, so a
	// chunk much smaller than this would spend more time being scheduled than being executed.
	constexpr std::uint32_t KChunkTarget = 16384u;
	constexpr std::uint32_t KMaxChunks   = 32u;
	const std::uint32_t     Chunks       = (Count + KChunkTarget - 1u) / KChunkTarget;
	return (Chunks == 0u) ? 1u : (std::min)(Chunks, KMaxChunks);
}

inline std::uint32_t FStaticBvhBuild::GetParallelChunkSize(std::uint32_t Count,
	std::uint32_t ChunkCount) noexcept
{
	return (Count + ChunkCount - 1u) / ChunkCount;
}

inline std::uint32_t FStaticBvhBuild::ChooseBatch(std::uint32_t Cursor, std::uint32_t End) const noexcept
{
	const std::uint32_t Remaining = End - Cursor;
	if (Executor.IsValid() && Remaining >= KSpatialParallelMinElements)
	{
		return (std::min)(Remaining, KParallelBatchElements);
	}
	return (std::min)(Remaining, KSerialBatchElements);
}

inline void FStaticBvhBuild::PushFrame(std::uint32_t Begin, std::uint32_t End, std::uint32_t Depth,
	std::uint32_t ParentFrame, std::uint32_t ParentSide)
{
	FSahBuildFrame Frame;
	Frame.Begin       = Begin;
	Frame.End         = End;
	Frame.Depth       = Depth;
	Frame.ParentFrame = ParentFrame;
	Frame.ParentSide  = ParentSide;
	Frame.Cursor      = Begin;
	Frame.Phase       = ESpatialBuildPhaseType::RangeBounds;
	Frames.push_back(Frame);
}

inline bool FStaticBvhBuild::Begin(std::span<const FSpatialAabb> Bounds)
{
	Abort();
	if (Bounds.empty() || Bounds.size() >= static_cast<std::size_t>(KSpatialInvalidIndex))
	{
		return false;
	}
	for (const FSpatialAabb& Box : Bounds)
	{
		// The same input gate the builders always had: a NaN / inf / inverted box would poison the whole
		// tree (every bin index, every centroid, every cost) and answer "miss" for everything.
		if (!IsFiniteAabb(Box) || IsEmptyAabb(Box))
		{
			return false;
		}
	}

	Prims.assign(Bounds.begin(), Bounds.end());
	Order.resize(Prims.size());
	for (std::size_t Index = 0; Index < Prims.size(); ++Index)
	{
		Order[Index] = static_cast<std::uint32_t>(Index);
	}
	// At most `KMaxBvhDepth + 1` frames are ever live (one per level), so the vector never reallocates
	// during a build and every frame index stays valid for the whole run.
	Frames.reserve(static_cast<std::size_t>(KMaxBvhDepth) + 2u);
	PushFrame(0u, static_cast<std::uint32_t>(Prims.size()), 0u, KSpatialInvalidIndex, 0u);
	bComplete  = false;
	bFinalized = false;
	return true;
}

inline void FStaticBvhBuild::Abort() noexcept
{
	Frames.clear();
	Order.clear();
	Prims.clear();
	Scratch.clear();
	ChunkBounds.clear();
	ChunkBins.clear();
	ChunkCounts.clear();
	ChunkStarts.clear();
	RootResult = FBuildChild{};
	Emitter.Reset();
	bComplete  = false;
	bFinalized = false;
}

inline void FStaticBvhBuild::DeliverTopFrame()
{
	const std::uint32_t TopIndex = static_cast<std::uint32_t>(Frames.size()) - 1u;
	const FSahBuildFrame Done    = Frames[TopIndex]; // copy: the pop below destroys the slot
	Frames.pop_back();
	if (Done.ParentFrame != KSpatialInvalidIndex && Done.ParentFrame < Frames.size())
	{
		FSahBuildFrame& Parent = Frames[Done.ParentFrame];
		if (Done.ParentSide == 0u)
		{
			Parent.Left = Done.Result;
		}
		else
		{
			Parent.Right = Done.Result;
		}
		return;
	}
	RootResult = Done.Result;
}

inline void FStaticBvhBuild::EmitLeaf(const FSahBuildFrame& Frame)
{
	const std::uint32_t Count = Frame.End - Frame.Begin;
	const FBuildChild   Leaf  = Emitter.MakeLeaf(Frame.Bounds,
        std::span<const std::uint32_t>(Order.data() + Frame.Begin, Count));
	const std::uint32_t TopIndex = static_cast<std::uint32_t>(Frames.size()) - 1u;
	Frames[TopIndex].Result      = Leaf;
	DeliverTopFrame();
}

inline void FStaticBvhBuild::AccumulateRangeBounds(FSahBuildFrame& Frame, std::uint32_t Last)
{
	const std::uint32_t Count = Last - Frame.Cursor;
	if (Executor.IsValid() && Count >= KSpatialParallelMinElements)
	{
		const std::uint32_t Chunks    = GetParallelChunkCount(Count);
		const std::uint32_t ChunkSize = GetParallelChunkSize(Count, Chunks);
		const std::uint32_t Actual    = (Count + ChunkSize - 1u) / ChunkSize;
		ChunkBounds.resize(Actual);

		FParallelBoundsJob Job;
		Job.Bounds      = Prims.data();
		Job.Order       = Order.data();
		Job.ChunkBounds = ChunkBounds.data();
		Job.Begin       = Frame.Cursor;
		Job.End         = Last;
		Job.ChunkSize   = ChunkSize;
		Job.bCentroids  = false;
		Executor.Launch(Executor.User, Actual, &RunParallelBoundsSlice, &Job);

		// Deterministic total-order merge: chunk 0..N-1 (a union of unions is the same union).
		for (std::uint32_t Chunk = 0; Chunk < Actual; ++Chunk)
		{
			Frame.Bounds = UnionAabb(Frame.Bounds, ChunkBounds[Chunk]);
		}
		Frame.Cursor = Last;
		return;
	}
	for (std::uint32_t Index = Frame.Cursor; Index < Last; ++Index)
	{
		Frame.Bounds = UnionAabb(Frame.Bounds, Prims[Order[Index]]);
	}
	Frame.Cursor = Last;
}

inline void FStaticBvhBuild::AccumulateCentroidBounds(FSahBuildFrame& Frame, std::uint32_t Last)
{
	const std::uint32_t Count   = Last - Frame.Cursor;
	const bool          bParallel = Executor.IsValid() && Count >= KSpatialParallelMinElements;
	if (bParallel)
	{
		const std::uint32_t Chunks    = GetParallelChunkCount(Count);
		const std::uint32_t ChunkSize = GetParallelChunkSize(Count, Chunks);
		const std::uint32_t Actual    = (Count + ChunkSize - 1u) / ChunkSize;
		ChunkBounds.resize(Actual);

		FParallelBoundsJob Job;
		Job.Bounds      = Prims.data();
		Job.Order       = Order.data();
		Job.ChunkBounds = ChunkBounds.data();
		Job.Begin       = Frame.Cursor;
		Job.End         = Last;
		Job.ChunkSize   = ChunkSize;
		Job.bCentroids  = true;
		Executor.Launch(Executor.User, Actual, &RunParallelBoundsSlice, &Job);

		for (std::uint32_t Chunk = 0; Chunk < Actual; ++Chunk)
		{
			Frame.CentroidBounds = UnionAabb(Frame.CentroidBounds, ChunkBounds[Chunk]);
		}
	}

	// The Welford update is a RUNNING average, so it is always fed in ELEMENT ORDER on one thread -- even
	// when the union above was computed in parallel. That is deliberate: the variance only ever breaks an
	// exact cost tie, and a tie-break that depended on the thread count would make a parallel build differ
	// from a serial one by one bit, which is exactly what the determinism red line forbids.
	for (std::uint32_t Index = Frame.Cursor; Index < Last; ++Index)
	{
		const FVec3 Point = Centroid(Prims[Order[Index]]);
		++Frame.CenterCount;
		(void)AccumulateWelford(Point, Frame.CenterCount, Frame.AverageCenter,
			Frame.ScaledCenterVariance);
		if (!bParallel)
		{
			Frame.CentroidBounds = UnionAabb(Frame.CentroidBounds, FSpatialAabb{ Point, Point });
		}
	}
	Frame.Cursor = Last;
}

inline void FStaticBvhBuild::AccumulateAxisBins(FSahBuildFrame& Frame, std::uint32_t Last)
{
	const std::uint32_t Count = Last - Frame.Cursor;
	if (Executor.IsValid() && Count >= KSpatialParallelMinElements)
	{
		const FVec3         Extent     = CentroidExtent(Frame.CentroidBounds);
		const float         AxisExtent = Component(Extent, Frame.Axis);
		const float         Scale      = static_cast<float>(KBinCount) / AxisExtent;
		const float         Origin     = Component(Frame.CentroidBounds.Min, Frame.Axis);
		const std::uint32_t Chunks     = GetParallelChunkCount(Count);
		const std::uint32_t ChunkSize  = GetParallelChunkSize(Count, Chunks);
		const std::uint32_t Actual     = (Count + ChunkSize - 1u) / ChunkSize;
		ChunkBins.assign(static_cast<std::size_t>(Actual) * KBinCount, FSahBin{});

		FParallelBinJob Job;
		Job.Bounds    = Prims.data();
		Job.Order     = Order.data();
		Job.ChunkBins = ChunkBins.data();
		Job.Begin     = Frame.Cursor;
		Job.End       = Last;
		Job.ChunkSize = ChunkSize;
		Job.Axis      = Frame.Axis;
		Job.Origin    = Origin;
		Job.Scale     = Scale;
		Executor.Launch(Executor.User, Actual, &RunParallelBinSlice, &Job);

		for (std::uint32_t Chunk = 0; Chunk < Actual; ++Chunk)
		{
			const FSahBin* const Slice = ChunkBins.data() + static_cast<std::size_t>(Chunk) * KBinCount;
			for (std::uint32_t Bin = 0; Bin < KBinCount; ++Bin)
			{
				Frame.Bins[Bin].Bounds = UnionAabb(Frame.Bins[Bin].Bounds, Slice[Bin].Bounds);
				Frame.Bins[Bin].Count += Slice[Bin].Count;
			}
		}
		Frame.Cursor = Last;
		return;
	}
	const FVec3         Extent     = CentroidExtent(Frame.CentroidBounds);
	const float         AxisExtent = Component(Extent, Frame.Axis);
	if (!(AxisExtent > KMinSahBinExtent))
	{
		Frame.Cursor = Last; // the caller's `SelectNextAxis` never enters a degenerate axis
		return;
	}
	const float Scale  = static_cast<float>(KBinCount) / AxisExtent;
	const float Origin = Component(Frame.CentroidBounds.Min, Frame.Axis);
	for (std::uint32_t Index = Frame.Cursor; Index < Last; ++Index)
	{
		const FSpatialAabb& Prim  = Prims[Order[Index]];
		const float         Value = Component(Centroid(Prim), Frame.Axis);
		const std::uint32_t Slot  = ComputeSahBin(Value, Origin, Scale, KBinCount);
		Frame.Bins[Slot].Bounds   = UnionAabb(Frame.Bins[Slot].Bounds, Prim);
		++Frame.Bins[Slot].Count;
	}
	Frame.Cursor = Last;
}

inline void FStaticBvhBuild::SelectNextAxis(FSahBuildFrame& Frame)
{
	const FVec3 Extent = CentroidExtent(Frame.CentroidBounds);
	while (Frame.Axis < 3u)
	{
		if (Component(Extent, Frame.Axis) > KMinSahBinExtent)
		{
			Frame.Bins   = std::array<FSahBin, KBinCount>{};
			Frame.Cursor = Frame.Begin;
			Frame.Phase  = ESpatialBuildPhaseType::AxisBins;
			return;
		}
		++Frame.Axis; // degenerate axis: binning it would need an overflow-scale, so it is not binned
	}
	Frame.Phase = ESpatialBuildPhaseType::ChooseSplit;
}

inline void FStaticBvhBuild::FinishPartition(FSahBuildFrame& Frame) noexcept
{
	const std::uint32_t Count = Frame.End - Frame.Begin;
	if (Frame.LeftCount == 0u || Frame.LeftCount >= Count)
	{
		// Cannot happen by construction (the SAH sweep only offers splits with both sides non-empty); kept
		// as the HARD "always progress" guard. The order is untouched in this case (all primitives went to
		// one side, i.e. the scratch copy is the identity), so the median split below is still exact.
		Frame.SplitIndex = Frame.Begin + Count / 2u;
	}
	else
	{
		Frame.SplitIndex = Frame.Begin + Frame.LeftCount;
	}
	Frame.Phase = ESpatialBuildPhaseType::EmitNode;
}

inline void FStaticBvhBuild::RunPartitionParallel(FSahBuildFrame& Frame)
{
	const std::uint32_t Count     = Frame.End - Frame.Begin;
	const std::uint32_t Chunks    = GetParallelChunkCount(Count);
	const std::uint32_t ChunkSize = GetParallelChunkSize(Count, Chunks);
	const std::uint32_t Actual    = (Count + ChunkSize - 1u) / ChunkSize;

	ChunkCounts.assign(Actual, 0u);
	ChunkStarts.resize(Actual);
	Scratch.resize(Count);

	// Pass 1: per-chunk left counts (thread-private writes).
	FParallelPartitionCountJob CountJob;
	CountJob.Bounds    = Prims.data();
	CountJob.Order     = Order.data();
	CountJob.Counts    = ChunkCounts.data();
	CountJob.Begin     = Frame.Begin;
	CountJob.End       = Frame.End;
	CountJob.ChunkSize = ChunkSize;
	CountJob.Axis      = Frame.BestAxis;
	CountJob.SplitBin  = Frame.BestBin;
	CountJob.Origin    = Frame.PartitionOrigin;
	CountJob.Scale     = Frame.PartitionScale;
	Executor.Launch(Executor.User, Actual, &RunParallelPartitionCountSlice, &CountJob);

	// Pass 2: the LEFT scatter, at the prefix-sum offsets (this reproduces the serial stable order).
	std::uint32_t LeftTotal = 0;
	for (std::uint32_t Chunk = 0; Chunk < Actual; ++Chunk)
	{
		ChunkStarts[Chunk] = LeftTotal;
		LeftTotal += ChunkCounts[Chunk];
	}
	FParallelPartitionScatterJob LeftJob;
	LeftJob.Bounds    = Prims.data();
	LeftJob.Order     = Order.data();
	LeftJob.Starts    = ChunkStarts.data();
	LeftJob.Out       = Scratch.data();
	LeftJob.Begin     = Frame.Begin;
	LeftJob.End       = Frame.End;
	LeftJob.ChunkSize = ChunkSize;
	LeftJob.Axis      = Frame.BestAxis;
	LeftJob.SplitBin  = Frame.BestBin;
	LeftJob.Origin    = Frame.PartitionOrigin;
	LeftJob.Scale     = Frame.PartitionScale;
	LeftJob.bLeft     = true;
	Executor.Launch(Executor.User, Actual, &RunParallelPartitionScatterSlice, &LeftJob);

	// Pass 3: the RIGHT scatter, starting after the whole left side.
	{
		std::uint32_t Running = LeftTotal;
		for (std::uint32_t Chunk = 0; Chunk < Actual; ++Chunk)
		{
			const std::uint32_t Begin = Frame.Begin + Chunk * ChunkSize;
			const std::uint32_t End   = (std::min)(Begin + ChunkSize, Frame.End);
			ChunkStarts[Chunk]        = Running;
			Running += (End - Begin) - ChunkCounts[Chunk];
		}
	}
	FParallelPartitionScatterJob RightJob = LeftJob;
	RightJob.Starts                       = ChunkStarts.data();
	RightJob.bLeft                        = false;
	Executor.Launch(Executor.User, Actual, &RunParallelPartitionScatterSlice, &RightJob);

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Order[Frame.Begin + Index] = Scratch[Index];
	}
	Frame.LeftTotal = LeftTotal;
	Frame.LeftCount = LeftTotal;
	FinishPartition(Frame);
}

inline bool FStaticBvhBuild::Progress(double BudgetMs, FSpatialBuildProgress& OutProgress)
{
	OutProgress                 = FSpatialBuildProgress{};
	OutProgress.TotalPrimitives = static_cast<std::uint32_t>(Prims.size());
	OutProgress.EmittedNodes    = GetEmittedNodes();

	if (bFinalized || Prims.empty())
	{
		// `Abort`ed, never begun, or already finalized: there is nothing to advance.
		OutProgress.Phase = ESpatialBuildPhaseType::Idle;
		return false;
	}
	if (bComplete || Frames.empty())
	{
		bComplete             = true;
		OutProgress.Phase     = ESpatialBuildPhaseType::Complete;
		OutProgress.bComplete = true;
		return true;
	}

	const bool bUnlimited = !(BudgetMs > 0.0);
	const auto StartTime  = std::chrono::steady_clock::now();
	std::uint32_t SinceCheck = 0;
	std::uint32_t TotalWork  = 0;

	while (!Frames.empty())
	{
		if (SinceCheck >= KTimeSliceNodesPerClockCheck)
		{
			SinceCheck = 0;
			if (!bUnlimited)
			{
				const double ElapsedMs = std::chrono::duration<double, std::milli>(
					std::chrono::steady_clock::now() - StartTime)
											 .count();
				if (ElapsedMs > BudgetMs)
				{
					// Out of budget: publish the exact resume point and come back next frame.
					OutProgress.Phase            = GetPhase();
					OutProgress.ProcessedThisCall = TotalWork;
					OutProgress.ElapsedMs        = ElapsedMs;
					OutProgress.EmittedNodes     = GetEmittedNodes();
					OutProgress.PendingItems     = GetPendingItems();
					return true;
				}
			}
		}

		const std::uint32_t TopIndex = static_cast<std::uint32_t>(Frames.size()) - 1u;
		FSahBuildFrame&     Frame    = Frames[TopIndex];
		switch (Frame.Phase)
		{
		case ESpatialBuildPhaseType::RangeBounds:
		{
			const std::uint32_t Old  = Frame.Cursor;
			const std::uint32_t Last = (std::min)(Old + ChooseBatch(Old, Frame.End), Frame.End);
			AccumulateRangeBounds(Frame, Last);
			SinceCheck += Last - Old;
			TotalWork  += Last - Old;
			if (Frame.Cursor < Frame.End)
			{
				break;
			}
			// The HARD depth cap (task SA-02): no node is created at `KMaxBvhDepth`, so `MaxDepth` can
			// never exceed what the standard GPU traversal stack holds. The range becomes one leaf band.
			if (Frame.End - Frame.Begin <= KMaxLeafPrimitives || Frame.Depth >= KMaxBvhDepth)
			{
				EmitLeaf(Frame);
				break; // `EmitLeaf` popped the frame: no reference may be touched after this point
			}
			Frame.Phase          = ESpatialBuildPhaseType::CentroidBounds;
			Frame.Cursor         = Frame.Begin;
			Frame.CentroidBounds = EmptyAabb();
			Frame.AverageCenter       = FVec3{};
			Frame.ScaledCenterVariance = FVec3{};
			Frame.CenterCount         = 0u;
			break;
		}
		case ESpatialBuildPhaseType::CentroidBounds:
		{
			const std::uint32_t Old  = Frame.Cursor;
			const std::uint32_t Last = (std::min)(Old + ChooseBatch(Old, Frame.End), Frame.End);
			AccumulateCentroidBounds(Frame, Last);
			SinceCheck += Last - Old;
			TotalWork  += Last - Old;
			if (Frame.Cursor < Frame.End)
			{
				break;
			}
			Frame.Axis = 0;
			// The scan order (axis 0..2, then bin 1..15 with a strict `<`) is the tie-break. A depth-capped
			// node skips the whole search and takes the deterministic halving split.
			if (Frame.Depth >= KMaxSahDepth)
			{
				Frame.Phase = ESpatialBuildPhaseType::ChooseSplit;
				break;
			}
			SelectNextAxis(Frame);
			break;
		}
		case ESpatialBuildPhaseType::AxisBins:
		{
			const std::uint32_t Old  = Frame.Cursor;
			const std::uint32_t Last = (std::min)(Old + ChooseBatch(Old, Frame.End), Frame.End);
			AccumulateAxisBins(Frame, Last);
			SinceCheck += Last - Old;
			TotalWork  += Last - Old;
			if (Frame.Cursor < Frame.End)
			{
				break;
			}
			EvaluateSahAxisBins(Frame.Bins, Frame.Axis,
				VarianceAlongAxis(Frame.ScaledCenterVariance, Frame.Axis), Frame.BestCost,
				Frame.BestVariance, Frame.BestAxis, Frame.BestBin);
			++Frame.Axis;
			SelectNextAxis(Frame);
			break;
		}
		case ESpatialBuildPhaseType::ChooseSplit:
		{
			const std::uint32_t Count = Frame.End - Frame.Begin;
			++SinceCheck;
			++TotalWork;
			const FVec3 Extent     = CentroidExtent(Frame.CentroidBounds);
			const float AxisExtent = Component(Extent, Frame.BestAxis);
			if (!(Frame.BestCost < std::numeric_limits<float>::infinity())
				|| !(AxisExtent > KMinSahBinExtent))
			{
				// Every centroid coincides (a stack of identical boxes), the axis extent is below the binning
				// gate, or the depth bound was reached: a deterministic halving split is the only split that
				// terminates. It is still a valid tree, just not an SAH-optimal one.
				Frame.SplitIndex = Frame.Begin + Count / 2u;
				Frame.Phase      = ESpatialBuildPhaseType::EmitNode;
				break;
			}
			Frame.PartitionOrigin = Component(Frame.CentroidBounds.Min, Frame.BestAxis);
			Frame.PartitionScale  = static_cast<float>(KBinCount) / AxisExtent;
			Frame.LeftCount       = 0;
			Frame.LeftTotal       = 0;
			Frame.PartitionPass   = 0;
			Frame.Cursor          = Frame.Begin;
			Scratch.resize(Count);
			Frame.Phase = ESpatialBuildPhaseType::Partition;
			break;
		}
		case ESpatialBuildPhaseType::Partition:
		{
			if (Executor.IsValid() && (Frame.End - Frame.Begin) >= KSpatialParallelMinElements)
			{
				const std::uint32_t Count = Frame.End - Frame.Begin;
				RunPartitionParallel(Frame);
				SinceCheck += Count;
				TotalWork  += Count;
				break; // `RunPartitionParallel` left the frame in `EmitNode`
			}
			const std::uint32_t Old  = Frame.Cursor;
			const std::uint32_t Last = (std::min)(Old + KSerialBatchElements, Frame.End);
			for (std::uint32_t Index = Old; Index < Last; ++Index)
			{
				const std::uint32_t Prim  = Order[Index];
				const float         Value = Component(Centroid(Prims[Prim]), Frame.BestAxis);
				const bool          bLeft = ComputeSahBin(Value, Frame.PartitionOrigin, Frame.PartitionScale,
											 KBinCount)
					< Frame.BestBin;
				if (bLeft == (Frame.PartitionPass == 0u))
				{
					Scratch[Frame.LeftTotal++] = Prim;
				}
			}
			Frame.Cursor = Last;
			SinceCheck += Last - Old;
			TotalWork  += Last - Old;
			if (Frame.Cursor < Frame.End)
			{
				break;
			}
			if (Frame.PartitionPass == 0u)
			{
				// Capture how many primitives the LEFT sweep took: the write cursor keeps running across
				// both sweeps (that is what makes the scatter a single stable two-pass copy), so the split
				// index has to be remembered here and not read from the cursor later.
				Frame.LeftCount     = Frame.LeftTotal;
				Frame.PartitionPass = 1u;
				Frame.Cursor        = Frame.Begin;
				break;
			}
			const std::uint32_t Count = Frame.End - Frame.Begin;
			for (std::uint32_t Index = 0; Index < Count; ++Index)
			{
				Order[Frame.Begin + Index] = Scratch[Index];
			}
			FinishPartition(Frame);
			break;
		}
		case ESpatialBuildPhaseType::EmitNode:
		{
			// Reserve the preorder slot FIRST: children must get larger indices than their parent, which is
			// what makes "reverse preorder == children before parents" (the refit's whole invariant) true.
			const std::uint32_t BeginIndex = Frame.Begin;
			const std::uint32_t SplitIndex = Frame.SplitIndex;
			const std::uint32_t End        = Frame.End;
			const std::uint32_t ChildDepth = Frame.Depth + 1u;
			Frame.NodeIndex                = Emitter.ReserveNode(Frame.Depth);
			Frame.Phase                    = ESpatialBuildPhaseType::SealNode;
			SinceCheck                    += 1;
			TotalWork                     += 1;
			// Right FIRST and left LAST: the left frame ends up on top of the stack, i.e. the frame the walk
			// visits next -- exactly the order the recursive builder emitted its subtrees in.
			PushFrame(SplitIndex, End, ChildDepth, TopIndex, 1u);
			PushFrame(BeginIndex, SplitIndex, ChildDepth, TopIndex, 0u);
			break;
		}
		case ESpatialBuildPhaseType::SealNode:
		{
			// Both subtrees are complete: fill the reserved slot, then hand the result up.
			Emitter.FillNode(Frame.NodeIndex, Frame.Left, Frame.Right);
			Frame.Result = FBuildChild{ Frame.Bounds, Frame.NodeIndex, 0u, 0u };
			SinceCheck  += 1;
			TotalWork   += 1;
			DeliverTopFrame();
			break;
		}
		case ESpatialBuildPhaseType::Complete:
		case ESpatialBuildPhaseType::Idle:
		default:
			// A frame in a terminal phase means the machine was corrupted: drop it rather than spin.
			Frames.pop_back();
			break;
		}
	}

	bComplete                 = true;
	OutProgress.Phase         = ESpatialBuildPhaseType::Complete;
	OutProgress.ProcessedThisCall = TotalWork;
	OutProgress.EmittedNodes  = GetEmittedNodes();
	OutProgress.PendingItems  = 0;
	OutProgress.bComplete     = true;
	OutProgress.ElapsedMs     = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - StartTime).count();
	return true;
}

inline bool FStaticBvhBuild::Finalize(FSpatialBvh& OutBvh)
{
	if (!bComplete || bFinalized || !Frames.empty() || Prims.empty())
	{
		return false;
	}
	Tree.PrimBounds.assign(Prims.begin(), Prims.end());
	Emitter.Finish();
	if (Tree.Nodes.empty() && !Tree.PrimIndices.empty())
	{
		// A leaf-only tree (`Count <= KMaxLeafPrimitives`): there is no node to read the bounds from, so the
		// root bound comes from the one range the machine measured. Same value `BuildLeafOnlyTree` writes.
		Tree.RootBounds = RootResult.Bounds;
	}
	OutBvh     = std::move(Tree);
	bFinalized = true;
	return true;
}

inline bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh)
{
	// The synchronous builder IS the time-sliced builder driven to completion with no budget: one
	// implementation, so "async == sync byte for byte" cannot drift.
	FStaticBvhBuild Build;
	if (!Build.Begin(Bounds))
	{
		OutBvh.Clear();
		return false;
	}
	FSpatialBuildProgress Progress;
	if (!Build.Progress(0.0, Progress) || !Progress.bComplete || !Build.Finalize(OutBvh))
	{
		OutBvh.Clear();
		return false;
	}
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
	std::uint32_t End, std::uint32_t Depth = 0u)
{
	const std::uint32_t Count = End - Begin;
	FSpatialAabb        Bounds = EmptyAabb();
	for (std::uint32_t Index = Begin; Index < End; ++Index)
	{
		Bounds = UnionAabb(Bounds, Context.Bounds[(*Context.Order)[Index]]);
	}
	// One primitive is the LBVH's natural leaf; the HARD depth cap turns a degenerate Morton cluster
	// into one multi-primitive band instead of a chain deeper than the GPU stack can hold (SA-02).
	if (Count == 1u || Depth >= KMaxBvhDepth)
	{
		return Context.Emitter->MakeLeaf(Bounds,
			std::span<const std::uint32_t>(Context.Order->data() + Begin, Count));
	}

	const std::uint32_t NodeIndex = Context.Emitter->ReserveNode(Depth);

	std::uint32_t Split = Begin + Count / 2u;
	const std::uint32_t FirstCode = (*Context.Codes)[Begin];
	const std::uint32_t LastCode  = (*Context.Codes)[End - 1u];
	// `KMaxLbvhDepth` terminates the DEGENERATE recursion: past it the split is the deterministic halving
	// one, never Karras (which peels one primitive at a time when the codes are almost all identical).
	if (Depth >= KMaxLbvhDepth)
	{
		Split = Begin + Count / 2u;
	}
	else if (FirstCode != LastCode)
	{
		Split = FindMortonSplit(*Context.Codes, Begin, End - 1u);
	}
	if (Split <= Begin || Split >= End)
	{
		Split = Begin + Count / 2u; // the hard guard: always progress
	}

	const FBuildChild Left  = BuildLbvhSubtree(Context, Begin, Split, Depth + 1u);
	const FBuildChild Right = BuildLbvhSubtree(Context, Split, End, Depth + 1u);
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

	FSpatialAabb CentroidScene = EmptyAabb();
	for (const FSpatialAabb& Box : Bounds)
	{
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
	if (Bvh.bStableSlotLayout)
	{
		// The reverse walk below assumes `index(child) > index(parent)`, which is a property of the DFS
		// PREORDER layout the builders emit -- and only of it. A dynamic tree keeps its slots stable (that
		// is what makes an incremental insert cheap), so refitting it with this function would read a
		// child's bounds BEFORE the child was recomputed and silently write a wrong tree. Refusing is the
		// only honest answer: the dynamic tree refits itself through `DynamicUpdate`.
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

// ── The dual-segment traversal stack (task SA-02) ────────────────────────────────────────────

/// @brief One pending subtree and the TOI it was admitted with (the UE `FNodeQueueEntry` idea).
struct FNodeEntry
{
	std::uint32_t NodeIndex = 0u;
	float         Entry     = 0.0f;
};

/// @brief LIFO traversal stack with an INLINE segment plus an automatic heap segment: never drops.
///
/// Why two segments: the old fixed `uint32_t Stack[64]` silently discarded the 65th pending node
/// (`if (Depth < 64u) push(...)` with no `else`), which on a degenerate tree means a subtree that is
/// never visited and therefore a visibly incomplete answer that no assertion catches. The inline segment
/// still covers every tree these builders produce (depth `<= 59`, so at most 60 pending siblings), so the
/// ordinary path allocates nothing; the heap segment is the safety net a FOREIGN tree (loaded from a
/// file, hand-built in a test) needs to stay correct. `StackSpills` in the stats makes the spill visible.
class FTraversalStack
{
public:
	void Clear() noexcept
	{
		InlineSize = 0u;
		Spill.clear();
	}

	void Push(std::uint32_t NodeIndex, float Entry)
	{
		if (InlineSize < KInlineStackCapacity)
		{
			Inline[InlineSize] = FNodeEntry{ NodeIndex, Entry };
			++InlineSize;
			return;
		}
		Spill.push_back(FNodeEntry{ NodeIndex, Entry });
		++SpillCount;
	}

	[[nodiscard]] bool Pop(FNodeEntry& Out) noexcept
	{
		if (!Spill.empty())
		{
			Out = Spill.back();
			Spill.pop_back();
			return true;
		}
		if (InlineSize == 0u)
		{
			return false;
		}
		--InlineSize;
		Out = Inline[InlineSize];
		return true;
	}

	/// @brief How many pushes had to go to the heap segment (`0` for every tree these builders produce).
	[[nodiscard]] std::uint32_t GetSpillCount() const noexcept { return SpillCount; }

private:
	std::array<FNodeEntry, KInlineStackCapacity> Inline{};
	std::uint32_t                                InlineSize = 0u;
	std::uint32_t                                SpillCount = 0u;
	std::vector<FNodeEntry>                      Spill;
};

// ── Node accessors (the CPU twins of the GLSL helpers) ───────────────────────────────────────

/// @brief The AABB of child `Side` (`0` = left, `1` = right) of a node.
[[nodiscard]] inline FSpatialAabb ChildBounds(const FSpatialBvhNode& Node, std::uint32_t Side) noexcept
{
	return (Side == 0u) ? FSpatialAabb{ Node.LeftMin, Node.LeftMax }
						: FSpatialAabb{ Node.RightMin, Node.RightMax };
}

/// @brief The node index / first `PrimIndices` slot of child `Side`.
[[nodiscard]] inline std::uint32_t ChildIndex(const FSpatialBvhNode& Node, std::uint32_t Side) noexcept
{
	return (Side == 0u) ? Node.LeftChild : Node.RightChild;
}

/// @brief The leaf-band primitive count of child `Side` (`0` means "internal node").
[[nodiscard]] inline std::uint32_t ChildLeafCount(const FSpatialBvhNode& Node, std::uint32_t Side) noexcept
{
	return (Side == 0u) ? (Node.LeafCounts & 0xFFFFu) : (Node.LeafCounts >> 16u);
}

// ── Queries ──────────────────────────────────────────────────────────────────────────────────

/// @brief Tests ONE primitive against the ray and folds it into the running best hit.
inline void TestPrimitiveRay(const FSpatialBvh& Bvh, const FSpatialRayState& Ray,
	std::uint32_t Primitive, FSpatialHit& InOutHit) noexcept
{
	if (Primitive >= Bvh.PrimBounds.size())
	{
		return;
	}
	const float Entry = RayAabbEntry(Ray, Bvh.PrimBounds[Primitive]);
	if (Entry < 0.0f)
	{
		return;
	}
	// The exact tie-break the GPU `SpatialBvhRayQueryExact` reproduces: nearer wins, an exact tie goes to
	// the smaller primitive id.
	if (!InOutHit.bHit || Entry < InOutHit.Distance
		|| (Entry == InOutHit.Distance && Primitive < InOutHit.PrimitiveId))
	{
		InOutHit.PrimitiveId = Primitive;
		InOutHit.Distance    = Entry;
		InOutHit.bHit        = true;
	}
}

/// @brief The answer id a `GlobalPayloads` entry reports (`Base | index`, task SA-09).
[[nodiscard]] inline std::uint32_t MakeGlobalPayloadAnswerId(std::size_t Index) noexcept
{
	return KSpatialGlobalPayloadIdBase | static_cast<std::uint32_t>(Index);
}

/// @brief Folds every global payload into a ray answer (the bypass list is merged by EVERY query).
///
/// One slab test per payload, `O(payloads)` per query -- which is the whole point: a sky box or a
/// level-sized terrain costs one extra test instead of destroying the tree's root rejection.
inline void TestGlobalPayloadsRay(const FSpatialBvh& Bvh, const FSpatialRayState& Ray,
	FSpatialHit& InOutHit) noexcept
{
	for (std::size_t Index = 0; Index < Bvh.GlobalPayloads.size(); ++Index)
	{
		if (Index >= static_cast<std::size_t>(KSpatialGlobalPayloadIdMask))
		{
			break; // the answer id space is 31 bits wide; beyond it the list is unusable by design
		}
		const FSpatialGlobalPayload& Payload = Bvh.GlobalPayloads[Index];
		const float                  Entry   = RayAabbEntry(Ray, Payload.Bounds);
		if (Entry < 0.0f)
		{
			continue;
		}
		const std::uint32_t AnswerId = MakeGlobalPayloadAnswerId(Index);
		if (!InOutHit.bHit || Entry < InOutHit.Distance
			|| (Entry == InOutHit.Distance && AnswerId < InOutHit.PrimitiveId))
		{
			InOutHit.PrimitiveId = AnswerId;
			InOutHit.Distance    = Entry;
			InOutHit.bHit        = true;
		}
	}
}

/// @brief Folds every global payload into a frustum answer (ids are appended, the caller sorts).
inline void CollectGlobalPayloadsFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats& Stats)
{
	for (std::size_t Index = 0; Index < Bvh.GlobalPayloads.size(); ++Index)
	{
		if (Index >= static_cast<std::size_t>(KSpatialGlobalPayloadIdMask))
		{
			break;
		}
		++Stats.TestedPrimitives;
		if (AabbInsideFrustum(Bvh.GlobalPayloads[Index].Bounds, Planes))
		{
			OutPrimitiveIds.push_back(MakeGlobalPayloadAnswerId(Index));
		}
	}
}

/// @brief Folds every global payload into a sphere answer (ids are appended, the caller sorts).
inline void CollectGlobalPayloadsSphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats& Stats)
{
	for (std::size_t Index = 0; Index < Bvh.GlobalPayloads.size(); ++Index)
	{
		if (Index >= static_cast<std::size_t>(KSpatialGlobalPayloadIdMask))
		{
			break;
		}
		++Stats.TestedPrimitives;
		if (AabbIntersectsSphere(Bvh.GlobalPayloads[Index].Bounds, Center, Radius))
		{
			OutPrimitiveIds.push_back(MakeGlobalPayloadAnswerId(Index));
		}
	}
}

/// @brief The exact nearest-hit ray query, WITH statistics and an explicit child-push order.

///
/// The traversal is the UE 5.6 `Chaos/AABBTree.h:3097-3178` discipline, ported:
///   1. BOTH children of the admitted node are slab-tested in the same step (`:3158`), which is what
///      makes the push order a TOI decision instead of a build-time left/right convention;
///   2. the FARTHER child is pushed first and the NEARER one last, so the nearer subtree is popped first
///      (`:3160-3169`);
///   3. a popped node whose TOI is already past the best hit is dropped BEFORE its 64 B body is read
///      (`:3100-3104`).
/// Step 3 is why the stack carries a TOI, and why `NearFirst` beats `BuildOrder` on visited nodes.
inline bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
	FSpatialQueryStats* OutStats, ESpatialTraversalOrderType Order)
{
	FSpatialHit        Hit;
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty())
	{
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return false;
	}
	const FSpatialRayState RayState = MakeRayState(Ray);

	if (Bvh.Nodes.empty())
	{
		// A leaf-only tree: brute force the (at most four) primitives, which is exact by definition.
		for (const std::uint32_t Primitive : Bvh.PrimIndices)
		{
			++Stats.TestedPrimitives;
			TestPrimitiveRay(Bvh, RayState, Primitive, Hit);
		}
		TestGlobalPayloadsRay(Bvh, RayState, Hit);
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return Hit.bHit;
	}

	FTraversalStack Stack;
	Stack.Push(0u, Ray.TMin); // the root is admitted at the ray's own start

	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		// The pop-time recheck: no 64 B node fetch for a subtree that can no longer win.
		if (Current.Entry > Hit.Distance)
		{
			++Stats.CulledSubtrees;
			continue;
		}
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];

		float         Entries[2] = { -1.0f, -1.0f };
		std::uint32_t Children[2] = { KSpatialInvalidIndex, KSpatialInvalidIndex };
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ChildBounds(Node, Side);
			Children[Side] = Child;

			const float Entry = RayAabbEntry(RayState, Bounds);
			if (Entry < 0.0f || Entry > Hit.Distance)
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				Entries[Side] = Entry; // an INTERNAL child: remembered for the TOI-ordered push
				continue;
			}
			// A LEAF BAND is tested NOW: it has no subtree to order.
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				++Stats.TestedPrimitives;
				TestPrimitiveRay(Bvh, RayState, Bvh.PrimIndices[SlotIndex], Hit);
			}
		}

		if (Order == ESpatialTraversalOrderType::NearFirst)
		{
			// Far child FIRST, near child LAST: the LIFO pop therefore visits the near subtree first.
			if (Entries[0] >= 0.0f && Entries[1] >= 0.0f)
			{
				const bool bLeftNear = (Entries[0] <= Entries[1]);
				Stack.Push(bLeftNear ? Children[1] : Children[0], bLeftNear ? Entries[1] : Entries[0]);
				Stack.Push(bLeftNear ? Children[0] : Children[1], bLeftNear ? Entries[0] : Entries[1]);
			}
			else if (Entries[0] >= 0.0f)
			{
				Stack.Push(Children[0], Entries[0]);
			}
			else if (Entries[1] >= 0.0f)
			{
				Stack.Push(Children[1], Entries[1]);
			}
		}
		else
		{
			// The pre-W0-4 build order: kept ONLY as the A/B baseline of the pruning regression.
			if (Entries[0] >= 0.0f)
			{
				Stack.Push(Children[0], Entries[0]);
			}
			if (Entries[1] >= 0.0f)
			{
				Stack.Push(Children[1], Entries[1]);
			}
		}
	}

	TestGlobalPayloadsRay(Bvh, RayState, Hit);
	OutHit = Hit;
	Stats.StackSpills = Stack.GetSpillCount();
	PublishStats(OutStats, Stats);
	return Hit.bHit;
}

/// @brief The production ray query: near-first, no statistics (the pre-W0-4 signature).
[[nodiscard]] inline bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit)
{
	return QueryRay(Bvh, Ray, OutHit, nullptr, ESpatialTraversalOrderType::NearFirst);
}

inline bool QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats)
{
	OutPrimitiveIds.clear();
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty())
	{
		PublishStats(OutStats, Stats);
		return false;
	}

	if (Bvh.Nodes.empty())
	{
		for (const std::uint32_t Primitive : Bvh.PrimIndices)
		{
			++Stats.TestedPrimitives;
			if (Primitive < Bvh.PrimBounds.size() && AabbInsideFrustum(Bvh.PrimBounds[Primitive], Planes))
			{
				OutPrimitiveIds.push_back(Primitive);
			}
		}
		CollectGlobalPayloadsFrustum(Bvh, Planes, OutPrimitiveIds, Stats);
		std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
		PublishStats(OutStats, Stats);
		return !OutPrimitiveIds.empty();
	}

	FTraversalStack Stack;
	Stack.Push(0u, 0.0f); // a frustum has no TOI: the entry stays 0 ("no pruning knowledge")

	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ChildBounds(Node, Side);
			if (!AabbInsideFrustum(Bounds, Planes))
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				// An INTERNAL child: one AABB test prunes (or admits) its whole subtree.
				Stack.Push(Child, 0.0f);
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
	CollectGlobalPayloadsFrustum(Bvh, Planes, OutPrimitiveIds, Stats);
	std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
	Stats.StackSpills = Stack.GetSpillCount();
	PublishStats(OutStats, Stats);
	return !OutPrimitiveIds.empty();
}

inline bool QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
	std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats)
{
	OutPrimitiveIds.clear();
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty() || !(Radius > 0.0f))
	{
		PublishStats(OutStats, Stats);
		return false;
	}

	const auto TestBox = [&](const FSpatialAabb& Box) { return AabbIntersectsSphere(Box, Center, Radius); };

	if (Bvh.Nodes.empty())
	{
		for (const std::uint32_t Primitive : Bvh.PrimIndices)
		{
			++Stats.TestedPrimitives;
			if (Primitive < Bvh.PrimBounds.size() && TestBox(Bvh.PrimBounds[Primitive]))
			{
				OutPrimitiveIds.push_back(Primitive);
			}
		}
		CollectGlobalPayloadsSphere(Bvh, Center, Radius, OutPrimitiveIds, Stats);
		std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
		PublishStats(OutStats, Stats);
		return !OutPrimitiveIds.empty();
	}

	FTraversalStack Stack;
	Stack.Push(0u, 0.0f);

	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ChildBounds(Node, Side);
			if (!TestBox(Bounds))
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				Stack.Push(Child, 0.0f);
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
	CollectGlobalPayloadsSphere(Bvh, Center, Radius, OutPrimitiveIds, Stats);
	std::sort(OutPrimitiveIds.begin(), OutPrimitiveIds.end());
	Stats.StackSpills = Stack.GetSpillCount();
	PublishStats(OutStats, Stats);
	return !OutPrimitiveIds.empty();
}

// ── Miss links: the stackless traversal and its validator (task SA-06) ───────────────────────

/// @brief The DFS successor of `Node`'s whole subtree -- what `MissLink` is DEFINED to be.
///
/// "The right sibling of the first ancestor `Node` is the left child of", terminated by
/// `KSpatialInvalidIndex` when no such ancestor exists (the root, and every node on the root's rightmost
/// path). A leaf-band sibling is not a node, so the walk keeps ascending in that case: the DFS visits the
/// band inside its parent, and the next NODE is the successor of that parent.
///
/// @param OutMissLink The expected link.
/// @return `false` when the parent array and the child indices DISAGREE (a corrupt topology), which is a
///         separate failure from "the link is wrong" and is reported the same way.
[[nodiscard]] inline bool ComputeMissLink(const FSpatialBvh& Bvh, std::uint32_t Node,
	std::uint32_t& OutMissLink) noexcept
{
	OutMissLink          = KSpatialInvalidIndex;
	std::uint32_t Current = Node;
	std::uint32_t Guard   = 0;
	const std::uint32_t NodeCount = static_cast<std::uint32_t>(Bvh.Nodes.size());
	while (Current != KSpatialInvalidIndex)
	{
		if (Current >= NodeCount || ++Guard > NodeCount)
		{
			return false; // out of range, or a parent cycle
		}
		const std::uint32_t Parent = (Current < Bvh.ParentNode.size()) ? Bvh.ParentNode[Current]
																	  : KSpatialInvalidIndex;
		if (Parent == KSpatialInvalidIndex)
		{
			return true; // reached the root: no successor, `OutMissLink` stays invalid
		}
		if (Parent >= NodeCount || Parent == Current)
		{
			return false;
		}
		const FSpatialBvhNode& ParentNode  = Bvh.Nodes[Parent];
		const std::uint32_t    LeftCount   = ParentNode.LeafCounts & 0xFFFFu;
		const std::uint32_t    RightCount  = ParentNode.LeafCounts >> 16u;
		bool                   bIsLeftChild = false;
		if (LeftCount == 0u && ParentNode.LeftChild == Current)
		{
			bIsLeftChild = true;
		}
		else if (!(RightCount == 0u && ParentNode.RightChild == Current))
		{
			return false; // the parent does not name this node as one of its INTERNAL children
		}
		if (bIsLeftChild && RightCount == 0u && ParentNode.RightChild != KSpatialInvalidIndex)
		{
			OutMissLink = ParentNode.RightChild; // the first unvisited ancestor's right sibling
			return true;
		}
		Current = Parent;
	}
	return true;
}

/// @brief Proves EVERY node's `MissLink` against the topology (the SA-06 contract, on any tree).
inline bool ValidateMissLinks(const FSpatialBvh& Bvh, std::uint32_t* OutFirstBadNode)
{
	if (OutFirstBadNode != nullptr)
	{
		*OutFirstBadNode = KSpatialInvalidIndex;
	}
	if (Bvh.Nodes.empty())
	{
		// A leaf-only tree has no node and therefore no link to validate. It is well formed when the bands
		// fit one leaf's worth of primitives, which is what both builders guarantee.
		return Bvh.PrimIndices.size() <= KSpatialMaxLeafPrimitives;
	}
	if (Bvh.ParentNode.size() != Bvh.Nodes.size() || Bvh.LeafBounds.size() != Bvh.Nodes.size())
	{
		return false;
	}
	if (Bvh.ParentNode[0] != KSpatialInvalidIndex)
	{
		if (OutFirstBadNode != nullptr)
		{
			*OutFirstBadNode = 0u;
		}
		return false;
	}
	for (std::uint32_t Node = 0; Node < static_cast<std::uint32_t>(Bvh.Nodes.size()); ++Node)
	{
		std::uint32_t Expected = KSpatialInvalidIndex;
		if (!ComputeMissLink(Bvh, Node, Expected) || Bvh.Nodes[Node].MissLink != Expected)
		{
			if (OutFirstBadNode != nullptr)
			{
				*OutFirstBadNode = Node;
			}
			return false;
		}
	}
	return true;
}

/// @brief The STACKLESS exact ray query: consumes `MissLink` and keeps NO pending-node state.
///
/// The exact CPU twin of the GLSL `SpatialBvhRayQueryStackless`. Two registers (the node index and the
/// best hit) are the whole traversal state, so `StackSpills` cannot move, no overflow exists, and a tree of
/// any depth traverses -- which is precisely what the dual-segment stack below was a workaround for.
///
/// Successor rule (the only order a single miss link can encode): test BOTH children in the same step;
/// descend the LEFT internal hit if there is one (the miss chain of its subtree already ends at the right
/// sibling), else the right one, else jump to `MissLink`. The prune test is strict (`Entry > Distance`), so
/// the walk visits a superset-or-equal of what the near-first stack walk visits and answers the SAME
/// primitive and distance. `MissLinkJumps` counts the jumps, which is how a test proves the field is
/// load-bearing instead of decorative.
inline bool QueryRayStackless(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
	FSpatialQueryStats* OutStats)
{
	FSpatialHit        Hit;
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty())
	{
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return false;
	}
	const FSpatialRayState RayState = MakeRayState(Ray);

	if (Bvh.Nodes.empty())
	{
		for (const std::uint32_t Primitive : Bvh.PrimIndices)
		{
			++Stats.TestedPrimitives;
			TestPrimitiveRay(Bvh, RayState, Primitive, Hit);
		}
		TestGlobalPayloadsRay(Bvh, RayState, Hit);
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return Hit.bHit;
	}

	// A malformed link can loop, and a loop must never be unbounded. A node is entered at most twice (once
	// from its parent, once by the "left hit, right missed" landing), so `2 * nodes + 8` is a safe bound
	// that no well-formed tree ever touches.
	const std::uint32_t MaxSteps = static_cast<std::uint32_t>(Bvh.Nodes.size()) * 2u + 8u;
	std::uint32_t       NodeIndex = 0u;
	std::uint32_t       Steps     = 0u;
	while (NodeIndex != KSpatialInvalidIndex)
	{
		if (NodeIndex >= Bvh.Nodes.size() || ++Steps > MaxSteps)
		{
			++Stats.CulledSubtrees; // a truncated / foreign tree: stop instead of spinning
			break;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[NodeIndex];

		std::uint32_t HitChild[2] = { KSpatialInvalidIndex, KSpatialInvalidIndex };
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ChildBounds(Node, Side);
			const float         Entry  = RayAabbEntry(RayState, Bounds);
			if (Entry < 0.0f || Entry > Hit.Distance)
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				HitChild[Side] = Child;
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				++Stats.TestedPrimitives;
				TestPrimitiveRay(Bvh, RayState, Bvh.PrimIndices[SlotIndex], Hit);
			}
		}

		if (HitChild[0] != KSpatialInvalidIndex)
		{
			NodeIndex = HitChild[0];
		}
		else if (HitChild[1] != KSpatialInvalidIndex)
		{
			NodeIndex = HitChild[1];
		}
		else
		{
			++Stats.MissLinkJumps;
			NodeIndex = Node.MissLink;
		}
	}

	TestGlobalPayloadsRay(Bvh, RayState, Hit);
	OutHit = Hit;
	PublishStats(OutStats, Stats);
	return Hit.bHit;
}

// ── Swept (Minkowski) query (task SA-10) ─────────────────────────────────────────────────────

/// @brief Grows a box by `Half` on both sides (the Minkowski sum of the box and the half-extent box).
[[nodiscard]] inline FSpatialAabb ExpandAabb(const FSpatialAabb& Box, const FVec3& Half) noexcept
{
	return FSpatialAabb{ FVec3{ Box.Min.X - Half.X, Box.Min.Y - Half.Y, Box.Min.Z - Half.Z },
		FVec3{ Box.Max.X + Half.X, Box.Max.Y + Half.Y, Box.Max.Z + Half.Z } };
}

/// @brief Tests ONE primitive against the SWEPT ray and folds it into the running best hit.
inline void TestPrimitiveSweep(const FSpatialBvh& Bvh, const FSpatialRayState& Ray, const FVec3& Half,
	std::uint32_t Primitive, FSpatialHit& InOutHit) noexcept
{
	if (Primitive >= Bvh.PrimBounds.size())
	{
		return;
	}
	const float Entry = RayAabbEntry(Ray, ExpandAabb(Bvh.PrimBounds[Primitive], Half));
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

/// @brief The exact swept query: the ray against every box grown by `Half` (a Minkowski-expanded slab).
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:194-204`
/// (`SweepBounds(Bounds.Min() - HalfExtents, Bounds.Max() + HalfExtents)`), which is how Chaos answers a
/// shape sweep against the broadphase. Growing the box and keeping the slab test exact is what makes the
/// answer identical to "the box swept along the ray", without any per-shape distance computation.
///
/// The traversal, the near-first order, the strict prune test and the `(distance, primitive id)` tie-break
/// are the SAME as `QueryRay`, so a zero half-extent makes this query agree with `QueryRay` exactly.
inline bool QuerySweep(const FSpatialBvh& Bvh, const FVec3& HalfExtents, const FSpatialRay& Ray,
	FSpatialHit& OutHit, FSpatialQueryStats* OutStats)
{
	FSpatialHit        Hit;
	FSpatialQueryStats Stats{};
	if (Bvh.PrimBounds.empty())
	{
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return false;
	}
	const FSpatialRayState RayState = MakeRayState(Ray);

	if (Bvh.Nodes.empty())
	{
		for (const std::uint32_t Primitive : Bvh.PrimIndices)
		{
			++Stats.TestedPrimitives;
			TestPrimitiveSweep(Bvh, RayState, HalfExtents, Primitive, Hit);
		}
		for (std::size_t Index = 0; Index < Bvh.GlobalPayloads.size(); ++Index)
		{
			++Stats.TestedPrimitives;
			const float Entry = RayAabbEntry(RayState, ExpandAabb(Bvh.GlobalPayloads[Index].Bounds,
				HalfExtents));
			if (Entry >= 0.0f
				&& (!Hit.bHit || Entry < Hit.Distance
					|| (Entry == Hit.Distance
						&& MakeGlobalPayloadAnswerId(Index) < Hit.PrimitiveId)))
			{
				Hit.PrimitiveId = MakeGlobalPayloadAnswerId(Index);
				Hit.Distance    = Entry;
				Hit.bHit        = true;
			}
		}
		OutHit = Hit;
		PublishStats(OutStats, Stats);
		return Hit.bHit;
	}

	FTraversalStack Stack;
	Stack.Push(0u, Ray.TMin);

	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		if (Current.Entry > Hit.Distance)
		{
			++Stats.CulledSubtrees;
			continue;
		}
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];

		float         Entries[2]  = { -1.0f, -1.0f };
		std::uint32_t Children[2] = { KSpatialInvalidIndex, KSpatialInvalidIndex };
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ExpandAabb(ChildBounds(Node, Side), HalfExtents);
			Children[Side]             = Child;
			const float Entry          = RayAabbEntry(RayState, Bounds);
			if (Entry < 0.0f || Entry > Hit.Distance)
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				Entries[Side] = Entry;
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				++Stats.TestedPrimitives;
				TestPrimitiveSweep(Bvh, RayState, HalfExtents, Bvh.PrimIndices[SlotIndex], Hit);
			}
		}

		if (Entries[0] >= 0.0f && Entries[1] >= 0.0f)
		{
			const bool bLeftNear = (Entries[0] <= Entries[1]);
			Stack.Push(bLeftNear ? Children[1] : Children[0], bLeftNear ? Entries[1] : Entries[0]);
			Stack.Push(bLeftNear ? Children[0] : Children[1], bLeftNear ? Entries[0] : Entries[1]);
		}
		else if (Entries[0] >= 0.0f)
		{
			Stack.Push(Children[0], Entries[0]);
		}
		else if (Entries[1] >= 0.0f)
		{
			Stack.Push(Children[1], Entries[1]);
		}
	}

	for (std::size_t Index = 0; Index < Bvh.GlobalPayloads.size(); ++Index)
	{
		++Stats.TestedPrimitives;
		const float Entry = RayAabbEntry(RayState, ExpandAabb(Bvh.GlobalPayloads[Index].Bounds, HalfExtents));
		if (Entry >= 0.0f
			&& (!Hit.bHit || Entry < Hit.Distance
				|| (Entry == Hit.Distance && MakeGlobalPayloadAnswerId(Index) < Hit.PrimitiveId)))
		{
			Hit.PrimitiveId = MakeGlobalPayloadAnswerId(Index);
			Hit.Distance    = Entry;
			Hit.bHit        = true;
		}
	}

	OutHit = Hit;
	Stats.StackSpills = Stack.GetSpillCount();
	PublishStats(OutStats, Stats);
	return Hit.bHit;
}

// ── Pair queries (task SA-10: the physics broadphase main path) ──────────────────────────────

/// @brief `true` when two boxes overlap (touching counts as overlapping; the tests are NaN-safe).
[[nodiscard]] inline bool AabbOverlaps(const FSpatialAabb& A, const FSpatialAabb& B) noexcept
{
	return !(A.Min.X > B.Max.X || A.Max.X < B.Min.X || A.Min.Y > B.Max.Y || A.Max.Y < B.Min.Y
		|| A.Min.Z > B.Max.Z || A.Max.Z < B.Min.Z);
}

/// @brief Appends every primitive of `Bvh` whose bound overlaps `Box` (exact at the leaf).
inline void CollectOverlappingPrimitives(const FSpatialBvh& Bvh, const FSpatialAabb& Box,
	std::vector<std::uint32_t>& Out, FSpatialQueryStats& Stats)
{
	if (Bvh.PrimBounds.empty())
	{
		return;
	}
	const auto TestBand = [&](std::uint32_t Child, std::uint32_t Count)
	{
		for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
		{
			const std::uint32_t SlotIndex = Child + Slot;
			if (SlotIndex >= Bvh.PrimIndices.size())
			{
				break;
			}
			const std::uint32_t Primitive = Bvh.PrimIndices[SlotIndex];
			++Stats.TestedPrimitives;
			if (Primitive < Bvh.PrimBounds.size() && AabbOverlaps(Box, Bvh.PrimBounds[Primitive]))
			{
				Out.push_back(Primitive);
			}
		}
	};

	if (Bvh.Nodes.empty())
	{
		TestBand(0u, static_cast<std::uint32_t>(Bvh.PrimIndices.size()));
		return;
	}

	FTraversalStack Stack;
	Stack.Push(0u, 0.0f);
	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		++Stats.VisitedNodes;
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count  = ChildLeafCount(Node, Side);
			const FSpatialAabb  Bounds = ChildBounds(Node, Side);
			if (!AabbOverlaps(Box, Bounds))
			{
				++Stats.CulledSubtrees;
				continue;
			}
			if (Count == 0u)
			{
				Stack.Push(Child, 0.0f);
				continue;
			}
			TestBand(Child, Count);
		}
	}
}

/// @brief Every primitive the tree actually addresses, in a deterministic DFS order.
inline void CollectTreePrimitives(const FSpatialBvh& Bvh, std::vector<std::uint32_t>& Out)
{
	Out.clear();
	if (Bvh.Nodes.empty())
	{
		Out.assign(Bvh.PrimIndices.begin(), Bvh.PrimIndices.end());
		return;
	}
	FTraversalStack Stack;
	Stack.Push(0u, 0.0f);
	FNodeEntry Current;
	while (Stack.Pop(Current))
	{
		if (Current.NodeIndex >= Bvh.Nodes.size())
		{
			continue;
		}
		const FSpatialBvhNode& Node = Bvh.Nodes[Current.NodeIndex];
		for (std::uint32_t Side = 0; Side < 2u; ++Side)
		{
			const std::uint32_t Child = ChildIndex(Node, Side);
			if (Child == KSpatialInvalidIndex)
			{
				continue;
			}
			const std::uint32_t Count = ChildLeafCount(Node, Side);
			if (Count == 0u)
			{
				Stack.Push(Child, 0.0f);
				continue;
			}
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				const std::uint32_t SlotIndex = Child + Slot;
				if (SlotIndex >= Bvh.PrimIndices.size())
				{
					break;
				}
				Out.push_back(Bvh.PrimIndices[SlotIndex]);
			}
		}
	}
}

/// @brief Every overlapping pair of two trees, or of one tree with itself (task SA-10).
///
/// Output is a FLAT `(first, second)` id array (`size() % 2 == 0`), every pair normalized to
/// `(min, max)`, sorted ascending and de-duplicated -- so two runs on the same input produce byte-identical
/// output and a test can compare with `==` instead of a set. The self case emits each unordered pair
/// exactly ONCE (`a < b`), which is the classic "compare only with later nodes in preorder" trick.
///
/// This query ALLOCATES its own scratch (a pair list cannot be produced in place); the other queries of
/// this service stay allocation-free.
inline bool QueryPairs(const FSpatialBvh& BvhA, const FSpatialBvh& BvhB,
	std::vector<std::uint32_t>& OutPairs, bool bIncludeGlobalPayloads)
{
	OutPairs.clear();
	const bool            bSelf = (&BvhA == &BvhB);
	FSpatialQueryStats    Stats{};
	std::vector<std::uint32_t> APrims;
	std::vector<std::uint32_t> Overlaps;
	std::vector<std::pair<std::uint32_t, std::uint32_t>> Pairs;
	CollectTreePrimitives(BvhA, APrims);

	for (const std::uint32_t PrimA : APrims)
	{
		if (PrimA >= BvhA.PrimBounds.size())
		{
			continue;
		}
		const FSpatialAabb& BoxA = BvhA.PrimBounds[PrimA];
		Overlaps.clear();
		CollectOverlappingPrimitives(BvhB, BoxA, Overlaps, Stats);
		for (const std::uint32_t PrimB : Overlaps)
		{
			if (PrimB >= BvhB.PrimBounds.size())
			{
				continue;
			}
			if (bSelf && PrimB <= PrimA)
			{
				continue; // every unordered pair exactly once
			}
			if (!AabbOverlaps(BoxA, BvhB.PrimBounds[PrimB]))
			{
				continue;
			}
			Pairs.emplace_back((std::min)(PrimA, PrimB), (std::max)(PrimA, PrimB));
		}
	}

	if (bIncludeGlobalPayloads)
	{
		// A global payload is unbounded by construction, so pairing it is only meaningful on request.
		for (std::size_t Index = 0; Index < BvhA.GlobalPayloads.size(); ++Index)
		{
			const std::uint32_t GlobalId = MakeGlobalPayloadAnswerId(Index);
			const FSpatialAabb& BoxG     = BvhA.GlobalPayloads[Index].Bounds;
			Overlaps.clear();
			CollectOverlappingPrimitives(BvhB, BoxG, Overlaps, Stats);
			for (const std::uint32_t PrimB : Overlaps)
			{
				if (PrimB < BvhB.PrimBounds.size() && AabbOverlaps(BoxG, BvhB.PrimBounds[PrimB]))
				{
					Pairs.emplace_back((std::min)(GlobalId, PrimB), (std::max)(GlobalId, PrimB));
				}
			}
		}
	}

	std::sort(Pairs.begin(), Pairs.end());
	Pairs.erase(std::unique(Pairs.begin(), Pairs.end()), Pairs.end());
	OutPairs.reserve(Pairs.size() * 2u);
	for (const std::pair<std::uint32_t, std::uint32_t>& Pair : Pairs)
	{
		OutPairs.push_back(Pair.first);
		OutPairs.push_back(Pair.second);
	}
	return !OutPairs.empty();
}

} // namespace Maho::SpatialAccel::Detail
