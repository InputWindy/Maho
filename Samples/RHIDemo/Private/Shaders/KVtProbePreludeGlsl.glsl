#version 450

layout(local_size_x = 8, local_size_y = 8) in;

// The three resources the standard snippet reads / writes, at the engine's fixed Set 0 slots.
layout(set = 0, binding = 4)  uniform usampler2D uPageTable;
layout(set = 0, binding = 5)  uniform sampler2D  uPhysicalAtlas;
layout(set = 0, binding = 20, rgba8) uniform image2D uOutColor;

//@MAHO_UBO_BLOCK@

