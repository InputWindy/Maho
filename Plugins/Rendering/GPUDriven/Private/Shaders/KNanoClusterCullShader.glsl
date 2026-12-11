
#define K_BUCKETS 4u
// GENERATED, in this order: `Shaders/Blocks/InstanceTable.block` (12),
// `Shaders/Blocks/MeshRanges.block` (13) and `Shaders/Blocks/DrawCommands.block` (14) -- the exact
// three blocks the Phase-1 cull writes and this pass appends to. `BuildNanoClusterCullShaderSource`
// splices them here, where these three declarations used to sit.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/NanoQueueCounts.block` (`std430` buffer, literal `binding 15`, the SHARED
// eleven-word bucket counters -- the same shape `DrawCount.block` gives the flat cull, on this pass's slot 3).
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 4) uniform sampler2D uHzb;

void main()
{
  const uint QueueBase = uint(uView.uNano.x);
  const uint Count     = uWords[QueueBase + K_NANO_W_CLUSTERS];
  const uint Index     = gl_GlobalInvocationID.x;
  if (Index >= Count)
  {
    return;
  }
  const uint EntryBase  = QueueBase + K_NANO_CLUSTER_BASE + Index * 2u;
  const uint InstanceId = uWords[EntryBase + 0u];
  const uint RangeIndex = uWords[EntryBase + 1u];
  if (InstanceId >= uint(uView.uParams.x) || RangeIndex >= uint(uView.uParams.z))
  {
    return;
  }

  const Instance  Inst  = uInstances[InstanceId];
  const MeshRange Range = uRanges[RangeIndex];
  if ((Range.Range.w & 2u) != 0u)
  {
    return; // a not-resident page contributes no geometry
  }
  if (!PassesClusterLodCut(Inst, Range))
  {
    return;
  }
  if (!GDPassesNormalCone(Inst, Range))
  {
    return;
  }

  const float MaxScale = NanoInstanceMaxScale(Inst.Model);
  const vec3  ClusterCenter = (Inst.Model * vec4(Range.LocalBounds.xyz, 1.0)).xyz;
  const float ClusterRadius = max(Range.LocalBounds.w, 0.0) * MaxScale;
  if (NanoOccluded(uHzb, ClusterCenter, ClusterRadius))
  {
    return;
  }

  // The plan-B echo of "how many clusters the cut kept", for the stats accessor.
  atomicAdd(uWords[QueueBase + K_NANO_W_VISIBLE], 1u);

  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Slot   = atomicAdd(uCounts[Bucket], 1u);
  if (Slot >= uint(uView.uParams.y))
  {
    atomicAdd(uCounts[K_BUCKET_OVERFLOW_SLOT], 1u);
    return;
  }
  const uint Cmd = (Bucket * uint(uView.uParams.y) + Slot) * 5u;
  uWords[Cmd + 0u] = Range.Range.y;
  uWords[Cmd + 1u] = 1u;
  uWords[Cmd + 2u] = Range.Range.x;
  uWords[Cmd + 3u] = Range.Range.z;
  uWords[Cmd + 4u] = InstanceId;
}
