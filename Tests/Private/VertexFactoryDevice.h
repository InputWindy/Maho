/// Shared real-device fixture for vertex fetch and camera selection. The
/// synthetic GPAG has one pinned page and at most one streamed page.
#pragma once

#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <GeometryBuilder/GeometryPages.h>
#include <GpuScene/IVertexFactory.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <algorithm>
#include <limits>
#include <bit>
#include <chrono>
#include <cmath>
#include <thread>

namespace Maho::Test::VertexDevice
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
struct FFrame
{
	FSceneFrame Scene;
	GeometryGpu::FGeometryFrame Geometry;
	FVertexFrame Vertices;
};

struct FFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&,const FFrameAdvance&)> Setup;
	std::string_view GetName() const noexcept override { return "VertexFactory"; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& G,const FFrameAdvance& Adv) override { Setup(G,Adv); }
};

struct FVertexDevice
{
	FScopedTempDirectory Temp;
	FEngineRuntime Runtime;
	FFeature Feature;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	std::unique_ptr<IScene> Scene;
	std::unique_ptr<GeometryGpu::IGeometryResidency> Residency;
	std::unique_ptr<GpuScene::IVertexFactory> Factory;
	std::vector<std::byte> Root, Fine;
	std::shared_ptr<GP::FDirectory> Directory;
	std::string Error;
	FFrame Frame;
	FVertexResult Result;
	bool Installed{}, Recorded{};
	U64 Waits{}, Writes{}, Reads{};

	bool Open(Test::FCaseContext& Context,const GH::FHierarchy& Hierarchy,const FVirtualResourceId& Dag,
		U64 Generation,U32 PageCount,bool Textured=false)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GeometryGpu","GpuScene"};
		if (Textured) Config.StartupModules.emplace_back("TextureGpu");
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
		Factory = Gpu->CreateVertexFactory();

		FVirtualResourceId Id;
		FVirtualResourceCache Cache(Temp.Get());
		auto Reader = std::make_shared<FVirtualResourceReader>();
		auto D = std::make_shared<GP::FDirectory>();
		std::vector<std::byte> Bytes;
		if (!Scene || !Residency || !Factory || Temp.Get().empty() ||
			!GP::Identity(Dag,Id) || !GP::Build(Hierarchy,Dag,Bytes) ||
			Cache.Publish(Id,Bytes)!=EVirtualResourcePublication::Published || !Cache.OpenVerified(Id,*Reader) ||
			!GP::DecodeDirectory(*Reader->GetDirectory(),*D) || D->Pages.size()!=PageCount ||
			D->RootPageCount!=1 || !Reader->ReadPage(1,Root) || (PageCount==2 && !Reader->ReadPage(2,Fine))) return false;
		Directory = D;
		GeometryGpu::FStreamResource Resource{Generation,Reader,D,{Root}};
		return Residency->Initialize(std::span(&Resource,1),PageCount,PageCount,false,Error);
	}

	U64 Execute(const FRDGPlan* Plan=nullptr)
	{
		const auto Adv = Tasks->Advance(Tasks->Frame()+1);
		if (Plan)
		{
			auto* Planner = GetRenderGraphPlan();
			if (!Planner) return 0;
			Planner->BuildPlannedFrame(*Tasks,Adv,*Plan);
		}
		else Render->BuildFrame(*Tasks,Adv);
		const auto Task = Render->GetLastSubmitTaskHandle();
		if (Task.IsValid()) Tasks->Wait(Task);
		const auto Epoch = Render->GetLastFrameReceipt().Epoch;
		if (Epoch) Installed = true;
		return Epoch;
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

	bool Read(const FFrame& F)
	{
		GeometryGpu::FGeometryResult Cut;
		Result = {};
		return Drain() && Residency->Consume(F.Geometry,Cut,Error) && !Cut.Fault &&
			Factory->Ready(F.Vertices) && Factory->Consume(F.Vertices,Result,Error);
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Factory->Close() && Scene->Close() && Residency->Close());
		Factory.reset();
		Scene.reset();
		Residency.reset();
		MAHO_TEST_CHECK(Context,Rhi->GetWaitIdleCount()==Waits && Rhi->GetBlockingUploadCount()==Writes &&
			Rhi->GetReadbackCount()==Reads);
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi->GetLiveResourceCount()==0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,!Rhi->GetLastReclaimedLeakCount() && !Rhi->GetValidationErrorCount() &&
			!Rhi->GetValidationWarningCount());
	}
};
} // namespace Maho::Test::VertexDevice
