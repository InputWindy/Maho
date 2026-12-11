
#version 450

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

//@MAHO_UBO_BLOCK@

void main()
{
	const uint Index = gl_GlobalInvocationID.x;
	Out.Values[Index] = (Index * 3u) + 7u;
}
