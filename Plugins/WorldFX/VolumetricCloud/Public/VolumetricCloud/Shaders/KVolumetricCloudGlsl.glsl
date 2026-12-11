// Maho VolumetricCloud: Perlin-Worley shell + Beer-Powder + dual-lobe HG (from <VolumetricCloud/IVolumetricCloud.h>)
// The uniform block mirrors `Maho::FCloudGpuFrame` field for field (std140, 400 bytes) because it is
// GENERATED from `Public/VolumetricCloud/Shaders/Blocks/CloudFrame.block`: ONE std140 pass emits both
// the `offsetof` numbers `IVolumetricCloud.h` pins the CPU mirror with and the `KCloudFrameBlockGlsl`
// text `BuildVolumetricCloudGlsl` splices at the marker below. The declaration's POSITION is
// load-bearing (file scope, before every function that reads `uCloud`), which is why the marker sits
// exactly where the hand-written `layout(set = 0, binding = 0) uniform CloudFrame { ... } uCloud;` was.
const float KCloudPiGLSL       = 3.14159265359;
const uint  KCloudBayerTilesGLSL = 16u;

//@MAHO_UBO_BLOCK@

vec3 CloudPlanetCenter()
{
  return vec3(0.0, uCloud.uPlanetParams.x, 0.0);
}

// The Reverse-Z contract in one line: `depth` is the STORED value (1.0 near, 0.0 far).
vec3 CloudReconstructWorldPosition(vec2 Uv, float DepthValue)
{
  vec4 Clip  = vec4(Uv * 2.0 - 1.0, DepthValue, 1.0);
  vec4 World = uCloud.uInvViewProj * Clip;
  return (abs(World.w) > 1.0e-6) ? (World.xyz / World.w) : vec3(0.0);
}

// 0 at the base of the shell, 1 at its top.
float CloudHeightFraction(vec3 P)
{
  float Radius = length(P - CloudPlanetCenter());
  return clamp((Radius - uCloud.uPlanetParams.y) * uCloud.uPlanetParams.w, 0.0, 1.0);
}

// `perp` via the cross product and `sqrt((R - perp) * (R + perp))`: no cancellation anywhere, exactly the
// expression tree `CloudRaySphereCpu` uses.
bool CloudRaySphere(vec3 Origin, vec3 Dir, vec3 Center, float Radius, out float OutNear, out float OutFar)
{
  vec3  ToCenter = Center - Origin;
  float Along    = dot(ToCenter, Dir);
  float Perp     = length(cross(ToCenter, Dir));
  if (Perp > Radius)
  {
    OutNear = 0.0;
    OutFar  = 0.0;
    return false;
  }
  float HalfChord = sqrt(max(Radius - Perp, 0.0) * (Radius + Perp));
  OutNear = Along - HalfChord;
  OutFar  = Along + HalfChord;
  return true;
}

// The interval a ray spends INSIDE the shell (identical to `ComputeRaySphereShellIntersectionCpu`).
bool CloudShellInterval(vec3 Origin, vec3 Dir, out float OutT0, out float OutT1)
{
  vec3  Center      = CloudPlanetCenter();
  float InnerRadius = uCloud.uPlanetParams.y;
  float OuterRadius = uCloud.uPlanetParams.z;

  float OuterNear, OuterFar;
  if (!CloudRaySphere(Origin, Dir, Center, OuterRadius, OuterNear, OuterFar))
  {
    OutT0 = 0.0;
    OutT1 = 0.0;
    return false;
  }
  float InnerNear, InnerFar;
  bool  bHitsInner = CloudRaySphere(Origin, Dir, Center, InnerRadius, InnerNear, InnerFar);

  if (length(Origin - Center) < InnerRadius)
  {
    if (!bHitsInner)
    {
      OutT0 = 0.0;
      OutT1 = 0.0;
      return false;
    }
    OutT0 = max(InnerFar, 0.0);
    OutT1 = OuterFar;
  }
  else
  {
    OutT0 = max(OuterNear, 0.0);
    OutT1 = OuterFar;
    if (bHitsInner && InnerNear > OutT0 && InnerNear < OutT1)
    {
      OutT1 = InnerNear;
    }
  }
  return OutT1 > OutT0 + 1.0e-3;
}

// `0` = stratus (a flat wide slab), `0.5` = cumulus (a dome), `1` = cumulonimbus (a tower).
// x = the bottom ramp, y = where the top starts rounding, z = the round-off width (`y + z == 1`).
vec4 CloudHeightRamps(float Type)
{
  vec3 Stratus = vec3(0.06, 0.85, 0.15);
  vec3 Cumulus = vec3(0.10, 0.40, 0.60);
  vec3 Tower   = vec3(0.04, 0.88, 0.12);
  float T      = clamp(Type, 0.0, 1.0);
  vec3  Ramps  = (T < 0.5) ? mix(Stratus, Cumulus, T * 2.0) : mix(Cumulus, Tower, (T - 0.5) * 2.0);
  return vec4(Ramps, 0.0);
}

// The vertical envelope: a flat base ("底部平实") and a rounded top ("顶部蓬松圆润"), 0 at both boundaries.
float CloudHeightProfile(float HeightFraction, float Type)
{
  vec4  Ramps = CloudHeightRamps(Type);
  float Rise  = smoothstep(0.0, max(Ramps.x, 1.0e-4), HeightFraction);
  float Top   = Ramps.y + max(Ramps.z, 1.0e-4);
  float Fall  = 1.0 - smoothstep(Ramps.y, (Top > Ramps.y) ? Top : Ramps.y + 1.0e-4, HeightFraction);
  return Rise * Fall;
}

float CloudHenyeyGreenstein(float CosTheta, float G)
{
  float Anisotropy = clamp(G, -0.99, 0.99);
  float Cos        = clamp(CosTheta, -1.0, 1.0);
  float Safe       = max(1.0 + Anisotropy * Anisotropy - 2.0 * Anisotropy * Cos, 1.0e-6);
  return (1.0 - Anisotropy * Anisotropy) / (4.0 * KCloudPiGLSL * Safe * sqrt(Safe));
}

// The plan's two lobes: a sharp forward one (the silver lining) and a soft back one.
float CloudDualLobeHg(float CosTheta, float G0, float G1, float ForwardWeight)
{
  float Weight = clamp(ForwardWeight, 0.0, 1.0);
  return CloudHenyeyGreenstein(CosTheta, G0) * Weight + CloudHenyeyGreenstein(CosTheta, G1) * (1.0 - Weight);
}

// Wrenninge / Oz: the octave sum the CPU `EvaluateMultiScatteringCpu` mirrors. Octave 0 IS single
// scattering, every term is positive, so this is always >= single scattering.
float CloudMultiScattering(float Density, float CosTheta)
{
  float A        = clamp(uCloud.uMultiScatter.x, 0.0, 1.0);
  float B        = clamp(uCloud.uMultiScatter.y, 0.0, 1.0);
  float C        = clamp(uCloud.uMultiScatter.z, 0.0, 1.0);
  uint  Octaves  = uint(clamp(uCloud.uMultiScatter.w, 1.0, 3.0));
  float Depth    = max(Density, 0.0);

  float Sum        = 0.0;
  float Amplitude  = 1.0;
  float DepthScale = 1.0;
  float PhaseScale = 1.0;
  for (uint Octave = 0u; Octave < Octaves; ++Octave)
  {
    Sum += Amplitude * exp(-Depth * DepthScale)
      * CloudDualLobeHg(CosTheta, uCloud.uPhaseParams.x * PhaseScale, uCloud.uPhaseParams.y * PhaseScale,
                        uCloud.uPhaseParams.z);
    Amplitude  *= A;
    DepthScale *= B;
    PhaseScale *= C;
  }
  return max(Sum, 0.0);
}

// Schneider 2015: `2 * exp(-d) * (1 - exp(-2 d))`, exactly 0 at d == 0, peaking at d == ln(3) / 2.
float CloudBeerPowder(float Density, float Strength)
{
  float D = max(Density, 0.0);
  return clamp(Strength, 0.0, 1.0) * (2.0 * exp(-D) * (1.0 - exp(-2.0 * D)));
}

float CloudRemap(float Value, float InMin, float InMax, float OutMin, float OutMax)
{
  float Window = InMax - InMin;
  if (abs(Window) < 1.0e-6)
  {
    return mix(OutMin, OutMax, (Value > 0.0) ? 1.0 : 0.0);
  }
  float T = clamp((Value - InMin) / Window, 0.0, 1.0);
  return OutMin + (OutMax - OutMin) * T;
}

// The threshold remap the density chain is built on (identical to `CloudThresholdRemapCpu`): the divisor
// keeps BOTH ends well behaved, so a clear weather texel yields exactly zero density.
float CloudThresholdRemap(float Value, float Threshold)
{
  float SafeThreshold = clamp(Threshold, 0.0, 1.0);
  float Denominator  = (SafeThreshold < 1.0 - 1.0e-4) ? (1.0 - SafeThreshold) : 1.0e-4;
  return clamp((Value - SafeThreshold) / Denominator, 0.0, 1.0);
}

// The Bayer rank of a pixel (0..15). The march runs when `rank == frameIndex % 16`, which is exactly the
// schedule `ComputeBayer4x4OffsetCpu` inverts on the CPU.
uint CloudBayerRank(ivec2 Pixel)
{
  int X = Pixel.x & 3;
  int Y = Pixel.y & 3;
  const uint Ranks[16] = uint[16](0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);
  return Ranks[Y * 4 + X];
}
