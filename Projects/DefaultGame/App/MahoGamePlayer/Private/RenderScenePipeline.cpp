#include "RenderScenePipeline.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <memory>
#include <set>

namespace Maho
{
namespace
{
// The host's temporal-AA configuration: TAA in front of the chain, no bloom,
// no FXAA, locked exposure. The chain's LDR target is not what the fair
// No-AA/TAA comparison grades -- that comparison uses the resolved linear HDR
// (`GetTaaColorTexture`) with the same shared exposure and tone curve -- so
// the tone mapper only has to be a valid, deterministic one.
FPostProcessParams MakeTaaParams(EAntiAliasingType TemporalType)
{
	FPostProcessParams Params;
	Params.bEnableBloom = false;
	Params.bEnableFxaa = false;
	Params.bAutoExposure = false;
	Params.AntiAliasingType = TemporalType;
	Params.Taa.bEnabled = true;
	Params.Tsr.bEnabled = true;
	Params.ToneMapper = EToneMapperType::ReinhardExtended;
	Params.ManualEV100 = 0.0f;
	Params.ExposureCompensation = 1.0f;
	return Params;
}

// True low-resolution TSR is the ONE configuration that decouples the internal render extent from
// the output extent (50% / 67% / 75% / 100%). Everything else keeps the historical same-extent path.
[[nodiscard]] bool IsTsrLowResolution(const FSceneViewBudget& Views) noexcept
{
	return Views.TemporalAA && Views.TemporalAAType == EAntiAliasingType::Tsr
		&& Views.RenderScale < 0.9999f;
}

// The internal render extent for one camera: `PostProcessTsrInternalExtent` when TSR is rendering
// below 100%, otherwise the output extent verbatim.
[[nodiscard]] FPostProcessExtent ResolveInternalExtent(const FSceneViewBudget& Views,
	const GpuScene::FView& Camera) noexcept
{
	if (IsTsrLowResolution(Views))
	{
		return PostProcessTsrInternalExtent(Camera.Width, Camera.Height, Views.RenderScale);
	}
	return FPostProcessExtent{ Camera.Width, Camera.Height };
}

// Validate the screen-space occlusion contract before any evaluator or
// publication exists. Every raw parameter is checked, enabled or not, so an
// invalid value can never be carried into a later enable.
bool ValidOcclusion(const GpuScene::FScreenSpaceOcclusionDesc& D)
{
	const auto& G = D.Gtao;
	if (G.NumDirections<1 || G.NumDirections>16 || G.NumSteps<1 || G.NumSteps>32 ||
		G.FilterRadius<1 || G.FilterRadius>2 || !std::isfinite(G.WorldRadius) ||
		!(G.WorldRadius>0.0f) || !std::isfinite(G.Thickness) || G.Thickness<0.0f ||
		!(G.Thickness<1.0f) || !std::isfinite(G.Power) || !(G.Power>0.0f) ||
		!std::isfinite(G.Intensity) || G.Intensity<0.0f || G.Intensity>2.0f ||
		!std::isfinite(G.FadeDistance) || !(G.FadeDistance>0.0f) ||
		!std::isfinite(G.FadeRadius) || !(G.FadeRadius>0.0f) ||
		!std::isfinite(G.BentNormalWeight) || G.BentNormalWeight<0.0f ||
		G.BentNormalWeight>1.0f || !std::isfinite(G.MaxPixelRadius) ||
		G.MaxPixelRadius<4.0f || G.MaxPixelRadius>512.0f) return false;
	const auto& C = D.ContactShadows;
	if (C.NumSteps<1 || C.NumSteps>32 || !std::isfinite(C.RayLength) ||
		!(C.RayLength>0.0f) || !std::isfinite(C.CompareToleranceScale) ||
		!(C.CompareToleranceScale>0.0f) || !std::isfinite(C.SurfaceBias) ||
		C.SurfaceBias<0.0f || !std::isfinite(C.Intensity) || C.Intensity<0.0f ||
		C.Intensity>1.0f || !std::isfinite(C.FadeDistance) || !(C.FadeDistance>0.0f) ||
		!std::isfinite(C.NormalGrazingFade) || C.NormalGrazingFade<0.0f ||
		C.NormalGrazingFade>0.5f) return false;
	return true;
}

bool Configure(FScenePageBudget& Budget, std::uint64_t Pins, std::uint32_t& DeviceBatch)
{
	if (!Pins || Pins > UINT32_MAX) return false;
	const auto Minimum = static_cast<std::uint32_t>(Pins);
	if (!Budget.Slots) Budget.Slots = Minimum;
	// Prepare publishes the pinned set atomically on first use. Only the
	// transfer lane needs to fit that burst. Keep the caller's steady-state
	// limit even when it is smaller than the number of pinned pages.
	if (!Budget.Batch) Budget.Batch = Minimum;
	DeviceBatch = (std::max)(Budget.Batch,Minimum);
	return DeviceBatch <= Budget.Slots;
}

// The decoded bounds are an independent consumer of the scene GUID.
// Check all four words against the project catalog, plus the actual
// cluster and original face from the same view snapshot. Inspection only.
bool MatchesVisibility(const GpuScene::FCatalog& Catalog,const GpuScene::FVertexResult& V,
	const GpuScene::FDepthResult& D)
{
	using namespace GpuScene;
	if (V.Tasks.size()!=U64(V.Valid)*KVertexTaskWords || V.Products.size()!=U64(V.Valid)*KVertexBoundsWords ||
		D.RankToTask.size()!=V.Valid || D.TaskToRank.size()!=V.Valid) return false;
	std::array<U64,3> Previous{};
	for (U32 Rank=0; Rank<V.Valid; ++Rank)
	{
		const auto Task = D.RankToTask[Rank];
		if (Task>=V.Valid || D.TaskToRank[Task]!=Rank) return false;
		const auto* T = V.Tasks.data()+Task*KVertexTaskWords;
		if (T[3]>=Catalog.Instances.size() || !T[14] || T[14]>128) return false;
		const auto& Id = Catalog.Instances[T[3]];
		const auto* P = V.Products.data()+Task*KVertexBoundsWords;
		if ((U64(P[10])<<32 | P[9])!=Id.High || (U64(P[12])<<32 | P[11])!=Id.Low) return false;
		const std::array<U64,3> Key{Id.High,Id.Low,T[8]};
		if (Rank && Key<=Previous) return false;
		Previous = Key;
	}
	for (const auto* Plane : {&D.Visibility,&D.MainVisibility})
		for (std::size_t I=0; I<Plane->size(); I+=2)
		{
			const auto Low = (*Plane)[I];
			if (!Low) continue;
			const auto Rank = VisibilityRank(Low);
			if (Rank>=V.Valid || VisibilityFace(Low)>=V.Tasks[D.RankToTask[Rank]*KVertexTaskWords+14])
				return false;
		}
	return true;
}

// Inspection only. Cross-check every occupied lane and sampled task
// against the final winner, including far-plane hits with depth zero.
bool MatchesSurface(const GpuScene::FVertexResult& V,const GpuScene::FDepthResult& D,
	const GpuScene::FSurfaceResult& S)
{
	using namespace GpuScene;
	const U64 Count = U64(D.Width)*D.Height;
	if (S.Pixels.size()!=Count*KSurfacePixelWords || S.Samples.size()!=U64(S.SampleCount)*KSurfaceSampleWords ||
		D.Visibility.size()!=2*Count || (S.SampleCount && U64(S.FirstPixel)+S.SampleCount>Count)) return false;
	U32 Covered{};
	for (U64 I=0; I<Count; ++I)
	{
		const auto Low = D.Visibility[2*I];
		const auto Flags = S.Pixels[I*KSurfacePixelWords+6];
		if (bool(Low)!=bool(Flags&1u) || (Low && VisibilityFront(Low)!=bool(Flags&2u))) return false;
		Covered += Flags&1u;
	}
	for (U32 J=0; J<S.SampleCount; ++J)
	{
		const U32 I = S.FirstPixel+J;
		const auto* Row = S.Samples.data()+J*KSurfaceSampleWords;
		const auto Low = D.Visibility[2*I];
		if (Row[2]!=Low || Row[3]!=D.Visibility[2*I+1]) return false;
		if (!Low) continue;
		const auto Task = D.RankToTask[VisibilityRank(Low)];
		if (Row[1]!=I || Row[4]!=Task ||
			!std::equal(Row+5,Row+5+KVertexTaskWords,V.Tasks.data()+Task*KVertexTaskWords)) return false;
	}
	return Covered==S.Covered;
}

// Only the owner of all three results can match the receivers and
// light ranges across producers. Detailed checks run on inspection only.
bool MatchesDirect(const GpuScene::FSurfaceResult& S,const GpuScene::FLightGridResult& G,
	const GpuScene::FDirectResult& L,bool Inspect)
{
	using namespace GpuScene;
	const U64 AllLocal = U64(G.Local)+G.Rejected;
	if (L.View!=S.View || L.Width!=S.Width || L.Height!=S.Height ||
		L.SceneSnapshot!=S.SceneSnapshot || L.GeometrySnapshot!=S.GeometrySnapshot ||
		L.TextureSnapshot!=S.TextureSnapshot || L.Revision!=G.Revision || L.Live!=G.Live ||
		L.HighWater!=G.HighWater || L.TileCapacity!=G.TileCapacity || L.Covered!=S.Covered ||
		L.Consumed!=S.Covered || L.WithNormal!=S.WithNormal || L.BackFacing!=S.BackFacing ||
		L.Mirrored!=S.Mirrored || L.Overflow>G.OverflowPixels ||
		L.DirectionalTests!=U64(S.WithNormal)*G.Directional ||
		L.LocalTests<U64(L.Outside)*AllLocal+U64(L.Overflow)*G.Local ||
		L.LocalTests>U64(S.WithNormal)*AllLocal) return false;
	if (!Inspect) return true;

	const U64 Count = U64(S.Width)*S.Height;
	if (L.Terms.size()!=Count*KDirectTermWords || L.Pixels.size()!=Count*KDirectPixelWords ||
		S.Pixels.size()!=Count*KSurfacePixelWords) return false;
	const U64 Across = (U64(S.Width)+KLightTileSize-1)/KLightTileSize;
	const U64 FirstTile = KLightGridHeaderWords+3ull*G.HighWater*KLightGridEntryWords;
	U64 LocalTests{};
	for (U64 I=0; I<Count; ++I)
	{
		const auto Surface = S.Pixels[I*KSurfacePixelWords+6];
		const auto Flags = L.Terms[I*KDirectTermWords+3];
		if ((Surface&47u)!=(Flags&47u) || L.Pixels[I*KDirectPixelWords+3]!=Flags) return false;
		if (!(Surface&32u)) continue;
		if (Flags&256u) // Outside the domain backed by the depth-based grid.
		{
			LocalTests += AllLocal;
			continue;
		}
		const U64 Tile = (I/S.Width/KLightTileSize)*Across+(I%S.Width)/KLightTileSize;
		const U64 Word = FirstTile+Tile*(KLightTileWords+U64(G.TileCapacity));
		if (Word+1>=G.Grid.size()) return false;
		const bool Overflow = G.Grid[Word]>G.TileCapacity;
		if (bool(Flags&512u)!=Overflow) return false;
		LocalTests += Overflow ? G.Local : G.Grid[Word+1];
	}
	return LocalTests==L.LocalTests;
}

// Match the projection input against the independent light table and
// camera winner. The direct evaluator validates its masks and totals.
bool MatchesShadow(const GpuScene::FVertexResult& V,const GpuScene::FDepthResult& D,
	const GpuScene::FSurfaceResult& S,const GpuScene::FLightGridResult& G,
	const GpuScene::FDirectResult& L,bool Inspect)
{
	using namespace GpuScene;
	if (L.ShadowHeader[22]>V.Culling.Header[1]) return false;
	if (!Inspect) return true;

	const U32 Count = S.Width*S.Height;
	if (L.Shadow.size()!=ShadowWords(Count,G.HighWater,true) ||
		G.Table.size()!=U64(G.HighWater)*KLightWords) return false;
	const U32* Lights = L.Shadow.data()+KShadowHeaderWords+KShadowMaxWitnesses*KShadowWitnessWords;
	for (U32 Slot=0; Slot<G.HighWater; ++Slot)
	{
		const auto* Row = G.Table.data()+Slot*KLightWords;
		const auto* Source = Lights+Slot*KShadowLightWords;
		if (!Row[0])
		{
			if (!std::all_of(Source,Source+KShadowLightWords,[](U32 W){ return !W; })) return false;
			continue;
		}
		if (Source[0]!=Row[0] || Source[1]!=Row[1] || Source[11]!=Slot ||
			!std::equal(Row+4,Row+10,Source+2)) return false;
		for (U32 J=0; J<3; ++J)
		{
			const auto Value = std::bit_cast<float>(Source[8+J]);
			if (Value!=(Row[1]?std::bit_cast<float>(Row[12+J]):-std::bit_cast<float>(Row[28+J]))) return false;
		}
	}
	const auto* Pixel = Lights+G.HighWater*KShadowLightWords;
	const auto Stride = KShadowPixelWords+ShadowMaskWords(G.HighWater)+ShadowFactorWords(G.HighWater);
	for (U32 I=0; I<Count; ++I,Pixel+=Stride)
	{
		const auto Low = D.Visibility[2*I];
		const auto* Point = S.Pixels.data()+I*KSurfacePixelWords;
		if (!std::equal(Point,Point+3,Pixel) || Pixel[11]!=L.Terms[I*KDirectTermWords+3]) return false;
		if (!Low) continue;
		const auto Task = D.RankToTask[VisibilityRank(Low)];
		const auto* T = V.Tasks.data()+Task*KVertexTaskWords;
		if ((Pixel[9]>>7)!=T[0] || (Pixel[9]&127)!=VisibilityFace(Low) || Pixel[10]!=T[8]) return false;
	}
	return true;
}

// The deployment owns the source revision, and the direct consumer
// owns the irradiance used by the compose pass. Match both against
// this receipt, including when a newer sky is already in flight.
bool MatchesIndirect(const GpuScene::FDirectResult& L,const GpuScene::FIndirectResult& E,
	const GpuScene::FSkySource& Sky,bool Inspect,bool Material)
{
	using namespace GpuScene;
	const U64 Count = U64(L.Width)*L.Height;
	if (E.Sky!=Sky || E.Revision!=L.Revision || E.View!=L.View || E.Width!=L.Width || E.Height!=L.Height ||
		E.SceneSnapshot!=L.SceneSnapshot || E.GeometrySnapshot!=L.GeometrySnapshot ||
		E.TextureSnapshot!=L.TextureSnapshot || E.Covered!=L.Covered || E.WithNormal!=L.WithNormal ||
		E.Consumed!=L.Consumed || E.DirectLit!=L.ShadowReport[24] ||
		E.EvaluatedPixels!=Count || E.ComposedPixels!=Count) return false;
	if (!Inspect) return true;
	if (E.Pixels.size()!=Count*KIndirectPixelWords || E.Irradiance.size()!=E.Pixels.size() ||
		L.ShadowPixels.size()!=Count*KDirectPixelWords) return false;
	for (U64 I=0; I<Count; ++I)
	{
		const auto* Input = L.ShadowPixels.data()+I*KDirectPixelWords;
		const auto* SkyPixel = E.Irradiance.data()+I*KIndirectPixelWords;
		const auto* Output = E.Pixels.data()+I*KIndirectPixelWords;
		if (Output[3]!=Input[3] || SkyPixel[3]!=(Input[3]&47u)) return false;
		for (U32 C=0; C<3; ++C)
		{
			const float Direct = std::bit_cast<float>(Input[C]);
			const float Indirect = std::bit_cast<float>(SkyPixel[C]);
			const float Sum = std::bit_cast<float>(Output[C]);
			// Material frames add the GBuffer emissive after lighting, so the
			// composed value is the direct+indirect lower bound plus an
			// arbitrary non-negative emissive. Legacy frames keep exact equality.
			if (!std::isfinite(Sum) || Sum<Direct+Indirect || (!Material && Sum!=Direct+Indirect))
				return false;
		}
	}
	return true;
}

// Inspection only. The rasterizer validates uniqueness and partition
// membership of the packed hardware face keys. Only the owner of both
// readbacks can check a packed face against the *actual* length of each
// original GPAG task (including the culled tasks in the full control).
// Software lists hold one cluster task index rather than face keys, so
// their faces are covered by the bin header conservation identity:
// hardware faces + software faces + translucent faces == expected faces.
// See RenderHybridRaster.md.
bool MatchesRasterTasks(const GpuScene::FVertexResult& V,const GpuScene::FDepthResult& D,bool Temporal)
{
	using namespace GpuScene;
	const U32 Phases = Temporal?KDepthBinCount:1u;
	std::vector<U32> Faces(V.Valid), Phase(V.Valid,KInvalid);
	for (U32 Task=0; Task<V.Valid; ++Task)
	{
		Faces[Task] = V.Tasks[Task*KVertexTaskWords+14];
		if (!Faces[Task] || Faces[Task]>128) return false;
	}
	if (Temporal)
	{
		for (const U32 Task : D.MainTasks)
		{
			if (Task>=V.Valid || Phase[Task]!=KInvalid) return false;
			Phase[Task] = 0;
		}
		for (const U32 Task : D.PostTasks)
		{
			if (Task>=V.Valid || Phase[Task]!=KInvalid) return false;
			Phase[Task] = 1;
		}
	}
	std::vector<U32> Remaining(V.Valid), Hardware(V.Valid), Software(V.Valid);
	for (U32 I=0; I<Phases; ++I)
	{
		const auto& B = D.Bins[I];
		const auto& H = B.Header;
		std::fill(Remaining.begin(),Remaining.end(),0u);
		std::fill(Hardware.begin(),Hardware.end(),0u);
		std::fill(Software.begin(),Software.end(),0u);
		U64 Expected{};
		const auto Add = [&](U32 Task)
		{
			Remaining[Task] = Faces[Task];
			Expected += Faces[Task];
		};
		if (Temporal && I<2)
		{
			for (const U32 Task : I==0 ? D.MainTasks : D.PostTasks) Add(Task);
		}
		else
		{
			for (U32 Task=0; Task<V.Valid; ++Task) Add(Task);
		}
		if (U64(H[0])+H[1]+H[4]!=Expected || H[0]!=B.Hardware.size() ||
			H[16]!=B.Software.size()) return false;
		std::array<U32,5> Reasons{};
		for (const U32 Key : B.Hardware)
		{
			const U32 Task = RasterTask(Key), Face = RasterFace(Key), Reason = RasterReason(Key);
			if (Task>=V.Valid || !Remaining[Task] || Face>=Faces[Task] ||
				(Temporal && I<2 && Phase[Task]!=I) || Software[Task] ||
				!(Reason==1u || Reason==2u || Reason==4u)) return false;
			--Remaining[Task];
			Hardware[Task] = 1;
			++Reasons[Reason];
		}
		if (Reasons[1]!=H[2] || Reasons[2]!=H[3] || Reasons[4]!=H[5]) return false;
		U64 ClusteredFaces{};
		for (const U32 Task : B.Software)
		{
			if (Task>=V.Valid || !Remaining[Task] || Hardware[Task] || Software[Task] ||
				(Temporal && I<2 && Phase[Task]!=I)) return false;
			Software[Task] = 1;
			ClusteredFaces += Faces[Task];
		}
		if (H[1]>ClusteredFaces || H[1]<H[16] || ((H[1]==0)!=(H[16]==0))) return false;
	}
	return true;
}
} // namespace

bool FSceneLightCatalog::Open(std::span<const FProjectLightDesc> Source, std::string& Error)
{
	// Bind projects by the exact LightId bytes. Slot reuse and submission
	// order never change the ID dictionary in this registration.
	for (const auto& L : Source)
		if (L.LightId.empty() || !Ids.emplace(L.LightId,0).second)
		{
			Error = "Empty or duplicate scene light identifier";
			return false;
		}
	for (auto& [Key,Id] : Ids)
	{
		Names.push_back(Key);
		Id = Names.size();
	}
	using Unit = FProjectLightDesc::EIntensityUnit;
	static_assert(static_cast<int>(Unit::Lumens)==0 && static_cast<int>(Unit::Candelas)==1 &&
		static_cast<int>(Unit::Unitless)==2 && static_cast<int>(Unit::Ev)==3 && static_cast<int>(Unit::Lux)==4);
	Lights.reserve(Source.size());
	for (const auto& L : Source)
	{
		auto& D = Lights.emplace_back();
		D.Id = Find(L.LightId);
		D.LightType = L.LightType;
		D.IntensityUnit = static_cast<std::uint32_t>(L.IntensityUnit);
		D.Position = L.Position;
		D.Direction = L.Direction;
		D.Color = L.Color;
		D.Intensity = L.Intensity;
		D.Radius = L.Radius;
		D.SourceRadiusMeters = L.SourceRadiusMeters;
		D.InnerConeDegrees = L.InnerConeDegrees;
		D.OuterConeDegrees = L.OuterConeDegrees;
		D.VolumetricScatteringIntensity = L.VolumetricScatteringIntensity;
		D.CastShadow = L.bCastShadow;
		D.IntensityUnitAuthored = L.bIntensityUnitAuthored;
	}
	return true;
}

bool FRenderScenePipeline::Open(std::shared_ptr<const FLoadedRenderScene> Revision,
	FScenePipelineBudget Budget, std::string& Error, std::span<const FRenderGpuSceneBinding> Extra)
{
	Error.clear();
	if (Generation || !Revision || !GetSceneMirror() || !Rhi.GetDeviceGeneration() ||
		!Tasks.FramesInFlight() || Rhi.GetFramesInFlight()!=Tasks.FramesInFlight())
	{
		Error = "Invalid scene pipeline lifetime or frame ring";
		return false;
	}
	Generation = Rhi.GetDeviceGeneration();
	Limits = Budget;
	Deployment = std::move(Revision);
	Published = std::make_unique<FRenderGpuSceneWorld>();
	if (!Published->Open(*Deployment,Limits.JournalCapacity,Error,Extra))
	{
		Published.reset();
		Deployment.reset();
		return false;
	}
	if (!Render.RegisterFeature(this))
	{
		ReleaseResources(Rhi);
		Error = Failure.empty() ? "Scene pipeline registration failed" : Failure;
		return false;
	}
	Registered = true;
	return true;
}

bool FRenderScenePipeline::InitializeResources(IRenderService&, IRHI&)
{
	auto* GeometryService = GetService<GeometryGpu::IGeometryGpu>();
	auto* SceneService = GetService<GpuScene::IGpuScene>();
	if (!GeometryService || !SceneService) return false;

	// Filter the validated directory order once. Local indices are per
	// producer. Generations are scoped to this immutable registration.
	std::vector<GeometryGpu::FStreamResource> Meshes;
	std::vector<TextureGpu::FStreamResource> Images;
	U64 Roots{}, Pinned{};
	for (std::size_t I=0; I<Deployment->Resources.size(); ++I)
	{
		const auto& R = Deployment->Resources[I];
		if (const auto* GeometryDir = std::get_if<GeometryBuilder::Pages::FDirectory>(&R.Directory))
		{
			auto& Mesh = Meshes.emplace_back();
			Mesh.Generation = Published->GetRegistrationGeneration();
			Mesh.Reader = {Deployment,&R.Reader};
			Mesh.Directory = {Deployment,GeometryDir};
			for (const auto& P : R.Pinned)
			{
				if (P.Id != Mesh.Roots.size()+1) return false;
				Mesh.Roots.emplace_back(P.Bytes);
			}
			Roots += R.Pinned.size();
		}
		else
		{
			auto& Image = Images.emplace_back();
			Image.Generation = Published->GetRegistrationGeneration();
			Image.Reader = {Deployment,&R.Reader};
			Image.Directory = {Deployment,&std::get<TextureBuilder::FDirectory>(R.Directory)};
			for (const auto& P : R.Pinned)
			{
				if (!P.Id || P.Id>UINT32_MAX) return false;
				Image.Pinned.push_back({static_cast<U32>(P.Id),P.Bytes});
			}
			Pinned += R.Pinned.size();
		}
	}

	auto& G = Limits.Geometry;
	U32 GeometryBatch{};
	GeometryDevice = GeometryService->CreateResidency();
	if (!GeometryDevice || !Configure(G,Roots,GeometryBatch) ||
		!GeometryStream.Start(Meshes,G.Slots,G.Reads,Generation,Failure) ||
		!GeometryDevice->Initialize(Meshes,G.Slots,GeometryBatch,false,Failure,Limits.GeometryFeedbackPages)) return false;
	if (!Images.empty())
	{
		auto* Service = GetService<TextureGpu::ITextureGpu>();
		if (!Service) return false;
		auto& T = Limits.Texture;
		U32 TextureBatch{};
		TextureDevice = Service->CreateResidency();
		if (!TextureDevice || !Configure(T,Pinned,TextureBatch) ||
			!TextureStream.Start(Images,T.Slots,T.Reads,Generation,Failure) ||
			!TextureDevice->Initialize(Images,T.Slots,TextureBatch,0,Failure)) return false;
	}
	SceneDevice = SceneService->CreateScene();
	return SceneDevice && SceneDevice->Initialize(Published->GetCatalog(),
		Limits.InstanceSlots,Limits.InspectionSections,Failure);
}

bool FRenderScenePipeline::EnableViews(FSceneViewBudget Budget, std::string& Error, FViewDecision Observe)
{
	Error.clear();
	auto* Service = GetService<GpuScene::IGpuScene>();
	const bool bAtmosphere = Budget.SkyAtmosphere || Budget.VolumetricFog;
	if (!Registered || LastEpoch || Current || !Factories.empty() || !Service || !Budget.MaxViews ||
		(Budget.MaskSamples && (!Budget.MaxPixels || !Budget.AllowInspection)) ||
		((Budget.Occlusion || Budget.LightSlots || Budget.RasterType!=GpuScene::ERasterType::Hardware) && !Budget.MaxPixels) ||
		(Budget.LightsPerTile && !Budget.LightSlots) || LightDevice ||
		(Budget.SurfaceResolve && !Budget.MaxPixels) ||
		(Budget.DirectLighting && (!Budget.SurfaceResolve || !Budget.LightSlots)) ||
		(Budget.ShadowVisibility && !Budget.DirectLighting) ||
		(Budget.Vsm.Pages && (!Budget.ShadowVisibility || Budget.Vsm.Clusters!=Budget.Clusters)) ||
		(!Budget.Vsm.Pages && (Budget.Vsm.Clusters || Budget.Vsm.ResolutionLodBias!=0)) ||
		!std::isfinite(Budget.Vsm.NormalBias) || Budget.Vsm.NormalBias<0 ||
		(Budget.Vsm.FilterType!=GpuScene::EVsmFilterType::Point &&
		 Budget.Vsm.FilterType!=GpuScene::EVsmFilterType::Smrt) ||
		Budget.Vsm.SmrtRayCount<1 || Budget.Vsm.SmrtRayCount>64 ||
		Budget.Vsm.SmrtSamplesPerRay<1 || Budget.Vsm.SmrtSamplesPerRay>64 ||
		!std::isfinite(Budget.Vsm.SmrtRayLengthScale) || Budget.Vsm.SmrtRayLengthScale<=0 ||
		!std::isfinite(Budget.Vsm.SmrtExtrapolateMaxSlope) || Budget.Vsm.SmrtExtrapolateMaxSlope<0 ||
		!std::isfinite(Budget.Vsm.SmrtTexelDitherScale) || Budget.Vsm.SmrtTexelDitherScale<0 ||
		!std::isfinite(Budget.Vsm.SmrtSourceAngleDegrees) || Budget.Vsm.SmrtSourceAngleDegrees<0 ||
		Budget.Vsm.SmrtSourceAngleDegrees>60 ||
		(Budget.IndirectLighting && !Budget.ShadowVisibility) ||
		(Budget.ForwardTranslucent && (!Budget.IndirectLighting || !Budget.MaxPixels)) ||
		(Budget.ForwardTranslucent && (!Budget.Translucent.MaxVertices || !Budget.Translucent.MaxIndices ||
			!Budget.Translucent.MaxItems)) ||
		(Budget.TemporalAA && (!Budget.IndirectLighting || !Budget.MaxPixels)) ||
		(Budget.TemporalAA && (!std::isfinite(Budget.ExposureScale) || Budget.ExposureScale<0.0f ||
			Budget.TaaJitterPhases<1 || Budget.TaaJitterPhases>KPostProcessMaxJitterPhases)) ||
		(Budget.TemporalAA && Budget.TemporalAAType!=EAntiAliasingType::Taa &&
			Budget.TemporalAAType!=EAntiAliasingType::Tsr) ||
		!std::isfinite(Budget.RenderScale) ||
		Budget.RenderScale<KPostProcessTsrMinRenderScale || Budget.RenderScale>KPostProcessTsrMaxRenderScale ||
		(Budget.RenderScale<1.0f && (!Budget.TemporalAA ||
			Budget.TemporalAAType!=EAntiAliasingType::Tsr)) ||
		!ValidOcclusion(Budget.ScreenSpaceOcclusion) ||
		(Budget.ScreenSpaceOcclusion.Gtao.Enabled && (!Budget.MaxPixels || !Budget.SurfaceResolve)) ||
		(Budget.ScreenSpaceOcclusion.ContactShadows.Enabled &&
			(!Budget.MaxPixels || !Budget.SurfaceResolve || !Budget.LightSlots ||
			 !Budget.DirectLighting || !Budget.ShadowVisibility)) ||
		(Budget.ScreenSpaceReflections.AnyEnabled() &&
			(!Budget.MaxPixels || !Budget.SurfaceResolve || !Budget.DirectLighting)) ||
		(Budget.AtmosphereIbl.bEnable && !Budget.MaxViews) ||
		(bAtmosphere && (!Budget.IndirectLighting || !Budget.MaxPixels)) ||
		(Budget.VolumetricFog && !Budget.FroxelFog.bEnable) ||
		(Budget.SurfaceSamples && (!Budget.SurfaceResolve || !Budget.AllowInspection)) ||
		(Budget.PbrMaterial.Enabled && (!Budget.SurfaceResolve || !Budget.DirectLighting ||
			!Budget.IndirectLighting || !Budget.MaxPixels ||
			!std::isfinite(Budget.PbrMaterial.NormalMapStrength) || Budget.PbrMaterial.NormalMapStrength<0.0f ||
			!std::isfinite(Budget.PbrMaterial.MaxEmissiveValue) || Budget.PbrMaterial.MaxEmissiveValue<0.0f)) ||
		!Budget.Clusters || (TextureDevice && Budget.Clusters>GpuScene::KVertexCapacity/Budget.MaxViews))
	{
		Error = "Invalid scene view configuration or shared texture feedback bound";
		return false;
	}
	Budget.Limits.ShadowCasters = Budget.ShadowVisibility;
	Budget.Limits.VirtualShadowMap = Budget.Vsm.Pages!=0;
	// MSI1 preserves presence separately from the resolved values. A missing
	// block must never contribute the parser's default sky. The lower
	// hemisphere is independent of the upper intensity (WorldEnvironment.cpp).
	const auto& Environment = Deployment->Index.Environment;
	if (Budget.IndirectLighting && Environment.bHasSkyLight)
	{
		const auto& Fx = Environment.WorldFx;
		DeploymentSky = {0,true,Fx.SkyLightColor,Fx.SkyLowerHemisphereColor,Fx.SkyIntensityScale};
	}
	if (Budget.LightSlots)
	{
		LightDevice = Service->CreateLightScene();
		if (!LightDevice || !LightCatalog.Open(Deployment->Index.Environment.Lights,Error) ||
			!LightDevice->Initialize(Budget.LightSlots,Error))
		{
			if (Error.empty()) Error = "Light scene initialization failed";
			return false;
		}
	}
	for (U32 I=0; I<Budget.MaxViews; ++I)
	{
		auto& Lane = Factories.emplace_back(Service->CreateVertexFactory());
		if (!Lane || !Lane->InitializeView(Budget.Clusters,Budget.AllowInspection,Budget.Limits,Error))
		{
			if (Error.empty()) Error = "View factory initialization failed";
			return false; // Close releases partially initialized lanes too.
		}
		if (Budget.MaxPixels)
		{
			auto& Raster = Rasters.emplace_back(Service->CreateDepthRaster());
			if (!Raster || !Raster->Initialize(Budget.MaxPixels,Budget.AllowInspection,Budget.MaskSamples,Error,
				Budget.Occlusion ? Budget.Clusters : 0,Budget.RasterType,Budget.Clusters))
			{
				if (Error.empty()) Error = "View depth initialization failed";
				return false;
			}
		}
		if (Budget.LightSlots)
		{
			auto& Grid = LightGrids.emplace_back(Service->CreateLightGrid());
			if (!Grid || !Grid->Initialize(Budget.MaxPixels,Budget.LightSlots,Budget.LightsPerTile,
				Budget.AllowInspection,Error))
			{
				if (Error.empty()) Error = "Light grid initialization failed";
				return false;
			}
		}
		if (Budget.SurfaceResolve)
		{
			auto& Surface = Resolvers.emplace_back(Service->CreateSurfaceResolve());
			if (!Surface || !Surface->Initialize(Budget.MaxPixels,Budget.AllowInspection,Budget.SurfaceSamples,Error))
			{
				if (Error.empty()) Error = "Surface resolve initialization failed";
				return false;
			}
		}
		if (Budget.DirectLighting)
		{
			auto& Direct = DirectEvaluators.emplace_back(Service->CreateDirectLighting());
			if (!Direct || !Direct->Initialize(Budget.MaxPixels,Budget.AllowInspection,Error,
				Budget.ShadowVisibility ? Budget.LightSlots : 0,Budget.Vsm))
			{
				if (Error.empty()) Error = "Direct lighting initialization failed";
				return false;
			}
		}
		if (Budget.IndirectLighting)
		{
			auto& Indirect = IndirectEvaluators.emplace_back(Service->CreateIndirectLighting());
			if (!Indirect || !Indirect->Initialize(Budget.MaxPixels,Budget.AllowInspection,Error))
			{
				if (Error.empty()) Error = "Indirect lighting initialization failed";
				return false;
			}
		}
		if (Budget.PbrMaterial.Enabled)
		{
			auto& Material = MaterialEvaluators.emplace_back(Service->CreateSurfaceMaterial());
			if (!Material || !Material->Initialize(Budget.MaxPixels,Budget.AllowInspection,Error))
			{
				if (Error.empty()) Error = "Surface material initialization failed";
				return false;
			}
		}
		if (Budget.ScreenSpaceOcclusion.AnyEnabled())
		{
			auto& Occlusion = OcclusionEvaluators.emplace_back(Service->CreateScreenSpaceOcclusion());
			if (!Occlusion || !Occlusion->Initialize(Budget.MaxPixels,Budget.AllowInspection,Error))
			{
				if (Error.empty()) Error = "Screen-space occlusion initialization failed";
				return false;
			}
		}
		if (Budget.ScreenSpaceReflections.AnyEnabled())
		{
			auto& Reflection = ReflectionEvaluators.emplace_back(Service->CreateScreenSpaceReflections());
			if (!Reflection || !Reflection->Initialize(Budget.MaxPixels,Budget.AllowInspection,Error))
			{
				if (Error.empty()) Error = "Screen-space reflections initialization failed";
				return false;
			}
		}
		if (Budget.ForwardTranslucent)
		{
			auto& Translucent = TranslucentPasses.emplace_back(Service->CreateTranslucentPass());
			if (!Translucent || !Translucent->Initialize(Budget.Translucent,Error))
			{
				if (Error.empty()) Error = "Forward translucency initialization failed";
				return false;
			}
		}
	}
	if (bAtmosphere || Budget.AtmosphereIbl.bEnable)
	{
		Atmosphere = GetAtmosphere();
		if (!Atmosphere)
		{
			Error = "Atmosphere service missing";
			return false;
		}
		if (!Atmosphere->IsInitialized())
		{
			FAtmosphereConfig Config;
			Config.Params = Budget.AtmosphereParams;
			Config.Fog = Budget.HeightFog;
			Config.Froxel = Budget.FroxelFog;
			if (Budget.AtmosphereIbl.bEnable) Config.Ibl = Budget.AtmosphereIbl;
			if (!Atmosphere->Initialize(Config))
			{
				Atmosphere = nullptr;
				Error = "Atmosphere initialization failed";
				return false;
			}
			OwnsAtmosphere = true;
		}
		else
		{
			const FAtmosphereConfig Live = Atmosphere->GetConfig();
			if ((Budget.SkyAtmosphere && !Live.AerialPerspective.bEnable) ||
				(Budget.VolumetricFog && !Live.Froxel.bEnable) ||
				(Budget.AtmosphereIbl.bEnable && !Live.Ibl.bEnable))
			{
				Atmosphere = nullptr;
				Error = "Atmosphere service lacks the requested sky, fog or IBL";
				return false;
			}
			PreviousAtmosphereParams = Atmosphere->GetParams();
			PreviousHeightFog = Atmosphere->GetHeightFogParams();
			RestoreAtmosphereParameters = true;
		}
		Atmosphere->SetParams(Budget.AtmosphereParams);
		Atmosphere->SetHeightFogParams(Budget.HeightFog);
	}
	if (Budget.TemporalAA || bAtmosphere || Budget.ForwardTranslucent)
	{
		GpuScene::FFrameExportDesc Export;
		Export.ExposureScale = Budget.ExposureScale;
		FrameExport = Service->CreateFrameExport();
		if (!FrameExport || !FrameExport->Initialize(Export,Error))
		{
			if (Error.empty()) Error = "Frame export initialization failed";
			return false;
		}
	}
	if (Budget.TemporalAA)
	{
		MotionVectorExport = Service->CreateMotionVectorExport();
		if (!MotionVectorExport || !MotionVectorExport->Initialize(Error))
		{
			if (Error.empty()) Error = "Motion vector export initialization failed";
			return false;
		}
		PostProcess = GetPostProcess();
		if (!PostProcess)
		{
			Error = "Temporal AA post-process service missing";
			return false;
		}
		const FPostProcessParams Params = [&Budget]()
		{
			if (Budget.bUsePostProcessParamsOverride)
			{
				FPostProcessParams Override = Budget.PostProcessParamsOverride;
				// The budget is the single authority for the render scale and the AA mode: a caller
				// cannot publish a TSR resolve at a scale the raster passes never rendered at.
				Override.Tsr.RenderScale = Budget.RenderScale;
				Override.AntiAliasingType = Budget.TemporalAAType;
				return Override;
			}
			if (Budget.bUseQualityPresetPostProcess)
			{
				FPostProcessParams Preset{};
				ApplyQualityPresetToPostProcess(Budget.QualityPreset, Budget.RenderScale, Preset);
				Preset.Tsr.RenderScale = Budget.RenderScale;
				Preset.AntiAliasingType = Budget.TemporalAAType;
				return Preset;
			}
			// The historical baseline, byte for byte: a budget that never opts into an override or a
			// quality preset publishes exactly the old `MakeTaaParams` block.
			return MakeTaaParams(Budget.TemporalAAType);
		}();
		if (!PostProcess->IsInitialized())
		{
			FPostProcessConfig Config;
			Config.Params = Params;
			if (!PostProcess->Initialize(Config))
			{
				Error = "Temporal AA post-process initialization failed";
				return false;
			}
			OwnsPostProcess = true;
		}
		else
		{
			PreviousPostParameters = PostProcess->GetParams();
			RestorePostParameters = true;
		}
		PostProcess->SetParams(Params);
	}
	Views = Budget;
	ObserveDecision = std::move(Observe);
	return true;
}

void FRenderScenePipeline::ReleaseResources(IRHI&)
{
	GeometryStream.Shutdown();
	TextureStream.Shutdown();
	bool Lanes = true;
	// The reflection lanes own their history buffers, dummy resources and
	// readback ring. Release them before the atmosphere they may sample.
	for (auto& Reflection : ReflectionEvaluators)
		if (Reflection && !Reflection->Close()) Lanes = false;
	ReflectionEvaluators.clear();
	ReflectionPrevious.clear();
	// The atmosphere service owns LUTs, Froxel volumes and their history. Only
	// a service this pipeline initialized may be shut down; a pre-existing one
	// gets the parameters it was running with restored.
	if (Atmosphere)
	{
		if (OwnsAtmosphere) Atmosphere->Shutdown();
		else if (RestoreAtmosphereParameters)
		{
			Atmosphere->SetParams(PreviousAtmosphereParams);
			Atmosphere->SetHeightFogParams(PreviousHeightFog);
		}
	}
	Atmosphere = nullptr;
	OwnsAtmosphere = false;
	RestoreAtmosphereParameters = false;
	PreviousAtmosphereParams = {};
	PreviousHeightFog = {};
	AtmospherePrevious.clear();
	AtmosphereHistoryValid = false;
	// The frame export owns a compute pipeline and the post-process service
	// owns its history/pyramid textures. Both must close BEFORE the renderer
	// measures live resources, and only a service this pipeline initialized
	// may be shut down; a pre-existing one gets its parameters restored.
	if (MotionVectorExport && !MotionVectorExport->Close()) Lanes = false;
	MotionVectorExport.reset();
	if (FrameExport && !FrameExport->Close()) Lanes = false;
	FrameExport.reset();
	if (PostProcess)
	{
		if (OwnsPostProcess) PostProcess->Shutdown();
		else if (RestorePostParameters) PostProcess->SetParams(PreviousPostParameters);
	}
	PostProcess = nullptr;
	OwnsPostProcess = false;
	RestorePostParameters = false;
	PreviousPostParameters = {};
	TaaPrevious.clear();
	for (auto& Translucent : TranslucentPasses) if (Translucent && !Translucent->Close()) Lanes = false;
	TranslucentPasses.clear();
	for (auto& Occlusion : OcclusionEvaluators) if (Occlusion && !Occlusion->Close()) Lanes = false;
	OcclusionEvaluators.clear();
	for (auto& Indirect : IndirectEvaluators) if (Indirect && !Indirect->Close()) Lanes = false;
	IndirectEvaluators.clear();
	for (auto& Material : MaterialEvaluators) if (Material && !Material->Close()) Lanes = false;
	MaterialEvaluators.clear();
	DeploymentSky = SubmittedSky = {};
	for (auto& Direct : DirectEvaluators) if (Direct && !Direct->Close()) Lanes = false;
	DirectEvaluators.clear();
	for (auto& Surface : Resolvers) if (Surface && !Surface->Close()) Lanes = false;
	Resolvers.clear();
	for (auto& Grid : LightGrids) if (Grid && !Grid->Close()) Lanes = false;
	LightGrids.clear();
	if (LightDevice && !LightDevice->Close()) Lanes = false;
	LightDevice.reset();
	LightCatalog = {};
	for (auto& Raster : Rasters) if (Raster && !Raster->Close()) Lanes = false;
	Rasters.clear();
	PreviousViews.clear();
	for (auto& Factory : Factories) if (Factory && !Factory->Close()) Lanes = false;
	Factories.clear();
	ObserveDecision = {};
	const bool Instances = !SceneDevice || SceneDevice->Close();
	const bool Images = !TextureDevice || TextureDevice->Close();
	const bool Meshes = !GeometryDevice || GeometryDevice->Close();
	Released = Lanes && Instances && Images && Meshes;
	SceneDevice.reset();
	TextureDevice.reset();
	GeometryDevice.reset();
	Published.reset();
	Deployment.reset();
}

bool FRenderScenePipeline::Close()
{
	if (!Registered || Current || (LastEpoch && Rhi.GetDeviceGeneration()==Generation &&
		!Rhi.IsFrameEpochComplete(LastEpoch)) || !Render.UnregisterFeature(this)) return false;
	Registered = false;
	return Released;
}

// Reserve *all* surviving views before assigning any new one, including
// when the first camera in a batch is new. Only Submit commits this plan.
void FRenderScenePipeline::RouteDepths(FSceneSubmission& Frame) const
{
	const auto Count = Frame.ViewIds.size();
	Frame.Depths.resize(Count);
	auto& Lanes = Frame.RasterLanes;
	Lanes.assign(Count,GpuScene::KInvalid);
	std::vector<bool> Used(Views.MaxViews);
	for (std::size_t I=0; I<Count; ++I)
		if (const auto It = PreviousViews.find(Frame.ViewIds[I]); It!=PreviousViews.end())
		{
			Lanes[I] = It->second.Lane;
			Used[Lanes[I]] = true;
		}
	U32 Free{};
	for (auto& Lane : Lanes)
		if (Lane==GpuScene::KInvalid)
		{
			while (Used[Free]) ++Free;
			Lane = Free++;
		}
}

bool FRenderScenePipeline::Record(IRDGBuilder& Graph, std::size_t Slot,
	const FSceneRequest& Request, FSceneSubmission& Frame)
{
	const auto Demands = Views.MaxViews ? std::span<const GeometryGpu::FDemand>(Frame.Batch.Demands) : Request.Demands;
	if (!GeometryDevice->Record(Graph,Slot,GeometryStream.Changes(),Demands,false,Frame.Geometry,Failure) ||
		!SceneDevice->Record(Graph,Slot,Frame.Delta.Batch,Frame.Scene,Failure)) return false;

	if (Views.LightSlots && !LightDevice->Record(Graph,Slot,Frame.Scene,
		Request.Lights.value_or(LightCatalog.Defaults()),Frame.Lights,Failure)) return false;

	// Texture publication and feedback compaction bracket all consumers,
	// including the optional readback. No atlas is bound in textureless worlds.
	const auto Use = [&](IRDGBuilder& Builder,const TextureGpu::FTextureFrame& T)
	{
		// Refresh the LUTs and the sky IBL in one pass before any reflection
		// consumer is recorded. Atmosphere.Compose reuses those LUTs for sky and
		// fog and no longer re-bakes them when the IBL is enabled.
		if (Views.AtmosphereIbl.bEnable && !RecordAtmosphereIbl(Builder,Slot)) return false;
		if (Request.Inspect && !SceneDevice->Inspect(Builder,Frame.Geometry,T,Frame.Scene,Failure)) return false;
		for (std::size_t I=0; I<Request.Cameras.size(); ++I)
		{
			auto OutputCamera = Request.Cameras[I];
			OutputCamera.TextureView = T.View;
			// True low-resolution TSR: every spatial / lighting / atmosphere / motion pass below runs
			// at the internal extent, so the rasterizer, HZB, G-buffer, light grid, GTAO, contact
			// shadows, direct + indirect lighting, the atmosphere compose and the motion-vector export
			// all pay for the smaller pixel count. The temporal resolve + LDR output stay full size.
			const FPostProcessExtent InternalExtent = ResolveInternalExtent(Views, OutputCamera);
			GpuScene::FView Camera = OutputCamera;
			Camera.Width = InternalExtent.Width;
			Camera.Height = InternalExtent.Height;
			const FSceneViewTiming Timing(Builder,Camera.View);
			auto& V = Frame.Vertices[I];
			if (!Factories[I]->RecordView(Builder,Slot,Frame.Scene,Frame.Geometry,T,Camera,Request.InspectViews,V,Failure) ||
				(Request.ViewConsumers && !Request.ViewConsumers(Builder,Slot,Frame.Scene,Frame.Geometry,T,Camera,V,Failure)))
				return false;
			if (Views.MaxPixels)
			{
				auto& Depth = Frame.Depths[I];
				U64 Sequence{};
				if (Views.Occlusion)
				{
					const auto It = PreviousViews.find(Camera.View);
					const bool Continuous = It!=PreviousViews.end() && !Frame.Delta.Batch.Rebuild &&
						It->second.Session==Frame.Scene.Session && It->second.Width==Camera.Width &&
						It->second.Height==Camera.Height &&
						std::ranges::find(Request.CameraCuts,Camera.View)==Request.CameraCuts.end();
					Sequence = Continuous ? It->second.Sequence : Frame.Scene.Snapshot;
				}
				if (!Rasters[Frame.RasterLanes[I]]->Record(Builder,Slot,Frame.Scene,Frame.Geometry,T,Camera,V,
						Request.InspectViews,Depth,Failure,Sequence) ||
					(Request.DepthConsumers && !Request.DepthConsumers(Builder,Slot,Frame.Scene,Frame.Geometry,
						T,Camera,V,Depth,Failure))) return false;
				if (Views.LightSlots)
				{
					auto& Grid = Frame.LightGrids[I];
					if (!LightGrids[I]->Record(Builder,Slot,Frame.Lights,Camera,Depth,Request.InspectViews,Grid,Failure) ||
						(Request.LightConsumers && !Request.LightConsumers(Builder,Slot,Frame.Scene,Frame.Geometry,
							T,Camera,V,Depth,Frame.Lights,Grid,Failure))) return false;
				}
				if (Views.SurfaceResolve)
				{
					auto& S = Frame.Surfaces[I];
					if (!Resolvers[I]->Record(Builder,Slot,Camera,Depth,Request.InspectViews,S,Failure,
						Request.SurfaceFirstPixel)) return false;
					// The compact material GBuffer is a separate publication after
					// SurfaceResolve and before direct/indirect lighting. With
					// PbrMaterial disabled no evaluator exists and no pass is recorded.
					if (Views.PbrMaterial.Enabled &&
						!MaterialEvaluators[I]->Record(Builder,Slot,Camera,Depth,S,Views.PbrMaterial,
							Request.InspectViews,Frame.Materials[I],Failure)) return false;
					if (Request.SurfaceConsumers && !Request.SurfaceConsumers(Builder,Slot,Frame.Scene,Frame.Geometry,
						T,Camera,V,Depth,Views.LightSlots ? &Frame.Lights : nullptr,
						Views.LightSlots ? &Frame.LightGrids[I] : nullptr,S,Failure)) return false;
					if (Views.ScreenSpaceOcclusion.AnyEnabled() &&
						!OcclusionEvaluators[I]->Record(Builder,Slot,Camera,Depth,
							Views.LightSlots ? &Frame.Lights : nullptr,
							Views.LightSlots ? &Frame.LightGrids[I] : nullptr,S,
							Views.ScreenSpaceOcclusion,Request.InspectViews,
							Frame.ScreenSpaceOcclusions[I],Failure)) return false;
					if (Views.DirectLighting)
					{
						auto& Direct = Frame.DirectLights[I];
						const auto& Grid = Frame.LightGrids[I];
						const bool SummedDirect = Views.PbrMaterial.Enabled
							? DirectEvaluators[I]->RecordWithMaterial(Builder,Slot,Camera,Depth,Frame.Lights,Grid,S,
								&Frame.Materials[I],Views.PbrMaterial,Request.InspectViews,Direct,Failure)
							: DirectEvaluators[I]->Record(Builder,Slot,Camera,Depth,Frame.Lights,Grid,S,
								Request.InspectViews,Direct,Failure);
						if (!SummedDirect ||
							(Request.DirectConsumers && !Request.DirectConsumers(Builder,Slot,Frame.Scene,Frame.Geometry,
								T,Camera,V,Depth,Frame.Lights,Grid,S,Direct,Failure))) return false;
						if (Views.IndirectLighting)
						{
							auto& Indirect = Frame.IndirectLights[I];
							const bool Summed = Views.PbrMaterial.Enabled
								? IndirectEvaluators[I]->RecordWithMaterial(Builder,Slot,Camera,Depth,Frame.Lights,Grid,S,
									Direct,Frame.Sky,
									Views.ScreenSpaceOcclusion.AnyEnabled() ? &Frame.ScreenSpaceOcclusions[I] : nullptr,
									&Frame.Materials[I],Views.PbrMaterial,Request.InspectViews,Indirect,Failure)
								: (Views.ScreenSpaceOcclusion.AnyEnabled()
									? IndirectEvaluators[I]->RecordWithOcclusion(Builder,Slot,Camera,Depth,Frame.Lights,Grid,S,
										Direct,Frame.Sky,&Frame.ScreenSpaceOcclusions[I],Request.InspectViews,Indirect,Failure)
									: IndirectEvaluators[I]->Record(Builder,Slot,Camera,Depth,Frame.Lights,Grid,S,Direct,
										Frame.Sky,Request.InspectViews,Indirect,Failure));
							if (!Summed ||
								(Request.IndirectConsumers && !Request.IndirectConsumers(Builder,Slot,Frame.Scene,
									Frame.Geometry,T,Camera,V,Depth,Frame.Lights,Grid,S,Direct,Indirect,Failure)))
								return false;
						}
					}
					if (Views.ScreenSpaceReflections.AnyEnabled())
					{
						GpuScene::FView PreviousCamera{};
						bool HasPreviousCamera = false;
						if (const auto It = ReflectionPrevious.find(Camera.View); It != ReflectionPrevious.end() &&
							It->second.Width==Camera.Width && It->second.Height==Camera.Height)
						{
							PreviousCamera = It->second;
							HasPreviousCamera = true;
						}
						GpuScene::FScreenSpaceReflectionsDesc Desc = ReflectionDesc(Request.Sky);
						Desc.Ssr.FrameIndex = static_cast<U32>(Frame.Frame);
						Desc.Ssgi.FrameIndex = static_cast<U32>(Frame.Frame);
						// Link the Wave 2M compact Material GBuffer of this same
						// view into 2A's material contract. The packed flag keeps
						// the legacy eight-float ABI untouched for every caller
						// that leaves PbrMaterial disabled.
						if (Views.PbrMaterial.Enabled && I < Frame.Materials.size())
						{
							Desc.Material.MaterialBuffer = Frame.Materials[I].GBuffer;
							Desc.Material.MaterialBufferValid = true;
							Desc.Material.PackedMaterialGBuffer = true;
						}
						if (std::ranges::find(Request.CameraCuts,Camera.View) != Request.CameraCuts.end())
						{
							Desc.Ssr.ResetHistory = true;
							Desc.Ssgi.ResetHistory = true;
						}
						if (!ReflectionEvaluators[I]->Record(Builder,Slot,Camera,PreviousCamera,
							HasPreviousCamera,Depth,S,Frame.DirectLights[I].Pixels,Desc,Request.InspectViews,
							Frame.ScreenSpaceReflections[I],Failure)) return false;
					}
					// Atmosphere, translucency and TSR consume the exported HDR
					// colour after the reflection composite, so that colour
					// already carries Direct + Indirect + SSR + SSGI. The sky IBL
					// was refreshed by the pass recorded before the view loop.
					if (Views.IndirectLighting)
					{
						const auto& Indirect = Frame.IndirectLights[I];
						if (Views.SkyAtmosphere || Views.VolumetricFog)
						{
							FRDGTextureHandle Color{}, ExportDepth{};
							if (!RecordAtmosphere(Builder,Slot,Camera,OutputCamera,Depth,Indirect,Request,Frame,I,
								Color,ExportDepth)) return false;
							if (Views.ForwardTranslucent && Request.TranslucentInput)
							{
								FRDGTextureHandle OutColor{};
								if (!RecordTranslucent(Builder,Slot,Camera,Request,Frame,I,
									Color,ExportDepth,OutColor)) return false;
								Color = OutColor;
							}
							if (Views.TemporalAA && !RecordTaa(Builder,Slot,Camera,OutputCamera,Depth,Indirect,
								Request,Frame,I,Color,ExportDepth)) return false;
						}
						else if (Views.TemporalAA || (Views.ForwardTranslucent && Request.TranslucentInput))
						{
							FRDGTextureHandle Color{}, ExportDepth{};
							if (!RecordFrameExport(Builder,Camera,Depth,Indirect,Request,Frame,I,
								Color,ExportDepth)) return false;
							if (Views.ForwardTranslucent && Request.TranslucentInput)
							{
								FRDGTextureHandle OutColor{};
								if (!RecordTranslucent(Builder,Slot,Camera,Request,Frame,I,
									Color,ExportDepth,OutColor)) return false;
								Color = OutColor;
							}
							if (Views.TemporalAA && !RecordTaa(Builder,Slot,Camera,OutputCamera,Depth,Indirect,
								Request,Frame,I,Color,ExportDepth)) return false;
						}
					}
				}
			}
		}
		return !Request.Consumers || Request.Consumers(Builder,Slot,Frame.Scene,Frame.Geometry,T,Failure);
	};
	if (!TextureDevice) return Use(Graph,{});
	TextureGpu::FTexturePasses Passes;
	if (Request.Inspect || Request.Consumers || Views.MaxViews) Passes = Use;
	const auto TextureView = Views.MaxViews ? Frame.ViewIds.front() : Request.View;
	return TextureDevice->Record(Graph,Slot,TextureStream.Changes(),{},false,
		Frame.Texture,Failure,TextureView,Passes);
}

bool FRenderScenePipeline::RecordTaa(IRDGBuilder& Graph, std::size_t Slot, const GpuScene::FView& Camera,
	const GpuScene::FView& OutputCamera, const GpuScene::FDepthFrame& Depth,
	const GpuScene::FIndirectFrame& Indirect, const FSceneRequest& Request,
	FSceneSubmission& Frame, std::size_t ViewIndex, FRDGTextureHandle ExportedColor, FRDGTextureHandle ExportedDepth)
{
	if (!FrameExport || !MotionVectorExport || !PostProcess)
	{
		Failure = "Temporal AA resources are not initialized";
		return false;
	}
	(void)Indirect; // the exported colour already carries the indirect composite
	if (ViewIndex>=Frame.TaaViews.size() || ViewIndex>=Frame.Vertices.size())
	{
		Failure = "Temporal AA view publication is not prepared";
		return false;
	}
	// Snapshot the post-process module's temporal state BEFORE the pass is
	// recorded: a rejected graph rolls this transaction back instead of
	// leaking the frame into the next history lookup.
	PostProcess->TrackFrame(Graph,Slot);
	// `bLowRes` = the caller rendered the internal evidence at a smaller extent than the output. The
	// temporal history and the LDR output are always the full output extent; only the scene colour,
	// depth and velocity handed to the resolve are the low-resolution images.
	const bool bLowRes = Camera.Width != OutputCamera.Width || Camera.Height != OutputCamera.Height;
	FRHITextureDesc LdrDesc;
	LdrDesc.Width = OutputCamera.Width;
	LdrDesc.Height = OutputCamera.Height;
	LdrDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	LdrDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
	LdrDesc.DebugName = "Scene.Taa.Ldr";
	FRHITextureDesc VelocityDesc;
	VelocityDesc.Width = Camera.Width;
	VelocityDesc.Height = Camera.Height;
	VelocityDesc.Format = ERHIFormat::R16G16_SFloat;
	VelocityDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	VelocityDesc.DebugName = "Scene.Taa.Velocity";
	const FRDGTextureHandle HdrColor = ExportedColor;
	const FRDGTextureHandle DepthTexture = ExportedDepth;
	if (!HdrColor.IsValid() || !DepthTexture.IsValid())
	{
		Failure = "Temporal AA requires the exported colour and depth targets";
		return false;
	}
	const auto LdrColor = Graph.CreateTransientTexture(LdrDesc);
	const auto VelocityTexture = Graph.CreateTransientTexture(VelocityDesc);
	if (!LdrColor.IsValid() || !VelocityTexture.IsValid())
	{
		Failure = "Temporal AA transient texture budget exhausted";
		return false;
	}
	FMat4 Rotation, Projection;
	if (!Camera.Matrices(Rotation,Projection))
	{
		Failure = "Temporal AA camera is degenerate";
		return false;
	}
	// The raster path consumes the camera's Position + Rotation; the history
	// reprojection consumes the UNJITTERED Projection * View (FView::Matrices
	// keeps Rotation translation-free, so LookAt(Position, Target) adds it).
	const FMat4 ViewProj = Projection*FMat4::LookAt(Camera.Position,Camera.Target,FVec3{0.0f,1.0f,0.0f});
	FMat4 CurrInvViewProj;
	CurrInvViewProj = PostProcessInvertMatrix(ViewProj);
	const auto Previous = TaaPrevious.find(Camera.View);
	const bool Stored = Previous!=TaaPrevious.end() && Previous->second.bValid;
	const bool Cut = std::ranges::find(Request.CameraCuts,Camera.View)!=Request.CameraCuts.end();
	const bool Reset = Request.ResetTaaHistory || Cut || !Stored ||
		Previous->second.Width!=OutputCamera.Width || Previous->second.Height!=OutputCamera.Height ||
		Previous->second.InternalWidth!=Camera.Width || Previous->second.InternalHeight!=Camera.Height;
	const FMat4 PrevViewProj = Stored ? Previous->second.ViewProj : ViewProj;
	const FVec2 PrevJitter = Stored ? Previous->second.JitterPixels : Camera.JitterPixels;
	// Publish this frame's pair only through the submission; Submit commits it
	// after the receipt is accepted, so a rejected frame cannot advance it.
	auto& TaaPublication = Frame.TaaViews[ViewIndex];
	TaaPublication.ViewProj = ViewProj;
	TaaPublication.JitterPixels = Camera.JitterPixels;
	TaaPublication.Width = OutputCamera.Width;
	TaaPublication.Height = OutputCamera.Height;
	TaaPublication.InternalWidth = Camera.Width;
	TaaPublication.InternalHeight = Camera.Height;
	TaaPublication.bValid = true;
	// Per-pixel screen velocity for the resolve in this same graph. The
	// visibility buffer and the scene table publish the winning instance of
	// every pixel, so covered pixels carry their exact world-space motion and
	// the far plane carries the camera's. A cut frame publishes zero.
	GpuScene::FMotionVectorCamera MotionCamera;
	MotionCamera.CurrInvViewProj = CurrInvViewProj;
	MotionCamera.PrevViewProj = PrevViewProj;
	MotionCamera.JitterPixels = Camera.JitterPixels;
	MotionCamera.bCameraCut = Reset;
	if (!MotionVectorExport->Record(Graph,Camera,Frame.Scene,Frame.Vertices[ViewIndex],Depth,
			MotionCamera,VelocityTexture,Failure))
		return false;
	const FTaaCaptureFn Capture = Request.TaaCapture;
	const std::uint32_t Width = OutputCamera.Width, Height = OutputCamera.Height, View = Camera.View;
	const std::uint32_t InternalWidth = Camera.Width, InternalHeight = Camera.Height;
	IRHI* const Device = &Rhi;
	IPostProcessService* const Service = PostProcess;
	if (!Graph.AddPass("PostProcess.Taa",[=](IRDGPassBuilder& B)->FRDGExecuteFn
		{
			B.ReadTexture(HdrColor,ERHITextureState::ShaderRead);
			B.ReadTexture(DepthTexture,ERHITextureState::ShaderRead);
			B.ReadTexture(VelocityTexture,ERHITextureState::ShaderRead);
			B.WriteTexture(LdrColor,ERHITextureState::ColorAttachment);
			return [=](const FRDGPassContext& C)
			{
				FPostProcessFrameDesc Desc{};
				Desc.SceneColor = C.GetRHITexture(HdrColor);
				if (bLowRes)
				{
					// True low-resolution input: `HdrColor` is the internal-extent scene colour, the
					// depth / velocity are the internal-extent buffers, and the output extent is the
					// (full-size) `LdrColor`. TSR reconstructs the full extent from these three.
					Desc.TsrInternalColor = C.GetRHITexture(HdrColor);
					Desc.TsrInternalWidth = InternalWidth;
					Desc.TsrInternalHeight = InternalHeight;
				}
				Desc.DepthTexture = C.GetRHITexture(DepthTexture);
				Desc.VelocityTexture = C.GetRHITexture(VelocityTexture);
				Desc.LdrColor = C.GetRHITexture(LdrColor);
				Desc.LdrFormat = ERHIFormat::R8G8B8A8_UNorm;
				Desc.Width = Width;
				Desc.Height = Height;
				Desc.CurrInvViewProj = CurrInvViewProj;
				Desc.PrevViewProj = PrevViewProj;
				Desc.JitterPixels = Camera.JitterPixels;
				Desc.PrevJitterPixels = PrevJitter;
				Desc.bResetTaaHistory = Reset;
				Desc.HistoryViewId = View;
				if (!Service->RecordPostProcess(*Device,C.CommandList,Desc))
				{
					C.CommandList.FailRecording();
					return;
				}
				if (Capture)
				{
					// The observation is the FULL-resolution resolved colour (the TSR history when
					// TSR owns the resolve, the TAA history otherwise) plus the full-resolution LDR.
					const FRHITextureHandle TaaColor =
						(Service->GetParams().AntiAliasingType == EAntiAliasingType::Tsr)
						? Service->GetTsrColorTexture() : Service->GetTaaColorTexture();
					const FTaaCapture Observation{View,Width,Height,TaaColor,C.GetRHITexture(LdrColor)};
					if (!TaaColor.IsValid() || !Capture(C.CommandList,Observation))
						C.CommandList.FailRecording();
				}
			};
		}).IsValid())
	{
		Failure = "Temporal AA post-process pass recording failed";
		return false;
	}
	return true;
}

bool FRenderScenePipeline::RecordFrameExport(IRDGBuilder& Graph, const GpuScene::FView& Camera,
	const GpuScene::FDepthFrame& Depth, const GpuScene::FIndirectFrame& Indirect,
	const FSceneRequest&, FSceneSubmission& Frame, std::size_t ViewIndex, FRDGTextureHandle& OutColor,
	FRDGTextureHandle& OutDepth)
{
	if (!FrameExport)
	{
		Failure = "Frame export resources are not initialized";
		return false;
	}
	FRHITextureDesc ColorDesc;
	ColorDesc.Width = Camera.Width;
	ColorDesc.Height = Camera.Height;
	ColorDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	ColorDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "Scene.Taa.HdrColor";
	FRHITextureDesc DepthDesc;
	DepthDesc.Width = Camera.Width;
	DepthDesc.Height = Camera.Height;
	DepthDesc.Format = ERHIFormat::R32_SFloat;
	DepthDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "Scene.Taa.Depth";
	const auto Color = Graph.CreateTransientTexture(ColorDesc);
	const auto DepthTexture = Graph.CreateTransientTexture(DepthDesc);
	if (!Color.IsValid() || !DepthTexture.IsValid())
	{
		Failure = "Frame export transient texture budget exhausted";
		return false;
	}
	const auto Reflection = FrameReflection(Frame,ViewIndex);
	const bool Ok = Reflection.AnyEnabled()
		? FrameExport->RecordWithReflection(Graph,Camera,Depth,Indirect,Reflection,Color,DepthTexture,
			Views.ExposureScale,Failure)
		: FrameExport->Record(Graph,Camera,Depth,Indirect,Color,DepthTexture,Views.ExposureScale,Failure);
	if (!Ok) return false;
	OutColor = Color;
	OutDepth = DepthTexture;
	return true;
}

bool FRenderScenePipeline::RecordTranslucent(IRDGBuilder& Graph, std::size_t Slot,
	const GpuScene::FView& Camera, const FSceneRequest& Request, FSceneSubmission& Frame,
	std::size_t ViewIndex, FRDGTextureHandle ColorIn, FRDGTextureHandle DepthIn,
	FRDGTextureHandle& OutColor)
{
	if (!Views.ForwardTranslucent || !Request.TranslucentInput || ViewIndex>=TranslucentPasses.size() ||
		ViewIndex>=Frame.TranslucentViews.size())
	{
		Failure = "Translucent view publication is not prepared";
		return false;
	}
	if (!ColorIn.IsValid() || !DepthIn.IsValid())
	{
		Failure = "Translucent pass requires an exported colour and depth";
		return false;
	}
	FRHITextureDesc ColorDesc;
	ColorDesc.Width = Camera.Width;
	ColorDesc.Height = Camera.Height;
	ColorDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	ColorDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::ColorAttachment
		| ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "Scene.Translucent.Color";
	const auto Color = Graph.CreateTransientTexture(ColorDesc);
	if (!Color.IsValid())
	{
		Failure = "Translucent transient texture budget exhausted";
		return false;
	}
	auto& Publication = Frame.TranslucentViews[ViewIndex];
	if (!TranslucentPasses[ViewIndex]->Record(Graph,Slot,Camera,ColorIn,DepthIn,Color,*Request.TranslucentInput,
		Publication,Failure))
		return false;
	OutColor = Color;
	return true;
}

bool FRenderScenePipeline::RecordAtmosphere(IRDGBuilder& Graph, std::size_t Slot,
	const GpuScene::FView& Camera, const GpuScene::FView& OutputCamera,
	const GpuScene::FDepthFrame& Depth,
	const GpuScene::FIndirectFrame& Indirect, const FSceneRequest& Request, FSceneSubmission& Frame,
	std::size_t ViewIndex, FRDGTextureHandle& OutColor, FRDGTextureHandle& OutDepth)
{
	if (!Atmosphere || !Atmosphere->IsInitialized() || !FrameExport)
	{
		Failure = "Atmosphere resources are not initialized";
		return false;
	}
	if (ViewIndex>=Frame.AtmosphereViews.size())
	{
		Failure = "Atmosphere view publication is not prepared";
		return false;
	}
	// Snapshot the module's LUT/Froxel/history state in this graph
	// transaction. A rejected frame rolls the snapshot back instead of
	// leaking into the next history lookup.
	Atmosphere->TrackFrame(Graph,Slot);
	FRHITextureDesc ColorDesc;
	ColorDesc.Width = Camera.Width;
	ColorDesc.Height = Camera.Height;
	ColorDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	ColorDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "Scene.Atmosphere.HdrColor";
	FRHITextureDesc DepthDesc;
	DepthDesc.Width = Camera.Width;
	DepthDesc.Height = Camera.Height;
	DepthDesc.Format = ERHIFormat::R32_SFloat;
	DepthDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "Scene.Atmosphere.Depth";
	FRHITextureDesc FogDesc;
	FogDesc.Width = Camera.Width;
	FogDesc.Height = Camera.Height;
	FogDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	FogDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	FogDesc.DebugName = "Scene.Atmosphere.FoggedHdr";
	const auto HdrColor = Graph.CreateTransientTexture(ColorDesc);
	const auto DepthTexture = Graph.CreateTransientTexture(DepthDesc);
	const auto FoggedHdr = Graph.CreateTransientTexture(FogDesc);
	if (!HdrColor.IsValid() || !DepthTexture.IsValid() || !FoggedHdr.IsValid())
	{
		Failure = "Atmosphere transient texture budget exhausted";
		return false;
	}
	(void)OutputCamera; // the TSR output extent is consumed by RecordTaa after translucency
	const auto Reflection = FrameReflection(Frame,ViewIndex);
	const bool Ok = Reflection.AnyEnabled()
		? FrameExport->RecordWithReflection(Graph,Camera,Depth,Indirect,Reflection,HdrColor,DepthTexture,
			Views.ExposureScale,Failure)
		: FrameExport->Record(Graph,Camera,Depth,Indirect,HdrColor,DepthTexture,Views.ExposureScale,Failure);
	if (!Ok)
		return false;

	FMat4 Rotation, Projection;
	if (!Camera.Matrices(Rotation,Projection))
	{
		Failure = "Atmosphere camera is degenerate";
		return false;
	}
	const FMat4 ViewProj = Projection*FMat4::LookAt(Camera.Position,Camera.Target,FVec3{0.0f,1.0f,0.0f});
	FAtmosphereFrameDesc Desc{};
	Desc.ViewProj = ViewProj;
	Desc.CameraPosition = Camera.Position;
	// `FView::Matrices` returns the translation-free LookAt rotation, whose
	// rows are `[right; up; back]`.
	Desc.CameraRight = FVec3{ Rotation.At(0,0), Rotation.At(1,0), Rotation.At(2,0) };
	Desc.CameraUp = FVec3{ Rotation.At(0,1), Rotation.At(1,1), Rotation.At(2,1) };
	Desc.CameraForward = FVec3{ -Rotation.At(0,2), -Rotation.At(1,2), -Rotation.At(2,2) };
	const float Aspect = static_cast<float>(Camera.Width)/static_cast<float>(Camera.Height);
	const float TanHalfY = std::tan((std::max)(Camera.FovYRadians,1.0e-3f)*0.5f);
	Desc.TanHalfFovY = TanHalfY;
	Desc.TanHalfFovX = TanHalfY*Aspect;
	Desc.NearZ = Camera.NearZ;
	Desc.FarZ = Camera.FarZ;
	Desc.ViewportWidth = Camera.Width;
	Desc.ViewportHeight = Camera.Height;
	const FVec3 Sun = (Views.AtmosphereParams.SunDirection.LengthSq() > 1.0e-8f)
		? Views.AtmosphereParams.SunDirection.Normalized() : FVec3{ 0.0f, 1.0f, 0.0f };
	Desc.SunDirection = Sun;
	Desc.SunIlluminance = Views.AtmosphereParams.SunIlluminance;
	Desc.Fog = Views.HeightFog;
	Desc.Fog.SunDirection = Sun;
	Desc.MieAnisotropyG = Views.AtmosphereParams.MieAnisotropyG;
	const auto Previous = AtmospherePrevious.find(Camera.View);
	const bool Stored = Previous!=AtmospherePrevious.end() && Previous->second.bValid;
	const bool Cut = std::ranges::find(Request.CameraCuts,Camera.View)!=Request.CameraCuts.end();
	const bool Reset = Request.ResetVolumetricFogHistory || Cut || !Stored ||
		Previous->second.Width!=Camera.Width || Previous->second.Height!=Camera.Height
		|| !AtmosphereHistoryValid;
	Desc.PrevViewProj = Stored ? Previous->second.ViewProj : ViewProj;
	Desc.FrameIndex = Stored ? Previous->second.FrameIndex+1u : 0u;
	// The Froxel history is one volume per module, so it can only be
	// reprojected safely when this frame carries a single camera. Multi-view
	// submissions take the current frame (no cross-view contamination).
	Desc.bEnableTemporalReprojection = Views.VolumetricFog && Views.VolumetricFogTemporal
		&& Frame.ViewIds.size()==1u;
	Desc.bResetVolumetricFogHistory = Reset;

	// The frame's local lights: the volume carries at most 64. Convert the
	// active GpuScene light table (nearest-first as published) into the
	// atmosphere descriptor; directional and environment rows are not local
	// sources. The shared vector keeps the span alive until the pass runs.
	const auto LocalLights = std::make_shared<std::vector<FAtmosphereLocalLightDesc>>();
	const std::span<const GpuScene::FLight> ActiveLights = Request.Lights
		? *Request.Lights : LightCatalog.Defaults();
	LocalLights->reserve((std::min)(ActiveLights.size(),
		static_cast<std::size_t>(KAtmosphereMaxLocalLights)));
	for (const GpuScene::FLight& Light : ActiveLights)
	{
		if (LocalLights->size() >= static_cast<std::size_t>(KAtmosphereMaxLocalLights)) break;
		if (Light.LightType!=1u && Light.LightType!=2u) continue;
		FAtmosphereLocalLightDesc Converted{};
		Converted.Position = Light.Position;
		Converted.Radius = (std::max)(Light.Radius,0.01f);
		// The authored intensity is in its UE unit; the atmosphere's local
		// light carries radiance. `AtmosphereLumensToPointRadiance` is the
		// engine's one calibration for those four punctual units (a punctual
		// `Lux` is the importer's `Unitless` fallback, exactly as the direct
		// light path does). `VolumetricScatteringIntensity` is this light's own
		// share of the Froxel medium.
		const EAtmosphereLightUnitType Unit = (Light.IntensityUnit <= 3u)
			? static_cast<EAtmosphereLightUnitType>(Light.IntensityUnit)
			: EAtmosphereLightUnitType::Unitless;
		Converted.Color = Light.Color;
		Converted.Intensity = AtmosphereLumensToPointRadiance(Light.Intensity, Unit)
			* (std::max)(Light.VolumetricScatteringIntensity, 0.0f);
		Converted.bSpotLight = Light.LightType==2u;
		if (Converted.bSpotLight)
		{
			const FVec3 Direction = Light.Direction.Normalized();
			Converted.Direction = (Direction.LengthSq() > 1.0e-8f) ? Direction : FVec3{ 0.0f, -1.0f, 0.0f };
			Converted.OuterConeAngleRad = (std::max)(Light.OuterConeDegrees,0.0f)*(KPi/180.0f);
			Converted.InnerConeAngleRad = (std::min)((std::max)(Light.InnerConeDegrees,0.0f)*(KPi/180.0f),
				Converted.OuterConeAngleRad);
		}
		Converted.ProjectionWeight = 1.0f;
		LocalLights->push_back(Converted);
	}
	Desc.LocalLights = std::span<const FAtmosphereLocalLightDesc>(LocalLights->data(),LocalLights->size());

	auto& Publication = Frame.AtmosphereViews[ViewIndex];
	Publication.ViewProj = ViewProj;
	Publication.Width = Camera.Width;
	Publication.Height = Camera.Height;
	Publication.FrameIndex = Desc.FrameIndex;
	Publication.bValid = true;

	const bool bSky = Views.SkyAtmosphere;
	const bool bFog = Views.VolumetricFog;
	const bool bIbl = Views.AtmosphereIbl.bEnable;
	const FAtmosphereCaptureFn Capture = Request.AtmosphereCapture;
	const std::uint32_t Width = Camera.Width, Height = Camera.Height, View = Camera.View;
	IRHI* const Device = &Rhi;
	IAtmosphereService* const Service = Atmosphere;
	if (!Graph.AddPass("Atmosphere.Compose",[=](IRDGPassBuilder& B)->FRDGExecuteFn
		{
			(void)LocalLights; // hold the light table alive across the graph's setup/execute split
			B.ReadTexture(HdrColor,ERHITextureState::ShaderRead);
			B.ReadTexture(DepthTexture,ERHITextureState::ShaderRead);
			B.WriteTexture(FoggedHdr,ERHITextureState::ColorAttachment);
			return [=](const FRDGPassContext& C)
			{
				(void)LocalLights;
				// The LUTs and the sky IBL were refreshed by the earlier
				// Atmosphere.Ibl pass when the IBL is enabled. Without IBL this
				// compose pass keeps the original one-pass LUT bake.
				if ((bSky || bFog) && !bIbl)
				{
					if (!Service->UpdatePrecomputedLuts(*Device,C.CommandList))
					{
						C.CommandList.FailRecording();
						return;
					}
				}
				if (bSky && !Service->RenderAerialPerspectiveVolume(Desc,*Device,C.CommandList))
				{
					C.CommandList.FailRecording();
					return;
				}
				if (bFog && !Service->RenderFroxelVolume(Desc,*Device,C.CommandList))
				{
					C.CommandList.FailRecording();
					return;
				}
				FAtmosphereFogPassDesc FogDesc{};
				FogDesc.Frame = Desc;
				FogDesc.SceneColor = C.GetRHITexture(HdrColor);
				FogDesc.DepthTexture = C.GetRHITexture(DepthTexture);
				FogDesc.ColorTarget = C.GetRHITexture(FoggedHdr);
				FogDesc.ColorFormat = ERHIFormat::R16G16B16A16_SFloat;
				FogDesc.bCompositeSkyOnFarDepth = bSky;
				FogDesc.bApplyAerialPerspective = bSky;
				if (!Service->RecordApplyFog(*Device,C.CommandList,FogDesc))
				{
					C.CommandList.FailRecording();
					return;
				}
				if (Capture)
				{
					const FRHITextureHandle Color = C.GetRHITexture(FoggedHdr);
					const FRHITextureHandle DepthHandle = C.GetRHITexture(DepthTexture);
					const FAtmosphereCapture Observation{View,Width,Height,Color,DepthHandle};
					if (!Color.IsValid() || !Capture(C.CommandList,Observation))
						C.CommandList.FailRecording();
				}
			};
		}).IsValid())
	{
		Failure = "Atmosphere pass recording failed";
		return false;
	}
	OutColor = FoggedHdr;
	OutDepth = DepthTexture;
	return true;
}

GpuScene::FScreenSpaceReflectionsDesc FRenderScenePipeline::ReflectionDesc(
	const std::optional<GpuScene::FSkySource>& Sky) const
{
	GpuScene::FScreenSpaceReflectionsDesc Desc = Views.ScreenSpaceReflections;
	if (Views.AtmosphereIbl.bEnable && Atmosphere)
	{
		// The capture already applies the IBL intensity exactly once, so the
		// reflection consumer keeps its own multiplier neutral.
		Desc.Ibl.SkyShBuffer = Atmosphere->GetSkyIrradianceShBuffer();
		Desc.Ibl.SpecularCubemap = Atmosphere->GetSpecularPrefilterCubemap();
		Desc.Ibl.BrdfLut = Atmosphere->GetBrdfLut();
		Desc.Ibl.SpecularMipCount = Atmosphere->GetSpecularPrefilterMipCount();
		Desc.Ibl.Intensity = 1.0f;
	}
	else if (!Desc.Ibl.SkyShBuffer.IsValid() && !Desc.Ibl.SpecularCubemap.IsValid() &&
		!Desc.Ibl.BrdfLut.IsValid() && !Desc.Ibl.AnalyticSky.Present)
	{
		// No caller-provided IBL: the pipeline's automatic sky fallback.
		Desc.Ibl.AnalyticSky = Sky ? *Sky : DeploymentSky;
	}
	return Desc;
}

bool FRenderScenePipeline::RecordAtmosphereIbl(IRDGBuilder& Graph, std::size_t Slot)
{
	if (!Atmosphere || !Atmosphere->IsInitialized())
	{
		Failure = "Atmosphere IBL resources are not initialized";
		return false;
	}
	// Same transaction as Atmosphere.Compose: a rejected graph restores the
	// module's LUT / IBL state instead of leaking this frame into the next.
	Atmosphere->TrackFrame(Graph,Slot);
	IRHI* const Device = &Rhi;
	IAtmosphereService* const Service = Atmosphere;
	if (!Graph.AddPass("Atmosphere.Ibl",[=](IRDGPassBuilder&)->FRDGExecuteFn
		{
			return [=](const FRDGPassContext& C)
			{
				if (!Service->UpdatePrecomputedLuts(*Device,C.CommandList) ||
					!Service->UpdateSkyIbl(*Device,C.CommandList))
					C.CommandList.FailRecording();
			};
		}).IsValid())
	{
		Failure = "Atmosphere IBL pass recording failed";
		return false;
	}
	return true;
}

GpuScene::FFrameExportReflection FRenderScenePipeline::FrameReflection(
	const FSceneSubmission& Frame, std::size_t ViewIndex) const
{
	GpuScene::FFrameExportReflection Out;
	if (!Views.PbrMaterial.Enabled || !Views.ScreenSpaceReflections.AnyEnabled() ||
		ViewIndex>=Frame.ScreenSpaceReflections.size() || ViewIndex>=Frame.Materials.size()) return Out;
	const auto& Reflection = Frame.ScreenSpaceReflections[ViewIndex];
	const auto& Material = Frame.Materials[ViewIndex];
	// Only the real Wave 2M publication can feed the packed codec; a legacy
	// eight-float buffer or a disabled material leaves the export untouched.
	if (!Reflection.Desc.Material.MaterialBufferValid || !Reflection.Desc.Material.PackedMaterialGBuffer ||
		!Material.GBuffer.IsValid() || (!Reflection.Desc.Ssr.Enabled && !Reflection.Desc.Ssgi.Enabled))
		return Out;
	Out.SsrPixels = Reflection.SsrPixels;
	Out.SsgiPixels = Reflection.SsgiPixels;
	Out.MaterialGBuffer = Material.GBuffer;
	Out.SsrEnabled = Reflection.Desc.Ssr.Enabled;
	Out.SsgiEnabled = Reflection.Desc.Ssgi.Enabled;
	Out.PackedMaterial = true;
	return Out;
}

void FRenderScenePipeline::SetupPasses(IRDGBuilder& Graph, const FFrameAdvance& Adv)
{
	Recorded = Current && Current->Frame == Adv.Frame && Input && Record(Graph,Adv.Slot,*Input,*Current);
	if (!Recorded) Graph.FailFrame();
}

ESceneSubmissionType FRenderScenePipeline::Submit(const FSceneRequest& Request,
	FSceneSubmission& Out, std::string& Error)
{
	using E = ESceneSubmissionType;
	Error.clear();
	const auto Fail = [&Error](const char* Reason)
	{
		if (Error.empty()) Error = Reason;
		return E::Failed;
	};
	if (!Registered || Current || Rhi.GetDeviceGeneration()!=Generation ||
		!Rhi.PollFrameEpochs() || Tasks.Frame()==UINT64_MAX) return Fail("Invalid scene frame");
	auto* Plans = GetRenderGraphPlan();
	if (!Plans) return Fail("Render graph planning service missing");
	if (Factories.size()!=Views.MaxViews || bool(LightDevice)!=(Views.LightSlots!=0))
		return Fail("Incomplete view configuration");
	if ((Request.Lights || Request.LightConsumers) && !Views.LightSlots) return Fail("Light scene is disabled");
	if (Request.Lights)
		for (const auto& L : *Request.Lights)
			if (LightCatalog.Name(L.Id).empty()) return Fail("Unregistered scene light identifier");
	if (Request.DepthConsumers && !Views.MaxPixels) return Fail("Depth consumers require rasterized views");
	if (Request.SurfaceConsumers && !Views.SurfaceResolve) return Fail("Surface resolve is disabled");
	if (Request.DirectConsumers && !Views.DirectLighting) return Fail("Direct lighting is disabled");
	if ((Request.Sky || Request.IndirectConsumers) && !Views.IndirectLighting)
		return Fail("Indirect lighting is disabled");
	if (Request.Sky && Request.Sky->Revision) return Fail("Sky revisions are assigned at submission");
	if (Request.SurfaceFirstPixel && (!Request.InspectViews || !Views.SurfaceSamples))
		return Fail("Surface range requires inspection samples");
	if (!Request.CameraCuts.empty() && !Views.Occlusion) return Fail("Camera cuts require temporal occlusion");
	Out = {};
	if (Views.MaxViews)
	{
		if (Request.Cameras.empty() || Request.Cameras.size()>Views.MaxViews || !Request.Demands.empty() ||
			Request.Inspect || (Request.InspectViews && !Views.AllowInspection))
			return Fail("Views require cameras and device-owned geometry feedback");
		std::set<U32> Seen;
		for (const auto& Camera : Request.Cameras)
		{
			if (!Camera.View || !Seen.insert(Camera.View).second) return Fail("Invalid or duplicate view identifier");
			if (Views.MaxPixels)
			{
				const FPostProcessExtent Internal = ResolveInternalExtent(Views, Camera);
				if (!Camera.Width || !Camera.Height ||
					U64(Camera.Width)*Camera.Height>Views.MaxPixels ||
					U64(Internal.Width)*Internal.Height>Views.MaxPixels)
					return Fail("Invalid raster extent or pixel budget exceeded");
			}
			Out.ViewIds.push_back(Camera.View);
		}
		Out.Vertices.resize(Out.ViewIds.size());
		for (const auto View : Request.CameraCuts)
			if (!Seen.erase(View)) return Fail("Unknown or duplicate camera cut");
		if (Views.MaxPixels) RouteDepths(Out);
		if (Views.LightSlots) Out.LightGrids.resize(Out.ViewIds.size());
		if (Views.SurfaceResolve) Out.Surfaces.resize(Out.ViewIds.size());
		if (Views.PbrMaterial.Enabled) Out.Materials.resize(Out.ViewIds.size());
		if (Views.DirectLighting) Out.DirectLights.resize(Out.ViewIds.size());
		if (Views.IndirectLighting)
		{
			Out.IndirectLights.resize(Out.ViewIds.size());
			Out.Sky = Request.Sky.value_or(DeploymentSky);
			Out.Sky.Revision = SubmittedSky.Revision;
			if (!Out.Sky.Revision || Out.Sky!=SubmittedSky)
			{
				if (Out.Sky.Revision==UINT64_MAX) return Fail("Sky revision exhausted");
				++Out.Sky.Revision;
			}
		}
		if (Views.ScreenSpaceOcclusion.AnyEnabled())
			Out.ScreenSpaceOcclusions.resize(Out.ViewIds.size());
		if (Views.ScreenSpaceReflections.AnyEnabled())
			Out.ScreenSpaceReflections.resize(Out.ViewIds.size());
		if (Views.TemporalAA) Out.TaaViews.resize(Out.ViewIds.size());
		if (Views.SkyAtmosphere || Views.VolumetricFog) Out.AtmosphereViews.resize(Out.ViewIds.size());
		if (Views.ForwardTranslucent) Out.TranslucentViews.resize(Out.ViewIds.size());
		Out.AdditionalConsumers = Request.ViewConsumers || Request.DepthConsumers || Request.LightConsumers ||
			Request.SurfaceConsumers || Request.DirectConsumers || Request.IndirectConsumers || Request.Consumers;
		Out.Batch = Flow.Next();
	}
	else if (!Request.Cameras.empty() || Request.ViewConsumers || Request.InspectViews)
		return Fail("Scene views are not enabled");
	Out.Frame = Tasks.Frame()+1;
	Out.CompletedBefore = Rhi.GetCompletedFrameEpoch();
	Out.Inspect = Request.Inspect;
	FRenderSceneRead Read(*GetSceneMirror(),Out.Frame);
	if (!Read || !Published->Prepare(Out.Delta,Error)) return Fail("Unpublished scene");
	// Match Geometry/Texture Record and Scene Record + Inspect. Rejected
	// submissions leave all three snapshots at the previous epoch. Changes
	// that deduplicate during scene publication need no actual scatter.
	const bool Bootstrap = !LastEpoch;
	const bool Scatter = Out.Delta.Batch.Rebuild || !Out.Delta.Batch.Changes.empty();
	const bool AtmospherePasses = Views.SkyAtmosphere || Views.VolumetricFog;
	// One shared FrameExport writes the HDR colour + depth (two targets, one
	// pass); the atmosphere consumes them into one extra target and pass, and
	// TAA adds its LDR target, velocity target (via MotionVectorPlan), and pass.
	const std::uint64_t ExportTextures = 2u + (AtmospherePasses ? 1u : 0u) + (Views.TemporalAA ? 2u : 0u);
	const std::uint64_t ExportPasses = (AtmospherePasses ? 1u : 0u) + (Views.TemporalAA ? 1u : 0u);
	Out.Planned = GeometryGpu::ResidencyPlan(Bootstrap);
	if ((TextureDevice && !AccumulateScenePlan(Out.Planned,TextureGpu::ResidencyPlan(Bootstrap))) ||
		!AccumulateScenePlan(Out.Planned,GpuScene::ScenePlan(Bootstrap,Scatter,Request.Inspect)) ||
		!AccumulateScenePlan(Out.Planned,GpuScene::KVertexViewPlan,Out.Vertices.size()) ||
		(Views.LightSlots && (!AccumulateScenePlan(Out.Planned,GpuScene::LightScenePlan(Views.LightSlots)) ||
			!AccumulateScenePlan(Out.Planned,GpuScene::LightGridPlan(),Out.LightGrids.size()))) ||
		!AccumulateScenePlan(Out.Planned,Views.PbrMaterial.Enabled
			? GpuScene::DirectMaterialPlan(Views.ShadowVisibility,Views.Vsm)
			: GpuScene::DirectPlan(Views.ShadowVisibility,Views.Vsm),Out.DirectLights.size()) ||
		(Views.PbrMaterial.Enabled &&
			!AccumulateScenePlan(Out.Planned,GpuScene::MaterialPlan(true),Out.Materials.size())) ||
		!AccumulateScenePlan(Out.Planned,GpuScene::IndirectPlan(),Out.IndirectLights.size()) ||
		(Views.ScreenSpaceOcclusion.AnyEnabled() &&
			!AccumulateScenePlan(Out.Planned,GpuScene::ScreenSpaceOcclusionPlan(Views.ScreenSpaceOcclusion),
				Out.ScreenSpaceOcclusions.size())) ||
		(Views.ScreenSpaceReflections.AnyEnabled() &&
			!AccumulateScenePlan(Out.Planned,
				GpuScene::ScreenSpaceReflectionsPlan(ReflectionDesc(Request.Sky)),
				Out.ScreenSpaceReflections.size())) ||
		(Views.AtmosphereIbl.bEnable &&
			!AccumulateScenePlan(Out.Planned,FRDGPlan{0,0,1},1)) ||
		((AtmospherePasses || Views.TemporalAA || Views.ForwardTranslucent) &&
			(!AccumulateScenePlan(Out.Planned,GpuScene::FrameExportPlan(),Out.IndirectLights.size()) ||
			 !AccumulateScenePlan(Out.Planned,FRDGPlan{0,ExportTextures,ExportPasses},
				Out.IndirectLights.size()))) ||
		(Views.ForwardTranslucent &&
			!AccumulateScenePlan(Out.Planned,GpuScene::TranslucentPlan(),Out.IndirectLights.size())) ||
		(Views.TemporalAA &&
			!AccumulateScenePlan(Out.Planned,GpuScene::MotionVectorPlan(),Out.IndirectLights.size())) ||
		!AccumulateScenePlan(Out.Planned,Request.ConsumerPlan))
		return Fail("Scene graph declaration count overflow");
	if (Views.MaxPixels)
		for (const auto& Camera : Request.Cameras)
		{
			// The raster / depth / surface passes run at the internal extent when TSR renders below
			// 100%, so their declaration counts are derived from that extent too.
			const FPostProcessExtent Internal = ResolveInternalExtent(Views, Camera);
			if (!AccumulateScenePlan(Out.Planned,GpuScene::DepthPlan(Internal.Width,Internal.Height,
				Views.Occlusion,Request.InspectViews,Views.RasterType,Views.Clusters)))
				return Fail("Depth graph declaration count overflow");
			if (Views.SurfaceResolve && !AccumulateScenePlan(Out.Planned,
				GpuScene::SurfacePlan(Internal.Width,Internal.Height,Views.ShadowVisibility,Request.InspectViews)))
				return Fail("Surface graph declaration count overflow");
		}
	if (!GeometryStream.Prepare(Generation,Out.CompletedBefore,Limits.Geometry.Batch,Error))
		return Fail("Geometry preparation failed");
	if (TextureDevice && !TextureStream.Prepare(Generation,Out.CompletedBefore,Limits.Texture.Batch,Error))
	{
		if (!GeometryStream.Submit({})) Error = "Geometry rollback failed";
		return Fail("Texture preparation failed");
	}

	Failure.clear();
	Recorded = false;
	const auto Adv = Tasks.Advance(Out.Frame);
	Current = &Out;
	Input = &Request;
	Plans->BuildPlannedFrame(Tasks,Adv,Out.Planned);
	const auto Task = Render.GetLastSubmitTaskHandle();
	if (Task.IsValid()) Tasks.Wait(Task);
	Input = nullptr;
	Current = nullptr;
	Out.Receipt = Render.GetLastFrameReceipt();
	if (Out.Receipt.Epoch) LastEpoch = Out.Receipt.Epoch;
	if (Request.ObserveTransfers)
		Request.ObserveTransfers(GeometryStream.Changes(),TextureStream.Changes(),Out.Receipt);
	// Notify both owners even if one rejects the receipt. The CPU cursor
	// tracks submitted work, independent of presentation and GPU completion.
	const bool Meshes = GeometryStream.Submit(Out.Receipt);
	const bool Images = !TextureDevice || TextureStream.Submit(Out.Receipt);
	const bool WorldAccepted = !Out.Receipt.Epoch || Published->Commit(Out.Delta);
	const bool DemandAccepted = !Views.MaxViews || Flow.Submit(Out.Batch,Out.Receipt,Out.Geometry.Snapshot,
		Out.Scene.Snapshot,Out.Texture.Snapshot,Out.ViewIds,Error);
	if (!Meshes || !Images || !WorldAccepted || !DemandAccepted) return Fail("Scene receipt mismatch");
	if (!Recorded || !Task.IsValid())
	{
		Error = Failure;
		return Fail("Scene graph failed");
	}
	if (!Out.Receipt.Epoch) return E::Rejected;
	if (Out.Receipt.DeviceGeneration!=Generation || Out.Receipt.Slot!=Adv.Slot)
		return Fail("Unexpected scene submission");
	if (Views.IndirectLighting) SubmittedSky = Out.Sky;
	if (Views.TemporalAA)
		for (std::size_t I=0; I<Out.ViewIds.size(); ++I)
			TaaPrevious[Out.ViewIds[I]] = Out.TaaViews[I];
	if (Views.SkyAtmosphere || Views.VolumetricFog)
	{
		for (std::size_t I=0; I<Out.ViewIds.size(); ++I)
			AtmospherePrevious[Out.ViewIds[I]] = Out.AtmosphereViews[I];
		AtmosphereHistoryValid = Views.VolumetricFog && Views.VolumetricFogTemporal
			&& Out.ViewIds.size()==1u;
	}
	if (Views.Occlusion)
	{
		PreviousViews.clear();
		for (std::size_t I=0; I<Out.Depths.size(); ++I)
		{
			const auto& D = Out.Depths[I];
			PreviousViews.emplace(D.View,FDepthBinding{Out.RasterLanes[I],D.Width,D.Height,Out.Scene.Session,D.Sequence});
		}
	}
	if (Views.ScreenSpaceReflections.AnyEnabled())
	{
		ReflectionPrevious.clear();
		for (std::size_t I=0; I<Request.Cameras.size(); ++I)
			ReflectionPrevious.emplace(Out.ViewIds[I],Request.Cameras[I]);
	}
	return E::Submitted;
}

bool FRenderScenePipeline::Consume(const FSceneSubmission& Frame, FSceneFeedback& Out, std::string& Error)
{
	if (!Registered || Current || !Frame.Receipt.Epoch || Frame.Receipt.DeviceGeneration!=Generation ||
		Rhi.GetDeviceGeneration()!=Generation || Rhi.GetCompletedFrameEpoch()<Frame.Receipt.Epoch ||
		!GeometryDevice->Ready(Frame.Geometry) || (TextureDevice && !TextureDevice->Ready(Frame.Texture)) ||
		(Frame.Inspect && !SceneDevice->Ready(Frame.Scene)))
	{
		Error = "Scene feedback not ready";
		return false;
	}
	if (Frame.Vertices.size()!=Frame.ViewIds.size() || Frame.Vertices.size()>Views.MaxViews ||
		Frame.Depths.size()!=(Views.MaxPixels?Frame.ViewIds.size():0) ||
		Frame.LightGrids.size()!=(Views.LightSlots?Frame.ViewIds.size():0) ||
		Frame.Surfaces.size()!=(Views.SurfaceResolve?Frame.ViewIds.size():0) ||
		Frame.DirectLights.size()!=(Views.DirectLighting?Frame.ViewIds.size():0) ||
		Frame.IndirectLights.size()!=(Views.IndirectLighting?Frame.ViewIds.size():0) ||
		Frame.ScreenSpaceOcclusions.size()!=(Views.ScreenSpaceOcclusion.AnyEnabled()?Frame.ViewIds.size():0) ||
		Frame.Materials.size()!=(Views.PbrMaterial.Enabled?Frame.ViewIds.size():0) ||
		Frame.ScreenSpaceReflections.size()!=(Views.ScreenSpaceReflections.AnyEnabled()?Frame.ViewIds.size():0) ||
		(Views.TemporalAA && Frame.TaaViews.size()!=Frame.ViewIds.size()) ||
		((Views.SkyAtmosphere || Views.VolumetricFog) && Frame.AtmosphereViews.size()!=Frame.ViewIds.size()) ||
		Frame.RasterLanes.size()!=Frame.Depths.size() ||
		(Views.MaxViews && Frame.Vertices.empty()))
	{
		Error = "Scene view set mismatch";
		return false;
	}
	for (std::size_t I=0; I<Frame.Vertices.size(); ++I)
		if (!Factories[I]->Ready(Frame.Vertices[I]) ||
			(Views.PbrMaterial.Enabled &&
				(Frame.Materials[I].Desc!=Views.PbrMaterial ||
				 !MaterialEvaluators[I]->Ready(Frame.Materials[I]) ||
				 !MaterialEvaluators[I]->Matches(Frame.Materials[I],Frame.Receipt))) ||
			(Views.ScreenSpaceOcclusion.AnyEnabled() &&
				(!OcclusionEvaluators[I]->Ready(Frame.ScreenSpaceOcclusions[I]) ||
				 !OcclusionEvaluators[I]->Matches(Frame.ScreenSpaceOcclusions[I],Frame.Receipt))) ||
			(Views.ScreenSpaceReflections.AnyEnabled() &&
				(!ReflectionEvaluators[I]->Ready(Frame.ScreenSpaceReflections[I]) ||
				 !ReflectionEvaluators[I]->Matches(Frame.ScreenSpaceReflections[I],Frame.Receipt))) ||
			(Views.IndirectLighting && (Frame.IndirectLights[I].Sky!=Frame.Sky ||
				!IndirectEvaluators[I]->Ready(Frame.IndirectLights[I]) ||
				!IndirectEvaluators[I]->Matches(Frame.IndirectLights[I],Frame.Receipt))) ||
			(Views.DirectLighting && (!DirectEvaluators[I]->Ready(Frame.DirectLights[I]) ||
				!DirectEvaluators[I]->Matches(Frame.DirectLights[I],Frame.Receipt))) ||
			(Views.SurfaceResolve && (!Resolvers[I]->Ready(Frame.Surfaces[I]) ||
				!Resolvers[I]->Matches(Frame.Surfaces[I],Frame.Receipt))) ||
			(Views.LightSlots && (!LightGrids[I]->Ready(Frame.LightGrids[I]) ||
				!LightGrids[I]->Matches(Frame.LightGrids[I],Frame.Receipt))) || (Views.MaxPixels &&
			(Frame.RasterLanes[I]>=Rasters.size() || !Rasters[Frame.RasterLanes[I]]->Ready(Frame.Depths[I]))))
		{
			Error = "Scene view feedback not ready";
			return false;
		}

	// Retire every lane even if one consumer reports a fault. An invalid
	// view must never turn into an apparent empty request on either stream.
	Error.clear();
	std::string Reason;
	const auto Check = [&](bool Valid)
	{
		if (!Valid && Error.empty()) Error = Reason.empty() ? "Scene feedback rejected" : Reason;
	};
	FSceneFeedback Feedback;
	Check(GeometryDevice->Consume(Frame.Geometry,Feedback.Geometry,Reason));
	if (TextureDevice) Check(TextureDevice->Consume(Frame.Texture,Feedback.Texture,Reason));
	if (Frame.Inspect) Check(SceneDevice->Consume(Frame.Scene,Feedback.Scene,Reason));
	Feedback.Vertices.resize(Frame.Vertices.size());
	for (std::size_t I=0; I<Frame.Vertices.size(); ++I)
		Check(Factories[I]->Consume(Frame.Vertices[I],Feedback.Vertices[I],Reason));
	Feedback.Depths.resize(Frame.Depths.size());
	for (std::size_t I=0; I<Frame.Depths.size(); ++I)
		Check(Rasters[Frame.RasterLanes[I]]->Consume(Frame.Depths[I],Feedback.Depths[I],Reason));
	Feedback.LightGrids.resize(Frame.LightGrids.size());
	for (std::size_t I=0; I<Frame.LightGrids.size(); ++I)
		Check(LightGrids[I]->Consume(Frame.LightGrids[I],Feedback.LightGrids[I],Reason));
	Feedback.Surfaces.resize(Frame.Surfaces.size());
	for (std::size_t I=0; I<Frame.Surfaces.size(); ++I)
		Check(Resolvers[I]->Consume(Frame.Surfaces[I],Feedback.Surfaces[I],Reason));
	Feedback.MaterialResults.resize(Frame.Materials.size());
	for (std::size_t I=0; I<Frame.Materials.size(); ++I)
		Check(MaterialEvaluators[I]->Consume(Frame.Materials[I],Feedback.MaterialResults[I],Reason));
	Feedback.DirectLights.resize(Frame.DirectLights.size());
	for (std::size_t I=0; I<Frame.DirectLights.size(); ++I)
		Check(DirectEvaluators[I]->Consume(Frame.DirectLights[I],Feedback.DirectLights[I],Reason));
	Feedback.IndirectLights.resize(Frame.IndirectLights.size());
	for (std::size_t I=0; I<Frame.IndirectLights.size(); ++I)
		Check(IndirectEvaluators[I]->Consume(Frame.IndirectLights[I],Feedback.IndirectLights[I],Reason));
	Feedback.ScreenSpaceOcclusions.resize(Frame.ScreenSpaceOcclusions.size());
	for (std::size_t I=0; I<Frame.ScreenSpaceOcclusions.size(); ++I)
		Check(OcclusionEvaluators[I]->Consume(Frame.ScreenSpaceOcclusions[I],
			Feedback.ScreenSpaceOcclusions[I],Reason));
	Feedback.ScreenSpaceReflections.resize(Frame.ScreenSpaceReflections.size());
	for (std::size_t I=0; I<Frame.ScreenSpaceReflections.size(); ++I)
		Check(ReflectionEvaluators[I]->Consume(Frame.ScreenSpaceReflections[I],
			Feedback.ScreenSpaceReflections[I],Reason));
	Out = std::move(Feedback);
	// No history changes during readback. Seal every lane against this
	// receipt before advancing streaming. Reject the entire set on failure.
	if (Views.Occlusion)
		for (std::size_t I=0; I<Frame.Depths.size(); ++I)
			if (!Rasters[Frame.RasterLanes[I]]->CanConfirm(Frame.Depths[I],Frame.Receipt) && Error.empty())
				Error = "Depth history confirmation mismatch";
	const bool Accepted = Error.empty() && (!Views.MaxViews || AcceptFeedback(Frame,Out,Error));
	if (Views.Occlusion)
		for (std::size_t I=0; I<Frame.Depths.size(); ++I)
			if (!Rasters[Frame.RasterLanes[I]]->Confirm(Frame.Depths[I],Frame.Receipt,Accepted) && Error.empty())
				Error = "Depth history retirement failed";
	return Accepted && Error.empty();
}

bool FRenderScenePipeline::AcceptFeedback(const FSceneSubmission& Frame, FSceneFeedback& Out, std::string& Error)
{
	if (Out.Texture.Snapshot!=Frame.Texture.Snapshot || Out.Texture.View!=Frame.Texture.View ||
		Out.Geometry.Snapshot!=Frame.Geometry.Snapshot)
	{
		Error = "View feedback snapshot mismatch";
		return false;
	}
	U64 Samples{}, Requests{}, Hits{}, SurfaceMisses{}, Misses{};
	// A main-view inspection frame samples vertices read-only. Those
	// samples do not enter the shared feedback stream, so they are not
	// part of the request balance.
	for (std::size_t I=0; I<Out.Vertices.size(); ++I)
		if (!(Frame.Vertices[I].Inspect && Frame.Vertices[I].Recording))
			Samples += Out.Vertices[I].TextureSamples;
	for (std::size_t I=0; I<Out.Depths.size(); ++I)
	{
		const auto& D = Out.Depths[I];
		const auto& V = Out.Vertices[I];
		if (D.View!=Frame.ViewIds[I] || D.View!=V.View || D.SceneSnapshot!=V.SceneSnapshot ||
			D.GeometrySnapshot!=V.GeometrySnapshot || D.TextureSnapshot!=V.TextureSnapshot ||
			D.Clusters!=V.Valid || D.Faces!=V.FullFaces || D.RasterType!=Views.RasterType ||
			D.RasterType!=Frame.Depths[I].RasterType || Frame.Depths[I].Inspect!=Frame.Vertices[I].Inspect)
		{
			Error = "View depth snapshot or task mismatch";
			return false;
		}
		if (Frame.Depths[I].Inspect && (!MatchesVisibility(Published->GetCatalog(),V,D) ||
			(D.RasterType!=GpuScene::ERasterType::Hardware && !MatchesRasterTasks(V,D,Views.Occlusion))))
		{
			Error = "Raster visibility or face list disagrees with view tasks";
			return false;
		}
		if (Views.LightSlots)
		{
			const auto& L = Frame.Lights;
			const auto& G = Out.LightGrids[I];
			if (L.Session!=Frame.Scene.Session || L.Snapshot!=Frame.Scene.Snapshot ||
				L.Capacity!=Views.LightSlots || L.Table!=Frame.LightGrids[I].Table ||
				G.SceneSnapshot!=L.Snapshot || G.GeometrySnapshot!=D.GeometrySnapshot ||
				G.TextureSnapshot!=D.TextureSnapshot || G.View!=D.View || G.Width!=D.Width || G.Height!=D.Height ||
				G.Revision!=L.Revision || G.HighWater!=L.HighWater || G.Live!=L.Live ||
				G.TileCapacity!=Views.LightsPerTile || G.Covered>D.Accepted || (!G.Covered && D.Accepted))
			{
				Error = "View light scene, grid or depth mismatch";
				return false;
			}
		}
		// One request and one hit per tap per level, including masked
		// fragments that failed coverage. Vertex prefetch uses one level.
		Samples += D.TextureRequests;
		if (Views.SurfaceResolve)
		{
			const auto& S = Out.Surfaces[I];
			if (S.View!=D.View || S.Width!=D.Width || S.Height!=D.Height || S.SceneSnapshot!=D.SceneSnapshot ||
				S.GeometrySnapshot!=D.GeometrySnapshot || S.TextureSnapshot!=D.TextureSnapshot ||
				S.Covered>D.Accepted || (!S.Covered && D.Accepted) || S.Masked>D.Masked-D.MaskRejected ||
				(Views.LightSlots && S.Covered!=Out.LightGrids[I].Covered) ||
				Frame.Surfaces[I].Inspect!=Frame.Depths[I].Inspect ||
				(Frame.Surfaces[I].Inspect && !MatchesSurface(V,D,S)))
			{
				Error = "View surface, visibility or light coverage mismatch";
				return false;
			}
			if (Views.DirectLighting && (Frame.DirectLights[I].Inspect!=Frame.Surfaces[I].Inspect ||
				Frame.DirectLights[I].Inspect!=Frame.LightGrids[I].Inspect ||
				!MatchesDirect(S,Out.LightGrids[I],Out.DirectLights[I],Frame.DirectLights[I].Inspect)))
			{
				Error = "Direct light receivers or source ranges disagree with surface and grid";
				return false;
			}
			if (Views.ShadowVisibility)
			{
				const auto& L = Out.DirectLights[I];
				if (!MatchesShadow(V,D,S,Out.LightGrids[I],L,Frame.DirectLights[I].Inspect))
				{
					Error = "Shadow visibility disagrees with receiver, caster or light identity";
					return false;
				}
				Samples += L.ShadowHeader[21];
			}
			if (Views.IndirectLighting && (Frame.IndirectLights[I].Inspect!=Frame.DirectLights[I].Inspect ||
				!MatchesIndirect(Out.DirectLights[I],Out.IndirectLights[I],Frame.Sky,
					Frame.IndirectLights[I].Inspect,Views.PbrMaterial.Enabled)))
			{
				Error = "Indirect light source or composite disagrees with shadowed receivers";
				return false;
			}
			if (Views.ScreenSpaceOcclusion.AnyEnabled())
			{
				const auto& O = Out.ScreenSpaceOcclusions[I];
				const auto& B = Frame.ScreenSpaceOcclusions[I];
				if (B.Desc!=Views.ScreenSpaceOcclusion || B.View!=D.View || B.Width!=D.Width ||
					B.Height!=D.Height || B.SceneSnapshot!=D.SceneSnapshot ||
					B.GeometrySnapshot!=D.GeometrySnapshot || B.TextureSnapshot!=D.TextureSnapshot ||
					B.Inspect!=Frame.Depths[I].Inspect ||
					O.Version!=GpuScene::KScreenSpaceOcclusionVersion || O.Fault || O.View!=D.View ||
					O.Width!=D.Width || O.Height!=D.Height || O.SceneSnapshot!=D.SceneSnapshot ||
					O.GeometrySnapshot!=D.GeometrySnapshot || O.TextureSnapshot!=D.TextureSnapshot ||
					O.Covered!=S.Covered || O.WithNormal!=S.WithNormal ||
					O.Revision!=(Views.ScreenSpaceOcclusion.ContactShadows.Enabled?
						Out.LightGrids[I].Revision : 0))
				{
					Error = "Screen-space occlusion disagrees with the view publications";
					return false;
				}
			}
			if (Views.PbrMaterial.Enabled)
			{
				const auto& M = Out.MaterialResults[I];
				const auto& B = Frame.Materials[I];
				if (B.Desc!=Views.PbrMaterial || B.View!=D.View || B.Width!=D.Width || B.Height!=D.Height ||
					B.SceneSnapshot!=D.SceneSnapshot || B.GeometrySnapshot!=D.GeometrySnapshot ||
					B.TextureSnapshot!=D.TextureSnapshot || B.Inspect!=Frame.Depths[I].Inspect ||
					M.Version!=GpuScene::KMaterialGBufferVersion || M.Fault || M.View!=D.View ||
					M.Width!=D.Width || M.Height!=D.Height || M.SceneSnapshot!=D.SceneSnapshot ||
					M.GeometrySnapshot!=D.GeometrySnapshot || M.TextureSnapshot!=D.TextureSnapshot ||
					M.Covered!=S.Covered || U64(M.Background)+M.Covered!=U64(D.Width)*D.Height)
				{
					Error = "Material GBuffer disagrees with the view publications";
					return false;
				}
				// The material pass samples the same virtual textures with
				// feedback, so its requests join the view's request balance.
				Samples += M.TextureRequests;
				SurfaceMisses += M.TextureMisses;
			}
			if (Views.ScreenSpaceReflections.AnyEnabled())
			{
				const auto& R = Out.ScreenSpaceReflections[I];
				const auto& B = Frame.ScreenSpaceReflections[I];
				GpuScene::FScreenSpaceReflectionsDesc Expected = ReflectionDesc(B.Desc.Ibl.AnalyticSky);
				Expected.Ssr.FrameIndex = B.Desc.Ssr.FrameIndex;
				Expected.Ssr.ResetHistory = B.Desc.Ssr.ResetHistory;
				Expected.Ssgi.FrameIndex = B.Desc.Ssgi.FrameIndex;
				Expected.Ssgi.ResetHistory = B.Desc.Ssgi.ResetHistory;
				if (Views.PbrMaterial.Enabled && I < Frame.Materials.size())
				{
					Expected.Material.MaterialBuffer = Frame.Materials[I].GBuffer;
					Expected.Material.MaterialBufferValid = true;
					Expected.Material.PackedMaterialGBuffer = true;
				}
				const U64 Pixels = U64(D.Width)*D.Height;
				const U64 SsrWords = B.Desc.Ssr.Enabled?Pixels*GpuScene::KSsrPixelWords:0;
				const U64 SsgiWords = B.Desc.Ssgi.Enabled?Pixels*GpuScene::KSsgiPixelWords:0;
				if (B.Desc!=Expected || B.View!=D.View || B.Width!=D.Width || B.Height!=D.Height ||
					B.SceneSnapshot!=D.SceneSnapshot || B.GeometrySnapshot!=D.GeometrySnapshot ||
					B.TextureSnapshot!=D.TextureSnapshot || B.Inspect!=Frame.Depths[I].Inspect ||
					R.Version!=GpuScene::KScreenSpaceReflectionsVersion || R.Fault || R.View!=D.View ||
					R.Width!=D.Width || R.Height!=D.Height || R.SceneSnapshot!=D.SceneSnapshot ||
					R.GeometrySnapshot!=D.GeometrySnapshot || R.TextureSnapshot!=D.TextureSnapshot ||
					R.Revision!=0 || R.Covered!=S.Covered ||
					(B.Inspect && (R.SsrPixels.size()!=SsrWords || R.SsgiPixels.size()!=SsgiWords)) ||
					(!B.Inspect && (!R.SsrPixels.empty() || !R.SsgiPixels.empty())))
				{
					Error = "Screen-space reflections disagree with the view publications";
					return false;
				}
			}
			Samples += S.TextureRequests;
			SurfaceMisses += S.TextureMisses;
		}
	}
	for (const auto& F : Out.Texture.Feedback)
	{
		Requests += F.Requests;
		Hits += F.Hits;
		Misses += F.Misses;
	}
	if (Requests!=Hits || SurfaceMisses>Misses || Samples>Requests || (!Frame.AdditionalConsumers && Samples!=Requests))
	{
		Error = "View texture request count mismatch";
		return false;
	}
	const U64 Completed = Rhi.GetCompletedFrameEpoch();
	GpuScene::FViewStreaming::FObserver Observe;
	if (ObserveDecision)
		Observe = [&](const auto& D){ ObserveDecision(Frame,Completed,D); };
	if (!Flow.Consume(Frame.Batch,Frame.Receipt,Completed,Out.Geometry,Frame.Scene.Snapshot,Frame.Texture.Snapshot,
		Frame.ViewIds,Out.Vertices,Views.Trim,Error,Observe)) return false;
	// An older frame can still deliver a needed GPAG batch above. Its
	// independent, already complete VT generation cannot replace a newer one.
	if (TextureDevice && Frame.Receipt.Epoch>TextureEpoch)
	{
		if (!TextureStream.Select(Frame.Receipt.Epoch,Out.Texture.Feedback,Error,Views.Trim)) return false;
		TextureEpoch = Frame.Receipt.Epoch;
		Out.TextureSelection = TextureStream.Stats();
	}
	return true;
}
} // namespace Maho
