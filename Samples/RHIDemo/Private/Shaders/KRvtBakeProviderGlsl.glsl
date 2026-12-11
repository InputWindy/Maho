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
	// Mip 0 is written EXACTLY (shade == 1), so a readback can be compared to the provider's byte
	// values; a coarser mip is darkened so a sample that came from the wrong mip would be visible.
	const float Shade = 1.0 - 0.25 * float(uPush.uMipLevel);
	imageStore(uAtlas, uPush.uDstOrigin + Local, vec4(uPush.uColor.rgb * Shade, uPush.uColor.a));
}
