
layout(location = 0) out vec4 OutColor;

layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uBloom;
// GENERATED (`Private/Shaders/Blocks/ExposureReadBuffer.block` -> `KExposureReadBufferBlockGlsl`,
// spliced by `BuildToneMapFragmentSource`): the exposure state is the ONLY storage buffer this pass owns,
// so it sits at storage slot 0 -- `binding 12` -- and it is `readonly` because the tone map only reads
// what the adapt pass wrote. `Private/Shaders/Blocks/ExposureBuffer.block` is the read-write sibling of
// the SAME 16-byte row at `binding 13`, which is the slot the adapt pass uses (slot 0 there is the
// histogram). The marker sits exactly where the hand-written std430 `readonly buffer ExposureBuffer`
// declaration used to be.
//@MAHO_UBO_BLOCK@

void main()
{
  vec2 Uv = gl_FragCoord.xy * uPost.uPostViewport.zw;
  vec3 Scene = texture(uSceneColor, Uv).rgb;
  vec3 Bloom = texture(uBloom, Uv).rgb;
  vec3 Color = PostProcessResolve(Scene, Bloom, uExposure.x, Uv);
  float Luma = dot(Color, vec3(0.299, 0.587, 0.114));
  OutColor = vec4(Color, Luma);
}
