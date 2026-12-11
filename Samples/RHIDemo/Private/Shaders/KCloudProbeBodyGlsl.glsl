
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uColor;
layout(set = 0, binding = 5) uniform sampler2D uShadow;
layout(set = 0, binding = 6) uniform sampler3D uBaseShape;
layout(set = 0, binding = 7) uniform sampler3D uDetail;
layout(set = 0, binding = 8) uniform sampler2D uWeather;

//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Pixel  = ivec2(gl_GlobalInvocationID.xy);
  ivec2 Extent = ivec2(uPush.uInfo.x, uPush.uInfo.y);
  uint  Slot   = uint(uPush.uInfo.w) * 16u;

  // The linear thread index: the shadow scan and the noise oracle are strided over it.
  uint Threads = max(uPush.uFlags.z, 1);
  uint Thread  = gl_GlobalInvocationID.y * (uint(gl_NumWorkGroups.x) * uint(gl_WorkGroupSize.x))
    + gl_GlobalInvocationID.x;

  if (Pixel.x < Extent.x && Pixel.y < Extent.y)
  {
    vec4  Color = texelFetch(uColor, Pixel, 0);
    float Lum   = dot(Color.rgb, vec3(0.2126, 0.7152, 0.0722));
    atomicAdd(uOut.uFrames[Slot + 1u], 1u);
    // A "cloud pixel" is one the layer actually changed: the target is cleared to black and the composite
    // is premultiplied, so any luminance above this floor came from the clouds.
    if (Lum > 0.02)
    {
      uint Quantized = uint(clamp(Lum, 0.0, 1.0) * 4096.0);
      atomicAdd(uOut.uFrames[Slot + 0u], 1u);
      atomicAdd(uOut.uFrames[Slot + 2u], Quantized);
      atomicMin(uOut.uFrames[Slot + 7u], floatBitsToUint(Lum));
      atomicMax(uOut.uFrames[Slot + 8u], floatBitsToUint(Lum));
      if (Pixel.x < (Extent.x / 2))
      {
        atomicAdd(uOut.uFrames[Slot + 3u], Quantized);
        atomicAdd(uOut.uFrames[Slot + 4u], 1u);
      }
      else
      {
        atomicAdd(uOut.uFrames[Slot + 5u], Quantized);
        atomicAdd(uOut.uFrames[Slot + 6u], 1u);
      }
    }
  }

  // The shadow map: every texel, strided so 256x256 costs a handful of taps per thread.
  int ShadowRes    = uPush.uInfo.z;
  int ShadowTexels = ShadowRes * ShadowRes;
  for (int Index = int(Thread); Index < ShadowTexels; Index += int(Threads))
  {
    ivec2 Texel = ivec2(Index % ShadowRes, Index / ShadowRes);
    float Value = texelFetch(uShadow, Texel, 0).r;
    atomicMin(uOut.uFrames[Slot + 9u], floatBitsToUint(Value));
    atomicMax(uOut.uFrames[Slot + 10u], floatBitsToUint(Value));
    atomicAdd(uOut.uFrames[Slot + 11u], 1u);
  }

  // The noise oracle: 256 base-shape texels, 64 detail texels and 64 weather texels. The coordinate
  // mapping is duplicated verbatim in the harness below (`NoiseSampleAt`), which is the point: the two
  // sides must agree on WHICH texel they are talking about before they can agree on its value.
  if (uPush.uFlags.x != 0 && int(Thread) < uPush.uFlags.y)
  {
    uint  Index = Thread;
    vec4  Value = vec4(0.0);
    if (Index < 256u)
    {
      ivec3 Coord = ivec3(int((Index * 37u + 11u) % 64u), int((Index * 59u + 23u) % 64u),
                          int((Index * 83u + 41u) % 64u));
      Value = texelFetch(uBaseShape, Coord, 0);
    }
    else if (Index < 320u)
    {
      uint  I     = Index - 256u;
      ivec3 Coord = ivec3(int((I * 37u + 5u) % 32u), int((I * 59u + 13u) % 32u),
                          int((I * 83u + 3u) % 32u));
      Value = texelFetch(uDetail, Coord, 0);
    }
    else
    {
      uint  I     = Index - 320u;
      ivec2 Coord = ivec2(int((I * 37u + 7u) % 256u), int((I * 59u + 13u) % 256u));
      Value = texelFetch(uWeather, Coord, 0);
    }
    uOut.uNoise[Index] = Value;
  }
}
