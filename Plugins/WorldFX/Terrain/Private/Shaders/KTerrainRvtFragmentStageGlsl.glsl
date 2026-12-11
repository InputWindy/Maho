
// The three frozen virtual-texture page constants (`Maho::KVTPageSize` / `KVTPageBorder` /
// `KVTPhysicalTileSize`, mirrored).
const int KTPageSize         = 128;
const int KTPageBorder       = 4;
const int KTPhysicalTileSize = 136;

layout(set = 0, binding = 4) uniform sampler2D  uHeightmap;
layout(set = 0, binding = 5) uniform usampler2D uPageTable;
layout(set = 0, binding = 6) uniform sampler2D  uPhysicalAtlas;

// The standard virtual-page decode: page-table fetch -> resident tile -> 4 px border -> bilinear atlas tap.
// A page that is not resident carries its nearest resident ANCESTOR's entry, so the sample is blurry but
// never a hole (which is why there is no "missing page" branch below).
vec4 TerrainSampleRvtPage(vec2 VirtualUv, uint RequestedMip)
{
  const ivec2 TableSize0 = textureSize(uPageTable, 0);
  const vec2  VirtualSize = vec2(TableSize0) * float(KTPageSize);
  const uint  MaxMip = uint(max(textureQueryLevels(uPageTable) - 1, 1));
  const uint  Mip = min(RequestedMip, MaxMip);

  const ivec2 TableSize = textureSize(uPageTable, int(Mip));
  const vec2  MipTexels = VirtualSize / exp2(float(Mip));
  const ivec2 PageCoord = clamp(ivec2(floor(VirtualUv * MipTexels / float(KTPageSize))), ivec2(0),
    max(TableSize - ivec2(1), ivec2(0)));

  const uint Entry = texelFetch(uPageTable, PageCoord, int(Mip)).r;
  const uint PhysTileX   = Entry & 0xFFFu;
  const uint PhysTileY   = (Entry >> 12u) & 0xFFFu;
  const uint ResidentMip = (Entry >> 24u) & 0x7Fu;
  const uint bValid      = (Entry >> 31u) & 1u;
  if (bValid == 0u)
  {
    return vec4(1.0);
  }

  const vec2  ResidentTexels = VirtualSize / exp2(float(ResidentMip));
  const vec2  ResidentPos    = VirtualUv * ResidentTexels;
  const ivec2 ResidentPage   = clamp(ivec2(floor(ResidentPos / float(KTPageSize))), ivec2(0),
    max(textureSize(uPageTable, int(ResidentMip)) - ivec2(1), ivec2(0)));
  const vec2  LocalTexel     = ResidentPos - vec2(ResidentPage * KTPageSize);
  const vec2  TileOrigin     = vec2(float(PhysTileX), float(PhysTileY)) * float(KTPhysicalTileSize);
  const vec2  TileTexel      = TileOrigin + vec2(float(KTPageBorder)) + LocalTexel;
  const vec2  AtlasSize      = vec2(textureSize(uPhysicalAtlas, 0));
  const vec2  PhysUV         = (TileTexel + vec2(0.5)) / AtlasSize;
  return texture(uPhysicalAtlas, PhysUV);
}

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

void main()
{
  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, vWorldPosition.xz, Height, Normal);

  uint Mip = uint(max(uTerrain.uTerrainBlendParams.w, 0.0));
  vec4 Sample = TerrainSampleRvtPage(TerrainWorldToUv(vWorldPosition.xz), Mip);

  // A8: the same `E * NdotL` the direct-draw stages use -- the page's own albedo is shaded by the caller's
  // irradiance, exactly like the surface it was baked from (the retired `(0.35 + 0.65 * NdotL) +
  // (1 - alpha) * 0.05` was a second lighting formula that made an RVT page and its source surface disagree).
  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float Irradiance = max(uTerrain.uTerrainSunDirection.w, 0.0);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Luminance = Irradiance * NdotL;

  oColor = vec4(Sample.rgb * Luminance, 1.0);
}
