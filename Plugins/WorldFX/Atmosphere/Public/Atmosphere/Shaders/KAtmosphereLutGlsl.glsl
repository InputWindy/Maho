
// ── Maho Atmosphere: physical constants + LUT mappings + analytic fog (no bindings) ───────────────
const float KATM_PLANET_RADIUS_KM          = 6360.0;
const float KATM_TOP_RADIUS_KM             = 6460.0;
const float KATM_RAYLEIGH_SCALE_HEIGHT_KM  = 8.0;
const float KATM_MIE_SCALE_HEIGHT_KM       = 1.2;
const float KATM_OZONE_CENTER_KM           = 25.0;
const float KATM_OZONE_HALF_WIDTH_KM       = 15.0;
const float KATM_PI                        = 3.141592653589793;

// The isotropic phase function `1/(4*pi)`: the phase of a scattering order that has forgotten where the
// light came from. It is what turns the `MultiScatteringLUT` bake into a TRANSFER (mean-scattered radiance
// per unit sun illuminance) instead of an integral 4*pi times too large, and UE 5.6 states it twice for the
// same reason (`Engine/Shaders/Private/SkyAtmosphere.usf:531` `uniformPhase`, used by the LUT bake because
// it runs with `MieRayPhase = false` at `:626-628`; and `:1182` `IsotropicPhase`, applied as
// `InScatteredLuminance = IntegratedIlluminance * IsotropicPhase` at `:1243`).
const float KATM_ISOTROPIC_PHASE           = 1.0 / (4.0 * KATM_PI);

// ── The three LUT coordinate mappings (the CPU mirror lives in AtmosphereMath.h) ──────────────────

// (altitude, cosZenith) -> [0,1]^2. The altitude axis is sqrt-compressed so the ground boundary layer
// (where the optical depth actually doubles) gets half the texels; the zenith axis is sqrt-compressed so
// the horizon lands at v == 0.5 with the density of samples a sunset needs.
vec2 AtmosphereTransmittanceUv(float AltitudeKm, float CosZenith)
{
  float Span = max(KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM, 1.0e-3);
  float H = clamp(AltitudeKm / Span, 0.0, 1.0);
  float C = clamp(CosZenith, -1.0, 1.0);
  return vec2(sqrt(H), 0.5 + 0.5 * sign(C) * sqrt(abs(C)));
}

float AtmosphereTransmittanceAltitudeKm(float U)
{
  float H = clamp(U, 0.0, 1.0);
  return H * H * (KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM);
}

float AtmosphereTransmittanceCosZenith(float V)
{
  float S = clamp((V - 0.5) * 2.0, -1.0, 1.0);
  return sign(S) * S * S;
}

vec2 AtmosphereMultiScatteringUv(float AltitudeKm, float CosZenith)
{
  float Span = max(KATM_TOP_RADIUS_KM - KATM_PLANET_RADIUS_KM, 1.0e-3);
  return vec2(clamp(AltitudeKm / Span, 0.0, 1.0), clamp(CosZenith, -1.0, 1.0) * 0.5 + 0.5);
}

// A view direction -> the sky-view LUT uv. The LUT lives in the camera's local frame with +Y as the
// planet zenith, so the mapping is a horizon-densified (azimuth, elevation) atlas.
vec2 AtmosphereSkyViewUv(vec3 Direction)
{
  vec3 D = normalize(Direction);
  float C = clamp(D.y, -1.0, 1.0);
  float V = 0.5 + 0.5 * sign(C) * sqrt(abs(C));
  return vec2(atan(D.z, D.x) / (2.0 * KATM_PI) + 0.5, V);
}

vec3 AtmosphereSkyViewDirection(vec2 Uv)
{
  float C = sign(Uv.y - 0.5) * pow(abs(Uv.y - 0.5) * 2.0, 2.0);
  float Horizon = sqrt(max(1.0 - C * C, 0.0));
  float Azimuth = (Uv.x - 0.5) * 2.0 * KATM_PI;
  return vec3(Horizon * cos(Azimuth), C, Horizon * sin(Azimuth));
}

// ── Phase functions ─────────────────────────────────────────────────────────────────────────────

// Normalised Henyey-Greenstein: integral over the sphere is exactly 1 for every g in (-1, 1).
float AtmosphereHenyeyGreenstein(float CosTheta, float G)
{
  float G2 = G * G;
  float D  = max(1.0 + G2 - 2.0 * G * clamp(CosTheta, -1.0, 1.0), 1.0e-6);
  return (1.0 - G2) / (4.0 * KATM_PI * pow(D, 1.5));
}

// Rayleigh phase: also normalised (integral = 1).
float AtmosphereRayleighPhase(float CosTheta)
{
  float C = clamp(CosTheta, -1.0, 1.0);
  return 3.0 / (16.0 * KATM_PI) * (1.0 + C * C);
}

// ── Atmospheric media densities (1/km) ──────────────────────────────────────────────────────────

vec3 AtmosphereRayleighDensity(float AltitudeKm, vec3 RayleighScattering)
{
  return RayleighScattering * exp(-max(AltitudeKm, 0.0) / KATM_RAYLEIGH_SCALE_HEIGHT_KM);
}

vec3 AtmosphereMieDensity(float AltitudeKm, float MieExtinction)
{
  return vec3(MieExtinction * exp(-max(AltitudeKm, 0.0) / KATM_MIE_SCALE_HEIGHT_KM));
}

// The ozone layer is a TENT, not an exponential: it is a finite band (10..40 km) and that band is what
// makes the twilight zenith teal instead of a washed-out orange.
vec3 AtmosphereOzoneDensity(float AltitudeKm, vec3 OzoneAbsorption)
{
  float Tent = 1.0 - abs(AltitudeKm - KATM_OZONE_CENTER_KM) / KATM_OZONE_HALF_WIDTH_KM;
  return OzoneAbsorption * max(Tent, 0.0);
}

// ── Ray / atmosphere intersection ──────────────────────────────────────────────────────────────

// Distance (km) from a point at `RadiusKm` on the +Y axis along a direction with this cos-zenith, up to
// the ground hit (when the ray points down and the planet blocks it) or the top of the atmosphere.
float AtmosphereRayLength(float RadiusKm, float CosZenith, out bool bHitGround)
{
  float B = RadiusKm * CosZenith;
  float C = RadiusKm * RadiusKm - KATM_TOP_RADIUS_KM * KATM_TOP_RADIUS_KM;
  float Disc = B * B - C;
  bHitGround = false;
  if (Disc < 0.0)
  {
    return 0.0;
  }
  float ToTop = -B + sqrt(Disc);
  float GroundC = RadiusKm * RadiusKm - KATM_PLANET_RADIUS_KM * KATM_PLANET_RADIUS_KM;
  float DiscG = B * B - GroundC;
  if (B < 0.0 && DiscG >= 0.0)
  {
    float ToGround = -B - sqrt(DiscG);
    if (ToGround > 0.0 && ToGround < ToTop)
    {
      bHitGround = true;
      return ToGround;
    }
  }
  return max(ToTop, 0.0);
}

// ── Analytic exponential height fog (world units: METERS) ──────────────────────────────────────

// The CLOSED-FORM optical depth of `rho0 * exp(-k*(y - yref))` along the segment [Eye, WorldPos]:
//   rho0 * d * (1 - exp(-k*dy)) / (k*dy)
// `|x| < 1e-4` uses the limit (Taylor: 1 - x/2 + x^2/6), which is what keeps a HORIZONTAL ray (dy == 0)
// from turning into 0/0 and producing NaN. `|x| < 1e-2` uses the four-term series instead, because
// `1 - exp(-x)` CANCELLATES there (both operands are ~1 while the difference is ~1e-4, so a float keeps
// barely two digits and the density would seam by ~3e-4). The CPU mirror implements the same three bands.
float AtmosphereHeightFogOpticalDepth(vec3 Eye, vec3 WorldPos, float BaseDensity, float HeightFalloff,
  float ReferenceHeight)
{
  vec3 Delta = WorldPos - Eye;
  float Distance = length(Delta);
  if (!(Distance > 0.0))
  {
    return 0.0;
  }
  float K = max(HeightFalloff, 0.0);
  float Rho0 = max(BaseDensity, 0.0) * exp(-K * (Eye.y - ReferenceHeight));
  float X = K * Delta.y;
  float AbsX = abs(X);
  float Factor;
  if (AbsX < 1.0e-4)
  {
    Factor = 1.0 - 0.5 * X + X * X / 6.0;
  }
  else if (AbsX < 1.0e-2)
  {
    Factor = 1.0 - 0.5 * X + X * X / 6.0 - X * X * X / 24.0 + X * X * X * X / 120.0;
  }
  else
  {
    Factor = (1.0 - exp(-X)) / X;
  }
  return Rho0 * Distance * Factor;
}

// `FogParams` = { base density, height falloff, reference height, max opacity }.
float AtmosphereHeightFogTransmittance(vec3 Eye, vec3 WorldPos, vec4 FogParams, float StartDistance)
{
  vec3 Delta = WorldPos - Eye;
  float Distance = length(Delta);
  if (!(Distance > 1.0e-4))
  {
    return 1.0;
  }
  float Start = clamp(StartDistance, 0.0, Distance);
  vec3 Begin = Eye + (Delta / Distance) * Start;
  float Tau = AtmosphereHeightFogOpticalDepth(Begin, WorldPos, FogParams.x, FogParams.y, FogParams.z);
  return clamp(exp(-Tau), 1.0 - clamp(FogParams.w, 0.0, 1.0), 1.0);
}

// ── Froxel slice mapping + Reverse-Z depth linearisation ───────────────────────────────────────

// Slice boundary `Slice` (0 .. SliceCount) -> distance in meters, exponential (near-dense).
float AtmosphereFroxelSliceDistance(float NearZ, float FarZ, float SliceCount, float Slice)
{
  float Ratio = max(FarZ, 1.0e-3) / max(NearZ, 1.0e-3);
  return NearZ * pow(Ratio, clamp(Slice, 0.0, SliceCount) / max(SliceCount, 1.0));
}

// A view distance -> the CONTINUOUS slice coordinate (0 .. SliceCount).
float AtmosphereFroxelSliceCoordinate(float NearZ, float FarZ, float SliceCount, float Distance)
{
  float Ratio = max(FarZ, 1.0e-3) / max(NearZ, 1.0e-3);
  float NearSafe = max(NearZ, 1.0e-3);
  return log(max(Distance, NearSafe) / NearSafe) / log(Ratio) * max(SliceCount, 1.0);
}

// A view distance -> the normalized `w` the integrated volume is sampled at (texel-centre aligned).
float AtmosphereFroxelDepthCoordinate(float NearZ, float FarZ, float SliceCount, float Distance)
{
  float Slices = max(SliceCount, 1.0);
  float Slice = AtmosphereFroxelSliceCoordinate(NearZ, FarZ, Slices, Distance);
  return clamp((Slice + 0.5) / Slices, 0.5 / Slices, 1.0 - 0.5 / Slices);
}

// Reverse-Z (near -> 1.0, far -> 0.0) depth buffer value -> linear view distance.
//   v = (near * far) / (d * (far - near) + near)
float AtmosphereLinearizeDepth(float Depth, float NearZ, float FarZ)
{
  return (NearZ * FarZ) / max(Depth * (FarZ - NearZ) + NearZ, 1.0e-9);
}

// The i-th direction of an N-direction Fibonacci sphere (the MultiScatteringLUT quadrature).
vec3 AtmosphereFibonacciDirection(int Index, int Count)
{
  float I = float(Index) + 0.5;
  float N = float(max(Count, 1));
  float Z = 1.0 - 2.0 * I / N;
  float R = sqrt(max(1.0 - Z * Z, 0.0));
  float Phi = 2.399963229728653 * I; // the golden angle
  return vec3(cos(Phi) * R, Z, sin(Phi) * R);
}

// ── Wave 2B.2: the Halton(2) Z jitter of the Froxel depth sample ────────────────────────────────

// The radical inverse of `FrameIndex + 1` in base 2, shifted to `-0.5 .. +0.5`. A Halton sequence (not
// white noise) because consecutive frames must be maximally STRATIFIED: an exponential slice spans
// several metres in the far field, and sampling it at the same 50% position every frame leaves a visible
// band. Over 64 frames the sequence visits 64 DISTINCT sub-slice positions (`1/128` plus every even
// 128th), so the worst gap is 1/64 of a slice and the mean is zero to within 0.008.
// The `+1` makes frame 0 land on the radical inverse of 1, i.e. EXACTLY the slice MIDPOINT: the first
// frame of a sequence is therefore the un-jittered reference an accumulation starts from.
// `AtmosphereHaltonZJitterCpu` in this header is the exact C++ mirror.
float AtmosphereHaltonZJitter(int FrameIndex)
{
  uint Index = uint(FrameIndex) + 1u;
  float Result = 0.0;
  float Fraction = 0.5;
  for (int Bit = 0; Bit < 24; ++Bit)
  {
    if ((Index & 1u) != 0u)
    {
      Result += Fraction;
    }
    Index >>= 1u;
    Fraction *= 0.5;
  }
  return Result - 0.5;
}
