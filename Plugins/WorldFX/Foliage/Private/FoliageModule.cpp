/// @file
/// @brief Anonymous `Foliage.dll`: the GPU grass-sea generator, the elastic interaction field, the
///        multi-frequency wind and the single `DrawIndexedIndirect` draw path.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** The placement kernel, the wind, the interaction stepper,
///     the packing and the frustum test are pure value math (`Public/Foliage/IFoliage.h` +
///     `FoliageMath.h`), so a cook / server / headless process installs this DLL and grades a whole meadow
///     with no `IRHI` at all.
///   - **The GPU half owns no scene texture.** The height map, the density mask and the optional ground
///     colour all arrive as plain `FRHITextureHandle`s in `FFoliageDrawDesc`, and the only geometry this
///     module owns is the static 10-vertex / 24-index blade strip, built once in `Initialize`.
///   - **Nothing on the draw path blocks.** The per-frame block is `CpuToGpu` (a `memcpy`), the blades are
///     produced by a compute dispatch into a `GpuOnly` blade buffer, and the field is written by another
///     dispatch. The only blocking uploads in the whole module are the INIT-time blade strip and the
///     field's zero-fill.
///   - **The reset that makes the atomic append safe lives in the interaction pass.** `Foliage.Interaction`
///     is the frame's first dispatch, so it can reset `instanceCount` without racing the generator's
///     `atomicAdd`s -- a reset inside the appending dispatch would be a data race, and a reset in a separate
///     one-command dispatch would cost a whole extra pipeline.
///   - **Zero leaked GPU handles.** Every texture, buffer and pipeline is created in `EnsureGpuResources`
///     and destroyed in `ReleaseGpuResources` (idempotent, callable from `Shutdown` or on its own).
///   - **Stage 3A: an OPTIONAL `Plugins/Rendering/Material` route.** When a host binds a material instance
///     (`SetMaterialInstance`) the blade strip rasterises through the material's generated
///     `FoliageInstanced` stage into the `{InstanceId + 1, MaterialFlags}` visibility buffer, and the
///     material's compute resolve shades it into pure linear HDR out of the unified `MaterialParamSSBO`.
///     The probe is header-only and anonymous (`Maho::GetMaterialService()`), so this DLL still imports
///     nothing but MahoCore + CRT + KERNEL32 and a process without `Material.dll` keeps the native draw.
#include "FoliageMath.h"
#include "FoliageShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
// Stage 3A: the ONLY place this plugin ever sees a material type. `Material.dll` is never linked (the
// CMake target names the header-only `Material.Interfaces` include path instead), so `GetMaterialService()`
// below is an anonymous run-time probe and a process without the plugin keeps the native draw.
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <Foliage/IFoliage.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

/// @brief How many `CpuToGpu` frame-block slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: a shallow ring
/// would let the next frame's `memcpy` rewrite a block the previous frame is still consuming.
constexpr std::size_t KFoliageFrameBlockSlots = 4;

/// @brief How many draw variants the module builds (`+Ground` on / off).
constexpr std::size_t KFoliageDrawVariants = 2;

/// @brief The dispatch group edge the two compute kernels are compiled with (`local_size = 8`).
constexpr std::uint32_t KFoliageGroupSize = 8u;

// ── Stage 3A: the `Plugins/Rendering/Material` bridge ──────────────────────────────────────────────────────────

/// @brief How many `CpuToGpu` material frame-constant (`UBO 0`) slots the bridge ring owns.
constexpr std::size_t KFoliageMaterialFrameSlots = 4;

/// @brief The `KMaterialVertexStride`-sized vertex of a material-compatible blade strip (`64 B`).
///
/// The meadow's OWN vertex stage decodes a `float2` `(side, height fraction)` and reads the per-blade
/// record from an SSBO. The material contract has no instance stream, so the strip is re-expressed once in
/// the frozen 64 B layout: a unit blade (`y` in `[0, 1]`, width `[-0.5, 0.5]`) whose height fraction rides
/// in the vertex colour's GREEN channel, which is how a material's `surfaceCode` ramps root -> tip without
/// a texture.
struct FFoliageMaterialVertex
{
	float Position[3] = { 0.0f, 0.0f, 0.0f }; ///< location 0, offset 0  (unit blade, +Y up)
	float Normal[3]   = { 0.0f, 0.0f, 1.0f }; ///< location 1, offset 12 (the strip's face normal)
	float Uv0[2]      = { 0.0f, 0.0f };       ///< location 2, offset 24 (`u` across, `v` up the blade)
	float Tangent[4]  = { 1.0f, 0.0f, 0.0f, 1.0f }; ///< location 3, offset 32
	float Color[4]    = { 1.0f, 0.0f, 1.0f, 1.0f }; ///< location 4, offset 48 (`g` = height fraction)
};

static_assert(sizeof(FFoliageMaterialVertex) == KMaterialVertexStride,
	"the blade strip's material vertex must match the frozen 64 B material vertex contract");
static_assert(offsetof(FFoliageMaterialVertex, Normal) == KMaterialVertexAttributes[1].Offset
		&& offsetof(FFoliageMaterialVertex, Uv0) == KMaterialVertexAttributes[2].Offset
		&& offsetof(FFoliageMaterialVertex, Tangent) == KMaterialVertexAttributes[3].Offset
		&& offsetof(FFoliageMaterialVertex, Color) == KMaterialVertexAttributes[4].Offset,
	"the five attribute offsets are the ones the material emitter declares");

/// @brief The push-constant block every generated material shader reads (`mat4 Model` + four `uint32`).
struct FFoliageMaterialPush
{
	float         Model[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f };
	std::uint32_t InstanceId         = 0;
	std::uint32_t MaterialFlags      = 0;
	std::uint32_t OutlineColorPacked = 0;
	std::uint32_t Reserved           = 0;
};

static_assert(sizeof(FFoliageMaterialPush) == KMaterialPushConstantBytes,
	"the material push-constant block is 64 B of model matrix + 16 B of selectors");

/// @brief The raster pass a foliage material draw may enter through, decided by the COLOUR TARGET format.
///
/// `MaterialShading` is a pure COMPUTE pass (no vertex / fragment stage exists for it), and
/// `ForwardTranslucent` is pruned for `FoliageInstanced` by `SupportsForwardTranslucent`. The only raster
/// pass a `FoliageInstanced` permutation can produce is therefore `VisBufferRaster` -- which is exactly
/// the Stage-3 route: the meadow rasterises `{InstanceId + 1, PackedTri}` into a `R32G32_UInt` visibility
/// buffer and the material's compute resolve shades it into PURE LINEAR HDR `SceneColor`
/// (`SubsurfaceFoliage` / `StylizedToon`, chosen by the `.mmat`, sampled from `MaterialParamSSBO`).
///
/// @param ColorFormat The colour attachment the caller is about to render into.
/// @param OutPass     Receives `VisBufferRaster` when the function returns `true`.
[[nodiscard]] bool FoliageMaterialPassForFormat(ERHIFormat ColorFormat,
	EMaterialPassType& OutPass) noexcept
{
	if (ColorFormat != ERHIFormat::R32G32_UInt)
	{
		return false;
	}
	OutPass = EMaterialPassType::VisBufferRaster;
	return true;
}

/// @brief The variant index of `(bGroundColor)`.
[[nodiscard]] constexpr std::size_t FoliageVariantOf(bool bGroundColor) noexcept
{
	return bGroundColor ? 1u : 0u;
}

/// @brief The anonymous `Foliage` module: `IModule` lifecycle plus the whole service.
class FFoliageModule final
	: public IModule
	, public IFoliageService
{
public:
	FFoliageModule() = default;
	~FFoliageModule() override = default;

	FFoliageModule(const FFoliageModule&)            = delete;
	FFoliageModule& operator=(const FFoliageModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FFoliageConfig& InConfig) override;
	void SetCpuTerrainSource(const FFoliageCpuTerrainSource& Source) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] bool IsGpuGenerationActive() const noexcept override { return bGpuReady; }
	[[nodiscard]] FFoliageConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] std::span<const FFoliageLayerPlan> GetLayerPlan() const noexcept override
	{
		return std::span<const FFoliageLayerPlan>(LastPlan.data(), LastPlan.size());
	}
	[[nodiscard]] std::uint32_t GetTotalCells() const noexcept override { return LastTotalCells; }
	[[nodiscard]] std::span<const FFoliageInteractor> GetInteractors() const noexcept override
	{
		return std::span<const FFoliageInteractor>(Interactors.data(), InteractorCount);
	}
	void SetInteractors(std::span<const FFoliageInteractor> InInteractors) override;
	[[nodiscard]] FVec2 GetInteractionCenter() const noexcept override { return FieldState.Center; }
	[[nodiscard]] bool BuildGpuFrame(const FFoliageDrawDesc& Desc,
		FFoliageGpuFrame& OutFrame) override;
	[[nodiscard]] std::uint32_t PlanLayers(FVec3 CameraPos,
		std::span<FFoliageLayerPlan> OutPlans) const override;
	[[nodiscard]] std::uint32_t PlaceBladesCpu(const FFoliageDrawDesc& Desc,
		std::span<FFoliageBladeGpu> Out) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool RecordInteractionPass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) override;
	[[nodiscard]] bool RecordGeneratePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) override;
	[[nodiscard]] bool RecordFoliagePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc) override;
	[[nodiscard]] FRHITextureHandle GetInteractionTexture() const noexcept override
	{
		return InteractionTexture;
	}
	[[nodiscard]] FRHIBufferHandle GetBladeBuffer() const noexcept override { return BladeBuffer; }
	[[nodiscard]] FRHIBufferHandle GetIndirectArgsBuffer() const noexcept override
	{
		return IndirectArgs;
	}
	[[nodiscard]] FFoliageStats GetStats() const noexcept override { return Stats; }

	// ── The `Plugins/Rendering/Material` bridge (Stage 3A) ───────────────────────────────────────────────
	void SetMaterialInstance(std::uint32_t InMaterialInstanceId) override;
	[[nodiscard]] std::uint32_t GetMaterialInstanceId() const noexcept override
	{
		return MaterialInstanceId;
	}
	[[nodiscard]] bool IsUsingMaterialPipeline() const noexcept override
	{
		return bMaterialPipelineLive;
	}

	// ── Per-instance LOD + PivotPainter two-level wind (W3.3 / M35) ────────────────────────────
	//
	// APPENDED after every pre-existing slot, so the vtable layout of `IFoliageService` is unchanged for
	// a consumer built against the previous header.
	void SetLodConfig(const FFoliageLodConfig& Config) override;
	[[nodiscard]] FFoliageLodConfig GetLodConfig() const noexcept override { return LodConfig; }
	[[nodiscard]] std::uint32_t SelectLodLevels(FVec3 CameraPos,
		std::span<const FFoliageLodInstanceInput> Instances,
		std::span<FFoliageLodInstanceResult> OutResults) const override;
	void SetPivotWindConfig(const FFoliagePivotWindConfig& Config) override;
	[[nodiscard]] FFoliagePivotWindConfig GetPivotWindConfig() const noexcept override
	{
		return PivotWindConfig;
	}

private:
	/// @brief Creates (or re-creates) the mesh, the field, the buffers and the pipelines.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Builds the static blade strip (`KFoliageBladeVertexCount` / `KFoliageBladeIndexCount`).
	[[nodiscard]] bool CreateBladeMesh(IRHI& Rhi);

	/// @brief Fills the frame block from the configuration and the draw description.
	void FillGpuFrame(const FFoliageDrawDesc& Desc, FFoliageGpuFrame& OutFrame,
		std::span<const FFoliageInteractor> EffectiveInteractors) const noexcept;

	/// @brief The interactor set a pass consumes: the description's span when non-empty, else the stored one.
	[[nodiscard]] std::span<const FFoliageInteractor> EffectiveInteractors(
		const FFoliageDrawDesc& Desc) const noexcept;

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FFoliageGpuFrame& Frame);

	/// @brief Resolves `CameraPos`'s plan into `OutPlans` (and records it as the "last frame's" plan).
	std::uint32_t ResolvePlan(FVec3 CameraPos, std::span<FFoliageLayerPlan> OutPlans);

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────

	/// @brief The live material service, or `nullptr` (the header-only anonymous probe).
	[[nodiscard]] static IMaterialService* ProbeMaterialService() noexcept;

	/// @brief Resolves (or re-resolves) the `FoliageInstanced` PSO for the bound instance / formats.
	///
	/// The PSO belongs to `Material.dll` and is NEVER destroyed here; this only caches the handle.
	[[nodiscard]] bool EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat);

	/// @brief Lazily creates the `64 B`-stride blade strip and the `UBO 0` ring the material route draws.
	[[nodiscard]] bool EnsureMaterialDrawResources(IRHI& Rhi);

	/// @brief Builds the ten-vertex material-contract blade strip (the SAME index buffer, reused).
	[[nodiscard]] bool CreateMaterialContractMesh(IRHI& Rhi);

	/// @brief Fills the `FMaterialFrameConstants` block (region map + the light context) for one pass.
	[[nodiscard]] FMaterialFrameConstants BuildMaterialFrameConstants(const FFoliageDrawDesc& Desc,
		const IMaterialService& Material) const noexcept;

	/// @brief Uploads one `FMaterialFrameConstants` into the ring and returns the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadMaterialFrameBlock(IRHI& Rhi,
		const FMaterialFrameConstants& FrameConstants);

	/// @brief Records the meadow through the bound material's PSO (linear HDR / VisBuffer, no re-encode).
	[[nodiscard]] bool RecordMaterialFoliagePass(IRHI& Rhi, IRHICommandList& List,
		const FFoliageDrawDesc& Desc);

	/// @brief Releases every GPU object the bridge owns (never the material service's PSO).
	void ReleaseMaterialResources();

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FFoliageConfig Config{};

	bool bInitialized   = false;
	bool bGpuReady      = false;
	bool bGpuInteraction = false;

	// Geometry / buffers
	FRHIBufferHandle BladeVertices{};
	FRHIBufferHandle BladeIndices{};
	FRHIBufferHandle BladeBuffer{};
	FRHIBufferHandle IndirectArgs{};
	FRHITextureHandle InteractionTexture{};

	// Pipelines
	std::array<FRHIPipelineHandle, KFoliageDrawVariants> DrawPipelines{};
	FRHIComputePipelineHandle GeneratePipeline{};
	FRHIComputePipelineHandle InteractionPipeline{};

	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	// The CPU fallback's host-side height field (copied from the caller).
	std::vector<float>         CpuHeights;
	std::vector<std::uint8_t>  CpuDensity;
	std::uint32_t              CpuResolution = 0;

	// Interactors
	std::array<FFoliageInteractor, KFoliageMaxInteractors> Interactors{};
	std::uint32_t                                          InteractorCount = 0;

	// The interaction field: its snapped lattice state, the GPU texture's declared state and the CPU mirror
	// the fallback (and the tests) step.
	FFoliageInteractionState FieldState{};
	ERHITextureState         FieldTextureState = ERHITextureState::ShaderRead;
	bool                     bInteractionRecorded = false;
	bool                     bInteractionWarned   = false;
	std::int32_t             FieldScrollX = 0;
	std::int32_t             FieldScrollZ = 0;
	std::vector<FVec2>       CpuField;

	/// @brief The frame-block slot the CURRENT pass sequence uploaded (set by `UploadFrameBlock`).
	FRHIBufferHandle ActiveFrameBlock{};

	// Per-frame scratch (reused: no per-frame allocation).
	std::vector<FFoliageLayerPlan>     LastPlan;
	std::vector<FFoliageBladeGpu>      ScratchBlades;
	std::array<FVec4, KFoliageFrustumPlaneCount> ScratchPlanes{};
	std::uint32_t                      LastTotalCells = 0;

	mutable FFoliageStats Stats{};

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────
	//
	// All zero/false by default == "no material bound", i.e. the native scatter + wind draw, which is also
	// the ONLY path a process without `Material.dll` can take.

	/// @brief The packed `{Generation, Index}` id last requested (`0` == unbound).
	std::uint32_t MaterialInstanceId = KFoliageNoMaterialInstance;

	/// @brief The id / target shape the cached `MaterialPipeline` was resolved FOR.
	std::uint32_t     MaterialPsoInstanceId  = KFoliageNoMaterialInstance;
	ERHIFormat        MaterialPsoColorFormat = ERHIFormat::Unknown;
	ERHIFormat        MaterialPsoDepthFormat = ERHIFormat::Unknown;
	EMaterialPassType MaterialPsoPassType    = EMaterialPassType::MaterialShading;

	/// @brief The resolved PSO. Owned by `Material.dll`: destroyed by the service, never by this module.
	FRHIPipelineHandle MaterialPipeline{};

	/// @brief The service OBJECT the cached handles belong to (a hot reload replaces it -> re-resolve).
	IMaterialService* MaterialServiceAtResolution = nullptr;

	/// @brief `true` while the last resolution actually produced a live PSO.
	bool bMaterialPipelineLive = false;

	/// @brief `true` once the "material pass with no sun light" warning has been emitted (log throttle).
	bool bMaterialMissingLightWarned = false;

	/// @brief The `64 B`-stride blade strip (`KMaterialVertexStride` bytes/vertex), built lazily.
	FRHIBufferHandle MaterialVertices{};

	/// @brief The `FMaterialFrameConstants` `UBO 0` ring (288 B each), built lazily.
	std::vector<FRHIBufferHandle> MaterialFrameBlocks;
	std::size_t                   MaterialFrameCursor = 0;

	// ── W3.3: the per-instance LOD ladder and the PivotPainter wind ────────────────────────────
	//
	// Both are CLAMPED configurations the host installs (`SetLodConfig` / `SetPivotWindConfig`), and both
	// are pure value data: no GPU object, no per-frame allocation, so they are read-only on the CPU side
	// and safe to query from any thread while a frame is recorded.

	/// @brief The clamped LOD ladder (`FFoliageLodConfig` defaults until the host installs one).
	FFoliageLodConfig LodConfig{};

	/// @brief The clamped PivotPainter wind configuration.
	FFoliagePivotWindConfig PivotWindConfig{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFoliageModule::Startup(FModuleContext& Context)
{
	if (GetFoliage() != nullptr)
	{
		MAHO_LOG_ERROR("Foliage", "an IFoliageService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (placement, wind, interaction field) with no GPU at all.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<IFoliageService>(static_cast<IFoliageService*>(this)))
	{
		MAHO_LOG_ERROR("Foliage", "the IFoliageService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("Foliage",
		"installed ({} density layers, {} interactors, a {}x{} R16G16 interaction field; blade strip "
		"{} verts / {} indices, capture ring {})",
		static_cast<unsigned long long>(Config.LayerCount),
		static_cast<unsigned long long>(KFoliageMaxInteractors),
		static_cast<unsigned long long>(KFoliageInteractionResolution),
		static_cast<unsigned long long>(KFoliageInteractionResolution),
		static_cast<unsigned long long>(KFoliageBladeVertexCount),
		static_cast<unsigned long long>(KFoliageBladeIndexCount),
		static_cast<unsigned long long>(Config.MaxVisibleBlades));
	return true;
}

void FFoliageModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<IFoliageService>(static_cast<IFoliageService*>(this));
	MAHO_LOG_INFO("Foliage", "shut down (every buffer, the field texture and all pipelines released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFoliageModule::Initialize(const FFoliageConfig& InConfig)
{
	// A second `Initialize` is a legal re-configuration: the GPU side is released first so a device that
	// went away (or a hot-reloaded renderer) can never leave a stale handle behind.
	ReleaseGpuResources();
	Stats = FFoliageStats{};
	bMaterialMissingLightWarned = false;

	Config = FoliageDetail::NormalizeConfig(InConfig);
	bInitialized = true;

	// The field is a WORLD-SPACE square centred on the camera; the initial state is snapped around the
	// origin so a `GetInteractionCenter()` before the first frame is well defined.
	FieldState = FoliageSnapInteractionState(FVec2{ 0.0f, 0.0f }, Config.Interaction.WorldSize,
		Config.Interaction.Resolution);
	FieldTextureState = ERHITextureState::ShaderRead;
	bInteractionRecorded = false;
	InteractorCount = 0;

	const std::size_t FieldTexels = static_cast<std::size_t>(Config.Interaction.Resolution)
		* Config.Interaction.Resolution;
	CpuField.assign(FieldTexels, FVec2{ 0.0f, 0.0f });

	LastPlan.assign(KFoliageMaxLayers, FFoliageLayerPlan{});
	ScratchBlades.assign(Config.MaxVisibleBlades, FFoliageBladeGpu{});

	if (RHI == nullptr)
	{
		RHI = GetRHI();
	}
	if (Render == nullptr)
	{
		Render = GetRenderService();
	}
	if (RHI != nullptr && Render != nullptr && Render->IsInitialized())
	{
		if (!EnsureGpuResources())
		{
			MAHO_LOG_ERROR("Foliage", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("Foliage",
		"configured: capacity {} blades, {} layers, field {} texels over {:.1f} m, slope limit {:.2f}, "
		"wind {:.2f} m gust @ {:.2f} rad/m; gpu {} / generation {} / interaction {}",
		static_cast<unsigned long long>(Config.MaxVisibleBlades),
		static_cast<unsigned long long>(Config.LayerCount),
		static_cast<unsigned long long>(Config.Interaction.Resolution),
		static_cast<double>(Config.Interaction.WorldSize),
		static_cast<double>(Config.SlopeThreshold),
		static_cast<double>(Config.Wind.GustAmplitude),
		static_cast<double>(Config.Wind.GustFrequency),
		bGpuReady ? "ready" : "absent", bGpuReady ? "GPU" : "CPU",
		bGpuInteraction ? "GPU" : "CPU");
	return true;
}

void FFoliageModule::SetCpuTerrainSource(const FFoliageCpuTerrainSource& Source)
{
	const std::size_t Texels = static_cast<std::size_t>(Source.Resolution) * Source.Resolution;
	if (Source.Resolution == 0u || Source.Heightmap.size() < Texels)
	{
		CpuHeights.clear();
		CpuDensity.clear();
		CpuResolution = 0u;
		return;
	}
	CpuHeights.assign(Source.Heightmap.begin(), Source.Heightmap.begin()
			+ static_cast<std::ptrdiff_t>(Texels));
	if (Source.DensityMask.size() >= Texels)
	{
		CpuDensity.assign(Source.DensityMask.begin(), Source.DensityMask.begin()
				+ static_cast<std::ptrdiff_t>(Texels));
	}
	else
	{
		CpuDensity.clear();
	}
	CpuResolution = Source.Resolution;
}

void FFoliageModule::Shutdown()
{
	ReleaseGpuResources();
	CpuHeights.clear();
	CpuDensity.clear();
	CpuResolution = 0u;
	CpuField.clear();
	LastPlan.clear();
	ScratchBlades.clear();
	InteractorCount = 0;
	LastTotalCells = 0;
	bInitialized = false;
}

void FFoliageModule::SetInteractors(std::span<const FFoliageInteractor> InInteractors)
{
	const std::size_t Count = (InInteractors.size() < KFoliageMaxInteractors)
		? InInteractors.size()
		: static_cast<std::size_t>(KFoliageMaxInteractors);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Interactors[Index] = InInteractors[Index];
	}
	for (std::size_t Index = Count; Index < KFoliageMaxInteractors; ++Index)
	{
		Interactors[Index] = FFoliageInteractor{};
	}
	InteractorCount = static_cast<std::uint32_t>(Count);
}

std::span<const FFoliageInteractor> FFoliageModule::EffectiveInteractors(
	const FFoliageDrawDesc& Desc) const noexcept
{
	if (!Desc.Interactors.empty())
	{
		const std::size_t Count = (Desc.Interactors.size() < KFoliageMaxInteractors)
			? Desc.Interactors.size()
			: static_cast<std::size_t>(KFoliageMaxInteractors);
		return Desc.Interactors.first(Count);
	}
	return std::span<const FFoliageInteractor>(Interactors.data(), InteractorCount);
}

std::uint32_t FFoliageModule::PlanLayers(FVec3 CameraPos,
	std::span<FFoliageLayerPlan> OutPlans) const
{
	return FoliageDetail::PlanLayers(Config, FVec2{ CameraPos.X, CameraPos.Z }, OutPlans);
}

std::uint32_t FFoliageModule::ResolvePlan(FVec3 CameraPos, std::span<FFoliageLayerPlan> OutPlans)
{
	const std::uint32_t Count = FoliageDetail::PlanLayers(Config, FVec2{ CameraPos.X, CameraPos.Z },
		OutPlans);
	LastTotalCells = FoliageTotalCells(OutPlans.first(Count));
	Stats.TotalCells = LastTotalCells;
	if (LastPlan.size() < OutPlans.size())
	{
		LastPlan.resize(OutPlans.size(), FFoliageLayerPlan{});
	}
	for (std::size_t Index = 0; Index < LastPlan.size(); ++Index)
	{
		LastPlan[Index] = (Index < Count) ? OutPlans[Index] : FFoliageLayerPlan{};
	}
	return Count;
}

std::uint32_t FFoliageModule::PlaceBladesCpu(const FFoliageDrawDesc& Desc,
	std::span<FFoliageBladeGpu> Out) const
{
	if (!bInitialized || Out.empty())
	{
		return 0u;
	}
	std::array<FFoliageLayerPlan, KFoliageMaxLayers> Plans{};
	const std::uint32_t Count = FoliageDetail::PlanLayers(Config, FVec2{ Desc.CameraPos.X,
			Desc.CameraPos.Z }, std::span<FFoliageLayerPlan>(Plans.data(), Plans.size()));

	std::array<FVec4, KFoliageFrustumPlaneCount> Planes{};
	FoliageExtractFrustumPlanes(Desc.ViewProj, std::span<FVec4>(Planes.data(), Planes.size()));

	return FoliageDetail::GenerateBladesCpu(Config,
		std::span<const FFoliageLayerPlan>(Plans.data(), Count), std::span<const float>(CpuHeights),
		std::span<const std::uint8_t>(CpuDensity), CpuResolution,
		std::span<const FVec4>(Planes.data(), Planes.size()), Desc.CameraPos, Out);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFoliageModule::CreateBladeMesh(IRHI& Rhi)
{
	// The strip: `KFoliageBladeSegments + 1` rows of two corners, `(side, height fraction)`.
	std::array<FVec2, KFoliageBladeVertexCount> Vertices{};
	const float Rows = static_cast<float>(KFoliageBladeSegments);
	for (std::uint32_t Row = 0; Row <= KFoliageBladeSegments; ++Row)
	{
		const float HeightFraction = static_cast<float>(Row) / Rows;
		Vertices[static_cast<std::size_t>(Row) * 2u + 0u] = FVec2{ -1.0f, HeightFraction };
		Vertices[static_cast<std::size_t>(Row) * 2u + 1u] = FVec2{ 1.0f, HeightFraction };
	}

	// Two counter-clockwise triangles per segment. With `CullMode::None` the winding is cosmetic, but a
	// consistent one keeps a depth pre-pass / shadow pass correct the day a consumer adds it.
	std::array<std::uint32_t, KFoliageBladeIndexCount> Indices{};
	std::uint32_t                                      Cursor = 0;
	for (std::uint32_t Row = 0; Row < KFoliageBladeSegments; ++Row)
	{
		const std::uint32_t V00 = Row * 2u;
		const std::uint32_t V10 = V00 + 1u;
		const std::uint32_t V01 = V00 + 2u;
		const std::uint32_t V11 = V00 + 3u;
		Indices[Cursor++] = V00;
		Indices[Cursor++] = V01;
		Indices[Cursor++] = V11;
		Indices[Cursor++] = V00;
		Indices[Cursor++] = V11;
		Indices[Cursor++] = V10;
	}

	FRHIBufferDesc VertexDesc{};
	VertexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FVec2)) * Vertices.size();
	VertexDesc.Usage = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
	VertexDesc.Memory = ERHIMemoryUsage::CpuToGpu;
	VertexDesc.DebugName = "Foliage.BladeVertices";
	BladeVertices = Rhi.CreateBuffer(VertexDesc);

	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Indices.size();
	IndexDesc.Usage = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory = ERHIMemoryUsage::CpuToGpu;
	IndexDesc.DebugName = "Foliage.BladeIndices";
	BladeIndices = Rhi.CreateBuffer(IndexDesc);

	if (!BladeVertices.IsValid() || !BladeIndices.IsValid())
	{
		MAHO_LOG_ERROR("Foliage", "the blade strip buffers could not be created");
		return false;
	}
	const bool bVertices = Rhi.UploadBuffer(BladeVertices,
		std::as_bytes(std::span<const FVec2>(Vertices.data(), Vertices.size())));
	const bool bIndices = Rhi.UploadBuffer(BladeIndices,
		std::as_bytes(std::span<const std::uint32_t>(Indices.data(), Indices.size())));
	if (!bVertices || !bIndices)
	{
		MAHO_LOG_ERROR("Foliage", "the blade strip upload failed");
		return false;
	}
	return true;
}

bool FFoliageModule::EnsureGpuResources()
{
	if (bGpuReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr || !Render->IsInitialized())
	{
		return false;
	}
	IRHI& Rhi = *RHI;

	// ── 0) Which path is available? ───────────────────────────────────────────────────────────────
	// The Vulkan 1.3 Core baseline always exposes `DrawIndexedIndirect`, so GPU Compute is the ONLY
	// generator. The interaction field additionally needs `shaderStorageImageExtendedFormats`
	// (R16G16_SFloat is not a mandatory storage format); without it the field stays CPU-side and the
	// meadow simply has no footprints.
	const FRHICapabilities& Caps = Rhi.GetCapabilities();
	bGpuInteraction = Caps.bExtendedStorageImageFormats && Config.Interaction.bEnabled;

	if (!CreateBladeMesh(Rhi))
	{
		return false;
	}

	// ── 1) The compact blade buffer ───────────────────────────────────────────────────────────────
	// Device-local and only ever written by the compute pass; the host never touches the blade records.
	const std::uint64_t BladeBytes =
		static_cast<std::uint64_t>(Config.MaxVisibleBlades) * KFoliageBladeGpuBytes;
	FRHIBufferDesc BladeDesc{};
	BladeDesc.SizeBytes = BladeBytes;
	BladeDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	BladeDesc.Memory = ERHIMemoryUsage::GpuOnly;
	BladeDesc.DebugName = "Foliage.VisibleBlades";
	BladeBuffer = Rhi.CreateBuffer(BladeDesc);
	if (!BladeBuffer.IsValid())
	{
		MAHO_LOG_ERROR("Foliage", "the {} byte blade buffer could not be created",
			static_cast<unsigned long long>(BladeBytes));
		return false;
	}

	// ── 2) The indirect argument buffer (one `FRHIDrawIndexedIndirectCommand`) ────────────────────
	FRHIBufferDesc ArgsDesc{};
	ArgsDesc.SizeBytes = KFoliageIndirectArgsBytes;
	ArgsDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
		| ERHIBufferUsage::TransferDst;
	ArgsDesc.Memory = ERHIMemoryUsage::GpuOnly;
	ArgsDesc.DebugName = "Foliage.IndirectArgs";
	IndirectArgs = Rhi.CreateBuffer(ArgsDesc);
	if (!IndirectArgs.IsValid())
	{
		MAHO_LOG_ERROR("Foliage", "the indirect argument buffer could not be created");
		return false;
	}
	{
		// A valid, empty command so the very first frame's draw is well formed even before the reset.
		std::array<std::byte, KFoliageIndirectArgsBytes> Empty{};
		FRHIDrawIndexedIndirectCommand Zero{};
		Zero.IndexCount = KFoliageBladeIndexCount;
		Zero.InstanceCount = 0u;
		std::memcpy(Empty.data(), &Zero, sizeof(Zero));
		if (!Rhi.UploadBuffer(IndirectArgs, std::as_bytes(std::span<const std::byte>(Empty))))
		{
			MAHO_LOG_ERROR("Foliage", "the indirect argument buffer could not be initialised");
			return false;
		}
	}

	// ── 3) The interaction field texture (`R16G16_SFloat`, 128x128) ───────────────────────────────
	FRHITextureDesc FieldDesc{};
	FieldDesc.Width = Config.Interaction.Resolution;
	FieldDesc.Height = Config.Interaction.Resolution;
	FieldDesc.MipLevels = 1;
	FieldDesc.Format = ERHIFormat::R16G16_SFloat;
	FieldDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| (bGpuInteraction ? ERHITextureUsage::Storage : ERHITextureUsage::None);
	FieldDesc.DebugName = "Foliage.InteractionRT";
	InteractionTexture = Rhi.CreateTexture(FieldDesc);
	if (!InteractionTexture.IsValid())
	{
		MAHO_LOG_ERROR("Foliage", "the interaction field texture could not be created");
		return false;
	}
	{
		// Zero-fill so a `ShaderRead` sample before the first interaction pass is a defined zero rather than
		// uninitialised memory. This is an INIT-time blocking upload, exactly like the terrain's height map.
		std::vector<std::byte> Zeros(static_cast<std::size_t>(FieldDesc.Width) * FieldDesc.Height * 4u,
			std::byte{ 0 });
		if (!Rhi.UploadTexture(InteractionTexture, std::as_bytes(std::span<const std::byte>(Zeros))))
		{
			MAHO_LOG_ERROR("Foliage", "the interaction field texture could not be initialised");
			return false;
		}
	}
	FieldTextureState = ERHITextureState::ShaderRead;

	// ── 4) The per-frame uniform ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ────────────
	// The size is the GENERATED block size of `FoliageFrame.block` (`KFoliageBlockBytes`, 1408 B), not a
	// copy of `sizeof`: the bytes the GPU reads and the `layout(std140)` offsets it reads them with are the
	// same arithmetic, and the `static_assert` in `IFoliage.h` proves the mirror agrees.
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(FoliageDetail::KFoliageBlockBytes);
	for (std::size_t Slot = 0; Slot < KFoliageFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = BlockBytes;
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Foliage.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Foliage", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	// ── 5) The GLSL -> SPIR-V bridge (the shader-program library owns it; this plugin never sees a
	//       GLSL compiler) ───────────────────────────────────────────────────────────────────────────
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Foliage",
			"the blade stages cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	std::vector<std::uint32_t> GenerateSpirv;
	std::vector<std::uint32_t> InteractionSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::array<std::vector<std::uint32_t>, KFoliageDrawVariants> VertexSpirv{};
	if (!ShaderLib->AcquireGlslStage(FoliageShaders::BuildGenerateGlsl(), EShaderStageType::Compute,
			"Foliage.Generate", GenerateSpirv)
		|| !ShaderLib->AcquireGlslStage(FoliageShaders::BuildFragmentGlsl(),
			EShaderStageType::Fragment, "Foliage.Blades", FragmentSpirv))
	{
		MAHO_LOG_ERROR("Foliage", "the generate kernel or the blade pixel stage failed to compile");
		return false;
	}
	for (std::uint32_t Variant = 0; Variant < KFoliageDrawVariants; ++Variant)
	{
		const char* const VertexName = (Variant != 0u) ? "Foliage.BladesVertices+Ground"
													  : "Foliage.BladesVertices";
		if (!ShaderLib->AcquireGlslStage(FoliageShaders::BuildVertexGlsl(Variant != 0u),
				EShaderStageType::Vertex, VertexName, VertexSpirv[Variant]))
		{
			MAHO_LOG_ERROR("Foliage", "blade vertex variant {} failed to compile to SPIR-V",
				static_cast<unsigned long long>(Variant));
			return false;
		}
	}
	if (bGpuInteraction
		&& !ShaderLib->AcquireGlslStage(FoliageShaders::BuildInteractionGlsl(),
			EShaderStageType::Compute, "Foliage.Interaction", InteractionSpirv))
	{
		MAHO_LOG_ERROR("Foliage", "the interaction kernel failed to compile to SPIR-V");
		return false;
	}

	// ── 6) The generate kernel ────────────────────────────────────────────────────────────────────
	FRHIComputePipelineDesc GenerateDesc{};
	GenerateDesc.ComputeSpirv = std::span<const std::uint32_t>(GenerateSpirv.data(),
		GenerateSpirv.size());
	GenerateDesc.PushConstantBytes = FoliageDetail::KFoliageGeneratePushBlockBytes;
	GenerateDesc.UniformBindingCount = 1;        // 0 = the frame block
	GenerateDesc.SampledTextureBindingCount = 2; // 4 = height map, 5 = density mask
	// Two Set 0 storage buffers: slot 0 is the blade list (`binding 12`), slot 1 the indirect arguments.
	// The shader reads the second slot as `FOLIAGE_ARGS_BINDING`, which `BuildGenerateGlsl` defines from
	// THIS slot index through `KStorageBufferBindingBase` -- see `FoliageShaders.h`.
	GenerateDesc.StorageBufferBindingCount = 2;
	GenerateDesc.DebugName = "Foliage.Generate";
	GeneratePipeline = Rhi.CreateComputePipeline(GenerateDesc);

	// ── 7) The interaction kernel ─────────────────────────────────────────────────────────────────
	if (bGpuInteraction)
	{
		FRHIComputePipelineDesc InteractionDesc{};
		InteractionDesc.ComputeSpirv = std::span<const std::uint32_t>(InteractionSpirv.data(),
			InteractionSpirv.size());
		InteractionDesc.PushConstantBytes = FoliageDetail::KFoliageInteractionPushBlockBytes;
		InteractionDesc.UniformBindingCount = 1;       // 0 = the frame block (the interactor table)
		// ONE Set 0 storage buffer: the indirect arguments occupy slot 0 (`binding 12`) in this pass --
		// the same `.block`, a different slot, and the assembler spells the derived number.
		InteractionDesc.StorageBufferBindingCount = 1;
		InteractionDesc.StorageImageBindingCount = 1;  // 16 = the field
		InteractionDesc.DebugName = "Foliage.Interaction";
		InteractionPipeline = Rhi.CreateComputePipeline(InteractionDesc);
	}

	// ── 8) The two draw variants (`+Ground`) ──────────────────────────────────────────────────────
	const FRHIVertexBinding   Binding{ 0u, static_cast<std::uint32_t>(sizeof(FVec2)), false };
	const FRHIVertexAttribute Attribute{ 0u, 0u, ERHIVertexFormat::Float2, 0u };
	const std::span<const FRHIVertexBinding>   Bindings(&Binding, 1);
	const std::span<const FRHIVertexAttribute> Attributes(&Attribute, 1);

	for (std::uint32_t Variant = 0; Variant < KFoliageDrawVariants; ++Variant)
	{
		FRHIGraphicsPipelineDesc DrawDesc{};
		DrawDesc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv[Variant].data(),
			VertexSpirv[Variant].size());
		DrawDesc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv.data(),
			FragmentSpirv.size());
		DrawDesc.VertexBindings = Bindings;
		DrawDesc.VertexAttributes = Attributes;
		DrawDesc.ColorFormat = Config.ColorFormat;
		DrawDesc.DepthFormat = Config.DepthFormat;
		// The geometry / wind / material state all lives in the frame block; the TWO ambient inputs (the
		// sky's irradiance and the ground's albedo) travel in this push block because the frame block is a
		// frozen 1408-byte ABI (`FFoliageBladePush` explains why).
		DrawDesc.PushConstantBytes = FoliageDetail::KFoliageBladePushBlockBytes;
		DrawDesc.UniformBindingCount = 1; // 0 = the frame block
		// 4 = the interaction field, 5 = the optional ground colour.
		DrawDesc.SampledTextureBindingCount = 1u + ((Variant != 0u) ? 1u : 0u);
		DrawDesc.StorageBufferBindingCount = 1; // 12 = the compact blade list
		DrawDesc.CullMode = ERHICullMode::None;
		// Reverse-Z: near == 1.0, far == 0.0, so a nearer fragment has the GREATER depth.
		DrawDesc.DepthCompareOp = ERHICompareOp::Greater;
		DrawDesc.bDepthTest = true;
		DrawDesc.bDepthWrite = true;
		DrawDesc.DebugName = (Variant != 0u) ? "Foliage.Blades+Ground" : "Foliage.Blades";
		DrawPipelines[Variant] = Rhi.CreateGraphicsPipeline(DrawDesc);
		if (!DrawPipelines[Variant].IsValid())
		{
			MAHO_LOG_ERROR("Foliage", "draw variant {} could not be created",
				static_cast<unsigned long long>(Variant));
			return false;
		}
	}

	if (!GeneratePipeline.IsValid() || (bGpuInteraction && !InteractionPipeline.IsValid()))
	{
		MAHO_LOG_ERROR("Foliage", "one of the foliage compute pipelines could not be created");
		return false;
	}

	// The CPU mirror is only stepped when the GPU cannot write the field; keeping it allocated makes the
	// state machine identical on both paths.
	if (CpuField.size() != static_cast<std::size_t>(Config.Interaction.Resolution)
			* Config.Interaction.Resolution)
	{
		CpuField.assign(static_cast<std::size_t>(Config.Interaction.Resolution)
				* Config.Interaction.Resolution, FVec2{ 0.0f, 0.0f });
	}

	Stats.bGpuGeneration = true;
	Stats.bGpuInteraction = bGpuInteraction;
	Stats.MaxVisibleBlades = Config.MaxVisibleBlades;
	bGpuReady = true;
	++Stats.GpuInitializations;
	return true;
}

void FFoliageModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIPipelineHandle& Pipeline : DrawPipelines)
		{
			if (Pipeline.IsValid())
			{
				Rhi.DestroyPipeline(Pipeline);
			}
			Pipeline = FRHIPipelineHandle{};
		}
		if (GeneratePipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(GeneratePipeline);
			GeneratePipeline = FRHIComputePipelineHandle{};
		}
		if (InteractionPipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(InteractionPipeline);
			InteractionPipeline = FRHIComputePipelineHandle{};
		}
		for (FRHIBufferHandle& Block : FrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
		if (BladeVertices.IsValid())
		{
			Rhi.DestroyBuffer(BladeVertices);
		}
		if (BladeIndices.IsValid())
		{
			Rhi.DestroyBuffer(BladeIndices);
		}
		if (BladeBuffer.IsValid())
		{
			Rhi.DestroyBuffer(BladeBuffer);
		}
		if (IndirectArgs.IsValid())
		{
			Rhi.DestroyBuffer(IndirectArgs);
		}
		if (InteractionTexture.IsValid())
		{
			Rhi.DestroyTexture(InteractionTexture);
		}
	}

	// The Stage 3A bridge owns ONLY its own buffers: the material PSOs are the service's property.
	ReleaseMaterialResources();

	FrameBlocks.clear();
	FrameCursor = 0;
	BladeVertices = FRHIBufferHandle{};
	BladeIndices = FRHIBufferHandle{};
	BladeBuffer = FRHIBufferHandle{};
	IndirectArgs = FRHIBufferHandle{};
	InteractionTexture = FRHITextureHandle{};
	FieldTextureState = ERHITextureState::ShaderRead;
	bInteractionRecorded = false;
	bGpuInteraction = false;
	Stats.bGpuGeneration = false;
	Stats.bGpuInteraction = false;
	bGpuReady = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FFoliageModule::FillGpuFrame(const FFoliageDrawDesc& Desc, FFoliageGpuFrame& OutFrame,
	std::span<const FFoliageInteractor> Effective) const noexcept
{
	OutFrame.ViewProj = Desc.ViewProj;
	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z,
		Desc.TimeSeconds };

	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z,
		(Desc.SunIntensity > 0.0f) ? Desc.SunIntensity : 0.0f };

	OutFrame.WorldParams = FVec4{ Config.WorldSizeX, Config.WorldSizeZ,
		(Config.WorldSizeX > 0.0f) ? (1.0f / Config.WorldSizeX) : 0.0f,
		(Config.WorldSizeZ > 0.0f) ? (1.0f / Config.WorldSizeZ) : 0.0f };
	OutFrame.FieldParams = FVec4{ FieldState.Center.X, FieldState.Center.Y, FieldState.WorldSize,
		(FieldState.Resolution > 0u) ? (1.0f / static_cast<float>(FieldState.Resolution)) : 0.0f };
	OutFrame.FieldScroll = FVec4{ static_cast<float>(FieldScrollX), static_cast<float>(FieldScrollZ),
		Desc.DeltaSeconds, Config.Interaction.RecoverySpeed };
	OutFrame.BladeParams = FVec4{ Config.BladeHeight, Config.BladeWidth, Config.TipSharpness,
		Config.Interaction.Strength };
	OutFrame.WindParams = FVec4{ Config.Wind.GustAmplitude, Config.Wind.GustFrequency,
		Config.Wind.GustSpeed, Config.Wind.SwayAmplitude };
	OutFrame.WindDirection = FVec4{ Config.Wind.Direction.X, Config.Wind.Direction.Y,
		Config.Wind.SwayFrequency, Config.Wind.SwaySpeed };
	OutFrame.TintRoot = FVec4{ Config.RootTint.X, Config.RootTint.Y, Config.RootTint.Z,
		Config.TranslucencyStrength };
	OutFrame.TintTip = FVec4{ Config.TipTint.X, Config.TipTint.Y, Config.TipTint.Z,
		Config.Wind.Droop };
	OutFrame.Translucency = FVec4{ Config.TranslucencyColor.X, Config.TranslucencyColor.Y,
		Config.TranslucencyColor.Z, 0.0f };
	OutFrame.GroundBlend = FVec4{ Config.GroundColorBlend, Config.GroundColorUvScale,
		Config.TranslucencyPower, Config.Interaction.MaxBend };
	OutFrame.Counts = FVec4{ static_cast<float>(Effective.size()),
		static_cast<float>(Config.MaxVisibleBlades), Config.SlopeThreshold, Config.DensityScale };
	OutFrame.TerrainParams = FVec4{ Config.WaterLevel, Config.WaterClearance,
		(Config.HeightmapResolution > 0u)
			? (Config.WorldSizeX / static_cast<float>(Config.HeightmapResolution))
			: 1.0f,
		Config.BendStrength };

	// The six planes of THIS frame's view: the generator's cull and the CPU fallback's cull are the same
	// test on the same numbers, so the two paths cannot disagree about what is on screen.
	std::array<FVec4, KFoliageFrustumPlaneCount> Planes{};
	FoliageExtractFrustumPlanes(Desc.ViewProj, std::span<FVec4>(Planes.data(), Planes.size()));
	OutFrame.FrustumPlanes = Planes;

	for (std::size_t Index = 0; Index < KFoliageMaxInteractors; ++Index)
	{
		if (Index < Effective.size())
		{
			const FFoliageInteractor& Interactor = Effective[Index];
			OutFrame.InteractorPositions[Index] = FVec4{ Interactor.WorldPos.X, Interactor.WorldPos.Y,
				Interactor.WorldPos.Z, (Interactor.Radius > 0.0f) ? Interactor.Radius : 0.0f };
			OutFrame.InteractorStrengths[Index] = FVec4{ (Interactor.Strength > 0.0f)
					? Interactor.Strength
					: 0.0f,
				0.0f, 0.0f, 0.0f };
		}
		else
		{
			OutFrame.InteractorPositions[Index] = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
			OutFrame.InteractorStrengths[Index] = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		}
	}
}

bool FFoliageModule::BuildGpuFrame(const FFoliageDrawDesc& Desc, FFoliageGpuFrame& OutFrame)
{
	if (!bInitialized)
	{
		return false;
	}
	FillGpuFrame(Desc, OutFrame, EffectiveInteractors(Desc));
	return true;
}

FRHIBufferHandle FFoliageModule::UploadFrameBlock(IRHI& Rhi, const FFoliageGpuFrame& Frame)
{
	if (FrameBlocks.empty())
	{
		return FRHIBufferHandle{};
	}
	const std::size_t Slot = FrameCursor % FrameBlocks.size();
	++FrameCursor;
	const FRHIBufferHandle Block = FrameBlocks[Slot];
	// `CpuToGpu` + `UploadBuffer` is a plain `memcpy` into persistently mapped memory: it never increments
	// the RHI's blocking-upload counter and never waits for the device.
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FFoliageGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	// Every pass of this frame sequence binds THIS slot: a pass never has to recompute the ring index.
	ActiveFrameBlock = Block;
	return Block;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFoliageModule::RecordInteractionPass(IRHI& Rhi, IRHICommandList& List,
	const FFoliageDrawDesc& Desc)
{
	if (!bGpuReady || !InteractionTexture.IsValid())
	{
		return false;
	}

	const std::span<const FFoliageInteractor> ActiveInteractors = EffectiveInteractors(Desc);

	// The whole-texel scroll: the field centre is snapped to the lattice and the delta is expressed in
	// TEXELS, so the shader can re-project the previous square with an integer imageLoad offset.
	const FFoliageInteractionState Previous = FieldState;
	const FFoliageInteractionState Next = FoliageSnapInteractionState(FVec2{ Desc.CameraPos.X,
			Desc.CameraPos.Z }, Config.Interaction.WorldSize, Config.Interaction.Resolution);
	const std::int32_t ScrollX = Next.OriginX - Previous.OriginX;
	const std::int32_t ScrollZ = Next.OriginZ - Previous.OriginZ;
	FieldScrollX = ScrollX;
	FieldScrollZ = ScrollZ;

	FFoliageGpuFrame Frame{};
	FillGpuFrame(Desc, Frame, ActiveInteractors);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	if (bGpuInteraction && InteractionPipeline.IsValid())
	{
		// The field is a storage image here: `ShaderRead -> StorageWrite` on the way in and the inverse on
		// the way out (`RecordFoliagePass` does that half), so a draw that samples it is always ordered.
		List.TransitionTexture(InteractionTexture, FieldTextureState, ERHITextureState::StorageWrite);
		// The reset is written by this dispatch, so the previous draw's indirect read must retire first.
		List.BufferBarrier(IndirectArgs, ERHIBufferState::IndirectRead,
			ERHIBufferState::StorageReadWrite);

		FFoliageInteractionPush Push{};
		Push.Resolution = static_cast<std::int32_t>(Next.Resolution);
		Push.InteractorCount = static_cast<std::int32_t>(ActiveInteractors.size());
		Push.ResetArgs = 1;
		Push.DeltaSeconds = Desc.DeltaSeconds;
		Push.RecoverySpeed = Config.Interaction.RecoverySpeed;
		Push.FieldWorldSize = Next.WorldSize;
		Push.MaxBend = Config.Interaction.MaxBend;
		Push.CenterX = Next.Center.X;
		Push.CenterZ = Next.Center.Y;
		Push.TexelOffsetX = static_cast<float>(ScrollX);
		Push.TexelOffsetZ = static_cast<float>(ScrollZ);
		Push.Strength = Config.Interaction.Strength;

		const std::uint32_t Groups = (Next.Resolution + KFoliageGroupSize - 1u) / KFoliageGroupSize;
		List.BindComputePipeline(InteractionPipeline);
		List.BindUniformBuffer(FoliageDetail::KFoliageBinding, Block);
		// Slot 0 of THIS pass is the indirect arguments (`FoliageShaders::KFoliageInteractionArgsSlot`),
		// the very slot the generated declaration's `FOLIAGE_ARGS_BINDING` was derived from.
		List.BindStorageBuffer(FoliageShaders::KFoliageInteractionArgsSlot, IndirectArgs);
		List.BindStorageTexture(0, InteractionTexture);
		List.PushComputeConstants(InteractionPipeline, 0u,
			FoliageDetail::KFoliageInteractionPushBlockBytes, &Push);
		List.Dispatch(Groups, Groups, 1u);

		FieldTextureState = ERHITextureState::StorageWrite;
		++Stats.InteractionPasses;
	}
	else
	{
		// No storage-image support: the field stays a CPU value, the shader samples zeros and the meadow
		// simply has no footprints. The state machine still advances, so a device that gains the
		// capability mid-session cannot observe a stale lattice.
		if (!bInteractionWarned)
		{
			bInteractionWarned = true;
			MAHO_LOG_WARN("Foliage",
				"this device does not expose shaderStorageImageExtendedFormats: the {}x{} R16G16 interaction "
				"field stays CPU-side and the meadow draws without footprints",
				static_cast<unsigned long long>(Config.Interaction.Resolution),
				static_cast<unsigned long long>(Config.Interaction.Resolution));
		}
		(void)FoliageStepInteractionFieldCpu(std::span<FVec2>(CpuField), FieldState,
			FVec2{ Desc.CameraPos.X, Desc.CameraPos.Z }, Desc.DeltaSeconds, Config.Interaction,
			ActiveInteractors);
	}

	if (bGpuInteraction)
	{
		FieldState = Next;
	}
	Stats.InteractorsApplied = static_cast<std::uint32_t>(ActiveInteractors.size());
	bInteractionRecorded = true;
	return true;
}

bool FFoliageModule::RecordGeneratePass(IRHI& Rhi, IRHICommandList& List,
	const FFoliageDrawDesc& Desc)
{
	if (!bGpuReady || !BladeBuffer.IsValid())
	{
		return false;
	}

	std::array<FFoliageLayerPlan, KFoliageMaxLayers> Plans{};
	const std::uint32_t LayerCount = ResolvePlan(Desc.CameraPos,
		std::span<FFoliageLayerPlan>(Plans.data(), Plans.size()));

	{
		// The previous frame's vertex stage read this buffer; this frame's dispatch overwrites it.
		List.BufferBarrier(BladeBuffer, ERHIBufferState::ShaderRead,
			ERHIBufferState::StorageReadWrite);
		// The interaction pass RESET `instanceCount` a moment ago: the atomic appends below must observe that
		// reset, so the two dispatches need an explicit write-after-write dependency between them.
		List.BufferBarrier(IndirectArgs, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);

		// The generate kernels read the frame block, so the pass uploads its own slot (a 1408-byte memcpy
		// into mapped memory -- still a zero blocking upload).
		FFoliageGpuFrame Frame{};
		FillGpuFrame(Desc, Frame, EffectiveInteractors(Desc));
		const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
		if (!Block.IsValid())
		{
			return false;
		}

		List.BindComputePipeline(GeneratePipeline);
		for (std::uint32_t Index = 0; Index < LayerCount; ++Index)
		{
			const FFoliageLayerPlan& Plan = Plans[Index];
			if (Plan.CountX == 0u || Plan.CountZ == 0u || !(Plan.DensityScale > 0.0f))
			{
				continue;
			}
			FFoliageGeneratePush Push{};
			Push.LayerIndex = static_cast<std::int32_t>(Plan.Layer);
			Push.CountX = static_cast<std::int32_t>(Plan.CountX);
			Push.CountZ = static_cast<std::int32_t>(Plan.CountZ);
			Push.Seed = Plan.Seed;
			Push.CenterX = Plan.CenterX;
			Push.CenterZ = Plan.CenterZ;
			Push.Spacing = Plan.Spacing;
			Push.Jitter = Config.Jitter;
			Push.InnerRadius = Plan.InnerRadius;
			Push.OuterRadius = Plan.OuterRadius;
			Push.FadeStart = Plan.FadeStart;
			Push.FadeEnd = Plan.FadeEnd;
			Push.LayerDensity = Plan.DensityScale;
			Push.BladeScaleMin = Config.BladeScaleMin;
			Push.BladeScaleMax = Config.BladeScaleMax;
			Push.MaxBlades = static_cast<std::int32_t>(Config.MaxVisibleBlades);

			List.BindUniformBuffer(FoliageDetail::KFoliageBinding, Block);
			List.BindSampledTexture(0, Desc.HeightmapTexture, ERHISamplerType::LinearClamp);
			List.BindSampledTexture(1, Desc.DensityMaskTexture, ERHISamplerType::NearestClamp);
			// Slot 0 = the blade list, slot 1 = the indirect arguments
			// (`FoliageShaders::KFoliageGenerateArgsSlot`): the generated declaration derives its
			// `binding` from these same slots, so the append target and the descriptor agree by
			// construction.
			List.BindStorageBuffer(0, BladeBuffer);
			List.BindStorageBuffer(FoliageShaders::KFoliageGenerateArgsSlot, IndirectArgs);
			List.PushComputeConstants(GeneratePipeline, 0u,
				FoliageDetail::KFoliageGeneratePushBlockBytes, &Push);
			List.Dispatch((Plan.CountX + KFoliageGroupSize - 1u) / KFoliageGroupSize,
				(Plan.CountZ + KFoliageGroupSize - 1u) / KFoliageGroupSize, 1u);
			++Stats.GeneratePasses;
		}
		// The draw's vertex stage reads the blades, the indirect processor reads the arguments.
		List.BufferBarrier(BladeBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::ShaderRead);
		List.BufferBarrier(IndirectArgs, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::IndirectRead);
	}

	Stats.TotalCells = LastTotalCells;
	return true;
}

bool FFoliageModule::RecordFoliagePass(IRHI& Rhi, IRHICommandList& List,
	const FFoliageDrawDesc& Desc)
{
	if (!bGpuReady || !Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid()
		|| Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}
	if (!Desc.HeightmapTexture.IsValid() || !Desc.DensityMaskTexture.IsValid())
	{
		return false;
	}

	// The interaction pass is the frame's first dispatch (it owns the argument reset), so a host that only
	// ever calls this recorder still gets a correctly reset accumulator.
	if (!bInteractionRecorded)
	{
		if (!RecordInteractionPass(Rhi, List, Desc))
		{
			return false;
		}
	}

	if (Desc.bCpuPlanCrossCheck)
	{
		// The GPU-vs-CPU cross-check: the same plan, the same hash, the same filters -- a second generator
		// that must agree with the dispatch to within a handful of borderline cells.
		Stats.CpuPlannedBlades = PlaceBladesCpu(Desc,
			std::span<FFoliageBladeGpu>(ScratchBlades.data(), ScratchBlades.size()));
	}

	if (!RecordGeneratePass(Rhi, List, Desc))
	{
		return false;
	}

	// ── Stage 3A: the `Plugins/Rendering/Material` route ───────────────────────────────────────────────────
	//
	// Taken ONLY while a material instance is bound AND its `FoliageInstanced` permutation resolved for the
	// formats this module was configured with. `RecordInteractionPass` / `RecordGeneratePass` above still
	// ran: the GPU scatter remains the authority on how MANY blades exist. The material's generated vertex
	// stage applies the wind (its `vertexOffsetCode`) and its fragment stage writes the `{InstanceId + 1,
	// MaterialFlags}` VISIBILITY pair, which the material's tile-binned compute resolve shades into PURE
	// LINEAR HDR `SceneColor`. Everything else falls through to the native draw below and is COUNTED.
	if (IsFoliageMaterialInstanceIdBound(MaterialInstanceId))
	{
		if (EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat)
			&& EnsureMaterialDrawResources(Rhi) && RecordMaterialFoliagePass(Rhi, List, Desc))
		{
			bInteractionRecorded = false;
			return true;
		}
		++Stats.MaterialFallbacks;
	}

	const bool bGroundColor = Desc.GroundColorTexture.IsValid();
	const FRHIPipelineHandle Pipeline = DrawPipelines[FoliageVariantOf(bGroundColor)];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	const FRHIBufferHandle Block = ActiveFrameBlock;
	if (!Block.IsValid())
	{
		// `RecordGeneratePass` uploads this sequence's block, so this only guards a partial setup.
		return false;
	}

	// The field was left in `StorageWrite` by the interaction pass; the vertex stage samples it.
	if (FieldTextureState != ERHITextureState::ShaderRead)
	{
		List.TransitionTexture(InteractionTexture, FieldTextureState, ERHITextureState::ShaderRead);
		FieldTextureState = ERHITextureState::ShaderRead;
	}

	List.TransitionTexture(Desc.ColorTarget, Desc.ColorCurrentState, ERHITextureState::ColorAttachment);
	List.TransitionTexture(Desc.DepthTarget, Desc.DepthCurrentState,
		ERHITextureState::DepthStencilAttachment);

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture = Desc.ColorTarget;
	ColorAttachment.LoadOp = Desc.bClearColor ? ERHILoadOp::Clear : ERHILoadOp::Load;
	ColorAttachment.StoreOp = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = Desc.ClearColor;

	FRHIRenderingDepthAttachment DepthAttachment{};
	DepthAttachment.Texture = Desc.DepthTarget;
	DepthAttachment.LoadOp = Desc.bClearDepth ? ERHILoadOp::Clear : ERHILoadOp::Load;
	DepthAttachment.StoreOp = ERHIStoreOp::Store;
	DepthAttachment.ClearDepth = Desc.ClearDepth;

	FRHIRenderingInfo Info{};
	Info.RenderArea = Desc.Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	Info.DepthAttachment = &DepthAttachment;

	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);

	// The two ambient inputs of the shading model, straight from the caller: the sky's irradiance and the
	// ground's albedo. Nothing here is an engine constant -- a caller that installs no sky producer passes
	// `{0, 0, 0}` / `0` and the meadow simply has no ambient light (`FFoliageDrawDesc` documents it).
	// ORDER: `PushConstants` resets the deferred Set 0 bindings, so it goes FIRST (see `FFoliageBladePush`).
	FFoliageBladePush BladePush{};
	BladePush.SkyIrradiance = FVec4{ (std::max)(Desc.SkyIrradiance.X, 0.0f),
		(std::max)(Desc.SkyIrradiance.Y, 0.0f), (std::max)(Desc.SkyIrradiance.Z, 0.0f), 0.0f };
	BladePush.GroundParams = FVec4{ (std::max)(Desc.GroundAlbedo, 0.0f), 0.0f, 0.0f, 0.0f };
	List.PushConstants(Pipeline, 0u, FoliageDetail::KFoliageBladePushBlockBytes, &BladePush);

	List.BindUniformBuffer(FoliageDetail::KFoliageBinding, Block);
	// The field: bilinear, because a footprint is a smooth field and its texels are half a metre apart.
	List.BindSampledTexture(0, InteractionTexture, ERHISamplerType::LinearClamp);
	if (bGroundColor)
	{
		List.BindSampledTexture(1, Desc.GroundColorTexture, ERHISamplerType::LinearClamp);
	}
	List.BindStorageBuffer(0, BladeBuffer);
	List.BindVertexBuffer(0, BladeVertices);
	List.BindIndexBuffer(BladeIndices, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);

	// ONE draw for the whole sea: the instance count was decided on the GPU.
	List.DrawIndexedIndirect(IndirectArgs, 0ull, 1u);
	++Stats.IndirectDraws;
	List.EndRendering();

	++Stats.FoliagePasses;
	bInteractionRecorded = false;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Stage 3A: the `Plugins/Rendering/Material` bridge
// ══════════════════════════════════════════════════════════════════════════════════════════════════

IMaterialService* FFoliageModule::ProbeMaterialService() noexcept
{
	// HEADER-ONLY and null-checking: `GetMaterialService()` walks the service registry, so this plugin
	// links no `Material.lib` and a cook / CLI / server process without the plugin simply gets `nullptr`.
	return Maho::GetMaterialService();
}

void FFoliageModule::SetMaterialInstance(std::uint32_t InMaterialInstanceId)
{
	const std::uint32_t Requested = IsFoliageMaterialInstanceIdBound(InMaterialInstanceId)
		? InMaterialInstanceId
		: KFoliageNoMaterialInstance;
	// A LIVE binding is part of the idempotency contract: `Shutdown()` drops the PSO and the live flag but
	// keeps the requested id, so re-binding the SAME instance after a re-`Initialize` must re-resolve
	// instead of early-returning into a permanently native path (see the identical Terrain note).
	if (Requested == MaterialInstanceId
		&& (Requested == KFoliageNoMaterialInstance || bMaterialPipelineLive))
	{
		return;
	}
	MaterialInstanceId = Requested;

	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId = KFoliageNoMaterialInstance;
	MaterialServiceAtResolution = nullptr;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	if (Requested == KFoliageNoMaterialInstance)
	{
		MAHO_LOG_INFO("Foliage", "material binding cleared: the native scatter + wind draw is live");
		return;
	}

	if (!EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat))
	{
		MAHO_LOG_WARN("Foliage",
			"material instance {:#x} did not resolve a FoliageInstanced PSO (no Material plugin / no GPU "
			"half / a stale generation / a pruned permutation): the native draw stays live",
			static_cast<unsigned long long>(Requested));
	}
	else
	{
		MAHO_LOG_INFO("Foliage",
			"material instance {:#x} bound: leaf shading through {} x {} (SubsurfaceFoliage / StylizedToon "
			"selected by the .mmat, pure linear HDR)",
			static_cast<unsigned long long>(Requested), ToString(EVertexFactoryType::FoliageInstanced),
			ToString(MaterialPsoPassType));
	}
}

bool FFoliageModule::EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat)
{
	if (!IsFoliageMaterialInstanceIdBound(MaterialInstanceId))
	{
		return false;
	}

	// The probe comes FIRST so a hot-reloaded `Material.dll` (a DIFFERENT service object, with a brand new
	// ShaderMap) can never be shadowed by a PSO handle that belongs to the unloaded instance.
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady())
	{
		MaterialPipeline            = FRHIPipelineHandle{};
		MaterialPsoInstanceId       = KFoliageNoMaterialInstance;
		MaterialServiceAtResolution = nullptr;
		bMaterialPipelineLive       = false;
		Stats.bUsingMaterialPipeline = false;
		return false;
	}
	if (bMaterialPipelineLive && MaterialPipeline.IsValid() && Material == MaterialServiceAtResolution
		&& MaterialPsoInstanceId == MaterialInstanceId && MaterialPsoColorFormat == ColorFormat
		&& MaterialPsoDepthFormat == DepthFormat)
	{
		return true;
	}

	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId = KFoliageNoMaterialInstance;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	// There is exactly ONE raster pass a foliage material can produce, and it needs a visibility buffer.
	EMaterialPassType PassType = EMaterialPassType::VisBufferRaster;
	if (!FoliageMaterialPassForFormat(ColorFormat, PassType))
	{
		return false;
	}

	FMaterialInstanceHandle Handle{};
	Handle.Index      = FoliageMaterialInstanceIndex(MaterialInstanceId);
	Handle.Generation = FoliageMaterialInstanceGeneration(MaterialInstanceId);


	FMaterialPipelineTargetDesc Target{};
	Target.ColorFormat       = ColorFormat;
	Target.DepthFormat       = DepthFormat;
	Target.bDepthTest        = true;
	Target.bDepthWrite       = true;
	// A blade is a two-sided card: culling one side would erase half the meadow.
	Target.CullMode          = ERHICullMode::None;
	Target.FrontFace         = ERHIFrontFace::CounterClockwise;
	Target.BlendMode         = ERHIBlendModeType::Opaque;
	Target.PushConstantBytes = KMaterialPushConstantBytes;

	MaterialPipeline       = Material->GetOrFallbackGraphicsPipeline(Handle,
		EVertexFactoryType::FoliageInstanced, PassType, Target);
	MaterialPsoInstanceId  = MaterialInstanceId;
	MaterialPsoColorFormat = ColorFormat;
	MaterialPsoDepthFormat = DepthFormat;
	MaterialPsoPassType    = PassType;
	MaterialServiceAtResolution = Material;
	bMaterialPipelineLive  = MaterialPipeline.IsValid();
	Stats.bUsingMaterialPipeline = bMaterialPipelineLive;
	return bMaterialPipelineLive;
}

bool FFoliageModule::CreateMaterialContractMesh(IRHI& Rhi)
{
	if (MaterialVertices.IsValid())
	{
		return true;
	}

	// The SAME strip topology as `CreateBladeMesh`, re-expressed in the frozen 64 B material contract: a
	// unit blade (`x` in `[-0.5, 0.5]`, `y` in `[0, 1]`) whose height fraction rides in the vertex colour's
	// green channel. `u` runs across the blade and `v` up it, so a leaf texture maps without a remap.
	std::vector<FFoliageMaterialVertex> Vertices(KFoliageBladeVertexCount);
	for (std::uint32_t Row = 0; Row <= KFoliageBladeSegments; ++Row)
	{
		const float HeightFraction = static_cast<float>(Row) / static_cast<float>(KFoliageBladeSegments);
		for (std::uint32_t Corner = 0; Corner < 2u; ++Corner)
		{
			const float Side = (Corner == 0u) ? -1.0f : 1.0f;
			FFoliageMaterialVertex& Vertex = Vertices[static_cast<std::size_t>(Row) * 2u + Corner];
			Vertex.Position[0] = Side * 0.5f;
			Vertex.Position[1] = HeightFraction;
			Vertex.Position[2] = 0.0f;
			Vertex.Normal[0]   = 0.0f;
			Vertex.Normal[1]   = 0.0f;
			Vertex.Normal[2]   = 1.0f;
			Vertex.Uv0[0]      = Side * 0.5f + 0.5f;
			Vertex.Uv0[1]      = HeightFraction;
			Vertex.Tangent[0]  = 1.0f;
			Vertex.Tangent[1]  = 0.0f;
			Vertex.Tangent[2]  = 0.0f;
			Vertex.Tangent[3]  = 1.0f;
			Vertex.Color[0]    = 1.0f;
			Vertex.Color[1]    = HeightFraction; // `g` = the root(0) -> tip(1) ramp a material reads
			Vertex.Color[2]    = 1.0f;
			Vertex.Color[3]    = 1.0f;
		}
	}

	FRHIBufferDesc VertexDesc{};
	VertexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FFoliageMaterialVertex)) * Vertices.size();
	VertexDesc.Usage = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
	VertexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	VertexDesc.DebugName = "Foliage.MaterialBladeStrip";
	MaterialVertices = Rhi.CreateBuffer(VertexDesc);
	if (!MaterialVertices.IsValid()
		|| !Rhi.UploadBuffer(MaterialVertices,
			std::as_bytes(std::span<const FFoliageMaterialVertex>(Vertices.data(), Vertices.size()))))
	{
		MAHO_LOG_ERROR("Foliage", "the 64 B material blade strip could not be created / uploaded");
		return false;
	}
	return true;
}

bool FFoliageModule::EnsureMaterialDrawResources(IRHI& Rhi)
{
	if (!CreateMaterialContractMesh(Rhi))
	{
		return false;
	}
	while (MaterialFrameBlocks.size() < KFoliageMaterialFrameSlots)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FMaterialFrameConstants));
		BlockDesc.Usage     = ERHIBufferUsage::Uniform;
		BlockDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Foliage.MaterialFrameConstants";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Foliage", "the material UBO 0 ring could not be created");
			return false;
		}
		MaterialFrameBlocks.push_back(Block);
	}
	return true;
}

FMaterialFrameConstants FFoliageModule::BuildMaterialFrameConstants(const FFoliageDrawDesc& Desc,
	const IMaterialService& Material) const noexcept
{
	FMaterialFrameConstants Block;
	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	// EVERY radiometric input here is the CALLER's, and there is exactly one of each:
	//   * `Desc.SunIntensity` / `Desc.SunColor` -- the sun, split into UE's `LightColor * Intensity` halves
	//     (the material shaders multiply them back together, `MaterialGlslEmitter.cpp:700`);
	//   * `Desc.SkyIrradiance` -- the ambient, i.e. the SAME `E_sky` the native blade shading consumes, so
	//     the two routes cannot disagree about the ambient by construction. The slot really is an IRRADIANCE:
	//     the generated shaders evaluate `Ambient = AmbientColorLinear.rgb * BaseColor * AO / PI`
	//     (`MaterialGlslEmitter.cpp:729`), i.e. they divide by `PI` themselves -- which is why a separate
	//     "sky colour" field would have been a second source of truth for a quantity this struct already
	//     carries (and would have had to be pre-multiplied by `PI` to agree with it).
	// This block used to substitute `3.0` for a missing intensity and carried a written-in sun tint
	// (`{1, 0.96, 0.90}`) and sky colour (`{0.05, 0.07, 0.11}`). Those three numbers made the material-shaded
	// meadow light itself differently from the natively shaded one no matter what the host asked for, and a
	// caller who passed `SunIntensity = 0` (deliberately dark) still got a lit meadow here. The pass is now
	// admitted with whatever the caller supplied -- zero when they supplied nothing -- and
	// `RecordMaterialFoliagePass` counts that case instead of hiding it.
	Block.SetLight(Desc.ViewProj, FMat4::Identity(), Desc.CameraPos, Desc.TimeSeconds, Sun,
		Desc.SunIntensity, Desc.SunColor, Desc.SkyIrradiance, 0.0f, 0.0f,
		Config.Wind.GustAmplitude, 0.5f,
		static_cast<float>(Desc.Extent.Width), static_cast<float>(Desc.Extent.Height), 1.0f);
	Block.Globals = Material.GetGlobalConstants();
	return Block;
}

FRHIBufferHandle FFoliageModule::UploadMaterialFrameBlock(IRHI& Rhi,
	const FMaterialFrameConstants& FrameConstants)
{
	if (MaterialFrameBlocks.empty())
	{
		return FRHIBufferHandle{};
	}
	const std::size_t Slot = MaterialFrameCursor % MaterialFrameBlocks.size();
	++MaterialFrameCursor;
	const FRHIBufferHandle Target = MaterialFrameBlocks[Slot];
	if (!Rhi.UploadBuffer(Target,
		std::as_bytes(std::span<const FMaterialFrameConstants>(&FrameConstants, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Target;
}

bool FFoliageModule::RecordMaterialFoliagePass(IRHI& Rhi, IRHICommandList& List,
	const FFoliageDrawDesc& Desc)
{
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady() || !MaterialPipeline.IsValid()
		|| !IndirectArgs.IsValid() || !BladeIndices.IsValid())
	{
		return false;
	}

	// The ONE unified parameter buffer of this frame slot: every value, texture reference and piece of
	// per-instance custom data a generated shader reads comes from here.
	const FRHIBufferHandle ParamSsbo = Material->GetMaterialParamSSBO(Desc.MaterialFrameSlot);
	if (!ParamSsbo.IsValid())
	{
		return false;
	}

	// R0 diag: a material pass with NO sun light is admitted (the blades shade at zero) and counted here, so
	// "the host never supplied a sun" is observable instead of being papered over by a plugin-local value.
	// It is counted on the STATS (not clamped, not substituted), and warned ONCE because this is a per-frame
	// path: a missing light would otherwise flood the log at frame rate.
	if (!(Desc.SunIntensity > 0.0f) || !(Desc.SunColor.LengthSq() > 0.0f))
	{
		++Stats.MaterialMissingLightPasses;
		if (!bMaterialMissingLightWarned)
		{
			bMaterialMissingLightWarned = true;
			MAHO_LOG_WARN("Foliage",
				"the material route got no sun light (SunIntensity {}, SunColor rgb {} {} {}): the meadow is "
				"shaded with NO sun. Supply FFoliageDrawDesc::SunIntensity / SunColor instead of expecting a "
				"plugin-local default",
				static_cast<double>(Desc.SunIntensity), static_cast<double>(Desc.SunColor.X),
				static_cast<double>(Desc.SunColor.Y), static_cast<double>(Desc.SunColor.Z));
		}
	}

	const FRHIBufferHandle FrameBlock = UploadMaterialFrameBlock(Rhi,
		BuildMaterialFrameConstants(Desc, *Material));
	if (!FrameBlock.IsValid())
	{
		return false;
	}

	// The field was left in `StorageWrite` by the interaction pass; the NATIVE draw samples it next frame,
	// so the state is normalised here whether or not the material route shades this pass.
	if (InteractionTexture.IsValid() && FieldTextureState != ERHITextureState::ShaderRead)
	{
		List.TransitionTexture(InteractionTexture, FieldTextureState, ERHITextureState::ShaderRead);
		FieldTextureState = ERHITextureState::ShaderRead;
	}

	List.TransitionTexture(Desc.ColorTarget, Desc.ColorCurrentState, ERHITextureState::ColorAttachment);
	List.TransitionTexture(Desc.DepthTarget, Desc.DepthCurrentState,
		ERHITextureState::DepthStencilAttachment);

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture = Desc.ColorTarget;
	ColorAttachment.LoadOp = Desc.bClearColor ? ERHILoadOp::Clear : ERHILoadOp::Load;
	ColorAttachment.StoreOp = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = Desc.ClearColor;

	FRHIRenderingDepthAttachment DepthAttachment{};
	DepthAttachment.Texture = Desc.DepthTarget;
	DepthAttachment.LoadOp = Desc.bClearDepth ? ERHILoadOp::Clear : ERHILoadOp::Load;
	DepthAttachment.StoreOp = ERHIStoreOp::Store;
	DepthAttachment.ClearDepth = Desc.ClearDepth;

	FRHIRenderingInfo Info{};
	Info.RenderArea = Desc.Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	Info.DepthAttachment = &DepthAttachment;

	const bool bBindless = Rhi.GetCapabilities().bBindless;
	const std::uint32_t InstanceIndex = Material->GetInstanceIndex(FMaterialInstanceHandle{
		FoliageMaterialInstanceIndex(MaterialInstanceId),
		FoliageMaterialInstanceGeneration(MaterialInstanceId) });

	FFoliageMaterialPush Push{};
	Push.InstanceId = InstanceIndex;

	List.BeginRendering(Info);
	// `BindPipeline` / `PushConstants` reset the deferred Set 0 bindings, so the order is
	// Pipeline -> push constants -> descriptors -> draw.
	List.BindPipeline(MaterialPipeline);
	List.PushConstants(MaterialPipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);
	List.BindUniformBuffer(0, FrameBlock);
	List.BindStorageBuffer(0, ParamSsbo);
	if (!bBindless)
	{
		List.BindSampledTexture(0, Material->GetDefaultWhiteTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(1, Material->GetDefaultBlackTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(2, Material->GetDefaultNormalTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(3, Material->GetDefaultOrmTexture(), ERHISamplerType::LinearRepeat);
	}
	List.BindVertexBuffer(0, MaterialVertices);
	List.BindIndexBuffer(BladeIndices, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);

	// The SAME indirect command the native draw consumes: the instance count is still the compute
	// generator's `atomicAdd` counter, so binding a material never changes how many blades exist.
	List.DrawIndexedIndirect(IndirectArgs, 0ull, 1u);
	++Stats.IndirectDraws;
	List.EndRendering();

	++Stats.MaterialPasses;
	++Stats.FoliagePasses;
	return true;
}

void FFoliageModule::ReleaseMaterialResources()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (MaterialVertices.IsValid())
		{
			Rhi.DestroyBuffer(MaterialVertices);
		}
		for (FRHIBufferHandle& Block : MaterialFrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
	}
	MaterialVertices = FRHIBufferHandle{};
	MaterialFrameBlocks.clear();
	MaterialFrameCursor = 0;

	// The PSO is `Material.dll`'s property: dropping the HANDLE is all this module may do, and it makes
	// the next pass re-resolve (a service-side cache hit, never a recompile).
	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId = KFoliageNoMaterialInstance;
	MaterialServiceAtResolution = nullptr;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W3.3: the per-instance LOD ladder and the PivotPainter two-level wind
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The service is a thin, honest shell over the header's pure functions: it clamps the configuration once
// (so `GetLodConfig` is exactly what the ladder runs with) and then evaluates `FoliageEvaluateLodCpu` per
// instance. That is deliberate -- a regression can compare the DLL's answer against the header's helper
// and require 100% agreement, which is only possible if there is one expression tree.

void FFoliageModule::SetLodConfig(const FFoliageLodConfig& InConfig)
{
	LodConfig = FoliageDetail::NormalizeLodConfig(InConfig);
}

std::uint32_t FFoliageModule::SelectLodLevels(FVec3 CameraPos,
	std::span<const FFoliageLodInstanceInput> Instances,
	std::span<FFoliageLodInstanceResult> OutResults) const
{
	// The batch is clipped to the smaller of the two spans, so a caller may pass a scratch output array
	// sized for its whole draw list without a bounds dance at every call site.
	const std::size_t Count = (Instances.size() < OutResults.size()) ? Instances.size()
																	: OutResults.size();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutResults[Index] = FoliageEvaluateLodCpu(Instances[Index], CameraPos, LodConfig);
	}
	return static_cast<std::uint32_t>(Count);
}

void FFoliageModule::SetPivotWindConfig(const FFoliagePivotWindConfig& InConfig)
{
	PivotWindConfig = FoliageDetail::NormalizePivotWindConfig(InConfig);
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, every external texture arrives as a plain
// handle and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KFoliageDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FFoliageModule, "Foliage", KFoliageDependencies)
