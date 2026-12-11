// Maho Terrain: CDLOD surface model (from <Terrain/ITerrain.h>)
// The uniform block `TerrainFrame` (544 B) and the `FTerrainGpuLayerGLSL` record are GENERATED from
// `Private/Shaders/Blocks/TerrainFrame.block` (`maho_generate_ubo_layout`) and spliced at this marker by
// `Maho::BuildTerrainGlsl`, so the field list, the std140 offsets and the `binding` live in ONE place.
const uint  KTerrainMaxLayersGLSL = 8u;

//@MAHO_UBO_BLOCK@

float TerrainMixGLSL(float A, float B, float T)
{
  return A + (B - A) * T;
}

vec2 TerrainWorldToUv(vec2 WorldXZ)
{
  return vec2(WorldXZ.x * uTerrain.uTerrainWorldParams.z + 0.5,
              WorldXZ.y * uTerrain.uTerrainWorldParams.w + 0.5);
}

// Bilinear fetch written as `mix(mix(a, b, fx), mix(c, d, fx), fy)` so it is the SAME expression tree the
// CPU reference evaluates -- a hardware `texture()` tap would use a different (8-bit fractional) weight.
vec4 TerrainFetchBilinear(sampler2D Texture, vec2 Uv)
{
  ivec2 Size     = textureSize(Texture, 0);
  vec2  Texel    = Uv * vec2(Size) - vec2(0.5);
  ivec2 Base     = ivec2(floor(Texel));
  vec2  F        = Texel - vec2(Base);
  ivec2 MaxCoord = max(Size - ivec2(1), ivec2(0));
  vec4  T00      = texelFetch(Texture, clamp(Base,                 ivec2(0), MaxCoord), 0);
  vec4  T10      = texelFetch(Texture, clamp(Base + ivec2(1, 0),    ivec2(0), MaxCoord), 0);
  vec4  T01      = texelFetch(Texture, clamp(Base + ivec2(0, 1),    ivec2(0), MaxCoord), 0);
  vec4  T11      = texelFetch(Texture, clamp(Base + ivec2(1, 1),    ivec2(0), MaxCoord), 0);
  return mix(mix(T00, T10, F.x), mix(T01, T11, F.x), F.y);
}

float TerrainHeightAt(sampler2D Heightmap, vec2 WorldXZ)
{
  return TerrainFetchBilinear(Heightmap, TerrainWorldToUv(WorldXZ)).r;
}

// Central differences over one height-field texel: the same stencil the CPU reference uses, so a pixel's
// normal is a function of its world position and not of the triangle it landed on.
void TerrainNormalAt(sampler2D Heightmap, vec2 WorldXZ, out float OutHeight, out vec3 OutNormal)
{
  float StepX = uTerrain.uTerrainWorldParams.x * uTerrain.uTerrainLayerParams.z;
  float StepZ = uTerrain.uTerrainWorldParams.y * uTerrain.uTerrainLayerParams.z;
  OutHeight = TerrainHeightAt(Heightmap, WorldXZ);
  float Left  = TerrainHeightAt(Heightmap, WorldXZ - vec2(StepX, 0.0));
  float Right = TerrainHeightAt(Heightmap, WorldXZ + vec2(StepX, 0.0));
  float Down  = TerrainHeightAt(Heightmap, WorldXZ - vec2(0.0, StepZ));
  float Up    = TerrainHeightAt(Heightmap, WorldXZ + vec2(0.0, StepZ));
  float DhDx  = (Right - Left) / max(2.0 * StepX, 1.0e-5);
  float DhDz  = (Up - Down) / max(2.0 * StepZ, 1.0e-5);
  OutNormal   = normalize(vec3(-DhDx, 1.0, -DhDz));
}

// The two `R8G8B8A8_UNorm` splat maps: channels 0..3 and 4..7.
void TerrainSplatAt(sampler2D Splat0, sampler2D Splat1, vec2 WorldXZ, out vec4 OutW0, out vec4 OutW1)
{
  vec2 Uv = TerrainWorldToUv(WorldXZ);
  OutW0 = TerrainFetchBilinear(Splat0, Uv);
  OutW1 = TerrainFetchBilinear(Splat1, Uv);
}

// `EffectiveWeight[i] = max(Splat[i] + bias[i] * contrast[i] - (MaxWeight - BlendDepth), 0)`, normalised.
// The winner keeps exactly BlendDepth, which is what makes the boundary sharp instead of muddy.
void TerrainEffectiveWeights(vec4 W0, vec4 W1, out vec4 Eff0, out vec4 Eff1)
{
  vec4  Bias0 = vec4(uTerrain.uTerrainLayers[0].HeightParams.x * uTerrain.uTerrainLayers[0].HeightParams.y,
                     uTerrain.uTerrainLayers[1].HeightParams.x * uTerrain.uTerrainLayers[1].HeightParams.y,
                     uTerrain.uTerrainLayers[2].HeightParams.x * uTerrain.uTerrainLayers[2].HeightParams.y,
                     uTerrain.uTerrainLayers[3].HeightParams.x * uTerrain.uTerrainLayers[3].HeightParams.y);
  vec4  Bias1 = vec4(uTerrain.uTerrainLayers[4].HeightParams.x * uTerrain.uTerrainLayers[4].HeightParams.y,
                     uTerrain.uTerrainLayers[5].HeightParams.x * uTerrain.uTerrainLayers[5].HeightParams.y,
                     uTerrain.uTerrainLayers[6].HeightParams.x * uTerrain.uTerrainLayers[6].HeightParams.y,
                     uTerrain.uTerrainLayers[7].HeightParams.x * uTerrain.uTerrainLayers[7].HeightParams.y);
  vec4  Biased0 = W0 + Bias0;
  vec4  Biased1 = W1 + Bias1;
  float MaxWeight = max(max(max(Biased0.x, Biased0.y), max(Biased0.z, Biased0.w)),
                        max(max(Biased1.x, Biased1.y), max(Biased1.z, Biased1.w)));
  float BlendDepth = max(uTerrain.uTerrainBlendParams.x, 0.0);
  float FloorValue = MaxWeight - BlendDepth;
  Eff0 = max(Biased0 - vec4(FloorValue), vec4(0.0));
  Eff1 = max(Biased1 - vec4(FloorValue), vec4(0.0));
  float Sum = dot(Eff0, vec4(1.0)) + dot(Eff1, vec4(1.0));
  if (Sum > 1.0e-6)
  {
    Eff0 /= Sum;
    Eff1 /= Sum;
  }
  else
  {
    // Degenerate stack (only reachable with BlendDepth == 0): the dominant raw layer owns the surface, so
    // the result is a real colour instead of a black hole.
    uint  Winner = 0u;
    float Best   = W0.x;
    for (uint Index = 1u; Index < KTerrainMaxLayersGLSL; ++Index)
    {
      float Candidate = (Index < 4u) ? W0[Index] : W1[Index - 4u];
      if (Candidate > Best)
      {
        Best   = Candidate;
        Winner = Index;
      }
    }
    Eff0 = vec4(0.0);
    Eff1 = vec4(0.0);
    if (Winner < 4u)
    {
      Eff0[Winner] = 1.0;
    }
    else
    {
      Eff1[Winner - 4u] = 1.0;
    }
  }
}

vec3 TerrainTriplanarWeights(vec3 Normal, float Sharpness)
{
  vec3 AbsN = abs(Normal);
  vec3 W = pow(AbsN, vec3(max(Sharpness, 1.0)));
  float Sum = W.x + W.y + W.z;
  return (Sum > 1.0e-6) ? (W / Sum) : vec3(0.0, 1.0, 0.0);
}

float TerrainSlopeBlend(vec3 Normal, float SlopeThreshold)
{
  float Threshold = clamp(SlopeThreshold, 0.0, 0.999);
  float Denominator = max(1.0 - Threshold, 1.0e-4);
  return clamp((1.0 - Normal.y - Threshold) / Denominator, 0.0, 1.0);
}

// Exactly the two-sine detail the CPU reference evaluates.
float TerrainDetailSample(vec2 Coord)
{
  float A = sin(Coord.x * 0.83 + Coord.y * 1.27);
  float B = sin(Coord.x * 2.41 - Coord.y * 1.73 + 1.7);
  return 0.86 + 0.09 * A + 0.05 * B;
}

// The XZ / YZ / XY detail projections, weighted by the triplanar weights and blended in by the slope.
float TerrainDetailBlended(vec3 WorldPos, float SlopeBlend, float Strength, float Tiling, vec3 TriW)
{
  float DetailXZ = TerrainDetailSample(WorldPos.xz * Tiling);
  float DetailYZ = TerrainDetailSample(WorldPos.zy * Tiling);
  float DetailXY = TerrainDetailSample(WorldPos.xy * Tiling);
  float Tri = TriW.y * DetailXZ + TriW.x * DetailYZ + TriW.z * DetailXY;
  return mix(DetailXZ, Tri, clamp(SlopeBlend * Strength, 0.0, 1.0));
}

vec3 TerrainBlendAlbedo(vec4 Eff0, vec4 Eff1, vec3 WorldPos, vec3 Normal, float SlopeBlend)
{
  vec3 TriW = TerrainTriplanarWeights(Normal, uTerrain.uTerrainBlendParams.z);
  vec3 Albedo = vec3(0.0);
  for (uint Index = 0u; Index < KTerrainMaxLayersGLSL; ++Index)
  {
    float Weight   = (Index < 4u) ? Eff0[Index] : Eff1[Index - 4u];
    vec3  Base     = uTerrain.uTerrainLayers[Index].AlbedoRoughness.rgb;
    float Tiling   = uTerrain.uTerrainLayers[Index].HeightParams.z;
    float Strength = uTerrain.uTerrainLayers[Index].HeightParams.w;
    float Detail = TerrainDetailBlended(WorldPos, SlopeBlend, Strength, Tiling, TriW);
    Albedo += Weight * Base * Detail;
  }
  return Albedo;
}

float TerrainBlendRoughness(vec4 Eff0, vec4 Eff1)
{
  float Roughness = 0.0;
  for (uint Index = 0u; Index < KTerrainMaxLayersGLSL; ++Index)
  {
    float Weight = (Index < 4u) ? Eff0[Index] : Eff1[Index - 4u];
    Roughness += Weight * uTerrain.uTerrainLayers[Index].AlbedoRoughness.a;
  }
  return clamp(Roughness, 0.0, 1.0);
}
