
// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13),
// spliced here in this order by `BuildNanoNodeBfsShaderSource`. The BFS step walks the node record of
// the instance it popped, so it reads the same two tables phase A did.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/NanoQueueBfs.block` (`std430` buffer, literal `binding 14` -- the BFS layer
// step declares the node table at 15 and the queue at 14, the reverse of phase A).
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 15) readonly buffer HierarchyNodes { HierNode uNodes[]; };
layout(set = 0, binding = 4) uniform sampler2D uHzb;

void main()
{
  const uint Level = uWords[K_NANO_W_LEVEL_IN];
  const uint Count = ((Level & 1u) == 0u) ? uWords[K_NANO_W_COUNT0] : uWords[K_NANO_W_COUNT1];
  const uint Index = gl_GlobalInvocationID.x;
  if (Index >= Count)
  {
    return;
  }
  atomicMax(uWords[K_NANO_W_MAX_LEVEL], Level);
  const uint CurBase  = ((Level & 1u) == 0u) ? K_NANO_NODE_REGION0 : K_NANO_NODE_REGION1;
  const uint NextBase = ((Level & 1u) == 0u) ? K_NANO_NODE_REGION1 : K_NANO_NODE_REGION0;

  const uint InstanceId = uWords[CurBase + Index * 2u + 0u];
  const uint NodeIndex  = uWords[CurBase + Index * 2u + 1u];
  if (InstanceId >= uint(uView.uParams.x))
  {
    return;
  }
  const Instance Inst = uInstances[InstanceId];
  const uint Slot = (Inst.Meta.w >> K_NANO_SLOT_SHIFT) & K_NANO_SLOT_MASK;
  if (Slot == 0u || (Slot - 1u) >= K_NANO_MAX_ASSETS)
  {
    return;
  }

  // `ChildrenStartIndex` / a root index is ASSET-LOCAL; the pool stores node 0 at `FirstNode`, so the
  // base has to be added on every push and every read (the classic "reads another asset's node" bug).
  const vec4 Desc      = uNodes[Slot - 1u].uNodeBounds;
  const uint FirstNode = uint(Desc.x);
  const uint NodeCount = uint(Desc.y);
  if (NodeIndex < FirstNode || NodeIndex >= FirstNode + NodeCount)
  {
    return;
  }

  const HierNode Node = uNodes[NodeIndex];
  const float MaxScale = NanoInstanceMaxScale(Inst.Model);
  const vec3  WorldCenter = (Inst.Model * vec4(Node.uNodeBounds.xyz, 1.0)).xyz;
  const float WorldRadius = max(Node.uNodeBounds.w, 0.0) * MaxScale;

  if (NanoSphereOutsideFrustum(WorldCenter, WorldRadius))
  {
    return;
  }
  if (NanoOccluded(uHzb, WorldCenter, WorldRadius))
  {
    return;
  }

  // The published LOD window (single-sided, exactly the flat cull's `MaxParentProj > T` half). When it
  // is already below the budget the parent representation covers this subtree, so nothing below the
  // node can be part of the cut.
  const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
  const float K         = NanoNodeLodK(WorldCenter, WorldRadius, MaxScale);
  const float MaxParent = uintBitsToFloat(Node.uErrors0.y);
  if (MaxParent < 1.0e29 && MaxParent * K <= Threshold)
  {
    return;
  }

  const uvec4 Children = Node.uChildren;
  if (Children.y > 0u)
  {
    for (uint Offset = 0u; Offset < Children.y; ++Offset)
    {
      const uint At = atomicAdd(uWords[(Level & 1u) == 0u ? K_NANO_W_COUNT1 : K_NANO_W_COUNT0], 1u);
      if (At < K_NANO_MAX_NODES)
      {
        const uint Base = NextBase + At * 2u;
        uWords[Base + 0u] = InstanceId;
        uWords[Base + 1u] = FirstNode + uint(Children.x) + Offset;
        atomicMax(uWords[K_NANO_W_PEAK_NODES], min(At + 1u, K_NANO_MAX_NODES));
      }
      else
      {
        atomicAdd(uWords[K_NANO_W_NODE_OVERFLOW], 1u);
      }
    }
  }
  else if (Children.w > 0u)
  {
    // A LEAF BAND: its clusters become CANDIDATES -- the exact cut is applied by Pass C, never here.
    const uint FirstRange = uint(uNodes[Slot - 1u].uNodeBounds.w);
    for (uint Offset = 0u; Offset < Children.w; ++Offset)
    {
      const uint At = atomicAdd(uWords[K_NANO_W_CLUSTERS], 1u);
      if (At < K_NANO_MAX_CLUSTERS)
      {
        const uint Base = K_NANO_CLUSTER_BASE + At * 2u;
        uWords[Base + 0u] = InstanceId;
        uWords[Base + 1u] = FirstRange + uint(Children.z) + Offset;
        atomicMax(uWords[K_NANO_W_PEAK_CLUSTERS], min(At + 1u, K_NANO_MAX_CLUSTERS));
      }
      else
      {
        atomicAdd(uWords[K_NANO_W_CLUSTER_OVERFLOW], 1u);
      }
    }
  }
}
