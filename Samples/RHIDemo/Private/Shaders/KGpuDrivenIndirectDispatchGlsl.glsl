
#version 450
layout(local_size_x = 64) in;
//@MAHO_UBO_BLOCK@
void main()
{
	const uint Index = gl_GlobalInvocationID.x;
	if (Index < 256u)
	{
		OutputBuffer.Values[Index] = Index * 3u + 7u;
	}
}
