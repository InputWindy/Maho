
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, r8) uniform writeonly image2D uShadowMap;

// GENERATED (`Private/Shaders/Blocks/CloudShadowPush.block` -> `KCloudShadowPushBlockGlsl`, spliced by
// `BuildShadowGlsl` AFTER the frame block `KVolumetricCloudGlsl` declares): the two `vec4` groups carry
// their own `layout(offset = N)` (0 / 16), and `KCloudShadowPushBlockBytes` (32) is BOTH this
// declaration's size and the `VkPushConstantRange::size` the pipeline and the push call read. The marker
// sits exactly where the hand-written push-constant `CloudShadowPush` declaration (instance `uPush`) used
// to be.
//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Res   = int(uPush.uInfo.y);
  if (Texel.x >= Res || Texel.y >= Res)
  {
    return;
  }

  vec2 Uv     = (vec2(Texel) + vec2(0.5)) / float(Res);
  vec3 Ground = vec3(uPush.uSquare.x + (Uv.x - 0.5) * uPush.uSquare.z, 0.0,
                     uPush.uSquare.y + (Uv.y - 0.5) * uPush.uSquare.z);

  float T0 = 0.0;
  float T1 = 0.0;
  float Transmittance = 1.0;
  if (CloudShellInterval(Ground, uCloud.uSunDirection.xyz, T0, T1))
  {
    uint  Steps      = max(uPush.uInfo.x, 1u);
    float StepLength = (T1 - T0) / float(Steps);
    float Depth      = 0.0;
    for (uint Step = 0u; Step < Steps; ++Step)
    {
      float T = T0 + (float(Step) + 0.5) * StepLength;
      float H = 0.0;
      float S = 0.0;
      Depth += CloudDensityAt(Ground + uCloud.uSunDirection.xyz * T, H, S) * StepLength;
    }
    // `CloudDensityAt` is already an extinction per metre, so this integral IS the optical depth.
    Transmittance = exp(-Depth);
  }

  imageStore(uShadowMap, Texel, vec4(clamp(Transmittance, 0.0, 1.0), 0.0, 0.0, 1.0));
}
