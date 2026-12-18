/// Preserve the exact depth, surface, light table and grid publications that
/// produced the occlusion frame. A view number or revision is not a lease.
#pragma once

#include <GpuScene/IScreenSpaceOcclusion.h>
#include "SurfacePublication.h"
#include "LightGridPublication.h"

#include <utility>

namespace Maho::GpuScene::Detail::Occlusion
{
struct FOcclusionRecording
{
	std::shared_ptr<const Surface::FSurfaceRecording> Receiver;
	std::shared_ptr<const Lights::FGridRecording> Grid;
	FScreenSpaceOcclusionFrame Published; // before attaching Recording
};

constexpr U64 ReportBytes = 4*KScreenSpaceOcclusionHeaderWords;
constexpr U64 AoBytes(U32 Pixels) { return 4ull*Pixels*KAOPixelWords; }
constexpr U64 ContactBytes(U32 Pixels) { return 4ull*Pixels*KContactPixelWords; }

constexpr U64 FeedbackBytes(const FScreenSpaceOcclusionDesc& Desc,U32 Pixels,bool Inspect)
{
	U64 Bytes = ReportBytes;
	if (Inspect && Desc.Gtao.Enabled) Bytes += AoBytes(Pixels);
	if (Inspect && Desc.ContactShadows.Enabled) Bytes += ContactBytes(Pixels);
	return Bytes;
}

constexpr U64 MaxFeedbackBytes(U32 Pixels,bool Inspect)
{
	return ReportBytes+(Inspect?AoBytes(Pixels)+ContactBytes(Pixels):0);
}

/// The caller's depth and surface must be the same graph publications that
/// occluded the frame. Contact shadows additionally retain the grid and its
/// light table. An absent optional publication is rejected when that
/// mechanism is enabled and ignored otherwise.
[[nodiscard]] inline bool MatchesOcclusion(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Depth,const FLightFrame* Lights,const FLightGridFrame* Grid,
	const FSurfaceFrame& Surface,FScreenSpaceOcclusionFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	if (!R || R->Published!=Frame || R->Receiver!=Surface.Recording) return false;
	if (!Depth::MatchesDepth(G,Slot,Camera,Depth) ||
		!Surface::MatchesSurface(G,Slot,Camera,Depth,Surface)) return false;
	if (!Depth.Pyramid.IsValid() ||
		G.GetBufferSize(Depth.Pyramid)!=4ull*FDepthLayout(Depth.Width,Depth.Height).Words)
		return false;
	const U32 Pixels = Frame.Width*Frame.Height;
	if (Frame.Desc.Gtao.Enabled)
	{
		if (!Frame.AoPixels.IsValid() || G.GetBufferSize(Frame.AoPixels)!=AoBytes(Pixels))
			return false;
	}
	else if (Frame.AoPixels.IsValid()) return false;
	if (Frame.Desc.ContactShadows.Enabled)
	{
		if (!Lights || !Grid || R->Grid!=Grid->Recording ||
			!Lights::MatchesGrid(G,Slot,Camera,Depth,*Lights,*Grid)) return false;
		if (!Frame.ContactPixels.IsValid() ||
			G.GetBufferSize(Frame.ContactPixels)!=ContactBytes(Pixels)) return false;
	}
	else if (Frame.ContactPixels.IsValid()) return false;
	return G.GetBufferSize(Frame.Report)==ReportBytes;
}
} // namespace Maho::GpuScene::Detail::Occlusion
