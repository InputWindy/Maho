#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 4) uniform samplerCube uCube;
//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
	const vec3 Directions[6] = vec3[](vec3(1.0, 0.0, 0.0), vec3(-1.0, 0.0, 0.0),
		vec3(0.0, 1.0, 0.0), vec3(0.0, -1.0, 0.0), vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0));
	uint Index = pc.Offset;
	for (int Face = 0; Face < 6; ++Face)
	{
		const vec4 Sample = textureLod(uCube, Directions[Face], 0.0);
		Values[Index++] = uint(round(Sample.r * 255.0));
		Values[Index++] = uint(round(Sample.g * 255.0));
		Values[Index++] = uint(round(Sample.b * 255.0));
		Values[Index++] = uint(round(Sample.a * 255.0));
	}
}
