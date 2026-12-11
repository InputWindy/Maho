
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// The five declarations below are GENERATED, and each marker is spliced IN FILE ORDER by
// `Maho::StreamingCoreDetail::BuildKernelSource` (`Private/StreamingCoreShaderBlocks.h`), which is also
// what pins the four storage slots as ONE contiguous Set 0 run at compile time.
//
// Set 0 binding 12 (`KStorageBufferBindingBase + 0`): the dirty rows, 44 words each (16 B header + 8 +
// 16 + 16 float words). Generated from `Shaders/Blocks/InstanceScatterRows.block`.
//@MAHO_UBO_BLOCK@
// Set 0 binding 13 (`KStorageBufferBindingBase + 1`): the resident bounds table, 2 vec4 per instance.
// Generated from `Shaders/Blocks/InstanceBoundsTable.block`.
//@MAHO_UBO_BLOCK@
// Set 0 binding 14 (`KStorageBufferBindingBase + 2`): the resident meta table, 4 vec4 per instance.
// Generated from `Shaders/Blocks/InstanceMetaTable.block`.
//@MAHO_UBO_BLOCK@
// Set 0 binding 15 (`KStorageBufferBindingBase + 3`): the resident custom-data table, 4 vec4 per instance.
// Generated from `Shaders/Blocks/InstanceCustomTable.block`.
//@MAHO_UBO_BLOCK@
// The push constant (the row count and the resident capacity the kernel refuses to write past).
// Generated from `Shaders/Blocks/InstanceScatterPush.block`.
//@MAHO_UBO_BLOCK@

// The row layout is FIXED by FUnifiedInstanceScatterRowGpu: [0]=index [1]=generation [2]=flags
// [3]=reserved, [4..11]=bounds, [12..27]=meta, [28..43]=custom.
const uint KRowWords = 44u;
const uint KBoundsWord = 4u;
const uint KMetaWord = 12u;
const uint KCustomWord = 28u;

void main()
{
  const uint RowIndex = gl_GlobalInvocationID.x;
  if (RowIndex >= uScatter.RowCount)
  {
    return;
  }

  const uint Base = RowIndex * KRowWords;
  const uint InstanceIndex = uRows[Base + 0u];
  if (InstanceIndex >= uScatter.InstanceCapacity)
  {
    // An out-of-range slot is a CPU-side bug, not a GPU one: the pass refuses to write (a write past the
    // table would corrupt a neighbour's transform) and the module counts it as an overflow.
    return;
  }

  const uint BoundsBase = InstanceIndex * 2u;
  uBounds[BoundsBase + 0u] = uintBitsToFloat(uvec4(
    uRows[Base + KBoundsWord + 0u], uRows[Base + KBoundsWord + 1u],
    uRows[Base + KBoundsWord + 2u], uRows[Base + KBoundsWord + 3u]));
  uBounds[BoundsBase + 1u] = uintBitsToFloat(uvec4(
    uRows[Base + KBoundsWord + 4u], uRows[Base + KBoundsWord + 5u],
    uRows[Base + KBoundsWord + 6u], uRows[Base + KBoundsWord + 7u]));

  const uint MetaBase = InstanceIndex * 4u;
  for (uint Row = 0u; Row < 4u; ++Row)
  {
    const uint Source = Base + KMetaWord + Row * 4u;
    uMeta[MetaBase + Row] = uintBitsToFloat(uvec4(uRows[Source + 0u], uRows[Source + 1u],
      uRows[Source + 2u], uRows[Source + 3u]));
  }

  const uint CustomBase = InstanceIndex * 4u;
  for (uint Row = 0u; Row < 4u; ++Row)
  {
    const uint Source = Base + KCustomWord + Row * 4u;
    uCustom[CustomBase + Row] = uintBitsToFloat(uvec4(uRows[Source + 0u], uRows[Source + 1u],
      uRows[Source + 2u], uRows[Source + 3u]));
  }
}
