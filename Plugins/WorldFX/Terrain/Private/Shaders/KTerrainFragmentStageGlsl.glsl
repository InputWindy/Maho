
layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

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
  // (the blended roughness has no consumer in this stage any more: A8 removed the hand-tuned gloss that
  // was its only reader -- a real specular lobe belongs to the BRDF, not to the terrain's light formula)

  // A8: the sun's LINEAR IRRADIANCE x NdotL, and nothing else. `uTerrainSunDirection.w` is the caller's
  // irradiance (the project converts the level's authored lux with `AtmosphereLuxToLinearSunRadiance`), so
  // the surface is shaded by the SAME number the rest of the engine lights with. The retired
  // `0.35 + 0.65 * NdotL` was an un-lit "ambient floor + diffuse" remap that made a north face 35 % as
  // bright as a sunlit one, and the retired `+ (1 - Roughness) * 0.05` was a hand-tuned gloss no BRDF
  // produced -- both are gone; sky ambient belongs to the sky's own irradiance, which this stage does not
  // own (a plugin-side constant is not a substitute for it).
  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float Irradiance = max(uTerrain.uTerrainSunDirection.w, 0.0);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Direct = Irradiance * NdotL;

  oColor = vec4(Albedo * Direct, 1.0);
}
