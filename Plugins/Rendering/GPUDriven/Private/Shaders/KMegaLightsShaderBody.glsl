
layout(local_size_x = 64) in;

// 64 B: `FClusteredLightGpu` (`WorldPositionInvRadius` / `ColorFalloff` / `DirectionCosOuter` / `Meta`).
// `Meta.w` is the bit-cast AUTHOR `SourceRadius` in metres (`0` = a true point light).
struct MegaLight
{
  vec4  WorldPositionInvRadius;
  vec4  ColorFalloff;
  vec4  DirectionCosOuter;
  uvec4 Meta;
};

layout(set = 0, binding = 12) readonly buffer MegaLightTable { MegaLight uLights[]; };
// GENERATED: `Shaders/Blocks/MegaReservoirTable.block` (`std430` buffer, literal `binding 13`, the 32 B
// `MegaLightsReservoir` record the sampling snippet defines). `BuildMegaLightsShader` splices it at this
// marker, exactly where the hand-written declaration used to sit.
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 14) writeonly buffer MegaRadianceTable { vec4 uRadiance[]; };
// GENERATED: `Shaders/Blocks/MegaCounterTable.block` (`std430` buffer, literal `binding 15`, one
// runtime-sized word array whose slots are `EMegaLightsCounterType`'s).
//@MAHO_UBO_BLOCK@
#ifdef GD_MEGALIGHTS_REUSE
layout(set = 0, binding = 16) readonly buffer MegaSourceTable { MegaLightsReservoir uSource[]; };
#endif

// GENERATED: `Shaders/Blocks/MegaLightsPush.block` (112 B: five `vec4` + two `uvec4`) -- ONE range for
// BOTH phases (`GD_MEGALIGHTS_PHASE` selects the body), pushed once per dispatch from
// `FGPUDrivenMegaLightsPush`. A thirteenth word would exceed Vulkan's guaranteed 128 B, which is
// exactly the boundary the generated `KMegaLightsPushBlockBytes` protects.
//@MAHO_UBO_BLOCK@

// ── Counter slots (`EMegaLightsCounterType`) ────────────────────────────────────────────────────────
#define KD_COUNTER_PIXELS       0u
#define KD_COUNTER_CANDIDATES   1u
#define KD_COUNTER_VALID        2u
#define KD_COUNTER_MISS         3u
#define KD_COUNTER_CHECKSUM     4u
#define KD_COUNTER_MERGES       5u
#define KD_COUNTER_MAX_SAMPLES  6u

// ── The deterministic sampler: INTEGER-ONLY, the literal twin of `MegaLights.h` ─────────────────────
//
// Every operation below wraps modulo 2^32 on both a CPU and a GPU, so the CPU reference and this kernel draw
// the SAME candidate lights for the same pixel. A `fract`/`sin` sampler could not promise that (a GPU may fuse
// a multiply-add), and that promise is what lets the acceptance suite diff the two selections.
uint KDMegaLightsHash(uint Value)
{
  Value ^= Value >> 16u;
  Value *= 0x7FEB352Du;
  Value ^= Value >> 15u;
  Value *= 0x846CA68Bu;
  Value ^= Value >> 16u;
  return Value;
}

uint KDMegaLightsPixelSeed(uint X, uint Y, uint FrameIndex, uint Seed)
{
  uint H = KDMegaLightsHash(Seed ^ (X * 0x9E3779B9u));
  H = KDMegaLightsHash(H ^ (Y * 0x85EBCA6Bu));
  H = KDMegaLightsHash(H ^ ((FrameIndex + 1u) * 0xC2B2AE35u));
  return H;
}

// Jimenez's interleaved gradient noise in 16.16 fixed point: the two gradient constants are `4398/65536` and
// `383/65536`, the fraction is the low 16 bits of the dot product and the outer constant is taken modulo 1
// (`0.9829189` in 1/256 units, `251`). IGN's STRUCTURE, bit-reproducibly: see `MegaLights.h` for why the float
// expression is deliberately not used.
uint KDMegaLightsGradientNoise(uint X, uint Y)
{
  const uint Dot = ((X * 4398u) + (Y * 383u)) & 0xFFFFu;
  return ((Dot * 251u) >> 8u) & 0xFFFFu;
}

uint KDMegaLightsRadicalInverse(uint Bits)
{
  uint V = Bits;
  V = ((V & 0x55555555u) << 1u) | ((V & 0xAAAAAAAAu) >> 1u);
  V = ((V & 0x33333333u) << 2u) | ((V & 0xCCCCCCCCu) >> 2u);
  V = ((V & 0x0F0F0F0Fu) << 4u) | ((V & 0xF0F0F0F0u) >> 4u);
  V = ((V & 0x00FF00FFu) << 8u) | ((V & 0xFF00FF00u) >> 8u);
  return (V << 16u) | (V >> 16u);
}

uint KDMegaLightsStratifiedBits(uint Seed, uint GradientNoise, uint Tap)
{
  const uint Scrambled = (Tap ^ (Seed & 0xFFFFu)) & 0xFFFFu;
  return KDMegaLightsRadicalInverse(Scrambled) ^ (((GradientNoise * 251u) & 0xFFFFu) << 16u);
}

uint KDMegaLightsCandidateIndex(uint Seed, uint Tap, uint LightCount)
{
  if (LightCount == 0u)
  {
    return KD_MEGALIGHTS_INVALID;
  }
  return KDMegaLightsHash(Seed ^ (Tap * 0x9E3779B9u) ^ 0x2545F491u) % LightCount;
}

float KDMegaLightsSelection(uint Seed, uint GradientNoise, uint Tap)
{
  return float(KDMegaLightsHash(Seed ^ (Tap * 0x85EBCA6Bu) ^ (GradientNoise * 0x9E3779B9u)
    ^ 0x27220A95u) >> 8u) * (1.0 / 16777216.0);
}

// The eight compass directions of the neighbour search (`KMegaLightsSpiralDirections`).
const ivec2 KDMegaLightsSpiral[8] = ivec2[8](
  ivec2(1, 0), ivec2(-1, 0), ivec2(0, 1), ivec2(0, -1),
  ivec2(1, 1), ivec2(-1, 1), ivec2(1, -1), ivec2(-1, -1));

// ── The light model: the literal twin of `EvaluateMegaLightRadiance` ───────────────────────────────
//
// No emitter-radius constant lives here: the radius is the AUTHOR's, packed in the record's `Meta.w`
// (`FClusteredLightGpu::GetSourceRadius`) exactly as the opaque arm and the SurfaceCache gather read it.
//
// The distance falloff is UE's capsule integral (`IntegrateLight`, `CapsuleLightIntegrate.ush:14-35`), i.e.
// `1 / (d^2 + 1)` for a point light -- `Capsule.DistBiasSqr = 1` at `DeferredLightingCommon.ush:320`, whose
// `:512` comment reads "Sphere falloff (technically just 1/d2 but this avoids inf)". The radius is NOT in
// that denominator; its only role is `SphereHorizonCosWrap` (`CapsuleLight.ush:95-128`, called from
// `CapsuleLightIntegrate.ush:65-70`).
//
// The formulas themselves are NOT restated here: this kernel's source appends `KCapsuleLightCommonGlsl`
// (`GPUDrivenShaders.h`), the same literal the opaque fragment stage and the decal stage compile, so all
// three arms evaluate one `GDCapsuleTerms` / `GDSphereHorizonCosWrap` / `GDLineIrradianceFalloff`.

vec3 KDMegaLightRadiance(MegaLight Light, vec3 WorldPos, vec3 N, out float OutNoL)
{
  OutNoL = 0.0;
  const uint LightType = Light.Meta.x;
  if (LightType > 2u)
  {
    return vec3(0.0);
  }
  const vec3  ToLight   = Light.WorldPositionInvRadius.xyz - WorldPos;
  const float InvRadius = Light.WorldPositionInvRadius.w;
  if (InvRadius > 0.0 && dot(ToLight, ToLight) * InvRadius * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const float Distance = length(ToLight);
  if (InvRadius > 0.0 && Distance * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const vec3 L = (Distance > 1.0e-5) ? (ToLight / Distance) : vec3(0.0, 1.0, 0.0);
  float Cone = 1.0;
  if (LightType == 2u)
  {
    const vec3  Axis      = normalize(Light.DirectionCosOuter.xyz);
    const float CosAngle  = dot(-L, Axis);
    const float CosOuter  = Light.DirectionCosOuter.w;
    const float InvRamp   = uintBitsToFloat(Light.Meta.z);
    Cone = clamp((CosAngle - CosOuter) * InvRamp, 0.0, 1.0);
    Cone *= Cone;
    if (Cone <= 0.0)
    {
      return vec3(0.0);
    }
  }
  // `IntegrateLight` / `CreateCapsuleIntegrateContext` (`CapsuleLightIntegrate.ush:14-35` / `:51-73`), via the
  // shared `GDCapsuleTerms` this kernel's source appends. The `SourceRadius` word is the author's, but it only
  // widens the TERMINATOR (`:65-70`); it never moves the denominator, so a lamp's energy does not drift when
  // the level re-authors its fixture size.
  float Attenuation = 0.0;
  GDCapsuleTerms(N, ToLight, KGDCapsuleLength, Light.DirectionCosOuter.xyz, uintBitsToFloat(Light.Meta.w),
    Attenuation, OutNoL);
  if (!(OutNoL > 0.0))
  {
    // `NoL = saturate(NoL)` (`CapsuleLightIntegrate.ush:72`).
    return vec3(0.0);
  }
  if (InvRadius > 0.0)
  {
    const float Ratio01 = Distance * InvRadius;
    const float Ratio4  = Ratio01 * Ratio01 * Ratio01 * Ratio01;
    const float Ratio   = clamp(1.0 - Ratio4, 0.0, 1.0);
    Attenuation *= Ratio * Ratio;
  }
  return Light.ColorFalloff.rgb * (Attenuation * Cone);
}

vec3 KDMegaLightContribution(MegaLight Light, vec3 WorldPos, vec3 N, vec3 V, vec3 BaseColor,
                             float Roughness, float Metalness)
{
  float NoL = 0.0;
  const vec3 Radiance = KDMegaLightRadiance(Light, WorldPos, N, NoL);
  if (dot(Radiance, Radiance) <= 0.0)
  {
    return vec3(0.0);
  }
  // `KDEvaluateUnifiedBrdfTerms` consumes a UNIT light vector (it takes `dot(N, L)` and `normalize(V + L)`
  // without re-normalising L, exactly like the CPU twin `EvaluateUnifiedBrdfTerms` which calls
  // `Light.Normalized()`). Handing it the raw `ToLight` scales `NoL` by the distance and rotates the
  // half-vector, which is what made the device reconstruct ~1.6x the CPU's radiance. Keep this normalize.
  const vec3 ToLight = Light.WorldPositionInvRadius.xyz - WorldPos;
  const float ToLightLengthSq = dot(ToLight, ToLight);
  const vec3 L = (ToLightLengthSq > 1.0e-12) ? (ToLight * inversesqrt(ToLightLengthSq)) : vec3(0.0, 1.0, 0.0);
  // `NoL` rides BESIDE the direction, exactly like UE's `IntegrateBxDF(..., Context.L, Context.Falloff,
  // Context.NoL, ...)` (`CapsuleLightIntegrate.ush:122`): it is the capsule integral's cosine with the
  // sphere terminator applied, which `dot(N, L)` cannot reproduce.
  return KDEvaluateUnifiedBrdf(BaseColor, Roughness, Metalness, N, V, L, NoL, Radiance);
}

// ── The shared shading-point reconstruction ────────────────────────────────────────────────────────
void KDMegaLightsShadingPoint(uint X, uint Y, out vec3 WorldPos, out vec3 Normal, out vec3 View)
{
  WorldPos = uPush.uPlaneOrigin.xyz + (uPush.uPlaneStepU.xyz * float(X))
    + (uPush.uPlaneStepV.xyz * float(Y));
  Normal = normalize(uPush.uShadingNormal.xyz);
  const vec3 ToCamera = uPush.uCameraPos.xyz - WorldPos;
  View = (dot(ToCamera, ToCamera) > 1.0e-8) ? normalize(ToCamera) : Normal;
}

void main()
{
  const uint Width  = uPush.uParams.x;
  const uint Height = uPush.uParams.y;
  const uint Pixel  = gl_GlobalInvocationID.x;
  if (Width == 0u || Height == 0u || Pixel >= Width * Height)
  {
    return;
  }
  const uint X = Pixel % Width;
  const uint Y = Pixel / Width;

  const float Roughness = max(uPush.uPlaneOrigin.w, 0.04);
  const float Metalness = clamp(uPush.uPlaneStepU.w, 0.0, 1.0);
  const uint  LightCount = uPush.uParams.z;
  const uint  Seed = KDMegaLightsPixelSeed(X, Y, uPush.uParams2.x, uPush.uParams2.z);
  const uint  Gradient = KDMegaLightsGradientNoise(X, Y);

  vec3 WorldPos;
  vec3 Normal;
  vec3 View;
  KDMegaLightsShadingPoint(X, Y, WorldPos, Normal, View);

  MegaLightsReservoir Reservoir;
  Reservoir.LightIndex      = KD_MEGALIGHTS_INVALID;
  Reservoir.SampleCount     = 0u;
  Reservoir.WeightSum       = 0.0;
  Reservoir.FinalWeight     = 0.0;
  Reservoir.PHat            = 0.0;
  Reservoir.CandidateWeight = 0.0;
  Reservoir.Estimate        = 0.0;
  Reservoir.Flags           = KD_MEGALIGHTS_MISS;

  vec3  Selected = vec3(0.0);
  float SelectedPHat = 0.0;
  uint  Merges = 0u;

#if GD_MEGALIGHTS_PHASE == 0
  // ── PHASE 1: the candidate loop (exactly `K` invocations of the light model, never more) ────────
  const uint Candidates = min(uPush.uParams.w, KD_MEGALIGHTS_CANDIDATE_CEILING);
  const float Proposal = 1.0 / float(max(LightCount, 1u));
  float WeightSum = 0.0;
  if (LightCount > 0u)
  {
    for (uint Tap = 0u; Tap < Candidates; ++Tap)
    {
      const uint LightIndex = KDMegaLightsCandidateIndex(Seed, Tap, LightCount);
      const vec3 Contribution = KDMegaLightContribution(uLights[LightIndex], WorldPos, Normal, View,
        vec3(1.0), Roughness, Metalness);
      const float Target = dot(Contribution, vec3(0.2126, 0.7152, 0.0722));
      atomicAdd(uCounters[KD_COUNTER_CANDIDATES], 1u);
      Reservoir.SampleCount += 1u;
      if (!(Target > 1.0e-9))
      {
        continue;
      }
      const float Weight = Target / Proposal;
      WeightSum += Weight;
      const float Selection = KDMegaLightsSelection(Seed, Gradient, Tap);
      if (Selection * WeightSum < Weight)
      {
        Reservoir.LightIndex      = LightIndex;
        Reservoir.CandidateWeight = Weight;
        SelectedPHat              = Target;
        Selected                  = Contribution;
      }
    }
  }
  Reservoir.WeightSum = WeightSum;
  Reservoir.PHat      = SelectedPHat;
#else
  // ── PHASE 2: merge the pixel's own reservoir with its neighbours (the ReSTIR rule) ──────────────
  const uint SpatialSamples = clamp(uPush.uParams2.w, 1u, 16u);
  const int  Radius = max(int(uPush.uParams2.y), 1);
  float WeightSum = 0.0;
  uint  Samples = 0u;
  if (LightCount > 0u)
  {
    for (uint Slot = 0u; Slot < SpatialSamples; ++Slot)
    {
      int SourceX = int(X);
      int SourceY = int(Y);
      if (Slot > 0u)
      {
        const uint Tap  = Slot - 1u;
        const uint Bits = KDMegaLightsStratifiedBits(Seed, Gradient, Tap);
        const int  Step = Radius * int((Bits % 3u) + 1u);
        const ivec2 Direction = KDMegaLightsSpiral[(Bits >> 8u) & 7u];
        SourceX += Direction.x * Step;
        SourceY += Direction.y * Step;
      }
      if (SourceX < 0 || SourceY < 0 || SourceX >= int(Width) || SourceY >= int(Height))
      {
        continue;
      }
      const uint SourceIndex = uint(SourceY) * Width + uint(SourceX);
      const MegaLightsReservoir Source = uSource[SourceIndex];
      if (!MegaLightsReservoirIsValid(Source) || Source.LightIndex >= LightCount
          || !(Source.FinalWeight > 0.0))
      {
        continue;
      }
      const vec3 Contribution = KDMegaLightContribution(uLights[Source.LightIndex], WorldPos, Normal,
        View, vec3(1.0), Roughness, Metalness);
      const float Target = dot(Contribution, vec3(0.2126, 0.7152, 0.0722));
      if (!(Target > 1.0e-9))
      {
        continue;
      }
      const float MergeWeight = Target * Source.FinalWeight * float(Source.SampleCount);
      if (!(MergeWeight > 0.0))
      {
        continue;
      }
      WeightSum += MergeWeight;
      Samples += Source.SampleCount;
      const float Selection = KDMegaLightsSelection(Seed, Gradient, Slot);
      if (Selection * WeightSum < MergeWeight)
      {
        Reservoir.LightIndex      = Source.LightIndex;
        Reservoir.CandidateWeight = MergeWeight;
        SelectedPHat              = Target;
        Selected                  = Contribution;
      }
      if (Slot > 0u)
      {
        ++Merges;
      }
    }
  }
  Reservoir.SampleCount = Samples;
  Reservoir.WeightSum   = WeightSum;
  Reservoir.PHat        = SelectedPHat;
#endif

  vec3 Radiance = vec3(0.0);
  if (Reservoir.LightIndex != KD_MEGALIGHTS_INVALID && SelectedPHat > 0.0 && WeightSum > 0.0
      && Reservoir.SampleCount > 0u)
  {
    // `W = (1 / p_hat) * (w_sum / M)`, then `L = f(x_sel) * W` — the unbiased reconstruction.
    Reservoir.FinalWeight = (1.0 / SelectedPHat) * (WeightSum / float(Reservoir.SampleCount));
    Reservoir.Flags       = KD_MEGALIGHTS_VALID | ((Merges > 0u) ? KD_MEGALIGHTS_REUSED : 0u);
    Radiance              = Selected * Reservoir.FinalWeight;
    Reservoir.Estimate    = dot(Radiance, vec3(0.2126, 0.7152, 0.0722));
  }

  uReservoirs[Pixel] = Reservoir;
  uRadiance[Pixel]   = vec4(Radiance, Reservoir.Estimate);

  atomicAdd(uCounters[KD_COUNTER_PIXELS], 1u);
  // The largest `SampleCount` any reservoir reached: a plain `atomicMax` (an `atomicAdd` here would report the
  // SUM of every reservoir's sample count, which is a different — and useless — number).
  atomicMax(uCounters[KD_COUNTER_MAX_SAMPLES], Reservoir.SampleCount);
  if (MegaLightsReservoirIsValid(Reservoir))
  {
    atomicAdd(uCounters[KD_COUNTER_VALID], 1u);
    atomicAdd(uCounters[KD_COUNTER_CHECKSUM], Reservoir.LightIndex);
    atomicAdd(uCounters[KD_COUNTER_MERGES], Merges);
  }
  else
  {
    atomicAdd(uCounters[KD_COUNTER_MISS], 1u);
  }
}
