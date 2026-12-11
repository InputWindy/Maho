#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 4) uniform sampler3D uVolume;
//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
	uint Index = pc.Offset;
	for (int Z = 0; Z < 8; ++Z)
	{
		for (int Y = 0; Y < 8; ++Y)
		{
			for (int X = 0; X < 8; ++X)
			{
				Values[Index] = uint(round(texelFetch(uVolume, ivec3(X, Y, Z), 0).r * 255.0));
				++Index;
			}
		}
	}
}
