/// Offscreen transport coverage. The host enumerates immutable payloads
/// only for verification. No scene traversal or page selection is inferred.
#include "PageStreamingInspection.h"
#include "InspectionHost.h"

#include <GeometryBuilder/GeometryPagesFormat.h>
#include <PageStreaming/PageReadQueue.h>
#include <PageStreaming/PageTransfer.h>
#include <ProjectImporter/RenderSceneLoading.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <charconv>
#include <chrono>
#include <format>
#include <sstream>

namespace Maho::Inspection
{
namespace
{
using namespace PageStreaming;
namespace Fs = std::filesystem;
namespace GP = GeometryBuilder::Pages;
using FClock = std::chrono::steady_clock;

struct FOptions
{
	U32 BatchPages = 8, IoPages = 32, Workers = 2;
};

bool ParseOptions(int Argc, char** Argv, const FCommandLine& Line, FOptions& Out, FContentHash256& Revision)
{
	// Explicit diagnostic limits prevent malformed commands from allocating
	// an unbounded worker pool, descriptor set, page queue or device atlas.
	int Count = 3 + static_cast<int>(Line.Has("gpu-dump"));
	const auto Limit = [&](const char* Key, U32 Max, U32& Value)
	{
		if (!Line.Has(Key)) return true;
		++Count;
		const auto Text = Line.Get(Key);
		const auto* End = Text.data()+Text.size();
		const auto [Ptr,Ec] = std::from_chars(Text.data(),End,Value);
		return Ec == std::errc{} && Ptr == End && Value && Value <= Max;
	};
	return Limit("batch-pages",256,Out.BatchPages) && Limit("io-pages",4096,Out.IoPages) &&
		Limit("io-workers",32,Out.Workers) && Out.Workers <= Out.IoPages &&
		Argc == Count+1 && Line.OptionCount() == static_cast<std::size_t>(Count) &&
		Line.GetPositionals().empty() && Line.Get("scene-dir").find_first_not_of(" \t\r\n") != std::string::npos &&
		FContentHash256::FromHexString(Line.Get("scene-revision"),Revision) && Revision.IsValid() &&
		std::any_of(Argv+1,Argv+Argc,[](const char* Arg)
			{ return Arg && std::string_view(Arg) == "--inspect-page-streaming"; });
}

struct FItem
{
	std::size_t ResourceIndex{};
	const FVirtualPage* Page{};
	U32 Width{}, Height{}, X{}, Y{};
	U64 BufferOffset{}, StagingOffset{}, ResourceGeneration{};
	FVirtualReadRange Range{};
	FReadTicket Read;
	std::span<const std::byte> Data;
};

struct FBatch
{
	FTransferTicket Upload, Readback;
	U64 Frame{}, Bytes{};
	FRHIFrameReceipt Receipt;
	FSlotUse Physical;
	std::vector<FItem> Items;
};

struct FReport
{
	std::ostringstream Pages;
	U64 Count{}, Pinned{}, Images{}, Bytes{}, Frames{}, PeakPending{}, PeakTransferBytes{}, Reuses{};
	U64 PeakBatchBytes{}, OpenBytes{}, OpenRanges{}, DeviceGeneration{}, MaxPage{}, MaxStored{};
	U64 BufferPoolBytes{}, ImagePoolBytes{}, QueuedBytes{}, ReadbackBytes{}, UploadedBytes{};
	FReadStats IO;
	FReadBudget ReadBudget;
	FTransferBudget Transfer;
	std::string Error;

	bool Fail(std::string Reason)
	{
		Error = std::move(Reason);
		return false;
	}
};

/// Reusable external resources of this diagnostic consumer. Transfer
/// directions are independent: normal page installation needs only Upload.
/// Slots occupied by earlier frames are not overwritten until retirement.
class FTransport final : public IRenderFeature
{
public:
	FPageTransferRing Upload, Readback;
	FTransferBudget Budget;
	FRHIBufferDesc BufferDesc;
	FRHITextureDesc ImageDesc;
	U32 Columns{}, PitchX{}, PitchY{};
	FBatch* Current{};
	bool Closed{};

	bool Size(const FLoadedRenderScene& Scene, const FOptions& Options, FReport& Report, U32 Frames)
	{
		bool HasGeometry = false;
		for (const auto& Resource : Scene.Resources)
		{
			const auto* Texture = std::get_if<TextureBuilder::FDirectory>(&Resource.Directory);
			if (!Texture) HasGeometry = true;
			else for (const auto& P : Texture->Pages)
			{
				PitchX = (std::max)(PitchX,P.PhysicalWidth);
				PitchY = (std::max)(PitchY,P.PhysicalHeight);
			}
			for (const auto& P : Resource.Reader.GetDirectory()->Pages)
			{
				Report.MaxPage = (std::max)(Report.MaxPage,P.LogicalBytes);
				Report.MaxStored = (std::max)(Report.MaxStored,P.StoredBytes);
			}
		}
		const U64 Slots = U64{Frames}*Options.BatchPages;
		// Per-allocation diagnostic ceilings. Pool storage, mapped staging,
		// readback and in-flight decoded payloads have independent ledgers.
		constexpr U64 Limit = 256ull<<20;
		if (!Slots || !Report.MaxPage || Report.MaxPage > Limit/Slots ||
			Report.MaxPage > Limit/Options.IoPages || Report.MaxStored > Limit/Options.IoPages)
			return Report.Fail("PageStreamingBudgetExceeded");
		Report.ReadBudget = {Options.Workers,Options.IoPages,Options.IoPages*Report.MaxStored,
			Options.IoPages*Report.MaxPage};
		Report.Transfer = Budget = {Frames,Options.BatchPages,Options.BatchPages*Report.MaxPage};
		if (HasGeometry)
		{
			Report.BufferPoolBytes = Slots*GP::KPageBytes;
			if (Report.BufferPoolBytes > Limit) return Report.Fail("PageStreamingBufferPoolTooLarge");
			BufferDesc = { Report.BufferPoolBytes,
				ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly,"Coverage.Geometry" };
		}
		if (PitchX)
		{
			Columns = 1;
			while (U64{Columns}*Columns < Slots) ++Columns;
			const U64 Width = U64{Columns}*PitchX, Height = ((Slots+Columns-1)/Columns)*PitchY;
			if (Width > INT32_MAX || Height > INT32_MAX || Width*Height > Limit/4)
				return Report.Fail("PageStreamingImagePoolTooLarge");
			Report.ImagePoolBytes = Width*Height*4;
			ImageDesc = {static_cast<U32>(Width),static_cast<U32>(Height),1,ERHIFormat::R8G8B8A8_UNorm,
				ERHITextureUsage::Sampled | ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst,
				"Coverage.Texture"};
		}
		return true;
	}

	std::string_view GetName() const noexcept override { return "Coverage.Transfer"; }
	bool InitializeResources(IRenderService&, IRHI& Rhi) override
	{
		if (BufferDesc.SizeBytes) Buffer = Rhi.CreateBuffer(BufferDesc);
		if (PitchX) Image = Rhi.CreateTexture(ImageDesc);
		if ((!BufferDesc.SizeBytes || Buffer.IsValid()) && (!PitchX || Image.IsValid()) &&
			Upload.Initialize(Rhi,ETransfer::Upload,Budget) &&
			Readback.Initialize(Rhi,ETransfer::Readback,Budget)) return true;
		ReleaseResources(Rhi);
		return false;
	}
	void ReleaseResources(IRHI& Rhi) override
	{
		const bool ReleasedUpload = Upload.Close();
		Closed = Readback.Close() && ReleasedUpload;
		if (Image.IsValid()) Rhi.DestroyTexture(Image);
		if (Buffer.IsValid()) Rhi.DestroyBuffer(Buffer);
	}

	void SetupPasses(IRDGBuilder& Graph, const FFrameAdvance& Adv) override
	{
		if (!Current || Current->Frame != Adv.Frame || !Record(Graph,*Current,Adv.Slot)) Graph.FailFrame();
	}

private:
	FRHIBufferHandle Buffer;
	FRHITextureHandle Image;
	ERHIBufferState BufferState{};
	ERHITextureState ImageState{};

	bool Record(IRDGBuilder& Graph, FBatch& Batch, std::size_t Slot)
	{
		if (!Upload.Open(Slot,Batch.Upload) || !Readback.Open(Slot,Batch.Readback)) return false;
		FRDGBufferHandle B;
		FRDGTextureHandle T;
		U32 Position = Batch.Upload.Index*Budget.CopiesPerLane;
		for (auto& Item : Batch.Items)
		{
			FPageTarget Target{};
			if (Item.Width)
			{
				if (!T.IsValid()) T = Graph.ImportExternalTexture(ImageDesc.DebugName,Image,ImageDesc,ImageState);
				Item.X = (Position%Columns)*PitchX;
				Item.Y = (Position/Columns)*PitchY;
				Target.Texture = T;
				Target.Region.DstOffset = {static_cast<std::int32_t>(Item.X),static_cast<std::int32_t>(Item.Y),0};
				Target.Region.Extent = {Item.Width,Item.Height,1};
			}
			else
			{
				if (!B.IsValid()) B = Graph.ImportExternalBuffer(BufferDesc.DebugName,Buffer,BufferDesc,BufferState);
				Target.Buffer = B;
				Target.Offset = Item.BufferOffset = U64{Position}*GP::KPageBytes;
			}
			++Position;
			U64 Mirror{};
			if (!Upload.Stage(Batch.Upload,Graph,Target,Item.Data,Item.StagingOffset) ||
				!Readback.Capture(Batch.Readback,Graph,Target,Item.Data.size(),Mirror) ||
				Mirror != Item.StagingOffset) return false;
			Batch.Bytes += Item.Data.size();
		}
		if (!Upload.Record(Batch.Upload,Graph) || !Readback.Record(Batch.Readback,Graph)) return false;
		Graph.OnFrameSubmitted([this,B,T](const FRHIFrameReceipt& Receipt)
		{
			if (!Receipt.Epoch) return;
			if (B.IsValid()) BufferState = ERHIBufferState::TransferSrc;
			if (T.IsValid()) ImageState = ERHITextureState::TransferSrc;
		});
		return true;
	}
};

using FRevision = std::shared_ptr<const FLoadedRenderScene>;

// Enumerating every page is specific to this probe. All pinned bytes come
// directly from OpenRenderScene. Even nonresident pages are charged once.
struct FInput
{
	const FRevision& Scene;
	const FRenderSceneOpenTrace& Trace;
	FPageReadQueue& IO;
	std::size_t Resource{}, PageIndex{};
	std::vector<FItem> Window;

	bool Fill(U32 Limit, FReport& Report)
	{
		while (Resource < Scene->Resources.size() && Window.size() < Limit)
		{
			const auto& R = Scene->Resources[Resource];
			const auto& D = *R.Reader.GetDirectory();
			if (PageIndex == D.Pages.size())
			{
				++Resource;
				PageIndex = 0;
				continue;
			}
			FItem I;
			I.ResourceIndex = Resource;
			I.ResourceGeneration = Resource+1;
			I.Page = &D.Pages[PageIndex];
			const auto& Page = *I.Page;
			if (const auto* Tex = std::get_if<TextureBuilder::FDirectory>(&R.Directory))
			{
				if (!Page.Id || Page.Id > Tex->Pages.size()) return Report.Fail("InvalidTexturePageId");
				const auto& Info = Tex->Pages[Page.Id-1];
				I.Width = Info.PhysicalWidth;
				I.Height = Info.PhysicalHeight;
				if (Info.PageId != Page.Id || U64{I.Width}*I.Height*4 != Page.LogicalBytes)
					return Report.Fail("InvalidTexturePageSize");
			}
			else if (Page.LogicalBytes > GP::KPageBytes) return Report.Fail("InvalidGeometryPageSize");
			const auto It = std::find_if(R.Pinned.begin(),R.Pinned.end(),
				[&](const auto& Resident){ return Resident.Id == Page.Id; });
			if (It != R.Pinned.end())
			{
				I.Data = It->Bytes;
				const auto& Ranges = Trace.Resources[Resource];
				if (Ranges.size() != R.Pinned.size()+2) return Report.Fail("MissingPinnedRange");
				I.Range = Ranges[2+static_cast<std::size_t>(It-R.Pinned.begin())];
			}
			else
			{
				const std::shared_ptr<const FVirtualResourceReader> Reader(Scene,&R.Reader);
				const auto Result = IO.Request(Reader,I.ResourceGeneration,Page.Id,I.Read);
				if (Result == ERequest::Full) break;
				if (Result != ERequest::Started) return Report.Fail("PageRequestRejected");
			}
			Window.push_back(std::move(I));
			++PageIndex;
		}
		return true;
	}

	bool Gather(U32 Limit, FBatch& Batch, FReport& Report)
	{
		for (std::size_t K=0; K<Window.size() && Batch.Items.size()<Limit;)
		{
			auto& Item = Window[K];
			const auto& D = *Scene->Resources[Item.ResourceIndex].Reader.GetDirectory();
			const auto& P = *Item.Page;
			if (Item.Read.Serial)
			{
				const auto* Done = IO.Inspect(Item.Read);
				if (!Done) { ++K; continue; }
				if (!Done->Valid || Done->Key != FPageKey{D.Identity,D.DirectoryHash,Item.ResourceGeneration,P.Id})
					return Report.Fail(std::format("resource {} page {} failed range read or digest",
						D.Identity.BuildKey.ToHexString(),P.Id));
				Item.Range = Done->Range;
				Item.Data = Done->Bytes;
			}
			if (Item.Data.size() != P.LogicalBytes || Item.Range.Bytes != P.StoredBytes ||
				Item.Range.Offset != D.Chunks[P.ChunkIndex].FileOffset+P.ChunkOffset)
				return Report.Fail("InvalidPageRange");
			Batch.Items.push_back(std::move(Item));
			if (K+1 != Window.size()) Window[K] = std::move(Window.back());
			Window.pop_back();
		}
		return true;
	}
};

bool Submit(FTaskSystem& Tasks, IRenderService& Render, FTransport& Transport,
	FPageReadQueue& IO, FBatch& Batch, FReport& Report)
{
	const auto Adv = Tasks.Advance(Tasks.Frame()+1);
	Batch.Frame = Adv.Frame;
	Transport.Current = &Batch;
	Render.BuildFrame(Tasks,Adv);
	const auto Task = Render.GetLastSubmitTaskHandle();
	if (Task.IsValid()) Tasks.Wait(Task);
	Transport.Current = nullptr;
	Batch.Receipt = Render.GetLastFrameReceipt();
	if (!Task.IsValid() || Batch.Receipt.DeviceGeneration != Report.DeviceGeneration ||
		Batch.Receipt.Slot != Adv.Slot || !Batch.Physical.Extend(Batch.Receipt) ||
		Batch.Receipt.PresentStatus != ERHIPresentStatus::NotRequested)
		return Report.Fail(std::format("PageSubmissionRejected frame {}",Adv.Frame));
	// The staging copy now owns a different allocation. No host input
	// remains referenced by any command, even while that copy is in flight.
	for (auto& Item : Batch.Items)
	{
		Item.Data = {};
		if (Item.Read.Serial && !IO.Release(Item.Read)) return Report.Fail("StalePageReadTicket");
	}
	++Report.Frames;
	if (Report.Frames > Report.Transfer.Lanes) ++Report.Reuses;
	Report.UploadedBytes += Batch.Bytes;
	Report.QueuedBytes += Batch.Bytes;
	Report.PeakTransferBytes = (std::max)(Report.PeakTransferBytes,Report.QueuedBytes);
	Report.PeakBatchBytes = (std::max)(Report.PeakBatchBytes,Batch.Bytes);
	return true;
}

bool Consume(const FRevision& Scene, FTransport& Transport, std::FILE* Dump,
	FBatch& Batch, U64 Completed, FReport& Report)
{
	if (!Batch.Physical.Complete(Report.DeviceGeneration,Completed) ||
		!Transport.Upload.Ready(Batch.Upload) || !Transport.Readback.Ready(Batch.Readback))
		return Report.Fail("PageCompletionMismatch");
	std::vector<std::byte> Bytes(Batch.Bytes);
	if (!Transport.Readback.Read(Batch.Readback,Bytes)) return Report.Fail("PageReadbackFailed");
	Report.ReadbackBytes += Bytes.size();
	for (const auto& I : Batch.Items)
	{
		const auto& D = *Scene->Resources[I.ResourceIndex].Reader.GetDirectory();
		const auto Span = std::span(Bytes).subspan(I.StagingOffset,I.Page->LogicalBytes);
		const auto SHA = ComputeSha256(Span);
		if (SHA != I.Page->LogicalHash)
			return Report.Fail(std::format("GPU mismatch at resource {} page {}",I.ResourceIndex,I.Page->Id));
		if (Dump && std::fwrite(Span.data(),1,Span.size(),Dump) != Span.size()) return Report.Fail("PageDumpFailed");
		Report.Pages << std::format(
			R"({}{{"resourceIndex":{},"buildKey":"{}","directoryHash":"{}","pageId":"{}","pinned":{},)"
			R"("resourceGeneration":{},"request":{},"offset":{},"storedBytes":{},"bytes":{},"sha256":"{}",)"
			R"("dumpOffset":{},"frame":{},"slot":{},"epoch":{},"completed":{},"ringIndex":{},"generation":{},)"
			R"("readbackIndex":{},"readbackGeneration":{},"stagingOffset":{},"bufferOffset":{},)"
			R"("x":{},"y":{},"width":{},"height":{}}})",
			Report.Count ? "," : "",I.ResourceIndex,D.Identity.BuildKey.ToHexString(),D.DirectoryHash.ToHexString(),
			I.Page->Id,!I.Read.Serial,I.ResourceGeneration,I.Read.Serial,I.Range.Offset,I.Range.Bytes,Span.size(),
			SHA.ToHexString(),Report.Bytes,Batch.Frame,Batch.Receipt.Slot,Batch.Receipt.Epoch,Completed,
			Batch.Upload.Index,Batch.Upload.Generation,Batch.Readback.Index,Batch.Readback.Generation,
			I.StagingOffset,I.BufferOffset,I.X,I.Y,I.Width,I.Height);
		++Report.Count;
		if (!I.Read.Serial) ++Report.Pinned;
		if (I.Width) ++Report.Images;
		Report.Bytes += Span.size();
	}
	Report.QueuedBytes -= Batch.Bytes;
	return (Transport.Readback.Retire(Batch.Readback) && Transport.Upload.Retire(Batch.Upload)) ||
		Report.Fail("PageRetirementFailed");
}

bool Run(const FRevision& Scene, const FRenderSceneOpenTrace& Trace, IRHI& Rhi, IRenderService& Render,
	FTaskSystem& Tasks, FTransport& Transport, FPageReadQueue& IO, std::FILE* Dump, FReport& Report)
{
	if (!IO.Start(Report.ReadBudget)) return Report.Fail("PageReadQueueFailed");
	FInput Input{Scene,Trace,IO,0,0,{}};
	std::deque<FBatch> Pending;
	auto Progress = FClock::now();
	while (Input.Resource < Scene->Resources.size() || !Input.Window.empty() || !Pending.empty())
	{
		if (!Input.Fill(Report.ReadBudget.Requests,Report)) return false;
		if (Pending.size() < Report.Transfer.Lanes)
		{
			FBatch Batch;
			if (!Input.Gather(Report.Transfer.CopiesPerLane,Batch,Report)) return false;
			if (!Batch.Items.empty())
			{
				if (!Submit(Tasks,Render,Transport,IO,Batch,Report)) return false;
				Pending.push_back(std::move(Batch));
				Report.PeakPending = (std::max<U64>)(Report.PeakPending,Pending.size());
				Progress = FClock::now();
				continue;
			}
		}
		if (!Pending.empty())
		{
			if (!Rhi.PollFrameEpochs() || Rhi.GetDeviceGeneration() != Report.DeviceGeneration)
				return Report.Fail("PageDeviceCompletionFailed");
			const auto Completed = Rhi.GetCompletedFrameEpoch();
			if (Completed >= Pending.front().Receipt.Epoch)
			{
				if (!Consume(Scene,Transport,Dump,Pending.front(),Completed,Report)) return false;
				Pending.pop_front();
				Progress = FClock::now();
				continue;
			}
		}
		// Only the coverage tool drives the queues to exhaustion. Both
		// production APIs instead report insufficient capacity or not ready.
		if (FClock::now()-Progress > std::chrono::seconds(30)) return Report.Fail("PageTransportStalled");
		std::this_thread::yield();
	}
	return true;
}

bool Verify(const FRevision& Scene, const FRenderSceneOpenTrace& Trace, IRHI& Rhi, IRenderService& Render,
	FTaskSystem& Tasks, const FOptions& Options, std::FILE* Dump, FReport& Report)
{
	const auto Frames = Tasks.FramesInFlight();
	FTransport Transport;
	if (!Frames || Frames > UINT32_MAX || !Transport.Size(*Scene,Options,Report,static_cast<U32>(Frames)))
		return false;
	if (!Render.RegisterFeature(&Transport)) return Report.Fail("PageFeatureRegistrationFailed");
	FPageReadQueue IO;
	Report.DeviceGeneration = Rhi.GetDeviceGeneration();
	bool OK = Run(Scene,Trace,Rhi,Render,Tasks,Transport,IO,Dump,Report);
	IO.Shutdown();
	Report.IO = IO.GetStats();
	// Failure cleanup only. A normal run has already polled every receipt.
	if (!OK) Rhi.WaitIdle();
	if (!Render.UnregisterFeature(&Transport) || !Transport.Closed) return Report.Fail("PageFeatureTeardownFailed");
	if (!OK) return false;
	U64 Expected{}, Resident{};
	for (const auto& R : Scene->Resources)
	{
		Expected += R.Reader.GetDirectory()->Pages.size();
		Resident += R.Pinned.size();
	}
	return (Report.Count == Expected && Report.Pinned == Resident && Report.IO.Requests == Expected-Resident &&
		Report.IO.ReadRanges == Report.IO.Requests && Report.Bytes == Report.UploadedBytes &&
		Report.ReadbackBytes == Report.Bytes && !Report.QueuedBytes && Report.Pages.good()) ||
		Report.Fail("PageCoverageMismatch");
}
} // namespace

int RunPageStreamingInspection(int Argc, char** Argv, const FCommandLine& Line, const Fs::path& ProgramDirectory)
{
	FContentHash256 Revision;
	FOptions Options;
	if (!ParseOptions(Argc,Argv,Line,Options,Revision)) return Fail("InvalidPageStreamingArguments");
	const auto Root = Line.Get("scene-dir");
	FEngineRuntime Runtime;
	if (!Initialize(Runtime,Argc,Argv,ProgramDirectory,
		{"Paths","Config","Log","VFS","Platform","ShaderProgram","RHI","Render"}) ||
		!GetVFS() || !GetVFS()->MountPhysical("/",Root,0,true).IsValid())
		return Fail("PageStreamingRuntimeFailed");
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	auto* Shaders = GetShaderProgramLibrary();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	if (!Rhi || !Render || !Shaders || !Tasks || !Pool) return Fail("PageStreamingServicesMissing");
	FReport R;
	if (!Shaders->LoadLibraryFromFile(ProjectImport::ToUtf8Text(ProgramDirectory/"ShaderLibrary.bin"),
		KShaderRevision,&R.Error)) return Fail(R.Error);
	auto Scene = std::make_shared<FLoadedRenderScene>();
	FRenderSceneOpenTrace Trace;
	if (!OpenRenderScene(*GetVFS(),"/",Revision,*Scene,R.Error,&Trace)) return Fail(R.Error);
	R.OpenBytes = Trace.Index.Bytes;
	R.OpenRanges = 1;
	for (const auto& Ranges : Trace.Resources)
		for (const auto& Range : Ranges)
		{
			R.OpenBytes += Range.Bytes;
			++R.OpenRanges;
		}
	std::FILE* Dump = nullptr;
	auto File = ProjectImport::PathFromText(Line.Get("gpu-dump"));
	if (Line.Has("gpu-dump") && !OpenSceneDump(ProjectImport::PathFromText(Root),File,Dump))
		return Fail("PageDumpRequiresNewFileOutsideScene");
	const auto Frames = Tasks->FramesInFlight();
	bool OK = Rhi->InitializeForPlatform(Frames,Pool->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Pool,Frames);
	const auto BaseUpload = Rhi->GetBlockingUploadCount();
	const auto BaseRead = Rhi->GetReadbackCount();
	const auto BaseWait = Rhi->GetWaitIdleCount();
	const auto Start = FClock::now();
	if (OK) OK = Verify(Scene,Trace,*Rhi,*Render,*Tasks,Options,Dump,R);
	else R.Error = "PageStreamingDeviceFailed";
	const auto Elapsed = std::chrono::duration<double,std::milli>(FClock::now()-Start).count();
	const auto Blocking = Rhi->GetBlockingUploadCount()-BaseUpload;
	const auto Reads = Rhi->GetReadbackCount()-BaseRead;
	const auto Waits = Rhi->GetWaitIdleCount()-BaseWait;
	if (Dump && std::fclose(Dump)) OK = R.Fail("PageStreamingDumpCloseFailed");
	Render->Shutdown();
	const auto Live = Rhi->GetLiveResourceCount();
	Rhi->ShutdownDevice();
	const auto Reclaimed = Rhi->GetLastReclaimedLeakCount();
	const auto Errors = Rhi->GetValidationErrorCount(), Warnings = Rhi->GetValidationWarningCount();
	if (OK && (Blocking || Reads || Waits || Live || Reclaimed || Errors || Warnings))
		OK = R.Fail("PageStreamingValidationOrLifetimeFailed");
	if (!OK && Dump)
	{
		std::error_code Ignored;
		Fs::remove(File,Ignored);
	}
	const auto& IO = R.IO;
	return WriteJson(std::format(
		R"({{"ok":{},"error":{},"version":1,"sceneRevision":"{}","deviceGeneration":{},"elapsedMs":{},)"
		R"("pageCount":{},"pinnedPages":{},"imagePages":{},"bufferPages":{},"openBytes":{},"openRanges":{},)"
		R"("readBytes":{},"readRanges":{},"decodedBytes":{},"readFailures":{},"ioPages":{},"ioWorkers":{},)"
		R"("ioStoredBudget":{},"ioDecodedBudget":{},"peakRequests":{},"peakStoredBytes":{},"peakDecodedBytes":{},)"
		R"("frames":{},"ringSize":{},"peakPending":{},"reuses":{},"batchPages":{},"bytesPerLane":{},)"
		R"("peakBatchBytes":{},"peakTransferBytes":{},"bufferPoolBytes":{},"imagePoolBytes":{},)"
		R"("uploadedBytes":{},"readbackBytes":{},"dumpBytes":{},"blockingUploads":{},"blockingReadbacks":{},)"
		R"("waitIdle":{},"validationErrors":{},"validationWarnings":{},"liveGpuResourcesBeforeShutdown":{},)"
		R"("reclaimedGpuLeaks":{},"pages":[{}]}})",
		OK,JsonQuoted(R.Error),Revision.ToHexString(),R.DeviceGeneration,Elapsed,
		R.Count,R.Pinned,R.Images,R.Count-R.Images,R.OpenBytes,R.OpenRanges,
		IO.ReadBytes,IO.ReadRanges,IO.DecodedBytes,IO.Failed,Options.IoPages,Options.Workers,
		R.ReadBudget.StoredBytes,R.ReadBudget.DecodedBytes,IO.PeakRequests,IO.PeakStored,IO.PeakDecoded,
		R.Frames,R.Transfer.Lanes,R.PeakPending,R.Reuses,Options.BatchPages,R.Transfer.BytesPerLane,
		R.PeakBatchBytes,R.PeakTransferBytes,R.BufferPoolBytes,R.ImagePoolBytes,
		R.UploadedBytes,R.ReadbackBytes,Dump && OK ? R.Bytes : 0,Blocking,Reads,
		Waits,Errors,Warnings,Live,Reclaimed,R.Pages.view()),OK ? 0 : 1);
}
} // namespace Maho::Inspection
