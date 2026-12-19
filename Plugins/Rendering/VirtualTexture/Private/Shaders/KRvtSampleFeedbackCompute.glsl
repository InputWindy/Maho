#version 450
layout(local_size_x = 64) in;

// The `RvtSampleParamsBlock` declaration is GENERATED from
// `Private/Shaders/Blocks/RvtSampleParams.block` (`maho_generate_ubo_layout`) and spliced at this
// marker by `cmake/MahoOfflineShaderPack.py`.
//@MAHO_UBO_BLOCK@

// Set 0 resources: UBO 0, sampled 4/5/6, storage buffers 12..15 (IRHI.h:562-605). The four
// storage-buffer declarations are GENERATED from `Private/Shaders/Blocks/{RvtPageTable,RvtQueries,
// RvtOutputs,RvtFeedback}.block` (`maho_generate_ubo_layout`) and spliced at these markers, in the
// same order `MahoOfflineShaderPack.py` reads them.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// Atlases 0/1 are RGBA8 and use the hardware's linear sampler. Atlas 2 is R32_UInt (the exact
// 16-bit height carrier); integer textures have no linear filter, so its bilinear fetch is done
// explicitly below with four texelFetch calls.
layout(set = 0, binding = 4) uniform sampler2D uAtlas0;
layout(set = 0, binding = 5) uniform sampler2D uAtlas1;
layout(set = 0, binding = 6) uniform usampler2D uAtlas2;

vec3 RvtNormalizeOr(vec3 V, vec3 Fallback)
{
  const float Length = length(V);
  return Length > 1.0e-8 ? V / Length : Fallback;
}

uint RvtPackFeedback(uint PageX, uint PageY, uint Level, uint SpaceId)
{
  return (PageX & 0xFFFu) | ((PageY & 0xFFFu) << 12) | (((Level + 1u) & 0xFu) << 24)
    | ((SpaceId & 0xFu) << 28);
}

void RvtAppendFeedback(uint PageX, uint PageY, uint Level, uint SpaceId)
{
  const uint Capacity = uint(uSample.uFeedbackInfo.x);
  const uint Slot = atomicAdd(uFeedback.Counter, 1u);
  if (Slot < Capacity)
  {
    uFeedback.Requests[Slot] = RvtPackFeedback(PageX, PageY, Level, SpaceId);
  }
}

// Bilinear fetch of the R32_UInt height atlas at a continuous texel coordinate (the same coordinate
// the sampler would interpolate the RGBA8 atlases at: PhysicalPixels - 0.5).
float RvtSampleHeight(vec2 TexelCoordinate)
{
  const ivec2 Size = textureSize(uAtlas2, 0);
  const vec2 MaxCoordinate = vec2(Size - ivec2(1));
  const vec2 C = clamp(TexelCoordinate, vec2(0.0), MaxCoordinate);
  const ivec2 I0 = ivec2(floor(C));
  const vec2 F = C - vec2(I0);
  const ivec2 I1 = min(I0 + ivec2(1), Size - ivec2(1));
  const float H00 = float(texelFetch(uAtlas2, I0, 0).r) / 65535.0;
  const float H10 = float(texelFetch(uAtlas2, ivec2(I1.x, I0.y), 0).r) / 65535.0;
  const float H01 = float(texelFetch(uAtlas2, ivec2(I0.x, I1.y), 0).r) / 65535.0;
  const float H11 = float(texelFetch(uAtlas2, I1, 0).r) / 65535.0;
  return mix(mix(H00, H10, F.x), mix(H01, H11, F.x), F.y);
}

// IMaterial.h:426-455 `EvaluateMaterialHeightBlend` algebra with the normal-up gate
// `saturate(PropNormal.y)` and the unmapped-page guard. Returns `(KObject, KTerrain, Coverage, 0)`.
vec4 RvtEvaluatePropBlend(float ObjectHeight, float TerrainHeight, float BlendWidth, float Contrast,
  float Mask, float TerrainCoverage, vec3 PropNormal, bool bValid)
{
  if (!bValid)
  {
    return vec4(1.0, 0.0, 1.0, 0.0);
  }
  const float NormalUp = clamp(PropNormal.y, 0.0, 1.0);
  const float SafeBlend = BlendWidth > 1.0e-4 ? BlendWidth : 1.0e-4;
  const float SafeContrast = Contrast > 1.0e-3 ? Contrast : 1.0e-3;

  const float Difference = (ObjectHeight - TerrainHeight) / SafeBlend;
  float ObjectCoverage = clamp(Difference * SafeContrast * 0.5 + 0.5, 0.0, 1.0);
  ObjectCoverage = clamp(ObjectCoverage * clamp(Mask, 0.0, 1.0), 0.0, 1.0);

  const float TerrainCov = clamp(TerrainCoverage * NormalUp, 0.0, 1.0);
  const float Both = ObjectCoverage * TerrainCov;
  const float OnlyObject = ObjectCoverage * (1.0 - TerrainCov);
  const float OnlyTerrain = (1.0 - ObjectCoverage) * TerrainCov;
  const float Coverage = clamp(ObjectCoverage + OnlyTerrain, 0.0, 1.0);
  if (Coverage < 1.0e-4)
  {
    return vec4(0.0, 0.0, Coverage, 0.0);
  }
  const float Denominator = Coverage > 1.0e-10 ? Coverage : 1.0e-10;
  const float KObject = clamp((OnlyObject + Both) / Denominator, 0.0, 1.0);
  const float KTerrain = clamp(OnlyTerrain / Denominator, 0.0, 1.0);
  return vec4(KObject, KTerrain, Coverage, 0.0);
}

void main()
{
  const uint Index = gl_GlobalInvocationID.x;
  const uint SampleCount = uint(uSample.uBlendInfo.z);
  if (Index >= SampleCount)
  {
    return;
  }

  const RvtGpuSampleQuery Query = uQueries.Queries[Index];
  RvtGpuSampleOutput Out;
  Out.BaseColor = Query.PropBaseColor;
  Out.Roughness = Query.PropRoughness;
  Out.WorldNormal = RvtNormalizeOr(Query.PropNormal, vec3(0.0, 1.0, 0.0));
  Out.Specular = Query.PropSpecular;
  Out.WorldHeight = Query.WorldPos.y;
  Out.BlendWeight = 0.0;
  Out.PageStatus = 0u;
  Out.Pad = 0u;

  // `bEnableRvt == false` is a pure passthrough and does not touch the page table or feedback.
  if (uSample.uFeedbackInfo.z <= 0.5)
  {
    uOutputs.Outputs[Index] = Out;
    return;
  }

  const vec3 Origin = uSample.uVolumeOrigin.xyz;
  const vec3 AxisX = uSample.uVolumeAxisX.xyz;
  const vec3 AxisZ = uSample.uVolumeAxisZ.xyz;
  const vec3 Offset = Query.WorldPos - Origin;
  vec2 Uv = vec2(dot(Offset, AxisX) / uSample.uVolumeAxisX.w,
    dot(Offset, AxisZ) / uSample.uVolumeAxisZ.w) + uSample.uVolumeSnap.xy;
  Uv = clamp(Uv, vec2(0.0), vec2(1.0 - 1.0 / 65536.0));

  const uint MipCount = uint(uSample.uPageTableInfo.z);
  const uint RequestedMip = min(Query.RequestedMip, MipCount - 1u);
  const uint VirtualPagesX = uint(uSample.uPageTableInfo.x);
  const uint VirtualPagesY = uint(uSample.uPageTableInfo.y);
  const uint PagesX = max(1u, VirtualPagesX >> RequestedMip);
  const uint PagesY = max(1u, VirtualPagesY >> RequestedMip);
  const uvec2 PageXY = min(uvec2(floor(Uv * vec2(float(PagesX), float(PagesY)))),
    uvec2(PagesX - 1u, PagesY - 1u));

  // Feedback is produced for every RVT sample: a resident page still needs its LRU refreshed on the
  // CPU (UE `VirtualTextureSystem.cpp:1723-1761`), and the round trip is what makes `CacheHits`
  // observable after a successful bake. `VirtualTexture.BakePage` never samples, so it never writes.
  RvtAppendFeedback(PageXY.x, PageXY.y, RequestedMip, uint(uSample.uFeedbackInfo.y));

  const uint TableOffset = uPageTable.Words[RequestedMip];
  const uint Entry = uPageTable.Words[TableOffset + PageXY.y * PagesX + PageXY.x];
  const bool bValid = (Entry >> 4u) != 0u;

  const bool bBlend = uSample.uFeedbackInfo.w > 0.5;
  const float BlendWidth = uSample.uBlendInfo.x;
  const float BlendContrast = uSample.uBlendInfo.y;

  vec3 TerrainColor = uSample.uFallbackColor.rgb;
  float TerrainRoughness = uSample.uFallbackParams.x;
  float TerrainSpecular = uSample.uFallbackParams.y;
  float TerrainHeight = uSample.uFallbackParams.z;
  vec3 TerrainNormal = vec3(0.0, 1.0, 0.0);
  float TerrainCoverage = 0.0;
  uint PageStatus = 3u; // Fallback

  if (bValid)
  {
    const uint PackedLevel = Entry & 0xFu;
    const uint PhysicalPageX = (Entry >> 4u) & 0xFFu;
    const uint PhysicalPageY = (Entry >> 12u) & 0xFFu;
    PageStatus = PackedLevel == RequestedMip ? 1u : (PackedLevel > RequestedMip ? 2u : 1u);

    const uint PackedPagesX = max(1u, VirtualPagesX >> PackedLevel);
    const uint PackedPagesY = max(1u, VirtualPagesY >> PackedLevel);
    const vec2 Frac = fract(Uv * vec2(float(PackedPagesX), float(PackedPagesY)));

    const float PageSize = uSample.uAtlasInfo.x;
    const float TileSize = uSample.uAtlasInfo.y;
    const float Border = uSample.uAtlasInfo.z;
    const vec2 PhysicalPixels = vec2(float(PhysicalPageX), float(PhysicalPageY)) * PageSize
      + Frac * TileSize + Border;
    const vec2 PhysicalUv = PhysicalPixels / max(uSample.uAtlasSize.xy, vec2(1.0));

    const vec4 Atlas0 = textureLod(uAtlas0, PhysicalUv, 0.0);
    const vec4 Atlas1 = textureLod(uAtlas1, PhysicalUv, 0.0);
    const vec2 NormalXZ = Atlas1.rg * 2.0 - 1.0;
    const float NormalY = sqrt(max(1.0 - NormalXZ.x * NormalXZ.x - NormalXZ.y * NormalXZ.y, 0.0));
    TerrainNormal = vec3(NormalXZ.x, NormalY, NormalXZ.y);
    TerrainColor = Atlas0.rgb;
    TerrainRoughness = Atlas0.a;
    TerrainSpecular = Atlas1.b;
    TerrainCoverage = Atlas1.a;
    // The manual bilinear coordinate is the hardware sampler coordinate `PhysicalPixels - 0.5`.
    const float PackedHeight = RvtSampleHeight(PhysicalPixels - vec2(0.5));
    TerrainHeight = uSample.uVolumeHeight.x + PackedHeight * uSample.uVolumeHeight.y;
  }

  if (bBlend)
  {
    if (!bValid)
    {
      // Never compute a height delta against fallback data. KTerrain == 0 leaves the prop intact.
      Out.BlendWeight = 0.0;
      Out.PageStatus = 3u;
      uOutputs.Outputs[Index] = Out;
      return;
    }
    const vec4 Blend = RvtEvaluatePropBlend(Query.WorldPos.y, TerrainHeight, BlendWidth, BlendContrast,
      Query.BlendMask, TerrainCoverage, Query.PropNormal, true);
    if (Blend.z < 1.0e-4)
    {
      Out.BlendWeight = 0.0;
      Out.PageStatus = PageStatus;
      uOutputs.Outputs[Index] = Out;
      return;
    }
    const float KObject = Blend.x;
    const float KTerrain = Blend.y;
    Out.BaseColor = Query.PropBaseColor * KObject + TerrainColor * KTerrain;
    Out.Roughness = Query.PropRoughness * KObject + TerrainRoughness * KTerrain;
    Out.Specular = Query.PropSpecular * KObject + TerrainSpecular * KTerrain;
    const vec3 PropNormal = RvtNormalizeOr(Query.PropNormal, vec3(0.0, 1.0, 0.0));
    Out.WorldNormal = RvtNormalizeOr(PropNormal * KObject + TerrainNormal * KTerrain, PropNormal);
    Out.WorldHeight = Query.WorldPos.y * KObject + TerrainHeight * KTerrain;
    Out.BlendWeight = KTerrain;
    Out.PageStatus = PageStatus;
    uOutputs.Outputs[Index] = Out;
    return;
  }

  Out.BaseColor = TerrainColor;
  Out.Roughness = TerrainRoughness;
  Out.Specular = TerrainSpecular;
  Out.WorldNormal = TerrainNormal;
  Out.WorldHeight = bValid ? TerrainHeight : uSample.uFallbackParams.z;
  Out.BlendWeight = 1.0;
  Out.PageStatus = PageStatus;
  uOutputs.Outputs[Index] = Out;
}
