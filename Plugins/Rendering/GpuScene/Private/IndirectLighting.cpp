/// Sky and visible direct light share a single immutable view publication.
/// See docs/ue_distill/{RenderSkyIrradiance,RenderSubmission}.md.
#include "IndirectPasses.h"
#include "ScreenSpaceOcclusionPublication.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Indirect;
using namespace PageStreaming;

struct FIndirectPending
{
	FIndirectFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 IrradianceOffset{}, PixelOffset{};
	// True for material-aware frames: indirect and compose use the PBR
	// response and the compose pass adds material emissive, so the legacy
	// ambient/direct union relation no longer bounds CombinedLit exactly.
	bool Material{};
};

bool ValidSource(const FSkySource& Sky)
{
	if (!Sky.Revision) return false;
	for (U32 Word : Sky.Parameters())
	{
		const float Value = Float(Word);
		if (!std::isfinite(Value) || Value<0 || (!Sky.Present && Word)) return false;
	}
	return true;
}

bool DecodeHeader(const FIndirectFrame& F,FIndirectResult& R,std::string& Error,bool Material=false)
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
	R.Fault = H[15];
	R.Sky = {Pair(H[12],H[13]),H[14]!=0,{Float(H[16]),Float(H[17]),Float(H[18])},
		{Float(H[19]),Float(H[20]),Float(H[21])},Float(H[22])};
	R.Covered = H[23];
	R.WithNormal = H[24];
	R.IndirectLit = H[25];
	R.Consumed = H[26];
	R.CombinedLit = H[27];
	R.DirectLit = H[28];
	R.EvaluatedPixels = H[29];
	R.ComposedPixels = H[30];
	if (R.Fault) return Fail(Error,std::format("Indirect lighting fault {} in view {}",R.Fault,F.View));
	if (R.Version!=KIndirectVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
		R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
		R.TextureSnapshot!=F.TextureSnapshot || R.Revision!=F.Revision || H[14]>1 || R.Sky!=F.Sky || H[31])
		return Fail(Error,"Indirect lighting publication mismatch");
	// Non-negative energy makes the set of lit receivers the union
	// of the sets from the two inputs, with no cancellation. Material frames
	// additionally carry emissive, which can light a pixel with no direct or
	// indirect contribution, so that union bound is relaxed for them only.
	const U32 Pixels = F.Width*F.Height;
	if (R.EvaluatedPixels!=Pixels || R.ComposedPixels!=Pixels || R.Covered>Pixels ||
		R.Consumed!=R.Covered || R.WithNormal>R.Covered || R.CombinedLit>R.WithNormal ||
		R.DirectLit>R.CombinedLit || R.IndirectLit>R.CombinedLit ||
		(!Material && R.CombinedLit>R.DirectLit+R.IndirectLit) || (!R.Sky.Present && R.IndirectLit))
		return Fail(Error,"Indirect receiver or composition counts invalid");
	return true;
}

// Inspection only. The project can also check the exact sum against its
// own direct-light readback. No surface integration runs on the host.
bool CheckPixels(const FIndirectResult& R)
{
	U32 Covered{}, WithNormal{}, IndirectLit{}, CombinedLit{};
	for (U32 I=0; I<R.ComposedPixels; ++I)
	{
		const auto* Sky = R.Irradiance.data()+I*KIndirectPixelWords;
		const auto* Sum = R.Pixels.data()+I*KIndirectPixelWords;
		const U32 Flags = Sky[3], Full = Sum[3];
		if (Flags!=(Full&47u) || (Full&~(47u|3840u)) || (Full&768u)==768u ||
			(!(Flags&1u) && Full) || (!(Flags&32u) && Full!=Flags)) return false;
		bool Ambient = false, Lit = false;
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const float A = Float(Sky[Channel]), B = Float(Sum[Channel]);
			if (!std::isfinite(A) || !std::isfinite(B) || A<0 || B<A ||
				(!(Flags&32u) && (Sky[Channel] || Sum[Channel])) ||
				(!R.Sky.Present && Sky[Channel])) return false;
			Ambient = Ambient || A>0;
			Lit = Lit || B>0;
		}
		Covered += Flags&1u;
		WithNormal += (Flags>>5)&1u;
		IndirectLit += Ambient;
		CombinedLit += Lit;
	}
	return Covered==R.Covered && WithNormal==R.WithNormal &&
		IndirectLit==R.IndirectLit && CombinedLit==R.CombinedLit;
}

class FIndirectLighting final : public IIndirectLighting
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{};
	bool Inspection{}, Recording{};
	FIndirectPasses Passes;
	FPageTransferRing Ring;
	std::vector<FIndirectPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) override
	{
		Error.clear();
		// Every receiver needs both the full surface and the two RGB buffers.
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KSurfacePixelWords || MaxPixels>KMaxWords/KIndirectPixelWords)
			return Fail(Error,"Invalid indirect lighting lifetime or pixel capacity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Indirect lighting requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;

		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,{Frames,3,FeedbackBytes(MaxPixels,AllowInspection)}))
			return Fail(Error,"Indirect readback allocation failed");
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
	bool Capture(IRDGBuilder& G,FIndirectPending& P)
	{
		auto& F = P.Frame;
		const U32 Pixels = F.Width*F.Height;
		F.ReadbackBytes = FeedbackBytes(Pixels,F.Inspect);
		U64 Offset{};
		if (!Ring.Capture(F.Readback,G,{F.Report},ReportBytes,Offset)) return false;
		if (F.Inspect && (!Ring.Capture(F.Readback,G,{F.Irradiance},PixelBytes(Pixels),P.IrradianceOffset) ||
			!Ring.Capture(F.Readback,G,{F.Pixels},PixelBytes(Pixels),P.PixelOffset))) return false;
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FDirectFrame& Visible,const FSkySource& Sky,bool Inspect,FIndirectFrame& Out,std::string& Error) override
	{
		return RecordWithOcclusion(G,Slot,Camera,Source,Table,Grid,Receiver,Visible,Sky,nullptr,
			Inspect,Out,Error);
	}

	bool RecordWithOcclusion(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FDirectFrame& Visible,const FSkySource& Sky,const FScreenSpaceOcclusionFrame* Occlusion,
		bool Inspect,FIndirectFrame& Out,std::string& Error) override
	{
		return RecordInternal(G,Slot,Camera,Source,Table,Grid,Receiver,Visible,Sky,Occlusion,nullptr,
			Inspect,Out,Error);
	}

	bool RecordWithMaterial(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FDirectFrame& Visible,const FSkySource& Sky,const FScreenSpaceOcclusionFrame* Occlusion,
		const FMaterialGBufferFrame* Material,const FPbrShadingDesc& Shading,
		bool Inspect,FIndirectFrame& Out,std::string& Error) override
	{
		if (!Material || !Shading.Enabled)
			return RecordWithOcclusion(G,Slot,Camera,Source,Table,Grid,Receiver,Visible,Sky,Occlusion,
				Inspect,Out,Error);
		return RecordInternal(G,Slot,Camera,Source,Table,Grid,Receiver,Visible,Sky,Occlusion,Material,
			Inspect,Out,Error);
	}

private:
	bool RecordInternal(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FDirectFrame& Visible,const FSkySource& Sky,const FScreenSpaceOcclusionFrame* Occlusion,
		const FMaterialGBufferFrame* MaterialFrame,bool Inspect,FIndirectFrame& Out,std::string& Error)
	{
		Out = {};
		Error.clear();
		FIndirectPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid indirect lighting device, slot, inspection mode or extent");
		if (!ValidSource(Sky)) return Reject("Invalid sky revision, presence or radiance source");
		if (!Visible.Shadow.IsValid() ||
			!Direct::MatchesDirect(G,Slot,Camera,Source,Table,Grid,Receiver,Visible))
			return Reject("Indirect lighting requires matching surface and shadow publications");
		if (MaterialFrame && (!MaterialFrame->Desc.Enabled ||
			!Detail::Material::MatchesMaterial(G,Slot,Camera,Source,Receiver,*MaterialFrame)))
			return Reject("Indirect lighting requires a matching material GBuffer publication");

		bool UseOcclusion = false;
		if (Occlusion && Occlusion->Desc.AnyEnabled())
		{
			if (!Detail::Occlusion::MatchesOcclusion(G,Slot,Camera,Source,&Table,&Grid,Receiver,*Occlusion) ||
				Occlusion->View!=Visible.View || Occlusion->Width!=Visible.Width ||
				Occlusion->Height!=Visible.Height ||
				Occlusion->SceneSnapshot!=Visible.SceneSnapshot ||
				Occlusion->GeometrySnapshot!=Visible.GeometrySnapshot ||
				Occlusion->TextureSnapshot!=Visible.TextureSnapshot)
				return Reject("Indirect occlusion publication does not match the lighting inputs");
			if (Occlusion->Desc.ContactShadows.Enabled && !Visible.ShadowTerms.IsValid())
				return Reject("Contact shadows require the directional and local shadow terms");
			UseOcclusion = true;
		}

		F.SceneSnapshot = Visible.SceneSnapshot;
		F.GeometrySnapshot = Visible.GeometrySnapshot;
		F.TextureSnapshot = Visible.TextureSnapshot;
		F.Revision = Visible.Revision;
		F.View = Visible.View;
		F.Width = Visible.Width;
		F.Height = Visible.Height;
		F.Sky = Sky;
		F.Inspect = Inspect;
		P.Material = MaterialFrame != nullptr;
		if (!Ring.Open(Slot,F.Readback)) return Reject("Indirect readback ring full");
		if (!(MaterialFrame
			? (UseOcclusion ? Passes.AddWithMaterialOcclusion(G,Receiver,Visible,*Occlusion,*MaterialFrame,F)
				: Passes.AddWithMaterial(G,Receiver,Visible,*MaterialFrame,F))
			: (UseOcclusion ? Passes.AddWithOcclusion(G,Receiver,Visible,*Occlusion,F)
				: Passes.Add(G,Receiver,Visible,F))) || !Capture(G,P))
			return Reject("Indirect graph or readback recording failed");
		F.Recording = std::make_shared<const FIndirectRecording>(FIndirectRecording{Visible.Recording,F});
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

public:
	bool Ready(const FIndirectFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FIndirectFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FIndirectPending& P,FIndirectResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Indirect header readback failed");
		if (!DecodeHeader(F,R,Error,P.Material)) return false;
		if (!F.Inspect) return true;
		const U64 Words = U64(F.Width)*F.Height*KIndirectPixelWords;
		R.Irradiance.resize(Words);
		R.Pixels.resize(Words);
		if (!Read(R.Irradiance,P.IrradianceOffset) || !Read(R.Pixels,P.PixelOffset) || !CheckPixels(R))
			return Fail(Error,"Indirect lighting inspection readback or records invalid");
		return true;
	}

public:
	bool Consume(const FIndirectFrame& F,FIndirectResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Indirect feedback stale or pending");
		FIndirectResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Indirect feedback retirement failed");
		P = {};
		if (!Ok)
		{
			R.Irradiance.clear();
			R.Pixels.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IIndirectLighting> MakeIndirectLighting()
{
	return std::make_unique<FIndirectLighting>();
}
} // namespace Maho::GpuScene
