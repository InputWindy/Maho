# `VirtualTexture.dll` -- the INDEPENDENT Runtime Virtual Texture mechanism:
#   - page-table SSBO (`R32_UInt`, per-mip header offsets), 3 physical-page atlases
#     (`RGBA8` BaseColor+Roughness, `RGBA8` Normal.xz+Specular+Coverage, `R32_UInt` packed 16-bit
#     WorldHeight), a deterministic LRU physical page pool and a CPU feedback consumer;
#   - two offline-compiled compute kernels: `VirtualTexture.BakePage` (multi-layer height-baked
#     splat source -> physical page) and `VirtualTexture.SampleAndFeedback` (1-tap physical sample,
#     page-table fallback, prop-terrain `RvtBlend`, atomic 32-bit feedback requests);
#   - the `IRuntimeVirtualTextureService` (`VirtualTexture`) and per-volume sessions.
#
# Zero cross-plugin `.lib`: every dependency below is a header-only `*.Interfaces` target or
# `Math`; the private sources resolve `IRHI`, `IShaderProgramLibrary` and the log service at run
# time. `VirtualTexture.dll` imports only `MahoCore.dll + CRT + KERNEL32.dll`.
#
# R22 source separation: the two bodies are pure `.glsl` under `Private/Shaders/`, their file stems
# are the C++ variable names (`KRvtBakePageCompute.glsl` -> `KRvtBakePageCompute`), and
# `maho_embed_shaders` generates `Shaders/<VarName>.glsl.h` into this build tree only. The nine
# `.block` files (two uniform blocks + seven storage buffers) are the single source of truth for
# their layouts and are turned into offsets + GLSL by `maho_generate_ubo_layout`;
# `MahoOfflineShaderPack.py` splices that generated GLSL at the `//@MAHO_UBO_BLOCK@` markers
# (one marker per block, in declaration order).
maho_add_plugin(
	NAME VirtualTexture
	TYPE Runtime
	HEADERS
		Public/VirtualTexture/IRuntimeVirtualTexture.h
		Public/VirtualTexture/RvtTypes.h
		Public/VirtualTexture/RvtMath.h
		Private/RvtPagePool.h
		Private/RvtSession.h
		Private/RvtShaders.h
		Private/Shaders/KRvtBakePageCompute.glsl
		Private/Shaders/KRvtSampleFeedbackCompute.glsl
		Private/Shaders/Blocks/RvtBakeParams.block
		Private/Shaders/Blocks/RvtSampleParams.block
		Private/Shaders/Blocks/RvtHeightmap.block
		Private/Shaders/Blocks/RvtWeightmap.block
		Private/Shaders/Blocks/RvtLayerParams.block
		Private/Shaders/Blocks/RvtPageTable.block
		Private/Shaders/Blocks/RvtQueries.block
		Private/Shaders/Blocks/RvtOutputs.block
		Private/Shaders/Blocks/RvtFeedback.block
	SOURCES
		Private/VirtualTextureModule.cpp
		Private/RvtSession.cpp
		Private/RvtPagePool.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		Render.Interfaces
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)

maho_embed_shaders(TARGET VirtualTexture)

maho_generate_ubo_layout(TARGET VirtualTexture
	BLOCKS
		Private/Shaders/Blocks/RvtBakeParams.block
		Private/Shaders/Blocks/RvtSampleParams.block
		Private/Shaders/Blocks/RvtHeightmap.block
		Private/Shaders/Blocks/RvtWeightmap.block
		Private/Shaders/Blocks/RvtLayerParams.block
		Private/Shaders/Blocks/RvtPageTable.block
		Private/Shaders/Blocks/RvtQueries.block
		Private/Shaders/Blocks/RvtOutputs.block
		Private/Shaders/Blocks/RvtFeedback.block)
