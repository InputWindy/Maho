
// The SAME prelude `KVoxelSdfTraceGlsl` declares (see its comment): this snippet calls `saturate` too, and
// the guard makes the two concatenations legal in EITHER order.
#ifndef MAHO_VOXEL_SDF_SATURATE_DEFINED
#define MAHO_VOXEL_SDF_SATURATE_DEFINED 1
float saturate(float x) { return clamp(x, 0.0, 1.0); }
#endif
#ifndef MAHO_VOXEL_SDF_SATURATE_FN_DEFINED
#define MAHO_VOXEL_SDF_SATURATE_FN_DEFINED 1
float VoxelSdfSaturate(float x) { return clamp(x, 0.0, 1.0); }
#endif
// Cross-brick centre-difference normal (VX-R09): six TRILINEAR taps at +/- 0.5 voxel, which reach the
// neighbouring brick's protective border instead of clamping inside one brick.
// Ported from UE GlobalDistanceFieldShared.ush:291-312 (`ComputeGlobalDistanceFieldNormal`).
vec3 VoxelSdfTxGradientNormal(sampler3D C0, sampler3D C1, sampler3D C2, sampler3D C3,
  VoxelSdfTxCascade Cascades[4], vec3 TranslatedWorldPos, vec3 FallbackNormal)
{
  int Index = VoxelSdfTxPickCascade(Cascades, TranslatedWorldPos, 0.0);
  VoxelSdfTxCascade Info = Cascades[Index];
  float H = 0.5 * Info.VoxelSize;
  float R = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(+H, 0, 0), Info.MaxDistance);
  float L = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(-H, 0, 0), Info.MaxDistance);
  float F = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(0, +H, 0), Info.MaxDistance);
  float B = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(0, -H, 0), Info.MaxDistance);
  float U = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(0, 0, +H), Info.MaxDistance);
  float D = VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades, TranslatedWorldPos + vec3(0, 0, -H), Info.MaxDistance);
  vec3 Gradient = vec3(R - L, F - B, U - D);
  float Length = length(Gradient);
  return (Length > 0.001) ? (Gradient / Length) : FallbackNormal;
}

// FindBestAxisVectors (UE DistanceFieldAOShared.ush:76-81): the frame the 9 cones rotate into.
void VoxelSdfTxBestAxisVectors(vec3 ZAxis, out vec3 XAxis, out vec3 YAxis)
{
  vec3 Up = (abs(ZAxis.z) < 0.999) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  XAxis = normalize(cross(Up, ZAxis));
  YAxis = cross(ZAxis, XAxis);
}

// `AOStepScale = L / 2^(e * (NumSteps - 1))`, `L = Dmax / (1 + tan(halfAngle))`.
// UE DistanceFieldAmbientOcclusion.cpp:277-282 + DistanceFieldAOShared.ush:36-39.
float VoxelSdfTxAOStepScale(float MaxOcclusionDistance)
{
  float SinHalf = sqrt(max(1.0 - KVS_TX_CONE_HALF_COS * KVS_TX_CONE_HALF_COS, 0.0));
  float TanHalf = SinHalf / max(KVS_TX_CONE_HALF_COS, 1.0e-6);
  float Largest = max(MaxOcclusionDistance, 0.0) / (1.0 + TanHalf);
  return Largest / exp2(KVS_TX_STEP_EXPONENT * float(KVS_TX_CONE_STEPS - 1));
}

// ONE cone of CalculateDistanceFieldApproxAO (UE GlobalDistanceFieldShared.ush:378-394).
float VoxelSdfTxConeOcclusion(sampler3D C0, sampler3D C1, sampler3D C2, sampler3D C3,
  VoxelSdfTxCascade Cascades[4], vec3 P, vec3 ConeDirection, float StepScale)
{
  float Occlusion = 0.0;
  float W = 0.5;
  float TotalW = 0.0;
  for (int Step = 0; Step < KVS_TX_CONE_STEPS; ++Step)
  {
    // `t_i = S * ((e * i)^2 + 1)`: the QUADRATIC ladder `DistanceFieldAOShared.ush:36-39` documents, NOT a
    // geometric `t *= S` recurrence. `StepScale` is the ladder base (S = LargestSampleOffset / 2^(e*(N-1)),
    // i.e. ~0.03 for a 1 m AO distance), so multiplying by it every step collapsed the march onto the
    // receiver after two samples and saturated every cone to "unoccluded" -- the pocket/bent assertion the
    // VX-11 gate makes could never see a wall.
    float Current = StepScale * (KVS_TX_STEP_EXPONENT * KVS_TX_STEP_EXPONENT * float(Step * Step) + 1.0);
    float Dist = max(0.0, VoxelSdfTxSampleField(C0, C1, C2, C3, Cascades,
      P + ConeDirection * Current, Current));
    Occlusion += (Current > 1.0e-8) ? (W * Dist / Current) : 0.0;
    TotalW += W;
    W *= 0.5;
  }
  return (TotalW > 0.0) ? saturate(Occlusion / TotalW) : 0.0;
}

// 9 cones x 10 steps: returns AO in `[0, 1]` (1 == unoccluded) and the visibility-weighted bent normal.
float VoxelSdfTxCalculateApproxAO(sampler3D C0, sampler3D C1, sampler3D C2, sampler3D C3,
  VoxelSdfTxCascade Cascades[4], vec3 TranslatedWorldPos, vec3 WorldNormal,
  float MaxOcclusionDistance, out vec3 OutBentNormal)
{
  vec3 N = normalize(WorldNormal);
  vec3 Tx; vec3 Ty;
  VoxelSdfTxBestAxisVectors(N, Tx, Ty);
  float StepScale = VoxelSdfTxAOStepScale(MaxOcclusionDistance);
  float OcclusionSum = 0.0;
  vec3 Bent = vec3(0.0);
  for (int ConeIndex = 0; ConeIndex < KVS_TX_CONE_DIRECTIONS; ++ConeIndex)
  {
    vec3 Local = KVS_TX_CONE_DIRS[ConeIndex];
    vec3 Dir = Local.x * Tx + Local.y * Ty + Local.z * N;
    float ConeOcclusion = VoxelSdfTxConeOcclusion(C0, C1, C2, C3, Cascades, TranslatedWorldPos, Dir, StepScale);
    OcclusionSum += ConeOcclusion;
    Bent += Dir * (1.0 - ConeOcclusion);
  }
  float AO = OcclusionSum / float(KVS_TX_CONE_DIRECTIONS);
  float BentLength = length(Bent);
  OutBentNormal = (BentLength > 1.0e-8) ? (Bent / BentLength) : N;
  return saturate(AO);
}
