/// Real-device coverage for the TEX8 lookup, feedback and retirement ABI.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <TextureBuilder/TextureBuilder.h>
#include <TextureBuilder/TextureSampling.h>
#include <TextureGpu/TexturePrefetch.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::TextureGpu;
using namespace Maho::Test::PlayerProcess;
namespace TB = TextureBuilder;
using FBytes = std::vector<std::byte>;
constexpr U64 Generation = (5ull<<32)+11;

struct FInputs
{
	FScopedTempDirectory Temp;
	std::array<FStreamResource,2> Sources;
	std::array<std::vector<FBytes>,2> Payloads;
	std::vector<FPageChange> Pinned, Parents, Fine;

	bool Build()
	{
		if (Temp.Get().empty()) return false;
		FVirtualResourceCache Cache(Temp.Get());
		for (U32 R=0; R<2; ++R)
		{
			TB::FInput I;
			I.Width = R ? 3 : 17;
			I.Height = R ? 2 : 17;
			I.TileSize = 4;
			I.BorderSize = 1;
			I.AddressU = R ? TB::EAddressType::Clamp : TB::EAddressType::Repeat;
			I.AddressV = R ? TB::EAddressType::Repeat : TB::EAddressType::Mirror;
			I.StorageType = R ? TB::EStorageType::Resident : TB::EStorageType::Virtual;
			FBytes Pixels(I.Width*I.Height*4);
			for (U32 Y=0; Y<I.Height; ++Y)
				for (U32 X=0; X<I.Width; ++X)
				{
					auto* P = Pixels.data()+4*(Y*I.Width+X);
					P[0] = static_cast<std::byte>((7*X+13*Y)%256);
					P[1] = static_cast<std::byte>((43*X+Y)%256);
					P[2] = static_cast<std::byte>(X%2 ? 255 : 0);
					P[3] = static_cast<std::byte>(Y%2 ? 255 : 0);
				}
			I.Layers = {{TB::ESemanticType::ColorSrgb,0,Pixels},{TB::ESemanticType::Data,0,Pixels}};
			auto Reader = std::make_shared<FVirtualResourceReader>();
			auto D = std::make_shared<TB::FDirectory>();
			FVirtualResourceId Id;
			FBytes Bytes;
			if (!TB::Build(I,Bytes) || !TB::Identity(I,Id) ||
				Cache.Publish(Id,Bytes)!=EVirtualResourcePublication::Published ||
				!Cache.OpenVerified(Id,*Reader) || !TB::DecodeDirectory(*Reader->GetDirectory(),*D)) return false;
			auto& Resource = Sources[R];
			Resource = {Generation+R,Reader,D,{}};
			auto& Pages = Payloads[R];
			Pages.resize(D->Pages.size());
			for (const auto& P : D->Pages)
			{
				const auto Idx = static_cast<U32>(P.PageId);
				auto& Data = Pages[Idx-1];
				if (!Reader->ReadPage(Idx,Data)) return false;
				FPageChange C{R,Idx,0,Generation,Data};
				if (P.Mip>=D->FirstResidentMip)
				{
					Resource.Pinned.push_back({Idx,Data});
					Pinned.push_back(C);
				}
				else (P.Mip ? Parents : Fine).push_back(C);
			}
		}
		U32 Slot{};
		for (auto* List : {&Pinned,&Parents,&Fine})
			for (auto& C : *List) C.Slot = Slot++;
		return true;
	}
};

struct FFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&,const FFrameAdvance&)> Setup;
	std::string_view GetName() const noexcept override { return "TextureGpu"; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& Graph,const FFrameAdvance& Adv) override { Setup(Graph,Adv); }
};

struct FFixture
{
	FInputs Data;
	FFeature Feature;
	FEngineRuntime Runtime;
	std::unique_ptr<ITextureResidency> Session;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	FTextureFrame Frame;
	FTextureResult Result;
	std::string Error;
	bool Recorded{};
	U64 Waits{}, Writes{}, Reads{};

	bool Start(Test::FCaseContext& Context,U32 Feedback=UINT32_MAX,U32 Probes=1024)
	{
		if (!Data.Build()) return false;
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","TextureGpu"};
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		auto* Gpu = GetService<ITextureGpu>();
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
		Waits = Rhi->GetWaitIdleCount();
		Writes = Rhi->GetBlockingUploadCount();
		Reads = Rhi->GetReadbackCount();
		const auto Slots = static_cast<U32>(Data.Pinned.size()+Data.Parents.size()+Data.Fine.size());
		return Session && Session->Initialize(Data.Sources,Slots,Slots,Probes,Error,Feedback);
	}

	U64 Submit(std::span<const FPageChange> Changes,std::span<const FProbe> Probes={},
		bool Inspect=false,bool Abort=false,const FTexturePasses& Consumer={})
	{
		Recorded = false;
		Feature.Setup = [&](IRDGBuilder& Graph,const FFrameAdvance& Adv)
		{
			Recorded = Session->Record(Graph,Adv.Slot,Changes,Probes,Inspect,Frame,Error,9,Consumer);
			if (Abort) Graph.FailFrame();
		};
		Render->BuildFrame(*Tasks,Tasks->Advance(Tasks->Frame()+1));
		const auto Join = Render->GetLastSubmitTaskHandle();
		if (Join.IsValid()) Tasks->Wait(Join);
		return Render->GetLastFrameReceipt().Epoch;
	}

	bool Consume(const FTextureFrame& Token)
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

void Sampling(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = *F.Data.Sources[0].Directory;
	MAHO_TEST_REQUIRE(Context,D.FirstResidentMip==2 && F.Data.Parents.size()==8);
	// The same odd-width fine tile overlaps four parents.
	std::array<FProbe,4> Quad{};
	for (U32 I=0; I<4; ++I)
		Quad[I] = {0,0,Generation,I&1 ? 0.51f : 0.49f,I&2 ? 0.51f : 0.49f};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(F.Data.Pinned,Quad,true)==1,F.Error);
	const auto First = F.Frame;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(F.Data.Parents,Quad,true)==2 && F.Consume(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.View==9 && R.Snapshot==2 && R.Samples.size()==4 && R.Feedback.size()==5);
	for (U32 I=0; I<4; ++I)
	{
		const auto& L = R.Samples[I].Fine;
		MAHO_TEST_CHECK(Context,L.Mip==1 && L.Page==D.FindPage(0,1,I&1,I>>1)->PageId &&
			L.Requested==D.FindPage(0,0,2,2)->PageId && L.SlotGeneration==Generation);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Consume(First),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Snapshot==1 && R.Samples.size()==4 && R.Feedback.size()==2 &&
		R.Mappings.size()==F.Data.Pinned.size() && !F.Session->Ready(First));
	for (const auto& S : R.Samples) MAHO_TEST_CHECK(Context,S.Fine.Mip==2);

	std::vector<FProbe> Points;
	for (U32 Id=0; Id<2; ++Id)
		for (U32 Layer=0; Layer<2; ++Layer)
			for (float V : {-3.0f,-0.2f,0.0f,0.5f,1.0f,2.125f})
				for (float U : {-2.8f,-1e-8f,0.0f,4.0f/17,0.4f,1.0f,3.7f})
					for (float Lod : {0.0f,0.375f,1.0f})
						Points.push_back({Id,Layer,Generation+Id,U,V,Lod});
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(F.Data.Fine,Points,true)==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Mappings.size()==68 && R.Pool.size()==4ull*R.Width*R.Height &&
		R.Samples.size()==Points.size());
	for (const auto& M : R.Mappings)
	{
		const auto& Page = F.Data.Sources[M.Resource].Directory->Pages[M.Page-1];
		const auto& Data = F.Data.Payloads[M.Resource][M.Page-1];
		const U32 X = M.Slot%R.Columns*R.SlotWidth, Y = M.Slot/R.Columns*R.SlotHeight;
		for (U32 Row=0; Row<Page.PhysicalHeight; ++Row)
			MAHO_TEST_CHECK(Context,!std::memcmp(Data.data()+4*Row*Page.PhysicalWidth,
				R.Pool.data()+4*((Y+Row)*R.Width+X),4*Page.PhysicalWidth));
	}
	for (U32 I=0; I<Points.size(); ++I)
	{
		const auto& P = Points[I];
		const auto& S = R.Samples[I];
		const auto& Source = F.Data.Sources[P.Resource];
		const auto Mip = static_cast<U32>(P.Lod);
		MAHO_TEST_REQUIRE(Context,S.Fine.Mip==Mip && S.Fine.Requested==S.Fine.Page &&
			S.Levels==(P.Lod==0.375f ? 2u : 1u) && S.Count==1);
		if (P.U==-1e-8f && P.Resource==0)
			MAHO_TEST_CHECK(Context,D.Pages[S.Fine.Page-1].TileX==D.Mips[Mip].TilesX-1);
		std::array<double,4> A{},B{};
		MAHO_TEST_REQUIRE(Context,TB::SampleBilinear(*Source.Directory,*Source.Reader,P.Layer,Mip,P.U,P.V,A));
		if (S.Levels==2)
			MAHO_TEST_REQUIRE(Context,TB::SampleBilinear(*Source.Directory,*Source.Reader,P.Layer,Mip+1,P.U,P.V,B));
		for (U32 C=0; C<4; ++C)
			MAHO_TEST_CHECK(Context,std::abs(std::lerp(A[C],B[C],P.Lod-static_cast<float>(Mip))-S.Rgba[C])<3e-6);
	}
	F.Stop(Context);
}

void Feedback(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,2),F.Error);
	std::vector<FProbe> Same(511,{0,0,Generation,0.5f,0.5f});
	Same.back().Layer = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(F.Data.Pinned,Same)==1,F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,!F.Consume(F.Frame) && R.Overflow==2 && R.Attempted==4 &&
		R.Consumed==2 && R.Feedback.empty() && R.Samples.empty() && !F.Session->Ready(F.Frame));
	Same.pop_back();
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({},Same)==2 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Attempted==2 && R.Consumed==2 && R.Feedback.size()==2 && R.Arguments[0]==1);
	for (const auto& Item : R.Feedback)
	{
		MAHO_TEST_CHECK(Context,Item.Generation==Generation && Item.Resource==0);
		if (Item.Slot==UINT32_MAX)
			MAHO_TEST_CHECK(Context,Item.Misses==510 && Item.Requests==510 && !Item.Hits && !Item.SlotGeneration);
		else
			MAHO_TEST_CHECK(Context,!Item.Requests && !Item.Misses && Item.Hits==510 && Item.SlotGeneration==Generation);
	}

	// Resident sampler. Zero, singular, near-integer and huge footprints.
	const float Big = (std::numeric_limits<float>::max)();
	const float Tiny = std::bit_cast<float>(1u);
	const std::array<FProbe,7> Gradients{{
		{1,1,Generation+1,0.5f,0.5f,7,0.5f,0,0,0,0,1,16},
		{1,1,Generation+1,0.5f,0.5f,0,0.5f,0,2,0,0,1,4},
		{1,1,Generation+1,0.5f,0.5f,0,0.5f,0,2,0,0.5f,1,8},
		{1,1,Generation+1,0.5f,0.5f,0,0.5f,Big,0,0,Big,1,16},
		{1,1,Generation+1,0.5f,0.5f,0,0.5f,0,2.001f,0,0.5f,1,8},
		{1,1,Generation+1,0.5f,0.5f,150,0.5f,0,Tiny,0,0,1,2},
		{1,1,Generation+1,0.5f,0.5f,148,0.5f,0,Tiny,0,std::bit_cast<float>(4u),1,8}}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({},Gradients)==3 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Samples.size()==7 && R.Pool.empty() && R.Mappings.empty());
	MAHO_TEST_CHECK(Context,R.Samples[0].Lod==0 && R.Samples[0].Count==1 && R.Samples[0].Passed);
	MAHO_TEST_CHECK(Context,R.Samples[1].Lod==0 && R.Samples[1].Count==4);
	MAHO_TEST_CHECK(Context,R.Samples[2].Lod==0 && R.Samples[2].Count==4);
	MAHO_TEST_CHECK(Context,R.Samples[3].Lod==1 && R.Samples[3].Count==2);
	MAHO_TEST_CHECK(Context,R.Samples[4].Count==5);
	MAHO_TEST_CHECK(Context,R.Samples[5].Lod==1 && R.Samples[5].Count==2);
	MAHO_TEST_CHECK(Context,R.Samples[6].Lod==0 && R.Samples[6].Count==4);
	for (const auto& S : R.Samples)
		for (float V : S.Rgba) MAHO_TEST_CHECK(Context,std::isfinite(V) && V>=0 && V<=1);
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,UINT32_MAX,0),F.Error);
	auto& Roots = F.Data.Pinned;
	MAHO_TEST_CHECK(Context,F.Submit(std::span(Roots).subspan(1))==0 && !F.Recorded);
	MAHO_TEST_CHECK(Context,F.Submit(Roots,{},false,true)==0 && F.Recorded && !F.Session->Ready(F.Frame));
	MAHO_TEST_CHECK(Context,F.Submit(Roots,{},false,false,[](IRDGBuilder&,const FTextureFrame&){ return false; })==0);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Roots)==1 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Frame.ReadbackBytes==76 && F.Result.Arguments[0]==0 && F.Result.Feedback.empty());
	MAHO_TEST_CHECK(Context,F.Submit(Roots)==0 && !F.Recorded);
	std::array<FPageChange,1> Page{F.Data.Parents.front()};
	FBytes Wrong(Page[0].Data.size());
	Wrong[0] = std::byte{1};
	const auto Good = Page[0].Data;
	Page[0].Data = Wrong;
	MAHO_TEST_CHECK(Context,F.Submit(Page)==0 && !F.Recorded);
	Page[0].Data = Good;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Page)==2 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Submit(Page)==0 && !F.Recorded);
	Page[0].Data = {};
	++Page[0].SlotGeneration;
	MAHO_TEST_CHECK(Context,F.Submit(Page)==0 && !F.Recorded);
	--Page[0].SlotGeneration;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Page)==3 && F.Consume(F.Frame),F.Error);
	Page[0].Data = Good;
	MAHO_TEST_CHECK(Context,F.Submit(Page)==0 && !F.Recorded);
	++Page[0].SlotGeneration;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Page)==4 && F.Consume(F.Frame),F.Error);

	// A non-diagnostic consumer produces requests even with MaxProbes=0.
	std::vector<U32> Spirv;
	FProgramKey Key;
	MAHO_TEST_REQUIRE_MSG(Context,GetShaderProgramLibrary()->AcquireProgramForDevice(
		FProgramId::FromName(FTexturePrefetch::Program),EShaderStageType::Compute,{},Spirv,&Key,&F.Error),F.Error);
	const auto Pipe = F.Render->GetOrCreateComputePipeline(FTexturePrefetch::Describe(Spirv));
	MAHO_TEST_REQUIRE(Context,Pipe.IsValid());
	const std::array<FProbe,3> Input{{
		{0,0,Generation-1,0.5f,0.5f},
		{0,0,Generation,0.5f,0.5f},
		{0,0,Generation,0.5f,0.5f}}};
	const FRHIBufferDesc Desc{sizeof(Input),ERHIBufferUsage::Storage,ERHIMemoryUsage::CpuToGpu,"FutureView"};
	const auto Buffer = F.Rhi->CreateBuffer(Desc);
	MAHO_TEST_REQUIRE(Context,Buffer.IsValid() && F.Rhi->UploadBuffer(Buffer,std::as_bytes(std::span(Input))));
	U32 First = 1;
	const auto Prefetch = [&](IRDGBuilder& Graph,const FTextureFrame& State)
	{
		const auto H = Graph.ImportExternalBuffer(Desc.DebugName,Buffer,Desc,ERHIBufferState::ShaderRead);
		return FTexturePrefetch::Add(Graph,State,Pipe,H,First,2);
	};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({}, {},false,false,Prefetch)==5 && F.Consume(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Result.Feedback.size()==2 && F.Result.Samples.empty() && F.Result.Pool.empty());
	for (const auto& Item : F.Result.Feedback)
		MAHO_TEST_CHECK(Context,Item.Hits==2 || Item.Misses==2);
	First = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({}, {},false,false,Prefetch)==6,F.Error);
	MAHO_TEST_CHECK(Context,!F.Consume(F.Frame) && F.Result.Fault==13 && F.Result.Feedback.empty());
	F.Rhi->DestroyBuffer(Buffer);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("TextureGpu.Sampling",Sampling)
MAHO_TEST_CASE("TextureGpu.Feedback",Feedback)
MAHO_TEST_CASE("TextureGpu.Submission",Submission)
