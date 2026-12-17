/// Real GPAG depth and light consumer. The synthetic sheet at z=0 fills
/// a 90 degree camera at distance two, so the projection oracle is linear.
#include "RasterSheet.h"

#include <GpuScene/ILightGrid.h>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::VertexDevice;
using namespace Maho::Test::RasterSheet;

constexpr U32 MaxPixels = 17*17, MaxLights = 70;
constexpr FView Eye{91,0,Camera.Position,Camera.Target,Camera.FovYRadians,1,5,17,17,0};

struct FCapture
{
	FFrame Base;
	FLightFrame Lights;
	FDepthFrame Depth;
	FLightGridFrame Grid;
	FRHIFrameReceipt Receipt;
};

enum class EMode { Inspect, Production, Reject, WrongDepth, WrongTable, WrongCamera };

struct FGridDevice final : FVertexDevice
{
	std::unique_ptr<ILightScene> Lights;
	std::unique_ptr<IDepthRaster> Raster;
	std::unique_ptr<ILightGrid> Grid;
	FCapture Pending;
	FLightGridResult Pixels;
	FDepthResult Covered;

	bool Start(Test::FCaseContext& Context,U32 TileCapacity)
	{
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,
			ComputeSha256(std::as_bytes(std::span(&Session,1)))};
		if (!Open(Context,Quad(),Dag,Generation,1)) return false;
		auto* Device = GetService<IGpuScene>();
		Lights = Device->CreateLightScene();
		Raster = Device->CreateDepthRaster();
		Grid = Device->CreateLightGrid();
		const FViewBudget Budget{2,2,0,2*static_cast<U32>(Directory->Nodes.size())};
		return Grid && Raster && Lights && Scene->Initialize(Catalog(false),2,0,Error) &&
			Factory->InitializeView(1,true,Budget,Error) && Raster->Initialize(MaxPixels,true,0,Error,0,ERasterType::Hardware,1) &&
			Lights->Initialize(MaxLights,Error) && Grid->Initialize(MaxPixels,MaxLights,TileCapacity,true,Error);
	}

	bool Submit(const FBatch& Batch,std::span<const FLight> Sources,EMode Mode=EMode::Inspect)
	{
		Pending = {};
		Recorded = false;
		const bool Inspect = Mode!=EMode::Production;
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			auto& B = Pending.Base;
			const GeometryGpu::FPageChange Pin{0,0,0,Generation,Root};
			const auto Slot = Adv.Slot;
			if (!Residency->Record(G,Slot,std::span(&Pin,Installed?0:1),{},false,B.Geometry,Error) ||
				!Scene->Record(G,Slot,Batch,B.Scene,Error) ||
				!Lights->Record(G,Slot,B.Scene,Sources,Pending.Lights,Error) ||
				!Factory->RecordView(G,Slot,B.Scene,B.Geometry,{},Eye,Inspect,B.Vertices,Error) ||
				!Raster->Record(G,Slot,B.Scene,B.Geometry,{},Eye,B.Vertices,Inspect,Pending.Depth,Error))
			{
				G.FailFrame();
				return;
			}
			auto View = Eye;
			if (Mode==EMode::WrongCamera) View.Position.Z += 1;
			if (Mode==EMode::WrongDepth) ++Pending.Depth.SceneSnapshot;
			if (Mode==EMode::WrongTable) ++Pending.Lights.Revision;
			Recorded = Grid->Record(G,Slot,Pending.Lights,View,Pending.Depth,Inspect,Pending.Grid,Error);
			if (!Recorded || Mode==EMode::Reject) G.FailFrame();
		};
		auto Plan = DepthPlan(Eye.Width,Eye.Height,false,Inspect,ERasterType::Hardware,1);
		for (const auto P : {GeometryGpu::ResidencyPlan(!Installed),ScenePlan(!Installed,true,false),
			KVertexViewPlan,LightScenePlan(MaxLights),LightGridPlan()})
		{
			Plan.Buffers += P.Buffers;
			Plan.Textures += P.Textures;
			Plan.Passes += P.Passes;
		}
		const auto Epoch = Execute(&Plan);
		Pending.Receipt = Render->GetLastFrameReceipt();
		return Epoch!=0;
	}

	bool Finish(const FCapture& C)
	{
		if (!Drain()) return false;
		const bool Input = Read(C.Base);
		const bool Depth = Raster->Ready(C.Depth) && Raster->Consume(C.Depth,Covered,Error);
		const bool Valid = Grid->Ready(C.Grid) && Grid->Matches(C.Grid,C.Receipt) && Grid->Consume(C.Grid,Pixels,Error);
		return Input && Depth && Valid && Pixels.SceneSnapshot==C.Lights.Snapshot &&
			Pixels.GeometrySnapshot==Covered.GeometrySnapshot && Pixels.Revision==C.Lights.Revision &&
			Pixels.View==Covered.View && Pixels.Covered==Covered.Accepted;
	}

	bool Draw(const FBatch& Batch,std::span<const FLight> Sources,EMode Mode=EMode::Inspect)
	{
		return Submit(Batch,Sources,Mode) && Finish(Pending);
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Grid->Close() && Raster->Close() && Lights->Close());
		Lights.reset();
		Grid.reset();
		Raster.reset();
		FVertexDevice::Stop(Context);
	}
};

FLight Light(U32 Type,U64 Id,FVec3 Position={},float Radius=1)
{
	FLight L;
	L.LightType = Type;
	L.Id = Id;
	L.Direction = {0,0,-3};
	L.Position = Position;
	L.Radius = Radius;
	L.InnerConeDegrees = L.OuterConeDegrees = 45;
	return L;
}

void Candidates(Test::FCaseContext& Context)
{
	FGridDevice F;
	const FBatch First{Session,true,{Plane(0,Opaque,2)}}, Still{Session,false,{}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,8),F.Error);
	const auto& G = F.Pixels;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(First,{}),F.Error);
	MAHO_TEST_REQUIRE(Context,!G.Live && !G.HighWater && !G.Hits && G.Covered==MaxPixels &&
		G.Pixels.size()==MaxPixels*KLightPixelWords);
	for (U32 I=0; I<MaxPixels; ++I)
		MAHO_TEST_CHECK(Context,G.Pixels[3*I]==1 && !G.Pixels[3*I+1] && !G.Pixels[3*I+2]);

	// Two directional lights, one sky, a tangent sphere, equal inner
	// and outer cones, an inverted cone, an off-frustum sphere, a local
	// whose center lies behind the eye and a rectangular point proxy.
	std::array Sources{Light(0,11),Light(0,12),Light(4,13),Light(1,14,{0,0,1}),
		Light(2,15,{0,0,1},4),Light(2,16,{0,0,-1},4),Light(1,17,{41,0,0}),
		Light(1,18,{0,0,3},5),Light(3,19,{},0.1f)};
	Sources[0].CastShadow = true;
	Sources[3].SourceRadiusMeters = 4;
	Sources[4].CastShadow = true;
	Sources[7].IntensityUnitAuthored = true;
	Sources[7].IntensityUnit = 3;
	Sources[7].Intensity = -2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Sources),F.Error);
	MAHO_TEST_REQUIRE(Context,G.HighWater==Sources.size() && G.Live==Sources.size() &&
		G.Table.size()==G.HighWater*KLightWords && G.Pixels.size()==MaxPixels*4 &&
		G.Directional==2 && G.Sky==1 && G.Local>=4 && G.Rejected>=1 &&
		G.ActiveTiles==4 && !G.OverflowTiles && G.Covered==MaxPixels);
	std::array<U32,9> Bits{};
	for (U32 I=0; I<G.HighWater; ++I)
	{
		const U32 Base = I*KLightWords;
		const U32 Id = G.Table[Base+4];
		MAHO_TEST_REQUIRE(Context,Id>=11 && Id<=19 && !Bits[Id-11] && G.Table[Base+1]==Sources[Id-11].LightType);
		Bits[Id-11] = 1u<<I;
		if (Id==18)
			MAHO_TEST_CHECK(Context,G.Table[Base+2]==3 && G.Table[Base+32]==std::bit_cast<U32>(0.25f));
	}
	U64 Total{}, Casters{};
	for (U32 I=0; I<MaxPixels; ++I)
	{
		const int X = static_cast<int>(I%17)-8, Y = static_cast<int>(I/17)-8;
		const bool InCone = 16*(X*X+Y*Y)<=17*17;
		const U32 Mask = Bits[0]|Bits[1]|Bits[7]|(X || Y?0:Bits[3]|Bits[8])|(InCone?Bits[4]:0);
		const auto Hits = static_cast<U32>(std::popcount(Mask));
		MAHO_TEST_CHECK(Context,G.Pixels[4*I]==1+Hits && G.Pixels[4*I+1]==1u+InCone && G.Pixels[4*I+3]==Mask);
		Total += Hits;
		Casters += 1u+InCone;
	}
	MAHO_TEST_CHECK(Context,G.Hits==Total && G.ShadowHits==Casters);
	// The far plane (device depth zero) must still have light candidates.
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{Plane(0,Opaque,5)}},Sources),F.Error);
	MAHO_TEST_CHECK(Context,G.Covered==MaxPixels && G.Hits>=2*MaxPixels &&
		std::ranges::all_of(F.Covered.Depth,[](U32 Z){return Z==1;}));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}},Sources),F.Error);
	MAHO_TEST_CHECK(Context,!G.Covered && !G.Hits && !G.ActiveTiles &&
		std::ranges::all_of(G.Pixels,[](U32 W){return !W;}));
	F.Stop(Context);
}

void Overflow(Test::FCaseContext& Context)
{
	FGridDevice F;
	const FBatch First{Session,true,{Plane(0,Opaque,2)}}, Still{Session,false,{}};
	constexpr U32 CountLocal = 65;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,CountLocal),F.Error);
	std::vector<FLight> Sources;
	for (U32 I=0; I<CountLocal; ++I)
	{
		auto& L = Sources.emplace_back(Light(1,Session+I,{},4));
		L.CastShadow = I%2==0;
	}
	const auto& G = F.Pixels;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(First,Sources),F.Error);
	const auto Control = G.Pixels;
	MAHO_TEST_REQUIRE(Context,Control.size()==6*MaxPixels && G.ActiveTiles==4 && !G.OverflowTiles &&
		G.Hits==MaxPixels*CountLocal && G.LocalTests==G.Hits && G.ShadowHits==MaxPixels*33);
	for (U32 I=0; I<MaxPixels; ++I)
		MAHO_TEST_CHECK(Context,Control[6*I]==66 && Control[6*I+1]==33 &&
			Control[6*I+3]==UINT32_MAX && Control[6*I+4]==UINT32_MAX && Control[6*I+5]==1);
	for (const U32 Limit : {CountLocal-1,0u})
	{
		MAHO_TEST_REQUIRE(Context,F.Grid->Close());
		MAHO_TEST_REQUIRE_MSG(Context,F.Grid->Initialize(MaxPixels,MaxLights,Limit,true,F.Error),F.Error);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Sources),F.Error);
		MAHO_TEST_CHECK(Context,G.ActiveTiles==4 && G.OverflowTiles==4 && G.OverflowPixels==MaxPixels &&
			G.TileCandidates==4*CountLocal && G.Pixels==Control && G.Hits==MaxPixels*CountLocal &&
			G.LocalTests==G.Hits && G.ShadowHits==MaxPixels*33 && !F.Pending.Lights.UploadedBytes);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,{}),F.Error);
	MAHO_TEST_CHECK(Context,G.Covered==MaxPixels && !G.Live && !G.Hits && !G.LocalTests &&
		!G.TileCandidates && !G.OverflowTiles && !G.OverflowPixels && !G.ShadowHits &&
		std::ranges::all_of(G.Table,[](U32 W){return !W;}));
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FGridDevice F;
	const FBatch First{Session,true,{Plane(0,Opaque,2)}}, Still{Session,false,{}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,1),F.Error);
	std::array Sources{Light(1,Session,{},5)};
	for (auto Mode : {EMode::WrongDepth,EMode::WrongTable,EMode::WrongCamera})
		MAHO_TEST_CHECK(Context,!F.Submit(First,Sources,Mode) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(First,Sources,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Pending;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(First,Sources),F.Error);
	const auto Old = F.Pending;
	Sources[0].Position.X = 64;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Still,Sources) && F.Drain(),F.Error);
	const auto& G = F.Pixels;
	auto Stale = Old.Grid;
	++Stale.Revision;
	MAHO_TEST_CHECK(Context,!F.Grid->Ready(Rejected.Grid) && !F.Grid->Ready(Stale) &&
		!F.Grid->Matches(Old.Grid,F.Pending.Receipt) && !F.Grid->Consume(Stale,F.Pixels,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(F.Pending),F.Error);
	MAHO_TEST_CHECK(Context,!G.Hits && G.Rejected==1 && G.Revision==Old.Grid.Revision+1);
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(Old),F.Error);
	MAHO_TEST_CHECK(Context,G.Hits==MaxPixels && G.Local==1 && G.Revision==Rejected.Grid.Revision &&
		!F.Grid->Ready(Old.Grid) && !F.Grid->Consume(Old.Grid,F.Pixels,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Sources,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,!G.Hits && G.Rejected==1 && G.Covered==MaxPixels && G.Table.empty() &&
		G.Grid.empty() && G.Pixels.empty() && F.Pending.Grid.ReadbackBytes==4*KLightGridHeaderWords);
	// Force upstream overflow with a second sheet. Grid capture must
	// report the bad producer and retire instead of publishing empty work.
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Plane(1,Opaque,4)}},Sources),F.Error);
	MAHO_TEST_CHECK(Context,!F.Finish(F.Pending) && F.Result.Overflow && F.Covered.Fault &&
		G.Fault && !F.Grid->Ready(F.Pending.Grid));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}},Sources),F.Error);
	MAHO_TEST_CHECK(Context,!G.Fault && !G.Covered);
	MAHO_TEST_REQUIRE(Context,F.Grid->Close());
	MAHO_TEST_CHECK(Context,!F.Grid->Initialize(UINT32_MAX,MaxLights,0,true,F.Error) &&
		!F.Grid->Initialize(MaxPixels,0,0,true,F.Error) && !F.Grid->Initialize(MaxPixels,MaxLights,UINT32_MAX,true,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Grid->Initialize(MaxPixels,MaxLights,0,false,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit(Still,Sources) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Sources,EMode::Production),F.Error);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("LightGrid.Candidates",Candidates)
MAHO_TEST_CASE("LightGrid.Overflow",Overflow)
MAHO_TEST_CASE("LightGrid.Submission",Submission)
