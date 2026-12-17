/// Sparse GPAG queues and publication on a real graphics device.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <GeometryBuilder/GeometryPages.h>
#include <GeometryGpu/IGeometryResidency.h>
#include "GeometryStreamFixture.h"
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <chrono>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::GeometryGpu;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
using FBytes = std::vector<std::byte>;
constexpr U64 Generation = (3ull<<32)+5;

/// One page holds the roots and the first child of a two-child refinement.
/// Its second child is on page 1. All clusters have distinct logical IDs.
struct FData
{
	FScopedTempDirectory Temp;
	FStreamResource Resource;
	FBytes Root, Fine;

	bool Build()
	{
		if (Temp.Get().empty()) return false;
		GP::FDirectory D;
		D.DagId = {GH::KProducerType,GH::KVersion,ComputeSha256(std::as_bytes(std::span(&Generation,1)))};
		D.Layout.ClusterCount = D.Layout.TriangleCount = 128;
		D.Layout.VertexCount = D.Layout.PositionCount = D.PositionCount = 1;
		auto& S = D.Layout.Sections.emplace_back();
		S.VertexCount = 1;
		S.TriangleCount = 128;
		D.RootPageCount = 1;
		D.RootClusterCount = 127;
		D.Pages.resize(2);
		D.Groups = {{128,1,1,2}};
		D.Parts = {{GP::KNone,0,0,127},{0,0,127,1},{0,1,0,1}};
		std::vector<FBytes> Encoded(129);
		for (U32 I=0; I<129; ++I)
		{
			GeometryBuilder::FCluster C;
			C.Vertices.emplace_back().Position.X = -0.0f;
			auto& Face = C.Triangles.emplace_back();
			Face.bDegenerate = true;
			Face.SourceTriangle = I%128;
			if (!GeometryBuilder::ClusterCodec::Encode(C,Encoded[I])) return false;
			auto& Info = D.Clusters.emplace_back();
			Info.VertexCount = Info.TriangleCount = 1;
			Info.Bytes = static_cast<U32>(Encoded[I].size());
			Info.Slot = I;
			if (I==128)
			{
				Info.GeneratingGroup = 0;
				Info.Level = 1;
				Info.Slot = 126;
			}
			else if (I>=126)
			{
				Info.ConsumingGroup = 0;
				Info.Slot = (I+1)%128;
				Info.Page = (I+1)/128;
			}
		}
		FVirtualResourceCache Cache(Temp.Get());
		auto Read = std::make_shared<FVirtualResourceReader>();
		auto Directory = std::make_shared<GP::FDirectory>();
		FVirtualResourceId Id;
		FBytes Image;
		if (!GP::Index::Link(D) || !GP::Spatial::BuildTree(D) || !GP::Identity(D.DagId,Id) ||
			!GP::Packing::Write(D,Encoded,Image) ||
			Cache.Publish(Id,Image)!=EVirtualResourcePublication::Published ||
			!Cache.OpenVerified(Id,*Read) || !GP::DecodeDirectory(*Read->GetDirectory(),*Directory) ||
			!Read->ReadPage(1,Root) || !Read->ReadPage(2,Fine)) return false;
		Resource = {Generation,Read,Directory,{Root}};
		return true;
	}
};

struct FFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&,const FFrameAdvance&)> Setup;
	std::string_view GetName() const noexcept override { return "GeometryResidencyGpu"; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& Graph,const FFrameAdvance& Adv) override { Setup(Graph,Adv); }
};

struct FFixture
{
	FData Data;
	FFeature Feature;
	FEngineRuntime Runtime;
	std::unique_ptr<IGeometryResidency> Session;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	FGeometryFrame Frame;
	FGeometryResult Result;
	std::string Error;
	bool Inspect{}, Recorded{};
	U64 Waits{}, Writes{}, Reads{};

	bool Start(Test::FCaseContext& Context,bool Probe)
	{
		if (!Data.Build()) return false;
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GeometryGpu"};
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		auto* Gpu = GetService<IGeometryGpu>();
		Tasks = Runtime.GetTaskSystem();
		Rhi = GetRHI();
		Render = GetRenderService();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		const auto Path = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Gpu || !Render || !Rhi || !Tasks || !Pool || !Library ||
			!Library->LoadLibraryFromFile(WideToUtf8(Path.wstring()),KShaderRevision,&Error) ||
			!Rhi->InitializeForPlatform(2,Pool->GetParallelSlotCount()) || !Rhi->IsHeadless() ||
			!Render->Initialize(*Pool,2) || !Render->RegisterFeature(&Feature)) return false;
		Session = Gpu->CreateResidency();
		Inspect = Probe;
		Waits = Rhi->GetWaitIdleCount();
		Writes = Rhi->GetBlockingUploadCount();
		Reads = Rhi->GetReadbackCount();
		return Session && Session->Initialize(std::span(&Data.Resource,1),2,2,Inspect,Error,Probe ? UINT32_MAX : 1u);
	}

	U64 Submit(std::initializer_list<FPageChange> Changes,std::span<const FDemand> Demands={},bool Abort=false)
	{
		Recorded = false;
		Feature.Setup = [&](IRDGBuilder& Graph,const FFrameAdvance& Adv)
		{
			Recorded = Session->Record(Graph,Adv.Slot,Changes,Demands,Inspect,Frame,Error);
			if (Abort) Graph.FailFrame();
		};
		Render->BuildFrame(*Tasks,Tasks->Advance(Tasks->Frame()+1));
		const auto Join = Render->GetLastSubmitTaskHandle();
		if (Join.IsValid()) Tasks->Wait(Join);
		return Render->GetLastFrameReceipt().Epoch;
	}

	bool Consume(const FGeometryFrame& Token)
	{
		const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(10);
		while (std::chrono::steady_clock::now()<End)
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Session->Ready(Token)) return Session->Consume(Token,Result,Error);
			std::this_thread::yield();
		}
		return false;
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Session->Close());
		Session.reset();
		MAHO_TEST_CHECK(Context,Rhi->GetWaitIdleCount()==Waits && Rhi->GetBlockingUploadCount()==Writes &&
			Rhi->GetReadbackCount()==Reads);
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi->GetLiveResourceCount()==0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,Rhi->GetLastReclaimedLeakCount()==0 && !Rhi->GetValidationErrorCount() &&
			!Rhi->GetValidationWarningCount());
	}
};

void Capacity(Test::FCaseContext& Context)
{
	constexpr U64 Boundary = 2049ull*65536;
	const auto Check = [&](FRHIBufferLimits Device,U32 Slots)
	{
		const FGeometryPoolLimits L(Device);
		MAHO_TEST_CHECK(Context,L.MaxSlots==Slots);
		MAHO_TEST_CHECK(Context,L.ChooseSlots(70000,5,0)==(std::min)(Slots,2053u));
		MAHO_TEST_CHECK(Context,L.ChooseSlots(70000,Slots,0)==Slots);
		MAHO_TEST_CHECK(Context,!L.ChooseSlots(70000,Slots+1,0));
		MAHO_TEST_CHECK(Context,L.ChooseSlots(2,1,Slots-1)==Slots-1);
		MAHO_TEST_CHECK(Context,L.ChooseSlots(2,1,Slots)==Slots);
		MAHO_TEST_CHECK(Context,!L.ChooseSlots(2,1,Slots+1));
		MAHO_TEST_CHECK(Context,!L.ChooseSlots(10,9,8) && L.ChooseSlots(10,9,9)==9);
		MAHO_TEST_CHECK(Context,L.ChooseSlots(10,9,0)==10 && !L.ChooseSlots(8,9,0));
		MAHO_TEST_CHECK(Context,!L.ChooseSlots(UINT64_MAX,UINT64_MAX,0));
	};
	for (U64 Bytes=Boundary-1; Bytes<=Boundary+1; ++Bytes)
	{
		const U32 Expected = Bytes<Boundary ? 2048u : 2049u;
		Check({Bytes,UINT64_MAX,UINT64_MAX},Expected);
		Check({UINT64_MAX,Bytes,UINT64_MAX},Expected);
		Check({UINT64_MAX,UINT64_MAX,Bytes},Expected);
	}
	Check({UINT64_MAX,UINT64_MAX,UINT64_MAX},65535u);
	const FGeometryPoolLimits Missing(FRHIBufferLimits{});
	MAHO_TEST_CHECK(Context,!Missing.MaxSlots && !Missing.ChooseSlots(1,1,0) && !Missing.FitsUpload(1,1));

	// Seeds are additional bytes even if every page is completely full.
	constexpr U64 Lane = 2049ull*(65536+32)+512;
	MAHO_TEST_CHECK(Context,GeometryUploadLaneBytes(2049)==Lane && GeometryUploadLaneBytes(65535)>UINT32_MAX);
	for (U64 Bytes=Lane-1; Bytes<=Lane+1; ++Bytes)
	{
		const FGeometryPoolLimits L({Boundary,Bytes,Bytes});
		MAHO_TEST_CHECK(Context,L.MaxSlots==2049 && L.FitsUpload(2048,2));
		MAHO_TEST_CHECK(Context,L.FitsUpload(2049,2)==(Bytes>=Lane) && !L.FitsUpload(2050,2));
		MAHO_TEST_CHECK(Context,!L.FitsUpload(1,0) && !L.FitsUpload(1,UINT64_MAX));
	}

	// A host slot carries no page payload. Check the representable endpoint
	// without asking a device or allocator for a multi-gigabyte buffer.
	Test::GeometryStreamFixture::FFixture Host;
	MAHO_TEST_REQUIRE(Context,Host.Open());
	auto Reads = Host.Budget;
	Reads.Requests = 2049;
	MAHO_TEST_CHECK(Context,!Host.Start(65535,Reads));
	MAHO_TEST_CHECK(Context,!Host.Start(65536));
	MAHO_TEST_REQUIRE_MSG(Context,Host.Start(65535),Host.Error);
	MAHO_TEST_CHECK(Context,Host.Stream.Stats().PeakMapped==1 && Host.Stream.Stats().PeakReserved==1);
	Host.Stream.Shutdown();
}

void HighSlot(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Session->Close());
	const FGeometryPoolLimits L(GetRHIBufferLimits(F.Rhi));
	MAHO_TEST_REQUIRE(Context,L.MaxSlots>=2048);
	const auto Registry = std::span(&F.Data.Resource,1);
	if (L.MaxSlots==2048)
	{
		MAHO_TEST_CHECK(Context,!F.Session->Initialize(Registry,2049,2,true,F.Error) && !F.Error.empty());
		MAHO_TEST_REQUIRE(Context,F.Session->Close());
	}
	// On devices with a wider view, the fine payload starts at byte 2^27.
	const U32 Slots = (std::min)(2049u,L.MaxSlots), High = Slots-1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Session->Initialize(Registry,Slots,2,true,F.Error),F.Error);
	const FPageChange Root{0,0,High-1,Generation,F.Data.Root};
	const FPageChange Fine{0,1,High,Generation,F.Data.Fine};
	MAHO_TEST_CHECK(Context,F.Submit({Root},{},true)==0 && F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Root})==1 && F.Consume(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.Cuts.size()==1 && R.Cuts[0].Mappings.size()==2 && R.Samples.size()==127);
	for (const auto& S : R.Samples) MAHO_TEST_CHECK(Context,S.Slot==High-1);
	const FPageChange Outside{0,1,Slots,Generation,F.Data.Fine};
	MAHO_TEST_CHECK(Context,F.Submit({Outside})==0 && !F.Recorded);
	MAHO_TEST_CHECK(Context,F.Submit({Fine},{},true)==0 && F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Fine})==2 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.UploadedBytes==32+F.Data.Fine.size());
	const auto Verify = [&](U64 Expected)
	{
		if (R.Samples.size()!=128 || R.Cuts.size()!=1 || R.Cuts[0].Mappings.size()!=2 ||
			R.Cuts[0].Mappings[1].Slot!=High || R.Cuts[0].Mappings[1].SlotGeneration!=Expected)
			return false;
		U32 Hits{};
		for (const auto& S : R.Samples)
		{
			if (S.Cluster>=128 || S.Slot!=(S.Cluster==127 ? High : High-1) ||
				S.Face[1]!=S.Cluster || S.Vertex[3]!=0x80000000u || S.Positions[6]!=0x80000000u) return false;
			if (S.Cluster==127) ++Hits;
		}
		return Hits==1;
	};
	MAHO_TEST_CHECK(Context,Verify(Generation));
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,High,Generation,{}}})==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Samples.size()==127 && R.Cuts[0].Mappings[1].Slot==UINT32_MAX);
	MAHO_TEST_CHECK(Context,F.Submit({Fine})==0 && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,High,Generation+1,F.Data.Fine}})==4 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,Verify(Generation+1));
	F.Stop(Context);
}

void Sparse(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true),F.Error);
	std::array<FDemand,32> Requests;
	for (U32 I=0; I<32; ++I) Requests[I] = {0,0,I+1,Generation};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,0,1,Generation,F.Data.Root}},Requests)==1,F.Error);
	const auto First = F.Frame;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,0,Generation,F.Data.Fine}})==2,F.Error);
	// Consume in reverse after both snapshots were accepted.
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.Snapshot==2 && R.Samples.size()==128 && R.Cuts.size()==1 &&
		R.VisitedPages==1 && R.VisitedGroups==1 && R.Cuts[0].Expanded[0] && !R.Cuts[0].StreamingLeaf[128]);
	MAHO_TEST_CHECK(Context,R.Cuts[0].Mappings[1].SlotGeneration==Generation && R.Arguments[0]==2);
	for (const auto& Sample : R.Samples)
		MAHO_TEST_CHECK(Context,Sample.Cluster<128 && Sample.Face[1]==Sample.Cluster &&
			Sample.Vertex[3]==0x80000000u && Sample.Positions[6]==0x80000000u);
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(First),F.Error);
	MAHO_TEST_REQUIRE(Context,!F.Session->Ready(First) && R.Snapshot==1 && R.Samples.size()==127 &&
		R.Closures.size()==32 && R.RequestedGroups==1 && R.RequestedPages==2 &&
		!R.Cuts[0].Expanded[0] && R.Cuts[0].StreamingLeaf[128]);
	const std::vector<U32> Pages{0,1};
	for (U32 I=0; I<32; ++I)
		MAHO_TEST_CHECK(Context,R.Closures[I].Demand==Requests[I] && R.Closures[I].Pages==Pages);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,0,Generation,{}}})==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Samples.size()==127 && !R.Cuts[0].Expanded[0]);
	for (const auto& Part : F.Data.Resource.Directory->Parts)
		if (Part.Group==0) MAHO_TEST_CHECK(Context,R.Cuts[0].Addresses[Part.TreeSlot].Slot==UINT32_MAX);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,0,Generation+1,F.Data.Fine}})==4 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Cuts[0].Mappings[1].SlotGeneration==Generation+1 && R.Samples.size()==128);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({})==5 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.VisitedPages==0 && R.VisitedGroups==0 && R.RequestedPages==0 && R.Samples.size()==128);
	F.Stop(Context);
}

void Reject(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false),F.Error);
	const FPageChange Root{0,0,1,Generation,F.Data.Root};
	const FPageChange Fine{0,1,0,Generation,F.Data.Fine};
	MAHO_TEST_CHECK(Context,F.Submit({Fine})==0 && !F.Recorded);
	MAHO_TEST_CHECK(Context,F.Submit({Root,Root})==0 && !F.Recorded);
	MAHO_TEST_CHECK(Context,F.Submit({Root},{},true)==0 && F.Recorded && !F.Session->Ready(F.Frame));
	std::array<FDemand,33> Demands{};
	Demands.fill({0,0,1,Generation});
	MAHO_TEST_CHECK(Context,F.Submit({Root},Demands)==0 && !F.Recorded);
	--Demands[0].Generation;
	MAHO_TEST_CHECK(Context,F.Submit({Root},std::span(Demands).first(1))==0 && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Root})==1 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.ReadbackBytes==64 && F.Result.Samples.empty() && F.Result.Cuts.empty());
	MAHO_TEST_CHECK(Context,F.Submit({{0,0,1,Generation,{}}})==0 && !F.Recorded);
	F.Data.Fine.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context,F.Submit({Fine})==0 && !F.Recorded);
	F.Data.Fine.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Fine})==2 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Submit({Fine})==0 && !F.Recorded);
	MAHO_TEST_CHECK(Context,F.Submit({{0,1,0,Generation+1,{}}})==0 && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,0,Generation,{}}})==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Submit({Fine})==0 && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({{0,1,0,Generation+1,F.Data.Fine}})==4 && F.Consume(F.Frame),F.Error);
	++Demands[0].Generation;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({},std::span(Demands).first(1))==5,F.Error);
	MAHO_TEST_REQUIRE(Context,!F.Consume(F.Frame) && F.Result.Overflow==1 && F.Result.RequestedPages==2 &&
		F.Result.PageLimit==1 && F.Result.Closures.empty() && !F.Session->Ready(F.Frame));
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({})==6 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Result.Valid && F.Result.Overflow==0 && F.Result.VisitedPages==0);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("GeometryResidencyGpu.Capacity",Capacity)
MAHO_TEST_CASE("GeometryResidencyGpu.HighSlot",HighSlot)
MAHO_TEST_CASE("GeometryResidencyGpu.Sparse",Sparse)
MAHO_TEST_CASE("GeometryResidencyGpu.Reject",Reject)
