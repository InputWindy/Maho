
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;
layout(set = 0, binding = 5) uniform sampler2D uNormalRoughness;

layout(set = 0, binding = 20, rgba16f) uniform readonly image2D uReflectionColor;
layout(set = 0, binding = 21, rgba16f) uniform readonly image2D uReflectionHit;
layout(set = 0, binding = 22, rgba16f) uniform readonly image2D uReflectionHistory;
layout(set = 0, binding = 23, rgba16f) uniform writeonly image2D uReflectionFinal;

float ReflectionLuminance(vec3 Color)
{
  return dot(Color, vec3(0.2126, 0.7152, 0.0722));
}

// The roughness-scaled concentric disc of `FilterReflectionTexel`.
vec2 ReflectionDiscSample(uint Index, uint Count)
{
  float E1 = (float(Index) + 0.5) / float(max(Count, 1u));
  float E2 = fract(float(Index) * 0.61803398875 + 0.5);
  float R  = sqrt(E1);
  float A  = 6.28318530718 * E2;
  return vec2(R * cos(A), R * sin(A));
}

void main()
{
  uvec2 Pixel  = gl_WorkGroupID.xy * uvec2(8u) + gl_LocalInvocationID.xy;
  vec2  Extent = max(uReflect.uViewport.xy, vec2(1.0));
  if (!(float(Pixel.x) < Extent.x && float(Pixel.y) < Extent.y)) { return; }

  ivec2 Coord      = ivec2(Pixel);
  vec4  Raw        = imageLoad(uReflectionColor, Coord);
  vec4  Hit        = imageLoad(uReflectionHit, Coord);
  vec4  Material   = texelFetch(uNormalRoughness, Coord, 0);
  float Roughness  = Hit.z;
  float Depth      = ReflectionDeviceZToLinearDepth(texelFetch(uSceneDepth, Coord, 0).r);
  vec3  CenterN    = normalize(Material.xyz);

  // ── The bilateral spatial denoise (`KernelRadiusInPixels = R * sat(Roughness * 8)`) ────────────
  vec3  Color     = Raw.rgb;
  if (uReflect.uFlags.x > 0.5 && Roughness > 0.0)
  {
    float Radius = uReflect.uFilter.x * clamp(Roughness * 8.0, 0.0, 1.0);
    if (Radius > 1.0)
    {
      vec3  World  = ReflectionPixelWorld(vec2(Pixel), Depth);
      float Offset = dot(World, CenterN);
      float Lobe   = ReflectionLobeHalfAngle(Roughness) + 0.01;
      uint  Samples = uint(max(uReflect.uFilter.y, 1.0));
      vec3  Accum  = Raw.rgb;
      float WeightSum = 1.0;
      for (uint Sample = 0u; Sample < Samples; ++Sample)
      {
        vec2  Disc     = ReflectionDiscSample(Sample, Samples) * Radius;
        vec2  Neighbor = floor(vec2(Pixel) + Disc);
        if (Neighbor.x < 0.0 || Neighbor.y < 0.0 || Neighbor.x >= Extent.x || Neighbor.y >= Extent.y)
        {
          continue;
        }
        ivec2 NCoord = ivec2(Neighbor);
        float NDepth = ReflectionDeviceZToLinearDepth(texelFetch(uSceneDepth, NCoord, 0).r);
        if (!(NDepth > 0.0)) { continue; }
        vec3  NWorld = ReflectionPixelWorld(Neighbor, NDepth);
        float Rel    = abs(dot(NWorld, CenterN) - Offset) / max(Depth, 1.0e-4);
        float DepthWeight = exp2(-max(uReflect.uFilter.z, 0.0) * Rel * Rel);
        vec3  NeighborN = normalize(texelFetch(uNormalRoughness, NCoord, 0).xyz);
        float Angle = acos(clamp(dot(CenterN, NeighborN), -1.0, 1.0));
        float NormalWeight = 1.0 - clamp(Angle / Lobe, 0.0, 1.0);
        float Weight = DepthWeight * NormalWeight;
        if (!(Weight > 0.0)) { continue; }
        Accum += imageLoad(uReflectionColor, NCoord).rgb * Weight;
        WeightSum += Weight;
      }
      Color = Accum / max(WeightSum, 1.0e-6);
    }
  }

  // ── The temporal accumulation (a 3x3 luminance clamp around the neighbourhood) ──────────────────
  vec4  History = imageLoad(uReflectionHistory, Coord);
  float Frames  = History.a;
  float NextFrames = 1.0;
  if (uReflect.uFlags.y > 0.5 && Frames > 0.5)
  {
    float MinLuma = 3.0e38;
    float MaxLuma = 0.0;
    for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
    {
      for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
      {
        ivec2 SampleCoord = Coord + ivec2(OffsetX, OffsetY);
        if (SampleCoord.x < 0 || SampleCoord.y < 0
          || SampleCoord.x >= int(Extent.x) || SampleCoord.y >= int(Extent.y))
        {
          continue;
        }
        float Luma = ReflectionLuminance(imageLoad(uReflectionColor, SampleCoord).rgb);
        MinLuma = min(MinLuma, Luma);
        MaxLuma = max(MaxLuma, Luma);
      }
    }
    vec3  Previous     = History.rgb;
    float PreviousLuma = ReflectionLuminance(Previous);
    if (PreviousLuma < MinLuma || PreviousLuma > MaxLuma) { Previous = Color; }
    float Ceiling = max(uReflect.uParams.z, 1.0);
    float FramesNext = min(Frames + 1.0, Ceiling);
    float Alpha   = 1.0 / FramesNext;
    Color        = mix(Previous, Color, Alpha);
    NextFrames   = FramesNext;
  }
  imageStore(uReflectionFinal, Coord, vec4(Color, NextFrames));
}
