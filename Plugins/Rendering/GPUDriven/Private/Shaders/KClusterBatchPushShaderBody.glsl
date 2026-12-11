
layout(local_size_x = 64) in;

// 16 B: `{ x = cluster index, y = floatBitsToUint(screen area), z = floatBitsToUint(edge length), w = 0 }`.
layout(set = 0, binding = 12) readonly buffer BatchClusters { uvec4 uClusters[]; };
// GENERATED: the append kernel's view of the batch buffer -- `Shaders/Blocks/ClusterBatchPushBuffer.block`
// (`std430` buffer, literal `binding 13`, one runtime-sized word array). `BuildVgClosedLoopShader` splices it
// at this marker, i.e. exactly where the hand-written declaration used to sit.
//@MAHO_UBO_BLOCK@

// GENERATED: `Shaders/Blocks/ClusterBatchPush.block` (16 B, four scalars -- one of them a `float` at
// byte 8, which std430 packs with no padding).
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Index = gl_GlobalInvocationID.x;
  if (Index >= uPush.uClusterCount || uPush.uCapacity == 0u)
  {
    return;
  }
  const uvec4 Record = uClusters[Index];
  const float EdgeLength = uintBitsToFloat(Record.z);
  // `ShouldUseSoftwareRaster`'s CPU twin: a micro-triangle cluster (its best-case screen edge is below the
  // threshold) goes to the LOW end, a large one to the HIGH end.
  const bool bSoftware = EdgeLength < uPush.uEdgeThreshold;
  const uint CursorWord = bSoftware ? 0u : 1u;
  const uint Local = atomicAdd(uBatch[CursorWord], 1u);

  if (Local >= uPush.uCapacity)
  {
    atomicAdd(uBatch[2], 1u);  // overflow: the queue's capacity was reached
    return;
  }
  const int Slot = bSoftware ? int(Local) : int(uPush.uCapacity) - 1 - int(Local);
  if (Slot < 0 || Slot >= int(uPush.uCapacity))
  {
    atomicAdd(uBatch[3], 1u);  // the index left `[0, Capacity)`: never write into a neighbour
    return;
  }
  uBatch[8u + uint(Slot)] = Record.x;
}
