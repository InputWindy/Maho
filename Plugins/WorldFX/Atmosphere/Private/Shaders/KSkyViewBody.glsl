
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereLutBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereLut.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `AtmosphereShaders::BuildLutKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 5) uniform sampler2D uMultiScatteringLut;
layout(binding = 20, rgba16f) uniform image2D uSkyViewLut;

vec3 AtmosphereSampleSunTransmittance(float RadiusKm, float CosZenith)
{
  float Altitude = RadiusKm - uLut.uGeometry.x;
  return texture(uTransmittanceLut, AtmosphereTransmittanceUv(Altitude, CosZenith)).rgb;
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
  float Radius    = uLut.uGeometry.x + uLut.uGeometry.z; // camera altitude
  vec3  SunDirection = normalize(uLut.uSunDirection.xyz);
  float CosSun = clamp(dot(Direction, SunDirection), -1.0, 1.0);

  bool  bHitGround = false;
  float Length = AtmosphereRayLength(Radius, Direction.y, bHitGround);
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
    float Height = SampleRadius - uLut.uGeometry.x;

    vec3 SigmaR = AtmosphereRayleighDensity(Height, uLut.uRayleighScattering.rgb);
    vec3 SigmaM = AtmosphereMieDensity(Height, uLut.uMie.y);
    vec3 SigmaO = AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    vec3 SigmaT = SigmaR + SigmaM + SigmaO;
    vec3 SigmaS = SigmaR + SigmaM;

    float MuSun = dot(Position, SunDirection) / max(SampleRadius, 1.0e-6);
    vec3  SunT  = AtmosphereSampleSunTransmittance(SampleRadius, MuSun);

    // Rayleigh + Mie single scattering with their own phase functions, plus the isotropic multiple
    // scattering the second LUT carries (that term is what fills the horizon in). The second LUT is
    // parameterised by the SUN's zenith cosine at the sample, not by the view direction.
    vec3 Phase = SigmaR * AtmosphereRayleighPhase(CosSun)
      + SigmaM * AtmosphereHenyeyGreenstein(CosSun, uLut.uMie.z);
    vec3 Multi = texture(uMultiScatteringLut, AtmosphereMultiScatteringUv(Height, MuSun)).rgb;

    Accumulated += ViewTransmittance * (Phase * SunT + Multi * SigmaS) * Step;
    ViewTransmittance *= exp(-SigmaT * Step);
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

  // The sun DISC is deliberately absent: a 1-texel disc in a 192x108 atlas aliases into a firefly farm,
  // and the disc belongs to the host's sun/sprite stage anyway. The halo (the part that matters) is the
  // phase-weighted in-scatter above.
  imageStore(uSkyViewLut, Texel, vec4(max(Accumulated, vec3(0.0)), 1.0));
}
