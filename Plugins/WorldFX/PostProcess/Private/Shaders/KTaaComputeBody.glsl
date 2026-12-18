
layout(local_size_x = 8, local_size_y = 8) in;

// The TAA block lives at `set 0, binding 0` of ITS OWN pipeline (see `FTaaGpuParams`). It is NOT the
// post-process block: the TAA kernel needs two 64-byte matrices that the frozen 224-byte
// `FPostProcessGpuParams` ABI can never carry, and adding them there would break every consumer that
// pins that block by `static_assert`.
// GENERATED (`Private/Shaders/Blocks/TaaBlock.block` -> `KTaaBlockGlsl`, spliced by `BuildTaaSource`):
// every member carries its own `layout(offset = N)` from the ONE std140 pass that also produced the
// `offsetof` numbers `IPostProcess.h` pins `FTaaGpuParams` with. The marker sits exactly where the
// hand-written std140 `TaaBlock` declaration (instance `uTaa`) used to be.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uDepth;
layout(binding = 6) uniform sampler2D uVelocity;
layout(binding = 7) uniform sampler2D uHistory;
layout(binding = 20, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2 SizeF = vec2(Size);
  vec2 Uv = (vec2(Texel) + 0.5) / SizeF;
  vec3 Current = texture(uSceneColor, Uv).rgb;
  float Depth = texture(uDepth, Uv).r;

  vec2 Jitter = uTaa.uTaaJitter.xy / SizeF;
  // `uTaaJitter.zw` (the previous frame's jitter) is retained in the uniform block for ABI / source
  // compatibility, but the history buffer lives on the FIXED output pixel grid, so it must NOT be added
  // to `HistoryUv` (that was the historical half-pixel drift).
  //
  // THE HISTORY ALPHA CHANNEL IS THE PREVIOUS FRAME'S LINEAR VIEW DEPTH. It used to be a constant 1.0:
  // the history pair is RGBA16F and every consumer reads `.rgb`, so the unused alpha now carries exactly
  // what the disocclusion test needs -- what surface the previous frame rendered at this history texel.
  // Linear view depth is binary16-safe after the 65000 clamp; background writes exactly 0.0.
  float ViewDepth = TaaViewDepth(uTaa.uTaaCurrInvViewProj, Uv - Jitter, Depth);
  float StoreDepth = (Depth > 0.0) ? clamp(ViewDepth, 0.0, 65000.0) : 0.0;

  // The reset path: publish the current frame and touch NOTHING else. This is the frame that
  // initialises the history (the first frame, a resize, a cut, an explicit `bResetTaaHistory`).
  // ONLY the reset bypasses the temporal accumulation: `Depth == 0` is the far plane (background),
  // not "no history" -- a 1px foliage / spire outline alternates between foreground and background
  // under the sub-pixel jitter, and clearing it on every background hit is exactly what kept such
  // contours from ever anti-aliasing.
  if (uTaa.uTaaMisc.y > 0.5)
  {
    imageStore(uDestination, Texel, vec4(Current, StoreDepth));
    return;
  }

  // ── 1) DEPTH DILATION (UE 5.6 `TemporalAA.usf:2036-2075`, TSR `TSRDilateVelocity.usf:177-226`) ──
  // Take the CLOSEST (maximum, Reverse-Z) depth in the 3x3 neighbourhood and its texel offset. A
  // background pixel next to a 1px foreground edge therefore borrows the foreground's depth and motion
  // instead of being treated as "nothing to accumulate"; the foreground pixel likewise borrows a closer
  // neighbour if one exists.
  float ClosestDepth = Depth;
  ivec2 ClosestTexel = Texel;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(Texel + ivec2(OffsetX, OffsetY), ivec2(0), Size - 1);
      float SampleDepth = texture(uDepth, (vec2(SampleTexel) + 0.5) / SizeF).r;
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
    // Re-project the CLOSEST neighbour's UNJITTERED position (its depth was rendered with this frame's
    // jitter, so the sample belongs to `ClosestUv - Jitter`) into the previous UNJITTERED view-proj.
    vec2 ClosestUv = (vec2(ClosestTexel) + 0.5) / SizeF;
    vec3 World = TaaUnproject(uTaa.uTaaCurrInvViewProj, ClosestUv - Jitter, ClosestDepth);
    vec2 PrevUnjittered = TaaProject(uTaa.uTaaPrevViewProj, World);
    MotionUv = PrevUnjittered - (ClosestUv - Jitter);
  }
  else
  {
    // The whole 3x3 is background (sky / far plane). It is still a real surface: re-project the far
    // plane through the homogeneous far point (`z = 0` in Reverse-Z) so a rotating camera moves the gap
    // correctly, and a static camera collapses to `MotionUv == 0` and `HistoryUv == Uv`.
    vec2 Unjittered = Uv - Jitter;
    vec4 FarPoint = uTaa.uTaaCurrInvViewProj * vec4(Unjittered * 2.0 - 1.0, 0.0, 1.0);
    vec4 PrevClip = uTaa.uTaaPrevViewProj * FarPoint;
    vec2 PrevUnjittered = Unjittered;
    if (abs(PrevClip.w) > 1.0e-8)
    {
      PrevUnjittered = (PrevClip.xy / PrevClip.w) * 0.5 + 0.5;
    }
    MotionUv = PrevUnjittered - Unjittered;
  }

  // ── 2) The history lookup on the FIXED output pixel grid ───────────────────────────────────────
  vec2 HistoryUv;
  if (uTaa.uTaaMisc.z > 0.5)
  {
    // A velocity buffer is authoritative for anything the depth cannot describe (skinned geometry).
    // Its contract is `PrevUv - CurrUv` in UNJITTERED UV, so NO jitter correction is added here. The
    // DILATED texel's velocity is used: sampling the centre would propagate the background's velocity
    // across a moving foreground edge and leave a smear there.
    HistoryUv = Uv + texelFetch(uVelocity, ClosestTexel, 0).rg;
  }
  else
  {
    // `MotionUv` maps the unjittered current position to the previous one; the history lookup starts at
    // the output pixel centre `Uv` (`Uv + MotionUv` is exactly `Uv` for a static camera).
    HistoryUv = Uv + MotionUv;
  }
  vec2 VelocityUv = HistoryUv - Uv;

  // Off-screen history is not history. `clamp` would smear the border texel across the whole frame.
  if (HistoryUv.x < 0.0 || HistoryUv.x > 1.0 || HistoryUv.y < 0.0 || HistoryUv.y > 1.0)
  {
    imageStore(uDestination, Texel, vec4(Current, StoreDepth));
    return;
  }

  // ── 3) The disocclusion tests ────────────────────────────────────────────────────────────────
  // The previous frame stored the linear view depth of the surface it rendered at the history texel.
  // Comparing that with the depth of TODAY's surface at this pixel (through the previous view-proj)
  // answers "is the history texel the same surface?" -- unlike comparing two CURRENT-frame depths,
  // which cannot tell a revealed background from a background that was always there.
  ivec2 HistoryTexel = clamp(ivec2(HistoryUv * SizeF), ivec2(0), Size - 1);
  float PrevHistoryViewDepth = texelFetch(uHistory, HistoryTexel, 0).a;
  bool bDisoccluded = false;
  bool bRevealedBackground = false;
  const float Threshold = uTaa.uTaaMisc.x;
  if (Depth > 0.0 && ViewDepth > 0.0)
  {
    if (PrevHistoryViewDepth <= 1.0e-4)
    {
      // Current foreground over a previous background: geometry now covers this pixel.
      bDisoccluded = true;
    }
    else
    {
      vec3 CurrWorld = TaaUnproject(uTaa.uTaaCurrInvViewProj, Uv - Jitter, Depth);
      vec4 PrevClip = uTaa.uTaaPrevViewProj * vec4(CurrWorld, 1.0);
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
    // The whole 3x3 is background while the previous frame at the history texel was a surface: the
    // object uncovered this region. A 1px contour keeps `ClosestDepth > 0` and is deliberately NOT
    // treated as a disocclusion -- the sub-pixel jitter phases still have to converge across it.
    bDisoccluded = true;
    bRevealedBackground = true;
  }
  // The historical current-frame depth comparison stays as a second check for the no-velocity path
  // (camera-only motion), where the current frame at the history lookup really is the same surface.
  // With a velocity buffer the current frame at `HistoryUv` is where the surface USED to be, so that
  // comparison would reject exactly the moving object it is supposed to reproject.
  if (!bDisoccluded && uTaa.uTaaMisc.z < 0.5 && Depth > 0.0 && ViewDepth > 0.0)
  {
    vec2 DepthUv = clamp(HistoryUv, vec2(0.0), vec2(1.0));
    float ReprojectedDepth = texture(uDepth, DepthUv).r;
    if (ReprojectedDepth > 0.0)
    {
      float ReprojectedViewDepth = TaaViewDepth(uTaa.uTaaCurrInvViewProj, DepthUv - Jitter,
        ReprojectedDepth);
      float DepthDelta = abs(ReprojectedViewDepth - ViewDepth) / max(ViewDepth, 1.0e-4);
      bDisoccluded = DepthDelta > Threshold;
    }
  }

  // ── 4) The 3x3 YCoCg variance clip in the Karis-compressed domain ───────────────────────────
  // Every sample (the neighbourhood statistics, the current texel and the history tap) is first mapped
  // through the reversible Karis compression, so a bright outlier cannot dominate the temporal average;
  // the result is decoded exactly back to linear HDR at the end.
  vec3 Minimum = vec3(3.0e38);
  vec3 Maximum = vec3(-3.0e38);
  vec3 Sum = vec3(0.0);
  vec3 SumSquares = vec3(0.0);
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(Texel + ivec2(OffsetX, OffsetY), ivec2(0), Size - 1);
      vec3 SampleRgb = texture(uSceneColor, (vec2(SampleTexel) + 0.5) / SizeF).rgb;
      vec3 Sample = TaaYCoCgFromRgb(TaaTonemapKaris(SampleRgb));
      Minimum = min(Minimum, Sample);
      Maximum = max(Maximum, Sample);
      Sum += Sample;
      SumSquares += Sample * Sample;
    }
  }
  vec3 Mean = Sum / 9.0;
  vec3 Deviation = sqrt(max((SumSquares / 9.0) - (Mean * Mean), vec3(0.0)));
  float Gamma = max(uTaa.uTaaWeights.z, 0.0);
  // The box is the AABB INTERSECTED with `mean +/- Gamma * sigma` -- see `PostProcessDetail::VarianceClip`.
  vec3 BoxMin = max(Minimum, Mean - Gamma * Deviation);
  vec3 BoxMax = min(Maximum, Mean + Gamma * Deviation);
  // Expand the box with the current sample: the variance box alone can exclude the centre, and a
  // clamped history that is pulled toward a box that excludes the current pixel is a self-inflicted
  // blur (UE 5.6 `TemporalAA.usf:1741-1742`).
  vec3 CurrentMapped = TaaTonemapKaris(Current);
  vec3 CurrentYCoCg = TaaYCoCgFromRgb(CurrentMapped);
  BoxMin = min(BoxMin, CurrentYCoCg);
  BoxMax = max(BoxMax, CurrentYCoCg);

  vec3 HistoryRaw = TaaCatmullRom5(uHistory, HistoryUv, SizeF);
  vec3 HistoryMapped = TaaTonemapKaris(HistoryRaw);
  vec3 HistoryYCoCg = TaaYCoCgFromRgb(HistoryMapped);
  // Ray-clip along History -> Current instead of a per-channel clamp: tighter and hue-preserving.
  vec3 ClippedHistoryMapped = TaaRgbFromYCoCg(
    TaaClipAabb(BoxMin, BoxMax, HistoryYCoCg, CurrentYCoCg));

  // ── 5) The speed-weighted history and the resolve ──────────────────────────────────────────────
  float Speed = length(VelocityUv * SizeF) * max(uTaa.uTaaWeights.w, 0.0);
  float HistoryWeight = mix(uTaa.uTaaWeights.x, uTaa.uTaaWeights.y, 1.0 / (1.0 + Speed * 0.125));
  if (uTaa.uTaaMisc.z > 0.5)
  {
    // A motion boundary is not a place to trust history: the same smooth attenuation the speed term
    // uses is applied to the 3x3 velocity disagreement (UE 5.6 `TSRDepthVelocityAnalysis.ush:541-600`).
    float Discontinuity = TaaVelocityDiscontinuity(uVelocity, ClosestTexel, SizeF);
    HistoryWeight *= 1.0 / (1.0 + Discontinuity * 0.125);
  }
  if (bDisoccluded)
  {
    // A truly uncovered background cannot keep ANY of the old surface; a 1px contour keeps the floor so
    // the jitter phases still accumulate an antialiased edge.
    HistoryWeight = bRevealedBackground ? 0.0 : uTaa.uTaaWeights.x;
  }
  HistoryWeight = clamp(HistoryWeight, 0.0, 1.0);

  vec3 ResolvedMapped = mix(CurrentMapped, ClippedHistoryMapped, HistoryWeight);
  vec3 Resolved = TaaUntonemapKaris(ResolvedMapped);
  imageStore(uDestination, Texel, vec4(max(Resolved, vec3(0.0)), StoreDepth));
}
