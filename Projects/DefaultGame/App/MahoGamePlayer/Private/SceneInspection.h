/// Shared by diagnostics that exercise one published scene. The real
/// production frame submission is owned by FRenderScenePipeline.
#pragma once

#include "InspectionHost.h"
#include "QualityPreset.h"
#include "RenderScenePipeline.h"
#include "ResidencyInspection.h"
#include "SceneSubmissionStream.h"

#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <map>
#include <optional>

namespace Maho::Inspection::Published
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;
using FClock = std::chrono::steady_clock;
inline constexpr U32 KJournalCapacity = 64;

template<class T, class TWrite>
void Array(std::ostream& Out, const T& Rows, TWrite Write)
{
	Out << '[';
	bool First = true;
	for (const auto& Row : Rows)
	{
		if (!First) Out << ',';
		Write(Row);
		First = false;
	}
	Out << ']';
}

inline void EmitChange(std::ostream& Out, const GpuScene::FChange& Row)
{
	const auto P = Row.Position, R = Row.RotationEuler, S = Row.Scale;
	Out << std::format(R"({{"entityIndex":{},"entityGeneration":{},"removed":{},"instance":{},"bindingSet":{},)"
		R"("visible":{},"castShadow":{},"resetHistory":{},)",Row.EntityIndex,Row.EntityGeneration,
		Row.Removed,Row.Instance,Row.BindingSet,Row.Visible,Row.CastShadow,Row.ResetHistory);
	Out << std::format(R"("position":[{},{},{}],"rotationEuler":[{},{},{}],"scale":[{},{},{}]}})",
		P.X,P.Y,P.Z,R.X,R.Y,R.Z,S.X,S.Y,S.Z);
}

struct FSceneAttempt
{
	std::string_view Stage;
	FSceneSubmission Work;
	double SubmitMs{};
};

struct FSceneReport : FResidencyReport
{
	std::ostringstream Timings;
	U64 Rejected{}, TotalWrites{}, TotalReused{}, Roots{}, Pinned{};
	std::vector<FRenderGpuSceneBinding> Extra;

	std::string Details;
	std::FILE* Dump{};
	std::optional<FSubmissionStream> Stream;

	// Emit runs at feedback consumption, before slot reuse, including the final drain.
	// The timing belongs to this receipt even if later slots completed first.
	bool EmitTimings(std::ostream& Out,const FSceneSubmission& Frame)
	{
		const auto& Receipt = Frame.Receipt;
		Out << R"(,"gpuTiming":{"deviceGeneration":)" << Receipt.DeviceGeneration;
		if (!Receipt.Epoch)
		{
			Out << R"(,"status":"rejected","passes":0,"capacity":null,"used":0,"unavailable":0})";
			return true;
		}
		auto* Service = GetRenderTimings();
		auto* Rhi = GetRHI();
		const bool Supported = Service && Rhi && GetRHITimestamps() && Rhi->GetMaxTimestampQueriesPerSlot();
		FRDGTimingSnapshot Snapshot;
		if (!Supported || !Service->ReadGpuTimings(Receipt,Snapshot) || Snapshot.FrameNumber!=Frame.Frame)
		{
			Out << R"(,"status":")" << (Supported?"failed":"unsupported")
				<< R"(","passes":null,"capacity":null,"used":null,"unavailable":null})";
			return true;
		}

		const auto& Q = Snapshot.Queries;
		U64 Missing{};
		for (std::size_t I=0; I<Snapshot.Passes.size(); ++I)
		{
			const auto A = 2*I, B = A+1;
			if (!Q.Available[A] || !Q.Available[B])
			{
				Missing += U64(!Q.Available[A])+U64(!Q.Available[B]);
				continue;
			}
			U64 Delta{};
			if (!TimestampDelta(Q.Ticks[A],Q.Ticks[B],Q.ValidBits,Delta))
				return Fail("Invalid GPU timestamp precision");
			const auto& Pass = Snapshot.Passes[I];
			const auto Row = std::format(
				R"({{"frame":{},"pass":{},"durationMs":{},"deviceGeneration":{},"slot":{},"epoch":{},)"
				R"("passIndex":{},"view":{},"startTick":{},"endTick":{},"validBits":{},"periodNs":{}}})",
				Snapshot.FrameNumber,JsonQuoted(Pass.PassName),static_cast<double>(Delta)*Q.PeriodNs/1.0e6,
				Q.Receipt.DeviceGeneration,Q.Receipt.Slot,Q.Receipt.Epoch,I,Pass.View,
				Q.Ticks[A],Q.Ticks[B],Q.ValidBits,Q.PeriodNs);
			const auto Size = Timings.view().size();
			if (Row.size()+std::size_t(Size!=0)>KSceneReportLimit-Size)
				return Fail("Scene timing report over budget");
			if (Size) Timings << ',';
			Timings << Row;
		}
		Out << std::format(R"(,"status":"{}","passes":{},"capacity":{},"used":{},"unavailable":{}}})",
			Missing?"incomplete":"complete",Snapshot.Passes.size(),Q.Capacity,Q.Ticks.size(),Missing);
		return Timings.good() || Fail("Scene timing report invalid");
	}

	bool Begin(std::ostream& Out,const FSceneAttempt& Frame,U64 Completed,
		const FSceneFeedback& Result,bool Inspected,bool RejectedFeedback=false)
	{
		const auto& B = Frame.Work;
		const auto& F = B.Scene;
		const auto& D = B.Delta;
		if (!RejectedFeedback && B.Receipt.Epoch && (Result.Geometry.Snapshot!=B.Geometry.Snapshot ||
			Result.Texture.Snapshot!=B.Texture.Snapshot || Result.Geometry.Overflow || Result.Geometry.Fault ||
			Result.Texture.Overflow || Result.Texture.Fault)) return Fail("Scene residency feedback mismatch");
		Out << std::format(R"({{"stage":"{}","frame":{},"slot":{},"epoch":{},"completedBefore":{},"completed":{},)"
			R"("submitMs":{},"inspected":{},"snapshot":{},"session":{},"geometrySnapshot":{},"textureSnapshot":{},)",
			Frame.Stage,B.Frame,B.Receipt.Slot,B.Receipt.Epoch,B.CompletedBefore,Completed,Frame.SubmitMs,
			Inspected,F.Snapshot,F.Session,B.Geometry.Snapshot,B.Texture.Snapshot);
		Out << std::format(R"("planned":{{"buffers":{},"textures":{},"passes":{}}},)",
			B.Planned.Buffers,B.Planned.Textures,B.Planned.Passes);
		Out << std::format(R"("uploadedBytes":{},"instanceBytes":{},"readbackBytes":{},"geometryUpload":{},)"
			R"("geometryRead":{},"textureUpload":{},"textureRead":{},"capacity":{},"highWater":{},"live":{},)"
			R"("visible":{},"retiring":{},"reused":{},"writes":)",F.UploadedBytes,F.InstanceBytes,F.ReadbackBytes,
			B.Geometry.UploadedBytes,B.Geometry.ReadbackBytes,B.Texture.UploadedBytes,B.Texture.ReadbackBytes,
			F.Capacity,F.HighWater,F.Live,F.Visible,F.Retiring,F.Reused);
		Array(Out,F.Writes,[&](const auto& W)
		{
			Out << std::format(R"({{"slot":{},"generation":{},"lastUse":{},"retiredAt":{},"removed":{}}})",
				W.Slot,W.Generation,W.LastUse,W.RetiredAt,W.Removed);
		});
		Out << std::format(R"(,"window":{{"before":[{},{},{}],"upper":[{},{},{}],"first":{},"second":{},)"
			R"("chunks":{},"rows":{},"rebuild":{}}},"changes":)",D.Before.Session,D.Before.Revision,D.Before.Sequence,
			D.Upper.Session,D.Upper.Revision,D.Upper.Sequence,D.First,D.Second,D.Chunks,D.Rows,D.Batch.Rebuild);
		Array(Out,D.Batch.Changes,[&](const auto& V){ EmitChange(Out,V); });
		return EmitTimings(Out,B);
	}

	template<class TRow>
	bool Finish(TRow& Out,const FSceneSubmission& B,const FSceneFeedback& Result)
	{
		const auto& F = B.Scene;
		Out << R"(,"feedback":)";
		Array(Out,Result.Texture.Feedback,[&](const auto& V)
		{
			Out << std::format(R"({{"resource":{},"page":{},"generation":{},"slot":{},"slotGeneration":{},)"
				R"("requests":{},"misses":{},"hits":{}}})",V.Resource,V.Page,V.Generation,
				V.Slot,V.SlotGeneration,V.Requests,V.Misses,V.Hits);
		});
		Out << '}';
		if (Stream)
		{
			if (!Stream->Append(Out)) return Fail(Out.good()?"View submission write failed":"View submission invalid or over budget");
		}
		else
		{
			if (!Out.good() || Submissions.view().size()+Out.view().size()>KSceneReportLimit)
				return Fail("Scene inspection output invalid or over budget");
			if (!Submissions.view().empty()) Submissions << ',';
			Submissions << Out.view();
		}
		if (B.Receipt.Epoch)
		{
			++Frames;
			TotalWrites += F.Writes.size();
			TotalReused += F.Reused;
			Samples += Result.Scene.Sections.size();
			UploadedBytes += F.UploadedBytes+B.Geometry.UploadedBytes+B.Texture.UploadedBytes;
			ReadbackBytes += F.ReadbackBytes+B.Geometry.ReadbackBytes+B.Texture.ReadbackBytes;
		}
		else ++Rejected;
		return Submissions.good();
	}
};

// Registration is after the scene feature, and at a later stage. A failed
// graph exercises all three submission observers with an empty receipt.
class FRejectGraph final : public IRenderFeature
{
public:
	std::string_view GetName() const noexcept override { return "Inspection.Reject"; }
	ERenderFeatureStage GetStage() const noexcept override { return ERenderFeatureStage::PostProcess; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& Graph,const FFrameAdvance&) override { Graph.FailFrame(); }
};

template<class TFrame, class TReport>
class TScenePump
{
public:
	TScenePump(IRHI& InRhi, IRenderService& Renderer, FRenderScenePipeline& InPipeline, TReport& InReport)
		: Rhi(InRhi), Render(Renderer), Pipeline(InPipeline), Report(InReport) {}

protected:
	// Keep Frame in place during graph recording. Request.Consumers may
	// populate diagnostic tickets in this frame until the CPU submit joins.
	bool Submit(TFrame& Frame,const FSceneRequest& Request,bool Reject)
	{
		if (Reject && !Drain()) return false;
		if (Pending.size() >= Report.RingSize && !Consume()) return false;
		FRejectGraph Rejection;
		if (Reject && !Render.RegisterFeature(&Rejection)) return Report.Fail("Scene rejection setup failed");
		const auto Start = FClock::now();
		const auto Status = Pipeline.Submit(Request,Frame.Work,Report.Error);
		Frame.SubmitMs = std::chrono::duration<double,std::milli>(FClock::now()-Start).count();
		if (Reject && !Render.UnregisterFeature(&Rejection)) return Report.Fail("Scene rejection teardown failed");
		if (Status!=(Reject?ESceneSubmissionType::Rejected:ESceneSubmissionType::Submitted) ||
			Frame.Work.Receipt.PresentStatus!=ERHIPresentStatus::NotRequested)
			return Report.Fail(std::format("Unexpected submission at {}",Frame.Stage));
		if (Reject)
		{
			if (Pipeline.World().GetCursor()!=Frame.Work.Delta.Before)
				return Report.Fail("Rejected scene publication advanced cursor");
			FSceneFeedback Empty;
			return Report.Emit(Frame,Rhi.GetCompletedFrameEpoch(),Empty);
		}
		if (Pipeline.World().GetCursor()!=Frame.Work.Delta.Upper) return Report.Fail("Scene cursor not committed");
		Pending.push_back(std::move(Frame));
		Report.PeakPending = (std::max<U64>)(Report.PeakPending,Pending.size());
		return true;
	}

	bool Consume()
	{
		auto& Frame = Pending.front();
		const auto Start = FClock::now();
		while (!Rhi.IsFrameEpochComplete(Frame.Work.Receipt.Epoch))
		{
			if (!Rhi.PollFrameEpochs() || FClock::now()-Start>std::chrono::seconds(30))
				return Report.Fail("Scene inspection completion failed");
			std::this_thread::yield();
		}
		FSceneFeedback Result;
		if (!Pipeline.Consume(Frame.Work,Result,Report.Error))
		{
			// Device faults retain their headers for the failure record.
			// No failed result is allowed to advance the pump or streaming.
			if (!Result.Vertices.empty()) (void)Report.Emit(Frame,Rhi.GetCompletedFrameEpoch(),Result);
			return false;
		}
		if (!Report.Emit(Frame,Rhi.GetCompletedFrameEpoch(),Result)) return false;
		Pending.pop_front();
		return true;
	}

	bool Drain()
	{
		while (!Pending.empty()) if (!Consume()) return false;
		return true;
	}

	// Same publication sequence across table and vertex consumers.
	template<class TIssue>
	bool ExerciseTransforms(TIssue Issue)
	{
		auto& World = Pipeline.World();
		auto& Registry = World.GetRegistry();
		const auto E = World.GetEntity(0);
		if (!E.IsValid()) return false;
		// Two publications, one displayed pose. A rejected attempt must not
		// advance either history or cursor, even after all CPU readers join.
		{
			auto* T = Registry.GetComponent<FTransformComponent>(E);
			if (!T) return false;
			T->Position.X += 1;
		}
		if (!Registry.PublishChanges()) return false;
		{
			auto* T = Registry.GetComponent<FTransformComponent>(E);
			if (!T) return false;
			T->Position.X += 1;
			T->Position.Y -= 1;
			T->Position.Z += 3;
			T->RotationEuler = {0.25f,-0.5f,0.75f};
			T->Scale = {-2,3,0.5f};
		}
		if (!Registry.PublishChanges() || !Issue("reject",true) || !Issue("moved") || !Issue("still")) return false;
		const auto SetVisibility = [&](bool Visible)
		{
			auto* Mesh = Registry.GetComponent<FMeshRenderComponent>(E);
			if (!Mesh) return false;
			Mesh->bVisible = Visible;
			return Registry.PublishChanges();
		};
		if (!SetVisibility(false) || !Issue("hidden") || !SetVisibility(true) || !Issue("shown")) return false;
		if (!Report.Extra.empty())
		{
			const auto Count = static_cast<U32>(World.GetCatalog().Instances.size());
			if (!World.SetBinding(Report.Extra.front().Instance,Count) || !Registry.PublishChanges() ||
				!Issue("rebind")) return false;
		}
		return true;
	}

	IRHI& Rhi;
	IRenderService& Render;
	FRenderScenePipeline& Pipeline;
	TReport& Report;
	std::deque<TFrame> Pending;
};

inline bool Plan(const FLoadedRenderScene& Deployment, FSceneReport& Report, FScenePipelineBudget& Budget)
{
	const auto& Index = Deployment.Index;
	if (Index.Instances.empty() || Index.Instances.size()>(UINT32_MAX-1)/2)
		return Report.Fail("Unsupported scene instance count");
	Budget.JournalCapacity = KJournalCapacity;
	Budget.InstanceSlots = static_cast<U32>(Index.Instances.size()*2+1);
	std::map<std::string_view,const FRenderSceneMesh*> Meshes;
	std::map<FContentHash256,U32> Owners;
	for (const auto& Mesh : Index.Meshes) Meshes.emplace(Mesh.Desc.MeshId,&Mesh);
	U64 Sections{};
	bool Distinct{};
	for (U32 I=0; I<Index.Instances.size(); ++I)
	{
		const auto& Instance = Index.Instances[I];
		const auto& Mesh = *Meshes.at(Instance.Desc.MeshId);
		Sections += Mesh.Sections.size();
		const auto [It,Inserted] = Owners.emplace(Mesh.Resource.BuildKey,I);
		if (Inserted || Distinct) continue;
		const auto A = It->second;
		const auto& Previous = Index.Instances[A];
		const bool Different = !std::ranges::equal(Instance.Bindings,Previous.Bindings,
			[](const auto& X,const auto& Y){ return X.MaterialId==Y.MaterialId; });
		if (Report.Extra.empty() || Different)
		{
			Report.Extra = {{A,I}};
			Distinct = Different;
		}
	}
	if (!Sections || Sections>UINT32_MAX) return Report.Fail("Scene section count overflow");
	Budget.InspectionSections = static_cast<U32>(Sections);
	// Base read budgets hold one page. A stream exercise may increase them.
	for (const auto& R : Deployment.Resources)
	{
		const bool IsMesh = std::holds_alternative<GeometryBuilder::Pages::FDirectory>(R.Directory);
		auto& Reads = (IsMesh ? Budget.Geometry : Budget.Texture).Reads;
		Reads.Requests = Reads.Workers = 1;
		for (const auto& Page : R.Reader.GetDirectory()->Pages)
		{
			Reads.StoredBytes = (std::max)(Reads.StoredBytes,Page.StoredBytes);
			Reads.DecodedBytes = (std::max)(Reads.DecodedBytes,Page.LogicalBytes);
		}
	}
	return true;
}

inline void Describe(const FLoadedRenderScene& Scene, U64 Generation, FSceneReport& Report)
{
	auto& Out = Report.Registry;
	Out << R"("resources":)";
	U32 Mesh{}, Image{}, Ordinal{};
	Array(Out,Scene.Resources,[&](const auto& R)
	{
		const bool IsMesh = std::holds_alternative<GeometryBuilder::Pages::FDirectory>(R.Directory);
		const auto& D = *R.Reader.GetDirectory();
		(IsMesh ? Report.Roots : Report.Pinned) += R.Pinned.size();
		Out << std::format(R"({{"resource":{},"sceneIndex":{},"generation":{},"producerType":"{}",)"
			R"("buildKey":"{}","directoryHash":"{}","pinnedPages":{},"pages":{}}})",
			IsMesh ? Mesh++ : Image++,Ordinal++,Generation,IsMesh ? "GPAG" : "TEX8",
			D.Identity.BuildKey.ToHexString(),D.DirectoryHash.ToHexString(),R.Pinned.size(),D.Pages.size());
	});
	Out << R"(,"instances":)";
	U32 Instance{};
	Array(Out,Scene.Index.Instances,[&](const auto& I)
	{
		Out << std::format(R"({{"instance":{},"instanceId":{},"entityId":{},"meshId":{},"instanceGuid":"{}"}})",
			Instance++,JsonQuoted(I.Desc.InstanceId),JsonQuoted(I.EntityId),JsonQuoted(I.Desc.MeshId),
			I.InstanceGuid.ToString());
	});
	Out << R"(,"materials":)";
	Array(Out,Scene.Index.Materials,[&](const auto& M){ Out << JsonQuoted(M.MaterialId); });
	Out << R"(,"extraBindings":)";
	Array(Out,Report.Extra,[&](const auto& B)
	{
		Out << std::format(R"({{"instance":{},"sourceInstance":{}}})",B.Instance,B.SourceInstance);
	});
	Out << ',';
}

/// Startup batch of the shared inspection host. The Atmosphere DLL is only loaded for the AAA
/// quality preset: its service is the only consumer that needs it, and every non-AAA inspection
/// path keeps the exact module list it had before the preset ladder existed.
[[nodiscard]] inline bool InitializeInspectionHost(FEngineRuntime& Runtime, int Argc, char** Argv,
	const std::filesystem::path& ProgramDirectory, bool bAtmosphere)
{
	if (bAtmosphere)
	{
		return Initialize(Runtime,Argc,Argv,ProgramDirectory,{"Paths","Config","Log","VFS","Platform","Name",
			"Asset","StandardAssets","ECS","GameWorld","SceneMirror","ShaderProgram","RHI","Render",
			"GeometryGpu","TextureGpu","GpuScene","PostProcess","Atmosphere"});
	}
	return Initialize(Runtime,Argc,Argv,ProgramDirectory,{"Paths","Config","Log","VFS","Platform","Name",
		"Asset","StandardAssets","ECS","GameWorld","SceneMirror","ShaderProgram","RHI","Render",
		"GeometryGpu","TextureGpu","GpuScene","PostProcess"});
}

template<class TReport,class TInspect>
int RunSceneInspection(int Argc,char** Argv,const FCommandLine& Line,const std::filesystem::path& ProgramDirectory,
	const FContentHash256& Revision,TReport& Report,TInspect Inspect)
{
	// `--quality-preset=aaa` arms the complete cinematic chain: physical sky / Froxel fog and
	// low-resolution TSR. Only that request loads the Atmosphere DLL and pre-initialises the two
	// services, keeping every other inspection path on its exact pre-preset startup batch.
	EQualityPresetType Preset = EQualityPresetType::Default;
	const bool AaaRequested = Line.Has("quality-preset") &&
		ParseQualityPreset(Line.Get("quality-preset"),Preset) && Preset==EQualityPresetType::Aaa;
	FEngineRuntime Runtime;
	if (!InitializeInspectionHost(Runtime,Argc,Argv,ProgramDirectory,AaaRequested) ||
		!GetVFS() || !GetVFS()->MountPhysical("/",Line.Get("scene-dir"),0,true).IsValid())
		return Fail("GpuSceneRuntimeFailed");
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	auto* Shaders = GetShaderProgramLibrary();
	if (!Rhi || !Render || !Tasks || !Pool || !Shaders) return Fail("GpuSceneServicesMissing");
	auto Scene = std::make_shared<FLoadedRenderScene>();
	FRenderSceneOpenTrace Trace;
	if (!Shaders->LoadLibraryFromFile(ProjectImport::ToUtf8Text(ProgramDirectory/"ShaderLibrary.bin"),
			KShaderRevision,&Report.Error) ||
		!OpenRenderScene(*GetVFS(),"/",Revision,*Scene,Report.Error,&Trace)) return Fail(Report.Error);
	Report.OpenRanges = 1;
	Report.OpenBytes = Trace.Index.Bytes;
	for (const auto& Ranges : Trace.Resources)
		for (const auto& Range : Ranges)
		{
			++Report.OpenRanges;
			Report.OpenBytes += Range.Bytes;
		}
	auto File = ProjectImport::PathFromText(Line.Get("gpu-dump"));
	if (Line.Has("gpu-dump") && !OpenSceneDump(ProjectImport::PathFromText(Line.Get("scene-dir")),File,Report.Dump))
		return Fail("DumpRequiresNewFileOutsideScene");
	const bool Initialized = Rhi->InitializeForPlatform(Tasks->FramesInFlight(),Pool->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Pool,Tasks->FramesInFlight());
	// Service startup performs one-time resource uploads. Initialise the TAA post-process service
	// before the measured frame window when the command line opts into temporal AA, so those
	// startup transfers are not charged to the frame budget; the host owns this lifetime and shuts
	// it down after the inspection returns. Non-TAA inspections never initialise it. The AAA preset
	// always renders through TSR and the Atmosphere compose pass, so it pre-initialises both: the
	// Atmosphere LUT / Froxel resources are likewise created before the measured window and released
	// afterwards, and the pipeline then reuses the live service instead of owning it.
	const bool TaaRequested = Line.Has("taa") || AaaRequested;
	bool TaaPostProcessStarted{};
	bool AtmosphereStarted{};
	if (Initialized && AaaRequested)
	{
		auto* Atmosphere = GetAtmosphere();
		if (!Atmosphere) return Fail("AtmosphereServiceMissing");
		if (!Atmosphere->IsInitialized())
		{
			// `--quality-preset=aaa` arms the Atmosphere IBL budget (`ApplyQualityPresetToSceneBudget`)
			// and the pipeline rejects a live service that lacks the requested IBL, so the preset's
			// pre-initialised service must be configured with IBL enabled. Non-AAA paths never enter
			// this branch and keep the default-off startup config byte-for-byte.
			FAtmosphereConfig AtmosConfig{};
			AtmosConfig.Ibl.bEnable = true;
			if (!Atmosphere->Initialize(AtmosConfig)) return Fail("AtmosphereInitFailed");
			AtmosphereStarted = true;
		}
	}
	if (Initialized && TaaRequested)
	{
		auto* Post = GetPostProcess();
		if (!Post)
		{
			if (AtmosphereStarted) GetAtmosphere()->Shutdown();
			return Fail("PostProcessServiceMissing");
		}
		if (!Post->IsInitialized())
		{
			if (!Post->Initialize(FPostProcessConfig{}))
			{
				if (AtmosphereStarted) GetAtmosphere()->Shutdown();
				return Fail("PostProcessInitFailed");
			}
			TaaPostProcessStarted = true;
		}
	}
	bool OK = Report.Measure(*Rhi,*Render,Initialized,
		[&]{
			const bool Result = Inspect(*Rhi,*Render,*Tasks,Report,Scene);
			if (TaaPostProcessStarted) GetPostProcess()->Shutdown();
			if (AtmosphereStarted) GetAtmosphere()->Shutdown();
			return Result;
		});
	if (Report.Dump && std::fclose(Report.Dump)) OK = Report.Fail("SceneDumpCloseFailed");
	const auto& R = Report;
	const auto Fields = std::format(
		R"("error":{},"version":{},"sceneRevision":"{}","shaderRevision":"{}","deviceGeneration":{},)"
		R"("elapsedMs":{},"openBytes":{},"openRanges":{},"rootPages":{},"pinnedPages":{},"frames":{},)"
		R"("rejected":{},"ringSize":{},"peakPending":{},"uploadedBytes":{},"readbackBytes":{},)"
		R"("totalWrites":{},"totalReused":{},"samples":{},"blockingUploads":{},"blockingReadbacks":{},"waitIdle":{},)"
		R"("validationErrors":{},"validationWarnings":{},"liveGpuResourcesBeforeShutdown":{},"reclaimedGpuLeaks":{},)"
		R"({}{})",JsonQuoted(R.Error),GpuScene::KSceneVersion,
		Revision.ToHexString(),KShaderRevisionHex,R.DeviceGeneration,R.ElapsedMs,R.OpenBytes,R.OpenRanges,
		R.Roots,R.Pinned,R.Frames,R.Rejected,R.RingSize,R.PeakPending,R.UploadedBytes,R.ReadbackBytes,
		R.TotalWrites,R.TotalReused,R.Samples,R.BlockingUploads,R.BlockingReads,R.Waits,R.Errors,R.Warnings,
		R.Live,R.Reclaimed,R.Registry.view(),R.Details);
	if (Report.Stream) OK = Report.Stream->Close(OK,Fields,R.Timings.view());
	if (Report.Dump && !OK)
	{
		std::error_code Ignored;
		std::filesystem::remove(File,Ignored);
	}
	if (Report.Stream) return OK ? 0 : 1;
	return WriteJson(std::format(R"({{"ok":{},{}"submissions":[{}],"gpuTimings":[{}]}})",
		OK,Fields,R.Submissions.view(),R.Timings.view()),OK ? 0 : 1);
}
} // namespace Maho::Inspection::Published
