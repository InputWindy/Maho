
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// The `AtmosphereVolumeBlock` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereVolume.block` (`maho_generate_ubo_layout`) and spliced at this
// marker by `AtmosphereShaders::BuildFroxelVolumeKernelSource`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler3D uFroxelCurrentScatter;
layout(binding = 5) uniform sampler3D uFroxelHistoryScatter;
layout(binding = 20, rgba16f) uniform image3D uFroxelHistoryWrite;

void main()
{
  ivec3 Size  = imageSize(uFroxelHistoryWrite);
  ivec3 Voxel = ivec3(gl_GlobalInvocationID);
  if (Voxel.x >= Size.x || Voxel.y >= Size.y || Voxel.z >= Size.z)
  {
    return;
  }

  vec4 Current = texelFetch(uFroxelCurrentScatter, Voxel, 0);

  // ── The 3x3 neighbourhood box of the CURRENT frame (rgb and alpha measured separately) ───────────
  vec3  Minimum = Current.rgb;
  vec3  Maximum = Current.rgb;
  float MinimumA = Current.a;
  float MaximumA = Current.a;
  for (int Dy = -1; Dy <= 1; ++Dy)
  {
    for (int Dx = -1; Dx <= 1; ++Dx)
    {
      ivec3 Tap = clamp(Voxel + ivec3(Dx, Dy, 0), ivec3(0), Size - 1);
      vec4 Sample = texelFetch(uFroxelCurrentScatter, Tap, 0);
      Minimum  = min(Minimum, Sample.rgb);
      Maximum  = max(Maximum, Sample.rgb);
      MinimumA = min(MinimumA, Sample.a);
      MaximumA = max(MaximumA, Sample.a);
    }
  }

  float Weight = clamp(uVolume.uAtmosphereTemporalParams.x, 0.0, 0.98);
  bool  bReset = uVolume.uAtmosphereTemporalParams.z > 0.5;
  vec4  Resolved = Current;

  if (!bReset && Weight > 0.0)
  {
    float NearZ = uAtmosphere.uAtmosphereFroxelParams.x;
    float FarZ  = uAtmosphere.uAtmosphereFroxelParams.y;
    float Depth = float(Size.z);
    float Z0 = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Voxel.z));
    float Z1 = AtmosphereFroxelSliceDistance(NearZ, FarZ, Depth, float(Voxel.z) + 1.0);
    float ZCenter = 0.5 * (Z0 + Z1);

    vec2 Ndc = vec2(2.0 * (float(Voxel.x) + 0.5) / float(Size.x) - 1.0,
                    2.0 * (float(Voxel.y) + 0.5) / float(Size.y) - 1.0);
    vec3 World = uAtmosphere.uAtmosphereCameraPosition.xyz + AtmosphereViewRay(Ndc) * ZCenter;

    vec4 Clip = uVolume.uAtmospherePrevViewProj * vec4(World, 1.0);
    if (Clip.w > 1.0e-4)
    {
      // A Reverse-Z perspective world->clip makes `w == -z_view`, i.e. the LINEAR view distance, which is
      // exactly what the exponential slice mapping needs.
      float PrevDistance = Clip.w;
      vec2  PrevUv = Clip.xy / Clip.w * 0.5 + 0.5;
      float PrevW  = AtmosphereFroxelDepthCoordinate(NearZ, FarZ, Depth, PrevDistance);
      if (all(greaterThanEqual(PrevUv, vec2(0.0))) && all(lessThanEqual(PrevUv, vec2(1.0))))
      {
        vec4 History = texture(uFroxelHistoryScatter, vec3(PrevUv, PrevW));
        Resolved.rgb = mix(Current.rgb, clamp(History.rgb, Minimum, Maximum), Weight);
        Resolved.a   = mix(Current.a, clamp(History.a, MinimumA, MaximumA), Weight);
      }
    }
  }

  imageStore(uFroxelHistoryWrite, Voxel, vec4(max(Resolved.rgb, vec3(0.0)), max(Resolved.a, 0.0)));
}
