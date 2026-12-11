
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// The `AtmosphereVolumeBlock` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereVolume.block` (`maho_generate_ubo_layout`) and spliced at this
// marker by `AtmosphereShaders::BuildFroxelVolumeKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler3D uFroxelSourceScatter;
layout(binding = 20, rgba16f) uniform image3D uFroxelFilteredScatter;

void main()
{
  ivec3 Size  = imageSize(uFroxelFilteredScatter);
  ivec3 Voxel = ivec3(gl_GlobalInvocationID);
  if (Voxel.x >= Size.x || Voxel.y >= Size.y || Voxel.z >= Size.z)
  {
    return;
  }

  vec4 Center = texelFetch(uFroxelSourceScatter, Voxel, 0);
  vec4 Sum = vec4(0.0);
  for (int Dy = -1; Dy <= 1; ++Dy)
  {
    for (int Dx = -1; Dx <= 1; ++Dx)
    {
      ivec3 Tap = clamp(Voxel + ivec3(Dx, Dy, 0), ivec3(0), Size - 1);
      Sum += texelFetch(uFroxelSourceScatter, Tap, 0);
    }
  }
  vec4 Mean = Sum * (1.0 / 9.0);
  float Strength = clamp(uVolume.uAtmosphereFroxelVolume.w, 0.0, 1.0);
  vec4 Filtered = mix(Center, Mean, Strength);
  imageStore(uFroxelFilteredScatter, Voxel, vec4(max(Filtered.rgb, vec3(0.0)), max(Filtered.a, 0.0)));
}
