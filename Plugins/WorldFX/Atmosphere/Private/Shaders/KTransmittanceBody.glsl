
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereLutBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereLut.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `AtmosphereShaders::BuildLutKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 20, rgba16f) uniform image2D uTransmittanceLut;

void main()
{
  ivec2 Size  = imageSize(uTransmittanceLut);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2  Uv       = (vec2(Texel) + 0.5) / vec2(Size);
  float PlanetRadius = max(uLut.uGeometry.x, 1.0);
  float TopRadius    = max(uLut.uGeometry.y, PlanetRadius + 1.0e-3);
  float Altitude = AtmosphereTransmittanceAltitudeKmEx(Uv.x, PlanetRadius, TopRadius);
  float CosZenith = AtmosphereTransmittanceCosZenith(Uv.y);
  float Radius   = max(PlanetRadius + max(Altitude, 0.0), PlanetRadius + 0.0005);

  // High-altitude guard: the LUT's altitude axis reaches the top sphere, and a caller may place the
  // camera / a horizon ray above it. Move the origin to the atmosphere's top along the view ray; a ray
  // that never enters the atmosphere transmits everything.
  if (!AtmosphereMoveToTopAtmosphereEx(Radius, CosZenith, TopRadius))
  {
    imageStore(uTransmittanceLut, Texel, vec4(1.0));
    return;
  }

  bool  bHitGround = false;
  float Length     = AtmosphereRayLengthEx(Radius, CosZenith, PlanetRadius, TopRadius, bHitGround);
  if (!(Length > 0.0))
  {
    imageStore(uTransmittanceLut, Texel, vec4(1.0));
    return;
  }

  const int KSteps = 32;
  float Step = Length / float(KSteps);
  vec3  Optical = vec3(0.0);
  for (int Index = 0; Index < KSteps; ++Index)
  {
    float T = (float(Index) + 0.5) * Step;
    float Squared = max(T * T + 2.0 * T * Radius * CosZenith + Radius * Radius, 0.0);
    float Height  = sqrt(Squared) - PlanetRadius;
    vec3  Sigma = AtmosphereRayleighDensityEx(Height, uLut.uRayleighScattering.rgb,
        uLut.uRayleighScattering.w)
      + AtmosphereMieDensityEx(Height, uLut.uMie.y, uLut.uMie.w)
      + AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    Optical += max(Sigma, vec3(0.0)) * Step;
  }

  vec3 Transmittance = exp(-max(Optical, vec3(0.0)));
  if (any(isnan(Transmittance)) || any(isinf(Transmittance)))
  {
    Transmittance = vec3(1.0);
  }
  imageStore(uTransmittanceLut, Texel, vec4(clamp(Transmittance, vec3(0.0), vec3(1.0)), 1.0));
}
