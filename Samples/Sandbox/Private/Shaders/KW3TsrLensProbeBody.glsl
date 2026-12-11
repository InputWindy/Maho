
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4) uniform sampler2D uLensScene;
layout(binding = 5) uniform sampler2D uLensDepth;
layout(binding = 6) uniform sampler2D uLensVelocity;
layout(binding = 20, rgba16f) uniform image2D uLensDestination;

void main()
{
  ivec2 Size = imageSize(uLensDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }
  vec2 SizeF = vec2(Size);
  vec2 Uv = (vec2(Texel) + 0.5) / SizeF;
  vec3 Color = texture(uLensScene, Uv).rgb;

  // 1) the bilateral local exposure
  float CenterLog = PostProcessLensLog2Luminance(Color);
  float Sum = 0.0;
  float Weight = 0.0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      vec2 SampleUv = Uv + (vec2(float(OffsetX), float(OffsetY)) / SizeF);
      PostProcessLocalExposureAccumulate(
        PostProcessLensLog2Luminance(texture(uLensScene, SampleUv).rgb),
        length(vec2(float(OffsetX), float(OffsetY))), CenterLog, uPost.uPostViewport.x,
        uPost.uPostViewport.y, Sum, Weight);
    }
  }
  float Average = (Weight > 0.0) ? (Sum / Weight) : CenterLog;
  Color *= PostProcessLocalExposureGain(CenterLog, Average, uPost.uPostBloom.x,
    uPost.uPostBloom.y, uPost.uPostBloom.z, uPost.uPostBloom.w, -4.0, 0.25, 4.0);

  // 2) the velocity-reconstruction motion blur
  vec2 Velocity = texture(uLensVelocity, Uv).rg;
  int Samples = 8;
  vec3 Blurred = vec3(0.0);
  for (int Tap = 0; Tap < Samples; ++Tap)
  {
    Blurred += texture(uLensScene,
      Uv + PostProcessMotionBlurOffset(Velocity, SizeF, uPost.uPostAdaptation.x,
        uPost.uPostAdaptation.y, Samples, Tap)).rgb * PostProcessMotionBlurWeight(Samples, Tap);
  }
  Color = max(Blurred, vec3(0.0));

  // 3) the diaphragm depth of field
  float Depth = texture(uLensDepth, Uv).r;
  float ViewDepth = 1.0 / max(Depth, 1.0e-4);
  float CoC = PostProcessCircleOfConfusion(ViewDepth, uPost.uPostTone.y, uPost.uPostTone.z,
    uPost.uPostTone.w, uPost.uPostAdaptation.z, uPost.uPostAdaptation.w, SizeF.y);
  Color = max(Color * (1.0 + (abs(CoC) * 1.0e-6)), vec3(0.0));

  imageStore(uLensDestination, Texel, vec4(Color, 1.0));
}
