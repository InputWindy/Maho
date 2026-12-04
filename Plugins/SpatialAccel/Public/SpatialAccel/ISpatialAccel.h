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
///   - **ZERO GPU type in the ABI except the two upload entry points.** Everything value-shaped is plain
///     data (`FVec3` / `FVec4` / `uint32` / spans / vectors). The upload pair takes an `IRHI&` and returns
///     `FRHIBufferHandle`s, so the caller owns the device and this plugin never caches one.
///   - **One node layout, 64 B, exactly.** The `static_assert`s below pin the size and the trivial
///     copyability: the struct is uploaded verbatim and read by `KSpatialBvhGlsl`, so a byte of padding
///     would silently misalign every AABB on the GPU with ZERO validation errors.
///   - **Deterministic by construction.** Every builder is a pure function of its input (no threading, no
///     hashing, no address-dependent tie-break), so building twice from the same bounds produces a
///     byte-identical node array -- which is what makes "same input, same tree, same queries" testable.
///
/// The tree is a **BVH2**: a node owns TWO children, each of which is either an internal node index or a
/// LEAF BAND (a run of `PrimIndices`). Both child AABBs are inlined, so one 64 B fetch covers the whole
/// branch test; `MissLink` is the DFS-preorder successor of the node's subtree, which is what lets a
/// stackless traversal leave a subtree in ONE fetch.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief The "no node / no primitive" sentinel (`0xFFFFFFFF`, the value the GLSL snippet also uses).
inline constexpr std::uint32_t KSpatialInvalidIndex = 0xFFFFFFFFu;

/// @brief Maximum primitives per leaf band of a static (SAH) tree.
inline constexpr std::uint32_t KSpatialMaxLeafPrimitives = 4;

/// @brief SAH bucket count of the static builder (16 bins per axis, the industrial default).
inline constexpr std::uint32_t KSpatialSahBinCount = 16;

/// @brief How many frustum planes a query takes (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KSpatialFrustumPlaneCount = 6;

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

/// @brief Optional pruning observability of a frustum / sphere query (a test asserts it really pruned).
struct FSpatialQueryStats
{
	/// @brief Internal nodes whose two children were tested.
	std::uint32_t VisitedNodes = 0;

	/// @brief Child subtrees rejected as a whole (never descended into).
	std::uint32_t CulledSubtrees = 0;

	/// @brief Leaf-band primitives tested individually.
	std::uint32_t TestedPrimitives = 0;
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

	/// @brief Drops every array (a caller rebuilding into the same object reuses the capacity).
	void Clear() noexcept
	{
		Nodes.clear();
		PrimIndices.clear();
		ParentNode.clear();
		LeafBounds.clear();
		PrimBounds.clear();
		RootBounds = FSpatialAabb{};
	}
};

static_assert(std::is_trivially_copyable_v<FSpatialAabb> && std::is_trivially_copyable_v<FSpatialRay>
		&& std::is_trivially_copyable_v<FSpatialHit> && std::is_trivially_copyable_v<FSpatialQueryStats>,
	"Every value that crosses the DLL boundary must stay trivially copyable");

// ── The service ────────────────────────────────────────────────────────────────────────────────

/// @brief The spatial-acceleration mechanism (implemented by the anonymous `SpatialAccel.dll` plugin).
///
/// Threading contract: the BUILDERS and `UploadBvhToGpu` / `DestroyGpuBvh` touch device / heap state and
/// belong to one owner thread (a frame boundary or a load step). The QUERIES are const, allocation-free
/// (apart from the output vector a caller already owns) and safe to call concurrently on a tree that is
/// not being mutated.
class ISpatialAccelService
{
public:
	virtual ~ISpatialAccelService() = default;

	/// @brief Builds a STATIC tree with the 16-bin SAH heuristic (leaves of at most 4 primitives).
	///
	/// Use it for a BLAS that is built once and queried many times: SAH produces the tightest tree, at
	/// the cost of a full sort-and-bin pass over the primitives.
	/// @param Bounds One AABB per primitive (its index is the id every query answers).
	/// @param OutBvh  Rebuilt in place (its capacity is reused, nothing is leaked).
	/// @return `false` for an empty input (the output is cleared).
	virtual bool BuildStaticBvh(std::span<const FSpatialAabb> Bounds, FSpatialBvh& OutBvh) = 0;

	/// @brief Builds a DYNAMIC tree from 30-bit Morton codes (one primitive per leaf).
	///
	/// The linear-BVH trade: a radix sort of the Morton codes instead of a binned SAH, which is what makes
	/// a per-frame TLAS rebuild affordable at 10^5 instances. The tree is still exact for every query --
	/// only its quality is lower than SAH's.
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

	/// @brief Uploads `Bvh` into two device buffers, creating or REUSING them.
	///
	/// `InOutNodeBuffer` receives `Nodes` (64 B each), `InOutPrimBuffer` receives `PrimIndices` (4 B each).
	/// Both are `Storage | TransferDst` and `GpuOnly`; a buffer that is already large enough is reused
	/// (the upload is a delta in the allocator's sense, never a per-frame re-create).
	/// @return `false` when the device rejected a creation / upload (both handles are then left untouched).
	virtual bool UploadBvhToGpu(IRHI& Device, const FSpatialBvh& Bvh,
		FRHIBufferHandle& InOutNodeBuffer, FRHIBufferHandle& InOutPrimBuffer) = 0;

	/// @brief Destroys the pair `UploadBvhToGpu` produced (idempotent, `nullptr`-safe).
	virtual void DestroyGpuBvh(IRHI& Device, FRHIBufferHandle& NodeBuffer,
		FRHIBufferHandle& PrimBuffer) = 0;
};

/// @brief Anonymous cross-DLL lookup of the spatial-acceleration service (`nullptr` when not installed).
[[nodiscard]] inline ISpatialAccelService* GetSpatialAccel() noexcept
{
	return GetService<ISpatialAccelService>();
}

// ── The standard GLSL snippet ──────────────────────────────────────────────────────────────────

/// @brief The 64 B `BvhNode` + the Ray-AABB slab test + the Frustum-AABB test + the traversal helpers.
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
///
/// `SpatialBvhRayQuery` returns the exact nearest hit over the whole tree (near-first, a 64-deep local
/// stack); `SpatialBvhPushNode` / `SpatialBvhPopNode` drive a consumer's own walk (frustum collect,
/// occlusion probe) so a traversal never has to re-implement the child/leaf decode.
inline constexpr std::string_view KSpatialBvhGlsl = R"GLSL(
// ── The 64 B BVH2 node (identical to `FSpatialBvhNode`) ─────────────────────────────────────────
struct SpatialBvhNode
{
  vec4 LeftMin_LeftChild;   // xyz = left child AABB min,  w = uintBitsToFloat(left child index)
  vec4 LeftMax_RightChild;  // xyz = left child AABB max,  w = uintBitsToFloat(right child index)
  vec4 RightMin_Counts;     // xyz = right child AABB min,  w = bitfield (left count | right count << 16)
  vec4 RightMax_MissLink;   // xyz = right child AABB max,  w = uintBitsToFloat(DFS miss link)
};

layout(std430, binding = 12) readonly buffer SpatialBvhNodes { SpatialBvhNode uBvhNodes[]; };
layout(std430, binding = 13) readonly buffer SpatialBvhPrims { uint uBvhPrims[]; };

const uint KSpatialBvhInvalid = 0xFFFFFFFFu;

// The indices and the miss link are BIT PATTERNS in the `w` channel: a float NUMBER cannot carry
// `0xFFFFFFFF` (it rounds to 2^32 and reads back as 0 -- the root node).
uint SpatialBvhLeftChild(SpatialBvhNode Node)  { return floatBitsToUint(Node.LeftMin_LeftChild.w); }
uint SpatialBvhRightChild(SpatialBvhNode Node) { return floatBitsToUint(Node.LeftMax_RightChild.w); }
uint SpatialBvhLeafCounts(SpatialBvhNode Node) { return floatBitsToUint(Node.RightMin_Counts.w); }
uint SpatialBvhLeftLeafCount(SpatialBvhNode Node)  { return SpatialBvhLeafCounts(Node) & 0xFFFFu; }
uint SpatialBvhRightLeafCount(SpatialBvhNode Node) { return SpatialBvhLeafCounts(Node) >> 16u; }
uint SpatialBvhMissLink(SpatialBvhNode Node)   { return floatBitsToUint(Node.RightMax_MissLink.w); }

// ── Ray / AABB slab test ────────────────────────────────────────────────────────────────────────
//
// The direction is sanitised EXACTLY the way the CPU side does it: a component whose magnitude is below
// 1e-8 is replaced by +/-1e-8 before the reciprocal. Without that, a zero component turns `0 * inf` into
// NaN and the comparison silently answers "miss" for an axis the ray lies exactly on.
vec3 SpatialBvhSafeDirection(vec3 Direction)
{
  vec3 Safe = Direction;
  for (int Axis = 0; Axis < 3; ++Axis)
  {
    if (abs(Safe[Axis]) < 1.0e-8)
    {
      Safe[Axis] = (Safe[Axis] < 0.0) ? -1.0e-8 : 1.0e-8;
    }
  }
  return Safe;
}

// Returns the entry distance of the slab intersection, or -1 when the segment misses.
float SpatialBvhRayAabb(vec3 Origin, vec3 InvDirection, vec3 BoxMin, vec3 BoxMax, float TMin, float TMax)
{
  const vec3 T0 = (BoxMin - Origin) * InvDirection;
  const vec3 T1 = (BoxMax - Origin) * InvDirection;
  const vec3 TSmall = min(T0, T1);
  const vec3 TLarge = max(T0, T1);
  const float Near = max(max(TSmall.x, TSmall.y), max(TSmall.z, TMin));
  const float Far  = min(min(TLarge.x, TLarge.y), min(TLarge.z, TMax));
  return (Near <= Far) ? Near : -1.0;
}

// ── Frustum / AABB test ────────────────────────────────────────────────────────────────────────
//
// `Planes[i].xyz` is the inward unit normal and `.w` the offset: inside means `dot(n, p) + w >= 0`. The
// AABB's most-positive corner along `n` is tested, which is the exact "is any part of the box inside"
// answer for a convex plane set (and therefore conservative in the KEEP direction, never a false cull).
bool SpatialBvhAabbInsideFrustum(vec3 BoxMin, vec3 BoxMax, vec4 Planes[6])
{
  for (int Plane = 0; Plane < 6; ++Plane)
  {
    const vec3 Normal = Planes[Plane].xyz;
    const vec3 Corner = mix(BoxMin, BoxMax, step(vec3(0.0), Normal));
    if (dot(Normal, Corner) + Planes[Plane].w < 0.0)
    {
      return false;
    }
  }
  return true;
}

// ── A consumer-driven traversal (stack) ────────────────────────────────────────────────────────
//
// 64 slots: a 10^5-primitive BVH2 is at most 30 levels deep, and a 64-deep stack therefore covers any
// tree this plugin can build. A consumer that pops an empty stack is done.
struct SpatialBvhTraversal
{
  uint Nodes[64];
  uint Depth;
};

void SpatialBvhTraversalBegin(inout SpatialBvhTraversal Stack)
{
  Stack.Depth = 0u;
}

bool SpatialBvhPushNode(inout SpatialBvhTraversal Stack, uint NodeIndex)
{
  if (NodeIndex == KSpatialBvhInvalid || Stack.Depth >= 64u)
  {
    return false;
  }
  Stack.Nodes[Stack.Depth] = NodeIndex;
  Stack.Depth += 1u;
  return true;
}

bool SpatialBvhPopNode(inout SpatialBvhTraversal Stack, out uint NodeIndex)
{
  if (Stack.Depth == 0u)
  {
    NodeIndex = KSpatialBvhInvalid;
    return false;
  }
  Stack.Depth -= 1u;
  NodeIndex = Stack.Nodes[Stack.Depth];
  return true;
}

// ── Exact nearest-hit ray query ────────────────────────────────────────────────────────────────
//
// Every child whose slab test accepts is pushed; a popped node is discarded the moment its entry
// distance is already beyond the best hit, which is what keeps the walk a NEAR-FIRST one without a
// sorting step. A leaf band (`Count > 0`) is tested primitive by primitive with the SAME slab test and
// the SAME tie-break as the CPU (`smaller distance wins; an exact tie goes to the smaller primitive id`),
// so the answer is an exact nearest hit and not a "first hit".
//
// @note A leaf band exposes ONE AABB, so the distance is exact when the band holds one primitive -- the
//       L(BVH) layout every per-frame TLAS and every GPU probe uses. A multi-primitive SAH band answers
//       its band's entry distance (conservative, never an over-estimate), which is why a consumer that
//       needs per-primitive precision builds a dynamic tree.
bool SpatialBvhRayQuery(vec3 Origin, vec3 Direction, float TMin, float TMax,
                        out uint OutPrimitive, out float OutDistance)
{
  OutPrimitive = KSpatialBvhInvalid;
  OutDistance  = TMax;
  if (uBvhNodes.length() == 0u || uBvhPrims.length() == 0u)
  {
    return false;
  }

  const vec3 InvDirection = 1.0 / SpatialBvhSafeDirection(Direction);

  SpatialBvhTraversal Stack;
  SpatialBvhTraversalBegin(Stack);
  SpatialBvhPushNode(Stack, 0u);

  bool bHit = false;
  uint NodeIndex = 0u;
  while (SpatialBvhPopNode(Stack, NodeIndex))
  {
    if (NodeIndex >= uBvhNodes.length())
    {
      continue;
    }
    const SpatialBvhNode Node = uBvhNodes[NodeIndex];

    for (int Side = 0; Side < 2; ++Side)
    {
      const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
      const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
      const uint Child  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
      const uint Count  = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);
      if (Child == KSpatialBvhInvalid)
      {
        continue;
      }

      const float Entry = SpatialBvhRayAabb(Origin, InvDirection, BoxMin, BoxMax, TMin, OutDistance);
      if (Entry < 0.0 || Entry > OutDistance)
      {
        continue;
      }

      if (Count > 0u)
      {
        // A LEAF BAND: `Child` is the first slot of `uBvhPrims`, `Count` how many primitives it holds.
        for (uint Slot = 0u; Slot < Count; ++Slot)
        {
          const uint PrimSlot = Child + Slot;
          if (PrimSlot >= uBvhPrims.length())
          {
            break;
          }
          const uint Primitive = uBvhPrims[PrimSlot];
          if (!bHit || Entry < OutDistance
              || (Entry == OutDistance && Primitive < OutPrimitive))
          {
            OutPrimitive = Primitive;
            OutDistance  = Entry;
            bHit = true;
          }
        }
      }
      else
      {
        SpatialBvhPushNode(Stack, Child);
      }
    }
  }
  return bHit;
}
)GLSL";

} // namespace Maho
