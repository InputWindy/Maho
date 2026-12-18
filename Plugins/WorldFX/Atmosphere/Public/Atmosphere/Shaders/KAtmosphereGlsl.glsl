
// ── Maho Atmosphere: the frame block + cascade / PCF / height-fog / Froxel sampling ──────────────
// The `AtmosphereFrameBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereFrame.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `Maho::BuildAtmosphereGlsl`, so the field
// list, the std140 offsets and the `binding` live in exactly one place.
//@MAHO_UBO_BLOCK@

const vec2 KATMOSPHERE_POISSON_9[9] = vec2[9](
  vec2(-0.6136,  0.3145), vec2(-0.2248, -0.7046), vec2( 0.2265,  0.6602),
  vec2( 0.6419, -0.3531), vec2(-0.6822, -0.3328), vec2( 0.1084, -0.0080),
  vec2(-0.1140,  0.9628), vec2( 0.8955,  0.3238), vec2( 0.0345,  0.9132));

vec3 AtmosphereSunVector() { return normalize(uAtmosphere.uAtmosphereSunDirection.xyz); }

// A NDC position (Vulkan convention: x right, y DOWN) -> the world-space view ray.
vec3 AtmosphereViewRay(vec2 Ndc)
{
  return normalize(uAtmosphere.uAtmosphereCameraForward.xyz
    + uAtmosphere.uAtmosphereCameraRight.xyz * (Ndc.x * uAtmosphere.uAtmosphereCameraRight.w)
    - uAtmosphere.uAtmosphereCameraUp.xyz * (Ndc.y * uAtmosphere.uAtmosphereCameraUp.w));
}

// ── Cascade selection + transition blending ────────────────────────────────────────────────────

// The cascade a view distance belongs to; `OutBlend` is the 0..1 weight of the NEXT cascade.
int AtmosphereSelectCascade(float ViewDepth, out float OutBlend)
{
  int Count = int(uAtmosphere.uAtmosphereCsmParams.x);
  OutBlend = 0.0;
  if (Count <= 0)
  {
    return -1;
  }
  for (int Index = 0; Index < 4; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    vec4 Split = uAtmosphere.uAtmosphereCsmSplits[Index];
    if (ViewDepth < Split.y)
    {
      float BlendStart = Split.w;
      if (BlendStart > 0.0 && ViewDepth > BlendStart && (Index + 1) < Count)
      {
        OutBlend = clamp((ViewDepth - BlendStart) / max(Split.y - BlendStart, 1.0e-4), 0.0, 1.0);
      }
      return Index;
    }
  }
  return Count - 1;
}

// Cascade tile inside the 2x2 atlas (the atlas keeps ONE sampler2D for all four cascades).
vec2 AtmosphereShadowAtlasUv(int Cascade, vec2 Uv)
{
  int Tiles = max(int(uAtmosphere.uAtmosphereCsmParams.y), 1);
  vec2 Tile = vec2(float(Cascade % Tiles), float(Cascade / Tiles));
  return (Tile + clamp(Uv, vec2(0.0), vec2(1.0))) / float(Tiles);
}

// The normal-offset bias a PSSM needs: push the receiver out of its own shadow footprint by ONE shadow
// texel (scaled up as the surface turns away from the light), which removes acne AND the peter-panning a
// constant depth bias would trade it for.
vec3 AtmosphereNormalOffsetPosition(vec3 WorldPos, vec3 Normal, int Cascade, vec3 SunVector)
{
  float Texel = uAtmosphere.uAtmosphereCsmSplits[Cascade].z;
  float Slope = 1.0 + 2.0 * (1.0 - abs(dot(normalize(Normal), SunVector)));
  return WorldPos + normalize(Normal) * Texel * Slope;
}

// 9-tap Poisson-disc PCF for ONE cascade. Returns 1 = fully lit, 0 = fully shadowed.
float AtmosphereSampleCsmCascade(sampler2D ShadowAtlas, int Cascade, vec3 WorldPos, vec3 Normal)
{
  vec3 SunVector = AtmosphereSunVector();
  vec3 SamplePos = AtmosphereNormalOffsetPosition(WorldPos, Normal, Cascade, SunVector);
  vec4 Clip = uAtmosphere.uAtmosphereCsmViewProj[Cascade] * vec4(SamplePos, 1.0);
  if (!(Clip.w > 1.0e-6))
  {
    return 1.0;
  }
  vec3 Ndc = Clip.xyz / Clip.w;
  vec2 Uv = Ndc.xy * 0.5 + 0.5;
  if (any(lessThan(Uv, vec2(0.0))) || any(greaterThan(Uv, vec2(1.0))) || Ndc.z > 1.0 || Ndc.z < 0.0)
  {
    return 1.0; // outside the cascade: lit, never shadowed by a neighbour's texels
  }
  float Resolution = max(uAtmosphere.uAtmosphereCsmParams.z, 1.0);
  float Radius = 1.5 / Resolution;
  float Sum = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    vec2 Offset = KATMOSPHERE_POISSON_9[Tap] * Radius;
    float Stored = texture(ShadowAtlas, AtmosphereShadowAtlasUv(Cascade, Uv + Offset)).r;
    // A standard (non-Reverse-Z) shadow map: the stored depth is the NEAREST surface, so the receiver is
    // lit when it is not behind it.
    Sum += (Ndc.z <= Stored + 1.0e-4) ? 1.0 : 0.0;
  }
  return Sum / 9.0;
}

// The blended 4-cascade shadow factor a surface at `WorldPos` receives.
float AtmosphereCsmShadow(sampler2D ShadowAtlas, vec3 WorldPos, vec3 Normal, float ViewDepth)
{
  int Count = int(uAtmosphere.uAtmosphereCsmParams.x);
  float Blend = 0.0;
  int Cascade = AtmosphereSelectCascade(ViewDepth, Blend);
  if (Cascade < 0)
  {
    return 1.0;
  }
  float Primary = AtmosphereSampleCsmCascade(ShadowAtlas, Cascade, WorldPos, Normal);
  if (Blend <= 0.0 || (Cascade + 1) >= Count)
  {
    return Primary;
  }
  float Secondary = AtmosphereSampleCsmCascade(ShadowAtlas, Cascade + 1, WorldPos, Normal);
  return mix(Primary, Secondary, Blend);
}

// ── Height fog / aerial perspective ───────────────────────────────────────────────────────────

// Composites the analytic fog over an already-lit surface colour, integrating between `SegmentStart`
// and `WorldPos`. `StartDistance` is the no-fog bubble measured from `SegmentStart`.
vec3 AtmosphereApplyHeightFogRange(vec3 SceneColor, vec3 SegmentStart, vec3 WorldPos, float StartDistance)
{
  float Transmittance = AtmosphereHeightFogTransmittance(SegmentStart, WorldPos,
    uAtmosphere.uAtmosphereHeightFog, StartDistance);
  vec3 Delta = WorldPos - SegmentStart;
  float Length2 = dot(Delta, Delta);
  vec3 Ray = (Length2 > 1.0e-12) ? (Delta * inversesqrt(Length2))
                                 : normalize(uAtmosphere.uAtmosphereCameraForward.xyz);
  float CosTheta = max(dot(Ray, AtmosphereSunVector()), 0.0);
  float Directional = pow(CosTheta, max(uAtmosphere.uAtmosphereDirectionalColor.w, 1.0));
  float Occlusion = 1.0 - Transmittance;
  vec3 Inscattering = uAtmosphere.uAtmosphereHeightFogColor.rgb * Occlusion
    + uAtmosphere.uAtmosphereDirectionalColor.rgb * Directional * Occlusion;
  return SceneColor * Transmittance + Inscattering;
}

// Composites the analytic fog over an already-lit surface colour.
vec3 AtmosphereApplyHeightFog(vec3 SceneColor, vec3 WorldPos)
{
  vec3 Eye = uAtmosphere.uAtmosphereCameraPosition.xyz;
  return AtmosphereApplyHeightFogRange(SceneColor, Eye, WorldPos, uAtmosphere.uAtmosphereHeightFogColor.w);
}

// The TAIL of a ray: [SegmentStart, WorldPos] with no start-distance bubble (the caller has already
// clipped the segment to begin at `max(VolumeFar, StartDistance)`).
vec3 AtmosphereApplyHeightFogSegment(vec3 SceneColor, vec3 SegmentStart, vec3 WorldPos)
{
  return AtmosphereApplyHeightFogRange(SceneColor, SegmentStart, WorldPos, 0.0);
}

// ── Froxel volume sampling ────────────────────────────────────────────────────────────────────

// The integrated column at a world position: `rgb` = accumulated inscattering, `a` = transmittance.
vec4 AtmosphereSampleFroxelIntegrated(sampler3D FroxelIntegrated, vec3 WorldPos)
{
  if (uAtmosphere.uAtmosphereFroxelParams.w <= 0.0)
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  vec3 Eye = uAtmosphere.uAtmosphereCameraPosition.xyz;
  vec3 Delta = WorldPos - Eye;
  // RAY DISTANCE, not forward depth: the scatter kernel builds its voxels at
  // `Eye + Direction * ZCenter` (`KFroxelScatterBody.glsl`), and `AtmosphereCompositeFog` gates the
  // volume on `length(WorldPos - Eye)`. Sampling by forward depth would address a shorter slice for
  // every off-axis pixel (the error grows as 1/cos of the pixel's angle).
  float ViewDepth = length(Delta);
  float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
  float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
  if (!(ViewDepth > NearZ))
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  float Depth = max(uAtmosphere.uAtmosphereFroxelGrid.z, 1.0);
  float W = AtmosphereFroxelDepthCoordinate(NearZ, FarZ, Depth, ViewDepth);
  vec4 Clip = uAtmosphere.uAtmosphereViewProj * vec4(WorldPos, 1.0);
  if (!(Clip.w > 1.0e-6))
  {
    return vec4(0.0, 0.0, 0.0, 1.0);
  }
  vec2 Uv = clamp((Clip.xy / Clip.w) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  return texture(FroxelIntegrated, vec3(Uv, W));
}

// The full fogged surface. THE MEDIUM IS APPLIED EXACTLY ONCE, which is the entire difference between
// "clear air with depth" and "the whole frame behind a sheet of milk":
//
//   - INSIDE the Froxel volume every voxel already evaluates the SAME height-fog density the analytic
//     integral uses (`AtmosphereFroxelScatter`: `Fog.x * exp(-Fog.y * (y - Fog.z))`, gated by the fog's
//     start distance and by the CSM), and the integrate pass turns it into `rgb = in-scatter`,
//     `a = transmittance` along the exact view ray. Compositing that and THEN running the analytic
//     height-fog integral over the same metres counts one column of air TWICE: the transmittances multiply
//     (`0.4 * 0.4 = 0.16`) and the two in-scatter terms add, so a scene that should be crisp 20 m away
//     comes out bright, low-contrast and washed out -- the "透明白膜" symptom, and it gets worse the higher
//     the sun's illuminance is because both terms are lit by it.
//   - BEYOND the volume's far plane (or with the volume disabled) the analytic integral IS the medium.
//
// A sky pixel (Reverse-Z depth == 0) gets nothing: the sky pass already carries its own aerial perspective.
vec3 AtmosphereCompositeFog(vec3 SceneColor, vec3 WorldPos, vec4 Froxel, float RawDepth)
{
  if (!(RawDepth > 0.0))
  {
    return SceneColor;
  }

  const bool  bVolume   = uAtmosphere.uAtmosphereFroxelParams.w > 0.0;
  const float VolumeFar = uAtmosphere.uAtmosphereFroxelParams.y;
  const vec3  Eye       = uAtmosphere.uAtmosphereCameraPosition.xyz;
  const vec3  Volumetric = SceneColor * clamp(Froxel.a, 0.0, 1.0) + max(Froxel.rgb, vec3(0.0));
  const vec3  Delta     = WorldPos - Eye;
  const float Distance  = length(Delta);

  if (!bVolume)
  {
    return AtmosphereApplyHeightFog(SceneColor, WorldPos);
  }

  // The volume owns the pixels it covers -- one medium, one integration.
  if (Distance <= VolumeFar)
  {
    return Volumetric;
  }

  // Past the volume: the Froxel column ALREADY integrated [Eye, VolumeFar] (its start distance and
  // density are the same medium), so the analytic height fog owns only the TAIL [VolumeFar, WorldPos].
  // Integrating [Eye, WorldPos] here used to count one column of air twice and produced a visible jump
  // at the volume's far plane.
  const vec3  Ray   = (Distance > 1.0e-6) ? (Delta / Distance) : uAtmosphere.uAtmosphereCameraForward.xyz;
  const float FogStart = max(uAtmosphere.uAtmosphereHeightFogColor.w, 0.0);
  const float Begin = min(max(VolumeFar, FogStart), Distance);
  const vec3  TailStart = Eye + Ray * Begin;
  return AtmosphereApplyHeightFogSegment(Volumetric, TailStart, WorldPos);
}
