/// Exercise the project adapter in another process. Install a standalone
/// authenticated deployment, move its source and cache away, then sample it.
#include "TestFramework.h"
#include "RenderAssetInputFixture.h"
#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;
namespace Fs = std::filesystem;

void Exercise(FCaseContext& Context, bool Reject)
{
	FScopedTempDirectory Temp;
	const auto& Root = Temp.Get();
	const auto Source = Root/L"源 image", Deploy = Root/L"部署", Cache = Root/"cache";
	const auto Exe = GetExecutableDirectory()/"MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context,!Root.empty() && Fixture::Write(Source));
	// 257 x 3 RGBA8. Each scanline contains 128 transparent red and 129
	// opaque green texels. The three mip-0 pages share one tail.
	constexpr std::uint8_t Image[] = {
		137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,
		1,1,0,0,0,3,8,6,0,0,0,147,83,186,66,0,0,0,
		43,73,68,65,84,120,156,237,212,65,13,0,0,8,3,177,249,55,
		13,184,216,131,166,57,20,44,100,146,232,111,119,160,63,68,121,2,
		84,245,135,40,79,128,158,5,115,106,129,183,180,155,234,54,0,0,
		0,0,73,69,78,68,174,66,96,130
	};
	MAHO_TEST_REQUIRE(Context,Fixture::Save(Source/"tint.png",std::as_bytes(std::span(Image))));
	const auto Folder = "--scene-dir="+WideToUtf8(Deploy.wstring());
	auto Publish = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),"--instance-ids=A,B",Folder},Root,"publish",30000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context,Publish.Succeeded() &&
		TryReadJsonString(Publish.StdOut,"sceneRevision",Revision),Publish.Combined());
	std::error_code Ec;
	Fs::rename(Source,Root/"offline",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	Fs::rename(Cache,Root/"removed",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);

	const auto Points = Root/L"样点 input.txt", File = Root/L"物理 pages.bin";
	const auto Dump = "--gpu-dump="+WideToUtf8(File.wstring());
	const auto Inspect = [&](std::vector<std::string> Extra, std::string_view Tag, bool Valid)
	{
		std::vector<std::string> Args{"--inspect-texture-residency",Folder,"--scene-revision="+Revision,
			"--probes="+WideToUtf8(Points.wstring())};
		Args.insert(Args.end(),Extra.begin(),Extra.end());
		auto Child = RunChildProcess(Exe,Args,Root,Tag,30000);
		bool Ok{};
		MAHO_TEST_CHECK_MSG(Context,Child.bStarted && !Child.bTimedOut && Child.Succeeded()==Valid &&
			TryReadJsonBool(Child.StdOut,"ok",Ok) && Ok==Valid,Child.Combined());
		MAHO_TEST_CHECK(Context,std::count(Child.StdOut.begin(),Child.StdOut.end(),'\n')==1);
		return Child.StdOut;
	};
	const auto Number = [&](std::string_view Json, std::string_view Key)
	{
		std::int64_t V{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Json,Key,V),std::string(Key));
		return V;
	};
	const auto Save = [&](std::string_view Rows){ return Fixture::Save(Points,std::as_bytes(std::span(Rows))); };
	constexpr std::string_view First = "0 0 0.25 0.5 0 0 0 0 0 0 1 0.5\n";
	if (Reject)
	{
		for (const auto Row : {""," \t\r\n","0 0 0", "0 0 0.5 0.5 0 0 0 0 0 1 0 0.5", "0 0 nan 0 0 0 0 0 0 0 1 0.5",
			"0 0 0 0 0 0 0 0 0 0 1 0.5 1","0 1 0 0 0 0 0 0 0 0 1 0.5","1 0 0 0 0 0 0 0 0 0 1 0.5"})
		{
			MAHO_TEST_REQUIRE(Context,Save(Row));
			Inspect({},"bad-row",false);
		}
		MAHO_TEST_REQUIRE(Context,Save(First));
		for (const auto Option : {"--pool-pages=7","--io-pages=1","--batch-pages=0","--feedback-pages=0",
			"--version","--inspect-page-streaming","--probes=bad","--scene-revision=bad"})
			Inspect({Option},"bad-option",false);
		Inspect({"--gpu-dump="+WideToUtf8((Deploy/"probe.bin").wstring())},"inside",false);
		MAHO_TEST_CHECK(Context,!Fs::exists(Deploy/"probe.bin"));
		const auto Short = Inspect({"--feedback-pages=1",Dump},"short",false);
		MAHO_TEST_CHECK(Context,!Fs::exists(File) && Number(Short,"overflow")==1 && Number(Short,"validPages")==0);
		for (const auto Key : {"readRanges","acceptedDemandGeneration","validationErrors","validationWarnings",
			"liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"}) MAHO_TEST_CHECK(Context,Number(Short,Key)==0);
		return;
	}

	// Distinct views, one evictable slot. First view duplicated to require
	// exact GPU aggregation. Repeat addressing takes -0.25 to 0.75.
	MAHO_TEST_REQUIRE(Context,Save(std::string(First)+std::string(First)+"\r\n0 0 -0.25 0.5 0 0 0 0 0 1 1 0.5"));
	const auto Json = Inspect({Dump,"--batch-pages=1","--io-pages=1","--io-workers=1","--pool-pages=9"},"views",true);
	for (const auto Key : {"readFailures","blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks","deferred"})
		MAHO_TEST_CHECK_MSG(Context,Number(Json,Key)==0,Key);
	MAHO_TEST_CHECK(Context,Number(Json,"views")==2 && Number(Json,"samples")==8 && Number(Json,"pinnedPages")==8);
	MAHO_TEST_CHECK(Context,Number(Json,"readRanges")==3 && Number(Json,"installed")==11 &&
		Number(Json,"evicted")==2 && Number(Json,"reused")==2 && Number(Json,"mapped")==9);
	MAHO_TEST_CHECK(Context,Number(Json,"requests")==2 && Number(Json,"misses")==2 && Number(Json,"hits")==2 &&
		Number(Json,"uniqueDemands")==1 && Number(Json,"peakPending")>=2);
	MAHO_TEST_REQUIRE(Context,Fs::exists(File));
	const auto Data = ReadFileBytes(File);
	constexpr std::int64_t PageBytes = 136*136*4;
	MAHO_TEST_CHECK(Context,Number(Json,"decodedBytes")==3*PageBytes &&
		Number(Json,"verifiedBytes")==52*PageBytes && Number(Json,"dumpBytes")==52*PageBytes &&
		Data.size()==52*PageBytes);
	for (int View=1; View<=2; ++View)
	{
		const auto Start = Json.find(R"("probes":[)");
		const auto At = Json.find(std::string(R"("stage":"hot","view":)")+std::to_string(View),Start);
		MAHO_TEST_REQUIRE(Context,At!=Json.npos);
		const auto Samples = Json.find(R"("samples":[)",At);
		MAHO_TEST_REQUIRE(Context,Samples!=Json.npos);
		const auto Tail = std::string_view(Json).substr(Samples);
		MAHO_TEST_CHECK(Context,Number(Tail,"passed")==View-1 && Number(Tail,"requested")==View &&
			Number(Tail,"page")==View && Number(Tail,"mip")==0);
	}
	Inspect({Dump},"overwrite",false);
	MAHO_TEST_CHECK(Context,ReadFileBytes(File)==Data);
	const auto Small = Inspect({"--pool-pages=8"},"tail",true);
	MAHO_TEST_CHECK(Context,Number(Small,"readRanges")==0 && Number(Small,"mapped")==8 &&
		Number(Small,"deferred")==1 && Number(Small,"requiredSlots")==9);
}

void Deployment(FCaseContext& Context) { Exercise(Context,false); }
void Rejection(FCaseContext& Context) { Exercise(Context,true); }
} // namespace

MAHO_TEST_CASE("TextureInspection.Deployment", Deployment)
MAHO_TEST_CASE("TextureInspection.Rejection", Rejection)
