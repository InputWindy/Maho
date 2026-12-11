
// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13),
// spliced here in this order by `BuildNanoInstanceCullShaderSource`. Pass A routes a surviving
// NanoObject's root nodes into queue 0, so it reads the instance's bound and the range's cluster span
// from the SAME two records the flat cull used -- one `.block`, one stride.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 14) readonly buffer HierarchyNodes { HierNode uNodes[]; };
// GENERATED: `Shaders/Blocks/NanoQueueInstanceCull.block` (`std430` buffer, literal `binding 15` -- phase A
// declares the node table at 14 and the queue at 15).
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 4) uniform sampler2D uHzb;

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }
  const Instance Inst = uInstances[Id];
  if ((Inst.Meta.w & K_NANO_FLAG) == 0u)
  {
    return; // a whole-mesh instance: the flat cull owns it
  }
  const uint Slot = (Inst.Meta.w >> K_NANO_SLOT_SHIFT) & K_NANO_SLOT_MASK;
  if (Slot == 0u || (Slot - 1u) >= K_NANO_MAX_ASSETS)
  {
    return;
  }
  const vec4 Desc = uNodes[Slot - 1u].uNodeBounds;
  const uint FirstNode = uint(Desc.x);
  const uint RootCount = uint(Desc.z);
  if (RootCount == 0u)
  {
    return;
  }

  const vec3  WorldCenter = Inst.Bounds.xyz;
  const float WorldRadius = Inst.Bounds.w;
  if (WorldRadius > 0.0 && NanoSphereOutsideFrustum(WorldCenter, WorldRadius))
  {
    return;
  }
  if (NanoOccluded(uHzb, WorldCenter, WorldRadius))
  {
    return;
  }

  atomicAdd(uWords[K_NANO_W_OBJECTS], 1u);
  for (uint Root = 0u; Root < RootCount; ++Root)
  {
    const uint At = atomicAdd(uWords[K_NANO_W_COUNT0], 1u);
    if (At < K_NANO_MAX_NODES)
    {
      const uint Base = K_NANO_NODE_REGION0 + At * 2u;
      uWords[Base + 0u] = Id;
      uWords[Base + 1u] = FirstNode + Root;
      atomicMax(uWords[K_NANO_W_PEAK_NODES], min(At + 1u, K_NANO_MAX_NODES));
    }
    else
    {
      // Bounded queue: DROP and COUNT (never a silent write past the region).
      atomicAdd(uWords[K_NANO_W_NODE_OVERFLOW], 1u);
    }
  }
}
