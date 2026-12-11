
// ── Maho W3-2 / SC-13: octahedral RadianceCache interpolation (parallax + cone mip + stochastic) ───
struct SurfaceCacheRadianceCacheGrid
{
  vec3  Origin;
  float CellSize;
  uvec4 ProbeCount;        // xyz = probes per axis, w = probe resolution (texels per octahedral map)
  vec4  Trace;             // x = ProbeTMin, y = ReprojectionRadiusScale, z = RadianceScale, w unused
  uvec4 MipParams;         // x = MaxMip
};

struct SurfaceCacheRadianceCacheSample
{
  vec3  Radiance;
  float TraceHitDistance;
  float SkyVisibility;
  uint  MipLevel;
  bool  bValid;
};

// Ported from UE 5.6 Common.ush:2009-2036 (RayIntersectSphere): near in x, far in y, both -1 on a miss.
vec2 SurfaceCacheRayIntersectSphere(vec3 RayOrigin, vec3 RayDirection, vec4 Sphere)
{
  vec3  Local   = RayOrigin - Sphere.xyz;
  float LocalSq = dot(Local, Local);
  float QuadA = dot(RayDirection, RayDirection);
  float QuadB = 2.0 * dot(RayDirection, Local);
  float QuadC = LocalSq - Sphere.w * Sphere.w;
  float Discriminant = QuadB * QuadB - 4.0 * QuadA * QuadC;
  if (Discriminant < 0.0 || abs(QuadA) < 1.0e-12)
  {
    return vec2(-1.0);
  }
  float Root = sqrt(Discriminant);
  return vec2((-QuadB - Root) / (2.0 * QuadA), (-QuadB + Root) / (2.0 * QuadA));
}

// Ported from UE 5.6 LumenRadianceCacheInterpolation.ush:383-390.
uint SurfaceCacheRadianceCacheConeMip(float CosHalfAngle, uint ProbeResolution, uint MaxMip)
{
  float NumTexels = sqrt(max(0.0, 1.0 - clamp(CosHalfAngle, -1.0, 1.0))) * float(max(ProbeResolution, 1u));
  float Mip = clamp(log2(max(NumTexels, 1.0e-6)), 0.0, float(MaxMip));
  return uint(Mip + 0.5);
}

// Ported from UE 5.6 StochasticLightingUpsample.ush:51-87 (GetStochasticTrilinearOffset).
uvec3 SurfaceCacheStochasticTrilinearOffset(float RandomScalar, float InterpolationWeights[8])
{
  float Accumulated = 0.0;
  for (uint Corner = 0u; Corner < 8u; ++Corner)
  {
    Accumulated += max(InterpolationWeights[Corner], 0.0);
    if (RandomScalar < Accumulated)
    {
      return uvec3(Corner & 1u, (Corner >> 1u) & 1u, (Corner >> 2u) & 1u);
    }
  }
  return uvec3(1u, 1u, 1u);
}

vec2 SurfaceCacheOctahedronEncode(vec3 Direction)
{
  vec3  N = normalize(Direction);
  float AbsSum = abs(N.x) + abs(N.y) + abs(N.z);
  vec2  Oct = (AbsSum > 1.0e-8) ? (N.xy / AbsSum) : vec2(0.0);
  if (N.z < 0.0)
  {
    Oct = (1.0 - abs(Oct.yx)) * sign(Oct + vec2(1.0e-9));
  }
  return Oct;
}

// One probe tap at `Mip`: a 4-corner box of the `2^Mip x 2^Mip` footprint (a bilinear widening, which is
// all a `8 x 8` octahedral map can support), every corner CLAMPED to the probe's inner texel centres.
vec3 SurfaceCacheSampleRadianceProbe(sampler2D ProbeAtlas, SurfaceCacheRadianceCacheGrid Grid,
  uvec3 ProbeCoord, vec3 Direction, uint Mip)
{
  uint  Res      = max(Grid.ProbeCount.w, 1u);
  vec2  Oct      = SurfaceCacheOctahedronEncode(Direction) * 0.5 + 0.5;
  vec2  LocalUv  = clamp(Oct, vec2(0.0), vec2(1.0)) * float(Res);
  vec2  ProbeOrigin = vec2(float(ProbeCoord.x * Res),
    float((ProbeCoord.y + ProbeCoord.z * Grid.ProbeCount.y) * Res));
  float Edge      = float(Res);
  float MipSpan   = float(1u << min(Mip, 8u));
  vec2  HalfSpan  = vec2(MipSpan * 0.5);
  vec2  InnerMin  = vec2(0.5);
  vec2  InnerMax  = vec2(Edge - 0.5);
  vec2  Clamped   = clamp(LocalUv, InnerMin, InnerMax);
  vec2  Lo        = clamp(Clamped - HalfSpan, InnerMin, InnerMax);
  vec2  Hi        = clamp(Clamped + HalfSpan, InnerMin, InnerMax);
  vec3  Accum     = vec3(0.0);
  ivec2 AtlasSize = ivec2(ProbeOrigin + vec2(Edge)); // the probe's right/bottom edge, used to clamp taps
  for (int TapY = 0; TapY < 2; ++TapY)
  {
    for (int TapX = 0; TapX < 2; ++TapX)
    {
      vec2  Tap    = ((TapX == 0) ? Lo : Hi);
      ivec2 Texel  = ivec2(ProbeOrigin + floor(Tap));
      // The fetch must be exact (mip 0 of the bound view), so a box tap never filters across probes.
      Texel = clamp(Texel, ivec2(ProbeOrigin), AtlasSize - ivec2(1));
      Accum += texelFetch(ProbeAtlas, Texel, 0).rgb;
    }
  }
  return Accum * 0.25;
}

// Ported from UE 5.6 LumenRadianceCacheInterpolation.ush:277-347 (SIMPLE_SPHERE_PARALLAX).
SurfaceCacheRadianceCacheSample SurfaceCacheSampleRadianceCacheProbe(sampler2D ProbeAtlas,
  SurfaceCacheRadianceCacheGrid Grid, uvec3 ProbeCoord, vec3 WorldPos, vec3 WorldDir, uint Mip)
{
  SurfaceCacheRadianceCacheSample Sample;
  Sample.Radiance         = vec3(0.0);
  Sample.TraceHitDistance = 0.0;
  Sample.SkyVisibility    = 0.0;
  Sample.MipLevel         = Mip;
  Sample.bValid           = false;

  float ProbeTMin = max(Grid.Trace.x, 1.0e-4);
  float Radius    = ProbeTMin * max(Grid.Trace.y, 1.0e-4);
  vec3  ProbePos  = Grid.Origin + vec3(ProbeCoord) * Grid.CellSize;

  vec3  ReprojectedDirection = WorldDir;
  float CorrectionFactor     = 1.0;
  vec2  Ts = SurfaceCacheRayIntersectSphere(WorldPos, WorldDir, vec4(ProbePos, Radius));
  if (Ts.y > 0.0)
  {
    vec3  Intersection = WorldPos + WorldDir * Ts.y;
    vec3  ToIntersection = Intersection - ProbePos;
    float Cosine = dot(ToIntersection, WorldDir);
    ReprojectedDirection = ToIntersection;
    CorrectionFactor = (abs(Radius * Cosine) > 1.0e-6) ? (Ts.y * Ts.y) / (Radius * Cosine) : 1.0;
    if (!(CorrectionFactor > 0.0) || isinf(CorrectionFactor) || isnan(CorrectionFactor))
    {
      CorrectionFactor = 1.0;
    }
  }

  float Scale = (Grid.Trace.z > 0.0) ? Grid.Trace.z : 1.0;
  Sample.Radiance = SurfaceCacheSampleRadianceProbe(ProbeAtlas, Grid, ProbeCoord,
    ReprojectedDirection, Mip) * (CorrectionFactor * Scale);
  Sample.TraceHitDistance = Radius;
  Sample.bValid           = true;
  return Sample;
}

// Ported from UE 5.6 LumenRadianceCacheInterpolation.ush:372-440 (SampleRadianceCacheInterpolated):
// the 2x2x2 corner walk with the corner chosen by the stochastic trilinear rule.
SurfaceCacheRadianceCacheSample SurfaceCacheSampleRadianceCacheInterpolated(sampler2D ProbeAtlas,
  SurfaceCacheRadianceCacheGrid Grid, vec3 WorldPos, vec3 WorldDir, float CosHalfAngle,
  float RandomScalar)
{
  SurfaceCacheRadianceCacheSample Sample;
  Sample.Radiance         = vec3(0.0);
  Sample.TraceHitDistance = 0.0;
  Sample.SkyVisibility    = 0.0;
  Sample.MipLevel         = 0u;
  Sample.bValid           = false;
  if (Grid.CellSize <= 0.0)
  {
    return Sample;
  }
  float Saturation = 0.99999994;
  vec3  CoordFloat = (WorldPos - Grid.Origin) / Grid.CellSize;
  vec3  CornerFloat = CoordFloat - 0.5;
  vec3  Alphas = clamp(fract(CornerFloat), vec3(0.0), vec3(Saturation));

  float Weights[8];
  Weights[0] = (1.0 - Alphas.x) * (1.0 - Alphas.y) * (1.0 - Alphas.z);
  Weights[1] = Alphas.x * (1.0 - Alphas.y) * (1.0 - Alphas.z);
  Weights[2] = (1.0 - Alphas.x) * Alphas.y * (1.0 - Alphas.z);
  Weights[3] = Alphas.x * Alphas.y * (1.0 - Alphas.z);
  Weights[4] = (1.0 - Alphas.x) * (1.0 - Alphas.y) * Alphas.z;
  Weights[5] = Alphas.x * (1.0 - Alphas.y) * Alphas.z;
  Weights[6] = (1.0 - Alphas.x) * Alphas.y * Alphas.z;
  Weights[7] = Alphas.x * Alphas.y * Alphas.z;

  uvec3 Offset = SurfaceCacheStochasticTrilinearOffset(clamp(RandomScalar, 0.0, Saturation), Weights);
  ivec3 Corner = ivec3(floor(CornerFloat)) + ivec3(Offset);
  // Edge fade: a corner OUTSIDE the grid invalidates the tap instead of clamping onto the boundary.
  if (any(lessThan(Corner, ivec3(0))) || any(greaterThanEqual(Corner, ivec3(Grid.ProbeCount.xyz))))
  {
    return Sample;
  }
  uint Mip = SurfaceCacheRadianceCacheConeMip(CosHalfAngle, Grid.ProbeCount.w, Grid.MipParams.x);
  return SurfaceCacheSampleRadianceCacheProbe(ProbeAtlas, Grid, uvec3(Corner), WorldPos,
    normalize(WorldDir), Mip);
}
