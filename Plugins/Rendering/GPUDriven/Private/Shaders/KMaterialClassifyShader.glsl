#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform usampler2D uVisBuffer;

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
  uvec4 Material; // x = PackedNormalCone, y = MaterialInstanceId, z = VertexFactoryType, w = CustomFlags
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13),
// spliced here in this order by the classify pipeline's assembler -- the same two blocks the cull reads,
// so the material id this pass bins on is the one the cull resolved from the same 96 B record.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// The 16 B bin record (`FGPUDrivenMaterialBinGpu`), spelled as FOUR `uint` members instead of a `uvec4`:
// `atomicAdd` / `atomicOr` take `inout` lvalues, and a plain structure member is the only form every GLSL
// compiler accepts for an atomic target (a vector component is not a reliable atomic lvalue).
struct MaterialBin
{
  uint uPixelCount; // how many pixels this bin covers this frame (`0` = skip the dispatch)
  uint uRouteMask;  // OR of the `EGPUDrivenVertexFactoryRoute` bits seen in this bin
  uint uReserved0;
  uint uReserved1;
};
// GENERATED, in this order: `Shaders/Blocks/MaterialBins.block` (`std430` buffer, literal `binding 14`) and
// `Shaders/Blocks/TileBins.block` (`std430` buffer, literal `binding 15`). Both records stay DEFINED here --
// the bin record must keep plain `uint` members so `atomicAdd` / `atomicOr` have a legal lvalue -- and the
// `.block`s own the LAYOUT (`MaterialBin` 16 B / `TileBins` 8 B per entry, both `external`).
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// GENERATED: `Shaders/Blocks/ClassifyPush.block` (48 B = three `vec4`s), spliced here by
// `WithBlocks(Detail::KMaterialClassifyShader, Detail::KMaterialClassifyShaderBlocks)` together with
// the two storage blocks above.
//@MAHO_UBO_BLOCK@

#define KD_BIN_MATERIALS 32u
#define KD_BIN_DEPTH_BUCKETS 8u
#define KD_BIN_TOTAL (KD_BIN_MATERIALS * KD_BIN_DEPTH_BUCKETS)
#define KD_BIN_COUNTER KD_BIN_TOTAL
#define KD_BIN_MASK_WORDS (KD_BIN_TOTAL / 32u)
#define KD_INVALID 0xFFFFFFFFu

shared uint gBinMask[KD_BIN_MASK_WORDS];

void main()
{
  const uint  Lane = gl_LocalInvocationIndex;
  const ivec2 TileOrigin = ivec2(gl_WorkGroupID.xy) * 8;
  if (Lane < KD_BIN_MASK_WORDS)
  {
    gBinMask[Lane] = 0u;
  }
  barrier();

  const int  Width     = int(pc.uParams.x);
  const int  Height    = int(pc.uParams.y);
  const uint Instances = uint(pc.uParams.z);
  const uint Ranges    = uint(pc.uParams.w);
  const ivec2 Pixel    = TileOrigin + ivec2(gl_LocalInvocationID.xy);

  uint MyBin   = KD_INVALID;
  uint MyRoute = 0u;
  if (Pixel.x >= 0 && Pixel.y >= 0 && Pixel.x < Width && Pixel.y < Height)
  {
    const uvec2 Vis = texelFetch(uVisBuffer, Pixel, 0).rg;
    if (Vis.x != 0u)
    {
      const uint RangeId = Vis.y >> 16u;
      const uint InstanceId = Vis.x - 1u;
      if (RangeId < Ranges && InstanceId < Instances)
      {
        const uvec4 MaterialRow = uRanges[RangeId].Material;
        // LOG2 DEPTH BUCKET: a perspective projection spreads screen area as `1/z`, so linear buckets put
        // nearly every pixel in the near ones and a log2 bucket keeps every bin comparable in size -- the
        // locality the raster / shading bins exist for (`NaniteClusterCulling.usf:340-353`).
        const float Near = max(pc.uExtra.x, 0.1);
        const float Dist = length(uInstances[InstanceId].Bounds.xyz - pc.uCameraPos.xyz);
        const int   Bucket = clamp(int(floor(log2(max(Dist, Near) / Near))), 0,
          int(KD_BIN_DEPTH_BUCKETS) - 1);
        MyBin   = uint(Bucket) * KD_BIN_MATERIALS + (MaterialRow.y % KD_BIN_MATERIALS);
        MyRoute = 1u << (MaterialRow.z % 32u);
      }
    }
  }

  if (MyBin != KD_INVALID)
  {
    atomicOr(gBinMask[MyBin >> 5u], 1u << (MyBin & 31u));
    // `atomicAdd == 0` is the FIRST pixel this bin has seen this frame: the active-bin count, for free.
    if (atomicAdd(uBins[MyBin].uPixelCount, 1u) == 0u)
    {
      atomicAdd(uBins[KD_BIN_COUNTER].uPixelCount, 1u);
    }
    atomicOr(uBins[MyBin].uRouteMask, MyRoute);
    atomicAdd(uBins[KD_BIN_COUNTER].uReserved0, 1u);
  }
  barrier();

  // Compact this tile's DISTINCT bins into the global list: one lane per 32-bit mask word, then one entry per
  // set bit. A tile holds at most `KD_BIN_TOTAL` distinct bins, and the list is bounded by the capacity the
  // CPU published, so an overflowing list is a COUNTED refusal instead of a corrupt neighbour entry.
  for (uint Bin = Lane; Bin < KD_BIN_TOTAL; Bin += 64u)
  {
    if ((gBinMask[Bin >> 5u] & (1u << (Bin & 31u))) == 0u)
    {
      continue;
    }
    const uint Slot = atomicAdd(uBins[KD_BIN_COUNTER].uRouteMask, 1u);
    if (Slot < uint(pc.uExtra.y))
    {
      const uint TileIndex = uint(gl_WorkGroupID.y) * uint(gl_NumWorkGroups.x) + uint(gl_WorkGroupID.x);
      uTileBins[Slot] = uvec2(TileIndex, Bin);
    }
  }
}
