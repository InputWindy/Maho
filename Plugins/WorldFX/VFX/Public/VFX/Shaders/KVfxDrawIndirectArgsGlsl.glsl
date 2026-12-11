#version 450
// Maho GPU particle draw-indirect-args generation (task W2B.3, pass 3).
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

// -- The emitter block: GENERATED, not hand-written ------------------------------------------------
//
// `Shaders/Blocks/VfxEmitter.block` is the ONE declaration of `VfxEmitterBlock` (the GPU block) and of
// `FGpuVfxEmitterUniform` (its C++ mirror). `maho_generate_ubo_layout` emitted the offsets and this
// GLSL text from ONE std140 pass, `IVFX.h` pins every offset with `offsetof`, and
// `Maho::BuildVfxKernelSource` splices the declaration at the marker below. This kernel reads exactly
// ONE field of it (`Emitter.ParticleCapacity`, the clamp of the alive count); the block is declared
// whole because that is what the ONE generated text is.
//@MAHO_UBO_BLOCK@

// -- The two Set 0 storage buffers this pass touches: GENERATED, not hand-written ---------------------
//
// `Shaders/Blocks/VfxAliveCountBuffer.block` (binding 14) and `Shaders/Blocks/VfxDrawArgsBuffer.block`
// (binding 17) are the ONE declaration of each SSBO; the generated text carries the same `binding` the
// C++ descriptor-set layout reads from `KVfxAliveCountBufferBinding` / `KVfxDrawArgsBufferBinding`, so
// neither half holds a copy of the number.
//
// `Maho::BuildVfxKernelSource` splices these markers in SOURCE ORDER.
// binding 14: the atomic alive counter this pass reads
//@MAHO_UBO_BLOCK@
// binding 17: the five indirect-draw words this pass writes
//@MAHO_UBO_BLOCK@

void main()
{
	uint Alive = min(AliveCounts[0], Emitter.ParticleCapacity);

	DrawArgs[0] = 6u;      // IndexCount    : two triangles per camera-facing quad
	DrawArgs[1] = Alive;   // InstanceCount : the compaction counter, straight from the GPU
	DrawArgs[2] = 0u;      // FirstIndex
	DrawArgs[3] = 0u;      // VertexOffset (bit-identical to a 0 int)
	DrawArgs[4] = 0u;      // FirstInstance

	// Published for telemetry: the count the args were actually built from, so a diagnostic can diff
	// it against the indirect record without a second readback.
	AliveCounts[1] = Alive;
}
