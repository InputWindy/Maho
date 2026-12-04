/// @file
/// @brief The GLSL bodies of the seven atmosphere stages: the three LUT bakers, the Froxel scatter /
///        integrate pair, the `Atmosphere.SkyPass` fullscreen pair and the `Atmosphere.ApplyFog` pair.
///
/// Every source is assembled from the PUBLIC snippets in `Atmosphere/IAtmosphere.h` (`KAtmosphereLutGlsl`
/// + `KAtmosphereGlsl`), so the mapping / phase / fog functions a consumer kernel calls are the exact
/// bytes the plugin's own kernels call. A change to a LUT mapping therefore cannot desynchronise the
/// baker from a consumer -- they are literally the same text.
///
/// The plugin ships NO shader compiler and no third-party header: `IRenderService::CompileGlslStageToSpirv`
/// turns these strings into SPIR-V 1.3 at run time, which is why both device tracks (Mobile Vulkan 1.1
/// and Desktop/HighEnd) accept the bytecode.
#pragma once

#include <Atmosphere/IAtmosphere.h>

#include <string>

namespace Maho::AtmosphereShaders
{

/// @brief `TransmittanceLUT` (256x64): `T(r, mu)` through Rayleigh + Mie + ozone, 32 exact steps.
inline constexpr const char* KTransmittanceBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(std140, binding = 0) uniform AtmosphereLutBlock
{
  vec4 uRayleighScattering; // rgb = scattering (1/km), w = scale height (km)
  vec4 uMie;                // x = scattering, y = extinction, z = g, w = scale height
  vec4 uOzoneAbsorption;    // rgb  = the Chappuis band (1/km)
  vec4 uSunDirection;       // xyz  = towards the sun, w = angular radius (rad)
  vec4 uGeometry;           // x = planet radius, y = top radius, z = camera altitude, w = albedo
  vec4 uSunIlluminance;     // rgb  = HDR sun
  vec4 uMultiScattering;    // x = 1/(1-f_ms), y = directions, z = march steps
} uLut;

layout(binding = 16, rgba16f) uniform image2D uTransmittanceLut;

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
)glsl";

/// @brief `MultiScatteringLUT` (32x32): Hillaire's isotropic multiple-scattering estimate.
///
/// For every `(altitude, mu)` texel it integrates the SECOND-order scattered radiance over a 64-direction
/// Fibonacci sphere (each direction itself ray-marched against the transmittance LUT), then closes the
/// geometric series `Psi_ms = L_2nd / (1 - f_ms)` with `f_ms` measured as the ratio of that integral to
/// the first-order term. This is the term whose absence leaves a single-scattering sky with a black
/// horizon band.
inline constexpr const char* KMultiScatteringBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(std140, binding = 0) uniform AtmosphereLutBlock
{
  vec4 uRayleighScattering;
  vec4 uMie;
  vec4 uOzoneAbsorption;
  vec4 uSunDirection;
  vec4 uGeometry;
  vec4 uSunIlluminance;
  vec4 uMultiScattering;
} uLut;

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 16, rgba16f) uniform image2D uMultiScatteringLut;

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
)glsl";

/// @brief `SkyViewLUT` (192x108): the view-dependent sky radiance a screen pass samples.
inline constexpr const char* KSkyViewBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(std140, binding = 0) uniform AtmosphereLutBlock
{
  vec4 uRayleighScattering;
  vec4 uMie;
  vec4 uOzoneAbsorption;
  vec4 uSunDirection;
  vec4 uGeometry;
  vec4 uSunIlluminance;
  vec4 uMultiScattering;
} uLut;

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 5) uniform sampler2D uMultiScatteringLut;
layout(binding = 16, rgba16f) uniform image2D uSkyViewLut;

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

  // The sun DISC is deliberately absent: a 1-texel disc in a 192x108 atlas aliases into a firefly farm,
  // and the disc belongs to the host's sun/sprite stage anyway. The halo (the part that matters) is the
  // phase-weighted in-scatter above.
  imageStore(uSkyViewLut, Texel, vec4(max(Accumulated, vec3(0.0)), 1.0));
}
)glsl";

/// @brief The Froxel `scatter` pass: one invocation per voxel.
///
/// Each voxel evaluates the height-fog density at its own world position, the Henyey-Greenstein phase
/// towards the sun and the CSM shadow factor, and stores `rgb = sigma_s * L` and `a = sigma_t`. That
/// split is what lets the integrate pass be an analytic Beer-Lambert sweep instead of a guess.
inline constexpr const char* KFroxelScatterBody = R"glsl(
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

layout(binding = 4) uniform sampler2D uShadowAtlas;
layout(binding = 16, rgba16f) uniform image3D uFroxelScatter;

void main()
{
  ivec3 Size  = imageSize(uFroxelScatter);
  ivec3 Voxel = ivec3(gl_GlobalInvocationID);
  if (Voxel.x >= Size.x || Voxel.y >= Size.y || Voxel.z >= Size.z)
  {
    return;
  }

  vec2 Ndc = vec2(2.0 * (float(Voxel.x) + 0.5) / float(Size.x) - 1.0,
                  2.0 * (float(Voxel.y) + 0.5) / float(Size.y) - 1.0);
  vec3 Direction = AtmosphereViewRay(Ndc);

  float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
  float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
  float Depth = float(Size.z);
  float Z0 = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Voxel.z));
  float Z1 = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Voxel.z) + 1.0);
  float ZCenter = 0.5 * (Z0 + Z1);

  vec3  Eye = uAtmosphere.uAtmosphereCameraPosition.xyz;
  vec3  World = Eye + Direction * ZCenter;
  vec4  Fog = uAtmosphere.uAtmosphereHeightFog;
  float Density = max(Fog.x, 0.0) * exp(-max(Fog.y, 0.0) * (World.y - Fog.z));
  if (ZCenter < max(uAtmosphere.uAtmosphereHeightFogColor.w, 0.0))
  {
    Density = 0.0; // the fog START distance: no medium inside the bubble
  }
  float Sigma = Density;

  vec3  SunDirection = AtmosphereSunVector();
  float CosTheta = dot(Direction, SunDirection);
  float Phase = AtmosphereHenyeyGreenstein(CosTheta, uAtmosphere.uAtmosphereFroxelParams.z);

  // The shadow lookup is what turns the volume from a grey haze into actual god rays: the sun term is
  // gated by the 4-cascade atlas (blended, 9-tap PCF) at the voxel's own world position.
  float Shadow = 1.0;
  if (uAtmosphere.uAtmosphereCsmParams.x > 0.0)
  {
    Shadow = AtmosphereCsmShadow(uShadowAtlas, World, SunDirection, ZCenter);
  }

  vec3 Inscatter = uAtmosphere.uAtmosphereSunIlluminance.rgb * (Phase * Shadow)
    + uAtmosphere.uAtmosphereHeightFogColor.rgb * 0.1;
  imageStore(uFroxelScatter, Voxel, vec4(Inscatter * Sigma, Sigma));
}
)glsl";

/// @brief The Froxel `integrate` pass: one invocation per `(x, y)` column, sweeping all depth slices.
///
/// The Beer-Lambert forward integration of a homogeneous slab:
///   `L += T * S * (1 - exp(-sigma*dz)) / max(sigma, 1e-6)`
///   `T *= exp(-sigma*dz)`
/// `S` is the per-unit-length in-scatter the scatter pass stored, so the fraction is exactly the energy
/// the slab contributes -- nothing is invented and nothing is lost.
inline constexpr const char* KFroxelIntegrateBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4) uniform sampler3D uFroxelScatter;
layout(binding = 16, rgba16f) uniform image3D uFroxelIntegrated;

void main()
{
  ivec3 Size   = imageSize(uFroxelIntegrated);
  ivec2 Column = ivec2(gl_GlobalInvocationID.xy);
  if (Column.x >= Size.x || Column.y >= Size.y)
  {
    return;
  }

  float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
  float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
  float Depth = float(Size.z);

  vec3  Accumulated = vec3(0.0);
  float Transmittance = 1.0;
  float Previous = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, 0.0);
  for (int Z = 0; Z < 256; ++Z)
  {
    if (Z >= Size.z)
    {
      break;
    }
    float Next = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Z) + 1.0);
    float Slab = max(Next - Previous, 1.0e-4);
    Previous = Next;

    vec4  Sample = texelFetch(uFroxelScatter, ivec3(Column, Z), 0);
    float Sigma  = max(Sample.a, 0.0);
    vec3  Step   = Sample.rgb * ((1.0 - exp(-Sigma * Slab)) / max(Sigma, 1.0e-6));
    Accumulated += Transmittance * Step;
    Transmittance *= exp(-Sigma * Slab);

    imageStore(uFroxelIntegrated, ivec3(Column, Z), vec4(Accumulated, Transmittance));
  }
}
)glsl";

/// @brief The `Atmosphere.SkyPass` vertex stage: a fullscreen triangle at `z = 0.0`.
///
/// `z = 0.0` is the FAR plane under the engine's Reverse-Z contract, which is what makes the sky pass
/// correct with `DepthCompareOp = GreaterOrEqual` and `bDepthWrite = false`: it fills the cleared depth
/// and is rejected wherever geometry already wrote a nearer (larger) value.
inline constexpr const char* KSkyPassVertexBody = R"glsl(
void main()
{
  vec2 Positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  gl_Position = vec4(Positions[gl_VertexIndex], 0.0, 1.0);
}
)glsl";

/// @brief The `Atmosphere.SkyPass` fragment stage: the `SkyViewLUT` fetch for this pixel's view ray.
inline constexpr const char* KSkyPassFragmentBody = R"glsl(
layout(location = 0) out vec4 OutColor;
layout(binding = 4) uniform sampler2D uSkyViewLut;

void main()
{
  vec2 Uv  = gl_FragCoord.xy * uAtmosphere.uAtmosphereViewport.zw;
  vec3 Dir = AtmosphereViewRay(Uv * 2.0 - 1.0);
  vec3 Sky = texture(uSkyViewLut, AtmosphereSkyViewUv(Dir)).rgb;
  OutColor = vec4(max(Sky, vec3(0.0)), 1.0);
}
)glsl";

/// @brief The `Atmosphere.ApplyFog` fragment stage: the Reverse-Z depth read + the fog composite.
inline constexpr const char* KApplyFogFragmentBody = R"glsl(
layout(location = 0) out vec4 OutColor;
layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uDepthTexture;
layout(binding = 6) uniform sampler3D uFroxelIntegrated;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uAtmosphere.uAtmosphereViewport.zw;
  vec3 SceneColor = texture(uSceneColor, Uv).rgb;
  float RawDepth  = texture(uDepthTexture, Uv).r;

  // Reverse-Z: 0.0 IS the far plane, i.e. the sky. A sky pixel keeps the aerial perspective the sky pass
  // already baked in, so the foreground fog must NOT be applied on top of it.
  if (!(RawDepth > 0.0))
  {
    OutColor = vec4(SceneColor, 1.0);
    return;
  }

  float ViewDepth = AtmosphereLinearizeDepth(RawDepth, uAtmosphere.uAtmosphereDepthParams.x,
    uAtmosphere.uAtmosphereDepthParams.y);
  vec3  Ray   = AtmosphereViewRay(Uv * 2.0 - 1.0);
  vec3  World = uAtmosphere.uAtmosphereCameraPosition.xyz + Ray * max(ViewDepth, 0.0);
  vec4  Froxel = AtmosphereSampleFroxelIntegrated(uFroxelIntegrated, World);
  OutColor = vec4(AtmosphereCompositeFog(SceneColor, World, Froxel, RawDepth), 1.0);
}
)glsl";

// ── The assemblers: one canonical way to build each stage ─────────────────────────────────────

[[nodiscard]] inline std::string BuildTransmittanceSource()
{
	return std::string("#version 450\n") + KAtmosphereLutGlsl + KTransmittanceBody;
}

[[nodiscard]] inline std::string BuildMultiScatteringSource()
{
	return std::string("#version 450\n") + KAtmosphereLutGlsl + KMultiScatteringBody;
}

[[nodiscard]] inline std::string BuildSkyViewSource()
{
	return std::string("#version 450\n") + KAtmosphereLutGlsl + KSkyViewBody;
}

[[nodiscard]] inline std::string BuildFroxelScatterSource()
{
	return BuildAtmosphereGlsl(KFroxelScatterBody);
}

[[nodiscard]] inline std::string BuildFroxelIntegrateSource()
{
	return BuildAtmosphereGlsl(KFroxelIntegrateBody);
}

[[nodiscard]] inline std::string BuildSkyPassVertexSource()
{
	return std::string("#version 450\n") + KSkyPassVertexBody;
}

[[nodiscard]] inline std::string BuildSkyPassFragmentSource()
{
	return BuildAtmosphereGlsl(KSkyPassFragmentBody);
}

[[nodiscard]] inline std::string BuildApplyFogFragmentSource()
{
	return BuildAtmosphereGlsl(KApplyFogFragmentBody);
}

} // namespace Maho::AtmosphereShaders
