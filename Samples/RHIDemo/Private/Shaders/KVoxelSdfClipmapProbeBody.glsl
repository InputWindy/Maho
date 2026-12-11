
layout(local_size_x = 64) in;

//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler3D uCascade;
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uClip.uParams.z)) { return; }
  const ivec3 Resolution = ivec3(int(uClip.uParams.x));
  const float D = VoxelSdfSampleClipmapTrilinear(uCascade, uClip.uSamples[Index].xyz,
    uClip.uAnchor.xyz, uClip.uAnchor.w, uClip.uParams.y, Resolution);
  // x = the distance's bit pattern (the CPU twin compares against it), y = its R8 quantization.
  uOut[Index] = uvec2(floatBitsToUint(D),
    uint(clamp(D / uClip.uParams.y * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5));
}
