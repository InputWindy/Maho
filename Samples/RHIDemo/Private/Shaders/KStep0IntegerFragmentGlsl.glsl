#version 450

layout(location = 0) out uvec2 oVisibility;

void main()
{
	// Two recognisable constants: 0x5151 / 0x6262. A float-format mismatch would clobber them.
	oVisibility = uvec2(0x5151u, 0x6262u);
}
