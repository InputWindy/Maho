
// ── Maho lens kernels: bilateral local exposure + velocity motion blur + diaphragm DOF ──────────

float PostProcessLensLog2Luminance(vec3 Color)
{
  return log2(max(PostProcessLuminance(max(Color, vec3(0.0))), 1.0e-6));
}

// ONE bilateral tap. Call it for every neighbour (and for the centre itself) and keep the two
// accumulators: the spatial gaussian is `exp(-d^2 / (2 sigma_s^2))` and the range gaussian is
// `exp(-(dLuma)^2 / (2 sigma_r^2))` in STOPS of log2 luminance. The range term is the whole point: a
// bright window contributes almost nothing to the average of the dark alley beside it, so the alley is
// lifted WITHOUT the window becoming the reason, which is exactly what a plain gaussian gets wrong.
void PostProcessLocalExposureAccumulate(float NeighbourLogLuminance, float DistancePixels,
  float CenterLogLuminance, float SpatialSigma, float LuminanceSigma, inout float Sum, inout float Weight)
{
  float Spatial = max(SpatialSigma, 1.0e-3);
  float Range = max(LuminanceSigma, 1.0e-3);
  float Delta = NeighbourLogLuminance - CenterLogLuminance;
  float W = exp(-(DistancePixels * DistancePixels) / (2.0 * Spatial * Spatial))
    * exp(-(Delta * Delta) / (2.0 * Range * Range));
  Sum += NeighbourLogLuminance * W;
  Weight += W;
}

// THE LOCAL EXPOSURE GAIN of one pixel, from the bilateral average of its log2 luminance.
//   `-DetailCompression * detail` COMPRESSES the local contrast (a pixel brighter than its neighbourhood
//   is pulled down, a darker one is lifted); `HighlightTame` pulls a bright REGION down and `ShadowLift`
//   lifts a dark one, so the shadow is preserved without the highlight clipping.
float PostProcessLocalExposureGain(float CenterLogLuminance, float BilateralAverage,
  float DetailCompression, float HighlightTame, float ShadowLift, float HighlightPivot, float ShadowPivot,
  float MinGain, float MaxGain)
{
  float Detail = CenterLogLuminance - BilateralAverage;
  float Highlight = max(BilateralAverage - HighlightPivot, 0.0);
  float Shadow = max(ShadowPivot - BilateralAverage, 0.0);
  float LogGain = (-DetailCompression * Detail) - (HighlightTame * Highlight) + (ShadowLift * Shadow);
  float Low = max(MinGain, 1.0e-4);
  float High = max(MaxGain, Low);
  return clamp(exp2(LogGain), Low, High);
}

// ONE motion-blur tap's UV offset: the velocity scaled by the shutter fraction, clamped so the FINISHED
// length never exceeds `MaxBlurPixels` (the clamp has to be applied to `length * shutter`, not to the raw
// velocity, or a 180-degree shutter would silently halve the cap), times the symmetric tap position
// `(i + 0.5) / N - 0.5`.
vec2 PostProcessMotionBlurOffset(vec2 VelocityUv, vec2 Size, float ShutterFraction,
  float MaxBlurPixels, int SampleCount, int Index)
{
  float Shutter = clamp(ShutterFraction, 0.0, 4.0);
  float PixelLength = length(VelocityUv * max(Size, vec2(1.0)));
  float RawLength = PixelLength * Shutter;
  float Scale = (RawLength > 1.0e-6) ? min(1.0, max(MaxBlurPixels, 0.0) / RawLength) : 0.0;
  vec2 Direction = VelocityUv * Shutter * Scale;
  float N = float(max(SampleCount, 1));
  float T = (float(Index) + 0.5) / N - 0.5;
  return Direction * T;
}

// The matching TENT reconstruction weight, normalized so the whole kernel sums to exactly 1.
float PostProcessMotionBlurWeight(int SampleCount, int Index)
{
  int N = max(SampleCount, 1);
  float Total = 0.0;
  for (int Tap = 0; Tap < N; ++Tap)
  {
    float T = (float(Tap) + 0.5) / float(N) - 0.5;
    Total += max(1.0 - abs(2.0 * T), 0.0);
  }
  float T = (float(Index) + 0.5) / float(N) - 0.5;
  return max(1.0 - abs(2.0 * T), 0.0) / max(Total, 1.0e-5);
}

// THE CIRCLE OF CONFUSION of a view depth, from the real thin-lens formula:
//   `c = A * f * |S2 - S1| / (S2 * (S1 - f))`  with `A = f / N`,
// in millimetres on the sensor, converted to pixels through the sensor height and the render height.
// Positive means "in front of the focus plane", negative "behind it", and a depth exactly at the focus
// distance is exactly zero -- which is the property the acceptance suite pins.
float PostProcessCircleOfConfusion(float ViewDepthMeters, float FocalLengthMm, float FStop,
  float FocusDistanceMeters, float SensorHeightMm, float MaxCoCPixels, float ResolutionHeight)
{
  float F = max(FocalLengthMm, 1.0e-3);
  float N = max(FStop, 1.0e-3);
  float S1 = max(FocusDistanceMeters, 1.0e-3) * 1000.0;
  float S2 = max(ViewDepthMeters, 1.0e-4) * 1000.0;
  float CoCMm = ((F * F) / N) * abs(S2 - S1) / (S2 * max(S1 - F, 1.0e-3));
  float Pixels = CoCMm / max(SensorHeightMm, 1.0e-3) * max(ResolutionHeight, 1.0);
  Pixels = min(Pixels, max(MaxCoCPixels, 0.0));
  return (S2 < S1) ? Pixels : -Pixels;
}
