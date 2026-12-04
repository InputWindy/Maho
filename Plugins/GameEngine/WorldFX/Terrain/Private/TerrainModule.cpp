/// @file
/// @brief Anonymous `Terrain.dll`: the CDLOD quadtree, the continuous-vertex-morphing vertex stage, the
///        eight-layer Height-Lerp + steep-slope-triplanar surface and the native RVT bake provider.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `GenerateFantasyHeightmap`, `SampleHeightAndNormal`,
///     `SelectCdlodNodes` and `EvaluateTerrainSurfaceCpu` are pure value math (`TerrainCdlod.h`), so a cook
///     / server / headless process installs this DLL and grades the whole terrain rig with no `IRHI` at all.
///   - **The GPU half is explicit recording, not a hidden frame hook.** `RecordTerrainPass` and
///     `RecordTerrainDepthPass` write into the CALLER's command list, and the RVT baker writes into the
///     command list `VirtualTexture.dll` hands it. There is no `Setup`-stage feature and therefore no
///     hidden per-frame cost: a host that never calls the recorder pays nothing.
///   - **The pipelines are built for the formats the host declared.** `FTerrainConfig::ColorFormat` /
///     `DepthFormat` are read once in `Initialize`, which is why a pass never has to build a PSO while
///     recording.
///   - **Nothing on this path ever blocks.** The per-frame uniform ring is `CpuToGpu` (a `memcpy`), a patch
///     travels as a 64-byte push constant and the RVT page is produced by a compute dispatch. The only
///     blocking uploads in the whole module are the INIT-time height field / splat / patch-mesh ones.
///   - **Zero leaked GPU handles.** Every texture, buffer and pipeline is created in `EnsureGpuResources` and
///     destroyed in `ReleaseResources` (idempotent, callable from `Shutdown` or on its own).
#include "TerrainCdlod.h"
#include "TerrainShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Terrain/ITerrain.h>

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
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: the GPU sees the
/// block at submit time, so a shallow ring would let the next frame's `memcpy` rewrite a block the previous
/// frame is still consuming.
///
/// SIXTEEN, not four: one frame now records ONE terrain pass plus FOUR cascade depth passes (a 2x2 shadow
/// atlas), i.e. FIVE blocks back to back. With a four-slot ring the fifth upload wrapped onto the first
/// block the terrain pass had just handed the GPU, so cascade 0 was drawn with ANOTHER cascade's camera --
/// patches silently missing from the shadow atlas, and (because the frame cursor is global) the same
/// overwrite could land on the PBR block of the frame before. Sixteen slots cover three whole frames.
constexpr std::size_t KTerrainFrameBlockSlots = 16;

/// @brief How many `CpuToGpu` cascade-shadow block slots the ring owns (`binding = 1`).
constexpr std::size_t KTerrainShadowBlockSlots = 8;

/// @brief How many depth-pipeline variants the module builds (`compare op` x `depth bias`).
constexpr std::size_t KTerrainDepthVariants = 3;

/// @brief The depth-bias pair the `bDepthBias` variant bakes in (a CSM cascade's standard values).
constexpr float KTerrainDepthBiasConstant = 1.5f;
constexpr float KTerrainDepthBiasSlope    = 2.25f;

/// @brief The push-constant block the RVT bake kernel reads (32 B, two `ivec4`).
struct FTerrainBakePush
{
	std::int32_t PageX = 0;
	std::int32_t PageY = 0;
	std::int32_t MipLevel = 0;
	std::int32_t VirtualResolution = 0;
	std::int32_t DstX = 0;
	std::int32_t DstY = 0;
	std::int32_t TileSize = 0;
	std::int32_t Border = 0;
};

static_assert(sizeof(FTerrainBakePush) == 32u, "the bake push block is two std430 ivec4 rows");

class FTerrainModule;

/// @brief The native RVT bake provider: one compute dispatch per physical page.
///
/// This class is the ENTIRE coupling between the terrain and virtual texturing. It holds no
/// `IVirtualTextureService` pointer, never calls back into `VirtualTexture.dll`, and answers exactly one
/// question -- "paint this page into that destination rectangle" -- with a dispatch.
class FTerrainBakeProvider final : public IVirtualTextureBakeProvider
{
public:
	void OnBakeVirtualPage(IRHICommandList& List, FRHITextureHandle PhysicalAtlas,
		const FRHIOffset3D& DstOffset, std::uint32_t TileSizeWithBorder, std::uint32_t PageX,
		std::uint32_t PageY, std::uint32_t MipLevel) override
	{
		if (!Pipeline.IsValid() || !PhysicalAtlas.IsValid() || !Uniform.IsValid()
			|| !Heightmap.IsValid() || !Splat0.IsValid() || !Splat1.IsValid() || TileSizeWithBorder == 0u)
		{
			return;
		}

		FTerrainBakePush Push{};
		Push.PageX = static_cast<std::int32_t>(PageX);
		Push.PageY = static_cast<std::int32_t>(PageY);
		Push.MipLevel = static_cast<std::int32_t>(MipLevel);
		Push.VirtualResolution = static_cast<std::int32_t>(VirtualResolution);
		Push.DstX = DstOffset.X;
		Push.DstY = DstOffset.Y;
		Push.TileSize = static_cast<std::int32_t>(TileSizeWithBorder);
		Push.Border = static_cast<std::int32_t>(KTerrainProviderBorder);

		const std::uint32_t Groups = (TileSizeWithBorder + 7u) / 8u;
		List.BindComputePipeline(Pipeline);
		List.BindUniformBuffer(0, Uniform);
		// `texelFetch` only, so the sampler state is irrelevant -- NearestClamp states that in one word.
		List.BindSampledTexture(0, Heightmap, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(1, Splat0, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(2, Splat1, ERHISamplerType::NearestClamp);
		List.BindStorageTexture(0, PhysicalAtlas);
		List.PushComputeConstants(Pipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);
		List.Dispatch(Groups, Groups, 1u);
		++BakeCount;
	}

	/// @brief The 4 px protective border `IVirtualTextureBakeProvider` documents (`KVTPageBorder`).
	static constexpr std::uint32_t KTerrainProviderBorder = KVTPageBorder;

	FRHIComputePipelineHandle Pipeline{};
	FRHIBufferHandle          Uniform{};
	FRHITextureHandle         Heightmap{};
	FRHITextureHandle         Splat0{};
	FRHITextureHandle         Splat1{};
	std::uint32_t             VirtualResolution = 1024;
	std::uint64_t             BakeCount = 0;
};

/// @brief The anonymous `Terrain` module: `IModule` lifecycle plus the whole service.
class FTerrainModule final
	: public IModule
	, public ITerrainService
{
public:
	FTerrainModule();
	~FTerrainModule() override;

	FTerrainModule(const FTerrainModule&)            = delete;
	FTerrainModule& operator=(const FTerrainModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FTerrainConfig& InConfig) override;
	bool GenerateFantasyHeightmap(const FTerrainConfig& InConfig) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] FTerrainConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] std::span<const float> GetHeightmap() const noexcept override
	{
		return std::span<const float>(Heightfield.Heights.data(), Heightfield.Heights.size());
	}
	[[nodiscard]] std::span<const std::uint8_t> GetSplatWeights() const noexcept override
	{
		return std::span<const std::uint8_t>(Heightfield.Splat.data(), Heightfield.Splat.size());
	}
	void SetMaterialLayers(std::span<const FTerrainMaterialLayer> InLayers) override;
	[[nodiscard]] std::span<const FTerrainMaterialLayer> GetMaterialLayers() const noexcept override
	{
		return std::span<const FTerrainMaterialLayer>(Layers.data(), Layers.size());
	}
	[[nodiscard]] float SampleHeight(float WorldX, float WorldZ) const override;
	[[nodiscard]] bool SampleHeightAndNormal(float WorldX, float WorldZ, float& OutHeight,
		FVec3& OutNormal) const override;
	[[nodiscard]] bool EvaluateTerrainSurfaceCpu(
		float WorldX, float WorldZ, FTerrainSurfaceSample& OutSample) const override;
	[[nodiscard]] std::uint32_t SelectCdlodNodes(FVec3 CameraPos, std::span<const FVec4> FrustumPlanes,
		std::span<FTerrainPatchInstance> OutNodes) const override;
	[[nodiscard]] bool EvaluatePatchVertexCpu(const FTerrainPatchInstance& Patch, float LocalX,
		float LocalZ, FVec3 CameraPos, FVec3& OutPosition) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] FRHITextureHandle GetHeightmapTexture() const noexcept override
	{
		return HeightmapTexture;
	}
	[[nodiscard]] FRHITextureHandle GetSplatTexture(std::uint32_t Index) const noexcept override
	{
		return (Index < SplatTextures.size()) ? SplatTextures[Index] : FRHITextureHandle{};
	}
	[[nodiscard]] std::uint32_t GetRvtVirtualResolution() const noexcept override
	{
		return Config.RvtVirtualResolution;
	}
	[[nodiscard]] IVirtualTextureBakeProvider* GetRvtBakeProvider() noexcept override
	{
		return bGpuReady ? &BakeProvider : nullptr;
	}
	[[nodiscard]] bool RecordTerrainPass(
		IRHI& Rhi, IRHICommandList& List, const FTerrainDrawDesc& Desc) override;
	[[nodiscard]] bool RecordTerrainDepthPass(
		IRHI& Rhi, IRHICommandList& List, const FTerrainDepthPassDesc& Desc) override;
	[[nodiscard]] bool BuildGpuFrame(const FTerrainDrawDesc& Desc, FTerrainGpuFrame& OutFrame) const override;
	[[nodiscard]] FTerrainStats GetStats() const noexcept override
	{
		Stats.RvtBakedPages = BakeProvider.BakeCount;
		return Stats;
	}

private:
	/// @brief Clamps every field into its documented bound.
	void NormalizeConfig(const FTerrainConfig& InConfig);

	/// @brief Creates (or re-creates) every texture, mesh, uniform ring and pipeline.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Builds the `(GridSize + 1)^2` patch mesh and its index buffer.
	[[nodiscard]] bool CreatePatchMesh(IRHI& Rhi);

	/// @brief Fills the frame block from the configuration and the draw description.
	void FillGpuFrame(const FTerrainDrawDesc& Desc, FTerrainGpuFrame& OutFrame) const noexcept;

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FTerrainGpuFrame& Frame);

	/// @brief Uploads one cascade block into its own ring and hands back the slot (`{}` on failure).
	[[nodiscard]] FRHIBufferHandle UploadShadowBlock(IRHI& Rhi, const FTerrainShadowBlock& Block);

	/// @brief Lazily creates the `FTerrainShadowBlock` ring (the first shadowed pass in the process).
	[[nodiscard]] bool EnsureShadowBlocks(IRHI& Rhi);

	/// @brief Refreshes the bake provider's own copy of the frame block (world size + layers + blend params).
	void RefreshBakeUniforms(IRHI& Rhi);

	/// @brief Maps a depth-pass description onto one of the three baked pipeline variants.
	[[nodiscard]] static std::size_t DepthVariantFor(const FTerrainDepthPassDesc& Desc) noexcept;

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*          RHI    = nullptr;
	IRenderService* Render = nullptr;

	FTerrainConfig Config{};
	std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers> Layers{};
	TerrainDetail::FGeneratedHeightfield Heightfield{};

	bool bInitialized = false;
	bool bGpuReady    = false;

	// Textures / mesh
	FRHITextureHandle              HeightmapTexture{};
	std::array<FRHITextureHandle, 2> SplatTextures{};
	FRHIBufferHandle               VertexBuffer{};
	FRHIBufferHandle               IndexBuffer{};
	std::uint32_t                  IndexCount   = 0;
	std::uint32_t                  VertexCount  = 0;
	float                          GridSize     = 16.0f;

	// Pipelines
	FRHIPipelineHandle PbrPipeline{};
	FRHIPipelineHandle RvtPipeline{};

	/// @brief The SHADOWED direct-draw variant (`binding = 1` shadow block + `binding = 7` atlas).
	///
	/// A separate PSO, never a mode of `PbrPipeline`: the unshadowed pipeline's descriptor set is exactly
	/// the three-slot one `P4.4` grades against the CPU reference, so adding a binding to it would change
	/// the frame the test compares. `Invalid` until `EnsureGpuResources` builds it.
	FRHIPipelineHandle ShadowPbrPipeline{};

	std::array<FRHIPipelineHandle, KTerrainDepthVariants> DepthPipelines{};

	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	/// @brief The `FTerrainShadowBlock` ring (`binding = 1`), allocated lazily on the FIRST shadowed pass.
	///
	/// A process that never passes an atlas (every existing test, the cook tools) allocates nothing.
	std::vector<FRHIBufferHandle> ShadowBlocks;
	std::size_t                   ShadowCursor = 0;

	/// @brief The CDLOD cut of the pass being recorded (reused across frames: no per-frame allocation).
	std::vector<FTerrainPatchInstance> ScratchNodes;

	FTerrainBakeProvider BakeProvider{};

	mutable FTerrainStats Stats{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FTerrainModule::FTerrainModule()
{
	Layers = MakeDefaultTerrainLayers();
	FrameBlocks.reserve(KTerrainFrameBlockSlots);
}

FTerrainModule::~FTerrainModule() = default;

bool FTerrainModule::Startup(FModuleContext& Context)
{
	if (GetTerrain() != nullptr)
	{
		MAHO_LOG_ERROR("Terrain", "an ITerrainService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (height field, CDLOD cut, Height-Lerp boundary) with no GPU at all.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<ITerrainService>(static_cast<ITerrainService*>(this)))
	{
		MAHO_LOG_ERROR("Terrain", "the ITerrainService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("Terrain",
		"installed (CDLOD quadtree: {} levels x {}x{} patches; continuous vertex morphing from {:.2f}; "
		"{} Height-Lerp layers + triplanar; RVT baker {})",
		static_cast<unsigned long long>(Config.LodLevels),
		static_cast<unsigned long long>(Config.PatchGridSize),
		static_cast<unsigned long long>(Config.PatchGridSize),
		static_cast<double>(Config.MorphStartRatio),
		static_cast<unsigned long long>(KTerrainMaxMaterialLayers),
		(RHI != nullptr && Render != nullptr) ? "ready" : "CPU-only (no renderer installed)");
	return true;
}

void FTerrainModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<ITerrainService>(static_cast<ITerrainService*>(this));
	MAHO_LOG_INFO("Terrain", "shut down (every texture, mesh, pipeline and uniform ring released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FTerrainModule::NormalizeConfig(const FTerrainConfig& InConfig)
{
	Config = InConfig;
	Config.WorldSizeX = (std::max)(64.0f, (std::min)(InConfig.WorldSizeX, 65536.0f));
	Config.WorldSizeZ = (std::max)(64.0f, (std::min)(InConfig.WorldSizeZ, 65536.0f));
	Config.HeightScale = (std::max)(1.0f, (std::min)(InConfig.HeightScale, 8192.0f));
	Config.HeightmapResolution = (std::max)(17u, (std::min)(InConfig.HeightmapResolution, 2049u));
	Config.LodLevels = (std::max)(1u, (std::min)(InConfig.LodLevels, 16u));
	Config.PatchGridSize = (std::max)(1u, (std::min)(InConfig.PatchGridSize, 64u));
	Config.MorphStartRatio = (std::max)(0.0f, (std::min)(InConfig.MorphStartRatio, 1.0f));
	Config.LodSplitRatio = (std::max)(1.25f, (std::min)(InConfig.LodSplitRatio, 8.0f));
	Config.BlendDepth = (std::max)(0.001f, (std::min)(InConfig.BlendDepth, 0.5f));
	Config.SlopeThreshold = (std::max)(0.0f, (std::min)(InConfig.SlopeThreshold, 0.95f));
	Config.TriplanarSharpness = (std::max)(1.0f, (std::min)(InConfig.TriplanarSharpness, 16.0f));
	Config.CullBoundsPadding = (std::max)(0.0f, (std::min)(InConfig.CullBoundsPadding, 1024.0f));

	const std::uint32_t RequestedRvt = (std::max)(static_cast<std::uint32_t>(KVTPageSize),
		(std::min)(InConfig.RvtVirtualResolution, static_cast<std::uint32_t>(4096)));
	Config.RvtVirtualResolution = (RequestedRvt / KVTPageSize) * KVTPageSize;
}

bool FTerrainModule::Initialize(const FTerrainConfig& InConfig)
{
	// A second `Initialize` is a legal re-generation: the GPU side is released first so a device that went
	// away (or a hot-reloaded renderer) can never leave a stale handle behind.
	if (!GenerateFantasyHeightmap(InConfig))
	{
		return false;
	}
	Stats = FTerrainStats{};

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
			MAHO_LOG_ERROR("Terrain", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("Terrain",
		"generated {}x{} height field (+{} splat channels): height range [{:.2f}, {:.2f}] m; gpu {}",
		static_cast<unsigned long long>(Heightfield.Resolution),
		static_cast<unsigned long long>(Heightfield.Resolution),
		static_cast<unsigned long long>(KTerrainMaxMaterialLayers),
		static_cast<double>(Heightfield.MinHeight), static_cast<double>(Heightfield.MaxHeight),
		bGpuReady ? "ready" : "absent");
	return true;
}

bool FTerrainModule::GenerateFantasyHeightmap(const FTerrainConfig& InConfig)
{
	// The GPU textures are a snapshot of the OLD field, so a live GPU half is released here rather than
	// silently sampling a height map that no longer matches the geometry.
	ReleaseGpuResources();
	NormalizeConfig(InConfig);

	if (!TerrainDetail::GenerateHeightfield(Config, Heightfield))
	{
		MAHO_LOG_ERROR("Terrain", "the height field generator rejected the configuration");
		bInitialized = false;
		return false;
	}
	bInitialized = true;
	return true;
}

void FTerrainModule::Shutdown()
{
	ReleaseGpuResources();
	Heightfield = TerrainDetail::FGeneratedHeightfield{};
	bInitialized = false;
}

void FTerrainModule::SetMaterialLayers(std::span<const FTerrainMaterialLayer> InLayers)
{
	for (std::size_t Index = 0; Index < KTerrainMaxMaterialLayers; ++Index)
	{
		Layers[Index] = (Index < InLayers.size()) ? InLayers[Index] : FTerrainMaterialLayer{};
	}
	if (bGpuReady && RHI != nullptr)
	{
		// The baked pages are a cache of THESE layers, so they have to be re-produced by whoever owns the
		// registration (`IVirtualTextureService::MarkRegionDirty`). The bake block is refreshed here.
		RefreshBakeUniforms(*RHI);
	}
}

float FTerrainModule::SampleHeight(float WorldX, float WorldZ) const
{
	return TerrainDetail::SampleHeightBilinear(Heightfield, Config, WorldX, WorldZ);
}

bool FTerrainModule::SampleHeightAndNormal(
	float WorldX, float WorldZ, float& OutHeight, FVec3& OutNormal) const
{
	return TerrainDetail::SampleHeightAndNormal(Heightfield, Config, WorldX, WorldZ, OutHeight, OutNormal);
}

bool FTerrainModule::EvaluateTerrainSurfaceCpu(
	float WorldX, float WorldZ, FTerrainSurfaceSample& OutSample) const
{
	return TerrainDetail::EvaluateSurface(Config,
		std::span<const FTerrainMaterialLayer>(Layers.data(), Layers.size()), Heightfield, WorldX, WorldZ,
		OutSample);
}

std::uint32_t FTerrainModule::SelectCdlodNodes(FVec3 CameraPos, std::span<const FVec4> FrustumPlanes,
	std::span<FTerrainPatchInstance> OutNodes) const
{
	std::uint32_t Dropped = 0u;
	const std::uint32_t Count = TerrainDetail::SelectCdlodNodes(Config, Heightfield, CameraPos,
		FrustumPlanes, OutNodes, &Dropped);

	// A truncated cut is a HOLE, so it is an observable, never a silent clamp: the counter is what an
	// acceptance run asserts on when it moves the camera far from the origin.
	Stats.DroppedPatchCount = Dropped;
	Stats.DroppedPatchTotal += Dropped;
	if (Dropped > 0u)
	{
		MAHO_LOG_WARN("Terrain",
			"the CDLOD cut was TRUNCATED: {} frontier nodes did not fit the {} node buffer (camera "
			"({:.1f}, {:.1f}, {:.1f})) -- the far terrain will have holes",
			static_cast<unsigned long long>(Dropped),
			static_cast<unsigned long long>(OutNodes.size()), static_cast<double>(CameraPos.X),
			static_cast<double>(CameraPos.Y), static_cast<double>(CameraPos.Z));
	}

	std::uint32_t LevelMask = 0u;
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		LevelMask |= (1u << (OutNodes[Index].LodLevel & 31u));
	}
	std::uint32_t Levels = 0u;
	while (LevelMask != 0u)
	{
		Levels += (LevelMask & 1u);
		LevelMask >>= 1u;
	}

	Stats.SelectedPatchCount = Count;
	Stats.SelectedLodLevels = Levels;
	++Stats.CdlodSelections;
	return Count;
}

bool FTerrainModule::EvaluatePatchVertexCpu(const FTerrainPatchInstance& Patch, float LocalX, float LocalZ,
	FVec3 CameraPos, FVec3& OutPosition) const
{
	return TerrainDetail::MorphPatchVertex(Config, Heightfield, Patch, LocalX, LocalZ, CameraPos,
		OutPosition);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FTerrainModule::CreatePatchMesh(IRHI& Rhi)
{
	const std::uint32_t Grid = (Config.PatchGridSize > 0u) ? Config.PatchGridSize : 16u;
	const std::uint32_t Side = Grid + 1u;
	GridSize = static_cast<float>(Grid);

	std::vector<float> Vertices(static_cast<std::size_t>(Side) * Side * 2u);
	for (std::uint32_t J = 0; J < Side; ++J)
	{
		for (std::uint32_t I = 0; I < Side; ++I)
		{
			const std::size_t Offset = (static_cast<std::size_t>(J) * Side + I) * 2u;
			Vertices[Offset + 0u] = static_cast<float>(I) / static_cast<float>(Grid);
			Vertices[Offset + 1u] = static_cast<float>(J) / static_cast<float>(Grid);
		}
	}

	std::vector<std::uint32_t> Indices;
	Indices.reserve(static_cast<std::size_t>(Grid) * Grid * 6u);
	for (std::uint32_t J = 0; J < Grid; ++J)
	{
		for (std::uint32_t I = 0; I < Grid; ++I)
		{
			const std::uint32_t V00 = J * Side + I;
			const std::uint32_t V10 = V00 + 1u;
			const std::uint32_t V01 = V00 + Side;
			const std::uint32_t V11 = V01 + 1u;
			// Counter-clockwise when seen from above (+Y): the terrain's front face.
			Indices.push_back(V00);
			Indices.push_back(V01);
			Indices.push_back(V11);
			Indices.push_back(V00);
			Indices.push_back(V11);
			Indices.push_back(V10);
		}
	}

	FRHIBufferDesc VertexDesc{};
	VertexDesc.SizeBytes = static_cast<std::uint64_t>(Vertices.size()) * sizeof(float);
	VertexDesc.Usage = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
	VertexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	VertexDesc.DebugName = "Terrain.PatchVertices";
	VertexBuffer = Rhi.CreateBuffer(VertexDesc);

	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = static_cast<std::uint64_t>(Indices.size()) * sizeof(std::uint32_t);
	IndexDesc.Usage = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	IndexDesc.DebugName = "Terrain.PatchIndices";
	IndexBuffer = Rhi.CreateBuffer(IndexDesc);

	if (!VertexBuffer.IsValid() || !IndexBuffer.IsValid())
	{
		MAHO_LOG_ERROR("Terrain", "the patch mesh buffers could not be created");
		return false;
	}

	const bool bVertices = Rhi.UploadBuffer(VertexBuffer,
		std::as_bytes(std::span<const float>(Vertices.data(), Vertices.size())));
	const bool bIndices = Rhi.UploadBuffer(IndexBuffer,
		std::as_bytes(std::span<const std::uint32_t>(Indices.data(), Indices.size())));
	if (!bVertices || !bIndices)
	{
		MAHO_LOG_ERROR("Terrain", "the patch mesh upload failed");
		return false;
	}

	VertexCount = Side * Side;
	IndexCount = static_cast<std::uint32_t>(Indices.size());
	return true;
}

bool FTerrainModule::EnsureGpuResources()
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

	// ── 1) The height field texture (`R32_SFloat`: full float precision, no quantization in the normals) ──
	FRHITextureDesc HeightDesc{};
	HeightDesc.Width = Heightfield.Resolution;
	HeightDesc.Height = Heightfield.Resolution;
	HeightDesc.MipLevels = 1;
	HeightDesc.Format = ERHIFormat::R32_SFloat;
	HeightDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	HeightDesc.DebugName = "Terrain.Heightmap";
	HeightmapTexture = Rhi.CreateTexture(HeightDesc);
	if (!HeightmapTexture.IsValid()
		|| !Rhi.UploadTexture(HeightmapTexture,
			std::as_bytes(std::span<const float>(Heightfield.Heights.data(), Heightfield.Heights.size()))))
	{
		MAHO_LOG_ERROR("Terrain", "the height field texture could not be created / uploaded");
		return false;
	}

	// ── 2) The two ecological splat maps (`R8G8B8A8_UNorm`, channels 0..3 then 4..7) ────────────────
	const std::size_t TexelCount = static_cast<std::size_t>(Heightfield.Resolution) * Heightfield.Resolution;
	std::vector<std::uint8_t> Packed(TexelCount * 4u);
	for (std::uint32_t Map = 0; Map < 2u; ++Map)
	{
		for (std::size_t Texel = 0; Texel < TexelCount; ++Texel)
		{
			for (std::uint32_t Channel = 0; Channel < 4u; ++Channel)
			{
				Packed[Texel * 4u + Channel] =
					Heightfield.Splat[Texel * KTerrainMaxMaterialLayers + Map * 4u + Channel];
			}
		}

		FRHITextureDesc SplatDesc{};
		SplatDesc.Width = Heightfield.Resolution;
		SplatDesc.Height = Heightfield.Resolution;
		SplatDesc.MipLevels = 1;
		SplatDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
		SplatDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		SplatDesc.DebugName = (Map == 0u) ? "Terrain.Splat0" : "Terrain.Splat1";
		SplatTextures[Map] = Rhi.CreateTexture(SplatDesc);
		if (!SplatTextures[Map].IsValid()
			|| !Rhi.UploadTexture(SplatTextures[Map],
				std::as_bytes(std::span<const std::uint8_t>(Packed.data(), Packed.size()))))
		{
			MAHO_LOG_ERROR("Terrain", "splat map {} could not be created / uploaded",
				static_cast<unsigned long long>(Map));
			return false;
		}
	}

	// ── 3) The patch mesh ─────────────────────────────────────────────────────────────────────────
	if (!CreatePatchMesh(Rhi))
	{
		return false;
	}

	// ── 4) The per-frame uniform ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ────────────
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(sizeof(FTerrainGpuFrame));
	for (std::size_t Slot = 0; Slot < KTerrainFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = BlockBytes;
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Terrain.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Terrain", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	// ── 5) The GLSL -> SPIR-V bridge (the renderer owns it; this plugin never sees a GLSL compiler) ──
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::vector<std::uint32_t> ShadowFragmentSpirv;
	std::vector<std::uint32_t> RvtFragmentSpirv;
	std::vector<std::uint32_t> BakeSpirv;
	if (!Render->CompileGlslStageToSpirv(TerrainShaders::BuildVertexGlsl(), EShaderStageType::Vertex,
			VertexSpirv)
		|| !Render->CompileGlslStageToSpirv(TerrainShaders::BuildFragmentGlsl(),
			EShaderStageType::Fragment, FragmentSpirv)
		|| !Render->CompileGlslStageToSpirv(TerrainShaders::BuildShadowFragmentGlsl(),
			EShaderStageType::Fragment, ShadowFragmentSpirv)
		|| !Render->CompileGlslStageToSpirv(TerrainShaders::BuildRvtFragmentGlsl(),
			EShaderStageType::Fragment, RvtFragmentSpirv)
		|| !Render->CompileGlslStageToSpirv(TerrainShaders::BuildBakeGlsl(), EShaderStageType::Compute,
			BakeSpirv))
	{
		MAHO_LOG_ERROR("Terrain", "one of the five terrain stages failed to compile to SPIR-V");
		return false;
	}

	const FRHIVertexBinding   Binding{ 0u, static_cast<std::uint32_t>(sizeof(float) * 2u), false };
	const FRHIVertexAttribute Attribute{ 0u, 0u, ERHIVertexFormat::Float2, 0u };
	const std::span<const FRHIVertexBinding>   Bindings(&Binding, 1);
	const std::span<const FRHIVertexAttribute> Attributes(&Attribute, 1);

	FRHIGraphicsPipelineDesc PbrDesc{};
	PbrDesc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv.data(), VertexSpirv.size());
	PbrDesc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv.data(), FragmentSpirv.size());
	PbrDesc.VertexBindings = Bindings;
	PbrDesc.VertexAttributes = Attributes;
	PbrDesc.ColorFormat = Config.ColorFormat;
	PbrDesc.DepthFormat = Config.DepthFormat;
	PbrDesc.PushConstantBytes = KTerrainPatchInstanceBytes;
	PbrDesc.UniformBindingCount = 1;
	PbrDesc.SampledTextureBindingCount = 3; // 4 = heightmap, 5 = splat0, 6 = splat1
	PbrDesc.CullMode = ERHICullMode::None;
	// Reverse-Z: near == 1.0, far == 0.0, so a nearer fragment has the GREATER depth.
	PbrDesc.DepthCompareOp = ERHICompareOp::Greater;
	PbrDesc.bDepthTest = true;
	PbrDesc.bDepthWrite = true;
	PbrDesc.DebugName = "Terrain.Pbr";
	PbrPipeline = Rhi.CreateGraphicsPipeline(PbrDesc);

	// The SHADOWED direct-draw variant: the SAME vertex stage, the SAME attachment formats and the SAME
	// push constant, with ONE extra uniform block (`binding = 1`) and ONE extra sampler (`binding = 7`).
	// The unshadowed `Terrain.Pbr` layout is untouched, which is what keeps `P4.4`'s GPU-vs-CPU pixel
	// comparison on exactly the frame it graded before.
	FRHIGraphicsPipelineDesc ShadowDesc = PbrDesc;
	ShadowDesc.FragmentSpirv = std::span<const std::uint32_t>(ShadowFragmentSpirv.data(),
		ShadowFragmentSpirv.size());
	ShadowDesc.UniformBindingCount        = 2; // 0 = the frame block, 1 = the cascade block
	ShadowDesc.SampledTextureBindingCount = 4; // 4/5/6 = height + two splats, 7 = the shadow atlas
	ShadowDesc.DebugName = "Terrain.Pbr.Shadowed";
	ShadowPbrPipeline = Rhi.CreateGraphicsPipeline(ShadowDesc);

	FRHIGraphicsPipelineDesc RvtDesc = PbrDesc;
	RvtDesc.FragmentSpirv = std::span<const std::uint32_t>(RvtFragmentSpirv.data(), RvtFragmentSpirv.size());
	RvtDesc.SampledTextureBindingCount = 3; // 4 = heightmap (shared with the VS), 5 = page table, 6 = atlas
	// Deliberately NO storage buffer: the RVT fragment stage only READS the page table. Writing the
	// feedback ring from a fragment stage would require `fragmentStoresAndAtomics`, which this RHI does not
	// enable on any tier -- page requests belong to a compute pass.
	RvtDesc.StorageBufferBindingCount = 0;
	RvtDesc.DebugName = "Terrain.Rvt";
	RvtPipeline = Rhi.CreateGraphicsPipeline(RvtDesc);

	// The `PositionOnly` variants: no colour attachment, no fragment stage, the SAME vertex stage (so the
	// depth pass and the shading pass can never produce different geometry).
	for (std::size_t Variant = 0; Variant < KTerrainDepthVariants; ++Variant)
	{
		FRHIGraphicsPipelineDesc DepthDesc = PbrDesc;
		DepthDesc.ColorFormat = ERHIFormat::Unknown;
		DepthDesc.FragmentSpirv = std::span<const std::uint32_t>();
		DepthDesc.SampledTextureBindingCount = 1; // the vertex stage still reads the height field
		DepthDesc.bDepthWrite = true;
		// variant 0: Reverse-Z, no bias. variant 1: Reverse-Z + a CSM cascade's constant/slope bias.
		// variant 2: a standard [0, 1] orthographic light matrix (`LessOrEqual`) + the same bias.
		DepthDesc.DepthCompareOp = (Variant == 2u) ? ERHICompareOp::LessOrEqual : ERHICompareOp::Greater;
		DepthDesc.bDepthBias = (Variant != 0u);
		DepthDesc.DepthBiasConstant = (Variant != 0u) ? KTerrainDepthBiasConstant : 0.0f;
		DepthDesc.DepthBiasSlope = (Variant != 0u) ? KTerrainDepthBiasSlope : 0.0f;
		DepthDesc.DebugName = "Terrain.Depth";
		DepthPipelines[Variant] = Rhi.CreateGraphicsPipeline(DepthDesc);
	}

	FRHIComputePipelineDesc BakeDesc{};
	BakeDesc.ComputeSpirv = std::span<const std::uint32_t>(BakeSpirv.data(), BakeSpirv.size());
	BakeDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FTerrainBakePush));
	BakeDesc.UniformBindingCount = 1;
	BakeDesc.SampledTextureBindingCount = 3; // 4 = heightmap, 5 = splat0, 6 = splat1
	BakeDesc.StorageImageBindingCount = 1;   // 16 = the pool's physical atlas
	BakeDesc.DebugName = "Terrain.RvtBake";
	BakeProvider.Pipeline = Rhi.CreateComputePipeline(BakeDesc);
	BakeProvider.Heightmap = HeightmapTexture;
	BakeProvider.Splat0 = SplatTextures[0];
	BakeProvider.Splat1 = SplatTextures[1];
	BakeProvider.VirtualResolution = Config.RvtVirtualResolution;

	FRHIBufferDesc BakeUniformDesc{};
	BakeUniformDesc.SizeBytes = BlockBytes;
	BakeUniformDesc.Usage = ERHIBufferUsage::Uniform;
	BakeUniformDesc.Memory = ERHIMemoryUsage::CpuToGpu;
	BakeUniformDesc.DebugName = "Terrain.BakeUniform";
	BakeProvider.Uniform = Rhi.CreateBuffer(BakeUniformDesc);

	if (!PbrPipeline.IsValid() || !RvtPipeline.IsValid() || !DepthPipelines[0].IsValid()
		|| !DepthPipelines[1].IsValid() || !DepthPipelines[2].IsValid()
		|| !BakeProvider.Pipeline.IsValid() || !BakeProvider.Uniform.IsValid())
	{
		MAHO_LOG_ERROR("Terrain", "one of the terrain pipelines could not be created");
		return false;
	}

	// The shadowed variant is OPTIONAL in the sense that a device that rejects the extra bindings only
	// loses the shadow path: it is logged, never fatal, and `RecordTerrainPass` falls back to the
	// unshadowed PSO in that case rather than drawing nothing.
	if (!ShadowPbrPipeline.IsValid())
	{
		MAHO_LOG_WARN("Terrain",
			"the shadowed terrain pipeline could not be created; a pass that publishes a shadow atlas will "
			"render unshadowed instead");
	}

	RefreshBakeUniforms(Rhi);
	bGpuReady = true;
	++Stats.GpuInitializations;
	return true;
}

void FTerrainModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (HeightmapTexture.IsValid())
		{
			Rhi.DestroyTexture(HeightmapTexture);
		}
		for (FRHITextureHandle& Splat : SplatTextures)
		{
			if (Splat.IsValid())
			{
				Rhi.DestroyTexture(Splat);
			}
			Splat = FRHITextureHandle{};
		}
		if (VertexBuffer.IsValid())
		{
			Rhi.DestroyBuffer(VertexBuffer);
		}
		if (IndexBuffer.IsValid())
		{
			Rhi.DestroyBuffer(IndexBuffer);
		}
		for (FRHIBufferHandle& Block : FrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
		for (FRHIBufferHandle& Block : ShadowBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
		if (BakeProvider.Uniform.IsValid())
		{
			Rhi.DestroyBuffer(BakeProvider.Uniform);
		}
		if (BakeProvider.Pipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(BakeProvider.Pipeline);
		}
		if (PbrPipeline.IsValid())
		{
			Rhi.DestroyPipeline(PbrPipeline);
		}
		if (ShadowPbrPipeline.IsValid())
		{
			Rhi.DestroyPipeline(ShadowPbrPipeline);
		}
		if (RvtPipeline.IsValid())
		{
			Rhi.DestroyPipeline(RvtPipeline);
		}
		for (FRHIPipelineHandle& Depth : DepthPipelines)
		{
			if (Depth.IsValid())
			{
				Rhi.DestroyPipeline(Depth);
			}
			Depth = FRHIPipelineHandle{};
		}
	}

	HeightmapTexture = FRHITextureHandle{};
	VertexBuffer = FRHIBufferHandle{};
	IndexBuffer = FRHIBufferHandle{};
	PbrPipeline = FRHIPipelineHandle{};
	RvtPipeline = FRHIPipelineHandle{};
	ShadowPbrPipeline = FRHIPipelineHandle{};
	BakeProvider.Pipeline = FRHIComputePipelineHandle{};
	BakeProvider.Uniform = FRHIBufferHandle{};
	BakeProvider.Heightmap = FRHITextureHandle{};
	BakeProvider.Splat0 = FRHITextureHandle{};
	BakeProvider.Splat1 = FRHITextureHandle{};

	FrameBlocks.clear();
	FrameCursor = 0;
	ShadowBlocks.clear();
	ShadowCursor = 0;
	IndexCount = 0;
	VertexCount = 0;
	bGpuReady = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FTerrainModule::FillGpuFrame(const FTerrainDrawDesc& Desc, FTerrainGpuFrame& OutFrame) const noexcept
{
	const std::size_t LayerCount =
		(Layers.size() < KTerrainMaxMaterialLayers) ? Layers.size() : KTerrainMaxMaterialLayers;

	OutFrame.ViewProj = Desc.ViewProj;
	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z, 0.0f };

	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z, 1.0f };
	OutFrame.WorldParams = FVec4{ Config.WorldSizeX, Config.WorldSizeZ, 1.0f / Config.WorldSizeX,
		1.0f / Config.WorldSizeZ };
	OutFrame.BlendParams = FVec4{ Config.BlendDepth, Config.SlopeThreshold, Config.TriplanarSharpness,
		static_cast<float>(Desc.RvtMipLevel) };
	OutFrame.RvtParams = FVec4{ static_cast<float>(Desc.RvtId),
		static_cast<float>(Desc.RvtFeedbackCapacity), static_cast<float>(Heightfield.Resolution), 0.0f };

	for (std::size_t Index = 0; Index < KTerrainMaxMaterialLayers; ++Index)
	{
		const FTerrainMaterialLayer& Layer = Layers[Index];
		OutFrame.Layers[Index].AlbedoRoughness =
			FVec4{ Layer.BaseColor.X, Layer.BaseColor.Y, Layer.BaseColor.Z, Layer.Roughness };
		OutFrame.Layers[Index].HeightParams =
			FVec4{ Layer.HeightBias, Layer.HeightContrast, Layer.TilingScale, Layer.SlopeTriplanarStrength };
		OutFrame.Layers[Index].Slots = FVec4{ static_cast<float>(Layer.BindlessAlbedoSlot),
			static_cast<float>(Layer.BindlessNormalSlot), 0.0f, 0.0f };
	}

	OutFrame.LayerParams = FVec4{ static_cast<float>(LayerCount),
		static_cast<float>(Heightfield.Resolution),
		(Heightfield.Resolution > 0u) ? (1.0f / static_cast<float>(Heightfield.Resolution)) : 0.0f,
		GridSize };
}

bool FTerrainModule::BuildGpuFrame(const FTerrainDrawDesc& Desc, FTerrainGpuFrame& OutFrame) const
{
	if (!bInitialized)
	{
		return false;
	}
	FillGpuFrame(Desc, OutFrame);
	return true;
}

FRHIBufferHandle FTerrainModule::UploadFrameBlock(IRHI& Rhi, const FTerrainGpuFrame& Frame)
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
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FTerrainGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Block;
}

bool FTerrainModule::EnsureShadowBlocks(IRHI& Rhi)
{
	if (ShadowBlocks.size() >= KTerrainShadowBlockSlots)
	{
		return true;
	}
	// Lazily: a process that never publishes a cascade atlas allocates not one byte, which is what keeps
	// every pre-existing test's resource census unchanged.
	while (ShadowBlocks.size() < KTerrainShadowBlockSlots)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FTerrainShadowBlock));
		BlockDesc.Usage     = ERHIBufferUsage::Uniform;
		BlockDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Terrain.ShadowBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Terrain", "the cascade shadow block ring could not be created");
			return false;
		}
		ShadowBlocks.push_back(Block);
	}
	return true;
}

FRHIBufferHandle FTerrainModule::UploadShadowBlock(IRHI& Rhi, const FTerrainShadowBlock& Block)
{
	if (ShadowBlocks.empty())
	{
		return FRHIBufferHandle{};
	}
	const std::size_t Slot = ShadowCursor % ShadowBlocks.size();
	++ShadowCursor;
	const FRHIBufferHandle Target = ShadowBlocks[Slot];
	if (!Rhi.UploadBuffer(Target, std::as_bytes(std::span<const FTerrainShadowBlock>(&Block, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Target;
}

void FTerrainModule::RefreshBakeUniforms(IRHI& Rhi)
{
	if (!BakeProvider.Uniform.IsValid())
	{
		return;
	}
	FTerrainDrawDesc Desc{};
	Desc.CameraPos = FVec3{ 0.0f, 0.0f, 0.0f };
	Desc.SunDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	Desc.RvtId = KInvalidVirtualTextureId;
	Desc.RvtFeedbackCapacity = 1u;
	Desc.RvtMipLevel = 0u;
	FTerrainGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	(void)Rhi.UploadBuffer(BakeProvider.Uniform,
		std::as_bytes(std::span<const FTerrainGpuFrame>(&Frame, 1)));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::size_t FTerrainModule::DepthVariantFor(const FTerrainDepthPassDesc& Desc) noexcept
{
	if (Desc.DepthCompareOp == ERHICompareOp::LessOrEqual)
	{
		return 2u;
	}
	return Desc.bDepthBias ? 1u : 0u;
}

bool FTerrainModule::RecordTerrainPass(IRHI& Rhi, IRHICommandList& List, const FTerrainDrawDesc& Desc)
{
	if (!bGpuReady || !PbrPipeline.IsValid() || VertexCount == 0u || IndexCount == 0u)
	{
		return false;
	}
	if (!Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid() || Desc.Extent.Width == 0u
		|| Desc.Extent.Height == 0u)
	{
		return false;
	}
	const bool bRvt = (Desc.Mode == ETerrainShadingMode::RvtAtlas);
	// The shadow variant exists ONLY for the direct-draw path: the RVT stage samples a baked page (an albedo
	// cache of the same surface), so shadowing it would need a second stage the atlas' consumer does not
	// bind. A caller that asks for both gets the RVT look, which is the documented precedence.
	const bool bShadowRequested = !bRvt && Desc.ShadowCascadeCount > 0u && Desc.ShadowAtlas.IsValid()
		&& ShadowPbrPipeline.IsValid();
	FRHIPipelineHandle Pipeline = bRvt ? RvtPipeline : PbrPipeline;
	if (bShadowRequested)
	{
		Pipeline = ShadowPbrPipeline;
	}
	if (!Pipeline.IsValid())
	{
		return false;
	}
	if (bRvt && (!Desc.RvtPhysicalAtlas.IsValid() || !Desc.RvtPageTable.IsValid()))
	{
		return false;
	}

	// 1) The CDLOD cut for this camera.
	std::array<FVec4, KTerrainFrustumPlaneCount> Planes{};
	TerrainExtractFrustumPlanes(Desc.ViewProj, std::span<FVec4>(Planes.data(), Planes.size()));

	std::vector<FTerrainPatchInstance>& Nodes = ScratchNodes;
	if (Nodes.size() < 4096u)
	{
		Nodes.resize(4096u);
	}
	const std::uint32_t Count =
		SelectCdlodNodes(Desc.CameraPos, std::span<const FVec4>(Planes.data(), Planes.size()),
			std::span<FTerrainPatchInstance>(Nodes.data(), Nodes.size()));
	if (Count == 0u)
	{
		return false;
	}

	// 2) The frame block (`CpuToGpu`, so zero blocking uploads).
	FTerrainGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	// 2b) The cascade block, in its OWN ring slot: it is what turns the sun's direct term into a shadowed
	// one. Same `CpuToGpu` argument as the frame block, but a separate buffer because `FTerrainGpuFrame` is
	// a frozen 544 B ABI the CPU reference and the RVT baker both index.
	FRHIBufferHandle ShadowBlock{};
	if (bShadowRequested && EnsureShadowBlocks(Rhi))
	{
		FTerrainShadowBlock Block2{};
		for (std::uint32_t Cascade = 0; Cascade < KTerrainMaxCascades; ++Cascade)
		{
			Block2.ViewProj[Cascade] = Desc.ShadowViewProj[Cascade];
			Block2.Splits[Cascade]   = Desc.ShadowSplits[Cascade];
		}
		Block2.Params = FVec4{ static_cast<float>((std::min)(Desc.ShadowCascadeCount,
								static_cast<std::uint32_t>(KTerrainMaxCascades))),
			Desc.ShadowStrength, Desc.ShadowAmbient, 0.0f };
		ShadowBlock = UploadShadowBlock(Rhi, Block2);
	}
	// A shadow pipeline with no block would read another frame's cascades: fall back instead.
	if (bShadowRequested && !ShadowBlock.IsValid())
	{
		Pipeline = PbrPipeline;
	}

	// 3) Record: clear, bind, one push-constant'd indexed draw per patch.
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
	if (bRvt)
	{
		// Slot order matters: Set 0 binding 4 carries the HEIGHT FIELD in both stages (a binding cannot be
		// float-typed in the vertex stage and uint-typed in the fragment stage), so the page table takes
		// binding 5 and the atlas binding 6.
		List.BindSampledTexture(0, HeightmapTexture, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(1, Desc.RvtPageTable, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(2, Desc.RvtPhysicalAtlas, ERHISamplerType::LinearClamp);
	}
	else
	{
		List.BindSampledTexture(0, HeightmapTexture, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(1, SplatTextures[0], ERHISamplerType::NearestClamp);
		List.BindSampledTexture(2, SplatTextures[1], ERHISamplerType::NearestClamp);
		// Slot 3 (`binding = 7`) is declared ONLY by the shadow variant: binding it on the unshadowed PSO
		// would be a descriptor in an undeclared slot (a validation error), and an unbound declared slot is
		// the other one, so the pair is bound exactly when the variant that declares it was selected.
		if (ShadowBlock.IsValid() && Pipeline == ShadowPbrPipeline)
		{
			List.BindUniformBuffer(1, ShadowBlock);
			List.BindSampledTexture(3, Desc.ShadowAtlas, ERHISamplerType::LinearClamp);
		}
	}
	List.BindVertexBuffer(0, VertexBuffer);
	List.BindIndexBuffer(IndexBuffer, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);

	const std::uint32_t Bytes = KTerrainPatchInstanceBytes;
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		List.PushConstants(Pipeline, 0u, Bytes, &Nodes[Index]);
		List.DrawIndexed(IndexCount);
	}
	List.EndRendering();

	++Stats.TerrainPasses;
	Stats.DrawnPatchCount = Count;
	Stats.DrawnTriangleCount += static_cast<std::uint64_t>(Count) * (IndexCount / 3u);
	return true;
}

bool FTerrainModule::RecordTerrainDepthPass(
	IRHI& Rhi, IRHICommandList& List, const FTerrainDepthPassDesc& Desc)
{
	if (!bGpuReady || VertexCount == 0u || IndexCount == 0u || !Desc.DepthTarget.IsValid()
		|| Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}
	const std::size_t Variant = DepthVariantFor(Desc);
	const FRHIPipelineHandle Pipeline = DepthPipelines[Variant];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	std::array<FVec4, KTerrainFrustumPlaneCount> Planes{};
	TerrainExtractFrustumPlanes(Desc.ViewProj, std::span<FVec4>(Planes.data(), Planes.size()));

	std::vector<FTerrainPatchInstance>& Nodes = ScratchNodes;
	if (Nodes.size() < 4096u)
	{
		Nodes.resize(4096u);
	}
	const std::uint32_t Count =
		SelectCdlodNodes(Desc.CameraPos, std::span<const FVec4>(Planes.data(), Planes.size()),
			std::span<FTerrainPatchInstance>(Nodes.data(), Nodes.size()));
	if (Count == 0u)
	{
		return false;
	}

	FTerrainDrawDesc FrameDesc{};
	FrameDesc.ViewProj = Desc.ViewProj;
	FrameDesc.CameraPos = Desc.CameraPos;
	FrameDesc.SunDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	FrameDesc.RvtId = KInvalidVirtualTextureId;
	FrameDesc.RvtFeedbackCapacity = 1u;
	FTerrainGpuFrame Frame{};
	FillGpuFrame(FrameDesc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	List.TransitionTexture(Desc.DepthTarget, Desc.DepthCurrentState,
		ERHITextureState::DepthStencilAttachment);

	FRHIRenderingDepthAttachment DepthAttachment{};
	DepthAttachment.Texture = Desc.DepthTarget;
	DepthAttachment.LoadOp = Desc.bClearDepth ? ERHILoadOp::Clear : ERHILoadOp::Load;
	DepthAttachment.StoreOp = ERHIStoreOp::Store;
	DepthAttachment.ClearDepth = Desc.ClearDepth;

	FRHIRenderingInfo Info{};
	// The render area is the WHOLE target even for a quadrant: `bClearDepth == false` then preserves the
	// three tiles the other cascades already filled (a render area shrunk to the quadrant would be legal
	// but would also make the "clear once, then draw four cascades" contract impossible to express).
	Info.RenderArea = Desc.Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>();
	Info.DepthAttachment = &DepthAttachment;

	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, HeightmapTexture, ERHISamplerType::NearestClamp);
	List.BindVertexBuffer(0, VertexBuffer);
	List.BindIndexBuffer(IndexBuffer, 0u, true);
	// The OPTIONAL sub-viewport: four `1024 x 1024` quadrants of one `2048 x 2048` 2x2 CSM atlas. All four
	// zero means "the whole target", which is the pre-existing behaviour every other caller gets.
	const bool bSubViewport = Desc.ViewportWidth > 0u && Desc.ViewportHeight > 0u;
	const std::uint32_t ViewX = bSubViewport ? Desc.ViewportX : 0u;
	const std::uint32_t ViewY = bSubViewport ? Desc.ViewportY : 0u;
	const std::uint32_t ViewW = bSubViewport ? Desc.ViewportWidth : Desc.Extent.Width;
	const std::uint32_t ViewH = bSubViewport ? Desc.ViewportHeight : Desc.Extent.Height;
	List.SetViewport(static_cast<float>(ViewX), static_cast<float>(ViewY), static_cast<float>(ViewW),
		static_cast<float>(ViewH));
	List.SetScissor(static_cast<std::int32_t>(ViewX), static_cast<std::int32_t>(ViewY), ViewW, ViewH);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		List.PushConstants(Pipeline, 0u, KTerrainPatchInstanceBytes, &Nodes[Index]);
		List.DrawIndexed(IndexCount);
	}
	List.EndRendering();

	++Stats.DepthPasses;
	return true;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, `VirtualTexture` is an OPTIONAL accelerator
// reached through a pure interface, and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KTerrainDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FTerrainModule, "Terrain", KTerrainDependencies)
