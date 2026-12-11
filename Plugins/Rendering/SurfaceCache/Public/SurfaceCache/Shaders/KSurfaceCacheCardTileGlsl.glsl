
// ── Maho W3-2 / SC-07: 8x8 card tile + local light + shadow mask + slope-adaptive bias ────────────
const uint KSC_TILE_SIZE       = 8u;
const uint KSC_NULL_CARD_TILE  = 0xFFFFFFFFu;
const uint KSC_TILE_INDEX_MASK = 0x00FFFFFFu;
const uint KSC_TILE_COORD_MASK = 0x0000000Fu;

float SurfaceCacheSaturate(float Value) { return clamp(Value, 0.0, 1.0); }

struct SurfaceCacheCardTile
{
  uint Packed;        // PackSurfaceCacheCardTile(CardIndex, TileCoordX, TileCoordY)
  uint ObjectCardRun; // (FirstCardSlot | CardCount << 16) of the tile's OWN object
};

// Ported from UE 5.6 LumenCardTile.ush:29-35 (PackCardTileData).
uint SurfaceCachePackCardTile(uint CardIndex, uint TileCoordX, uint TileCoordY)
{
  return (CardIndex & KSC_TILE_INDEX_MASK)
       | ((TileCoordX & KSC_TILE_COORD_MASK) << 24u)
       | ((TileCoordY & KSC_TILE_COORD_MASK) << 28u);
}

// Ported from UE 5.6 LumenCardTile.ush:20-27 (UnpackCardTileData).
uint  SurfaceCacheCardTileIndex(uint Packed) { return Packed & KSC_TILE_INDEX_MASK; }
uvec2 SurfaceCacheCardTileCoord(uint Packed)
{
  return uvec2((Packed >> 24u) & KSC_TILE_COORD_MASK, (Packed >> 28u) & KSC_TILE_COORD_MASK);
}
bool  SurfaceCacheCardTileValid(uint Packed) { return Packed != KSC_NULL_CARD_TILE; }
uint  SurfaceCacheCardRunFirst(uint Run) { return Run & 0xFFFFu; }
uint  SurfaceCacheCardRunCount(uint Run) { return (Run >> 16u) & 0xFFu; }

// ── Local lights (`FSurfaceCacheLightGpu`, 64 B, four vec4 rows) ──────────────────────────────────
struct SurfaceCacheLocalLight
{
  vec4  WorldPositionInvRadius; // xyz = world position, w = 1 / radius (0 = no radial falloff)
  vec4  ColorFalloff;           // rgb = HDR radiance,       w = FalloffExponent (0 = inverse square)
  vec4  DirectionCosOuter;      // xyz = travel direction,   w = cos(outer cone)
  uvec4 Meta;                   // x = type, y = flags, z = bit-cast spot ramp, w = bit-cast SourceRadius (m)
};

const uint KSC_LIGHT_DIRECTIONAL = 0u;
const uint KSC_LIGHT_POINT       = 1u;
const uint KSC_LIGHT_SPOT        = 2u;
const uint KSC_LIGHT_FLAG_CAST_SHADOW = 1u;

float SurfaceCacheLightSpotRamp(SurfaceCacheLocalLight Light)
{
  float Ramp = uintBitsToFloat(Light.Meta.z);
  return (Ramp > 0.0) ? Ramp : 1.0e4;
}

// ── The capsule light integral (`IntegrateLight` / `CreateCapsuleIntegrateContext`) ────────────────
//
// UE's non-rect local light is a CAPSULE (`FCapsuleLight`, `Engine/Shaders/Private/DeferredLightingCommon.ush
// :314-324`); `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`:321-322`). Two formulas:
//
//   falloff   : `CapsuleLightIntegrate.ush:14-35` -- `rcp(d^2 + Capsule.DistBiasSqr)` for a point light, i.e.
//               `1 / (d^2 + 1)` because `Capsule.DistBiasSqr = 1` (`DeferredLightingCommon.ush:320`, whose
//               `:512` comment reads "Sphere falloff (technically just 1/d2 but this avoids inf)");
//   cosine    : `:51-73` -- the geometric cosine, then `SphereHorizonCosWrap` when `Capsule.Radius > 0`.
//
// The radius is NOT in the falloff denominator: `+ SourceRadius^2` there makes a lamp's delivered energy a
// function of the fixture size the level authored, which UE's model never does.

// `SphereHorizonCosWrap` (`Engine/Shaders/Private/CapsuleLight.ush:95-128`), the `#if 1` branch.
// `SinAlphaSqr` MUST be `> 0` -- the caller gates on `SourceRadius > 0` (`CapsuleLightIntegrate.ush:65`).
float SurfaceCacheSphereHorizonCosWrap(float NoL, float SinAlphaSqr)
{
  float SinAlpha = sqrt(SinAlphaSqr);
  if (NoL < SinAlpha)
  {
    NoL = max(NoL, -SinAlpha);
    NoL = (SinAlpha + NoL) * (SinAlpha + NoL) / (4.0 * SinAlpha);
  }
  return NoL;
}

// `LineIrradiance`'s `BaseIrradiance` (`CapsuleLight.ush:78-92`), the TUBE arm: `:84-87` line for line, i.e.
// `1 / (|L0||L1|(1 + cos)/2 + DistanceBiasSqr)`. With `L0 == L1 == ToLight` (`Length == 0`) it collapses to
// `1 / (d^2 + DistBiasSqr)`, the point branch of `IntegrateLight` (`CapsuleLightIntegrate.ush:28`).
float SurfaceCacheLineIrradianceFalloff(vec3 Line0, vec3 Line1, float DistanceBiasSqr)
{
  float InvLength0  = 1.0 / sqrt(dot(Line0, Line0));
  float InvLength1  = 1.0 / sqrt(dot(Line1, Line1));
  float InvLength01 = InvLength0 * InvLength1;
  float CosSubtended = dot(Line0, Line1) * InvLength01;
  return InvLength01 / (CosSubtended * 0.5 + 0.5 + DistanceBiasSqr * InvLength01);
}

// `IntegrateLight` (`CapsuleLightIntegrate.ush:14-35`), the two arms of `:19-24` / `:27-29`. `CapsuleLength`
// is `SourceLength` (`DeferredLightingCommon.ush:317`); this record has no such word, so every lamp is
// `Length == 0` -- UE's own definition of a point light -- and the tube arm is the same function's other
// branch, kept verbatim for a record that starts carrying a length.
const float KSC_CAPSULE_LENGTH = 0.0;

float SurfaceCacheCapsuleFalloff(vec3 ToLight, float CapsuleLength, vec3 CapsuleTangent)
{
  if (CapsuleLength > 0.0)
  {
    // `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`DeferredLightingCommon.ush:321-322`).
    vec3 HalfAxis = (0.5 * CapsuleLength) * CapsuleTangent;
    return SurfaceCacheLineIrradianceFalloff(ToLight - HalfAxis, ToLight + HalfAxis, 1.0);
  }
  return 1.0 / (dot(ToLight, ToLight) + 1.0);
}

// Ported from UE 5.6 DeferredLightingCommon.ush (GetLocalLightAttenuation):
//   `pow(saturate(1 - d^2 * InvRadius^2), FalloffExponent)` or `1 / (d^2 + 1)`, times the spot ramp.
//
// `OutNoL` is `saturate(NoL)` after `SphereHorizonCosWrap` (`CapsuleLightIntegrate.ush:65-72`). The caller
// MUST use it instead of its own `dot(N, ToLight)`: for a sized emitter the two differ by exactly the
// terminator softening, which is `Context.NoL` passed beside `Context.L` in UE (`:122`).
//
// `Capsule.Length` is `SourceLength` (`DeferredLightingCommon.ush:317`). This record has no such word and the
// manifest authors no tube, so every lamp is `Length == 0` -- UE's own definition of a point light;
// `ComputeSurfaceCacheLineIrradianceFalloff` above (the CPU twin) is the same function's tube branch.
float SurfaceCacheLocalLightAttenuation(SurfaceCacheLocalLight Light, vec3 WorldPos, vec3 WorldNormal,
  out vec3 OutToLight, out float OutNoL)
{
  vec3  Position  = Light.WorldPositionInvRadius.xyz;
  float InvRadius = Light.WorldPositionInvRadius.w;
  float Exponent  = Light.ColorFalloff.w;
  vec3  Direction = Light.DirectionCosOuter.xyz;
  OutNoL = 1.0;

  if (Light.Meta.x == KSC_LIGHT_DIRECTIONAL)
  {
    // A directional light has no emitting shape, so its cosine is the plain geometric one: the
    // `Capsule.Radius > 0` terminator wrap below must not apply to it (`CapsuleLightIntegrate.ush:65`).
    OutToLight = -Direction;
    OutNoL = clamp(dot(WorldNormal, OutToLight), 0.0, 1.0);
    return 1.0;
  }

  vec3  Delta      = Position - WorldPos;
  float DistanceSq = dot(Delta, Delta);
  float Distance   = sqrt(DistanceSq);
  OutToLight = (Distance > 1.0e-6) ? Delta / Distance : vec3(0.0, 1.0, 0.0);

  // `IntegrateLight`'s point branch (`CapsuleLightIntegrate.ush:58-59`): `rcp(DistSqr + DistBiasSqr)`.
  const float CapsuleFalloff = SurfaceCacheCapsuleFalloff(Delta, KSC_CAPSULE_LENGTH, Direction);
  float Falloff = 1.0;
  if (InvRadius > 0.0)
  {
    float Normalized = DistanceSq * InvRadius * InvRadius;
    Falloff = (Exponent > 0.0) ? pow(max(0.0, 1.0 - Normalized), Exponent) : CapsuleFalloff;
  }
  else if (Exponent <= 0.0)
  {
    Falloff = CapsuleFalloff;
  }

  // `CreateCapsuleIntegrateContext`'s cosine half (`:58-72`): the geometric cosine, then the sphere
  // terminator when the record authored a radius, then `saturate`.
  float NoL = dot(WorldNormal, OutToLight);
  const float SourceRadius = uintBitsToFloat(Light.Meta.w);
  if (SourceRadius > 0.0)
  {
    const float SinAlphaSqr = clamp(SourceRadius * SourceRadius * Falloff, 0.0, 1.0);
    NoL = SurfaceCacheSphereHorizonCosWrap(NoL, SinAlphaSqr);
  }
  OutNoL = clamp(NoL, 0.0, 1.0);

  if (Light.Meta.x == KSC_LIGHT_SPOT)
  {
    Falloff *= SurfaceCacheSaturate((-dot(OutToLight, Direction) - Light.DirectionCosOuter.w)
      * SurfaceCacheLightSpotRamp(Light));
  }
  return max(0.0, Falloff);
}

/// @brief The REACH-ONLY overload: the attenuation without the cosine.
///
/// A consumer that only asks "does this light reach this texel" (the shadow-mask kernel's
/// `Attenuation > 0` gate) has no use for `NoL`, and the returned attenuation does not depend on it: the
/// sphere terminator reads `Falloff` alone (`SinAlphaSqr = saturate(Radius^2 * Falloff)`,
/// `CapsuleLightIntegrate.ush:68`). Keeping this overload means such a consumer keeps its call unchanged
/// while the formula underneath it is the same `1 / (d^2 + 1)` + wrap pair the relight path evaluates.
float SurfaceCacheLocalLightAttenuation(SurfaceCacheLocalLight Light, vec3 WorldPos, out vec3 OutToLight)
{
  float UnusedNoL = 0.0;
  return SurfaceCacheLocalLightAttenuation(Light, WorldPos, vec3(0.0), OutToLight, UnusedNoL);
}

vec3 SurfaceCacheEvaluateLocalLight(SurfaceCacheLocalLight Light, vec3 WorldPos, vec3 WorldNormal,
  out float OutAttenuation)
{
  vec3  ToLight = vec3(0.0, 1.0, 0.0);
  float NoL = 0.0;
  OutAttenuation = SurfaceCacheLocalLightAttenuation(Light, WorldPos, normalize(WorldNormal), ToLight, NoL);
  return Light.ColorFalloff.rgb * (OutAttenuation * NoL);
}

// ── The per-tile shadow mask (7-bit factor + 1-bit complete, 8 bits per texel) ─────────────────────
const uint KSC_SHADOW_FACTOR_BITS = 7u;
const uint KSC_SHADOW_FACTOR_MASK = 0x7Fu;
const uint KSC_SHADOW_COMPLETE    = 0x80u;
const uint KSC_SHADOW_TEXEL_COUNT = 64u;
const uint KSC_SHADOW_DWORDS      = 16u;

uint  SurfaceCacheShadowTexelIndex(uvec2 Coord)
{
  return (Coord.y & (KSC_TILE_SIZE - 1u)) * KSC_TILE_SIZE + (Coord.x & (KSC_TILE_SIZE - 1u));
}
// Ported from UE 5.6 LumenSceneDirectLighting.ush:103-105, extended with the light slot.
uint  SurfaceCacheShadowWord(uint TileIndex, uint LightSlot, uint TexelIndex, uint LightsPerTile)
{
  return (TileIndex * LightsPerTile + LightSlot) * KSC_SHADOW_DWORDS + (TexelIndex >> 2u);
}
uint  SurfaceCacheShadowShift(uint TexelIndex) { return (TexelIndex & 3u) * 8u; }
float SurfaceCacheDecodeShadowFactor(uint Mask)
{
  return float(Mask & KSC_SHADOW_FACTOR_MASK) * (1.0 / 127.0);
}
bool  SurfaceCacheShadowComplete(uint Mask) { return (Mask & KSC_SHADOW_COMPLETE) != 0u; }

uint SurfaceCacheEncodeShadowMask(float Factor, bool bComplete)
{
  uint Quantized = uint(clamp(Factor, 0.0, 1.0) * 127.0 + 0.5);
  return (Quantized & KSC_SHADOW_FACTOR_MASK) | (bComplete ? KSC_SHADOW_COMPLETE : 0u);
}

// The atomic accumulate pair, ported from UE 5.6 LumenSceneDirectLighting.ush:146-154.
//
// A GLSL `atomic*` builtin needs a BUFFER VARIABLE as its first argument (a function parameter, even an
// `inout` one, is not an lvalue the backend can prove), so the snippet hands back the two masks and the
// caller spells the two atomics against its own RW buffer -- which is also what keeps this snippet free
// of a binding:
//
//   uint Word = SurfaceCacheShadowWord(TileIndex, LightSlot, TexelIndex, LightsPerTile);
//   if (bClearFirst) { atomicAnd(RWShadowMaskTiles[Word], SurfaceCacheShadowClearMask(TexelIndex)); }
//   uint Bits = SurfaceCacheShadowWriteMask(MaskBits, TexelIndex);
//   if (Bits != 0u)  { atomicOr (RWShadowMaskTiles[Word], Bits); }
uint SurfaceCacheShadowClearMask(uint TexelIndex)
{
  return ~((KSC_SHADOW_FACTOR_MASK | KSC_SHADOW_COMPLETE) << SurfaceCacheShadowShift(TexelIndex));
}
uint SurfaceCacheShadowWriteMask(uint EncodedMask, uint TexelIndex)
{
  return (EncodedMask & (KSC_SHADOW_FACTOR_MASK | KSC_SHADOW_COMPLETE))
    << SurfaceCacheShadowShift(TexelIndex);
}

// ── Slope-adaptive shadow bias (UE 5.6 LumenSceneLighting.ush:17-36) ──────────────────────────────
float SurfaceCacheCardBiasForShadowing(float LightDotNormal, float BiasValue)
{
  float SurfaceBias = max(BiasValue, 0.0);
  return SurfaceBias + 2.0 * SurfaceBias * SurfaceCacheSaturate(1.0 - LightDotNormal);
}

vec3 SurfaceCacheCardWorldPositionForShadowing(vec3 WorldPos, vec3 L, vec3 WorldNormal, float BiasValue)
{
  return WorldPos + L * SurfaceCacheCardBiasForShadowing(dot(L, WorldNormal), BiasValue);
}

float SurfaceCacheDistanceBasedHeightfieldBias(float SurfaceBias, float DistanceToCamera)
{
  return clamp(SurfaceBias * DistanceToCamera, 0.01, 100.0);
}
