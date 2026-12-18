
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
    if (isnan(Sigma) || isinf(Sigma))
    {
      Sigma = 0.0;
    }
    // The exact analytical limit as Sigma -> 0: `(1 - exp(-Sigma * Slab)) / Sigma -> Slab`, so an
    // ultra-thin fog (or a disabled volume's neutral texel) skips the 0/0 and integrates `S * Slab`.
    float StepT = exp(-Sigma * Slab);
    vec3  Step  = (Sigma > 1.0e-6) ? (max(Sample.rgb, vec3(0.0)) * ((1.0 - StepT) / Sigma))
                                   : (max(Sample.rgb, vec3(0.0)) * Slab);
    if (any(isnan(Step)) || any(isinf(Step)))
    {
      Step = vec3(0.0);
    }
    Accumulated = max(Accumulated + Transmittance * Step, vec3(0.0));
    Transmittance = clamp(Transmittance * StepT, 0.0, 1.0);
    if (any(isnan(Accumulated)) || any(isinf(Accumulated)))
    {
      Accumulated = vec3(0.0);
    }

    imageStore(uFroxelIntegrated, ivec3(Column, Z), vec4(Accumulated, Transmittance));
  }
}
