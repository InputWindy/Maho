#version 450
// Maho GPU particle sort key generation (task W2B.3, pass 2a).
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// -- The sort stage descriptor: GENERATED, not hand-written ----------------------------------------
//
// `Shaders/Blocks/VfxSortPassBlock.block` is the ONE declaration of the `VfxSortPassBlock` push
// constant and of its C++ mirror `FGpuVfxSortPass` (`VFX/VfxGpuPipeline.h`). A push constant is not
// descriptor-backed, so that file takes no `set` / `binding` at all and its `KVfxSortPassBlockBytes`
// (16) IS the `VkPushConstantRange::size` the pipeline layout declares
// (`KVfxGpuSortPushConstantBytes` is an alias of it, not a second number). This kernel reads
// `Pass.SortCapacity` and `Pass.TieBreakBits` from it.
//@MAHO_UBO_BLOCK@

// -- The emitter block: GENERATED, not hand-written ------------------------------------------------
//
// `Shaders/Blocks/VfxEmitter.block` is the ONE declaration of `VfxEmitterBlock` (the GPU block) and of
// `FGpuVfxEmitterUniform` (its C++ mirror). `maho_generate_ubo_layout` emitted the offsets and this
// GLSL text from ONE std140 pass, `IVFX.h` pins every offset with `offsetof`, and
// `Maho::BuildVfxKernelSource` splices the declaration at the marker below.
//
// EVERY parameter block of this kernel is generated: the `VfxSortPassBlock` push constant above, the
// emitter block here, and the six Set 0 storage buffers below. Stage two of
// `docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md` gave `maho_generate_ubo_layout` its std430 / `buffer` /
// `pushconstant` forms, so nothing but the two sampled-image bindings of the simulate kernel is
// hand-written any more -- and this kernel has none of those.
//@MAHO_UBO_BLOCK@

// -- The six Set 0 storage buffers: GENERATED too, one marker per declaration -----------------------
//
// `Shaders/Blocks/VfxParticleBuffer.block`, `VfxAliveIndexBuffer.block`, `VfxAliveCountBuffer.block`,
// `VfxSortKeyBuffer.block`, `VfxSortedIndexBuffer.block` and `VfxDrawArgsBuffer.block` are the ONE
// declaration of each SSBO: its block name, its access qualifier, its `set`/`binding` and its members.
// `maho_generate_ubo_layout` emitted the `K<Prefix>Binding` constant the C++ descriptor-set layout
// binds AND the GLSL text spliced below, from ONE std430 pass, so `Commands.BindStorageBuffer(<slot>)`
// and the `binding = N` in the declaration are the same number.
//
// The 64 B record type is NOT declared here any more: `struct VfxParticle` travels WITH the
// `VfxParticleBuffer` text, so the three kernels that declare that buffer share ONE definition.
//
// `Maho::BuildVfxKernelSource` splices these markers in SOURCE ORDER.
// binding 12: the particle records this pass reads the position of (`struct VfxParticle` arrives here)
//@MAHO_UBO_BLOCK@
// binding 13: the compacted live slot list this pass dereferences
//@MAHO_UBO_BLOCK@
// binding 14: the atomic alive counter that bounds the live prefix
//@MAHO_UBO_BLOCK@
// binding 15: the sort keys this pass writes
//@MAHO_UBO_BLOCK@
// binding 16: the sort payload this pass writes
//@MAHO_UBO_BLOCK@
// binding 17: the indirect-draw words (declared, never read here)
//@MAHO_UBO_BLOCK@

// Monotone float -> uint32 order-preserving transform (negative values included), the exact twin of
// Maho::VfxGpuOrderFloat. A raw `asuint` would sort a negative ViewDepth as a huge positive number.
uint VfxOrderFloat(float Value)
{
	uint Bits = floatBitsToUint(Value);
	return (Bits & 0x80000000u) != 0u ? ~Bits : (Bits | 0x80000000u);
}

void main()
{
	uint Index = gl_GlobalInvocationID.x;
	if (Index >= Pass.SortCapacity)
	{
		return;
	}

	uint Alive = min(AliveCounts[0], Emitter.ParticleCapacity);
	if (Index >= Alive)
	{
		// PADDING: the tail beyond the live count must still hold a defined key, and `0xFFFFFFFF` sorts
		// after every live key (a live key is clamped one bucket below it).
		SortKeys[Index]      = 0xFFFFFFFFu;
		SortedIndices[Index] = 0xFFFFFFFFu;
		return;
	}

	uint         ParticleIndex = AliveIndices[Index];
	vec3         Position      = Particles[ParticleIndex].PositionAge.xyz;
	uint         Bits          = clamp(Pass.TieBreakBits, 1u, 20u);
	uint         Depth         = 0u;
	if (Emitter.SortMode != 0u)
	{
		vec3  Offset     = Position - Emitter.CameraPosition.xyz;
		float SortValue  = (Emitter.SortMode == 2u)
			? length(Offset)
			: dot(Offset, normalize(Emitter.CameraDirection.xyz + vec3(0.0, 0.0, 1.0e-6)));
		// FAR first (Niagara: "Render far away first, knowing that SortValue > 0").
		uint  Ordered    = ~VfxOrderFloat(SortValue);
		uint  DepthSlots = (0xFFFFFFFFu >> Bits);
		Depth            = min(Ordered >> Bits, DepthSlots - 1u);
	}

	SortKeys[Index]      = (Depth << Bits) | (ParticleIndex & ((1u << Bits) - 1u));
	SortedIndices[Index] = ParticleIndex;
}
