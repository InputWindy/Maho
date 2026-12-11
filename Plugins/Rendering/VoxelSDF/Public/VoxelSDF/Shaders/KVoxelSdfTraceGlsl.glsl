
// ── Maho VoxelSDF Wave 3: translated-world clipmap trace + 9-cone AO + cross-brick normals ─────────
// This snippet declares NO binding and NO uniform: every entry point takes its samplers and its cascade
// descriptors as PARAMETERS, so appending it can never steal a Set 0 slot (see the header docs).
//
// THE ONE PRELUDE: an explicit GLSL definition of the `saturate` this snippet calls. `saturate` is an HLSL
// builtin that GLSL does NOT have, so a snippet that uses it and only ever compiled inside a host that
// happened to define it was one `#include` away from a hard shader-compile failure. Both spellings are
// provided: the canonical Maho name (`VoxelSdfSaturate`) and the bare `saturate` every portable snippet in
// this file calls, behind a guard so concatenating this snippet with `KVoxelSdfTraceAoGlsl` (which needs the
// same helper) never becomes a redefinition.
#ifndef MAHO_VOXEL_SDF_SATURATE_DEFINED
#define MAHO_VOXEL_SDF_SATURATE_DEFINED 1
float saturate(float x) { return clamp(x, 0.0, 1.0); }
#endif
// The canonical name is guarded TOO: `KVoxelSdfTraceAoGlsl` (which the header documents as "append AFTER
// this snippet") defines the same helper, so an unguarded body here was a hard `function already has a
// body` compile failure for every consumer that concatenates the pair -- which is the documented usage.
#ifndef MAHO_VOXEL_SDF_SATURATE_FN_DEFINED
#define MAHO_VOXEL_SDF_SATURATE_FN_DEFINED 1
float VoxelSdfSaturate(float x) { return clamp(x, 0.0, 1.0); }
#endif

const int   KVS_TX_MAX_STEPS        = 256;   // UE GlobalDistanceFieldUtils.ush:129
const int   KVS_TX_CONE_DIRECTIONS  = 9;     // UE DistanceFieldAOShared.ush:13
const int   KVS_TX_CONE_STEPS       = 10;    // UE DistanceFieldAOShared.ush:10
const float KVS_TX_CONE_HALF_COS    = 0.8888888888888888;  // 1 - 1/9, UE DistanceFieldAmbientOcclusion.cpp:267
const float KVS_TX_STEP_EXPONENT    = 0.5;   // UE DistanceFieldAmbientOcclusion.cpp:77
const float KVS_TX_COVERED_EXPAND   = 1.0;   // UE GlobalDistanceField.cpp:216
const float KVS_TX_NOT_COVERED_EXPAND = 0.6; // UE GlobalDistanceField.cpp:224
const float KVS_TX_NOT_COVERED_MIN_STEP = 4.0; // UE GlobalDistanceField.cpp:239
const int   KVS_TX_CASCADES         = 4;     // == Maho KVoxelSdfClipmapCascades

// UE DistanceFieldAmbientOcclusion.cpp:189-200 (SpacedVectors9), verbatim.
const vec3 KVS_TX_CONE_DIRS[9] = vec3[9](
  vec3(-0.573257625,  0.625250816,  0.529563010),
  vec3( 0.253354192, -0.840093017,  0.479640961),
  vec3(-0.421664953, -0.718063235,  0.553700149),
  vec3( 0.249163717,  0.796005428,  0.551627457),
  vec3( 0.375082791,  0.295851320,  0.878512800),
  vec3(-0.217619032,  0.00193520682,0.976031899),
  vec3(-0.852834642,  0.0111727007, 0.522061586),
  vec3( 0.745701790,  0.239393353,  0.621787369),
  vec3(-0.151036426, -0.465937436,  0.871831656));

// One cascade of the global field, in TRANSLATED (camera-relative) world space.
struct VoxelSdfTxCascade
{
  vec3  Center;       // translated-world centre of the ring
  float HalfExtent;   // world half extent the ring covers
  vec3  WrapAnchor;   // translated-world anchor of the last WHOLE-ring capture (never the centre!)
  float VoxelSize;    // world size of one ring voxel
  float MaxDistance;  // the R8 decode range of the ring
  ivec3 Resolution;   // texels per axis
  int   Valid;        // 0 == this slot carries no cascade
};

struct VoxelSdfTxTraceResult
{
  bool  Hit;
  float HitTime;
  int   HitCascade;
  uint  StepsTaken;
  float ExpandAmount;
  vec3  Position;     // translated-world hit position
};

uint VoxelSdfTxIgnSeed(uint Base, int StepIndex)
{
  // `View.StateFrameIndexMod8 * MaxSteps + StepIndex` (UE GlobalDistanceFieldUtils.ush:173).
  return (Base & 63u) * 256u + uint(StepIndex);
}

// InterleavedGradientNoise (Jorge Jimenez 2014), the same three constants the CPU twin uses.
float VoxelSdfTxIgn(vec2 Pixel, uint FrameIndex)
{
  vec2 P = Pixel + vec2(float(FrameIndex & 63u));
  float F = 0.06711056 * P.x + 0.00583715 * P.y;
  F = 52.9829189 * fract(F);
  return fract(F);
}

float VoxelSdfTxDecode(float Norm, float MaxDistance) { return (Norm * 2.0 - 1.0) * MaxDistance; }

// frac twice: `frac(-1e-9)` rounds to `1.0` and would sample the FAR end of the torus (VX-02).
// Ported from UE GlobalDistanceFieldShared.ush:193-200 (`ComputeGlobalUV`).
vec3 VoxelSdfTxClipmapUv(vec3 P, vec3 WrapAnchor, float VoxelSize, ivec3 Resolution)
{
  vec3 Uv = fract((P - WrapAnchor) / VoxelSize / vec3(Resolution));
  Uv = fract(Uv);
  return clamp(Uv, vec3(0.0), vec3(0.99999994));
}

// Trilinear, wrap-aware: 8 taps whose coordinates wrap INDEPENDENTLY, so the ring's seam interpolates.
float VoxelSdfTxSampleClipmap(sampler3D Cascade, vec3 P, VoxelSdfTxCascade Info)
{
  vec3 Local = VoxelSdfTxClipmapUv(P, Info.WrapAnchor, Info.VoxelSize, Info.Resolution)
             * vec3(Info.Resolution);
  vec3 Base = floor(Local);
  vec3 Frac = Local - Base;
  ivec3 B = ivec3(Base);
  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 O = ivec3(X, Y, Z);
    ivec3 W = (((B + O) % Info.Resolution) + Info.Resolution) % Info.Resolution;
    float Weight = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                 * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                 * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * texelFetch(Cascade, W, 0).r;
  }
  return VoxelSdfTxDecode(Accum, Info.MaxDistance);
}

// Signed distance from a point to a BOX (inside negative) in WORLD units -- UE's
// `ComputeDistanceFromBoxToPointInside`, which drives `ComputeGlobalDistanceFieldClipmapIndex`.
float VoxelSdfTxBoxDistance(vec3 P, vec3 Center, float HalfExtent)
{
  vec3 Delta = abs(P - Center) - vec3(HalfExtent);
  float Outside = length(max(Delta, vec3(0.0)));
  float Inside  = min(0.0, max(max(Delta.x, Delta.y), Delta.z));
  return Outside + Inside;
}

// The coarsest cascade whose influence covers `P` (+/- MaxDistance): UE GlobalDistanceFieldUtils.ush:15-31.
int VoxelSdfTxPickCascade(VoxelSdfTxCascade Cascades[4], vec3 P, float Radius)
{
  for (int Index = 0; Index < KVS_TX_CASCADES; ++Index)
  {
    if (Cascades[Index].Valid == 0) { continue; }
    if (VoxelSdfTxBoxDistance(P, Cascades[Index].Center, Cascades[Index].HalfExtent) > Radius)
    {
      return Index;
    }
  }
  return 0;
}

// Nearest valid sample across the cascade set (an AO cone step / a far query).
float VoxelSdfTxSampleField(sampler3D C0, sampler3D C1, sampler3D C2, sampler3D C3,
                            VoxelSdfTxCascade Cascades[4], vec3 P, float MaxQueryDistance)
{
  int First = VoxelSdfTxPickCascade(Cascades, P, MaxQueryDistance);
  for (int Index = First; Index < KVS_TX_CASCADES; ++Index)
  {
    if (Cascades[Index].Valid == 0) { continue; }
    int Ki = Index;
    if (Ki == 0) { return VoxelSdfTxSampleClipmap(C0, P, Cascades[0]); }
    if (Ki == 1) { return VoxelSdfTxSampleClipmap(C1, P, Cascades[1]); }
    if (Ki == 2) { return VoxelSdfTxSampleClipmap(C2, P, Cascades[2]); }
    return VoxelSdfTxSampleClipmap(C3, P, Cascades[3]);
  }
  return MaxQueryDistance;
}

// Surface expansion: `VoxelExtent * saturate((RayTime - Bias) / (2 * VoxelExtent)) * lerp(NotCov, Cov, Covg)`.
// Ported from UE GlobalDistanceFieldUtils.ush:167-171 (VX-R07).
float VoxelSdfTxExpandSurfaceAmount(float RayTime, float VoxelExtent, float Coverage)
{
  float Falloff = 2.0 * VoxelExtent;
  float Sat     = saturate((RayTime) / Falloff);
  float Scale   = mix(KVS_TX_NOT_COVERED_EXPAND, KVS_TX_COVERED_EXPAND, saturate(Coverage));
  return VoxelExtent * Sat * Scale;
}

// One cascade segment of the trace with `MinRayTime` carried in by the caller (UE :104-197).
void VoxelSdfTxTraceSegment(sampler3D Cascade, VoxelSdfTxCascade Info, vec3 Ro, vec3 Rd,
  float MaxTraceDistance, float MinRayTimeIn, float StepFactor, float MinStepFactor,
  uint DitherSeed, vec2 DitherCoord, inout VoxelSdfTxTraceResult Result, out float MinRayTimeOut)
{
  float VoxelExtent = Info.VoxelSize;
  float MinStep     = MinStepFactor * VoxelExtent;
  float T0          = max(MinRayTimeIn, 0.0);
  float T1          = MaxTraceDistance;
  MinRayTimeOut     = MinRayTimeIn;
  if (T0 >= T1 || VoxelExtent <= 0.0) { return; }

  // The entering slab is jittered by the interleaved gradient noise, which is what removes banding.
  float TraceNoise = VoxelSdfTxIgn(DitherCoord, DitherSeed);
  float T = T0 + TraceNoise * VoxelExtent;

  for (int Step = 0; Step < KVS_TX_MAX_STEPS; ++Step)
  {
    if (T > T1) { break; }
    vec3  P = Ro + Rd * T;
    float D = VoxelSdfTxSampleClipmap(Cascade, P, Info);
    float StepNoise = VoxelSdfTxIgn(DitherCoord, VoxelSdfTxIgnSeed(DitherSeed, Step));
    float Coverage  = 1.0;   // the coverage atlas is opt-in: 1 == fully covered (UE's `Coverage` default)
    float Expand    = VoxelSdfTxExpandSurfaceAmount(T, VoxelExtent, Coverage);
    Result.StepsTaken += 1u;

    if (D < Expand)
    {
      Result.Hit         = true;
      Result.HitTime     = max(T + D - Expand, 0.0);
      Result.ExpandAmount = Expand;
      Result.Position    = Ro + Rd * Result.HitTime;
      return;
    }
    float LocalMinStep = MinStep * mix(KVS_TX_NOT_COVERED_MIN_STEP, 1.0, Coverage);
    // The per-step jitter is +/- half a step: UE GlobalDistanceFieldUtils.ush:173-186.
    T += max(D * StepFactor, LocalMinStep) * (0.5 + StepNoise);
  }
  MinRayTimeOut = T1;
}

// The 4-cascade global trace (VX-11/VX-R06): carries `MinRayTime` forward so no segment is re-traced.
VoxelSdfTxTraceResult VoxelSdfTxTraceGlobalField(sampler3D C0, sampler3D C1, sampler3D C2, sampler3D C3,
  VoxelSdfTxCascade Cascades[4], vec3 TranslatedWorldRayStart, vec3 WorldRayDirection,
  float MinTraceDistance, float MaxTraceDistance, float StepFactor, float MinStepFactor,
  vec2 DitherCoord, uint FrameSeed)
{
  VoxelSdfTxTraceResult Result;
  Result.Hit = false; Result.HitTime = -1.0; Result.HitCascade = -1;
  Result.StepsTaken = 0u; Result.ExpandAmount = 0.0; Result.Position = TranslatedWorldRayStart;

  vec3 Rd = normalize(WorldRayDirection);
  float MinRayTime = MinTraceDistance;
  int First = VoxelSdfTxPickCascade(Cascades, TranslatedWorldRayStart + Rd * MinTraceDistance, 0.0);

  for (int Index = First; Index < KVS_TX_CASCADES && !Result.Hit; ++Index)
  {
    if (Cascades[Index].Valid == 0) { continue; }
    float NextMinRayTime = MinRayTime;
    if (Index == 0) { VoxelSdfTxTraceSegment(C0, Cascades[0], TranslatedWorldRayStart, Rd, MaxTraceDistance, MinRayTime, StepFactor, MinStepFactor, FrameSeed, DitherCoord, Result, NextMinRayTime); }
    else if (Index == 1) { VoxelSdfTxTraceSegment(C1, Cascades[1], TranslatedWorldRayStart, Rd, MaxTraceDistance, MinRayTime, StepFactor, MinStepFactor, FrameSeed, DitherCoord, Result, NextMinRayTime); }
    else if (Index == 2) { VoxelSdfTxTraceSegment(C2, Cascades[2], TranslatedWorldRayStart, Rd, MaxTraceDistance, MinRayTime, StepFactor, MinStepFactor, FrameSeed, DitherCoord, Result, NextMinRayTime); }
    else { VoxelSdfTxTraceSegment(C3, Cascades[3], TranslatedWorldRayStart, Rd, MaxTraceDistance, MinRayTime, StepFactor, MinStepFactor, FrameSeed, DitherCoord, Result, NextMinRayTime); }
    MinRayTime = NextMinRayTime;
    if (Result.Hit) { Result.HitCascade = Index; }
  }
  return Result;
}

// Pull a ray origin INSIDE the outermost cascade: `(32/31) t - 1/31` (UE GlobalDistanceFieldUtils.ush:202-221).
void VoxelSdfTxClipRayToStartOutside(VoxelSdfTxCascade Outermost, inout vec3 TranslatedRayOrigin,
  vec3 RayDirection, inout float RayLength, out bool bClipped)
{
  bClipped = false;
  if (Outermost.Valid == 0 || Outermost.HalfExtent <= 0.0) { return; }
  vec3 Local = (TranslatedRayOrigin - Outermost.Center) / Outermost.HalfExtent;
  float Entry = -1.0;
  for (int A = 0; A < 3; ++A)
  {
    float Dir = (A == 0) ? RayDirection.x : ((A == 1) ? RayDirection.y : RayDirection.z);
    float Loc = (A == 0) ? Local.x : ((A == 1) ? Local.y : Local.z);
    if (abs(Dir) < 1.0e-6) { continue; }
    float T = (Dir > 0.0) ? (-1.0 - Loc) / Dir : (1.0 - Loc) / Dir;
    Entry = (Entry < 0.0) ? T : max(Entry, T);
  }
  if (Entry <= 0.0) { return; }
  float Pulled = max((32.0 / 31.0) * Entry - 1.0 / 31.0, 0.0);
  TranslatedRayOrigin += RayDirection * (Pulled * RayLength);
  RayLength = max(RayLength * (1.0 - Pulled), 0.0);
  bClipped = true;
}
