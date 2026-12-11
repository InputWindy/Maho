
// The cascade block (`TerrainShadowBlock`, 352 B) is GENERATED from
// `Private/Shaders/Blocks/TerrainShadowBlock.block` (`maho_generate_ubo_layout`) and spliced at this
// marker by `Maho::BuildShadowFragmentGlsl` -- the field list, the std140 offsets and `binding` = 1 live
// in exactly one place.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;
layout(set = 0, binding = 7) uniform sampler2D uShadowAtlas;

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

// The SAME 9-tap Poisson disc `AtmosphereSampleCsmCascade` and the GPU-driven shadow variant use, so one
// shadow edge lands on ONE set of texels no matter which of the three passes shaded the surface.
const vec2 KTerrainShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));

// 1.0 = fully lit. A receiver at view distance d picks the FIRST cascade whose split it is inside (the
// `AtmosphereSelectCascade` ladder), samples its `2 x 2` quadrant, and compares in the STANDARD `[0, 1]`
// depth convention the caster's `LessOrEqual` pipeline wrote -- so `Ndc.z <= Stored` means LIT.
float TerrainCsmShadow(vec3 World, vec3 Normal)
{
  if (uShadow.uShadowParams.x <= 0.0)
  {
    return 1.0;
  }
  float ViewDistance = length(World - uTerrain.uTerrainCameraPosition.xyz);
  int Cascade = -1;
  for (int Index = 0; Index < 4; ++Index)
  {
    if (float(Index) >= uShadow.uShadowParams.x)
    {
      break;
    }
    if (ViewDistance <= uShadow.uShadowSplits[Index].x)
    {
      Cascade = Index;
      break;
    }
  }
  if (Cascade < 0)
  {
    return 1.0;
  }

  // A normal-offset receiver: a slope's own depth must not shadow it (the acne a rasterised caster leaves).
  vec4 Clip = uShadow.uShadowViewProj[Cascade] * vec4(World + Normal * 0.08, 1.0);
  if (Clip.w <= 1.0e-5)
  {
    return 1.0;
  }
  vec3 Ndc = Clip.xyz / Clip.w;
  vec2 Local = Ndc.xy * 0.5 + 0.5;
  if (Local.x < 0.0 || Local.x > 1.0 || Local.y < 0.0 || Local.y > 1.0)
  {
    return 1.0;
  }

  vec2  Tile  = vec2(float(Cascade - (Cascade / 2) * 2), float(Cascade / 2));
  vec2  Base  = (Tile + Local) * 0.5;
  float Texel = 1.0 / max(float(textureSize(uShadowAtlas, 0).x), 1.0);
  float Stored = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    Stored += texture(uShadowAtlas, Base + KTerrainShadowPoisson[Tap] * Texel).r;
  }
  Stored /= 9.0;

  // A small bias on the COMPARE (the depth precision of a float atlas is far finer than the offset above).
  float Lit = (Ndc.z <= Stored + 2.0e-4) ? 1.0 : 0.0;
  return mix(1.0, Lit, clamp(uShadow.uShadowParams.y, 0.0, 1.0));
}

void main()
{
  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, vWorldPosition.xz, Height, Normal);

  vec4 Splat0;
  vec4 Splat1;
  TerrainSplatAt(uSplat0, uSplat1, vWorldPosition.xz, Splat0, Splat1);

  vec4 Effective0;
  vec4 Effective1;
  TerrainEffectiveWeights(Splat0, Splat1, Effective0, Effective1);

  float SlopeBlend = TerrainSlopeBlend(Normal, uTerrain.uTerrainBlendParams.y);
  vec3  SurfacePos = vec3(vWorldPosition.x, Height, vWorldPosition.z);
  vec3  Albedo = TerrainBlendAlbedo(Effective0, Effective1, SurfacePos, Normal, SlopeBlend);

  // A8: the SAME `E * NdotL` the unshadowed stage uses, with the direct term multiplied by the cascade
  // visibility. What changed is where the number comes from: `Irradiance` is the caller's linear
  // irradiance instead of the retired plugin-side `3.2`.
  //
  // The ambient term is `SkyIrradiance * SkyVisibility` instead of the retired `ShadowAmbient` floor:
  //   - `SkyIrradiance` is the caller's sky irradiance (rgb, up-facing horizontal surface), the same
  //     value the batch-E foliage shading reads;
  //   - `SkyVisibility` is NOT a new mechanism: it is the closed-form cosine-weighted form factor of a
  //     surface with normal N against a uniform sky dome -- `(1 + N.y) / 2`, the same expression
  //     `FoliageShaders.h` uses (a vertical slope sees half the dome, an up-facing meadow all of it) --
  //     times the cascade visibility this pass ALREADY samples. Terrain owns no DFAO producer, so the
  //     shadow factor is the only occlusion term available, and reusing it is the honest choice: the sun
  //     and the sky are occluded by the same caster in a CSM.
  // A surface with no sky producer installed therefore gets NO ambient rather than a plausible-looking
  // fraction of the sun, which is a correct degradation, not a fallback.
  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float Irradiance = max(uTerrain.uTerrainSunDirection.w, 0.0);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Shadow = TerrainCsmShadow(vWorldPosition, Normal);
  float SkyForm = 0.5 * (1.0 + Normal.y);
  float SkyVisibility = SkyForm * Shadow;
  vec3  Ambient = uShadow.uSkyIrradiance.rgb * SkyVisibility;
  vec3  Direct  = vec3(Irradiance * NdotL * Shadow);

  oColor = vec4(Albedo * (Direct + Ambient), 1.0);
}
