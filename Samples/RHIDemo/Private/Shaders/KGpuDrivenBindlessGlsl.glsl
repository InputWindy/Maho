
#version 450
#extension GL_EXT_nonuniform_qualifier : enable
layout(set = 1, binding = 0) uniform sampler2D uBindlessTextures[];
//@MAHO_UBO_BLOCK@
layout(location = 0) out vec4 OutColor;
void main()
{
	const vec4 RedSample   = texture(uBindlessTextures[nonuniformEXT(BindlessPush.RedIndex)], vec2(0.5));
	const vec4 GreenSample = texture(uBindlessTextures[nonuniformEXT(BindlessPush.GreenIndex)], vec2(0.5));
	// The left half of the 64x64 target is the RED sample, the right half the GREEN one: an exact
	// (255,0,0,255) / (0,255,0,255) readback can only happen if BOTH slot indices resolved correctly.
	OutColor = (gl_FragCoord.x < 32.0) ? RedSample : GreenSample;
}
