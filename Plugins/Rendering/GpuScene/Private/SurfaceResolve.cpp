/// Final visibility to per-pixel surface inputs and texture feedback.
/// See docs/ue_distill/{RenderWinnerSurface,RenderSubmission}.md.
#include "SurfacePasses.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Surface;
using namespace PageStreaming;

struct FSurfacePending
{
	FSurfaceFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 PixelOffset{};
	U64 DifferentialOffset{};
};

bool DecodeHeader(const FSurfaceFrame& F,FSurfaceResult& R,std::string& Error)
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
	R.FirstPixel = H[11];
	R.SampleCount = H[12];
	R.Covered = H[13];
	R.Background = H[14];
	R.Masked = H[15];
	R.BackFacing = H[16];
	R.Mirrored = H[17];
	R.WithUv = H[18];
	R.WithNormal = H[19];
	R.WithTangent = H[20];
	R.TextureSamples = H[21];
	R.TextureRequests = H[22];
	R.TextureMisses = H[23];
	std::copy_n(H.begin()+24,KTextureRoles,R.RoleSamples.begin());

	if (R.Fault) return Fail(Error,std::format("Surface fault {} in view {}",R.Fault,F.View));
	if (R.Version!=KSurfaceVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
		R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
		R.TextureSnapshot!=F.TextureSnapshot || R.FirstPixel!=F.FirstPixel || R.SampleCount!=F.SampleCount)
		return Fail(Error,"Surface publication mismatch");
	if (U64(R.Covered)+R.Background!=U64(F.Width)*F.Height || R.Masked>R.Covered ||
		R.BackFacing>R.Covered || R.Mirrored>R.Covered || R.WithUv>R.Covered ||
		R.WithNormal>R.Covered || R.WithTangent>R.WithNormal)
		return Fail(Error,"Surface coverage or attribute counts invalid");
	U64 Samples{};
	for (const U32 Count : R.RoleSamples)
	{
		if (Count>R.WithUv) return Fail(Error,"Surface role count exceeds valid texture coordinates");
		Samples += Count;
	}
	if ((!F.TextureSnapshot && Samples) || Samples!=R.TextureSamples || R.TextureRequests<Samples ||
		R.TextureRequests>2*Samples || R.TextureMisses>R.TextureRequests)
		return Fail(Error,"Surface texture feedback counts invalid");
	return true;
}

class FSurfaceResolve final : public ISurfaceResolve
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{}, SampleLimit{};
	bool Inspection{}, CaptureOutput{}, Recording{};
	FSurfacePasses Passes;
	FPageTransferRing Ring;
	std::vector<FSurfacePending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,U32 MaxSamples,std::string& Error,
		bool AllowOutputCapture) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KSurfacePixelWords ||
			(!AllowInspection && MaxSamples) || MaxSamples>KSurfaceMaxSamples)
			return Fail(Error,"Invalid surface lifetime, pixel capacity or sample budget");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Surface resolve requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;

		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		// Even an inspection-enabled resolver only copies the header on
		// ordinary frames. The ring must fit the largest allowed inspection
		// or diagnostic output capture.
		const U32 Samples = (std::min)(MaxSamples,MaxPixels);
		U64 Bytes = ReportBytes(Samples);
		if (AllowInspection || AllowOutputCapture) Bytes += PixelBytes(MaxPixels);
		if (AllowOutputCapture) Bytes += PixelBytes(MaxPixels);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,
			{Frames,AllowOutputCapture?3u:2u,Bytes}))
			return Fail(Error,"Surface readback allocation failed");
		Rhi = Hardware;
		Device = Generation;
		Limit = MaxPixels;
		SampleLimit = Samples;
		Inspection = AllowInspection;
		CaptureOutput = AllowOutputCapture;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		Pending.clear();
		Passes = {};
		Limit = 0;
		Rhi = nullptr;
		CaptureOutput = false;
		return true;
	}

private:
	bool Capture(IRDGBuilder& G,FSurfacePending& P)
	{
		auto& F = P.Frame;
		U64 Offset{};
		F.ReadbackBytes = ReportBytes(F.SampleCount);
		if (!Ring.Capture(F.Readback,G,{F.Report},F.ReadbackBytes,Offset)) return false;
		if (F.Inspect || F.CaptureOutputs)
		{
			const U64 Bytes = PixelBytes(F.Width*F.Height);
			if (!Ring.Capture(F.Readback,G,{F.Pixels},Bytes,P.PixelOffset)) return false;
			F.ReadbackBytes += Bytes;
		}
		if (F.CaptureOutputs && F.Differentials.IsValid())
		{
			const U64 Bytes = PixelBytes(F.Width*F.Height);
			if (!Ring.Capture(F.Readback,G,{F.Differentials},Bytes,P.DifferentialOffset)) return false;
			F.ReadbackBytes += Bytes;
		}
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		bool Inspect,FSurfaceFrame& Out,std::string& Error,U32 FirstPixel,bool CaptureOutputs) override
	{
		Out = {};
		Error.clear();
		FSurfacePending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			(CaptureOutputs && !CaptureOutput) ||
			!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid surface device, slot, inspection mode or extent");
		if (!Depth::MatchesDepth(G,Slot,Camera,Source))
			return Reject("Surface resolve requires the original depth publication and camera");
		F.SceneSnapshot = Source.SceneSnapshot;
		F.GeometrySnapshot = Source.GeometrySnapshot;
		F.TextureSnapshot = Source.TextureSnapshot;
		F.View = Source.View;
		F.Width = Source.Width;
		F.Height = Source.Height;
		F.Inspect = Inspect;
		F.CaptureOutputs = CaptureOutputs;
		F.FirstPixel = Inspect?FirstPixel:0;
		const U32 Pixels = F.Width*F.Height;
		if (Inspect && FirstPixel<Pixels) F.SampleCount = (std::min)(Pixels-FirstPixel,SampleLimit);
		if (!Ring.Open(Slot,F.Readback)) return Reject("Surface readback ring full");
		if (!Passes.Add(G,Source,F))
			return Reject("Surface graph recording failed");
		if (!Capture(G,P))
			return Reject("Surface readback recording failed");
		F.Recording = std::make_shared<const FSurfaceRecording>(FSurfaceRecording{Source.Recording,F});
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

	bool Ready(const FSurfaceFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FSurfaceFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FSurfacePending& P,FSurfaceResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Surface header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		if (F.Inspect || F.CaptureOutputs)
		{
			R.Pixels.resize(U64(F.Width)*F.Height*KSurfacePixelWords);
			if (!Read(R.Pixels,P.PixelOffset)) return Fail(Error,"Surface pixel readback failed");
		}
		if (F.CaptureOutputs && F.Differentials.IsValid())
		{
			R.Differentials.resize(U64(F.Width)*F.Height*KSurfaceDifferentialWords);
			if (!Read(R.Differentials,P.DifferentialOffset)) return Fail(Error,"Surface differential readback failed");
		}
		if (!F.Inspect) return true;
		R.Samples.resize(U64(F.SampleCount)*KSurfaceSampleWords);
		if (!R.Samples.empty() && !Read(R.Samples,ReportBytes(0)))
			return Fail(Error,"Surface inspection readback failed");
		return true;
	}

public:
	bool Consume(const FSurfaceFrame& F,FSurfaceResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Surface feedback stale or pending");
		FSurfaceResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Surface feedback retirement failed");
		P = {};
		if (!Ok)
		{
			R.Pixels.clear();
			R.Samples.clear();
			R.Differentials.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<ISurfaceResolve> MakeSurfaceResolve()
{
	return std::make_unique<FSurfaceResolve>();
}
} // namespace Maho::GpuScene
