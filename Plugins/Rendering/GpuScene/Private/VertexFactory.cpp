/// GPAG task source and indirect consumers on one ordered graphics graph.
/// UE NaniteStreamOut.usf:60-151,271-312 and NaniteCullRaster.cpp:4429-4518.
#include "ViewCulling.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Vertex;
using namespace PageStreaming;

struct FPending
{
	FVertexFrame Frame;
	FViewCapture Culling;
	U32 Visible{}, HighWater{};
	U64 ProductOffset{}, ArgsOffset{};
};

class FVirtualGeometryFactory final : public IVertexFactory
{
	U32 Limit{};
	bool Inspection{}, Recording{};
	IRHI* Rhi{};
	U64 Device{};
	FRHIComputePipelineHandle Select, Build, Position, Full, Textured, Count;
	FViewCulling Culling;
	FPageTransferRing Ring;
	std::vector<FPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 Capacity,bool EnableInspection,std::string& Error) override
	{
		return Open(Capacity,EnableInspection,nullptr,Error);
	}

	bool InitializeView(U32 Capacity,bool EnableInspection,FViewBudget Budget,std::string& Error) override
	{
		if ((Budget.VirtualShadowMap && !Budget.ShadowCasters) || !Budget.Instances ||
			!Budget.Parts || !Budget.ScratchWords || Budget.Words()>KMaxWords)
			return Fail(Error,"Invalid view traversal capacity");
		return Open(Capacity,EnableInspection,&Budget,Error);
	}

private:
	bool Open(U32 Capacity,bool EnableInspection,const FViewBudget* Limits,std::string& Error)
	{
		Error.clear();
		if (Rhi || !Capacity || Capacity>(EnableInspection && !Limits?KVertexInspectionCapacity:KVertexCapacity))
			return Fail(Error,"Invalid vertex factory lifetime or capacity");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		Device = Rhi && Rhi->IsInitialized()?Rhi->GetDeviceGeneration():0;
		if (!Device || !Rhi->GetFramesInFlight() || Rhi->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Vertex factory requires device, renderer and shader library");

		const FComputePrograms Pipeline{*Render,*Library,KVertexWorkBlockBytes,Error};
		if (Limits)
		{
			if (!Culling.Initialize({*Render,*Library,KViewWorkBlockBytes,Error},*Limits)) return false;
		}
		else if (!Pipeline("GpuScene.VertexScan",7,false,Select)) return false;
		if (!Pipeline("GpuScene.VertexArgs",2,false,Build) ||
			!Pipeline("GpuScene.VertexPosition",6,false,Position) ||
			!Pipeline("GpuScene.VertexFull",6,false,Full) ||
			!Pipeline("GpuScene.VertexFullTextures",8,true,Textured) ||
			!Pipeline("GpuScene.VertexCount",2,false,Count)) return false;

		const U32 Frames = static_cast<U32>(Rhi->GetFramesInFlight());
		const U32 Rows = EnableInspection?Capacity:0;
		Pending.resize(Frames);
		const U64 Bytes = QueueBytes(Rows)+ProductBytes(Rows,!Limits)+KArgsBytes +
			(Limits?Culling.FeedbackBytes()+2*KArgsBytes:0);
		if (!Ring.Initialize(*Rhi,ETransfer::Readback,{Frames,Limits?6u:3u,Bytes}))
			return Fail(Error,"Vertex feedback allocation failed");
		Limit = Capacity;
		Inspection = EnableInspection;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		Pending.clear();
		Culling = {};
		Limit = 0;
		Rhi = nullptr;
		return true;
	}

private:
	bool Dispatch(IRDGBuilder& G,const FSceneFrame& S,const GeometryGpu::FGeometryFrame& Geo,
		const TextureGpu::FTextureFrame& Tex,const FView* Camera,FVertexFrame& F) const
	{
		const auto Usage = EUsage::Storage|EUsage::TransferSrc|EUsage::TransferDst;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const bool Witness = F.Inspect && !Camera;
		const U64 Bytes = ProductBytes(Limit,Witness);
		F.Tasks = G.CreateTransientBuffer({QueueBytes(Limit),Usage,Memory,"Vertex.Tasks"});
		F.Products = G.CreateTransientBuffer({Bytes,Usage,Memory,"Vertex.Products"});
		F.Arguments = G.CreateTransientBuffer({KArgsBytes,Usage|EUsage::Indirect,Memory,"Vertex.Args"});
		if (!F.Tasks.IsValid() || !F.Products.IsValid() || !F.Arguments.IsValid()) return false;

		// Only the counters need zeroing on normal frames. Clear all exposed
		// diagnostic slots so short clusters never emit stale corner fields.
		const auto Tasks = F.Tasks, Products = F.Products;
		const U64 Clear = Witness?Bytes:KHeaderBytes;
		if (!G.AddPass("Vertex.Reset",[=](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.WriteBuffer(Tasks,EState::TransferDst);
				P.WriteBuffer(Products,EState::TransferDst);
				return [=](const FRDGPassContext& C)
				{
					auto& L = C.CommandList;
					L.FillBuffer(C.GetRHIBuffer(Tasks),0,KHeaderBytes,0);
					L.FillBuffer(C.GetRHIBuffer(Products),0,Clear,0);
				};
			}).IsValid()) return false;

		// Bit 0 covers the no-camera A12 witness. Bit 1 marks a main-view
		// inspection frame: its read-only vertex sampling must not inject
		// level-zero VT requests into the production feedback stream.
		const U32 Inspect = Witness?1u:(Camera&&F.Inspect?2u:0u);
		const FWork Work{Lo(S.Snapshot),Hi(S.Snapshot),Lo(Geo.Snapshot),Hi(Geo.Snapshot),
			Lo(Tex.Snapshot),Hi(Tex.Snapshot),S.HighWater,Limit,F.View,Inspect};
		if (Camera)
		{
			if (!Culling.Dispatch(G,S,Geo,Work,*Camera,F)) return false;
		}
		else
		{
			const FKernel Scan{Select,{S.Table,Geo.Directory,Geo.Table,Geo.Pool,Geo.Links,Geo.State,Tasks},
				7,1u<<6,{},{},(std::max)(S.HighWater,1u)};
			if (!Scan.Add(G,"Vertex.Scan",Work)) return false;
		}
		const FKernel Args{Build,{Tasks,F.Arguments},2,3};
		if (!Args.Add(G,"Vertex.Args",Work)) return false;
		if (Camera && !F.Inspect)
		{
			// UE 5.6 NaniteCullRaster.cpp:6407-6519. The main-view
			// production path consumes the sealed task counts directly.
			// No vertex is decoded, no bounds are expanded and no vertex
			// driven texture prefetch is issued; real pixel consumers own
			// all texture demand.
			const FKernel Counting{Count,{Tasks,Products},2,1u<<1,{},{},(Limit+63)/64};
			return Counting.Add(G,"Vertex.Count",Work);
		}
		// Rebind the same task buffer at 16 after selection. Links and
		// installation state have already been checked by the producer.
		FKernel Fetch{Position,{S.Table,Geo.Directory,Geo.Table,Geo.Pool,Tasks,Products},
			6,1u<<5,F.Arguments};
		if (!Fetch.Add(G,"Vertex.Position",Work)) return false;
		Fetch.Pipeline = Full;
		if (Tex.Snapshot)
		{
			Fetch.Pipeline = Textured;
			Fetch.Buffers[6] = Tex.Table;
			Fetch.Buffers[7] = Tex.Feedback;
			Fetch.Count = 8;
			Fetch.Writes |= 1u<<7;
			Fetch.Atlas = Tex.Pool;
		}
		return Fetch.Add(G,"Vertex.Full",Work);
	}

	bool Capture(IRDGBuilder& G,FPending& P)
	{
		auto& F = P.Frame;
		const U32 Rows = F.Inspect?Limit:0;
		U64 Offset{};
		if (!Ring.Capture(F.Readback,G,{F.Tasks},QueueBytes(Rows),Offset) ||
			!Ring.Capture(F.Readback,G,{F.Products},ProductBytes(Rows,!Culling.Active()),P.ProductOffset) ||
			(Culling.Active() && !Culling.Capture(Ring,G,F,P.Culling)) ||
			!Ring.Capture(F.Readback,G,{F.Arguments},KArgsBytes,P.ArgsOffset) ||
			!Ring.Record(F.Readback,G)) return false;
		F.ReadbackBytes = P.ArgsOffset+KArgsBytes;
		return true;
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		U32 View,bool Inspect,FVertexFrame& Out,std::string& Error) override
	{
		return RecordWork(G,Slot,Scene,Geometry,Texture,View,nullptr,Inspect,Out,Error);
	}

	bool RecordView(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		const FView& Camera,bool Inspect,FVertexFrame& Out,std::string& Error) override
	{
		return RecordWork(G,Slot,Scene,Geometry,Texture,Camera.View,&Camera,Inspect,Out,Error);
	}

private:
	bool RecordWork(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		U32 View,const FView* Camera,bool Inspect,FVertexFrame& Out,std::string& Error)
	{
		Out = {};
		Error.clear();
		FPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		const auto& R = Scene.Recording;
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			(Culling.Active()!=(Camera!=nullptr)) ||
			!R || R->Graph!=&G || R->FrameSlot!=Slot || R->Session!=Scene.Session ||
			R->Snapshot!=Scene.Snapshot || R->Table!=Scene.Table ||
			R->HighWater!=Scene.HighWater || R->Visible!=Scene.Visible)
			return Reject("Vertex factory requires the active scene publication and a free frame");
		// Producer-verified GPAG/TEX8 indices are immutable. Check the graph
		// handles before binding their fixed headers, including the feedback
		// UAV which must never alias a read-only publication.
		const U64 PoolBytes = G.GetBufferSize(Geometry.Pool);
		if (!Geometry.Snapshot || G.GetBufferSize(Geometry.Directory)<28*4 ||
			G.GetBufferSize(Geometry.Table)<sizeof(GeometryGpu::FTableHeader) ||
			!PoolBytes || PoolBytes%GeometryGpu::KPageBytes || G.GetBufferSize(Geometry.Links)<8*4 ||
			G.GetBufferSize(Geometry.State)<4*4 || (R->Textured && !Texture.Snapshot) ||
			(Texture.Snapshot && (Texture.View!=(Camera?Camera->TextureView:View) || G.GetBufferSize(Texture.Table)<16*4 ||
				G.GetBufferSize(Texture.Feedback)<16*4 || !G.GetTextureExtent(Texture.Pool).Width)))
			return Reject("Vertex factory requires current geometry and texture snapshots");
		const std::array Handles{Scene.Table,Geometry.Directory,Geometry.Table,Geometry.Pool,
			Geometry.Links,Geometry.State,Texture.Table,Texture.Feedback};
		for (U32 I=1; I<(Texture.Snapshot?8u:6u); ++I)
			for (U32 J=0; J<I; ++J)
				if (Handles[I]==Handles[J]) return Reject("Aliased vertex input buffers");
		if (!Ring.Open(Slot,F.Readback)) return Reject("Vertex feedback ring full");
		F.SceneSnapshot = Scene.Snapshot;
		F.GeometrySnapshot = Geometry.Snapshot;
		F.TextureSnapshot = Texture.Snapshot;
		F.View = View;
		F.Capacity = Limit;
		F.Inspect = Inspect;
		P.Visible = Scene.Visible;
		P.HighWater = Scene.HighWater;
		if (!Dispatch(G,Scene,Geometry,Texture,Camera,F) || !Capture(G,P))
			return Reject("Vertex graph or status transfer failed");
		if (Camera)
			F.Recording = std::make_shared<const FViewRecording>(FViewRecording{Scene.Recording,*Camera,
				Geometry.Directory,Geometry.Table,Geometry.Pool,Texture.Table,Texture.Feedback,Texture.Pool,
				F.Tasks,F.Products,F.Arguments,Geometry.Snapshot,Texture.Snapshot,F.Capacity,F.Culling,Culling.Budget});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		G.OnFrameSubmitted([this](const FRHIFrameReceipt&){ Recording = false; });
		return true;
	}

	bool Ready(const FVertexFrame& F) const override
	{
		if (!Current() || F.Readback.Index>=Pending.size() || !Ring.Ready(F.Readback)) return false;
		const auto& Saved = Pending[F.Readback.Index].Frame;
		return F.Readback==Saved.Readback && F.SceneSnapshot==Saved.SceneSnapshot &&
			F.GeometrySnapshot==Saved.GeometrySnapshot && F.TextureSnapshot==Saved.TextureSnapshot &&
			F.View==Saved.View && F.Capacity==Saved.Capacity && F.Inspect==Saved.Inspect;
	}

private:
	template<class T>
	bool Read(const FVertexFrame& F,T& Words,U64 Offset) const
	{
		return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Words)),Offset);
	}

	bool Decode(const FPending& P,FVertexResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		auto& Q = R.QueueHeader;
		auto& H = R.OutputHeader;
		if (!Read(F,Q,0) || !Read(F,H,P.ProductOffset) || !Read(F,R.Arguments,P.ArgsOffset))
			return Fail(Error,"Vertex status readback failed");
		R.Attempted = Q[0];
		R.Valid = Q[1];
		R.Overflow = Q[2];
		R.Fault = Q[3]?Q[3]:H[0];
		R.Visible = Q[4];
		R.Version = Q[5];
		R.View = Q[6];
		R.Capacity = Q[7];
		R.SceneSnapshot = Pair(Q[8],Q[9]);
		R.GeometrySnapshot = Pair(Q[10],Q[11]);
		R.TextureSnapshot = Pair(Q[12],Q[13]);
		R.PositionClusters = H[1];
		R.PositionFaces = H[2];
		R.FullClusters = H[3];
		R.FullFaces = H[4];
		R.TextureSamples = H[5];
		R.MaskedCorners = H[6];
		R.RejectedCorners = H[7];
		if (Culling.Active() && !Culling.Decode(Ring,F,P.Culling,P.HighWater,R,Error)) return false;
		const U32 Overflow = R.Attempted-(std::min)(R.Attempted,Limit);
		if (R.Version!=KVertexVersion || R.View!=F.View || R.Capacity!=Limit ||
			R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
			R.TextureSnapshot!=F.TextureSnapshot || R.Overflow!=Overflow ||
			R.Valid!=((Overflow || Q[3])?0:R.Attempted) || DispatchSize(R.Valid)!=R.Arguments)
			return Fail(Error,"Vertex snapshot or indirect arguments mismatch");
		if (Q[3]>=30 && Q[3]<=33)
			return Fail(Error,std::format("View queue overflow {}: {} requested, capacity {}",Q[3],Q[14],Q[15]));
		if (Q[3]) return Fail(Error,std::format("Vertex selection fault {} at workgroup {}, detail {}",Q[3],Q[14],Q[15]));
		if (H[0]) return Fail(Error,std::format("Vertex fetch fault {} at task {}, face {}, corner {}",
			H[0],H[8],H[9],H[10]));
		if (R.Visible!=P.Visible || R.PositionClusters!=R.Valid || R.FullClusters!=R.Valid ||
			R.PositionFaces!=R.FullFaces || R.PositionFaces<R.Valid || R.PositionFaces>R.Valid*128 ||
			R.TextureSamples>R.FullFaces*3*KTextureRoles || R.MaskedCorners>R.FullFaces*3 ||
			R.RejectedCorners>R.MaskedCorners || (!F.TextureSnapshot && R.TextureSamples))
			return Fail(Error,"Vertex consumer totals mismatch");
		if (Overflow)
			return Fail(Error,std::format("Vertex task overflow: {} requested, capacity {}",R.Attempted,Limit));
		const U32 Emitting = Culling.Active()?R.Culling.Header[20]:R.Visible;
		if (Emitting>R.Valid || (!Emitting && R.Valid))
			return Fail(Error,"Vertex work does not cover all emitting instances");
		if (!F.Inspect || !R.Valid) return true;

		R.Tasks.resize(R.Valid*KVertexTaskWords);
		const U32 Stride = Culling.Active()?KVertexBoundsWords:KVertexInspectionWords;
		R.Products.resize(R.Valid*Stride);
		if (!Read(F,R.Tasks,KHeaderBytes) || !Read(F,R.Products,P.ProductOffset+KHeaderBytes))
			return Fail(Error,"Vertex inspection readback failed");
		U32 Faces{};
		std::vector<U64> Keys;
		Keys.reserve(R.Valid);
		for (U32 I=0; I<R.Valid; ++I)
		{
			const auto* T = R.Tasks.data()+I*KVertexTaskWords;
			const auto* B = R.Products.data()+I*Stride;
			if (T[0]>=P.HighWater || !Pair(T[1],T[2]) || !Pair(T[6],T[7]) ||
				!Pair(T[11],T[12]) || !T[14] || T[14]>128 || (T[15]&3)!=3 ||
				B[6]>1 || !B[8] || !(B[9]|B[10]|B[11]|B[12]))
				return Fail(Error,"Malformed vertex task or instance identity");
			for (U32 Axis=0; Axis<3; ++Axis)
				if (!std::isfinite(Float(B[Axis])) || !std::isfinite(Float(B[3+Axis])) ||
					Float(B[Axis])>Float(B[3+Axis]))
					return Fail(Error,"Invalid world-space cluster bounds");
			Faces += T[14];
			Keys.push_back(Pair(T[8],T[0]));
		}
		std::sort(Keys.begin(),Keys.end());
		U32 Slots{};
		for (U32 I=0; I<R.Valid; ++I)
		{
			if (I && Keys[I-1]==Keys[I]) return Fail(Error,"Duplicated instance cluster");
			if (!I || Hi(Keys[I-1])!=Hi(Keys[I])) ++Slots;
		}
		return (Faces==R.FullFaces && Slots==Emitting) || Fail(Error,"Vertex task coverage mismatch");
	}

public:
	bool Consume(const FVertexFrame& Frame,FVertexResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(Frame)) return Fail(Error,"Vertex feedback stale or pending");
		FVertexResult R;
		const bool Ok = Decode(Pending[Frame.Readback.Index],R,Error);
		if (!Ring.Retire(Frame.Readback)) return Fail(Error,"Vertex feedback retirement failed");
		if (!Ok)
		{
			R.Tasks.clear();
			R.Products.clear();
			R.Culling.Demands.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IVertexFactory> MakeVertexFactory()
{
	return std::make_unique<FVirtualGeometryFactory>();
}
} // namespace Maho::GpuScene
