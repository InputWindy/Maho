/// Independent deployment and load diagnostics. The loader starts VFS only.
#include "RenderSceneInspection.h"
#include "InspectionHost.h"
#include "RenderSceneIndexInspection.h"

#include <ProjectImporter/RenderSceneDeployment.h>
#include <ProjectImporter/RenderSceneIndexBuilder.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <sstream>

namespace Maho::Inspection
{
bool PublishScene(const FRenderAssetInputs& Inputs, const FRenderAssetProducts& Products,
	const std::filesystem::path& Cache, const std::filesystem::path& Deployment, std::string& Fields, std::string& Error)
{
	using Clock = std::chrono::steady_clock;
	const auto Start = Clock::now();
	FRenderSceneIndex Index;
	FRenderScenePublication Result;
	if (!BuildRenderSceneIndex(Inputs, Products, Index, Error)
		|| !PublishRenderScene(Index, FVirtualResourceCache(Cache), Deployment, Result, Error)) return false;
	Fields = std::format(
		R"(,"sceneRevision":"{}","indexPath":{},"indexBytes":{},"indexPublished":{},)"
		R"("deployedResources":{},"deployedNew":{},"deployMs":{})",
		Result.Revision.ToHexString(), JsonQuoted(RenderScenePath(Result.Revision)), Result.IndexBytes,
		Result.bPublishedIndex, Result.ResourceCount, Result.PublishedResources,
		std::chrono::duration<double, std::milli>(Clock::now() - Start).count());
	return true;
}

int RunRenderSceneInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory)
{
	FContentHash256 Revision;
	const auto Root = CommandLine.Get("scene-dir");
	if (Argc != 4 || CommandLine.OptionCount() != 3 || !CommandLine.GetPositionals().empty()
		|| Root.find_first_not_of(" \t\r\n") == std::string::npos
		|| !FContentHash256::FromHexString(CommandLine.Get("scene-revision"), Revision) || !Revision.IsValid()
		|| std::none_of(Argv + 1, Argv + Argc, [](const char* Value)
		{
			return Value && std::string_view(Value) == "--inspect-render-scene";
		})) return Fail("InvalidRenderSceneArguments");

	FEngineRuntime Runtime;
	if (!Initialize(Runtime, Argc, Argv, ProgramDirectory, { "VFS" }) || !GetVFS()
		|| !GetVFS()->MountPhysical("/", Root, 0, true).IsValid()) return Fail("RenderSceneMountFailed");
	FLoadedRenderScene Loaded;
	FRenderSceneOpenTrace Trace;
	std::string Error;
	using Clock = std::chrono::steady_clock;
	const auto Start = Clock::now();
	if (!OpenRenderScene(*GetVFS(), "/", Revision, Loaded, Error, &Trace)) return Fail(Error);
	const double OpenMs = std::chrono::duration<double, std::milli>(Clock::now() - Start).count();

	std::uint64_t ReadBytes = Trace.Index.Bytes, PinnedBytes = 0, PinnedPages = 0;
	std::ostringstream Json;
	Json << std::format(R"({{"ok":true,"version":1,"sceneRevision":"{}","indexPath":{},"indexBytes":{},)"
		R"("indexRange":{{"offset":{},"bytes":{}}},"openMs":{},"resources":[)",
		Revision.ToHexString(), JsonQuoted(RenderScenePath(Revision)), Loaded.IndexBytes,
		Trace.Index.Offset, Trace.Index.Bytes, OpenMs);
	for (std::size_t I = 0; I < Loaded.Resources.size(); ++I)
	{
		const auto& Resource = Loaded.Resources[I];
		const auto& Dir = *Resource.Reader.GetDirectory();
		const auto& Last = Dir.Chunks.back();
		const auto& Id = Dir.Identity;
		Json << std::format(R"({}{{"resource":{},"producerType":{},"producerVersion":{},"buildKey":"{}",)"
			R"("directoryHash":"{}","fileBytes":{},"pageCount":{},"ranges":[)",
			I ? "," : "", JsonQuoted(VirtualResourcePath(Id)), Id.ProducerType, Id.ProducerVersion,
			Id.BuildKey.ToHexString(), Dir.DirectoryHash.ToHexString(), Last.FileOffset + Last.StoredBytes, Dir.Pages.size());
		for (std::size_t J = 0; J < Trace.Resources[I].size(); ++J)
		{
			const auto& Range = Trace.Resources[I][J];
			Json << std::format(R"({}{{"offset":{},"bytes":{}}})", J ? "," : "", Range.Offset, Range.Bytes);
			ReadBytes += Range.Bytes;
		}
		Json << R"(],"pinned":[)";
		for (std::size_t J = 0; J < Resource.Pinned.size(); ++J)
		{
			const auto& Page = Resource.Pinned[J];
			Json << std::format(R"({}{{"pageId":"{}","bytes":{},"sha256":"{}"}})",
				J ? "," : "", Page.Id, Page.Bytes.size(), ComputeSha256(Page.Bytes).ToHexString());
			++PinnedPages;
			PinnedBytes += Page.Bytes.size();
		}
		Json << "]}";
	}
	Json << std::format(R"(],"readBytes":{},"pinnedPages":{},"pinnedBytes":{},"scene":)",
		ReadBytes, PinnedPages, PinnedBytes);
	WriteRenderSceneIndex(Json, Loaded.Index);
	Json << '}';
	return Json ? WriteJson(Json.view(), 0) : Fail("RenderSceneReportFailed");
}
} // namespace Maho::Inspection
