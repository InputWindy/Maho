
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, rgba8) uniform writeonly image2D uWeatherMap;

// GENERATED (`Private/Shaders/Blocks/CloudWeatherPush.block` -> `KCloudWeatherPushBlockGlsl`, spliced by
// `BuildWeatherGlsl`): every member carries its own `layout(offset = N)`, and
// `KCloudWeatherPushBlockBytes` (16) is BOTH this declaration's size and the `VkPushConstantRange::size`
// the pipeline and the push call read. The marker sits exactly where the hand-written
// push-constant `CloudWeatherPush` declaration (instance `uPush`) used to be.
//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Res   = int(uPush.uResolution);
  if (Texel.x >= Res || Texel.y >= Res)
  {
    return;
  }

  vec2 Uv  = (vec2(Texel) + vec2(0.5)) / float(Res);
  uint Seed = uPush.uSeed;
  int  F0   = 4;

  // Coverage: broad patches. The remap keeps a real gap (0.04) and a real core (0.96), so a frame always
  // contains both clear sky AND an opaque cloud -- which is exactly what the shadow map's min / max grades.
  float CoverageNoise = CloudFbm2(Uv, F0, Seed);
  float Coverage      = CloudNoiseRemap(CoverageNoise, 0.10, 0.62, 0.04, 0.96);

  // Rain: a DIFFERENT seed, so a rainy core is not always the densest one.
  float AbsorptionNoise = CloudFbm2(Uv, F0, Seed ^ 0x7f4a7c15u);
  float Absorption      = CloudNoiseRemap(AbsorptionNoise, 0.18, 0.70, 0.05, 0.95);

  // Cloud type on a longer wavelength: stratus sheets next to towering cumulonimbus.
  float TypeNoise = CloudValueNoise2(Uv * 2.0, 2, Seed ^ 0x1b56c4e9u);
  float CloudType = clamp(CloudNoiseRemap(TypeNoise, 0.15, 0.85, 0.0, 1.0), 0.0, 1.0);

  imageStore(uWeatherMap, Texel, vec4(Coverage, Absorption, CloudType, 1.0));
}
