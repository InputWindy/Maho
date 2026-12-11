

void main()
{
  // ONE lane per instance (not per queue entry): the deferred set is re-derived from the two pyramids, so
  // this kernel is independent of what the Phase-1 dispatch wrote.
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }
  if (uView.uParams.w < 0.5)
  {
    return; // Phase 1 ran with the occlusion test DISARMED: nothing can have been deferred
  }

  const Instance Inst = uInstances[Id];
  const float Radius  = Inst.Bounds.w;
  const uint  RangeIndex = Inst.Meta.x;
  // Plan B: a NanoMesh OBJECT is expanded by `GPUDriven.NanoClusterCull`, never re-tested here.
  if ((Inst.Meta.w & K_NANO_INSTANCE_FLAG) != 0u)
  {
    return;
  }
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z) || Radius <= 0.0)
  {
    return;
  }

  // Phase 1 only ever DEFERS an instance that passed the frustum, so a frustum rejection here is a
  // rejection there too.
  for (uint Plane = 0; Plane < 6u; ++Plane)
  {
    if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
    {
      return;
    }
  }

  const MeshRange RangeData = uRanges[RangeIndex];

  // A page that is not resident has NO geometry in the physical pool: never draw it. Its parent cluster
  // carries the fallback (see `PassesClusterLodCut`), and the feedback kernel is what requests the page.
  if ((RangeData.Range.w & 2u) != 0u)
  {
    return;
  }

  // The Cluster-LOD cut sits BETWEEN the frustum and the occlusion test, in the SAME order Phase 1
  // evaluates it: a cluster outside the current LOD cut was never a Phase-1 candidate, so it can never be a
  // Phase-2 recovery either (and recovering a coarse cluster while its children are on screen is exactly
  // the double-draw the cut exists to prevent).
  if (!PassesClusterLodCut(Inst, RangeData))
  {
    return;
  }

  // NM-10: the SAME normal-cone test Phase 1 applied, so a cluster it rejected on the cone is never
  // "recovered" here. Skipped on the same flag bit, so the A/B comparison is one switch.
  if (!GDPassesNormalCone(Inst, RangeData))
  {
    atomicAdd(uCounts[K_BUCKETS * 2u + 2u], 1u);
    return;
  }

  // Walk the bound TOWARD the eye by its radius and project THAT point: it is the nearest depth the bound
  // can produce, which is what makes the test conservative. `normalize(vec3(0))` is a NaN, so the
  // degenerate "camera inside the bound" case falls back to a fixed axis instead of poisoning the compare.
  const vec3  ToEye     = uView.uCameraPos.xyz - Inst.Bounds.xyz;
  const float ToEyeDist = length(ToEye);
  const vec3  ToEyeUnit = (ToEyeDist > 1.0e-4) ? (ToEye / ToEyeDist) : vec3(0.0, 0.0, 1.0);
  const vec4  NearClip  = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEyeUnit * Radius, 1.0);
  const float NearZ     = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
  // NM-14: CEIL the OBJECT's near depth (see `KCullShader`): under Reverse-Z a larger value is nearer, so
  // truncating would report the bound as farther than it is and cull a box that only touches its occluder.
  const uint  Near16    = uint(ceil(NearZ * 65535.0));

  // The queue's definition, evaluated in one lane: "the PREVIOUS pyramid occluded it" (Phase 1 deferred it)
  // AND "the CURRENT pyramid does not" (this frame the occluder is gone). The first half also keeps the
  // instances Phase 1 already appended out of this list -- appending them again would draw them twice.
  const bool bPreviousOccluded = OccludedByPyramid(uHzbPrevious, Inst.Bounds.xyz, Radius, Near16);
  const bool bCurrentOccluded  = OccludedByPyramid(uHzbCurrent, Inst.Bounds.xyz, Radius, Near16);
  if (!bPreviousOccluded)
  {
    return;
  }
  if (bCurrentOccluded)
  {
    return; // still occluded by THIS frame: drop it for good
  }

  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Index  = atomicAdd(uCounts[Bucket], 1u);
  if (Index >= uint(uView.uParams.y))
  {
    // NM-12: a full window is a DROPPED visible cluster, so it is never silent -- the tail slot of this
    // same counter block records it, the CPU drains it at a frame boundary and the module grows the
    // capacity for the next frame. (`Index` is the post-increment total, so the overflow slot counts the
    // same number of rejected commands as the counter ran past its capacity with.)
    atomicAdd(uCounts[K_BUCKET_OVERFLOW_SLOT], 1u);
    return;
  }
  const uint Base = (Bucket * uint(uView.uParams.y) + Index) * 5u;
  uWords[Base + 0u] = RangeData.Range.y; // indexCount
  uWords[Base + 1u] = 1u;                // instanceCount
  uWords[Base + 2u] = RangeData.Range.x; // firstIndex
  uWords[Base + 3u] = RangeData.Range.z; // vertexOffset
  uWords[Base + 4u] = Id;                // firstInstance
}
