/// @file
/// @brief Pure interface of the `SpatialAccel` mechanism: a 64-byte cache-line BVH2 with INLINED child
///        AABBs and stackless miss links, its three builders, its three exact CPU queries and the GPU
///        upload / GLSL traversal snippet.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO app assumption.** Nothing here names an entity, a level, a camera, a material or a game
///     mode: it speaks about primitives, bounds, rays and planes. A physics broadphase, a renderer's
///     TLAS, a script's overlap query and a CLI tool can all drive the same service, so
///     `SpatialAccel.dll` installs in a headless process exactly like it does inside the game.
///   - **ZERO GPU type in the ABI except the upload entry points.** Everything value-shaped is plain
///     data (`FVec3` / `FVec4` / `uint32` / spans / vectors). The upload entry points take an `IRHI&` and
///     return `FRHIBufferHandle`s, so the caller owns the device and this plugin never caches one.
///   - **One node layout, 64 B, exactly.** The `static_assert`s below pin the size and the trivial
///     copyability: the struct is uploaded verbatim and read by `KSpatialBvhGlsl`, so a byte of padding
///     would silently misalign every AABB on the GPU with ZERO validation errors.
///   - **Deterministic by construction.** Every builder is a pure function of its input (no hashing, no
///     address-dependent tie-break, and no thread-order-dependent merge), so building twice from the same
///     bounds produces a byte-identical node array -- which is what makes "same input, same tree, same
///     queries" testable. The OPTIONAL parallel path (`SetTaskSystem`) only ever splits work into
///     disjoint slices whose partial results are merged in SLICE INDEX ORDER (a union / a min / a max /
///     a stable scatter), so `memcmp` against the single-threaded build is `0` by construction, not by
///     luck.
///   - **Zero silent failure.** A traversal stack that cannot hold a node REPORTS it (`bOverflow` on the
///     GPU, `FSpatialQueryStats::StackSpills` on the CPU) instead of quietly dropping a subtree, and a
///     tree that is too deep for the GPU stack is REFUSED by the upload instead of being allowed to
///     produce a wrong visible set.
///
/// The tree is a **BVH2**: a node owns TWO children, each of which is either an internal node index or a
/// LEAF BAND (a run of `PrimIndices`). Both child AABBs are inlined, so one 64 B fetch covers the whole
/// branch test.
///
/// `MissLink` is the DFS successor of the node's subtree, i.e. the slot a STACKLESS walk jumps to once
/// both children of the node have been dealt with -- "the right sibling of the first unvisited ancestor",
/// terminated by `0xFFFFFFFF`. Since W2-3 it is REAL: `SpatialBvhRayQueryStackless` (GLSL) and
/// `ISpatialAccelService::QueryRayStackless` (CPU) traverse strictly through it, with no per-thread
/// stack at all, and `ValidateBvh` proves the link of EVERY node against the topology.
///
/// ### Wave 0 / Task W0-4 changelog (this header)
///   - SA-01/SA-02: `MaxDepth` is now recorded by the builders and gated by `KSpatialMaxGpuDepth`.
///   - SA-03: the optional 32 B per-primitive AABB buffer + `SpatialBvhRayQueryExact` +
///     `FSpatialGpuBvh::bSupportsExactGpuRay` make the GPU ray answer identical to the CPU one.
///   - SA-05 / SA-R01 / SA-R02: TOI near-first push order + the parallel-axis masked slab replace the
///     `1e-8` direction snap, on the CPU and in the GLSL snippet.
///   - SA-11: an empty box is `+-FLT_MAX` (never `+-inf`, whose `Min + Max` is a NaN).
///   - SA-12: the GPU handle bundle (`FSpatialGpuBvh`) and the deferred-destroy upload path.
///
/// ### Wave 2 / Task W2-3 changelog (this header)
///   - SA-04: the 1 ms time-sliced build state machine
///     (`BeginStaticBvhBuildAsync` / `ProgressStaticBvhBuild` / `FinalizeStaticBvhBuild`) plus the
///     optional `FTaskSystem` parallel bin/partition hook (`SetTaskSystem`).
///   - SA-06: `MissLink` becomes load-bearing -- `SpatialBvhRayQueryStackless` + `QueryRayStackless`
///     (0 B of thread stack, so no overflow is even representable).
///   - SA-07 / SA-08: the incremental `FDynamicBvh` (fat AABB + best-sibling insert + rotation +
///     free list) and its 64 KB dirty-segment upload.
///   - SA-09 / SA-10: `GlobalPayloads` bypass list, `QuerySweep`, `QueryPairs` and the versioned
///     `SerializeBvh` / `DeserializeBvh`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief The host's single frame-aware task environment (`Engine/Core/Public/Core/Task/TaskSystem.h`).
///
/// Forward-declared on purpose: this public header must not pull a Core/Task implementation header into
/// every consumer's translation unit, and the ABI only needs the pointer (`SetTaskSystem`). The plugin's
/// own `.cpp` includes the real header.
class FTaskSystem;

/// @brief The "no node / no primitive" sentinel (`0xFFFFFFFF`, the value the GLSL snippet also uses).
inline constexpr std::uint32_t KSpatialInvalidIndex = 0xFFFFFFFFu;

/// @brief Maximum primitives per leaf band of a static (SAH) tree.
inline constexpr std::uint32_t KSpatialMaxLeafPrimitives = 4;

/// @brief SAH bucket count of the static builder (16 bins per axis, the industrial default).
inline constexpr std::uint32_t KSpatialSahBinCount = 16;

/// @brief How many frustum planes a query takes (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KSpatialFrustumPlaneCount = 6;

/// @brief The deepest tree the GPU traversal stack is guaranteed to hold (`60`).
///
/// A DFS over a tree of depth `D` keeps at most `D + 1` pending siblings, so a 64-slot stack covers
/// `D <= 63`. The upload gate is deliberately tighter (`60`): the extra four slots are the margin a
/// consumer's own hand-built stack (or a future 4-wide layout) is allowed to use, and a tree that needs
/// more than `60` levels is refused LOUDLY by `UploadBvhToGpu` instead of letting the GPU silently
/// truncate the visible set.
inline constexpr std::uint32_t KSpatialMaxGpuDepth = 60;

/// @brief The slot count of the standard GLSL traversal stack (`SpatialBvhTraversal`).
inline constexpr std::uint32_t KSpatialTraversalStackCapacity = 64;

/// @brief The byte size of one GPU per-primitive AABB (`2 x vec4`, std430, 16 B aligned).
inline constexpr std::uint32_t KSpatialPrimAabbBytesPerPrimitive = 32;

/// @brief The three Set 0 storage-buffer bindings the GLSL snippet declares (SSBO slots 0 / 1 / 2).
///
/// The engine's Set 0 layout reserves `12..15` for storage buffers, so `12` / `13` / `14` are the first
/// three slots -- the same numbers `IRHICommandList::BindStorageBuffer(0 / 1 / 2, ...)` addresses. They
/// are named here (and named in the snippet's comments) so a consumer never hard-codes a magic binding.
inline constexpr std::uint32_t KSpatialBvhNodeBufferBinding     = 12;
inline constexpr std::uint32_t KSpatialBvhPrimBufferBinding     = 13;
inline constexpr std::uint32_t KSpatialBvhPrimAabbBufferBinding = 14;

// ── Wave 2 / W2-3 constants ───────────────────────────────────────────────────────────────────

/// @brief How many work units (`nodes` / `elements`) the time-sliced builder processes between two
///        wall-clock reads.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/AABBTree.cpp:40-44`
/// (`FAABBTimeSliceCVars::MinNodesChunkToProcessBetweenTimeChecks`, default `250`) and honoured by
/// `AABBTree.h:3452-3498` (`CanContinueProcessingNodes`): "checking for platform time every time is
/// expensive, so only do it between a configured amount of elements". A clock read is ~20 ns and 250
/// elements of binning are ~5 us, so the check costs well under 1% of the work it bounds.
inline constexpr std::uint32_t KSpatialTimeSliceNodesPerClockCheck = 250u;

/// @brief The default per-call time budget of `ProgressStaticBvhBuild`, in milliseconds.
///
/// `1.0` is the W2-3 acceptance number: a 10^6-primitive build must never produce a frame spike
/// larger than this. A budget `<= 0` means "no limit" (build it in one call, the synchronous path).
inline constexpr double KSpatialDefaultBuildBudgetMs = 1.0;

/// @brief The element range below which the time-sliced builder never bothers to use the task system.
///
/// A slice of a few thousand elements costs less than the task submission itself, so the parallel path
/// only engages where it actually pays for its own bookkeeping.
inline constexpr std::uint32_t KSpatialParallelMinElements = 8192u;

/// @brief The fat-AABB padding ratio of the incremental dynamic tree (task SA-07: `2%` symmetric).
///
/// Ported from the Chaos dynamic tree, which thickens a leaf bound by a cvar (`AABBTree.cpp:28-29`,
/// `AABBTree.h:1390-1393`) and by a volume percentage of the leaf bounds (`AABBTree.h:232-236`). The
/// point is the same: as long as a moved box stays inside its FAT box the tree is not touched at all.
inline constexpr float KSpatialFatPaddingRatio = 0.02f;

/// @brief The absolute floor of the fat-AABB padding, so a degenerate (zero-extent) box still moves.
inline constexpr float KSpatialFatMinMargin = 1.0e-4f;

/// @brief The node-array upload granularity of the dynamic tree (task SA-08: 64 KB dirty segments).
inline constexpr std::uint64_t KSpatialDirtySegmentBytes = 64ull * 1024ull;

/// @brief How many 64 B nodes one dirty segment spans (`64 KB / 64 B == 1024`).
inline constexpr std::uint32_t KSpatialNodesPerDirtySegment =
	static_cast<std::uint32_t>(KSpatialDirtySegmentBytes / 64ull);

static_assert(KSpatialNodesPerDirtySegment == 1024u,
	"a 64 KB segment must hold exactly 1024 64 B nodes (the dirty bitmap is sized from this)");

/// @brief The id-space base of a `GlobalPayloads` entry in every query ANSWER.
///
/// A global payload (a sky box, a 200 km terrain, a trigger volume that contains the level) is NOT in the
/// tree: putting it there would blow the root AABB up to the size of the world and destroy the root
/// rejection every query relies on. It is kept in a side list instead, and every query merges the two.
/// A query answer therefore has to distinguish the two id spaces, and the top bit does it: a returned id
/// `>= KSpatialGlobalPayloadIdBase` is `Base | index` into `FSpatialBvh::GlobalPayloads`.
inline constexpr std::uint32_t KSpatialGlobalPayloadIdBase = 0x80000000u;

/// @brief The payload id an explicit global payload may carry (the low 31 bits of a query answer).
inline constexpr std::uint32_t KSpatialGlobalPayloadIdMask = 0x7FFFFFFFu;

/// @brief The extent above which `IsGlobalPayloadCandidate` calls a box a global payload by default.
///
/// 100 km: anything larger than that is a terrain / sky / level-sized volume, i.e. exactly the class of
/// bound that must not enter the tree. A caller with a different scale passes its own threshold or marks
/// the payload explicitly (`AddGlobalPayload`) -- the heuristic is never applied behind its back.
inline constexpr float KSpatialDefaultGlobalPayloadExtent = 1.0e5f;

/// @brief Serialization magic (`'MBVH'` little-endian) -- the first 4 bytes of every blob.
inline constexpr std::uint32_t KSpatialBvhSerializedMagic = 0x4856424Du;

/// @brief Serialization version: `1` = the Wave-2 layout (nodes + permutation + parents + bounds +
///        global payloads).
///
/// A reader REFUSES a version it does not know rather than reinterpreting the bytes: adding a field to the
/// tree must bump this number, and an old build then answers `false` on the new blob instead of decoding
/// garbage into a tree that "queries fine" and is wrong.
inline constexpr std::uint32_t KSpatialBvhSerializedVersion = 1u;

/// @brief OOM gate: the largest node count `DeserializeBvh` will ever allocate for.
inline constexpr std::uint32_t KSpatialMaxSerializedNodes = 1u << 24;

/// @brief OOM gate: the largest primitive count `DeserializeBvh` will ever allocate for.
inline constexpr std::uint32_t KSpatialMaxSerializedPrims = 1u << 24;

/// @brief OOM gate: the largest global-payload count `DeserializeBvh` will ever allocate for.
inline constexpr std::uint32_t KSpatialMaxSerializedGlobals = 1u << 20;

static_assert(KSpatialTraversalStackCapacity > KSpatialMaxGpuDepth,
	"the standard stack must hold one pending sibling per level of the deepest ACCEPTED tree");

static_assert(KSpatialPrimAabbBytesPerPrimitive == 2u * sizeof(FVec4),
	"one per-primitive AABB is exactly two std430 vec4s (Min then Max)");

// ── Value geometry ──────────────────────────────────────────────────────────────────────────────

/// @brief An axis-aligned bounding box (the ONLY geometric input a builder takes).
struct FSpatialAabb
{
	FVec3 Min{};
	FVec3 Max{};
};

/// @brief A ray (`TMin/TMax` are in `Direction` units, so a non-unit direction scales the distance).
struct FSpatialRay
{
	FVec3 Origin{};
	FVec3 Direction{ 0.0f, 0.0f, 1.0f };
	float TMin = 0.0f;
	float TMax = 1.0e30f;
};

/// @brief The exact nearest hit of a ray query (`bHit == false` means "nothing in `[TMin, TMax]`").
struct FSpatialHit
{
	std::uint32_t PrimitiveId = KSpatialInvalidIndex;
	float         Distance    = 1.0e30f;
	bool          bHit        = false;
};

/// @brief Optional pruning observability of a ray / frustum / sphere query (a test asserts it really pruned).
struct FSpatialQueryStats
{
	/// @brief Internal nodes whose two children were tested.
	std::uint32_t VisitedNodes = 0;

	/// @brief Child subtrees rejected as a whole (never descended into).
	std::uint32_t CulledSubtrees = 0;

	/// @brief Leaf-band primitives tested individually.
	std::uint32_t TestedPrimitives = 0;

	/// @brief How many pending nodes did NOT fit the 64-entry inline segment (a heap spill).
	///
	/// The dual-segment stack never DROPS a subtree, so this is an observability counter and not an
	/// error: it stays `0` for every tree these builders produce (`MaxDepth <= KSpatialMaxGpuDepth`), and
	/// only a foreign / hand-built deeper tree can make it move.
	std::uint32_t StackSpills = 0;

	/// @brief How many MISS LINKS the stackless walk actually followed (task SA-06 observability).
	///
	/// `QueryRayStackless` charges one per jump, so a test can prove the field is load-bearing ("the walk
	/// really hopped through the tree") instead of inferring it from a hit count. It stays `0` for every
	/// stack-based query, which is what makes the two paths distinguishable.
	std::uint32_t MissLinkJumps = 0;
};

// ── Global payloads (task SA-09) ─────────────────────────────────────────────────────────────

/// @brief One payload that lives NEXT TO the tree instead of inside it (a sky box, a 200 km terrain).
///
/// Why a side list: the tree's whole pruning value rests on the root AABB being tight. A box as large as
/// the world inside the tree makes `RootBounds` the world, so every query's very first slab test succeeds
/// and the root rejection (the single most valuable early-out in the mechanism) is gone. The payload is
/// therefore never binned, never sorted, never a node: every query tests it once, per query, in O(1) --
/// which is strictly cheaper than a tree that can no longer reject anything.
///
/// `PayloadId` is the caller's own identifier (a terrain component id, a material id, ...). It is reported
/// masked into the global id space, never as a bare primitive id, so a caller can never confuse the two.
struct FSpatialGlobalPayload
{
	/// @brief The bound the payload occupies in the same space as the tree's primitives.
	FSpatialAabb Bounds{};

	/// @brief The caller's id for this payload (the low 31 bits of every id a query answers).
	std::uint32_t PayloadId = 0;
};

static_assert(std::is_trivially_copyable_v<FSpatialGlobalPayload>,
	"a global payload crosses the DLL boundary and is serialized verbatim");

/// @brief `true` when `Id` is a `GlobalPayloads` answer rather than a tree primitive id.
[[nodiscard]] inline bool IsGlobalPayloadQueryId(std::uint32_t Id) noexcept
{
	return Id >= KSpatialGlobalPayloadIdBase;
}

/// @brief The index into `FSpatialBvh::GlobalPayloads` a query id refers to (garbage for a tree id).
[[nodiscard]] inline std::uint32_t GetGlobalPayloadIndex(std::uint32_t QueryId) noexcept
{
	return QueryId & KSpatialGlobalPayloadIdMask;
}

// `IsGlobalPayloadCandidate` / `AddGlobalPayload` / `ClearGlobalPayloads` are defined AFTER `FSpatialBvh`
// (below): they operate on the tree value, so they cannot precede it.

// ── Time-sliced build progress (task SA-04) ──────────────────────────────────────────────────

/// @brief Which stage of the incremental build a `ProgressStaticBvhBuild` call is sitting in.
///
/// Named `...PhaseType` like every other classification enum in the codebase (never `Kind`). The order is
/// the order the state machine walks: bounds -> split search (centroid bounds, three bin sweeps, cost
/// choice) -> stable partition -> node emission, then back up the explicit work stack.
enum class ESpatialBuildPhaseType : std::uint8_t
{
	/// @brief Nothing has been started (or the handle was already finalized / aborted).
	Idle = 0,
	/// @brief Scanning the AABB of the current work item's primitive range.
	RangeBounds = 1,
	/// @brief Scanning the AABB of the current range's CENTROIDS (the SAH domain).
	CentroidBounds = 2,
	/// @brief The 16-bin sweep of ONE axis (three passes, axis 0..2).
	AxisBins = 3,
	/// @brief Comparing the SAH costs (or taking the deterministic median fallback).
	ChooseSplit = 4,
	/// @brief The stable two-pass split of the primitive order.
	Partition = 5,
	/// @brief Reserving the preorder node slot and pushing its two children.
	EmitNode = 6,
	/// @brief Filling a node once both of its subtrees are complete.
	SealNode = 7,
	/// @brief The whole tree is built; `FinalizeStaticBvhBuild` may be called.
	Complete = 8,
};

/// @brief One `ProgressStaticBvhBuild` report (a value; the caller may print it or assert on it).
struct FSpatialBuildProgress
{
	/// @brief The stage the machine is in when the call returns.
	ESpatialBuildPhaseType Phase = ESpatialBuildPhaseType::Idle;

	/// @brief Work items (nodes sealed + elements binned/partitioned) processed by THIS call.
	std::uint32_t ProcessedThisCall = 0;

	/// @brief Wall-clock milliseconds THIS call spent (the number the 1 ms gate asserts against).
	double ElapsedMs = 0.0;

	/// @brief Internal nodes emitted so far (the preorder `Nodes.size()` of the partial tree).
	std::uint32_t EmittedNodes = 0;

	/// @brief Work items still queued on the explicit work stack (`0` once complete).
	std::uint32_t PendingItems = 0;

	/// @brief The primitive count of the tree being built.
	std::uint32_t TotalPrimitives = 0;

	/// @brief `true` once the tree is finished (`Phase == Complete`).
	bool bComplete = false;
};

/// @brief The configuration of the incremental dynamic tree's fat AABBs (task SA-07).
struct FSpatialFatAabbConfig
{
	/// @brief Per-axis padding as a fraction of that axis' extent (default `2%`, symmetric).
	float PaddingRatio = KSpatialFatPaddingRatio;

	/// @brief The floor of the padding, so a zero-extent box still has slack to move in.
	float MinMargin = KSpatialFatMinMargin;
};

static_assert(std::is_trivially_copyable_v<FSpatialFatAabbConfig>,
	"the fat-AABB configuration is passed by value across the DLL boundary");

/// @brief Observability of the incremental dynamic tree (every field is a plain counter).
struct FSpatialDynamicBvhStats
{
	/// @brief Inserted primitives since the tree was created.
	std::uint32_t Inserted = 0;
	/// @brief Removed primitives since the tree was created.
	std::uint32_t Removed = 0;
	/// @brief `DynamicUpdate` calls that really changed the exact bounds.
	std::uint32_t Updated = 0;
	/// @brief `DynamicUpdate` calls answered "still inside the FAT box": zero tree work, zero node upload.
	std::uint32_t SkippedByFatBounds = 0;
	/// @brief How many `DynamicUpdate` calls needed a re-insert (the exact box left its fat box).
	std::uint32_t Reinserted = 0;
	/// @brief Node rotations performed by the rebalance pass.
	std::uint32_t Rotations = 0;
	/// @brief Nodes currently allocated (the live 64 B slots, holes included).
	std::uint32_t AllocatedNodes = 0;
	/// @brief Nodes currently on the free list (reusable stable slots).
	std::uint32_t FreeNodes = 0;
	/// @brief Live primitives (inserted - removed).
	std::uint32_t LivePrimitives = 0;
	/// @brief The refreshed `MaxDepth` of the tree (what the GPU upload gate reads).
	std::uint32_t MaxDepth = 0;
	/// @brief Dirty 64 KB segments since the last upload.
	std::uint32_t DirtySegments = 0;
	/// @brief Dirty nodes since the last upload (finer than the segment count).
	std::uint32_t DirtyNodes = 0;
	/// @brief How many times the miss links had to be rebuilt (a topology change happened).
	std::uint32_t MissLinkRecomputes = 0;
};

static_assert(std::is_trivially_copyable_v<FSpatialDynamicBvhStats>,
	"the dynamic-tree statistics are copied out by value");

/// @brief One dirty 64 KB segment, trimmed to the sub-range of nodes that actually changed (task SA-08).
///
/// The trim is why a segment upload is not blindly 64 KB: a single changed node in the middle of a
/// segment uploads `64 B` of payload, not `65536 B`. The segment is the COALESCING unit (so the number of
/// `UploadBuffer` calls stays proportional to 64 KB chunks, never to nodes), the trim is the payload.
struct FSpatialDirtySegmentSpan
{
	/// @brief Which 64 KB segment (`FirstNode / KSpatialNodesPerDirtySegment`).
	std::uint32_t SegmentIndex = 0;
	/// @brief The first dirty node of that segment (inclusive).
	std::uint32_t FirstNode = 0;
	/// @brief The last dirty node of that segment (inclusive).
	std::uint32_t LastNode = 0;
};

/// @brief What one `UploadDirtyBvhSegmentsToGpu` call really pushed (`UploadedBytes` is the SA-08 metric).
struct FSpatialSegmentUploadStats
{
	/// @brief Dirty segments the call visited.
	std::uint32_t SegmentCount = 0;
	/// @brief Nodes whose 64 B body was uploaded.
	std::uint32_t NodeCount = 0;
	/// @brief Primitives whose exact 32 B AABB was uploaded.
	std::uint32_t PrimCount = 0;
	/// @brief Total bytes that reached the device in this call.
	std::uint64_t UploadedBytes = 0;
	/// @brief The byte size of the WHOLE upload (the denominator of the `<= 5%` gate).
	std::uint64_t FullUploadBytes = 0;
	/// @brief `true` when the call had to fall back to a full upload (first upload or a buffer growth).
	bool bFullUpload = false;
};

static_assert(std::is_trivially_copyable_v<FSpatialSegmentUploadStats>,
	"the upload report is copied out by value");


// ── The box / bin value algebra (SA-01 / SA-11) ─────────────────────────────────────────────
//
// These four helpers live in the PUBLIC header on purpose: they are the exact, numercally safe core the
// builders are made of, and the W0-4 acceptance test has to assert them directly (a NaN bin index and an
// empty box whose centroid is a NaN are both invisible to a query -- they answer "miss" and cull the whole
// scene -- so a test that only observes tree SHAPE cannot catch either one). Every builder calls these;
// no private copy exists, so the code the test grades IS the code the build runs.

/// @brief The empty (inverted) box: `Min = +FLT_MAX`, `Max = -FLT_MAX`, so `Union` of nothing stays empty.
///
/// The values are the FINITE extremes on purpose (task SA-11): with `+/-inf` the very natural
/// `Centroid()` of an empty box computes `(+inf) + (-inf)` = NaN, and a NaN bound is invisible to every
/// assertion in the chain (it does not crash, it answers "miss" and culls the whole scene). `+/-FLT_MAX`
/// keeps `Union` / `IsEmpty` / `SurfaceArea` semantics identical while every intermediate stays finite.
[[nodiscard]] inline FSpatialAabb EmptyAabb() noexcept
{
	const float Max = std::numeric_limits<float>::max();
	return FSpatialAabb{ FVec3{ Max, Max, Max }, FVec3{ -Max, -Max, -Max } };
}

/// @brief `true` when the box is the inverted / empty one (any axis inverted).
[[nodiscard]] inline bool IsEmptyAabb(const FSpatialAabb& Box) noexcept
{
	return Box.Min.X > Box.Max.X || Box.Min.Y > Box.Max.Y || Box.Min.Z > Box.Max.Z;
}

/// @brief The centre of a box; the EMPTY box answers `{0, 0, 0}` instead of a NaN (task SA-11).
///
/// The guard is not redundant with the finite `EmptyAabb`: a caller can hand this a box it built itself
/// (`{+inf, -inf}` is a common "no bounds yet" idiom), and `inf + (-inf)` would poison every bin the
/// centroid reaches. Zero is the value the UE `TAABB` empty box also produces (`AABB.h` `Center()`).
[[nodiscard]] inline FVec3 Centroid(const FSpatialAabb& Box) noexcept
{
	if (IsEmptyAabb(Box))
	{
		return FVec3{};
	}
	return FVec3{ (Box.Min.X + Box.Max.X) * 0.5f, (Box.Min.Y + Box.Max.Y) * 0.5f,
		(Box.Min.Z + Box.Max.Z) * 0.5f };
}

/// @brief THE one SAH bin index (task SA-01): no float -> unsigned conversion can be undefined here.
///
/// `(Value - Origin) * Scale` is evaluated in `float` and converted only after it is PROVEN to be inside
/// `[0, BinCount)`:
///   - `!(Norm > 0.0f)` is deliberately the negated positive test: it is true for a negative value, for
///     `-0.0f` AND for a `NaN` (every comparison against a NaN is false). All three then land in bin 0
///     instead of reaching a conversion whose result is undefined.
///   - the upper bound is clamped in the FLOAT domain (`>= BinCount` -> `BinCount - 1`) so the
///     conversion itself is always defined.
/// The binned sweep and the STABLE partition call this same function, which is what guarantees they
/// agree on which side of the split a primitive belongs to.
[[nodiscard]] inline std::uint32_t ComputeSahBin(float Value, float Origin, float Scale,
	std::uint32_t BinCount) noexcept
{
	if (BinCount == 0u)
	{
		return 0u;
	}
	const float Norm = (Value - Origin) * Scale;
	if (!(Norm > 0.0f))
	{
		return 0u;
	}
	if (Norm >= static_cast<float>(BinCount))
	{
		return BinCount - 1u;
	}
	return static_cast<std::uint32_t>(Norm);
}

// ── Traversal order ───────────────────────────────────────────────────────────────────────────

/// @brief Which order a ray traversal pushes the two children of a node it just admitted.
///
/// `NearFirst` is the ONLY order production code uses: both child AABBs are tested in the same step and
/// the FARTHER one is pushed first, so the NEARER subtree is popped first (this is the UE 5.6
/// `Chaos/AABBTree.h:3158-3170` discipline, and it is what makes early-out pruning pay off).
///
/// `BuildOrder` is the A/B baseline the pruning-regression test needs: it pushes left then right exactly
/// like the pre-W0-4 traversal did, so "near-first visits >= 25% fewer nodes" is an assertion a test can
/// make against the SAME tree instead of against a copy of the old algorithm.
///
/// @note Named `...Type` (never `Kind`) like every other classification enum in the codebase.
enum class ESpatialTraversalOrderType : std::uint8_t
{
	/// @brief Test both children, push far-then-near (production).
	NearFirst = 0,
	/// @brief Push left-then-right in build order (the pre-W0-4 behaviour, kept as the A/B baseline).
	BuildOrder = 1,
};

// ── The 64-byte node ───────────────────────────────────────────────────────────────────────────

/// @brief 64-byte cache-line aligned BVH2 node with INLINED child AABBs + stackless `MissLink`.
///
/// Layout (std430, exact 64 B == 1 GPU cache line, identical to `SpatialBvhNode` in the GLSL snippet):
///   vec4 LeftMin_LeftChild    (xyz = left child AABB min,  w = floatBitsToUint: left child index, or
///                              the first `PrimIndices` slot when `LeftLeafCount > 0`)
///   vec4 LeftMax_RightChild   (xyz = left child AABB max,  w = floatBitsToUint: right child index ...)
///   vec4 RightMin_LeafCounts  (xyz = right child AABB min, w = bitfield: bits 0..15 = left leaf count,
///                              bits 16..31 = right leaf count; a count of 0 means "internal node")
///   vec4 RightMax_MissLink    (xyz = right child AABB max, w = floatBitsToUint: DFS preorder skip node
///                              index, `0xFFFFFFFF` = the end of the tree)
///
/// Why the indices ride in the `w` channel of a `vec4` as a BIT PATTERN: an `FVec3` + a `uint32` is
/// exactly 16 B, and std430 has no padding decision to make; storing the index as a float NUMBER would
/// lose `0xFFFFFFFF` (it rounds to 2^32 and reads back as 0 -- the root node).
struct alignas(16) FSpatialBvhNode
{
	FVec3         LeftMin{};
	std::uint32_t LeftChild = KSpatialInvalidIndex;
	FVec3         LeftMax{};
	std::uint32_t RightChild = KSpatialInvalidIndex;
	FVec3         RightMin{};
	std::uint32_t LeafCounts = 0;
	FVec3         RightMax{};
	std::uint32_t MissLink = KSpatialInvalidIndex;
};

static_assert(sizeof(FSpatialBvhNode) == 64 && std::is_trivially_copyable_v<FSpatialBvhNode>,
	"A BvhNode IS one GPU cache line: it is uploaded verbatim and read by `SpatialBvhNode` in the GLSL "
	"snippet, so any padding breaks every AABB silently");
static_assert(offsetof(FSpatialBvhNode, LeafCounts) == 44,
	"the leaf-count bitfield sits at byte 44 in the GLSL `SpatialBvhNode` too");
static_assert(offsetof(FSpatialBvhNode, MissLink) == 60,
	"the miss link sits at byte 60 in the GLSL `SpatialBvhNode` too");

/// @brief The whole tree: the node array plus the primitive permutation it addresses.
///
/// `LeafBounds` is indexed by NODE (size == `Nodes.size()`) and holds that node's SUBTREE bounds, which
/// is what makes the in-place refit possible: `RefitBvh` walks the nodes in REVERSE preorder (children
/// always have a larger index than their parent), so a child's entry is already final when its parent
/// reads it. `PrimBounds` mirrors the builder input so a refit can recompute a leaf band from its own
/// primitives without the caller re-supplying every bound.
struct FSpatialBvh
{
	/// @brief The internal nodes, in DFS PREORDER (index 0 is the root).
	std::vector<FSpatialBvhNode> Nodes;

	/// @brief The primitive permutation every leaf band indexes (`[FirstPrim, FirstPrim + Count)`).
	std::vector<std::uint32_t> PrimIndices;

	/// @brief Per node: its parent node index (`KSpatialInvalidIndex` for the root).
	std::vector<std::uint32_t> ParentNode;

	/// @brief Per node: the AABB of that node's whole subtree (refit reads/writes it).
	std::vector<FSpatialAabb> LeafBounds;

	/// @brief Per primitive: the bound the tree was built (and last refitted) from.
	std::vector<FSpatialAabb> PrimBounds;

	/// @brief The AABB of every primitive (`== LeafBounds[0]` once built).
	FSpatialAabb RootBounds{};

	/// @brief The TRUE depth of the deepest internal node (the root is depth `0`; `0` for a leaf-only tree).
	///
	/// Recorded by the builders (SA-02) so a consumer -- and the GPU upload gate -- can answer "does the
	/// standard 64-slot traversal stack cover this tree?" without walking it again. `RefitBvh` never
	/// changes it, because a refit never changes the topology.
	std::uint32_t MaxDepth = 0;

	// ── Wave 2 / W2-3 additions (APPENDED: every field above keeps its offset) ────────────────

	/// @brief The boxes that are deliberately NOT in the tree (sky, terrain, level-sized triggers).
	///
	/// Every query of this service tests this list once in `O(GlobalPayloads.size())` and merges the
	/// answers into its output, so "a query sees the whole world" holds while `RootBounds` stays tight
	/// (see `KSpatialGlobalPayloadIdBase` for how the two id spaces are told apart).
	std::vector<FSpatialGlobalPayload> GlobalPayloads;

	/// @brief `true` when `Nodes` is a STABLE-SLOT array instead of a DFS-preorder one (a dynamic tree).
	///
	/// The distinction matters for exactly one thing: `RefitBvh` walks the node array BACKWARDS and
	/// assumes `index(child) > index(parent)`, which only holds for the preorder layout the builders
	/// emit. A dynamic tree keeps its slots stable (that is what makes an incremental insert cheap), so it
	/// reports `true` here and `RefitBvh` REFUSES it loudly instead of silently computing wrong bounds.
	/// Everything else -- the 64 B layout, every query, the miss links, the GPU upload -- is layout
	/// agnostic and works identically for both.
	bool bStableSlotLayout = false;

	/// @brief `true` when the tree may be queried (at least one node and one primitive).
	[[nodiscard]] bool IsValid() const noexcept { return !Nodes.empty() && !PrimIndices.empty(); }

	/// @brief How many primitives the tree addresses.
	[[nodiscard]] std::uint32_t GetPrimCount() const noexcept
	{
		return static_cast<std::uint32_t>(PrimIndices.size());
	}

	/// @brief How many internal nodes the tree owns (`64 B` each on the GPU).
	[[nodiscard]] std::uint32_t GetNodeCount() const noexcept
	{
		return static_cast<std::uint32_t>(Nodes.size());
	}

	/// @brief How many global payloads bypass the tree.
	[[nodiscard]] std::uint32_t GetGlobalPayloadCount() const noexcept
	{
		return static_cast<std::uint32_t>(GlobalPayloads.size());
	}

	/// @brief The deepest internal node's depth (`0` for the root or for a leaf-only tree).
	[[nodiscard]] std::uint32_t GetMaxDepth() const noexcept { return MaxDepth; }

	/// @brief `true` when the standard GPU traversal stack can hold this tree (`MaxDepth <= 60`).
	[[nodiscard]] bool IsGpuTraversable() const noexcept { return MaxDepth <= KSpatialMaxGpuDepth; }

	/// @brief Drops every array (a caller rebuilding into the same object reuses the capacity).
	void Clear() noexcept
	{
		Nodes.clear();
		PrimIndices.clear();
		ParentNode.clear();
		LeafBounds.clear();
		PrimBounds.clear();
		GlobalPayloads.clear();
		RootBounds         = FSpatialAabb{};
		MaxDepth           = 0;
		bStableSlotLayout  = false;
	}
};

// ── Global payload helpers (declared above, defined here: they take the tree value) ──────────

/// @brief `true` when the box is large enough that it belongs in `GlobalPayloads` (a heuristic).
[[nodiscard]] inline bool IsGlobalPayloadCandidate(const FSpatialAabb& Box, float MaxExtent) noexcept
{
	if (IsEmptyAabb(Box))
	{
		return false;
	}
	const float ExtentX = Box.Max.X - Box.Min.X;
	const float ExtentY = Box.Max.Y - Box.Min.Y;
	const float ExtentZ = Box.Max.Z - Box.Min.Z;
	return ExtentX > MaxExtent || ExtentY > MaxExtent || ExtentZ > MaxExtent;
}

/// @brief Appends one payload to the tree's bypass list (the tree itself is NOT modified).
///
/// The ID is the caller's; the ANSWER id a query reports is `KSpatialGlobalPayloadIdBase | index`, so the
/// list is an id space of its own and a caller that wants "the payload I registered" reads
/// `GlobalPayloads[GetGlobalPayloadIndex(Answer)].PayloadId`.
inline void AddGlobalPayload(FSpatialBvh& Bvh, const FSpatialAabb& Bounds, std::uint32_t PayloadId)
{
	FSpatialGlobalPayload Payload;
	Payload.Bounds    = Bounds;
	Payload.PayloadId = PayloadId & KSpatialGlobalPayloadIdMask;
	Bvh.GlobalPayloads.push_back(Payload);
}

/// @brief Empties the bypass list (the tree keeps every node and primitive it had).
inline void ClearGlobalPayloads(FSpatialBvh& Bvh) noexcept
{
	Bvh.GlobalPayloads.clear();
}

/// @brief The union of the tree's own bounds and every global payload's (the "whole world" bound).
[[nodiscard]] inline FSpatialAabb GetCombinedBounds(const FSpatialBvh& Bvh) noexcept
{
	FSpatialAabb Result = Bvh.RootBounds;
	for (const FSpatialGlobalPayload& Payload : Bvh.GlobalPayloads)
	{
		Result.Min.X = (std::min)(Result.Min.X, Payload.Bounds.Min.X);
		Result.Min.Y = (std::min)(Result.Min.Y, Payload.Bounds.Min.Y);
		Result.Min.Z = (std::min)(Result.Min.Z, Payload.Bounds.Min.Z);
		Result.Max.X = (std::max)(Result.Max.X, Payload.Bounds.Max.X);
		Result.Max.Y = (std::max)(Result.Max.Y, Payload.Bounds.Max.Y);
		Result.Max.Z = (std::max)(Result.Max.Z, Payload.Bounds.Max.Z);
	}
	return Result;
}


static_assert(std::is_trivially_copyable_v<FSpatialAabb> && std::is_trivially_copyable_v<FSpatialRay>
		&& std::is_trivially_copyable_v<FSpatialHit> && std::is_trivially_copyable_v<FSpatialQueryStats>,
	"Every value that crosses the DLL boundary must stay trivially copyable");

// ── The GPU mirror ─────────────────────────────────────────────────────────────────────────────

/// @brief One primitive's EXACT AABB, as the GPU reads it (`2 x vec4`, 32 B, std430, 16 B aligned).
///
/// `Min.xyz` / `Max.xyz` are the primitive's own bounds; `w` is padding that keeps the stride 32 B so a
/// `readonly buffer` of `vec4` can index it as `uBvhPrimAabbs[Primitive * 2 + 0 / 1]`. Nothing is
/// quantized: `SpatialBvhRayQueryExact` must answer the SAME distance the CPU `QueryRay` answers, and
/// any lossy encoding would re-introduce the CPU/GPU divergence this buffer exists to remove.
struct alignas(16) FSpatialPrimAabbGpu
{
	FVec4 Min{}; ///< xyz = `PrimBounds[p].Min`, w = unused padding.
	FVec4 Max{}; ///< xyz = `PrimBounds[p].Max`, w = unused padding.
};

static_assert(sizeof(FSpatialPrimAabbGpu) == KSpatialPrimAabbBytesPerPrimitive
		&& std::is_trivially_copyable_v<FSpatialPrimAabbGpu>,
	"the per-primitive AABB is uploaded verbatim and re-read as two std430 vec4s");

/// @brief The device mirror of one `FSpatialBvh` (the handle bundle `UploadBvhToGpu` produces).
///
/// Why a bundle instead of three loose handles: the CAPABILITY of the uploaded tree (`bHasExactPrimAabbs`
/// / `bSupportsExactGpuRay`), the counts it was built from and the depth it will traverse at are all
/// properties of the upload, and a consumer that receives three handles cannot prove any of them. The
/// struct is trivially copyable, so it crosses a DLL boundary like every other value here.
///
/// The three buffers map onto the GLSL snippet's Set 0 storage slots:
///   | field             | GLSL binding | SSBO slot | content                      |
///   |-------------------|--------------|-----------|------------------------------|
///   | `NodeBuffer`      | 12           | 0         | `FSpatialBvhNode[]` (64 B)   |
///   | `PrimBuffer`      | 13           | 1         | `uint PrimIndices[]` (4 B)   |
///   | `PrimAabbBuffer`  | 14           | 2         | `FSpatialPrimAabbGpu[]` (32 B)|
struct FSpatialGpuBvh
{
	/// @brief `Nodes` on the device (64 B per node).
	FRHIBufferHandle NodeBuffer{};
	/// @brief `PrimIndices` on the device (4 B per slot).
	FRHIBufferHandle PrimBuffer{};
	/// @brief The optional exact per-primitive AABBs (32 B per primitive); empty when not uploaded.
	FRHIBufferHandle PrimAabbBuffer{};

	/// @brief How many 64 B nodes `NodeBuffer` holds.
	std::uint32_t NodeCount = 0;
	/// @brief How many primitive indices `PrimBuffer` holds.
	std::uint32_t PrimCount = 0;
	/// @brief The tree's `FSpatialBvh::MaxDepth` at upload time (the depth the GPU will traverse at).
	std::uint32_t MaxDepth = 0;

	/// @brief `true` when `PrimAabbBuffer` holds one exact AABB per primitive.
	bool bHasExactPrimAabbs = false;
	/// @brief `true` when `SpatialBvhRayQueryExact` can answer on this upload.
	///
	/// Kept equal to `bHasExactPrimAabbs` (the data is what the query needs) but named separately: the
	/// first bit describes the RESIDENT DATA, the second the QUERY the consumer may issue. A future
	/// compressed upload could fill the data and still refuse the query, and a consumer that only tests
	/// one of them would then silently take the conservative path.
	bool bSupportsExactGpuRay = false;

	/// @brief `true` when the two mandatory buffers are resident and consistent with the counts.
	[[nodiscard]] bool IsValid() const noexcept
	{
		return NodeBuffer.IsValid() && PrimBuffer.IsValid() && NodeCount > 0u && PrimCount > 0u;
	}

	/// @brief `true` when the exact per-primitive AABBs are resident AND the query is offered.
	[[nodiscard]] bool HasExactPrimAabbs() const noexcept
	{
		return bHasExactPrimAabbs && PrimAabbBuffer.IsValid() && PrimCount > 0u;
	}

	/// @brief `true` when a consumer may call `SpatialBvhRayQueryExact` against this upload.
	[[nodiscard]] bool SupportsExactGpuRay() const noexcept
	{
		return bSupportsExactGpuRay && HasExactPrimAabbs();
	}

	/// @brief Forgets the handles WITHOUT destroying them (the caller keeps ownership on a failed upload).
	void Reset() noexcept
	{
		NodeBuffer           = FRHIBufferHandle{};
		PrimBuffer           = FRHIBufferHandle{};
		PrimAabbBuffer       = FRHIBufferHandle{};
		NodeCount            = 0;
		PrimCount            = 0;
		MaxDepth             = 0;
		bHasExactPrimAabbs   = false;
		bSupportsExactGpuRay = false;
	}
};

static_assert(std::is_trivially_copyable_v<FSpatialGpuBvh> && sizeof(FSpatialGpuBvh) <= 48,
	"the GPU handle bundle must stay a small trivially-copyable value (three 8 B handles + counts)");

// ── The service ────────────────────────────────────────────────────────────────────────────────

/// @brief The spatial-acceleration mechanism (implemented by the anonymous `SpatialAccel.dll` plugin).
///
/// Threading contract: the BUILDERS and `UploadBvhToGpu` / `DestroyGpuBvh` touch device / heap state and
/// belong to one owner thread (a frame boundary or a load step). The QUERIES are const, allocation-free
/// (apart from the output vector a caller already owns and the pathological heap spill documented on
/// `FSpatialQueryStats::StackSpills`) and safe to call concurrently on a tree that is not being mutated.
class ISpatialAccelService
{
public:
	virtual ~ISpatialAccelService() = default;

	/// @brief Builds a STATIC tree with the 16-bin SAH heuristic (leaves of at most 4 primitives).
	///
	/// Use it for a BLAS that is built once and queried many times: SAH produces the tightest tree, at
	/// the cost of a full sort-and-bin pass over the primitives. The bin index comes from the one
	/// `ComputeSahBin` entry point (no float -> unsigned conversion can be UB), and an axis whose centroid
	/// extent is `<= 1e-3` is never binned (a deterministic median split is used instead).
	/// @param Bounds One AABB per primitive (its index is the id every query answers).
	/// @param OutBvh  Rebuilt in place (its capacity is reused, nothing is leaked).
	/// @return `false` for an empty input (the output is cleared).
	virtual bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) = 0;

	/// @brief Builds a DYNAMIC tree from 30-bit Morton codes (one primitive per leaf).
	///
	/// The linear-BVH trade: a radix sort of the Morton codes instead of a binned SAH, which is what makes
	/// a per-frame TLAS rebuild affordable at 10^5 instances. The tree is still exact for every query --
	/// only its quality is lower than SAH's. A degenerate Morton distribution (`KMaxLbvhDepth = 48`
	/// reached) falls back to a deterministic median split instead of recursing once per primitive.
	/// @return `false` for an empty input (the output is cleared).
	virtual bool BuildDynamicLBVH(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) = 0;

	/// @brief Refits the tree IN PLACE from `Bvh.PrimBounds` (O(N), zero allocation, same node count).
	///
	/// Nothing about the topology changes: only the inlined child AABBs (and `LeafBounds`) are recomputed
	/// bottom-up, which is exactly what an object that moved needs. A caller that already has the new
	/// bounds appends them first (`PrimBounds.assign(...)`) or uses the overload below.
	virtual bool RefitBvh(FSpatialBvh& Bvh) = 0;

	/// @brief Refits the tree from a fresh bound array (same element count as when it was built).
	///
	/// @return `false` when the count disagrees with the tree (a refit can never change the topology).
	virtual bool RefitBvh(FSpatialBvh& Bvh, std::span<const FSpatialAabb> UpdatedPrimBounds) = 0;

	/// @brief Exact nearest-hit ray query (near-first traversal, deterministic tie-break by prim id).
	///
	/// `Distance` is in `Ray.Direction` units (a unit direction makes it world metres).
	virtual bool QueryRay(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit) const = 0;

	/// @brief Exact frustum query: every primitive whose AABB is inside ALL six planes.
	///
	/// Plane convention (the one every `Frustum` test in the engine uses): `dot(Point, xyz) + w >= 0` is
	/// inside. Whole subtrees outside ONE plane are rejected without descending (`CulledSubtrees`).
	/// @param OutPrimitiveIds Sorted ascending (a set comparison is then a plain equality).
	virtual bool QueryFrustum(const FSpatialBvh& Bvh, std::span<const FVec4> Planes,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats = nullptr) const = 0;

	/// @brief Exact sphere-overlap query (`distance(center, AABB) <= radius`).
	virtual bool QuerySphere(const FSpatialBvh& Bvh, const FVec3& Center, float Radius,
		std::vector<std::uint32_t>& OutPrimitiveIds, FSpatialQueryStats* OutStats = nullptr) const = 0;

	/// @brief Uploads `Bvh` into two device buffers, creating or REUSING them (the CULL-ONLY path).
	///
	/// `InOutNodeBuffer` receives `Nodes` (64 B each), `InOutPrimBuffer` receives `PrimIndices` (4 B each).
	/// Both are `Storage | TransferDst` and `GpuOnly`; a buffer that is already large enough is reused
	/// (the upload is a delta in the allocator's sense, never a per-frame re-create).
	///
	/// @note This overload uploads NO per-primitive AABBs, so `SpatialBvhRayQueryExact` is NOT available
	///       on the result -- a cull-only consumer (the `GPUDriven` TLAS is one) wants exactly that. Use
	///       the `FSpatialGpuBvh` overload below when the GPU must answer an EXACT ray.
	/// @note The buffers this call retires go through the RHI's deferred-destroy queue: a create that
	///       fails leaves the caller's handle UNTOUCHED and the previous one alive (SA-12).
	/// @return `false` when the device rejected a creation / upload (both handles are then left untouched)
	///         or when the tree is too deep for the GPU traversal stack (`MaxDepth > 60`).
	virtual bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh,
		FRHIBufferHandle& InOutNodeBuffer, FRHIBufferHandle& InOutPrimBuffer) = 0;

	/// @brief Destroys the pair `UploadBvhToGpu` produced (idempotent, `nullptr`-safe).
	///
	/// The handles are pushed to the RHI's deferred-destroy queue (three epochs of slack) instead of being
	/// freed under a possibly in-flight submission, and both are cleared.
	virtual void DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer,
		FRHIBufferHandle& PrimBuffer) = 0;

	// ── Appended ABI (Wave 0 / W0-4) ─────────────────────────────────────────────────────────
	//
	// Every method below is APPENDED to the end of the interface on purpose: inserting one earlier would
	// move the vtable slot of every method after it, and a plugin already built against this header
	// would dispatch into the wrong body. Nothing above changed signature or order.

	/// @brief Ray query WITH pruning observability and an explicit traversal order.
	///
	/// `OutStats->VisitedNodes` counts the internal nodes actually admitted, which is the number the
	/// pruning regression asserts against (`NearFirst` must visit at least 25% fewer nodes than
	/// `BuildOrder` on the same tree).
	/// @param OutStats Optional (`nullptr` is allowed: the query is then identical to `QueryRay`).
	/// @param Order    `NearFirst` for every production path; `BuildOrder` only exists as the A/B baseline.
	virtual bool QueryRayEx(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
		FSpatialQueryStats* OutStats, ESpatialTraversalOrderType Order) const = 0;

	/// @brief Uploads the tree AND (optionally) the exact per-primitive AABBs into a handle bundle.
	///
	/// @param InOutGpu                 Created / reused in place; on `false` its handles are unchanged.
	/// @param bUploadExactPrimAabbs    `true` also builds the 32 B/primitive buffer, which is what makes
	///                                 `SpatialBvhRayQueryExact` answer identically to `QueryRay`.
	/// @return `false` when the tree is empty, too deep (`MaxDepth > 60`, counted in the `Diag`
	///         `StackOverflow` counter with ONE throttled warning) or when the device rejected a buffer.
	virtual bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh, FSpatialGpuBvh& InOutGpu,
		bool bUploadExactPrimAabbs) = 0;

	/// @brief Destroys the bundle `UploadBvhToGpu` produced (deferred, idempotent) and resets it.
	virtual void DestroyGpuBvh(IRHI& Device, FSpatialGpuBvh& InOutGpu) = 0;

	/// @brief Capability bit: can this build produce exact per-primitive AABBs for `Bvh`?
	///
	/// `true` for every non-empty tree (the CPU always holds `PrimBounds`); it exists so a consumer can
	/// branch on the CAPABILITY instead of on "did I remember to pass `bUploadExactPrimAabbs`", which is
	/// the kind of assumption that silently degrades to the conservative GPU path.
	[[nodiscard]] virtual bool HasExactPrimAabbs(const FSpatialBvh& Bvh) const noexcept = 0;

	/// @brief How many device buffers are waiting for their deferred-destroy epoch gate.
	///
	/// The "0 leaked handles" assertion reads this after a teardown: it is `0` once every retired buffer
	/// has passed its gate (or after `Shutdown` flushed the queue).
	[[nodiscard]] virtual std::uint32_t GetPendingDestroyCount() const noexcept = 0;

	/// @brief Releases every buffer this service retired, before the DEVICE is torn down.
	///
	/// `DestroyGpuBvh` only ENQUEUES its handles: the submission that last read them may still be in
	/// flight. A consumer that is finished with the service must call this while the `IRHI` is still
	/// alive, otherwise the module's own unload runs after `ShutdownDevice` and its `Vk*` objects are
	/// reclaimed by the device leak reclaimer (the "3 leaked GPU resource handle(s)" symptom). Waits idle
	/// once, then drains the whole queue; idempotent, so the module unload calls it again harmlessly.
	virtual void Shutdown() = 0;

	// ── Wave 2 / Task W2-3 ABI (APPENDED at the END of the virtual table) ────────────────────
	//
	// Every method below is appended AFTER the last Wave-0 virtual on purpose: inserting one earlier
	// would move the vtable slot of every method after it and a plugin already built against this header
	// would dispatch into the wrong body. They are pure virtual (the DLL is the only implementer) so a
	// missing override is a compile error instead of a silent "capability that does nothing".

	/// @brief Starts a TIME-SLICED static build; the returned handle is used by the two calls below.
	///
	/// Task SA-04. Ported from UE 5.6: `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/
	/// AABBTree.h:3395-3431` (`eTimeSlicePhase` + the `FWorkSnapshot` pool) and `:3549-3716`
	/// (`SplitNode`'s resumable loop). The recursion became an EXPLICIT work stack, so a call can stop
	/// anywhere and resume at exactly the same element.
	///
	/// @param Bounds     One AABB per primitive. COPIED into the build (the caller's span may die).
	/// @param OutBuild   Receives the handle (`0` on failure -- the reserved "no build" id).
	/// @return `false` for an empty input, a non-finite bound, or when the build pool is full.
	/// @note The result is BYTE-IDENTICAL to `BuildStaticBvh` on the same input: slicing changes WHEN the
	///       work happens, never WHAT it computes.
	virtual bool BeginStaticBvhBuildAsync(std::span<const FSpatialAabb> Bounds,
		std::uint32_t& OutBuild) = 0;

	/// @brief Runs at most `BudgetMs` of the build and reports where it stopped.
	///
	/// The clock is read once every `KSpatialTimeSliceNodesPerClockCheck` (`250`) work items -- a clock
	/// read per element would cost more than the work it bounds -- so a slice may overshoot by the cost
	/// of one 250-element chunk, never by the cost of the whole tree.
	/// @param BudgetMs `<= 0` means "no limit" (drive the build to completion in this one call).
	/// @return `false` only for an unknown handle; an honest "ran out of budget" answer is `true` with
	///         `OutProgress.bComplete == false`.
	virtual bool ProgressStaticBvhBuild(std::uint32_t Build, double BudgetMs,
		FSpatialBuildProgress& OutProgress) = 0;

	/// @brief Moves the finished tree out of the build handle and releases the handle.
	///
	/// @return `false` when the build is not `Complete` yet (the handle stays valid, nothing is lost) or
	///         when the handle is unknown.
	virtual bool FinalizeStaticBvhBuild(std::uint32_t Build, FSpatialBvh& OutBvh) = 0;

	/// @brief Drops a build (idempotent; an unknown handle is a no-op).
	virtual void AbortStaticBvhBuild(std::uint32_t Build) = 0;

	/// @brief Attaches the HOST's single `FTaskSystem` for the parallel bin / partition slices (SA-04).
	///
	/// Optional and detachable (`nullptr`). Contract: never a private thread pool. `Tasks` must outlive
	/// the attachment; the builder only ever calls `AddTask` + `Wait`, from the thread that calls
	/// `ProgressStaticBvhBuild` (which is the submission-thread contract `FTaskSystem` already has).
	///
	/// Determinism is NOT traded for speed: each slice writes its own private buffer and the partial
	/// results are merged in SLICE INDEX order, which is why a parallel build `memcmp`s equal to a serial
	/// one. Without a task system -- or before its first `Advance` -- every slice falls back to serial.
	virtual void SetTaskSystem(FTaskSystem* Tasks) noexcept = 0;

	/// @brief Creates an INCREMENTAL dynamic tree and returns its handle (`0` on failure).
	///
	/// Task SA-07 / SA-08. The tree keeps STABLE node slots (a free list recycles them), stores a FAT AABB
	/// per slot (`FSpatialFatAabbConfig`) and rebalances by rotation on every structural insert, so a
	/// long-running simulation does not drift into a list. `Bounds` is inserted in order, so the same
	/// input always produces the same slots.
	virtual std::uint32_t CreateDynamicBvh(std::span<const FSpatialAabb> Bounds,
		const FSpatialFatAabbConfig& Config) = 0;

	/// @brief Destroys a dynamic tree (idempotent; an unknown handle is a no-op).
	virtual void DestroyDynamicBvh(std::uint32_t DynamicBvh) = 0;

	/// @brief Inserts one primitive and answers its stable id (`KSpatialInvalidIndex` on failure).
	virtual std::uint32_t DynamicInsert(std::uint32_t DynamicBvh, const FSpatialAabb& Bounds) = 0;

	/// @brief Moves one primitive, skipping EVERYTHING when the new box is still inside its fat box.
	///
	/// `false` has two meanings, both non-error and both observable through `GetDynamicBvhStats`:
	///   - the primitive is not live (an id that was never inserted, or one already removed);
	///   - the new box is still contained by the fat box, which is the `0 structure change / 0 node
	///     upload` fast path (`SkippedByFatBounds`) rather than a refusal.
	/// The EXACT bounds are updated in both cases, so an exact query (CPU or GPU) never answers a stale
	/// position; only the tree structure and the node upload are skipped.
	virtual bool DynamicUpdate(std::uint32_t DynamicBvh, std::uint32_t Primitive,
		const FSpatialAabb& Bounds) = 0;

	/// @brief Removes one primitive (sibling promotion + ancestor refit + slot recycle).
	virtual bool DynamicRemove(std::uint32_t DynamicBvh, std::uint32_t Primitive) = 0;

	/// @brief The live tree of a dynamic handle, or `nullptr` for an unknown handle.
	///
	/// The accessor REFRESHES what an incremental edit can leave behind (`MissLink`, `MaxDepth`), so the
	/// returned view is immediately queryable by every query of this service -- including the stackless
	/// one -- and safe to upload. The reference is owned by the handle: it dies with `DestroyDynamicBvh`.
	virtual const FSpatialBvh* GetDynamicBvhTree(std::uint32_t DynamicBvh) const = 0;

	/// @brief A value snapshot of the dynamic tree's counters.
	virtual FSpatialDynamicBvhStats GetDynamicBvhStats(std::uint32_t DynamicBvh) const = 0;

	/// @brief How many 64 KB node segments are dirty since the last upload.
	virtual std::uint32_t GetDirtySegmentCount(std::uint32_t DynamicBvh) const = 0;

	/// @brief Uploads ONLY the dirty 64 KB node segments of a dynamic tree (task SA-04 / SA-08).
	///
	/// A full upload is issued when the bundle has no buffer yet, when the buffer must GROW, or when
	/// `bForceFullUpload` is set; otherwise each dirty segment is trimmed to the span of nodes that
	/// actually changed and uploaded at its own device offset, so a frame in which 1% of the objects moved
	/// pays for the nodes those moves touched -- and a frame in which every move stayed inside its fat box
	/// pays for NOTHING.
	/// @param OutStats `nullptr` is allowed; the counters (`UploadedBytes`, `FullUploadBytes`) are what the
	///                 `<= 5%` acceptance gate reads.
	virtual bool UploadDirtyBvhSegmentsToGpu(IRHI& Device, std::uint32_t DynamicBvh,
		FSpatialGpuBvh& InOutGpu, bool bUploadExactPrimAabbs, bool bForceFullUpload,
		FSpatialSegmentUploadStats* OutStats) = 0;

	/// @brief Exact swept query: the ray against every box grown by `HalfExtents` (Minkowski sum).
	///
	/// Task SA-10. The answer is the FIRST touch of the swept volume (the classic `sweep` of a broadphase),
	/// computed by slab-testing `min - half` / `max + half`, which is the same test UE's Chaos uses
	/// (`AABBTree.h:194-204`, `SweepBounds`). `MaxDist` is in `Direction` units, like every other distance
	/// of this service, and a non-unit direction scales it.
	/// @param OutStats Optional pruning observability (`nullptr` is allowed).
	virtual bool QuerySweep(const FSpatialBvh& Bvh, const FVec3& BoxHalfExtents, const FVec3& RayOrigin,
		const FVec3& RayDir, float MaxDist, FSpatialHit& OutHit,
		FSpatialQueryStats* OutStats) const = 0;

	/// @brief Every overlapping primitive pair of two trees, or of ONE tree with itself.
	///
	/// Task SA-10 (physics broadphase main path). Output is a flat `(first, second)` id array --
	/// `OutPairs.size()` is always EVEN -- where every pair is `(min(a, b), max(a, b))`, sorted ascending
	/// and de-duplicated, so two runs on the same input produce byte-identical output and a test can
	/// compare it with `==` instead of with a set.
	///
	/// `&BvhA == &BvhB` (or passing the same object twice) is the SELF-INTERSECTION case: each unordered
	/// pair is reported exactly ONCE (`a < b`), never twice as `(a, b)` and `(b, a)`.
	/// @param bIncludeGlobalPayloads `false` by default: a sky box overlaps every primitive, so pairing it
	///        would answer `N` pairs that no broadphase can use. The flag exists for a caller that really
	///        wants them.
	virtual bool QueryPairs(const FSpatialBvh& BvhA, const FSpatialBvh& BvhB,
		std::vector<std::uint32_t>& OutPairs, bool bIncludeGlobalPayloads) const = 0;

	/// @brief The STACKLESS exact ray query: consumes `MissLink`, uses 0 bytes of traversal stack.
	///
	/// Task SA-06. The dual-segment stack (`FTraversalStack`) and the GLSL 64-slot array are gone from this
	/// path entirely: when both children of a node are handled, the walk jumps to the node's `MissLink`
	/// (the DFS successor of its whole subtree), so a tree of ANY depth traverses without a single pending
	/// entry -- `StackSpills` cannot move and no overflow exists to report.
	///
	/// The answer is the SAME primitive and the SAME distance `QueryRay` answers (the walks differ only in
	/// visit ORDER, and the pruning test is strict, so the set of admissible leaves is identical);
	/// `FSpatialQueryStats::MissLinkJumps` counts the jumps so a test can prove the link is load-bearing.
	virtual bool QueryRayStackless(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
		FSpatialQueryStats* OutStats) const = 0;

	/// @brief Structural validation: every `MissLink` is the DFS successor it claims to be.
	///
	/// Proves the SA-06 contract on ANY tree (built, loaded, or incrementally maintained): a node's miss
	/// link must be either the right child of the first ancestor this node is the LEFT child of, or
	/// `0xFFFFFFFF` when that ancestor does not exist (the root's rightmost path). It also proves the
	/// parent array and the child indices agree.
	/// @param OutFirstBadNode Optional (`nullptr` allowed): the first node whose link is wrong.
	/// @return `false` for an empty / inconsistent tree, with `OutFirstBadNode` set when it is not null.
	[[nodiscard]] virtual bool ValidateBvh(const FSpatialBvh& Bvh,
		std::uint32_t* OutFirstBadNode) const = 0;

	/// @brief Serializes the tree (nodes, permutation, parents, bounds, payloads) with a versioned header.
	///
	/// Task SA-12 / SA-10. The blob starts with a Magic + Version and is written little-endian, field by
	/// field, in a documented order, so `DeserializeBvh(SerializeBvh(x))` is byte-identical to `x` for
	/// every field the tree owns. `OutBytes` is REPLACED (its capacity is reused).
	virtual bool SerializeBvh(const FSpatialBvh& Bvh, std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Reads a blob `SerializeBvh` produced, with a Magic / Version / size / OOM gate on the way in.
	///
	/// Every count is validated against the blob's real size BEFORE anything is allocated (`*MaxSerialized*`
	/// gates), every index is bounds-checked against the counts, every bound must be finite, and the miss
	/// links are validated like `ValidateBvh` does. A blob that fails ANY check leaves `OutBvh` empty and
	/// answers `false`: no partially-decoded tree ever reaches a query.
	virtual bool DeserializeBvh(std::span<const std::byte> Bytes, FSpatialBvh& OutBvh) const = 0;

	/// @brief Convenience: the bypass list size (identical to `Bvh.GetGlobalPayloadCount()`).
	[[nodiscard]] virtual std::uint32_t GetGlobalPayloadCount(const FSpatialBvh& Bvh) const noexcept = 0;

	// ── Non-virtual conveniences (never a vtable slot) ───────────────────────────────────────

	/// @brief `QueryRayEx` with a mandatory stats reference (the shape the pruning test uses).
	[[nodiscard]] bool QueryRayStats(const FSpatialBvh& Bvh, const FSpatialRay& Ray, FSpatialHit& OutHit,
		FSpatialQueryStats& OutStats,
		ESpatialTraversalOrderType Order = ESpatialTraversalOrderType::NearFirst) const
	{
		return QueryRayEx(Bvh, Ray, OutHit, &OutStats, Order);
	}

	/// @brief `QuerySweep` with a whole `FSpatialRay` instead of four loose arguments.
	[[nodiscard]] bool QuerySweep(const FSpatialBvh& Bvh, const FVec3& BoxHalfExtents,
		const FSpatialRay& Ray, FSpatialHit& OutHit, FSpatialQueryStats* OutStats = nullptr) const
	{
		return QuerySweep(Bvh, BoxHalfExtents, Ray.Origin, Ray.Direction, Ray.TMax, OutHit, OutStats);
	}

	/// @brief `QueryPairs` without the global-payload opt-in (the shape a broadphase uses).
	[[nodiscard]] bool QueryPairs(const FSpatialBvh& BvhA, const FSpatialBvh& BvhB,
		std::vector<std::uint32_t>& OutPairs) const
	{
		return QueryPairs(BvhA, BvhB, OutPairs, /*bIncludeGlobalPayloads=*/false);
	}

	/// @brief `ProgressStaticBvhBuild` with the W2-3 default budget (1 ms).
	[[nodiscard]] bool ProgressStaticBvhBuild(std::uint32_t Build, FSpatialBuildProgress& OutProgress)
	{
		return ProgressStaticBvhBuild(Build, KSpatialDefaultBuildBudgetMs, OutProgress);
	}
};

/// @brief Anonymous cross-DLL lookup of the spatial-acceleration service (`nullptr` when not installed).
[[nodiscard]] inline ISpatialAccelService* GetSpatialAccel() noexcept
{
	return GetService<ISpatialAccelService>();
}

// ── The standard GLSL snippet ──────────────────────────────────────────────────────────────────

/// @brief The 64 B `BvhNode` + the parallel-axis slab test + the Frustum-AABB test + the traversal helpers.
///
/// A consumer concatenates this constant with its own `#version 450` header, main() and push constants.
/// The snippet declares the two Set 0 storage buffers a traversal reads, at the engine's STANDARD slots:
///
///   | GLSL binding | `IRHICommandList::BindStorageBuffer` slot | content                     |
///   |--------------|-------------------------------------------|-----------------------------|
///   | 12           | `0`                                       | `FSpatialBvhNode[]` (64 B)  |
///   | 13           | `1`                                       | `uint PrimIndices[]`        |
///
/// Everything else (a uniform block, a storage image, a third SSBO) stays the consumer's own, which is
/// what lets the SAME snippet serve a GPU cull kernel, a GPU ray probe and a future ray-tracing fallback.
/// `KSpatialBvhExactRayGlsl` (below) is the OPTIONAL third buffer at binding 14 and must be appended
/// separately: a cull-only kernel must not be forced to bind a buffer it never reads.
///
/// `SpatialBvhRayQuery` returns the nearest hit over the whole tree with a TOI near-first walk;
/// `SpatialBvhRayQueryExact` (in the optional snippet) resolves every leaf band primitive by its own AABB
/// so the GPU answers exactly what `QueryRay` answers; `SpatialBvhPushNode` / `SpatialBvhPopNode` drive a
/// consumer's own walk (frustum collect, occlusion probe) so a traversal never re-implements the decode.
///
/// `SpatialBvhRayQueryStackless` (task SA-06) is the walk with NO STACK AT ALL: it follows the node's
/// `MissLink` to the DFS successor of the subtree it just finished, so it needs two registers instead of
/// `64 x 4 B` of thread-private storage -- and therefore cannot overflow, cannot spill and cannot drop a
/// subtree no matter how deep the tree is. A consumer that is short of registers or worried about a
/// pathological depth should prefer it; `SpatialBvhRayQuery` stays for the near-first TOI order.
#include "Shaders/KSpatialBvhGlsl.glsl.h"

/// @brief The OPTIONAL third Set 0 buffer (binding 14) + `SpatialBvhRayQueryExact` (task SA-03).
///
/// Append this AFTER `KSpatialBvhGlsl` (it uses that snippet's node struct, accessors and slab test) and
/// bind the `FSpatialGpuBvh::PrimAabbBuffer` upload to Set 0 slot 2. It is a SEPARATE constant on
/// purpose: `GPUDriven`'s cull kernel appends only the base snippet, and a shader that declared a storage
/// buffer it never binds would be a Vulkan validation error for every existing consumer.
///
/// Layout: `uBvhPrimAabbs[2 * Primitive + 0]` = the primitive's Min (`xyz`), `+ 1` = its Max (`xyz`).
/// A leaf band is resolved primitive by primitive with the SAME slab test, the SAME "smaller distance
/// wins, an exact tie goes to the smaller primitive id" tie-break and the SAME pruning order as the CPU
/// `QueryRay`, which is what makes the two answers identical instead of merely close.
#include "Shaders/KSpatialBvhExactRayGlsl.glsl.h"

} // namespace Maho
