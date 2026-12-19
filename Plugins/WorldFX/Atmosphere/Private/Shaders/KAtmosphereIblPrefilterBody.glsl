
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereIblBuffer` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereIbl.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `MahoOfflineShaderPack.py`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform samplerCube uSourceCube;
layout(binding = 20, rgba16f) uniform image2DArray uDstCubeMip;

// UE `ReflectionEnvironmentShared.ush:35-39`:
//   Roughness = exp2( ( REFLECTION_CAPTURE_ROUGHEST_MIP - ( CubemapMaxMip - 1 - Mip ) )
//                     / REFLECTION_CAPTURE_ROUGHNESS_MIP_SCALE )
// with REFLECTION_CAPTURE_ROUGHEST_MIP = 1 and REFLECTION_CAPTURE_ROUGHNESS_MIP_SCALE = 1.2.
const float KIblCaptureRoughestMip        = 1.0;
const float KIblCaptureRoughnessMipScale  = 1.2;

// Vulkan / OpenGL `samplerCube` inverse face mapping -- see KAtmosphereIblCaptureBody.glsl for the
// full derivation. ZENITH is +Y = face 2.
vec3 AtmosphereIblCubeDirection(int Face, vec2 ScaledUv)
{
  if (Face == 0)
  {
    return normalize(vec3( 1.0, -ScaledUv.y, -ScaledUv.x));
  }
  if (Face == 1)
  {
    return normalize(vec3(-1.0, -ScaledUv.y,  ScaledUv.x));
  }
  if (Face == 2)
  {
    return normalize(vec3( ScaledUv.x,  1.0,  ScaledUv.y));
  }
  if (Face == 3)
  {
    return normalize(vec3( ScaledUv.x, -1.0, -ScaledUv.y));
  }
  if (Face == 4)
  {
    return normalize(vec3( ScaledUv.x, -ScaledUv.y,  1.0));
  }
  return normalize(vec3(-ScaledUv.x, -ScaledUv.y, -1.0));
}

float AtmosphereIblPow4(float Value)
{
  float Squared = Value * Value;
  return Squared * Squared;
}

// UE `D_GGX` (`BRDF.ush:284-288`): `a2 / (PI * d * d)`, `d = (NoH * a2 - NoH) * NoH + 1`.
float AtmosphereIblD_GGX(float A2, float NoH)
{
  float D = (NoH * A2 - NoH) * NoH + 1.0;
  return A2 / max(KATM_PI * D * D, 1.0e-12);
}

// UE `Hammersley` (`MonteCarlo.ush:58-63`) with Random = 0: E1 = frac(Index/NumSamples),
// E2 = reversebits(Index) * 2^-32.
vec2 AtmosphereIblHammersley(uint Index, uint NumSamples)
{
  float E1 = fract(float(Index) / float(NumSamples));
  float E2 = float(bitfieldReverse(Index)) * 2.3283064365386963e-10;
  return vec2(E1, E2);
}

// UE `ImportanceSampleGGX` (`MonteCarlo.ush:347-363`): the second argument is alpha^2 (Pow4(Roughness)).
vec3 AtmosphereIblImportanceSampleGGX(vec2 E, float A2)
{
  float Phi = 2.0 * KATM_PI * E.x;
  float CosTheta = sqrt(max((1.0 - E.y) / max(1.0 + (A2 - 1.0) * E.y, 1.0e-6), 0.0));
  float SinTheta = sqrt(max(1.0 - CosTheta * CosTheta, 0.0));
  return vec3(SinTheta * cos(Phi), SinTheta * sin(Phi), CosTheta);
}

// UE `CosineSampleHemisphere` (`MonteCarlo.ush:248-261`): PDF = NoL / PI.
vec3 AtmosphereIblCosineSampleHemisphere(vec2 E)
{
  float Phi = 2.0 * KATM_PI * E.x;
  float CosTheta = sqrt(clamp(E.y, 0.0, 1.0));
  float SinTheta = sqrt(max(1.0 - CosTheta * CosTheta, 0.0));
  return vec3(SinTheta * cos(Phi), SinTheta * sin(Phi), CosTheta);
}

// UE `GetTangentBasis` (Duff et al. 2017, `MonteCarlo.ush:11-23`): the `Sign` trick already makes
// |Sign + z| >= 1 for a unit vector; the explicit `abs(z + 1)` fallback is the guard the task plan
// asks for, and it is chosen to match the Duff basis at the exact `(0, 0, -1)` limit so the frame is
// continuous there.
mat3 AtmosphereIblTangentBasis(vec3 TangentZ)
{
  if (abs(TangentZ.z + 1.0) < 1.0e-5)
  {
    return mat3(vec3(1.0, 0.0, 0.0), vec3(0.0, -1.0, 0.0), TangentZ);
  }
  float Sign = TangentZ.z >= 0.0 ? 1.0 : -1.0;
  float A = -1.0 / (Sign + TangentZ.z);
  float B = TangentZ.x * TangentZ.y * A;
  vec3 TangentX = vec3(1.0 + Sign * A * TangentZ.x * TangentZ.x, Sign * B, -Sign * TangentZ.x);
  vec3 TangentY = vec3(B, Sign + A * TangentZ.y * TangentZ.y, -TangentZ.y);
  return mat3(TangentX, TangentY, TangentZ);
}

int AtmosphereIblMipFromSize(int BaseSize, int MipSize)
{
  return int(log2(float(BaseSize)) + 0.5) - int(log2(float(MipSize)) + 0.5);
}

void main()
{
  ivec3 Coord = ivec3(gl_GlobalInvocationID);
  ivec3 DstSize = imageSize(uDstCubeMip);
  if (Coord.x >= DstSize.x || Coord.y >= DstSize.y || Coord.z >= 6)
  {
    return;
  }

  int CubeWidth = textureSize(uSourceCube, 0).x;
  int NumMips = int(log2(float(CubeWidth)) + 0.5) + 1;
  int MipIndex = AtmosphereIblMipFromSize(CubeWidth, DstSize.x);
  int CubemapMaxMip = NumMips - 1;

  vec2 ScaledUv = ((vec2(Coord.xy) + 0.5) / vec2(DstSize.xy)) * 2.0 - 1.0;
  vec3 N = AtmosphereIblCubeDirection(Coord.z, ScaledUv);
  mat3 TangentToWorld = AtmosphereIblTangentBasis(N);

  // UE `FilterCS` (`ReflectionEnvironmentShaders.usf:541-654`).
  float Roughness = exp2((KIblCaptureRoughestMip - float(CubemapMaxMip - 1 - MipIndex))
    / KIblCaptureRoughnessMipScale);

  vec3 OutColor;
  if (Roughness < 0.01)
  {
    // UE: direct fetch of mip 0, then `-min(-OutColor, 0)`.
    OutColor = textureLod(uSourceCube, N, 0.0).rgb;
  }
  else
  {
    // UE: `Roughness < 0.1 ? 32 : 64` samples on the desktop path.
    uint NumSamples = Roughness < 0.1 ? 32u : 64u;
    float SolidAngleTexel = 4.0 * KATM_PI / float(6.0 * CubeWidth * CubeWidth) * 2.0;
    vec3 FilteredColor = vec3(0.0);
    if (Roughness > 0.99)
    {
      // GGX is constant at Roughness = 1: switch to the cosine hemisphere with PDF = NoL / PI.
      for (uint Index = 0u; Index < NumSamples; ++Index)
      {
        vec2 E = AtmosphereIblHammersley(Index, NumSamples);
        vec3 L = AtmosphereIblCosineSampleHemisphere(E);
        float NoL = L.z;
        float PDF = max(NoL / KATM_PI, 1.0e-6);
        float SolidAngleSample = 1.0 / (float(NumSamples) * PDF);
        float Mip = clamp(0.5 * log2(SolidAngleSample / SolidAngleTexel), 0.0,
          float(CubemapMaxMip));
        vec3 LWorld = TangentToWorld * L;
        FilteredColor += textureLod(uSourceCube, LWorld, Mip).rgb;
      }
      OutColor = FilteredColor / float(NumSamples);
    }
    else
    {
      float Weight = 0.0;
      for (uint Index = 0u; Index < NumSamples; ++Index)
      {
        vec2 E = AtmosphereIblHammersley(Index, NumSamples);
        // UE: `E.y *= 0.995` -- avoid the polar singularity of ImportanceSampleGGX.
        E.y *= 0.995;

        vec3 H = AtmosphereIblImportanceSampleGGX(E, AtmosphereIblPow4(Roughness));
        // H and L are in the tangent frame whose +Z is the surface normal.
        vec3 L = 2.0 * H.z * H - vec3(0.0, 0.0, 1.0);
        float NoL = L.z;
        float NoH = H.z;
        if (NoL > 0.0)
        {
          // UE: `PDF = D_GGX(Pow4(Roughness), NoH) * 0.25`, filtered importance sampling mip.
          float PDF = AtmosphereIblD_GGX(AtmosphereIblPow4(Roughness), NoH) * 0.25;
          float SolidAngleSample = 1.0 / (float(NumSamples) * max(PDF, 1.0e-8));
          float Mip = clamp(0.5 * log2(SolidAngleSample / SolidAngleTexel), 0.0,
            float(CubemapMaxMip));
          vec3 LWorld = TangentToWorld * L;
          FilteredColor += textureLod(uSourceCube, LWorld, Mip).rgb * NoL;
          Weight += NoL;
        }
      }
      // UE divides by `Weight`; the guard turns the only non-finite corner (a degenerate weight of
      // zero) into the centre fetch instead of a 0/0 NaN that would poison the cubemap's mips.
      if (Weight > 1.0e-6)
      {
        OutColor = FilteredColor / Weight;
      }
      else
      {
        OutColor = textureLod(uSourceCube, N, 0.0).rgb;
      }
    }
  }

  if (any(isnan(OutColor)) || any(isinf(OutColor)))
  {
    OutColor = vec3(0.0);
  }
  OutColor = max(OutColor, vec3(0.0));
  imageStore(uDstCubeMip, Coord, vec4(OutColor, 1.0));
}
