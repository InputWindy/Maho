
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
  float Altitude = AtmosphereTransmittanceAltitudeKm(Uv.x);
  float CosZenith = AtmosphereTransmittanceCosZenith(Uv.y);
  float Radius   = uLut.uGeometry.x + Altitude;

  bool  bHitGround = false;
  float Length     = AtmosphereRayLength(Radius, CosZenith, bHitGround);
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
    float Height  = sqrt(Squared) - uLut.uGeometry.x;
    vec3  Sigma = AtmosphereRayleighDensity(Height, uLut.uRayleighScattering.rgb)
      + AtmosphereMieDensity(Height, uLut.uMie.y)
      + AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    Optical += Sigma * Step;
  }

  imageStore(uTransmittanceLut, Texel, vec4(exp(-Optical), 1.0));
}
