/// Persistent device table, root/slot resolution and submission ordering.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <GeometryBuilder/GeometryPages.h>
#include <GpuScene/IGpuScene.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <chrono>
#include <limits>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
constexpr U64 Session = (5ull<<32)+8, Generation = (2ull<<32)+9;
constexpr U32 Slots[] = {19,3,19};

/// Shared geometry with repeated and sparse original slots. No textures,
/// so inspection must run without allocating a placeholder pool.
FCatalog Catalog(U32 Count)
{
	FCatalog C;
	C.Geometries.push_back({Generation,{19,3,19}});
	C.Materials.resize(2);
	C.Materials[1].BlendModeType = 1;
	C.Materials[1].TwoSided = true;
	C.Materials[1].AlphaCutoff = 0.375f;
	for (U32 I=0; I<Count; ++I)
	{
		C.Instances.push_back({Session,I+1});
		C.BindingSets.push_back({0,{{3,0,{Generation,I*2+1}},{19,I%2,{Generation,I*2+2}}}});
	}
	return C;
}

FChange Row(U32 Index)
{
	FChange C;
	C.Instance = C.BindingSet = Index;
	C.EntityIndex = 19+Index;
	C.EntityGeneration = 7;
	C.Position = {float(Index),2,-5};
	C.Scale = {-2,4,0.5f};
	return C;
}

struct FFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&,const FFrameAdvance&)> Setup;
	std::string_view GetName() const noexcept override { return "GpuScene"; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& G,const FFrameAdvance& Adv) override { Setup(G,Adv); }
};

struct FFrame
{
	FSceneFrame Scene;
	GeometryGpu::FGeometryFrame Geometry;
};

struct FFixture
{
	FScopedTempDirectory Temp;
	FEngineRuntime Runtime;
	FFeature Feature;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	std::unique_ptr<IScene> Scene;
	std::unique_ptr<GeometryGpu::IGeometryResidency> Residency;
	std::vector<std::byte> Root;
	std::string Error;
	FFrame Frame;
	FSceneResult Result;
	bool Recorded{};
	U64 Waits{}, Writes{}, Reads{};

	bool Build()
	{
		if (Temp.Get().empty()) return false;
		GH::FHierarchy H;
		H.Leaves.PositionCount = 1;
		H.Leaves.VertexCount = H.Leaves.TriangleCount = H.Leaves.ClusterCount = 3;
		for (U32 I=0; I<3; ++I)
		{
			auto& S = H.Leaves.Sections.emplace_back();
			S.VertexCount = S.TriangleCount = 1;
			S.MaterialSlotIndex = Slots[I];
			S.PrimitiveIndex = I;
			auto& C = H.Clusters.emplace_back();
			C.Vertices.emplace_back().SectionIndex = I;
			auto& T = C.Triangles.emplace_back();
			T.bDegenerate = true;
			T.SectionIndex = I;
			H.Nodes.emplace_back();
			H.Roots.push_back(I);
		}
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,ComputeSha256(std::as_bytes(std::span(Slots)))};
		FVirtualResourceId Id;
		FVirtualResourceCache Cache(Temp.Get());
		auto Reader = std::make_shared<FVirtualResourceReader>();
		auto D = std::make_shared<GP::FDirectory>();
		std::vector<std::byte> Bytes;
		if (!GP::Identity(Dag,Id) || !GP::Build(H,Dag,Bytes) ||
			Cache.Publish(Id,Bytes)!=EVirtualResourcePublication::Published || !Cache.OpenVerified(Id,*Reader) ||
			!GP::DecodeDirectory(*Reader->GetDirectory(),*D) || !Reader->ReadPage(1,Root)) return false;
		GeometryGpu::FStreamResource Resource{Generation,Reader,D,{Root}};
		return Residency->Initialize(std::span(&Resource,1),1,1,false,Error);
	}

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GeometryGpu","GpuScene"};
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		auto* Gpu = GetService<IGpuScene>();
		auto* Geo = GetService<GeometryGpu::IGeometryGpu>();
		Tasks = Runtime.GetTaskSystem();
		Rhi = GetRHI();
		Render = GetRenderService();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		const auto Path = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Gpu || !Geo || !Render || !Rhi || !Tasks || !Pool || !Library ||
			!Library->LoadLibraryFromFile(WideToUtf8(Path.wstring()),KShaderRevision,&Error) ||
			!Rhi->InitializeForPlatform(2,Pool->GetParallelSlotCount()) || !Rhi->IsHeadless() ||
			!Render->Initialize(*Pool,2) || !Render->RegisterFeature(&Feature)) return false;
		Waits = Rhi->GetWaitIdleCount();
		Writes = Rhi->GetBlockingUploadCount();
		Reads = Rhi->GetReadbackCount();
		Scene = Gpu->CreateScene();
		Residency = Geo->CreateResidency();
		return Scene && Residency && Build();
	}

	U64 Submit(const FBatch& Batch,bool Inspect=true,bool Abort=false,const FSceneFrame* Prior=nullptr)
	{
		Recorded = false;
		Frame = {};
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			Recorded = Scene->Record(G,Adv.Slot,Batch,Frame.Scene,Error);
			if (Recorded && Prior) Frame.Scene.Recording = Prior->Recording;
			if (Recorded && Inspect)
			{
				const GeometryGpu::FPageChange Pin{0,0,0,Generation,Root};
				Recorded = Residency->Record(G,Adv.Slot,std::span(&Pin,GeometryStarted?0:1),
					{},false,Frame.Geometry,Error) &&
					Scene->Inspect(G,Frame.Geometry,{},Frame.Scene,Error);
			}
			if (Abort) G.FailFrame();
		};
		Render->BuildFrame(*Tasks,Tasks->Advance(Tasks->Frame()+1));
		const auto Join = Render->GetLastSubmitTaskHandle();
		if (Join.IsValid()) Tasks->Wait(Join);
		const auto Epoch = Render->GetLastFrameReceipt().Epoch;
		if (Epoch && Inspect) GeometryStarted = true;
		return Epoch;
	}

	bool GeometryStarted{};

	bool Drain()
	{
		const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(10);
		do
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Rhi->IsFrameEpochComplete(Rhi->GetCurrentFrameEpoch())) return true;
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now()<End);
		return false;
	}

	bool Consume(const FFrame& F)
	{
		GeometryGpu::FGeometryResult Installed;
		return Drain() && Residency->Ready(F.Geometry) && Residency->Consume(F.Geometry,Installed,Error) &&
			!Installed.Fault && Scene->Ready(F.Scene) && Scene->Consume(F.Scene,Result,Error);
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Scene->Close() && Residency->Close());
		Scene.reset();
		Residency.reset();
		MAHO_TEST_CHECK(Context,Rhi->GetWaitIdleCount()==Waits && Rhi->GetBlockingUploadCount()==Writes &&
			Rhi->GetReadbackCount()==Reads);
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi->GetLiveResourceCount()==0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,Rhi->GetLastReclaimedLeakCount()==0 && !Rhi->GetValidationErrorCount() &&
			!Rhi->GetValidationWarningCount());
	}
};

void Submission(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	// Cross a full block boundary. One indirect material alias per section pair.
	FCatalog C = Catalog(65);
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,66,3*65,F.Error),F.Error);
	FBatch Initial{Session,true,{}};
	for (U32 I=0; I<65; ++I) Initial.Changes.push_back(Row(I));
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,true,true) && F.Recorded);
	auto Rejected = F.Frame;
	// A rejected lease must stay invalid even with all other fields
	// replaced by the live retry's handles and snapshot.
	MAHO_TEST_REQUIRE(Context,Rejected.Scene.Recording!=nullptr);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,true,false,&Rejected.Scene) && !F.Recorded &&
		F.Error=="GPU scene inspection requires matching scene, geometry and texture frames");
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Initial)==1,F.Error);
	const FFrame First = F.Frame;
	MAHO_TEST_CHECK(Context,First.Scene.Recording && Rejected.Scene.Recording!=First.Scene.Recording &&
		Rejected.Scene.Snapshot==First.Scene.Snapshot);
	MAHO_TEST_CHECK(Context,First.Scene.Snapshot==1 && First.Scene.Live==65 && First.Scene.Writes.size()==65);
	auto Move = Row(64);
	Move.Position.X = 78;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==2,F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.Scene.Writes.size()==1 && F.Frame.Scene.Writes[0].Slot==64 &&
		F.Frame.Scene.UploadedBytes==F.Frame.Scene.InstanceBytes && F.Frame.Scene.InstanceBytes*65==First.Scene.InstanceBytes);
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.Snapshot==2 && R.Instances.size()==65 && R.Sections.size()==195);
	MAHO_TEST_CHECK(Context,R.Instances.back().HistoryValid && R.Instances.back().Current[3]==78 &&
		R.Instances.back().Previous[3]==64 && R.Instances.front().Updated==1);
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(First),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Snapshot==1 && R.Instances.size()==65 && R.Sections.size()==195 &&
		!F.Scene->Ready(First.Scene) && !F.Scene->Ready(Rejected.Scene));
	for (U32 I=0; I<65; ++I)
	{
		const auto& A = R.Instances[I];
		MAHO_TEST_CHECK(Context,A.Instance==I && A.Slot==I && A.EntityGeneration==7 &&
			A.EntityIndex==19+I && A.Session==Session && A.GeometryGeneration==Generation &&
			A.RootGeneration==Generation && A.InstanceGuid.High==Session && A.InstanceGuid.Low==I+1);
		MAHO_TEST_CHECK(Context,A.Visible && A.CastShadow && !A.HistoryValid && A.Mirrored &&
			A.Current==A.Previous && A.Current[3]==float(I) && A.Normal[0]==-0.5f &&
			A.Normal[5]==0.25f && A.Normal[10]==2 && A.Normal[3]==0);
		for (U32 J=0; J<3; ++J)
		{
			const auto& S = R.Sections[3*I+J];
			const U32 M = J==1?0:I%2;
			MAHO_TEST_CHECK(Context,S.MaterialSlotIndex==Slots[J] && S.Material==M && S.SlotGuid.High==Generation &&
				S.SlotGuid.Low==2*I+(J==1?1:2) && S.Raster.BlendModeType==M && S.Raster.TwoSided==(M!=0) &&
				S.Raster.AlphaCutoff==(M?0.375f:0.f) && S.Textures[0].Ref.Resource==KInvalid);
		}
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Instances.size()==65 && !F.Frame.Scene.UploadedBytes &&
		R.Instances.back().Previous[3]==78 && R.Instances.back().HistoryValid);
	Move.Position.X = 123;
	MAHO_TEST_CHECK(Context,F.Submit({Session,false,{Move}},true,true)==0 && F.Recorded);
	Move.Position.X = 99;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==4 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Instances.size()==65 && R.Instances.back().Previous[3]==78 &&
		R.Instances.back().Current[3]==99 && R.Instances.back().Updated==4);
	Move.Visible = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==5 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Frame.Scene.Visible==64 && R.Instances.size()==65 && !R.Instances.back().HistoryValid);
	Move.Visible = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==6 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Instances.size()==65 && !R.Instances.back().HistoryValid);
	Move.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==7,F.Error);
	const FFrame Deleted = F.Frame;
	auto Replacement = Row(64);
	++Replacement.EntityGeneration;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Replacement}})==8,F.Error);
	// Epoch 7 has not been observed complete. Only the spare slot is eligible.
	MAHO_TEST_REQUIRE(Context,F.Frame.Scene.Writes.size()==1 && F.Frame.Scene.Writes[0].Slot==65 &&
		F.Frame.Scene.Retiring==1 && F.Frame.Scene.Reused==0);
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(Deleted),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Instances.size()==64 && R.Sections.size()==192);
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Instances.size()==65 && R.Instances.back().Slot==65 && !R.Instances.back().HistoryValid);
	auto Next = Replacement;
	++Next.EntityGeneration;
	Replacement.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Next,Replacement}})==9 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Frame.Scene.Writes.size()==2 && F.Frame.Scene.Reused==1 &&
		F.Frame.Scene.Writes[1].LastUse==7 && F.Frame.Scene.Writes[1].RetiredAt>=7 &&
		R.Instances.size()==65 && R.Instances.back().Slot==64 && R.Instances.back().Generation==2 &&
		!R.Instances.back().HistoryValid);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Move}})==10 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,!F.Frame.Scene.UploadedBytes && F.Frame.Scene.Live==65);
	F.Stop(Context);
}

void Validation(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	auto C = Catalog(2);
	const auto Invalid = [&](const FCatalog& Input,U32 Capacity=2,U32 Max=6)
	{
		const bool Valid = F.Scene->Initialize(Input,Capacity,Max,F.Error);
		MAHO_TEST_CHECK(Context,!Valid && !F.Error.empty());
		MAHO_TEST_CHECK(Context,F.Scene->Close());
	};
	Invalid(C,0);
	Invalid(C,UINT32_MAX);
	Invalid(C,2,UINT32_MAX);
	auto Bad = C;
	Bad.BindingSets[0].Bindings[0].MaterialSlotIndex = 19;
	Invalid(Bad);
	Bad = C;
	Bad.BindingSets[0].Bindings.pop_back();
	Invalid(Bad);
	Bad = C;
	Bad.Instances[0] = Bad.Instances[1];
	Invalid(Bad);
	Bad = C;
	Bad.Materials[0].Textures[0].Resource = 0;
	Invalid(Bad);
	Bad = C;
	Bad.Materials[0].UvTiling.X = (std::numeric_limits<float>::infinity)();
	Invalid(Bad);

	auto A = Row(0), B = Row(1);
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,2,3,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit({Session,false,{A}}) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit({Session,true,{A,A}}) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{A,B}})==1,F.Error);
	MAHO_TEST_CHECK(Context,!F.Consume(F.Frame) && F.Result.Overflow==3 &&
		F.Result.Instances.empty() && F.Result.Sections.empty() && !F.Scene->Ready(F.Frame.Scene));
	B.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{B}})==2 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Result.Instances.size()==1 && F.Result.Sections.size()==3);
	MAHO_TEST_CHECK(Context,!F.Submit({Session+1,false,{A}}) && !F.Recorded);
	for (float Scale : {0.f,(std::numeric_limits<float>::quiet_NaN)(),
		(std::numeric_limits<float>::denorm_min)(),(std::numeric_limits<float>::infinity)()})
	{
		auto InvalidTransform = A;
		InvalidTransform.Scale.Y = Scale;
		MAHO_TEST_CHECK(Context,!F.Submit({Session,false,{InvalidTransform}}) && !F.Recorded);
	}
	auto Other = A;
	Other.EntityIndex += 1;
	MAHO_TEST_CHECK(Context,!F.Submit({Session,false,{Other}}) && !F.Recorded);
	A.Scale = {0x1p-70f,-0x1p70f,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session+1,true,{A}})==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Result.Instances.size()==1 && F.Result.Instances[0].Normal[0]==0x1p70f &&
		F.Result.Instances[0].Normal[5]==-0x1p-70f && !F.Result.Instances[0].HistoryValid);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session+1,true,{}})==4 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Result.Instances.empty() && F.Result.Sections.empty());
	MAHO_TEST_REQUIRE(Context,F.Scene->Close());

	// A stale GPAG generation fails on the device and returns no partial rows.
	++C.Geometries[0].Generation;
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,2,6,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{A}})==5,F.Error);
	MAHO_TEST_CHECK(Context,!F.Consume(F.Frame) && F.Result.Fault==3 && F.Result.Instances.empty());
	MAHO_TEST_REQUIRE(Context,F.Scene->Close());
	--C.Geometries[0].Generation;

	// Normal operation has no capture or diagnostic pipeline. The single
	// physical slot cannot be released and reassigned in the same graph.
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,1,0,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{A}},false)==6,F.Error);
	MAHO_TEST_CHECK(Context,!F.Frame.Scene.ReadbackBytes && !F.Frame.Scene.Readback.Generation);
	B.Removed = false;
	A.Removed = true;
	MAHO_TEST_CHECK(Context,!F.Submit({Session,false,{A,B}},false) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}},false)==7 && F.Drain(),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{B}},false)==8,F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.Scene.Snapshot==3 && F.Frame.Scene.Reused==1 &&
		F.Frame.Scene.Writes.size()==1 && F.Frame.Scene.Writes[0].Generation==2);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{}},false)==9,F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.Scene.Snapshot==4 && !F.Frame.Scene.UploadedBytes);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("GpuScene.Submission",Submission)
MAHO_TEST_CASE("GpuScene.Validation",Validation)
