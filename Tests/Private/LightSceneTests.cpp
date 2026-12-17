/// Persistent light table on the real graphics queue. Capture every
/// allocated word, including holes, independently of the tiled consumer.
#include "VertexFactoryDevice.h"
#include <GpuScene/ILightScene.h>

#include <numbers>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::PageStreaming;
using namespace Maho::Test::PlayerProcess;

constexpr U64 KWorld = (5ull<<32)+3;
constexpr U64 KKey = (8ull<<32)+11;
constexpr U64 KBytes = (KLightWords+1)*4;
enum class ETrial { Normal, Reject, Stale, WrongSlot, Duplicate };

struct FSample
{
	FLightFrame Frame;
	FTransferTicket Ticket;
};

struct FFixture
{
	FEngineRuntime Runtime;
	Test::VertexDevice::FFeature Feature;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	std::unique_ptr<IScene> Scene;
	std::unique_ptr<ILightScene> Lights;
	FPageTransferRing Ring;
	std::string Error;
	FSample Sample;
	std::vector<U32> Words;
	bool Recorded{};
	U64 Waits{}, BlockingUploads{}, BlockingReads{};

	bool Start(Test::FCaseContext& Context,U32 Capacity)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GpuScene"};
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		auto* Gpu = GetService<IGpuScene>();
		Tasks = Runtime.GetTaskSystem();
		Rhi = GetRHI();
		Render = GetRenderService();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		const auto Path = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!GetRenderGraphPlan() || !Gpu || !Render || !Rhi || !Tasks || !Pool || !Library ||
			!Library->LoadLibraryFromFile(WideToUtf8(Path.wstring()),KShaderRevision,&Error) ||
			!Rhi->InitializeForPlatform(2,Pool->GetParallelSlotCount()) || !Rhi->IsHeadless() ||
			!Render->Initialize(*Pool,2) || !Render->RegisterFeature(&Feature)) return false;
		Waits = Rhi->GetWaitIdleCount();
		BlockingUploads = Rhi->GetBlockingUploadCount();
		BlockingReads = Rhi->GetReadbackCount();
		Scene = Gpu->CreateScene();
		Lights = Gpu->CreateLightScene();
		Words.resize(Capacity*KLightWords);
		return Scene && Lights && Scene->Initialize({},1,0,Error) && Lights->Initialize(Capacity,Error) &&
			Ring.Initialize(*Rhi,ETransfer::Readback,{2,1,Words.size()*4});
	}

	U64 Submit(const std::vector<FLight>& Source,ETrial Trial=ETrial::Normal,U64 Session=KWorld)
	{
		Recorded = false;
		Sample = {};
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			FSceneFrame S;
			if (!Scene->Record(G,Adv.Slot,{Session,true,{}},S,Error)) return;
			if (Trial==ETrial::Stale) ++S.Snapshot;
			const auto Slot = Trial==ETrial::WrongSlot ? 1-Adv.Slot : Adv.Slot;
			auto& Frame = Sample.Frame;
			if (!Lights->Record(G,Slot,S,Source,Frame,Error)) return;
			if (Trial==ETrial::Duplicate)
			{
				FLightFrame Other;
				Recorded = Lights->Record(G,Slot,S,Source,Other,Error);
				return;
			}
			auto& Ticket = Sample.Ticket;
			U64 Offset{};
			const auto Table = Frame.Table;
			if (!Ring.Open(Slot,Ticket) || !Ring.Capture(Ticket,G,{Table},4*Words.size(),Offset) ||
				!Ring.Record(Ticket,G) ||
				!G.AddPass("LightTest.Restore",[Table](IRDGPassBuilder& P)->FRDGExecuteFn
				{
					P.ReadBuffer(Table);
					return [](const FRDGPassContext&){};
				}).IsValid())
			{
				G.FailFrame();
				return;
			}
			Recorded = true;
			if (Trial==ETrial::Reject) G.FailFrame();
		};
		const auto A = ScenePlan(true,false,false);
		const auto B = LightScenePlan(static_cast<U32>(Words.size()/KLightWords));
		const FRDGPlan Plan{A.Buffers+B.Buffers+1,0,A.Passes+B.Passes+2};
		GetRenderGraphPlan()->BuildPlannedFrame(*Tasks,Tasks->Advance(Tasks->Frame()+1),Plan);
		const auto Task = Render->GetLastSubmitTaskHandle();
		if (Task.IsValid()) Tasks->Wait(Task);
		return Render->GetLastFrameReceipt().Epoch;
	}

	bool Drain() const
	{
		const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(15);
		do
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Rhi->IsFrameEpochComplete(Rhi->GetCurrentFrameEpoch())) return true;
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now()<End);
		return false;
	}

	bool Read(const FSample& S)
	{
		return Drain() && Ring.Ready(S.Ticket) &&
			Ring.Read(S.Ticket,std::as_writable_bytes(std::span(Words))) && Ring.Retire(S.Ticket);
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Ring.Close() && Lights->Close() && Scene->Close());
		Lights.reset();
		Scene.reset();
		MAHO_TEST_CHECK(Context,Rhi->GetWaitIdleCount()==Waits && Rhi->GetBlockingUploadCount()==BlockingUploads &&
			Rhi->GetReadbackCount()==BlockingReads);
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,!Rhi->GetLiveResourceCount());
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,!Rhi->GetLastReclaimedLeakCount() && !Rhi->GetValidationErrorCount() &&
			!Rhi->GetValidationWarningCount());
	}
};

FLight Point(U64 Id)
{
	FLight L;
	L.Id = Id;
	L.LightType = 1;
	L.Position = {0,2,3};
	L.Radius = 0.01f;
	L.Intensity = 20;
	return L;
}

bool Clear(std::span<const U32> Words)
{
	return std::all_of(Words.begin(),Words.end(),[](U32 V){return !V;});
}

float Value(U32 Word) { return std::bit_cast<float>(Word); }

void Publication(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,68),F.Error);
	const auto& R = F.Sample.Frame;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({})==1 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,R.Revision==1 && !R.HighWater && !R.Live && !R.UploadedBytes && Clear(F.Words));
	std::vector<FLight> V;
	for (U32 I=0; I<67; ++I) V.push_back(Point(KKey+I));
	V[0].LightType = 0;
	V[0].Direction = {0,7,0};
	V[0].CastShadow = true;
	V[1].SourceRadiusMeters = 2.5f;
	V[1].VolumetricScatteringIntensity = 0;
	for (U32 I=2; I<10; ++I) V[I].IntensityUnitAuthored = true;
	V[2].IntensityUnit = 1;
	V[3].IntensityUnit = 2;
	V[4].IntensityUnit = 3;
	V[4].Intensity = -2;
	V[5].IntensityUnit = 3;
	V[5].Intensity = 0;
	V[6].IntensityUnit = 4;
	V[7].LightType = 2;
	V[7].Direction = {3,4,0};
	V[7].InnerConeDegrees = V[7].OuterConeDegrees = 60;
	V[8].LightType = 3;
	V[9].LightType = 4;
	V[10].LightType = 2;
	V[10].Direction = {0x1p-110f,0,0};
	V[10].OuterConeDegrees = 0.0001f;
	V[11].LightType = 2;
	V[11].Direction = {0,0,-0x1p100f};
	V[11].OuterConeDegrees = 89.999f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V)==2 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,R.Snapshot==2 && R.Session==KWorld && R.Revision==2 && R.Live==67 &&
		R.HighWater==67 && R.Writes.size()==67 && R.UploadedBytes==67*KBytes);
	const auto Row = [&](U32 Slot){return F.Words.data()+Slot*KLightWords;};
	for (U32 I=0; I<67; ++I)
	{
		const auto* B = Row(I);
		MAHO_TEST_CHECK(Context,B[1]==V[I].LightType && B[2]==V[I].IntensityUnit &&
			B[4]==11+I && B[5]==8 && B[6]==1 && !B[7] && B[8]==2 && !B[9] &&
			B[10]==KLightVersion && B[11]==I && Value(B[13])==2 && Value(B[15])==0.01f &&
			Value(B[23])==V[I].Intensity && !B[35]);
	}
	MAHO_TEST_CHECK(Context,Row(0)[0]==11 && Row(0)[3]==4 && Value(Row(0)[17])==7 &&
		Value(Row(0)[29])==1 && Value(Row(0)[32])==20);
	MAHO_TEST_CHECK(Context,Row(1)[0]==9 && Value(Row(1)[19])==2.5f && !Row(1)[26] &&
		std::abs(Value(Row(1)[32])-5/std::numbers::pi)<1e-6);
	MAHO_TEST_CHECK(Context,Row(2)[0]==13 && Value(Row(2)[32])==20 && Value(Row(3)[32])==20 &&
		Value(Row(4)[32])==0.25f && Value(Row(5)[32])==1);
	MAHO_TEST_CHECK(Context,Row(6)[0]==5 && !Row(6)[32] && Row(9)[0]==5 && !Row(9)[32]);
	const auto* S = Row(7);
	MAHO_TEST_CHECK(Context,Value(S[27])==0.5f && S[27]==S[31] && Value(S[28])==0.6f && Value(S[29])==0.8f &&
		std::abs(Value(S[32])-20/std::numbers::pi)<1e-6 && S[33]==S[34] &&
		std::abs(Value(S[33])-std::sqrt(0.75))<1e-6 && Row(8)[32]==Row(1)[32]);
	MAHO_TEST_CHECK(Context,Value(Row(10)[28])==1 && Value(Row(10)[33])>0 &&
		Value(Row(10)[32])>1e12f && Value(Row(11)[30])==-1 && Value(Row(11)[27])>0);
	auto Before = F.Words;
	std::reverse(V.begin(),V.end());
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V)==3 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,R.Revision==2 && R.Writes.empty() && !R.UploadedBytes && F.Words==Before);
	V.front().Position.X = 17;
	V.front().CastShadow = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V)==4 && F.Read(F.Sample),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Revision==3 && R.UploadedBytes==KBytes && R.Writes.size()==1 &&
		R.Writes.front().Slot==66 && R.Writes.front().Generation==1);
	Before[66*KLightWords] |= 2;
	Before[66*KLightWords+8] = 3;
	Before[66*KLightWords+12] = std::bit_cast<U32>(17.f);
	MAHO_TEST_CHECK(Context,F.Words==Before);
	F.Stop(Context);
}

void Validation(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,1),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Lights->Close());
	for (U32 Capacity : {0u,UINT32_MAX})
	{
		MAHO_TEST_CHECK(Context,!F.Lights->Initialize(Capacity,F.Error) && !F.Error.empty());
		MAHO_TEST_REQUIRE(Context,F.Lights->Close());
	}
	MAHO_TEST_REQUIRE(Context,F.Lights->Initialize(1,F.Error));
	const auto Bad = [&](FLight V)
	{
		MAHO_TEST_CHECK(Context,!F.Submit({V}) && !F.Recorded && !F.Error.empty());
	};
	const auto A = Point(KKey);
	Bad(Point(0));
	auto L = A;
	L.Radius = 0;
	Bad(L);
	L = A;
	L.SourceRadiusMeters = -1;
	Bad(L);
	L = A;
	L.Position.Y = (std::numeric_limits<float>::infinity)();
	Bad(L);
	L = A;
	L.Intensity = -1;
	Bad(L);
	L = A;
	L.IntensityUnit = 3;
	Bad(L);
	L.IntensityUnitAuthored = true;
	L.IntensityUnit = 5;
	Bad(L);
	L = A;
	L.LightType = 5;
	Bad(L);
	L.LightType = 2;
	L.OuterConeDegrees = 90;
	Bad(L);
	L.OuterConeDegrees = 5;
	L.InnerConeDegrees = 6;
	Bad(L);
	L.InnerConeDegrees = 0;
	L.Direction = {};
	Bad(L);
	L = A;
	L.Color.Z = (std::numeric_limits<float>::quiet_NaN)();
	Bad(L);
	MAHO_TEST_CHECK(Context,!F.Submit({A,Point(KKey+1)}) && !F.Recorded);
	for (auto Trial : {ETrial::Stale,ETrial::WrongSlot,ETrial::Duplicate})
		MAHO_TEST_CHECK(Context,!F.Submit({A},Trial) && !F.Recorded && !F.Error.empty());

	L = A;
	L.IntensityUnitAuthored = true;
	L.IntensityUnit = 3;
	L.Intensity = 128;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({L})==1 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,F.Sample.Frame.Revision==1 && F.Words[0]==5 && !F.Words[32] && Value(F.Words[23])==128);
	L.Intensity = -200;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({L})==2 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,F.Sample.Frame.Revision==2 && F.Words[0]==5 && !F.Words[32] && Value(F.Words[23])==-200);
	// A full table cannot transfer one slot to a new owner before its
	// removal has completed, even across a session change.
	MAHO_TEST_CHECK(Context,!F.Submit({Point(KKey+1)}) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit({L},ETrial::Normal,KWorld+1) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({L})==3 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,F.Sample.Frame.Revision==2 && F.Sample.Frame.Snapshot==3 && !F.Sample.Frame.UploadedBytes);
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,2),F.Error);
	auto A = Point(KKey);
	const auto B = Point(KKey+1);
	const auto& R = F.Sample.Frame;
	MAHO_TEST_CHECK(Context,!F.Submit({A,A}) && !F.Recorded && !F.Error.empty());
	MAHO_TEST_CHECK(Context,!F.Submit({A},ETrial::Reject) && F.Recorded);
	const auto Rejected = F.Sample;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({A})==1,F.Error);
	const auto First = F.Sample;
	MAHO_TEST_CHECK(Context,R.Snapshot==1 && R.Revision==1 && R.UploadedBytes==KBytes && !F.Lights->Close());
	A.Position.Z = 8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({A})==2 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,Value(F.Words[14])==8 && F.Words[8]==2);
	MAHO_TEST_REQUIRE(Context,F.Read(First));
	MAHO_TEST_CHECK(Context,Value(F.Words[14])==3 && F.Words[8]==1 && !F.Ring.Ready(Rejected.Ticket) &&
		!F.Ring.Ready(First.Ticket));
	MAHO_TEST_CHECK(Context,!F.Submit({},ETrial::Reject) && F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({A})==3 && F.Read(F.Sample),F.Error);
	MAHO_TEST_CHECK(Context,R.Snapshot==3 && R.Revision==2 && R.Writes.empty() && Value(F.Words[14])==8);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({})==4,F.Error);
	const auto Removed = F.Sample;
	MAHO_TEST_REQUIRE(Context,R.Writes.size()==1 && R.Writes.front().Removed && R.Retiring==1 && R.Live==0);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({B})==5,F.Error);
	MAHO_TEST_REQUIRE(Context,R.Writes.size()==1 && R.Writes.front().Slot==1 && !R.Reused && R.Retiring==1);
	MAHO_TEST_REQUIRE(Context,F.Read(F.Sample));
	MAHO_TEST_CHECK(Context,Clear(std::span(F.Words).first(KLightWords)) && F.Words[KLightWords+4]==12);
	MAHO_TEST_REQUIRE(Context,F.Read(Removed));
	MAHO_TEST_CHECK(Context,Clear(F.Words));
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({B},ETrial::Normal,KWorld+1)==6 && F.Read(F.Sample),F.Error);
	MAHO_TEST_REQUIRE(Context,R.Writes.size()==2 && R.Writes[0].Removed && R.Writes[0].Slot==1 &&
		R.Writes[1].Slot==0 && R.Writes[1].Generation==2 && R.Writes[1].LastUse==4 &&
		R.Writes[1].RetiredAt>=4 && R.Reused==1 && R.Retiring==1 && R.Revision==5 && R.Session==KWorld+1);
	MAHO_TEST_CHECK(Context,F.Words[4]==12 && F.Words[6]==2 && F.Words[8]==5 &&
		Clear(std::span(F.Words).subspan(KLightWords)));
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("LightScene.Publication",Publication)
MAHO_TEST_CASE("LightScene.Validation",Validation)
MAHO_TEST_CASE("LightScene.Submission",Submission)
