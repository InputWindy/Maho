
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

// A direction component at or below this magnitude is PARALLEL to the slab. `1e-12` (not the old
// `1e-8`) is the UE 5.6 `DoubleSmallNumber` order of magnitude: the snapped-magnitude hack it replaces
// silently ROTATED a ray whose direction was genuinely short on one axis.
const float KSpatialBvhParallelEpsilon = 1.0e-12;

// The indices and the miss link are BIT PATTERNS in the `w` channel: a float NUMBER cannot carry
// `0xFFFFFFFF` (it rounds to 2^32 and reads back as 0 -- the root node).
uint SpatialBvhLeftChild(SpatialBvhNode Node)  { return floatBitsToUint(Node.LeftMin_LeftChild.w); }
uint SpatialBvhRightChild(SpatialBvhNode Node) { return floatBitsToUint(Node.LeftMax_RightChild.w); }
uint SpatialBvhLeafCounts(SpatialBvhNode Node) { return floatBitsToUint(Node.RightMin_Counts.w); }
uint SpatialBvhLeftLeafCount(SpatialBvhNode Node)  { return SpatialBvhLeafCounts(Node) & 0xFFFFu; }
uint SpatialBvhRightLeafCount(SpatialBvhNode Node) { return SpatialBvhLeafCounts(Node) >> 16u; }
uint SpatialBvhMissLink(SpatialBvhNode Node)   { return floatBitsToUint(Node.RightMax_MissLink.w); }

// ── The ray state + the parallel-axis masked slab (SA-R01 / SA-R02) ─────────────────────────────
//
// Ported from UE 5.6: Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBVectorized.h:44-78
// (`FAABBVectorized::RaycastFast`). The UE form is SIMD: `Min > Start` and `Start > Max` are compared
// per lane and ANDed with the `Parallel` mask (`IsFalse`), then
//   Time1 = NotAnd(Parallel, (Min - Start) * InvDir)   -> 0 on a parallel axis
//   Time2 = Select(Parallel, Length, (Max - Start) * InvDir) -> Length on a parallel axis
//   LatestStartTime = max3(min(Time1, Time2), 0)   EarliestEndTime = min3(max(Time1, Time2), Length)
//   hit iff !any(LatestStartTime > EarliestEndTime)
// The scalar form below is the same arithmetic in the same order, one axis at a time, with `TMin`
// folded into the start and `TMax` into the length.
struct SpatialBvhRay
{
  vec3  Origin;
  vec3  Direction;
  vec3  InvDirection;  // exactly 0 on a parallel axis: `inf` can never enter the maths
  bvec3 Parallel;      // abs(Direction[axis]) <= KSpatialBvhParallelEpsilon
  float TMin;
  float TMax;
};

SpatialBvhRay SpatialBvhMakeRay(vec3 Origin, vec3 Direction, float TMin, float TMax)
{
  SpatialBvhRay Ray;
  Ray.Origin    = Origin;
  Ray.Direction = Direction;
  Ray.TMin      = TMin;
  Ray.TMax      = TMax;
  Ray.Parallel  = lessThanEqual(abs(Direction), vec3(KSpatialBvhParallelEpsilon));
  // A parallel axis gets 0.0 instead of 1/0: a `vec3(1.0) / Direction` would produce `inf`, and an
  // `inf * 0` further down would be a NaN that compares FALSE and silently answers "miss".
  Ray.InvDirection = vec3(0.0);
  for (int Axis = 0; Axis < 3; ++Axis)
  {
    if (!Ray.Parallel[Axis])
    {
      Ray.InvDirection[Axis] = 1.0 / Direction[Axis];
    }
  }
  return Ray;
}

// The entry distance of the slab intersection, or -1 when the segment misses.
float SpatialBvhRaySlab(SpatialBvhRay Ray, vec3 BoxMin, vec3 BoxMax)
{
  float LatestStart = Ray.TMin;
  float EarliestEnd = Ray.TMax;
  for (int Axis = 0; Axis < 3; ++Axis)
  {
    if (Ray.Parallel[Axis])
    {
      // Parallel AND outside the slab: this axis can never be entered, so the box is a hard miss.
      if (Ray.Origin[Axis] < BoxMin[Axis] || Ray.Origin[Axis] > BoxMax[Axis])
      {
        return -1.0;
      }
      continue;  // parallel and inside: the axis contributes [0, TMax] and cannot narrow the interval
    }
    const float Time1 = (BoxMin[Axis] - Ray.Origin[Axis]) * Ray.InvDirection[Axis];
    const float Time2 = (BoxMax[Axis] - Ray.Origin[Axis]) * Ray.InvDirection[Axis];
    LatestStart = max(LatestStart, min(Time1, Time2));
    EarliestEnd = min(EarliestEnd, max(Time1, Time2));
  }
  return (LatestStart <= EarliestEnd) ? LatestStart : -1.0;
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
// 64 slots: `KSpatialMaxGpuDepth` is 60 and a DFS keeps at most `depth + 1` pending siblings, so the
// standard stack covers every tree `UploadBvhToGpu` ACCEPTS. Each slot also carries the TOI the node was
// admitted with, which is what lets the walk drop a node whose entry is already beyond the best hit
// BEFORE paying for its 64 B body (UE 5.6 AABBTree.h:3097-3104).
//
// A push that does not fit is NOT silent: it sets `Stack.bOverflow`, and every query that drives the
// walk returns that flag to the caller so a consumer can conservatively take a slower path instead of
// believing an incomplete answer.
struct SpatialBvhTraversal
{
  uint  Nodes[64];
  float Entries[64];
  uint  Depth;
  bool  bOverflow;
};

void SpatialBvhTraversalBegin(inout SpatialBvhTraversal Stack)
{
  Stack.Depth     = 0u;
  Stack.bOverflow = false;
}

bool SpatialBvhPushNode(inout SpatialBvhTraversal Stack, uint NodeIndex, float Entry)
{
  if (NodeIndex == KSpatialBvhInvalid)
  {
    return false;
  }
  if (Stack.Depth >= 64u)
  {
    Stack.bOverflow = true;  // observable, never a silent subtree drop
    return false;
  }
  Stack.Nodes[Stack.Depth]   = NodeIndex;
  Stack.Entries[Stack.Depth] = Entry;
  Stack.Depth += 1u;
  return true;
}

// The 2-argument form pushes with "no pruning knowledge" (entry 0), for a consumer that walks by its own
// rules (a frustum collect has no TOI). It is source-compatible with the pre-W0-4 signature.
bool SpatialBvhPushNode(inout SpatialBvhTraversal Stack, uint NodeIndex)
{
  return SpatialBvhPushNode(Stack, NodeIndex, 0.0);
}

bool SpatialBvhPopNode(inout SpatialBvhTraversal Stack, out uint NodeIndex, out float Entry)
{
  if (Stack.Depth == 0u)
  {
    NodeIndex = KSpatialBvhInvalid;
    Entry     = 0.0;
    return false;
  }
  Stack.Depth -= 1u;
  NodeIndex = Stack.Nodes[Stack.Depth];
  Entry     = Stack.Entries[Stack.Depth];
  return true;
}

bool SpatialBvhPopNode(inout SpatialBvhTraversal Stack, out uint NodeIndex)
{
  float Entry;
  return SpatialBvhPopNode(Stack, NodeIndex, Entry);
}

bool SpatialBvhTraversalOverflowed(SpatialBvhTraversal Stack)
{
  return Stack.bOverflow;
}

// ── Nearest-hit ray query (band-level: one distance per LEAF BAND) ─────────────────────────────
//
// 1. Both children of the admitted node are slab-tested in the SAME step (that is what turns the push
//    order into a TOI decision instead of a build-time convention).
// 2. The FARTHER child is pushed first and the NEARER one last, so the nearest subtree is popped first
//    (UE 5.6 AABBTree.h:3158-3170). A popped node whose entry distance is already past the best hit is
//    dropped before its body is fetched (UE 5.6 AABBTree.h:3097-3104).
// 3. A leaf band (`Count > 0`) exposes ONE AABB, so its reported distance is that band's entry: exact
//    when the band holds a single primitive (the L(BVH) layout a per-frame TLAS uses), conservative
//    otherwise. Use `SpatialBvhRayQueryExact` (in `KSpatialBvhExactRayGlsl`) when per-primitive
//    precision is required.
bool SpatialBvhRayQuery(vec3 Origin, vec3 Direction, float TMin, float TMax,
                        out uint OutPrimitive, out float OutDistance, out bool OutOverflow)
{
  OutPrimitive = KSpatialBvhInvalid;
  OutDistance  = TMax;
  OutOverflow  = false;
  if (uBvhNodes.length() == 0u || uBvhPrims.length() == 0u)
  {
    return false;
  }

  const SpatialBvhRay Ray = SpatialBvhMakeRay(Origin, Direction, TMin, TMax);

  SpatialBvhTraversal Stack;
  SpatialBvhTraversalBegin(Stack);
  SpatialBvhPushNode(Stack, 0u, Ray.TMin);

  bool  bHit      = false;
  uint  NodeIndex = 0u;
  float NodeEntry = 0.0;
  while (SpatialBvhPopNode(Stack, NodeIndex, NodeEntry))
  {
    if (NodeEntry > OutDistance)
    {
      continue;
    }
    if (NodeIndex >= uBvhNodes.length())
    {
      continue;
    }
    const SpatialBvhNode Node = uBvhNodes[NodeIndex];

    float Entries[2];
    uint  Children[2];
    Entries[0]  = -1.0;
    Entries[1]  = -1.0;
    Children[0] = KSpatialBvhInvalid;
    Children[1] = KSpatialBvhInvalid;

    for (int Side = 0; Side < 2; ++Side)
    {
      const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
      const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
      const uint Child  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
      const uint Count  = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);
      Children[Side] = Child;
      if (Child == KSpatialBvhInvalid)
      {
        continue;
      }

      const float Entry = SpatialBvhRaySlab(Ray, BoxMin, BoxMax);
      if (Entry < 0.0 || Entry > OutDistance)
      {
        continue;
      }

      if (Count > 0u)
      {
        // A LEAF BAND: `Child` is the first slot of `uBvhPrims`, `Count` how many primitives it holds.
        // The band entry is the conservative answer for EVERY primitive in it (see the note above).
        for (uint Slot = 0u; Slot < Count; ++Slot)
        {
          const uint PrimSlot = Child + Slot;
          if (PrimSlot >= uBvhPrims.length())
          {
            Stack.bOverflow = true;  // a malformed band: the answer is incomplete, and it SAYS so
            break;
          }
          const uint Primitive = uBvhPrims[PrimSlot];
          if (!bHit || Entry < OutDistance || (Entry == OutDistance && Primitive < OutPrimitive))
          {
            OutPrimitive = Primitive;
            OutDistance  = Entry;
            bHit         = true;
          }
        }
        continue;
      }


      Entries[Side] = Entry;
    }

    // Far child first, near child last: the LIFO pop therefore visits the NEAR subtree first.
    if (Entries[0] >= 0.0 && Entries[1] >= 0.0)
    {
      const bool  bLeftNear  = (Entries[0] <= Entries[1]);
      const uint  FarChild   = bLeftNear ? Children[1] : Children[0];
      const float FarEntry   = bLeftNear ? Entries[1] : Entries[0];
      const uint  NearChild  = bLeftNear ? Children[0] : Children[1];
      const float NearEntry  = bLeftNear ? Entries[0] : Entries[1];
      SpatialBvhPushNode(Stack, FarChild, FarEntry);
      SpatialBvhPushNode(Stack, NearChild, NearEntry);
    }
    else if (Entries[0] >= 0.0)
    {
      SpatialBvhPushNode(Stack, Children[0], Entries[0]);
    }
    else if (Entries[1] >= 0.0)
    {
      SpatialBvhPushNode(Stack, Children[1], Entries[1]);
    }
  }

  OutOverflow = SpatialBvhTraversalOverflowed(Stack);
  return bHit;
}

// The pre-W0-4 signature, kept source-compatible for a consumer that does not ask about overflow.
bool SpatialBvhRayQuery(vec3 Origin, vec3 Direction, float TMin, float TMax,
                        out uint OutPrimitive, out float OutDistance)
{
  bool bOverflow;
  return SpatialBvhRayQuery(Origin, Direction, TMin, TMax, OutPrimitive, OutDistance, bOverflow);
}

// ── STACKLESS nearest-hit ray query (task SA-06: the miss link becomes load bearing) ────────────
//
// This walk has NO traversal state except two registers (the node index and the best hit). It does not
// declare `SpatialBvhTraversal`, so it cannot overflow, cannot spill, and costs 0 bytes of thread-private
// storage -- the 64 x 4 B stack the previous entry point needed is simply gone.
//
// THE INVARIANT IT RESTS ON (and why it is exact):
//   `MissLink(N)` is the DFS successor of N's WHOLE subtree, i.e. "the right sibling of the first
//   ancestor N is the left child of", terminated by 0xFFFFFFFF. So once N's subtree has been dealt with,
//   jumping to `MissLink(N)` resumes the walk at exactly the next node a preorder DFS would reach --
//   which is precisely the pending sibling a stack would have been holding.
//
// Child order (ported from UE 5.6 `AABBTree.h:3158-3170`, the TOI near-first push): both children are
// slab-tested in the SAME step. When BOTH are internal and both hit, the walk descends the LEFT one and
// lets the miss links of that subtree lead to the right one -- the one order a single miss link can
// encode. When only ONE child hits, that child is descended whatever side it is on, which is where the
// pruning comes from: the far side is never fetched at all (the `SpatialBvhRayQuery` stack + this walk
// answer the same primitive and the same distance; they differ only in visit ORDER, and the prune test is
// strict, so the set of admissible leaves is identical).
//
// `MaxSteps` is a hard bound, not a heuristic: a malformed miss link (a foreign tree, a hand-edited
// buffer) can loop, and an unbounded loop on the GPU is a device timeout. `nodes * 2 + 8` is above the
// real bound (a node is entered at most ONCE from its parent and at most once more by the
// "left hit, right missed" landing described above), so a well-formed tree never touches it.
bool SpatialBvhRayQueryStackless(vec3 Origin, vec3 Direction, float TMin, float TMax,
                                 out uint OutPrimitive, out float OutDistance)
{
  OutPrimitive = KSpatialBvhInvalid;
  OutDistance  = TMax;
  if (uBvhNodes.length() == 0u || uBvhPrims.length() == 0u)
  {
    return false;
  }

  const SpatialBvhRay Ray = SpatialBvhMakeRay(Origin, Direction, TMin, TMax);
  const uint MaxSteps = uBvhNodes.length() * 2u + 8u;

  bool bHit      = false;
  uint NodeIndex = 0u;
  uint Steps     = 0u;
  while (NodeIndex != KSpatialBvhInvalid)
  {
    if (NodeIndex >= uBvhNodes.length() || ++Steps > MaxSteps)
    {
      break;  // a truncated / malformed tree: stop, never spin (the caller's best hit so far is kept)
    }
    const SpatialBvhNode Node = uBvhNodes[NodeIndex];

    uint  HitChild[2];
    HitChild[0] = KSpatialBvhInvalid;
    HitChild[1] = KSpatialBvhInvalid;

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
      const float Entry = SpatialBvhRaySlab(Ray, BoxMin, BoxMax);
      if (Entry < 0.0 || Entry > OutDistance)
      {
        continue;
      }
      if (Count == 0u)
      {
        HitChild[Side] = Child;
        continue;
      }
      // A leaf band is resolved NOW (it has no subtree to order): same answer, same tie-break as the
      // stack walk and as the CPU `QueryRay`.
      for (uint Slot = 0u; Slot < Count; ++Slot)
      {
        const uint PrimSlot = Child + Slot;
        if (PrimSlot >= uBvhPrims.length())
        {
          continue;
        }
        const uint Primitive = uBvhPrims[PrimSlot];
        if (!bHit || Entry < OutDistance || (Entry == OutDistance && Primitive < OutPrimitive))
        {
          OutPrimitive = Primitive;
          OutDistance  = Entry;
          bHit         = true;
        }
      }
    }

    // The three-way successor decision. No stack, no per-level state.
    if (HitChild[0] != KSpatialBvhInvalid)
    {
      NodeIndex = HitChild[0];  // left first: the miss chain of its subtree already ends at the right one
    }
    else if (HitChild[1] != KSpatialBvhInvalid)
    {
      NodeIndex = HitChild[1];  // only the right one: its miss chain leads straight to MissLink(Node)
    }
    else
    {
      NodeIndex = SpatialBvhMissLink(Node);  // nothing left in this subtree: jump to its DFS successor
    }
  }
  return bHit;
}
