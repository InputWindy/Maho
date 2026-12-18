/// A graph may contain distinct scenes with equal numeric snapshots or
/// distinct views with equal IDs. Bind the depth target to the same
/// immutable view proof as its producer. No pointer survives as a GPU key.
#pragma once

#include <GpuScene/IDepthRaster.h>
#include "VertexDispatch.h"

namespace Maho::GpuScene::Detail::Depth
{
struct FDepthRecording
{
	std::shared_ptr<const Vertex::FViewRecording> Inputs;
	FDepthFrame Published; // captured before attaching Recording
	FDepthWork Work; // exact camera and projection coefficients used for rasterization
};

inline bool MatchesDepth(IRDGBuilder& G,std::size_t Slot,const FView& Camera,FDepthFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	if (!R || !R->Inputs || R->Published!=Frame) return false;
	const auto& S = R->Inputs->Scene;
	const auto& C = R->Inputs->Camera;
	const auto Same = [](FVec3 A,FVec3 B){ return A.X==B.X && A.Y==B.Y && A.Z==B.Z; };
	return S && S->Graph==&G && S->FrameSlot==Slot && S->Snapshot==Frame.SceneSnapshot &&
		R->Inputs->Capacity==Frame.Capacity &&
		G.GetBufferSize(R->Inputs->Tasks)==Vertex::QueueBytes(Frame.Capacity) &&
		G.GetBufferSize(Frame.Depth)>=4*(VisibilityOrderOffset(Frame.Width*Frame.Height)+2ull*Frame.Capacity) &&
		C.View==Camera.View && C.TextureView==Camera.TextureView && C.Width==Camera.Width &&
		C.Height==Camera.Height && Same(C.Position,Camera.Position) && Same(C.Target,Camera.Target) &&
		C.FovYRadians==Camera.FovYRadians && C.NearZ==Camera.NearZ && C.FarZ==Camera.FarZ &&
		C.PixelError==Camera.PixelError &&
		C.JitterPixels.X==Camera.JitterPixels.X && C.JitterPixels.Y==Camera.JitterPixels.Y;
}
} // namespace Maho::GpuScene::Detail::Depth
