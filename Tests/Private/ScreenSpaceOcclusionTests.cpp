/// GTAO with a bent normal and screen-space contact shadows on the real
/// Vulkan device: depth -> surface -> light grid -> direct -> occlusion ->
/// indirect composition. Every case consumes the actual readbacks and the
/// fixture checks zero validation errors, zero leaks and exact GPU waits.
#include "DirectLightingDevice.h"

#include <GpuScene/IScreenSpaceOcclusion.h>
#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <optional>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test;
using namespace Maho::Test::DepthDevice;
using namespace Maho::Test::RasterSheet;

constexpr U32 MaxLights = 72;

FView MakeView(U32 Side)
{
	return FView{91,0,{0,0,2},{0,0,0},KPi*0.5f,1,5,Side,Side,0};
}

float At(const std::vector<U32>& Words,std::size_t Index)
{
	return std::bit_cast<float>(Words[Index]);
}

bool Close(float A,double B,double Relative=2.e-4)
{
	return std::isfinite(A) && std::abs(double(A)-B)<=(Relative*std::abs(B)+1.e-6);
}

FVec3 Unit(FVec3 V)
{
	const float Len = std::sqrt(V.X*V.X+V.Y*V.Y+V.Z*V.Z);
	return Len>0.0f ? FVec3{V.X/Len,V.Y/Len,V.Z/Len} : FVec3{};
}

// Apply the surface publication's facing rule exactly as the consumer does.
FVec3 SurfaceNormal(const FSurfaceResult& S,U32 Index)
{
	const U32* P = S.Pixels.data()+8ull*Index;
	FVec3 N{std::bit_cast<float>(P[3]),std::bit_cast<float>(P[4]),std::bit_cast<float>(P[5])};
	if ((P[6]&2u)==0u) N = {-N.X,-N.Y,-N.Z};
	return Unit(N);
}

FVec3 SurfacePosition(const FSurfaceResult& S,U32 Index)
{
	const U32* P = S.Pixels.data()+8ull*Index;
	return {std::bit_cast<float>(P[0]),std::bit_cast<float>(P[1]),std::bit_cast<float>(P[2])};
}

FVec3 BentNormal(const FScreenSpaceOcclusionResult& R,U32 Index)
{
	return {At(R.AoPixels,4ull*Index),At(R.AoPixels,4ull*Index+1),At(R.AoPixels,4ull*Index+2)};
}

// The exact double-precision oracle of KIndirectEvaluateGlsl with GTAO. The
// shader evaluates the two uniform hemispheres around the bent normal.
FVec3 SkyIrradiance(FVec3 N,float NormalLength,FVec3 Bent,float Weight,float AO,
	FVec3 Upper,FVec3 Lower)
{
	const double Len = NormalLength;
	const FVec3 Normal = Unit(N);
	const double BentLength = std::sqrt(Bent.X*Bent.X+Bent.Y*Bent.Y+Bent.Z*Bent.Z);
	FVec3 Mixed = Normal;
	if (Weight>0.0f && BentLength>1.e-6 && std::isfinite(BentLength))
	{
		const FVec3 Dir = Unit(Bent);
		Mixed = Unit({Normal.X+(Dir.X-Normal.X)*Weight,Normal.Y+(Dir.Y-Normal.Y)*Weight,
			Normal.Z+(Dir.Z-Normal.Z)*Weight});
	}
	const double X = double(Mixed.X)*Len, Y = double(Mixed.Y)*Len, Z = double(Mixed.Z)*Len;
	const double TX = std::abs(X)/Len, TY = std::abs(Z)/Len;
	const double Divisor = 2.0*(1.0+std::abs(Y)/Len);
	// The shader lerps the two uniform hemispheres by (tx^2+tz^2)/divisor; the
	// same scalar scales every channel.
	const double MixWeight = (TX*TX+TY*TY)/Divisor;
	const FVec3 NearSide = Y>=0.0 ? Upper : Lower;
	const FVec3 FarSide = Y>=0.0 ? Lower : Upper;
	constexpr double Pi = 3.141592653589793;
	const double R = Pi*(double(NearSide.X)*(1.0-MixWeight)+double(FarSide.X)*MixWeight)*AO;
	const double G = Pi*(double(NearSide.Y)*(1.0-MixWeight)+double(FarSide.Y)*MixWeight)*AO;
	const double B = Pi*(double(NearSide.Z)*(1.0-MixWeight)+double(FarSide.Z)*MixWeight)*AO;
	return {static_cast<float>(R),static_cast<float>(G),static_cast<float>(B)};
}

FScreenSpaceOcclusionDesc GtaoDesc(bool Denoise)
{
	FScreenSpaceOcclusionDesc D;
	D.Gtao.Enabled = true;
	D.Gtao.SpatialDenoise = Denoise;
	// The test resolves the true angular scan instead of grading noise, and
	// sets a radius large enough that the near wall is not dropped by the
	// distance falloff (the same falloff UE applies to its near samples).
	D.Gtao.NumDirections = 16;
	D.Gtao.FilterRadius = 1;
	D.Gtao.WorldRadius = 1.0f;
	return D;
}

FScreenSpaceOcclusionDesc ContactDesc()
{
	FScreenSpaceOcclusionDesc D;
	D.ContactShadows.Enabled = true;
	D.ContactShadows.NumSteps = 32;
	D.ContactShadows.RayLength = 0.5f;
	return D;
}

FLight Sun(FVec3 L,bool Shadow=true)
{
	auto Light = DirectDevice::Lamp(0);
	// The table stores the emission axis; the shader marches toward -axis.
	Light.Direction = {-L.X,-L.Y,-L.Z};
	Light.CastShadow = Shadow;
	Light.Intensity = 1.0f;
	return Light;
}

FLight Bulb(U64 Id,FVec3 Position,FVec3 Color)
{
	auto Light = DirectDevice::Lamp(1,Id);
	Light.Position = Position;
	Light.Radius = 2.0f;
	Light.Intensity = 1.0f;
	Light.Color = Color;
	Light.CastShadow = false;
	return Light;
}

struct FOcclusionDevice final : FFixture
{
	FView Eye{};
	U32 Area{}, Center{};
	FScreenSpaceOcclusionDesc Desc;
	std::optional<FSkySource> Sky;
	bool NeedLights{}, NeedDirect{}, NeedIndirect{}, NeedOcclusion{};
	// 0 Record, 1 null occlusion, 2 disabled occlusion frame, 3 real occlusion frame.
	U32 IndirectMode{};
	std::unique_ptr<ILightScene> Table;
	std::unique_ptr<ILightGrid> Grid;
	std::unique_ptr<ISurfaceResolve> Resolver;
	std::unique_ptr<IDirectLighting> Direct;
	std::unique_ptr<IIndirectLighting> Indirect;
	std::unique_ptr<IScreenSpaceOcclusion> Occlusion;
	std::vector<FLight> Sources;
	struct FWork
	{
		FLightFrame Lights;
		FLightGridFrame Grid;
		FSurfaceFrame Surface;
		FDirectFrame Direct;
		FIndirectFrame Indirect;
		FScreenSpaceOcclusionFrame Occlusion;
	};
	FWork Work;
	FLightGridResult GridValue;
	FSurfaceResult SurfaceValue;
	FDirectResult DirectValue;
	FIndirectResult IndirectValue;
	FScreenSpaceOcclusionResult OcclusionValue;
	// 1 depth snapshot, 2 surface pixels, 4 light revision, 8 grid revision,
	// 16 grid buffer. A tampered publication must be rejected.
	U32 Tamper{};
	bool BadDesc{};
	FScreenSpaceOcclusionDesc OverrideDesc;

	bool Enable(Test::FCaseContext& Context,FView InEye,FScreenSpaceOcclusionDesc InDesc,
		const GH::FHierarchy& Mesh,bool InLights,bool InDirect,bool InIndirect,bool InOcclusion,
		bool Shadows,std::optional<FSkySource> InSky,U32 Capacity=2,U32 PerTile=8)
	{
		Eye = InEye;
		Desc = InDesc;
		Sky = InSky;
		Area = Eye.Width*Eye.Height;
		Center = Area/2;
		NeedLights = InLights;
		NeedDirect = InDirect;
		NeedIndirect = InIndirect && Sky.has_value();
		NeedOcclusion = InOcclusion;
		MaxPixels = Area;
		ShadowCasters = Shadows;
		RasterType = ERasterType::Hybrid;
		if (!Start(Context,false,Capacity,0,Mesh)) return false;
		auto* Gpu = GetService<IGpuScene>();
		if (NeedLights)
		{
			Table = Gpu->CreateLightScene();
			Grid = Gpu->CreateLightGrid();
			if (!Table || !Grid || !Table->Initialize(MaxLights,Error) ||
				!Grid->Initialize(MaxPixels,MaxLights,PerTile,true,Error)) return false;
		}
		Resolver = Gpu->CreateSurfaceResolve();
		if (!Resolver || !Resolver->Initialize(MaxPixels,true,0,Error)) return false;
		if (NeedDirect)
		{
			Direct = Gpu->CreateDirectLighting();
			if (!Direct || !Direct->Initialize(MaxPixels,true,Error,ShadowCasters?MaxLights:0,FVsmBudget{}))
				return false;
		}
		if (NeedIndirect)
		{
			Indirect = Gpu->CreateIndirectLighting();
			if (!Indirect || !Indirect->Initialize(MaxPixels,true,Error)) return false;
		}
		if (NeedOcclusion)
		{
			Occlusion = Gpu->CreateScreenSpaceOcclusion();
			if (!Occlusion || !Occlusion->Initialize(MaxPixels,true,Error)) return false;
		}
		ConsumerPlan = SurfacePlan(Eye.Width,Eye.Height,ShadowCasters);
		const auto AddPlan = [this](FRDGPlan P)
		{
			ConsumerPlan.Buffers += P.Buffers;
			ConsumerPlan.Textures += P.Textures;
			ConsumerPlan.Passes += P.Passes;
		};
		if (NeedLights)
		{
			AddPlan(LightScenePlan(MaxLights));
			AddPlan(LightGridPlan());
		}
		if (NeedDirect) AddPlan(DirectPlan(ShadowCasters,FVsmBudget{}));
		if (NeedIndirect) AddPlan(IndirectPlan());
		if (NeedOcclusion) AddPlan(ScreenSpaceOcclusionPlan(Desc));
		AfterDepth = [this](IRDGBuilder& G,std::size_t Slot,FView View,FDepthFrame Source,bool Inspect)
		{
			Work = {};
			if (NeedLights &&
				(!Table->Record(G,Slot,Frame.Scene,Sources,Work.Lights,Error) ||
				 !Grid->Record(G,Slot,Work.Lights,View,Source,Inspect,Work.Grid,Error))) return false;
			if (!Resolver->Record(G,Slot,View,Source,Inspect,Work.Surface,Error)) return false;
			if (NeedDirect && !Direct->Record(G,Slot,View,Source,Work.Lights,Work.Grid,Work.Surface,
				Inspect,Work.Direct,Error)) return false;
			if (NeedOcclusion)
			{
				auto D = Source;
				auto S = Work.Surface;
				auto L = Work.Lights;
				auto Gr = Work.Grid;
				if (Tamper&1u) ++D.SceneSnapshot;
				if (Tamper&2u) S.Pixels = S.Report;
				if (Tamper&4u) ++L.Revision;
				if (Tamper&8u) ++Gr.Revision;
				if (Tamper&16u) Gr.Grid = Gr.Pixels;
				const auto& Chosen = BadDesc ? OverrideDesc : Desc;
				if (!Occlusion->Record(G,Slot,View,D,NeedLights?&L:nullptr,NeedLights?&Gr:nullptr,S,
					Chosen,Inspect,Work.Occlusion,Error)) return false;
			}
			if (NeedIndirect)
			{
				bool Done;
				if (IndirectMode==3)
					Done = Indirect->RecordWithOcclusion(G,Slot,View,Source,Work.Lights,Work.Grid,
						Work.Surface,Work.Direct,*Sky,&Work.Occlusion,Inspect,Work.Indirect,Error);
				else if (IndirectMode==2)
				{
					const FScreenSpaceOcclusionFrame None;
					Done = Indirect->RecordWithOcclusion(G,Slot,View,Source,Work.Lights,Work.Grid,
						Work.Surface,Work.Direct,*Sky,&None,Inspect,Work.Indirect,Error);
				}
				else if (IndirectMode==1)
					Done = Indirect->RecordWithOcclusion(G,Slot,View,Source,Work.Lights,Work.Grid,
						Work.Surface,Work.Direct,*Sky,nullptr,Inspect,Work.Indirect,Error);
				else
					Done = Indirect->Record(G,Slot,View,Source,Work.Lights,Work.Grid,Work.Surface,
						Work.Direct,*Sky,Inspect,Work.Indirect,Error);
				if (!Done) return false;
			}
			return true;
		};
		return true;
	}

	bool ReadAll()
	{
		bool Ok = Finish(Frame,Depth) && Resolver->Ready(Work.Surface) &&
			Resolver->Matches(Work.Surface,Receipt) &&
			Resolver->Consume(Work.Surface,SurfaceValue,Error);
		if (NeedLights)
			Ok = Ok && Grid->Ready(Work.Grid) && Grid->Matches(Work.Grid,Receipt) &&
				Grid->Consume(Work.Grid,GridValue,Error);
		if (NeedDirect)
			Ok = Ok && Direct->Ready(Work.Direct) && Direct->Matches(Work.Direct,Receipt) &&
				Direct->Consume(Work.Direct,DirectValue,Error);
		if (NeedOcclusion)
			Ok = Ok && Occlusion->Ready(Work.Occlusion) && Occlusion->Matches(Work.Occlusion,Receipt) &&
				Occlusion->Consume(Work.Occlusion,OcclusionValue,Error);
		if (NeedIndirect)
			Ok = Ok && Indirect->Ready(Work.Indirect) && Indirect->Matches(Work.Indirect,Receipt) &&
				Indirect->Consume(Work.Indirect,IndirectValue,Error);
		return Ok;
	}

	bool Run(const FBatch& Batch,FView V)
	{
		return Submit(Batch,V)!=0 && ReadAll();
	}

	bool Run(const FBatch& Batch)
	{
		return Run(Batch,Eye);
	}

	void Close(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && (!Occlusion || Occlusion->Close()) &&
			(!Indirect || Indirect->Close()) && (!Direct || Direct->Close()) &&
			Resolver->Close() && (!Grid || Grid->Close()) && (!Table || Table->Close()));
		Occlusion.reset();
		Indirect.reset();
		Direct.reset();
		Resolver.reset();
		Grid.reset();
		Table.reset();
		Stop(Context);
	}
};

// A wall perpendicular to the floor at y = -1, extending toward the camera,
// with its front normal +Y. The floor is the camera-facing +Z plane.
FChange WallInstance()
{
	auto Wall = Plane(1,Opaque,2);
	Wall.RotationEuler = {-KPi*0.5f,0,0};
	Wall.Position = {0,-1,0};
	Wall.Scale = {2,1,1};
	return Wall;
}

void GtaoOpenPlaneAndCorner(Test::FCaseContext& Context)
{
	auto Mesh = DirectDevice::Sheet();
	const FView V = MakeView(64);
	const U32 Mid = (V.Height/2)*V.Width + V.Width/2;
	for (const bool Denoise : {true,false})
	{
		FScreenSpaceOcclusionDesc D = GtaoDesc(Denoise);
		FOcclusionDevice F;
		MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,V,D,Mesh,false,false,false,true,false,{},2),F.Error);
		const U32 N = F.Area;
		// A plane exactly covering the view. Screen-space occlusion has no data
		// outside the view, so the boundary band is not graded; the interior is.
		auto Full = Plane(0,Opaque,2);
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Full}}),F.Error);
		MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.Version==1 &&
			F.OcclusionValue.View==V.View && F.OcclusionValue.Width==V.Width &&
			F.OcclusionValue.Height==V.Height && F.OcclusionValue.AoPixels.size()==4ull*N &&
			F.OcclusionValue.ContactPixels.empty());
		U32 Covered{}, Interior{};
		for (U32 I=0; I<N; ++I)
		{
			const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
			if ((P[6]&1u)==0u) continue;
			++Covered;
			const FVec3 Position = SurfacePosition(F.SurfaceValue,I);
			if (std::abs(Position.X)>1.0f || std::abs(Position.Y)>1.0f) continue;
			++Interior;
			const float A = At(F.OcclusionValue.AoPixels,4ull*I+3);
			MAHO_TEST_CHECK(Context,std::isfinite(A) && A>=0.95f);
			const FVec3 Normal = SurfaceNormal(F.SurfaceValue,I);
			const FVec3 Bent = BentNormal(F.OcclusionValue,I);
			const float Length = std::sqrt(Bent.X*Bent.X+Bent.Y*Bent.Y+Bent.Z*Bent.Z);
			MAHO_TEST_CHECK(Context,std::abs(Length-1.0f)<=1.e-3f);
			MAHO_TEST_CHECK(Context,Bent.X*Normal.X+Bent.Y*Normal.Y+Bent.Z*Normal.Z>=0.98f);
		}
		MAHO_TEST_CHECK(Context,Covered==N && Interior>0);

		// A smaller plane leaves real background pixels. Sky pixels are not
		// evaluated and the open interior still agrees with the surface normal.
		auto Small = Plane(0,Opaque,2);
		Small.Scale = {1.5f,1.5f,1};
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Small}}),F.Error);
		MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.AoPixels.size()==4ull*N);
		U32 Background{};
		for (U32 I=0; I<N; ++I)
		{
			const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
			const float A = At(F.OcclusionValue.AoPixels,4ull*I+3);
			if ((P[6]&1u)==0u)
			{
				++Background;
				MAHO_TEST_CHECK(Context,std::bit_cast<U32>(A)==std::bit_cast<U32>(1.0f) &&
					F.OcclusionValue.AoPixels[4ull*I]==0u && F.OcclusionValue.AoPixels[4ull*I+1]==0u &&
					F.OcclusionValue.AoPixels[4ull*I+2]==0u);
				continue;
			}
			const FVec3 Position = SurfacePosition(F.SurfaceValue,I);
			if (std::abs(Position.X)>1.1f || std::abs(Position.Y)>1.1f) continue;
			MAHO_TEST_CHECK(Context,std::isfinite(A) && A>=0.95f);
			const FVec3 Normal = SurfaceNormal(F.SurfaceValue,I);
			const FVec3 Bent = BentNormal(F.OcclusionValue,I);
			const float Length = std::sqrt(Bent.X*Bent.X+Bent.Y*Bent.Y+Bent.Z*Bent.Z);
			MAHO_TEST_CHECK(Context,std::abs(Length-1.0f)<=1.e-3f);
			MAHO_TEST_CHECK(Context,Bent.X*Normal.X+Bent.Y*Normal.Y+Bent.Z*Normal.Z>=0.98f);
		}
		MAHO_TEST_CHECK(Context,Background>0);
		const float OpenAO = At(F.OcclusionValue.AoPixels,4ull*Mid+3);
		MAHO_TEST_CHECK(Context,OpenAO>=0.95f);

		// Floor + perpendicular wall. The floor interior far from the wall must
		// keep its open value; the pixel next to the wall is occluded and its
		// bent normal turns toward the open +Y half-space.
		auto Floor = Plane(0,Opaque,2);
		auto Wall = WallInstance();
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor,Wall}}),F.Error);
		MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.AoPixels.size()==4ull*N);
		U32 Corner{};
		U32 Far{};
		float BestY = 0.0f;
		bool Found = false;
		for (U32 I=0; I<N; ++I)
		{
			const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
			if ((P[6]&1u)==0u) continue;
			const FVec3 Normal = SurfaceNormal(F.SurfaceValue,I);
			const FVec3 Position = SurfacePosition(F.SurfaceValue,I);
			if (Normal.Z<0.9f) continue; // the +Z floor, not the +Y wall
			if (std::abs(Position.X)<=0.2f && (!Found || Position.Y<BestY))
			{
				BestY = Position.Y;
				Corner = I;
				Found = true;
			}
			if (Position.Y>0.5f && Position.Y<0.9f && std::abs(Position.X)<0.9f)
			{
				++Far;
				MAHO_TEST_CHECK(Context,At(F.OcclusionValue.AoPixels,4ull*I+3)>=0.95f);
			}
		}
		MAHO_TEST_REQUIRE(Context,Found && Far>0);
		const float CornerAO = At(F.OcclusionValue.AoPixels,4ull*Corner+3);
		const FVec3 CornerNormal = SurfaceNormal(F.SurfaceValue,Corner);
		const FVec3 CornerBent = BentNormal(F.OcclusionValue,Corner);
		const float CornerLength = std::sqrt(CornerBent.X*CornerBent.X+CornerBent.Y*CornerBent.Y+
			CornerBent.Z*CornerBent.Z);
		MAHO_TEST_CHECK_MSG(Context,CornerAO<OpenAO-0.15f && CornerAO<0.85f,
			std::format("corner={} open={}",CornerAO,OpenAO));
		MAHO_TEST_CHECK(Context,std::abs(CornerLength-1.0f)<=1.e-3f && CornerBent.Y>CornerNormal.Y+0.05f);
		F.Close(Context);
	}
}

void ContactShadowOccluderAndOpen(Test::FCaseContext& Context)
{
	auto Mesh = DirectDevice::Sheet();
	const FView V = MakeView(64);
	const FVec3 LightDirection = Unit({0.9f,0.0f,0.436f});
	FScreenSpaceOcclusionDesc D = ContactDesc();
	FOcclusionDevice F;
	F.Sources = {Sun(LightDirection)};
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,V,D,Mesh,true,false,false,true,false,{},2),F.Error);
	const U32 N = F.Area;
	auto Floor = Plane(0,Opaque,2);
	Floor.Scale = {1.8f,1.8f,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor}}),F.Error);
	MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.ContactPixels.size()==N &&
		F.OcclusionValue.AoPixels.empty());
	for (U32 I=0; I<N; ++I)
		MAHO_TEST_CHECK(Context,std::bit_cast<U32>(At(F.OcclusionValue.ContactPixels,I))==
			std::bit_cast<U32>(1.0f));

	auto Plate = Plane(1,Opaque,2);
	Plate.Position = {0.4f,0,0.15f};
	Plate.Scale = {0.25f,0.25f,1};
	Plate.CastShadow = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor,Plate}}),F.Error);
	MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.ContactPixels.size()==N);
	U32 Shadowed{}, Unoccluded{}, Background{};
	for (U32 I=0; I<N; ++I)
	{
		const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
		const float Visibility = At(F.OcclusionValue.ContactPixels,I);
		MAHO_TEST_CHECK(Context,std::isfinite(Visibility) && Visibility>=0.0f && Visibility<=1.0f);
		if ((P[6]&1u)==0u)
		{
			++Background;
			MAHO_TEST_CHECK(Context,std::bit_cast<U32>(Visibility)==std::bit_cast<U32>(1.0f));
			continue;
		}
		const FVec3 Position = SurfacePosition(F.SurfaceValue,I);
		const bool FloorPixel = Position.Z<-1.95f;
		if (!FloorPixel) continue; // the occluder itself keeps its own depth
		if (Visibility<0.25f)
		{
			++Shadowed;
			MAHO_TEST_CHECK(Context,Position.X<0.45f && Position.X>-0.5f &&
				std::abs(Position.Y)<0.4f);
		}
		if (Visibility==1.0f) ++Unoccluded;
		if (Position.Y>0.6f || Position.X<-0.5f)
			MAHO_TEST_CHECK(Context,std::bit_cast<U32>(Visibility)==std::bit_cast<U32>(1.0f));
	}
	MAHO_TEST_CHECK(Context,Shadowed>=8 && Unoccluded>0 && Background>0);

	// Ray toward the camera: the Reverse-Z march reaches the near plane and the
	// end point must be truncated, never producing a NaN or a fault.
	FScreenSpaceOcclusionDesc Long = D;
	Long.ContactShadows.RayLength = 5.0f;
	F.Desc = Long;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor,Plate}}),F.Error);
	MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.ContactPixels.size()==N);
	for (U32 I=0; I<N; ++I)
	{
		const float Visibility = At(F.OcclusionValue.ContactPixels,I);
		MAHO_TEST_CHECK(Context,std::isfinite(Visibility) && Visibility>=0.0f && Visibility<=1.0f);
		if ((F.SurfaceValue.Pixels[8ull*I+6]&1u)==0u)
			MAHO_TEST_CHECK(Context,std::bit_cast<U32>(Visibility)==std::bit_cast<U32>(1.0f));
	}

	// Grazing light: the smooth grazing fade keeps every value in range.
	F.Desc = D;
	F.Sources[0] = Sun(Unit({1.0f,0.0f,0.02f}));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor,Plate}}),F.Error);
	MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault);
	for (U32 I=0; I<N; ++I)
	{
		const float Visibility = At(F.OcclusionValue.ContactPixels,I);
		MAHO_TEST_CHECK(Context,std::isfinite(Visibility) && Visibility>=0.0f && Visibility<=1.0f);
	}
	F.Close(Context);
}

void DisabledEquivalence(Test::FCaseContext& Context)
{
	auto Mesh = DirectDevice::Sheet();
	const FView V = MakeView(48);
	FScreenSpaceOcclusionDesc Off;
	FOcclusionDevice F;
	F.Sources = {Sun(Unit({0.9f,0.0f,0.436f}),false),Bulb(2,{0,0,1},{0,1,0})};
	const FSkySource Sky{(13ull<<32)+7,true,{.75f,0,.5f},{0,.25f,1},2};
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,V,Off,Mesh,true,true,true,false,true,Sky,2),F.Error);
	auto Floor = Plane(0,Opaque,2);
	std::vector<U32> Irradiance[3];
	std::vector<U32> Pixels[3];
	for (U32 Mode=0; Mode<3; ++Mode)
	{
		F.IndirectMode = Mode;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor}}),F.Error);
		MAHO_TEST_REQUIRE(Context,!F.IndirectValue.Fault && F.IndirectValue.Irradiance.size()==
			4ull*F.Area && F.IndirectValue.Pixels.size()==4ull*F.Area);
		Irradiance[Mode] = F.IndirectValue.Irradiance;
		Pixels[Mode] = F.IndirectValue.Pixels;
	}
	MAHO_TEST_CHECK(Context,Irradiance[0]==Irradiance[1] && Irradiance[0]==Irradiance[2] &&
		Pixels[0]==Pixels[1] && Pixels[0]==Pixels[2]);
	F.Close(Context);
}

void IndirectAndContactCompose(Test::FCaseContext& Context)
{
	auto Mesh = DirectDevice::Sheet();
	const FView V = MakeView(64);
	const FVec3 SunDirection = Unit({0.0f,-0.70710678f,0.70710678f});
	const FSkySource Sky{(29ull<<32)+5,true,{1,0,0},{0,0,1},1};
	FScreenSpaceOcclusionDesc D = GtaoDesc(true);
	D.ContactShadows.Enabled = true;
	D.ContactShadows.NumSteps = 32;
	D.ContactShadows.RayLength = 0.5f;
	FOcclusionDevice F;
	F.Sources = {Sun(SunDirection),Bulb(2,{0,0,1},{0,1,0})};
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,V,D,Mesh,true,true,true,true,true,Sky,2),F.Error);
	auto Floor = Plane(0,Opaque,2);
	Floor.CastShadow = false;
	auto Wall = WallInstance();
	Wall.CastShadow = false;
	F.IndirectMode = 3;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Floor,Wall}}),F.Error);
	const U32 N = F.Area;
	MAHO_TEST_REQUIRE(Context,!F.OcclusionValue.Fault && F.OcclusionValue.AoPixels.size()==4ull*N &&
		F.OcclusionValue.ContactPixels.size()==N && !F.DirectValue.Fault && !F.IndirectValue.Fault &&
		F.DirectValue.ShadowTerms.size()==8ull*N && F.IndirectValue.Pixels.size()==4ull*N);
	const FVec3 Upper = Sky.Color*Sky.Intensity;
	const FVec3 Lower = Sky.Lower;
	U32 Contacted{};
	U32 LocalKept{};
	for (U32 I=0; I<N; ++I)
	{
		const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
		if ((P[6]&1u)==0u) continue;
		const float Visibility = At(F.OcclusionValue.ContactPixels,I);
		const float SunR = At(F.DirectValue.ShadowTerms,8ull*I), SunG = At(F.DirectValue.ShadowTerms,8ull*I+1),
			SunB = At(F.DirectValue.ShadowTerms,8ull*I+2);
		const float LocalR = At(F.DirectValue.ShadowTerms,8ull*I+4),
			LocalG = At(F.DirectValue.ShadowTerms,8ull*I+5),
			LocalB = At(F.DirectValue.ShadowTerms,8ull*I+6);
		const float IrrR = At(F.IndirectValue.Irradiance,4ull*I),
			IrrG = At(F.IndirectValue.Irradiance,4ull*I+1),
			IrrB = At(F.IndirectValue.Irradiance,4ull*I+2);
		const float OutR = At(F.IndirectValue.Pixels,4ull*I), OutG = At(F.IndirectValue.Pixels,4ull*I+1),
			OutB = At(F.IndirectValue.Pixels,4ull*I+2);
		MAHO_TEST_CHECK(Context,Close(OutR,double(IrrR)+(double(SunR)*Visibility+LocalR)) &&
			Close(OutG,double(IrrG)+(double(SunG)*Visibility+LocalG)) &&
			Close(OutB,double(IrrB)+(double(SunB)*Visibility+LocalB)));
		if (Visibility<0.25f && SunR>0.05f) ++Contacted;
		if (Visibility<0.25f && SunR>0.05f && LocalG>0.02f)
		{
			++LocalKept;
			MAHO_TEST_CHECK(Context,double(LocalG)*(1.0-double(Visibility))>0.01);
		}
	}
	MAHO_TEST_REQUIRE(Context,Contacted>0 && LocalKept>0);
	// The corner sky is attenuated by AO and turned by the bent normal.
	U32 Tilted{};
	for (U32 I=0; I<N; ++I)
	{
		const U32* P = F.SurfaceValue.Pixels.data()+8ull*I;
		if ((P[6]&1u)==0u) continue;
		const FVec3 Normal = SurfaceNormal(F.SurfaceValue,I);
		const FVec3 Position = SurfacePosition(F.SurfaceValue,I);
		if (Normal.Z<0.9f || Position.Y>-0.5f || std::abs(Position.X)>1.0f) continue;
		const float AO = At(F.OcclusionValue.AoPixels,4ull*I+3);
		if (AO>=0.85f) continue;
		const float Length = std::sqrt(Normal.X*Normal.X+Normal.Y*Normal.Y+Normal.Z*Normal.Z);
		const FVec3 Bent = BentNormal(F.OcclusionValue,I);
		const FVec3 Expected = SkyIrradiance(Normal,Length,Bent,D.Gtao.BentNormalWeight,AO,Upper,Lower);
		const FVec3 Flat = SkyIrradiance(Normal,Length,Normal,D.Gtao.BentNormalWeight,AO,Upper,Lower);

		MAHO_TEST_CHECK(Context,Close(At(F.IndirectValue.Irradiance,4ull*I),Expected.X) &&
			Close(At(F.IndirectValue.Irradiance,4ull*I+1),Expected.Y) &&
			Close(At(F.IndirectValue.Irradiance,4ull*I+2),Expected.Z));
		if (std::abs(double(At(F.IndirectValue.Irradiance,4ull*I))-Flat.X)>0.01)
			++Tilted;
	}
	MAHO_TEST_CHECK(Context,Tilted>0);
	F.Close(Context);
}

void ValidationAndSubmission(Test::FCaseContext& Context)
{
	auto Mesh = DirectDevice::Sheet();
	const FView V = MakeView(32);
	FScreenSpaceOcclusionDesc Good;
	Good.Gtao.Enabled = true;
	Good.ContactShadows.Enabled = true;
	Good.ContactShadows.NumSteps = 16;
	Good.ContactShadows.RayLength = 0.5f;
	FOcclusionDevice F;
	F.Sources = {Sun(Unit({0.9f,0.0f,0.436f}))};
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,V,Good,Mesh,true,false,false,true,false,{},2),F.Error);
	auto Floor = Plane(0,Opaque,2);
	const FBatch Batch{Session,true,{Floor}};
	const auto Valid = [&](Test::FCaseContext& C)
	{
		MAHO_TEST_CHECK(C,F.Run(Batch) && !F.OcclusionValue.Fault && F.OcclusionValue.AoPixels.size()==
			4ull*F.Area && F.OcclusionValue.ContactPixels.size()==F.Area);
	};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Batch),F.Error);
	MAHO_TEST_CHECK(Context,!F.OcclusionValue.Fault);

	std::vector<FScreenSpaceOcclusionDesc> Bad;
	{
		auto D = Good;
		D.Gtao.WorldRadius = 0.0f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.WorldRadius = -0.5f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.WorldRadius = std::numeric_limits<float>::quiet_NaN();
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.NumSteps = 0;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.NumDirections = 0;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.FilterRadius = 3;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.Thickness = 1.0f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.Gtao.Intensity = 3.0f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.ContactShadows.NumSteps = 0;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.ContactShadows.RayLength = 0.0f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.ContactShadows.Intensity = 2.0f;
		Bad.push_back(D);
	}
	{
		auto D = Good;
		D.ContactShadows.SurfaceBias = -1.0f;
		Bad.push_back(D);
	}
	for (const auto& D : Bad)
	{
		F.OverrideDesc = D;
		F.BadDesc = true;
		MAHO_TEST_CHECK(Context,!F.Run(Batch));
		F.BadDesc = false;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(Batch),F.Error);
		Valid(Context);
	}
	F.BadDesc = false;

	for (const U32 T : {1u,2u,4u,8u,16u})
	{
		F.Tamper = T;
		MAHO_TEST_CHECK(Context,!F.Run(Batch));
		F.Tamper = 0;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(Batch),F.Error);
		Valid(Context);
	}
	MAHO_TEST_REQUIRE(Context,F.Occlusion->Close());
	MAHO_TEST_CHECK(Context,!F.Occlusion->Initialize(0,true,F.Error) &&
		!F.Occlusion->Initialize(8388609,true,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Occlusion->Initialize(F.Area,true,F.Error),F.Error);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("ScreenSpaceOcclusion.GtaoOpenPlaneAndCorner",GtaoOpenPlaneAndCorner)
MAHO_TEST_CASE("ScreenSpaceOcclusion.ContactShadowOccluderAndOpen",ContactShadowOccluderAndOpen)
MAHO_TEST_CASE("ScreenSpaceOcclusion.DisabledEquivalence",DisabledEquivalence)
MAHO_TEST_CASE("ScreenSpaceOcclusion.IndirectAndContactCompose",IndirectAndContactCompose)
MAHO_TEST_CASE("ScreenSpaceOcclusion.ValidationAndSubmission",ValidationAndSubmission)
