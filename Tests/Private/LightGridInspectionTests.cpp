/// Publish MSI1 and remove the source dependencies before the player
/// constructs two simultaneous views and changes the light set.
#include "TestFramework.h"
#include "PlayerTestProcess.h"
#include "RenderAssetInputFixture.h"

#include <bit>
#include <cstring>

namespace
{
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;

void Deployment(FCaseContext& Context)
{
	FScopedTempDirectory Temp;
	const auto& Root = Temp.Get();
	const auto Source = Root/"input", Cache = Root/"cache", Output = Root/"deploy", Dump = Root/"light.bin";
	const auto Exe = GetExecutableDirectory()/"MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context,!Root.empty() && Fixture::Write(Source));
	std::string Manifest(Fixture::Manifest);
	Manifest.insert(1,R"("benchmarkCameras":[
		{"cameraId":"East","position":[0,0,4],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20},
		{"cameraId":"West","position":[0,0,-4],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20}],
		"lights":[
		{"lightId":"Sun","lightType":"Directional","castShadow":true},
		{"lightId":"Lamp","lightType":"Point","intensityUnit":"ev","intensity":-1,
		  "castShadow":true,"attenuationRadius":8,"sourceRadiusMeters":0.5},
		{"lightId":"Fill","lightType":"Directional","intensityUnit":"lux","intensity":0},
		{"lightId":"Environment","lightType":"Sky"},
		{"lightId":"Other","lightType":"Rect","intensityUnit":"unitless","attenuationRadius":8}],)");
	Manifest.replace(Manifest.find("0.75"),4,"0.05");
	MAHO_TEST_REQUIRE(Context,Fixture::SaveManifest(Source,Manifest));
	const auto Scene = "--scene-dir="+WideToUtf8(Output.wstring());
	const auto Publish = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),"--instance-ids=A",Scene},Root,"publish",30000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context,Publish.Succeeded() &&
		TryReadJsonString(Publish.StdOut,"sceneRevision",Revision),Publish.Combined());
	std::error_code Ec;
	std::filesystem::rename(Source,Root/"offline",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	std::filesystem::rename(Cache,Root/"unused",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	const auto Rev = "--scene-revision="+Revision;
	const auto Inspect = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=all",
		"--views-per-frame=2","--width=65","--height=49","--stream-views","--raster-depth","--occlusion",
		"--light-grid","--lights-per-tile=1","--move-light=Lamp,64,0,0","--cycle-light=Other",
		"--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"inspect",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Inspect.Succeeded() && TryReadJsonBool(Inspect.StdOut,"ok",OK) && OK,Inspect.Combined());
	const std::string_view Report = Inspect.StdOut;
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Bytes = ReadFileBytes(Dump);
	const auto Size = static_cast<std::int64_t>(Bytes.size());
	MAHO_TEST_REQUIRE(Context,Size>0 && Size==Number(Report,"dumpBytes") &&
		Number(Report,"slots")==5 && Number(Report,"lightsPerTile")==1 && Number(Report,"lightWords")==36);
	const auto Stage = [&](std::string_view Name)
	{
		const auto Start = Report.find(std::string("\"stage\":\"")+std::string(Name)+"\"");
		MAHO_TEST_CHECK_MSG(Context,Start!=Report.npos,std::string(Name));
		if (Start==Report.npos) return std::string_view{};
		const auto Row = Report.substr(Start);
		return Row.substr(0,Row.find("\"stage\":",1));
	};
	const auto Lights = [&](std::string_view Name)
	{
		const auto Row = Stage(Name);
		const auto At = FindJsonValueOffset(Row,"lightScene");
		MAHO_TEST_CHECK(Context,At!=Row.npos);
		return At==Row.npos ? std::string_view{} : Row.substr(At);
	};
	MAHO_TEST_CHECK(Context,!Number(Stage("bootstrapReject"),"epoch") && !Number(Stage("lightMoveReject"),"epoch") &&
		Number(Lights("lightMoveReject"),"revision")==Number(Lights("lightMoved"),"revision"));
	for (const std::string_view Label : {"production","selected","lightMoved","lightMovedStill",
		"lightRemoved","lightRemovedStill","lightReused","lightReusedStill"})
	{
		const auto Row = Lights(Label);
		const bool Initial = Label=="production" || Label=="selected";
		const bool Removed = Label.starts_with("lightRemoved");
		const auto Update = Label=="production" ? 5 : Label=="selected" || Label.ends_with("Still") ? 0 : 1;
		MAHO_TEST_CHECK_MSG(Context,Number(Row,"uploadedBytes")==Update*148 &&
			Number(Row,"live")==5-Removed && Number(Row,"reused")==int(Label=="lightReused"),std::string(Label));
		auto Views = Row;
		for (int View=1; View<=2; ++View)
		{
			const auto At = FindJsonValueOffset(Views,"lightGrid");
			MAHO_TEST_REQUIRE(Context,At!=Views.npos);
			Views.remove_prefix(At);
			const auto G = Views.substr(0,Views.find("\"mode\":"));
			const auto Covered = Number(G,"covered");
			MAHO_TEST_CHECK_MSG(Context,Number(G,"view")==View && Number(G,"sceneSnapshot")==Number(Row,"snapshot") &&
				Number(G,"revision")==Number(Row,"revision") && Number(G,"fault")==0 && Number(G,"sky")==1 &&
				Number(G,"directional")==2 && Number(G,"local")==1+Initial-Removed && Number(G,"rejected")==!Initial &&
				Covered>0 && Number(G,"hits")==Covered*(3+Initial-Removed) && Number(G,"shadowHits")==Covered*(1+Initial) &&
				Number(G,"overflowPixels")==Covered*Initial,std::string(Label));
			if (Label=="production")
			{
				MAHO_TEST_CHECK(Context,!Number(G,"gridWords") && !Number(G,"pixelsWords") &&
					!Number(G,"tableWords") && Number(G,"readbackBytes")==128);
				continue;
			}
			const auto Table = Number(G,"tableOffset"), Grid = Number(G,"gridOffset"), Pixels = Number(G,"pixelsOffset");
			MAHO_TEST_REQUIRE(Context,Table>=0 && Number(G,"tableWords")==180 && Grid==Table+720 &&
				Pixels==Grid+4*Number(G,"gridWords") && Number(G,"pixelsWords")==65*49*4 &&
				Pixels+65*49*16<=Size);
			std::uint32_t Seen{};
			for (std::size_t I=0; I<5; ++I)
			{
				std::uint32_t W[36]{};
				std::memcpy(W,Bytes.data()+Table+I*sizeof(W),sizeof(W));
				if (!W[0]) continue;
				const auto Id = W[4];
				MAHO_TEST_REQUIRE(Context,Id>0 && Id<=5 && !(Seen&(1u<<Id)) && W[11]==I);
				Seen |= 1u<<Id;
				if (Id==3) // Lamp, sorted between Fill and Other.
					MAHO_TEST_CHECK(Context,W[1]==1 && W[2]==3 && (W[0]&15)==15 &&
						std::bit_cast<float>(W[12])==(Initial?0.f:64.f) && std::bit_cast<float>(W[19])==0.5f &&
						std::bit_cast<float>(W[23])==-1 && std::bit_cast<float>(W[32])==0.5f);
				if (Id==4) MAHO_TEST_CHECK(Context,W[1]==3 && W[6]==(Label.starts_with("lightReused")?2u:1u));
				if (Id==5) MAHO_TEST_CHECK(Context,W[1]==0 && !W[2] && W[3]==4 && (W[0]&7)==3);
			}
			MAHO_TEST_CHECK(Context,Seen==(Removed?46u:62u));
		}
	}
	const auto Reject = [&](std::initializer_list<std::string> Args)
	{
		std::vector<std::string> Command{"--inspect-view-culling",Scene,Rev,"--stream-views"};
		Command.insert(Command.end(),Args);
		const auto Bad = RunChildProcess(Exe,Command,Root,"bad",30000);
		MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
			TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK);
	};
	Reject({"--light-grid"});
	Reject({"--raster-depth","--lights-per-tile=1"});
	Reject({"--raster-depth","--light-grid","--light-slots=4"});
	Reject({"--raster-depth","--light-grid","--light-slots=0"});
	Reject({"--raster-depth","--light-grid","--move-light=Lamp,1,nan,0"});
	Reject({"--raster-depth","--light-grid","--cycle-light="});
}
} // namespace

MAHO_TEST_CASE("LightGrid.Deployment",Deployment)
