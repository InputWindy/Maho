#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 20, rgba8) uniform image2D uAtlas;

//@MAHO_UBO_BLOCK@

void main()
{
	const ivec2 Local = ivec2(gl_GlobalInvocationID.xy);
	if (Local.x >= uPush.uTileSize || Local.y >= uPush.uTileSize)
	{
		return;
	}
	imageStore(uAtlas, uPush.uDstOrigin + Local, uPush.uColor);
}
