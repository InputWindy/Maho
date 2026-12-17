/// Real child process, standalone deployment, actual Vulkan feedback and
/// indirect fetch. Both scene instances alias a single geometry registration.
#include "TestFramework.h"
#include "RenderGridFixture.h"

#include <ProjectImporter/RenderSceneLoading.h>

#include <format>
#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;
namespace Fs = std::filesystem;

constexpr unsigned KSide = 32;
constexpr unsigned KFaces = KSide*KSide*2;

void Exercise(FCaseContext& Context, bool Stream)
{
	FScopedTempDirectory Temp;
	const auto& Root = Temp.Get();
	const auto Source = Root / L"原生 mesh", Cache = Root / "cache", Deploy = Root / L"部署 scene";
	const auto Exe = GetExecutableDirectory() / "MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context, !Root.empty() && Fixture::Write(Source));
	if (Stream) MAHO_TEST_REQUIRE(Context, Fixture::Save(Source / "mesh.glb",Fixture::Grid<KSide>()));
	const std::string Output = "--scene-dir="+WideToUtf8(Deploy.wstring());
	auto Publish = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),"--instance-ids=A,B",Output},Root,"publish",30000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context, Publish.Succeeded() && TryReadJsonString(Publish.StdOut,"sceneRevision",Revision),
		Publish.Combined());
	namespace GP = GeometryBuilder::Pages;
	FRenderSceneIndex Index;
	std::string Error;
	const auto Bytes = ReadFileBytes(Deploy / "scenes" / (Revision+".mrsi"));
	MAHO_TEST_REQUIRE_MSG(Context,DecodeRenderSceneIndex(Bytes,Index,Error),Error);
	GP::FDirectory D;
	for (const auto& R : Index.Resources)
	{
		if (R.Identity.ProducerType != GP::KProducerType) continue;
		FVirtualResourceReader Reader;
		MAHO_TEST_REQUIRE(Context, D.Pages.empty() &&
			Reader.OpenPhysical(Deploy / VirtualResourcePath(R.Identity),R.Identity) &&
			GP::DecodeDirectory(*Reader.GetDirectory(),D));
	}
	const std::int64_t Roots = D.RootPageCount, Fine = static_cast<std::int64_t>(D.Pages.size())-Roots;
	MAHO_TEST_REQUIRE(Context, Roots >= 1 && (Stream ? Fine>0 : Fine==0));
	std::error_code Ec;
	Fs::rename(Source,Root/"offline",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	Fs::rename(Cache,Root/"removed",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	const auto Inspect = [&](std::vector<std::string> Extra, std::string_view Tag, bool Valid)
	{
		std::vector<std::string> Args{"--inspect-geometry-residency",Output,"--scene-revision="+Revision};
		Args.insert(Args.end(),Extra.begin(),Extra.end());
		auto Child = RunChildProcess(Exe,Args,Root,Tag,30000);
		bool Ok{};
		MAHO_TEST_CHECK_MSG(Context, Child.bStarted && !Child.bTimedOut && Child.Succeeded() == Valid &&
			TryReadJsonBool(Child.StdOut,"ok",Ok) && Ok == Valid,Child.Combined());
		MAHO_TEST_CHECK(Context,std::count(Child.StdOut.begin(),Child.StdOut.end(),'\n') == 1);
		return Child.StdOut;
	};
	const auto Number = [&](std::string_view Json, std::string_view Key)
	{
		std::int64_t V{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Json,Key,V),std::string(Key));
		return V;
	};
	std::vector<std::string> Options{"--io-workers=1","--io-pages=1","--batch-pages=1",
		"--pool-pages="+std::to_string(Roots+Fine)};
	if (Stream) Options.push_back("--hold-page=0:"+std::to_string(Roots+Fine-1));
	const auto Json = Inspect(Options,"cycle",true);
	for (auto Key : {"readFailures","blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks","deferred"})
		MAHO_TEST_CHECK_MSG(Context, Number(Json,Key)==0,Key);
	MAHO_TEST_CHECK(Context, Number(Json,"readRanges")==2*Fine && Number(Json,"installed")==Roots+2*Fine &&
		Number(Json,"evicted")==Fine && Number(Json,"reused")==Fine && Number(Json,"mapped")==Roots+Fine);
	const auto Probe = [&](std::string_view Stage)
	{
		const auto A = Json.find(R"("probes":[)");
		const auto Name = std::format(R"("stage":"{}")",Stage);
		const auto P = Json.find(Name,A);
		MAHO_TEST_CHECK_MSG(Context,P!=Json.npos,Name);
		return P==Json.npos ? -1ll : Number(std::string_view(Json).substr(P),"triangles");
	};
	const auto Coarse = Probe("root");
	MAHO_TEST_CHECK(Context, Coarse>0 && Coarse==Probe("evicted"));
	const auto Target = Stream ? KFaces : 2u;
	MAHO_TEST_CHECK(Context, Probe("selected")==Target && Probe("reinstalled")==Target);
	if (Stream)
	{
		const auto Partial = Probe("incomplete");
		MAHO_TEST_CHECK(Context, Partial >= Coarse && Partial < Target && Number(Json,"peakPending") >= 2);
		const auto Small = Inspect({"--pool-pages="+std::to_string(Roots)},"small",true);
		MAHO_TEST_CHECK(Context, Number(Small,"deferred")>0 && Number(Small,"minRequiredSlots")>Roots &&
			Number(Small,"readRanges")==0 && Number(Small,"mapped")==Roots);
		const auto Overflow = Inspect({"--feedback-pages=1"},"overflow",false);
		const auto At = Overflow.find(R"("stage":"feedback")");
		MAHO_TEST_REQUIRE(Context,At!=Overflow.npos);
		const auto Batch = std::string_view(Overflow).substr(At);
		MAHO_TEST_CHECK(Context, Number(Batch,"requestedPages")==Roots+Fine && Number(Batch,"writtenPages")==1 &&
			Number(Batch,"validPages")==0 && Number(Batch,"overflow")==Roots+Fine-1 && Number(Batch,"epoch")>0);
		MAHO_TEST_CHECK(Context, Number(Overflow,"acceptedDemandGeneration")==0 &&
			Number(Overflow,"readRanges")==0 && Number(Overflow,"mapped")==Roots &&
			Number(Overflow,"liveGpuResourcesBeforeShutdown")==0 && Number(Overflow,"reclaimedGpuLeaks")==0 &&
			Number(Overflow,"validationErrors")==0 && Number(Overflow,"validationWarnings")==0);
	}
	else
	{
		MAHO_TEST_CHECK(Context, Json.find(R"("pageReady":[1],"expanded":[],"streamingLeaf":[1])") != Json.npos);
		for (auto Option : {"--demands=0:0:1","--demands=0::1","--demands=0:0:0","--pool-pages=0",
			"--hold-page=0:0","--io-pages=1","--io-workers=-1","--inspect-page-streaming",
			"--version","--batch-pages=4294967296","--scene-revision=bad","--feedback-pages=0"})
			Inspect({Option},"invalid",false);
	}
}

void Roots(FCaseContext& Context) { Exercise(Context,false); }
void Stream(FCaseContext& Context) { Exercise(Context,true); }
} // namespace

MAHO_TEST_CASE("GeometryResidency.Roots", Roots)
MAHO_TEST_CASE("GeometryResidency.Stream", Stream)
