
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereIblBuffer` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereIbl.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `MahoOfflineShaderPack.py`. `OutIrradianceEnvMapSH[0..7]` is the kernel's output.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform samplerCube uSourceCube;

// One workgroup = 8x8 = 64 threads = 64 uniform-sphere directions. UE
// `ComputeSkyEnvMapDiffuseIrradianceCS` (`ReflectionEnvironmentShaders.usf:760-891`) supports exactly
// this 64-thread reduction; the `shared` buffers below hold the three band vectors for R, G and B.
shared vec4  IblSharedV0[3][64];
shared vec4  IblSharedV1[3][64];
shared float IblSharedV2[3][64];

// UE `UniformSampleSphere` (`MonteCarlo.ush:214-228`): PDF = 1 / (4 * PI).
vec3 AtmosphereIblUniformSampleSphere(vec2 E)
{
  float Phi = 2.0 * KATM_PI * E.x;
  float CosTheta = 1.0 - 2.0 * E.y;
  float SinTheta = sqrt(max(1.0 - CosTheta * CosTheta, 0.0));
  return vec3(SinTheta * cos(Phi), SinTheta * sin(Phi), CosTheta);
}

// UE `SHBasisFunction3` (`SHCommon.ush:232-249`). The SAME (x, y, z) basis is what the consumer's
// `GetSkySHDiffuse` packing is built around (`ReflectionEnvironmentShared.ush:84-103`): encode and
// decode are one basis, so with +Y as the engine's zenith a +Y normal reconstructs a larger
// irradiance than a -Y normal for a sky that is brighter above the horizon.
vec4 AtmosphereIblSHBasis0(vec3 Direction)
{
  return vec4(0.282095, -0.488603 * Direction.y, 0.488603 * Direction.z,
    -0.488603 * Direction.x);
}

vec4 AtmosphereIblSHBasis1(vec3 Direction)
{
  vec3 Squared = Direction * Direction;
  return vec4(1.092548 * Direction.x * Direction.y, -1.092548 * Direction.y * Direction.z,
    0.315392 * (3.0 * Squared.z - 1.0), -1.092548 * Direction.x * Direction.z);
}

float AtmosphereIblSHBasis2(vec3 Direction)
{
  vec3 Squared = Direction * Direction;
  return 0.546274 * (Squared.x - Squared.y);
}

void main()
{
  uint LinearIndex = gl_LocalInvocationID.y * 8u + gl_LocalInvocationID.x;

  // UE `ReflectionEnvironmentRealTimeCapture.cpp:1157-1161`: `MipIndex = log2(CubeWidth) - 4`, clamped
  // to mip 0. The capture chain is a full mip chain, so the index is always in range.
  int CubeWidth = textureSize(uSourceCube, 0).x;
  float MipLevel = max(0.0, log2(float(CubeWidth)) - 4.0);

  // UE: `(ThreadId.xy + 0.5) / THREADGROUP_SIZE` -> one uniform-sphere direction per thread.
  vec2 E = (vec2(gl_LocalInvocationID.xy) + 0.5) / vec2(8.0, 8.0);
  vec3 SampleDirection = AtmosphereIblUniformSampleSphere(E);
  vec3 SampleColor = textureLod(uSourceCube, SampleDirection, MipLevel).rgb;
  if (any(isnan(SampleColor)) || any(isinf(SampleColor)))
  {
    SampleColor = vec3(0.0);
  }
  SampleColor = max(SampleColor, vec3(0.0));

  // UE: `UniformSampleSolidAngle = 4 * PI / 64`.
  float UniformSampleSolidAngle = 4.0 * KATM_PI / 64.0;
  vec4 Basis0 = AtmosphereIblSHBasis0(SampleDirection);
  vec4 Basis1 = AtmosphereIblSHBasis1(SampleDirection);
  float Basis2 = AtmosphereIblSHBasis2(SampleDirection);

  IblSharedV0[0][LinearIndex] = Basis0 * (SampleColor.r * UniformSampleSolidAngle);
  IblSharedV1[0][LinearIndex] = Basis1 * (SampleColor.r * UniformSampleSolidAngle);
  IblSharedV2[0][LinearIndex] = Basis2 * (SampleColor.r * UniformSampleSolidAngle);
  IblSharedV0[1][LinearIndex] = Basis0 * (SampleColor.g * UniformSampleSolidAngle);
  IblSharedV1[1][LinearIndex] = Basis1 * (SampleColor.g * UniformSampleSolidAngle);
  IblSharedV2[1][LinearIndex] = Basis2 * (SampleColor.g * UniformSampleSolidAngle);
  IblSharedV0[2][LinearIndex] = Basis0 * (SampleColor.b * UniformSampleSolidAngle);
  IblSharedV1[2][LinearIndex] = Basis1 * (SampleColor.b * UniformSampleSolidAngle);
  IblSharedV2[2][LinearIndex] = Basis2 * (SampleColor.b * UniformSampleSolidAngle);
  barrier();

  // UE's 64 -> 32 -> 16 -> 8 -> 4 -> 2 -> 1 `AddSH` reduction. Every step is bracketed by a
  // `barrier()` (UE can drop the sync below 16 only on a 16-wide wave; GLSL must be correct for any
  // subgroup size), and the condition is uniform across the workgroup.
  for (uint Offset = 32u; Offset > 0u; Offset >>= 1u)
  {
    if (LinearIndex < Offset)
    {
      for (uint Channel = 0u; Channel < 3u; ++Channel)
      {
        IblSharedV0[Channel][LinearIndex] += IblSharedV0[Channel][LinearIndex + Offset];
        IblSharedV1[Channel][LinearIndex] += IblSharedV1[Channel][LinearIndex + Offset];
        IblSharedV2[Channel][LinearIndex] += IblSharedV2[Channel][LinearIndex + Offset];
      }
    }
    barrier();
  }

  if (LinearIndex != 0u)
  {
    return;
  }

  vec4  V0R = IblSharedV0[0][0];
  vec4  V1R = IblSharedV1[0][0];
  float V2R = IblSharedV2[0][0];
  vec4  V0G = IblSharedV0[1][0];
  vec4  V1G = IblSharedV1[1][0];
  float V2G = IblSharedV2[1][0];
  vec4  V0B = IblSharedV0[2][0];
  vec4  V1B = IblSharedV1[2][0];
  float V2B = IblSharedV2[2][0];

  // UE `ReflectionEnvironmentShaders.usf:837-842`: the diffuse-convolution coefficients are baked
  // into the packing (see "Stupid Spherical Harmonics (SH) Tricks").
  const float SqrtPI = sqrt(KATM_PI);
  const float Coefficient0 = 1.0 / (2.0 * SqrtPI);
  const float Coefficient1 = sqrt(3.0) / (3.0 * SqrtPI);
  const float Coefficient2 = sqrt(15.0) / (8.0 * SqrtPI);
  const float Coefficient3 = sqrt(5.0) / (16.0 * SqrtPI);
  const float Coefficient4 = 0.5 * Coefficient2;

  // `ReflectionEnvironmentShaders.usf:844-877`, channel by channel: the 9 SH coefficients become the
  // 7 `float4` rows `GetSkySHDiffuse` evaluates with `dot(Sh[i], (N, 1))` and `N.xyzz * N.yzzx`.
  uIbl.OutIrradianceEnvMapSH[0] = vec4(-Coefficient1 * V0R.w, -Coefficient1 * V0R.y,
     Coefficient1 * V0R.z,  Coefficient0 * V0R.x - Coefficient3 * V1R.z);
  uIbl.OutIrradianceEnvMapSH[1] = vec4(-Coefficient1 * V0G.w, -Coefficient1 * V0G.y,
     Coefficient1 * V0G.z,  Coefficient0 * V0G.x - Coefficient3 * V1G.z);
  uIbl.OutIrradianceEnvMapSH[2] = vec4(-Coefficient1 * V0B.w, -Coefficient1 * V0B.y,
     Coefficient1 * V0B.z,  Coefficient0 * V0B.x - Coefficient3 * V1B.z);
  uIbl.OutIrradianceEnvMapSH[3] = vec4(Coefficient2 * V1R.x, -Coefficient2 * V1R.y,
    3.0 * Coefficient3 * V1R.z, -Coefficient2 * V1R.w);
  uIbl.OutIrradianceEnvMapSH[4] = vec4(Coefficient2 * V1G.x, -Coefficient2 * V1G.y,
    3.0 * Coefficient3 * V1G.z, -Coefficient2 * V1G.w);
  uIbl.OutIrradianceEnvMapSH[5] = vec4(Coefficient2 * V1B.x, -Coefficient2 * V1B.y,
    3.0 * Coefficient3 * V1B.z, -Coefficient2 * V1B.w);
  uIbl.OutIrradianceEnvMapSH[6] = vec4(Coefficient4 * V2R, Coefficient4 * V2G,
    Coefficient4 * V2B, 1.0);

  // `[7]`: the average irradiance. UE computes `1 / (SHBasisL0Weight * 4 * PI)` times V0.x and stores
  // one luminance in all four components (`ReflectionEnvironmentShaders.usf:879-890`); Maho's contract
  // keeps the per-channel RGB and uses `.w` as the "SH is valid" flag the consumer can test.
  const float SHBasisL0Weight = 0.282095;
  const float InvSHBand0Weights = 1.0 / (SHBasisL0Weight * 4.0 * KATM_PI);
  uIbl.OutIrradianceEnvMapSH[7] = vec4(V0R.x * InvSHBand0Weights, V0G.x * InvSHBand0Weights,
    V0B.x * InvSHBand0Weights, 1.0);
}
