
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// Set 0 binding 12 == KStorageBufferBindingBase + 0: the compose-object array (10 vec4 per record).
// GENERATED from `Private/Shaders/Blocks/SdfComposeObjects.block`; the marker below is where this
// hand-written declaration used to sit, and `SpliceBlockDeclarations` (VoxelSDFShaders.h) replaces it.
//@MAHO_UBO_BLOCK@

// Set 0 binding 13 == KStorageBufferBindingBase + 1: [0] = live count, [1..] = object indices.
// GENERATED from the READ/WRITE variant, `Private/Shaders/Blocks/SdfCulledObjects.block` (this kernel
// appends with `atomicAdd`, so it may not be `readonly`).
//@MAHO_UBO_BLOCK@

// GENERATED from `Private/Shaders/Blocks/SdfCullPush.block`: the three `vec4` rows the kernel reads as
// `uPush.*` (the marker is where `layout(push_constant) uniform SdfCullPush { ... } uPush;` used to sit).
//@MAHO_UBO_BLOCK@

const uint SDF_OBJECT_WORDS  = 10u;
const uint SDF_FLAG_ENABLED  = 4u;

void main()
{
  const uint ObjectIndex = gl_GlobalInvocationID.x;
  if (ObjectIndex >= uPush.uCounts.x || ObjectIndex >= uPush.uCounts.y)
  {
    return;
  }

  const uint Base   = ObjectIndex * SDF_OBJECT_WORDS;
  const vec4 Bounds = uObjectWords[Base + 1u];
  const uint Flags  = floatBitsToUint(Bounds.w);
  if ((Flags & SDF_FLAG_ENABLED) == 0u)
  {
    return;
  }

  const vec3 Center = uObjectWords[Base + 0u].xyz;
  const vec3 Extent = Bounds.xyz;
  // The ring box padded by the influence radius: `abs(delta) - (ringExtent + influence) - extent`.
  const vec3 Padded = uPush.uRingExtent.xyz + vec3(uPush.uRingCenterRadius.w);
  const vec3 Delta  = abs(Center - uPush.uRingCenterRadius.xyz) - (Padded + Extent);
  if (any(greaterThan(Delta, vec3(0.0))))
  {
    return;
  }

  // `atomicAdd(mem, data)` returns the PREVIOUS value, which is the slot this object compacted into -- the
  // portable spelling of UE's `InterlockedAdd(uCulledCount, 1U, Slot)` (`GlobalDistanceField.usf:104-149`).
  const uint Slot = atomicAdd(uCulledCount, 1u);
  if (Slot < uPush.uCounts.y)
  {
    uCulledIndices[Slot] = ObjectIndex;
  }
}
