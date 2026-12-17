/// Scene and light handles must originate from the same graph and slot.
/// See docs/ue_distill/RenderLightScene.md.
#pragma once

#include <GpuScene/ILightScene.h>
#include "ScenePublication.h"

namespace Maho::GpuScene::Detail
{
struct FLightRecording
{
	std::shared_ptr<const FRecording> Scene;
	FRDGBufferHandle Table;
	U64 Revision{};
	U32 Capacity{}, HighWater{}, Live{};
};

[[nodiscard]] inline bool MatchesLights(IRDGBuilder& G,std::size_t Slot,
	const std::shared_ptr<const FRecording>& S,const FLightFrame& Frame)
{
	const auto& R = Frame.Recording;
	return S && S->Graph==&G && S->FrameSlot==Slot && R && R->Scene==S &&
		Frame.Session==S->Session && Frame.Snapshot==S->Snapshot && R->Table==Frame.Table &&
		R->Revision==Frame.Revision && R->Capacity==Frame.Capacity &&
		R->HighWater==Frame.HighWater && R->Live==Frame.Live;
}
} // namespace Maho::GpuScene::Detail
