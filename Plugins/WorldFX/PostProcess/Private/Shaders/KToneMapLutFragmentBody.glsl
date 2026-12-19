layout(location = 0) out vec4 OutColor;

// WAVE 2C: the ACES 3D-LUT tone-map fragment (`PostProcess.ToneMapLut.Fragment`).
//
// The LUT bake already contains WhiteBalance -> AP1 ColorCorrect -> BlueCorrect -> complete UE 5.6
// FilmToneMap -> BlueCorrectInv -> sRGB OETF. This pass therefore:
//   1. composites the Bloom. With the physical Bloom armed (`uBloomAdvControl.z`) the split is
//      ENERGY-CONSERVING: `Scene * (1 - f) + Bloom * f`, `f = clamp(BloomIntensity, 0, 1)`
//      (UE `BloomFinalizeApplyConstants.usf:22-41`). The legacy `Scene + Bloom * Intensity` is used
//      only when the physical path is off.
//   2. multiplies the exposure ONCE (`uExposure.x`) and applies the vignette;
//   3. encodes the linear colour into the LUT's log domain and samples the 32^3 texture with the UE
//      half-texel grid: `UVW = LinToLog(max(Color, 0) + LogToLin(0)) * (31/32) + 0.5/32`;
//   4. adds 1 LSB of IGN dither in the ENCODED domain. The sampled value is already sRGB-encoded, so
//      no OETF is applied here (that would double-encode the darks).
//
// BINDINGS: 0 = uPost (from the snippet), 1 = uBloomAdv, 4 = uSceneColor, 5 = uBloom,
//           6 = sampler3D uColorGradingLut, 12 = readonly ExposureReadBuffer.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uBloom;
layout(binding = 6) uniform sampler3D uColorGradingLut;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uPost.uPostViewport.zw;
  vec3 Scene = max(texture(uSceneColor, Uv).rgb, vec3(0.0));
  vec3 Bloom = max(texture(uBloom, Uv).rgb, vec3(0.0));

  vec3 Color;
  if (uBloomAdv.uBloomAdvControl.z > 0.5)
  {
    float Fraction = clamp(uBloomAdv.uBloomAdvControl.y, 0.0, 1.0);
    Color = Scene * (1.0 - Fraction) + Bloom * Fraction;
  }
  else
  {
    Color = Scene + Bloom * uPost.uPostBloom.z;
  }

  Color = max(Color, vec3(0.0)) * max(uExposure.x, 0.0);
  Color = PostProcessVignette(Color, Uv, uPost.uPostWhiteBalance.w, uPost.uPostLift.w);

  vec3 LogColor = PostProcessLinToLog(max(Color, vec3(0.0)) + PostProcessLogToLin(vec3(0.0)));
  vec3 Uvw = LogColor * (31.0 / 32.0) + (0.5 / 32.0);
  vec3 Encoded = clamp(texture(uColorGradingLut, Uvw).rgb, vec3(0.0), vec3(1.0));

  vec2 Pixel = Uv * uPost.uPostViewport.xy;
  Encoded += vec3(PostProcessIgn(Pixel, 0.0) - 0.5) * (uPost.uPostGamma.w / 255.0);
  Encoded = clamp(Encoded, vec3(0.0), vec3(1.0));

  float Luma = dot(Encoded, vec3(0.299, 0.587, 0.114));
  OutColor = vec4(Encoded, Luma);
}
