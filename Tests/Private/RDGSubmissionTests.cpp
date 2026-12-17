/// Real off-screen submissions, including negative recording and setup paths.
#include "TestFramework.h"
#include <Render/IRender.h>
#include <Render/FrameUpload.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <thread>
#include "Shaders/KRDGSubmissionSpirv.h"

namespace
{
using namespace Maho;
using U32 = std::uint32_t;
using TS = ERHITextureState;
using BS = ERHIBufferState;
constexpr std::size_t KSlots = 3;

struct FFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&, const FFrameAdvance&)> Setup;

	std::string_view GetName() const noexcept override { return "RDGSubmission"; }
	bool InitializeResources(IRenderService&, IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& Graph, const FFrameAdvance& Adv) override { Setup(Graph, Adv); }
};

struct FFixture
{
	FFeature Feature;
	FEngineRuntime Runtime;
	FTaskSystem* Tasks{};
	IRenderService* Render{};
	IRHI* Rhi{};

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 3;
		Config.FramesInFlight = KSlots;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render"};
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		Tasks = Runtime.GetTaskSystem();
		Render = GetRenderService();
		Rhi = GetRHI();
		auto* Pool = Runtime.GetWorkerPool();
		return Tasks && Render && Rhi && Pool &&
			Rhi->InitializeForPlatform(KSlots, Pool->GetParallelSlotCount()) && Rhi->IsHeadless() &&
			Render->Initialize(*Pool,KSlots) && Render->RegisterFeature(&Feature);
	}

	FRHIFrameReceipt Frame()
	{
		Render->BuildFrame(*Tasks, Tasks->Advance(Tasks->Frame()+1));
		auto Join = Render->GetLastSubmitTaskHandle();
		if (Join.IsValid()) Tasks->Wait(Join);
		return Render->GetLastFrameReceipt();
	}

	bool Poll(std::uint64_t Epoch)
	{
		using Clock = std::chrono::steady_clock;
		const auto Deadline = Clock::now() + std::chrono::seconds(10);
		while (Clock::now() < Deadline)
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Rhi->IsFrameEpochComplete(Epoch)) return true;
			std::this_thread::yield();
		}
		return false;
	}

	void Stop(Test::FCaseContext& Context)
	{
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi->GetLiveResourceCount() == 0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,Rhi->GetLastReclaimedLeakCount() == 0);
		MAHO_TEST_CHECK(Context,Rhi->GetValidationErrorCount() == 0 && Rhi->GetValidationWarningCount() == 0);
	}
};

void Image(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context,F.Start(Context));
	constexpr U32 W = 37, H = 19;
	FRHITextureDesc ImageDesc;
	ImageDesc.Width = W;
	ImageDesc.Height = H;
	ImageDesc.Format = ERHIFormat::R32_UInt;
	ImageDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::TransferSrc;
	const auto Page = F.Rhi->CreateTexture(ImageDesc);
	FRHIComputePipelineDesc Desc;
	Desc.ComputeSpirv = KRDGSubmissionSpirv;
	Desc.PushConstantBytes = sizeof(U32);
	Desc.StorageImageBindingCount = 1;
	const auto Compute = F.Rhi->CreateComputePipeline(Desc);
	MAHO_TEST_REQUIRE(Context,Page.IsValid() && Compute.IsValid());
	const FRHIBufferDesc OutDesc{W*H*sizeof(U32),ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,{}};
	std::array<FRHIBufferHandle,KSlots> Output;
	for (auto& Out : Output)
	{
		Out = F.Rhi->CreateBuffer(OutDesc);
		MAHO_TEST_REQUIRE(Context,Out.IsValid());
	}

	const auto Waits = F.Rhi->GetWaitIdleCount();
	const auto Reads = F.Rhi->GetReadbackCount();
	TS Initial = TS::Undefined;
	std::uint64_t Published = 0;
	F.Feature.Setup = [&](IRDGBuilder& Graph, const FFrameAdvance& Adv)
	{
		const auto A = Graph.ImportExternalTexture("page",Page,ImageDesc,Initial);
		const auto Out = Graph.ImportExternalBuffer("copy",Output[Adv.Slot],OutDesc,BS::TransferDst);
		auto Dispatch = [&](FRDGTextureHandle Target, U32 Seed)
		{
			Graph.AddPass("Page.Update",[=](IRDGPassBuilder& Pass)
			{
				Pass.WriteTexture(Target,TS::StorageWrite);
				return [=](const FRDGPassContext& C)
				{
					auto& L = C.CommandList;
					L.BindComputePipeline(Compute);
					L.BindStorageTexture(0,C.GetRHITexture(Target));
					L.PushComputeConstants(Compute,0,sizeof(Seed),&Seed);
					L.Dispatch((W+7)/8,(H+7)/8);
				};
			});
		};
		Dispatch(A,static_cast<U32>(Adv.Frame)*1000u);
		const auto B = Graph.ImportExternalTexture("alias",Page,ImageDesc,Initial);
		MAHO_TEST_CHECK(Context,A == B);
		Dispatch(B,0u);
		Graph.AddPass("Page.Read",[=](IRDGPassBuilder& Pass)
		{
			Pass.ReadTexture(B,TS::TransferSrc);
			Pass.WriteBuffer(Out,BS::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.CopyTextureToBuffer(C.GetRHITexture(B),C.GetRHIBuffer(Out));
			};
		});
		Graph.OnFrameSubmitted([&](const FRHIFrameReceipt& Receipt)
		{
			if (Receipt.Epoch)
			{
				Initial = TS::TransferSrc;
				Published = Receipt.Epoch;
			}
		});
	};

	for (U32 Round=0; Round<3; ++Round)
	{
		for (U32 I=0; I<KSlots; ++I)
		{
			const auto Receipt = F.Frame();
			MAHO_TEST_REQUIRE(Context,Receipt.Epoch == Round*KSlots+I+1 && Published == Receipt.Epoch);
			MAHO_TEST_CHECK(Context,Receipt.Slot == F.Tasks->Slot() &&
				Receipt.DeviceGeneration == F.Rhi->GetDeviceGeneration());
		}
		MAHO_TEST_REQUIRE(Context,F.Poll(Published));
		for (U32 I=0; I<KSlots; ++I)
		{
			std::array<U32,W*H> Pixels{};
			MAHO_TEST_REQUIRE(Context,F.Rhi->ReadbackBuffer(Output[(I+1)%KSlots],
				std::as_writable_bytes(std::span(Pixels))));
			const U32 Seed = static_cast<U32>(Round*KSlots+I+1)*1000;
			for (U32 P=0; P<W*H; ++P)
				MAHO_TEST_REQUIRE(Context,Pixels[P] == (Seed+P)*13+7);
		}
	}
	MAHO_TEST_CHECK(Context,F.Rhi->GetWaitIdleCount() == Waits && F.Rhi->GetReadbackCount() == Reads);
	for (auto Out : Output) F.Rhi->DestroyBuffer(Out);
	F.Rhi->DestroyTexture(Page);
	F.Rhi->DestroyComputePipeline(Compute);
	F.Stop(Context);
}

void Capacity(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context,F.Start(Context));
	auto* Planner = GetRenderGraphPlan();
	MAHO_TEST_REQUIRE(Context,Planner);
	auto Build = [&](FRDGPlan Plan)
	{
		Planner->BuildPlannedFrame(*F.Tasks,F.Tasks->Advance(F.Tasks->Frame()+1),Plan);
		const auto Join = F.Render->GetLastSubmitTaskHandle();
		if (Join.IsValid()) F.Tasks->Wait(Join);
		return F.Render->GetLastFrameReceipt();
	};

	// Fill two resource granules and exceed the pass granule on every cold slot. The second
	// visit must reuse physical objects while rejecting logical handles from the previous graph.
	constexpr U32 N = 64;
	const FRHIBufferDesc Desc{16,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,{}};
	const FRHITextureDesc ImageDesc{};
	const auto External = F.Rhi->CreateBuffer(Desc);
	const auto Target = F.Rhi->CreateTexture(ImageDesc);
	MAHO_TEST_REQUIRE(Context,External.IsValid() && Target.IsValid());
	struct FSample
	{
		FRDGTextureHandle Texture;
		FRDGBufferHandle Buffer;
		FRHITextureHandle PhysicalTexture;
		FRHIBufferHandle PhysicalBuffer;
	};
	std::array<FSample,KSlots> Samples{};
	U32 Visits = 0;
	bool Mixed = false;
	F.Feature.Setup = [&](IRDGBuilder& Graph, const FFrameAdvance& Adv)
	{
		++Visits;
		auto& Sample = Samples[Adv.Slot];
		MAHO_TEST_CHECK(Context,Graph.GetTextureFormat(Sample.Texture) == ERHIFormat::Unknown);
		MAHO_TEST_CHECK(Context,Graph.GetBufferSize(Sample.Buffer) == 0);
		FRDGBufferHandle Last;
		const U32 Seed = static_cast<U32>(Adv.Frame);
		for (U32 I=0; I<N; ++I)
		{
			FRDGTextureHandle T;
			FRDGBufferHandle B;
			if (Mixed && I == N-1)
			{
				T = Graph.ImportExternalTexture("target",Target,ImageDesc,TS::Undefined);
				B = Graph.ImportExternalBuffer("output",External,Desc,BS::TransferDst);
				MAHO_TEST_CHECK(Context,T == Graph.ImportExternalTexture("alias",Target,ImageDesc,TS::Undefined));
				MAHO_TEST_CHECK(Context,B == Graph.ImportExternalBuffer("alias",External,Desc,BS::TransferDst));
			}
			else
			{
				auto D = Desc;
				if (Mixed && I == 0) D.SizeBytes *= 2;
				B = Graph.CreateTransientBuffer(D);
				if (Mixed && I == N-2)
				{
					if (!F.Render->HasRenderTarget("late"))
						MAHO_TEST_CHECK(Context,F.Render->CreateOrResizeRenderTarget("late",ImageDesc));
					T = Graph.ImportRenderTarget("late");
				}
				else if (Mixed && I == N-3) T = Graph.ImportRenderTarget("early");
				else T = Graph.CreateTransientTexture(ImageDesc);
			}
			MAHO_TEST_CHECK(Context,T.IsValid() && B.IsValid() && T.Index < N && B.Index < N);
			if (I == 0)
			{
				Sample.Texture = T;
				Sample.Buffer = B;
			}
			Last = B;
			Graph.AddPass("Capacity.Write",[=,&Sample](IRDGPassBuilder& Pass)
			{
				Pass.WriteTexture(T,TS::ColorAttachment);
				Pass.WriteBuffer(B,BS::TransferDst);
				return [=,&Sample](const FRDGPassContext& C)
				{
					if (I == 0)
					{
						Sample.PhysicalTexture = C.GetRHITexture(T);
						Sample.PhysicalBuffer = C.GetRHIBuffer(B);
					}
					C.CommandList.FillBuffer(C.GetRHIBuffer(B),0,16,I);
				};
			});
		}
		Graph.AddPass("Capacity.Overwrite",[=](IRDGPassBuilder& Pass)
		{
			Pass.WriteBuffer(Last,BS::TransferDst);
			return [=](const FRDGPassContext& C) { C.CommandList.FillBuffer(C.GetRHIBuffer(Last),0,16,Seed); };
		});
	};

	for (U32 Round=0; Round<3; ++Round)
	{
		Mixed = Round == 2;
		if (Mixed) MAHO_TEST_REQUIRE(Context,F.Render->CreateOrResizeRenderTarget("early",ImageDesc));
		const auto Previous = Samples;
		for (U32 I=0; I<KSlots; ++I)
		{
			const auto Receipt = Build({N,N-F.Render->GetRenderTargetCount(),N+1});
			MAHO_TEST_REQUIRE(Context,Receipt.Epoch == Round*KSlots+I+1 && F.Poll(Receipt.Epoch));
			const auto& Current = Samples[Receipt.Slot];
			MAHO_TEST_CHECK(Context,Current.PhysicalTexture.IsValid() && Current.PhysicalBuffer.IsValid());
			if (Round == 1)
			{
				const auto& Old = Previous[Receipt.Slot];
				MAHO_TEST_CHECK(Context,Current.PhysicalTexture == Old.PhysicalTexture);
				MAHO_TEST_CHECK(Context,Current.PhysicalBuffer == Old.PhysicalBuffer);
				MAHO_TEST_CHECK(Context,Current.Texture != Old.Texture && Current.Buffer != Old.Buffer);
			}
			if (Mixed)
			{
				std::array<U32,4> Output{};
				MAHO_TEST_REQUIRE(Context,F.Rhi->ReadbackBuffer(External,std::as_writable_bytes(std::span(Output))));
				for (auto Value : Output) MAHO_TEST_CHECK(Context,Value == F.Tasks->Frame());
			}
		}
	}

	// Reject the whole forecast before setup, including overflows in named and present additions.
	const auto Epoch = F.Rhi->GetCurrentFrameEpoch();
	for (auto Plan : {FRDGPlan{UINT64_MAX,0,0},FRDGPlan{0,UINT32_MAX,0},FRDGPlan{0,0,UINT32_MAX}})
	{
		const auto Receipt = Build(Plan);
		MAHO_TEST_CHECK(Context,!Receipt.Epoch && !Receipt.DeviceGeneration && !F.Render->GetLastSubmitTaskHandle().IsValid());
		MAHO_TEST_CHECK(Context,Visits == 3*KSlots && F.Rhi->GetCurrentFrameEpoch() == Epoch);
	}

	// An underestimated graph is never replayed. Roll back observers in reverse order and
	// grow each refused slot only at its next boundary, including via the original entry point.
	U32 Sequence = 0;
	F.Feature.Setup = [&](IRDGBuilder& Graph,const FFrameAdvance&)
	{
		for (U32 I : {1u,2u})
			Graph.OnFrameSubmitted([&,I](const FRHIFrameReceipt&){ Sequence = Sequence*10+I; });
		for (U32 I=0; I<=N; ++I) (void)Graph.CreateTransientBuffer(Desc);
	};
	for (U32 I=0; I<KSlots; ++I)
	{
		Sequence = 0;
		MAHO_TEST_CHECK(Context,!Build({1,0,0}).Epoch && Sequence == 21);
		MAHO_TEST_CHECK(Context,F.Rhi->GetCurrentFrameEpoch() == Epoch);
	}
	for (U32 I=0; I<KSlots; ++I)
	{
		Sequence = 0;
		MAHO_TEST_CHECK(Context,F.Frame().Epoch == Epoch + I + 1 && Sequence == 12);
	}
	MAHO_TEST_REQUIRE(Context,F.Poll(Epoch+KSlots));
	F.Rhi->DestroyBuffer(External);
	F.Rhi->DestroyTexture(Target);
	F.Stop(Context);
}

void Refusal(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context,F.Start(Context));
	const FRHIBufferDesc Desc{16,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,{}};
	const auto Data = F.Rhi->CreateBuffer(Desc);
	MAHO_TEST_REQUIRE(Context,Data.IsValid());
	FRHITextureDesc ImageDesc{};
	ImageDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
	MAHO_TEST_REQUIRE(Context,F.Render->CreateOrResizeRenderTarget("named",ImageDesc));
	const FRHIBufferDesc UploadDesc{16,ERHIBufferUsage::TransferSrc,ERHIMemoryUsage::CpuToGpu,{}};
	std::vector<FRHIBufferHandle> Pool;
	FRDGBufferHandle Last;
	U32 Sequence = 0;
	U32 Fault = 0;
	F.Feature.Setup = [&](IRDGBuilder& Graph,const FFrameAdvance& Adv)
	{
		for (U32 I : {1u,2u})
			Graph.OnFrameSubmitted([&,I](const FRHIFrameReceipt&){ Sequence = Sequence*10+I; });
		if (Fault == 0) return; // legal empty graph
		const auto Target = F.Render->GetRenderTargetTexture("named",Adv.Slot);
		const auto First = AcquireFrameUpload(*F.Rhi,Pool,0,Adv.Slot,0,UploadDesc);
		const auto Late = AcquireFrameUpload(*F.Rhi,Pool,0,Adv.Slot,4,UploadDesc);
		MAHO_TEST_CHECK(Context,First.IsValid() && Late.IsValid() && First != Late);
		MAHO_TEST_CHECK(Context,Pool[Adv.Slot] == First && Pool[4*KSlots + Adv.Slot] == Late);
		MAHO_TEST_CHECK(Context,First == AcquireFrameUpload(*F.Rhi,Pool,0,Adv.Slot,0,UploadDesc));
		MAHO_TEST_CHECK(Context,!AcquireFrameUpload(*F.Rhi,Pool,0,KSlots,0,UploadDesc).IsValid());
		MAHO_TEST_CHECK(Context,!AcquireFrameUpload(*F.Rhi,Pool,0,Adv.Slot,SIZE_MAX,UploadDesc).IsValid());
		const auto Buffer = Graph.ImportExternalBuffer("buffer",Data,Desc,BS::TransferDst);
		MAHO_TEST_CHECK(Context,Graph.ImportExternalBuffer("alias",Data,Desc,BS::TransferDst) == Buffer);
		const auto Previous = Last;
		Last = Buffer;
		Graph.AddPass("Fill",[=](IRDGPassBuilder& Pass)
		{
			Pass.WriteBuffer(Buffer,BS::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.FillBuffer(C.GetRHIBuffer(Buffer),0,16,Fault);
			};
		});
		switch (Fault)
		{
			case 9:
				(void)Graph.ImportRenderTarget("named");
				(void)Graph.ImportExternalTexture("external",Target,ImageDesc,TS::ShaderRead);
				break;
			case 10:
				(void)Graph.ImportExternalTexture("external",Target,ImageDesc,TS::ShaderRead);
				(void)Graph.ImportRenderTarget("named");
				break;
			case 11:
				Graph.OnFrameSubmitted([](const FRHIFrameReceipt&){ throw 1; });
				Graph.AddPass("SetupThrow",[](IRDGPassBuilder&)->FRDGExecuteFn{ throw 1; });
				break;
			case 12:
				MAHO_TEST_CHECK(Context,Graph.ImportRenderTarget("named") ==
					Graph.ImportExternalTexture("external",Target,ImageDesc,TS::Undefined));
				break;
			case 1: Graph.FailFrame(); break;
			case 2: Graph.AddPass("Missing",[](IRDGPassBuilder&)->FRDGExecuteFn{ return {}; }); break;
			case 3: Graph.AddPass("Bad",[](IRDGPassBuilder&){
				return [](const FRDGPassContext& C){ C.CommandList.FailRecording(); };
			}); break;
			case 4: (void)Graph.ImportExternalBuffer("conflict",Data,Desc,BS::ShaderRead); break;
			case 5: Graph.AddPass("Stale",[Previous](IRDGPassBuilder& P){
				P.WriteBuffer(Previous,BS::TransferDst);
				return [](const FRDGPassContext&){};
			}); break;
			case 6: Graph.AddPass("Throw",[](IRDGPassBuilder&){
				return [](const FRDGPassContext&){ throw 1; };
			}); break;
			case 7: throw 1;
			case 8: Graph.AddPass("BadCopy",[=](IRDGPassBuilder& P){
				P.WriteBuffer(Buffer,BS::TransferDst);
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Buffer),0,32,1);
				};
			}); break;
		}
	};
	MAHO_TEST_REQUIRE(Context,F.Frame().Epoch == 1 && Sequence == 12);
	for (Fault=1; Fault<=11; ++Fault)
	{
		Sequence = 0;
		MAHO_TEST_CHECK(Context,F.Frame().Epoch == 0 && Sequence == 21);
		MAHO_TEST_CHECK(Context,F.Rhi->GetCurrentFrameEpoch() == 1);
	}
	Sequence = 0;
	MAHO_TEST_REQUIRE(Context,F.Frame().Epoch == 2 && Sequence == 12 && F.Poll(2));
	std::array<U32,4> Values{};
	MAHO_TEST_REQUIRE(Context,F.Rhi->ReadbackBuffer(Data,std::as_writable_bytes(std::span(Values))));
	for (auto V : Values) MAHO_TEST_CHECK(Context,V == Fault);
	for (auto H : Pool) if (H.IsValid()) F.Rhi->DestroyBuffer(H);
	F.Rhi->DestroyBuffer(Data);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("RDGSubmission.Image",Image)
MAHO_TEST_CASE("RDGSubmission.Refusal",Refusal)
MAHO_TEST_CASE("RDGSubmission.Capacity",Capacity)
