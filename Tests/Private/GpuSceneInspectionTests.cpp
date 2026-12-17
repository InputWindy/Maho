/// Standalone A7 deployment through an actual ECS read window and GPU feedback.
#include "TestFramework.h"
#include "RenderAssetInputFixture.h"
#include "PlayerTestProcess.h"

#include <format>

namespace
{
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;

void Exercise(FCaseContext& Context, bool Textured)
{
	FScopedTempDirectory Scratch;
	const auto& Root = Scratch.Get();
	const auto Source = Root / L"原生 input", Cache = Root / "cache", Output = Root / L"独立 deploy";
	const auto Exe = GetExecutableDirectory() / "MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context,!Root.empty() && Fixture::Write(Source));
	std::string Manifest(Fixture::Manifest);
	constexpr std::string_view Tint = R"("albedoTextureId":"Tint","emissiveTextureId":"Tint",)";
	if (!Textured) Manifest.erase(Manifest.find(Tint),Tint.size());
	// Same GPAG, two sections both referencing original slot one. Swap the
	// binding of the first instance without changing either slot identity.
	Manifest.insert(Manifest.find(R"({"materialId":"Leaf")"),R"({"materialId":"Other"},)");
	Manifest.replace(Manifest.rfind(R"("Leaf")"),6,R"("Other")");
	MAHO_TEST_REQUIRE(Context,Fixture::SaveManifest(Source,Manifest));
	const auto Scene = "--scene-dir="+WideToUtf8(Output.wstring());
	const auto Build = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),"--instance-ids=A,B",Scene},Root,"publish",30000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context,Build.Succeeded() && TryReadJsonString(Build.StdOut,"sceneRevision",Revision),
		Build.Combined());
	std::error_code Ec;
	std::filesystem::rename(Source,Root/"offline",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	std::filesystem::rename(Cache,Root/"removed",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);

	const auto Rev = "--scene-revision="+Revision;
	const auto Run = RunChildProcess(Exe,{"--inspect-gpu-scene",Scene,Rev},Root,"exercise",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Run.Succeeded() && TryReadJsonBool(Run.StdOut,"ok",OK) && OK,Run.Combined());
	MAHO_TEST_CHECK(Context,std::count(Run.StdOut.begin(),Run.StdOut.end(),'\n')==1);
	const std::string_view Json = Run.StdOut;
	const auto Number = [&](std::string_view Text, std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Text,Key,Value),std::string(Key));
		return Value;
	};
	const auto Stage = [&](std::string_view Name)
	{
		const auto Start = Json.find(std::format(R"("stage":"{}")",Name));
		MAHO_TEST_CHECK_MSG(Context,Start!=Json.npos,std::string(Name));
		if (Start==Json.npos) return std::string_view{};
		const auto End = Json.find(R"("stage":)",Start+1);
		return Json.substr(Start,End-Start);
	};
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Json,Key)==0,Key);
	MAHO_TEST_CHECK(Context,Number(Json,"rejected")==2 && Number(Json,"totalReused")>=1 &&
		Number(Json,"rootPages")==1 && (Number(Json,"pinnedPages")>0)==Textured);
	const auto Initial = Stage("initial"), Moved = Stage("moved"), Rebound = Stage("rebind");
	MAHO_TEST_CHECK(Context,Number(Stage("bootstrapReject"),"epoch")==0 && Number(Initial,"snapshot")==1 &&
		Number(Initial,"live")==2 && Number(Initial,"instanceBytes")>0 && Number(Initial,"maxSections")==4 &&
		Number(Initial,"materialSlotIndex")==1 && Number(Initial,"material")==0);
	MAHO_TEST_CHECK(Context,(Number(Initial,"textureSnapshot")==1)==Textured &&
		(Initial.find(R"("roleType":"emissiveTextureId")")!=Json.npos)==Textured &&
		(Initial.find(R"("feedback":[])")!=Json.npos)!=Textured);
	for (auto Name : {"static","still","migrate","production","final"})
		MAHO_TEST_CHECK_MSG(Context,Number(Stage(Name),"instanceBytes")==0,Name);
	MAHO_TEST_CHECK(Context,Number(Stage("reject"),"epoch")==0 &&
		Number(Stage("reject"),"snapshot")==Number(Moved,"snapshot") &&
		Number(Moved,"instanceBytes")*2==Number(Initial,"instanceBytes") &&
		Moved.find(R"("mirrored":true,"historyValid":true)")!=Json.npos &&
		Moved.find(R"("previous":[-1,0,0,0,)")!=Json.npos);
	MAHO_TEST_CHECK(Context,Number(Stage("hidden"),"visible")==1 && Number(Stage("shown"),"visible")==2 &&
		Number(Rebound,"material")==1 && Number(Rebound,"instanceBytes")==Number(Moved,"instanceBytes"));
	MAHO_TEST_CHECK(Context,Number(Stage("column"),"rows")==2 &&
		Number(Stage("column"),"instanceBytes")==Number(Moved,"instanceBytes") &&
		Number(Stage("removed"),"live")==1 && Number(Stage("reused"),"reused")==1 &&
		Number(Stage("reused"),"lastUse")==Number(Stage("removed"),"epoch"));
	MAHO_TEST_CHECK(Context,Stage("overwritten").find(R"("rebuild":true)")!=Json.npos &&
		Number(Stage("session"),"session")!=Number(Initial,"session") &&
		Number(Stage("production"),"readbackBytes")==0 && Number(Stage("final"),"live")==2);

	// The same deployment without its asset or build roots must support
	// real GPU work. Only one section on A has authored UV0. Its two texture
	// roles request three samples each. B has no references after the swap.
	const auto Dump = Root / "vertices.bin";
	const auto Fetch = RunChildProcess(Exe,{"--inspect-vertex-factory",Scene,Rev,
		"--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"vertex",30000);
	MAHO_TEST_REQUIRE_MSG(Context,Fetch.Succeeded() && TryReadJsonBool(Fetch.StdOut,"ok",OK) && OK,Fetch.Combined());
	const std::string_view Report = Fetch.StdOut;
	const auto Vertex = [&](std::string_view Name)
	{
		auto Result = Report;
		const auto Start = Result.find(std::format(R"("stage":"{}")",Name));
		MAHO_TEST_CHECK_MSG(Context,Start!=Result.npos,std::string(Name));
		if (Start==Result.npos) return std::string_view{};
		Result.remove_prefix(Start);
		return Result.substr(0,Result.find(R"("stage":)",1));
	};
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Bytes = Number(Report,"dumpBytes");
	MAHO_TEST_REQUIRE(Context,Bytes>0 && std::filesystem::file_size(Dump,Ec)==static_cast<std::uintmax_t>(Bytes) && !Ec);
	MAHO_TEST_CHECK(Context,Bytes==Number(Report,"samples")*4*(Number(Report,"taskWords")+Number(Report,"productWords")));
	MAHO_TEST_CHECK(Context,Number(Vertex("root"),"taskOffset")==0 &&
		Number(Vertex("root"),"outputOffset")==4*Number(Vertex("root"),"valid")*Number(Report,"taskWords"));
	for (auto Name : {"root","selected","production","hot","productionHot","evicted","reinstalled","moved","still"})
	{
		const auto Row = Vertex(Name);
		MAHO_TEST_CHECK_MSG(Context,Number(Row,"positionFaces")==4 && Number(Row,"fullFaces")==4 &&
			Number(Row,"maskedCorners")==6 && Number(Row,"textureSamples")== (Textured ? 6 : 0) &&
			(Row.find(R"("feedback":[])")!=Row.npos)!=Textured,Name);
	}
	const auto Production = Vertex("production");
	MAHO_TEST_CHECK(Context,Production.find(R"("mode":"production")")!=Report.npos &&
		Production.find(R"("taskOffset":)")==Report.npos && Number(Production,"instanceBytes")==0);
	if (Textured)
		MAHO_TEST_CHECK(Context,Number(Report,"feedbackEpoch")==Number(Production,"epoch") &&
			Number(Report,"requests")==6 && Number(Report,"misses")==0 && Number(Report,"hits")==6);
	MAHO_TEST_CHECK(Context,Number(Vertex("reject"),"epoch")==0 &&
		Number(Vertex("reject"),"snapshot")==Number(Vertex("moved"),"snapshot") &&
		Number(Vertex("still"),"instanceBytes")==0 && Number(Vertex("hidden"),"fullFaces")==2 &&
		Number(Vertex("shown"),"fullFaces")==4 && Number(Vertex("rebind"),"textureSamples")==0 &&
		Number(Vertex("removed"),"fullFaces")==2 && Number(Vertex("reused"),"fullFaces")==4 &&
		Number(Vertex("reused"),"lastUse")==Number(Vertex("removed"),"epoch"));

	if (!Textured) return;
	const auto Short = RunChildProcess(Exe,{"--inspect-vertex-factory",Scene,Rev,"--cluster-capacity=1"},
		Root,"overflow",30000);
	MAHO_TEST_REQUIRE_MSG(Context,Short.bStarted && !Short.bTimedOut && !Short.Succeeded() &&
		TryReadJsonBool(Short.StdOut,"ok",OK) && !OK,Short.Combined());
	MAHO_TEST_CHECK(Context,Number(Short.StdOut,"overflow")>0 && Number(Short.StdOut,"valid")==0 &&
		Number(Short.StdOut,"fullFaces")==0 && Short.StdOut.find(R"("arguments":[0,1,1])")!=std::string::npos);
	for (auto Key : {"validationErrors","validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Short.StdOut,Key)==0,Key);
	for (auto Arg : {"--scene-revision=bad","--inspect-render-scene","--version","--pool-pages=1"})
	{
		const auto Bad = RunChildProcess(Exe,{"--inspect-gpu-scene",Scene,Rev,Arg},Root,"bad",30000);
		MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
			TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK);
	}
}

void Deployment(FCaseContext& Context) { Exercise(Context,true); }
void NoTextures(FCaseContext& Context) { Exercise(Context,false); }
} // namespace

MAHO_TEST_CASE("GpuScene.Deployment", Deployment)
MAHO_TEST_CASE("GpuScene.NoTextures", NoTextures)
