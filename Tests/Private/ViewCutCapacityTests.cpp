/// Compare the device counts to every completed GPAG prefix in a shared
/// deployment. The offline snapshot never supplies tasks to the player.
#include "TestFramework.h"
#include "RenderGridFixture.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/SceneSubmissionStream.h"

#include <GeometryBuilder/GeometryPageInstall.h>
#include <ProjectImporter/RenderSceneLoading.h>

#include <sstream>
#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;
namespace GP = GeometryBuilder::Pages;

void Exercise(FCaseContext& Context,bool Overflow)
{
	constexpr unsigned Side = 64;
	FScopedTempDirectory Temp;
	const auto& Root = Temp.Get();
	const auto Source = Root/"content", Cache = Root/"cache", Deploy = Root/"scene";
	const auto Exe = GetExecutableDirectory()/"MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context,!Root.empty() && Fixture::Write(Source) &&
		Fixture::Save(Source/"mesh.glb",Fixture::Grid<Side>()));
	std::string Manifest(Fixture::Manifest);
	Manifest.insert(1,R"("benchmarkCameras":[
		{"cameraId":"East","position":[0,0,8],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20},
		{"cameraId":"West","position":[0,0,-8],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20}],
		"lights":[{"lightId":"Sun","lightType":"Directional","intensityUnit":"lux",
			"intensity":8,"direction":[0,0,-1],"castShadow":true}],)");
	MAHO_TEST_REQUIRE(Context,Fixture::SaveManifest(Source,Manifest));
	const auto Scene = "--scene-dir="+WideToUtf8(Deploy.wstring());
	const auto Publish = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),"--instance-ids=A,B",Scene},Root,"publish",60000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context,Publish.Succeeded() &&
		TryReadJsonString(Publish.StdOut,"sceneRevision",Revision),Publish.Combined());

	FRenderSceneIndex Index;
	std::string Error;
	const auto Bytes = ReadFileBytes(Deploy/"scenes"/(Revision+".mrsi"));
	MAHO_TEST_REQUIRE_MSG(Context,DecodeRenderSceneIndex(Bytes,Index,Error) && Index.Instances.size()==2,Error);
	GP::FDirectory D;
	for (const auto& R : Index.Resources)
	{
		if (R.Identity.ProducerType!=GP::KProducerType) continue;
		FVirtualResourceReader Reader;
		MAHO_TEST_REQUIRE(Context,D.Pages.empty() &&
			Reader.OpenPhysical(Deploy/VirtualResourcePath(R.Identity),R.Identity) &&
			GP::DecodeDirectory(*Reader.GetDirectory(),D));
	}
	MAHO_TEST_REQUIRE(Context,D.RootPageCount && D.Pages.size()>D.RootPageCount && D.Groups.size()>1);
	constexpr GP::FInstallResource Owner{0,1};
	std::vector<GP::FInstallMapping> Map(D.Pages.size());
	std::vector<GP::FInstallSlot> Slots(D.Pages.size());
	bool Mixed{};
	std::int64_t First{}, Previous = D.RootClusterCount;
	for (GP::U32 I=0; I<D.Pages.size(); ++I)
	{
		Map[I] = {I,1};
		Slots[I] = {Owner,I,1};
		if (I+1<D.RootPageCount) continue;
		GP::FInstallSnapshot Cut;
		MAHO_TEST_REQUIRE(Context,GP::EvaluateInstall(D,Owner,Map,Slots,Cut));
		const auto Count = std::ranges::count(Cut.Active,1);
		const auto Leaves = std::ranges::count(std::span(Cut.Active).first(D.Layout.ClusterCount),1);
		MAHO_TEST_CHECK(Context,Count>=Previous && Count<=std::int64_t(D.Layout.ClusterCount));
		Mixed |= Leaves>0 && Leaves<Count;
		if (I+1==D.RootPageCount) First = Count;
		Previous = Count;
	}
	MAHO_TEST_REQUIRE(Context,Mixed && Previous==std::int64_t(D.Layout.ClusterCount) && First>0 && First<Previous);
	const auto Bound = 2*Previous;
	const auto Attempts = Overflow ? 2*First : Bound;
	const auto Lanes = Overflow ? 1 : 2;
	std::vector<std::string> Args{"--inspect-view-culling",Scene,"--scene-revision="+Revision,
		"--stream-views","--pixel-error=0","--batch-pages=1","--width=32","--height=32"};
	if (Overflow) Args.push_back("--cluster-capacity=1");
	else Args.insert(Args.end(),{"--cameras=all","--views-per-frame=2","--raster-depth","--occlusion",
		"--raster-type=hybrid","--light-grid","--resolve-surface","--direct-light","--shadow-visibility"});
	const auto Child = RunChildProcess(Exe,Args,Root,"cut",60000);
	const auto Tail = Child.StdOut.rfind("\n],\"ok\":");
	MAHO_TEST_REQUIRE_MSG(Context,Child.bStarted && !Child.bTimedOut && Child.Succeeded()!=Overflow &&
		Tail!=Child.StdOut.npos,Child.Combined());
	const auto Summary = std::string_view(Child.StdOut).substr(Tail+1);
	bool Ok{};
	MAHO_TEST_REQUIRE_MSG(Context,TryReadJsonBool(Summary,"ok",Ok) && Ok!=Overflow,Child.Combined());
	const auto Number = [&](std::string_view Json,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Json,Key,Value),std::string(Key));
		return Value;
	};
	for (auto Key : {"validationErrors","validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Summary,Key)==0,Key);
	if (!Overflow)
		for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle"})
			MAHO_TEST_CHECK_MSG(Context,Number(Summary,Key)==0,Key);
	const auto All = static_cast<std::int64_t>(2*D.Clusters.size());
	const auto Parts = static_cast<std::int64_t>(2*D.Parts.size());
	const auto Demands = static_cast<std::int64_t>(2*D.Groups.size());
	const auto Scratch = static_cast<std::int64_t>(2*(D.Nodes.size()+D.Groups.size()));
	// The shadow view adds one 64-slot block, two map entries and
	// the high-water word. The reserved five-slot budget adds 12 bytes.
	const auto Work = 4*(32+4*2+2*Parts+12*Demands+Scratch+(Overflow?0:(1+4+16+64)*8+3));
	MAHO_TEST_CHECK(Context,Bound<All && Number(Summary,"clusterUpperBound")==All &&
		Number(Summary,"cutUpperBound")==Bound && Number(Summary,"clusterCapacity")== (Overflow?1:Bound));
	MAHO_TEST_CHECK(Context,Number(Summary,"instanceCapacity")==2 && Number(Summary,"partCapacity")==Parts &&
		Number(Summary,"demandCapacity")==Demands && Number(Summary,"scratchWords")==Scratch);
	MAHO_TEST_CHECK(Context,Number(Summary,"viewWorkBytes")==Work &&
		Number(Summary,"viewWorkCapacityBytes")==Work+(Overflow?0:12) && Number(Summary,"peakViewHighWater")==2 &&
		Number(Summary,"peakViewWorkBytes")==Work && Number(Summary,"peakViewBatchWorkBytes")==Lanes*Work &&
		Number(Summary,"peakViewAttempts")==Attempts && Number(Summary,"peakViewClusters")== (Overflow?0:Bound));

	std::istringstream Lines(Child.StdOut.substr(0,Tail));
	std::string Line;
	MAHO_TEST_REQUIRE(Context,std::getline(Lines,Line) && (Line=="{\"submissions\":[" || Line=="{\"submissions\":[\r"));
	std::int64_t Rows{}, Selected{}, Failures{};
	while (std::getline(Lines,Line))
	{
		if (Line.ends_with('\r')) Line.pop_back();
		MAHO_TEST_REQUIRE(Context,Line.starts_with(Rows?",{":"{") && Line.ends_with('}'));
		++Rows;
		const auto Submitted = Number(Line,"epoch")!=0;
		MAHO_TEST_CHECK(Context,Number(Line,"viewBatchWorkBytes")== (Submitted?Lanes*Work:0));
		if (!Submitted) continue;
		MAHO_TEST_CHECK(Context,Number(Line,"highWater")==2 && Number(Line,"capacity")==5);
		const auto SelectedFrame = Line.find(R"("stage":"selected")")!=Line.npos;
		if (SelectedFrame) ++Selected;
		bool Failed{};
		MAHO_TEST_REQUIRE(Context,TryReadJsonBool(Line,"feedbackFailed",Failed));
		if (Failed) ++Failures;
		std::string_view Remaining(Line);
		for (int I=0; I<Lanes; ++I)
		{
			const auto At = Remaining.find(R"({"mode":)");
			MAHO_TEST_REQUIRE(Context,At!=Remaining.npos);
			Remaining.remove_prefix(At+1);
			const auto View = Remaining.substr(0,Remaining.find(R"({"mode":)"));
			const auto Count = Number(View,"attempted");
			MAHO_TEST_CHECK(Context,Number(View,"viewWorkBytes")==Work && Count>=2*First && Count<=Bound);
			if (Overflow)
			{
				MAHO_TEST_CHECK(Context,Failed && Count==Attempts && Number(View,"overflow")==Count-1 &&
					Number(View,"valid")==0 && Number(View,"fullFaces")==0 &&
					View.find(R"("arguments":[0,1,1])")!=View.npos);
			}
			else
			{
				MAHO_TEST_CHECK(Context,!Failed && Number(View,"valid")==Count && Number(View,"overflow")==0);
				if (SelectedFrame)
					MAHO_TEST_CHECK(Context,Count==Bound && Number(View,"fullFaces")==4*Side*Side);
			}
		}
	}
	MAHO_TEST_CHECK(Context,Rows==Number(Summary,"frames")+Number(Summary,"rejected") &&
		Selected==(Overflow?0:1) && Failures==(Overflow?1:0));
}

void CutCapacity(FCaseContext& Context) { Exercise(Context,false); }
void CutOverflow(FCaseContext& Context) { Exercise(Context,true); }

void StreamReport(FCaseContext& Context)
{
	using namespace Maho::Inspection::Published;
	constexpr std::string_view Fields = R"("error":"",)";
	std::ostringstream Output;
	FSubmissionStream Stream(Output,16);
	std::string Expected = "{\"submissions\":[\n";
	for (int I=0; I<100; ++I)
	{
		FSubmissionRow Row(16);
		Row << "{\"n\":" << I << '}';
		MAHO_TEST_REQUIRE(Context,Stream.Append(Row));
		Expected += std::format("{}{{\"n\":{}}}\n",I?",":"",I);
	}
	MAHO_TEST_REQUIRE(Context,Stream.Close(true,Fields,"{}"));
	MAHO_TEST_CHECK(Context,Output.view()==Expected+"],\"ok\":true,\"error\":\"\",\"gpuTimings\":[{}]}\n");
	FSubmissionRow Good(2);
	Good << "{}";
	MAHO_TEST_CHECK(Context,Good.good() && !Stream.Append(Good) && !Stream.Close(true,Fields,{}));
	for (int Failure=0; Failure<3; ++Failure)
	{
		std::ostringstream Sink;
		FSubmissionStream Bounded(Sink,16);
		MAHO_TEST_REQUIRE(Context,Bounded.Append(Good));
		FSubmissionRow Bad(Failure?32:2);
		if (!Failure) Bad << "{}x";
		else if (Failure==1) Bad << "{\"n\":123456789012345}";
		else Bad << "{\n}";
		MAHO_TEST_CHECK(Context,Bad.good()==(Failure!=0) && !Bounded.Append(Bad) && !Bounded.Append(Good));
		MAHO_TEST_CHECK(Context,!Bounded.Close(true,R"("error":"bad",)",{}) &&
			Sink.view()=="{\"submissions\":[\n{}\n],\"ok\":false,\"error\":\"bad\",\"gpuTimings\":[]}\n");
	}
	std::ostringstream Small;
	FSubmissionStream Summary(Small,Fields.size());
	MAHO_TEST_CHECK(Context,!Summary.Close(true,Fields,"{}") &&
		Small.view()=="{\"submissions\":[\n],\"ok\":false,\"error\":\"View stream summary over budget\"}\n");
	std::ostringstream Broken;
	FSubmissionStream Failed(Broken);
	Broken.setstate(std::ios::badbit);
	MAHO_TEST_CHECK(Context,!Failed.Append(Good) && !Failed.Close(true,Fields,{}));
}
} // namespace

MAHO_TEST_CASE("ViewCulling.CutCapacity", CutCapacity)
MAHO_TEST_CASE("ViewCulling.CutOverflow", CutOverflow)
MAHO_TEST_CASE("ViewCulling.StreamReport", StreamReport)
