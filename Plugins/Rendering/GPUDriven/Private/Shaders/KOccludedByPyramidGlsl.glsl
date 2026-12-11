

// CONSERVATIVE hierarchical-Z test: the ONE implementation both cull kernels call.
//
// Legacy path: projects the bound's 8-corner AABB in CLIP space (the union of the corners CONTAINS the bound
// for any camera pose), samples the pyramid at the rectangle's four corners plus its centre, and keeps the
// MINIMUM of the five occluders. The engine is Reverse-Z (near == 1, far == 0), so the conservative answer is
// the MINIMUM: `NearZ < min(occluders)` means "every texel this bound covers has an occluder in front of it".
//
// Precise path (`Wave3CullPrecise`): the SAME five taps, but the rectangle is the sphere's exact polyhedral
// silhouette and the mip is `findMSB`'s answer instead of `ceil(log2())`.
//
// A corner at or behind the eye plane (`w <= 0`) means the bound straddles the camera, where no screen-space
// rectangle is meaningful: report "not occluded" so it is kept.
bool OccludedByPyramid(sampler2D Pyramid, vec3 Center, float Radius, uint Near16)
{
  const ivec2 BaseSize = textureSize(Pyramid, 0);
  const int   MaxMip   = max(textureQueryLevels(Pyramid) - 1, 0);
  vec2  Lo       = vec2(0.0);
  vec2  Hi       = vec2(1.0);
  float MipLevel = 0.0;

  bool bHaveRect = false;
  if ((uint(uView.uLod.w) & 2u) != 0u)
  {
    bHaveRect = GDPreciseScreenRect(Pyramid, Center, Radius, Lo, Hi, MipLevel);
  }
  if (!bHaveRect)
  {
    vec2 MinUv = vec2(2.0);
    vec2 MaxUv = vec2(-2.0);
    for (int Corner = 0; Corner < 8; ++Corner)
    {
      const float OffsetX = ((Corner & 1) != 0) ? Radius : -Radius;
      const float OffsetY = ((Corner & 2) != 0) ? Radius : -Radius;
      const float OffsetZ = ((Corner & 4) != 0) ? Radius : -Radius;
      const vec4  Clip    = uView.uViewProj * vec4(Center + vec3(OffsetX, OffsetY, OffsetZ), 1.0);
      if (Clip.w <= 1.0e-4)
      {
        return false;
      }
      const vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
      MinUv = min(MinUv, Uv);
      MaxUv = max(MaxUv, Uv);
    }
    Lo = clamp(MinUv, vec2(0.0), vec2(1.0));
    Hi = clamp(MaxUv, vec2(0.0), vec2(1.0));
    const vec2  RectPx = (Hi - Lo) * vec2(BaseSize);
    const float MaxDim = max(RectPx.x, RectPx.y);
    const float RawMip = (MaxDim > 1.0) ? ceil(log2(max(MaxDim * 0.5, 1.0))) : 0.0;
    MipLevel = clamp(RawMip, 0.0, float(MaxMip));
  }

  vec2 Samples[5];
  Samples[0] = Lo;
  Samples[1] = vec2(Lo.x, Hi.y);
  Samples[2] = vec2(Hi.x, Lo.y);
  Samples[3] = Hi;
  Samples[4] = (Lo + Hi) * 0.5;

  uint MinOccluder = 65535u;
  for (int Index = 0; Index < 5; ++Index)
  {
    const vec4 Texel = textureLod(Pyramid, Samples[Index], MipLevel);
    MinOccluder = min(MinOccluder,
      uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0)));
  }
  // Reverse-Z: a smaller depth is FARTHER, so the MIN over the block is the farthest occluder and the bound is
  // hidden only when its NEAREST depth (`Near16`) is still strictly smaller than it.
  return Near16 < MinOccluder;
}

// -- NM-10: the normal-cone back-face test 
//
// A cluster carries `PackedNormalCone` (octahedral axis + `cos(halfAngle)`, `NanoPackNormalCone`). The
// widest angle the cone can make toward the viewer is `dot(axis, toEyeUnit) + sin(halfAngle)`; when that
// maximum is still negative, NO triangle in the cluster can face the camera and the whole cluster is
// rejected. A `Cutoff >= 1` means "the cone is unusable" (a closed / degenerate cluster), which must never
// reject anything -- the `0xFF` byte the whole-mesh registration writes is exactly that state.
//
// The cone axis is OBJECT space, so it is pushed through the same cofactor normal matrix the vertex stage
// uses (`transpose(inverse(Basis))`, with the degenerate-determinant fallback): a non-uniformly scaled
// instance would otherwise compare a sheared axis against a world-space eye vector.
bool GDPassesNormalCone(Instance Inst, MeshRange Range)
{
  if ((uint(uView.uLod.w) & 4u) == 0u)
  {
    return true; // the switch is off: never reject on the cone
  }
  const uint Packed = Range.Material.x;
  const float Cutoff = float((Packed >> 24u) & 0xFFu) * (2.0 / 255.0) - 1.0;
  // A cone is only usable to PROVE a back face when its half-angle is between 90 and 180 degrees, i.e.
  // `0 < Cutoff < 1`. Three degenerate bands must never reject anything:
  //   * `Cutoff >= 1`  -- the builder's "no usable cone" (a collapsed / closed shell);
  //   * `Cutoff <= 0`  -- the cone spans at least a hemisphere, so at least one of the cluster's normals is
  //                      guaranteed to face the viewer. The `dot + sin(halfAngle)` form also degrades here
  //                      (`sin(acos(-1)) == 0`), which is exactly how the first version of this test culled
  //                      whole visible clusters (P3.3 / P3.4 caught it).
  if (!(Cutoff > 0.0) || !(Cutoff < 0.9999))
  {
    return true;
  }

  float U = float(Packed & 0xFFFu) * (2.0 / 4095.0) - 1.0;
  float V = float((Packed >> 12u) & 0xFFFu) * (2.0 / 4095.0) - 1.0;
  float Z = 1.0 - abs(U) - abs(V);
  if (Z < 0.0)
  {
    const float SignU = (U >= 0.0) ? 1.0 : -1.0;
    const float SignV = (V >= 0.0) ? 1.0 : -1.0;
    const float FoldU = (1.0 - abs(V)) * SignU;
    const float FoldV = (1.0 - abs(U)) * SignV;
    U = FoldU;
    V = FoldV;
  }
  const vec3 LocalAxis = normalize(vec3(U, V, Z));

  const mat3 Basis = mat3(Inst.Model);
  const float Det  = determinant(Basis);
  const mat3 NormalMatrix = (abs(Det) > 1.0e-12) ? transpose(inverse(Basis)) : Basis;
  const vec3 Axis = normalize(NormalMatrix * LocalAxis);

  const vec3  ToEye     = uView.uCameraPos.xyz - Inst.Bounds.xyz;
  const float ToEyeDist = length(ToEye);
  const vec3  ToEyeUnit = (ToEyeDist > 1.0e-4) ? (ToEye / ToEyeDist) : vec3(0.0, 0.0, 1.0);
  const float SinHalf   = sqrt(max(1.0 - Cutoff * Cutoff, 0.0));
  const float MaxFacing = dot(Axis, ToEyeUnit) + SinHalf;
  return MaxFacing >= 0.0;
}
