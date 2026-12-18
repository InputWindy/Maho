/// Shared fixture from the GPAG sheet through per-light evaluation, including optional projection.
#pragma once

#include "DepthRasterDevice.h"
#include <optional>
#include <GpuScene/IDirectLighting.h>
#include <GpuScene/IIndirectLighting.h>

namespace Maho::Test::DirectDevice
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;
using EMode = FFixture::EMode;

constexpr FView Eye{91,0,Camera.Position,Camera.Target,Camera.FovYRadians,1,5,17,17,0};
constexpr U32 Area = Eye.Width*Eye.Height, Center = Area/2, MaxLights = 72;
inline FBatch Initial() { return {Session,true,{Plane(0,Opaque,2)}}; }

inline GH::FHierarchy Sheet()
{
	auto Mesh = Quad();
	auto& S = Mesh.Leaves.Sections.front();
	S.StreamMask = S.SourceFlags = 5;
	for (auto& V : Mesh.Clusters[0].Vertices) V.Normal = {0,0,1};
	return Mesh;
}

enum class EAlter { None, Depth, Light, Grid, Surface, Camera, Differentials, Direct, Receiver, EyePosition,
	SceneContent, GeometryContent, TextureContent };

struct FInputs
{
	FLightFrame Lights;
	FLightGridFrame Grid;
	FSurfaceFrame Surface;
	FDirectFrame Direct;
	FIndirectFrame Indirect;
};

struct FDevice final : FFixture
{
	std::unique_ptr<ILightScene> Table;
	std::unique_ptr<ILightGrid> Grid;
	std::unique_ptr<ISurfaceResolve> Resolver;
	std::unique_ptr<IDirectLighting> Direct;
	std::unique_ptr<IIndirectLighting> Indirect;
	std::optional<FSkySource> Sky;
	TUniqueFunction<bool(IRDGBuilder&,std::size_t,const FIndirectFrame&)> AfterLighting;
	FVsmBudget Vsm{};
	FInputs Work;
	FLightGridResult Candidates;
	FSurfaceResult Surface;
	FDirectResult Value;
	FIndirectResult Environment;
	std::vector<FLight> Sources;
	EAlter Alter{};

	bool Enable(Test::FCaseContext& Context,U32 PerTile=8,const GH::FHierarchy& Mesh=Sheet(),
		bool Textured=false,U32 Capacity=1,const FCatalog* Custom=nullptr)
	{
		MaxPixels = Area;
		VirtualShadowMap = Vsm.Pages!=0;
		RasterType = ERasterType::Hybrid;
		if (!Start(Context,Textured,Capacity,0,Mesh,Custom)) return false;
		auto* Gpu = GetService<IGpuScene>();
		Table = Gpu->CreateLightScene();
		Grid = Gpu->CreateLightGrid();
		Resolver = Gpu->CreateSurfaceResolve();
		Direct = Gpu->CreateDirectLighting();
		if (!Table || !Grid || !Resolver || !Direct || !Table->Initialize(MaxLights,Error) ||
			!Grid->Initialize(MaxPixels,MaxLights,PerTile,true,Error) ||
			!Resolver->Initialize(MaxPixels,true,0,Error) || !Direct->Initialize(MaxPixels,true,Error,ShadowCasters?MaxLights:0,Vsm)) return false;
		if (Sky)
		{
			Indirect = Gpu->CreateIndirectLighting();
			if (!Indirect || !Indirect->Initialize(MaxPixels,true,Error)) return false;
		}
		ConsumerPlan = SurfacePlan(Eye.Width,Eye.Height,ShadowCasters);
		for (const auto& P : {LightScenePlan(MaxLights),LightGridPlan(),DirectPlan(ShadowCasters,Vsm),Sky?IndirectPlan():FRDGPlan{}})
		{
			ConsumerPlan.Buffers += P.Buffers;
			ConsumerPlan.Textures += P.Textures;
			ConsumerPlan.Passes += P.Passes;
		}
		AfterDepth = [this](IRDGBuilder& G,std::size_t Slot,FView View,FDepthFrame D,bool Inspect)
		{
			Work = {};
			if (!Table->Record(G,Slot,Frame.Scene,Sources,Work.Lights,Error) ||
				!Grid->Record(G,Slot,Work.Lights,View,D,Inspect,Work.Grid,Error) ||
				!Resolver->Record(G,Slot,View,D,Inspect,Work.Surface,Error)) return false;
			if (Alter==EAlter::Depth) ++D.SceneSnapshot;
			if (Alter==EAlter::SceneContent) ++D.SceneContentRevision;
			if (Alter==EAlter::GeometryContent) ++D.GeometryContentRevision;
			if (Alter==EAlter::TextureContent) ++D.TextureContentRevision;
			if (Alter==EAlter::Light) ++Work.Lights.Revision;
			if (Alter==EAlter::Grid) Work.Grid.Grid = Work.Grid.Pixels;
			if (Alter==EAlter::Surface) Work.Surface.Pixels = Work.Surface.Report;
			if (Alter==EAlter::Differentials) Work.Surface.Differentials = Work.Surface.Pixels;
			if (Alter==EAlter::Camera) View.Position.Z += 1;
			if (!Direct->Record(G,Slot,View,D,Work.Lights,Work.Grid,Work.Surface,Inspect,Work.Direct,Error)) return false;
			if (!Indirect) return true;
			if (Alter==EAlter::Direct) Work.Direct.ShadowPixels = Work.Direct.Pixels;
			if (Alter==EAlter::Receiver) Work.Surface.Pixels = Work.Surface.Report;
			if (Alter==EAlter::EyePosition) ++View.Position.Z;
			return Indirect->Record(G,Slot,View,D,Work.Lights,Work.Grid,Work.Surface,Work.Direct,*Sky,
				Inspect,Work.Indirect,Error) && (!AfterLighting || AfterLighting(G,Slot,Work.Indirect));
		};
		return true;
	}

	bool ReadAll(const FFrame& Base,const FDepthFrame& D,const FInputs& I,const FRHIFrameReceipt& R)
	{
		const bool Geometry = Finish(Base,D);
		const bool Lights = Grid->Ready(I.Grid) && Grid->Matches(I.Grid,R) && Grid->Consume(I.Grid,Candidates,Error);
		const bool Valid = Resolver->Ready(I.Surface) && Resolver->Matches(I.Surface,R) &&
			Resolver->Consume(I.Surface,Surface,Error);
		const bool Output = Direct->Ready(I.Direct) && Direct->Matches(I.Direct,R) &&
			Direct->Consume(I.Direct,Value,Error);
		const bool Composite = !Indirect || (Indirect->Ready(I.Indirect) && Indirect->Matches(I.Indirect,R) &&
			Indirect->Consume(I.Indirect,Environment,Error) && Environment.Version==1 && !Environment.Fault &&
			Environment.Sky==I.Indirect.Sky && Environment.Revision==Value.Revision &&
			Environment.View==Value.View && Environment.Covered==Value.Covered &&
			Environment.Consumed==Value.Covered && Environment.WithNormal==Value.WithNormal &&
			Environment.DirectLit==Value.ShadowReport[24] && Environment.EvaluatedPixels==Value.Width*Value.Height &&
			Environment.ComposedPixels==Environment.EvaluatedPixels &&
			Environment.Irradiance.size()==Value.Pixels.size() && Environment.Pixels.size()==Value.Pixels.size());
		return Geometry && Lights && Valid && Output && Composite && Value.Version==1 && !Value.Fault &&
			Value.View==Surface.View && Value.Width==Surface.Width && Value.Height==Surface.Height &&
			Value.SceneSnapshot==Surface.SceneSnapshot && Value.GeometrySnapshot==Surface.GeometrySnapshot &&
			Value.TextureSnapshot==Surface.TextureSnapshot && Value.Revision==Candidates.Revision &&
			Value.Covered==Surface.Covered && Value.Consumed==Surface.Covered && Value.WithNormal==Surface.WithNormal &&
			Value.BackFacing==Surface.BackFacing && Value.Mirrored==Surface.Mirrored &&
			Value.Terms.size()==(I.Direct.Inspect?8ull*Value.Width*Value.Height:0) &&
			Value.Pixels.size()==Value.Terms.size()/2;
	}

	bool Run(const FBatch& Batch=FBatch{Session,false,{}},FView V=Eye,EMode Mode=EMode::Inspect)
	{
		return Submit(Batch,V,Mode) && ReadAll(Frame,Depth,Work,Receipt);
	}

	void Close(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && (!Indirect || Indirect->Close()) && Direct->Close() && Resolver->Close() && Grid->Close() && Table->Close());
		Indirect.reset();
		Direct.reset();
		Resolver.reset();
		Grid.reset();
		Table.reset();
		Stop(Context);
	}
};

inline FLight Lamp(U32 Type,U64 Id=1)
{
	FLight L;
	L.Id = Id;
	L.LightType = Type;
	L.Direction = {0,0,-5};
	L.IntensityUnitAuthored = true;
	L.IntensityUnit = Type?1:4;
	L.Position = {0,0,1};
	L.Radius = 2;
	L.OuterConeDegrees = 60;
	return L;
}

inline bool Near(U32 Word,double Expected)
{
	return std::abs(std::bit_cast<float>(Word)-Expected)<=3.e-6*std::abs(Expected)+2.e-7;
}

inline double Square(double X) { return X*X; }
} // namespace Maho::Test::DirectDevice
