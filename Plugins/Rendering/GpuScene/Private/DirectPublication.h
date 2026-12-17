/// Retain the exact lighting and receiver publications together so that
/// downstream consumers cannot pair a new surface with an old estimate.
#pragma once

#include <GpuScene/IDirectLighting.h>
#include "LightGridPublication.h"
#include "SurfacePublication.h"

namespace Maho::GpuScene::Detail::Direct
{
struct FDirectRecording
{
	std::shared_ptr<const Lights::FGridRecording> Grid;
	std::shared_ptr<const Surface::FSurfaceRecording> Receiver;
	FDirectFrame Published; // before attaching Recording
};

constexpr U64 ReportBytes = 4*KDirectHeaderWords;
constexpr U64 TermBytes(U32 Pixels) { return 4ull*Pixels*KDirectTermWords; }
constexpr U64 PixelBytes(U32 Pixels) { return 4ull*Pixels*KDirectPixelWords; }
constexpr U64 ShadowBytes(const FDirectFrame& F)
{
	return 4*ShadowWords(F.Width*F.Height,F.HighWater,F.Inspect);
}

constexpr U64 FeedbackBytes(U32 Pixels,U32 Slots,bool Inspect)
{
	const U64 Direct = ReportBytes+(Inspect?TermBytes(Pixels)+PixelBytes(Pixels):0);
	if (!Slots) return Direct;
	return 2*Direct+4*(Inspect?ShadowWords(Pixels,Slots,true):KShadowHeaderWords);
}

[[nodiscard]] inline bool MatchesDirect(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Source,const FLightFrame& Table,const FLightGridFrame& Grid,
	const FSurfaceFrame& Receiver,FDirectFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	return R && R->Grid==Grid.Recording && R->Receiver==Receiver.Recording && R->Published==Frame &&
		Lights::MatchesGrid(G,Slot,Camera,Source,Table,Grid) &&
		Surface::MatchesSurface(G,Slot,Camera,Source,Receiver) &&
		G.GetBufferSize(Frame.Report)==ReportBytes &&
		G.GetBufferSize(Frame.Terms)==TermBytes(Frame.Width*Frame.Height) &&
		G.GetBufferSize(Frame.Pixels)==PixelBytes(Frame.Width*Frame.Height) &&
		(!Frame.Shadow.IsValid() || (Source.Recording->Inputs->Budget.ShadowCasters &&
			G.GetBufferSize(Frame.Shadow)==ShadowBytes(Frame) &&
			G.GetBufferSize(Frame.ShadowReport)==ReportBytes &&
			G.GetBufferSize(Frame.ShadowTerms)==TermBytes(Frame.Width*Frame.Height) &&
			G.GetBufferSize(Frame.ShadowPixels)==PixelBytes(Frame.Width*Frame.Height)));
}
} // namespace Maho::GpuScene::Detail::Direct
