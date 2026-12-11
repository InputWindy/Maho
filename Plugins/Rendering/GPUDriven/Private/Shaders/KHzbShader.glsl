#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, rgba8) uniform readonly image2D uSrc;
layout(set = 0, binding = 21, rgba8) uniform writeonly image2D uDst;

// GENERATED: `Shaders/Blocks/HzbPush.block` (16 B, one `uvec4`). The declaration used to be here and
// the 16 B size was repeated as `Desc.PushConstantBytes` and as the two `PushComputeConstants`
// arguments; all three now read `KHzbPushBlockBytes`.
//@MAHO_UBO_BLOCK@

void main()
{
  const ivec2 Dst = ivec2(gl_GlobalInvocationID.xy);
  if (Dst.x >= int(pc.uParams.x) || Dst.y >= int(pc.uParams.y))
  {
    return;
  }

  // `65535u` is the near end (the identity of MIN), so a block whose children are all missing would still
  // answer "near / never an occluder" instead of turning into an all-far hole.
  uint Minimum = 65535u;
  for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
  {
    for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
    {
      const ivec2 Src = Dst * 2 + ivec2(OffsetX, OffsetY);
      if (Src.x < int(pc.uParams.z) && Src.y < int(pc.uParams.w))
      {
        const vec4 Texel = imageLoad(uSrc, Src);
        // The `round` on these two channels is an EXACT DECODE of an 8-bit UNORM (`R/255 * 255 == R`), NOT a
        // quantization: the 16-bit value is already there, this only reassembles it. The conservative
        // rounding rule of NM-14 lives one step UPSTREAM, where the float depth becomes 16 bits
        // (`KDepthToColorShader` floors an occluder so it can only move AWAY from the camera). Applying a
        // `floor`/`round` here would corrupt the reconstructed value instead of making anything safe.
        const uint Depth16 = uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0));
        Minimum = min(Minimum, Depth16);
      }
    }
  }
  imageStore(uDst, Dst, vec4(float(Minimum >> 8u) / 255.0, float(Minimum & 255u) / 255.0, 0.0, 1.0));
}
