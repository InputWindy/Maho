layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// WAVE 2C: the ACES Filmic + Color Grading 32^3 3D LUT bake (`PostProcess.CombineLut`).
//
// This is the UE 5.6 `PostProcessCombineLUTs.usf:198-354` colour chain, in the SAME order, baked into
// a 32x32x32 RGBA16F storage image:
//
//   LogToLin(encoded) - LogToLin(0)
//   -> Bradford WhiteBalance (skipped at 6500 K / tint 0, exactly like UE's epsilon branch)
//   -> sRGB_2_AP1
//   -> ExpandGamut
//   -> AP1 ColorCorrect (saturation / contrast / gamma / gain / offset)
//   -> BlueCorrectAP1
//   -> FilmToneMap(ColorAP1)  [AP1 -> AP0 -> glow / red modifier -> AP0 -> AP1 -> 0.96 pre-desat ->
//                               toe / straight / shoulder in log10 -> 0.93 post-desat]
//   -> lerp(ColorAP1, ToneMapped, ToneCurveAmount)
//   -> BlueCorrectInvAP1
//   -> AP1_2_sRGB -> max(0) -> LinearToSrgb (the DEVICE encoding is part of the LUT)
//
// The tone-map fragment samples the result directly: it must NEVER apply a second sRGB encode.
// `lutSize` is read from `ColorGradingBlock.Misc.x` (32). `WhiteBalance.z` selects the temperature
// white-balance direction; the output device is sRGB (`Misc.y`).
//
// BINDING: 0 = ColorGradingBlock, 20 = rgba16f image3D uDestination.
//@MAHO_UBO_BLOCK@

layout(binding = 20, rgba16f) uniform image3D uDestination;

void main()
{
  ivec3 Id = ivec3(gl_GlobalInvocationID);
  ivec3 Size = imageSize(uDestination);
  if (Id.x >= Size.x || Id.y >= Size.y || Id.z >= Size.z)
  {
    return;
  }

  float LutSize = max(uColorGrading.uColorGradingMisc.x, 2.0);
  vec3 Neutral = vec3(Id) / (LutSize - 1.0);
  vec3 LinearColor = PostProcessLogToLin(Neutral) - PostProcessLogToLin(vec3(0.0));

  vec3 BalancedColor = LinearColor;
  float WhiteTemp = uColorGrading.uColorGradingWhiteBalance.x;
  float WhiteTint = uColorGrading.uColorGradingWhiteBalance.y;
  if (abs(WhiteTemp - 6500.0) > 1.0e-8 || abs(WhiteTint) > 1.0e-8)
  {
    BalancedColor = PostProcessUeWhiteBalance(LinearColor, WhiteTemp, WhiteTint,
      uColorGrading.uColorGradingWhiteBalance.z);
  }

  vec3 ColorAP1 = KPP_SRGB_2_AP1 * BalancedColor;

  float ExpandGamut = uColorGrading.uColorGradingFilmExtra.z;
  ColorAP1 = PostProcessExpandGamutAP1(ColorAP1, ExpandGamut);

  ColorAP1 = PostProcessAcesColorCorrect(ColorAP1, uColorGrading.uColorGradingSaturation,
    uColorGrading.uColorGradingContrast, uColorGrading.uColorGradingGamma,
    uColorGrading.uColorGradingGain, uColorGrading.uColorGradingOffset);

  const mat3 BlueCorrect = mat3(
     0.9404372683,  0.0083786969,  0.0005471261,
    -0.0183068787,  0.8286599939, -0.0008833746,
     0.0778696104,  0.1629613092,  1.0003362486);
  const mat3 BlueCorrectInv = mat3(
     1.06318,    -0.0106337,  -0.000590887,
     0.0233956,   1.20632,     0.00105248,
    -0.0865726,  -0.19569,     0.999538);
  mat3 BlueCorrectAP1 = KPP_AP0_2_AP1 * BlueCorrect * KPP_AP1_2_AP0;
  mat3 BlueCorrectInvAP1 = KPP_AP0_2_AP1 * BlueCorrectInv * KPP_AP1_2_AP0;
  float BlueCorrection = uColorGrading.uColorGradingFilmExtra.y;
  ColorAP1 = mix(ColorAP1, BlueCorrectAP1 * ColorAP1, BlueCorrection);

  vec3 ToneMappedColorAP1 = PostProcessFilmToneMapAP1(ColorAP1,
    uColorGrading.uColorGradingFilm.x, uColorGrading.uColorGradingFilm.y,
    uColorGrading.uColorGradingFilm.z, uColorGrading.uColorGradingFilm.w,
    uColorGrading.uColorGradingFilmExtra.x);
  ColorAP1 = mix(ColorAP1, ToneMappedColorAP1, uColorGrading.uColorGradingFilmExtra.w);

  ColorAP1 = mix(ColorAP1, BlueCorrectInvAP1 * ColorAP1, BlueCorrection);

  vec3 FilmColor = max(KPP_AP1_2_SRGB * ColorAP1, vec3(0.0));
  vec3 DeviceColor = PostProcessLinearToSrgbUe(FilmColor);
  imageStore(uDestination, Id, vec4(DeviceColor, 1.0));
}
