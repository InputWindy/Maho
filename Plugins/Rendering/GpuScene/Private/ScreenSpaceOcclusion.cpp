/// GTAO with a bent normal and screen-space contact shadows. See
/// docs/ue_distill/RenderGtaoContactShadows_UE56_DISTILL.md.
#include "ScreenSpaceOcclusionPasses.h"

#include <cmath>
#include <format>
#include <span>
#include <utility>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Occlusion;
using namespace PageStreaming;

struct FOcclusionPending
{
	FScreenSpaceOcclusionFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 AoOffset{}, ContactOffset{};
};

bool ValidDesc(const FScreenSpaceOcclusionDesc& D)
{
	if (D.Gtao.Enabled)
	{
		const auto& G = D.Gtao;
		if (G.NumDirections<1 || G.NumDirections>16 || G.NumSteps<1 || G.NumSteps>32 ||
			G.FilterRadius<1 || G.FilterRadius>2 || !std::isfinite(G.WorldRadius) ||
			!(G.WorldRadius>0.0f) || !std::isfinite(G.Thickness) || G.Thickness<0.0f ||
			!(G.Thickness<1.0f) || !std::isfinite(G.Power) || !(G.Power>0.0f) ||
			!std::isfinite(G.Intensity) || G.Intensity<0.0f || G.Intensity>2.0f ||
			!std::isfinite(G.FadeDistance) || !(G.FadeDistance>0.0f) ||
			!std::isfinite(G.FadeRadius) || !(G.FadeRadius>0.0f) ||
			!std::isfinite(G.BentNormalWeight) || G.BentNormalWeight<0.0f ||
			G.BentNormalWeight>1.0f || !std::isfinite(G.MaxPixelRadius) ||
			G.MaxPixelRadius<4.0f || G.MaxPixelRadius>512.0f)
			return false;
	}
	if (D.ContactShadows.Enabled)
	{
		const auto& C = D.ContactShadows;
		if (C.NumSteps<1 || C.NumSteps>32 || !std::isfinite(C.RayLength) ||
			!(C.RayLength>0.0f) || !std::isfinite(C.CompareToleranceScale) ||
			!(C.CompareToleranceScale>0.0f) || !std::isfinite(C.SurfaceBias) ||
			C.SurfaceBias<0.0f || !std::isfinite(C.Intensity) || C.Intensity<0.0f ||
			C.Intensity>1.0f || !std::isfinite(C.FadeDistance) || !(C.FadeDistance>0.0f) ||
			!std::isfinite(C.NormalGrazingFade) || C.NormalGrazingFade<0.0f ||
			C.NormalGrazingFade>0.5f)
			return false;
	}
	return true;
}

bool DecodeHeader(const FScreenSpaceOcclusionFrame& F,FScreenSpaceOcclusionResult& R,std::string& Error)
{
	const auto& H = R.Header;
	R.Version = H[0];
	R.View = H[1];
	R.Width = H[2];
	R.Height = H[3];
	R.SceneSnapshot = Pair(H[4],H[5]);
	R.GeometrySnapshot = Pair(H[6],H[7]);
	R.TextureSnapshot = Pair(H[8],H[9]);
	R.Revision = Pair(H[10],H[11]);
	R.Fault = H[12];
	R.Covered = H[13];
	R.WithNormal = H[14];
	R.AoEvaluated = H[15];
	R.AoOccluded = H[16];
	R.ContactEvaluated = H[17];
	R.ContactOccluded = H[18];
	if (R.Fault) return Fail(Error,std::format("Screen-space occlusion fault {} in view {}",
		R.Fault,F.View));
	if (R.Version!=KScreenSpaceOcclusionVersion || R.View!=F.View || R.Width!=F.Width ||
		R.Height!=F.Height || R.SceneSnapshot!=F.SceneSnapshot ||
		R.GeometrySnapshot!=F.GeometrySnapshot || R.TextureSnapshot!=F.TextureSnapshot ||
		R.Revision!=F.Revision)
		return Fail(Error,"Screen-space occlusion publication mismatch");
	for (U32 I=19; I<KScreenSpaceOcclusionHeaderWords; ++I)
		if (H[I]) return Fail(Error,"Screen-space occlusion reserved header word nonzero");
	const U32 Pixels = F.Width*F.Height;
	if (R.Covered>Pixels || R.WithNormal>R.Covered || R.AoEvaluated>R.WithNormal ||
		R.AoOccluded>R.AoEvaluated || R.ContactEvaluated>R.WithNormal ||
		R.ContactOccluded>R.ContactEvaluated ||
		(!F.Desc.Gtao.Enabled && (R.AoEvaluated || R.AoOccluded)) ||
		(!F.Desc.ContactShadows.Enabled && (R.ContactEvaluated || R.ContactOccluded)) ||
		(!F.Desc.Gtao.Enabled && !F.Desc.ContactShadows.Enabled))
		return Fail(Error,"Screen-space occlusion receiver or mechanism counts invalid");
	return true;
}

bool CheckAoPixels(const FScreenSpaceOcclusionResult& R)
{
	const U32 Pixels = R.Width*R.Height;
	if (R.AoPixels.size()!=U64(Pixels)*KAOPixelWords) return false;
	U32 Occluded{};
	for (U32 I=0; I<Pixels; ++I)
	{
		const auto* P = R.AoPixels.data()+U64(I)*KAOPixelWords;
		const float X = Float(P[0]), Y = Float(P[1]), Z = Float(P[2]), A = Float(P[3]);
		if (!std::isfinite(X) || !std::isfinite(Y) || !std::isfinite(Z) ||
			!std::isfinite(A) || A<0.0f || A>1.0f) return false;
		const float Len = std::sqrt(X*X+Y*Y+Z*Z);
		if (!(Len<1e-6f) && std::abs(Len-1.0f)>1e-2f) return false;
		if (A<1.0f) ++Occluded;
	}
	return Occluded==R.AoOccluded;
}

bool CheckContactPixels(const FScreenSpaceOcclusionResult& R)
{
	const U32 Pixels = R.Width*R.Height;
	if (R.ContactPixels.size()!=Pixels) return false;
	U32 Occluded{};
	for (U32 I=0; I<Pixels; ++I)
	{
		const float Visibility = Float(R.ContactPixels[I]);
		if (!std::isfinite(Visibility) || Visibility<0.0f || Visibility>1.0f) return false;
		if (Visibility<1.0f) ++Occluded;
	}
	return Occluded==R.ContactOccluded;
}

class FScreenSpaceOcclusion final : public IScreenSpaceOcclusion
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{};
	bool Inspection{}, Recording{};
	FScreenSpaceOcclusionPasses Passes;
	FPageTransferRing Ring;
	std::vector<FOcclusionPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KAOPixelWords)
			return Fail(Error,"Invalid screen-space occlusion lifetime or pixel capacity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Screen-space occlusion requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;

		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,
			{Frames,3,MaxFeedbackBytes(MaxPixels,AllowInspection)}))
			return Fail(Error,"Screen-space occlusion readback allocation failed");
		Rhi = Hardware;
		Device = Generation;
		Limit = MaxPixels;
		Inspection = AllowInspection;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		Pending.clear();
		Passes = {};
		Limit = 0;
		Rhi = nullptr;
		return true;
	}

private:
	bool Capture(IRDGBuilder& G,FOcclusionPending& P)
	{
		auto& F = P.Frame;
		const U32 Pixels = F.Width*F.Height;
		F.ReadbackBytes = FeedbackBytes(F.Desc,Pixels,F.Inspect);
		U64 Offset{};
		if (!Ring.Capture(F.Readback,G,{F.Report},ReportBytes,Offset)) return false;
		if (F.Inspect && F.Desc.Gtao.Enabled)
		{
			if (!Ring.Capture(F.Readback,G,{F.AoPixels},AoBytes(Pixels),P.AoOffset)) return false;
		}
		if (F.Inspect && F.Desc.ContactShadows.Enabled)
		{
			if (!Ring.Capture(F.Readback,G,{F.ContactPixels},ContactBytes(Pixels),P.ContactOffset))
				return false;
		}
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Depth,
		const FLightFrame* Lights,const FLightGridFrame* Grid,const FSurfaceFrame& Surface,
		const FScreenSpaceOcclusionDesc& Desc,bool Inspect,FScreenSpaceOcclusionFrame& Out,
		std::string& Error) override
	{
		Out = {};
		Error.clear();
		FOcclusionPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid screen-space occlusion device, slot, inspection mode or extent");
		if (!Desc.AnyEnabled() || !ValidDesc(Desc))
			return Reject("Invalid screen-space occlusion descriptor");
		if (!Depth::MatchesDepth(G,Slot,Camera,Depth) ||
			!Surface::MatchesSurface(G,Slot,Camera,Depth,Surface) ||
			!Depth.Pyramid.IsValid() ||
			G.GetBufferSize(Depth.Pyramid)!=4ull*FDepthLayout(Depth.Width,Depth.Height).Words)
			return Reject("Screen-space occlusion requires matching depth and surface publications");
		if (Desc.ContactShadows.Enabled)
		{
			if (!Lights || !Grid || !Lights::MatchesGrid(G,Slot,Camera,Depth,*Lights,*Grid))
				return Reject("Contact shadows require matching light table and grid publications");
		}

		F.SceneSnapshot = Depth.SceneSnapshot;
		F.GeometrySnapshot = Depth.GeometrySnapshot;
		F.TextureSnapshot = Depth.TextureSnapshot;
		F.Revision = Desc.ContactShadows.Enabled && Grid ? Grid->Revision : 0;
		F.View = Depth.View;
		F.Width = Depth.Width;
		F.Height = Depth.Height;
		F.Desc = Desc;
		F.Inspect = Inspect;
		if (!Ring.Open(Slot,F.Readback)) return Reject("Screen-space occlusion readback ring full");
		if (!Passes.Add(G,Depth,Lights,Grid,Surface,F) || !Capture(G,P))
			return Reject("Screen-space occlusion graph or readback recording failed");
		F.Recording = std::make_shared<const FOcclusionRecording>(FOcclusionRecording{
			Surface.Recording,Desc.ContactShadows.Enabled?Grid->Recording:nullptr,F});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		G.OnFrameSubmitted([this,Index=F.Readback.Index](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			if (Receipt.Epoch) Pending[Index].Receipt = Receipt;
			else Pending[Index] = {};
		});
		return true;
	}

	bool Ready(const FScreenSpaceOcclusionFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FScreenSpaceOcclusionFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FOcclusionPending& P,FScreenSpaceOcclusionResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Screen-space occlusion header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		if (!F.Inspect) return true;
		const U32 Pixels = F.Width*F.Height;
		if (F.Desc.Gtao.Enabled)
		{
			R.AoPixels.resize(U64(Pixels)*KAOPixelWords);
			if (!Read(R.AoPixels,P.AoOffset) || !CheckAoPixels(R))
				return Fail(Error,"Screen-space occlusion AO inspection readback or records invalid");
		}
		if (F.Desc.ContactShadows.Enabled)
		{
			R.ContactPixels.resize(Pixels);
			if (!Read(R.ContactPixels,P.ContactOffset) || !CheckContactPixels(R))
				return Fail(Error,"Screen-space occlusion contact inspection readback or records invalid");
		}
		return true;
	}

public:
	bool Consume(const FScreenSpaceOcclusionFrame& F,FScreenSpaceOcclusionResult& Out,
		std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Screen-space occlusion feedback stale or pending");
		FScreenSpaceOcclusionResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Screen-space occlusion feedback retirement failed");
		P = {};
		if (!Ok)
		{
			R.AoPixels.clear();
			R.ContactPixels.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IScreenSpaceOcclusion> MakeScreenSpaceOcclusion()
{
	return std::make_unique<FScreenSpaceOcclusion>();
}
} // namespace Maho::GpuScene
