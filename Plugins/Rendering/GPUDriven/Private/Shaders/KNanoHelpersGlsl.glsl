

// The exact `GetProjectedEdgeScales` of `NaniteClusterCulling.usf:240-286`, including the near-plane
// sphere-crossing correction (the `sqrt(r^2 - H^2)` tangent rebuild) and the orthographic early-out.
// Returns (min, max) projected edge scale; `x` is the "closest point" denominator the LOD window
// compares against, strictly tighter than `|center| - radius` when the sphere crosses the near plane
// (the case that made hand-written versions flicker on close-ups).
vec2 NanoProjectedEdgeScales(vec3 WorldCenter, float WorldRadius)
{
  if (GDIsOrthographicView())
  {
    return vec2(1.0, 1.0); // orthographic (a sun CSM): no perspective falloff
  }
  const vec3  ViewCenter = GDViewSpaceCenter(WorldCenter);
  const float Z          = ViewCenter.z;
  const float X          = length(ViewCenter.xy);
  const float DistSq     = dot(ViewCenter, ViewCenter);
  const float Radius     = max(WorldRadius, 0.0);
  const float ZNear      = max(uView.uLod.z, 1.0e-4);

  const float DistToTSq = DistSq - Radius * Radius;
  const float DistToT   = sqrt(max(DistToTSq, 0.0));
  const float ScaleToUnit = 1.0 / max(DistSq, 1.0e-8);
  float By = ( Radius * X + DistToT * Z) * ScaleToUnit;
  float Ty = (-Radius * X + DistToT * Z) * ScaleToUnit;

  const float H = ZNear - Z;
  if (DistToTSq < 0.0 || By * DistToT < ZNear)
  {
    const float Bx = max(X - sqrt(max(Radius * Radius - H * H, 0.0)), 0.0);
    By = ZNear * inversesqrt(Bx * Bx + ZNear * ZNear);
  }
  if (DistToTSq < 0.0 || Ty * DistToT < ZNear)
  {
    const float Tx = X + sqrt(max(Radius * Radius - H * H, 0.0));
    Ty = ZNear * inversesqrt(Tx * Tx + ZNear * ZNear);
  }

  if (Z + Radius > ZNear)
  {
    return vec2(max(Z - Radius, ZNear) * Ty, max(Z + Radius, ZNear) * By);
  }
  return vec2(0.0, 0.0);
}

// The per-node LOD scale `K` of the published cut (`SelfError * K <= T < ParentError * K`), with the
// denominator taken from the exact sphere silhouette instead of a centre-distance approximation.
float NanoNodeLodK(vec3 WorldCenter, float WorldRadius, float MaxScale)
{
  const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);
  const float LodScale  = max(uView.uLod.x, 1.0e-4);
  const bool  bOrtho    = ((uint(uView.uLod.w) & 1u) != 0u);
  if (bOrtho)
  {
    return MaxScale * ProjScale * LodScale;
  }
  const float Dist = max(NanoProjectedEdgeScales(WorldCenter, WorldRadius).x, 1.0e-3);
  return (MaxScale * ProjScale * LodScale) / Dist;
}

float NanoInstanceMaxScale(mat4 Model)
{
  return max(max(length(Model[0].xyz), length(Model[1].xyz)), length(Model[2].xyz));
}

bool NanoSphereOutsideFrustum(vec3 Center, float Radius)
{
  for (int Plane = 0; Plane < 6; ++Plane)
  {
    if (dot(uView.uPlanes[Plane].xyz, Center) + uView.uPlanes[Plane].w < -Radius)
    {
      return true;
    }
  }
  return false;
}

bool NanoOccluded(sampler2D Pyramid, vec3 Center, float Radius)
{
  if (uView.uParams.w < 0.5 || !(Radius > 0.0))
  {
    return false;
  }
  const vec3  ToEye  = uView.uCameraPos.xyz - Center;
  const float ToDist = length(ToEye);
  // A bound that CONTAINS the eye cannot be occlusion-culled: every direction from the camera starts
  // inside it, and the "nearest point" the HZB test projects is behind the near plane. This is exactly
  // the crane-bay / machine-interior camera case; the flat per-cluster cull never hit it because a
  // cluster sphere is small, an OBJECT sphere is not.
  if (ToDist <= Radius * 1.02f)
  {
    return false;
  }
  const vec3  ToUnit = (ToDist > 1.0e-4) ? (ToEye / ToDist) : vec3(0.0, 0.0, 1.0);
  const vec4  NearClip = uView.uViewProj * vec4(Center + ToUnit * Radius, 1.0);
  const float NearZ    = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
  const uint  Near16   = uint(ceil(NearZ * 65535.0));
  return OccludedByPyramid(Pyramid, Center, Radius, Near16);
}
