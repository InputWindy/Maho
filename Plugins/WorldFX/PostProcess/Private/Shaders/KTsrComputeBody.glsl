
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
layout(binding = 5) uniform sampler2D uTsrDepth;          // LOW-res Reverse-Z depth
layout(binding = 6) uniform sampler2D uTsrVelocity;       // LOW-res velocity (may be the 1x1 fallback)
layout(binding = 7) uniform sampler2D uTsrHistory;        // the other half of the TARGET-size history pair
// `binding 20` = the storage-IMAGE group's first slot. NEVER `16 .. 19`: that range is the storage-BUFFER
// half of Set 0, and binding a storage image there is a validation error.
layout(binding = 20, rgba16f) uniform image2D uTsrDestination;

// `TSRDepthVelocityAnalysis.ush:39-47` `ComputePixelDeviceZError`: the device-Z change one pixel's world
// footprint would make at this depth. The footprint is obtained by unprojecting two UVs at the SAME
// device depth (their world separation is the lateral pixel footprint); the inverse projection's `w`
// row is linear in device Z, so the depth-to-linear relation is inverted exactly instead of guessing a
// slope. A reverse-Z perspective projection has a non-zero `w` slope; the orthographic/degenerate case
// falls back to a tiny relative epsilon.
float PostProcessTsrDeviceZError(mat4 InvViewProj, vec2 Uv, float Depth, vec2 DepthSize)
{
  vec3 World0 = TaaUnproject(InvViewProj, Uv, Depth);
  vec3 World1 = TaaUnproject(InvViewProj, Uv + vec2(0.0, 1.0 / max(DepthSize.y, 1.0)), Depth);
  float Footprint = length(World1 - World0);
  float ViewDepth = TaaViewDepth(InvViewProj, Uv, Depth);
  vec2 Ndc = Uv * 2.0 - 1.0;
  vec4 Clip0 = InvViewProj * vec4(Ndc, Depth, 1.0);
  vec4 Clip1 = InvViewProj * vec4(Ndc, Depth + 1.0e-3, 1.0);
  float Slope = (Clip1.w - Clip0.w) / 1.0e-3;
  float Intercept = Clip0.w - Slope * Depth;
  if (abs(Slope) > 1.0e-12 && ViewDepth > 0.0)
  {
    float NewW = 1.0 / max(ViewDepth + Footprint, 1.0e-6);
    float NewDepth = (NewW - Intercept) / Slope;
    return abs(NewDepth - Depth);
  }
  return max(Depth * 1.0e-4, 1.0e-7);
}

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
  vec2 DepthSize = vec2(textureSize(uTsrDepth, 0));
  vec2 VelSize = vec2(textureSize(uTsrVelocity, 0));
  bool bLowRes = (LowSize.x + 0.5 < SizeF.x) || (LowSize.y + 0.5 < SizeF.y);

  // WAVE 2C: the input pixel-center alignment. The projection jitter was applied at the INPUT raster
  // resolution, so the jitter's UV offset is `JitterPixels / LowSize` (when the input is 100% this is
  // exactly the pre-2C `JitterPixels / SizeF`). `InputPPCo` is UE `TSRUpdateHistory.usf:684-746`:
  // `I * InputSize + InputJitter`, and `InputPKK = floor(InputPPCo) + 0.5` is the nearest input pixel
  // center, so `dInputKO = InputPPCo - InputPKK` is the sub-pixel offset in INPUT pixels.
  vec2 JitterUv = uTsr.uTsrJitter.xy / max(LowSize, vec2(1.0));
  vec2 InputPPCo = Uv * LowSize + uTsr.uTsrJitter.xy;
  vec2 InputPKK = floor(InputPPCo) + 0.5;

  // ── 1) THE RECONSTRUCTION: the low-resolution internal image becomes a target-resolution one ──
  // 100% keeps the pre-2C Catmull-Rom path: at a texel centre (jitter 0) it is the exact identity, so
  // the existing 100% TSR contracts are unchanged. Below 100% the UE 5.6 5-sample
  // `ComputeSampleWeight` + `HdrWeight4` kernel reconstructs the high frequencies.
  vec3 CurrentMin = vec3(0.0);
  vec3 CurrentMax = vec3(0.0);
  vec3 Current;
  if (bLowRes)
  {
    // The UE 5.6 5-sample filter supplies the HDR-weighted min/max that feed the history clamp box
    // (the anti-ringing contract), but its spatial reconstruction is a nearest-biased 5-tap whose
    // phase-dependent response the GPU MSE contract showed is LESS accurate than bilinear on a
    // band-limited signal. The spatial value therefore comes from the existing jitter-aware
    // Catmull-Rom cubic (the same partition-of-unity / ramp-exact kernel the 100% path uses),
    // evaluated at the jitter-aligned continuous input coordinate `InputPPCo / LowSize`.
    vec3 FilterMin = vec3(0.0);
    vec3 FilterMax = vec3(0.0);
    vec3 Filtered = PostProcessTsrLowResFilter(uTsrInternalColor, InputPPCo, LowSize,
      SizeF.x / max(LowSize.x, 1.0), FilterMin, FilterMax);
    CurrentMin = min(FilterMin, Filtered);
    CurrentMax = max(FilterMax, Filtered);
    vec2 AlignedUv = InputPPCo / max(LowSize, vec2(1.0));
    Current = PostProcessTsrReconstruct(uTsrInternalColor, AlignedUv, LowSize, uTsr.uTsrUpscale.x);
  }
  else
  {
    Current = PostProcessTsrReconstruct(uTsrInternalColor, Uv, LowSize, uTsr.uTsrUpscale.x);
    CurrentMin = Current;
    CurrentMax = Current;
  }

  // ── 2) The reset path: publish the reconstruction verbatim (the first frame / a cut / a resize) ──
  // ONLY the reset bypasses the temporal accumulate, exactly as TAA now does: `Depth == 0` (the far
  // plane) is a legitimate background sample, not a reason to drop the history.
  ivec2 DepthHi = ivec2(max(DepthSize, vec2(1.0))) - 1;
  ivec2 DepthTexel = clamp(ivec2(floor(Uv * DepthSize)), ivec2(0), DepthHi);
  float Depth = texelFetch(uTsrDepth, DepthTexel, 0).r;
  // The history alpha channel carries the previous frame's LINEAR VIEW DEPTH (background 0); every
  // consumer of the pair reads `.rgb`. See `KTaaComputeBody.glsl` for the same contract.
  float ViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, Uv - JitterUv, Depth);
  float StoreDepth = (Depth > 0.0) ? clamp(ViewDepth, 0.0, 65000.0) : 0.0;
  if (uTsr.uTsrReprojection.w > 0.5)
  {
    imageStore(uTsrDestination, Texel, vec4(Current, StoreDepth));
    return;
  }

  // ── 3) The LOW-RESOLUTION 3x3 neighbourhood. ONE set of nine fetches feeds BOTH statistics: the
  //      YCoCg variance-clip box (in the Karis-compressed domain, so a bright outlier cannot dominate
  //      the temporal average) AND the thin-geometry contrast the shading rejection needs (raw luma).
  //      The neighbourhood is centered on the input pixel the output pixel's centre maps to
  //      (`InputPKK` below 100%; the old `ivec2(Uv * LowSize)` at 100%).
  ivec2 LowHi = ivec2(max(LowSize, vec2(1.0))) - 1;
  ivec2 LowTexel = bLowRes ? clamp(ivec2(floor(InputPKK)), ivec2(0), LowHi)
    : clamp(ivec2(Uv * LowSize), ivec2(0), LowHi);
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
  if (bLowRes)
  {
    // UE `TSRUpdateHistory.usf:1228-1256`: the min/max of the SAMPLED input feed the history clamp box,
    // which is what keeps the 5-sample reconstruction from ringing on a high-contrast edge.
    vec3 SampleMin = TaaYCoCgFromRgb(TaaTonemapKaris(max(CurrentMin, vec3(0.0))));
    vec3 SampleMax = TaaYCoCgFromRgb(TaaTonemapKaris(max(CurrentMax, vec3(0.0))));
    BoxMin = min(BoxMin, SampleMin);
    BoxMax = max(BoxMax, SampleMax);
  }

  // ── 4) DEPTH DILATION + THE REPROJECTION FIELD ────────────────────────────────────────────────
  // `TSRDepthVelocityAnalysis.ush:256-322`: a Cross (center + the two orthogonal opposite pairs)
  // Reverse-Z maximum with a slope guard. `DepthVariation > max(DepthDiff * 0.25, DeviceZError)` only
  // dilates a real depth edge, never a smooth slope (which would otherwise steal motion across a wall).
  // The depth and velocity lookups use THEIR OWN extents (`DepthSize` / `VelSize`), never the output
  // texel: a low-res depth texture indexed by a full-res texel would be out of bounds.
  float DeviceZError = PostProcessTsrDeviceZError(uTsr.uTsrCurrInvViewProj, Uv, Depth, DepthSize);
  float ClosestDepth = Depth;
  ivec2 ClosestOffset = ivec2(0);
  ivec2 PairOffsets[2] = ivec2[2](ivec2(1, 0), ivec2(0, 1));
  for (int PairIndex = 0; PairIndex < 2; ++PairIndex)
  {
    ivec2 PairOffset = PairOffsets[PairIndex];
    float Z0 = texelFetch(uTsrDepth, clamp(DepthTexel + PairOffset, ivec2(0), DepthHi), 0).r;
    float Z1 = texelFetch(uTsrDepth, clamp(DepthTexel - PairOffset, ivec2(0), DepthHi), 0).r;
    float DepthDiff = abs(Z1 - Z0);
    float DepthVariation = (Z0 + Z1) * 0.5 - Depth;
    if (DepthVariation > max(DepthDiff * 0.25, DeviceZError))
    {
      if (Z0 > ClosestDepth)
      {
        ClosestDepth = Z0;
        ClosestOffset = PairOffset;
      }
      if (Z1 > ClosestDepth)
      {
        ClosestDepth = Z1;
        ClosestOffset = -PairOffset;
      }
    }
  }
  ivec2 ClosestDepthTexel = clamp(DepthTexel + ClosestOffset, ivec2(0), DepthHi);
  vec2 ClosestUv = (vec2(ClosestDepthTexel) + 0.5) / max(DepthSize, vec2(1.0));
  // WAVE 2C: a pixel with NO surface of its own (the far plane, Depth == 0) that sits next to a MOVING
  // closer surface must not borrow that surface's depth / velocity. Doing so reprojected a revealed
  // background pixel with the foreground's motion, so it sampled a previous history that carried the
  // foreground's reconstruction bleed and ghosted. The background's own motion is the only one that
  // leads back to the same world location, and the disocclusion test below then sees the previous
  // foreground's stored view depth and rejects the history. A background pixel next to a STATIC
  // closer surface keeps the dilation: that is the sub-pixel edge anti-aliasing contract the old
  // behaviour (and the 1px Halton edge contract) relies on.
  if (Depth <= 0.0 && ClosestOffset != ivec2(0) && ClosestDepth > 0.0 && uTsr.uTsrMisc.y > 0.5)
  {
    ivec2 NeighbourVelHi = ivec2(max(VelSize, vec2(1.0))) - 1;
    ivec2 NeighbourVelocityTexel = clamp(ivec2(floor(ClosestUv * VelSize)), ivec2(0), NeighbourVelHi);
    vec2 NeighbourVelocity = texelFetch(uTsrVelocity, NeighbourVelocityTexel, 0).rg;
    if (dot(NeighbourVelocity, NeighbourVelocity) > 1.0e-12)
    {
      ClosestDepth = 0.0;
      ClosestOffset = ivec2(0);
      ClosestDepthTexel = DepthTexel;
      ClosestUv = (vec2(DepthTexel) + 0.5) / max(DepthSize, vec2(1.0));
    }
  }

  vec2 MotionUv = vec2(0.0);
  if (ClosestDepth > 0.0)
  {
    vec3 World = TaaUnproject(uTsr.uTsrCurrInvViewProj, ClosestUv - JitterUv, ClosestDepth);
    vec2 PrevUnjittered = TaaProject(uTsr.uTsrPrevViewProj, World);
    MotionUv = PrevUnjittered - (ClosestUv - JitterUv);
  }
  else
  {
    vec2 Unjittered = Uv - JitterUv;
    vec4 FarPoint = uTsr.uTsrCurrInvViewProj * vec4(Unjittered * 2.0 - 1.0, 0.0, 1.0);
    vec4 PrevClip = uTsr.uTsrPrevViewProj * FarPoint;
    vec2 PrevUnjittered = Unjittered;
    if (abs(PrevClip.w) > 1.0e-8)
    {
      PrevUnjittered = (PrevClip.xy / PrevClip.w) * 0.5 + 0.5;
    }
    MotionUv = PrevUnjittered - Unjittered;
  }

  ivec2 VelHi = ivec2(max(VelSize, vec2(1.0))) - 1;
  ivec2 VelocityTexel = clamp(ivec2(floor(ClosestUv * VelSize)), ivec2(0), VelHi);
  vec2 VelocityUv = vec2(0.0);
  vec2 HistoryUv;
  if (uTsr.uTsrMisc.y > 0.5)
  {
    // A velocity buffer is authoritative for anything the depth cannot describe (skinned geometry), and
    // its contract is `PrevUv - CurrUv` in UNJITTERED UV. The history grid is fixed: no jitter correction.
    // The DILATED (closest-depth) texel's velocity is used so a moving foreground edge owns the lookup;
    // the optional reprojection-field smoothing then votes around THAT texel, not around the background
    // texel that would outvote it.
    VelocityUv = texelFetch(uTsrVelocity, VelocityTexel, 0).rg;
    if (uTsr.uTsrReprojection.z > 0.5)
    {
      VelocityUv = PostProcessTsrSmoothVelocity(VelocityTexel, uTsrVelocity, VelSize, VelocityUv,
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
      vec3 CurrWorld = TaaUnproject(uTsr.uTsrCurrInvViewProj, Uv - JitterUv, Depth);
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
      float ReprojectedViewDepth = TaaViewDepth(uTsr.uTsrCurrInvViewProj, DepthUv - JitterUv,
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

  // WAVE 2C: the low-resolution path accumulates a denser sub-pixel grid, so its steady-state history
  // ceiling is raised by `1 / RenderScale^2` (the same asymmetry UE's `HistorySampleCount` has):
  //   effectiveSamples = baselineSamples / scale^2
  //   maxWeight        = 1 - 1 / effectiveSamples = 1 - (1 - WeightMax) * scale^2
  // The disocclusion override and the shading-rejection multiplier BELOW still collapse it instantly.
  float WeightMax = uTsr.uTsrWeights.y;
  if (bLowRes)
  {
    float ScaleSq = clamp((LowSize.x * LowSize.y) / max(SizeF.x * SizeF.y, 1.0), 0.0, 1.0);
    WeightMax = 1.0 - (1.0 - WeightMax) * ScaleSq;
  }
  float Speed = length(VelocityUv * SizeF) * max(uTsr.uTsrWeights.w, 0.0);
  float HistoryWeight = mix(uTsr.uTsrWeights.x, WeightMax, 1.0 / (1.0 + (Speed * 0.125)));
  if (uTsr.uTsrMisc.y > 0.5)
  {
    float Discontinuity = TaaVelocityDiscontinuity(uTsrVelocity, VelocityTexel, VelSize);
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
