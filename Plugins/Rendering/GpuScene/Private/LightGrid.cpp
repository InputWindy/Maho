/// Frame-local lists and receiver results. See docs/ue_distill/
/// RenderLightCulling.md and RenderSubmission.md. Single graphics queue.
#include "LightGridPasses.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Lights;
using namespace PageStreaming;

struct FGridPending
{
	FLightGridFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 PixelOffset{}, TableOffset{};
};

bool DecodeHeader(const FLightGridFrame& F,FLightGridResult& R,std::string& Error)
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
	R.HighWater = H[12];
	R.Live = H[13];
	R.TileCapacity = H[14];
	R.Fault = H[15];
	R.Directional = H[16];
	R.Sky = H[17];
	R.Local = H[18];
	R.Rejected = H[19];
	R.ActiveTiles = H[20];
	R.OverflowTiles = H[21];
	R.Covered = H[22];
	R.OverflowPixels = H[23];
	R.TileCandidates = Pair(H[24],H[25]);
	R.LocalTests = Pair(H[26],H[27]);
	R.Hits = Pair(H[28],H[29]);
	R.ShadowHits = Pair(H[30],H[31]);

	if (R.Fault) return Fail(Error,std::format("Light grid fault {} in view {}",R.Fault,F.View));
	if (R.Version!=KLightGridVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
		R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
		R.TextureSnapshot!=F.TextureSnapshot || R.Revision!=F.Revision ||
		R.HighWater!=F.HighWater || R.Live!=F.Live || R.TileCapacity!=F.TileCapacity ||
		U64(R.Directional)+R.Sky+R.Local+R.Rejected!=R.Live)
		return Fail(Error,"Light grid frame or view list mismatch");
	const U64 Direct = U64(R.Covered)*R.Directional;
	const U64 TileArea = KLightTileSize*KLightTileSize;
	if (R.ActiveTiles>Tiles(R.Width)*Tiles(R.Height) || R.OverflowTiles>R.ActiveTiles ||
		R.Covered<R.ActiveTiles || R.Covered>TileArea*R.ActiveTiles || R.Covered>U64(R.Width)*R.Height ||
		R.OverflowPixels<R.OverflowTiles || R.OverflowPixels>TileArea*R.OverflowTiles ||
		R.OverflowPixels>R.Covered || R.TileCandidates>U64(R.ActiveTiles)*R.Local ||
		R.TileCandidates<U64(R.OverflowTiles)*(1ull+R.TileCapacity) ||
		R.LocalTests<U64(R.OverflowPixels)*R.Local || R.LocalTests>U64(R.Covered)*R.Local ||
		R.Hits<Direct || R.Hits>Direct+R.LocalTests || R.ShadowHits>R.Hits)
		return Fail(Error,"Light grid coverage or receiver totals invalid");
	return true;
}

class FLightGrid final : public ILightGrid
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{}, Capacity{}, TileLimit{};
	bool Inspection{}, Recording{};
	FGridPasses Passes;
	FPageTransferRing Ring;
	std::vector<FGridPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,U32 LightCapacity,U32 TileCapacity,bool AllowInspection,std::string& Error) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KLightPixelWords ||
			!LightCapacity || LightCapacity>KMaxWords/KLightWords ||
			GridWords(1,LightCapacity,TileCapacity)>KMaxWords)
			return Fail(Error,"Invalid light grid lifetime or capacity");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		Device = Rhi && Rhi->IsInitialized()?Rhi->GetDeviceGeneration():0;
		if (!Device || !Rhi->GetFramesInFlight() || Rhi->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Light grid requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;
		const U32 Frames = Lo(Rhi->GetFramesInFlight());
		Pending.resize(Frames);
		// The single-axis shape bounds ceil(w/16)*ceil(h/16) at a given
		// area. Each actual SSBO is checked separately at Record. A lane
		// never needs room for an SSBO larger than the supported range.
		U64 Words = KLightGridHeaderWords;
		if (AllowInspection)
			Words = U64(LightCapacity)*KLightWords +
				(std::min<U64>)(KMaxWords,GridWords(Tiles(MaxPixels),LightCapacity,TileCapacity)) +
				(std::min<U64>)(KMaxWords,PixelWords(MaxPixels,LightCapacity,true));
		if (!Ring.Initialize(*Rhi,ETransfer::Readback,{Frames,3,4*Words}))
			return Fail(Error,"Light grid readback allocation failed");
		Limit = MaxPixels;
		Capacity = LightCapacity;
		TileLimit = TileCapacity;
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
	bool Capture(IRDGBuilder& G,const FGridSize& N,FGridPending& P)
	{
		auto& F = P.Frame;
		U64 Offset{};
		F.ReadbackBytes = 4*(F.Inspect?N.Grid:KLightGridHeaderWords);
		if (!Ring.Capture(F.Readback,G,{F.Grid},F.ReadbackBytes,Offset)) return false;
		if (F.Inspect)
		{
			const U64 TableBytes = 4ull*F.HighWater*KLightWords;
			if (!Ring.Capture(F.Readback,G,{F.Pixels},4*N.Pixels,P.PixelOffset) ||
				(TableBytes && !Ring.Capture(F.Readback,G,{F.Table},TableBytes,P.TableOffset))) return false;
			F.ReadbackBytes += 4*N.Pixels+TableBytes;
		}
		if (!Ring.Record(F.Readback,G)) return false;
		// A persistent publication outlives both this lane and this graph.
		// Leave it in the state expected by its owner on the next import.
		return !F.Inspect || !F.HighWater ||
			G.AddPass("Light.RestoreRead",[Table=F.Table](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.ReadBuffer(Table);
				return [](const FRDGPassContext&){};
			}).IsValid();
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FLightFrame& Lights,const FView& Camera,
		const FDepthFrame& Depth,bool Inspect,FLightGridFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FGridPending P;
		auto& F = P.Frame;
		const auto Reject = [&](std::string Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,std::move(Reason));
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			U64(Camera.Width)*Camera.Height>Limit || Lights.Capacity!=Capacity || Lights.HighWater>Capacity ||
			Lights.Live>Lights.HighWater || !Lights.Revision)
			return Reject("Invalid light grid device, lane, extent or light count");
		if (!Detail::Depth::MatchesDepth(G,Slot,Camera,Depth) ||
			!MatchesLights(G,Slot,Depth.Recording->Inputs->Scene,Lights) ||
			G.GetBufferSize(Lights.Table)!=4ull*Capacity*KLightWords)
			return Reject("Light grid requires this graph's light scene and the original depth view");

		F.SceneSnapshot = Depth.SceneSnapshot;
		F.GeometrySnapshot = Depth.GeometrySnapshot;
		F.TextureSnapshot = Depth.TextureSnapshot;
		F.Revision = Lights.Revision;
		F.View = Depth.View;
		F.Width = Depth.Width;
		F.Height = Depth.Height;
		F.HighWater = Lights.HighWater;
		F.Live = Lights.Live;
		F.TileCapacity = TileLimit;
		F.Inspect = Inspect;
		F.Table = Lights.Table;
		const FGridSize N(F);
		if (N.Grid>KMaxWords || N.Pixels>KMaxWords)
			return Reject(std::format("Light grid needs {} grid and {} pixel words, limit {} per buffer",
				N.Grid,N.Pixels,KMaxWords));
		if (!Ring.Open(Slot,F.Readback)) return Reject("Light grid feedback ring full");
		FGridWork Work;
		if (!Passes.Add(G,Camera,Depth,N,F,Work) || !Capture(G,N,P))
			return Reject("Light grid passes or readback recording failed");
		F.Recording = std::make_shared<const FGridRecording>(FGridRecording{
			Depth.Recording,Lights.Recording,F,Work});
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

	bool Ready(const FLightGridFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FLightGridFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FGridPending& P,FLightGridResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Light grid header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		if (!F.Inspect) return true;
		const FGridSize N(F);
		R.Grid.resize(N.Grid);
		R.Pixels.resize(N.Pixels);
		R.Table.resize(U64(F.HighWater)*KLightWords);
		if (!Read(R.Grid,0) || !Read(R.Pixels,P.PixelOffset) ||
			(!R.Table.empty() && !Read(R.Table,P.TableOffset)))
			return Fail(Error,"Light grid inspection readback failed");
		return true;
	}

public:
	bool Consume(const FLightGridFrame& F,FLightGridResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Light grid feedback stale or pending");
		FLightGridResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Light grid feedback retirement failed");
		P = {};
		if (!Ok)
		{
			R.Grid.clear();
			R.Pixels.clear();
			R.Table.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<ILightGrid> MakeLightGrid()
{
	return std::make_unique<FLightGrid>();
}
} // namespace Maho::GpuScene
