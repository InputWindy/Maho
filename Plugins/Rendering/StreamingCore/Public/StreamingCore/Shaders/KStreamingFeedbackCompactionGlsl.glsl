
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// The four declarations below are GENERATED, and each marker is spliced IN FILE ORDER by
// `Maho::StreamingCoreDetail::BuildKernelSource` (`Private/StreamingCoreShaderBlocks.h`), which is also
// what pins the three storage slots as ONE contiguous Set 0 run at compile time.
//
// Set 0 storage slot 0 (`KStorageBufferBindingBase + 0`): the request array, read-only in this pass.
// Generated from `Shaders/Blocks/StreamingHashInput.block`.
//@MAHO_UBO_BLOCK@
// Set 0 storage slot 1 (`KStorageBufferBindingBase + 1`): the hash table, READ-WRITE (the claim protocol
// is an `atomicCompSwap` + two `atomicAdd`s). Generated from `Shaders/Blocks/StreamingHashTable.block`.
//@MAHO_UBO_BLOCK@
// Set 0 storage slot 2 (`KStorageBufferBindingBase + 2`): the telemetry counters, READ-WRITE.
// Generated from `Shaders/Blocks/StreamingHashStats.block`.
//@MAHO_UBO_BLOCK@
// The push constant (the probe budget and the table shape).
// Generated from `Shaders/Blocks/StreamingCompactionPush.block`.
//@MAHO_UBO_BLOCK@

// Ported from UE 5.6 Engine/Shaders/Private/Hash.ush:17-25 (MurmurMix).
uint MurmurMix(uint Hash)
{
  Hash ^= Hash >> 16;
  Hash *= 0x85ebca6bu;
  Hash ^= Hash >> 13;
  Hash *= 0xc2b2ae35u;
  Hash ^= Hash >> 16;
  return Hash;
}

// Ported from UE 5.6 Engine/Shaders/Private/Hash.ush:5-15 (MurmurAdd).
uint MurmurAdd(uint Hash, uint Element)
{
  Element *= 0xcc9e2d51u;
  Element = (Element << 15) | (Element >> (32u - 15u));
  Element *= 0x1b873593u;
  Hash ^= Element;
  Hash = (Hash << 13) | (Hash >> (32u - 13u));
  Hash = Hash * 5u + 0xe6546b64u;
  return Hash;
}

// Ported from UE 5.6 GPUFeedbackCompaction.usf:76-83 (GetHashKey(uint2)).
// The CPU twin is Maho::StreamingFeedbackHashKey. `| 1u` forces the key non-zero so that `0` unambiguously
// means EMPTY BUCKET: the claim CAS compares against 0, so a zero hash would be an unclaimable page.
uint StreamingFeedbackHashKey(uint ResourceIdCategory, uint PageStartNumPages)
{
  return MurmurAdd(MurmurMix(ResourceIdCategory), PageStartNumPages) | 1u;
}

void main()
{
  const uint ThreadId = gl_GlobalInvocationID.x;
  if (ThreadId >= uCompact.ThreadCount)
  {
    return;
  }

  const uint Base = ThreadId * 4u;
  const uint Key = StreamingFeedbackHashKey(uRequests[Base + 0u], uRequests[Base + 1u]);
  const uint Home = Key & uCompact.BucketMask;

  for (uint Step = 0u; Step < uCompact.MaxProbeSteps; ++Step)
  {
    const uint Bucket = (Home + Step) & uCompact.BucketMask;
    const uint StoredKey = uTable[Bucket * 4u];

    if (StoredKey == 0u)
    {
      // The ONE sanctioned claim: whoever swaps 0 -> Key owns the bucket (and is its only writer).
      const uint Prev = atomicCompSwap(uTable[Bucket * 4u], 0u, Key);
      if (Prev == 0u)
      {
        uTable[Bucket * 4u + 1u] = ThreadId;
        atomicAdd(uTable[Bucket * 4u + 2u], 1u);
        atomicAdd(uStats[1], 1u);
        atomicAdd(uStats[2], 1u);
        return;
      }
      // RACE RESOLUTION (the whole point of the CAS): a peer claimed this bucket between our read and our
      // swap. If it stored OUR key, this request is a duplicate and MERGES here -- treating it as a
      // different key would let one page occupy a bucket per overflowing thread, which fills the table with
      // duplicates and turns the compaction into an overflow generator.
      if (Prev == Key)
      {
        atomicAdd(uTable[Bucket * 4u + 2u], 1u);
        atomicAdd(uStats[2], 1u);
        return;
      }
      // A genuinely different key won the slot: keep probing (UE's `continue`).
      continue;
    }

    if (StoredKey == Key)
    {
      // Same page: accumulate the hit count. The source index belongs to the winner and is NOT rewritten.
      atomicAdd(uTable[Bucket * 4u + 2u], 1u);
      atomicAdd(uStats[2], 1u);
      return;
    }
    // A genuine hash collision between two different requests: linear-probe (UE's `continue`).
  }

  // Probe budget exhausted: NEVER a silent drop.
  atomicAdd(uStats[0], 1u);
}
