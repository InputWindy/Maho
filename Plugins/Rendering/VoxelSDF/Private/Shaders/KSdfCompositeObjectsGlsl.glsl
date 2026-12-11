
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// Set 0 binding 12/13/14 == KStorageBufferBindingBase + 0/1/2.
// All three storage blocks and the push range are GENERATED: each marker below sits at the EXACT position
// its hand-written declaration used to occupy, and `SpliceBlockDeclarations` (VoxelSDFShaders.h) replaces
// them IN THIS ORDER when the module assembles the kernel.
// GENERATED from `Private/Shaders/Blocks/SdfComposeObjects.block` (read-only here too).
//@MAHO_UBO_BLOCK@
// GENERATED from `Private/Shaders/Blocks/SdfCulledObjectsReadOnly.block`: this kernel only WALKS the list
// the cull kernel compacted, so its declaration stays `readonly`.
//@MAHO_UBO_BLOCK@
// GENERATED from `Private/Shaders/Blocks/SdfAssetWords.block`: the packed `R8` voxel arena.
//@MAHO_UBO_BLOCK@

// Set 0 binding 20 == KStorageImageBindingBase + 0: the cascade's ring, written in place.
// A 3D STORAGE VIEW: `VulkanResources.cpp` creates `VK_IMAGE_VIEW_TYPE_3D` per level for `Storage` textures.
layout(set = 0, binding = 20, r8) uniform image3D uClipmap;

// GENERATED from `Private/Shaders/Blocks/SdfCompositePush.block`: the five `vec4` rows the kernel reads as
// `uPush.*` (the marker is where `layout(push_constant) uniform SdfCompositePush { ... } uPush;` used to
// sit). `KSdfCompositePushBlockBytes` is the `VkPushConstantRange::size` the pipeline declares.
//@MAHO_UBO_BLOCK@

const uint  SDF_OBJECT_WORDS       = 10u;
const uint  SDF_FLAG_HAS_BLOCK     = 1u;
const uint  SDF_FLAG_ENABLED       = 4u;
const float SDF_ONE_SIDED_BAND     = 4.0;    // UE GlobalDistanceFieldUtils.ush:5
const uint  SDF_MAX_CULLED         = 256u;

// One trilinear tap set of an asset block, read from the `R8` arena as packed bytes.
// Byte-identical to the CPU `SampleVoxelBlockTrilinear`: the same normalisation, the same 8 corners,
// the same `(accum * 2 - 1) * MaxDistance` decode at the END (never per-tap).
float SdfBlockSample(uint WordOffset, uvec3 Resolution, vec3 ClampedLocal, vec3 Extent, float MaxDistance)
{
  vec3 Cell        = (2.0 * Extent) / vec3(Resolution);
  vec3 Continuous  = (ClampedLocal + Extent) / Cell - vec3(0.5);
  vec3 MaxIndex    = vec3(Resolution) - vec3(1.0);
  vec3 Voxel       = clamp(Continuous, vec3(0.0), MaxIndex);
  ivec3 Base       = ivec3(floor(Voxel));
  vec3 Frac        = Voxel - vec3(Base);

  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 Tap = min(Base + ivec3(X, Y, Z), ivec3(Resolution) - ivec3(1));
    uint Index = (uint(Tap.z) * Resolution.y + uint(Tap.y)) * Resolution.x + uint(Tap.x);
    uint Word  = uAssetWords[WordOffset + (Index >> 2u)];
    uint Shift = (Index & 3u) * 8u;
    float Value = float((Word >> Shift) & 0xFFu) / 255.0;
    float Weight = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                 * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                 * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * Value;
  }
  return (Accum * 2.0 - 1.0) * MaxDistance;
}

// Ported from UE 5.6 MeshDistanceFieldCommon.ush:9-32 (`DistanceToNearestSurfaceForObject`).
float SdfObjectDistance(uint ObjectIndex, vec3 P, float MaxQueryDistance)
{
  const uint Base = ObjectIndex * SDF_OBJECT_WORDS;

  const vec4 R0 = uObjectWords[Base + 2u];
  const vec4 R1 = uObjectWords[Base + 3u];
  const vec4 R2 = uObjectWords[Base + 4u];
  const vec3 Local = vec3(dot(R0.xyz, P) + R0.w, dot(R1.xyz, P) + R1.w, dot(R2.xyz, P) + R2.w);

  const vec3 Extent  = uObjectWords[Base + 5u].xyz;
  const vec3 Clamped = clamp(Local, -Extent, Extent);
  const vec3 Scale   = uObjectWords[Base + 7u].xyz;

  const vec3  ToBox   = (abs(Local) - Extent) * Scale;
  const float Outside = length(max(vec3(0.0), ToBox));
  const float Inside  = min(0.0, max(max(ToBox.x, ToBox.y), ToBox.z));
  const float DistanceToBox = Outside + Inside;

  const float Budget = max(MaxQueryDistance, 0.0);
  if (!(DistanceToBox < Budget))
  {
    return Budget;   // box-far: the object cannot influence this voxel at all
  }

  float Distance = DistanceToBox;
  const uint Flags = floatBitsToUint(uObjectWords[Base + 1u].w);
  const vec4 AssetRes = uObjectWords[Base + 8u];
  if ((Flags & SDF_FLAG_HAS_BLOCK) != 0u
      && AssetRes.x > 0.0 && AssetRes.y > 0.0 && AssetRes.z > 0.0)
  {
    // `LocalCenterRange.w` is the block's R8 decode range; `AssetParams.x` is its arena WORD offset.
    const float MaxEncoded = uObjectWords[Base + 6u].w;
    const float VolumeScale = min(Scale.x, min(Scale.y, Scale.z));
    const uint WordOffset   = uint(uObjectWords[Base + 9u].x);
    const uvec3 Resolution  = uvec3(uint(AssetRes.x), uint(AssetRes.y), uint(AssetRes.z));

    const float BlockDistance = SdfBlockSample(WordOffset, Resolution, Clamped, Extent, MaxEncoded);
    Distance = BlockDistance * VolumeScale + max(0.0, DistanceToBox);
    // Never let a negative block value stick out of the object's own box (UE `:28`).
    Distance = max(Distance, DistanceToBox);
  }
  return min(Distance, Budget);
}

void main()
{
  const uvec3 Local = gl_GlobalInvocationID.xyz;
  if (any(greaterThanEqual(Local, uPush.uBoxCountResolution.xyz)))
  {
    return;
  }

  const uint  Resolution  = uPush.uBoxCountResolution.w;
  const uvec3 Texel       = (uvec3(uPush.uBoxBeginInfluence.xyz) + Local) % Resolution;
  const float VoxelSize   = uPush.uRingCenterVoxelSize.w;
  const float Influence   = uPush.uBoxBeginInfluence.w;
  const float DecodeMax   = max(uPush.uWrapAnchorMaxDistance.w, 1.0e-6);

  const vec3 P = uPush.uWrapAnchorMaxDistance.xyz + vec3(Texel) * VoxelSize;

  // `MinDistance` starts at the influence radius, NOT at +inf (UE `:120`).
  float MinDistance = Influence;
  const float EarlyOut = VoxelSize * SDF_ONE_SIDED_BAND;
  // The LIVE count the cull kernel compacted (NOT the push constant: the push value is only the upper
  // bound the dispatch was sized for, and walking it blindly would read indices this frame never wrote).
  const uint ObjectCount = min(min(uPush.uCulled.x, uCulledCount), SDF_MAX_CULLED);

  for (uint Index = 0u; Index < ObjectCount; ++Index)
  {
    const uint ObjectIndex = uCulledIndices[Index];
    const float MaxQueryDistance = min(Influence, max(MinDistance, EarlyOut));
    MinDistance = min(MinDistance, SdfObjectDistance(ObjectIndex, P, MaxQueryDistance));
  }

  const float Encoded = clamp(MinDistance / DecodeMax * 0.5 + 0.5, 0.0, 1.0);
  imageStore(uClipmap, ivec3(Texel), vec4(Encoded, 0.0, 0.0, 1.0));
}
