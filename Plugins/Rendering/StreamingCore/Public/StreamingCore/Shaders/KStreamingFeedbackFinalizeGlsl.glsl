
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// The four declarations below are GENERATED, and each marker is spliced IN FILE ORDER by
// `Maho::StreamingCoreDetail::BuildKernelSource` (`Private/StreamingCoreShaderBlocks.h`).
//
// Set 0 storage slot 0 (`KStorageBufferBindingBase + 0`): the request array, read-only.
// Generated from `Shaders/Blocks/StreamingFinalizeInput.block`.
//@MAHO_UBO_BLOCK@
// Set 0 storage slot 1 (`KStorageBufferBindingBase + 1`): the hash table, read-only in this pass.
// Generated from `Shaders/Blocks/StreamingFinalizeTable.block`.
//@MAHO_UBO_BLOCK@
// Set 0 storage slot 2 (`KStorageBufferBindingBase + 2`): the compact unique-request output.
// Generated from `Shaders/Blocks/StreamingFinalizeOutput.block`.
//@MAHO_UBO_BLOCK@
// The push constant (the bucket walk bound and the compact capacity).
// Generated from `Shaders/Blocks/StreamingFinalizePush.block`.
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Bucket = gl_GlobalInvocationID.x;
  if (Bucket >= uFinal.BucketCount)
  {
    return;
  }

  const uint Key = uTable[Bucket * 4u];
  const uint Hits = uTable[Bucket * 4u + 2u];
  if (Key == 0u || Hits == 0u)
  {
    return;
  }

  // The hit total is accumulated for EVERY accepted bucket, including a bucket whose slot allocation
  // overflows the array: a request the GPU accepted must never vanish from the accounting.
  atomicAdd(uOut[2], Hits);

  const uint Slot = atomicAdd(uOut[0], 1u);
  if (Slot >= uFinal.MaxRequests)
  {
    atomicAdd(uOut[1], 1u);
    return;
  }

  const uint Source = uTable[Bucket * 4u + 1u];
  const uint SrcBase = Source * 4u;
  const uint OutBase = 3u + Slot * 5u;
  uOut[OutBase + 0u] = uRequests[SrcBase + 0u];
  uOut[OutBase + 1u] = uRequests[SrcBase + 1u];
  uOut[OutBase + 2u] = uRequests[SrcBase + 2u];
  uOut[OutBase + 3u] = Hits;
  uOut[OutBase + 4u] = Key;
}
