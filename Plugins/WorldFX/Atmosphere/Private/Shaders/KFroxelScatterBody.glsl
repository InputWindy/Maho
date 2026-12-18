
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// The Wave 2B.2 block (a SEPARATE binding: `FAtmosphereGpuFrame` is a frozen 608-byte ABI).
// The `AtmosphereVolumeBlock` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereVolume.block` (`maho_generate_ubo_layout`) and spliced at this
// marker by `AtmosphereShaders::BuildFroxelVolumeKernelSource`.
//@MAHO_UBO_BLOCK@

struct AtmosphereLocalLightGpu
{
  vec4 PositionRadius;
  vec4 ColorIntensity;
  vec4 DirectionCosOuter;
  vec4 ConeParams;
};

layout(std430, binding = 12) readonly buffer AtmosphereLocalLightsBlock
{
  AtmosphereLocalLightGpu Lights[];
} uLocalLights;

layout(binding = 4) uniform sampler2D uShadowAtlas;
layout(binding = 20, rgba16f) uniform image3D uFroxelScatter;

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
  // The Halton Z jitter: a stratified sub-slice position instead of a fixed midpoint. It is CLAMPED into
  // the slab so a jittered sample can never leave its own voxel, and it is a per-FRAME term (the temporal
  // resolve consumes the variation) rather than per-voxel noise.
  float Jitter = clamp(0.5 + uVolume.uAtmosphereLocalLightParams.z, 0.02, 0.98);
  float ZCenter = Z0 + Jitter * (Z1 - Z0);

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

  // The ambient (sky-tinted) in-scatter. Its coefficient is `1`, and that is not a taste: this voxel stores a
  // PER-UNIT-EXTINCTION radiance (`Inscatter * Sigma`), which the integrate pass turns into
  // `Inscatter * (1 - exp(-sigma * slab))` -- the SAME `InscatteringColor * (1 - T)` the analytic path
  // composites in `AtmosphereApplyHeightFog`. One medium, one coefficient, so the two paths are the same
  // physical quantity instead of agreeing only by coincidence. UE states the same coefficient:
  // `Engine/Shaders/Private/HeightFogCommon.ush:142` seeds the in-scatter with
  // `ExponentialFogColorParameter.xyz` UNSCALED (only an optional cubemap multiplies it, `:170`, and an
  // optional sky ambient adds to it, `:179`). The retired `* 0.1` was a third, plugin-local coefficient that
  // made the volumetric and the analytic fog disagree by 10x at every distance.
  vec3 Inscatter = uAtmosphere.uAtmosphereSunIlluminance.rgb * (Phase * Shadow)
    + uAtmosphere.uAtmosphereHeightFogColor.rgb;

  // ── Local light injection: up to 64 point / spot lights, evaluated per voxel ────────────────────
  int LightCount = int(uVolume.uAtmosphereLocalLightParams.x);
  float LocalG = uVolume.uAtmosphereLocalLightParams.y;
  for (int Index = 0; Index < 64; ++Index)
  {
    if (Index >= LightCount)
    {
      break; // a UNIFORM bound: every invocation walks the same prefix of the SSBO
    }
    AtmosphereLocalLightGpu Light = uLocalLights.Lights[Index];
    Inscatter += AtmosphereLocalLightInscatter(Light.PositionRadius, Light.ColorIntensity,
      Light.DirectionCosOuter, Light.ConeParams, World, Direction, LocalG);
  }

  // A voxel stores `sigma_s * L` and `sigma_t`; both are non-negative densities by construction, and
  // clamping here keeps a mis-authored light colour / an extreme CSM tap from writing a negative or
  // non-finite extinction into the integrate pass, where it would poison the whole column.
  Sigma = max(Sigma, 0.0);
  Inscatter = max(Inscatter, vec3(0.0));
  if (isnan(Sigma) || isinf(Sigma))
  {
    Sigma = 0.0;
  }
  if (any(isnan(Inscatter)) || any(isinf(Inscatter)))
  {
    Inscatter = vec3(0.0);
  }

  imageStore(uFroxelScatter, Voxel, vec4(Inscatter * Sigma, Sigma));
}
