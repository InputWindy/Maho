
// 512 entries is 2 KiB of groupshared memory and holds a 4-wide tree of seven levels completely (4^5 == 1024
// bands). Overflow is NOT a silent drop: it stamps `gOverflow`, and the workgroup then marks EVERY cluster of
// its asset as a candidate (the conservative answer).
#define KD_HIER_QUEUE 512u
#define KD_HIER_QUEUE_MASK (KD_HIER_QUEUE - 1u)
#define KD_HIER_MAX_ITERATIONS 96u
#define KD_HIER_INVALID 0xFFFFFFFFu

shared uint gQueue[KD_HIER_QUEUE];
shared uint gHead;
shared uint gTail;
shared uint gLive;
shared uint gLimit;
shared uint gWork;
shared uint gOverflow;

// Pushes ONE child. `gLive` bounds the number of OUTSTANDING entries (not the absolute tail), so a queue that
// has wrapped still accepts work; refusing a push stamps the overflow flag instead of losing a subtree.
void KDPushNode(uint NodeIndex)
{
  const uint Live = atomicAdd(gLive, 1u);
  if (Live >= KD_HIER_QUEUE)
  {
    atomicAdd(gLive, 0xFFFFFFFFu); // decrement: GLSL has no `atomicSub`, and uint wraparound is the idiom
    atomicMax(gOverflow, 1u);
    return;
  }
  const uint Slot = atomicAdd(gTail, 1u);
  gQueue[Slot & KD_HIER_QUEUE_MASK] = NodeIndex;
}

// Marks ONE cluster's candidate bit for this instance. `atomicOr` because eight lanes of the workgroup can
// land in the same 32-bit word when a leaf band is wide.
void KDMarkCluster(uint InstanceId, uint RangeCount, uint MaskBase, uint AbsRange)
{
  if (RangeCount == 0u)
  {
    return;
  }
  const uint Bits = InstanceId * RangeCount + AbsRange;
  atomicOr(uMask[MaskBase + (Bits >> 5u)], 1u << (Bits & 31u));
}

void main()
{
  // ONE workgroup per INSTANCE: `gl_WorkGroupID.x` is the instance, the 64 lanes share its tree.
  const uint Id   = gl_WorkGroupID.x;
  const uint Lane = gl_LocalInvocationIndex;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  if (RangeIndex == KD_HIER_INVALID || RangeIndex >= uint(uView.uParams.z))
  {
    return;
  }
  const MeshRange Range = uRanges[RangeIndex];

  // `CustomFlags` bits 0..11 carry `asset slot + 1`; `0` means "this range has no node table", in which case
  // the flat cull never consults the mask and this workgroup has nothing to publish.
  const uint AssetSlot = Range.Material.w & K_NANO_SLOT_MASK;
  if (AssetSlot == 0u)
  {
    return;
  }
  const uint DescIndex = AssetSlot - 1u;
  if (DescIndex >= K_NANO_MAX_ASSETS)
  {
    return;
  }

  const vec4 Desc = uNodes[DescIndex].uNodeBounds;
  const uint FirstNode    = uint(Desc.x);
  const uint NodeCount    = uint(Desc.y);
  const uint RootCount    = uint(Desc.z);
  const uint FirstRange   = uint(Desc.w);
  const uint ClusterCount = uNodes[DescIndex].uChildren.x;
  const uint MaskBase     = uint(uView.uParams.y) * 21u;
  const uint RangeCount   = uint(uView.uParams.z);
  const uint MaxClusters  = min(ClusterCount, (RangeCount > FirstRange) ? (RangeCount - FirstRange) : 0u);

  if (Lane == 0u)
  {
    gHead = 0u;
    gTail = 0u;
    gLive = 0u;
    gLimit = 0u;
    gWork = 0u;
    gOverflow = (RootCount == 0u) ? 1u : ((RootCount > KD_HIER_QUEUE) ? 1u : 0u);
    for (uint Root = 0u; Root < RootCount && Root < KD_HIER_QUEUE; ++Root)
    {
      gQueue[gTail] = FirstNode + Root;
      gTail = gTail + 1u;
    }
    gLive = gTail;
  }
  barrier();

  // The view side of every prune, hoisted once per thread (it is uniform across the workgroup).
  const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
  const float LodScale  = max(uView.uLod.x, 1.0e-4);
  const float MaxScale  = max(max(length(Inst.Model[0].xyz), length(Inst.Model[1].xyz)),
                              length(Inst.Model[2].xyz));
  const bool  bOrtho    = ((uint(uView.uLod.w) & 1u) != 0u);
  const bool  bOcc      = (uView.uParams.w > 0.5);
  const float ProjScale = bOrtho ? 1.0 : max(abs(uView.uViewProj[1][1]), 0.1);

  for (uint Iteration = 0u; Iteration < KD_HIER_MAX_ITERATIONS; ++Iteration)
  {
    if (Lane == 0u)
    {
      gWork  = (gHead < gTail) ? 1u : 0u;
      gLimit = gTail; // entries pushed in THIS iteration are not consumed until the next round
    }
    barrier();
    if (gWork == 0u)
    {
      break; // uniform: `gWork` is shared and was written before the barrier
    }

    uint NodeIndex = KD_HIER_INVALID;
    const uint Claim = atomicAdd(gHead, 1u);
    if (Claim < gLimit)
    {
      NodeIndex = gQueue[Claim & KD_HIER_QUEUE_MASK];
      atomicAdd(gLive, 0xFFFFFFFFu); // one outstanding entry consumed
    }

    if (NodeIndex >= FirstNode && NodeIndex < FirstNode + NodeCount)
    {
      const HierNode Node = uNodes[NodeIndex];
      const vec3  WorldCenter = (Inst.Model * vec4(Node.uNodeBounds.xyz, 1.0)).xyz;
      const float WorldRadius = max(Node.uNodeBounds.w, 0.0) * MaxScale;

      bool bKeep = true;
      for (int Plane = 0; Plane < 6; ++Plane)
      {
        if (dot(uView.uPlanes[Plane].xyz, WorldCenter) + uView.uPlanes[Plane].w < -WorldRadius)
        {
          bKeep = false;
          break;
        }
      }

      if (bKeep)
      {
        // The node's LOD WINDOW, mirroring the CPU twin (`NanoMeshHierarchy.h:884-898`) EXACTLY: the cluster
        // cut requires `ParentProj > T`, so when the LARGEST parent error in the subtree still projects at or
        // below the budget NO cluster below this node can pass that half of the cut and the whole subtree is
        // a provable reject. Top-level clusters carry `ParentError = 1e30` (the documented "no parent"), so
        // those nodes are never pruned by this rule -- the comparison would otherwise reject everything.
        //
        // The previous version tested the SMALLEST SELF error instead (`MinSelf * K > T`). That reads like the
        // dual of the same rule, but it is NOT the cut the flat kernel applies (a cluster is kept while
        // `ParentProj > T` even when its own self projection already exceeds the budget, which is exactly how
        // the coarse end of a DAG stays drawable), so it dropped nodes the per-cluster test keeps: a black
        // wedge in an otherwise correct frame, with zero validation errors.
        const float Dist = bOrtho
          ? 1.0
          : max(length(WorldCenter - uView.uCameraPos.xyz) - WorldRadius, 1.0e-3);
        const float K = (MaxScale * ProjScale * LodScale) / Dist;
        const float MaxParent = uintBitsToFloat(Node.uErrors0.y);
        if (MaxParent < 1.0e29 && MaxParent * K <= Threshold)
        {
          bKeep = false;
        }
      }

      if (bKeep && bOcc && WorldRadius > 0.0)
      {
        // The SAME conservative pyramid test the flat cull runs, one level up: a sphere whose whole footprint
        // is behind the farthest occluder hides every cluster inside it.
        const vec3  ToEye   = uView.uCameraPos.xyz - WorldCenter;
        const float ToDist  = length(ToEye);
        const vec3  ToUnit  = (ToDist > 1.0e-4) ? (ToEye / ToDist) : vec3(0.0, 0.0, 1.0);
        const vec4  NearClip = uView.uViewProj * vec4(WorldCenter + ToUnit * WorldRadius, 1.0);
        const float NearZ    = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
        const uint  Near16   = uint(ceil(NearZ * 65535.0));
        if (OccludedByPyramid(uHzb, WorldCenter, WorldRadius, Near16))
        {
          bKeep = false;
        }
      }

      if (bKeep)
      {
        const uvec4 Children = Node.uChildren;
        if (Children.w > 0u)
        {
          // A LEAF BAND: every cluster of the band is a candidate (the flat cull applies the exact cut).
          for (uint Offset = 0u; Offset < Children.w; ++Offset)
          {
            KDMarkCluster(Id, RangeCount, MaskBase, FirstRange + Children.z + Offset);
          }
        }
        else
        {
          for (uint Offset = 0u; Offset < Children.y; ++Offset)
          {
            // `ChildrenStartIndex` is ASSET-LOCAL (0-based over `FNanoMeshAsset::HierarchyNodes`); the asset's
            // table lives at `FirstNode` in the shared pool, so the base has to be added here exactly like the
            // root push above. Without it the traversal reads the DESCRIPTOR table (or another asset's nodes)
            // and the LOD / frustum tests reject a subtree the picture needs -- a black frame with zero
            // validation errors, which is precisely the class of defect this pass is the only exercise of.
            KDPushNode(FirstNode + Children.x + Offset);
          }
        }
      }
    }
    // EVERY lane reaches this barrier, whatever it did above: a divergent barrier would be undefined.
    barrier();

    // The 64-lane `atomicAdd` above over-consumed `gHead` by up to 63 entries (every lane claims, but only
    // the ones inside `[0, gLimit)` are real). Clamping the cursor back to the inspected window is what makes
    // the NEXT iteration resume at the first UNCLAIMED entry: without it `gHead` would run away 64 per round
    // and every node past the first workgroup-sized slice would be silently skipped -- an empty candidate
    // mask, an empty draw set and a BLACK frame with zero validation errors.
    if (Lane == 0u && gHead > gLimit)
    {
      gHead = gLimit;
    }
    barrier();
  }

  // The iteration cap was hit with nodes still queued: that is an overflow, not a finished walk.
  if (Lane == 0u)
  {
    gWork = (gHead < gTail) ? 1u : 0u;
    if (gWork != 0u)
    {
      gOverflow = 1u;
    }
  }
  barrier();

  // CONSERVATIVE fallback: on any overflow, every cluster of the asset becomes a candidate and the flat cull
  // does the exact work. The picture is identical; only the saving is lost, and the state is logged.
  if (gOverflow != 0u)
  {
    for (uint Cluster = Lane; Cluster < MaxClusters; Cluster += 64u)
    {
      KDMarkCluster(Id, RangeCount, MaskBase, FirstRange + Cluster);
    }
  }
}
