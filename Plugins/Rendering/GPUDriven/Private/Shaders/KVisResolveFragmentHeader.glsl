#version 450
#extension GL_EXT_nonuniform_qualifier : enable
#define GD_BINDLESS_MATERIALS 1
layout(set = 1, binding = 0) uniform sampler2D uAlbedo[];

layout(set = 0, binding = 4) uniform usampler2D uVisBuffer;
