
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereLutBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereLut.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `AtmosphereShaders::BuildLutKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 20, rgba16f) uniform image2D uMultiScatteringLut;

// The transmittance LUT lookup for a SUN path from a point at `RadiusKm`.
vec3 AtmosphereSampleSunTransmittance(float RadiusKm, float CosZenith)
{
  float Altitude = RadiusKm - uLut.uGeometry.x;
  return texture(uTransmittanceLut,
    AtmosphereTransmittanceUvEx(Altitude, CosZenith, uLut.uGeometry.x, uLut.uGeometry.y)).rgb;
}

// The first-order in-scatter along one ray, and the fraction of the light the medium re-scatters.
//
// TWO outputs, both of which the multiple-scattering estimate needs, and both EXACTLY what UE 5.6's
// `IntegrateSingleScatteredLuminance` produces for this LUT (`SkyAtmosphere.usf:620-629, 739-740`):
//
//   * `OutRadiance` -- the first-order radiance with the ISOTROPIC phase `1/(4*pi)`. The multi-scattering
//     LUT is baked with `MieRayPhase = false`, i.e. UE substitutes `uniformPhase = 1/(4*pi)`
//     (`SkyAtmosphere.usf:531`) for Rayleigh and Mie alike (`:626-628`). Omitting it makes every
//     quantity below 4*pi times too large -- which is exactly what this kernel used to do.
//   * `OutMultiScatAs1` -- `integral(T * sigma_s ds)`, UE's `Result.MultiScatAs1 += Throughput *
//     Medium.Scattering * 1.0 * dt` (`:740`). The `1.0` in UE's line is "the integration of luminance
//     over the 4*pi of a sphere, assuming an isotropic phase 1/(4*pi)" (`:739`), i.e. the two factors
//     cancel. This is the RATIO `r` of the geometric series -- NOT a ratio of two radiances, which is
//     what this kernel used to compute (and then clamp at 0.9, i.e. amplify by 10x).
vec3 AtmosphereMarchSingleScattering(float RadiusKm, vec3 Direction, vec3 SunDirection, int Steps,
  out vec3 OutMultiScatAs1)
{
  OutMultiScatAs1 = vec3(0.0);
  bool  bHitGround = false;
  float Length = AtmosphereRayLengthEx(RadiusKm, Direction.y, uLut.uGeometry.x, uLut.uGeometry.y,
    bHitGround);
  if (!(Length > 0.0))
  {
    return vec3(0.0);
  }
  float Step = Length / float(max(Steps, 1));
  vec3  Accumulated = vec3(0.0);
  vec3  ViewTransmittance = vec3(1.0);
  for (int Index = 0; Index < 32; ++Index)
  {
    if (Index >= Steps)
    {
      break;
    }
    float T = (float(Index) + 0.5) * Step;
    vec3  Position = vec3(Direction.x * T, RadiusKm + Direction.y * T, Direction.z * T);
    float Squared  = max(dot(Position, Position), 0.0);
    float Radius   = sqrt(Squared);
    float Height   = Radius - uLut.uGeometry.x;
    vec3  SigmaR = AtmosphereRayleighDensityEx(Height, uLut.uRayleighScattering.rgb,
      uLut.uRayleighScattering.w);
    vec3  SigmaM = AtmosphereMieDensityEx(Height, uLut.uMie.y, uLut.uMie.w);
    vec3  SigmaO = AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    vec3  SigmaT = SigmaR + SigmaM + SigmaO;
    // Scattering only (Mie extinction carries absorption: the single-scattering albedo is sigma_s/sigma_t).
    float MieAlbedo = uLut.uMie.x / max(uLut.uMie.y, 1.0e-9);
    vec3  SigmaS = SigmaR + SigmaM * MieAlbedo;
    float MuSun  = dot(Position, SunDirection) / max(Radius, 1.0e-6);
    vec3  SunT   = AtmosphereSampleSunTransmittance(Radius, MuSun);
    // The isotropic phase is the whole reason this kernel's output is a TRANSFER: with it, `Accumulated`
    // is the mean-scattered radiance per unit sun illuminance that UE's `IntegratedIlluminance *
    // IsotropicPhase` reduces to (`SkyAtmosphere.usf:1212,1243`).
    Accumulated += ViewTransmittance * SigmaS * KATM_ISOTROPIC_PHASE * SunT * Step;
    OutMultiScatAs1 += ViewTransmittance * SigmaS * Step;
    ViewTransmittance *= exp(-SigmaT * Step);
  }

  // The GROUND BOUNCE. A ray that ends on the planet does not end the transfer: the ground re-emits
  // `albedo / PI` of the light that lands on it, and that term is what makes the multi-scattering estimate
  // include the planet instead of only the sky above it (UE `SkyAtmosphere.usf:766-777`, called with
  // `Ground = true` from the multi-scattering LUT at `:1176`).
  //
  // `uLut.uGeometry.w` is the ground albedo LUMINANCE the CPU packed there
  // (`AtmosphereGroundAlbedoLuminance`, Rec.709). The bounce is therefore achromatic by construction: the
  // LUT block carries ONE scalar for the albedo, so the term preserves the bounced energy and not the
  // bounce's colour. UE can afford per-channel albedo because its LUT is RGB; there is no second copy of
  // the albedo here to disagree with.
  if (bHitGround)
  {
    vec3  GroundPosition = vec3(Direction.x * Length, RadiusKm + Direction.y * Length, Direction.z * Length);
    float GroundRadius   = max(length(GroundPosition), 1.0e-6);
    vec3  UpVector       = GroundPosition / GroundRadius;
    float GroundCosSun   = dot(UpVector, SunDirection);
    vec3  GroundSunT     = AtmosphereSampleSunTransmittance(GroundRadius, GroundCosSun);
    Accumulated += GroundSunT * ViewTransmittance * max(GroundCosSun, 0.0) * uLut.uGeometry.w / KATM_PI;
  }
  return Accumulated;
}

void main()
{
  ivec2 Size  = imageSize(uMultiScatteringLut);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2  Uv     = (vec2(Texel) + 0.5) / vec2(Size);
  float PlanetRadius = max(uLut.uGeometry.x, 1.0);
  float TopRadius    = max(uLut.uGeometry.y, PlanetRadius + 1.0e-3);
  float Radius = clamp(PlanetRadius + Uv.x * (TopRadius - PlanetRadius), PlanetRadius + 0.0005,
    TopRadius);
  float Mu     = clamp(Uv.y * 2.0 - 1.0, -1.0, 1.0);
  // The LUT is parameterised by the sun's LOCAL zenith cosine, so the sun sits in the local (x, y) plane.
  vec3  LocalSun = vec3(sqrt(max(1.0 - Mu * Mu, 0.0)), Mu, 0.0);
  int   Steps = int(uLut.uMultiScattering.z);
  int   Directions = int(uLut.uMultiScattering.y);

  // Second order: the average incoming single-scattered radiance over the whole sphere, and the average
  // fraction of it the medium re-scatters. Both averages are over the SAME quadrature, which is what makes
  // `r` the ratio of one scattering order to the next (UE averages 2 or 8 directions, `:1210,1236`; this
  // kernel spends 64, which is strictly more accurate for the same quantity).
  vec3 InScatteredSum   = vec3(0.0);
  vec3 MultiScatAs1Sum  = vec3(0.0);
  for (int Index = 0; Index < 64; ++Index)
  {
    if (Index >= Directions)
    {
      break;
    }
    vec3 DirectionMultiScatAs1 = vec3(0.0);
    InScatteredSum += AtmosphereMarchSingleScattering(Radius, AtmosphereFibonacciDirection(Index, Directions),
      LocalSun, Steps, DirectionMultiScatAs1);
    MultiScatAs1Sum += DirectionMultiScatAs1;
  }
  float InvDirections = 1.0 / float(max(Directions, 1));
  // `InScatteredLuminance` (`SkyAtmosphere.usf:1243`) and `MultiScatAs1` (`:1240`), the series' ratio.
  vec3 InScatteredLuminance = InScatteredSum * InvDirections;
  vec3 MultiScatAs1         = MultiScatAs1Sum * InvDirections;
  // UE `SkyAtmosphere.usf:732-735`: `MultiScatAs1` can exceed 1 at a horizon-saturating ray, which makes
  // the geometric series diverge; the 5-term sum needs this upper bound to stay finite.
  MultiScatAs1 = min(max(MultiScatAs1, vec3(0.0)), vec3(0.99));

  // ── THE GEOMETRIC SERIES, unrolled to five terms: 1 + r + r^2 + r^3 + r^4 ──────────────────────────
  //
  // UE `SkyAtmosphere.usf:1252-1254` sums the scattering orders EXACTLY like this, with `r =
  // MultiScatAs1`, and its comment spells out the meaning of every term: the 2nd order is the 1st-order
  // in-scatter re-scattered once (`* r`), the 3rd order twice (`* r^2`), and so on. The series converges
  // because `r = integral(T * sigma_s ds)` is the fraction of light the medium scatters, and the sphere
  // average over the 64 directions keeps a horizon-saturating ray from dominating it.
  //
  // What this replaced (defect D3b, measured on the default scene): the kernel used to divide the mean
  // radiance by `1 - f_ms` with `f_ms = Luma(mean) / Luma(forward ray)` -- a RADIANCE ratio that is not
  // `r` at all, and which clamped at 0.9, i.e. multiplied the result by 10 whenever it saturated. Together
  // with the missing isotropic phase that published a multiple-scattering term ~100x too bright: the demo
  // sky's brightest band saturated the tone curve to pure white (3.44 % of the frame) while the imported
  // world's sky had to be crushed by auto exposure to stay on screen.
  vec3 R2  = MultiScatAs1 * MultiScatAs1;
  vec3 Psi = InScatteredLuminance * (1.0 + MultiScatAs1 + R2 + MultiScatAs1 * R2 + R2 * R2);
  if (any(isnan(Psi)) || any(isinf(Psi)))
  {
    Psi = vec3(0.0);
  }

  imageStore(uMultiScatteringLut, Texel, vec4(max(Psi, vec3(0.0)), 1.0));
}
