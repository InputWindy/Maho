#version 460
// 8x8 invocations per workgroup: `Dispatch((W+7)/8, (H+7)/8, 1)` then covers every texel exactly once.
// Without this declaration the default local size is (1,1,1), the dispatch writes only the top-left
// (W/8)x(H/8) corner and the centre probe reads UNINITIALISED buffer memory (0 / NaN / Inf).
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 4) uniform sampler2D uSource;
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
void main()
{
    ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
    if (Pixel.x >= int(uPC.Width) || Pixel.y >= int(uPC.Height)) { return; }
    uProbe.Samples[Pixel.y * int(uPC.Width) + Pixel.x] = texelFetch(uSource, Pixel, 0);
}
