
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 4) uniform sampler2D uSceneColor;
// GENERATED (`Private/Shaders/Blocks/HistogramBuffer.block` -> `KHistogramBufferBlockGlsl`, spliced by
// `BuildHistogramSource`): the runtime-sized `uBins[]` carries its own `layout(offset = 0)`, and the
// block's slot is the generated `KHistogramBufferBinding` (12 = `KStorageBufferBindingBase + 0`), so the
// descriptor the C++ binds and the binding this shader declares are the same number. The marker sits
// exactly where the hand-written std430 `buffer HistogramBuffer { ... };` declaration used to be -- the
// SAME block `KExposureAdaptBody.glsl` declares, from the same ONE `.block` file.
//@MAHO_UBO_BLOCK@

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
