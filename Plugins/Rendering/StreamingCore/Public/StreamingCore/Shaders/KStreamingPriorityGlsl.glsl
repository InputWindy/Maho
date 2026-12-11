
// KStreamingMinPriority / KStreamingMaxPriorityBeforeParents, frozen with KStreamingCoreAbiVersion.
const uint KStreamingMinPriority = 1u;
const uint KStreamingMaxPriorityBeforeParents = 0xFFFFFFE0u;
const uint KStreamingCategoryShift = 30u;
const uint KStreamingCategoryMask = 3u;

// The CPU twin is Maho::QuantizeStreamingPriority (StreamingFeedback.h). The `max(Priority, 0.0)` guard is
// spelled `(Priority > 0.0)` so a NaN maps to 0 on the CPU and the GPU alike.
uint QuantizeStreamingPriority(uint Category, float Priority)
{
  const uint Bits = floatBitsToUint((Priority > 0.0) ? Priority : 0.0);
  return clamp((Category << KStreamingCategoryShift) | (Bits >> 2), KStreamingMinPriority,
    KStreamingMaxPriorityBeforeParents);
}

// The CPU twin is Maho::PromoteStreamingPriority: +Bump, saturated at the reserved ceiling.
uint PromoteStreamingPriority(uint Priority, uint Bump)
{
  return min(Priority + Bump, KStreamingMaxPriorityBeforeParents);
}
