/// Project contract. Publish the native fixture and render two views of
/// its masked, two-sided sheet after taking both source roots offline.
#include "TestFramework.h"
#include "PlayerTestProcess.h"
#include "RenderAssetInputFixture.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <numbers>

namespace
{
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fixture = Maho::RenderInputFixture;

void InspectBins(FCaseContext& Context,const std::filesystem::path& Exe,const std::filesystem::path& Root,
	const std::string& Scene,const std::string& Rev)
{
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	std::vector<std::byte> Reference, Visibility;
	for (const std::string Type : {"hardware","hybrid","software"})
	{
		const auto Dump = Root/(Type+".bin");
		const auto Check = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=East","--width=32",
			"--height=32","--stream-views","--raster-depth","--occlusion","--light-grid","--raster-type="+Type,
			"--gpu-dump="+WideToUtf8(Dump.wstring())},Root,Type,30000);
		bool OK{};
		MAHO_TEST_REQUIRE_MSG(Context,Check.Succeeded() && TryReadJsonBool(Check.StdOut,"ok",OK) && OK,Check.Combined());
		const std::string_view Report = Check.StdOut;
		for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
			"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
			MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
		const auto Start = Report.find(R"("stage":"selected")");
		MAHO_TEST_REQUIRE(Context,Start!=Report.npos);
		const auto Row = Report.substr(Start);
		const auto At = FindJsonValueOffset(Row,"depth"), Grid = FindJsonValueOffset(Row,"lightGrid");
		MAHO_TEST_REQUIRE(Context,At!=Row.npos && Grid!=Row.npos && At<Grid);
		const auto D = Row.substr(At,Grid-At);
		const auto Pixels = Number(D,"accepted"), Offset = Number(D,"depthOffset");
		const auto Data = ReadFileBytes(Dump);
		const auto Size = static_cast<std::int64_t>(Data.size());
		MAHO_TEST_REQUIRE(Context,Size==Number(Report,"dumpBytes") && Offset>=0 && Offset+4096<=Size &&
			Pixels>0 && Number(D,"maskRejected")==Pixels && Number(D,"textureSamples")==Pixels &&
			Number(Row.substr(Grid),"covered")==Pixels &&
			Number(D,"rasterType")==(Type=="hardware"?0:Type=="hybrid"?1:2));
		const auto Vis = Number(D,"visibilityOffset");
		MAHO_TEST_REQUIRE(Context,Number(D,"version")==2 && Number(D,"clusters")==1 && Vis>=0 &&
			Number(D,"mainVisibilityOffset")==Vis+8192 && Number(D,"referenceVisibilityOffset")==Vis+16384 &&
			Number(D,"rankToTaskOffset")==Vis+24576 && Number(D,"taskToRankOffset")==Vis+24580 &&
			Number(Row.substr(Grid),"tableOffset")==Vis+24584 && Vis+24584<=Size);
		const auto* Raw = Data.data()+Vis;
		MAHO_TEST_CHECK(Context,!std::memcmp(Raw,Raw+8192,8192) && !std::memcmp(Raw,Raw+16384,8192));
		std::uint64_t Maps{};
		std::memcpy(&Maps,Raw+24576,8);
		MAHO_TEST_CHECK(Context,!Maps);
		if (Type=="hardware")
		{
			MAHO_TEST_CHECK(Context,FindJsonValueOffset(D,"bins")==D.npos);
			Visibility.assign(Raw,Raw+8192);
			Reference.resize(4096);
			std::memcpy(Reference.data(),Data.data()+Offset,4096);
			continue;
		}
		MAHO_TEST_CHECK(Context,std::memcmp(Reference.data(),Data.data()+Offset,4096)==0 &&
			std::memcmp(Visibility.data(),Raw,8192)==0);
		const auto Bins = FindJsonValueOffset(D,"bins");
		MAHO_TEST_REQUIRE(Context,Bins!=D.npos);
		auto B = D.substr(Bins);
		auto End = Number(B,"hardwareOffset");
		for (const bool Empty : {false,true,false})
		{
			const auto Open = B.find('{'), Close = B.find('}');
			MAHO_TEST_REQUIRE(Context,Open<Close && Close<B.size());
			const auto Bin = B.substr(Open,Close-Open);
			B.remove_prefix(Close+1);
			MAHO_TEST_REQUIRE(Context,Number(Bin,"hardwareOffset")==End && Number(Bin,"softwareOffset")==End &&
				Bin.find(R"("draw":[3,0,0,0,0])")!=Bin.npos &&
				Bin.find(Empty?R"("dispatch":[0,1,1])":R"("dispatch":[1,1,1])")!=Bin.npos);
			if (Empty) continue;
			// Software entries are one cluster task index; hardware is empty.
			MAHO_TEST_REQUIRE(Context,End>=0 && End+4<=Size);
			std::uint32_t Task{};
			std::memcpy(&Task,Data.data()+End,4);
			MAHO_TEST_CHECK(Context,Task==0);
			End += 4;
		}
		MAHO_TEST_CHECK(Context,Vis==End);
	}
}

void InspectSurface(FCaseContext& Context,const std::filesystem::path& Exe,const std::filesystem::path& Root,
	const std::string& Scene,const std::string& Rev)
{
	const auto Dump = Root/"surface.bin";
	const auto Check = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=all",
		"--views-per-frame=2","--width=32","--height=32","--stream-views","--raster-depth","--occlusion",
		"--light-grid","--resolve-surface","--surface-samples=1024","--surface-first=1","--raster-type=hybrid",
		"--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"surface",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Check.Succeeded() && TryReadJsonBool(Check.StdOut,"ok",OK) && OK,Check.Combined());
	const std::string_view Report = Check.StdOut;
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Data = ReadFileBytes(Dump);
	const auto Size = static_cast<std::int64_t>(Data.size());
	MAHO_TEST_REQUIRE(Context,Size==Number(Report,"dumpBytes") && Size>0);
	const auto Reject = Report.find(R"("stage":"bootstrapReject")");
	const auto Production = Report.find(R"("stage":"production")");
	const auto Selected = Report.find(R"("stage":"selected")");
	MAHO_TEST_REQUIRE(Context,Reject<Production && Production<Selected && Selected!=Report.npos &&
		Number(Report.substr(Reject),"epoch")==0 && Number(Report.substr(Production),"snapshot")==1);
	for (const bool Inspect : {false,true})
	{
		auto Views = Report.substr(Inspect?Selected:Production);
		for (int I=1; I<=2; ++I)
		{
			const auto A = FindJsonValueOffset(Views,"depth"), B = FindJsonValueOffset(Views,"lightGrid"),
				E = FindJsonValueOffset(Views,"surface");
			MAHO_TEST_REQUIRE(Context,A<B && B<E && E<Views.size());
			const auto D = Views.substr(A,B-A);
			const auto G = Views.substr(B,E-B);
			Views.remove_prefix(E);
			const auto R = Views.substr(0,Views.find('}'));
			const auto Covered = Number(R,"covered");
			MAHO_TEST_REQUIRE(Context,Number(R,"view")==I && Number(R,"version")==1 && !Number(R,"fault") &&
				Covered>0 && Covered+Number(R,"background")==1024 && Number(R,"masked")==Covered &&
				Number(R,"mirrored")==Covered && Number(R,"withUv")==Covered &&
				Number(R,"textureSamples")==2*Covered && Number(R,"textureRequests")>=2*Covered &&
				!Number(R,"textureMisses") && Number(D,"accepted")==Covered && Number(D,"maskRejected")==Covered &&
				Number(G,"covered")==Covered && Number(R,"sceneSnapshot")==Number(G,"sceneSnapshot") &&
				Number(R,"geometrySnapshot")==Number(D,"geometrySnapshot") &&
				Number(R,"textureSnapshot")==Number(D,"textureSnapshot"));
			if (!Inspect)
			{
				MAHO_TEST_CHECK(Context,!Number(R,"sampleCount") && !Number(R,"pixelsWords") &&
					!Number(R,"samplesWords") && Number(R,"readbackBytes")==128);
				continue;
			}
			const auto Pixels = Number(R,"pixelsOffset"), Samples = Number(R,"samplesOffset");
			const auto Vis = Number(D,"visibilityOffset");
			MAHO_TEST_REQUIRE(Context,Pixels>=0 && Vis>=0 && Vis+8192<=Pixels && Samples==Pixels+8192*4 &&
				Number(R,"firstPixel")==1 && Number(R,"sampleCount")==1023 && Number(R,"pixelsWords")==8192 &&
				Number(R,"samplesWords")==1023*320 && Samples+4*1023*320<=Size);
			std::int64_t Seen{};
			for (int J=1; J<1024; ++J)
			{
				std::uint32_t S[320]{},P[8]{},Winner[2]{};
				std::memcpy(S,Data.data()+Samples+(J-1)*sizeof(S),sizeof(S));
				std::memcpy(P,Data.data()+Pixels+J*sizeof(P),sizeof(P));
				std::memcpy(Winner,Data.data()+Vis+J*sizeof(Winner),sizeof(Winner));
				MAHO_TEST_CHECK(Context,S[2]==Winner[0] && S[3]==Winner[1] && bool(P[6]&1u)==bool(Winner[0]));
				if (!Winner[0]) continue;
				++Seen;
				MAHO_TEST_CHECK(Context,S[1]==static_cast<std::uint32_t>(J) && !S[29] && S[36]==1 &&
					(P[6]>>8)==9 && S[128+5] && S[128+3*24+5] && !std::memcmp(P,S+77,12));
			}
			MAHO_TEST_CHECK(Context,Seen==Covered);
		}
	}
	const auto Invalid = [&](std::initializer_list<std::string> Args)
	{
		std::vector<std::string> Command{"--inspect-view-culling",Scene,Rev,"--stream-views"};
		Command.insert(Command.end(),Args);
		const auto Bad = RunChildProcess(Exe,Command,Root,"bad",30000);
		MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
			TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK);
	};
	Invalid({"--resolve-surface"});
	Invalid({"--raster-depth","--surface-samples=1"});
	Invalid({"--raster-depth","--resolve-surface","--surface-first=1"});
	Invalid({"--raster-depth","--resolve-surface","--surface-samples=65537"});
}

void InspectDirect(FCaseContext& Context,const std::filesystem::path& Exe,const std::filesystem::path& Root,
	const std::string& Scene,const std::string& Rev)
{
	// Two opposite directions illuminate the two sides of one mirrored
	// masked plane. Move the point lamp through it, delete and republish.
	// A zero tile budget forces a complete local scan on this view.
	const auto Dump = Root/"direct.bin";
	const auto Check = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=all",
		"--views-per-frame=2","--width=65","--height=49","--stream-views","--raster-depth","--occlusion",
		"--raster-type=hybrid","--light-grid","--lights-per-tile=0","--resolve-surface","--direct-light",
		"--move-light=Lamp,0,0,-4","--cycle-light=Lamp","--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"direct",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Check.Succeeded() && TryReadJsonBool(Check.StdOut,"ok",OK) && OK,Check.Combined());
	const std::string_view Report = Check.StdOut;
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	const auto Stage = [&](std::string_view Name)
	{
		const auto At = Report.find(std::string("\"stage\":\"")+std::string(Name)+"\"");
		MAHO_TEST_CHECK_MSG(Context,At!=Report.npos,std::string(Name));
		if (At==Report.npos) return std::string_view{};
		const auto Row = Report.substr(At);
		return Row.substr(0,Row.find("\"stage\":",1));
	};
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Data = ReadFileBytes(Dump);
	const auto Size = static_cast<std::int64_t>(Data.size());
	constexpr std::int64_t Area = 65*49;
	// Submission objects also have directLight. Only the root member
	// after the streamed array describes the layout in words.
	const auto Summary = Report.rfind("\n],\"ok\":");
	MAHO_TEST_REQUIRE(Context,Summary!=Report.npos);
	const auto RootFields = Report.substr(Summary);
	const auto Layout = FindJsonValueOffset(RootFields,"directLight");
	MAHO_TEST_REQUIRE(Context,Size>0 && Size==Number(Report,"dumpBytes") && Layout!=Report.npos &&
		Number(RootFields.substr(Layout),"termWords")==8 && Number(RootFields.substr(Layout),"pixelWords")==4);
	MAHO_TEST_REQUIRE(Context,!Number(Stage("bootstrapReject"),"epoch") && !Number(Stage("lightMoveReject"),"epoch") &&
		Number(Stage("lightMoveReject"),"revision")==Number(Stage("lightMoved"),"revision"));
	for (const std::string_view Label : {"production","selected","lightMoved","lightMovedStill",
		"lightRemoved","lightRemovedStill","lightReused","lightReusedStill"})
	{
		const bool Initial = Label=="production" || Label=="selected";
		const bool Removed = Label.starts_with("lightRemoved");
		auto Views = Stage(Label);
		int FrontViews{};
		for (int I=1; I<=2; ++I)
		{
			const auto Grid = FindJsonValueOffset(Views,"lightGrid");
			const auto Surface = FindJsonValueOffset(Views,"surface");
			const auto Direct = FindJsonValueOffset(Views,"directLight");
			MAHO_TEST_REQUIRE(Context,Grid<Surface && Surface<Direct && Direct<Views.size());
			const auto G = Views.substr(Grid,Surface-Grid);
			const auto S = Views.substr(Surface,Direct-Surface);
			Views.remove_prefix(Direct);
			const auto L = Views.substr(0,Views.find('}'));
			const auto N = Number(S,"covered");
			const bool Front = Number(S,"backFacing")==0;
			if (Front) ++FrontViews;
			const bool Lamp = !Removed && Front==Initial;
			MAHO_TEST_REQUIRE_MSG(Context,Number(L,"version")==1 && Number(L,"view")==I && !Number(L,"fault") &&
				Number(L,"width")==65 && Number(L,"height")==49 &&
				Number(L,"sceneSnapshot")==Number(S,"sceneSnapshot") &&
				Number(L,"geometrySnapshot")==Number(S,"geometrySnapshot") &&
				Number(L,"textureSnapshot")==Number(S,"textureSnapshot") &&
				Number(L,"revision")==Number(G,"revision") && Number(L,"live")==(Removed?3:4) &&
				Number(G,"sky")==1 && N>0 && Number(L,"covered")==N && Number(L,"consumed")==N &&
				Number(L,"mirrored")==N && Number(S,"masked")==N && Number(L,"backFacing")==(Front?0:N) &&
				Number(L,"withNormal")==N && Number(L,"lit")==N && Number(L,"directionalTests")==2*N &&
				Number(L,"localTests")==(Removed?0:N) && Number(L,"contributions")==(Lamp?2*N:N) &&
				Number(L,"outside")+Number(L,"overflow")==(Removed?0:N) &&
				!Number(L,"unresolved") && !Number(L,"coincident"),std::string(L));
			if (Label=="production")
			{
				MAHO_TEST_CHECK(Context,Number(L,"readbackBytes")==128 && !Number(L,"termsWords") &&
					!Number(L,"pixelsWords") && FindJsonValueOffset(L,"termsOffset")==L.npos &&
					FindJsonValueOffset(L,"pixelsOffset")==L.npos);
				continue;
			}
			const auto Inputs = Number(S,"pixelsOffset"), Terms = Number(L,"termsOffset"), Pixels = Number(L,"pixelsOffset");
			MAHO_TEST_REQUIRE(Context,Inputs>=0 && !Number(S,"sampleCount") && Terms==Inputs+32*Area &&
				Pixels==Terms+32*Area && Pixels+16*Area<=Size && Number(L,"readbackBytes")==128+48*Area &&
				Number(L,"termsWords")==8*Area && Number(L,"pixelsWords")==4*Area);
			const auto F = [](std::uint32_t W){ return static_cast<double>(std::bit_cast<float>(W)); };
			std::int64_t Covered{};
			for (std::int64_t J=0; J<Area; ++J)
			{
				std::uint32_t P[8]{},T[8]{},Sum[4]{};
				std::memcpy(P,Data.data()+Inputs+J*32,32);
				std::memcpy(T,Data.data()+Terms+J*32,32);
				std::memcpy(Sum,Data.data()+Pixels+J*16,16);
				if (!(P[6]&1u))
				{
					for (const auto W : T) MAHO_TEST_CHECK(Context,!W);
					for (const auto W : Sum) MAHO_TEST_CHECK(Context,!W);
					continue;
				}
				++Covered;
				MAHO_TEST_CHECK(Context,(P[6]&47u)==(Front?47u:45u) && F(P[5])==1.0 &&
					(T[3]&47u)==(P[6]&47u) && T[3]==Sum[3] && T[7]==(Lamp?2u:1u));
				// z=0 on the plane. The source is 2 m above or below it.
				// Check the 8 m influence window, 0.5 m emitter and cosine in double.
				const double D2 = F(P[0])*F(P[0])+F(P[1])*F(P[1])+4.0;
				const double Window = 1.0-D2*D2/(64.0*64.0);
				const double Local = Lamp ? 20.0*Window*Window*2.0/(std::sqrt(D2)*(D2+0.25)) : 0.0;
				const double Red = Front ? 4.0 : 1.0;
				MAHO_TEST_CHECK(Context,F(T[0])==Red && F(T[1])==2 && F(T[2])==0 &&
					std::abs(F(T[4])-Local)<5e-6 && F(T[5])==0 && std::abs(F(T[6])-0.25*Local)<2e-6 &&
					std::abs(F(Sum[0])-(Red+Local))<6e-6 && Sum[1]==T[1] && Sum[2]==T[6]);
			}
			MAHO_TEST_CHECK(Context,Covered==N);
		}
		MAHO_TEST_CHECK(Context,FrontViews==1);
	}
	for (const std::string SingleInput : {"--light-grid","--resolve-surface"})
	{
		const auto Bad = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--stream-views","--raster-depth",
			SingleInput,"--direct-light"},Root,"invalid",30000);
		MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
			TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK && Bad.StdOut.find("InvalidViewCullingArguments")!=Bad.StdOut.npos);
	}
}

void InspectShadow(FCaseContext& Context,const std::filesystem::path& Exe,const std::filesystem::path& Root,
	const std::string& Scene,const std::string& Rev)
{
	const auto Dump = Root/"shadow.bin";
	const auto Check = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=East",
		"--width=65","--height=49","--stream-views","--raster-depth","--occlusion",
		"--raster-type=hybrid","--light-grid","--resolve-surface","--direct-light","--shadow-visibility",
		"--move-instance=B,8,0,0","--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"shadow",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Check.Succeeded() && TryReadJsonBool(Check.StdOut,"ok",OK) && OK,Check.Combined());
	const std::string_view Report = Check.StdOut;
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	const auto Data = ReadFileBytes(Dump);
	const auto Size = static_cast<std::int64_t>(Data.size());
	MAHO_TEST_REQUIRE(Context,Size>0 && Size==Number(Report,"dumpBytes") && Number(Report,"maxWitnesses")==1024);
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Word = [&](std::int64_t Offset)
	{
		std::uint32_t Result{};
		std::memcpy(&Result,Data.data()+Offset,4);
		return Result;
	};
	constexpr std::int64_t Area = 65*49, Prefix = 32+1024*32+12;
	for (const std::string_view Label : {"production","selected","moveReject","moved","movedStill"})
	{
		const auto At = Report.find(std::string("\"stage\":\"")+std::string(Label)+"\"");
		MAHO_TEST_REQUIRE(Context,At!=Report.npos);
		auto Row = Report.substr(At);
		Row = Row.substr(0,Row.find("\"stage\":",1));
		if (Label=="moveReject")
		{
			MAHO_TEST_CHECK(Context,!Number(Row,"epoch") && FindJsonValueOffset(Row,"shadow")==Row.npos);
			continue;
		}
		const auto Light = FindJsonValueOffset(Row,"directLight");
		const auto Mask = FindJsonValueOffset(Row,"shadow");
		MAHO_TEST_REQUIRE(Context,Light<Mask && Mask<Row.size());
		const auto Direct = Row.substr(Light,Mask-Light), Shadow = Row.substr(Mask);
		const auto Covered = Number(Direct,"covered");
		MAHO_TEST_REQUIRE(Context,Covered>0 && Covered==Number(Direct,"lit") &&
			FindJsonValueOffset(Shadow,"header")!=Row.npos && FindJsonValueOffset(Shadow,"report")!=Row.npos);
		if (Label=="production")
		{
			MAHO_TEST_CHECK(Context,Number(Direct,"readbackBytes")==384 && !Number(Shadow,"bufferWords") &&
				!Number(Shadow,"termsWords") && !Number(Shadow,"pixelsWords") && FindJsonValueOffset(Shadow,"bufferOffset")==Row.npos);
			continue;
		}
		const auto Original = Number(Direct,"pixelsOffset");
		const auto Base = Number(Shadow,"bufferOffset"), Terms = Number(Shadow,"termsOffset");
		const auto Pixels = Number(Shadow,"pixelsOffset");
		MAHO_TEST_REQUIRE(Context,Original>=0 && Base==Original+16*Area &&
			Number(Shadow,"bufferWords")==Prefix+17*Area && Terms==Base+4*(Prefix+17*Area) &&
			Number(Shadow,"termsWords")==8*Area && Pixels==Terms+32*Area &&
			Number(Shadow,"pixelsWords")==4*Area && Pixels+16*Area<=Size);
		std::int64_t Rays{}, Blocked{};
		for (std::int64_t I=0; I<Area; ++I)
		{
			const auto P = Base+4*(Prefix+17*I);
			const auto Request = Word(P+60), Occlusion = Word(P+64);
			const auto Low = Occlusion&0xffffu;
			const bool Hit = Low==65535u;
			Rays += Request;
			Blocked += Hit;
			const auto Clear = Word(Original+16*I);
			MAHO_TEST_CHECK(Context,Request==std::uint32_t(Clear!=0) && (!Hit || Request) &&
				(Low==0u || Hit) && (Occlusion>>16)==0u &&
				Word(Pixels+16*I)==(Hit?0:Clear) && Word(Terms+32*I+28)==Request-Hit);
		}
		MAHO_TEST_CHECK(Context,Rays==Covered && Rays==Word(Base+64) && Blocked==Word(Base+68) &&
			(Label=="selected"?Blocked>0 && Word(Base+84)>0:Blocked==0));
	}
	const auto Bad = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--stream-views","--raster-depth",
		"--light-grid","--resolve-surface","--shadow-visibility"},Root,"invalid",30000);
	MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
		TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK && Bad.StdOut.find("InvalidViewCullingArguments")!=Bad.StdOut.npos);
}

void InspectIndirect(FCaseContext& Context,const std::filesystem::path& Exe,const std::filesystem::path& Root,
	const std::string& Scene,const std::string& Rev)
{
	const auto Dump = Root/"indirect.bin";
	const auto Check = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=East,West",
		"--views-per-frame=2","--width=65","--height=49","--stream-views","--raster-depth","--occlusion",
		"--raster-type=hybrid","--light-grid","--resolve-surface","--direct-light","--shadow-visibility",
		"--indirect-light","--cycle-sky","--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"indirect",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Check.Succeeded() && TryReadJsonBool(Check.StdOut,"ok",OK) && OK,Check.Combined());
	const std::string_view Report = Check.StdOut;
	const auto Number = [&](std::string_view Row,std::string_view Key)
	{
		std::int64_t Value{};
		MAHO_TEST_CHECK_MSG(Context,TryReadJsonNumber(Row,Key,Value),std::string(Key));
		return Value;
	};
	const auto Data = ReadFileBytes(Dump);
	const auto Size = static_cast<std::int64_t>(Data.size());
	MAHO_TEST_REQUIRE(Context,Size>0 && Size==Number(Report,"dumpBytes"));
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Report,Key)==0,Key);
	const auto Word = [&](std::int64_t Offset)
	{
		std::uint32_t Result{};
		std::memcpy(&Result,Data.data()+Offset,4);
		return Result;
	};
	constexpr std::int64_t Area = 65*49;
	for (const std::string_view Label : {"production","selected","skyRemoveReject","skyRemoved","skyRemovedStill",
		"skyRestored","skyRestoredStill"})
	{
		const auto At = Report.find(std::string("\"stage\":\"")+std::string(Label)+"\"");
		MAHO_TEST_REQUIRE(Context,At!=Report.npos);
		auto Row = Report.substr(At);
		Row = Row.substr(0,Row.find("\"stage\":",1));
		const auto Source = FindJsonValueOffset(Row,"skySource");
		MAHO_TEST_REQUIRE(Context,Source!=Row.npos);
		const bool First = Label=="production" || Label=="selected";
		const int Revision = First?1:Label.starts_with("skyRestored")?3:2;
		const bool Present = Revision!=2;
		bool Enabled{};
		MAHO_TEST_CHECK(Context,Number(Row.substr(Source),"revision")==Revision &&
			TryReadJsonBool(Row.substr(Source),"present",Enabled) && Enabled==Present);
		if (Label=="skyRemoveReject")
		{
			MAHO_TEST_CHECK(Context,!Number(Row,"epoch") && FindJsonValueOffset(Row,"indirectLight")==Row.npos);
			continue;
		}
		for (const std::string_view Id : {"East","West"})
		{
			const auto Camera = Row.find(std::string("\"cameraId\":\"")+std::string(Id)+"\"");
			MAHO_TEST_REQUIRE(Context,Camera!=Row.npos);
			auto View = Row.substr(Camera);
			// The nested camera descriptor repeats cameraId. The next
			// view begins with its own mode, after all lighting records.
			View = View.substr(0,View.find("{\"mode\":"));
			const auto Shadow = FindJsonValueOffset(View,"shadow"), Sky = FindJsonValueOffset(View,"indirectLight");
			MAHO_TEST_REQUIRE(Context,Shadow<Sky && Sky<View.size());
			const auto D = View.substr(Shadow,Sky-Shadow), E = View.substr(Sky);
			const auto Covered = Number(E,"covered");
			MAHO_TEST_REQUIRE_MSG(Context,Covered>0 && Number(E,"skyRevision")==Revision && Number(E,"consumed")==Covered &&
				Number(E,"indirectLit")==Covered*Present && Number(E,"directLit")==Covered*(Id=="East") &&
				Number(E,"combinedLit")==Covered*(Present || Id=="East") && !Number(E,"fault") &&
				Number(E,"evaluatedPixels")==Area && Number(E,"composedPixels")==Area,
				std::string(Label)+" "+std::string(Id)+" "+std::string(E.substr(0,E.find('}'))));
			if (Label=="production")
			{
				MAHO_TEST_CHECK(Context,Number(E,"readbackBytes")==128 && !Number(E,"irradianceWords") &&
					!Number(E,"pixelsWords") && FindJsonValueOffset(E,"irradianceOffset")==E.npos);
				continue;
			}
			const auto Direct = Number(D,"pixelsOffset"), Incident = Number(E,"irradianceOffset");
			const auto Total = Number(E,"pixelsOffset");
			MAHO_TEST_REQUIRE(Context,Direct>=0 && Incident==Direct+16*Area && Total==Incident+16*Area &&
				Total+16*Area<=Size && Number(E,"irradianceWords")==4*Area && Number(E,"pixelsWords")==4*Area &&
				Number(E,"readbackBytes")==128+32*Area);
			std::int64_t Actual{};
			for (std::int64_t I=0; I<Area; ++I)
			{
				const auto Flags = Word(Direct+16*I+12);
				Actual += Flags&1u;
				MAHO_TEST_CHECK(Context,Word(Total+16*I+12)==Flags && Word(Incident+16*I+12)==(Flags&47u));
				constexpr double Irradiance[]{.75*std::numbers::pi,.125*std::numbers::pi,std::numbers::pi};
				for (int C=0; C<3; ++C)
				{
					const auto Offset = 16*I+4*C;
					const auto Incoming = std::bit_cast<float>(Word(Incident+Offset));
					const auto Visible = std::bit_cast<float>(Word(Direct+Offset));
					const auto Sum = std::bit_cast<float>(Word(Total+Offset));
					const auto Expected = Present && Flags?Irradiance[C]:0.;
					MAHO_TEST_CHECK(Context,std::abs(Incoming-Expected)<=1.e-6*Expected && Sum==Visible+Incoming);
				}
			}
			MAHO_TEST_CHECK(Context,Actual==Covered);
		}
	}
	const auto Bad = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--stream-views","--raster-depth",
		"--light-grid","--resolve-surface","--direct-light","--indirect-light"},Root,"missingShadow",30000);
	MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
		TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK && Bad.StdOut.find("InvalidViewCullingArguments")!=Bad.StdOut.npos);
}

enum class EInspectionType { Depth, Bins, Surface, Direct, Shadow, Indirect };

void PublishAndInspect(FCaseContext& Context,EInspectionType Type)
{
	FScopedTempDirectory Temp;
	const auto& Root = Temp.Get();
	const auto Source = Root/"input", Cache = Root/"cache", Output = Root/"deploy", Dump = Root/"depth.bin";
	const auto Exe = GetExecutableDirectory()/"MahoGamePlayer.exe";
	MAHO_TEST_REQUIRE(Context,!Root.empty() && Fixture::Write(Source));
	std::string Manifest(Fixture::Manifest);
	// Section zero has UVs and all texels pass. The coincident second
	// section lacks UVs, and so must fail coverage from either direction.
	constexpr std::string_view Cutoff = R"("alphaCutoff":0.75)";
	const auto CutoffAt = Manifest.find(Cutoff);
	MAHO_TEST_REQUIRE(Context,CutoffAt!=Manifest.npos);
	Manifest.replace(CutoffAt,Cutoff.size(),R"("alphaCutoff":0.05)");
	Manifest.insert(1,R"("benchmarkCameras":[
		{"cameraId":"East","position":[0,0,4],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20},
		{"cameraId":"West","position":[0,0,-4],"target":[0,0,0],"fovYRadians":1.5,"nearZ":1,"farZ":20}],)");
	if (Type==EInspectionType::Direct)
		Manifest.insert(1,R"("lights":[
			{"lightId":"Sun","lightType":"Directional","intensityUnit":"lux","intensity":8,
			 "direction":[0,0,-1],"color":[0.5,0.25,0],"castShadow":true},
			{"lightId":"Fill","lightType":"Directional","intensityUnit":"lux","intensity":2,
			 "direction":[0,0,1],"color":[0.5,1,0]},
			{"lightId":"Lamp","lightType":"Point","intensityUnit":"candelas","intensity":20,
			 "attenuationRadius":8,"sourceRadiusMeters":0.5,"position":[0,0,2],"color":[1,0,0.25]},
			{"lightId":"Sky","lightType":"Sky","intensity":128}],)");
	if (Type==EInspectionType::Indirect)
		Manifest.insert(1,R"("worldFx":{"skyLight":{"color":[0.75,0,0.5],"lowerHemisphereColor":[0,0.25,1],
			"intensityScale":2}},"lights":[{"lightId":"Sun","lightType":"Directional","intensityUnit":"lux",
			"intensity":8,"direction":[0,0,-1],"castShadow":true}],)");
	if (Type==EInspectionType::Shadow)
	{
		// An exact translated copy is two metres above A, eight to its
		// right. It is off-screen and projects back onto A along the sun.
		Manifest.insert(1,R"("lights":[
			{"lightId":"Sun","lightType":"Directional","intensityUnit":"lux","intensity":8,
			 "direction":[-4,0,-1],"castShadow":true}],)");
		Manifest.replace(Manifest.find("[1,2,3]"),7,R"([8,0,2],"scale":[-1,1,1])");
	}
	MAHO_TEST_REQUIRE(Context,Fixture::SaveManifest(Source,Manifest));
	const auto Scene = "--scene-dir="+WideToUtf8(Output.wstring());
	const auto Publish = RunChildProcess(Exe,{"--publish-render-scene","--content-dir="+WideToUtf8(Source.wstring()),
		"--derived-cache="+WideToUtf8(Cache.wstring()),
		Type==EInspectionType::Shadow?"--instance-ids=A,B":"--instance-ids=A",Scene},Root,"publish",30000);
	std::string Revision;
	MAHO_TEST_REQUIRE_MSG(Context,Publish.Succeeded() &&
		TryReadJsonString(Publish.StdOut,"sceneRevision",Revision),Publish.Combined());
	std::error_code Ec;
	std::filesystem::rename(Source,Root/"offline",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	std::filesystem::rename(Cache,Root/"unused",Ec);
	MAHO_TEST_REQUIRE(Context,!Ec);
	const auto Rev = "--scene-revision="+Revision;
	if (Type==EInspectionType::Bins) return InspectBins(Context,Exe,Root,Scene,Rev);
	if (Type==EInspectionType::Surface) return InspectSurface(Context,Exe,Root,Scene,Rev);
	if (Type==EInspectionType::Indirect) return InspectIndirect(Context,Exe,Root,Scene,Rev);
	if (Type==EInspectionType::Shadow) return InspectShadow(Context,Exe,Root,Scene,Rev);
	if (Type==EInspectionType::Direct) return InspectDirect(Context,Exe,Root,Scene,Rev);
	const auto Inspect = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=all",
		"--views-per-frame=2","--width=65","--height=49","--stream-views","--raster-depth","--mask-samples=3",
		"--gpu-dump="+WideToUtf8(Dump.wstring())},Root,"raster",30000);
	bool OK{};
	MAHO_TEST_REQUIRE_MSG(Context,Inspect.Succeeded() &&
		TryReadJsonBool(Inspect.StdOut,"ok",OK) && OK,Inspect.Combined());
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
		Number(Report,"maxPixels")==65*49 && Number(Report,"maskSamples")==3 && Number(Report,"sampleWords")==24);
	const auto Stage = [&](std::string_view Name)
	{
		const auto Start = Report.find(std::string("\"stage\":\"")+std::string(Name)+"\"");
		MAHO_TEST_CHECK(Context,Start!=Report.npos);
		if (Start==Report.npos) return std::string_view{};
		const auto Row = Report.substr(Start);
		return Row.substr(0,Row.find("\"stage\":",1));
	};
	MAHO_TEST_CHECK(Context,Number(Stage("bootstrapReject"),"epoch")==0);
	for (const bool Selected : {false,true})
	{
		const auto Row = Stage(Selected?"selected":"production");
		MAHO_TEST_REQUIRE(Context,Number(Row,"epoch")>0 && Number(Row,"textureView")==1);
		auto Views = Row;
		std::int64_t Requests{}, End{};
		for (std::int64_t Id=1; Id<=2; ++Id)
		{
			const auto Begin = Views.find("\"cameraId\":");
			MAHO_TEST_REQUIRE(Context,Begin!=Views.npos);
			Views.remove_prefix(Begin);
			const auto View = Views.substr(0,Views.find("\"cameraId\":",1));
			Views.remove_prefix(View.size());
			const auto At = FindJsonValueOffset(View,"depth");
			MAHO_TEST_REQUIRE_MSG(Context,At!=View.npos && Number(View,"view")==Id &&
				Number(View,"textureSamples")==(Selected?6:0),std::string(View));
			const auto Depth = View.substr(At);
			const auto Count = Number(Depth,"accepted");
			MAHO_TEST_CHECK(Context,Count>=3 && Number(Depth,"view")==Id && Number(Depth,"fault")==0 &&
				Number(Depth,"faces")==2 && Number(Depth,"masked")==Count*2 && Number(Depth,"fragments")==Count*2 &&
				Number(Depth,"maskRejected")==Count && Number(Depth,"textureSamples")==Count &&
				Number(Depth,"textureRequests")==Count && Number(Depth,"sceneSnapshot")==Number(Row,"snapshot") &&
				Number(Depth,"geometrySnapshot")==Number(Row,"geometrySnapshot") &&
				Number(Depth,"textureSnapshot")==Number(Row,"textureSnapshot"));
			Requests += Count;
			if (!Selected)
			{
				MAHO_TEST_CHECK(Context,Number(Depth,"readbackBytes")==148 && Number(Depth,"sampleCount")==0 &&
					FindJsonValueOffset(Depth,"depthOffset")==Depth.npos &&
					FindJsonValueOffset(Depth,"visibilityOffset")==Depth.npos &&
					FindJsonValueOffset(Depth,"rankToTaskOffset")==Depth.npos &&
					FindJsonValueOffset(Depth,"taskToRankOffset")==Depth.npos);
				continue;
			}
			constexpr std::int64_t Area = 65*49, Pyramid = 33*25+17*13+9*7+5*4+3*2+2+1;
			const auto Front = Number(Depth,"depthOffset");
			MAHO_TEST_CHECK(Context,Number(View,"taskOffset")==End && Number(Depth,"backDepthOffset")==Front+4*Area &&
				Number(Depth,"maskDepthOffset")==Front+8*Area && Number(Depth,"pyramidOffset")==Front+12*Area &&
				Number(Depth,"pyramidWords")==Pyramid && Number(Depth,"sampleOffset")==Front+12*Area+4*Pyramid &&
				Number(Depth,"sampleCount")==3);
			const auto Vis = Front+12*Area+4*Pyramid+4*3*24;
			End = Vis+8*Area+8;
			MAHO_TEST_REQUIRE(Context,Front>=0 && End<=Size && Number(Depth,"version")==2 &&
				Number(Depth,"visibilityOffset")==Vis && Number(Depth,"rankToTaskOffset")==Vis+8*Area &&
				Number(Depth,"taskToRankOffset")==Vis+8*Area+4 &&
				FindJsonValueOffset(Depth,"referenceVisibilityOffset")==Depth.npos &&
				FindJsonValueOffset(Depth,"mainVisibilityOffset")==Depth.npos);
			std::uint64_t Maps{};
			std::memcpy(&Maps,Bytes.data()+End-8,8);
			MAHO_TEST_CHECK(Context,!Maps);
			std::int64_t Filled{};
			for (std::int64_t I=0; I<Area; ++I)
			{
				const auto Read = [&](std::int64_t Plane)
				{
					std::uint32_t Word{};
					std::memcpy(&Word,Bytes.data()+Front+4*(Plane*Area+I),4);
					return Word;
				};
				MAHO_TEST_CHECK(Context,Read(0)==Read(2) && !Read(1));
				std::uint32_t Word[2]{};
				std::memcpy(Word,Bytes.data()+Vis+8*I,8);
				if (Read(0))
				{
					++Filled;
					MAHO_TEST_CHECK(Context,(Word[0]>>8)==1 && Word[1]+1==Read(0));
				}
				else MAHO_TEST_CHECK(Context,!Word[0] && !Word[1]);
			}
			MAHO_TEST_CHECK(Context,Filled==Count);
		}
		MAHO_TEST_CHECK(Context,Number(Row,"requests")==Requests && Number(Row,"hits")==Requests &&
			Number(Row,"misses")==0 && (!Selected || End==Size));
	}
	const auto Reject = [&](std::initializer_list<std::string> Args)
	{
		std::vector<std::string> Command{"--inspect-view-culling",Scene,Rev};
		Command.insert(Command.end(),Args);
		const auto Bad = RunChildProcess(Exe,Command,Root,"bad",30000);
		MAHO_TEST_CHECK(Context,Bad.bStarted && !Bad.bTimedOut && !Bad.Succeeded() &&
			TryReadJsonBool(Bad.StdOut,"ok",OK) && !OK && Bad.StdOut.find("InvalidViewCullingArguments")!=Bad.StdOut.npos);
	};
	Reject({"--raster-depth"});
	Reject({"--stream-views","--mask-samples=2"});
	Reject({"--stream-views","--raster-depth","--mask-samples=0"});
	Reject({"--stream-views","--raster-type=software"});
	Reject({"--stream-views","--raster-depth","--raster-type=wrong"});
	Reject({"--stream-views","--raster-depth","--raster-type=hybrid","--raster-type=hardware"});
	Reject({"--stream-views","--raster-depth","--width=4294967295","--height=2"});
	Reject({"--stream-views","--occlusion"});
	Reject({"--stream-views","--raster-depth","--camera-cut"});
	Reject({"--stream-views","--raster-depth","--occlusion","--move-camera=0,nan,0"});
	Reject({"--stream-views","--raster-depth","--occlusion","--resize=1x0"});
	Reject({"--stream-views","--raster-depth","--occlusion","--move-instance=A,1,2"});

	// Same deployment. Swap the cameras, move the only sheet out of
	// view, then translate the cameras by exactly the same displacement.
	const auto Temporal = RunChildProcess(Exe,{"--inspect-view-culling",Scene,Rev,"--cameras=East,West,West,East",
		"--views-per-frame=2","--width=65","--height=49","--stream-views","--raster-depth","--occlusion",
		"--move-instance=A,16,0,0","--move-camera=16,0,0","--camera-cut","--resize=41x31"},Root,"temporal",30000);
	MAHO_TEST_REQUIRE_MSG(Context,Temporal.Succeeded() &&
		TryReadJsonBool(Temporal.StdOut,"ok",OK) && OK,Temporal.Combined());
	const std::string_view Timeline = Temporal.StdOut;
	for (auto Key : {"blockingUploads","blockingReadbacks","waitIdle","validationErrors",
		"validationWarnings","liveGpuResourcesBeforeShutdown","reclaimedGpuLeaks"})
		MAHO_TEST_CHECK_MSG(Context,Number(Timeline,Key)==0,Key);
	const auto AtStage = [&](std::string_view Name,std::size_t Start=0)
	{
		const auto Pos = Timeline.find(std::string("\"stage\":\"")+std::string(Name)+"\"",Start);
		MAHO_TEST_CHECK_MSG(Context,Pos!=Timeline.npos,std::string(Name));
		if (Pos==Timeline.npos) return std::string_view{};
		const auto Row = Timeline.substr(Pos);
		return Row.substr(0,Row.find("\"stage\":",1));
	};
	const auto Rejected = AtStage("moveReject");
	MAHO_TEST_CHECK(Context,!Number(Rejected,"epoch") && Number(Rejected,"snapshot")==Number(AtStage("moved"),"snapshot"));
	auto Previous = AtStage("selected");
	for (const std::string_view Label : {"arrival","moved","movedStill","cameraMoved","cameraStill",
		"cameraCut","cameraCutStill","resized","resizedStill"})
	{
		const auto Row = AtStage(Label);
		const bool Reset = Label=="cameraCut" || Label=="resized";
		const bool Empty = Label=="moved" || Label=="movedStill";
		const bool Small = Label=="resized" || Label=="resizedStill";
		auto Views = Row;
		std::int64_t Feedback{};
		for (std::int64_t Id=2; Id>0; --Id)
		{
			const auto Offset = FindJsonValueOffset(Views,"depth");
			MAHO_TEST_REQUIRE(Context,Offset!=Views.npos);
			Views.remove_prefix(Offset);
			const auto Depth = Views.substr(0,Views.find("\"mode\":"));
			MAHO_TEST_CHECK_MSG(Context,Number(Depth,"view")==Id && Number(Depth,"rasterLane")==Id-1 &&
				Number(Depth,"historyEpoch")==(Reset?0:Number(Previous,"epoch")) &&
				Number(Depth,"historySnapshot")==(Reset?0:Number(Previous,"snapshot")) &&
				Number(Depth,"sequence")==Number(Reset?Row:Previous,Reset?"snapshot":"sequence") &&
				Number(Depth,"width")==(Small?41:65) && Number(Depth,"height")==(Small?31:49) &&
				Number(Depth,"clusters")==(Empty?0:1) && (Number(Depth,"accepted")==0)==Empty,std::string(Label));
			Feedback += Number(Depth,"textureRequests");
		}
		MAHO_TEST_CHECK(Context,Number(Row,"requests")==Feedback && Number(Row,"hits")==Feedback);
		// After arrival the second station converges and exports its own
		// selected frame. This is the last successful submit before motion.
		Previous = Label=="arrival" ? AtStage("selected",Timeline.find(Row)) : Row;
	}
}
void Deployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Depth); }
void HybridDeployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Bins); }
void SurfaceDeployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Surface); }
void IndirectDeployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Indirect); }
void ShadowDeployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Shadow); }
void DirectDeployment(FCaseContext& Context) { PublishAndInspect(Context,EInspectionType::Direct); }
} // namespace

MAHO_TEST_CASE("DepthRaster.Deployment",Deployment)
MAHO_TEST_CASE("HybridRaster.Deployment",HybridDeployment)
MAHO_TEST_CASE("SurfaceResolve.Deployment",SurfaceDeployment)
MAHO_TEST_CASE("DirectLighting.Deployment",DirectDeployment)
MAHO_TEST_CASE("ShadowVisibility.Deployment",ShadowDeployment)
MAHO_TEST_CASE("IndirectLighting.Deployment",IndirectDeployment)
