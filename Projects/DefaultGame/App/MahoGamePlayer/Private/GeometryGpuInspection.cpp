/// All-page diagnostic stream-out. No view, visibility, cut or residency
/// decisions. Inputs are immutable resource metadata and raw GPG1 ranges.
#include "GeometryGpuInspection.h"
#include "InspectionHost.h"

#include <GeometryBuilder/GeometryPagesFormat.h>
#include <GeometryGpu/IGeometryGpu.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VirtualResource/ImmutableResourceStore.h>

#include <algorithm>
#include <format>

namespace Maho::Inspection
{
namespace
{
using namespace GeometryGpu;
namespace GP = GeometryBuilder::Pages;
static_assert(KPageBytes == GP::KPageBytes);

template<class T>
void Append(std::vector<std::byte>& Bytes, const T& Record)
{
	const auto Span = std::as_bytes(std::span(&Record,1));
	Bytes.insert(Bytes.end(),Span.begin(),Span.end());
}

struct FReport
{
	U64 Vertices{}, Triangles{}, FileBytes{}, UploadBytes{}, CopyBytes{};
	U32 Clusters{}, Windows{};
	std::string Dispatches;
	std::string Keys;
};

// Write only the meaningful words from each GPU result, in its original
// task reservation order. Match every GPU corner fetch to the full vertex.
bool CheckWindow(const FScan& Scan, const GP::FDirectory& D, const FReadback& B,
	std::vector<bool>& Seen, std::FILE* File, FReport& Report)
{
	if (B.Stream[1] != Scan.Capacity) return false;
	for (U32 I=0; I<B.Stream[1]; ++I)
	{
		const auto R = B.Record(I);
		if (R.empty() || R[0] >= D.Clusters.size() || Seen[R[0]]) return false;
		const auto& C = D.Clusters[R[0]];
		if (C.Page < Scan.FirstPage || C.Page >= Scan.FirstPage+Scan.PageCount ||
			R[1] != C.Page || R[2] != C.Slot || R[3] != Scan.Resource ||
			R[4] != Scan.Generation.Lo || R[5] != Scan.Generation.Hi ||
			R[6] != Scan.Snapshot.Lo || R[7] != Scan.Snapshot.Hi) return false;
		const auto H = R.subspan(8);
		if (H[0] != R[0] || H[1] != C.Page || H[2] != C.Slot ||
			H[3] != Scan.FirstPage+Scan.PageCount-1-C.Page || H[4] != C.VertexCount ||
			H[5] != C.TriangleCount || H[6] != H[4] || H[7] != H[5]) return false;
		const U32 Face = 8 + 31*C.VertexCount;
		const U32 Words = Face + 6*C.TriangleCount;
		for (U32 F=0; F<C.TriangleCount; ++F)
			for (U32 K=0; K<3; ++K)
			{
				const U32 V = H[Face+F*6+2+K];
				if (V >= C.VertexCount || H[8+V*31] != H[Face+F*6] ||
					!std::ranges::equal(H.subspan(Words+9*F+K*3,3),H.subspan(8+V*31+3,3))) return false;
			}
		if (std::fwrite(H.data(),sizeof(U32),Words,File) != Words) return false;
		Seen[R[0]] = true;
		++Report.Clusters;
		Report.Vertices += C.VertexCount;
		Report.Triangles += C.TriangleCount;
		Report.FileBytes += Words*sizeof(U32);
	}
	if (Report.Windows++) Report.Dispatches += ",";
	Report.Dispatches += std::format(
		R"({{"firstPage":{},"pages":{},"snapshot":{},"slotGeneration":{},"capacity":{},)"
		R"("submitted":{},"completed":{},"attempted":{},"accepted":{},"overflow":{},"decoded":{},)"
		R"("faults":{},"args":[{},{},{}],"uploadedBytes":{},"readbackBytes":{}}})",
		Scan.FirstPage,Scan.PageCount,Scan.Snapshot.Lo,Scan.Snapshot.Lo,Scan.Capacity,
		B.Submitted,B.Completed,B.Stream[0],B.Stream[1],B.Stream[2],B.Stream[3],B.Stream[4],
		B.Arguments[0],B.Arguments[1],B.Arguments[2],B.UploadedBytes,B.CopiedBytes);
	Report.UploadBytes += B.UploadedBytes;
	Report.CopyBytes += B.CopiedBytes;
	const auto Keys = JsonStringArray({B.ProgramKeys[0],B.ProgramKeys[1],B.ProgramKeys[2]});
	if (Report.Windows == 1) Report.Keys = Keys;
	return Report.Keys == Keys;
}

bool Stream(IGeometryGpu& Gpu, const FVirtualResourceReader& Reader, const GP::FDirectory& D,
	std::FILE* File, FReport& Report, std::string& Error)
{
	const auto& Metadata = Reader.GetDirectory()->Metadata;
	if (Metadata.size() > KStorageLimit || D.Pages.size() > KStorageLimit / sizeof(FMapping))
	{
		Error = "GPAG directory exceeds the diagnostic descriptor budget";
		return false;
	}
	std::vector<bool> Seen(D.Clusters.size());
	for (U32 First=0; First<D.Pages.size();)
	{
		// Bound each result to 1/4 the guaranteed descriptor range, leaving
		// room for the readback mirror, staging and the three input SSBOs.
		static_assert(KMaxRecords/4 >= GP::KMaxClusters);
		U32 Count = 0, Capacity = 0;
		while (First+Count < D.Pages.size() && Count < KStorageLimit/KPageBytes)
		{
			const auto Clusters = static_cast<U32>(D.Pages[First+Count].Clusters.size());
			if (Capacity + Clusters > KMaxRecords/4) break;
			Capacity += Clusters;
			++Count;
		}
		const FGeneration Serial{ Report.Windows+1u };
		const FScan Scan{ 0,1,Serial,First,Count,Capacity };
		std::vector<std::byte> Table, Pool(Count*KPageBytes), Page;
		constexpr U32 Owners = (sizeof(FTableHeader)+sizeof(FResource))/4;
		const U32 Maps = Owners + Count*(sizeof(FOwner)/4u);
		Append(Table,FTableHeader{1,Serial,1,Owners,Count});
		Append(Table,FResource{ Scan.Generation,0,static_cast<U32>(Metadata.size()/4),Maps,
			static_cast<U32>(D.Pages.size()) });
		for (U32 Slot=0; Slot<Count; ++Slot)
			Append(Table,FOwner{ Scan.Resource,Scan.Generation,First+Count-1-Slot,Serial });
		for (U32 P=0; P<D.Pages.size(); ++P)
		{
			FMapping Mapping;
			if (P >= First && P < First+Count)
			{
				const auto& Info = D.Pages[P];
				Mapping = { First+Count-1-P,Serial,Info.GpuBytes,static_cast<U32>(Info.Clusters.size()),1 };
				if (!Reader.ReadPage(P+1u,Page) || Page.size() != Info.GpuBytes || Page.size() > KPageBytes)
				{
					Error = std::format("GPAG page {} rejected",P);
					return false;
				}
				std::copy(Page.begin(),Page.end(),Pool.begin()+Mapping.Slot*KPageBytes);
			}
			Append(Table,Mapping);
		}
		FReadback Result;
		if (!Gpu.Inspect({Metadata,Table,Pool,Scan},Result,Error)) return false;
		if (!CheckWindow(Scan,D,Result,Seen,File,Report))
		{
			Error = std::format("Invalid GPU record or dump write at page window {}",First);
			return false;
		}
		First += Count;
	}
	return Report.Clusters == D.Clusters.size();
}
} // namespace

int RunGeometryGpuInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory)
{
	const int Options = 5 + static_cast<int>(CommandLine.Has("directory-hash"));
	if (Argc != Options + 1 || CommandLine.OptionCount() != static_cast<std::size_t>(Options) ||
		!CommandLine.GetPositionals().empty() || std::none_of(Argv+1,Argv+Argc,[](const char* Arg)
			{ return Arg && std::string_view(Arg) == "--inspect-geometry-gpu"; }))
		return Fail("InvalidGeometryGpuArguments");

	FVirtualResourceId Id{ GP::KProducerType,GP::KVersion,{} };
	FContentHash256 Hash;
	std::filesystem::path Path;
	const FImmutableResourceStore Store(ProjectImport::PathFromText(CommandLine.Get("content-dir")));
	if (!FContentHash256::FromHexString(CommandLine.Get("build-key"),Id.BuildKey) || !Id.IsValid() ||
		(CommandLine.Has("directory-hash") &&
			(!FContentHash256::FromHexString(CommandLine.Get("directory-hash"),Hash) || !Hash.IsValid())) ||
		CommandLine.Get("resource") != VirtualResourcePath(Id) || !Store.Resolve(VirtualResourcePath(Id),false,Path))
		return Fail("InvalidGeometryGpuResource");
	FVirtualResourceReader Reader;
	GP::FDirectory D;
	if (!Reader.OpenPhysical(Path,Id) || (Hash.IsValid() && Reader.GetDirectory()->DirectoryHash != Hash) ||
		!GP::DecodeDirectory(*Reader.GetDirectory(),D)) return Fail("GeometryGpuDirectoryRejected");

	FEngineRuntime Runtime;
	if (!Initialize(Runtime,Argc,Argv,ProgramDirectory,
		{"Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GeometryGpu"}))
		return Fail("GeometryGpuRuntimeFailed");
	auto* Shaders = GetShaderProgramLibrary();
	auto* Gpu = GetService<IGeometryGpu>();
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	if (!Shaders || !Rhi || !Gpu || !Render || !Runtime.GetWorkerPool() || !Runtime.GetTaskSystem())
		return Fail("MissingGeometryGpuService");
	std::string Error;
	if (!Shaders->LoadLibraryFromFile(ProjectImport::ToUtf8Text(ProgramDirectory/"ShaderLibrary.bin"),
		KShaderRevision,&Error)) return Fail(Error);

	const auto Dump = ProjectImport::PathFromText(CommandLine.Get("gpu-dump"));
	std::FILE* File = nullptr;
	if (Dump.empty() || _wfopen_s(&File,Dump.c_str(),L"wbx") != 0 || !File)
		return Fail("GeometryGpuDumpRequiresNewFile");
	FReport Report;
	const auto Frames = Runtime.GetTaskSystem()->FramesInFlight();
	bool Ok = Rhi->InitializeForPlatform(Frames,Runtime.GetWorkerPool()->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Runtime.GetWorkerPool(),Frames);
	const auto Baseline = Rhi->GetBlockingUploadCount();
	if (Ok) Ok = Stream(*Gpu,Reader,D,File,Report,Error);
	else Error = "GeometryGpuDeviceFailed";
	if (std::fclose(File) != 0) { Ok = false; Error = "GeometryGpuDumpCloseFailed"; }
	const auto Blocking = Rhi->GetBlockingUploadCount() - Baseline;
	Render->Shutdown();
	const auto Live = Rhi->GetLiveResourceCount();
	Rhi->ShutdownDevice();
	const auto Reclaimed = Rhi->GetLastReclaimedLeakCount();
	const auto Errors = Rhi->GetValidationErrorCount(), Warnings = Rhi->GetValidationWarningCount();
	if (Blocking || Live || Reclaimed || Errors || Warnings)
	{
		Ok = false;
		if (Error.empty()) Error = "GeometryGpuValidationOrLifetimeFailed";
	}
	if (!Ok)
	{
		std::error_code Ignored;
		std::filesystem::remove(Dump,Ignored);
		if (Error.empty()) Error = "GeometryGpuCoverageMismatch";
	}
	return WriteJson(std::format(
		R"({{"ok":{},"error":{},"dumpVersion":1,"buildKey":"{}","directoryHash":"{}",)"
		R"("shaderRevision":"{}","programKeys":{},"resourceGeneration":1,"pages":{},"clusters":{},)"
		R"("vertices":{},"triangles":{},"verifiedCorners":{},"dumpBytes":{},"uploadedBytes":{},)"
		R"("readbackBytes":{},"blockingUploads":{},"validationErrors":{},"validationWarnings":{},)"
		R"("liveGpuResourcesBeforeShutdown":{},"reclaimedGpuLeaks":{},"dispatches":[{}]}})",
		Ok,JsonQuoted(Error),Id.BuildKey.ToHexString(),Reader.GetDirectory()->DirectoryHash.ToHexString(),
		KShaderRevisionHex,Report.Keys.empty() ? "[]" : Report.Keys,D.Pages.size(),Report.Clusters,
		Report.Vertices,Report.Triangles,Report.Triangles*3,Report.FileBytes,Report.UploadBytes,Report.CopyBytes,
		Blocking,Errors,Warnings,Live,Reclaimed,Report.Dispatches),Ok ? 0 : 1);
}
} // namespace Maho::Inspection
