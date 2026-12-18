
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
//
// The `...Ex` overloads take the planet / top radii from `uLut.uGeometry.xy` so an authored
// `FAtmosphereParams::PlanetRadiusKm` / `AtmosphereRadiusKm` really reaches the GPU. The legacy
// signatures forward the KATM_* defaults and stay valid for every pre-existing consumer.

// (altitude, cosZenith) -> [0,1]^2. The altitude axis is sqrt-compressed so the ground boundary layer
// (where the optical depth actually doubles) gets half the texels; the zenith axis is sqrt-compressed so
// the horizon lands at v == 0.5 with the density of samples a sunset needs.
vec2 AtmosphereTransmittanceUvEx(float AltitudeKm, float CosZenith, float PlanetRadiusKm, float TopRadiusKm)
{
  float Span = max(TopRadiusKm - PlanetRadiusKm, 1.0e-3);
  float H = clamp(AltitudeKm / Span, 0.0, 1.0);
  float C = clamp(CosZenith, -1.0, 1.0);
  return vec2(sqrt(H), 0.5 + 0.5 * sign(C) * sqrt(abs(C)));
}

vec2 AtmosphereTransmittanceUv(float AltitudeKm, float CosZenith)
{
  return AtmosphereTransmittanceUvEx(AltitudeKm, CosZenith, KATM_PLANET_RADIUS_KM, KATM_TOP_RADIUS_KM);
}

float AtmosphereTransmittanceAltitudeKmEx(float U, float PlanetRadiusKm, float TopRadiusKm)
{
  float H = clamp(U, 0.0, 1.0);
  return H * H * max(TopRadiusKm - PlanetRadiusKm, 1.0e-3);
}

float AtmosphereTransmittanceAltitudeKm(float U)
{
  return AtmosphereTransmittanceAltitudeKmEx(U, KATM_PLANET_RADIUS_KM, KATM_TOP_RADIUS_KM);
}

float AtmosphereTransmittanceCosZenith(float V)
{
  float S = clamp((V - 0.5) * 2.0, -1.0, 1.0);
  return sign(S) * S * S;
}

vec2 AtmosphereMultiScatteringUvEx(float AltitudeKm, float CosZenith, float PlanetRadiusKm, float TopRadiusKm)
{
  float Span = max(TopRadiusKm - PlanetRadiusKm, 1.0e-3);
  return vec2(clamp(AltitudeKm / Span, 0.0, 1.0), clamp(CosZenith, -1.0, 1.0) * 0.5 + 0.5);
}

vec2 AtmosphereMultiScatteringUv(float AltitudeKm, float CosZenith)
{
  return AtmosphereMultiScatteringUvEx(AltitudeKm, CosZenith, KATM_PLANET_RADIUS_KM, KATM_TOP_RADIUS_KM);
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
// `g` is clamped to `[-0.99, 0.99]` so `1 - g^2` can never vanish and the forward lobe cannot blow up
// (`SkyAtmosphereComponent.h:121-122` limits the Mie anisotropy to `[0, 0.999]`; the volumetric-fog
// component clamps to `[-0.99, 0.99]`, `SceneCore.cpp:463`).
float AtmosphereHenyeyGreenstein(float CosTheta, float G)
{
  float A = clamp(G, -0.99, 0.99);
  float G2 = A * A;
  float D  = max(1.0 + G2 - 2.0 * A * clamp(CosTheta, -1.0, 1.0), 1.0e-6);
  return (1.0 - G2) / (4.0 * KATM_PI * pow(D, 1.5));
}

// Rayleigh phase: also normalised (integral = 1).
float AtmosphereRayleighPhase(float CosTheta)
{
  float C = clamp(CosTheta, -1.0, 1.0);
  return 3.0 / (16.0 * KATM_PI) * (1.0 + C * C);
}

// ── Atmospheric media densities (1/km) ──────────────────────────────────────────────────────────

vec3 AtmosphereRayleighDensityEx(float AltitudeKm, vec3 RayleighScattering, float ScaleHeightKm)
{
  return RayleighScattering * exp(-max(AltitudeKm, 0.0) / max(ScaleHeightKm, 0.05));
}

vec3 AtmosphereRayleighDensity(float AltitudeKm, vec3 RayleighScattering)
{
  return AtmosphereRayleighDensityEx(AltitudeKm, RayleighScattering, KATM_RAYLEIGH_SCALE_HEIGHT_KM);
}

vec3 AtmosphereMieDensityEx(float AltitudeKm, float MieCoeff, float ScaleHeightKm)
{
  return vec3(MieCoeff * exp(-max(AltitudeKm, 0.0) / max(ScaleHeightKm, 0.05)));
}

vec3 AtmosphereMieDensity(float AltitudeKm, float MieExtinction)
{
  return AtmosphereMieDensityEx(AltitudeKm, MieExtinction, KATM_MIE_SCALE_HEIGHT_KM);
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
float AtmosphereRayLengthEx(float RadiusKm, float CosZenith, float PlanetRadiusKm, float TopRadiusKm,
  out bool bHitGround)
{
  float PlanetRadius = max(PlanetRadiusKm, 1.0);
  float TopRadius = max(TopRadiusKm, PlanetRadius + 1.0e-3);
  float B = RadiusKm * CosZenith;
  float C = RadiusKm * RadiusKm - TopRadius * TopRadius;
  float Disc = B * B - C;
  bHitGround = false;
  if (Disc < 0.0)
  {
    return 0.0;
  }
  float ToTop = -B + sqrt(Disc);
  float GroundC = RadiusKm * RadiusKm - PlanetRadius * PlanetRadius;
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

float AtmosphereRayLength(float RadiusKm, float CosZenith, out bool bHitGround)
{
  return AtmosphereRayLengthEx(RadiusKm, CosZenith, KATM_PLANET_RADIUS_KM, KATM_TOP_RADIUS_KM, bHitGround);
}

// UE `SkyAtmosphere.usf:183-202` `MoveToTopAtmosphere`: a ray origin ABOVE the top sphere is moved to the
// ray's entry point on the top sphere, then 1 m inside it (`PLANET_RADIUS_OFFSET = 0.001` km,
// `SkyAtmosphere.usf:177`). Returns `false` when the ray never enters the atmosphere. This is the
// high-altitude guard every LUT kernel needs: a camera above the atmosphere must not produce NaN/Inf.
bool AtmosphereMoveToTopAtmosphere(inout float RadiusKm, float CosZenith, float TopRadiusKm)
{
  if (!(RadiusKm > TopRadiusKm))
  {
    return true;
  }
  float B = RadiusKm * CosZenith;
  float C = RadiusKm * RadiusKm - TopRadiusKm * TopRadiusKm;
  float Disc = B * B - C;
  if (Disc < 0.0)
  {
    return false;
  }
  float ToTop = -B - sqrt(Disc);
  if (!(ToTop > 0.0))
  {
    return false;
  }
  RadiusKm = max(TopRadiusKm - 0.001, 0.0);
  return true;
}

// The same move with the ray's zenith cosine REBUILT at the new origin: the ray direction is unchanged
// but the local "up" is not, so the `(radius, cosZenith)` parameterisation is only consistent if both
// move together: `cosZenith' = (R * cos + t) / R'`.
bool AtmosphereMoveToTopAtmosphereEx(inout float RadiusKm, inout float CosZenith, float TopRadiusKm)
{
  if (!(RadiusKm > TopRadiusKm))
  {
    return true;
  }
  float OldRadius = RadiusKm;
  float OldCos = clamp(CosZenith, -1.0, 1.0);
  if (!AtmosphereMoveToTopAtmosphere(RadiusKm, OldCos, TopRadiusKm))
  {
    return false;
  }
  float B = OldRadius * OldCos;
  float Disc = B * B - (OldRadius * OldRadius - TopRadiusKm * TopRadiusKm);
  float ToTop = -B - sqrt(max(Disc, 0.0));
  float NewCos = (OldRadius * OldCos + ToTop) / max(RadiusKm, 1.0e-3);
  CosZenith = clamp(NewCos, -1.0, 1.0);
  return true;
}

// ── Camera Aerial Perspective volume (UE 5.6 Hillaire 2020) ─────────────────────────────────────
//
// `SkyAtmosphereCommon.ush:42-121`: the volume is addressed by `(screenUv, W)` where W is the SQUARE
// ROOT of the normalised depth. The mapping is defined on the RAY DISTANCE (metres in, km inside), so
// it is independent of the projection matrix and of the depth convention.
//
//   tDepth      = max(0, distance - start)
//   LinearW     = tDepth / (DepthSliceLengthKm * DepthResolution)
//   NonLinW     = sqrt(LinearW)
//   Weight      = (NonLinSlice < sqrt(1/2)) ? saturate(NonLinSlice^2 * 2) : 1
//                 times saturate(tDepth * 1e5)   // 1 cm fade-out near the camera
//
// `NonLinSlice = NonLinW * DepthResolution` is the sample's SLICE coordinate. The near fade exists
// because the first slice is `StartDepth` away and its first texel would otherwise pop in.

const float KATM_AERIAL_PERSPECTIVE_SQRT_HALF = 0.7071067811865475;
const float KATM_AERIAL_PERSPECTIVE_NEAR_FADE_OUT_RANGE_INV_DEPTH_KM = 1.0e5; // 1 / 0.00001 km = 1 cm

float AtmosphereAerialPerspectiveW(float DistanceMeters, float StartDepthKm, float SliceLengthKm,
  float DepthResolution)
{
  float Resolution = max(DepthResolution, 1.0);
  float TotalDepthKm = max(SliceLengthKm, 0.001) * Resolution;
  float TDepthKm = max(DistanceMeters * 0.001 - max(StartDepthKm, 0.0), 0.0);
  return sqrt(clamp(TDepthKm / max(TotalDepthKm, 1.0e-4), 0.0, 1.0));
}

float AtmosphereAerialPerspectiveWeight(float DistanceMeters, float StartDepthKm, float SliceLengthKm,
  float DepthResolution)
{
  float Resolution = max(DepthResolution, 1.0);
  float TotalDepthKm = max(SliceLengthKm, 0.001) * Resolution;
  float TDepthKm = max(DistanceMeters * 0.001 - max(StartDepthKm, 0.0), 0.0);
  float LinearW = clamp(TDepthKm / max(TotalDepthKm, 1.0e-4), 0.0, 1.0);
  float NonLinW = sqrt(LinearW);
  float NonLinSlice = NonLinW * Resolution;
  float Weight = (NonLinSlice < KATM_AERIAL_PERSPECTIVE_SQRT_HALF)
    ? clamp(NonLinSlice * NonLinSlice * 2.0, 0.0, 1.0) : 1.0;
  return Weight * clamp(TDepthKm * KATM_AERIAL_PERSPECTIVE_NEAR_FADE_OUT_RANGE_INV_DEPTH_KM, 0.0, 1.0);
}

// `AP.rgb` is the in-scattered luminance; `AP.a` is the transmittance. The near weight fades the sample
// in: `rgb *= Weight`, `a = 1 - Weight * (1 - a)` (UE `SkyAtmosphereCommon.ush:108-111`).
vec4 AtmosphereSampleAerialPerspective(sampler3D ApLut, vec2 ScreenUv, float DistanceMeters,
  float StartDepthKm, float SliceLengthKm, float DepthResolution)
{
  float W = AtmosphereAerialPerspectiveW(DistanceMeters, StartDepthKm, SliceLengthKm, DepthResolution);
  float Weight = AtmosphereAerialPerspectiveWeight(DistanceMeters, StartDepthKm, SliceLengthKm,
    DepthResolution);
  vec4 AP = texture(ApLut, vec3(clamp(ScreenUv, vec2(0.0), vec2(1.0)), clamp(W, 0.0, 1.0)));
  AP.rgb = max(AP.rgb, vec3(0.0)) * Weight;
  AP.a = 1.0 - Weight * (1.0 - clamp(AP.a, 0.0, 1.0));
  return AP;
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
