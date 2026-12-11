
#ifdef GD_VOXEL_SDF_AO
// The clipmaps: ONE sampled slot per cascade, all at consecutive bindings the CPU derived from
// `GPUDrivenVoxelSdfTextureSlot(...)`. A cascade the CPU could not fit in the Set 0 group is simply not
// declared here, and `GD_VOXEL_SDF_CASCADE_COUNT` is the SAME number the binding count was sized with.
#if GD_VOXEL_SDF_CASCADE_COUNT >= 1
layout(set = 0, binding = GD_VOXEL_SDF_TEX_BINDING)     uniform sampler3D uVoxelSdf0;
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 2
layout(set = 0, binding = GD_VOXEL_SDF_TEX_BINDING + 1) uniform sampler3D uVoxelSdf1;
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 3
layout(set = 0, binding = GD_VOXEL_SDF_TEX_BINDING + 2) uniform sampler3D uVoxelSdf2;
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 4
layout(set = 0, binding = GD_VOXEL_SDF_TEX_BINDING + 3) uniform sampler3D uVoxelSdf3;
#endif

// UE `DistanceFieldAmbientOcclusion.cpp:189-200` (`SpacedVectors9`), verbatim.
const vec3 KGDVoxelSdfConeDirs[9] = vec3[9](
  vec3(-0.573257625,  0.625250816,  0.529563010),
  vec3( 0.253354192, -0.840093017,  0.479640961),
  vec3(-0.421664953, -0.718063235,  0.553700149),
  vec3( 0.249163717,  0.796005428,  0.551627457),
  vec3( 0.375082791,  0.295851320,  0.878512800),
  vec3(-0.217619032,  0.00193520682, 0.976031899),
  vec3(-0.852834642,  0.0111727007, 0.522061586),
  vec3( 0.745701790,  0.239393353,  0.621787369),
  vec3(-0.151036426, -0.465937436,  0.871831656));

// The toroidal wrap (UE `GlobalDistanceFieldShared.ush:193-200` / `IVoxelSDF.h`'s `VoxelSdfTxClipmapUv`):
// `fract` twice, because `frac(-1e-9)` rounds to `1.0` and would sample the FAR end of the ring.
vec3 GDSdfClipmapUv(vec3 P, vec3 Anchor, float VoxelSize, float Resolution)
{
  vec3 Uv = fract((P - Anchor) / max(VoxelSize, 1.0e-6) / max(Resolution, 1.0));
  Uv = fract(Uv);
  return clamp(Uv, vec3(0.0), vec3(0.99999994));
}

// `(norm * 2 - 1) * MaxDistance`: the R8 ring's signed-distance decode.
float GDSdfDecode(float Norm, float MaxDistance) { return (Norm * 2.0 - 1.0) * MaxDistance; }

// The nearest sample of the finest cascade whose box covers `P`, or `MaxQuery` outside every ring.
float GDSdfSampleField(vec3 P, float MaxQuery)
{
  const int Count = int(max(uEnv.uSdfParams.y, 0.0));
  for (int Index = 0; Index < 4; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    const int  Base = Index * 3;
    const vec4 Row0 = uEnv.uSdfCascades[Base + 0]; // xyz = ring centre, w = voxel size
    const vec4 Row1 = uEnv.uSdfCascades[Base + 1]; // xyz = wrap anchor, w = ring half extent
    const vec4 Row2 = uEnv.uSdfCascades[Base + 2]; // x = decode range, y = resolution, z = sampleable
    if (Row2.z < 0.5 || !(Row0.w > 0.0) || !(Row2.y >= 1.0))
    {
      continue;
    }
    const vec3 Delta = abs(P - Row0.xyz);
    if (max(max(Delta.x, Delta.y), Delta.z) > Row1.w)
    {
      continue; // outside this ring's volume: a coarse cascade may still cover the point
    }
    const float Resolution = Row2.y;
    const ivec3 ResolutionI = ivec3(int(Resolution));
    const vec3  Uv    = GDSdfClipmapUv(P, Row1.xyz, Row0.w, Resolution);
    const ivec3 Texel = clamp(ivec3(floor(Uv * vec3(ResolutionI))), ivec3(0),
      ResolutionI - ivec3(1));
#if GD_VOXEL_SDF_CASCADE_COUNT >= 1
    if (Index == 0)
    {
      return GDSdfDecode(texelFetch(uVoxelSdf0, Texel, 0).r, Row2.x);
    }
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 2
    if (Index == 1)
    {
      return GDSdfDecode(texelFetch(uVoxelSdf1, Texel, 0).r, Row2.x);
    }
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 3
    if (Index == 2)
    {
      return GDSdfDecode(texelFetch(uVoxelSdf2, Texel, 0).r, Row2.x);
    }
#endif
#if GD_VOXEL_SDF_CASCADE_COUNT >= 4
    if (Index == 3)
    {
      return GDSdfDecode(texelFetch(uVoxelSdf3, Texel, 0).r, Row2.x);
    }
#endif
  }
  return MaxQuery;
}

// 9-cone x 10-step `CalculateDistanceFieldApproxAO`, bounded by the published `(cones, steps)`.
//
// Returns the SKY VISIBILITY in `[0, 1]` (1 == the whole hemisphere is open). The bent normal UE also
// produces is not needed here: this shader modulates an already-analytic sky band, and the reflection
// direction is fixed by the GGX lobe the specular IBL evaluates.
float GDVoxelSdfSkyVisibility(vec3 WorldPos, vec3 Normal)
{
  const int   Cones      = int(clamp(uEnv.uSdfTuning.x, 1.0, 9.0));
  const int   Steps      = int(clamp(uEnv.uSdfTuning.y, 1.0, 10.0));
  const float MaxDist    = max(uEnv.uSdfParams.z, 1.0e-3);
  const float Strength   = clamp(uEnv.uSdfParams.w, 0.0, 1.0);
  if (Cones <= 0 || Steps <= 0 || !(Strength > 0.0))
  {
    return 1.0;
  }
  const vec3 N = normalize(Normal);
  // The equal-solid-angle half angle of 9 cones is `1 - 1/9` (UE `DistanceFieldAOShared.ush:13`).
  const float CosHalf   = 0.8888888888888888;
  const float SinHalf   = sqrt(max(1.0 - CosHalf * CosHalf, 0.0));
  const float TanHalf   = SinHalf / max(CosHalf, 1.0e-6);
  const float Largest   = MaxDist / (1.0 + TanHalf);
  // `AOStepScale = L / 2^(e (N - 1))` (UE `DistanceFieldAmbientOcclusion.cpp:277-282`).
  const float StepScale = Largest / exp2(0.5 * float(Steps - 1));

  // `FindBestAxisVectors` (UE `DistanceFieldAOShared.ush:76-81`): the frame the 9 cones rotate into.
  const vec3 Up = (abs(N.z) < 0.999) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  const vec3 Tx = normalize(cross(Up, N));
  const vec3 Ty = cross(N, Tx);

  float OcclusionSum = 0.0;
  for (int ConeIndex = 0; ConeIndex < 9; ++ConeIndex)
  {
    if (ConeIndex >= Cones)
    {
      break;
    }
    const vec3 Local = KGDVoxelSdfConeDirs[ConeIndex];
    const vec3 Dir   = normalize(Local.x * Tx + Local.y * Ty + Local.z * N);
    float Occlusion = 0.0;
    float W         = 0.5;
    float TotalW    = 0.0;
    for (int Step = 0; Step < 10; ++Step)
    {
      if (Step >= Steps)
      {
        break;
      }
      // `t_i = S * ((e i)^2 + 1)` with `e = 0.5`: the QUADRATIC ladder, not a geometric recurrence.
      const float Current = StepScale * (0.25 * float(Step * Step) + 1.0);
      const float Dist    = max(0.0, GDSdfSampleField(WorldPos + Dir * Current, Current));
      Occlusion += (Current > 1.0e-8) ? (W * Dist / Current) : 0.0;
      TotalW += W;
      W *= 0.5;
    }
    OcclusionSum += (TotalW > 0.0) ? clamp(Occlusion / TotalW, 0.0, 1.0) : 0.0;
  }
  const float Openness = clamp(1.0 - OcclusionSum / float(Cones), 0.0, 1.0);
  // THE STRENGTH IS APPLIED BY THE CALLER, EXACTLY ONCE (`mix(proxy, this, strength)` in the shading arm).
  // It used to be applied here as well (`mix(1.0, Openness, Strength)`), so a level that dialled the
  // channel to `0.5` really got `1 - (1 - 0.5)^2 == 0.75`, and the two spellings of one dial disagreed.
  // Returning the RAW traced openness makes the caller's single `mix` the whole contract; a consumer that
  // applies `Strength == 1` (the pre-rework default) gets the identical number it always got.
  return Openness;
}
#endif
