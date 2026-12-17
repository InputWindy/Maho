maho_add_plugin(
	NAME TextureGpu
	TYPE Runtime
	HEADERS Public/TextureGpu/ITextureGpu.h
		Public/TextureGpu/TexturePrefetch.h
		Public/TextureGpu/TextureResidencyTypes.h
		Public/TextureGpu/TextureStream.h
	SOURCES Private/TextureGpuModule.cpp
	INTERFACE_DEPS RHI.Interfaces Render.Interfaces TextureBuilder PageStreaming
	PRIVATE_DEPS ShaderProgram.Interfaces
)
maho_embed_shaders(TARGET TextureGpu)
maho_generate_ubo_layout(TARGET TextureGpu BLOCKS
	Private/Shaders/Blocks/TextureTable.block
	Private/Shaders/Blocks/TexturePatch.block
	Private/Shaders/Blocks/TextureFeedback.block
	Private/Shaders/Blocks/TextureInput.block
	Private/Shaders/Blocks/TextureArguments.block
	Private/Shaders/Blocks/TexturePrefetch.block
	Private/Shaders/Blocks/TextureWork.block)
