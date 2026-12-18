
layout(local_size_x = 8, local_size_y = 8) in;

// The TSR block lives at `set 0, binding 0` of ITS OWN pipeline (`FTsrGpuParams`). It is NOT the
// post-process block: the resolve needs two 64-byte matrices and six rows of its own, and the frozen
// 192-byte `FPostProcessGpuParams` can never carry them.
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
  if (uTsr.uTsrReprojection.w > 0.5)
  {
    imageStore(uTsrDestination, Texel, vec4(Current, 1.0));
    return;
  }

  // ── 3) The LOW-RESOLUTION 3x3 neighbourhood. ONE set of nine fetches feeds BOTH statistics: the
  //      YCoCg variance-clip box AND the thin-geometry contrast the shading rejection needs.
  ivec2 LowHi = ivec2(max(LowSize, vec2(1.0))) - 1;
  ivec2 LowTexel = clamp(ivec2(Uv * LowSize), ivec2(0), LowHi);
  vec3 Minimum = vec3(3.0e38);
  vec3 Maximum = vec3(-3.0e38);
  vec3 Sum = vec3(0.0);
  vec3 SumSquares = vec3(0.0);
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(LowTexel + ivec2(OffsetX, OffsetY), ivec2(0), LowHi);
      vec3 Sample = TaaYCoCgFromRgb(texelFetch(uTsrInternalColor, SampleTexel, 0).rgb);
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
  float LocalContrast = PostProcessTsrLocalContrast(Minimum.x, Maximum.x);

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

  vec2 Jitter = uTsr.uTsrJitter.xy / SizeF;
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
    VelocityUv = texture(uTsrVelocity, Uv).rg;
    if (uTsr.uTsrReprojection.z > 0.5)
    {
      VelocityUv = PostProcessTsrSmoothVelocity(Texel, uTsrVelocity, SizeF, VelocityUv,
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
    imageStore(uTsrDestination, Texel, vec4(Current, 1.0));
    return;
  }

  // ── 5) The disocclusion test: the relative view-depth difference, exactly as TAA computes it ────
  // Two valid foreground depths are required; a foreground/background contour is left to the YCoCg clip.
  float ViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, Uv - Jitter, Depth);
  vec2 DepthUv = clamp(HistoryUv, vec2(0.0), vec2(1.0));
  float ReprojectedDepth = texture(uTsrDepth, DepthUv).r;
  bool bDisoccluded = false;
  if (Depth > 0.0 && ReprojectedDepth > 0.0 && ViewDepth > 0.0)
  {
    float ReprojectedViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, DepthUv - Jitter,
      ReprojectedDepth);
    bDisoccluded = (abs(ReprojectedViewDepth - ViewDepth) / max(ViewDepth, 1.0e-4))
      > uTsr.uTsrMisc.x;
  }

  // ── 6) The history tap, clipped into the YCoCg box ───────────────────────────────────────────
  vec3 History = TaaCatmullRom5(uTsrHistory, HistoryUv, SizeF);
  vec3 HistoryYCoCg = TaaYCoCgFromRgb(History);
  vec3 Clipped = TaaRgbFromYCoCg(clamp(HistoryYCoCg, BoxMin, BoxMax));

  // ── 7) THE SHADING REJECTION, the speed-weighted history and the resolve ─────────────────────
  // The flicker term compares the CURRENT shading against what the history actually held (the pre-clip
  // tap), which is the signal a depth test cannot see; the thin-geometry term damps it on a high-contrast
  // neighbourhood, because there the luma difference IS the geometry rather than a shading change.
  float Rejection = PostProcessTsrShadingRejection(PostProcessLuminance(Current),
    PostProcessLuminance(History), LocalContrast, uTsr.uTsrShading.x, uTsr.uTsrShading.y,
    uTsr.uTsrShading.z, (uTsr.uTsrMisc.z > 0.5) ? uTsr.uTsrShading.w : 0.0);

  float Speed = length(VelocityUv * SizeF) * max(uTsr.uTsrWeights.w, 0.0);
  float HistoryWeight = mix(uTsr.uTsrWeights.x, uTsr.uTsrWeights.y, 1.0 / (1.0 + (Speed * 0.125)));
  if (bDisoccluded)
  {
    HistoryWeight = uTsr.uTsrWeights.x;
  }
  HistoryWeight = clamp(HistoryWeight * (1.0 - Rejection), 0.0, 1.0);

  vec3 Resolved = mix(Current, Clipped, HistoryWeight);
  imageStore(uTsrDestination, Texel, vec4(max(Resolved, vec3(0.0)), 1.0));
}
