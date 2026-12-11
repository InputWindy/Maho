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
	// The whole 136x136 slot, border included: a solid page is seam-free under bilinear filtering.
	// The per-mip shade makes the ROOT page visibly darker, so a pixel that matches the base colour
	// provably came from the mip-0 page and not from its fallback.
	const float Shade = 1.0 - 0.25 * float(uPush.uMipLevel);
	imageStore(uAtlas, uPush.uDstOrigin + Local, vec4(uPush.uColor.rgb * Shade, uPush.uColor.a));
}
