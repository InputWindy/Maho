
// ── Maho TSR: reconstruction + shading rejection + the reprojection field (no bindings) ──────────

// GLSL's `smoothstep`, spelled out (with the span guard) so the CPU mirror can reproduce it exactly.
float PostProcessTsrSmoothStep(float Edge0, float Edge1, float X)
{
  float Span = max(Edge1 - Edge0, 1.0e-4);
  float T = clamp((X - Edge0) / Span, 0.0, 1.0);
  return T * T * (3.0 - 2.0 * T);
}

// THE SPATIAL RECONSTRUCTION: the separable Catmull-Rom cubic, as 3x3 BILINEAR taps, the kernel that makes a
// 50% internal resolution look like a native one. Along each axis the four cubic taps collapse into THREE
// bilinear positions -- the two outer texels and the weighted middle pair -- whose weights are `W0`, `W3`
// and `W1 + W2`. That reduction is what makes the kernel a PARTITION OF UNITY (`W0 + W1 + W2 + W3 == 1`)
// that also carries the first moment (`-W0 + W2 + 2 W3 == F`), so a uniform image stays uniform and a
// LINEAR ramp is reproduced exactly. (The popular 5-tap "corner fold" has neither property: its weights sum
// to ~0.984 at F == 0.5, which darkens whatever it reconstructs -- the acceptance suite grades exactly this.)
// At a texel centre (`F == 0`) W0 == W3 == 0 and W1 == 1, so the taps collapse to the texel itself: a 100%
// render scale is the exact identity, which is what makes it a free path.
vec3 PostProcessTsrReconstruct(sampler2D LowRes, vec2 Uv, vec2 LowSize, float Sharpness)
{
  vec2 SafeSize = max(LowSize, vec2(1.0));
  vec2 SamplePosition = Uv * SafeSize;
  vec2 Texel1 = floor(SamplePosition - 0.5) + 0.5;
  vec2 Fraction = SamplePosition - Texel1;

  vec2 W0 = Fraction * (-0.5 + Fraction * (1.0 - 0.5 * Fraction));
  vec2 W1 = 1.0 + Fraction * Fraction * (-2.5 + 1.5 * Fraction);
  vec2 W2 = Fraction * (0.5 + Fraction * (2.0 - 1.5 * Fraction));
  vec2 W3 = Fraction * Fraction * (-0.5 + 0.5 * Fraction);

  vec2 W12 = max(W1 + W2, vec2(1.0e-5));

  // The three bilinear positions and their weights, per axis.
  float PositionX[3];
  float PositionY[3];
  PositionX[0] = (Texel1.x - 1.0) / SafeSize.x;
  PositionX[1] = (Texel1.x + (W2.x / W12.x)) / SafeSize.x;
  PositionX[2] = (Texel1.x + 2.0) / SafeSize.x;
  PositionY[0] = (Texel1.y - 1.0) / SafeSize.y;
  PositionY[1] = (Texel1.y + (W2.y / W12.y)) / SafeSize.y;
  PositionY[2] = (Texel1.y + 2.0) / SafeSize.y;
  float WeightX[3];
  float WeightY[3];
  WeightX[0] = W0.x;
  WeightX[1] = W12.x;
  WeightX[2] = W3.x;
  WeightY[0] = W0.y;
  WeightY[1] = W12.y;
  WeightY[2] = W3.y;

  vec3 Cubic = vec3(0.0);
  for (int Row = 0; Row < 3; ++Row)
  {
    for (int Column = 0; Column < 3; ++Column)
    {
      Cubic += texture(LowRes, vec2(PositionX[Column], PositionY[Row])).rgb
        * (WeightX[Column] * WeightY[Row]);
    }
  }

  vec3 Bilinear = texture(LowRes, Uv).rgb;
  return max(mix(Bilinear, Cubic, clamp(Sharpness, 0.0, 1.0)), vec3(0.0));
}

// The THIN-GEOMETRY signature: how much luma range the neighbourhood carries relative to its own
// maximum. A wire / railing / hair card shows a huge value here; a wall or a sky shows almost none.
float PostProcessTsrLocalContrast(float MinLuma, float MaxLuma)
{
  return clamp((MaxLuma - MinLuma) / max(abs(MaxLuma), 1.0e-5), 0.0, 1.0);
}

// THE SHADING REJECTION. `Raw` is the flicker term (a relative luminance swing above the threshold);
// `Protection` is the thin-geometry damping, which goes to 1.0 as the LOCAL CONTRAST crosses the
// protection window -- so a thin object keeps its history (and therefore its anti-aliasing) while a flat
// surface whose shading changed drops it (and therefore stops smearing). The return value multiplies the
// history weight: 0 = trust the history, 1 = drop it.
float PostProcessTsrShadingRejection(float CurrentLuma, float HistoryLuma, float LocalContrast,
  float Threshold, float ThinLow, float ThinHigh, float Strength)
{
  float Scale = max(max(CurrentLuma, HistoryLuma), 1.0e-5);
  float Delta = abs(CurrentLuma - HistoryLuma) / Scale;
  float T = clamp(Threshold, 0.0, 0.999);
  float Raw = clamp((Delta - T) / max(1.0 - T, 1.0e-4), 0.0, 1.0);
  float Low = clamp(ThinLow, 0.0, 1.0);
  float High = max(clamp(ThinHigh, 0.0, 1.0), Low + 1.0e-4);
  float Protection = PostProcessTsrSmoothStep(Low, High, clamp(LocalContrast, 0.0, 1.0));
  return clamp(Raw * (1.0 - Protection) * clamp(Strength, 0.0, 1.0), 0.0, 1.0);
}

// THE REPROJECTION FIELD: a MAJORITY VOTE over the 3x3 neighbourhood. Five of the eight neighbours
// agreeing with the centre (within `OutlierPixels`) makes the centre trustworthy, and the field is then
// only denoised toward the coherent average by `Strength`. FEWER than five makes the CENTRE the outlier --
// one broken velocity texel cannot outvote the eight around it -- and the coherent field REPLACES it
// outright, which is exactly what stops a single bad texel from streaking a pixel's history lookup.
vec2 PostProcessTsrSmoothVelocity(ivec2 Texel, sampler2D Velocity, vec2 Size, vec2 Center,
  float OutlierPixels, float Strength)
{
  ivec2 Hi = ivec2(max(Size, vec2(1.0))) - 1;
  vec2 CoherentSum = Center;
  float CoherentWeight = 1.0;
  int CoherentCount = 0;
  vec2 FieldSum = vec2(0.0);
  int FieldCount = 0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      if (OffsetX == 0 && OffsetY == 0)
      {
        continue;
      }
      ivec2 SampleTexel = clamp(Texel + ivec2(OffsetX, OffsetY), ivec2(0), Hi);
      vec2 Neighbour = texelFetch(Velocity, SampleTexel, 0).rg;
      FieldSum += Neighbour;
      ++FieldCount;
      if (length((Neighbour - Center) * max(Size, vec2(1.0))) > OutlierPixels)
      {
        continue;
      }
      CoherentSum += Neighbour * 0.5;
      CoherentWeight += 0.5;
      ++CoherentCount;
    }
  }
  if (CoherentCount >= 5)
  {
    return mix(Center, CoherentSum / max(CoherentWeight, 1.0e-5), clamp(Strength, 0.0, 1.0));
  }
  return FieldSum / max(float(FieldCount), 1.0);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C: the UE 5.6 low-resolution input reconstruction kernel
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `TSRKernels.ush:436-455`: the spatial weight is `saturate((0.9 * x2 - 1.9) * x2 + 1 + MinimalContribution)`
// where `x2 = saturate(UpscaleFactor^2 * |d|^2)` and `d` is the distance between the sample and the
// continuous input position, in INPUT pixels. The 5-sample layout and the `HdrWeight4` tone weight are
// `TSRUpdateHistory.usf:1109-1246`. The 100% path does NOT call these functions: it keeps the pre-2C
// Catmull-Rom identity, so the existing 100% TSR contracts stay byte-identical.

float PostProcessTsrSampleWeight(float UpscaleFactor, vec2 PixelDelta, float MinimalContribution)
{
  float U2 = UpscaleFactor * UpscaleFactor;
  float X2 = clamp(U2 * dot(PixelDelta, PixelDelta), 0.0, 1.0);
  return clamp((0.9 * X2 - 1.9) * X2 + (1.0 + MinimalContribution), 0.0, 1.0);
}

float PostProcessTsrHdrWeight4(vec3 Color)
{
  float Luma4 = 2.0 * Color.g + Color.r + Color.b;
  return max(0.0001, 1.0 / (Luma4 + 4.0));
}

// `TSRUpdateHistory.usf:1109-1246` input filter. `InputPPCo` is the continuous input pixel position
// (`Uv * LowSize + JitterPixels`), `LowSize` the input extent, `UpscaleFactor` the output/input ratio.
vec3 PostProcessTsrLowResFilter(sampler2D LowRes, vec2 InputPPCo, vec2 LowSize,
  float UpscaleFactor, out vec3 OutMin, out vec3 OutMax)
{
  vec2 SafeSize = max(LowSize, vec2(1.0));
  ivec2 Hi = ivec2(SafeSize) - 1;
  vec2 InputPKK = floor(InputPPCo) + 0.5;
  vec2 dKO = InputPPCo - InputPKK;
  vec2 KOSign = vec2((dKO.x < 0.0) ? -1.0 : 1.0, (dKO.y < 0.0) ? -1.0 : 1.0);
  vec2 SquareShape = vec2((abs(dKO.x) - 0.25 < 0.0) ? -1.0 : 1.0,
    (abs(dKO.y) - 0.25 < 0.0) ? -1.0 : 1.0);

  vec2 SampleOffset[5];
  SampleOffset[0] = vec2(0.0);
  SampleOffset[1] = vec2(KOSign.x, 0.0);
  SampleOffset[2] = vec2(0.0, KOSign.y);
  SampleOffset[3] = vec2(SquareShape.x * KOSign.x, clamp(SquareShape.x, 0.0, 1.0) * KOSign.y);
  SampleOffset[4] = vec2(clamp(SquareShape.y, 0.0, 1.0) * KOSign.x, SquareShape.y * KOSign.y);

  bool bDuplicated4 = (SquareShape.x + SquareShape.y) == 2.0;

  vec3 CenterColor = max(texelFetch(LowRes, clamp(ivec2(floor(InputPKK)), ivec2(0), Hi), 0).rgb,
    vec3(0.0));
  OutMin = CenterColor;
  OutMax = CenterColor;

  vec3 Filtered = vec3(0.0);
  float WeightSum = 0.0;
  for (int Sample = 0; Sample < 5; ++Sample)
  {
    vec2 SamplePosition = clamp(InputPKK + SampleOffset[Sample], vec2(0.5), SafeSize - 0.5);
    ivec2 SampleTexel = clamp(ivec2(floor(SamplePosition)), ivec2(0), Hi);
    vec3 SampleColor = max(texelFetch(LowRes, SampleTexel, 0).rgb, vec3(0.0));
    float SpatialWeight = PostProcessTsrSampleWeight(UpscaleFactor,
      SampleOffset[Sample] - dKO, 0.005);
    if (Sample == 4 && bDuplicated4)
    {
      SpatialWeight = 0.0;
    }
    float ToneWeight = PostProcessTsrHdrWeight4(SampleColor);
    Filtered += SampleColor * (SpatialWeight * ToneWeight);
    WeightSum += SpatialWeight * ToneWeight;
    if (Sample != 0)
    {
      OutMin = min(OutMin, SampleColor);
      OutMax = max(OutMax, SampleColor);
    }
  }
  Filtered /= max(WeightSum, 1.0e-6);
  return min(Filtered, vec3(16376.0));
}
