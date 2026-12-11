
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4) uniform sampler3D uFroxelScatter;
layout(binding = 20, rgba16f) uniform image3D uFroxelIntegrated;

void main()
{
  ivec3 Size   = imageSize(uFroxelIntegrated);
  ivec2 Column = ivec2(gl_GlobalInvocationID.xy);
  if (Column.x >= Size.x || Column.y >= Size.y)
  {
    return;
  }

  float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
  float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
  float Depth = float(Size.z);

  vec3  Accumulated = vec3(0.0);
  float Transmittance = 1.0;
  float Previous = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, 0.0);
  for (int Z = 0; Z < 256; ++Z)
  {
    if (Z >= Size.z)
    {
      break;
    }
    float Next = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Z) + 1.0);
    float Slab = max(Next - Previous, 1.0e-4);
    Previous = Next;

    vec4  Sample = texelFetch(uFroxelScatter, ivec3(Column, Z), 0);
    float Sigma  = max(Sample.a, 0.0);
    vec3  Step   = Sample.rgb * ((1.0 - exp(-Sigma * Slab)) / max(Sigma, 1.0e-6));
    Accumulated += Transmittance * Step;
    Transmittance *= exp(-Sigma * Slab);

    imageStore(uFroxelIntegrated, ivec3(Column, Z), vec4(Accumulated, Transmittance));
  }
}
