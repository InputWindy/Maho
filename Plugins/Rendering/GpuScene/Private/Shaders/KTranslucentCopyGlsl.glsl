#version 450
// Translucent.CopyScene. Copies the opaque scene colour and depth into the two
// read-only snapshots the forward pass samples, and seeds OutColor with the
// background. Every output is a storage image so the two reads and three writes
// are fully separated (no Vulkan layout/hazard aliasing).
//@MAHO_UBO_BLOCK@
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4) uniform sampler2D uSceneColorIn;
layout(binding = 5) uniform sampler2D uSceneDepthIn;
layout(binding = 20, rgba16f) uniform image2D tlColorCopy;
layout(binding = 21, r32f) uniform image2D tlDepthCopy;
layout(binding = 22, rgba16f) uniform image2D tlColorOut;

void main()
{
    uvec2 Pixel = gl_GlobalInvocationID.xy;
    if (Pixel.x >= tlCopyWork.Width || Pixel.y >= tlCopyWork.Height)
    {
        return;
    }
    ivec2 Coord = ivec2(Pixel);
    vec4 Color = texelFetch(uSceneColorIn, Coord, 0);
    float Depth = texelFetch(uSceneDepthIn, Coord, 0).r;
    imageStore(tlColorCopy, Coord, Color);
    imageStore(tlDepthCopy, Coord, vec4(Depth, 0.0, 0.0, 1.0));
    imageStore(tlColorOut, Coord, Color);
}
