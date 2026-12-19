layout(local_size_x = 8, local_size_y = 8) in;

// WAVE 2C: the physically-based Bloom prefilter (`PostProcess.BloomPrefilterPhysical`).
//
// The legacy prefilter (`KBloomPrefilterBody`) weights its four taps with the Rec.709 Karis weight
// `1 / (1 + luminance)` and thresholds in scene-reference space. This pass is UE 5.6's mobile Karis
// average (`PostProcessTonemap.usf:893-936`): each tap is first made finite and clamped to 64000 (the
// R11G11B10F safe ceiling), then weighted with `1 / (Luma4 + 4)` where `Luma4 = R + 2G + B`, which is
// exactly `1 / (4 * (1 + Y))` and never overflows in half precision.
//
// The threshold is applied in the EYE-ADAPTED domain (`PostProcessBloom.usf:58-66`):
//   TotalLuminance = Luminance(Color) * Exposure
//   BloomAmount    = saturate((TotalLuminance - Threshold) * 0.5)
//   Out            = BloomAmount * Color
// The ramp width 2.0 is UE 5.6's fixed `* 0.5`; there is no authored knee on this path. The RESULT is
// kept in scene-radiance scale (the exposure is applied exactly once, by the tone map), which is the
// same contract as UE's `OneOverPreExposure` / `PreExposure` cancellation.
//
// BINDINGS: 0 = uPost (from the snippet), 1 = uBloomAdv (BloomAdvancedBlock), 4 = uSceneColor,
//           12 = ExposureReadBuffer (readonly), 20 = uDestination.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

layout(binding = 4)  uniform sampler2D uSceneColor;
layout(binding = 20, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size  = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2 Uv = (vec2(Texel) + 0.5) / vec2(Size);
  vec2 TexelSize = 1.0 / vec2(textureSize(uSceneColor, 0));

  vec3 C0 = PostProcessSafeHdr(texture(uSceneColor, Uv + vec2(-0.5, -0.5) * TexelSize).rgb);
  vec3 C1 = PostProcessSafeHdr(texture(uSceneColor, Uv + vec2( 0.5, -0.5) * TexelSize).rgb);
  vec3 C2 = PostProcessSafeHdr(texture(uSceneColor, Uv + vec2(-0.5,  0.5) * TexelSize).rgb);
  vec3 C3 = PostProcessSafeHdr(texture(uSceneColor, Uv + vec2( 0.5,  0.5) * TexelSize).rgb);

  float W0 = PostProcessKarisWeight4(C0);
  float W1 = PostProcessKarisWeight4(C1);
  float W2 = PostProcessKarisWeight4(C2);
  float W3 = PostProcessKarisWeight4(C3);
  vec3 Color = (C0 * W0 + C1 * W1 + C2 * W2 + C3 * W3)
    / max(W0 + W1 + W2 + W3, 1.0e-6);

  float Luminance = PostProcessLuminance(Color);
  if (uBloomAdv.uBloomAdvControl.w > 0.5)
  {
    Luminance *= max(uExposure.x, 0.0);
  }
  float Threshold = uPost.uPostBloom.x;
  float BloomAmount = clamp((Luminance - Threshold) * 0.5, 0.0, 1.0);

  imageStore(uDestination, Texel, vec4(Color * BloomAmount, 1.0));
}
