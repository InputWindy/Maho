

void main()
{
	const ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
	if (Pixel.x >= int(uPush.uWidth) || Pixel.y >= int(uPush.uHeight))
	{
		return;
	}

	// Sample the MIDDLE of one requested page, at the requested mip, so the UV a material would build
	// from its own virtual coordinates is reproduced exactly.
	const ivec2 TableSize0  = textureSize(uPageTable, 0);
	const vec2  VirtualSize = vec2(TableSize0) * float(KVTPageSizeGLSL);
	const vec2  MipTexels   = VirtualSize / exp2(float(uPush.uMip));
	const vec2  Local = (vec2(Pixel) + vec2(0.5))
		/ vec2(float(uPush.uWidth), float(uPush.uHeight)) * float(KVTPageSizeGLSL);
	const vec2  Texel = vec2(float(uPush.uPageX), float(uPush.uPageY)) * float(KVTPageSizeGLSL) + Local;
	const vec2  UV    = Texel / MipTexels;

	if (uPush.uReserved == 0u)
	{
		// The ORIGINAL exact entry: one request per missing-page sample (a probe / unit-test shape).
		imageStore(uOutColor, Pixel,
			VTSampleVirtualTexture(UV, uPush.uMip, uPush.uVtId, uPush.uCapacity));
		return;
	}
	// W0-5 / VT-01: the 1/256 decimated entry, fed the per-frame `uJitter` the CPU derived from the frame
	// counter. `uVtId` carries the 8-bit TOKEN in this mode (slot + generation), which is what makes a
	// stale request detectable instead of silently retargeting another texture.
	imageStore(uOutColor, Pixel, VTSampleVirtualTextureJittered(UV, uPush.uMip, uPush.uVtId,
		uPush.uCapacity, vec2(gl_GlobalInvocationID.xy), uPush.uJitter));
}
