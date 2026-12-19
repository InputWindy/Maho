/// Per-pixel screen velocity for temporal anti-aliasing consumers. The pass is a
/// pure mechanism: it reads the published scene table / vertex queue / visibility
/// depth of one view and writes ONE rg16f screen-velocity texture. No post-process
/// plugin type is referenced from here. The GPU pass is pure GLSL registered as
/// GpuScene.MotionVector.Export (see cmake/MahoOfflineShaderPack.py).
///
/// Velocities are in UNJITTERED UV units (Vulkan Y-down, the same convention as
/// `PostProcess::FPostProcessFrameDesc::VelocityTexture`): `PrevUv - UnjitteredUv`,
/// so a consumer recovers the history lookup with `HistoryUv = Uv + VelocityUv`.
/// The previous-frame transform of every instance already lives in the scene
/// table (`gsPreviousRow`), and the visibility buffer already identifies the
/// winning instance/task of each pixel, so one compute pass reproduces the exact
/// world-space motion of covered pixels and the exact camera motion of the far
/// plane (UE 5.6 VelocityCommon.ush:9-21, SceneData.ush:1225-1251).
#pragma once

#include <GpuScene/IFrameExport.h>
#include <GpuScene/IVertexDeform.h>

namespace Maho::GpuScene
{
/// The velocity target is rg16f. Anything else is rejected by Initialize rather
/// than producing a pipeline whose storage image cannot be bound.
struct FMotionVectorDesc
{
	ERHIFormat VelocityFormat = ERHIFormat::R16G16_SFloat;
};

/// The two camera matrices of one motion vector publication. Both are the
/// UNJITTERED `Projection * View` (current inverse, previous forward), exactly
/// the pair the temporal resolve consumes. `JitterPixels` is the CURRENT frame's
/// sub-pixel jitter in pixels: the pass subtracts it once from the reconstructed
/// surface position, never from the previous projection.
struct FMotionVectorCamera
{
	FMat4 CurrInvViewProj{};
	FMat4 PrevViewProj{};
	FVec2 JitterPixels{};
	/// A cut frame has no valid previous view: every pixel publishes zero instead
	/// of a meaningless reprojection (UE 5.6 VelocityRendering.cpp:475-502).
	bool bCameraCut = false;
	/// Forward current UNJITTERED `Projection * View`. Only RecordDeformed uses
	/// it to project deformed current vertices for exact perspective-correct
	/// barycentrics; Record keeps its depth-reconstruction path untouched.
	FMat4 CurrViewProj{};
};

/// One transient uniform buffer (the two matrices and the jitter/meta row) and
/// one compute pass. Record creates no transient textures of its own; the caller
/// supplies VelocityOut (one texture on its FRDGPlan).
[[nodiscard]] inline constexpr FRDGPlan MotionVectorPlan() { return {1,0,1}; }

/// One export pass over the published scene / vertex / depth chain of a view.
/// The pass reads the exact graph publications and inserts no work when they do
/// not belong to the same view.
class IMotionVectorExport
{
public:
	virtual ~IMotionVectorExport() = default;

	/// Defaults: rg16f velocity. Any other format is rejected here.
	[[nodiscard]] virtual bool Initialize(const FMotionVectorDesc& Desc,std::string& Error) = 0;
	[[nodiscard]] bool Initialize(std::string& Error) { return Initialize(FMotionVectorDesc{},Error); }

	/// Camera is the raster camera of this view (its matrices and jitter were
	/// already consumed by the depth publication); MotionCamera carries the
	/// unjittered current/previous view-projection pair. The output is the
	/// screen velocity `PrevUv - UnjitteredUv` of every pixel: the winning
	/// instance's current-to-previous transform for covered pixels (identity
	/// when the instance has no retained history), and the camera reprojection
	/// of the far plane for background. All reads and writes are ordered by the
	/// graph; Failure rejects the graph.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,const FView& Camera,const FSceneFrame& Scene,
		const FVertexFrame& Vertex,const FDepthFrame& Depth,const FMotionVectorCamera& MotionCamera,
		FRDGTextureHandle VelocityOut,std::string& Error) = 0;
	/// Deformed variant. Geometry supplies the GPAG directory/table/pool at
	/// storage slots 3..5 and Deform supplies the deformed vertex store at slot
	/// 6 (bindings 15..18). MotionCamera.CurrViewProj must be finite. The
	/// original Record path is untouched.
	[[nodiscard]] virtual bool RecordDeformed(IRDGBuilder& Graph,const FView& Camera,
		const FSceneFrame& Scene,const GeometryGpu::FGeometryFrame& Geometry,
		const FVertexFrame& Vertex,const FDepthFrame& Depth,const FMotionVectorCamera& MotionCamera,
		const FVertexDeformFrame& Deform,FRDGTextureHandle VelocityOut,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
