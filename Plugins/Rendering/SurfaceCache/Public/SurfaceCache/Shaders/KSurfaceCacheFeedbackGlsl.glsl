
// ── Maho W3-2 / SC-13: surface-cache feedback record + Murmur dedupe key ──────────────────────────
const uint KSC_FEEDBACK_CARD_MASK      = 0x00FFFFFFu;
const uint KSC_FEEDBACK_RESLEVEL_SHIFT = 24u;
const uint KSC_FEEDBACK_RESLEVEL_MASK  = 0xFFu;
const uint KSC_FEEDBACK_PAGE_MASK      = 0xFFu;
const uint KSC_FEEDBACK_HIT_MAX        = 0xFFFFu;

struct SurfaceCacheFeedbackEntry
{
  uint PackedA; // CardIndex (b0..23) | DesiredResLevel (b24..31)
  uint PackedB; // PageX (b0..7) | PageY (b8..15) | HitCount (b16..31)
};

SurfaceCacheFeedbackEntry SurfaceCacheMakeFeedback(uint CardIndex, uint DesiredResLevel, uint PageX,
  uint PageY, uint HitCount)
{
  SurfaceCacheFeedbackEntry Entry;
  Entry.PackedA = (CardIndex & KSC_FEEDBACK_CARD_MASK)
    | ((DesiredResLevel & KSC_FEEDBACK_RESLEVEL_MASK) << KSC_FEEDBACK_RESLEVEL_SHIFT);
  Entry.PackedB = (PageX & KSC_FEEDBACK_PAGE_MASK)
    | ((PageY & KSC_FEEDBACK_PAGE_MASK) << 8u)
    | (min(HitCount, KSC_FEEDBACK_HIT_MAX) << 16u);
  return Entry;
}

uint SurfaceCacheFeedbackCard(SurfaceCacheFeedbackEntry Entry)
{
  return Entry.PackedA & KSC_FEEDBACK_CARD_MASK;
}
uint SurfaceCacheFeedbackResLevel(SurfaceCacheFeedbackEntry Entry)
{
  return (Entry.PackedA >> KSC_FEEDBACK_RESLEVEL_SHIFT) & KSC_FEEDBACK_RESLEVEL_MASK;
}
uint SurfaceCacheFeedbackPageX(SurfaceCacheFeedbackEntry Entry) { return Entry.PackedB & 0xFFu; }
uint SurfaceCacheFeedbackPageY(SurfaceCacheFeedbackEntry Entry) { return (Entry.PackedB >> 8u) & 0xFFu; }
uint SurfaceCacheFeedbackHitCount(SurfaceCacheFeedbackEntry Entry) { return Entry.PackedB >> 16u; }

// Ported from UE 5.6 Hash.ush:5-25 (MurmurAdd / MurmurMix).
uint SurfaceCacheMurmurMix(uint Hash)
{
  Hash ^= Hash >> 16u;
  Hash *= 0x85ebca6bu;
  Hash ^= Hash >> 13u;
  Hash *= 0xc2b2ae35u;
  Hash ^= Hash >> 16u;
  return Hash;
}

uint SurfaceCacheMurmurAdd(uint Hash, uint Element)
{
  Element *= 0xcc9e2d51u;
  Element  = (Element << 15u) | (Element >> 17u);
  Element *= 0x1b873593u;
  Hash    ^= Element;
  Hash     = (Hash << 13u) | (Hash >> 19u);
  Hash     = Hash * 5u + 0xe6546b64u;
  return Hash;
}

// Ported from UE 5.6 GPUFeedbackCompaction.usf:76-83 (GetHashKey). The low bit is forced to 1 so that
// `0` can only ever mean "unclaimed bucket" in the compare-and-swap table -- the CPU twin is
// `Maho::StreamingFeedbackHashKey`, which makes the same choice for the same reason.
uint SurfaceCacheFeedbackHashKey(SurfaceCacheFeedbackEntry Entry)
{
  return SurfaceCacheMurmurAdd(SurfaceCacheMurmurMix(Entry.PackedA), Entry.PackedB) | 1u;
}

// The claim protocol (UE 5.6 GPUFeedbackCompaction.usf:110-180): linear probing with a bounded step
// count. `PrevKey == 0` -> the bucket is free and the caller must `atomicCompSwap(0, Key)`; a matching
// key -> `atomicAdd` the hit count; anything else -> probe the next bucket.
bool SurfaceCacheFeedbackProbeStep(uint PrevKey, uint Key, uint Step, uint MaxSteps, uint Mask,
  out uint OutNextStep, out bool bOutClaimed, out bool bOutGiveUp)
{
  bOutClaimed = (PrevKey == Key);
  bOutGiveUp  = false;
  OutNextStep = Step + 1u;
  if (bOutClaimed)
  {
    return true;
  }
  if (Step + 1u >= MaxSteps)
  {
    bOutGiveUp  = true;
    OutNextStep = Step;
    return false;
  }
  OutNextStep = (Step + 1u) & Mask;
  return false;
}
