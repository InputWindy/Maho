
#define KD_BRDF_PI          3.14159265359
#define KD_BRDF_MU_FLOOR    0.115
#define KD_BRDF_ROUGH_FLOOR 0.04
#define KD_BRDF_MU_ORIGIN   0.5823369
#define KD_BRDF_MU_SCALE    2.3958879
#define KD_BRDF_ROUGH_SCALE 1.0416666

// The GGX single-scatter directional-albedo fit, row-major [i * 7 + j] (i = mu^(i/4), j = roughness^j).
const float KDBrdfAlbedoCoef[28] = float[28](
  9.928526e-01, -5.356076e-01, -1.245853e+01, 6.316017e+01, -1.163833e+02, 9.489329e+01, -2.892851e+01,
  -3.221583e-02, 5.414014e+00, -6.364810e+00, -8.806092e+01, 2.638433e+02, -2.691116e+02, 9.382571e+01,
  1.058979e-01, -1.174569e+01, 7.760109e+01, -1.333640e+02, 2.557841e+01, 9.890849e+01, -5.707899e+01,
  -6.690795e-02, 6.931365e+00, -5.979004e+01, 1.638439e+02, -1.897573e+02, 9.251914e+01, -1.363241e+01);

float KDBrdfPow5(float Value)
{
  const float X  = 1.0 - Value;
  const float X2 = X * X;
  return X2 * X2 * X;
}

// GGX / Trowbridge-Reitz. `A2` is Pow4(roughness), NOT roughness squared.
float KDBrdfGgxDistribution(float A2, float NoH)
{
  const float SafeA2  = max(A2, 1.0e-6);
  const float SafeNoH = clamp(NoH, 0.0, 0.9999);
  const float D = (SafeNoH * SafeA2 - SafeNoH) * SafeNoH + 1.0;
  return SafeA2 / (KD_BRDF_PI * D * D);
}

// Smith height-correlated visibility, joint approximation (already `G / (4 NoV NoL)`).
float KDBrdfSmithJoint(float A2, float NoV, float NoL)
{
  const float A = sqrt(max(A2, 1.0e-8));
  const float V = NoL * (NoV * (1.0 - A) + A);
  const float L = NoV * (NoL * (1.0 - A) + A);
  return 0.5 / max(V + L, 1.0e-9);
}

vec3 KDBrdfSchlick(vec3 F0, float VoH)
{
  const float Fc = KDBrdfPow5(VoH);
  return F0 + (vec3(1.0) - F0) * Fc;
}

// The GGX single-scatter DIRECTIONAL ALBEDO `E(NoV, roughness)`: the fraction of a uniform white environment
// the single-scatter lobe reflects. Horner in both variables, exactly the order `UnifiedBrdf.h` evaluates.
float KDBrdfGgxDirectionalAlbedo(float NoV, float Roughness)
{
  const float Mu = clamp(NoV, KD_BRDF_MU_FLOOR, 1.0);
  const float R  = clamp(Roughness, KD_BRDF_ROUGH_FLOOR, 1.0);
  const float U  = sqrt(sqrt(Mu));
  const float A  = (U - KD_BRDF_MU_ORIGIN) * KD_BRDF_MU_SCALE;
  const float B  = (R - KD_BRDF_ROUGH_FLOOR) * KD_BRDF_ROUGH_SCALE;

  float Result = 0.0;
  float APower = 1.0;
  for (int I = 0; I < 4; ++I)
  {
    float Row = 0.0;
    for (int J = 6; J >= 0; --J)
    {
      Row = Row * B + KDBrdfAlbedoCoef[I * 7 + J];
    }
    Result += APower * Row;
    APower *= A;
  }
  return clamp(Result, 0.0, 1.0);
}

// `W = 1 + F0 (1 - E) / E` (Turquin 2019 / UE `ShadingEnergyConservationTemplate.ush:57`).
vec3 KDBrdfMultiScatterWeight(vec3 F0, float Albedo)
{
  const float SafeE = max(Albedo, 1.0e-6);
  return vec3(1.0) + F0 * ((1.0 - SafeE) / SafeE);
}

// UE's analytic split-sum fit `EnvBRDFApprox` (`BRDF.ush:583-637`): `(A, B)` scale `F0` and `(F90 - F0)`.
// `B` is what the ENERGY SPLIT needs: a dielectric's specular albedo is `A F0 + B (1 - F0)`, and the second
// term is the whole answer at a grazing view of a rough surface.
void KDBrdfEnvBrdfApprox(float Roughness, float NoV, out float OutA, out float OutB)
{
  const float R  = clamp(Roughness, 0.001, 1.0);
  const float Mu = clamp(NoV, 0.0, 1.0);
  const float Rx = R * -1.0 + 1.0;
  const float Ry = R * -0.0275 + 0.0425;
  const float Rz = R * -0.572 + 1.04;
  const float Rw = R * 0.022 - 0.04;
  const float A004 = min(Rx * Rx, exp2(-9.28 * Mu)) * Rx + Ry;
  OutA = -1.04 * A004 + Rz;
  OutB = 1.04 * A004 + Rw;
}

// The EXACT directional albedo of Burley's lobe (see `UnifiedBrdf.h` for the closed-form derivation and the
// Beta-function moments it is built from).
float KDBrdfBurleyAlbedo(float NoV, float Roughness)
{
  const float Mu   = clamp(NoV, 0.0, 1.0);
  const float R    = clamp(Roughness, 0.0, 1.0);
  const float Qv   = KDBrdfPow5(Mu);
  const float Half = R - 0.5;
  const float Mu2  = Mu * Mu;
  const float LinearTerm     = (Half / 21.0) + (R * Mu / 84.0);
  const float DerivativeTerm = Half + (R * 2.0 * Mu / 3.0);
  const float ProductTerm    = (Half * Half) / 21.0 + (2.0 * Half * R * Mu) / 84.0
    + R * R * ((Mu2 / 84.0) + ((1.0 - Mu2) * 0.5 * (11.0 / 252.0)));
  return max(1.0 + LinearTerm + Qv * (DerivativeTerm + ProductTerm), 1.0e-3);
}

// UE `Diffuse_Burley` (`BRDF.ush:183-189`), verbatim: `(1 / pi) FdV FdL`.
float KDBrdfBurleyLobe(float NoV, float NoL, float VoH, float Roughness)
{
  const float Fd90 = 0.5 + 2.0 * VoH * VoH * Roughness;
  const float FdV  = 1.0 + (Fd90 - 1.0) * KDBrdfPow5(NoV);
  const float FdL  = 1.0 + (Fd90 - 1.0) * KDBrdfPow5(NoL);
  return (FdV * FdL) / KD_BRDF_PI;
}

struct KDUnifiedBrdfTerms
{
  vec3  Diffuse;             // `f_d * NoL`
  vec3  Specular;            // `f_s * NoL`, multi-scatter compensated
  float NdotL;
  float DirectionalAlbedo;   // E
  float MultiScatterWeight;  // W (the scalar used for the diffuse budget)
  float DiffusePreservation; // `saturate(1 - luminance(E * F0))`
};

KDUnifiedBrdfTerms KDEvaluateUnifiedBrdfTerms(vec3 BaseColor, float Roughness, float Metalness,
                                             vec3 N, vec3 V, vec3 L, float NoL)
{
  KDUnifiedBrdfTerms Terms;
  Terms.Diffuse             = vec3(0.0);
  Terms.Specular            = vec3(0.0);
  Terms.NdotL               = 0.0;
  Terms.DirectionalAlbedo   = 0.0;
  Terms.MultiScatterWeight  = 1.0;
  Terms.DiffusePreservation = 1.0;

  // `NoL` is an INPUT, not `dot(N, L)`: UE hands `Context.NoL` to `IntegrateBxDF` separately from
  // `Context.L` (`CapsuleLightIntegrate.ush:122`), and for a light with a `SourceRadius` it carries
  // `SphereHorizonCosWrap` (`CapsuleLight.ush:95-128`) instead of the geometric cosine. Deriving it here
  // would throw the sphere terminator away.
  Terms.NdotL = max(NoL, 0.0);
  if (!(Terms.NdotL > 0.0))
  {
    return Terms;
  }

  const float NoV  = clamp(dot(N, V), 0.0, 1.0);
  const vec3  H    = normalize(V + L);
  const float NoH  = clamp(dot(N, H), 0.0, 1.0);
  const float VoH  = clamp(dot(V, H), 0.0, 1.0);
  const float R    = clamp(Roughness, KD_BRDF_ROUGH_FLOOR, 1.0);
  const float M    = clamp(Metalness, 0.0, 1.0);
  const float A2   = R * R * R * R;
  const vec3  F0   = mix(vec3(0.04), BaseColor, M);
  const vec3  F    = KDBrdfSchlick(F0, VoH);

  const float D      = KDBrdfGgxDistribution(A2, NoH);
  const float Vis    = KDBrdfSmithJoint(A2, NoV, Terms.NdotL);
  const float Albedo = KDBrdfGgxDirectionalAlbedo(NoV, R);
  // The scalar `W` the diffuse budget uses: `1 + luminance(F0) (1 - E) / E`. (Luminance is linear, so this is
  // exactly `luminance(KDBrdfMultiScatterWeight(F0, E))`, and it is the value `UnifiedBrdf.h` computes.)
  const float W      = 1.0 + dot(F0, vec3(0.2126, 0.7152, 0.0722)) * ((1.0 - Albedo) / Albedo);
  Terms.DirectionalAlbedo  = Albedo;
  Terms.MultiScatterWeight = W;

  const float SingleLobe = D * Vis * Terms.NdotL;
  Terms.Specular = F * (SingleLobe * W);

  const vec3  SpecularAlbedo       = clamp(Albedo * F0, vec3(0.0), vec3(1.0));
  // The F90 term UE's split-sum carries: `A F0 + B (1 - F0)` is the specular albedo, and budgeting without
  // the second term is exactly what lets a grazing dielectric radiate more than it receives.
  float EnvA = 0.0;
  float EnvB = 0.0;
  KDBrdfEnvBrdfApprox(R, NoV, EnvA, EnvB);
  const vec3  FullSpecularAlbedo   = clamp(SpecularAlbedo + EnvB * (vec3(1.0) - F0), vec3(0.0), vec3(1.0));
  Terms.DiffusePreservation        = clamp(1.0 - dot(FullSpecularAlbedo, vec3(0.2126, 0.7152, 0.0722)),
                                           0.0, 1.0);
  const float BurleyAlbedo         = KDBrdfBurleyAlbedo(NoV, R);
  const float BurleyLobe           = KDBrdfBurleyLobe(NoV, Terms.NdotL, VoH, R);
  const float DiffuseWeight        = (1.0 - M) * Terms.DiffusePreservation * Terms.NdotL
    * (BurleyLobe / BurleyAlbedo);
  Terms.Diffuse = BaseColor * DiffuseWeight;
  return Terms;
}

vec3 KDEvaluateUnifiedBrdf(vec3 BaseColor, float Roughness, float Metalness, vec3 N, vec3 V, vec3 L,
                           float NoL, vec3 IncidentRadiance)
{
  const KDUnifiedBrdfTerms Terms = KDEvaluateUnifiedBrdfTerms(BaseColor, Roughness, Metalness, N, V, L,
    NoL);
  return (Terms.Diffuse + Terms.Specular) * IncidentRadiance;
}

// The caller whose cosine IS its geometric `dot(N, L)` (the sun, a true point light): the pre-capsule-port
// shape, preserved so an un-sized light is bit-identical to it.
vec3 KDEvaluateUnifiedBrdf(vec3 BaseColor, float Roughness, float Metalness, vec3 N, vec3 V, vec3 L,
                           vec3 IncidentRadiance)
{
  return KDEvaluateUnifiedBrdf(BaseColor, Roughness, Metalness, N, V, L, max(dot(N, L), 0.0),
    IncidentRadiance);
}

KDUnifiedBrdfTerms KDEvaluateUnifiedBrdfTerms(vec3 BaseColor, float Roughness, float Metalness,
                                             vec3 N, vec3 V, vec3 L)
{
  return KDEvaluateUnifiedBrdfTerms(BaseColor, Roughness, Metalness, N, V, L, max(dot(N, L), 0.0));
}
