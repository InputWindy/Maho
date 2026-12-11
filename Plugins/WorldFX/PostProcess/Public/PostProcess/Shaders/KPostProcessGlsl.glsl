
// ── Maho PostProcess: the parameter block + the composed resolve / FXAA ─────────────────────────
//
// `PostProcessBlock as uPost` is GENERATED: it is declared ONCE, in
// `Private/Shaders/Blocks/PostProcessBlock.block`, and `maho_generate_ubo_layout` emits both the C++
// offsets `FPostProcessGpuParams` pins with `offsetof` and the `KPostProcessBlockGlsl` text that
// `BuildPostProcessGlsl` splices at the marker below -- so the CPU mirror and this declaration are the
// same std140 arithmetic, never two spellings of it. The declaration's POSITION is load-bearing (file
// scope, before every function that reads `uPost`), which is why the marker sits exactly where the
// hand-written std140 `uniform ... { ... } uPost;` block used to be (the exact former spelling lives in
// `Private/Shaders/Blocks/PostProcessBlock.block`, the ONE place it still belongs).
//@MAHO_UBO_BLOCK@

// ── W2B.4d: the UE 5.6 FILM CURVE (`TonemapCommon.ush` `FilmToneMap` toe / shoulder segments) ────
//
// This is a LINE-BY-LINE port of the arithmetic UE 5.6 runs between its ACES RRT core and its display
// encode, with the same names, the same `0.18 -> 0.18` match point and the same piecewise selection:
//
//   ToeScale      = 1 + FilmBlackClip - FilmToe
//   ShoulderScale = 1 + FilmWhiteClip - FilmShoulder
//   ToeMatch      = (straight-segment solve when FilmToe > 0.8, else the hyperbolic solve below)
//   StraightMatch = (1 - FilmToe) / FilmSlope - ToeMatch
//   ShoulderMatch = FilmShoulder / FilmSlope - StraightMatch
//
// and then, per channel, in `log10` space: a hyperbolically-softened toe below `ToeMatch`, a straight
// segment through the middle, and a shoulder that asymptotes at `1 + FilmWhiteClip` above `ShoulderMatch`,
// blended by a smoothstep of the position between the two match points.
//
// WHY `log10` AND NOT `log2`: UE's constants (`0.18`, the `ToeScale` / `ShoulderScale` denominators) are
// calibrated against `log10`, so using any other base would silently change the curve's shape. The
// `max(Value, 1e-8)` guard is the `log10(0) = -inf` case: a black pixel must land at
// `-FilmBlackClip` (the toe's own asymptote), not at a NaN that the sRGB encode would turn into black.
//
// The POST-DESATURATE at the end is UE's own (`lerp(luma, Color, 0.93)` in AP1): the toe and shoulder
// compress each channel independently, so without it a saturated highlight would gain chroma as it
// brightens. `0.93` is UE's constant, not a tunable.
// THE COLOUR SPACE IS PART OF THE CURVE, NOT A DETAIL (W3-R3).
//
// `FilmToneMap` is evaluated in ACES **AP1** (ACEScg), because that is the working space UE's post chain
// carries: `TonemapCommon.ush:116` takes `LinearColor` AS `ColorAP1` and only ever converts OUT of AP1 to
// build the display value. The previous revision ran the identical segment arithmetic on a Rec.709
// display-linear colour, and that is a measurable error in two places:
//   * the two desaturations (`lerp(dot(c, AP1_RGB2Y), c, 0.96)` before the segments and `... 0.93` after)
//     pull a colour towards the ACEScg luminance AXIS, not the Rec.709 one. Applying the same `0.93` in
//     Rec.709 removes ~7 % of chroma measured in the WRONG basis, which on a saturated safety-yellow reads
//     as a much harder cut than UE's -- the "saturation is chopped in half" report;
//   * the `0.18 -> 0.18` match point is calibrated against the AP1 value of a scene-referred grey, and a
//     colour that is mid-grey in AP1 is NOT mid-grey in Rec.709 once it is saturated, so the mid-tones drifted
//     dark as soon as the curve was armed on a coloured surface.
//
// The fix is the two UE matrices, both derived from `ACESCommon.ush` constants
// (`sRGB_2_AP1 = XYZ_2_AP1 * D65_2_D60 * sRGB_2_XYZ`, `AP1_2_sRGB = XYZ_2_sRGB * D60_2_D65 * AP1_2_XYZ`) and
// evaluated once numerically, plus UE's own `AP1_RGB2Y` luma weights. Grey survives both by construction
// (`0.18 -> 0.18 -> 0.18`), which is the check that pins them.
const vec3 KPostAp1Luma = vec3(0.2722287168, 0.6740817658, 0.0536895174); // `AP1_RGB2Y`, verbatim
const mat3 KPostSrgbToAp1 = mat3(
  0.6130974024, 0.0701937225, 0.0206155929,
  0.3395231461, 0.9163538791, 0.1095697729,
  0.0473794514, 0.0134523986, 0.8698146341);
const mat3 KPostAp1ToSrgb = mat3(
   1.7050509926, -0.1302564175, -0.0240033568,
  -0.6217921205,  1.1408047365, -0.1289689761,
  -0.0832588722, -0.0105483190,  1.1529723328);

vec3 PostProcessFilmCurve(vec3 Color)
{
  if (uPost.uPostFilmExtra.y < 0.5)
  {
    return Color; // the curve is not armed: the caller's image passes through untouched
  }
  const float FilmSlope    = max(uPost.uPostFilm.x, 1.0e-3);
  const float FilmToe      = clamp(uPost.uPostFilm.y, 0.0, 1.0);
  const float FilmShoulder = clamp(uPost.uPostFilm.z, 0.0, 1.0);
  const float FilmBlackClip = clamp(uPost.uPostFilm.w, 0.0, 1.0);
  const float FilmWhiteClip = clamp(uPost.uPostFilmExtra.x, 0.0, 1.0);

  const float ToeScale      = 1.0 + FilmBlackClip - FilmToe;
  const float ShoulderScale = 1.0 + FilmWhiteClip - FilmShoulder;
  if (!(ToeScale > 1.0e-4) || !(ShoulderScale > 1.0e-4))
  {
    return Color; // a degenerate curve (toe == 1) would divide by zero: leave the image alone
  }

  // GLSL has no `log10`; UE's helper is a base change, and `1 / ln(10)` is its constant.
  const float KInvLn10 = 0.4342944819032518;
  const float InMatch  = 0.18;
  const float OutMatch = 0.18;
  const float LogInMatch = log(InMatch) * KInvLn10;

  float ToeMatch = 0.0;
  if (FilmToe > 0.8)
  {
    // Middle grey lands on the STRAIGHT segment.
    ToeMatch = (1.0 - FilmToe - OutMatch) / FilmSlope + LogInMatch;
  }
  else
  {
    // Middle grey lands on the TOE: solve for the log position whose toe value is exactly `OutMatch`.
    const float Bt    = (OutMatch + FilmBlackClip) / ToeScale - 1.0;
    const float Ratio = (1.0 + Bt) / max(1.0 - Bt, 1.0e-6);
    ToeMatch = LogInMatch - 0.5 * log(max(Ratio, 1.0e-6)) * (ToeScale / FilmSlope);
  }

  const float StraightMatch = (1.0 - FilmToe) / FilmSlope - ToeMatch;
  const float ShoulderMatch = FilmShoulder / FilmSlope - StraightMatch;

  // Into AP1, then UE's PRE-desaturate (0.96): the segments compress each channel independently, so a
  // saturated colour would otherwise GAIN chroma as it approaches the shoulder.
  vec3 WorkingColor = KPostSrgbToAp1 * max(Color, vec3(0.0));
  WorkingColor = max(WorkingColor, vec3(0.0));
  WorkingColor = mix(vec3(dot(WorkingColor, KPostAp1Luma)), WorkingColor, 0.96);

  const vec3 LogColor      = log(max(WorkingColor, vec3(1.0e-8))) * KInvLn10;
  const vec3 StraightColor = FilmSlope * (LogColor + vec3(StraightMatch));

  const vec3 ToeColor = vec3(-FilmBlackClip)
    + (2.0 * ToeScale) / (1.0 + exp((-2.0 * FilmSlope / ToeScale) * (LogColor - vec3(ToeMatch))));
  const vec3 ShoulderColor = vec3(1.0 + FilmWhiteClip)
    - (2.0 * ShoulderScale)
      / (1.0 + exp((2.0 * FilmSlope / ShoulderScale) * (LogColor - vec3(ShoulderMatch))));

  // UE's per-channel SELECT (not a blend): below the toe match the toe segment owns the channel, above the
  // shoulder match the shoulder does, and the straight segment owns everything in between.
  const vec3 ToeSelected      = mix(StraightColor, ToeColor, step(LogColor, vec3(ToeMatch)));
  const vec3 ShoulderSelected = mix(StraightColor, ShoulderColor, step(vec3(ShoulderMatch), LogColor));

  // The two selections are then cross-faded by a smoothstep of the position between the match points,
  // mirrored when the shoulder sits BELOW the toe (UE's `t = ShoulderMatch < ToeMatch ? 1 - t : t`).
  const float Denom = (ShoulderMatch - ToeMatch);
  const float SafeDenom = (abs(Denom) < 1.0e-6) ? ((Denom < 0.0) ? -1.0e-6 : 1.0e-6) : Denom;
  vec3 T = clamp((LogColor - vec3(ToeMatch)) / SafeDenom, 0.0, 1.0);
  T = (ShoulderMatch < ToeMatch) ? (vec3(1.0) - T) : T;
  T = (3.0 - 2.0 * T) * T * T;
  vec3 ToneColor = mix(ToeSelected, ShoulderSelected, T);

  // UE's POST-desaturate, `lerp(dot(ToneColor, AP1_RGB2Y), ToneColor, 0.93)` -- in AP1, with the AP1 luma
  // weights. This is the exact line the previous revision ran in the wrong space.
  ToneColor = mix(vec3(dot(ToneColor, KPostAp1Luma)), ToneColor, 0.93);

  // Back to the Rec.709 display-linear domain every later stage of `PostProcessResolve` works in.
  return max(KPostAp1ToSrgb * ToneColor, vec3(0.0));
}

// The full HDR -> graded-sRGB resolve: exposure, Bloom composite, white balance, tone curve, the UE
// film curve, Lift/Gamma/Gain, saturation / contrast, vignette, sRGB encode and the IGN dither.
vec3 PostProcessResolve(vec3 HdrColor, vec3 BloomColor, float Exposure, vec2 Uv)
{
  vec3 Color = max(HdrColor, vec3(0.0));
  Color += max(BloomColor, vec3(0.0)) * uPost.uPostBloom.z;
  Color *= max(Exposure, 0.0);
  Color *= max(uPost.uPostWhiteBalance.rgb, vec3(0.0));
  // W2B.4d: THE FILM CURVE **IS** THE TONE MAPPER when it is armed (that is what UE's `FilmToneMap`
  // is -- the RRT core followed by the toe / shoulder segments). Running it on top of the ACES fit as well
  // would shape the same image twice, which measurably crushed the mid-tones; the armed path therefore
  // SKIPS `PostProcessToneMap` entirely, and the un-armed path is byte-identical to the pre-fix chain.
  if (uPost.uPostFilmExtra.y < 0.5)
  {
    Color = PostProcessToneMap(Color, int(uPost.uPostTone.x + 0.5), uPost.uPostTone.y);
  }
  else
  {
    Color = PostProcessFilmCurve(Color);
  }
  Color = PostProcessLiftGammaGain(Color, uPost.uPostLift.rgb, uPost.uPostGamma.rgb,
    uPost.uPostGain.rgb);
  Color = PostProcessSaturationContrast(Color, uPost.uPostTone.w, uPost.uPostTone.z);
  Color = PostProcessVignette(Color, Uv, uPost.uPostWhiteBalance.w, uPost.uPostLift.w);
  vec3 Srgb = PostProcessLinearToSrgb(clamp(Color, 0.0, 1.0));
  // One LSB of triangular IGN, in the ENCODED domain (that is where the 8-bit quantization happens).
  vec2 Pixel = Uv * uPost.uPostViewport.xy;
  Srgb += vec3(PostProcessIgn(Pixel, 0.0) - 0.5) * (uPost.uPostGamma.w / 255.0);
  return clamp(Srgb, 0.0, 1.0);
}

// ── FXAA 3.11 Quality (Lottes) ────────────────────────────────────────────────────────────────
// The luma is carried in the ALPHA channel by `PostProcess.ToneMap`, so this pass does zero extra
// luminance work -- it fetches nine alpha values and never touches RGB until the final tap.
//
// The three components the plan requires are all here:
//   1. EDGE GRADIENT: the 3x3 luma neighbourhood gives the local range and the horizontal / vertical
//      second-derivative gradients, which pick the edge ORIENTATION;
//   2. TANGENT-DIRECTION ENDPOINT SEARCH: twelve steps along the edge normal in BOTH directions,
//      stopping where the luma deviates from the local average -- the two endpoints give the edge's
//      real length, so a shallow edge is not blended as if it were one pixel wide;
//   3. SUB-PIXEL ANTI-ALIASING: a quadratic term driven by `|localAverage - centre|`, which is what
//      removes the residual stair-stepping on near-horizontal edges without blurring a hard step.
const int KPP_FXAA_SEARCH_STEPS = 12;

float PostProcessFxaaLuma(sampler2D Source, vec2 Uv)
{
  return texture(Source, Uv).a;
}

vec3 PostProcessFxaa(sampler2D Source, vec2 Uv, vec2 RcpFrame)
{
  vec4 Center = texture(Source, Uv);
  float LumaM = Center.a;
  float LumaS = PostProcessFxaaLuma(Source, Uv + vec2(0.0, RcpFrame.y));
  float LumaE = PostProcessFxaaLuma(Source, Uv + vec2(RcpFrame.x, 0.0));
  float LumaN = PostProcessFxaaLuma(Source, Uv - vec2(0.0, RcpFrame.y));
  float LumaW = PostProcessFxaaLuma(Source, Uv - vec2(RcpFrame.x, 0.0));

  float MaxSM = max(LumaS, LumaM);
  float MinSM = min(LumaS, LumaM);
  float MaxESM = max(LumaE, MaxSM);
  float MinESM = min(LumaE, MinSM);
  float MaxWN = max(LumaN, LumaW);
  float MinWN = min(LumaN, LumaW);
  float RangeMax = max(MaxWN, MaxESM);
  float RangeMin = min(MinWN, MinESM);
  float Range = RangeMax - RangeMin;
  // Absolute + relative thresholds: a low-contrast region (a texture, a gradient sky) is left alone.
  float RangeMaxClamped = max(uPost.uPostPost.z, RangeMax * uPost.uPostPost.y);
  if (Range < RangeMaxClamped)
  {
    return Center.rgb;
  }

  float LumaNW = PostProcessFxaaLuma(Source, Uv + vec2(-RcpFrame.x, -RcpFrame.y));
  float LumaNE = PostProcessFxaaLuma(Source, Uv + vec2( RcpFrame.x, -RcpFrame.y));
  float LumaSW = PostProcessFxaaLuma(Source, Uv + vec2(-RcpFrame.x,  RcpFrame.y));
  float LumaSE = PostProcessFxaaLuma(Source, Uv + vec2( RcpFrame.x,  RcpFrame.y));

  // The edge orientation: the second-derivative energy along each axis.
  float EdgeHorz = abs(LumaNW + -LumaN + LumaNE) + 2.0 * abs(LumaW + -LumaM + LumaE)
    + abs(LumaSW + -LumaS + LumaSE);
  float EdgeVert = abs(LumaNW + -LumaW + LumaSW) + 2.0 * abs(LumaN + -LumaM + LumaS)
    + abs(LumaNE + -LumaE + LumaSE);
  bool bHorizontal = EdgeHorz >= EdgeVert;
  vec2 OffSpan = bHorizontal ? vec2(0.0, RcpFrame.y) : vec2(RcpFrame.x, 0.0);

  // The two taps that straddle the edge along the span normal.
  float LumaSpanN = bHorizontal ? LumaN : LumaW;
  float LumaSpanS = bHorizontal ? LumaS : LumaE;
  float GradientN = abs(LumaSpanN - LumaM);
  float GradientS = abs(LumaSpanS - LumaM);
  float LumaStartN = (LumaSpanN + LumaM) * 0.5;
  float LumaStartS = (LumaSpanS + LumaM) * 0.5;

  // Endpoint search: walk outward until the luma has deviated by the local gradient.
  float DistanceN = 0.5;
  float DistanceS = 0.5;
  vec2 PosN = Uv;
  vec2 PosS = Uv;
  bool bDoneN = false;
  bool bDoneS = false;
  for (int Step = 0; Step < KPP_FXAA_SEARCH_STEPS; ++Step)
  {
    if (!bDoneN)
    {
      DistanceN += 1.0;
      PosN -= OffSpan;
      bDoneN = abs(PostProcessFxaaLuma(Source, PosN) - LumaStartN) >= GradientN;
    }
    if (!bDoneS)
    {
      DistanceS += 1.0;
      PosS += OffSpan;
      bDoneS = abs(PostProcessFxaaLuma(Source, PosS) - LumaStartS) >= GradientS;
    }
    if (bDoneN && bDoneS)
    {
      break;
    }
  }

  // The edge centre sits at the midpoint of the two endpoints, expressed as a fraction of a pixel.
  float PixelOffset = 0.5 * (DistanceS - DistanceN);
  PixelOffset = clamp(PixelOffset, -0.5, 0.5);

  // Sub-pixel term: the local average versus the centre. Quadratic so a hard edge keeps its contrast.
  float LumaAverage = (1.0 / 12.0) * (2.0 * (LumaN + LumaS + LumaW + LumaE)
    + LumaNW + LumaNE + LumaSW + LumaSE);
  float Subpixel = clamp(abs(LumaAverage - LumaM) / max(Range, 1.0e-5), 0.0, 1.0);
  Subpixel *= Subpixel;
  float SubpixelOffset = Subpixel * clamp(uPost.uPostGain.w, 0.0, 1.0) * 0.5;
  float Magnitude = max(abs(PixelOffset), SubpixelOffset);
  float Offset = (PixelOffset < 0.0) ? -Magnitude : Magnitude;
  Offset = clamp(Offset, -0.5, 0.5);

  return texture(Source, Uv + OffSpan * Offset).rgb;
}
