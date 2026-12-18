
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereLutBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereLut.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `AtmosphereShaders::BuildLutKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 5) uniform sampler2D uMultiScatteringLut;
layout(binding = 20, rgba16f) uniform image2D uSkyViewLut;

vec3 AtmosphereSampleSunTransmittance(float RadiusKm, float CosZenith, float PlanetRadiusKm,
  float TopRadiusKm)
{
  float Altitude = RadiusKm - PlanetRadiusKm;
  return texture(uTransmittanceLut,
    AtmosphereTransmittanceUvEx(Altitude, CosZenith, PlanetRadiusKm, TopRadiusKm)).rgb;
}

void main()
{
  ivec2 Size  = imageSize(uSkyViewLut);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2  Uv = (vec2(Texel) + 0.5) / vec2(Size);
  vec3  Direction = AtmosphereSkyViewDirection(Uv);
  float PlanetRadius = max(uLut.uGeometry.x, 1.0);
  float TopRadius    = max(uLut.uGeometry.y, PlanetRadius + 1.0e-3);
  float Radius   = PlanetRadius + max(uLut.uGeometry.z, 0.0); // camera altitude
  vec3  SunDirection = normalize(uLut.uSunDirection.xyz);
  float CosSun = clamp(dot(Direction, SunDirection), -1.0, 1.0);

  // High-altitude guard (`SkyAtmosphere.usf:183-202`): a camera above the top sphere is moved to the
  // ray's entry point. A ray that never enters the atmosphere carries no sky radiance.
  if (Radius > TopRadius)
  {
    float OldCos = clamp(Direction.y, -1.0, 1.0);
    float NewCos = OldCos;
    if (!AtmosphereMoveToTopAtmosphereEx(Radius, NewCos, TopRadius))
    {
      imageStore(uSkyViewLut, Texel, vec4(0.0, 0.0, 0.0, 1.0));
      return;
    }
    float OldHorizontal = sqrt(max(1.0 - OldCos * OldCos, 0.0));
    float NewHorizontal = sqrt(max(1.0 - NewCos * NewCos, 0.0));
    if (OldHorizontal > 1.0e-6)
    {
      float Scale = NewHorizontal / OldHorizontal;
      Direction = vec3(Direction.x * Scale, NewCos, Direction.z * Scale);
    }
    else
    {
      Direction = vec3(NewHorizontal, NewCos, 0.0);
    }
  }
  Radius = clamp(Radius, PlanetRadius + 0.0005, TopRadius);

  bool  bHitGround = false;
  float Length = AtmosphereRayLengthEx(Radius, Direction.y, PlanetRadius, TopRadius, bHitGround);
  if (!(Length > 0.0))
  {
    imageStore(uSkyViewLut, Texel, vec4(0.0, 0.0, 0.0, 1.0));
    return;
  }

  const int KSteps = 32;
  float Step = Length / float(KSteps);
  vec3  Accumulated = vec3(0.0);
  vec3  ViewTransmittance = vec3(1.0);
  for (int Index = 0; Index < KSteps; ++Index)
  {
    float T = (float(Index) + 0.5) * Step;
    vec3  Position = vec3(Direction.x * T, Radius + Direction.y * T, Direction.z * T);
    float Squared  = max(dot(Position, Position), 0.0);
    float SampleRadius = sqrt(Squared);
    float Height = SampleRadius - PlanetRadius;

    vec3 SigmaR = AtmosphereRayleighDensityEx(Height, uLut.uRayleighScattering.rgb,
      uLut.uRayleighScattering.w);
    // Mie EXTINCTION attenuates; Mie SCATTERING scatters. The single-scattering albedo
    // `uLut.uMie.x / uLut.uMie.y` is what `KMultiScatteringBody` and UE 5.6 use
    // (`SkyAtmosphereCommon.ush:349`), so a Mie coefficient pair with absorption really darkens the sky.
    vec3 SigmaMExt = AtmosphereMieDensityEx(Height, uLut.uMie.y, uLut.uMie.w);
    vec3 SigmaMScat = AtmosphereMieDensityEx(Height, uLut.uMie.x, uLut.uMie.w);
    vec3 SigmaO = AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    vec3 SigmaT = SigmaR + SigmaMExt + SigmaO;
    vec3 SigmaS = SigmaR + SigmaMScat;

    float MuSun = dot(Position, SunDirection) / max(SampleRadius, 1.0e-6);
    vec3  SunT  = AtmosphereSampleSunTransmittance(SampleRadius, MuSun, PlanetRadius, TopRadius);

    // Rayleigh + Mie single scattering with their own phase functions, plus the isotropic multiple
    // scattering the second LUT carries (that term is what fills the horizon in). The second LUT is
    // parameterised by the SUN's zenith cosine at the sample, not by the view direction.
    vec3 Phase = SigmaR * AtmosphereRayleighPhase(CosSun)
      + SigmaMScat * AtmosphereHenyeyGreenstein(CosSun, uLut.uMie.z);
    vec3 Multi = texture(uMultiScatteringLut,
      AtmosphereMultiScatteringUvEx(Height, MuSun, PlanetRadius, TopRadius)).rgb;

    // Energy-conserving segment integral (UE `SkyAtmosphere.usf:753-760`):
    //   Sint = (S - S * SampleT) / max(SigmaT, 1e-9)
    // At a pure line integral a Riemann sum of `S * step` already conserves energy over a homogeneous
    // slab, but the scattering source varies across the step (the sun transmittance and the density do);
    // the exact segment integral is what keeps thin air from over-brightening as the step grows.
    vec3 Source = Phase * SunT + Multi * SigmaS;
    vec3 SampleT = exp(-SigmaT * Step);
    vec3 SinT = (Source - Source * SampleT) / max(SigmaT, vec3(1.0e-9));
    Accumulated += ViewTransmittance * SinT;
    ViewTransmittance *= SampleT;
  }

  // ── THE GROUND HEMISPHERE: a ray that ends on the planet does not end at zero ────────────────────
  //
  // The LUT's V axis maps the WHOLE sphere, so its lower half IS the planet: `AtmosphereSkyViewDirection`
  // hands back a downward direction for every texel below v == 0.5, `AtmosphereRayLengthEx` stops the
  // march at the ground and reports `bHitGround`. Without the term below, that half stores nothing but
  // the AERIAL PERSPECTIVE of the last few hundred metres of air -- 1e-4 .. 1e-3 of the sun's
  // illuminance, i.e. EXACTLY ZERO once an authored exposure window (DuskMarket locks minEv100 ==
  // maxEv100 == 7.15) maps it into 8 bits. A camera that sees past the end of the level's geometry -- a
  // block floating over the void, the band between a finite ground plane and the true horizon -- then
  // renders a hard pure black hole under a bright sky, and no project-side field can express it: the
  // sky LUT had no value there at all.
  //
  // The term is UE's GROUND BOUNCE, `Engine/Shaders/Private/SkyAtmosphere.usf:766-777`:
  //
  //     if (Ground && tMax == tBottom)
  //         L += Light0Illuminance * TransmittanceToLight0 * Throughput * saturate(NdotL0)
  //              * Atmosphere.GroundAlbedo.rgb / PI;
  //
  // i.e. a Lambertian planet lit by the same sun, seen through the view transmittance. Every factor is
  // already in hand: the hit point is `Radius + Direction * Length`, its up vector is the surface normal,
  // the transmittance to the sun is ONE LUT fetch, `ViewTransmittance` is the march's own throughput to
  // the hit point, and `uLut.uGeometry.w` is the ground albedo luminance the CPU packs there
  // (`AtmosphereGroundAlbedoLuminance`, Rec.709 -- ONE scalar, so the bounce is achromatic by
  // construction, exactly like `KMultiScatteringBody`'s). It is a TRANSFER per unit sun illuminance, so
  // it must be added BEFORE the illuminance multiplies the accumulation below -- adding it after would
  // light the planet with a squared sun.
  //
  // Why the sky can never outshine the ground it stands for: `ViewTransmittance <= 1`, the sun's
  // transmittance is `<= 1` and `max(NdotL, 0) <= 1`, so the added radiance is at most
  // `albedoLuminance / PI` times the sun's illuminance -- the albedo's own ceiling -- while the air in
  // front of the hit point can only dim it. That holds at EVERY view direction, camera altitude and sun
  // elevation, because the term is a closed form of the ray with no branch on the pose.
  if (bHitGround)
  {
    vec3  HitPosition = vec3(Direction.x * Length, Radius + Direction.y * Length, Direction.z * Length);
    float HitRadius   = max(length(HitPosition), 1.0e-6);
    vec3  HitUp       = HitPosition / HitRadius;
    float HitCosSun   = dot(HitUp, SunDirection);
    vec3  HitSunT     = AtmosphereSampleSunTransmittance(HitRadius, HitCosSun, PlanetRadius, TopRadius);
    Accumulated += HitSunT * ViewTransmittance * max(HitCosSun, 0.0) * uLut.uGeometry.w / KATM_PI;
  }

  // ── THE SUN'S ILLUMINANCE: everything above is a TRANSFER, not a radiance ───────────────────────
  //
  // `Phase * SunT` has the sun's illuminance factored OUT: it carries the Rayleigh / Mie coefficients,
  // the phase function and the transmittance to the sun, but no light intensity. `Multi` (the second LUT)
  // is the same kind of quantity by construction -- it is baked against a UNIT sun, exactly like UE's
  // `OneIlluminance = float3(1,1,1)` (`Engine/Shaders/Private/SkyAtmosphere.usf:1165`, "Assume a pure
  // white light illuminance for the LUT to act as a transfer (be independent of the light, only
  // dependent on the earth)"). So the radiance this LUT must store is that transfer TIMES the sun's
  // illuminance, which is what UE does twice over:
  //   - `RenderSkyViewLutCS` hands `AtmosphereLightIlluminanceOuterSpace[0].rgb` to the integration
  //     (`SkyAtmosphere.usf:1333`), and that parameter multiplies BOTH terms inside
  //     `IntegrateSingleScatteredLuminance` (`SkyAtmosphere.usf:697`):
  //       `ExposedLight0Illuminance * (PlanetShadow0 * TransmittanceToLight0 * PhaseTimesScattering0
  //                                    + MultiScatteredLuminance0 * Medium.Scattering)`
  //     i.e. one factor applied to the single-scattered AND the multiple-scattered term together --
  //     which is exactly the shape of the multiply below, because `Accumulated` already holds both.
  //
  // What its absence cost (measured, D3 of the Round 3B report): without it the LUT carried a
  // dimensionless ~0.02-0.15 radiance WHATEVER the sun was. The demo's `3.14` intensity happened to read
  // as a plausible pale grey-blue, while a world authored in real lux (500-30,000) rendered that same
  // constant and, once auto exposure had normalised the lit geometry around it, showed 3-24/255 of pure
  // black sky. It is a UNIT defect, not a sky-colour one: the sky is a linear function of the sun.
  Accumulated *= uLut.uSunIlluminance.rgb;

  if (any(isnan(Accumulated)) || any(isinf(Accumulated)))
  {
    Accumulated = vec3(0.0);
  }

  // The sun DISC is deliberately absent: a 1-texel disc in a 192x108 atlas aliases into a firefly farm,
  // and the disc belongs to the host's sun/sprite stage anyway. The halo (the part that matters) is the
  // phase-weighted in-scatter above.
  imageStore(uSkyViewLut, Texel, vec4(max(Accumulated, vec3(0.0)), 1.0));
}
