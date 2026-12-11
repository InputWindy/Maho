
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable

layout(local_size_x = 64) in;

// GENERATED: `Shaders/Blocks/VisBuffer64ReadOnly.block` (`std430` READ-ONLY buffer, literal `binding 12`:
// this kernel's slot 0, the packed record it copies the depth half out of). The member type is
// `uint64_t`, so the marker stays BELOW the `#extension` above.
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 20, r32f) writeonly uniform image2D uSwDepth;

// GENERATED: `Shaders/Blocks/SwDepthPush.block` (16 B, one `uvec4`). The CPU record spells it as four
// scalars; `GPUDrivenInternal.h` pins each against the generated lanes.
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Pixel = gl_GlobalInvocationID.x;
  if (Pixel >= uPush.uParams.z)
  {
    return;
  }
  const uint64_t Packed = uVis64[Pixel];
  const float Depth = (Packed == uint64_t(0)) ? 0.0 : uintBitsToFloat(uint(Packed >> uint64_t(32)));
  const int Width = int(uPush.uParams.x);
  imageStore(uSwDepth, ivec2(int(Pixel % uint(Width)), int(Pixel / uint(Width))), vec4(Depth));
}
