
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 6) uniform sampler2D uProbeHistoryGeometry;
layout(set = 0, binding = 20, rgba16f) uniform readonly image2D uProbeTrace;
layout(set = 0, binding = 21, rgba16f) uniform readonly image2D uProbeGeometry;
layout(set = 0, binding = 22, rgba16f) uniform readonly image2D uProbeHistoryRadiance;
layout(set = 0, binding = 23, rgba16f) uniform writeonly image2D uProbeRadiance;

// The bilateral DEPTH weight (`ScreenProbeBilateralDepthWeight`): a hard cutoff past `Threshold`, so a
// cross-wall neighbour contributes EXACTLY zero instead of a small-but-non-zero amount.
float SurfaceProbeDepthWeight(float CenterDepth, float NeighborDepth, float Threshold, float Scale)
{
  float Diff = abs(NeighborDepth - CenterDepth) / max(CenterDepth, 1.0e-4);
  if (!(Diff <= max(Threshold, 1.0e-5))) { return 0.0; }
  return exp2(-max(Scale, 0.0) * Diff * Diff);
}

// The bilateral NORMAL weight (`ScreenProbeBilateralNormalWeight`): `1 - saturate(angle / threshold)`.
float SurfaceProbeNormalWeight(vec3 CenterNormal, vec3 NeighborNormal, float ThresholdDegrees)
{
  float Angle = degrees(acos(clamp(dot(CenterNormal, NeighborNormal), -1.0, 1.0)));
  float Ratio = Angle / max(ThresholdDegrees, 1.0e-3);
  return (Ratio < 1.0) ? (1.0 - Ratio) : 0.0;
}

void main()
{
  uvec2 Probe   = gl_WorkGroupID.xy;
  uvec2 Texel   = gl_LocalInvocationID.xy;
  uint  Res     = uint(max(uGather.uParams.x, 1.0));
  uint  ProbesX = uint(max(uGather.uViewport.z, 0.0));
  uint  ProbesY = uint(max(uGather.uViewport.w, 0.0));
  if (Probe.x >= ProbesX || Probe.y >= ProbesY || Texel.x >= Res || Texel.y >= Res) { return; }

  int   R          = int(Res);
  ivec2 ProbeCoord = ivec2(Probe);
  ivec2 Atlas      = ivec2(int(Probe.x) * R + int(Texel.x), int(Probe.y) * R + int(Texel.y));
  vec4  CenterGeom = imageLoad(uProbeGeometry, ProbeCoord);
  float CenterDepth = SurfaceProbeDecodeDepth(CenterGeom);
  vec3  CenterNormal = SurfaceProbeDecodeNormal(CenterGeom);
  vec3  Traced       = imageLoad(uProbeTrace, Atlas).rgb;
  vec3  Radiance     = Traced;

  if (CenterDepth > 0.0 && uGather.uFlags.x > 0.5)
  {
    int   Radius    = int(clamp(uGather.uFilter.x, 0.0, 4.0));
    vec3  Accum     = vec3(0.0);
    float WeightSum = 0.0;
    for (int OffsetY = 0; OffsetY <= 2 * Radius; ++OffsetY)
    {
      for (int OffsetX = 0; OffsetX <= 2 * Radius; ++OffsetX)
      {
        int NX = int(Probe.x) + OffsetX - Radius;
        int NY = int(Probe.y) + OffsetY - Radius;
        if (NX < 0 || NY < 0 || NX >= int(ProbesX) || NY >= int(ProbesY)) { continue; }
        vec4  NeighborGeom  = imageLoad(uProbeGeometry, ivec2(NX, NY));
        float NeighborDepth = SurfaceProbeDecodeDepth(NeighborGeom);
        if (!(NeighborDepth > 0.0)) { continue; }
        float DepthWeight = SurfaceProbeDepthWeight(CenterDepth, NeighborDepth, uGather.uFilter.w,
          uGather.uFilter.y);
        if (!(DepthWeight > 0.0)) { continue; }
        float NormalWeight = SurfaceProbeNormalWeight(CenterNormal,
          SurfaceProbeDecodeNormal(NeighborGeom), uGather.uFilter.z);
        if (!(NormalWeight > 0.0)) { continue; }
        vec2  Delta = vec2(float(OffsetX - Radius), float(OffsetY - Radius));
        float SpatialWeight = exp2(-dot(Delta, Delta));
        float Weight = DepthWeight * NormalWeight * SpatialWeight;
        if (!(Weight > 0.0)) { continue; }
        Accum += imageLoad(uProbeTrace, ivec2(NX * R + int(Texel.x), NY * R + int(Texel.y))).rgb * Weight;
        WeightSum += Weight;
      }
    }
    Radiance = (WeightSum > 1.0e-8) ? (Accum / WeightSum) : Traced;
  }

  vec4  History = imageLoad(uProbeHistoryRadiance, Atlas);
  float Frames  = History.a;
  float NextFrames = 1.0;

  if (uGather.uFlags.y > 0.5 && Frames > 0.5 && CenterDepth > 0.0)
  {
    uint Ds     = uint(max(uGather.uParams.z, 1.0));
    vec2 Extent = max(uGather.uViewport.xy, vec2(1.0));
    vec2 PixelF = min(floor(vec2(Probe) * float(Ds) + float(Ds) * 0.5), Extent - vec2(1.0));
    vec3 World  = SurfaceProbePixelWorld(PixelF, CenterDepth);
    vec4 Clip   = uGather.uPrevViewProj * vec4(World, 1.0);
    if (Clip.w > 1.0e-6)
    {
      vec2 Uv = (Clip.xy / Clip.w) * 0.5 + 0.5;
      if (Uv.x >= 0.0 && Uv.y >= 0.0 && Uv.x < 1.0 && Uv.y < 1.0)
      {
        vec2  Previous = min(Uv * Extent, Extent - vec2(1.0));
        ivec2 PrevProbe = ivec2(min(uvec2(Previous) / Ds, uvec2(ProbesX - 1u, ProbesY - 1u)));
        vec4  PrevGeom  = texelFetch(uProbeHistoryGeometry, PrevProbe, 0);
        float PrevDepth = SurfaceProbeDecodeDepth(PrevGeom);
        if (PrevDepth > 0.0)
        {
          float RelDiff = abs(PrevDepth - CenterDepth) / max(CenterDepth, 1.0e-4);
          float Angle   = degrees(acos(clamp(
            dot(CenterNormal, SurfaceProbeDecodeNormal(PrevGeom)), -1.0, 1.0)));
          if (RelDiff <= uGather.uHistory.y && Angle <= uGather.uHistory.x)
          {
            float Ceiling = max(uGather.uHistory.z, 1.0);
            float Alpha   = 1.0 / min(Frames + 1.0, Ceiling);
            vec4  Previous4 = imageLoad(uProbeHistoryRadiance,
              ivec2(PrevProbe.x * R + int(Texel.x), PrevProbe.y * R + int(Texel.y)));
            Radiance = mix(Previous4.rgb, Radiance, Alpha);
            NextFrames = min(Frames + 1.0, Ceiling);
          }
        }
      }
    }
  }
  imageStore(uProbeRadiance, Atlas, vec4(Radiance, NextFrames));
}
