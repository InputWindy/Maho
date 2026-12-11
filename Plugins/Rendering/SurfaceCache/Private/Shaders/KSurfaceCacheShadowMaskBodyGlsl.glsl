
void main()
{
  uint TileIndex = gl_WorkGroupID.x;
  uint LightSlot = gl_WorkGroupID.y;
  if (float(TileIndex) >= uLight.uWindow.x) { return; }
  if (float(LightSlot) >= uLight.uWindow.y) { return; }

  SurfaceCacheCardTile Tile = uSurfaceCacheCardTiles[TileIndex];
  if (!SurfaceCacheCardTileValid(Tile.Packed)) { return; }
  SurfaceCacheCard Card = uSurfaceCacheCards[SurfaceCacheCardTileIndex(Tile.Packed)];
  if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { return; }

  uint  LightsPerTile = uint(max(int(uLight.uWindow.y), 1));
  uvec2 TileCoord     = SurfaceCacheCardTileCoord(Tile.Packed);
  ivec2 Local         = ivec2(TileCoord * uint(KSC_TILE_SIZE) + gl_LocalInvocationID.xy);
  int   EdgeX         = int(SurfaceCacheCardEdgeX(Card));
  int   EdgeY         = int(SurfaceCacheCardEdgeY(Card));
  uint  TexelIndex    = SurfaceCacheShadowTexelIndex(gl_LocalInvocationID.xy);
  uint  Word          = SurfaceCacheShadowWord(TileIndex, LightSlot, TexelIndex, LightsPerTile);
  if (Word >= uint(uSurfaceCacheShadowMaskTiles.length())) { return; }

  float Factor    = 1.0;
  bool  bComplete = true;

  bool bInsideCard = (Local.x < EdgeX) && (Local.y < EdgeY);
  if (bInsideCard)
  {
    ivec2 Texel       = ivec2(Card.AtlasRect.xy) + Local;
    vec4  NormalTexel = texelFetch(uNormalAtlas, Texel, 0);
    float StoredDepth = texelFetch(uDepthAtlas, Texel, 0).r;
    // An EMPTY texel (no coverage, or -- in the `SqrtAlbedo` encoding -- the `1.0` depth sentinel) is never
    // shadowed: it emits no light, so a "fully lit, complete" slot is both correct and what keeps a
    // re-resized tile from holding a stale one.
    bool bCovered = (NormalTexel.a > 0.5);
#if KSC_ENCODED
    bCovered = bCovered && (StoredDepth < 1.0);
#endif
    if (bCovered)
    {
      vec3 Normal   = normalize(NormalTexel.xyz * 2.0 - 1.0);
      vec3 WorldN   = SurfaceCacheCardWorldNormal(Card, Normal);
      vec3 WorldPos = SurfaceCacheCardTexelWorldPosition(Card, Local, EdgeX, EdgeY, StoredDepth);
      float Bias    = max(uLight.uSdfParams.w, 0.0);

      if (LightSlot == 0u)
      {
        // Slot 0 is ALWAYS the sun: it comes from `FSurfaceCacheLightingParams`, so the existing sun API is
        // untouched by the local-light array.
        vec3 L = normalize(uLight.uSunDirection.xyz);
        if (dot(WorldN, L) > 0.0)
        {
          vec3 Origin = SurfaceCacheCardWorldPositionForShadowing(WorldPos, L, WorldN, Bias);
          Factor = SurfaceCacheTraceShadow(Origin, L);
        }
      }
      else
      {
        uint LightIndex = LightSlot - 1u;
        if (LightIndex < uint(uSurfaceCacheLights.length()))
        {
          SurfaceCacheLocalLight Light = uSurfaceCacheLights[LightIndex];
          vec3  ToLight     = vec3(0.0, 1.0, 0.0);
          float Attenuation = SurfaceCacheLocalLightAttenuation(Light, WorldPos, ToLight);
          bool  bShadowed   = (Attenuation > 0.0)
            && ((Light.Meta.y & KSC_LIGHT_FLAG_CAST_SHADOW) != 0u);
          if (bShadowed)
          {
            vec3 Origin = SurfaceCacheCardWorldPositionForShadowing(WorldPos, ToLight, WorldN, Bias);
            Factor = SurfaceCacheTraceShadow(Origin, ToLight);
          }
        }
        // No light in that slot: a COMPLETE "fully lit" keeps the slot addressable for the next dispatch.
      }
    }
  }

  atomicAnd(uSurfaceCacheShadowMaskTiles[Word], SurfaceCacheShadowClearMask(TexelIndex));
  atomicOr(uSurfaceCacheShadowMaskTiles[Word],
    SurfaceCacheShadowWriteMask(SurfaceCacheEncodeShadowMask(Factor, bComplete), TexelIndex));
}
