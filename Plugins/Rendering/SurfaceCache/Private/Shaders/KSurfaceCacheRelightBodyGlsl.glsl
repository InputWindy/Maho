
void main()
{
  uint TileIndex = gl_WorkGroupID.x;
  if (float(TileIndex) >= uLight.uWindow.x) { return; }

  SurfaceCacheCardTile Tile = uSurfaceCacheCardTiles[TileIndex];
  if (!SurfaceCacheCardTileValid(Tile.Packed)) { return; }
  SurfaceCacheCard Card = uSurfaceCacheCards[SurfaceCacheCardTileIndex(Tile.Packed)];
  if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { return; }

  uvec2 TileCoord = SurfaceCacheCardTileCoord(Tile.Packed);
  ivec2 Local     = ivec2(TileCoord * uint(KSC_TILE_SIZE) + gl_LocalInvocationID.xy);
  int   EdgeX     = int(SurfaceCacheCardEdgeX(Card));
  int   EdgeY     = int(SurfaceCacheCardEdgeY(Card));
  // A tile whose invocation falls outside the card's REAL resolution writes NOTHING: clamping it onto the
  // last texel would make two invocations race on the same one (the pre-W3-2 grid did exactly that for
  // every card smaller than 128). The tile list is built from `ceil(W/8) * ceil(H/8)`, so this can only
  // happen for a non-multiple-of-8 edge, which the power-of-two ladder never produces.
  if (Local.x >= EdgeX || Local.y >= EdgeY) { return; }
  ivec2 Texel = ivec2(Card.AtlasRect.xy) + Local;

  float AtlasSize = max(uLight.uParams.z, 1.0);
  vec4  Albedo      = texelFetch(uAlbedoAtlas, Texel, 0);
  vec4  NormalTexel = texelFetch(uNormalAtlas, Texel, 0);
  float StoredDepth = texelFetch(uDepthAtlas, Texel, 0).r;

  // ── An empty texel has no light and NO history: zeroing all three images is what keeps a hole in a card
  //    from accumulating a stale radiance the next resize would resurface. The `1.0` depth sentinel is an
  //    SC-08 (`SqrtAlbedo`) concept only -- in the `Legacy` encoding `0` means empty and `1.0` is a REAL
  //    far depth, so applying the sentinel there would black out a covered texel.
  bool bEmpty = (NormalTexel.a <= 0.5);
#if KSC_ENCODED
  bEmpty = bEmpty || (StoredDepth >= 1.0);
#endif
  if (bEmpty)
  {
    imageStore(uRadianceAtlas, Texel, vec4(0.0));
#if KSC_HISTORY
    imageStore(uAccumulatedFrames, Texel, vec4(0.0));
    imageStore(uSecondMoment, Texel, vec4(0.0));
#endif
    return;
  }

  float Opacity = (Albedo.a > 0.0) ? clamp(Albedo.a, 0.0, 1.0) : 1.0;
#if KSC_ENCODED
  vec3 Diffuse  = SurfaceCacheDecodeSqrtAlbedo(Albedo.rgb);
  vec3 Normal   = SurfaceCacheDecodeTwoChannelNormal(NormalTexel.xy, 1.0);
  vec3 Emissive = texelFetch(uEmissiveAtlas, Texel, 0).rgb;
#else
  vec3 Diffuse  = Albedo.rgb;
  vec3 Normal   = normalize(NormalTexel.xyz * 2.0 - 1.0);
  vec3 Emissive = vec3(0.0);
#endif
  vec3 WorldN   = SurfaceCacheCardWorldNormal(Card, Normal);
  vec3 WorldPos = SurfaceCacheCardTexelWorldPosition(Card, Local, EdgeX, EdgeY, StoredDepth);
  uint LightsPerTile = uint(max(int(uLight.uWindow.y), 1));
  uvec2 Coord = gl_LocalInvocationID.xy;

  // ── Direct: the sun (slot 0) plus every local light (slots 1..N-1), each scaled by its mask factor.
  vec3 Direct = vec3(0.0);
  {
    vec3  L      = normalize(uLight.uSunDirection.xyz);
    float NdotL  = max(dot(WorldN, L), 0.0);
    float Shadow = (uLight.uShadowParams.x > 0.0) ? SurfaceCacheReadMask(TileIndex, 0u, Coord, LightsPerTile)
                                                  : 1.0;
    Direct += uLight.uSunColorHdr.rgb * (NdotL * Shadow);
  }
  for (uint Slot = 1u; Slot < LightsPerTile; ++Slot)
  {
    uint LightIndex = Slot - 1u;
    if (LightIndex >= uint(uSurfaceCacheLights.length())) { break; }
    SurfaceCacheLocalLight Light = uSurfaceCacheLights[LightIndex];
    float Attenuation = 0.0;
    vec3  Emitted     = SurfaceCacheEvaluateLocalLight(Light, WorldPos, WorldN, Attenuation);
    if (Attenuation <= 0.0) { continue; }
    float Shadow = (uLight.uShadowParams.x > 0.0) ? SurfaceCacheReadMask(TileIndex, Slot, Coord, LightsPerTile)
                                                  : 1.0;
    Direct += Emitted * Shadow;
  }

  // ── Ambient: the baked L2 SKY SH (with the SDF-derived cone) when available, the constant otherwise.
  vec3 Ambient;
  if (uLight.uSkyAmbient.w > 0.0)
  {
    SurfaceCacheSkySh9 SkySh;
    for (int Index = 0; Index < 9; ++Index) { SkySh.Coeff[Index] = uLight.uSh[Index]; }
    float CosThetaAO = SurfaceCacheSkyConeCosine(WorldPos, WorldN);
    Ambient = SurfaceCacheEvaluateSkyShIrradianceAoCone(SkySh, WorldN, CosThetaAO);
  }
  else
  {
    Ambient = uLight.uSkyAmbient.rgb * (0.5 + 0.5 * WorldN.y);
  }

  // ── Indirect: the REAL 1-bounce gather (or the legacy scalar gain, byte-identical to the W2 kernel).
  float ProbeDistance = max(uLight.uTiles.w, 1.0e-3) * max(Card.WorldAxisXExtentX.w, 1.0e-3);
  vec3 Indirect = vec3(0.0);
#if !KSC_LEGACY_BOUNCE
  if (uLight.uTiles.y > 0.0)
  {
    float Rotation = SurfaceCacheTapRotation(Texel, uLight.uWindow.z);
    Indirect = SurfaceCacheOneBounce(Card, Tile, WorldPos, WorldN, ProbeDistance, Rotation, AtlasSize,
      max(uLight.uParams.w, 0.0));
  }
#endif

  vec3 Target;
#if KSC_LEGACY_BOUNCE
  Target = (Diffuse * (Direct + Ambient) * (1.0 + uLight.uParams.x) + Emissive) * Opacity;
#else
  Target = (Diffuse * (Direct + Ambient + Indirect * uLight.uParams.x) + Emissive) * Opacity;
#endif

  // ── Temporal: `NumFramesAccumulated` + `SecondMoment` when the history images exist, the W2 EMA otherwise.
  //
  // WHO OWNS THE WEIGHT: `uParams.y` is the caller's `TemporalHysteresis` and it is this module's PUBLIC
  // temporal knob, so an explicit partial blend (`< 1`) is honored EXACTLY -- `0.5` means
  // `mix(Previous, Target, 0.5)` and nothing else. `P3.9` grades that to `5e-3` ("a real temporal EMA, not a
  // snap"), and a variance heuristic silently turning it into a snap is precisely the regression it guards.
  // The second moment therefore owns the DEFAULT (`1` = full trust in the new frame), the only setting where
  // "is this a real lighting change or just accumulation noise?" is the module's question to answer.
  vec3  Previous = texelFetch(uRadianceHistory, Texel, 0).rgb;
  float Alpha    = clamp(uLight.uParams.y, 0.0, 1.0);
#if KSC_HISTORY
  if (uLight.uWindow.w > 0.0)
  {
    // `uAccumulatedFrames` / `uSecondMoment` are STORAGE IMAGES (`image2D`), not samplers: GLSL has no
    // `texelFetch` overload for an image, so the read is `imageLoad`. Using `texelFetch` here is a hard
    // compile error (`no matching overloaded function found`, then `.rg` reads out of a float), which is
    // exactly the failure the W2-2 / P3.9 block reported before this line was corrected.
    float Frames = min(imageLoad(uAccumulatedFrames, Texel).r * 255.0, uLight.uHistory.x);
    vec2  Moment = imageLoad(uSecondMoment, Texel).rg;
    float MeanLuma   = dot(Previous, vec3(0.2126, 0.7152, 0.0722));
    float TargetLuma = dot(Target, vec3(0.2126, 0.7152, 0.0722));
    float Variance   = max(0.0, Moment.x - MeanLuma * MeanLuma);
    float Sigma      = sqrt(Variance);
    float Kappa      = max(uLight.uHistory.y, 1.0e-3);
    float Base       = 1.0 / (Frames + 1.0);
    float Motion     = (Frames > 0.5)
      ? clamp(abs(TargetLuma - MeanLuma) / (Kappa * Sigma + 1.0e-4), 0.0, 1.0) : 1.0;
    if (Alpha >= 1.0)
    {
      Alpha = clamp(mix(Base, 1.0, Motion), uLight.uHistory.z, max(uLight.uHistory.z, uLight.uHistory.w));
    }
    float TargetMoment = TargetLuma * TargetLuma;
    float MaxChannel   = max(Target.x, max(Target.y, Target.z));
    float TargetMaxMoment = MaxChannel * MaxChannel;
    float NextFrames = min(Frames + 1.0, uLight.uHistory.x);
    imageStore(uAccumulatedFrames, Texel, vec4(NextFrames / 255.0, 0.0, 0.0, 1.0));
    imageStore(uSecondMoment, Texel, vec4(mix(Moment.x, TargetMoment, Alpha),
      mix(Moment.y, TargetMaxMoment, Alpha), 0.0, 1.0));
  }
#endif
  imageStore(uRadianceAtlas, Texel, vec4(mix(Previous, Target, Alpha), 1.0));
}
