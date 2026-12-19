/// Compact PBR material GBuffer publication.
/// See docs/ue_distill/RenderGpuScenePbrMaterial_UE56_DISTILL.md and
/// GpuScene/ISurfaceMaterial.h.
#include "SurfaceMaterialPasses.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <span>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Material;
using namespace PageStreaming;

struct FMaterialPending
{
	FMaterialGBufferFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 PixelOffset{};
};

bool DecodeHeader(const FMaterialGBufferFrame& F,FMaterialGBufferResult& R,std::string& Error)
{
	const auto& H = R.Header;
	R.Version = H[0];
	R.View = H[1];
	R.Width = H[2];
	R.Height = H[3];
	R.SceneSnapshot = Pair(H[4],H[5]);
	R.GeometrySnapshot = Pair(H[6],H[7]);
	R.TextureSnapshot = Pair(H[8],H[9]);
	R.Fault = H[10];
	R.Covered = H[12];
	R.Background = H[13];
	R.NormalMapped = H[14];
	R.OrmSampled = H[15];
	R.EmissiveLit = H[16];
	R.FoliagePixels = H[17];
	R.ClearCoatPixels = H[18];
	R.TextureSamples = H[19];
	R.TextureRequests = H[20];
	R.TextureMisses = H[21];
	std::copy_n(H.begin()+24,KTextureRoles,R.RoleSamples.begin());

	if (R.Fault) return Fail(Error,std::format("Material fault {} in view {}",R.Fault,R.View));
	if (R.Version!=KMaterialGBufferVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
		R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
		R.TextureSnapshot!=F.TextureSnapshot)
		return Fail(Error,"Material publication mismatch");
	if (H[11] || H[22] || H[23]) return Fail(Error,"Material reserved header words are not zero");
	const U64 Pixels = U64(F.Width)*F.Height;
	if (U64(R.Covered)+R.Background!=Pixels || R.NormalMapped>R.Covered || R.OrmSampled>R.Covered ||
		R.EmissiveLit>R.Covered || R.FoliagePixels>R.Covered || R.ClearCoatPixels>R.Covered)
		return Fail(Error,"Material coverage or feature counts invalid");
	U64 Samples{};
	for (const U32 Count : R.RoleSamples)
	{
		if (Count>R.Covered) return Fail(Error,"Material role count exceeds covered pixels");
		Samples += Count;
	}
	if ((!F.TextureSnapshot && (Samples || R.TextureSamples)) ||
		Samples!=R.TextureSamples || R.TextureRequests<R.TextureSamples ||
		R.TextureRequests>2*R.TextureSamples || R.TextureMisses>R.TextureRequests)
		return Fail(Error,"Material texture feedback counts invalid");
	return true;
}

class FSurfaceMaterial final : public ISurfaceMaterial
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{};
	bool Inspection{}, Recording{};
	FMaterialPasses Passes;
	FPageTransferRing Ring;
	std::vector<FMaterialPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KMaterialTempWords ||
			MaxPixels>KMaxWords/KMaterialGBufferWords)
			return Fail(Error,"Invalid material lifetime or pixel capacity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Surface material requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;

		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		const U64 Bytes = MaterialReportBytes() +
			(AllowInspection?MaterialGBufferBytes(MaxPixels):0);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,{Frames,AllowInspection?2u:1u,Bytes}))
			return Fail(Error,"Material readback allocation failed");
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
		Inspection = false;
		Rhi = nullptr;
		return true;
	}

private:
	bool Capture(IRDGBuilder& G,FMaterialPending& P)
	{
		auto& F = P.Frame;
		U64 Offset{};
		F.ReadbackBytes = MaterialReportBytes();
		if (!Ring.Capture(F.Readback,G,{F.Report},F.ReadbackBytes,Offset)) return false;
		if (F.Inspect)
		{
			const U64 Bytes = MaterialGBufferBytes(F.Width*F.Height);
			if (!Ring.Capture(F.Readback,G,{F.GBuffer},Bytes,P.PixelOffset)) return false;
			F.ReadbackBytes += Bytes;
		}
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Depth,
		const FSurfaceFrame& Surface,const FPbrShadingDesc& Desc,bool Inspect,
		FMaterialGBufferFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FMaterialPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection))
			return Reject("Invalid material device, slot or inspection mode");
		if (!Desc.Enabled) return Reject("Surface material is disabled");
		if (!std::isfinite(Desc.NormalMapStrength) || Desc.NormalMapStrength<0.0f ||
			!std::isfinite(Desc.MaxEmissiveValue) || Desc.MaxEmissiveValue<0.0f)
			return Reject("Invalid surface material shading descriptors");
		if (!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid surface material extent");
		if (!Depth::MatchesDepth(G,Slot,Camera,Depth) ||
			!Surface::MatchesSurface(G,Slot,Camera,Depth,Surface) ||
			!Depth.Recording || !Depth.Recording->Inputs || !Depth.Recording->Inputs->Scene ||
			!Surface.Recording || Surface.Recording->Source!=Depth.Recording)
			return Reject("Surface material requires the original depth and surface publications");
		const auto& Inputs = *Depth.Recording->Inputs;
		if (Depth.Width!=Camera.Width || Depth.Height!=Camera.Height ||
			Surface.Width!=Camera.Width || Surface.Height!=Camera.Height)
			return Reject("Surface material frame extent mismatch");
		if (Depth.TextureSnapshot &&
			(!Inputs.TextureTable.IsValid() || !Inputs.Feedback.IsValid() || !Inputs.Atlas.IsValid()))
			return Reject("Surface material requires a complete texture publication");

		F.SceneSnapshot = Depth.SceneSnapshot;
		F.GeometrySnapshot = Depth.GeometrySnapshot;
		F.TextureSnapshot = Depth.TextureSnapshot;
		F.View = Depth.View;
		F.Width = Depth.Width;
		F.Height = Depth.Height;
		F.Inspect = Inspect;
		F.Desc = Desc;
		if (!Ring.Open(Slot,F.Readback)) return Reject("Material readback ring full");
		if (!Passes.Add(G,Depth,Surface,F)) return Reject("Material graph recording failed");
		if (!Capture(G,P)) return Reject("Material readback recording failed");
		F.Recording = std::make_shared<const FMaterialRecording>(FMaterialRecording{Depth.Recording,Surface.Recording,F});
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

	bool Ready(const FMaterialGBufferFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FMaterialGBufferFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FMaterialPending& P,FMaterialGBufferResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Material header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		if (!F.Inspect) return true;
		R.GBuffer.resize(U64(F.Width)*F.Height*KMaterialGBufferWords);
		if (!R.GBuffer.empty() && !Read(R.GBuffer,P.PixelOffset))
			return Fail(Error,"Material GBuffer readback failed");
		const U64 Pixels = U64(F.Width)*F.Height;
		U32 Valid{};
		for (U64 Pixel=0; Pixel<Pixels; ++Pixel)
		{
			const U32* G = R.GBuffer.data()+Pixel*KMaterialGBufferWords;
			if ((G[7]&1u)!=0u)
			{
				++Valid;
				continue;
			}
			for (U32 W=0; W<KMaterialGBufferWords; ++W)
				if (G[W]!=0u) return Fail(Error,"Material background pixel is not zero");
		}
		if (Valid!=R.Covered) return Fail(Error,"Material covered count mismatch");
		return true;
	}

public:
	bool Consume(const FMaterialGBufferFrame& F,FMaterialGBufferResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Material GBuffer stale or pending");
		FMaterialGBufferResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Material readback retirement failed");
		P = {};
		if (!Ok) R.GBuffer.clear();
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<ISurfaceMaterial> MakeSurfaceMaterial()
{
	return std::make_unique<FSurfaceMaterial>();
}
} // namespace Maho::GpuScene
