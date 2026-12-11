#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, r32f) uniform image2D OutDepth32;
layout(set = 0, binding = 21, r16f) uniform image2D OutDepth16;
layout(set = 0, binding = 22, rgba8) uniform image2D OutColorMip;

//@MAHO_UBO_BLOCK@

void main()
{
	const ivec2 Coord = ivec2(gl_GlobalInvocationID.xy);
	if (Coord.x >= int(Params.Width) || Coord.y >= int(Params.Height))
	{
		return;
	}
	const float Value = (float(Coord.x) + float(Coord.y) * float(Params.Width)) * 0.001;
	imageStore(OutDepth32, Coord, vec4(Value, 0.0, 0.0, 0.0));
	imageStore(OutDepth16, Coord, vec4(Value, 0.0, 0.0, 0.0));
	imageStore(OutColorMip, Coord, vec4(0.25, 0.5, 0.75, 1.0));
}
