
layout(std430, binding = 14) readonly buffer SpatialBvhPrimAabbs { vec4 uBvhPrimAabbs[]; };

bool SpatialBvhHasExactPrimAabbs()
{
  return uBvhPrimAabbs.length() >= 2u;
}

// Returns ONE primitive's exact AABB from the two-vec4 slot pair.
void SpatialBvhPrimAabb(uint Primitive, out vec3 BoxMin, out vec3 BoxMax)
{
  BoxMin = uBvhPrimAabbs[Primitive * 2u + 0u].xyz;
  BoxMax = uBvhPrimAabbs[Primitive * 2u + 1u].xyz;
}

// The EXACT counterpart of `SpatialBvhRayQuery`: every primitive inside a leaf band is tested against
// its OWN AABB, so the answer is the same primitive id and the same distance the CPU `QueryRay` reports.
bool SpatialBvhRayQueryExact(vec3 Origin, vec3 Direction, float TMin, float TMax,
                             out uint OutPrimitive, out float OutDistance, out bool OutOverflow)
{
  OutPrimitive = KSpatialBvhInvalid;
  OutDistance  = TMax;
  OutOverflow  = false;
  if (uBvhNodes.length() == 0u || uBvhPrims.length() == 0u || uBvhPrimAabbs.length() < 2u)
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

      // The BAND is still used as a cheap reject: if the band misses, no primitive in it can hit.
      const float BandEntry = SpatialBvhRaySlab(Ray, BoxMin, BoxMax);
      if (BandEntry < 0.0 || BandEntry > OutDistance)
      {
        continue;
      }

      if (Count > 0u)
      {
        for (uint Slot = 0u; Slot < Count; ++Slot)
        {
          const uint PrimSlot = Child + Slot;
          if (PrimSlot >= uBvhPrims.length())
          {
            Stack.bOverflow = true;  // a malformed band: the answer is incomplete, and it SAYS so
            break;
          }
          const uint Primitive = uBvhPrims[PrimSlot];
          const uint AabbSlot  = Primitive * 2u;
          if (AabbSlot + 1u >= uBvhPrimAabbs.length())
          {
            Stack.bOverflow = true;  // a stale / short AABB buffer: never a silent conservative answer
            break;
          }
          vec3 PrimMin;
          vec3 PrimMax;
          SpatialBvhPrimAabb(Primitive, PrimMin, PrimMax);
          const float Entry = SpatialBvhRaySlab(Ray, PrimMin, PrimMax);
          if (Entry < 0.0)
          {
            continue;
          }
          // The CPU tie-break, operation for operation: nearer wins, an exact tie goes to the lower id.
          if (!bHit || Entry < OutDistance || (Entry == OutDistance && Primitive < OutPrimitive))
          {
            OutPrimitive = Primitive;
            OutDistance  = Entry;
            bHit         = true;
          }
        }
        continue;
      }

      Entries[Side] = BandEntry;
    }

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

bool SpatialBvhRayQueryExact(vec3 Origin, vec3 Direction, float TMin, float TMax,
                             out uint OutPrimitive, out float OutDistance)
{
  bool bOverflow;
  return SpatialBvhRayQueryExact(Origin, Direction, TMin, TMax, OutPrimitive, OutDistance, bOverflow);
}
