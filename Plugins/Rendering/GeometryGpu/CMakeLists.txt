# GPAG device addressing and indirect stream-out. GLSL is compiled offline only.
maho_add_plugin(
	NAME GeometryGpu
	TYPE Runtime
	HEADERS Public/GeometryGpu/IGeometryGpu.h
		Public/GeometryGpu/IGeometryResidency.h
		Public/GeometryGpu/GeometryResidencyTypes.h
		Public/GeometryGpu/GeometryStream.h
		Public/GeometryGpu/GeometryPoolCapacity.h
	SOURCES Private/GeometryGpuModule.cpp Private/GeometryResidency.cpp
	INTERFACE_DEPS RHI.Interfaces Render.Interfaces GeometryBuilder PageStreaming
	PRIVATE_DEPS ShaderProgram.Interfaces
)
maho_embed_shaders(TARGET GeometryGpu)
maho_generate_ubo_layout(TARGET GeometryGpu BLOCKS
	Private/Shaders/Blocks/GeometryDirectory.block
	Private/Shaders/Blocks/GeometryTable.block
	Private/Shaders/Blocks/GeometryPool.block
	Private/Shaders/Blocks/GeometryStream.block
	Private/Shaders/Blocks/GeometryArgs.block
	Private/Shaders/Blocks/GeometryScan.block
	Private/Shaders/Blocks/GeometryWork.block
	Private/Shaders/Blocks/GeometryPatch.block
	Private/Shaders/Blocks/GeometryLinks.block
	Private/Shaders/Blocks/GeometryState.block
	Private/Shaders/Blocks/GeometrySeeds.block
	Private/Shaders/Blocks/GeometryIndirect.block)
