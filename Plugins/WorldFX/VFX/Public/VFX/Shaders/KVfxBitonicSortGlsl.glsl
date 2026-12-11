#version 450
// Maho GPU particle bitonic sort (task W2B.3, pass 2b): one compare-exchange stage per dispatch.
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// -- The sort stage descriptor: GENERATED, not hand-written ----------------------------------------
//
// `Shaders/Blocks/VfxSortPassBlock.block` is the ONE declaration of the `VfxSortPassBlock` push
// constant and of its C++ mirror `FGpuVfxSortPass` (`VFX/VfxGpuPipeline.h`). A push constant is not
// descriptor-backed, so that file takes no `set` / `binding` at all and its `KVfxSortPassBlockBytes`
// (16) IS the `VkPushConstantRange::size` the pipeline layout declares
// (`KVfxGpuSortPushConstantBytes` is an alias of it, not a second number).
//@MAHO_UBO_BLOCK@

// -- The six Set 0 storage buffers: GENERATED, one marker per declaration -----------------------------
//
// `Shaders/Blocks/VfxParticleBuffer.block` (binding 12) is declared because the Set 0 descriptor set
// binds it on EVERY pass; this stage never reads a particle, so the declaration is inert. It is no
// longer spelled with a type-erased `uint UnusedParticles[]` placeholder: the record type now travels
// with the block text (`struct VfxParticle`, 64 B), so the declaration here is the same one the two
// particle kernels splice.
//
// The other four are the two arrays this stage permutes (`SortKeys` / `SortedIndices`) and the two
// buffers it only shares a descriptor set with (`AliveIndices` / `AliveCounts` / `DrawArgs`).
//
// `Maho::BuildVfxKernelSource` splices these markers in SOURCE ORDER.
// binding 12: the particle records (declared, never read here)
//@MAHO_UBO_BLOCK@
// binding 13: the compacted live slot list (declared, never read here)
//@MAHO_UBO_BLOCK@
// binding 14: the atomic alive counter (declared, never read here)
//@MAHO_UBO_BLOCK@
// binding 15: the sort keys this stage compares and swaps
//@MAHO_UBO_BLOCK@
// binding 16: the sort payload, swapped together with the keys
//@MAHO_UBO_BLOCK@
// binding 17: the indirect-draw words (declared, never read here)
//@MAHO_UBO_BLOCK@

void main()
{
	uint Index   = gl_GlobalInvocationID.x;
	uint Partner = Index ^ Pass.J;
	// Each pair is compared exactly once, and only inside the live prefix of the sort array.
	if (Partner <= Index || Index >= Pass.SortCapacity || Partner >= Pass.SortCapacity)
	{
		return;
	}

	uint LeftKey  = SortKeys[Index];
	uint RightKey = SortKeys[Partner];
	bool bAscending = ((Index & Pass.K) == 0u);
	bool bSwap = bAscending ? (LeftKey > RightKey) : (LeftKey < RightKey);
	if (bSwap)
	{
		SortKeys[Index]      = RightKey;
		SortKeys[Partner]    = LeftKey;
		uint LeftPayload     = SortedIndices[Index];
		SortedIndices[Index]   = SortedIndices[Partner];
		SortedIndices[Partner] = LeftPayload;
	}
}
