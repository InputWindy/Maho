
layout(local_size_x = GD_BIN_GROUP_SIZE) in;

// 32 B: `FGPUDrivenShadeBinGpu` (`A` = count / written / start / end, `B` = cursor / full / loose / pad).
struct ShadingBin
{
  uvec4 A;
  uvec4 B;
};

layout(set = 0, binding = 12) readonly buffer PixelBinIds { uint uPixelBins[]; };
// GENERATED, in this order: `Shaders/Blocks/ShadingBins.block` (`std430` buffer, literal `binding 13`, the
// 32 B `ShadingBin` record -- still DEFINED above, the `.block`'s record is `external`) and
// `Shaders/Blocks/ShadingBinArgs.block` (`std430` buffer, literal `binding 14`, one `uvec4` per bin).
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// GENERATED, in this order: `Shaders/Blocks/CompactElements.block` (slot 3, `binding 15`) and
// `Shaders/Blocks/BinCounters.block` (slot 4, `binding 16`). `BuildVgClosedLoopShader` splices them
// here, where these two declarations used to sit.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// GENERATED: `Shaders/Blocks/ShadeBinPush.block` (16 B, one `uvec4`) -- ONE range for all four passes
// (`GD_BIN_PASS`), which is what the `#define`-selected body requires.
//@MAHO_UBO_BLOCK@

#define KD_BIN_EMPTY 0xFFFFFFFFu
#define KD_BIN_GROUP 64u

// Counter slots (`EGPUDrivenShadeBinCounterType`).
#define KD_SHADE_ALLOCATOR      0u
#define KD_SHADE_ACTIVE_BINS    1u
#define KD_SHADE_VALIDATE_FAIL  2u
#define KD_SHADE_SCATTERED      3u
#define KD_SHADE_TOTAL_PIXELS   4u
#define KD_SHADE_EMPTY_DISPATCH 5u
#define KD_SHADE_FULL_TILES     6u
#define KD_SHADE_LOOSE_ELEMENTS 7u

#if GD_BIN_PASS == 0
// ── PASS 1: COUNT (one invocation per 2x2 QUAD) ────────────────────────────────────────────────
void main()
{
  const uint Width  = uPush.uParams.x;
  const uint Height = uPush.uParams.y;
  const uint Bins   = uPush.uParams.z;
  if (Width == 0u || Height == 0u || Bins == 0u)
  {
    return;
  }
  const uint QuadWidth  = (Width + 1u) / 2u;
  const uint QuadHeight = (Height + 1u) / 2u;
  const uint QuadIndex  = gl_GlobalInvocationID.x;
  if (QuadIndex >= QuadWidth * QuadHeight)
  {
    return;
  }
  const uint QuadX = QuadIndex % QuadWidth;
  const uint QuadY = QuadIndex / QuadWidth;

  uint Ids[4] = uint[4](KD_BIN_EMPTY, KD_BIN_EMPTY, KD_BIN_EMPTY, KD_BIN_EMPTY);
  uint ActiveMask = 0u;
  for (uint Lane = 0u; Lane < 4u; ++Lane)
  {
    const uint X = QuadX * 2u + (Lane & 1u);
    const uint Y = QuadY * 2u + (Lane >> 1u);
    if (X >= Width || Y >= Height)
    {
      continue;
    }
    const uint Bin = uPixelBins[Y * Width + X];
    if (Bin == KD_BIN_EMPTY || Bin >= Bins)
    {
      continue;
    }
    Ids[Lane] = Bin;
    ActiveMask |= (1u << Lane);
  }
  if (ActiveMask == 0u)
  {
    return;
  }

  const uint FirstBin = Ids[0];
  bool bSameBin = true;
  for (uint Lane = 1u; Lane < 4u; ++Lane)
  {
    if ((ActiveMask & (1u << Lane)) != 0u && Ids[Lane] != FirstBin)
    {
      bSameBin = false;
      break;
    }
  }

  for (uint Lane = 0u; Lane < 4u; ++Lane)
  {
    if ((ActiveMask & (1u << Lane)) == 0u)
    {
      continue;
    }
    atomicAdd(uBins[Ids[Lane]].A.x, 1u);
    atomicAdd(uCounters[KD_SHADE_TOTAL_PIXELS], 1u);
  }

  if (bSameBin && ActiveMask == 0xFu)
  {
    atomicAdd(uBins[FirstBin].B.y, 1u);
    atomicAdd(uCounters[KD_SHADE_FULL_TILES], 1u);
  }
  else
  {
    for (uint Lane = 0u; Lane < 4u; ++Lane)
    {
      if ((ActiveMask & (1u << Lane)) != 0u)
      {
        atomicAdd(uBins[Ids[Lane]].B.z, 1u);
        atomicAdd(uCounters[KD_SHADE_LOOSE_ELEMENTS], 1u);
      }
    }
  }
}
#elif GD_BIN_PASS == 1
// ── PASS 2: RESERVE (ONE 256-thread workgroup: shared-memory exclusive scan + one atomic of the total) ──
shared uint GroupPrefix[256];
shared uint GroupTotal;

void main()
{
  const uint Bin = gl_LocalInvocationIndex;
  const uint Bins = uPush.uParams.z;
  const uint Count = (Bin < Bins) ? uBins[Bin].A.x : 0u;

  // Hillis-Steele inclusive scan over the block (deterministic: same order on every device).
  GroupPrefix[Bin] = Count;
  barrier();
  for (uint Offset = 1u; Offset < 256u; Offset <<= 1u)
  {
    const uint Value = (Bin >= Offset) ? GroupPrefix[Bin - Offset] : 0u;
    barrier();
    GroupPrefix[Bin] += Value;
    barrier();
  }
  const uint Inclusive = GroupPrefix[Bin];
  const uint Exclusive = Inclusive - Count;
  if (Bin == 0u)
  {
    // ONE atomic for the whole block: with a single group the allocator starts at `0`, so the resulting
    // ranges are exactly the CPU twin's (a multi-group dispatch would add the previous group's total).
    // GLSL's `atomicAdd` RETURNS the pre-add value, which is the `RangeStart` the block's first bin gets.
    GroupTotal = atomicAdd(uCounters[KD_SHADE_ALLOCATOR], GroupPrefix[255]);
  }
  barrier();

  if (Bin >= Bins)
  {
    return;
  }
  uBinArgs[Bin] = uvec4(0u, 1u, 1u, 0u);
  const uint RangeStart = GroupTotal + Exclusive;
  // EVERY bin publishes its range, an EMPTY one included: an empty bin's `[start, end)` is the running offset
  // it did not consume, which is exactly what makes the VALIDATE pass's "previous bin's RangeEnd" comparison
  // work across a run of empty bins (and what the CPU twin's `ShadingBinApplyReserve` writes too).
  uBins[Bin].A.z = RangeStart;
  uBins[Bin].A.w = RangeStart + Count;
  uBins[Bin].B.x = RangeStart;
  if (Count == 0u)
  {
    return;
  }
  atomicAdd(uCounters[KD_SHADE_ACTIVE_BINS], 1u);
  uBinArgs[Bin] = uvec4((Count + KD_BIN_GROUP - 1u) / KD_BIN_GROUP, 1u, 1u, 0u);
}
#elif GD_BIN_PASS == 2
// ── PASS 3: SCATTER (one invocation per PIXEL) ─────────────────────────────────────────────────
void main()
{
  const uint Width  = uPush.uParams.x;
  const uint Height = uPush.uParams.y;
  const uint Bins   = uPush.uParams.z;
  const uint Pixel  = gl_GlobalInvocationID.x;
  if (Pixel >= Width * Height || Bins == 0u)
  {
    return;
  }
  const uint Bin = uPixelBins[Pixel];
  if (Bin == KD_BIN_EMPTY || Bin >= Bins)
  {
    return;
  }
  if (uBins[Bin].A.x == 0u)
  {
    return;
  }
  const uint Slot = atomicAdd(uBins[Bin].B.x, 1u);
  if (Slot >= uBins[Bin].A.w)
  {
    return;  // a stale range: VALIDATE reports the mismatch
  }
  uCompact[Slot] = Pixel;
  atomicAdd(uBins[Bin].A.y, 1u);
  atomicAdd(uCounters[KD_SHADE_SCATTERED], 1u);
}
#else
// ── PASS 4: VALIDATE (ONE 256-thread workgroup: contiguity + conservation + the compact dispatch) ───
shared uint GroupPrefix[256];

void main()
{
  const uint Bin  = gl_LocalInvocationIndex;
  const uint Bins = uPush.uParams.z;
  const uint Count = (Bin < Bins) ? uBins[Bin].A.x : 0u;

  GroupPrefix[Bin] = Count;
  barrier();
  for (uint Offset = 1u; Offset < 256u; Offset <<= 1u)
  {
    const uint Value = (Bin >= Offset) ? GroupPrefix[Bin - Offset] : 0u;
    barrier();
    GroupPrefix[Bin] += Value;
    barrier();
  }
  // The per-bin ranges are STORED by RESERVE, so the contiguity check below reads those instead of
  // recomputing them (the shared scan is only needed to prove the ranges tile `[0, Allocator)`).
  barrier();

  if (Bin == 0u)
  {
    uint Failures = 0u;
    uint EmptyDispatches = 0u;
    uint ActiveBins = 0u;
    for (uint Index = 0u; Index < Bins; ++Index)
    {
      const uint ElementCount = uBins[Index].A.x;
      const uint WrittenCount = uBins[Index].A.y;
      const uint RangeStart   = uBins[Index].A.z;
      const uint RangeEnd     = uBins[Index].A.w;
      const uint ArgsX        = uBinArgs[Index].x;
      if (ElementCount != WrittenCount)
      {
        ++Failures;
      }
      if (ElementCount == 0u)
      {
        if (ArgsX != 0u)
        {
          ++EmptyDispatches;
        }
        continue;
      }
      ++ActiveBins;
      if (ArgsX == 0u)
      {
        ++EmptyDispatches;
      }
      if (RangeEnd != RangeStart + ElementCount
          || RangeStart != (Index == 0u ? 0u : uBins[Index - 1u].A.w))
      {
        ++Failures;
      }
    }
    uCounters[KD_SHADE_VALIDATE_FAIL]  = Failures;
    uCounters[KD_SHADE_EMPTY_DISPATCH] = EmptyDispatches;
    uCounters[KD_SHADE_ACTIVE_BINS]    = ActiveBins;
    // The COMPACTED dispatch: `GroupCountX` is exactly the number of non-empty bins, i.e. no dispatch is
    // recorded for a bin no pixel reached (the M24 gap).
    uCounters[8]  = ActiveBins;
    uCounters[9]  = 1u;
    uCounters[10] = 1u;
    uCounters[11] = 0u;
  }
}
#endif
