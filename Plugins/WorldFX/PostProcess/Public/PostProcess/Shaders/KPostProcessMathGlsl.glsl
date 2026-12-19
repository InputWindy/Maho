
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C: the UE 5.6 ACES / physical-Bloom / histogram exposure math (binding-free)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The CPU mirrors live in `Private/PostProcessMath.h` (`LogToLin`, `LinToLog`, `FilmToneMapAP1`,
// `UeEyeAdaptationM`, `UeHistogramAverageLogLuminance`, `UeComputeEyeAdaptation`, `PhysicalBloomBlend`).
// Sources: `TonemapCommon.ush:105-310`, `ACESCommon.ush:17-299`, `GammaCorrectionCommon.ush:80-110`,
// `PostProcessHistogramCommon.ush:128-219`. GLSL matrices are COLUMN-major in the constructor: every
// matrix below is the transpose-of-rows spelling of the row-major CPU constant of the same name.

const float KPP_INV_LN10 = 0.4342944819032518;
const vec3 KPP_AP1_RGB2Y = vec3(0.2722287168, 0.6740817658, 0.0536895174);
const mat3 KPP_SRGB_2_AP1 = mat3(
  0.6130974024, 0.0701937225, 0.0206155929,
  0.3395231461, 0.9163538791, 0.1095697729,
  0.0473794514, 0.0134523986, 0.8698146341);
const mat3 KPP_AP1_2_SRGB = mat3(
   1.7050509926, -0.1302564175, -0.0240033568,
  -0.6217921205,  1.1408047365, -0.1289689761,
  -0.0832588722, -0.0105483190,  1.1529723328);
const mat3 KPP_AP1_2_AP0 = mat3(
   0.6954522414,  0.0447945634, -0.0055258826,
   0.1406786965,  0.8596711185,  0.0040252103,
   0.1638690622,  0.0955343182,  1.0015006723);
const mat3 KPP_AP0_2_AP1 = mat3(
   1.4514393161, -0.0765537734,  0.0083161484,
  -0.2365107469,  1.1762296998, -0.0060324498,
  -0.2149285693, -0.0996759264,  0.9977163014);
const mat3 KPP_XYZ_2_AP1 = mat3(
   1.6410233797, -0.6636628587,  0.0117218943,
  -0.3248032942,  1.6153315917, -0.0082844420,
  -0.2364246952,  0.0167563477,  0.9883948585);
const mat3 KPP_SRGB_2_XYZ = mat3(
   0.4123907993,  0.2126390059,  0.0193308187,
   0.3575843394,  0.7151686788,  0.1191947798,
   0.1804807884,  0.0721923154,  0.9505321522);
const mat3 KPP_XYZ_2_SRGB = mat3(
   3.2409699419, -0.9692436363,  0.0556300797,
  -1.5373831776,  1.8759675015, -0.2039769589,
  -0.4986107603,  0.0415550574,  1.0569715142);

// `GammaCorrectionCommon.ush:80-110`: the 14-stop log domain the 3D LUT is baked AND sampled in.
const float KPP_LOG_LINEAR_RANGE = 14.0;
const float KPP_LOG_LINEAR_GREY = 0.18;
const float KPP_LOG_EXPOSURE_GREY = 444.0;

vec3 PostProcessLogToLin(vec3 LogColor)
{
  return exp2((LogColor - KPP_LOG_EXPOSURE_GREY / 1023.0) * KPP_LOG_LINEAR_RANGE)
    * KPP_LOG_LINEAR_GREY;
}

vec3 PostProcessLinToLog(vec3 LinearColor)
{
  vec3 LogColor = log2(max(LinearColor, vec3(1.0e-20))) / KPP_LOG_LINEAR_RANGE
    - log2(KPP_LOG_LINEAR_GREY) / KPP_LOG_LINEAR_RANGE
    + KPP_LOG_EXPOSURE_GREY / 1023.0;
  return clamp(LogColor, vec3(0.0), vec3(1.0));
}

// The ACES RRT helpers (`ACESCommon.ush:146-299`).
float PostProcessAcesRgbToSaturation(vec3 Rgb)
{
  float MinRgb = min(min(Rgb.r, Rgb.g), Rgb.b);
  float MaxRgb = max(max(Rgb.r, Rgb.g), Rgb.b);
  return (max(MaxRgb, 1.0e-10) - max(MinRgb, 1.0e-10)) / max(MaxRgb, 1.0e-2);
}

float PostProcessAcesRgbToYc(vec3 Rgb, float RadiusWeight)
{
  float Chroma = sqrt(max(Rgb.b * (Rgb.b - Rgb.g) + Rgb.g * (Rgb.g - Rgb.r)
    + Rgb.r * (Rgb.r - Rgb.b), 0.0));
  return (Rgb.b + Rgb.g + Rgb.r + RadiusWeight * Chroma) / 3.0;
}

float PostProcessAcesSigmoidShaper(float X)
{
  float T = max(1.0 - abs(0.5 * X), 0.0);
  return 0.5 * (1.0 + sign(X) * (1.0 - T * T));
}

float PostProcessAcesGlowForward(float YcIn, float GlowGainIn, float GlowMid)
{
  if (YcIn <= (2.0 / 3.0) * GlowMid)
  {
    return GlowGainIn;
  }
  if (YcIn >= 2.0 * GlowMid)
  {
    return 0.0;
  }
  return GlowGainIn * (GlowMid / max(YcIn, 1.0e-8) - 0.5);
}

float PostProcessAcesRgbToHue(vec3 Rgb)
{
  float Hue = 0.0;
  if (!(Rgb.r == Rgb.g && Rgb.g == Rgb.b))
  {
    Hue = (180.0 / 3.14159265358979323846)
      * atan(sqrt(3.0) * (Rgb.g - Rgb.b), 2.0 * Rgb.r - Rgb.g - Rgb.b);
  }
  if (Hue < 0.0)
  {
    Hue += 360.0;
  }
  return clamp(Hue, 0.0, 360.0);
}

float PostProcessAcesCenterHue(float Hue, float CenterHue)
{
  float Centered = Hue - CenterHue;
  if (Centered < -180.0)
  {
    Centered += 360.0;
  }
  else if (Centered > 180.0)
  {
    Centered -= 360.0;
  }
  return Centered;
}

// The complete UE 5.6 `FilmToneMap` in AP1: AP1 -> AP0 -> glow / red modifier -> AP0 -> AP1 ->
// pre-desaturate 0.96 -> toe / straight / shoulder (log10) -> post-desaturate 0.93. The input is
// ALREADY AP1 (the LUT bake converted before calling), so there is no sRGB wrapper here.
vec3 PostProcessFilmToneMapAP1(vec3 LinearColor, float FilmSlope, float FilmToe, float FilmShoulder,
  float FilmBlackClip, float FilmWhiteClip)
{
  float Slope = max(FilmSlope, 1.0e-3);
  float Toe = clamp(FilmToe, 0.0, 1.0);
  float Shoulder = clamp(FilmShoulder, 0.0, 1.0);
  float BlackClip = clamp(FilmBlackClip, 0.0, 1.0);
  float WhiteClip = clamp(FilmWhiteClip, 0.0, 1.0);

  vec3 ColorAP0 = KPP_AP1_2_AP0 * LinearColor;

  float Saturation = PostProcessAcesRgbToSaturation(ColorAP0);
  float YcIn = PostProcessAcesRgbToYc(ColorAP0, 1.75);
  float Shaper = PostProcessAcesSigmoidShaper((Saturation - 0.4) / 0.2);
  float AddedGlow = 1.0 + PostProcessAcesGlowForward(YcIn, 0.05 * Shaper, 0.08);
  ColorAP0 *= AddedGlow;

  {
    float Hue = PostProcessAcesRgbToHue(ColorAP0);
    float Centered = PostProcessAcesCenterHue(Hue, 0.0);
    float Inner = clamp(1.0 - abs(2.0 * Centered / 135.0), 0.0, 1.0);
    float Smoothed = Inner * Inner * (3.0 - 2.0 * Inner);
    float HueWeight = Smoothed * Smoothed;
    ColorAP0.r += HueWeight * Saturation * (0.03 - ColorAP0.r) * (1.0 - 0.82);
  }

  vec3 Working = max(KPP_AP0_2_AP1 * ColorAP0, vec3(0.0));
  float WorkingLuma = dot(Working, KPP_AP1_RGB2Y);
  Working = mix(vec3(WorkingLuma), Working, 0.96);

  float ToeScale = max(1.0 + BlackClip - Toe, 1.0e-4);
  float ShoulderScale = max(1.0 + WhiteClip - Shoulder, 1.0e-4);
  float InMatch = 0.18;
  float OutMatch = 0.18;
  float ToeMatch = 0.0;
  if (Toe > 0.8)
  {
    ToeMatch = (1.0 - Toe - OutMatch) / Slope + log(InMatch) * KPP_INV_LN10;
  }
  else
  {
    float Bt = (OutMatch + BlackClip) / ToeScale - 1.0;
    float Ratio = (1.0 + Bt) / max(1.0 - Bt, 1.0e-6);
    ToeMatch = log(InMatch) * KPP_INV_LN10
      - 0.5 * log(max(Ratio, 1.0e-6)) * (ToeScale / Slope);
  }
  float StraightMatch = (1.0 - Toe) / Slope - ToeMatch;
  float ShoulderMatch = Shoulder / Slope - StraightMatch;

  vec3 LogColor = log(max(Working, vec3(1.0e-8))) * KPP_INV_LN10;
  vec3 StraightColor = Slope * (LogColor + StraightMatch);
  vec3 ToeColor = vec3(-BlackClip)
    + (2.0 * ToeScale) / (1.0 + exp((-2.0 * Slope / ToeScale) * (LogColor - ToeMatch)));
  vec3 ShoulderColor = vec3(1.0 + WhiteClip)
    - (2.0 * ShoulderScale) / (1.0 + exp((2.0 * Slope / ShoulderScale)
      * (LogColor - ShoulderMatch)));
  vec3 ToeSelected = mix(StraightColor, ToeColor, step(LogColor, vec3(ToeMatch)));
  vec3 ShoulderSelected = mix(StraightColor, ShoulderColor, step(vec3(ShoulderMatch), LogColor));

  vec3 T = clamp((LogColor - ToeMatch) / (ShoulderMatch - ToeMatch), vec3(0.0), vec3(1.0));
  T = (ShoulderMatch < ToeMatch) ? (1.0 - T) : T;
  T = (3.0 - 2.0 * T) * T * T;
  vec3 Tone = mix(ToeSelected, ShoulderSelected, T);
  Tone = mix(vec3(dot(Tone, KPP_AP1_RGB2Y)), Tone, 0.93);
  return max(Tone, vec3(0.0));
}

// `TonemapCommon.ush:529-610`: Planckian locus, D illuminant, the isothermal tint offset, Bradford.
vec2 PostProcessPlanckianLocusChromaticity(float Temp)
{
  float U = (0.860117757 + 1.54118254e-4 * Temp + 1.28641212e-7 * Temp * Temp)
    / (1.0 + 8.42420235e-4 * Temp + 7.08145163e-7 * Temp * Temp);
  float V = (0.317398726 + 4.22806245e-5 * Temp + 4.20481691e-8 * Temp * Temp)
    / (1.0 - 2.89741816e-5 * Temp + 1.61456053e-7 * Temp * Temp);
  float Denominator = 2.0 * U - 8.0 * V + 4.0;
  return vec2(3.0 * U / Denominator, 2.0 * V / Denominator);
}

vec2 PostProcessDIlluminantChromaticity(float Temp)
{
  Temp *= 1.4388 / 1.438;
  float OneOverTemp = 1.0 / Temp;
  float X = Temp <= 7000.0
    ? 0.244063 + (0.09911e3 + (2.9678e6 - 4.6070e9 * OneOverTemp) * OneOverTemp) * OneOverTemp
    : 0.237040 + (0.24748e3 + (1.9018e6 - 2.0064e9 * OneOverTemp) * OneOverTemp) * OneOverTemp;
  float Y = -3.0 * X * X + 2.87 * X - 0.275;
  return vec2(X, Y);
}

vec2 PostProcessPlanckianIsothermal(float Temp, float Tint)
{
  float U = (0.860117757 + 1.54118254e-4 * Temp + 1.28641212e-7 * Temp * Temp)
    / (1.0 + 8.42420235e-4 * Temp + 7.08145163e-7 * Temp * Temp);
  float V = (0.317398726 + 4.22806245e-5 * Temp + 4.20481691e-8 * Temp * Temp)
    / (1.0 - 2.89741816e-5 * Temp + 1.61456053e-7 * Temp * Temp);
  float Ud = (-1.13758118e9 - 1.91615621e6 * Temp - 1.53177 * Temp * Temp)
    / max(1.41213984e6 + 1189.62 * Temp + Temp * Temp, 1.0e-6);
  float Vd = (1.97471536e9 - 705674.0 * Temp - 308.607 * Temp * Temp)
    / max(6.19363586e6 - 179.456 * Temp + Temp * Temp, 1.0e-6);
  vec2 Uvd = normalize(vec2(Ud, Vd) + vec2(1.0e-20, 0.0));
  U += Uvd.y * Tint * 0.05;
  V += -Uvd.x * Tint * 0.05;
  float Denominator = 2.0 * U - 8.0 * V + 4.0;
  return vec2(3.0 * U / Denominator, 2.0 * V / Denominator);
}

mat3 PostProcessChromaticAdaptation(vec2 SrcXy, vec2 DstXy)
{
  const mat3 ConeResponse = mat3(
     0.8951, -0.7502,  0.0389,
     0.2664,  1.7135, -0.0685,
    -0.1614,  0.0367,  1.0296);
  const mat3 InvConeResponse = mat3(
     0.9869929,  0.4323053, -0.0085287,
    -0.1470543,  0.5183603,  0.0400428,
     0.1599627,  0.0492912,  0.9684867);
  vec3 SrcXyz = vec3(SrcXy.x / max(SrcXy.y, 1.0e-10), 1.0,
    (1.0 - SrcXy.x - SrcXy.y) / max(SrcXy.y, 1.0e-10));
  vec3 DstXyz = vec3(DstXy.x / max(DstXy.y, 1.0e-10), 1.0,
    (1.0 - DstXy.x - DstXy.y) / max(DstXy.y, 1.0e-10));
  vec3 SrcCone = ConeResponse * SrcXyz;
  vec3 DstCone = ConeResponse * DstXyz;
  mat3 VonKries = mat3(DstCone.x / max(SrcCone.x, 1.0e-10), 0.0, 0.0,
    0.0, DstCone.y / max(SrcCone.y, 1.0e-10), 0.0,
    0.0, 0.0, DstCone.z / max(SrcCone.z, 1.0e-10));
  return InvConeResponse * VonKries * ConeResponse;
}

vec3 PostProcessUeWhiteBalance(vec3 LinearColor, float WhiteTemp, float WhiteTint,
  float IsTemperatureWhiteBalance)
{
  vec2 Daylight = PostProcessDIlluminantChromaticity(WhiteTemp);
  vec2 Planckian = PostProcessPlanckianLocusChromaticity(WhiteTemp);
  vec2 SrcWhite = (WhiteTemp < 4000.0) ? Planckian : Daylight;
  vec2 D65White = vec2(0.31270, 0.32900);
  SrcWhite += PostProcessPlanckianIsothermal(WhiteTemp, WhiteTint) - Planckian;
  if (IsTemperatureWhiteBalance < 0.5)
  {
    vec2 Swap = SrcWhite;
    SrcWhite = D65White;
    D65White = Swap;
  }
  mat3 Adaptation = PostProcessChromaticAdaptation(SrcWhite, D65White);
  mat3 Matrix = KPP_XYZ_2_SRGB * Adaptation * KPP_SRGB_2_XYZ;
  return Matrix * LinearColor;
}

// `PostProcessCombineLUTs.usf:88-140` AP1 ColorCorrect (global multipliers in the `.w` components).
vec3 PostProcessAcesColorCorrect(vec3 WorkingColor, vec4 ColorSaturation, vec4 ColorContrast,
  vec4 ColorGamma, vec4 ColorGain, vec4 ColorOffset)
{
  float Luma = dot(WorkingColor, KPP_AP1_RGB2Y);
  WorkingColor = max(vec3(0.0), mix(vec3(Luma), WorkingColor, ColorSaturation.xyz * ColorSaturation.w));
  WorkingColor = pow(max(WorkingColor * (1.0 / 0.18), vec3(1.0e-8)),
    ColorContrast.xyz * ColorContrast.w) * 0.18;
  WorkingColor = pow(max(WorkingColor, vec3(1.0e-8)),
    1.0 / max(ColorGamma.xyz * ColorGamma.w, vec3(1.0e-4)));
  WorkingColor = WorkingColor * (ColorGain.xyz * ColorGain.w) + (ColorOffset.xyz + ColorOffset.w);
  return WorkingColor;
}

// `PostProcessCombineLUTs.usf:225-253`: expand saturated colours between P3 and AP1.
vec3 PostProcessExpandGamutAP1(vec3 ColorAP1, float ExpandGamut)
{
  const mat3 Wide2Xyz = mat3(
     0.5441691,  0.2394656, -0.0023439,
     0.2395926,  0.7021530,  0.0361834,
     0.1666943,  0.0583814,  1.0552183);
  float LumaAP1 = dot(ColorAP1, KPP_AP1_RGB2Y);
  vec3 ChromaAP1 = ColorAP1 / max(LumaAP1, 1.0e-8);
  float ChromaDistSqr = dot(ChromaAP1 - 1.0, ChromaAP1 - 1.0);
  float ExpandAmount = (1.0 - exp2(-4.0 * ChromaDistSqr))
    * (1.0 - exp2(-4.0 * ExpandGamut * LumaAP1 * LumaAP1));
  mat3 ExpandMat = KPP_XYZ_2_AP1 * Wide2Xyz * KPP_AP1_2_SRGB;
  return mix(ColorAP1, ExpandMat * ColorAP1, ExpandAmount);
}

// UE `GammaCorrectionCommon.ush:16-52` sRGB OETF with the reference's own threshold.
vec3 PostProcessLinearToSrgbUe(vec3 Color)
{
  Color = clamp(Color, 0.0, 1.0);
  vec3 Low = Color * 12.92;
  vec3 High = 1.055 * pow(max(Color, vec3(1.0e-8)), vec3(1.0 / 2.4)) - 0.055;
  return mix(High, Low, step(Color, vec3(0.00313067)));
}

// UE 5.6 Karis quad weight (`PostProcessTonemap.usf:893-936`): `Luma4 = 2G + R + B`, `1 / (Luma4 + 4)`.
float PostProcessKarisWeight4(vec3 Color)
{
  float Luma4 = 2.0 * Color.g + Color.r + Color.b;
  return max(0.0001, 1.0 / (Luma4 + 4.0));
}

// `isfinite` + `clamp(0, 64000)` for an HDR scene colour (the FP16-safe Bloom entry guard).
vec3 PostProcessSafeHdr(vec3 Color)
{
  if (any(isnan(Color)) || any(isinf(Color)))
  {
    return vec3(0.0);
  }
  return clamp(Color, vec3(0.0), vec3(64000.0));
}

// UE 5.6 `CalculateEyeAdaptationLuminance` default: uniform weights, clamped to the histogram floor.
float PostProcessUeLuminance(vec3 Color)
{
  return dot(Color, vec3(1.0 / 3.0));
}
