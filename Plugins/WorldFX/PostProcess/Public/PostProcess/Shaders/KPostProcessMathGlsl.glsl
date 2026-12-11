
// ── Maho PostProcess: tone curves + soft knee + sRGB + dither (no bindings) ──────────────────────

// Rec.709 relative luminance (the weights every industrial exposure meter uses).
float PostProcessLuminance(vec3 Color)
{
  return dot(Color, vec3(0.2126, 0.7152, 0.0722));
}

// ── AgX ─────────────────────────────────────────────────────────────────────────────────────────
// The REAL AgX inset / outset matrices (Troy Sobotka, 2019). The inset is what makes a saturated
// highlight desaturate SMOOTHLY: a pure {50, 0, 0} is mixed into all three channels BEFORE the curve,
// so no channel can clip to a fluorescent yellow the way a per-channel curve does.
const mat3 KPP_AGX_INSET = mat3(
  0.856627153315983, 0.137318972929847, 0.11189821299995,
  0.0951212405381588, 0.761241990602591, 0.0767994186031903,
  0.0482516061458583, 0.101439036467562, 0.811302368396859);
const mat3 KPP_AGX_OUTSET = mat3(
  1.1271005818144368, -0.1413297634984383, -0.14132976349843826,
  -0.11060664309660323, 1.157823702216272, -0.11060664309660294,
  -0.016493938717834573, -0.016493938717834257, 1.2519364065950405);

// The log2 encoding window: 20 stops, from 0.00024 nits to 256 nits. 0.18 nits therefore lands on
// x = 0.4763, which is the pivot the contrast polynomial is calibrated around.
const float KPP_AGX_MIN_LOG2 = -12.0;
const float KPP_AGX_MAX_LOG2 = 8.0;
const float KPP_AGX_PIVOT    = 0.4763034406;

// The AgX base-contrast curve: a DEGREE-6 polynomial (c0 == 0), monotone on [0, 1] BY CONSTRUCTION
// (its six Bernstein control points are non-decreasing, which is a sufficient condition for a
// polynomial on [0, 1] to be monotone). It is calibrated so that 0.18 nits -> 0.133 display-linear
// (a filmic middle grey), 1 nit -> 0.26 and 256 nits -> 1.0.
float PostProcessAgxContrast(float X)
{
  float X2 = X * X;
  float X3 = X2 * X;
  float X4 = X3 * X;
  float X5 = X4 * X;
  float X6 = X5 * X;
  return 0.0248437500 * X
    + 0.6322448730 * X2
    - 1.7687988280 * X3
    + 3.4887845860 * X4
    + 0.4590235031 * X5
    - 1.8360978840 * X6;
}

// The monotone highlight shoulder: `Y` for `Y <= K`, and an asymptote-to-1 rational knee above it.
// Its value AND its first derivative are continuous at `K`, and it is strictly increasing, so the
// whole tone curve still is -- which is what a hard `clamp(Y, 0, 1)` would break.
float PostProcessHighlightShoulder(float Y)
{
  const float K = 0.95;
  if (Y <= K)
  {
    return Y;
  }
  float Denom = max(Y - K + (1.0 - K), 1.0e-4);
  return 1.0 - ((1.0 - K) * (1.0 - K)) / Denom;
}

vec3 PostProcessAgx(vec3 Color)
{
  Color = max(Color, vec3(0.0));
  Color = KPP_AGX_INSET * Color;
  Color = clamp((log2(max(Color, vec3(1.0e-10))) - KPP_AGX_MIN_LOG2)
    / (KPP_AGX_MAX_LOG2 - KPP_AGX_MIN_LOG2), 0.0, 1.0);
  Color = vec3(PostProcessAgxContrast(Color.r), PostProcessAgxContrast(Color.g),
    PostProcessAgxContrast(Color.b));
  Color = max(KPP_AGX_OUTSET * Color, vec3(0.0));
  return vec3(PostProcessHighlightShoulder(Color.r), PostProcessHighlightShoulder(Color.g),
    PostProcessHighlightShoulder(Color.b));
}

// ── ACES (Stephen Hill's RRT+ODT fit) ───────────────────────────────────────────────────────────
const mat3 KPP_ACES_INPUT = mat3(
  0.59719, 0.07600, 0.02840,
  0.35458, 0.90834, 0.13383,
  0.04823, 0.01566, 0.83777);
const mat3 KPP_ACES_OUTPUT = mat3(
   1.60475, -0.10208, -0.00327,
  -0.53108,  1.10813, -0.07276,
  -0.07367, -0.00605,  1.07602);

vec3 PostProcessAcesFitted(vec3 Color)
{
  Color = max(Color, vec3(0.0));
  Color = KPP_ACES_INPUT * Color;
  vec3 A = Color * (Color + 0.0245786) - 0.000090537;
  vec3 B = Color * (0.983729 * Color + 0.4329510) + 0.238081;
  Color = A / max(B, vec3(1.0e-6));
  Color = KPP_ACES_OUTPUT * Color;
  return vec3(PostProcessHighlightShoulder(Color.r), PostProcessHighlightShoulder(Color.g),
    PostProcessHighlightShoulder(Color.b));
}

// ── Extended Reinhard (the contrast baseline) ──────────────────────────────────────────────────
vec3 PostProcessReinhardExtended(vec3 Color, float WhitePoint)
{
  float W2 = max(WhitePoint * WhitePoint, 1.0e-4);
  Color = max(Color, vec3(0.0));
  vec3 Result = Color * (vec3(1.0) + Color / W2) / (vec3(1.0) + Color);
  return vec3(PostProcessHighlightShoulder(Result.r), PostProcessHighlightShoulder(Result.g),
    PostProcessHighlightShoulder(Result.b));
}

// The `EToneMapperType` switch every consumer shares (0 = AgX, 1 = ACES, 2 = Reinhard).
vec3 PostProcessToneMap(vec3 Color, int ToneMapper, float WhitePoint)
{
  if (ToneMapper == 1)
  {
    return PostProcessAcesFitted(Color);
  }
  if (ToneMapper == 2)
  {
    return PostProcessReinhardExtended(Color, WhitePoint);
  }
  return PostProcessAgx(Color);
}

// ── Bloom soft knee ────────────────────────────────────────────────────────────────────────────
// The COD:AW soft-knee curve. Continuous in value AND first derivative at both boundaries, which is
// what keeps the threshold from painting a visible ring around a bright light.
vec3 PostProcessBloomSoftKnee(vec3 Color, float Threshold, float Knee)
{
  float Luma = max(PostProcessLuminance(Color), 1.0e-6);
  float K = max(Knee, 0.0);
  float Soft = clamp(Luma - Threshold + K, 0.0, 2.0 * K);
  Soft = Soft * Soft / (4.0 * max(K, 1.0e-6));
  float Contribution = max(Soft, Luma - Threshold) / Luma;
  return max(Color * Contribution, vec3(0.0));
}

// ── sRGB + IGN dither ──────────────────────────────────────────────────────────────────────────
vec3 PostProcessLinearToSrgb(vec3 Color)
{
  Color = clamp(Color, 0.0, 1.0);
  vec3 Low = Color * 12.92;
  vec3 High = 1.055 * pow(max(Color, vec3(1.0e-8)), vec3(1.0 / 2.4)) - 0.055;
  return mix(High, Low, step(Color, vec3(0.0031308)));
}

// Interleaved Gradient Noise (Jimenez 2014): a per-pixel triangular-PDF dither. One LSB of amplitude
// is what removes the 8-bit banding an HDR sky gradient otherwise shows.
float PostProcessIgn(vec2 Pixel, float Frame)
{
  return fract(52.9829189 * fract(dot(Pixel, vec2(0.06711056, 0.00583715)) + Frame));
}

// ── Fantasy colour grading ────────────────────────────────────────────────────────────────────
// ASC-CDL: out = pow(in * gain + lift, 1 / gamma), evaluated in display-linear.
vec3 PostProcessLiftGammaGain(vec3 Color, vec3 Lift, vec3 Gamma, vec3 Gain)
{
  Color = max(Color * Gain + Lift, vec3(0.0));
  return pow(Color, vec3(1.0) / max(Gamma, vec3(1.0e-3)));
}

vec3 PostProcessSaturationContrast(vec3 Color, float Saturation, float Contrast)
{
  // Contrast pivots around middle grey, in display-linear, exactly where a colourist expects it.
  Color = (Color - vec3(0.18)) * Contrast + vec3(0.18);
  float Luma = PostProcessLuminance(max(Color, vec3(0.0)));
  return max(mix(vec3(Luma), Color, Saturation), vec3(0.0));
}

vec3 PostProcessVignette(vec3 Color, vec2 Uv, float Intensity, float Start)
{
  vec2 Centered = (Uv - 0.5) * 2.0;
  float Radius = length(Centered);
  float Begin = clamp(Start, 0.0, 1.0);
  float Falloff = 1.0 - smoothstep(Begin, 1.41421356, Radius);
  float Scale = mix(1.0, Falloff, clamp(Intensity, 0.0, 1.0));
  return Color * Scale;
}
