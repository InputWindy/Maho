#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 20, r8) uniform writeonly image3D uVolumeOut;

void main()
{
	// 200 is deliberately different from every uploaded sub-block value (1..64) and from the 0 clear.
	imageStore(uVolumeOut, ivec3(7, 7, 7), vec4(200.0 / 255.0, 0.0, 0.0, 1.0));
}
