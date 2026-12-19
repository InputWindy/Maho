/// Project-side owner of one deployed revision, its published world and the
/// graphics-queue tables. See docs/ue_distill/RenderGpuScene.md
/// and docs/ue_distill/{RenderGraphCapacity,RenderViewStreaming}.md.
#pragma once

#include <Atmosphere/IAtmosphere.h>
#include <GeometryGpu/GeometryStream.h>
#include <GpuScene/IDirectLighting.h>
#include <GpuScene/IFrameExport.h>
#include <GpuScene/IMotionVectorExport.h>
#include <GpuScene/IIndirectLighting.h>
#include <GpuScene/ILightGrid.h>
#include <GpuScene/IScreenSpaceOcclusion.h>
#include <GpuScene/ISurfaceMaterial.h>
#include <GpuScene/IScreenSpaceReflections.h>
#include <GpuScene/ISurfaceResolve.h>
#include <GpuScene/ITranslucentPass.h>
#include <GpuScene/ViewStreaming.h>
#include <PostProcess/IPostProcess.h>
#include <Render/IRender.h>
#include <TextureGpu/TextureStream.h>
#include <ProjectImporter/RenderGpuSceneWorld.h>

#include "QualityPreset.h"

#include <map>
#include <optional>

namespace Maho
{
/// Serial camera recording is bracketed by shared publication and feedback passes.
/// Keep the same scope in production and the explicit-install inspection path.
class FSceneViewTiming final
{
	IRDGBuilder& Graph;
	IRenderTimingsV1* Timings = GetRenderTimings();
public:
	FSceneViewTiming(IRDGBuilder& InGraph, std::uint32_t View) : Graph(InGraph)
	{
		if (Timings && !Timings->SetTimingView(Graph,View)) Timings = nullptr;
	}
	FSceneViewTiming(const FSceneViewTiming&) = delete;
	FSceneViewTiming& operator=(const FSceneViewTiming&) = delete;
	~FSceneViewTiming()
	{
		if (Timings) (void)Timings->SetTimingView(Graph,0);
	}
};

struct FScenePageBudget
{
	// Total slots including pinned pages. Zero means pinned pages only.
	// Batch limits subsequent changes. Zero uses the initial pinned count.
	std::uint32_t Slots{}, Batch{};
	PageStreaming::FReadBudget Reads;
};

struct FScenePipelineBudget
{
	FScenePageBudget Geometry, Texture;
	std::size_t JournalCapacity{};
	std::uint32_t InstanceSlots{}, InspectionSections{};
	std::uint32_t GeometryFeedbackPages = UINT32_MAX;
};

/// Invoked synchronously during graph construction. Never retain graph handles
/// or column borrows. Texture.Snapshot == 0 means no TEX8 in this revision.
using FScenePasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, std::string&)>;

/// Runs once per camera after view traversal, before shared VT compaction.
/// Consumers use the task queue from this graph, never a readback count.
using FViewPasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, std::string&)>;

/// The final depth and its furthest pyramid are borrowed in this graph
/// only, with the exact camera, task addresses and mappings used to draw.
using FDepthPasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, const GpuScene::FDepthFrame&, std::string&)>;

/// The grid and its source table use the exact same depth and identity.
/// Work recorded by downstream consumers must declare these dependencies.
using FLightPasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, const GpuScene::FDepthFrame&, const GpuScene::FLightFrame&,
	const GpuScene::FLightGridFrame&, std::string&)>;

/// Borrow the final surface and optional light sources in the same graph.
/// The light table and tile grid are both null when disabled.
using FSurfacePasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, const GpuScene::FDepthFrame&, const GpuScene::FLightFrame*,
	const GpuScene::FLightGridFrame*, const GpuScene::FSurfaceFrame&, std::string&)>;

/// Borrow direct irradiance, its optional shadowed counterpart and the
/// publications used to evaluate both, before VT compaction.
using FDirectPasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, const GpuScene::FDepthFrame&, const GpuScene::FLightFrame&,
	const GpuScene::FLightGridFrame&, const GpuScene::FSurfaceFrame&, const GpuScene::FDirectFrame&, std::string&)>;

/// Both indirect incident irradiance and its sum with shadowed direct
/// irradiance are readable for the lifetime of the current graph.
using FIndirectPasses = std::function<bool(IRDGBuilder&, std::size_t FrameSlot, const GpuScene::FSceneFrame&,
	const GeometryGpu::FGeometryFrame&, const TextureGpu::FTextureFrame&, const GpuScene::FView&,
	const GpuScene::FVertexFrame&, const GpuScene::FDepthFrame&, const GpuScene::FLightFrame&,
	const GpuScene::FLightGridFrame&, const GpuScene::FSurfaceFrame&, const GpuScene::FDirectFrame&,
	const GpuScene::FIndirectFrame&, std::string&)>;

/// One immutable ID dictionary per deployment. The index of a row in
/// the set of active lights never determines its identity.
class FSceneLightCatalog
{
public:
	[[nodiscard]] bool Open(std::span<const FProjectLightDesc> Source, std::string& Error);
	[[nodiscard]] std::uint64_t Find(std::string_view Name) const
	{
		const auto It = Ids.find(Name);
		return It==Ids.end() ? 0 : It->second;
	}
	[[nodiscard]] std::string_view Name(std::uint64_t Id) const
	{
		return Id && Id<=Names.size() ? std::string_view(Names[Id-1]) : std::string_view{};
	}
	[[nodiscard]] std::span<const GpuScene::FLight> Defaults() const { return Lights; }

private:
	std::map<std::string,std::uint64_t,std::less<>> Ids;
	std::vector<std::string> Names;
	std::vector<GpuScene::FLight> Lights;
};

/// Borrowed through the synchronous notification only, after joining CPU
/// submission and before the streaming tickets release their byte spans.
/// An empty receipt rejects the complete set of proposed changes.
using FSceneTransfers = std::function<void(std::span<const GeometryGpu::FPageChange>,
	std::span<const TextureGpu::FPageChange>, const FRHIFrameReceipt&)>;

/// Add declarations before opening a frame. The renderer checks the final
/// counts against its handle and container ranges after adding its own work.
[[nodiscard]] inline bool AccumulateScenePlan(FRDGPlan& Total, FRDGPlan Each, std::uint64_t Count = 1)
{
	if (!Count) return true;
	if (Each.Buffers > (UINT64_MAX-Total.Buffers)/Count ||
		Each.Textures > (UINT64_MAX-Total.Textures)/Count ||
		Each.Passes > (UINT64_MAX-Total.Passes)/Count) return false;
	Total.Buffers += Each.Buffers*Count;
	Total.Textures += Each.Textures*Count;
	Total.Passes += Each.Passes*Count;
	return true;
}

/// One view's last ACCEPTED temporal-AA publication. It advances only after
/// a receipt is accepted, so a rejected graph or a failed submission keeps
/// the previous projection / jitter pair exactly as the history saw it.
struct FTaaViewState
{
	FMat4 ViewProj = FMat4::Identity();
	FVec2 JitterPixels{};
	std::uint32_t Width{}, Height{};
	bool bValid{};
	// APPENDED for the true low-resolution TSR path: the output extent is `Width x Height`, while the
	// evidence the resolve reconstructed from was rendered at `InternalWidth x InternalHeight`. A
	// change of EITHER pair invalidates the history (a resolution change is a cut in effect).
	std::uint32_t InternalWidth{}, InternalHeight{};
};

/// One view's last ACCEPTED atmosphere publication (camera projection plus the
/// frame phase). Like the TAA state it advances only after the receipt is
/// accepted, so a rejected graph cannot poison the next frame's history.
struct FAtmosphereViewState
{
	FMat4 ViewProj = FMat4::Identity();
	std::uint32_t Width{}, Height{}, FrameIndex{};
	bool bValid{};
};

/// Diagnostic-only observation of one resolved frame. The linear HDR handle
/// is PostProcess::GetTaaColorTexture() and Ldr is the tone-mapped target.
/// Calling it from the TAA pass records transfers inside the current
/// command list; production frames leave the callback empty.
struct FTaaCapture
{
	std::uint32_t View{}, Width{}, Height{};
	FRHITextureHandle Color{};
	FRHITextureHandle Ldr{};
};

using FTaaCaptureFn = std::function<bool(IRHICommandList&, const FTaaCapture&)>;

/// Diagnostic-only observation of one atmosphere/fog frame: the linear HDR
/// colour after the sky + fog composite and the exported R32 depth. Production
/// frames leave the callback empty.
struct FAtmosphereCapture
{
	std::uint32_t View{}, Width{}, Height{};
	FRHITextureHandle Color{}, Depth{};
};

using FAtmosphereCaptureFn = std::function<bool(IRHICommandList&, const FAtmosphereCapture&)>;

struct FSceneRequest
{
	// Only for the installation reference. EnableViews makes the device
	// feedback owner the sole source of subsequent closure requests.
	std::span<const GeometryGpu::FDemand> Demands;
	FScenePasses Consumers;
	FSceneTransfers ObserveTransfers;
	std::uint32_t View{};
	bool Inspect{};
	FRDGPlan ConsumerPlan{}; // Additional declarations from all callbacks.
	std::span<const GpuScene::FView> Cameras;
	FViewPasses ViewConsumers;
	FDepthPasses DepthConsumers;
	bool InspectViews{};
	// Stable view IDs that start a new history despite retaining their
	// dimensions. Normal camera motion uses the previous projection.
	std::span<const std::uint32_t> CameraCuts;
	/// Absent selects the deployment. A present span replaces the complete
	/// active set, including the case of no lights. IDs must be registered.
	std::optional<std::span<const GpuScene::FLight>> Lights;
	FLightPasses LightConsumers;
	std::uint32_t SurfaceFirstPixel{}; // linear inspection range in each view
	FSurfacePasses SurfaceConsumers;
	FDirectPasses DirectConsumers;
	/// Absent selects the deployment. To remove the sky, supply a zero
	/// source. Only the pipeline assigns revisions, so pass Revision=0.
	std::optional<GpuScene::FSkySource> Sky;
	FIndirectPasses IndirectConsumers;
	/// Drops every view's temporal history for exactly this frame (a cut or
	/// a diagnostic restart). Resolution changes and the first frame reset
	/// automatically from the per-view publication state.
	bool ResetTaaHistory = false;
	/// Optional observation of the resolved linear HDR / LDR targets. Empty
	/// on production frames; a host that captures records its own transfer.
	FTaaCaptureFn TaaCapture;
	/// Adopts this frame verbatim into the volumetric-fog history (a cut, a
	/// diagnostic restart, a dimension change).
	bool ResetVolumetricFogHistory = false;
	/// Optional observation of the post-atmosphere/fog HDR colour and depth.
	FAtmosphereCaptureFn AtmosphereCapture;
	/// Optional sorted forward translucency / Single Layer Water submission.
	/// Absent leaves the frame on the pre-existing path with no extra pass.
	std::optional<GpuScene::FTranslucentSceneInput> TranslucentInput;
};

struct FSceneSubmission
{
	FRHIFrameReceipt Receipt;
	std::uint64_t Frame{}, CompletedBefore{};
	GeometryGpu::FGeometryFrame Geometry;
	TextureGpu::FTextureFrame Texture;
	GpuScene::FSceneFrame Scene;
	FRenderGpuSceneDelta Delta;
	bool Inspect{};
	FRDGPlan Planned{};
	GpuScene::FViewStreaming::FBatch Batch;
	std::vector<std::uint32_t> ViewIds;
	std::vector<GpuScene::FVertexFrame> Vertices;
	std::vector<GpuScene::FDepthFrame> Depths;
	GpuScene::FLightFrame Lights;
	std::vector<GpuScene::FLightGridFrame> LightGrids;
	std::vector<GpuScene::FSurfaceFrame> Surfaces;
	std::vector<GpuScene::FDirectFrame> DirectLights;
	GpuScene::FSkySource Sky;
	std::vector<GpuScene::FIndirectFrame> IndirectLights;
	std::vector<GpuScene::FScreenSpaceOcclusionFrame> ScreenSpaceOcclusions;
	// Material GBuffer publications of this submission's cameras, in camera
	// order. Empty when PbrMaterial is disabled.
	std::vector<GpuScene::FMaterialGBufferFrame> Materials;
	// Immutable receipt routing, indexed in this submission's camera order.
	std::vector<std::uint32_t> RasterLanes;
	bool AdditionalConsumers{};
	// Temporal-AA publications of this submission's cameras in camera order,
	// committed to the cross-frame table only when the receipt is accepted.
	std::vector<FTaaViewState> TaaViews;
	// Atmosphere/fog publications of this submission's cameras, committed to
	// the cross-frame table only when the receipt is accepted.
	std::vector<FAtmosphereViewState> AtmosphereViews;
	// Screen-space reflections / SSGI publications of this submission's
	// cameras in camera order. Empty when both mechanisms are disabled.
	std::vector<GpuScene::FScreenSpaceReflectionsFrame> ScreenSpaceReflections;
	// Sorted forward translucent publications of this submission's cameras.
	std::vector<GpuScene::FTranslucentPassFrame> TranslucentViews;
};

struct FSceneFeedback
{
	GeometryGpu::FGeometryResult Geometry;
	TextureGpu::FTextureResult Texture;
	GpuScene::FSceneResult Scene;
	std::vector<GpuScene::FVertexResult> Vertices;
	std::vector<GpuScene::FDepthResult> Depths;
	std::vector<GpuScene::FLightGridResult> LightGrids;
	std::vector<GpuScene::FSurfaceResult> Surfaces;
	std::vector<GpuScene::FDirectResult> DirectLights;
	std::vector<GpuScene::FIndirectResult> IndirectLights;
	std::vector<GpuScene::FScreenSpaceOcclusionResult> ScreenSpaceOcclusions;
	std::vector<GpuScene::FMaterialGBufferResult> MaterialResults;
	std::vector<GpuScene::FScreenSpaceReflectionsResult> ScreenSpaceReflections;
	TextureGpu::FStreamStats TextureSelection;
};

using FViewDecision = std::function<void(const FSceneSubmission&, std::uint64_t Completed,
	const GpuScene::FViewStreaming::FDecision&)>;

struct FSceneViewBudget
{
	std::uint32_t MaxViews{}, Clusters{};
	GpuScene::FViewBudget Limits;
	bool Trim{}, AllowInspection{};
	// Zero pixels selects traversal only. The optional witness budget
	// limits exported mask samples, never the number of rasterized pixels.
	std::uint32_t MaxPixels{}, MaskSamples{};
	bool Occlusion{};
	// Zero slots disables the light scene. A grid with zero local slots
	// per tile is valid and uses the complete view source on overflow.
	std::uint32_t LightSlots{}, LightsPerTile{};
	// Hybrid and Software both use the GPU face lists. Software still
	// routes work outside the fixed-point coverage domain to hardware.
	GpuScene::ERasterType RasterType = GpuScene::ERasterType::Hardware;
	bool SurfaceResolve{};
	std::uint32_t SurfaceSamples{}; // diagnostic positions only, independent of production coverage
	bool DirectLighting{}; // requires both SurfaceResolve and a light grid
	bool ShadowVisibility{}; // requires DirectLighting and extends traversal to off-camera casters
	bool IndirectLighting{}; // composes with the shadowed direct output
	GpuScene::FVsmBudget Vsm; // optional, tied to the full view cut
	/// Temporal anti-aliasing. Off leaves every pre-existing frame byte for
	/// byte identical (no export, no post-process pass, no allocation).
	bool TemporalAA{};
	/// Linear radiance multiplier handed to IFrameExport, so a physical scene
	/// whose radiance is near 10^4 stays inside binary16's 65504 ceiling.
	float ExposureScale = 1.0f;
	/// Halton(2, 3) phases the caller's jitter advances through (`1..16`).
	std::uint32_t TaaJitterPhases = KPostProcessDefaultJitterPhases;
	/// Which temporal resolve the host asks PostProcess to run (APPENDED after
	/// every existing member so positional aggregate initializers keep their
	/// field order). `Taa` is the historical default; `Tsr` resolves the
	/// full-resolution scene colour through the super-resolution kernel (with no
	/// low-resolution internal image it is the identity reconstruction at a 100%
	/// render scale).
	EAntiAliasingType TemporalAAType = EAntiAliasingType::Taa;
	/// Screen-space ambient occlusion with a bent normal and screen-space
	/// contact shadows. Off leaves every pre-existing frame byte for byte
	/// identical (no evaluator, no pass, no allocation). Appended after every
	/// existing field so existing aggregate initializations keep their order.
	GpuScene::FScreenSpaceOcclusionDesc ScreenSpaceOcclusion{};
	/// Physical sky background + camera aerial perspective. Off by default so
	/// an existing frame is byte-for-byte identical (no service lookup, no
	/// transient target, no extra RDG pass).
	bool SkyAtmosphere = false;
	/// 3D Froxel volumetric fog. Off by default for the same reason.
	bool VolumetricFog = false;
	/// The physical sky parameters used when `SkyAtmosphere` is enabled.
	FAtmosphereParams AtmosphereParams{};
	/// The analytic height-fog parameters used by the Froxel/apply pass.
	FHeightFogParams HeightFog{};
	/// The Froxel grid configuration (used when `VolumetricFog` is enabled).
	FFroxelFogConfig FroxelFog{};
	/// Temporal reprojection inside the Froxel volume (single-view frames).
	bool VolumetricFogTemporal = true;
	/// Compact PBR material GBuffer shading. Off by default so an existing
	/// frame stays byte-for-byte identical (no material evaluator, no pass, no
	/// allocation). Appended after every existing field so positional aggregate
	/// initializers keep their field order.
	GpuScene::FPbrShadingDesc PbrMaterial{};
	/// Hi-Z screen-space reflections with a specular IBL fallback and single
	/// bounce screen-space diffuse indirect. Off by default: no evaluator, no
	/// pass, no allocation and every pre-existing frame stays byte identical.
	/// Appended after every existing field so aggregate initializers keep their
	/// order.
	GpuScene::FScreenSpaceReflectionsDesc ScreenSpaceReflections{};
	/// Real-time sky IBL produced by the Atmosphere service (SH9, prefiltered
	/// GGX cubemap, split-sum BRDF LUT). Off by default: the Atmosphere config
	/// keeps its default-off IBL and no extra resource is created.
	FAtmosphereIblConfig AtmosphereIbl{};
	/// Sorted forward translucency / Single Layer Water. Off by default so an
	/// existing frame is byte-for-byte identical (no pass, no alloc, no plan).
	bool ForwardTranslucent = false;
	/// The translucent lane's capacities and optional shading switches.
	GpuScene::FTranslucentPassConfig Translucent{};
	/// True low-resolution TSR: the raster / depth / HZB / light-grid / surface / screen-space
	/// occlusion / direct / indirect / atmosphere / motion-vector passes render at
	/// `PostProcessTsrInternalExtent(Camera.Width, Camera.Height, RenderScale)` and only the temporal
	/// resolve + LDR output stay at the full camera extent. `1.0` (the default) is the historical
	/// full-resolution path, byte for byte. A scale below 1.0 requires `TemporalAA` and
	/// `TemporalAAType == Tsr`.
	float RenderScale = 1.0f;
	/// When set, `PostProcessParamsOverride` (rather than the historical `MakeTaaParams`) is published
	/// to `IPostProcessService::SetParams`. `Default` callers leave it false and keep the exact old
	/// parameters.
	bool bUsePostProcessParamsOverride = false;
	/// The complete override block; `Tsr.RenderScale` and `AntiAliasingType` are synchronised to the
	/// budget's own `RenderScale` / `TemporalAAType` when it is applied.
	FPostProcessParams PostProcessParamsOverride{};
	/// Quality-preset handshake: `Aaa` asks the pipeline for the full cinematic post-process block
	/// (built from `ApplyQualityPresetToPostProcess`) instead of `MakeTaaParams`. Default false.
	bool bUseQualityPresetPostProcess = false;
	/// The preset whose post-process block is built when `bUseQualityPresetPostProcess` is set.
	EQualityPresetType QualityPreset = EQualityPresetType::Default;
};

enum class ESceneSubmissionType { Submitted, Rejected, Failed };

/// One serialized host. Keep renderer, device, task system, VFS and modules
/// alive. Consume every submitted frame before wrapping its feedback lanes.
/// EnableViews routes completed feedback to both streams. Close after the
/// last receipt retires, before renderer shutdown.
class FRenderScenePipeline final : private IRenderFeature
{
public:
	FRenderScenePipeline(IRHI& Device, IRenderService& Renderer, FTaskSystem& System)
		: Rhi(Device), Render(Renderer), Tasks(System) {}

	[[nodiscard]] bool Open(std::shared_ptr<const FLoadedRenderScene> Revision, FScenePipelineBudget Budget,
		std::string& Error, std::span<const FRenderGpuSceneBinding> Extra = {});
	[[nodiscard]] FRenderGpuSceneWorld& World() { return *Published; }
	[[nodiscard]] GeometryGpu::FGeometryStream& Geometry() { return GeometryStream; }
	[[nodiscard]] TextureGpu::FTextureStream& Textures() { return TextureStream; }

	/// Configure after Open, before the first Submit. Submit one or more
	/// Cameras every frame. Consume retires all lanes and advances streaming
	/// only after the whole submission validates. Observe is synchronous.
	[[nodiscard]] bool EnableViews(FSceneViewBudget Budget, std::string& Error, FViewDecision Observe = {});
	[[nodiscard]] const FSceneLightCatalog& Lights() const { return LightCatalog; }
	[[nodiscard]] const GpuScene::FSkySource& DefaultSky() const { return DeploymentSky; }
	[[nodiscard]] const GpuScene::FViewStreaming& ViewStreaming() const { return Flow; }

	/// Joins CPU recording and submission only. Rejection leaves the window
	/// and page changes pending. A failure after enqueue requires teardown.
	[[nodiscard]] ESceneSubmissionType Submit(const FSceneRequest& Request, FSceneSubmission& Out, std::string& Error);
	/// Caller polls the queue. Consumption never waits for an in-flight frame.
	[[nodiscard]] bool Consume(const FSceneSubmission& Frame, FSceneFeedback& Out, std::string& Error);
	[[nodiscard]] bool Close();

private:
	using U32 = std::uint32_t;
	using U64 = std::uint64_t;

	std::string_view GetName() const noexcept override { return "Scene.Pipeline"; }
	bool InitializeResources(IRenderService&, IRHI&) override;
	void ReleaseResources(IRHI&) override;
	void SetupPasses(IRDGBuilder&, const FFrameAdvance&) override;
	bool Record(IRDGBuilder&, std::size_t Slot, const FSceneRequest&, FSceneSubmission&);
	bool RecordTaa(IRDGBuilder&, std::size_t Slot, const GpuScene::FView& Camera,
		const GpuScene::FView& OutputCamera, const GpuScene::FDepthFrame&,
		const GpuScene::FIndirectFrame&, const FSceneRequest&, FSceneSubmission&, std::size_t ViewIndex,
		FRDGTextureHandle ExportedColor, FRDGTextureHandle ExportedDepth);
	bool RecordAtmosphere(IRDGBuilder&, std::size_t Slot, const GpuScene::FView& Camera,
		const GpuScene::FView& OutputCamera, const GpuScene::FDepthFrame&,
		const GpuScene::FIndirectFrame&, const FSceneRequest&, FSceneSubmission&, std::size_t ViewIndex,
		FRDGTextureHandle& OutColor, FRDGTextureHandle& OutDepth);
	/// Creates the HDR colour + depth export pair for one view and runs FrameExport.
	bool RecordFrameExport(IRDGBuilder&, const GpuScene::FView&, const GpuScene::FDepthFrame&,
		const GpuScene::FIndirectFrame&, const FSceneRequest&, FSceneSubmission&, std::size_t ViewIndex,
		FRDGTextureHandle& OutColor, FRDGTextureHandle& OutDepth);
	/// Runs the sorted forward translucent / water lane over the exported colour.
	bool RecordTranslucent(IRDGBuilder&, std::size_t Slot, const GpuScene::FView&, const FSceneRequest&,
		FSceneSubmission&, std::size_t ViewIndex, FRDGTextureHandle ColorIn, FRDGTextureHandle DepthIn,
		FRDGTextureHandle& OutColor);
	void RouteDepths(FSceneSubmission&) const;
	bool AcceptFeedback(const FSceneSubmission&, FSceneFeedback&, std::string&);
	// The screen-space reflection descriptor of this frame: the caller's IBL
	// configuration plus, when the Atmosphere IBL is enabled, the service's
	// persistent SH / prefilter cubemap / BRDF LUT handles. With no caller IBL
	// and no Atmosphere IBL, the analytic sky fallback from `Sky` is used.
	GpuScene::FScreenSpaceReflectionsDesc ReflectionDesc(
		const std::optional<GpuScene::FSkySource>& Sky) const;
	// Updates the Atmosphere LUTs and the sky IBL in one pass. The pass is
	// recorded before the reflection consumer whenever the IBL is enabled.
	bool RecordAtmosphereIbl(IRDGBuilder&, std::size_t Slot);
	// Fold this view's 2M Material GBuffer and 2A SSR/SSGI publications into
	// the FrameExport pass. Empty unless the PBR material and the screen-space
	// reflection composite are both enabled for the view.
	[[nodiscard]] GpuScene::FFrameExportReflection FrameReflection(
		const FSceneSubmission&, std::size_t ViewIndex) const;

	IRHI& Rhi;
	IRenderService& Render;
	FTaskSystem& Tasks;
	std::shared_ptr<const FLoadedRenderScene> Deployment;
	std::unique_ptr<FRenderGpuSceneWorld> Published;
	GeometryGpu::FGeometryStream GeometryStream;
	TextureGpu::FTextureStream TextureStream;
	GpuScene::FViewStreaming Flow{GeometryStream};
	std::vector<std::unique_ptr<GpuScene::IVertexFactory>> Factories;
	std::vector<std::unique_ptr<GpuScene::IDepthRaster>> Rasters;
	FSceneLightCatalog LightCatalog;
	std::unique_ptr<GpuScene::ILightScene> LightDevice;
	std::vector<std::unique_ptr<GpuScene::ILightGrid>> LightGrids;
	std::vector<std::unique_ptr<GpuScene::ISurfaceResolve>> Resolvers;
	std::vector<std::unique_ptr<GpuScene::IDirectLighting>> DirectEvaluators;
	std::vector<std::unique_ptr<GpuScene::IIndirectLighting>> IndirectEvaluators;
	std::vector<std::unique_ptr<GpuScene::IScreenSpaceOcclusion>> OcclusionEvaluators;
	std::vector<std::unique_ptr<GpuScene::ISurfaceMaterial>> MaterialEvaluators;
	std::vector<std::unique_ptr<GpuScene::ITranslucentPass>> TranslucentPasses;
	GpuScene::FSkySource DeploymentSky, SubmittedSky;
	struct FDepthBinding
	{
		U32 Lane{}, Width{}, Height{};
		U64 Session{}, Sequence{};
	};
	std::map<U32,FDepthBinding> PreviousViews; // Last successful submit, independent of completion.
	std::map<U32,FTaaViewState> TaaPrevious; // Last accepted temporal projection per view.
	std::unique_ptr<GpuScene::IFrameExport> FrameExport;
	std::unique_ptr<GpuScene::IMotionVectorExport> MotionVectorExport;
	IPostProcessService* PostProcess = nullptr;
	bool OwnsPostProcess{};
	bool RestorePostParameters{};
	FPostProcessParams PreviousPostParameters{};
	IAtmosphereService* Atmosphere = nullptr;
	bool OwnsAtmosphere{};
	bool RestoreAtmosphereParameters{};
	FAtmosphereParams PreviousAtmosphereParams{};
	FHeightFogParams PreviousHeightFog{};
	std::map<U32,FAtmosphereViewState> AtmospherePrevious; // Last accepted sky/fog projection per view.
	bool AtmosphereHistoryValid{}; // The module's single Froxel history reflects the last accepted frame.
	FViewDecision ObserveDecision;
	FSceneViewBudget Views;
	U64 TextureEpoch{};
	std::unique_ptr<GeometryGpu::IGeometryResidency> GeometryDevice;
	std::unique_ptr<TextureGpu::ITextureResidency> TextureDevice;
	std::unique_ptr<GpuScene::IScene> SceneDevice;
	FScenePipelineBudget Limits;
	U64 Generation{}, LastEpoch{};
	bool Registered{}, Released{}, Recorded{};
	const FSceneRequest* Input{};
	FSceneSubmission* Current{};
	std::string Failure;
	std::vector<std::unique_ptr<GpuScene::IScreenSpaceReflections>> ReflectionEvaluators;
	// Last accepted camera per view: the reflection temporal history projects
	// this frame's world positions with the previous camera's matrices.
	std::map<U32,GpuScene::FView> ReflectionPrevious;
};
} // namespace Maho
