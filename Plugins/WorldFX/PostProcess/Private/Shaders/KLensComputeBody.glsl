
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4) uniform sampler2D uLensSceneColor;
layout(binding = 5) uniform sampler2D uLensDepth;
layout(binding = 6) uniform sampler2D uLensVelocity;
layout(binding = 20, rgba16f) uniform image2D uLensDestination;

// The lens block: the three kernels' scalars, packed so ONE pass can compose them. It sits at the SECOND
// uniform slot (`binding 1`), next to the `PostProcessBlock` at `binding 0` the math snippet declares.
// GENERATED (`Private/Shaders/Blocks/LensBlock.block` -> `KLensBlockGlsl`, spliced by `BuildLensSource`
// AFTER the `PostProcessBlock` at slot 0): every member carries its own `layout(offset = N)` from the
// ONE std140 pass that also produced the `offsetof` numbers `IPostProcess.h` pins `FPostProcessLensBlock`
// with. The marker sits exactly where the hand-written std140 `LensBlock` declaration (instance `uLens`)
// used to be.
//@MAHO_UBO_BLOCK@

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
  vec3 Color = texture(uLensSceneColor, Uv).rgb;

  // ── 1) The bilateral local exposure: a 3x3 spatial x range average in STOPS ──────────────────
  if (uLens.uLensLocalExposure.x > 0.5)
  {
    float CenterLog = PostProcessLensLog2Luminance(Color);
    float Sum = 0.0;
    float Weight = 0.0;
    for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
    {
      for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
      {
        vec2 SampleUv = Uv + vec2(float(OffsetX), float(OffsetY)) / SizeF;
        float SampleLog = PostProcessLensLog2Luminance(texture(uLensSceneColor, SampleUv).rgb);
        PostProcessLocalExposureAccumulate(SampleLog,
          length(vec2(float(OffsetX), float(OffsetY))), CenterLog, uLens.uLensRanges.z,
          uLens.uLensRanges.w, Sum, Weight);
      }
    }
    float Average = (Weight > 0.0) ? (Sum / Weight) : CenterLog;
    // The gain floor / ceiling come from the BLOCK (`FLocalExposureParams::MinGain` / `MaxGain`), not from
    // two literals: the retired `0.25, 4.0` here was a second source of truth for numbers the public
    // parameter struct already owns, so a caller that authored `MinGain = 0.1` silently got `0.25`.
    Color *= PostProcessLocalExposureGain(CenterLog, Average, uLens.uLensLocalExposure.y,
      uLens.uLensLocalExposure.z, uLens.uLensLocalExposure.w, uLens.uLensRanges.x,
      uLens.uLensRanges.y, uLens.uLensGain.x, uLens.uLensGain.y);
  }

  // ── 2) The velocity-reconstruction motion blur ───────────────────────────────────────────────
  if (uLens.uLensMotionBlur.x > 0.5)
  {
    vec2 Velocity = texture(uLensVelocity, Uv).rg;
    int Samples = int(uLens.uLensMotionBlur.w + 0.5);
    vec3 Blurred = vec3(0.0);
    for (int Tap = 0; Tap < Samples; ++Tap)
    {
      Blurred += texture(uLensSceneColor,
        Uv + PostProcessMotionBlurOffset(Velocity, SizeF, uLens.uLensMotionBlur.y,
          uLens.uLensMotionBlur.z, Samples, Tap)).rgb
        * PostProcessMotionBlurWeight(Samples, Tap);
    }
    Color = max(Blurred, vec3(0.0));
  }

  // ── 3) The diaphragm depth of field: a deterministic golden-angle gather inside the pixel's own CoC ──
  if (uLens.uLensDepthOfField.x > 0.5)
  {
    float Depth = texture(uLensDepth, Uv).r;
    // Reverse-Z -> the LINEAR view depth. For any perspective `Inverse(Projection * View)` the homogeneous
    // `w` of the unprojected point is exactly `1 / viewDepth`, so this costs one division and needs no
    // camera position (`Inverse * (0,0,0,1)` would answer the FAR-plane centre, not the eye).
    vec4 Clip = uLens.uLensInvViewProj * vec4((Uv * 2.0) - 1.0, Depth, 1.0);
    float ViewDepth = (Clip.w > 1.0e-8) ? (1.0 / Clip.w) : 0.0;
    float CenterCoC = abs(PostProcessCircleOfConfusion(ViewDepth, uLens.uLensDepthOfField.y,
      uLens.uLensDepthOfField.z, uLens.uLensDepthOfField.w, uLens.uLensSensor.x,
      uLens.uLensSensor.y, uLens.uLensSensor.z));

    // The taps live INSIDE this pixel's own circle of confusion, so an in-focus pixel (CoC == 0) gathers
    // itself twelve times and stays exactly as sharp as it was -- which is the property that makes a
    // gather DOF safe on a sharp foreground with a blurred background behind it.
    vec3 Gathered = Color;
    float Total = 1.0;
    const int KTaps = 12;
    for (int Tap = 0; Tap < KTaps; ++Tap)
    {
      float Radius = ((float(Tap) + 0.5) / float(KTaps)) * max(CenterCoC, 0.0);
      float Angle = float(Tap) * 2.39996323; // the golden angle, so 12 taps cover the disc evenly
      vec2 Offset = vec2(cos(Angle), sin(Angle)) * Radius / SizeF;
      Gathered += texture(uLensSceneColor, Uv + Offset).rgb;
      Total += 1.0;
    }
    Color = max(Gathered / Total, vec3(0.0));
  }

  imageStore(uLensDestination, Texel, vec4(Color, 1.0));
}
