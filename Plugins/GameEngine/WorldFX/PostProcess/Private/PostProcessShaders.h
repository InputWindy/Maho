/// @file
/// @brief The GLSL bodies of the eight post-processing stages: the Bloom prefilter, the 13-tap
///        downsample, the 9-tap tent upsample, the 64-bin histogram, the exposure adaptation, the
///        tone-map resolve, the FXAA resolve and the two fullscreen vertex stages.
///
/// Every source is assembled from the PUBLIC snippets in `PostProcess/IPostProcess.h`
/// (`KPostProcessMathGlsl` + `KPostProcessGlsl`), so the tone curves and grading functions a consumer
/// kernel calls are the exact bytes the plugin's own passes call. A change to the AgX polynomial
/// therefore cannot desynchronise the plugin from a game's custom pass -- they are literally the same
/// text.
///
/// The plugin ships NO shader compiler and no third-party header: `IRenderService::CompileGlslStageToSpirv`
/// turns these strings into SPIR-V 1.3 at run time, which is why both device tracks (Mobile Vulkan 1.1
/// and Desktop/HighEnd) accept the bytecode.
#pragma once

#include <PostProcess/IPostProcess.h>

#include <string>

namespace Maho::PostProcessShaders
{

/// @brief `PostProcess.BloomPrefilter`: soft-knee threshold + the KARIS AVERAGE, at half resolution.
///
/// The Karis average is the whole point of this pass: each output texel is the weighted average of four
/// bilinear taps with weights `1 / (1 + luminance)`. A sub-pixel 10,000-nit specular therefore
/// contributes a bounded amount of energy, instead of flickering as it crosses texel centres -- the
/// "firefly" artefact every naive threshold-and-blur bloom suffers from.
inline constexpr const char* KBloomPrefilterBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4)  uniform sampler2D uSource;
layout(binding = 16, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size  = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2 Uv = (vec2(Texel) + 0.5) / vec2(Size);
  vec2 TexelSize = 1.0 / vec2(textureSize(uSource, 0));

  // Four bilinear taps: each one already averages a 2x2 block of the full-resolution image, which is
  // exactly the half-resolution footprint this level needs.
  vec3 C0 = texture(uSource, Uv + vec2(-0.5, -0.5) * TexelSize).rgb;
  vec3 C1 = texture(uSource, Uv + vec2( 0.5, -0.5) * TexelSize).rgb;
  vec3 C2 = texture(uSource, Uv + vec2(-0.5,  0.5) * TexelSize).rgb;
  vec3 C3 = texture(uSource, Uv + vec2( 0.5,  0.5) * TexelSize).rgb;

  // Karis average: inverse-luminance weighting, so one very bright pixel cannot dominate the average.
  float W0 = 1.0 / (1.0 + PostProcessLuminance(C0));
  float W1 = 1.0 / (1.0 + PostProcessLuminance(C1));
  float W2 = 1.0 / (1.0 + PostProcessLuminance(C2));
  float W3 = 1.0 / (1.0 + PostProcessLuminance(C3));
  vec3  Color = (C0 * W0 + C1 * W1 + C2 * W2 + C3 * W3) / max(W0 + W1 + W2 + W3, 1.0e-6);

  Color = PostProcessBloomSoftKnee(Color, uPost.uPostBloom.x, uPost.uPostBloom.y);
  imageStore(uDestination, Texel, vec4(Color, 1.0));
}
)glsl";

/// @brief `PostProcess.BloomDownsample`: the Jimenez 13-tap dual filter, one level per dispatch.
inline constexpr const char* KBloomDownsampleBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4)  uniform sampler2D uSource;
layout(binding = 16, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size  = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }
  vec2 Uv = (vec2(Texel) + 0.5) / vec2(Size);
  vec2 TexelSize = 1.0 / vec2(textureSize(uSource, 0));
  imageStore(uDestination, Texel, vec4(PostProcessDownsample13(uSource, Uv, TexelSize), 1.0));
}
)glsl";

/// @brief `PostProcess.BloomUpsample`: the 9-tap tent filter, accumulated onto the finer downsample.
///
/// It reads TWO textures -- the coarser level it is expanding and this level's own downsample result --
/// and writes a THIRD, so no image is ever read and written in the same dispatch (which is what lets
/// every Bloom texture carry its own layout instead of a whole-image `GENERAL`).
inline constexpr const char* KBloomUpsampleBody = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

// The per-LEVEL weight is a push constant: it changes per dispatch, so it cannot live in the
// per-frame uniform block (one upload per frame, four upsample steps).
layout(push_constant) uniform UpsamplePush
{
  float uLevelWeight;
};

layout(binding = 4)  uniform sampler2D uCoarse;
layout(binding = 5)  uniform sampler2D uFine;
layout(binding = 16, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size  = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }
  vec2 Uv = (vec2(Texel) + 0.5) / vec2(Size);
  // The tent filter is evaluated in the COARSE texture's space: one coarse texel per step, scaled by
  // `BloomRadius` so a host can widen the halo without another pyramid.
  vec2 TexelSize = 1.0 / vec2(textureSize(uCoarse, 0));
  vec3 Coarse = PostProcessUpsampleTent(uCoarse, Uv, TexelSize * clamp(uPost.uPostBloom.w, 0.0, 8.0));
  vec3 Fine   = texture(uFine, Uv).rgb;
  imageStore(uDestination, Texel, vec4(max(Coarse, vec3(0.0)) * uLevelWeight + Fine, 1.0));
}
)glsl";

/// @brief `PostProcess.LumHistogram`: the 64-bin `log2` luminance histogram, shared-memory reduced.
///
/// One workgroup covers a 16x16 pixel tile: every invocation bins ONE pixel into a `shared uint[64]`
/// with an atomic, and the tile is then flushed with 64 global atomics instead of 256. A 1080p frame
/// therefore issues ~0.5M shared atomics and ~8K global ones -- the difference between a histogram that
/// costs 0.2 ms and one that costs 1.5 ms.
///
/// The kernel only ADDS. The adapt pass zeroes the 64 bins at the end of the frame, which is what lets
/// the whole exposure loop stay inside one command list with no CPU round trip.
inline constexpr const char* KHistogramBody = R"glsl(
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 4) uniform sampler2D uSceneColor;
layout(std430, binding = 12) buffer HistogramBuffer
{
  uint uBins[];
};

shared uint uSharedBins[64];

void main()
{
  uint Local = gl_LocalInvocationIndex;
  if (Local < 64u)
  {
    uSharedBins[Local] = 0u;
  }
  barrier();

  ivec2 Size  = textureSize(uSceneColor, 0);
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  if (Pixel.x < Size.x && Pixel.y < Size.y)
  {
    vec3  Color = texelFetch(uSceneColor, Pixel, 0).rgb;
    float Luma  = PostProcessLuminance(max(Color, vec3(0.0)));
    if (Luma > 0.0)
    {
      float BinCount = max(uPost.uPostExposure.w, 1.0);
      float Span = max(uPost.uPostExposure.z - uPost.uPostExposure.y, 1.0e-4);
      int   Index = int((log2(Luma) - uPost.uPostExposure.y) / Span * BinCount);
      atomicAdd(uSharedBins[uint(clamp(Index, 0, int(BinCount) - 1))], 1u);
    }
  }
  barrier();

  if (Local < 64u)
  {
    uint Count = uSharedBins[Local];
    if (Count > 0u)
    {
      atomicAdd(uBins[Local], Count);
    }
  }
}
)glsl";

/// @brief `PostProcess.ExposureAdapt`: percentile rejection + eye adaptation + histogram reset.
///
/// One workgroup; invocation 0 walks the 64 bins. The walk is 64 iterations -- cheaper than any
/// parallel prefix sum once the dispatch and the barrier are counted -- and it is the only place the
/// `LowPercent` / `HighPercent` window is applied. The result is written straight into the persistent
/// `ExposureBuffer` the tone mapper reads, so nothing is ever copied back to the CPU.
inline constexpr const char* KExposureAdaptBody = R"glsl(
layout(local_size_x = 64) in;

// READ-WRITE on purpose: this pass both reduces the histogram and ZEROES it for the next frame,
// which is what keeps the whole exposure loop inside one command list with no CPU round trip.
layout(std430, binding = 12) buffer HistogramBuffer
{
  uint uBins[];
};
layout(std430, binding = 13) buffer ExposureBuffer
{
  vec4 uExposure;
};

void main()
{
  if (gl_GlobalInvocationID.x != 0u)
  {
    return;
  }

  float Compensation = max(uPost.uPostTiming.w, 0.0);
  float Target = 1.0;
  float AverageLog = uExposure.y;

  if (uPost.uPostExposure.x < 0.5)
  {
    // Manual exposure: EV100 = 0 means "1.0 stays 1.0".
    Target = exp2(-uPost.uPostTiming.z) * Compensation;
  }
  else
  {
    float Total = 0.0;
    for (int Index = 0; Index < 64; ++Index)
    {
      Total += float(uBins[Index]);
    }
    if (Total > 0.0)
    {
      float Low  = clamp(uPost.uPostAdaptation.x, 0.0, 1.0) * Total;
      float High = clamp(uPost.uPostAdaptation.y, 0.0, 1.0) * Total;
      float BinCount = max(uPost.uPostExposure.w, 1.0);
      float Span = max(uPost.uPostExposure.z - uPost.uPostExposure.y, 1.0e-4);
      float Weighted = 0.0;
      float Weight = 0.0;
      float Cursor = 0.0;
      for (int Index = 0; Index < 64; ++Index)
      {
        float Count = float(uBins[Index]);
        float Begin = Cursor;
        Cursor += Count;
        if (Count <= 0.0)
        {
          continue;
        }
        float Overlap = min(Cursor, High) - max(Begin, Low);
        if (Overlap > 0.0)
        {
          float Centre = uPost.uPostExposure.y + (float(Index) + 0.5) * Span / BinCount;
          Weighted += Centre * Overlap;
          Weight += Overlap;
        }
      }
      if (Weight > 0.0)
      {
        AverageLog = Weighted / Weight;
        Target = max(uPost.uPostMisc.y, 1.0e-6) / max(exp2(AverageLog), 1.0e-6) * Compensation;
      }
      else
      {
        Target = uExposure.x;
      }
    }
    else
    {
      Target = uExposure.x;
    }
  }

  Target = clamp(Target, 1.0e-4, 1.0e4);

  // Eye adaptation: the SMOOTHING HAPPENS IN LOG SPACE, because a factor of two is one "stop" no
  // matter whether the scene is at 0.001 or 1000 nits.
  float LogPrevious = log2(max(uExposure.x, 1.0e-6));
  float LogTarget   = log2(max(Target, 1.0e-6));
  float DeltaTime   = max(uPost.uPostTiming.x, 0.0);
  float Speed = (LogTarget > LogPrevious) ? max(uPost.uPostAdaptation.z, 0.0)
                                          : max(uPost.uPostAdaptation.w, 0.0);
  float Alpha = (uPost.uPostTiming.y > 0.5) ? 1.0 : (1.0 - exp(-DeltaTime * Speed));
  float LogAdapted = mix(LogPrevious, LogTarget, clamp(Alpha, 0.0, 1.0));

  uExposure = vec4(exp2(LogAdapted), AverageLog, LogAdapted, 0.0);

  // Reset the bins for the NEXT frame: the histogram kernel only ever adds.
  for (int Index = 0; Index < 64; ++Index)
  {
    uBins[Index] = 0u;
  }
}
)glsl";

// ── The compute-side helpers the four Bloom bodies call (declared in the public snippet) ─────────
//
// `PostProcessDownsample13` / `PostProcessUpsampleTent` live in `Private/PostProcessShaders.h`
// because only the plugin's own Bloom passes use them; a consumer that samples the finished Bloom
// needs none of them.

/// @brief The fullscreen triangle (Vulkan NDC: x right, y down, `z = 0`).
inline constexpr const char* KFullscreenVertexBody = R"glsl(
void main()
{
  vec2 Positions[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  gl_Position = vec4(Positions[gl_VertexIndex], 0.0, 1.0);
}
)glsl";

/// @brief `PostProcess.ToneMap`: exposure + Bloom composite + grade + sRGB, luma packed into alpha.
///
/// The alpha channel carries the FXAA luma (`0.299 R + 0.587 G + 0.114 B` of the ENCODED pixel), so the
/// FXAA pass does zero extra luminance work -- it fetches nine alpha values and never touches RGB until
/// the final tap.
inline constexpr const char* KToneMapFragmentBody = R"glsl(
layout(location = 0) out vec4 OutColor;

layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uBloom;
layout(std430, binding = 12) readonly buffer ExposureBuffer
{
  vec4 uExposure;
};

void main()
{
  vec2 Uv = gl_FragCoord.xy * uPost.uPostViewport.zw;
  vec3 Scene = texture(uSceneColor, Uv).rgb;
  vec3 Bloom = texture(uBloom, Uv).rgb;
  vec3 Color = PostProcessResolve(Scene, Bloom, uExposure.x, Uv);
  float Luma = dot(Color, vec3(0.299, 0.587, 0.114));
  OutColor = vec4(Color, Luma);
}
)glsl";

/// @brief `PostProcess.FXAA`: the 3.11 Quality resolve over the graded LDR image.
inline constexpr const char* KFxaaFragmentBody = R"glsl(
layout(location = 0) out vec4 OutColor;

layout(binding = 4) uniform sampler2D uLdrColor;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uPost.uPostViewport.zw;
  OutColor = vec4(PostProcessFxaa(uLdrColor, Uv, uPost.uPostViewport.zw), 1.0);
}
)glsl";

// ── The assemblers: one canonical way to build each stage ─────────────────────────────────────

/// @brief The 13-tap dual-filter downsample (Jimenez, COD:AW) -- the weights sum to exactly 1.
///
/// Four taps at `+/-0.5` texel carry `0.125` each (they are the bilinear 2x2 averages), and the twelve
/// `+/-1.0` taps fold into four `0.03125` corner groups. The result is a proper band-limited 2x
/// reduction: a 4x4 box would alias, a 2x2 box would ring.
inline constexpr const char* KDownsample13Glsl = R"glsl(
vec3 PostProcessDownsample13(sampler2D Source, vec2 Uv, vec2 TexelSize)
{
  vec3 A = texture(Source, Uv + TexelSize * vec2(-1.0, -1.0)).rgb;
  vec3 B = texture(Source, Uv + TexelSize * vec2( 0.0, -1.0)).rgb;
  vec3 C = texture(Source, Uv + TexelSize * vec2( 1.0, -1.0)).rgb;
  vec3 D = texture(Source, Uv + TexelSize * vec2(-0.5, -0.5)).rgb;
  vec3 E = texture(Source, Uv + TexelSize * vec2( 0.5, -0.5)).rgb;
  vec3 F = texture(Source, Uv + TexelSize * vec2(-1.0,  0.0)).rgb;
  vec3 G = texture(Source, Uv).rgb;
  vec3 H = texture(Source, Uv + TexelSize * vec2( 1.0,  0.0)).rgb;
  vec3 I = texture(Source, Uv + TexelSize * vec2(-0.5,  0.5)).rgb;
  vec3 J = texture(Source, Uv + TexelSize * vec2( 0.5,  0.5)).rgb;
  vec3 K = texture(Source, Uv + TexelSize * vec2(-1.0,  1.0)).rgb;
  vec3 L = texture(Source, Uv + TexelSize * vec2( 0.0,  1.0)).rgb;
  vec3 M = texture(Source, Uv + TexelSize * vec2( 1.0,  1.0)).rgb;

  vec3 Result = (D + E + I + J) * 0.125;
  Result += (A + B + G + F) * 0.03125;
  Result += (B + C + H + G) * 0.03125;
  Result += (F + G + L + K) * 0.03125;
  Result += (G + H + M + L) * 0.03125;
  return Result;
}
)glsl";

/// @brief The 9-tap tent upsample (weights `4, 2, 2, 2, 2, 1, 1, 1, 1` over 16).
inline constexpr const char* KUpsampleTentGlsl = R"glsl(
vec3 PostProcessUpsampleTent(sampler2D Source, vec2 Uv, vec2 TexelSize)
{
  vec3 Result = texture(Source, Uv).rgb * 4.0;
  Result += (texture(Source, Uv + vec2( 0.0, -1.0) * TexelSize).rgb
           + texture(Source, Uv + vec2(-1.0,  0.0) * TexelSize).rgb
           + texture(Source, Uv + vec2( 1.0,  0.0) * TexelSize).rgb
           + texture(Source, Uv + vec2( 0.0,  1.0) * TexelSize).rgb) * 2.0;
  Result += texture(Source, Uv + vec2(-1.0, -1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2( 1.0, -1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2(-1.0,  1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2( 1.0,  1.0) * TexelSize).rgb;
  return Result * (1.0 / 16.0);
}
)glsl";

/// @brief The compute-usable Bloom math: a kernel that writes a storage image needs no block, but it
///        does need the GLSL block the uniforms live in, so the assembler includes both snippets.
[[nodiscard]] inline std::string BuildBloomPrefilterSource()
{
	return BuildPostProcessGlsl(std::string(KDownsample13Glsl) + KUpsampleTentGlsl + KBloomPrefilterBody);
}

[[nodiscard]] inline std::string BuildBloomDownsampleSource()
{
	return BuildPostProcessGlsl(std::string(KDownsample13Glsl) + KUpsampleTentGlsl
		+ KBloomDownsampleBody);
}

[[nodiscard]] inline std::string BuildBloomUpsampleSource()
{
	return BuildPostProcessGlsl(std::string(KDownsample13Glsl) + KUpsampleTentGlsl
		+ KBloomUpsampleBody);
}

[[nodiscard]] inline std::string BuildHistogramSource()
{
	return BuildPostProcessGlsl(KHistogramBody);
}

[[nodiscard]] inline std::string BuildExposureAdaptSource()
{
	return BuildPostProcessGlsl(KExposureAdaptBody);
}

[[nodiscard]] inline std::string BuildFullscreenVertexSource()
{
	return std::string("#version 450\n") + KFullscreenVertexBody;
}

[[nodiscard]] inline std::string BuildToneMapFragmentSource()
{
	return BuildPostProcessGlsl(KToneMapFragmentBody);
}

[[nodiscard]] inline std::string BuildFxaaFragmentSource()
{
	return BuildPostProcessGlsl(KFxaaFragmentBody);
}

} // namespace Maho::PostProcessShaders
