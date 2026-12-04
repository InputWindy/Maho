/// @file
/// @brief The cloud GLSL stages: the `Cloud.BakeVolume` / `Cloud.BakeWeather` noise kernels, the
///        `Cloud.CloudShadow` ground transmittance dispatch, the `Cloud.Raymarch` accumulation stage and the
///        `Cloud.Composite` resolve.
///
/// Every stage is assembled from the PUBLIC snippet `KVolumetricCloudGlsl`, so the CPU reference in
/// `Public/VolumetricCloud/IVolumetricCloud.h` and the GPU implementation are the same expression tree by
/// construction. The noise kernels are the one exception, and for a good reason: they have no public
/// consumer. Their CPU mirror lives in `Private/VolumetricCloudMath.h` (`CloudPerlin3D`, `CloudWorley3D`,
/// `CloudBaseShapeAtUvCpu`, ...), written operation for operation against the GLSL below so that a texel
/// fetched back off the GPU must equal the CPU value to within one UNORM8 step.
///
/// Three structural decisions are worth spelling out:
///
///   1. **The bake is THREE dispatches into THREE native textures, not one shader with a mode switch over
///      a shared descriptor set.** A `uvec4` push selects base-shape vs detail inside the SAME pipeline
///      because both write one `image3D` with the same layout; the weather map is a separate `image2D`
///      pipeline because a descriptor set cannot leave a declared binding unwritten.
///
///   2. **The raymarch writes a HISTORY texture, not the final colour.** The history is
///      `R16G16B16A16_SFloat` (linear radiance + coverage), which is what makes the 4x4 Bayer amortization
///      possible at all: the previous frame is sampleable at full precision, and only the composite resolves
///      to the caller's (possibly 8-bit) target.
///
///   3. **The month of work is in `CloudDensityAt`.** Coverage remap -> height envelope -> detail erosion,
///      in the Schneider order, with the erosion biased towards the top of the layer so a cumulus has a flat
///      foot and a wispy crown.
#pragma once

#include <VolumetricCloud/IVolumetricCloud.h>

#include <string>
#include <string_view>

namespace Maho::VolumetricCloudShaders
{

/// @brief The shared periodic-noise preamble: hash, lattice wrap, gradient, Perlin, Worley, value noise.
///
/// Bit-for-bit the same arithmetic as `CloudDetail::CloudHashUintCpu` and friends: the 32-bit avalanche, the
/// `((c % p) + p) % p` wrap, the 12 exact edge gradients (never normalised -- `inversesqrt` is not bit-equal
/// to `1 / sqrt` on every driver) and the 24-bit float extraction.
inline constexpr const char* KCloudNoiseGlsl = R"GLSL(
// ── the periodic lattice ─────────────────────────────────────────────────────────────────────────
uint CloudHashUint(uint X)
{
  X ^= X >> 16;
  X *= 0x7feb352du;
  X ^= X >> 15;
  X *= 0x846ca68bu;
  X ^= X >> 16;
  return X;
}

float CloudHashFloat(uint Hash)
{
  return float(Hash & 0x00ffffffu) / 16777215.0;
}

int CloudWrapCell(int Cell, int Period)
{
  int SafePeriod = max(Period, 1);
  return ((Cell % SafePeriod) + SafePeriod) % SafePeriod;
}

uint CloudCellHash(ivec3 Cell, uint Seed)
{
  return CloudHashUint(uint(Cell.x) * 0x9e3779b1u ^ uint(Cell.y) * 0x85ebca77u
    ^ uint(Cell.z) * 0xc2b2ae3du ^ Seed);
}

vec3 CloudCellJitter(ivec3 Cell, uint Seed)
{
  uint H = CloudCellHash(Cell, Seed);
  return vec3(CloudHashFloat(H), CloudHashFloat(CloudHashUint(H ^ 0x68bc21ebu)),
              CloudHashFloat(CloudHashUint(H ^ 0x02e5be93u)));
}

vec3 CloudGradient(uint Hash)
{
  const vec3 KGradients[12] = vec3[12](
    vec3( 1.0,  1.0,  0.0), vec3(-1.0,  1.0,  0.0), vec3( 1.0, -1.0,  0.0), vec3(-1.0, -1.0,  0.0),
    vec3( 1.0,  0.0,  1.0), vec3(-1.0,  0.0,  1.0), vec3( 1.0,  0.0, -1.0), vec3(-1.0,  0.0, -1.0),
    vec3( 0.0,  1.0,  1.0), vec3( 0.0, -1.0,  1.0), vec3( 0.0,  1.0, -1.0), vec3( 0.0, -1.0, -1.0));
  return KGradients[Hash % 12u];
}

// The quintic fade: C2-continuous, so the lattice leaves no crease in the baked volume.
float CloudFade(float T)
{
  return T * T * T * (T * (T * 6.0 - 15.0) + 10.0);
}

float CloudPerlin(vec3 P, int Period, uint Seed)
{
  vec3  FloorP = floor(P);
  ivec3 Base   = ivec3(FloorP);
  vec3  Frac   = P - FloorP;
  vec3  U      = vec3(CloudFade(Frac.x), CloudFade(Frac.y), CloudFade(Frac.z));

  float Sum = 0.0;
  for (int Corner = 0; Corner < 8; ++Corner)
  {
    ivec3 Offset = ivec3(Corner & 1, (Corner >> 1) & 1, (Corner >> 2) & 1);
    uint  Hash   = CloudCellHash(ivec3(CloudWrapCell(Base.x + Offset.x, Period),
                                      CloudWrapCell(Base.y + Offset.y, Period),
                                      CloudWrapCell(Base.z + Offset.z, Period)), Seed);
    vec3  Delta  = Frac - vec3(Offset);
    vec3  Weight = mix(1.0 - U, U, vec3(Offset));
    Sum += dot(CloudGradient(Hash), Delta) * (Weight.x * Weight.y * Weight.z);
  }
  return Sum;
}

float CloudWorley(vec3 P, int Period, uint Seed)
{
  vec3  FloorP = floor(P);
  ivec3 Base   = ivec3(FloorP);
  vec3  Frac   = P - FloorP;

  float Best = 1.0e9;
  for (int Oz = -1; Oz <= 1; ++Oz)
  {
    for (int Oy = -1; Oy <= 1; ++Oy)
    {
      for (int Ox = -1; Ox <= 1; ++Ox)
      {
        ivec3 Cell   = ivec3(CloudWrapCell(Base.x + Ox, Period), CloudWrapCell(Base.y + Oy, Period),
                             CloudWrapCell(Base.z + Oz, Period));
        vec3  Jitter = CloudCellJitter(Cell, Seed);
        vec3  Delta  = vec3(float(Ox), float(Oy), float(Oz)) - Frac + Jitter;
        Best         = min(Best, dot(Delta, Delta));
      }
    }
  }
  return sqrt(max(Best, 0.0));
}

float CloudWorleyBlob(vec3 P, int Period, uint Seed)
{
  return 1.0 - clamp(CloudWorley(P, Period, Seed), 0.0, 1.0);
}

float CloudValueNoise2(vec2 P, int Period, uint Seed)
{
  vec2  FloorP = floor(P);
  ivec2 Base   = ivec2(FloorP);
  vec2  Frac   = P - FloorP;
  vec2  U      = Frac * Frac * (3.0 - 2.0 * Frac);

  float V00 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x, Period), CloudWrapCell(Base.y, Period), 0), Seed));
  float V10 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x + 1, Period), CloudWrapCell(Base.y, Period), 0), Seed));
  float V01 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x, Period), CloudWrapCell(Base.y + 1, Period), 0), Seed));
  float V11 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x + 1, Period), CloudWrapCell(Base.y + 1, Period), 0), Seed));
  float Bottom = mix(V00, V10, U.x);
  float Top    = mix(V01, V11, U.x);
  return mix(Bottom, Top, U.y);
}

float CloudFbm2(vec2 Uv, int F0, uint Seed)
{
  float A = CloudValueNoise2(Uv * float(F0), F0, Seed);
  float B = CloudValueNoise2(Uv * float(F0 * 2), F0 * 2, Seed ^ 0x68bc21ebu);
  float C = CloudValueNoise2(Uv * float(F0 * 4), F0 * 4, Seed ^ 0x02e5be93u);
  return 0.5 * A + 0.25 * B + 0.125 * C;
}

// The bake stages do NOT include the public snippet (they have no frame block and no consumer), so the one
// remap they need is declared here -- `CloudNoiseRemap`, the exact mirror of `CloudRemapCpu`.
float CloudNoiseRemap(float Value, float InMin, float InMax, float OutMin, float OutMax)
{
  float Window = InMax - InMin;
  if (abs(Window) < 1.0e-6)
  {
    return mix(OutMin, OutMax, (Value > 0.0) ? 1.0 : 0.0);
  }
  float T = clamp((Value - InMin) / Window, 0.0, 1.0);
  return OutMin + (OutMax - OutMin) * T;
}
)GLSL";

/// @brief `Cloud.BakeVolume`: one of the two `Texture3D` assets, `4 x 4 x 4` invocations per group.
///
/// Mode `0` writes the base shape (`R` = Perlin dilated by the Worley FBM, `G/B/A` = the `4 / 8 / 16` Worley
/// octaves); mode `1` writes the detail erosion volume (`R` = the `8 / 16 / 32` FBM, `G/B/A` = its octaves).
/// Both are periodic, so a `repeat` sampler tiles them with no seam.
///
/// Bindings: `16` = the volume (`rgba8` storage image). Push constants: `FCloudBakePush` (16 B).
[[nodiscard]] inline std::string BuildBakeVolumeGlsl()
{
	return std::string("#version 450\n") + KCloudNoiseGlsl + R"GLSL(
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

layout(set = 0, binding = 16, rgba8) uniform writeonly image3D uVolume;

layout(push_constant) uniform CloudBakePush
{
  uint  uResolution;   // edge of the volume being written
  uint  uMode;         // 0 = base shape, 1 = detail erosion
  float uFrequency;    // the first Worley frequency (integer-valued)
  uint  uReserved;
} uPush;

void main()
{
  ivec3 Texel = ivec3(gl_GlobalInvocationID);
  int   Res   = int(uPush.uResolution);
  if (Texel.x >= Res || Texel.y >= Res || Texel.z >= Res)
  {
    return;
  }

  vec3 Uv = (vec3(Texel) + vec3(0.5)) / float(Res);
  int  F0 = int(uPush.uFrequency);
  uint Seed = (uPush.uMode == 0u) ? 0x9e3779b9u : 0x68bc21ebu;

  float Octave0 = CloudWorleyBlob(Uv * float(F0), F0, Seed);
  float Octave1 = CloudWorleyBlob(Uv * float(F0 * 2), F0 * 2, Seed);
  float Octave2 = CloudWorleyBlob(Uv * float(F0 * 4), F0 * 4, Seed);
  float Fbm     = 0.625 * Octave0 + 0.25 * Octave1 + 0.125 * Octave2;

  float Shape = Fbm;
  if (uPush.uMode == 0u)
  {
    // The Schneider dilate: the Perlin field is remapped through the Worley FBM it must swell into a
    // cumulus silhouette. This is the ONE line that turns cellular noise into a cloud.
    float Perlin = clamp(0.5 + 0.5 * CloudPerlin(Uv * float(F0), F0, Seed), 0.0, 1.0);
    Shape        = CloudNoiseRemap(Perlin, Fbm - 1.0, 1.0, 0.0, 1.0);
  }

  imageStore(uVolume, Texel, vec4(Shape, Octave0, Octave1, Octave2));
}
)GLSL";
}

/// @brief `Cloud.BakeWeather`: the `256^2` `WeatherMap2D` (`R` coverage, `G` absorption, `B` cloud type).
///
/// Bindings: `16` = the map (`rgba8` storage image). Push constants: `FCloudWeatherPush` (16 B).
[[nodiscard]] inline std::string BuildWeatherGlsl()
{
	return std::string("#version 450\n") + KCloudNoiseGlsl + R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, rgba8) uniform writeonly image2D uWeatherMap;

layout(push_constant) uniform CloudWeatherPush
{
  uint uResolution;
  uint uSeed;
  uint uReserved0;
  uint uReserved1;
} uPush;

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Res   = int(uPush.uResolution);
  if (Texel.x >= Res || Texel.y >= Res)
  {
    return;
  }

  vec2 Uv  = (vec2(Texel) + vec2(0.5)) / float(Res);
  uint Seed = uPush.uSeed;
  int  F0   = 4;

  // Coverage: broad patches. The remap keeps a real gap (0.04) and a real core (0.96), so a frame always
  // contains both clear sky AND an opaque cloud -- which is exactly what the shadow map's min / max grades.
  float CoverageNoise = CloudFbm2(Uv, F0, Seed);
  float Coverage      = CloudNoiseRemap(CoverageNoise, 0.10, 0.62, 0.04, 0.96);

  // Rain: a DIFFERENT seed, so a rainy core is not always the densest one.
  float AbsorptionNoise = CloudFbm2(Uv, F0, Seed ^ 0x7f4a7c15u);
  float Absorption      = CloudNoiseRemap(AbsorptionNoise, 0.18, 0.70, 0.05, 0.95);

  // Cloud type on a longer wavelength: stratus sheets next to towering cumulonimbus.
  float TypeNoise = CloudValueNoise2(Uv * 2.0, 2, Seed ^ 0x1b56c4e9u);
  float CloudType = clamp(CloudNoiseRemap(TypeNoise, 0.15, 0.85, 0.0, 1.0), 0.0, 1.0);

  imageStore(uWeatherMap, Texel, vec4(Coverage, Absorption, CloudType, 1.0));
}
)GLSL";
}

/// @brief The density function BOTH the raymarch and the shadow dispatch call.
///
/// The order is the Schneider order and it matters:
///   1. the height envelope (`CloudHeightProfile`, driven by the weather map's cloud type) kills the sample
///      outside the layer before a single texture fetch is spent on it;
///   2. the coverage remap erodes the shape from the outside in;
///   3. the detail erosion is biased by height: weak at the base (a flat solid foot), strong at the top (a
///      wispy crown);
///   4. the extinction multiply and the weather map's rain thickening.
/// `OutShapeDensity` reports the pre-extinction 0..1 value, which is what the Beer-Powder curve is fed (the
/// powder term is a property of the DENSITY FIELD, not of the per-metre extinction).
inline constexpr const char* KCloudDensityGlsl = R"GLSL(
float CloudDensityAt(vec3 P, out float OutHeightFraction, out float OutShapeDensity)
{
  OutHeightFraction = CloudHeightFraction(P);
  OutShapeDensity   = 0.0;

  vec2 WeatherUv = P.xz / max(uCloud.uLayerParams.z, 1.0) + uCloud.uWindParams.xy;
  if (OutHeightFraction <= 0.0 || OutHeightFraction >= 1.0)
  {
    return 0.0;
  }

  vec4 Weather = texture(uWeatherMap, WeatherUv);
  float Profile = CloudHeightProfile(OutHeightFraction, Weather.b);
  if (Profile <= 0.0)
  {
    return 0.0;
  }

  vec4  Base     = texture(uBaseShape, P / max(uCloud.uNoiseParams.x, 1.0));
  float ShapeFbm = Base.g * 0.625 + Base.b * 0.25 + Base.a * 0.125;
  float Shape    = CloudRemap(Base.r, ShapeFbm - 1.0, 1.0, 0.0, 1.0);
  float Coverage = clamp(Weather.r + uCloud.uNoiseParams.w, 0.0, 1.0);

  float Density = CloudThresholdRemap(Shape * Profile, 1.0 - Coverage);
  if (Density <= 0.0)
  {
    return 0.0;
  }

  float Erosion     = texture(uDetailNoise, P / max(uCloud.uNoiseParams.y, 1.0)).r;
  float ErosionMod  = mix(Erosion, 1.0 - Erosion, clamp(OutHeightFraction * 4.0, 0.0, 1.0));
  Density = CloudThresholdRemap(Density, ErosionMod * uCloud.uNoiseParams.z);
  if (Density <= 0.0)
  {
    return 0.0;
  }

  OutShapeDensity = Density;
  return Density * uCloud.uLayerParams.w * (1.0 + Weather.g * 1.6);
}

// The dimensionless optical depth along the sun ray from `P`. This is what the Wrenninge octaves consume:
// `exp(-depth * b^n)` needs the DEPTH, not the transmittance. `CloudDensityAt` already returns an EXTINCTION
// per metre, so the integral is the optical depth directly -- multiplying by an absorption again would
// double-count it and turn every cloud black.
float CloudLightOpticalDepth(vec3 P)
{
  float T0 = 0.0;
  float T1 = 0.0;
  if (!CloudShellInterval(P, uCloud.uSunDirection.xyz, T0, T1))
  {
    return 0.0;
  }
  uint  Steps      = uint(clamp(uCloud.uMarchParams.y, 2.0, 16.0));
  float StepLength = (T1 - T0) / float(Steps);
  float Depth = 0.0;
  for (uint Step = 0u; Step < Steps; ++Step)
  {
    float T = T0 + (float(Step) + 0.5) * StepLength;
    float H = 0.0;
    float S = 0.0;
    Depth += CloudDensityAt(P + uCloud.uSunDirection.xyz * T, H, S) * StepLength;
  }
  return Depth;
}
)GLSL";

/// @brief `Cloud.CloudShadow`: the ground transmittance map (`256^2` `R8_UNorm`).
///
/// Per texel: the ground point at `y == 0`, the shell interval along the sun direction, `N` march samples of
/// the SAME `CloudDensityAt` the raymarch uses, and `exp(-opticalDepth)`. A clear column returns exactly 1.0
/// and an opaque core approaches 0.0, which is the pair of numbers the demo grades.
///
/// Bindings: `0` = the frame block, `4` / `5` / `6` = base shape / detail / weather, `16` = the `r8` map.
/// Push constants: `FCloudShadowPush` (32 B).
[[nodiscard]] inline std::string BuildShadowGlsl()
{
	// The three noise samplers MUST be declared before `KCloudDensityGlsl`: GLSL has no forward
	// declarations, and the density function is the first thing that reads them.
	return BuildVolumetricCloudGlsl(std::string(R"GLSL(
layout(set = 0, binding = 4) uniform sampler3D uBaseShape;
layout(set = 0, binding = 5) uniform sampler3D uDetailNoise;
layout(set = 0, binding = 6) uniform sampler2D uWeatherMap;
)GLSL") + KCloudDensityGlsl + R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, r8) uniform writeonly image2D uShadowMap;

layout(push_constant) uniform CloudShadowPush
{
  vec4  uSquare;  // x / y = centre XZ (m), z = world size (m), w = reserved
  uvec4 uInfo;    // x = step count, y = resolution
} uPush;

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Res   = int(uPush.uInfo.y);
  if (Texel.x >= Res || Texel.y >= Res)
  {
    return;
  }

  vec2 Uv     = (vec2(Texel) + vec2(0.5)) / float(Res);
  vec3 Ground = vec3(uPush.uSquare.x + (Uv.x - 0.5) * uPush.uSquare.z, 0.0,
                     uPush.uSquare.y + (Uv.y - 0.5) * uPush.uSquare.z);

  float T0 = 0.0;
  float T1 = 0.0;
  float Transmittance = 1.0;
  if (CloudShellInterval(Ground, uCloud.uSunDirection.xyz, T0, T1))
  {
    uint  Steps      = max(uPush.uInfo.x, 1u);
    float StepLength = (T1 - T0) / float(Steps);
    float Depth      = 0.0;
    for (uint Step = 0u; Step < Steps; ++Step)
    {
      float T = T0 + (float(Step) + 0.5) * StepLength;
      float H = 0.0;
      float S = 0.0;
      Depth += CloudDensityAt(Ground + uCloud.uSunDirection.xyz * T, H, S) * StepLength;
    }
    // `CloudDensityAt` is already an extinction per metre, so this integral IS the optical depth.
    Transmittance = exp(-Depth);
  }

  imageStore(uShadowMap, Texel, vec4(clamp(Transmittance, 0.0, 1.0), 0.0, 0.0, 1.0));
}
)GLSL");
}

/// @brief The fullscreen-triangle vertex stage both screen-space passes share (no vertex buffer at all).
inline constexpr const char* KCloudFullscreenVertexGlsl = R"GLSL(#version 450
layout(location = 0) out vec2 vUv;

void main()
{
  // One triangle that covers the whole target: (0,0) (2,0) (0,2) in uv -> (-1,-1) (3,-1) (-1,3).
  vec2 Uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  vUv = Uv;
  gl_Position = vec4(Uv * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

/// @brief `Cloud.Raymarch`: the accumulation stage, into the `R16G16B16A16_SFloat` history.
///
/// Per pixel:
///   1. build the world ray from `InvViewProj` (Reverse-Z: the near plane is `depth == 1.0`);
///   2. clamp the march to the scene depth (`0.0` == sky -> the whole shell), which is the contract that
///      keeps a cloud from ever drawing in front of geometry;
///   3. march the shell interval with an ADAPTIVE step: `x1.6` while the sample is empty, snapping back to
///      the fine step the moment a sample hits (the plan's "大步空跳 + 命中细步");
///   4. light every hit with the sun-ray optical depth, the Wrenninge octaves, the Beer-Powder curve and the
///      dual-lobe phase;
///   5. apply the alpha schedule: `rank == frameIndex % 16` marches, everything else re-projects `PrevViewProj`
///      and clamps to the 3x3 neighbourhood of the previous history.
///
/// Bindings: `0` = the frame block, `4` / `5` / `6` = base shape / detail / weather, `7` = the scene depth,
/// `8` = the previous history.
[[nodiscard]] inline std::string BuildRaymarchGlsl()
{
	// The five samplers come BEFORE the density function: GLSL has no forward declarations.
	return BuildVolumetricCloudGlsl(std::string(R"GLSL(
layout(set = 0, binding = 4) uniform sampler3D uBaseShape;
layout(set = 0, binding = 5) uniform sampler3D uDetailNoise;
layout(set = 0, binding = 6) uniform sampler2D uWeatherMap;
layout(set = 0, binding = 7) uniform sampler2D uSceneDepth;
layout(set = 0, binding = 8) uniform sampler2D uPrevHistory;
)GLSL") + KCloudDensityGlsl + R"GLSL(
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oHistory;

// The view ray of one pixel. `InvViewProj` at the NEAR plane (1.0 under Reverse-Z) is the most accurate
// direction the projection offers, and it needs no near / far constants.
vec3 CloudViewRay(vec2 Uv)
{
  vec4 NearClip = uCloud.uInvViewProj * vec4(Uv * 2.0 - 1.0, 1.0, 1.0);
  if (abs(NearClip.w) < 1.0e-9)
  {
    return vec3(0.0, 0.0, -1.0);
  }
  return normalize(NearClip.xyz / NearClip.w - uCloud.uCameraPosition.xyz);
}

// The ray parameter of the world point a pixel's cloud actually lives at: the MIDDLE of the shell, where a
// cloud's mass is.
//
// The previous code used a hard-coded 4000 m. Reprojecting a point that is nowhere near the cloud turns a
// camera ROTATION into a translation of the sample point, so `PrevViewProj * World` lands on the wrong
// screen position and the history is fetched from a different patch of sky -- the "the clouds slide and
// smear when I look around" bug. This derives the distance from the ray / layer intersection instead, so a
// stationary camera and a pure rotation both reproject EXACTLY onto the same pixel.
float CloudHistoryDistance(vec2 Uv)
{
  vec3  Origin = uCloud.uCameraPosition.xyz;
  vec3  Ray    = CloudViewRay(Uv);
  float T0     = 0.0;
  float T1     = 0.0;
  if (CloudShellInterval(Origin, Ray, T0, T1))
  {
    return 0.5 * (T0 + T1);
  }
  // The ray misses the shell entirely (the camera looks above / below the layer): intersect the layer's MID
  // RADIUS instead, so the reprojection still uses a real world point rather than a constant.
  const float MidRadius = 0.5 * (uCloud.uPlanetParams.y + uCloud.uPlanetParams.z);
  float Near = 0.0;
  float Far  = 0.0;
  if (CloudRaySphere(Origin, Ray, CloudPlanetCenter(), MidRadius, Near, Far))
  {
    const float T = (Near > 0.0) ? Near : Far;
    if (T > 0.0)
    {
      return T;
    }
  }
  return max(uCloud.uMarchParams.z, 1.0) * 0.5;
}

// The whole physical march for one pixel: premultiplied radiance + coverage.
vec4 CloudMarch(vec2 Uv, ivec2 Pixel, uint FrameIndex)
{
  vec3 Origin = uCloud.uCameraPosition.xyz;
  vec3 Ray    = CloudViewRay(Uv);

  // --- the Reverse-Z gate: never march past the opaque scene -------------------------------
  float MaxDistance = uCloud.uMarchParams.z;
  float SceneDepthValue = texture(uSceneDepth, Uv).r;
  if (SceneDepthValue > 0.0)
  {
    vec3  SceneWorld = CloudReconstructWorldPosition(Uv, SceneDepthValue);
    float SceneDistance = length(SceneWorld - Origin);
    MaxDistance = min(MaxDistance, max(SceneDistance, 0.0));
  }

  float T0 = 0.0;
  float T1 = 0.0;
  if (!CloudShellInterval(Origin, Ray, T0, T1))
  {
    return vec4(0.0);
  }
  T1 = min(T1, MaxDistance);
  if (T1 <= T0)
  {
    return vec4(0.0);
  }

  uint  Steps    = uint(clamp(uCloud.uMarchParams.x, 16.0, 256.0));
  float BaseStep = (T1 - T0) / float(Steps);
  // A golden-ratio dither per pixel and frame: the banding of a fixed step disappears, and the pattern is
  // identical for a given (pixel, frame) pair, so a regression is still byte-for-byte reproducible.
  float Jitter = fract(float(CloudBayerRank(Pixel)) * 0.6180339887 + float(FrameIndex) * 0.7548776662);

  float SunCos   = dot(Ray, uCloud.uSunDirection.xyz);
  vec3  SunLight = uCloud.uScatterParams.rgb * max(uCloud.uSunDirection.w, 0.0);
  vec3  Ambient  = uCloud.uAmbientParams.rgb * max(uCloud.uMarchParams.w, 0.0)
    * max(uCloud.uSunDirection.w, 0.0) * 0.35;

  vec3  Scattered     = vec3(0.0);
  float Transmittance = 1.0;
  float T             = T0 + Jitter * BaseStep;
  float StepSize      = BaseStep;
  uint  MaxIterations = Steps * 2u;

  for (uint Iteration = 0u; Iteration < MaxIterations && T < T1; ++Iteration)
  {
    float HeightFraction = 0.0;
    float ShapeDensity   = 0.0;
    float Density        = CloudDensityAt(Origin + Ray * T, HeightFraction, ShapeDensity);

    if (Density <= 1.0e-5)
    {
      // The plan's empty-space skip: up to 6x the fine step while nothing is hit, and the moment a sample
      // hits, the step snaps back so the surface is resolved at full precision.
      StepSize = min(StepSize * 1.6, BaseStep * 6.0);
      T += StepSize;
      continue;
    }
    StepSize = BaseStep;

    float SliceTransmittance = exp(-Density * StepSize);
    float LightDepth         = CloudLightOpticalDepth(Origin + Ray * T);
    float Multi              = CloudMultiScattering(LightDepth, SunCos);
    // The Schneider powder curve eats the thin fringe and the thick core and keeps the mid band bright: the
    // "sugar powder" of a fantasy cumulus. `1.30` rescales its 0.77 peak back onto 1.0.
    float Powder             = CloudBeerPowder(ShapeDensity * 1.8, 1.0);
    float SunEnergy          = mix(1.0, clamp(Powder * 1.30, 0.0, 1.0), uCloud.uPhaseParams.w);

    Scattered += Transmittance * (1.0 - SliceTransmittance)
      * (SunLight * (Multi * SunEnergy) + Ambient);
    Transmittance *= SliceTransmittance;
    T += StepSize;

    if (Transmittance < 0.01)
    {
      break;
    }
  }

  return vec4(Scattered, clamp(1.0 - Transmittance, 0.0, 1.0));
}

// The 15/16 of the pixels that do not march this frame: reproject the previous history through
// `PrevViewProj` and clamp it to its own 3x3 neighbourhood (Neighborhood Clamping), which is what keeps a
// moving cloud from dragging a trail of stale colour.
//
// @param OutValid `1` when a real previous-frame sample exists for this pixel, `0` on a DISOCCLUSION (the
//        projected point is behind the previous camera or off its screen). The caller must then march this
//        frame: clamping a screen-edge texel is a smear, never a history.
vec4 CloudReproject(vec2 Uv, out float OutValid)
{
  OutValid = 0.0;

  // The real world point this pixel's cloud occupies, not a fixed 4000 m constant.
  vec3  World    = uCloud.uCameraPosition.xyz + CloudViewRay(Uv) * CloudHistoryDistance(Uv);
  vec4  PrevClip = uCloud.uPrevViewProj * vec4(World, 1.0);
  if (PrevClip.w <= 1.0e-6)
  {
    return vec4(0.0); // behind the previous camera: there is no history for this point
  }
  vec2 PrevUv = PrevClip.xy / PrevClip.w * 0.5 + 0.5;
  if (PrevUv.x < 0.0 || PrevUv.x > 1.0 || PrevUv.y < 0.0 || PrevUv.y > 1.0)
  {
    // DISOCCLUSION REJECTION: the point was off-screen last frame, so the texels at the border belong to
    // other pixels. Answering "invalid" (instead of clamping) is what stops the whole history from being
    // stretched out of the screen edge, which is the long smear a fast camera turn used to leave behind.
    return vec4(0.0);
  }
  OutValid = 1.0;

  vec2 HalfTexel  = 0.5 / max(uCloud.uScreenParams.xy, vec2(1.0));
  PrevUv          = clamp(PrevUv, HalfTexel, vec2(1.0) - HalfTexel);

  vec2 Texel = 1.0 / max(uCloud.uScreenParams.xy, vec2(1.0));
  vec4 MinColor = vec4(1.0e9);
  vec4 MaxColor = vec4(-1.0e9);
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      vec2 SampleUv = clamp(PrevUv + vec2(float(OffsetX), float(OffsetY)) * Texel, HalfTexel,
                            vec2(1.0) - HalfTexel);
      vec4 Neighbour = texture(uPrevHistory, SampleUv);
      MinColor = min(MinColor, Neighbour);
      MaxColor = max(MaxColor, Neighbour);
    }
  }

  vec4 History = texture(uPrevHistory, PrevUv);
  // `uReprojectParams.w` is the clamp strength: 1 means the reprojected value can NEVER leave its own 3x3
  // colour box, which is the anti-ghost guarantee the plan asks for.
  return mix(History, clamp(History, MinColor, MaxColor), clamp(uCloud.uReprojectParams.w, 0.0, 1.0));
}

void main()
{
  ivec2 Pixel  = ivec2(gl_FragCoord.xy);
  vec2  Uv     = (vec2(Pixel) + vec2(0.5)) * uCloud.uScreenParams.zw;
  uint  Frame  = uint(uCloud.uReprojectParams.x);
  bool  bMarch = (uCloud.uReprojectParams.z > 0.5)
    || (CloudBayerRank(Pixel) == (Frame % KCloudBayerTilesGLSL));

  const float SceneDepthValue = texture(uSceneDepth, Uv).r;
  const bool  bSky = !(SceneDepthValue > 0.0);
  const vec3  Origin = uCloud.uCameraPosition.xyz;

  // ── The invariant that makes a moving camera safe: a reprojected history is only ever shown on a pixel
  //    whose geometry did NOT move under it.
  //
  //    A pixel the opaque scene already covers at a depth NEARER than the cloud layer's entry has no cloud
  //    to composite at all: the march could only return zero there. Reprojecting a history onto it is
  //    exactly the trail a mountain used to drag behind itself when the camera panned past it, so the exact
  //    answer (zero coverage) is written instead of a stale one.
  if (!bMarch && !bSky)
  {
    float T0 = 0.0;
    float T1 = 0.0;
    const float SceneDistance = length(CloudReconstructWorldPosition(Uv, SceneDepthValue) - Origin);
    if (!CloudShellInterval(Origin, CloudViewRay(Uv), T0, T1) || SceneDistance <= T0)
    {
      oHistory = vec4(0.0);
      return;
    }
  }

  if (!bMarch)
  {
    float Valid = 0.0;
    const vec4 History = CloudReproject(Uv, Valid);
    if (Valid > 0.5)
    {
      oHistory = History;
      return;
    }
    // The reprojection was rejected as a disocclusion: compute THIS pixel now instead of stretching the
    // screen edge, so a camera turn reveals the real sky immediately rather than a 16-frame smear.
  }
  oHistory = CloudMarch(Uv, Pixel, Frame);
}
)GLSL");
}

/// @brief `Cloud.Composite`: the history is resolved into the caller's target with a soft shoulder.
///
/// `1 - exp(-radiance * Exposure)` compresses an HDR in-scatter into an LDR target WITHOUT clipping the
/// silver lining to flat white, and the premultiplied blend (`One / OneMinusSrcAlpha`) means a pixel with
/// zero coverage adds exactly nothing -- so the pass composes over whatever the caller already drew.
///
/// Bindings: `0` = the frame block, `4` = the history (`R16G16B16A16_SFloat`).
[[nodiscard]] inline std::string BuildCompositeGlsl()
{
	return BuildVolumetricCloudGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uHistory;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oColor;

void main()
{
  vec4  History  = texture(uHistory, vUv);
  float Alpha    = clamp(History.a, 0.0, 1.0);
  vec3  Radiance = max(History.rgb, vec3(0.0)) * max(uCloud.uAmbientParams.w, 0.0);
  oColor = vec4(1.0 - exp(-Radiance), Alpha);
}
)GLSL");
}

} // namespace Maho::VolumetricCloudShaders
