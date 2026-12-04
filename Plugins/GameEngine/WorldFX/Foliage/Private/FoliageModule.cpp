/// @file
/// @brief Anonymous `Foliage.dll`: the GPU grass-sea generator, the elastic interaction field, the
///        multi-frequency wind and the two draw paths (indirect on HighEnd, indexed on Mobile 1.1).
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
///     produced by a compute dispatch (HighEnd) or by a `memcpy` into the mapped blade buffer (Mobile), and
///     the field is written by another dispatch. The only blocking uploads in the whole module are the
///     INIT-time blade strip and the field's zero-fill.
///   - **The reset that makes the atomic append safe lives in the interaction pass.** `Foliage.Interaction`
///     is the frame's first dispatch, so it can reset `instanceCount` without racing the generator's
///     `atomicAdd`s -- a reset inside the appending dispatch would be a data race, and a reset in a separate
///     one-command dispatch would cost a whole extra pipeline.
///   - **Zero leaked GPU handles.** Every texture, buffer and pipeline is created in `EnsureGpuResources`
///     and destroyed in `ReleaseGpuResources` (idempotent, callable from `Shutdown` or on its own).
#include "FoliageMath.h"
#include "FoliageShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Foliage/IFoliage.h>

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
	[[nodiscard]] bool IsGpuGenerationActive() const noexcept override { return bGpuGenerate; }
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

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FFoliageConfig Config{};

	bool bInitialized   = false;
	bool bGpuReady      = false;
	bool bGpuGenerate   = false;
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
		bGpuReady ? "ready" : "absent", bGpuGenerate ? "GPU" : "CPU",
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
	// `IRHICommandList::DrawIndexedIndirect` is a documented no-op stub on the Vulkan 1.1 / Mobile track,
	// so the GPU generator is only the authority when the device is NOT on that track. The interaction
	// field needs `shaderStorageImageExtendedFormats` (R16G16_SFloat is not a mandatory storage format);
	// without it the field stays CPU-side and the meadow simply has no footprints.
	const FRHICapabilities& Caps = Rhi.GetCapabilities();
	bGpuGenerate = (Caps.FeatureLevel != ERHIFeatureLevel::Mobile);
	bGpuInteraction = Caps.bExtendedStorageImageFormats && Config.Interaction.bEnabled;

	if (!CreateBladeMesh(Rhi))
	{
		return false;
	}

	// ── 1) The compact blade buffer ───────────────────────────────────────────────────────────────
	// On the GPU path it is device-local and only the compute pass writes it; on the CPU path it has to be
	// host-visible because the fallback generator memcpy's the identical records into it (still a
	// non-blocking mapped write, so `GetBlockingUploadCount()` does not move either way).
	const std::uint64_t BladeBytes =
		static_cast<std::uint64_t>(Config.MaxVisibleBlades) * KFoliageBladeGpuBytes;
	FRHIBufferDesc BladeDesc{};
	BladeDesc.SizeBytes = BladeBytes;
	BladeDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	BladeDesc.Memory = bGpuGenerate ? ERHIMemoryUsage::GpuOnly : ERHIMemoryUsage::CpuToGpu;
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
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(sizeof(FFoliageGpuFrame));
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

	// ── 5) The GLSL -> SPIR-V bridge (the renderer owns it; this plugin never sees a GLSL compiler) ──
	std::vector<std::uint32_t> GenerateSpirv;
	std::vector<std::uint32_t> InteractionSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::array<std::vector<std::uint32_t>, KFoliageDrawVariants> VertexSpirv{};
	if (!Render->CompileGlslStageToSpirv(FoliageShaders::BuildGenerateGlsl(), EShaderStageType::Compute,
			GenerateSpirv)
		|| !Render->CompileGlslStageToSpirv(FoliageShaders::BuildFragmentGlsl(),
			EShaderStageType::Fragment, FragmentSpirv))
	{
		MAHO_LOG_ERROR("Foliage", "the generate kernel or the blade pixel stage failed to compile");
		return false;
	}
	for (std::uint32_t Variant = 0; Variant < KFoliageDrawVariants; ++Variant)
	{
		if (!Render->CompileGlslStageToSpirv(FoliageShaders::BuildVertexGlsl(Variant != 0u),
				EShaderStageType::Vertex, VertexSpirv[Variant]))
		{
			MAHO_LOG_ERROR("Foliage", "blade vertex variant {} failed to compile to SPIR-V",
				static_cast<unsigned long long>(Variant));
			return false;
		}
	}
	if (bGpuInteraction
		&& !Render->CompileGlslStageToSpirv(FoliageShaders::BuildInteractionGlsl(),
			EShaderStageType::Compute, InteractionSpirv))
	{
		MAHO_LOG_ERROR("Foliage", "the interaction kernel failed to compile to SPIR-V");
		return false;
	}

	// ── 6) The generate kernel ────────────────────────────────────────────────────────────────────
	FRHIComputePipelineDesc GenerateDesc{};
	GenerateDesc.ComputeSpirv = std::span<const std::uint32_t>(GenerateSpirv.data(),
		GenerateSpirv.size());
	GenerateDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FFoliageGeneratePush));
	GenerateDesc.UniformBindingCount = 1;        // 0 = the frame block
	GenerateDesc.SampledTextureBindingCount = 2; // 4 = height map, 5 = density mask
	GenerateDesc.StorageBufferBindingCount = 2;  // 12 = blades, 13 = the indirect arguments
	GenerateDesc.DebugName = "Foliage.Generate";
	GeneratePipeline = Rhi.CreateComputePipeline(GenerateDesc);

	// ── 7) The interaction kernel ─────────────────────────────────────────────────────────────────
	if (bGpuInteraction)
	{
		FRHIComputePipelineDesc InteractionDesc{};
		InteractionDesc.ComputeSpirv = std::span<const std::uint32_t>(InteractionSpirv.data(),
			InteractionSpirv.size());
		InteractionDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FFoliageInteractionPush));
		InteractionDesc.UniformBindingCount = 1;       // 0 = the frame block (the interactor table)
		InteractionDesc.StorageBufferBindingCount = 1; // 12 = the indirect arguments (the reset)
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
		// Everything the blade needs is in the frame block, so the draw pass pushes nothing at all.
		DrawDesc.PushConstantBytes = 0u;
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

	Stats.bGpuGeneration = bGpuGenerate;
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

	FrameBlocks.clear();
	FrameCursor = 0;
	BladeVertices = FRHIBufferHandle{};
	BladeIndices = FRHIBufferHandle{};
	BladeBuffer = FRHIBufferHandle{};
	IndirectArgs = FRHIBufferHandle{};
	InteractionTexture = FRHITextureHandle{};
	FieldTextureState = ERHITextureState::ShaderRead;
	bInteractionRecorded = false;
	bGpuGenerate = false;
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
		Push.ResetArgs = bGpuGenerate ? 1 : 0;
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
		List.BindUniformBuffer(0, Block);
		List.BindStorageBuffer(0, IndirectArgs);
		List.BindStorageTexture(0, InteractionTexture);
		List.PushComputeConstants(InteractionPipeline, 0u,
			static_cast<std::uint32_t>(sizeof(FFoliageInteractionPush)), &Push);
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

	if (!bGpuGenerate)
	{
		// ── The Vulkan 1.1 fallback: the SAME plan, the SAME hash, the SAME filters, on the CPU ────────
		const std::uint32_t Count = PlaceBladesCpu(Desc,
			std::span<FFoliageBladeGpu>(ScratchBlades.data(), ScratchBlades.size()));
		Stats.CpuGeneratedBlades = Count;
		if (Count > 0u)
		{
			// `CpuToGpu` + `UploadBuffer` is a memcpy: the fallback costs zero blocking uploads as well.
			if (!Rhi.UploadBuffer(BladeBuffer, std::as_bytes(std::span<const FFoliageBladeGpu>(
					ScratchBlades.data(), Count))))
			{
				MAHO_LOG_ERROR("Foliage", "the CPU fallback could not upload {} blades",
					static_cast<unsigned long long>(Count));
				return false;
			}
		}
	}
	else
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

			List.BindUniformBuffer(0, Block);
			List.BindSampledTexture(0, Desc.HeightmapTexture, ERHISamplerType::LinearClamp);
			List.BindSampledTexture(1, Desc.DensityMaskTexture, ERHISamplerType::NearestClamp);
			List.BindStorageBuffer(0, BladeBuffer);
			List.BindStorageBuffer(1, IndirectArgs);
			List.PushComputeConstants(GeneratePipeline, 0u,
				static_cast<std::uint32_t>(sizeof(FFoliageGeneratePush)), &Push);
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
	List.BindUniformBuffer(0, Block);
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

	if (bGpuGenerate)
	{
		// ONE draw for the whole sea: the instance count was decided on the GPU.
		List.DrawIndexedIndirect(IndirectArgs, 0ull, 1u);
		++Stats.IndirectDraws;
	}
	else
	{
		// ONE draw for the whole sea, counted on the CPU. Same shaders, same records, same pixels.
		List.DrawIndexed(KFoliageBladeIndexCount, Stats.CpuGeneratedBlades);
		++Stats.CpuDraws;
	}
	List.EndRendering();

	++Stats.FoliagePasses;
	bInteractionRecorded = false;
	return true;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, every external texture arrives as a plain
// handle and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KFoliageDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FFoliageModule, "Foliage", KFoliageDependencies)
