
layout(local_size_x = 32) in;

//@MAHO_UBO_BLOCK@

// Disjoint from the ray results: the two dispatches never share a word, so no barrier is needed.
//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
  if (uPush.uParams.x == 0u)
  {
    // ── mode 0: one exact nearest-hit ray query per lane ────────────────────────────────────────
    const uint Ray = gl_GlobalInvocationID.x;
    if (Ray >= uint(uView.uParams.x) || Ray >= 16u)
    {
      return;
    }
    const vec3 Origin = uView.uRays[Ray * 2u].xyz;
    const vec3 Direct = uView.uRays[Ray * 2u + 1u].xyz;
    uint  Primitive = 0u;
    float Distance  = 0.0f;
    const bool bHit = SpatialBvhRayQuery(Origin, Direct, 0.0, uView.uRays[Ray * 2u].w,
                                         Primitive, Distance);
    // Word 0 = the ray count, then three words per ray (primitive, distance bit pattern, hit flag).
    uOut[1u + Ray * 3u + 0u] = bHit ? Primitive : 0xFFFFFFFFu;
    uOut[1u + Ray * 3u + 1u] = floatBitsToUint(bHit ? Distance : 0.0);
    uOut[1u + Ray * 3u + 2u] = bHit ? 1u : 0u;
    if (Ray == 0u)
    {
      uOut[0] = uint(uView.uParams.x);
    }
    return;
  }

  // ── mode 1: ONE lane walks the whole tree and collects every visible primitive ───────────────
  if (gl_GlobalInvocationID.x != 0u)
  {
    return;
  }
  SpatialBvhTraversal Stack;
  SpatialBvhTraversalBegin(Stack);
  SpatialBvhPushNode(Stack, 0u);

  const uint OutBase = 64u;
  uint Count = 0u;
  uint NodeIndex = 0u;
  while (SpatialBvhPopNode(Stack, NodeIndex))
  {
    const SpatialBvhNode Node = uBvhNodes[NodeIndex];
    for (int Side = 0; Side < 2; ++Side)
    {
      const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
      const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
      const uint First  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
      const uint LeafCount = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);
      if (LeafCount == 0u)
      {
        if (SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes))
        {
          SpatialBvhPushNode(Stack, First);
        }
        continue;
      }
      if (!SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes))
      {
        continue;
      }
      for (uint Slot = 0u; Slot < LeafCount; ++Slot)
      {
        uOut[OutBase + 1u + Count] = uBvhPrims[First + Slot];
        Count += 1u;
      }
    }
  }
  uOut[OutBase] = Count;
}
