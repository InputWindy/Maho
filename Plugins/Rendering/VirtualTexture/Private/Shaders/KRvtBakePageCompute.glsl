#version 450
layout(local_size_x = 8, local_size_y = 8) in;

// The `RvtBakeParamsBlock` declaration is GENERATED from
// `Private/Shaders/Blocks/RvtBakeParams.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `cmake/MahoOfflineShaderPack.py`. Nothing in the body hard-codes the UBO members.
//@MAHO_UBO_BLOCK@

// Set 0 storage buffers: 12 heightmap, 13 weightmaps, 14 layer table (IRHI.h:12..19). Their
// declarations are GENERATED from `Private/Shaders/Blocks/{RvtHeightmap,RvtWeightmap,
// RvtLayerParams}.block` (`maho_generate_ubo_layout`) and spliced at these three markers, in the
// same order `MahoOfflineShaderPack.py` reads them.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// Set 0 storage images: 20 BaseColor+Roughness, 21 Normal.xz+Specular+Coverage, 22 packed height.
// R16_UNorm does not exist in ERHIFormat; R32_UInt is a mandatory storage-image format and carries
// the exact 16-bit quantised world height.
layout(set = 0, binding = 20, rgba8) uniform image2D uAtlas0;
layout(set = 0, binding = 21, rgba8) uniform image2D uAtlas1;
layout(set = 0, binding = 22, r32ui) uniform uimage2D uAtlas2;

// Two uint16 height samples are packed per uint32 word.
float RvtLoadHeight(ivec2 P)
{
  const uint W = uint(uBake.uHeightmap.x);
  const uint Index = uint(P.y) * W + uint(P.x);
  const uint Word = uHeightmap.Words[Index >> 1u];
  const uint Value = ((Index & 1u) != 0u) ? (Word >> 16u) : (Word & 0xFFFFu);
  return float(Value) / 65535.0;
}

// Four uint8 layer weights are packed per uint32 word; the layer array is layer-major.
float RvtLoadWeight(uint Layer, ivec2 P)
{
  const uint W = uint(uBake.uHeightmap.x);
  const uint H = uint(uBake.uHeightmap.y);
  const uint ByteIndex = Layer * W * H + (uint(P.y) * W + uint(P.x));
  const uint Word = uWeightmap.Words[ByteIndex >> 2u];
  const uint Value = (Word >> ((ByteIndex & 3u) * 8u)) & 0xFFu;
  return float(Value) / 255.0;
}

float RvtSampleWeightBilinear(uint Layer, vec2 Sample)
{
  const vec2 MaxIndex = vec2(float(uBake.uHeightmap.x) - 1.0, float(uBake.uHeightmap.y) - 1.0);
  const vec2 C = clamp(Sample, vec2(0.0), MaxIndex);
  const ivec2 I0 = ivec2(floor(C));
  const vec2 F = C - vec2(I0);
  const ivec2 I1 = min(I0 + ivec2(1), ivec2(MaxIndex));
  const float W00 = RvtLoadWeight(Layer, I0);
  const float W10 = RvtLoadWeight(Layer, ivec2(I1.x, I0.y));
  const float W01 = RvtLoadWeight(Layer, ivec2(I0.x, I1.y));
  const float W11 = RvtLoadWeight(Layer, I1);
  return mix(mix(W00, W10, F.x), mix(W01, W11, F.x), F.y);
}

void main()
{
  const ivec2 Local = ivec2(gl_GlobalInvocationID.xy);
  const int PageSize = int(uBake.uTargetOffset.z);
  if (Local.x >= PageSize || Local.y >= PageSize)
  {
    return;
  }

  const float PageSizeF = float(PageSize);
  const vec2 Pixel = vec2(Local) + 0.5;
  // The physical page includes `Border` texels on every side; map the whole page through the virtual
  // UV rectangle expanded by `BorderUvExpand` (RuntimeVirtualTextureProducer.cpp:187-198).
  const vec2 Uv = uBake.uVirtualUv.xy - uBake.uBorder.xy
    + (Pixel / PageSizeF) * (uBake.uVirtualUv.zw + 2.0 * uBake.uBorder.xy);

  const vec2 WorldSize = uBake.uVolumeHeight.zw;
  const float Quad = max(uBake.uAxisX.w, 1.0e-6);
  const vec2 MaxIndex = vec2(float(uBake.uHeightmap.x) - 1.0, float(uBake.uHeightmap.y) - 1.0);
  const vec2 Sample = clamp(Uv * WorldSize / Quad, vec2(0.0), MaxIndex);

  const ivec2 Cell = min(ivec2(floor(Sample)), ivec2(MaxIndex) - ivec2(1));
  const vec2 F = Sample - vec2(Cell);

  const float H00 = RvtLoadHeight(Cell);
  const float H10 = RvtLoadHeight(Cell + ivec2(1, 0));
  const float H01 = RvtLoadHeight(Cell + ivec2(0, 1));
  const float H11 = RvtLoadHeight(Cell + ivec2(1, 1));

  // (0,0)-(1,1) is the fixed terrain diagonal (LandscapeEdit.cpp:4624-4630,
  // Chaos/HeightField.cpp:937-969). The frame normal is therefore bit-for-bit the face normal of the
  // triangle the terrain mesh and the heightfield collision sample draw.
  const bool Tri0 = F.x < F.y;
  const float HeightRange = uBake.uVolumeHeight.y;
  const vec3 Up = vec3(0.0, 1.0, 0.0);
  const vec3 Ex = uBake.uAxisX.xyz * Quad;
  const vec3 Ez = uBake.uAxisZ.xyz * Quad;
  vec3 N;
  float Height;
  if (Tri0)
  {
    const vec3 E1 = Ez + Up * (HeightRange * (H01 - H00));
    const vec3 E2 = Ex + Ez + Up * (HeightRange * (H11 - H00));
    N = normalize(cross(E1, E2));
    Height = (1.0 - F.y) * H00 + (F.y - F.x) * H01 + F.x * H11;
  }
  else
  {
    const vec3 E1 = Ex + Ez + Up * (HeightRange * (H11 - H00));
    const vec3 E2 = Ex + Up * (HeightRange * (H10 - H00));
    N = normalize(cross(E1, E2));
    Height = (1.0 - F.x) * H00 + F.y * H11 + (F.x - F.y) * H10;
  }

  const uint LayerCount = min(uint(uBake.uHeightmap.z), 16u);
  float Weights[16];
  float Sum = 0.0;
  float RawSum = 0.0;
  for (uint I = 0u; I < LayerCount; ++I)
  {
    const float Raw = RvtSampleWeightBilinear(I, Sample);
    // MaterialExpressionLandscapeLayerBlend.cpp:188-201,239-243,556-565.
    const float Blended = clamp((Raw * 2.0 - 1.0) + uLayers.Layers[I].HeightBias, 1.0e-4, 1.0);
    Weights[I] = Blended;
    Sum += Blended;
    RawSum += Raw;
  }
  const float InvSum = 1.0 / max(Sum, 1.0e-4);

  vec3 Color = vec3(0.0);
  float Roughness = 0.0;
  float Specular = 0.0;
  vec3 NormalSum = vec3(0.0);
  for (uint I = 0u; I < LayerCount; ++I)
  {
    const float W = Weights[I] * InvSum;
    Color += uLayers.Layers[I].BaseColor * W;
    Roughness += uLayers.Layers[I].Roughness * W;
    Specular += uLayers.Layers[I].Specular * W;
    const float Strength = uLayers.Layers[I].NormalStrength;
    vec3 LayerNormal = vec3(N.x * Strength, N.y, N.z * Strength);
    const float Length = length(LayerNormal);
    LayerNormal = Length > 1.0e-8 ? LayerNormal / Length : N;
    NormalSum += LayerNormal * W;
  }
  const float NormalLength = length(NormalSum);
  const vec3 OutNormal = NormalLength > 1.0e-8 ? NormalSum / NormalLength : N;
  const float Coverage = clamp(RawSum, 0.0, 1.0);

  const ivec2 AtlasPixel = ivec2(uBake.uTargetOffset.xy) + Local;
  imageStore(uAtlas0, AtlasPixel, vec4(Color, Roughness));
  const vec3 PackedNormal = clamp(OutNormal * 0.5 + 0.5, vec3(0.0), vec3(1.0));
  imageStore(uAtlas1, AtlasPixel, vec4(PackedNormal.x, PackedNormal.z, Specular, Coverage));
  const uint PackedHeight = uint(floor(clamp(Height, 0.0, 1.0) * 65535.0 + 0.5));
  imageStore(uAtlas2, AtlasPixel, uvec4(PackedHeight, 0u, 0u, 0u));
}
