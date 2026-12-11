
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;
layout(set = 0, binding = 20, rgba8) uniform image2D uAtlas;

// The 32 B bake push constant (`TerrainBakePush`) is GENERATED from
// `Private/Shaders/Blocks/TerrainBakePush.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `Maho::BuildBakeGlsl` -- the two `ivec4` rows, their offsets and the range size live in ONE place.
//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Local = ivec2(gl_GlobalInvocationID.xy);
  int TileSize = uBake.uTarget.z;
  if (Local.x >= TileSize || Local.y >= TileSize)
  {
    return;
  }

  int Border = max(uBake.uTarget.w, 0);
  int Inner = max(TileSize - 2 * Border, 1);
  // Border replication: clamping the local coordinate into the inner rectangle paints the 4 px guard band
  // with the page's own edge texels, exactly what a seam-free bilinear tap needs.
  ivec2 InnerCoord = clamp(Local - ivec2(Border), ivec2(0), ivec2(Inner - 1));

  float MipScale = exp2(float(uBake.uPage.z));
  float VirtualAtMip = max(float(uBake.uPage.w) / MipScale, 1.0);
  vec2  VirtualTexel = vec2(uBake.uPage.xy * Inner + InnerCoord) + vec2(0.5);
  vec2  Uv = VirtualTexel / VirtualAtMip;
  vec2  WorldXZ = (Uv - vec2(0.5)) * vec2(uTerrain.uTerrainWorldParams.x, uTerrain.uTerrainWorldParams.y);

  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, WorldXZ, Height, Normal);

  vec4 Splat0;
  vec4 Splat1;
  TerrainSplatAt(uSplat0, uSplat1, WorldXZ, Splat0, Splat1);

  vec4 Effective0;
  vec4 Effective1;
  TerrainEffectiveWeights(Splat0, Splat1, Effective0, Effective1);

  float SlopeBlend = TerrainSlopeBlend(Normal, uTerrain.uTerrainBlendParams.y);
  vec3  SurfacePos = vec3(WorldXZ.x, Height, WorldXZ.y);
  vec3  Albedo = TerrainBlendAlbedo(Effective0, Effective1, SurfacePos, Normal, SlopeBlend);
  float Roughness = TerrainBlendRoughness(Effective0, Effective1);

  // The page stores the SURFACE ALBEDO (an RVT is a diffuse cache) with the roughness folded into alpha so a
  // consumer can still drive a specular lobe from one sample.
  imageStore(uAtlas, uBake.uTarget.xy + Local, vec4(clamp(Albedo, 0.0, 1.0), clamp(Roughness, 0.0, 1.0)));
}
