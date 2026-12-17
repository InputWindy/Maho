/// Preserve both the exact direct-light producer and the source values
/// attached to this graph. A view number or revision is not a lease.
#pragma once

#include <GpuScene/IIndirectLighting.h>
#include "DirectPublication.h"

namespace Maho::GpuScene::Detail::Indirect
{
struct FIndirectRecording
{
	std::shared_ptr<const Direct::FDirectRecording> Lighting;
	FIndirectFrame Published; // without the back reference
};

constexpr U64 ReportBytes = 4*KIndirectHeaderWords;
constexpr U64 PixelBytes(U32 Pixels) { return 4ull*Pixels*KIndirectPixelWords; }
constexpr U64 FeedbackBytes(U32 Pixels,bool Inspect)
{
	return ReportBytes+(Inspect?2*PixelBytes(Pixels):0);
}

[[nodiscard]] inline bool MatchesIndirect(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Source,const FLightFrame& Table,const FLightGridFrame& Grid,
	const FSurfaceFrame& Receiver,const FDirectFrame& Visible,const FSkySource& Sky,FIndirectFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	return R && R->Lighting==Visible.Recording && R->Published==Frame && Sky==Frame.Sky &&
		Direct::MatchesDirect(G,Slot,Camera,Source,Table,Grid,Receiver,Visible) &&
		G.GetBufferSize(Frame.Report)==ReportBytes &&
		G.GetBufferSize(Frame.Irradiance)==PixelBytes(Frame.Width*Frame.Height) &&
		G.GetBufferSize(Frame.Pixels)==PixelBytes(Frame.Width*Frame.Height);
}
} // namespace Maho::GpuScene::Detail::Indirect
