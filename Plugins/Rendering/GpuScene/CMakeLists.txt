maho_add_plugin(
	NAME GpuScene
	TYPE Runtime
	HEADERS Public/GpuScene/IGpuScene.h Public/GpuScene/IVertexFactory.h Public/GpuScene/IDepthRaster.h
		Public/GpuScene/ILightScene.h Public/GpuScene/ILightGrid.h Public/GpuScene/ISurfaceResolve.h
		Public/GpuScene/IVirtualShadowMap.h Public/GpuScene/IDirectLighting.h Public/GpuScene/IIndirectLighting.h
		Public/GpuScene/IFrameExport.h Public/GpuScene/IMotionVectorExport.h
		Public/GpuScene/IScreenSpaceOcclusion.h Public/GpuScene/ISurfaceMaterial.h
		Public/GpuScene/IScreenSpaceReflections.h
		Public/GpuScene/ITranslucentPass.h
		Public/GpuScene/IVertexDeform.h
	SOURCES Private/GpuSceneModule.cpp Private/ScenePublication.h Private/SceneScatter.h Private/VertexFactory.cpp
		Private/VertexDispatch.h Private/ViewCulling.h Private/DepthRaster.cpp Private/DepthPasses.h Private/DepthHistory.h Private/DepthBins.h
		Private/DepthPublication.h Private/LightScene.cpp Private/LightPublication.h
		Private/LightGrid.cpp Private/LightGridPasses.h Private/LightGridPublication.h
		Private/SurfaceResolve.cpp Private/SurfacePasses.h Private/SurfacePublication.h
		Private/VirtualShadowMap.h Private/DirectLighting.cpp Private/DirectPasses.h Private/DirectPublication.h
		Private/IndirectLighting.cpp Private/IndirectPasses.h Private/IndirectPublication.h
		Private/FrameExport.cpp Private/MotionVectorExport.cpp
		Private/ScreenSpaceOcclusionPublication.h Private/ScreenSpaceOcclusionPasses.h
		Private/ScreenSpaceOcclusion.cpp
		Private/SurfaceMaterialPublication.h Private/SurfaceMaterialPasses.h Private/SurfaceMaterial.cpp
		Private/ScreenSpaceReflectionsPublication.h Private/ScreenSpaceReflectionsPasses.h
		Private/ScreenSpaceReflections.cpp
		Private/VsmLocalLight.h Private/VsmLocalLight.cpp
		Private/TranslucentPass.h Private/TranslucentPass.cpp
		Private/VertexDeformPublication.h Private/VertexDeform.cpp
	INTERFACE_DEPS Math GeometryGpu.Interfaces TextureGpu.Interfaces
	PRIVATE_DEPS ShaderProgram.Interfaces
)
maho_embed_shaders(TARGET GpuScene)
maho_generate_ubo_layout(TARGET GpuScene BLOCKS
	Private/Shaders/Blocks/SceneTable.block
	Private/Shaders/Blocks/SceneDestination.block
	Private/Shaders/Blocks/SceneChanges.block
	Private/Shaders/Blocks/SceneResults.block
	Private/Shaders/Blocks/SceneWork.block
	Private/Shaders/Blocks/ViewWork.block
	Private/Shaders/Blocks/ViewScratch.block
	Private/Shaders/Blocks/ViewFeedback.block
	Private/Shaders/Blocks/VertexWork.block
	Private/Shaders/Blocks/VertexQueue.block
	Private/Shaders/Blocks/VertexBuild.block
	Private/Shaders/Blocks/VertexArgs.block
	Private/Shaders/Blocks/VertexTasks.block
	Private/Shaders/Blocks/VertexResults.block
	Private/Shaders/Blocks/DepthTasks.block
	Private/Shaders/Blocks/DepthProducts.block
	Private/Shaders/Blocks/DepthIndices.block
	Private/Shaders/Blocks/DepthCommand.block
	Private/Shaders/Blocks/DepthPrepare.block
	Private/Shaders/Blocks/DepthOrder.block
	Private/Shaders/Blocks/DepthOrderTasks.block
	Private/Shaders/Blocks/DepthOrderTarget.block
	Private/Shaders/Blocks/DepthVisibility.block
	Private/Shaders/Blocks/DepthTarget.block
	Private/Shaders/Blocks/DepthSource.block
	Private/Shaders/Blocks/DepthPyramid.block
	Private/Shaders/Blocks/DepthHistory.block
	Private/Shaders/Blocks/DepthArguments.block
	Private/Shaders/Blocks/DepthSealTarget.block
	Private/Shaders/Blocks/DepthSealArguments.block
	Private/Shaders/Blocks/DepthReduce.block
	Private/Shaders/Blocks/DepthWork.block
	Private/Shaders/Blocks/LightWork.block
	Private/Shaders/Blocks/LightTable.block
	Private/Shaders/Blocks/LightGrid.block
	Private/Shaders/Blocks/LightPixels.block
	Private/Shaders/Blocks/SurfaceSource.block
	Private/Shaders/Blocks/SurfaceScratch.block
	Private/Shaders/Blocks/SurfaceDifferentials.block
	Private/Shaders/Blocks/SurfaceRead.block
	Private/Shaders/Blocks/SurfaceReport.block
	Private/Shaders/Blocks/SurfacePixels.block
	Private/Shaders/Blocks/SurfaceArgs.block
	Private/Shaders/Blocks/Surface2Report.block
	Private/Shaders/Blocks/Surface2Pixels.block
	Private/Shaders/Blocks/SurfaceRecordCompact.block
	Private/Shaders/Blocks/SurfaceSourceAlt.block
	Private/Shaders/Blocks/SurfaceShadowCompact.block
	Private/Shaders/Blocks/SurfaceShadowGeometry.block
	Private/Shaders/Blocks/SurfaceTextureTable.block
	Private/Shaders/Blocks/SurfaceTextureFeedback.block
	Private/Shaders/Blocks/SurfaceRecord.block
	Private/Shaders/Blocks/DirectSurface.block
	Private/Shaders/Blocks/DirectGrid.block
	Private/Shaders/Blocks/DirectSurfaceReport.block
	Private/Shaders/Blocks/DirectReport.block
	Private/Shaders/Blocks/DirectTerms.block
	Private/Shaders/Blocks/DirectRead.block
	Private/Shaders/Blocks/DirectPixels.block
	Private/Shaders/Blocks/DirectResult.block
	Private/Shaders/Blocks/ShadowDifferentials.block
	Private/Shaders/Blocks/ShadowOutput.block
	Private/Shaders/Blocks/ShadowQueue.block
	Private/Shaders/Blocks/ShadowTarget.block
	Private/Shaders/Blocks/ShadowRead.block
	Private/Shaders/Blocks/VsmMeta.block
	Private/Shaders/Blocks/VsmTarget.block
	Private/Shaders/Blocks/VsmShadow.block
	Private/Shaders/Blocks/VsmDepth.block
	Private/Shaders/Blocks/VsmClear.block
	Private/Shaders/Blocks/VsmPool.block
	Private/Shaders/Blocks/VsmArgs.block
	Private/Shaders/Blocks/VsmPageMeta.block
	Private/Shaders/Blocks/VsmCache.block
	Private/Shaders/Blocks/VsmInvalidations.block
	Private/Shaders/Blocks/VsmInvalidateMeta.block
	Private/Shaders/Blocks/IndirectWork.block
	Private/Shaders/Blocks/IndirectSurface.block
	Private/Shaders/Blocks/IndirectSurfaceReport.block
	Private/Shaders/Blocks/IndirectReport.block
	Private/Shaders/Blocks/IndirectIrradiance.block
	Private/Shaders/Blocks/IndirectRead.block
	Private/Shaders/Blocks/IndirectShadow.block
	Private/Shaders/Blocks/IndirectShadowReport.block
	Private/Shaders/Blocks/IndirectResult.block
	Private/Shaders/Blocks/IndirectPixels.block
	Private/Shaders/Blocks/FrameExportDepth.block
	Private/Shaders/Blocks/FrameExportPixels.block
	Private/Shaders/Blocks/FrameExportWork.block
	Private/Shaders/Blocks/MotionVectorParams.block
	Private/Shaders/Blocks/MotionVectorScene.block
	Private/Shaders/Blocks/MotionVectorTasks.block
	Private/Shaders/Blocks/MotionVectorDepth.block
	Private/Shaders/Blocks/GtaoWork.block
	Private/Shaders/Blocks/ContactShadowWork.block
	Private/Shaders/Blocks/OcclusionDepth.block
	Private/Shaders/Blocks/OcclusionPyramid.block
	Private/Shaders/Blocks/OcclusionSurface.block
	Private/Shaders/Blocks/OcclusionReport.block
	Private/Shaders/Blocks/OcclusionAoOut.block
	Private/Shaders/Blocks/OcclusionDenoiseSurface.block
	Private/Shaders/Blocks/OcclusionDenoiseIn.block
	Private/Shaders/Blocks/OcclusionContactOut.block
	Private/Shaders/Blocks/OcclusionLightGrid.block
	Private/Shaders/Blocks/IndirectOcclusionWork.block
	Private/Shaders/Blocks/IndirectAo.block
	Private/Shaders/Blocks/IndirectShadowTerms.block
	Private/Shaders/Blocks/IndirectContact.block
	Private/Shaders/Blocks/MaterialGBufferWork.block
	Private/Shaders/Blocks/MaterialGBufferPixels.block
	Private/Shaders/Blocks/MaterialGBufferTemp.block
	Private/Shaders/Blocks/MaterialGBufferTempRead.block
	Private/Shaders/Blocks/MaterialGBufferReport.block
	Private/Shaders/Blocks/MaterialGBufferOutput.block
	Private/Shaders/Blocks/MaterialGBufferTextureTable.block
	Private/Shaders/Blocks/MaterialGBufferTextureFeedback.block
	Private/Shaders/Blocks/MaterialGBufferDirect.block
	Private/Shaders/Blocks/MaterialGBufferPrepare.block
	Private/Shaders/Blocks/MaterialGBufferShadow.block
	Private/Shaders/Blocks/MaterialGBufferIndirect.block
	Private/Shaders/Blocks/MaterialGBufferIndirectAo.block
	Private/Shaders/Blocks/MaterialGBufferCompose.block
	Private/Shaders/Blocks/MaterialGBufferComposeOcclusion.block
	Private/Shaders/Blocks/SsrWork.block
	Private/Shaders/Blocks/SsgiWork.block
	Private/Shaders/Blocks/SsrTemporalWork.block
	Private/Shaders/Blocks/ReflectionDepth.block
	Private/Shaders/Blocks/ReflectionPyramid.block
	Private/Shaders/Blocks/ReflectionSurface.block
	Private/Shaders/Blocks/ReflectionRadiance.block
	Private/Shaders/Blocks/ReflectionMaterial.block
	Private/Shaders/Blocks/SsrSkySh.block
	Private/Shaders/Blocks/SsrOutput.block
	Private/Shaders/Blocks/SsrReport.block
	Private/Shaders/Blocks/SsgiOutput.block
	Private/Shaders/Blocks/SsgiReport.block
	Private/Shaders/Blocks/SsrResetReport.block
	Private/Shaders/Blocks/SsrTemporalCurrent.block
	Private/Shaders/Blocks/SsrTemporalHistory.block
	Private/Shaders/Blocks/SsrTemporalDepth.block
	Private/Shaders/Blocks/SsrTemporalSurface.block
	Private/Shaders/Blocks/SsrTemporalPrevDepth.block
	Private/Shaders/Blocks/SsrTemporalHistoryOut.block
	Private/Shaders/Blocks/SsrTemporalOutput.block
	Private/Shaders/Blocks/SsrTemporalPrevDepthOut.block
	Private/Shaders/Blocks/VsmLocalMeta.block
	Private/Shaders/Blocks/VsmLocalShadow.block
	Private/Shaders/Blocks/VsmLocalPageMeta.block
	Private/Shaders/Blocks/VsmLocalDepth.block
	Private/Shaders/Blocks/VsmLocalLights.block
	Private/Shaders/Blocks/VsmLocalCache.block
	Private/Shaders/Blocks/VsmLocalArgs.block
	Private/Shaders/Blocks/VsmLocalCullTarget.block
	Private/Shaders/Blocks/VsmLocalPool.block
	Private/Shaders/Blocks/VsmLocalTarget.block
	Private/Shaders/Blocks/TranslucentFrame.block
	Private/Shaders/Blocks/TranslucentItem.block
	Private/Shaders/Blocks/TranslucentVertex.block
	Private/Shaders/Blocks/TranslucentWork.block
	Private/Shaders/Blocks/TranslucentCopyWork.block
	Private/Shaders/Blocks/VertexDeformSource.block
	Private/Shaders/Blocks/VertexDeformInstances.block
	Private/Shaders/Blocks/VertexDeformBones.block
	Private/Shaders/Blocks/VertexDeformOutput.block
	Private/Shaders/Blocks/VertexDeformWork.block
	Private/Shaders/Blocks/VertexDeformRead18.block
	Private/Shaders/Blocks/VertexDeformGeoDirectory.block
	Private/Shaders/Blocks/VertexDeformGeoTable.block
	Private/Shaders/Blocks/VertexDeformGeoPool.block
	Private/Shaders/Blocks/MotionVectorDeformedParams.block
	Private/Shaders/Blocks/FrameExportReflectionSsr.block
	Private/Shaders/Blocks/FrameExportReflectionSsgi.block
	Private/Shaders/Blocks/FrameExportReflectionMaterial.block
	Private/Shaders/Blocks/FrameExportReflectionWork.block)
