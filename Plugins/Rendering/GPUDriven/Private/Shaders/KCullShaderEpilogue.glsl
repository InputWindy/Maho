

// The WHOLE hierarchical-Z pyramid (P3.2 / P3.2g), as a sampled image: the cull only reads it, and it must
// be the full-mip view -- `textureQueryLevels` reports ONE level for a single-level view, which would silently
// pin every instance to mip 0.
layout(set = 0, binding = 4) uniform sampler2D uHzb;

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }

  // The hierarchy gate: the TLAS walk ALREADY decided whether this instance's bounding box touches the
  // view's frustum. A zero bit is a provable reject, so every fetch / projection / HZB tap below is
  // skipped -- which is exactly the work the hierarchy exists to save.
  if (uView.uBvh.x > 0.5)
  {
    const uint  MaskWidth = uint(uView.uBvh.y);
    const ivec2 Texel     = ivec2(int(Id % MaskWidth), int(Id / MaskWidth));
    if (texelFetch(uBvhMask, Texel, 0).r == 0u)
    {
      return;
    }
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  // Plan B: the NanoObject passes own these rows (see `K_NANO_INSTANCE_FLAG`).
  if ((Inst.Meta.w & K_NANO_INSTANCE_FLAG) != 0u)
  {
    return;
  }
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z))
  {
    return; // a stale MeshId: never draw it with another mesh's range
  }
  const MeshRange Range = uRanges[RangeIndex];

  // A page that is not resident has no geometry in the physical pool: the cull must skip it (never emit a
  // draw against a window that was evicted) and let its parent cluster cover the region.
  if ((Range.Range.w & 2u) != 0u)
  {
    return;
  }

  // -- NM-02: the node-layer CANDIDATE MASK `GPUDriven.HierarchyCull` published 
  //
  // The traversal set ONE bit per (instance, cluster) pair whose leaf band survived its node-level
  // frustum / LOD-window / HZB pruning, in the tail of the command buffer this pass already owns
  // (`word == bucketCapacity * 21`). A zero bit is a PROVABLE reject, so every fetch / projection / HZB tap
  // below is skipped; it can only ever skip a reject, so the visible set (and every pixel) is unchanged.
  // The mask is read only for a range that DECLARES a node table (`CustomFlags` bits 0..11 != 0).
  if ((uint(uView.uLod.w) & 16u) != 0u && (Range.Material.w & K_NANO_SLOT_MASK) != 0u)
  {
    const uint MaskBase = uint(uView.uParams.y) * 21u;
    const uint Bits     = Id * uint(uView.uParams.z) + RangeIndex;
    if ((uWords[MaskBase + (Bits >> 5u)] & (1u << (Bits & 31u))) == 0u)
    {
      return;
    }
  }

  const float Radius = Inst.Bounds.w;
  if (Radius > 0.0)
  {
    for (int Plane = 0; Plane < 6; ++Plane)
    {
      if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
      {
        return; // fully outside this plane
      }
    }
  }

  // -- Cluster-LOD cut: AFTER the frustum, BEFORE the occlusion test 
  //
  // Order matters twice over: a cluster outside the current cut is not drawn AND is not queued for Phase 2
  // (the queue is "occluded, re-test me", never "not in this LOD"), and the cut is cheaper than the five
  // HZB fetches it saves. One object therefore costs one resident GPU scene whose visible cluster count
  // follows the camera instead of its triangle count.
  if (!PassesClusterLodCut(Inst, Range))
  {
    return;
  }

  // -- NM-10: the GPU normal-cone back-face test 
  //
  // BEFORE the HZB taps on purpose: a cluster whose whole cone faces away is rejected with 4 bytes of the
  // range record, while the occlusion test below costs five texture fetches and a mip solve. The counter it
  // bumps is the SAME drained block the overflow counters use, so `FGPUDrivenWave3Stats` can attribute the
  // rejected clusters without a second readback.
  if (!GDPassesNormalCone(Inst, Range))
  {
    atomicAdd(uCounts[K_BUCKETS * 2u + 2u], 1u);
    return;
  }

  // Hierarchical-Z test (P3.2). Conservative by construction: the NEAR edge of the bound is compared
  // against the MINIMUM (farthest) occluder its whole screen rectangle covers, so a box that merely
  // touches the occluder stays visible.
  if (uView.uParams.w > 0.5 && Radius > 0.0)
  {
    // Walk the bound TOWARD the eye by its radius and project THAT point: it is the nearest depth the
    // bound can produce, which is what makes the test conservative. A `radius / w` shortcut is wrong by
    // an order of magnitude (w is distance, not the depth gradient). The length guard keeps a degenerate
    // "camera at the bound centre" from reaching `normalize(vec3(0))`, whose NaN would make the compare
    // unpredictable instead of merely conservative.
    const vec3  ToEye     = uView.uCameraPos.xyz - Inst.Bounds.xyz;
    const float ToEyeDist = length(ToEye);
    const vec3  ToEyeUnit = (ToEyeDist > 1.0e-4) ? (ToEye / ToEyeDist) : vec3(0.0, 0.0, 1.0);
    const vec4  NearClip  = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEyeUnit * Radius, 1.0);
    const float NearZ     = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
    // NM-14: CEIL (not truncate) the OBJECT's near depth. Reverse-Z means a LARGER value is NEARER, so
    // flooring this one would report the bound as farther than it is and cull a box that merely touches its
    // occluder. `Hzb::EncodeObjectNearDepth16` is the same rule on the CPU side.
    const uint  Near16    = uint(ceil(NearZ * 65535.0));
    if (OccludedByPyramid(uHzb, Inst.Bounds.xyz, Radius, Near16))
    {
      // Queue it instead of dropping it: Phase 2 re-tests this list against the pyramid built from
      // THIS frame, which is the only way a newly revealed instance survives.
      // ONE shared queue, so ONE shared counter: the bucket travels inside the packed entry. Using the
      // per-bucket counter here would let bucket 0 and bucket 1 both claim slot 0 of the same list.
      const uint Bucket     = min(Inst.Meta.z, uint(K_BUCKETS - 1));
      const uint Slot       = atomicAdd(uCounts[K_BUCKETS], 1u);
      const uint DeferredAt = 4u * uint(uView.uParams.y) * 5u; // the command windows, then this list
      if (Slot < uint(uView.uParams.y))
      {
        uWords[DeferredAt + Slot] = (Id << 2u) | Bucket;
      }
      else
      {
        // NM-12: a full deferred queue DROPS a candidate recovery, so it is counted instead of ignored.
        atomicAdd(uCounts[K_DEFERRED_OVERFLOW_SLOT], 1u);
      }
      return;
    }
  }

  // -- NM-10: the HW/SW raster SPLIT 
  //
  // A cluster whose projected radius is below `LodScaleHW` PIXELS cannot fill a triangle properly: the
  // hardware path still pays a setup and a 2x2 quad for it. UE splits at
  // `NaniteClusterCulling.usf:313-338`; this does the same with the same per-view bias and hands the cluster
  // to `GPUDriven.SwRaster` through a self-contained 128 B job. It exists only when the SW rasteriser is
  // armed AND the view rasterises into the visibility buffer (its output is bridged back into the SAME
  // depth + visibility targets); otherwise every cluster takes its hardware bucket, byte for byte as before.
  if ((uint(uView.uLod.w) & 32u) != 0u)
  {
    const float MaxScale = max(max(length(Inst.Model[0].xyz), length(Inst.Model[1].xyz)),
                              length(Inst.Model[2].xyz));
    const vec3  SharedCenter = (Inst.Model * vec4(Range.ParentBounds.xyz, 1.0)).xyz;
    const float SharedRadius = max(Range.ParentBounds.w, 0.0) * MaxScale;
    const float Dist = max(length(SharedCenter - uView.uCameraPos.xyz) - SharedRadius, 1.0e-3);
    const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);
    const float K = (MaxScale * ProjScale * max(uView.uLod.x, 1.0e-4)) / Dist;
    // The cluster's own sphere in PIXELS: `uSw.y` is `screenHeight * 0.5`, the pixels one NDC unit spans.
    if (max(Range.LocalBounds.w, 0.0) * K * uView.uSw.y <= uView.uSw.x)
    {
      const uint MaskWords = (uint(uView.uParams.x) * uint(uView.uParams.z) + 31u) / 32u;
      const uint JobBase   = ((uint(uView.uParams.y) * 21u + MaskWords + 63u) / 64u) * 64u;
      // Word 5 of the counter block is this window's own counter (one of the three reserved words), and the
      // window is CLEARED, so the rasteriser dispatches over the whole window and empty slots return at once.
      const uint Slot = atomicAdd(uCounts[K_BUCKETS + 1u], 1u);
      if (Slot >= uint(uView.uParams.x))
      {
        atomicAdd(uCounts[K_BUCKET_OVERFLOW_SLOT], 1u);
        return;
      }
      const uint Job = JobBase + Slot * 32u; // 32 words = one 128 B `FGPUDrivenSwJob`
      vec4 Rows[4];
      Rows[0] = Inst.Model[0];
      Rows[1] = Inst.Model[1];
      Rows[2] = Inst.Model[2];
      Rows[3] = Inst.Model[3];
      for (uint Index = 0u; Index < 16u; ++Index)
      {
        uWords[Job + Index] = floatBitsToUint(Rows[Index >> 2u][Index & 3u]);
      }
      uWords[Job + 16u] = floatBitsToUint(Range.Min.x);
      uWords[Job + 17u] = floatBitsToUint(Range.Min.y);
      uWords[Job + 18u] = floatBitsToUint(Range.Min.z);
      uWords[Job + 19u] = floatBitsToUint(Range.Min.w);
      uWords[Job + 20u] = floatBitsToUint(Range.Extent.x);
      uWords[Job + 21u] = floatBitsToUint(Range.Extent.y);
      uWords[Job + 22u] = floatBitsToUint(Range.Extent.z);
      uWords[Job + 23u] = floatBitsToUint(Range.Extent.w);
      uWords[Job + 24u] = Range.Range.x; // FirstIndex
      uWords[Job + 25u] = Range.Range.y; // IndexCount
      uWords[Job + 26u] = Range.Range.z; // VertexBase
      uWords[Job + 27u] = Id + 1u;       // InstanceId + 1 (`0` = an EMPTY slot)
      uWords[Job + 28u] = RangeIndex;    // the mesh range (the VisBuffer's `g` word needs it)
      uWords[Job + 29u] = 0u;
      uWords[Job + 30u] = 0u;
      uWords[Job + 31u] = 0u;
      return;                            // the SW rasteriser owns this cluster now
    }
  }

  // Bucket the instance into its render-state run. `uParams.y` is the PER-BUCKET capacity, so each bucket
  // owns a fixed window of the command table and the draw stage knows the stride without any CPU bookkeeping.
  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Slot = atomicAdd(uCounts[Bucket], 1u);
  if (Slot >= uint(uView.uParams.y))
  {
    // NM-12: this bucket's window is full, so this VISIBLE cluster cannot be drawn. That used to be a
    // silent `return` -- the one class of bug where the picture is missing a chunk and no counter points at
    // it. The tail slot of this block records it; the CPU drains it at a frame boundary, reports it in
    // `FGPUDrivenFrameStats::BucketOverflowCount` and grows the capacity for the next frame.
    atomicAdd(uCounts[K_BUCKET_OVERFLOW_SLOT], 1u);
    return;
  }

  const uint Base = (Bucket * uint(uView.uParams.y) + Slot) * 5u;
  uWords[Base + 0u] = Range.Range.y; // indexCount
  uWords[Base + 1u] = 1u;            // instanceCount
  uWords[Base + 2u] = Range.Range.x; // firstIndex
  uWords[Base + 3u] = Range.Range.z; // vertexOffset (bit pattern; always non-negative here)
  uWords[Base + 4u] = Id;            // firstInstance -> the instance record the VS reads
}
