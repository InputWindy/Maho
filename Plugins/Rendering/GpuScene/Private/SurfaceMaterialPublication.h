/// Graph-only association with the surface and depth publications that
/// produced this material frame. See GpuScene/ISurfaceMaterial.h.
#pragma once

#include <GpuScene/ISurfaceMaterial.h>
#include "SurfacePublication.h"

namespace Maho::GpuScene::Detail::Material
{
struct FMaterialRecording
{
	std::shared_ptr<const Depth::FDepthRecording> Source;
	std::shared_ptr<const Surface::FSurfaceRecording> Surface;
	FMaterialGBufferFrame Published; // captured before attaching Recording
};

constexpr U64 MaterialReportBytes()
{
	return 4ull*KMaterialHeaderWords;
}

constexpr U64 MaterialGBufferBytes(U32 Pixels)
{
	return 4ull*Pixels*KMaterialGBufferWords;
}

constexpr U64 MaterialTempBytes(U32 Pixels)
{
	return 4ull*Pixels*KMaterialTempWords;
}

/// A material frame may only be consumed with the identical depth and surface
/// recordings of the same graph, camera and buffer capacity.
[[nodiscard]] inline bool MatchesMaterial(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Depth,const FSurfaceFrame& Surface,FMaterialGBufferFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	return R && R->Source==Depth.Recording && R->Surface==Surface.Recording &&
		R->Published==Frame && Surface.Recording && Surface.Recording->Source==Depth.Recording &&
		Depth::MatchesDepth(G,Slot,Camera,Depth) &&
		Surface::MatchesSurface(G,Slot,Camera,Depth,Surface) &&
		G.GetBufferSize(Frame.Report)==MaterialReportBytes() &&
		G.GetBufferSize(Frame.GBuffer)==MaterialGBufferBytes(Frame.Width*Frame.Height);
}
} // namespace Maho::GpuScene::Detail::Material
