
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
  return texture(uTransmittanceLut, AtmosphereTransmittanceUv(Altitude, CosZenith)).rgb;
}

// The first-order in-scatter along one ray, WITHOUT a phase term (the phase belongs to the viewer, and
// this integral is used as the incoming radiance for the second-order pass). `SunDirection` is the sun
// vector in the LOCAL frame of the LUT texel, which is what makes the LUT depend on the sun elevation.
vec3 AtmosphereMarchSingleScattering(float RadiusKm, vec3 Direction, vec3 SunDirection, int Steps)
{
  bool  bHitGround = false;
  float Length = AtmosphereRayLength(RadiusKm, Direction.y, bHitGround);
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
    vec3  SigmaR = AtmosphereRayleighDensity(Height, uLut.uRayleighScattering.rgb);
    vec3  SigmaM = AtmosphereMieDensity(Height, uLut.uMie.y);
    vec3  SigmaO = AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    vec3  SigmaT = SigmaR + SigmaM + SigmaO;
    // Scattering only (Mie extinction carries absorption: the single-scattering albedo is sigma_s/sigma_t).
    float MieAlbedo = uLut.uMie.x / max(uLut.uMie.y, 1.0e-9);
    vec3  SigmaS = SigmaR + SigmaM * MieAlbedo;
    float MuSun  = dot(Position, SunDirection) / max(Radius, 1.0e-6);
    vec3  SunT   = AtmosphereSampleSunTransmittance(Radius, MuSun);
    Accumulated += ViewTransmittance * SigmaS * SunT * Step;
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
  float Radius = uLut.uGeometry.x + Uv.x * (uLut.uGeometry.y - uLut.uGeometry.x);
  float Mu     = Uv.y * 2.0 - 1.0;
  // The LUT is parameterised by the sun's LOCAL zenith cosine, so the sun sits in the local (x, y) plane.
  vec3  LocalSun = vec3(sqrt(max(1.0 - Mu * Mu, 0.0)), Mu, 0.0);
  int   Steps = int(uLut.uMultiScattering.z);
  int   Directions = int(uLut.uMultiScattering.y);

  // Second order: the average incoming single-scattered radiance over the whole sphere.
  vec3 SecondOrder = vec3(0.0);
  for (int Index = 0; Index < 64; ++Index)
  {
    if (Index >= Directions)
    {
      break;
    }
    SecondOrder += AtmosphereMarchSingleScattering(Radius, AtmosphereFibonacciDirection(Index, Directions),
      LocalSun, Steps);
  }
  SecondOrder /= float(max(Directions, 1));

  // f_ms: how much of the first-order term the second-order integral represents. Clamped so the
  // geometric series can never divide by zero (a physically meaningless but numerically possible 1.0).
  vec3  FirstOrder = AtmosphereMarchSingleScattering(Radius, LocalSun, LocalSun, Steps);
  float Luma1 = dot(FirstOrder, vec3(0.2126, 0.7152, 0.0722));
  float Luma2 = dot(SecondOrder, vec3(0.2126, 0.7152, 0.0722));
  float Fms   = clamp(Luma2 / max(Luma1, 1.0e-9), 0.0, 0.9);
  vec3  Psi   = SecondOrder / max(1.0 - Fms, 1.0e-3);

  imageStore(uMultiScatteringLut, Texel, vec4(Psi, 1.0));
}
