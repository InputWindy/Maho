/// Diagnostic UVs are the only demand input. The host never derives virtual
/// page IDs from probe coordinates, nor samples the texture on the CPU.
#include "TextureResidencyInspection.h"
#include "InspectionHost.h"
#include "ResidencyInspection.h"

#include <TextureGpu/ITextureGpu.h>
#include <TextureGpu/TextureStream.h>
#include <ProjectImporter/RenderSceneLoading.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <set>

namespace Maho::Inspection
{
namespace
{
using namespace TextureGpu;
namespace Fs = std::filesystem;

struct FOptions
{
	U32 Pool{}, RequestedPool{}, Batch = 32, IoPages = 32, Workers = 2, FeedbackLimit = UINT32_MAX, MaxProbes{};
	std::vector<std::vector<FProbe>> Views;
};

struct FReport : FResidencyReport
{
	FStreamStats Stats;
	U64 PinnedPages{}, DumpBytes{}, VerifiedBytes{};
	std::FILE* Dump{};
	std::ostringstream Decisions;
};

template<class T>
bool Number(std::string_view Text, T& Out)
{
	if (Text.empty()) return false;
	const auto* End = Text.data()+Text.size();
	const auto [Ptr,Ec] = std::from_chars(Text.data(),End,Out);
	return Ec == std::errc{} && Ptr == End;
}

bool Parse(int Argc, char** Argv, const FCommandLine& Line, FOptions& Out, FContentHash256& Revision)
{
	int Count = 3 + static_cast<int>(Line.Has("gpu-dump")) + static_cast<int>(Line.Has("probes"));
	const auto Limit = [&](const char* Key, U32 Max, U32& Value)
	{
		if (!Line.Has(Key)) return true;
		++Count;
		return Number(Line.Get(Key),Value) && Value && Value <= Max;
	};
	return Limit("pool-pages",UINT32_MAX,Out.Pool) && Limit("batch-pages",256,Out.Batch) &&
		Limit("feedback-pages",UINT32_MAX,Out.FeedbackLimit) && Limit("io-pages",4096,Out.IoPages) &&
		Limit("io-workers",32,Out.Workers) && Out.Workers <= Out.IoPages &&
		Argc == Count+1 && Line.OptionCount() == static_cast<std::size_t>(Count) &&
		Line.GetPositionals().empty() && Line.Get("scene-dir").find_first_not_of(" \t\r\n") != std::string::npos &&
		FContentHash256::FromHexString(Line.Get("scene-revision"),Revision) && Revision.IsValid() &&
		std::any_of(Argv+1,Argv+Argc,[](const char* Arg)
			{ return Arg && std::string_view(Arg) == "--inspect-texture-residency"; });
}

bool ParseProbe(std::string_view Row, FProbe& P)
{
	const auto Field = [&Row](auto& Value)
	{
		const auto Start = Row.find_first_not_of(" \t\r");
		if (Start == Row.npos) return false;
		Row.remove_prefix(Start);
		const auto Token = Row.substr(0,Row.find_first_of(" \t\r"));
		Row.remove_prefix(Token.size());
		return Number(Token,Value);
	};
	if (!Field(P.Resource) || !Field(P.Layer) || !Field(P.U) || !Field(P.V) || !Field(P.Lod) ||
		!Field(P.DuDx) || !Field(P.DvDx) || !Field(P.DuDy) || !Field(P.DvDy) || !Field(P.Gradients) ||
		!Field(P.Anisotropy) || !Field(P.Threshold) || Row.find_first_not_of(" \t\r") != Row.npos)
		return false;
	for (float F : {P.U,P.V,P.Lod,P.DuDx,P.DvDx,P.DuDy,P.DvDy,P.Threshold})
		if (!std::isfinite(F)) return false;
	return P.Gradients <= 1 && P.Anisotropy && P.Anisotropy <= 16 && P.Threshold >= 0 && P.Threshold <= 1;
}

bool ReadViews(const FCommandLine& Line, FOptions& Options, FReport& Report)
{
	if (!Line.Has("probes")) return true;
	const auto File = ProjectImport::PathFromText(Line.Get("probes"));
	std::error_code Ec;
	const auto Size = Fs::file_size(File,Ec);
	if (Ec || !Size || Size > (16ull<<20)) return Report.Fail("InvalidTextureProbeFile");
	std::ifstream Input(File,std::ios::binary);
	std::string Bytes(static_cast<std::size_t>(Size),'\0');
	if (!Input.read(Bytes.data(),static_cast<std::streamsize>(Size)) || Input.peek()!=EOF)
		return Report.Fail("TextureProbeReadFailed");

	std::string_view Text = Bytes;
	bool Next = true;
	U32 Count{}, N{};
	while (!Text.empty())
	{
		++N;
		const auto Row = Text.substr(0,Text.find('\n'));
		Text.remove_prefix((std::min)(Row.size()+1,Text.size()));
		if (Row.find_first_not_of(" \t\r") == Row.npos)
		{
			Next = true;
			continue;
		}
		if (Next) Options.Views.emplace_back();
		Next = false;
		if (++Count > 65536 || Options.Views.size() > 256) return Report.Fail("TextureProbeBudgetExceeded");
		if (!ParseProbe(Row,Options.Views.back().emplace_back()))
			return Report.Fail(std::format("InvalidTextureProbe row {}",N));
	}
	return Count || Report.Fail("MissingTextureProbes");
}

struct FRegistry
{
	std::vector<FStreamResource> Resources;
	std::map<std::pair<U32,U32>,FVirtualReadRange> Pins;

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
		U64 PageCount{}, MaxStored{}, MaxDecoded{};
		const bool Default = Options.Views.empty();
		if (Default) Options.Views.emplace_back();
		for (std::size_t I=0; I<Scene->Resources.size(); ++I)
		{
			const auto& Source = Scene->Resources[I];
			const auto* D = std::get_if<TextureBuilder::FDirectory>(&Source.Directory);
			if (!D) continue;
			const auto Id = static_cast<U32>(Resources.size());
			auto& R = Resources.emplace_back();
			// Generations are unique for this immutable one-shot deployment.
			// Aliasing shared pointers retain the revision, reader and pinned bytes.
			R.Generation = I+1;
			R.Reader = {Scene,&Source.Reader};
			R.Directory = {Scene,D};
			if (Trace.Resources[I].size() != 2+Source.Pinned.size()) return Report.Fail("TextureReadTraceMismatch");
			for (const auto& P : Source.Pinned)
			{
				if (!P.Id || P.Id > D->Pages.size() || P.Id > UINT32_MAX) return Report.Fail("InvalidTexturePin");
				const auto Page = static_cast<U32>(P.Id);
				Pins[{Id,Page}] = Trace.Resources[I][2+R.Pinned.size()];
				R.Pinned.push_back({Page,P.Bytes});
			}
			const auto& Directory = *R.Reader->GetDirectory();
			for (const auto& P : Directory.Pages)
			{
				MaxStored = (std::max)(MaxStored,P.StoredBytes);
				MaxDecoded = (std::max)(MaxDecoded,P.LogicalBytes);
			}
			Report.Registry << std::format(
				R"({}{{"resource":{},"sceneIndex":{},"generation":{},"buildKey":"{}","directoryHash":"{}",)"
				R"("width":{},"height":{},"tile":{},"border":{},"layers":{},"mips":{},"firstResidentMip":{},)"
				R"("pinnedPages":{},"pages":{}}})",
				Id ? "," : "",Id,I,R.Generation,Directory.Identity.BuildKey.ToHexString(),
				Directory.DirectoryHash.ToHexString(),D->Width,D->Height,D->TileSize,D->BorderSize,
				D->Layers.size(),D->Mips.size(),D->FirstResidentMip,R.Pinned.size(),D->Pages.size());
			Report.PinnedPages += R.Pinned.size();
			PageCount += D->Pages.size();
			if (Default) Options.Views.front().push_back({Id,0,R.Generation,0.5f,0.5f});
		}
		if (!PageCount) return Report.Fail("SceneHasNoTextures");
		constexpr U64 MaxQueue = 256ull<<20;
		if (PageCount > UINT32_MAX || !MaxStored || !MaxDecoded ||
			(std::max)(MaxStored,MaxDecoded) > MaxQueue/Options.IoPages)
			return Report.Fail("TextureReadBudgetExceeded");
		Report.Budget = {Options.Workers,Options.IoPages,Options.IoPages*MaxStored,Options.IoPages*MaxDecoded};
		// No logical page can occupy two slots. Keep the user's budget
		// separately from the useful physical capacity handed to both owners.
		Options.RequestedPool = Options.Pool;
		if (!Options.Pool || Options.Pool>PageCount) Options.Pool = static_cast<U32>(PageCount);
		if (Report.PinnedPages > Options.Pool)
			return Report.Fail(std::format("TexturePinnedBudgetExceeded required {}",Report.PinnedPages));
		for (auto& View : Options.Views)
		{
			Options.MaxProbes = (std::max)(Options.MaxProbes,static_cast<U32>(View.size()));
			for (auto& P : View)
			{
				if (P.Resource >= Resources.size() || P.Layer >= Resources[P.Resource].Directory->Layers.size())
					return Report.Fail("InvalidTextureProbeReference");
				P.Generation = Resources[P.Resource].Generation;
			}
		}
		return true;
	}
};

struct FBatch
{
	FTextureFrame Gpu;
	FRHIFrameReceipt Receipt;
	U64 Frame{}, CompletedBefore{}, DemandGeneration{};
	U32 View{};
	std::string_view Stage;
	std::span<const FProbe> Requests;
	std::string Changes;
	bool Inspect{};
};

template<class T>
void Four(std::ostream& Out, const std::array<T,4>& V)
{
	Out << '[' << V[0] << ',' << V[1] << ',' << V[2] << ',' << V[3] << ']';
}

bool Color(const std::array<float,4>& Values)
{
	return std::all_of(Values.begin(),Values.end(),[](float F){ return std::isfinite(F); });
}

void Level(std::ostream& Out, const FLevelSample& L)
{
	Out << std::format(R"({{"requested":{},"page":{},"mip":{},"slot":{},"slotGeneration":{},)"
		R"("x":{},"y":{},"taps":)",L.Requested,L.Page,L.Mip,L.Slot,L.SlotGeneration,L.X,L.Y);
	Four(Out,L.Taps);
	Out << R"(,"rgba":)";
	Four(Out,L.Rgba);
	Out << '}';
}

// Export only the mapped rectangles, excluding all undefined atlas padding.
// Validate the physical readback against the independent MVRS logical digests.
bool EmitPages(const FRegistry& Registry, const FTextureResult& Result, FReport& Report, std::ostream& Out)
{
	if (!Result.Columns || !Result.SlotWidth || !Result.SlotHeight || Result.Mappings.empty() ||
		U64{Result.Width}*Result.Height != Result.Pool.size()/4 || Result.Pool.size()%4)
		return Report.Fail("InvalidTexturePoolShape");
	std::set<U32> Slots;
	std::set<std::pair<U32,U32>> Pages;
	std::vector<std::byte> Bytes;
	for (const auto& M : Result.Mappings)
	{
		if (M.Resource >= Registry.Resources.size() || !M.Page || !M.SlotGeneration ||
			!Slots.insert(M.Slot).second || !Pages.emplace(M.Resource,M.Page).second)
			return Report.Fail("InvalidTextureMapping");
		const auto& R = Registry.Resources[M.Resource];
		if (M.Page > R.Directory->Pages.size()) return Report.Fail("InvalidTexturePage");
		const auto& P = R.Directory->Pages[M.Page-1];
		const U64 X = U64{M.Slot%Result.Columns}*Result.SlotWidth, Y = U64{M.Slot/Result.Columns}*Result.SlotHeight;
		if (P.PhysicalWidth > Result.SlotWidth || P.PhysicalHeight > Result.SlotHeight ||
			X+P.PhysicalWidth > Result.Width || Y+P.PhysicalHeight > Result.Height)
			return Report.Fail("InvalidPhysicalTextureRectangle");
		Bytes.clear();
		const U64 Pitch = U64{P.PhysicalWidth}*4;
		Bytes.reserve(Pitch*P.PhysicalHeight);
		for (U32 Row=0; Row<P.PhysicalHeight; ++Row)
		{
			const auto* Src = Result.Pool.data()+((Y+Row)*Result.Width+X)*4;
			Bytes.insert(Bytes.end(),Src,Src+Pitch);
		}
		const auto Sha = ComputeSha256(Bytes);
		if (Sha != R.Reader->GetDirectory()->Pages[M.Page-1].LogicalHash)
			return Report.Fail(std::format("TexturePoolMismatch resource {} page {}",M.Resource,M.Page));
		if (Report.Dump && std::fwrite(Bytes.data(),1,Bytes.size(),Report.Dump)!=Bytes.size())
			return Report.Fail("TextureDumpWriteFailed");
		Out << std::format(
			R"({}{{"resource":{},"page":{},"slot":{},"slotGeneration":{},"x":{},"y":{},"width":{},"height":{},)"
			R"("dumpOffset":{},"bytes":{},"sha256":"{}"}})",
			Pages.size()>1 ? "," : "",M.Resource,M.Page,M.Slot,M.SlotGeneration,X,Y,P.PhysicalWidth,
			P.PhysicalHeight,Report.DumpBytes,Bytes.size(),Sha.ToHexString());
		Report.VerifiedBytes += Bytes.size();
		if (Report.Dump) Report.DumpBytes += Bytes.size();
	}
	for (const auto& [Key,Range] : Registry.Pins)
		if (!Pages.contains(Key)) return Report.Fail("TexturePinnedMappingLost");
	return true;
}

bool EmitProbe(const FRegistry& Registry, const FBatch& B, const FTextureResult& Result, FReport& Report)
{
	std::ostringstream Out;
	Out << std::setprecision(std::numeric_limits<float>::max_digits10);
	Out << std::format(
		R"({{"stage":"{}","view":{},"epoch":{},"snapshot":{},"width":{},"height":{},"columns":{},)"
		R"("slotWidth":{},"slotHeight":{},"arguments":[{},{},{}],"mappings":[)",
		B.Stage,B.View,B.Receipt.Epoch,Result.Snapshot,Result.Width,Result.Height,Result.Columns,
		Result.SlotWidth,Result.SlotHeight,Result.Arguments[0],Result.Arguments[1],Result.Arguments[2]);
	if (!EmitPages(Registry,Result,Report,Out)) return false;
	Out << R"(],"samples":[)";
	U64 Contributions{};
	for (std::size_t I=0; I<Result.Samples.size(); ++I)
	{
		const auto& P = B.Requests[I];
		const auto& S = Result.Samples[I];
		if (!S.Count || S.Count>P.Anisotropy || (S.Levels!=1 && S.Levels!=2) || !std::isfinite(S.Lod) ||
			!Color(S.Rgba) || !Color(S.Fine.Rgba) || (S.Levels==2 && !Color(S.Coarse.Rgba)) ||
			S.Passed!=static_cast<U32>(S.Rgba[3]>=P.Threshold)) return Report.Fail("InvalidTextureSample");
		Contributions += S.Count*S.Levels;
		Out << std::format(
			R"({}{{"resource":{},"layer":{},"uv":[{},{}],"inputLod":{},"dx":[{},{}],"dy":[{},{}],)"
			R"("gradients":{},"anisotropy":{},"threshold":{},"lod":{},"count":{},"levels":{},"passed":{},"rgba":)",
			I ? "," : "",P.Resource,P.Layer,P.U,P.V,P.Lod,P.DuDx,P.DvDx,P.DuDy,P.DvDy,
			P.Gradients,P.Anisotropy,P.Threshold,S.Lod,S.Count,S.Levels,S.Passed);
		Four(Out,S.Rgba);
		Out << R"(,"fine":)";
		Level(Out,S.Fine);
		Out << R"(,"coarse":)";
		if (S.Levels==2) Level(Out,S.Coarse);
		else Out << "null";
		Out << '}';
	}
	U64 Requests{}, Hits{};
	for (const auto& F : Result.Feedback) { Requests += F.Requests; Hits += F.Hits; }
	if (Contributions!=Requests || Contributions!=Hits) return Report.Fail("TextureFeedbackCountMismatch");
	Out << "]}";
	if (!Out.good()) return Report.Fail("TextureProbeWriteFailed");
	if (!Report.Probes.view().empty()) Report.Probes << ',';
	Report.Probes << Out.view();
	Report.Samples += B.Requests.size();
	return true;
}

class FInspection final : public TResidencyInspection<FBatch,FTextureStream,ITextureResidency,FReport>
{
public:
	FInspection(IRHI& InRhi, IRenderService& InRender, FTaskSystem& InTasks, ITextureResidency& InDevice,
		const FRegistry& InRegistry, const FOptions& InOptions, FReport& InReport)
		: TResidencyInspection(InRhi,InRender,InTasks,InDevice,InReport,(std::min)(InOptions.Pool,InOptions.Batch)),
		  Registry(InRegistry), Options(InOptions)
	{
	}

	std::string_view GetName() const noexcept override { return "Texture.Residency"; }
	bool Run()
	{
		return Inspect(Registry.Resources,Options.Pool) && ((Report.Stats.Mapped == Report.Stats.SelectedPages &&
			Report.Decisions.good()) || Report.Fail("TextureInspectionIncomplete"));
	}

private:
	bool InitializeDevice() override
	{
		const auto MaxChanges = (std::max)(static_cast<U32>(Report.PinnedPages),BatchLimit);
		return Device.Initialize(Registry.Resources,Options.Pool,MaxChanges,Options.MaxProbes,Report.Error,
			Options.FeedbackLimit);
	}

	bool Record(IRDGBuilder& Graph, std::size_t Slot, FBatch& B) override
	{
		B.View = CurrentView;
		B.DemandGeneration = Generation;
		return Device.Record(Graph,Slot,Stream.Changes(),B.Requests,B.Inspect,B.Gpu,Report.Error,B.View);
	}

	bool Exercise() override
	{
		// Each view drives the next selection. Its initial probe sees the
		// current cache. Only the first view starts with the pinned set alone.
		for (const auto& View : Options.Views)
		{
			++CurrentView;
			if (!Probe("cold",View) || !Select(false) || !Apply("install") || !Probe("hot",View)) return false;
		}
		const auto& Last = Options.Views.back();
		return Select(true) && Apply("evict") && Probe("evicted",Last) && Select(false) &&
			Apply("reinstall") && Probe("reinstalled",Last);
	}

	bool Probe(std::string_view Stage, std::span<const FProbe> Probes)
	{
		FBatch B;
		B.Stage = Stage;
		B.Inspect = true;
		B.Requests = Probes;
		CompletedFeedback.clear();
		return Issue(std::move(B)) && Drain() && (!CompletedFeedback.empty() ||
			Report.Fail("MissingTextureFeedback"));
	}

	bool Select(bool Trim)
	{
		// A withdrawal is explicitly independent of the diagnostic hot
		// reread. Selection otherwise requires a full completed feedback batch.
		if (Trim) CompletedFeedback.clear();
		if (!Stream.Select(++Generation,CompletedFeedback,Report.Error,Trim)) return false;
		Report.AcceptedDemandGeneration = Generation;
		const auto S = Stream.Stats();
		Report.Decisions << std::format(
			R"({}{{"view":{},"generation":{},"feedbackEpoch":{},"trim":{},"requests":{},"misses":{},"hits":{},)"
			R"("uniqueDemands":{},"selectedPages":{},"requiredSlots":{},"accepted":{},"deferred":{}}})",
			Generation>1 ? "," : "",CurrentView,Generation,Trim ? 0ull : FeedbackEpoch,Trim,S.Requests,S.Misses,
			S.Hits,S.UniqueDemands,S.SelectedPages,S.RequiredSlots,S.Accepted,S.Deferred);
		return true;
	}

	void TraceChanges(FBatch& B) const override
	{
		std::ostringstream Rows;
		for (const auto& C : Stream.Changes())
		{
			const auto It = Registry.Pins.find({C.Resource,C.Page});
			const auto Range = It!=Registry.Pins.end() ? It->second : C.Range;
			Rows << std::format(
				R"({}{{"resource":{},"page":{},"slot":{},"slotGeneration":{},"bytes":{},)"
				R"("offset":{},"storedBytes":{},"lastUse":{},"retiredAt":{}}})",
				Rows.view().empty() ? "" : ",",C.Resource,C.Page,C.Slot,C.SlotGeneration,C.Data.size(),
				Range.Offset,Range.Bytes,C.LastUse,C.RetiredAt);
		}
		B.Changes = std::move(Rows).str();
	}

	bool Consume(const FBatch& B, U64 Completed) override
	{
		FTextureResult Result;
		const bool Decoded = Device.Consume(B.Gpu,Result,Report.Error);
		if (Decoded && (Result.Snapshot!=B.Gpu.Snapshot || Result.View!=B.View ||
			Result.Samples.size()!=B.Requests.size() || Result.Overflow || Result.Fault))
			return Report.Fail("InvalidTextureFeedback");
		std::ostringstream Row;
		Row << std::format(
			R"({{"stage":"{}","view":{},"frame":{},"slot":{},"epoch":{},"completedBefore":{},"completed":{},)"
			R"("snapshot":{},"uploadedBytes":{},"readbackBytes":{},"attempted":{},"consumed":{},)"
			R"("overflow":{},"fault":{},"pageLimit":{},"feedbackAccepted":{},"writtenPages":{},"validPages":{},)"
			R"("demandGeneration":{},"changes":[{}],"feedback":[)",
			B.Stage,B.View,B.Frame,B.Receipt.Slot,B.Receipt.Epoch,B.CompletedBefore,Completed,B.Gpu.Snapshot,
			B.Gpu.UploadedBytes,B.Gpu.ReadbackBytes,Result.Attempted,Result.Consumed,Result.Overflow,Result.Fault,
			Result.PageLimit,Decoded,Result.Consumed,Decoded ? Result.Feedback.size() : 0,B.DemandGeneration,B.Changes);
		for (std::size_t I=0; I<Result.Feedback.size(); ++I)
		{
			const auto& F = Result.Feedback[I];
			Row << std::format(
				R"({}{{"resource":{},"page":{},"generation":{},"slot":{},"slotGeneration":{},)"
				R"("requests":{},"misses":{},"hits":{}}})",
				I ? "," : "",F.Resource,F.Page,F.Generation,F.Slot,F.SlotGeneration,F.Requests,F.Misses,F.Hits);
		}
		Row << "]}";
		if (!Row.good()) return Report.Fail("TextureTraceWriteFailed");
		if (!Report.Submissions.view().empty()) Report.Submissions << ',';
		Report.Submissions << Row.view();
		if (!Decoded) return false;
		if (B.Inspect)
		{
			if (!EmitProbe(Registry,B,Result,Report)) return false;
			FeedbackEpoch = B.Receipt.Epoch;
			CompletedFeedback = std::move(Result.Feedback);
		}
		return true;
	}

	const FRegistry& Registry;
	const FOptions& Options;
	std::vector<FFeedback> CompletedFeedback;
	U64 FeedbackEpoch{}, Generation{};
	U32 CurrentView{};
};
} // namespace

int RunTextureResidencyInspection(int Argc, char** Argv, const FCommandLine& Line,
	const std::filesystem::path& ProgramDirectory)
{
	FContentHash256 Revision;
	FOptions Options;
	if (!Parse(Argc,Argv,Line,Options,Revision)) return Fail("InvalidTextureResidencyArguments");
	FEngineRuntime Runtime;
	if (!Initialize(Runtime,Argc,Argv,ProgramDirectory,
		{"Paths","Config","Log","VFS","Platform","ShaderProgram","RHI","Render","TextureGpu"}) ||
		!GetVFS() || !GetVFS()->MountPhysical("/",Line.Get("scene-dir"),0,true).IsValid())
		return Fail("TextureResidencyRuntimeFailed");
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	auto* Gpu = GetService<ITextureGpu>();
	auto* Shaders = GetShaderProgramLibrary();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	if (!Rhi || !Render || !Gpu || !Shaders || !Tasks || !Pool) return Fail("TextureResidencyServicesMissing");
	FReport R;
	if (!ReadViews(Line,Options,R)) return Fail(R.Error);
	if (!Shaders->LoadLibraryFromFile(ProjectImport::ToUtf8Text(ProgramDirectory/"ShaderLibrary.bin"),
		KShaderRevision,&R.Error)) return Fail(R.Error);
	auto Scene = std::make_shared<FLoadedRenderScene>();
	FRenderSceneOpenTrace Trace;
	FRegistry Registry;
	if (!OpenRenderScene(*GetVFS(),"/",Revision,*Scene,R.Error,&Trace) ||
		!Registry.Open(Scene,Trace,Options,R)) return Fail(R.Error);

	auto File = ProjectImport::PathFromText(Line.Get("gpu-dump"));
	if (Line.Has("gpu-dump") && !OpenSceneDump(ProjectImport::PathFromText(Line.Get("scene-dir")),File,R.Dump))
		return Fail("TextureDumpRequiresNewFileOutsideScene");
	const bool Initialized = Rhi->InitializeForPlatform(Tasks->FramesInFlight(),Pool->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Pool,Tasks->FramesInFlight());
	bool OK = R.Measure(*Rhi,*Render,Initialized,[&]
	{
		auto Device = Gpu->CreateResidency();
		if (!Device) return R.Fail("TextureResidencyCreationFailed");
		FInspection Inspector(*Rhi,*Render,*Tasks,*Device,Registry,Options,R);
		return Inspector.Run();
	});
	if (R.Dump && std::fclose(R.Dump)) OK = R.Fail("TextureDumpCloseFailed");
	if (!OK && R.Dump)
	{
		std::error_code Ignored;
		Fs::remove(File,Ignored);
	}
	const auto& IO = R.IO;
	const auto& S = R.Stats;
	return WriteJson(std::format(
		R"({{"ok":{},"error":{},"version":1,"sceneRevision":"{}","shaderRevision":"{}","deviceGeneration":{},)"
		R"("elapsedMs":{},"openBytes":{},"openRanges":{},"poolPages":{},"batchPages":{},"ioPages":{},"ioWorkers":{},)"
		R"("readBytes":{},"readRanges":{},"decodedBytes":{},"readFailures":{},"ioStoredBudget":{},"ioDecodedBudget":{},)"
		R"("peakRequests":{},"peakStoredBytes":{},"peakDecodedBytes":{},"frames":{},"ringSize":{},"peakPending":{},)"
		R"("uploadedBytes":{},"readbackBytes":{},"blockingUploads":{},"blockingReadbacks":{},"waitIdle":{},)"
		R"("acceptedDemandGeneration":{},"requestedPoolPages":{},)"
		R"("validationErrors":{},"validationWarnings":{},"liveGpuResourcesBeforeShutdown":{},"reclaimedGpuLeaks":{},)"
		R"("dumpBytes":{},"verifiedBytes":{},"samples":{},"views":{},"decisions":[{}],)"
		R"("stream":{{"requests":{},"misses":{},"hits":{},"staleHits":{},"rejected":{},"requiredSlots":{},)"
		R"("pinnedPages":{},"selectedPages":{},"uniqueDemands":{},"accepted":{},"deferred":{},)"
		R"("minRequiredSlots":{},"duplicates":{},"peakReserved":{},"peakMapped":{},"mapped":{},"installed":{},)"
		R"("evicted":{},"reused":{},"cancelled":{},"stale":{},"uploadedBytes":{}}},)"
		R"("resources":[{}],"submissions":[{}],"probes":[{}]}})",
		OK,JsonQuoted(R.Error),Revision.ToHexString(),KShaderRevisionHex,R.DeviceGeneration,R.ElapsedMs,
		R.OpenBytes,R.OpenRanges,Options.Pool,Options.Batch,Options.IoPages,Options.Workers,
		IO.ReadBytes,IO.ReadRanges,IO.DecodedBytes,IO.Failed,R.Budget.StoredBytes,R.Budget.DecodedBytes,
		IO.PeakRequests,IO.PeakStored,IO.PeakDecoded,R.Frames,R.RingSize,R.PeakPending,
		R.UploadedBytes,R.ReadbackBytes,R.BlockingUploads,R.BlockingReads,R.Waits,R.AcceptedDemandGeneration,Options.RequestedPool,
		R.Errors,R.Warnings,R.Live,R.Reclaimed,
		OK ? R.DumpBytes : 0,R.VerifiedBytes,R.Samples,Options.Views.size(),R.Decisions.view(),
		S.Requests,S.Misses,S.Hits,S.StaleHits,S.Rejected,S.RequiredSlots,
		S.PinnedPages,S.SelectedPages,S.UniqueDemands,S.Accepted,S.Deferred,S.MinRequiredSlots,S.Duplicates,
		S.PeakReserved,S.PeakMapped,S.Mapped,S.Installed,S.Evicted,S.Reused,S.Cancelled,S.Stale,S.UploadedBytes,
		R.Registry.view(),R.Submissions.view(),R.Probes.view()),OK ? 0 : 1);
}
} // namespace Maho::Inspection
