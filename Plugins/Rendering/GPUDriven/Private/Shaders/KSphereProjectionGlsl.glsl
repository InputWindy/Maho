

// `findMSB` with GLSL's own zero answer (-1). Spelled as a helper so the two call sites below cannot disagree
// about what `findMSB(0)` means.
int GDFindMsb(uint Value)
{
  return findMSB(Value);
}

// `MipLevelForRect` (`NaniteHZBCull.ush:40-69`): the smallest mip whose texel covers the rectangle.
//
// `RectPixels` is INCLUSIVE, so `Max - Min` is one less than the pixel count -- which is exactly what makes
// `findMSB(Max - Min)` the answer instead of `ceil(log2(n))`. The alignment rule then adds one level: an HZB
// footprint is quantised to a power of two, so a rectangle can lose up to `2^k - 1` pixels at the left edge of
// its bucket and the next level is the only guaranteed-covering choice.
int GDMipLevelForRect(int MinX, int MinY, int MaxX, int MaxY, int DesiredFootprintPixels)
{
  const int Desired        = max(DesiredFootprintPixels, 2);
  const int MaxPixelOffset = Desired - 1;
  const int MipOffset      = max(GDFindMsb(uint(Desired)) - 1, 0);

  const uint SpanX = uint(max(MaxX - MinX, 0));
  const uint SpanY = uint(max(MaxY - MinY, 0));
  int MipLevel = max(max(GDFindMsb(SpanX), GDFindMsb(SpanY)) - MipOffset, 0);

  const int ShiftedMinX = MinX >> MipLevel;
  const int ShiftedMinY = MinY >> MipLevel;
  const int ShiftedMaxX = MaxX >> MipLevel;
  const int ShiftedMaxY = MaxY >> MipLevel;
  if ((ShiftedMaxX - ShiftedMinX) > MaxPixelOffset || (ShiftedMaxY - ShiftedMinY) > MaxPixelOffset)
  {
    MipLevel += 1;
  }
  return MipLevel;
}

// `ProjectSphereAxis` (`NaniteHZBCull.ush:565-586`): ONE axis of the closed-form sphere silhouette.
//
// A sphere `(x, z)` of radius `r` in view space, seen through a projection whose `[axis][axis]` term is
// `ResultScale`, projects to the interval whose endpoints are
// `(t*x -/+ r*z) * ResultScale / (t*z +/- r*x)` with `t = sqrt(x^2 + z^2 - r^2)`. UE divides by the PRODUCT
// `A * B` once instead of twice; that is preserved here (one reciprocal instead of two). A sphere that
// touches the eye plane has `A*B == 0`: the interval is unbounded, so the full range is reported instead of
// dividing by zero (a NaN here would make the mip select garbage and the HZB compare undefined).
vec2 GDProjectSphereAxis(float X, float Z, float Radius, float ResultScale)
{
  const float R = max(Radius, 0.0);
  const float T = sqrt(max(X * X + Z * Z - R * R, 0.0));
  const float A = T * Z + R * X;
  const float B = T * Z - R * X;
  const float Denominator = A * B;
  if (!(abs(Denominator) > 1.0e-20))
  {
    return vec2(-1.0e30, 1.0e30);
  }
  const float Scale = ResultScale / Denominator;
  return vec2((T * X - R * Z) * B * Scale, (T * X + R * Z) * A * Scale);
}

// `true` when `uViewProj` is an ORTHOGRAPHIC mapping (`clip.w == 1`) -- the matrix-based twin of the CPU
// `GPUDrivenSphereDetail::IsOrthographic`.
//
// `uViewProj[3][3] >= 1.0` is UE's test (`NaniteHZBCull.ush:172-177`) on a PURE `ViewToClip`, where an
// orthographic matrix writes `1` and a perspective one `0`. THIS matrix is `Projection * View`, so its w ROW
// is the projection's w row through the view: orthographic `(0,0,0,1) * View == (0,0,0,1)`, perspective
// `(0,0,-1,0) * View == (Forward, -Forward.Eye)`. `[3][3]` alone is therefore `-Forward . Eye` for a
// perspective view -- 19.68 for the camera at (120,1.7,-60) at yaw 35, which that test calls orthographic and
// which drove `NanoProjectedEdgeScales` to return (1,1) and collapse the Cluster-LOD scale on the main view.
bool GDIsOrthographicView()
{
  const vec3 WRow = vec3(uView.uViewProj[0][3], uView.uViewProj[1][3], uView.uViewProj[2][3]);
  return (dot(WRow, WRow) <= 1.0e-8) && (uView.uViewProj[3][3] >= 1.0);
}

// The view-space centre of a world point, recovered from the combined `ViewProj` (the cull carries no separate
// `View`). Same arithmetic as `ComputeViewSpaceCenter` in `SphereProjection.h`, term for term and in the same
// order: the two halves of the CPU / GPU pair agree to the bit.
//
// ## The one authority: `ViewProj = Projection * View`, so ROW R of the merged matrix is `P_RR * basisR`
//
// `View`'s rows are the unit basis `(Side, Up, -Forward)`, so `At(0,0)` is `P00 * Side.x`: the X focal term
// only when the camera's right axis happens to be world +X (yaw 0). The ROW NORM is the focal term for every
// heading (`|Side| == 1`), which is what the two row-norm `sqrt` calls below evaluate. The remaining mirror bit
// (X focal positive, Y focal negative -- `FMat4::Perspective` negates Y for Vulkan's Y-down NDC) is the
// projection's convention and is stated here once.
//
// `z` is the POSITIVE distance along the view forward (the `+Clip.w` of a perspective view), the convention
// `GDProjectSphereAxis` and `NanoProjectedEdgeScales` are written against.
vec3 GDViewSpaceCenter(vec3 WorldCenter)
{
  const vec4  Clip = uView.uViewProj * vec4(WorldCenter, 1.0);
  const float P00  = sqrt((uView.uViewProj[0][0] * uView.uViewProj[0][0])
                        + (uView.uViewProj[1][0] * uView.uViewProj[1][0])
                        + (uView.uViewProj[2][0] * uView.uViewProj[2][0]));
  const float P11  = -sqrt((uView.uViewProj[0][1] * uView.uViewProj[0][1])
                         + (uView.uViewProj[1][1] * uView.uViewProj[1][1])
                         + (uView.uViewProj[2][1] * uView.uViewProj[2][1]));
  const float X    = (abs(P00) > 1.0e-20) ? (Clip.x / P00) : 0.0;
  const float Y    = (abs(P11) > 1.0e-20) ? (Clip.y / P11) : 0.0;
  if (GDIsOrthographicView())
  {
    const float P22 = uView.uViewProj[2][2];
    return vec3(X, Y, (abs(P22) > 1.0e-20) ? ((Clip.z - uView.uViewProj[3][2]) / P22) : 0.0);
  }
  const float W = Clip.w;
  if (!(abs(W) > 1.0e-20))
  {
    return vec3(0.0);
  }
  return vec3(X, Y, W);
}

// `SphereToScreenRect` + `GetScreenRect`: the sphere's EXACT footprint in pixels plus the mip to read.
//
// The pixel-centre rounding matters: a pixel belongs to the footprint only when its CENTRE is inside the
// rectangle, because that is the only case in which anything inside it can rasterise the pixel (UE documents
// "~5% fewer clusters drawn" for this versus conservative floor/ceil bounds). A sphere that crosses the near
// plane keeps the CONSERVATIVE path (a `false` return), which is the documented escape hatch for a call site
// that publishes no near plane.
bool GDPreciseScreenRect(sampler2D Pyramid, vec3 Center, float Radius, inout vec2 Lo, inout vec2 Hi,
  inout float MipLevel)
{
  const vec3 ViewCenter = GDViewSpaceCenter(Center);
  const float R = max(Radius, 0.0);
  // The same row norms `GDViewSpaceCenter` uses (the merged matrix's focal terms). `P11` is negative: the
  // engine's projection negates Y for Vulkan's Y-down NDC.
  const float P00 = sqrt((uView.uViewProj[0][0] * uView.uViewProj[0][0])
                       + (uView.uViewProj[1][0] * uView.uViewProj[1][0])
                       + (uView.uViewProj[2][0] * uView.uViewProj[2][0]));
  const float P11 = -sqrt((uView.uViewProj[0][1] * uView.uViewProj[0][1])
                        + (uView.uViewProj[1][1] * uView.uViewProj[1][1])
                        + (uView.uViewProj[2][1] * uView.uViewProj[2][1]));

  vec4 Ndc;
  if (GDIsOrthographicView())
  {
    // `SphereToScreenRectOrtho` (`:640-646`): `clip.w == 1`, so the centre's NDC IS `Clip.xy` and the radius
    // is the constant NDC offset `R * P00`. `(x -+ R) * P00` evaluates to `Clip.x -+ R * P00`; there is no
    // projection translation to add back in a merged matrix.
    const vec4 Raw = vec4((ViewCenter.x - R) * P00, (ViewCenter.y - R) * P11,
                          (ViewCenter.x + R) * P00, (ViewCenter.y + R) * P11);
    Ndc = vec4(min(Raw.x, Raw.z), min(Raw.y, Raw.w), max(Raw.x, Raw.z), max(Raw.y, Raw.w));
  }
  else
  {
    // The near-crossing case needs `SphereToScreenRectNearClip` (`:598-638`), which needs a near plane the
    // view may not have published. Keeping the conservative 8-corner path there is CORRECT (it can only cull
    // less), and a caller that really wants it publishes `NearPlane`.
    if (ViewCenter.z - R < max(uView.uLod.z, 0.0) && uView.uLod.z > 0.0)
    {
      return false;
    }
    // `ProjectSphereAxis` is written for `ndc == Scale * x / z`, so with the merged matrix's focal terms it
    // already returns NDC: no `At(2,0)` (== `P00 * -Forward.x`, a heading) may be added to it. `P11` is
    // negative (Y-down), so the Y pair is ordered here -- the same two values, the same order as the CPU's
    // `SphereToScreenRect`.
    const vec2 Ex = GDProjectSphereAxis(ViewCenter.x, ViewCenter.z, R, P00);
    const vec2 Ey = GDProjectSphereAxis(ViewCenter.y, ViewCenter.z, R, P11);
    Ndc = vec4(min(Ex.x, Ex.y), min(Ey.x, Ey.y), max(Ex.x, Ex.y), max(Ey.x, Ey.y));
  }

  // NDC -> UV: X maps `[-1, 1] -> [0, 1]`, Y maps `[-1, 1] -> [1, 0]` (Vulkan's Y points down).
  const vec2 Size = vec2(textureSize(Pyramid, 0));
  const vec2 U0   = clamp(vec2(Ndc.x, -Ndc.y) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  const vec2 U1   = clamp(vec2(Ndc.z, -Ndc.w) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  const vec2 MinUv = min(U0, U1);
  const vec2 MaxUv = max(U0, U1);

  // Pixel centres: `rect * size + 0.5` for the min edges, `- 0.5` for the max edges, then round toward the
  // pixel whose centre is covered (`NaniteHZBCull.ush:86`).
  const ivec2 MinPixel = ivec2(ceil(MinUv * Size - 0.5));
  const ivec2 MaxPixel = ivec2(floor(MaxUv * Size - 0.5));
  const int   MaxMip   = max(textureQueryLevels(Pyramid) - 1, 0);

  // Maho's HZB level 0 is FULL resolution (UE halves it), so the rectangle maps 1:1 and only the mip choice
  // differs. `GDMipLevelForRect` wants an inclusive rectangle, which the pixel rounding above already is.
  //
  // The desired footprint is TWO texels, not UE's four: `OccludedByPyramid` takes FIVE taps (the four
  // rectangle CORNERS plus its centre), and a corner tap only lands on the texel that owns the corresponding
  // screen corner when the rectangle spans AT MOST 2x2 texels at the chosen level. With a 4-texel footprint
  // an 8x8 rectangle selects mip 1, whose 4x4 span leaves the interior texels unsampled -- a far pixel that
  // only a COARSE mip covers is then invisible to the MIN and the bound is culled even though it is visible
  // (`P3.2g`). UE can afford `4` because its `GetMinDepthFromHZB` masks a real 4x4 `GatherLODRed` block;
  // Maho's five taps are exactly conservative only for `Desired == 2` (corners cover all four texels).
  int Level = GDMipLevelForRect(MinPixel.x, MinPixel.y, max(MinPixel.x, MaxPixel.x),
    max(MinPixel.y, MaxPixel.y), 2);
  Level = clamp(Level, 0, MaxMip);
  MipLevel = float(Level);

  Lo = MinUv;
  Hi = MaxUv;
  return true;
}

