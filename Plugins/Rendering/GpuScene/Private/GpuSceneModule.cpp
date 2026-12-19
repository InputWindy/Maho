/// GPU scene scatter and same-graph diagnostic consumer.
/// See docs/ue_distill/{RenderGpuScene,RenderSubmission}.md.
#include <Core/Module/Module.h>
#include <Shader/IShaderProgramLibrary.h>
#include <GpuScene/IDepthRaster.h>
#include <GpuScene/ILightGrid.h>
#include <GpuScene/ISurfaceResolve.h>
#include <GpuScene/IDirectLighting.h>
#include <GpuScene/IIndirectLighting.h>
#include <GpuScene/IFrameExport.h>
#include <GpuScene/IMotionVectorExport.h>
#include <GpuScene/IScreenSpaceOcclusion.h>
#include <GpuScene/ISurfaceMaterial.h>
#include <GpuScene/IScreenSpaceReflections.h>
#include <GpuScene/ITranslucentPass.h>
#include <GpuScene/IVertexDeform.h>
#include "SceneScatter.h"

namespace Maho::GpuScene
{
namespace
{
#include "SceneTable.generated.h"
#include "SceneDestination.generated.h"
#include "SceneChanges.generated.h"
#include "SceneResults.generated.h"
#include "SceneWork.generated.h"

using namespace Detail;
using namespace PageStreaming;
using EState = ERHIBufferState;
static_assert(KSceneTableBinding==KStorageBufferBindingBase && KSceneTableBinding==KSceneDestinationBinding &&
	KSceneChangesBinding==KStorageBufferBindingBase+1 && KSceneResultsBinding==KStorageBufferBindingBase+4 &&
	KMaxStorageBufferBindings>=8 && std::endian::native==std::endian::little);

using FWork = FSceneWork;
static_assert(KSceneWorkBlockBytes==sizeof(FWork) &&
	KSceneWorkOffset_SceneLo==offsetof(FWork,SceneLo) && KSceneWorkOffset_SceneHi==offsetof(FWork,SceneHi) &&
	KSceneWorkOffset_GeometryLo==offsetof(FWork,GeometryLo) && KSceneWorkOffset_GeometryHi==offsetof(FWork,GeometryHi) &&
	KSceneWorkOffset_TextureLo==offsetof(FWork,TextureLo) && KSceneWorkOffset_TextureHi==offsetof(FWork,TextureHi) &&
	KSceneWorkOffset_Count==offsetof(FWork,Count) && KSceneWorkOffset_SectionLimit==offsetof(FWork,SectionLimit));

struct FPending
{
	U64 Snapshot{}, Session{}, Sections{}, Geometry{}, Texture{};
	U32 Live{}, Visible{}, HighWater{};
	FRDGBufferHandle Table;
	FTransferTicket Ticket;
};

class FScene final : public IScene
{
	IRHI* Rhi{};
	U64 Device{}, LastEpoch{};
	U32 SectionLimit{};
	bool Started{};
	FPublication Publication;
	FSceneStorage Table, Changes, Results;
	FRHIComputePipelineHandle ScatterPipe, InspectPipe;
	FPageTransferRing Bootstrap, Upload, Readback;
	FTransferTicket Boot;
	std::vector<FTransferTicket> Uploads;
	std::vector<FPending> Pending;
	std::shared_ptr<const FSceneIdentity> Identity;
	std::shared_ptr<FRecording> Recording;
	std::size_t Lane{};
	FPending Draft;

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(const FCatalog& Catalog,U32 Capacity,U32 MaxSections,std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error,"GPU scene already open");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		Device = Rhi && Rhi->IsInitialized()?Rhi->GetDeviceGeneration():0;
		if (!Device || !Rhi->GetFramesInFlight() ||
			Rhi->GetFramesInFlight()>=UINT32_MAX || !Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"GPU scene requires a device, renderer and shader library");
		if (!Publication.Initialize(Catalog,Capacity))
			return Fail(Error,"Invalid GPU scene catalog, slots or SSBO size");
		const auto& Layout = Publication.Layout;
		SectionLimit = MaxSections;
		const U64 ResultWords = KHeader+U64(KResultRow)*Capacity+U64(KSection)*MaxSections;
		if (MaxSections && ResultWords>KMaxWords) return Fail(Error,"GPU scene inspection SSBO capacity exceeded");
		const FComputePrograms Pipeline{*Render,*Library,KSceneWorkBlockBytes,Error};
		if (!Pipeline("GpuScene.Scatter",2,false,ScatterPipe)) return false;
		if (MaxSections && !Pipeline(Layout.Textured?"GpuScene.InspectTextures":"GpuScene.Inspect",
			Layout.Textured?8u:6u,Layout.Textured,InspectPipe)) return false;
		const U32 Frames = static_cast<U32>(Rhi->GetFramesInFlight());
		// Graph setup can start before this frame's BeginFrameSlot task.
		// One additional upload lane prevents overwriting its predecessor.
		Uploads.resize(Frames+1);
		if (!Table.Create(*Rhi,Layout.TableWords,"Scene.Table") ||
			!Changes.Create(*Rhi,U64(Capacity)*KChange,"Scene.Changes") ||
			!Bootstrap.Initialize(*Rhi,ETransfer::Upload,{1,1,4*Layout.Initial.size()}) ||
			!Upload.Initialize(*Rhi,ETransfer::Upload,{Frames+1,1,Changes.Desc.SizeBytes}))
			return Fail(Error,"GPU scene allocation or staging failed");
		if (MaxSections)
		{
			Pending.resize(Frames);
			if (!Results.Create(*Rhi,ResultWords,"Scene.Results") ||
				!Readback.Initialize(*Rhi,ETransfer::Readback,{Frames,1,Results.Desc.SizeBytes}))
				return Fail(Error,"GPU scene inspection allocation failed");
		}
		Identity = std::make_shared<const FSceneIdentity>();
		Started = true;
		return true;
	}

	bool Close() override
	{
		if (Recording || (Current() && !Rhi->IsFrameEpochComplete(LastEpoch))) return false;
		if (!Bootstrap.Close() || !Upload.Close() || !Readback.Close()) return false;
		for (auto* B : {&Table,&Changes,&Results})
		{
			if (Current() && B->Handle.IsValid()) Rhi->DestroyBuffer(B->Handle);
			*B = {};
		}
		Boot = {};
		Uploads.clear();
		Pending.clear();
		Publication = {};
		Identity.reset();
		Started = false;
		LastEpoch = 0;
		Rhi = nullptr;
		return true;
	}

private:
	bool Reclaim()
	{
		if (Boot.Generation && Bootstrap.Ready(Boot))
		{
			if (!Bootstrap.Retire(Boot) || !Bootstrap.Close()) return false;
			Boot = {};
		}
		for (auto& T : Uploads)
		{
			if (!T.Generation || !Upload.Ready(T)) continue;
			if (!Upload.Retire(T)) return false;
			T = {};
		}
		return true;
	}

	bool InitializeTable(IRDGBuilder& G,std::size_t Slot,FRDGBufferHandle Target,FTransferTicket& Ticket)
	{
		const auto Bytes = std::as_bytes(std::span(Publication.Layout.Initial));
		const auto Start = Bytes.size();
		const auto Tail = Table.Desc.SizeBytes-Start;
		U64 Position{};
		if (!Bootstrap.Open(Slot,Ticket) || !Bootstrap.Stage(Ticket,G,{Target},Bytes,Position) ||
			!Bootstrap.Record(Ticket,G)) return false;
		// Cover only the row tail. The catalog copy above is disjoint.
		return G.AddPass("Scene.Initialize",[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.WriteBuffer(Target,EState::TransferDst);
			return [=](const FRDGPassContext& C){ C.CommandList.FillBuffer(C.GetRHIBuffer(Target),Start,Tail,0); };
		}).IsValid();
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FBatch& Batch,FSceneFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FTransferTicket Initial, UploadTicket;
		const auto Reject = [&](const char* Message)
		{
			G.FailFrame();
			(void)Bootstrap.Cancel(Initial);
			(void)Upload.Cancel(UploadTicket);
			if (Error.empty()) Error = Message;
			return false;
		};
		if (!Started || !Current() || Recording || Slot>=Rhi->GetFramesInFlight() || !Reclaim())
			return Reject("GPU scene unavailable or recording");
		FDraft D;
		FWords W;
		FSceneFrame Frame;
		if (!Publication.Prepare(Batch,Rhi->GetCompletedFrameEpoch(),D,W,Frame,Error))
			return Reject("GPU scene publication rejected");
		const auto Target = Table.Import(G);
		if (!Target.IsValid()) return Reject("GPU scene import failed");
		if (!Publication.Snapshot && !InitializeTable(G,Slot,Target,Initial))
			return Reject("GPU scene bootstrap failed");
		if (!W.empty() && !ScatterRows(G,Slot,Target,Changes,Upload,W,UploadTicket,ScatterPipe,KRow,"Scene.Scatter"))
			return Reject("GPU scene scatter failed or upload lanes busy");
		if (!G.AddPass("Scene.Publish",[Target](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.ReadBuffer(Target);
				return [](const FRDGPassContext&){};
			}).IsValid()) return Reject("GPU scene publication pass failed");
		Frame.Table = Target;
		// A rejected publication may be retried with the same slot, session,
		// snapshot and handles. Never reactivate a previously issued lease.
		Recording = std::make_shared<FRecording>(FRecording{&G,Slot,Target,Frame.Session,Frame.Snapshot,
			Frame.HighWater,Frame.Visible,Publication.Layout.Textured,Identity,D.Casters,
			Frame.ContentRevision,D.ForceFullInvalidation,std::move(D.VsmInvalidations)});
		Frame.Recording = Recording;
		Lane = Slot;
		Draft = {Frame.Snapshot,Frame.Session,D.Sections,0,0,Frame.Live,Frame.Visible,Frame.HighWater,Target,{}};
		Out = std::move(Frame);
		G.OnFrameSubmitted([this,D=std::move(D),Initial,UploadTicket](const FRHIFrameReceipt& Receipt) mutable
		{
			*Recording = {};
			Recording.reset();
			if (!Receipt.Epoch) return;
			LastEpoch = Receipt.Epoch;
			Publication.Publish(D,LastEpoch);
			if (Initial.Generation) Boot = Initial;
			if (UploadTicket.Generation)
			{
				Uploads[UploadTicket.Index] = UploadTicket;
				Changes.State = EState::ShaderRead;
			}
			Table.State = EState::ShaderRead;
			if (Draft.Ticket.Generation) Results.State = EState::TransferSrc;
		});
		return true;
	}

	bool Inspect(IRDGBuilder& G,const GeometryGpu::FGeometryFrame& Geometry,
		const TextureGpu::FTextureFrame& Texture,FSceneFrame& Frame,std::string& Error) override
	{
		Error.clear();
		FTransferTicket Ticket;
		const auto Reject = [&](const char* Message)
		{
			G.FailFrame();
			(void)Readback.Cancel(Ticket);
			return Fail(Error,Message);
		};
		const bool Textured = Publication.Layout.Textured;
		if (!Recording || Recording->Graph!=&G || Recording!=Frame.Recording || !SectionLimit || !Current() || Frame.Table!=Draft.Table ||
			Draft.Snapshot!=Frame.Snapshot || Draft.Session!=Frame.Session || Draft.Ticket.Generation ||
			Draft.Sections>UINT32_MAX || !Geometry.Snapshot || !Geometry.Directory.IsValid() ||
			!Geometry.Table.IsValid() || !Geometry.Pool.IsValid() || !Geometry.State.IsValid() ||
			(Textured && (!Texture.Snapshot || !Texture.Table.IsValid() ||
				!Texture.Feedback.IsValid() || !Texture.Pool.IsValid())))
			return Reject("GPU scene inspection requires matching scene, geometry and texture frames");
		const auto Output = Results.Import(G);
		if (!Output.IsValid() || !Readback.Open(Lane,Ticket))
			return Reject("GPU scene inspection lane busy or import failed");
		const U64 Bytes = 4ull*(KHeader+Draft.HighWater*KResultRow+SectionLimit*KSection);
		if (!G.AddPass("Scene.Reset",[=](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.WriteBuffer(Output,EState::TransferDst);
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Output),0,Bytes,0);
				};
			}).IsValid()) return Reject("GPU scene inspection reset failed");
		const auto Pipe = InspectPipe;
		const auto Atlas = Texture.Pool;
		const std::array<FRDGBufferHandle,8> H{Frame.Table,Geometry.Directory,Geometry.Table,Geometry.Pool,
			Output,Geometry.State,Texture.Table,Texture.Feedback};
		const FWork Work{Lo(Draft.Snapshot),Hi(Draft.Snapshot),Lo(Geometry.Snapshot),Hi(Geometry.Snapshot),
			Lo(Texture.Snapshot),Hi(Texture.Snapshot),Draft.HighWater,SectionLimit};
		if (!G.AddPass("Scene.Inspect",[=](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				for (U32 I=0; I<(Textured?8u:6u); ++I)
				{
					if (I==4 || I==7) P.WriteBuffer(H[I]);
					else P.ReadBuffer(H[I]);
				}
				if (Textured) P.ReadTexture(Atlas);
				return [=](const FRDGPassContext& C)
				{
					auto& L = C.CommandList;
					L.BindComputePipeline(Pipe);
					L.PushComputeConstants(Pipe,0,KSceneWorkBlockBytes,&Work);
					if (Textured) L.BindSampledTexture(0,C.GetRHITexture(Atlas),ERHISamplerType::NearestClamp);
					for (U32 I=0; I<(Textured?8u:6u); ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(H[I]));
					L.Dispatch(((std::max)(1u,Work.Count)+63)/64);
				};
			}).IsValid()) return Reject("GPU scene inspection pass failed");
		U64 Position{};
		if (!Readback.Capture(Ticket,G,{Output},Bytes,Position) || !Readback.Record(Ticket,G))
			return Reject("GPU scene inspection capture failed");
		Frame.Readback = Draft.Ticket = Ticket;
		Frame.ReadbackBytes = Bytes;
		Draft.Geometry = Geometry.Snapshot;
		Draft.Texture = Texture.Snapshot;
		Pending[Ticket.Index] = Draft;
		return true;
	}

	bool Ready(const FSceneFrame& Frame) const override
	{
		if (!Started || Frame.Readback.Index>=Pending.size() || !Readback.Ready(Frame.Readback)) return false;
		const auto& P = Pending[Frame.Readback.Index];
		return P.Ticket==Frame.Readback && P.Snapshot==Frame.Snapshot && P.Session==Frame.Session;
	}

private:
	bool Decode(const FPending& P,FSceneResult& R,std::string& Error) const
	{
		FWords W(KHeader+KResultRow*P.HighWater+KSection*SectionLimit);
		if (!Readback.Read(P.Ticket,std::as_writable_bytes(std::span(W)))) return Fail(Error,"Scene readback failed");
		R.Fault = W[0];
		R.Overflow = W[3];
		R.Version = W[4];
		R.Capacity = W[5];
		R.MaxSections = W[7];
		R.Snapshot = Pair(W[8],W[9]);
		R.GeometrySnapshot = Pair(W[10],W[11]);
		R.TextureSnapshot = Pair(W[12],W[13]);
		if (R.Fault) return Fail(Error,std::format("GPU scene device fault code={}",R.Fault));
		if (R.Version!=KSceneVersion || R.Capacity!=Publication.Owners.size() || W[6]!=P.HighWater ||
			R.MaxSections!=SectionLimit || R.Snapshot!=P.Snapshot || R.GeometrySnapshot!=P.Geometry ||
			R.TextureSnapshot!=P.Texture || W[1]!=P.Live || W[2]!=P.Sections)
			return Fail(Error,"GPU scene snapshot or count mismatch");
		if (R.Overflow || W[2]>SectionLimit)
			return Fail(Error,std::format("Scene inspection requires {} sections, capacity {}",W[2],SectionLimit));
		R.Instances.reserve(P.Live);
		FWords Sections(P.HighWater);
		U32 Visible{};
		for (U32 Slot=0; Slot<P.HighWater; ++Slot)
		{
			const U32* B = W.data()+KHeader+Slot*KResultRow;
			if (!B[0]) continue;
			auto& I = R.Instances.emplace_back();
			I.Slot = B[2];
			I.Instance = B[3];
			I.Visible = (B[1]&2)!=0;
			I.CastShadow = (B[1]&4)!=0;
			I.Mirrored = (B[1]&8)!=0;
			I.Dynamic = (B[1]&32)!=0;
			I.EntityIndex = B[4];
			I.EntityGeneration = B[5];
			I.BindingSet = B[6];
			I.Geometry = B[7];
			I.Generation = Pair(B[8],B[9]);
			I.Session = Pair(B[10],B[11]);
			I.Updated = Pair(B[12],B[13]);
			I.GeometryGeneration = Pair(B[14],B[15]);
			I.InstanceGuid = Guid(B+16);
			I.RootSlot = B[20];
			I.RootGeneration = Pair(B[21],B[22]);
			Sections[Slot] = B[23];
			for (U32 J=0; J<12; ++J)
			{
				I.Current[J] = Float(B[24+J]);
				I.Previous[J] = Float(B[36+J]);
				I.Normal[J] = Float(B[48+J]);
			}
			I.HistoryValid = B[60]!=0;
			if (I.Visible) ++Visible;
			if (Slot!=I.Slot || I.Session!=P.Session || !I.EntityGeneration || !I.Generation || !I.RootGeneration ||
				!I.Updated || I.Updated>P.Snapshot || I.Instance>=Publication.ByInstance.size() ||
				I.BindingSet>=Publication.Layout.Sets.size() || !I.GeometryGeneration ||
				Publication.Layout.Sets[I.BindingSet].Geometry!=I.Geometry ||
				Publication.Layout.Sets[I.BindingSet].Sections!=Sections[Slot])
				return Fail(Error,"Invalid GPU scene instance identity");
		}
		if (R.Instances.size()!=P.Live || Visible!=P.Visible) return Fail(Error,"GPU scene instance count mismatch");
		R.Sections.reserve(W[2]);
		for (U32 Index=0; Index<W[2]; ++Index)
		{
			const U32* B = W.data()+KHeader+P.HighWater*KResultRow+Index*KSection;
			auto& S = R.Sections.emplace_back();
			S.Slot = B[0];
			S.Section = B[1];
			S.MaterialSlotIndex = B[2];
			S.Material = B[3];
			S.SourceFlags = B[4];
			S.StreamMask = B[5];
			S.SlotGuid = Guid(B+6);
			S.Raster = ReadRaster(B+10);
			for (U32 J=0; J<KTextureRoles; ++J)
			{
				auto& T = S.Textures[J];
				const auto* A = B+30+J*14;
				T.Ref = {A[0],A[1],Pair(A[2],A[3])};
				S.Raster.Textures[J] = T.Ref;
				if (T.Ref.Resource==KInvalid) continue;
				T.Requested = A[4];
				T.Page = A[5];
				T.Mip = A[6];
				T.Slot = A[7];
				T.SlotGeneration = Pair(A[8],A[9]);
				if (!T.Requested || !T.Page || !T.SlotGeneration || !T.Ref.Generation)
					return Fail(Error,"Invalid GPU scene texture identity");
				for (U32 K=0; K<4; ++K) T.Rgba[K] = Float(A[10+K]);
			}
		}
		std::sort(R.Sections.begin(),R.Sections.end(),[](const auto& A,const auto& B)
		{
			return std::pair{A.Slot,A.Section}<std::pair{B.Slot,B.Section};
		});
		std::size_t N{};
		for (U32 Slot=0; Slot<P.HighWater; ++Slot)
			for (U32 J=0; J<Sections[Slot]; ++J,++N)
				if (N>=R.Sections.size() || R.Sections[N].Slot!=Slot || R.Sections[N].Section!=J)
					return Fail(Error,"Missing or duplicated GPU scene section");
		return N==R.Sections.size() || Fail(Error,"Unowned GPU scene section");
	}

public:
	bool Consume(const FSceneFrame& Frame,FSceneResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(Frame)) return Fail(Error,"GPU scene readback stale or pending");
		FSceneResult Result;
		bool Ok = Decode(Pending[Frame.Readback.Index],Result,Error);
		if (!Readback.Retire(Frame.Readback)) return Fail(Error,"GPU scene readback retirement failed");
		if (!Ok)
		{
			Result.Instances.clear();
			Result.Sections.clear();
		}
		Out = std::move(Result);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IVertexFactory> MakeVertexFactory();
std::unique_ptr<IDepthRaster> MakeDepthRaster();
std::unique_ptr<ILightScene> MakeLightScene();
std::unique_ptr<ILightGrid> MakeLightGrid();
std::unique_ptr<ISurfaceResolve> MakeSurfaceResolve();
std::unique_ptr<IDirectLighting> MakeDirectLighting();
std::unique_ptr<IIndirectLighting> MakeIndirectLighting();
std::unique_ptr<IFrameExport> MakeFrameExport();
std::unique_ptr<IMotionVectorExport> MakeMotionVectorExport();
std::unique_ptr<IScreenSpaceOcclusion> MakeScreenSpaceOcclusion();
std::unique_ptr<ISurfaceMaterial> MakeSurfaceMaterial();
std::unique_ptr<IScreenSpaceReflections> MakeScreenSpaceReflections();
std::unique_ptr<ITranslucentPass> MakeTranslucentPass();
std::unique_ptr<IVertexDeform> MakeVertexDeform();

class FGpuSceneModule final : public IModule, public IGpuScene
{
public:
	bool Startup(FModuleContext& Context) override { return Context.Services.Register<IGpuScene>(this); }
	void Shutdown(FModuleContext& Context) override { Context.Services.Unregister<IGpuScene>(this); }
	std::unique_ptr<IScene> CreateScene() override { return std::make_unique<FScene>(); }
	std::unique_ptr<IVertexFactory> CreateVertexFactory() override { return MakeVertexFactory(); }
	std::unique_ptr<IDepthRaster> CreateDepthRaster() override { return MakeDepthRaster(); }
	std::unique_ptr<ILightScene> CreateLightScene() override { return MakeLightScene(); }
	std::unique_ptr<ILightGrid> CreateLightGrid() override { return MakeLightGrid(); }
	std::unique_ptr<ISurfaceResolve> CreateSurfaceResolve() override { return MakeSurfaceResolve(); }
	std::unique_ptr<IDirectLighting> CreateDirectLighting() override { return MakeDirectLighting(); }
	std::unique_ptr<IIndirectLighting> CreateIndirectLighting() override { return MakeIndirectLighting(); }
	std::unique_ptr<IFrameExport> CreateFrameExport() override { return MakeFrameExport(); }
	std::unique_ptr<IMotionVectorExport> CreateMotionVectorExport() override { return MakeMotionVectorExport(); }
	std::unique_ptr<IScreenSpaceOcclusion> CreateScreenSpaceOcclusion() override
	{
		return MakeScreenSpaceOcclusion();
	}
	std::unique_ptr<ISurfaceMaterial> CreateSurfaceMaterial() override
	{
		return MakeSurfaceMaterial();
	}
	std::unique_ptr<IScreenSpaceReflections> CreateScreenSpaceReflections() override
	{
		return MakeScreenSpaceReflections();
	}
	std::unique_ptr<ITranslucentPass> CreateTranslucentPass() override
	{
		return MakeTranslucentPass();
	}
	std::unique_ptr<IVertexDeform> CreateVertexDeform() override { return MakeVertexDeform(); }
};
} // namespace Maho::GpuScene

static constexpr const char* KGpuSceneDependencies[] = {"Render","RHI","ShaderProgram",nullptr};
MAHO_IMPLEMENT_MODULE(::Maho::GpuScene::FGpuSceneModule,"GpuScene",KGpuSceneDependencies)
