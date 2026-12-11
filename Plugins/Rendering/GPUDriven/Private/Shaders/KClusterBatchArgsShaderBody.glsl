
layout(local_size_x = 1) in;

// GENERATED: the trim kernel's view of the SAME batch buffer -- `Shaders/Blocks/ClusterBatchArgsBuffer.block`
// (`std430` buffer, literal `binding 12`: this pipeline declares exactly one storage slot, so the buffer
// it reads sits at slot 0 here while the append kernel writes it at slot 1).
//@MAHO_UBO_BLOCK@

// GENERATED: `Shaders/Blocks/ClusterBatchArgsPush.block` (16 B, four scalars).
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Capacity = uPush.uCapacity;
  const uint Sw = uBatch[0];
  const uint Hw = uBatch[1];
  uint SafeSw = Sw;
  uint SafeHw = Hw;
  uint Collision = 0u;
  uint Trimmed = 0u;
  if (Sw > Capacity || Hw > Capacity || (Sw + Hw) > Capacity)
  {
    // `max(Capacity - OffsetSW - TotalHW, 0)`, exactly like `NaniteClusterCulling.usf:939-940`.
    const int MaxSw = max(int(Capacity) - int(Hw), 0);
    const int MaxHw = max(int(Capacity) - int(Sw), 0);
    SafeSw = uint(min(int(Sw), MaxSw));
    SafeHw = uint(min(int(Hw), MaxHw));
    Collision = 1u;
    Trimmed = (Sw + Hw) - SafeSw - SafeHw;
  }
  uBatch[4] = Trimmed;
  uBatch[5] = Collision;
  uBatch[6] = SafeSw;
  uBatch[7] = SafeHw;
}
