
layout(local_size_x = 8, local_size_y = 8) in;

// The TSR block lives at `set 0, binding 0` of ITS OWN pipeline (`FTsrGpuParams`). It is NOT the
// post-process block: the resolve needs two 64-byte matrices and six rows of its own, and the frozen
// 224-byte `FPostProcessGpuParams` can never carry them.
// GENERATED (`Private/Shaders/Blocks/TsrBlock.block` -> `KTsrBlockGlsl`, spliced by `BuildTsrSource`):
// every member carries its own `layout(offset = N)` from the ONE std140 pass that also produced the
// `offsetof` numbers `IPostProcess.h` pins `FTsrGpuParams` with. The marker sits exactly where the
// hand-written std140 `TsrBlock` declaration (instance `uTsr`) used to be.
//@MAHO_UBO_BLOCK@

// `binding 4 .. 7` = the sampled-texture group (never `0 .. 3`, never `20 .. 23`).
layout(binding = 4) uniform sampler2D uTsrInternalColor;  // the LOW-res internal scene colour
layout(binding = 5) uniform sampler2D uTsrDepth;          // target-res Reverse-Z depth
layout(binding = 6) uniform sampler2D uTsrVelocity;       // target-res velocity (may be the 1x1 fallback)
layout(binding = 7) uniform sampler2D uTsrHistory;        // the other half of the history ping-pong pair
// `binding 20` = the storage-IMAGE group's first slot. NEVER `16 .. 19`: that range is the storage-BUFFER
// half of Set 0, and binding a storage image there is a validation error.
layout(binding = 20, rgba16f) uniform image2D uTsrDestination;

void main()
{
  ivec2 Size = imageSize(uTsrDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2 SizeF = vec2(Size);
  vec2 Uv = (vec2(Texel) + 0.5) / SizeF;
  vec2 LowSize = vec2(textureSize(uTsrInternalColor, 0));

  // ── 1) THE RECONSTRUCTION: the low-resolution internal image becomes a target-resolution one ──
  vec3 Current = PostProcessTsrReconstruct(uTsrInternalColor, Uv, LowSize, uTsr.uTsrUpscale.x);

  // ── 2) The reset path: publish the reconstruction verbatim (the first frame / a cut / a resize) ──
  // ONLY the reset bypasses the temporal accumulate, exactly as TAA now does: `Depth == 0` (the far
  // plane) is a legitimate background sample, not a reason to drop the history.
  float Depth = texture(uTsrDepth, Uv).r;
  vec2 Jitter = uTsr.uTsrJitter.xy / SizeF;
  // The history alpha channel carries the previous frame's LINEAR VIEW DEPTH (background 0); every
  // consumer of the pair reads `.rgb`. See `KTaaComputeBody.glsl` for the same contract.
  float ViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, Uv - Jitter, Depth);
  float StoreDepth = (Depth > 0.0) ? clamp(ViewDepth, 0.0, 65000.0) : 0.0;
  if (uTsr.uTsrReprojection.w > 0.5)
  {
    imageStore(uTsrDestination, Texel, vec4(Current, StoreDepth));
    return;
  }

  // ── 3) The LOW-RESOLUTION 3x3 neighbourhood. ONE set of nine fetches feeds BOTH statistics: the
  //      YCoCg variance-clip box (in the Karis-compressed domain, so a bright outlier cannot dominate
  //      the temporal average) AND the thin-geometry contrast the shading rejection needs (raw luma).
  ivec2 LowHi = ivec2(max(LowSize, vec2(1.0))) - 1;
  ivec2 LowTexel = clamp(ivec2(Uv * LowSize), ivec2(0), LowHi);
  vec3 Minimum = vec3(3.0e38);
  vec3 Maximum = vec3(-3.0e38);
  vec3 Sum = vec3(0.0);
  vec3 SumSquares = vec3(0.0);
  float MinLuma = 3.0e38;
  float MaxLuma = -3.0e38;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(LowTexel + ivec2(OffsetX, OffsetY), ivec2(0), LowHi);
      vec3 SampleRgb = texelFetch(uTsrInternalColor, SampleTexel, 0).rgb;
      float SampleLuma = PostProcessLuminance(SampleRgb);
      MinLuma = min(MinLuma, SampleLuma);
      MaxLuma = max(MaxLuma, SampleLuma);
      vec3 Sample = TaaYCoCgFromRgb(TaaTonemapKaris(SampleRgb));
      Minimum = min(Minimum, Sample);
      Maximum = max(Maximum, Sample);
      Sum += Sample;
      SumSquares += Sample * Sample;
    }
  }
  vec3 Mean = Sum / 9.0;
  vec3 Deviation = sqrt(max((SumSquares / 9.0) - (Mean * Mean), vec3(0.0)));
  float Gamma = max(uTsr.uTsrWeights.z, 0.0);
  vec3 BoxMin = max(Minimum, Mean - (Gamma * Deviation));
  vec3 BoxMax = min(Maximum, Mean + (Gamma * Deviation));
  float LocalContrast = PostProcessTsrLocalContrast(MinLuma, MaxLuma);
  // Expand the box with the reconstructed current sample (it can sit outside the low-res variance
  // box), then work in the same mapped YCoCg domain the history tap is clipped in.
  vec3 CurrentMapped = TaaTonemapKaris(Current);
  vec3 CurrentYCoCg = TaaYCoCgFromRgb(CurrentMapped);
  BoxMin = min(BoxMin, CurrentYCoCg);
  BoxMax = max(BoxMax, CurrentYCoCg);

  // ── 4) DEPTH DILATION + THE REPROJECTION FIELD ────────────────────────────────────────────────
  // The 3x3 Reverse-Z maximum is the closest depth; a 1px foreground edge therefore lends its motion to
  // the background pixel beside it (UE 5.6 TSR `TSRDilateVelocity.usf:177-226`). When the whole
  // neighbourhood is background, re-project the far plane through the homogeneous far point instead of
  // clearing the history.
  float ClosestDepth = Depth;
  ivec2 ClosestTexel = Texel;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(Texel + ivec2(OffsetX, OffsetY), ivec2(0), Size - 1);
      float SampleDepth = texture(uTsrDepth, (vec2(SampleTexel) + 0.5) / SizeF).r;
      if (SampleDepth > ClosestDepth)
      {
        ClosestDepth = SampleDepth;
        ClosestTexel = SampleTexel;
      }
    }
  }

  vec2 MotionUv = vec2(0.0);
  if (ClosestDepth > 0.0)
  {
    vec2 ClosestUv = (vec2(ClosestTexel) + 0.5) / SizeF;
    vec3 World = TaaUnproject(uTsr.uTsrCurrInvViewProj, ClosestUv - Jitter, ClosestDepth);
    vec2 PrevUnjittered = TaaProject(uTsr.uTsrPrevViewProj, World);
    MotionUv = PrevUnjittered - (ClosestUv - Jitter);
  }
  else
  {
    vec2 Unjittered = Uv - Jitter;
    vec4 FarPoint = uTsr.uTsrCurrInvViewProj * vec4(Unjittered * 2.0 - 1.0, 0.0, 1.0);
    vec4 PrevClip = uTsr.uTsrPrevViewProj * FarPoint;
    vec2 PrevUnjittered = Unjittered;
    if (abs(PrevClip.w) > 1.0e-8)
    {
      PrevUnjittered = (PrevClip.xy / PrevClip.w) * 0.5 + 0.5;
    }
    MotionUv = PrevUnjittered - Unjittered;
  }

  vec2 VelocityUv = vec2(0.0);
  vec2 HistoryUv;
  if (uTsr.uTsrMisc.y > 0.5)
  {
    // A velocity buffer is authoritative for anything the depth cannot describe (skinned geometry), and
    // its contract is `PrevUv - CurrUv` in UNJITTERED UV. The history grid is fixed: no jitter correction.
    // The DILATED (closest-depth) texel's velocity is used so a moving foreground edge owns the lookup;
    // the optional reprojection-field smoothing then votes around THAT texel, not around the background
    // texel that would outvote it.
    VelocityUv = texelFetch(uTsrVelocity, ClosestTexel, 0).rg;
    if (uTsr.uTsrReprojection.z > 0.5)
    {
      VelocityUv = PostProcessTsrSmoothVelocity(ClosestTexel, uTsrVelocity, SizeF, VelocityUv,
        uTsr.uTsrReprojection.y, uTsr.uTsrReprojection.x);
    }
    HistoryUv = Uv + VelocityUv;
  }
  else
  {
    // The static branch carries the DILATED motion: `HistoryUv = Uv + MotionUv`.
    VelocityUv = MotionUv;
    HistoryUv = Uv + VelocityUv;
  }

  // Off-screen history is not history (`clamp` would smear the border texel across the whole frame).
  if (HistoryUv.x < 0.0 || HistoryUv.x > 1.0 || HistoryUv.y < 0.0 || HistoryUv.y > 1.0)
  {
    imageStore(uTsrDestination, Texel, vec4(Current, StoreDepth));
    return;
  }

  // ── 5) The disocclusion tests: the previous frame's stored surface depth against today's ───────
  ivec2 HistoryTexel = clamp(ivec2(HistoryUv * SizeF), ivec2(0), Size - 1);
  float PrevHistoryViewDepth = texelFetch(uTsrHistory, HistoryTexel, 0).a;
  bool bDisoccluded = false;
  bool bRevealedBackground = false;
  const float Threshold = uTsr.uTsrMisc.x;
  if (Depth > 0.0 && ViewDepth > 0.0)
  {
    if (PrevHistoryViewDepth <= 1.0e-4)
    {
      bDisoccluded = true;
    }
    else
    {
      vec3 CurrWorld = TaaUnproject(uTsr.uTsrCurrInvViewProj, Uv - Jitter, Depth);
      vec4 PrevClip = uTsr.uTsrPrevViewProj * vec4(CurrWorld, 1.0);
      float ExpectedPrevViewDepth = PrevClip.w;
      if (ExpectedPrevViewDepth > 1.0e-4)
      {
        float DepthDelta = abs(PrevHistoryViewDepth - ExpectedPrevViewDepth) /
          max(ExpectedPrevViewDepth, 1.0e-4);
        bDisoccluded = DepthDelta > Threshold;
      }
    }
  }
  else if (PrevHistoryViewDepth > 1.0e-4 && ClosestDepth <= 0.0)
  {
    bDisoccluded = true;
    bRevealedBackground = true;
  }
  if (!bDisoccluded && uTsr.uTsrMisc.y < 0.5 && Depth > 0.0 && ViewDepth > 0.0)
  {
    vec2 DepthUv = clamp(HistoryUv, vec2(0.0), vec2(1.0));
    float ReprojectedDepth = texture(uTsrDepth, DepthUv).r;
    if (ReprojectedDepth > 0.0)
    {
      float ReprojectedViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, DepthUv - Jitter,
        ReprojectedDepth);
      bDisoccluded = (abs(ReprojectedViewDepth - ViewDepth) / max(ViewDepth, 1.0e-4)) > Threshold;
    }
  }

  // ── 6) The history tap, clipped in the mapped YCoCg box ───────────────────────────────────────
  vec3 History = TaaCatmullRom5(uTsrHistory, HistoryUv, SizeF);
  vec3 HistoryMapped = TaaTonemapKaris(History);
  vec3 HistoryYCoCg = TaaYCoCgFromRgb(HistoryMapped);
  vec3 ClippedMapped = TaaRgbFromYCoCg(TaaClipAabb(BoxMin, BoxMax, HistoryYCoCg, CurrentYCoCg));

  // ── 7) THE SHADING REJECTION, the speed-weighted history and the resolve ─────────────────────
  // The flicker term compares the CURRENT shading against what the history actually held (the pre-clip
  // tap), which is the signal a depth test cannot see; the thin-geometry term damps it on a high-contrast
  // neighbourhood, because there the luma difference IS the geometry rather than a shading change.
  float Rejection = PostProcessTsrShadingRejection(PostProcessLuminance(Current),
    PostProcessLuminance(History), LocalContrast, uTsr.uTsrShading.x, uTsr.uTsrShading.y,
    uTsr.uTsrShading.z, (uTsr.uTsrMisc.z > 0.5) ? uTsr.uTsrShading.w : 0.0);

  float Speed = length(VelocityUv * SizeF) * max(uTsr.uTsrWeights.w, 0.0);
  float HistoryWeight = mix(uTsr.uTsrWeights.x, uTsr.uTsrWeights.y, 1.0 / (1.0 + (Speed * 0.125)));
  if (uTsr.uTsrMisc.y > 0.5)
  {
    float Discontinuity = TaaVelocityDiscontinuity(uTsrVelocity, ClosestTexel, SizeF);
    HistoryWeight *= 1.0 / (1.0 + Discontinuity * 0.125);
  }
  if (bDisoccluded)
  {
    HistoryWeight = bRevealedBackground ? 0.0 : uTsr.uTsrWeights.x;
  }
  HistoryWeight = clamp(HistoryWeight * (1.0 - Rejection), 0.0, 1.0);

  // Blend in the SAME mapped domain the clip was computed in (the previous code mixed a raw HDR history
  // with a raw current colour, which is what made bright pixels flicker on a shading change).
  vec3 ResolvedMapped = mix(CurrentMapped, ClippedMapped, HistoryWeight);
  vec3 Resolved = TaaUntonemapKaris(ResolvedMapped);
  imageStore(uTsrDestination, Texel, vec4(max(Resolved, vec3(0.0)), StoreDepth));
}
