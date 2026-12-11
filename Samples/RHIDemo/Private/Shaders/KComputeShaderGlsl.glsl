#version 450

// 64 invocations per workgroup: 256 elements == 4 workgroups.
layout(local_size_x = 64) in;

// Set 0 binding table: 0..3 UBO, 4..11 sampled, 12..15 storage BUFFER, 16..19 storage IMAGE.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 20, rgba8) uniform image2D OutImage;

//@MAHO_UBO_BLOCK@

void main()
{
	const uint Index = gl_GlobalInvocationID.x;
	const float Value = InValues[Index] * Params.Scale + Params.Offset;

	OutValues[Index] = Value;

	// 16x16 image, one texel per element.
	imageStore(OutImage, ivec2(int(Index) & 15, int(Index) >> 4), vec4(Value, 0.0, 0.0, 1.0));
}
