#version 450
layout(local_size_x=8, local_size_y=8) in;
layout(set=0, binding=20, r32ui) uniform uimage2D page;
layout(push_constant) uniform Parameters { uint seed; } pc;

void main()
{
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = imageSize(page);
    if (any(greaterThanEqual(p, extent))) return;
    uint i = uint(p.y * extent.x + p.x);
    if (pc.seed != 0u)
        imageStore(page, p, uvec4(pc.seed + i));
    else
        imageStore(page, p, uvec4(imageLoad(page, p).r * 13u + 7u));
}
