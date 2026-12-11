

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, rgba8) uniform image2D uOut;

//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  int SampleCount = max(uPush.uSample.x, 1);
  if (Pixel.x >= SampleCount || Pixel.y >= SampleCount)
  {
    return;
  }
  int PageSize = max(uPush.uSample.y, 1);
  float Step = float(PageSize) / float(SampleCount);
  float MipScale = exp2(float(uPush.uPage.z));
  float VirtualAtMip = max(float(uPush.uPage.w) / MipScale, 1.0);
  // The snippet's physical mapping is exact at a TEXEL INDEX (it adds the half-texel itself), so asking
  // for texel k of the page returns exactly the texel the baker wrote there.
  vec2 VirtualIndex = vec2(uPush.uPage.xy * PageSize) + vec2(Pixel) * Step;
  vec2 Uv = VirtualIndex / VirtualAtMip;
  imageStore(uOut, Pixel, VTSampleVirtualTexture(Uv, uint(uPush.uPage.z), uint(uPush.uSample.z),
    uint(uPush.uSample.w)));
}
