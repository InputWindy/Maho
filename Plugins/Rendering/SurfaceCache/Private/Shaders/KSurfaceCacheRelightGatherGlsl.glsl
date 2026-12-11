
// The shadow factor of one `(tile, light slot)` mask slot (1.0 when the slot is missing / not complete).
float SurfaceCacheReadMask(uint TileIndex, uint LightSlot, uvec2 Coord, uint LightsPerTile)
{
  uint  TexelIndex = SurfaceCacheShadowTexelIndex(Coord);
  uint  Word = SurfaceCacheShadowWord(TileIndex, LightSlot, TexelIndex, LightsPerTile);
  if (Word >= uint(uSurfaceCacheShadowMaskTiles.length())) { return 1.0; }
  uint  Mask = (uSurfaceCacheShadowMaskTiles[Word] >> SurfaceCacheShadowShift(TexelIndex)) & 0xFFu;
  return SurfaceCacheShadowComplete(Mask) ? SurfaceCacheDecodeShadowFactor(Mask) : 1.0;
}

// The hemisphere-clearance proxy the sky SH cone uses (a cheap bent-normal substitute): the SDF
// clearance a little way along the normal maps to the cosine of the cone the sky can still see. A corner
// with no clearance gets `CosThetaAO -> 1` (no sky), an open surface gets `~0` (the full hemisphere).
float SurfaceCacheSkyConeCosine(vec3 WorldPos, vec3 WorldN)
{
  if (uLight.uExtra.x <= 0.0 || uLight.uSdfParams.z <= 0.0) { return 0.0; }
  float ProbeDistance = max(uLight.uExtra.y, 1.0e-3);
  ivec3 Res = ivec3(max(int(uLight.uSdfParams.y), 1.0));
  float Distance = SurfaceCacheSdfSampleClipmap(WorldPos + WorldN * ProbeDistance, uLight.uSdf.xyz,
    uLight.uSdf.w, uLight.uSdfParams.x, Res);
  return clamp(1.0 - clamp(Distance / ProbeDistance, 0.0, 1.0), 0.0, 1.0);
}

// ONE hemisphere tap of the real 1-bounce gather: reproject the ray's end point onto every card of the
// tile's OWN object (the `ObjectCardRun` the tile carries), depth-gate it, and read the radiance the
// PREVIOUS frame computed there.
vec3 SurfaceCacheBounceTap(SurfaceCacheCard SourceCard, uint ObjectCardRun, vec3 WorldOrigin,
  float AtlasSize, float DepthTolerance, out float OutWeight)
{
  OutWeight = 0.0;
  uint First = SurfaceCacheCardRunFirst(ObjectCardRun);
  uint Count = min(SurfaceCacheCardRunCount(ObjectCardRun), 8u);
  vec3 Accum = vec3(0.0);
  for (uint Index = 0u; Index < Count; ++Index)
  {
    SurfaceCacheCard Other = uSurfaceCacheCards[First + Index];
    if (!SurfaceCacheCardValid(Other) || !SurfaceCacheCardUploaded(Other)) { continue; }
    if (Other.Meta.z != SourceCard.Meta.z) { continue; }
    vec3 Offset = WorldOrigin - Other.WorldOrigin.xyz;
    float U = dot(Offset, Other.WorldAxisXExtentX.xyz) / SurfaceCacheCardHalfExtentU(Other);
    float V = dot(Offset, Other.WorldAxisYExtentY.xyz) / SurfaceCacheCardHalfExtentV(Other);
    if (abs(U) > 1.0 || abs(V) > 1.0) { continue; }
    float Depth = SurfaceCacheCardPlaneDepth(Other, Offset);
    vec2  Uv    = SurfaceCacheCardPlaneUv(Other, U, V, AtlasSize);
    float Stored = texture(uDepthAtlas, Uv).r;
    // The gate is ENCODING-aware: the `1.0` sentinel means "empty" only in the `SqrtAlbedo` encoding,
    // while the `Legacy` one uses `0` for empty and `1.0` for the card's own front plane.
    bool bPasses;
#if KSC_ENCODED
    bPasses = SurfaceCacheDepthGate16(Depth, Stored, DepthTolerance);
#else
    bPasses = (Stored > 0.0) && SurfaceCacheDepthGate(Depth, Stored, DepthTolerance);
#endif
    if (!bPasses) { continue; }
    vec3 Radiance = texture(uRadianceHistory, Uv).rgb;
    // A luminance-weighted average of what the hemisphere saw: the weight keeps a black (unlit /
    // not-yet-relit) neighbour from dragging the tap down, and it is bounded by the same clamp.
    float Luma = dot(Radiance, vec3(0.2126, 0.7152, 0.0722));
    Accum += Radiance * max(Luma, 1.0e-4);
    OutWeight += max(Luma, 1.0e-4);
  }
  return (OutWeight > 0.0) ? Accum / OutWeight : vec3(0.0);
}

// The whole deterministic hemisphere gather: `uTiles.z` fixed directions, rotated per (texel, frame).
vec3 SurfaceCacheOneBounce(SurfaceCacheCard Card, SurfaceCacheCardTile Tile, vec3 WorldPos,
  vec3 WorldN, float ProbeDistance, float Rotation, float AtlasSize, float DepthTolerance)
{
  int   Directions = clamp(int(uLight.uTiles.z), 1, 9);
  vec3  Accum      = vec3(0.0);
  float WeightSum  = 0.0;
  for (int Tap = 0; Tap < Directions; ++Tap)
  {
    vec3 Direction = SurfaceCacheCosineHemisphereDirection(Tap, WorldN, Rotation);
    // The origin is lifted along the normal so a tap can never re-read the texel that emitted it.
    vec3 Origin = WorldPos + WorldN * (ProbeDistance * 0.25) + Direction * ProbeDistance;
    float Weight = 0.0;
    vec3  Radiance = SurfaceCacheBounceTap(Card, Tile.ObjectCardRun, Origin, AtlasSize,
      DepthTolerance, Weight);
    Accum     += Radiance * Weight;
    WeightSum += Weight;
  }
  return (WeightSum > 0.0) ? Accum / WeightSum : vec3(0.0);
}
