/// Demand sources here are diagnostic group IDs, independent of camera or
/// raster state. The graph, feedback, transfers and retirement use the same
/// geometry service as subsequent view producers.
#include "GeometryResidencyInspection.h"
#include "InspectionHost.h"
#include "ResidencyInspection.h"

#include <GeometryGpu/GeometryStream.h>
#include <GeometryGpu/IGeometryGpu.h>
#include <GeometryGpu/IGeometryResidency.h>
#include <ProjectImporter/RenderSceneLoading.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include "GeometryDemandOptions.h"
#include <format>
#include <sstream>

namespace Maho::Inspection
{
namespace
{
using namespace GeometryGpu;
namespace GP = GeometryBuilder::Pages;

using FOptions = GeometryOptions::FGeometryDemandOptions;

struct FReport : FResidencyReport
{
	FStreamStats Stats;
	U64 RootPages{};
};

struct FRegistry
{
	std::vector<FStreamResource> Resources;
	std::vector<std::size_t> Indices;
	U64 PageCount{};

	bool Open(const std::shared_ptr<const FLoadedRenderScene>& Scene, const FRenderSceneOpenTrace& Trace,
		FOptions& Options, FReport& Report)
	{
		Report.OpenRanges = 1;
		Report.OpenBytes = Trace.Index.Bytes;
		for (const auto& Ranges : Trace.Resources)
			for (const auto& Range : Ranges)
			{
				++Report.OpenRanges;
				Report.OpenBytes += Range.Bytes;
			}
		U64 MaxStored{};
		for (std::size_t I=0; I<Scene->Resources.size(); ++I)
		{
			const auto& Source = Scene->Resources[I];
			const auto* D = std::get_if<GP::FDirectory>(&Source.Directory);
			if (!D) continue;
			const auto Id = static_cast<U32>(Resources.size());
			Indices.push_back(I);
			auto& R = Resources.emplace_back();
			// One registry per process. Aliasing ownership retains all pinned
			// spans, the typed directory and its range source through shutdown.
			R.Generation = I+1;
			R.Reader = {Scene,&Source.Reader};
			R.Directory = {Scene,D};
			if (Source.Pinned.size() != D->RootPageCount || Trace.Resources[I].size() != 2+Source.Pinned.size())
				return Report.Fail("GeometryRootCountMismatch");
			for (const auto& P : Source.Pinned)
			{
				if (P.Id != R.Roots.size()+1) return Report.Fail("GeometryRootOrderMismatch");
				R.Roots.emplace_back(P.Bytes);
			}
			const auto& Directory = *R.Reader->GetDirectory();
			for (const auto& P : Directory.Pages) MaxStored = (std::max)(MaxStored,P.StoredBytes);
			Report.Registry << std::format(
				R"({}{{"resource":{},"sceneIndex":{},"generation":{},"buildKey":"{}","directoryHash":"{}",)"
				R"("rootPages":{},"pages":{},"groups":{},"clusters":{},"treeSlots":{}}})",
				Id ? "," : "",Id,I,R.Generation,Directory.Identity.BuildKey.ToHexString(),
				Directory.DirectoryHash.ToHexString(),D->RootPageCount,D->Pages.size(),D->Groups.size(),
				D->Clusters.size(),D->Nodes.size()*4);
			Report.RootPages += D->RootPageCount;
			PageCount += D->Pages.size();
			if (Options.All)
				for (U32 G=0; G<D->Groups.size(); ++G) Options.Demands.push_back({Id,G,1,R.Generation});
		}
		if (!PageCount || !MaxStored || MaxStored > (256ull<<20)/Options.IoPages)
			return Report.Fail("GeometryReadBudgetExceeded");
		Report.Budget = {Options.Workers,Options.IoPages,Options.IoPages*MaxStored,U64{Options.IoPages}*KPageBytes};
		if (Options.HeldResource != UINT32_MAX)
		{
			if (Options.HeldResource >= Resources.size()) return Report.Fail("InvalidHoldResource");
			const auto& D = *Resources[Options.HeldResource].Directory;
			if (Options.HeldPage < D.RootPageCount || Options.HeldPage >= D.Pages.size())
				return Report.Fail("InvalidHoldPage");
		}
		for (auto& Demand : Options.Demands)
		{
			if (Demand.Resource >= Resources.size()) return Report.Fail("InvalidDemandResource");
			const auto& R = Resources[Demand.Resource];
			if (Demand.Group >= R.Directory->Groups.size()) return Report.Fail("InvalidDemandGroup");
			Demand.Generation = R.Generation;
		}
		return true;
	}
};

template<class T>
void Words(std::ostream& Out, const T& Values)
{
	bool First = true;
	Out << '[';
	for (const auto V : Values)
	{
		if (!First) Out << ',';
		Out << V;
		First = false;
	}
	Out << ']';
}

U64 Serial(FGeneration G) { return U64{G.Lo} | (U64{G.Hi} << 32); }

struct FBatch
{
	FGeometryFrame Gpu;
	FRHIFrameReceipt Receipt;
	U64 Frame{}, CompletedBefore{}, DemandGeneration{};
	std::string_view Stage;
	std::span<const FDemand> Requests;
	std::string Changes;
	bool Inspect{};
};

// Only explicit probes export the entire cut. The streaming loop consumes
// compact per-demand feedback and never computes a cut on the host.
bool EmitProbe(const FRegistry& Registry, const FBatch& B, const FGeometryResult& Result, FReport& Report)
{
	if (Result.Cuts.size() != Registry.Resources.size() || Result.Arguments[0] != (Result.Samples.size()+63)/64 ||
		Result.Arguments[1] != 1 || Result.Arguments[2] != 1 || Result.Samples.empty())
		return Report.Fail("InvalidGeometryDispatch");
	U64 Triangles{};
	for (const auto& S : Result.Samples)
	{
		if (S.Resource >= Result.Cuts.size()) return Report.Fail("InvalidGeometrySampleResource");
		const auto& D = *Registry.Resources[S.Resource].Directory;
		if (S.Cluster >= D.Clusters.size()) return Report.Fail("InvalidGeometrySampleCluster");
		const auto& C = D.Clusters[S.Cluster];
		const auto& M = Result.Cuts[S.Resource].Mappings;
		if (C.VertexCount != S.Vertices || C.TriangleCount != S.Faces ||
			C.Page >= M.size() || S.Slot != M[C.Page].Slot || !M[C.Page].Ready)
			return Report.Fail("InvalidGeometrySampleMapping");
		Triangles += S.Faces;
	}
	Report.Samples += Result.Samples.size();
	std::ostringstream Out;
	Out << std::format(R"({{"stage":"{}","epoch":{},"snapshot":{},"triangles":{},"arguments":)",
		B.Stage,B.Receipt.Epoch,Result.Snapshot,Triangles);
	Words(Out,Result.Arguments);
	Out << R"(,"cuts":[)";
	for (std::size_t R=0; R<Result.Cuts.size(); ++R)
	{
		const auto& C = Result.Cuts[R];
		const auto& D = *Registry.Resources[R].Directory;
		if (C.Mappings.size() != D.Pages.size() || C.PageReady.size() != D.Pages.size() ||
			C.Expanded.size() != D.Groups.size() || C.StreamingLeaf.size() != D.Clusters.size() ||
			C.Addresses.size() != D.Nodes.size()*4) return Report.Fail("InvalidGeometryCutShape");
		if (R) Out << ',';
		Out << R"({"pageReady":)";
		Words(Out,C.PageReady);
		Out << R"(,"expanded":)";
		Words(Out,C.Expanded);
		Out << R"(,"streamingLeaf":)";
		Words(Out,C.StreamingLeaf);
		Out << R"(,"mappings":[)";
		for (std::size_t I=0; I<C.Mappings.size(); ++I)
		{
			const auto& M = C.Mappings[I];
			if (I) Out << ',';
			Words(Out,std::array<U64,5>{M.Slot,Serial(M.SlotGeneration),M.Bytes,M.Clusters,M.Ready});
		}
		Out << R"(],"addresses":[)";
		for (std::size_t I=0; I<C.Addresses.size(); ++I)
		{
			const auto& A = C.Addresses[I];
			if (I) Out << ',';
			Words(Out,std::array<U64,3>{A.Slot,Serial(A.SlotGeneration),A.FirstCluster});
		}
		Out << "]}";
	}
	Out << R"(],"samples":[)";
	for (std::size_t I=0; I<Result.Samples.size(); ++I)
	{
		const auto& S = Result.Samples[I];
		if (I) Out << ',';
		Out << '[' << S.Resource << ',' << S.Cluster << ',' << S.Slot << ',' << S.Vertices << ',' << S.Faces;
		for (const auto V : S.Face) Out << ',' << V;
		for (const auto V : S.Positions) Out << ',' << V;
		for (const auto V : S.Vertex) Out << ',' << V;
		Out << ']';
	}
	Out << "]}";
	if (!Out.good()) return Report.Fail("GeometryProbeWriteFailed");
	if (!Report.Probes.view().empty()) Report.Probes << ',';
	Report.Probes << Out.view();
	return true;
}

class FInspection final : public TResidencyInspection<FBatch,FGeometryStream,IGeometryResidency,FReport>
{
public:
	FInspection(IRHI& InRhi, IRenderService& InRender, FTaskSystem& InTasks, IGeometryResidency& InDevice,
		const FRegistry& InRegistry, const FRenderSceneOpenTrace& InTrace, const FOptions& InOptions, FReport& InReport)
		: TResidencyInspection(InRhi,InRender,InTasks,InDevice,InReport,(std::min)(InOptions.Pool,InOptions.Batch)),
		  Registry(InRegistry), Trace(InTrace), Options(InOptions)
	{
	}

	std::string_view GetName() const noexcept override { return "Geometry.Residency"; }
	bool Run()
	{
		return Inspect(Registry.Resources,Options.Pool) && (Report.Stats.Mapped == Report.Stats.SelectedPages ||
			Report.Fail("GeometryInspectionIncomplete"));
	}

private:
	bool InitializeDevice() override
	{
		const auto MaxChanges = (std::max)(static_cast<U32>(Report.RootPages),BatchLimit);
		return Device.Initialize(Registry.Resources,Options.Pool,MaxChanges,true,Report.Error,Options.FeedbackLimit);
	}
	bool Record(IRDGBuilder& Graph, std::size_t Slot, FBatch& B) override
	{
		return Device.Record(Graph,Slot,Stream.Changes(),B.Requests,B.Inspect,B.Gpu,Report.Error);
	}

	bool Exercise() override
	{
		// Snapshot probes can still be in flight while the next changes
		// are recorded. No closure passes to Select until its readback has
		// completed. Trim is a new generation with no selected refinements.
		if (!Frame("root",true) || !Feedback(1)) return false;
		if (Options.HeldResource != UINT32_MAX)
		{
			if (!Stream.Stats().Held) return Report.Fail("HeldPageOutsideSelectedBudget");
			if (!Apply("install") || !Frame("incomplete",true)) return false;
			Stream.Hold();
		}
		if (!Apply("install") || !Frame("selected",true) || !Stream.Select(2,{},Report.Error,true) ||
			!Apply("evict") || !Frame("evicted",true) || !Feedback(3)) return false;
		return Apply("reinstall") && Frame("reinstalled",true) && Drain();
	}

	bool Feedback(U64 Generation)
	{
		FeedbackPages.clear();
		auto Remaining = std::span(Options.Demands);
		while (!Remaining.empty())
		{
			const auto N = (std::min<std::size_t>)(32,Remaining.size());
			if (!Frame("feedback",false,Generation,Remaining.first(N))) return false;
			Remaining = Remaining.subspan(N);
		}
		if (!Drain() || FeedbackPages.size() != Options.Demands.size()) return Report.Fail("IncompleteGeometryFeedback");
		if (Generation == 1 && Options.HeldResource != UINT32_MAX)
			Stream.Hold(Options.HeldResource,Options.HeldPage);
		if (!Stream.Select(Generation,FeedbackPages,Report.Error)) return false;
		Report.AcceptedDemandGeneration = Generation;
		return true;
	}

	bool Consume(const FBatch& B,U64 Completed) override
	{
		FGeometryResult Result;
		const bool Decoded = Device.Consume(B.Gpu,Result,Report.Error);
		if (Decoded && (Result.Snapshot != B.Gpu.Snapshot || Result.Closures.size() != B.Requests.size()))
			return Report.Fail("InvalidGeometryFeedback");
		if (Decoded && B.Inspect && !EmitProbe(Registry,B,Result,Report)) return false;
		// A short feedback buffer invalidates that demand set, including
		// records that fit. It cannot revoke an accepted mapping submission.
		const auto Written = (std::min)(Result.RequestedPages,Result.PageLimit);
		std::ostringstream Row;
		Row << std::format(
			R"({{"stage":"{}","frame":{},"slot":{},"epoch":{},"completedBefore":{},"completed":{},"snapshot":{},)"
			R"("uploadedBytes":{},"readbackBytes":{},"visitedPages":{},"visitedGroups":{},"requestedPages":{},)"
			R"("writtenPages":{},"validPages":{},"feedbackAccepted":{},)"
			R"("requestedGroups":{},"attempted":{},"consumed":{},"overflow":{},"fault":{},"valid":{},)"
			R"("sampleLimit":{},"pageLimit":{},"demandGeneration":{},"changes":[{}],"closures":[)",
			B.Stage,B.Frame,B.Receipt.Slot,B.Receipt.Epoch,B.CompletedBefore,Completed,B.Gpu.Snapshot,
			B.Gpu.UploadedBytes,B.Gpu.ReadbackBytes,Result.VisitedPages,Result.VisitedGroups,Result.RequestedPages,
			Written,Decoded ? Written : 0u,Decoded,
			Result.RequestedGroups,Result.Attempted,Result.Consumed,Result.Overflow,Result.Fault,Result.Valid,
			Result.SampleLimit,Result.PageLimit,B.DemandGeneration,B.Changes);
		for (std::size_t I=0; I<Result.Closures.size(); ++I)
		{
			auto& C = Result.Closures[I];
			const auto& D = C.Demand;
			if (D != B.Requests[I]) return Report.Fail("StaleGeometryFeedback");
			Row << std::format(R"({}{{"resource":{},"group":{},"priority":{},"generation":{},"pages":)",
				I ? "," : "",D.Resource,D.Group,D.Priority,D.Generation);
			Words(Row,C.Pages);
			Row << '}';
			FeedbackPages.push_back(std::move(C));
		}
		Row << "]}";
		if (!Row.good()) return Report.Fail("GeometryTraceWriteFailed");
		if (!Report.Submissions.view().empty()) Report.Submissions << ',';
		Report.Submissions << Row.view();
		return Decoded;
	}

	void TraceChanges(FBatch& B) const override
	{
		std::ostringstream Rows;
		for (const auto& C : Stream.Changes())
		{
			const auto Root = C.Page < Registry.Resources[C.Resource].Roots.size();
			const auto Range = Root ? Trace.Resources[Registry.Indices[C.Resource]][2+C.Page] : C.Range;
			Rows << std::format(
				R"({}{{"resource":{},"page":{},"slot":{},"slotGeneration":{},"bytes":{},)"
				R"("offset":{},"storedBytes":{},"lastUse":{},"retiredAt":{}}})",
				Rows.view().empty() ? "" : ",",C.Resource,C.Page,C.Slot,C.SlotGeneration,C.Data.size(),
				Range.Offset,Range.Bytes,C.LastUse,C.RetiredAt);
		}
		B.Changes = std::move(Rows).str();
	}

	bool Frame(std::string_view Stage, bool InspectFrame, U64 Generation = 0, std::span<const FDemand> Requests = {})
	{
		FBatch B;
		B.Stage = Stage;
		B.Inspect = InspectFrame;
		B.DemandGeneration = Generation;
		B.Requests = Requests;
		return Issue(std::move(B));
	}

	const FRegistry& Registry;
	const FRenderSceneOpenTrace& Trace;
	const FOptions& Options;
	std::vector<FClosure> FeedbackPages;
};
} // namespace

int RunGeometryResidencyInspection(int Argc, char** Argv, const FCommandLine& Line,
	const std::filesystem::path& ProgramDirectory)
{
	FContentHash256 Revision;
	FOptions Options;
	if (!GeometryOptions::ParseGeometryOptions("--inspect-geometry-residency",0,Argc,Argv,Line,Options,Revision)) return Fail("InvalidGeometryResidencyArguments");
	FEngineRuntime Runtime;
	if (!Initialize(Runtime,Argc,Argv,ProgramDirectory,
		{"Paths","Config","Log","VFS","Platform","ShaderProgram","RHI","Render","GeometryGpu"}) ||
		!GetVFS() || !GetVFS()->MountPhysical("/",Line.Get("scene-dir"),0,true).IsValid())
		return Fail("GeometryResidencyRuntimeFailed");
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	auto* Gpu = GetService<IGeometryGpu>();
	auto* Shaders = GetShaderProgramLibrary();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	if (!Rhi || !Render || !Gpu || !Shaders || !Tasks || !Pool) return Fail("GeometryResidencyServicesMissing");
	FReport R;
	if (!Shaders->LoadLibraryFromFile(ProjectImport::ToUtf8Text(ProgramDirectory/"ShaderLibrary.bin"),
		KShaderRevision,&R.Error)) return Fail(R.Error);
	auto Scene = std::make_shared<FLoadedRenderScene>();
	FRenderSceneOpenTrace Trace;
	FRegistry Registry;
	if (!OpenRenderScene(*GetVFS(),"/",Revision,*Scene,R.Error,&Trace) ||
		!Registry.Open(Scene,Trace,Options,R)) return Fail(R.Error);

	const bool Initialized = Rhi->InitializeForPlatform(Tasks->FramesInFlight(),Pool->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Pool,Tasks->FramesInFlight());
	const bool OK = R.Measure(*Rhi,*Render,Initialized,[&]
	{
		if (!Options.PlanPool(Registry.PageCount,R.RootPages,*Rhi,R.Error)) return false;
		auto Device = Gpu->CreateResidency();
		if (!Device) return R.Fail("GeometryResidencyCreationFailed");
		FInspection Inspector(*Rhi,*Render,*Tasks,*Device,Registry,Trace,Options,R);
		return Inspector.Run();
	});
	const auto& IO = R.IO;
	const auto& S = R.Stats;
	return WriteJson(std::format(
		R"({{"ok":{},"error":{},"version":1,"sceneRevision":"{}","shaderRevision":"{}","deviceGeneration":{},)"
		R"("elapsedMs":{},"openBytes":{},"openRanges":{},"poolPages":{},"batchPages":{},"ioPages":{},"ioWorkers":{},)"
		R"("readBytes":{},"readRanges":{},"decodedBytes":{},"readFailures":{},"ioStoredBudget":{},"ioDecodedBudget":{},)"
		R"("peakRequests":{},"peakStoredBytes":{},"peakDecodedBytes":{},"frames":{},"ringSize":{},"peakPending":{},)"
		R"("uploadedBytes":{},"readbackBytes":{},"blockingUploads":{},"blockingReadbacks":{},"waitIdle":{},)"
		R"("acceptedDemandGeneration":{},)"
		R"("validationErrors":{},"validationWarnings":{},"liveGpuResourcesBeforeShutdown":{},"reclaimedGpuLeaks":{},)"
		R"("stream":{{"rootPages":{},"selectedPages":{},"uniqueDemands":{},"accepted":{},"deferred":{},)"
		R"("minRequiredSlots":{},"duplicates":{},"peakReserved":{},"peakMapped":{},"mapped":{},"installed":{},)"
		R"("evicted":{},"reused":{},"cancelled":{},"stale":{},"uploadedBytes":{}}},)"
		R"({}"resources":[{}],"submissions":[{}],"probes":[{}]}})",
		OK,JsonQuoted(R.Error),Revision.ToHexString(),KShaderRevisionHex,R.DeviceGeneration,R.ElapsedMs,
		R.OpenBytes,R.OpenRanges,Options.Pool,Options.Batch,Options.IoPages,Options.Workers,
		IO.ReadBytes,IO.ReadRanges,IO.DecodedBytes,IO.Failed,R.Budget.StoredBytes,R.Budget.DecodedBytes,
		IO.PeakRequests,IO.PeakStored,IO.PeakDecoded,R.Frames,R.RingSize,R.PeakPending,
		R.UploadedBytes,R.ReadbackBytes,R.BlockingUploads,R.BlockingReads,R.Waits,R.AcceptedDemandGeneration,
		R.Errors,R.Warnings,R.Live,R.Reclaimed,
		S.RootPages,S.SelectedPages,S.UniqueDemands,S.Accepted,S.Deferred,S.MinRequiredSlots,S.Duplicates,
		S.PeakReserved,S.PeakMapped,S.Mapped,S.Installed,S.Evicted,S.Reused,S.Cancelled,S.Stale,S.UploadedBytes,
		Options.PoolDetails(),R.Registry.view(),R.Submissions.view(),R.Probes.view()),OK ? 0 : 1);
}
} // namespace Maho::Inspection
