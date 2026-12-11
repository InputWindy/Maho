
layout(local_size_x = 64) in;

// The six planes are all this pass needs, but the WHOLE `FGPUDrivenCullView` block is declared here so
// the ONE per-view upload stays valid for both kernels (the cull reads the same bytes). The declaration is
// GENERATED from `Shaders/Blocks/CullView.block` and spliced at this position by `BuildBvhCullShaderSource`.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 20, r32ui) uniform uimage2D uBvhMask;

void main()
{
  const uint NodeIndex = gl_GlobalInvocationID.x;
  // `uBvh.z` = the resident node count (the dispatch bound); `uBvh.y` = the mask texel WIDTH. `uParams`
  // carries the CULL's scalars (instance count / bucket capacity), which are NOT this pass's geometry --
  // reading them here is how the mask would be written at the wrong stride.
  if (NodeIndex >= uint(uView.uBvh.z))
  {
    return;
  }
  if (NodeIndex >= uBvhNodes.length())
  {
    return;
  }

  const SpatialBvhNode Node = uBvhNodes[NodeIndex];
  const uint MaskWidth = max(uint(uView.uBvh.y), 1u);

  for (int Side = 0; Side < 2; ++Side)
  {
    const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
    const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
    const uint First  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
    const uint Count  = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);

    // A count of 0 is an INTERNAL child: its own thread owns it (see the file header). Test only bands.
    if (Count == 0u)
    {
      continue;
    }
    const bool bInside = SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes);
    for (uint Slot = 0u; Slot < Count; ++Slot)
    {
      const uint PrimSlot = First + Slot;
      if (PrimSlot >= uBvhPrims.length())
      {
        break;
      }
      const uint   Primitive = uBvhPrims[PrimSlot];
      const ivec2  Texel     = ivec2(int(Primitive % MaskWidth), int(Primitive / MaskWidth));
      imageStore(uBvhMask, Texel, uvec4(bInside ? 1u : 0u, 0u, 0u, 0u));
    }
  }
}
