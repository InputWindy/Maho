/// Graph-only association with the original visibility and vertex stream.
/// A numeric view and snapshot can coincide across independent publications.
#pragma once

#include <GpuScene/ISurfaceResolve.h>
#include "DepthPublication.h"

namespace Maho::GpuScene::Detail::Surface
{
struct FSurfaceRecording
{
	std::shared_ptr<const Depth::FDepthRecording> Source;
	FSurfaceFrame Published; // no self-reference
};

constexpr U64 ReportBytes(U32 Samples)
{
	return 4*(KSurfaceHeaderWords+U64(Samples)*KSurfaceSampleWords);
}

constexpr U64 PixelBytes(U32 Pixels)
{
	return 4ull*Pixels*KSurfacePixelWords;
}

[[nodiscard]] inline bool MatchesSurface(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Source,FSurfaceFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	return R && R->Source==Source.Recording && R->Published==Frame &&
		Depth::MatchesDepth(G,Slot,Camera,Source) &&
		G.GetBufferSize(Frame.Report)==ReportBytes(Frame.SampleCount) &&
		G.GetBufferSize(Frame.Pixels)==PixelBytes(Frame.Width*Frame.Height) &&
		(Source.Recording->Inputs->Budget.ShadowCasters?
			G.GetBufferSize(Frame.Differentials)==PixelBytes(Frame.Width*Frame.Height):
			!Frame.Differentials.IsValid());
}
} // namespace Maho::GpuScene::Detail::Surface
