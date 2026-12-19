layout(local_size_x = 16, local_size_y = 16) in;

// WAVE 2C: the UE 5.6 64-bin histogram (`PostProcess.HistogramUe`).
//
// Differences from the legacy `KHistogramBody`:
//   1. the luminance is UE's `CalculateEyeAdaptationLuminance` (uniform 1/3 weights, clamped to the
//      histogram floor `exp2(HistogramLogMin)`);
//   2. each pixel distributes its weight over the TWO adjacent buckets instead of snapping to one:
//      `f = saturate(pos) * (N - 1)`, `b0 = min(floor(f), N-1)`, `b1 = min(b0+1, N-1)`,
//      `w1 = frac(f)`, `w0 = 1 - w1` (`Histogram.usf:155-181`). The weights are accumulated as
//      FIXED-POINT integers (`round(w * 256)`) so a bin never loses the fractional share the way a
//      float `atomicAdd` would in a buffer that only has uint storage;
//   3. bucket 0 is multiplied by `BlackHistogramBucketInfluence` (the default 0 removes pure black from
//      the meter -- the editor's black background contract).
//
// BINDINGS: 0 = uPost (from the snippet), 1 = uExpAdv, 4 = uSceneColor, 12 = HistogramBuffer.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uSceneColor;

shared uint uSharedBins[64];

void main()
{
  uint Local = gl_LocalInvocationIndex;
  if (Local < 64u)
  {
    uSharedBins[Local] = 0u;
  }
  barrier();

  ivec2 Size = textureSize(uSceneColor, 0);
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  if (Pixel.x < Size.x && Pixel.y < Size.y)
  {
    vec3 Color = texelFetch(uSceneColor, Pixel, 0).rgb;
    if (any(isnan(Color)) || any(isinf(Color)))
    {
      Color = vec3(0.0);
    }
    float MinLog = uPost.uPostExposure.y;
    float MaxLog = uPost.uPostExposure.z;
    float Span = max(MaxLog - MinLog, 1.0e-4);
    float Luminance = max(PostProcessUeLuminance(Color), exp2(MinLog));

    float Position = clamp((log2(max(Luminance, 1.0e-20)) - MinLog) / Span, 0.0, 1.0);
    float FBucket = Position * 63.0;
    uint Bucket0 = min(uint(FBucket), 63u);
    uint Bucket1 = min(Bucket0 + 1u, 63u);
    float Weight1 = fract(FBucket);
    float Weight0 = 1.0 - Weight1;
    if (Bucket0 == 0u)
    {
      Weight0 *= clamp(uExpAdv.uExpAdvAdapt.w, 0.0, 1.0);
    }

    uint Fixed0 = uint(round(clamp(Weight0, 0.0, 1.0) * 256.0));
    uint Fixed1 = uint(round(clamp(Weight1, 0.0, 1.0) * 256.0));
    if (Fixed0 > 0u)
    {
      atomicAdd(uSharedBins[Bucket0], Fixed0);
    }
    if (Fixed1 > 0u)
    {
      atomicAdd(uSharedBins[Bucket1], Fixed1);
    }
  }
  barrier();

  if (Local < 64u)
  {
    uint Weight = uSharedBins[Local];
    if (Weight > 0u)
    {
      atomicAdd(uBins[Local], Weight);
    }
  }
}
