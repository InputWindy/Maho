#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uDepth;
layout(set = 0, binding = 20, rgba8) uniform writeonly image2D uOut;

// GENERATED: `Shaders/Blocks/DepthToColorPush.block` (16 B, one `uvec4`). `x` = width, `y` = height,
// `z` / `w` reserved.
//@MAHO_UBO_BLOCK@

void main()
{
  const ivec2 Pix = ivec2(gl_GlobalInvocationID.xy);
  if (Pix.x >= int(pc.uParams.x) || Pix.y >= int(pc.uParams.y))
  {
    return;
  }
  const vec2  Uv      = (vec2(Pix) + 0.5) / vec2(float(pc.uParams.x), float(pc.uParams.y));
  // 16-bit fixed point in R (high) / G (low): an 8-bit value cannot separate 4 m from 6 m under a
  // 0.1..100 perspective projection (both land on 249/255), which silently disables occlusion culling.
  //
  // NM-14: FLOOR, never `+ 0.5`. The engine is Reverse-Z (`1` = near, `0` = far), so a SMALLER value is
  // FARTHER: flooring an occluder can only push it AWAY from the camera, which makes the cull's
  // `near < occluder` test strictly harder to satisfy. Round-to-nearest used to move half of every
  // quantum TOWARD the camera, i.e. it reported an occluder nearer than it really was and culled a bound
  // that merely touched it. `Hzb::EncodeDepth16` is the same rule on the CPU side, byte for byte.
  const uint  Depth16 = uint(floor(clamp(textureLod(uDepth, Uv, 0.0).r, 0.0, 1.0) * 65535.0));
  imageStore(uOut, Pix, vec4(float(Depth16 >> 8u) / 255.0, float(Depth16 & 255u) / 255.0, 0.0, 1.0));
}
