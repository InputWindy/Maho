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
///   - **Stage 3A: an OPTIONAL `Plugins/Rendering/Material` route.** When a host binds a material instance
///     (`SetMaterialInstance`) the CDLOD lattice is rasterised through the material's generated
///     `TerrainCdlod` stage into the `{InstanceId + 1, MaterialFlags}` visibility buffer, and the material's
///     compute resolve shades it into pure linear HDR out of the unified `MaterialParamSSBO`. The probe is
///     header-only and anonymous (`Maho::GetMaterialService()`), so this DLL still imports nothing but
///     MahoCore + CRT + KERNEL32 and a process without `Material.dll` keeps the native path, byte for byte.
#include "TerrainCdlod.h"
#include "TerrainShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
// Stage 3A: the ONLY place this plugin ever sees a material type. `Material.dll` is never linked (the
// CMake target names the header-only `Material.Interfaces` include path), so `GetMaterialService()` below is
// an anonymous run-time probe and a process without the plugin keeps the native path byte for byte.
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Terrain/ITerrain.h>
// Wave 1A: the ONE header that knows both sides of the terrain <-> physics bridge. It is header-only and
// resolves `Maho::GetPhysicsService()` anonymously, so `Terrain.dll` still imports nothing but
// MahoCore + CRT + KERNEL32 and a process without `Physics.dll` keeps the pre-1A behaviour byte for byte.
#include <Terrain/TerrainCollisionBridge.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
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

// ── M7 Phase 1: non-blocking dirty-rect upload ────────────────────────────────────────────────────

/// @brief Bytes of ONE `CpuToGpu` staging slice (`4 MiB`), i.e. the most one frame may upload by default.
constexpr std::uint64_t KTerrainDirtyStagingBytes = 4ull * 1024ull * 1024ull;

/// @brief Upper bound on the staging ring depth (the RHI's own in-flight ceiling is 16).
constexpr std::size_t KTerrainMaxDirtyStagingSlots = 16;

/// @brief Most sub-rectangles one `RecordDirtyUploads` pass will coalesce (keeps one brush cheap).
constexpr std::size_t KTerrainMaxDirtyUploadRects = KTerrainDefaultMaxUploadRectsPerFrame;

/// @brief RGBA8 / R32_SFloat texel block of both terrain source textures (4 B per texel either way).
/// @note 外部格式/external byte format: a TEXTURE-format texel width, not a C++ struct's layout.
constexpr std::uint32_t KTerrainSourceTexelBytes = 4u;

// ── Stage 3A: the `Plugins/Rendering/Material` bridge ──────────────────────────────────────────────────────────

/// @brief How many `CpuToGpu` material frame-constant (`UBO 0`) slots the bridge ring owns.
///
/// A ring for the same reason the native frame block has one: a frame in flight still reads the bytes it
/// was handed at submit time. Four slots cover the four-in-flight ceiling the RHI's own ring uses.
constexpr std::size_t KTerrainMaterialFrameSlots = 4;

/// @brief The sun irradiance scale the material light context publishes (`Scalar`/`Vector` params override).
///
/// A8: RETIRED. There is no plugin-side sun strength any more: `FTerrainDrawDesc::SunIrradiance` is the
/// caller's linear irradiance (a project converts its authored lux with
/// `Maho::AtmosphereLuxToLinearSunRadiance` once, at the call site), and both the native frame block and
/// this material light context consume that number. Nothing in this plugin may invent a sun again.

/// @brief The `KMaterialVertexStride`-sized vertex of a material-compatible mesh (`64 B`, five attributes).
///
/// Terrain supplies the CDLOD LATTICE through this contract and nothing else: the height comes from the
/// material's `vertexOffsetCode` (which reads the height map), exactly like UE's `LandscapeVertexFactory`.
struct FTerrainMaterialVertex
{
	float Position[3] = { 0.0f, 0.0f, 0.0f }; ///< location 0, offset 0  (local XZ lattice, y == 0)
	float Normal[3]   = { 0.0f, 1.0f, 0.0f }; ///< location 1, offset 12 (flat up: the material derives N)
	float Uv0[2]      = { 0.0f, 0.0f };       ///< location 2, offset 24 (the patch's normalised UV)
	float Tangent[4]  = { 1.0f, 0.0f, 0.0f, 1.0f }; ///< location 3, offset 32
	float Color[4]    = { 1.0f, 1.0f, 1.0f, 1.0f }; ///< location 4, offset 48
};

static_assert(sizeof(FTerrainMaterialVertex) == KMaterialVertexStride,
	"the terrain material lattice vertex must match the frozen 64 B material vertex contract");
static_assert(offsetof(FTerrainMaterialVertex, Normal) == KMaterialVertexAttributes[1].Offset
		&& offsetof(FTerrainMaterialVertex, Uv0) == KMaterialVertexAttributes[2].Offset
		&& offsetof(FTerrainMaterialVertex, Tangent) == KMaterialVertexAttributes[3].Offset
		&& offsetof(FTerrainMaterialVertex, Color) == KMaterialVertexAttributes[4].Offset,
	"the five attribute offsets are the ones the material emitter declares");

/// @brief The push-constant block every generated material shader reads (`mat4 Model` + four `uint32`).
struct FTerrainMaterialPush
{
	float         Model[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f };
	std::uint32_t InstanceId         = 0; ///< the `MaterialParamSSBO` header index (`GetInstanceIndex`)
	std::uint32_t MaterialFlags      = 0; ///< per-draw feature bits (0 == the material's own defaults)
	std::uint32_t OutlineColorPacked = 0;
	std::uint32_t Reserved           = 0;
};

static_assert(sizeof(FTerrainMaterialPush) == KMaterialPushConstantBytes,
	"the material push-constant block is 64 B of model matrix + 16 B of selectors");

/// @brief The raster pass a terrain material draw may enter through, decided by the COLOUR TARGET format.
///
/// WHY THE VISIBILITY BUFFER IS THE ONLY DOOR
///   `Plugins/Rendering/Material` splits its passes in two: `EMaterialPassType::MaterialShading` is a pure COMPUTE
///   pass (tile-binned resolve, no vertex / fragment stage is ever emitted for it), while the only raster
///   pass a `TerrainCdlod` permutation can legally produce is `VisBufferRaster` -- `ForwardTranslucent` is
///   pruned for terrain by `SupportsForwardTranslucent`, `SurfaceCacheCapture` by
///   `SupportsSurfaceCacheCapture`, and `RvtBake` needs `UsageFlags::RvtBake` (a bake target, not the
///   scene). The architecture is therefore the Stage-3 one: the geometry plugin RASTERISES
///   `{InstanceId + 1, PackedTri}` into a `R32G32_UInt` visibility buffer and the material's compute
///   resolve turns it into PURE LINEAR HDR `SceneColor`.
///
/// So `true` + `OutPass == VisBufferRaster` for a `R32G32_UInt` target, and `false` for every other
/// format: a caller that renders terrain straight into an HDR colour target gets the plugin's own
/// `DirectDraw` / `RvtAtlas` stage instead, because no terrain material raster pass exists for it.
/// @param ColorFormat The colour attachment the caller is about to render into.
/// @param OutPass     Receives `VisBufferRaster` when the function returns `true`.
[[nodiscard]] bool TerrainMaterialPassForFormat(ERHIFormat ColorFormat,
	EMaterialPassType& OutPass) noexcept
{
	if (ColorFormat != ERHIFormat::R32G32_UInt)
	{
		return false;
	}
	OutPass = EMaterialPassType::VisBufferRaster;
	return true;
}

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

// The C++ mirror stays FLAT (the module fills eight `int32` one by one) while the kernel reads two
// `ivec4` rows: `TerrainBakePush.block` owns the layout, and every scalar below is pinned against the
// generated offsets, so "flat scalar N" and "row N / 4, component N % 4" are the SAME byte by proof.
static_assert(sizeof(FTerrainBakePush) == TerrainDetail::KTerrainBakeBlockBytes,
	"the bake push block must be the generated std430 range of `TerrainBakePush.block` (32 B)");
static_assert(offsetof(FTerrainBakePush, PageX) == TerrainDetail::KTerrainBakeOffset_Page
		&& offsetof(FTerrainBakePush, PageY) == TerrainDetail::KTerrainBakeOffset_Page + 4u
		&& offsetof(FTerrainBakePush, MipLevel) == TerrainDetail::KTerrainBakeOffset_Page + 8u
		&& offsetof(FTerrainBakePush, VirtualResolution) == TerrainDetail::KTerrainBakeOffset_Page + 12u,
	"the four page scalars must land inside the generated `uPage` row (offset / span 16 B)");
static_assert(offsetof(FTerrainBakePush, DstX) == TerrainDetail::KTerrainBakeOffset_Target
		&& offsetof(FTerrainBakePush, DstY) == TerrainDetail::KTerrainBakeOffset_Target + 4u
		&& offsetof(FTerrainBakePush, TileSize) == TerrainDetail::KTerrainBakeOffset_Target + 8u
		&& offsetof(FTerrainBakePush, Border) == TerrainDetail::KTerrainBakeOffset_Target + 12u,
	"the four destination scalars must land inside the generated `uTarget` row (offset 16, span 16 B)");
static_assert(TerrainDetail::KTerrainBakeSpan_Page == 16u && TerrainDetail::KTerrainBakeSpan_Target == 16u,
	"both bake push rows are one std430 `ivec4`");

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
		// `TerrainDetail::KTerrainBinding` is the `binding = 0` the generated `TerrainFrame` declaration
		// carries: the descriptor slot the bake kernel reads is the shader's own number, not a copy.
		List.BindUniformBuffer(TerrainDetail::KTerrainBinding, Uniform);
		// `texelFetch` only, so the sampler state is irrelevant -- NearestClamp states that in one word.
		List.BindSampledTexture(0, Heightmap, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(1, Splat0, ERHISamplerType::NearestClamp);
		List.BindSampledTexture(2, Splat1, ERHISamplerType::NearestClamp);
		List.BindStorageTexture(0, PhysicalAtlas);
		List.PushComputeConstants(Pipeline, 0u, TerrainDetail::KTerrainBakeBlockBytes, &Push);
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
		// The two cross-thread counters are atomics on purpose: a worker thread applies an edit while the
		// frame thread (or a test) reads the stats, and a torn 64-bit read is not an acceptable observable.
		Stats.PartialEditCount       = PartialEditCounter.load(std::memory_order_relaxed);
		Stats.PendingDirtyRegionCount = PendingRegionCount.load(std::memory_order_relaxed);
		return Stats;
	}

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

	// ── M7 Phase 1: thread-safe disjoint partial editing + non-blocking GPU dirty uploads ───────
	[[nodiscard]] bool ApplyHeightDeltaRect(
		const FTerrainTexelRect& Rect, std::span<const float> DeltaHeights) override;
	[[nodiscard]] bool SetHeightRect(
		const FTerrainTexelRect& Rect, std::span<const float> Heights) override;
	[[nodiscard]] bool SetSplatRect(
		const FTerrainTexelRect& Rect, std::span<const std::uint8_t> SplatWeights8) override;
	[[nodiscard]] bool HasPendingDirtyRegions() const noexcept override;
	[[nodiscard]] std::size_t CopyPendingDirtyRegions(
		std::span<FTerrainDirtyRegion> OutRegions) const override;
	[[nodiscard]] bool RecordDirtyUploads(IRHI& Rhi, IRHICommandList& List,
		const FTerrainDirtyUploadDesc& Desc,
		std::span<FTerrainDirtyRegion> OutUploadedRegions = {},
		std::size_t* OutUploadedCount = nullptr) override;

	// ── Wave 1A: terrain collision (appended virtuals: no pre-existing vtable slot moved) ───────
	[[nodiscard]] bool ExportHeightfieldCollisionDesc(FTerrainHeightfieldCollisionDesc& OutDesc) const override;
	[[nodiscard]] bool RegisterHeightfieldCollision(std::uint32_t LayerMask = 0xFFFFFFFFu) override;
	[[nodiscard]] bool SyncHeightfieldCollisionRegion(const FTerrainTexelRect& Rect) override;
	[[nodiscard]] bool ReleaseHeightfieldCollision() override;
	[[nodiscard]] bool IsHeightfieldCollisionRegistered() const noexcept override;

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

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────

	/// @brief The live material service, or `nullptr` (the header-only anonymous probe).
	[[nodiscard]] static IMaterialService* ProbeMaterialService() noexcept;

	/// @brief Resolves (or re-resolves) the `TerrainCdlod` PSO for the bound instance and these formats.
	///
	/// The PSO belongs to `Material.dll` and is NEVER destroyed here; this only caches the handle. A
	/// pruned permutation, a compiling one, a stale handle and a missing plugin all yield `false`, which is
	/// the documented and counted fallback.
	[[nodiscard]] bool EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat);

	/// @brief Resolves the POSITION-ONLY (`DepthOnly`) variant used by the CSM / depth pre-pass.
	[[nodiscard]] bool EnsureMaterialDepthPipeline();

	/// @brief Lazily creates the `64 B`-stride lattice mesh and the `UBO 0` ring the material path draws.
	///
	/// Lazy ON PURPOSE: a process that never binds a material instance allocates not one byte, so every
	/// pre-existing resource census / blocking-upload assertion stays exactly where it was.
	[[nodiscard]] bool EnsureMaterialDrawResources(IRHI& Rhi);

	/// @brief Builds the `(GridSize + 1)^2` material-contract lattice (the SAME index buffer, reused).
	[[nodiscard]] bool CreateMaterialContractMesh(IRHI& Rhi);

	/// @brief Fills the `FMaterialFrameConstants` block (region map + the light context) for one pass.
	[[nodiscard]] static FMaterialFrameConstants BuildMaterialFrameConstants(const FTerrainDrawDesc& Desc,
		const IMaterialService& Material) noexcept;

	/// @brief Uploads one `FMaterialFrameConstants` into the ring and returns the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadMaterialFrameBlock(IRHI& Rhi,
		const FMaterialFrameConstants& FrameConstants);

	/// @brief Records the terrain through the bound material's PSO (linear HDR / VisBuffer, no re-encode).
	[[nodiscard]] bool RecordMaterialTerrainPass(IRHI& Rhi, IRHICommandList& List,
		const FTerrainDrawDesc& Desc);

	/// @brief Records the depth / CSM pass through the material's `DepthOnly` PSO.
	[[nodiscard]] bool RecordMaterialTerrainDepthPass(IRHI& Rhi, IRHICommandList& List,
		const FTerrainDepthPassDesc& Desc, std::span<const FTerrainPatchInstance> Nodes);

	/// @brief Releases every GPU object the bridge owns (never the material service's PSO).
	void ReleaseMaterialResources();

	// ── M7 Phase 1: partial editing / dirty tracking helpers ───────────────────────────────────

	/// @brief `true` when `Rect` is a non-empty, in-bounds texel rectangle and `TexelCount` can supply it.
	[[nodiscard]] bool ValidateEditRect(const FTerrainTexelRect& Rect,
		std::size_t TexelCount) const noexcept;

	/// @brief Appends one edited rectangle to the pending queue and marks its CDLOD tiles dirty.
	///
	/// Runs AFTER the caller wrote the texels, so the lock it takes protects only a few appends and flag
	/// sets -- never a pixel block. Two threads editing disjoint rects therefore never serialize on the
	/// expensive part, and the tile flags only record WHICH tiles must be recomputed, never the data itself.
	void MarkRegionPending(const FTerrainTexelRect& Rect, ETerrainDirtyChannelMask Channels);

	/// @brief Recomputes every tile the edits since the last flush touched, then the global height range.
	///
	/// Called on the frame thread before any CDLOD selection / upload pass, so `SelectCdlodNodes` reads a
	/// table that is exactly the one a full rescan would produce.
	void FlushDirtyTileBounds() const;

	/// @brief Lazily creates the `(Slot, FramesInFlight)` `CpuToGpu` staging ring the uploads pack into.
	[[nodiscard]] bool EnsureDirtyUploadStaging(IRHI& Rhi);

	/// @brief Destroys the staging ring (called from `ReleaseGpuResources`, so 0 handles leak).
	void ReleaseDirtyUploadStaging();

	/// @brief Writes ONE channel's sub-rectangle of an edited region into `OutPacked` (tightly packed rows).
	void PackDirtyChannelBytes(const FTerrainTexelRect& Rect, ETerrainDirtyChannelMask Channel,
		std::vector<std::byte>& OutPacked) const;

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*          RHI    = nullptr;
	IRenderService* Render = nullptr;

	FTerrainConfig Config{};
	std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers> Layers{};
	mutable TerrainDetail::FGeneratedHeightfield Heightfield{};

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

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────
	//
	// All zero/false by default, which is exactly "no material bound": the native path is the default and
	// the ONLY path a process without `Material.dll` can ever take.

	/// @brief The packed `{Generation, Index}` id last requested (`0` == unbound).
	std::uint32_t MaterialInstanceId = KTerrainNoMaterialInstance;

	/// @brief The id / target shape the cached `MaterialPipeline` was resolved FOR (a mismatch re-asks).
	std::uint32_t      MaterialPsoInstanceId = KTerrainNoMaterialInstance;
	ERHIFormat         MaterialPsoColorFormat = ERHIFormat::Unknown;
	ERHIFormat         MaterialPsoDepthFormat = ERHIFormat::Unknown;
	EMaterialPassType  MaterialPsoPassType = EMaterialPassType::MaterialShading;

	/// @brief The resolved PSO. Owned by `Material.dll`: destroyed by the service, never by this module.
	FRHIPipelineHandle MaterialPipeline{};

	/// @brief The service OBJECT the cached handles belong to.
	///
	/// A hot reload replaces the object (a fresh `ShaderMap`), so a handle resolved against the previous
	/// instance is a dangling one. Comparing the pointer is what makes the re-resolve happen exactly once,
	/// on the frame after the reload, instead of drawing through a stale PSO.
	IMaterialService* MaterialServiceAtResolution = nullptr;

	/// @brief The material's `DepthOnly` (position-only) PSO, cached for the CSM / pre-pass route.
	FRHIPipelineHandle MaterialDepthPipeline{};
	std::uint32_t     MaterialDepthPsoInstanceId = KTerrainNoMaterialInstance;
	IMaterialService* MaterialDepthServiceAtResolution = nullptr;

	/// @brief `true` while the last resolution actually produced a live PSO.
	bool bMaterialPipelineLive = false;

	/// @brief The `64 B`-stride CDLOD lattice (`KMaterialVertexStride` bytes/vertex), built lazily.
	FRHIBufferHandle MaterialVertices{};

	/// @brief The `FMaterialFrameConstants` `UBO 0` ring (288 B each), built lazily.
	std::vector<FRHIBufferHandle> MaterialFrameBlocks;
	std::size_t                   MaterialFrameCursor = 0;

	// ── M7 Phase 1: thread-safe partial editing + non-blocking dirty uploads ───────────────────
	//
	// `Heightfield` is MUTABLE because the frame-thread flush runs from the CONST `SelectCdlodNodes` (the
	// CDLOD cut has to see the post-edit envelope). It is still single-writer in practice: texel writes
	// happen lock-free on the edit threads, the tile table is only rebuilt by the flush on the frame thread
	// and by `GenerateFantasyHeightmap` before any edit exists.

	/// @brief Serializes the pending-dirty queue, the tile dirty flags and the edit counters.
	///
	/// Held for a handful of appends / flag sets, never while a pixel block is copied.
	mutable std::mutex EditSyncMutex;

	/// @brief Edit rectangles recorded since the last successful `RecordDirtyUploads` pass.
	mutable std::vector<FTerrainDirtyRegion> PendingDirtyRegions;

	/// @brief `1` per tile whose min/max must be recomputed before the next CDLOD cut (`TileCountX^2`).
	mutable std::vector<std::uint8_t> DirtyBoundsTiles;

	/// @brief `true` while `DirtyBoundsTiles` contains at least one set bit (atomic: set off the frame thread).
	mutable std::atomic<bool> bTileBoundsDirty{ false };

	/// @brief Number of successful partial edits since `Initialize` (atomic: incremented off the frame thread).
	std::atomic<std::uint64_t> PartialEditCounter{ 0 };

	/// @brief Published pending-region count (atomic mirror of `PendingDirtyRegions.size()`).
	std::atomic<std::uint32_t> PendingRegionCount{ 0 };

	/// @brief The `CpuToGpu` staging ring the dirty uploads pack into (one 4 MiB slice per frame slot).
	std::vector<FRHIBufferHandle> DirtyUploadStagingBuffers;

	// ── Wave 1A: the terrain's collision body registration ─────────────────────────────────────
	//
	// ATOMICS on purpose: an edit thread reads these three fields on EVERY successful height write (to push
	// the delta into physics), while the frame thread is the one that registers / releases the body. A
	// plain member would make that a data race; three relaxed loads cost nothing next to the O(area) texel
	// write that follows them.
	//
	// The service is identified by its ADDRESS ONLY (`const void*`), never dereferenced: a hot-reloaded or
	// re-installed `Physics.dll` hands out a different pointer, and comparing it is what tells this module
	// that its handle belongs to a process generation that no longer exists.

	/// @brief `Index` of the registered collision body (`0` == nothing registered).
	std::atomic<std::uint32_t> CollisionHandleIndex{ 0u };

	/// @brief `Generation` of the registered collision body (`0` == nothing registered).
	std::atomic<std::uint32_t> CollisionHandleGeneration{ 0u };

	/// @brief The `IPhysicsService` ADDRESS the handle belongs to (identity comparison only, never deref).
	std::atomic<const void*> CollisionServiceToken{ nullptr };

	/// @brief The layer mask the body was registered with (re-applied by a re-registration).
	std::atomic<std::uint32_t> CollisionLayerMask{ 0xFFFFFFFFu };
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

	// M7 Phase 1: a fresh field has nothing pending and no stale tile flags -- the generator already built
	// the tile min/max cache, so the first CDLOD cut is accelerated without a flush.
	{
		const std::lock_guard<std::mutex> Guard(EditSyncMutex);
		PendingDirtyRegions.clear();
		DirtyBoundsTiles.assign(Heightfield.TileMinHeights.size(), std::uint8_t{ 0 });
		bTileBoundsDirty.store(false, std::memory_order_relaxed);
	}
	PendingRegionCount.store(0u, std::memory_order_relaxed);
	PartialEditCounter.store(0u, std::memory_order_relaxed);
	Stats.PartialEditCount        = 0;
	Stats.DirtyUploadPasses        = 0;
	Stats.DirtyRectsUploaded       = 0;
	Stats.DirtyTexelsUploaded      = 0;
	Stats.PendingDirtyRegionCount  = 0;

	bInitialized = true;

	// Wave 1A: a full re-generation invalidates the registered collision body's samples (a new field was
	// just built), so the body is re-registered from the NEW lattice when one was live.
	if (CollisionHandleIndex.load(std::memory_order_relaxed) != 0u)
	{
		(void)RegisterHeightfieldCollision(CollisionLayerMask.load(std::memory_order_relaxed));
	}
	return true;
}

void FTerrainModule::Shutdown()
{
	// Wave 1A: the collision body describes the field that is about to be destroyed, so it goes with it.
	(void)ReleaseHeightfieldCollision();

	ReleaseGpuResources();

	// M7 Phase 1: the pending dirty queue and the tile flags describe the height field that is about to be
	// destroyed, so they go with it. Without this, `HasPendingDirtyRegions()` keeps answering `true` on a
	// dead module and a later pass would try to upload texels out of a field that no longer exists.
	{
		const std::lock_guard<std::mutex> Guard(EditSyncMutex);
		PendingDirtyRegions.clear();
		DirtyBoundsTiles.clear();
		bTileBoundsDirty.store(false, std::memory_order_relaxed);
	}
	PendingRegionCount.store(0u, std::memory_order_relaxed);
	PartialEditCounter.store(0u, std::memory_order_relaxed);
	Stats.PartialEditCount         = 0;
	Stats.DirtyUploadPasses        = 0;
	Stats.DirtyRectsUploaded       = 0;
	Stats.DirtyTexelsUploaded      = 0;
	Stats.PendingDirtyRegionCount  = 0;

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
	// M7 Phase 1: consume the edits recorded since the last cut BEFORE the quadtree walk, so the envelope
	// this selection culls and emits against is exactly the post-edit one (bit-identical to a full rescan).
	FlushDirtyTileBounds();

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
// M7 Phase 1: thread-safe DISJOINT partial edits
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The three editors below share one shape, and the shape is the whole concurrency argument:
//
//   1. VALIDATE (branch free of shared mutation);
//   2. WRITE the texels LOCK-FREE. Two edits that the caller guarantees disjoint touch disjoint bytes, so
//      there is no shared write at all -- this is where all the real work (up to a full 2049 x 2049
//      repaint) happens, and it scales with cores;
//   3. RECORD under `EditSyncMutex`: append one rectangle, set a few tile flags, bump a counter. Nanoseconds,
//      no pixel iteration, so the mutex never becomes the bottleneck a coarse lock would.
//
// The tile min/max cache is NOT patched here (patching it would mean the second thread writing the other
// half of the same 16 x 16 tile would race on one float). It is recomputed from `Heights` by the frame
// thread in `FlushDirtyTileBounds`, which is why two edits inside ONE tile are still 100% race-free AND the
// resulting envelope is bit-identical to a full rescan.

bool FTerrainModule::ValidateEditRect(const FTerrainTexelRect& Rect, std::size_t TexelCount) const noexcept
{
	if (!bInitialized || !Heightfield.bValid || Heightfield.Resolution < 2u)
	{
		return false;
	}
	if (Rect.IsEmpty())
	{
		return false;
	}
	const std::uint32_t Res = Heightfield.Resolution;
	// `>=` on the origin and a subtraction on the size: `Offset + Width` could overflow a hostile input,
	// while `Width > Res - Offset` cannot once `Offset < Res` is known.
	if (Rect.OffsetX >= Res || Rect.OffsetZ >= Res)
	{
		return false;
	}
	if (Rect.Width > Res - Rect.OffsetX || Rect.Height > Res - Rect.OffsetZ)
	{
		return false;
	}
	return TexelCount >= static_cast<std::size_t>(Rect.Width) * Rect.Height;
}

void FTerrainModule::MarkRegionPending(const FTerrainTexelRect& Rect, ETerrainDirtyChannelMask Channels)
{
	const std::lock_guard<std::mutex> Guard(EditSyncMutex);

	PendingDirtyRegions.push_back(FTerrainDirtyRegion{ Rect, Channels });
	const std::size_t PendingSize = PendingDirtyRegions.size();
	PendingRegionCount.store(static_cast<std::uint32_t>((std::min)(PendingSize,
		static_cast<std::size_t>(0xFFFFFFFFu))), std::memory_order_relaxed);
	PartialEditCounter.fetch_add(1u, std::memory_order_relaxed);

	// A splat-only stroke cannot change the height envelope, so it must not dirty a single tile.
	if (!HasTerrainDirtyChannel(Channels, ETerrainDirtyChannelMask::Heightmap))
	{
		return;
	}
	if (Heightfield.TileCountX == 0u || Heightfield.TileCountZ == 0u
		|| Heightfield.TileMinHeights.empty())
	{
		return;
	}
	if (DirtyBoundsTiles.size() != Heightfield.TileMinHeights.size())
	{
		DirtyBoundsTiles.assign(Heightfield.TileMinHeights.size(), std::uint8_t{ 0 });
	}
	const std::uint32_t TileSize =
		(Heightfield.TileSize == 0u) ? KTerrainEditTileSize : Heightfield.TileSize;
	const std::uint32_t MaxIndex = Heightfield.Resolution - 1u;
	const std::uint32_t LastX = (std::min)(Rect.OffsetX + Rect.Width - 1u, MaxIndex);
	const std::uint32_t LastZ = (std::min)(Rect.OffsetZ + Rect.Height - 1u, MaxIndex);
	const std::uint32_t TileX0 = (std::min)(Rect.OffsetX / TileSize, Heightfield.TileCountX - 1u);
	const std::uint32_t TileX1 = (std::min)(LastX / TileSize, Heightfield.TileCountX - 1u);
	const std::uint32_t TileZ0 = (std::min)(Rect.OffsetZ / TileSize, Heightfield.TileCountZ - 1u);
	const std::uint32_t TileZ1 = (std::min)(LastZ / TileSize, Heightfield.TileCountZ - 1u);
	for (std::uint32_t TileZ = TileZ0; TileZ <= TileZ1; ++TileZ)
	{
		for (std::uint32_t TileX = TileX0; TileX <= TileX1; ++TileX)
		{
			DirtyBoundsTiles[static_cast<std::size_t>(TileZ) * Heightfield.TileCountX + TileX] = 1u;
		}
	}
	bTileBoundsDirty.store(true, std::memory_order_relaxed);
}

void FTerrainModule::FlushDirtyTileBounds() const
{
	if (!bTileBoundsDirty.load(std::memory_order_relaxed))
	{
		return;
	}
	const std::lock_guard<std::mutex> Guard(EditSyncMutex);
	if (!bTileBoundsDirty.load(std::memory_order_relaxed))
	{
		return;
	}
	const std::uint32_t TileCountX = Heightfield.TileCountX;
	const std::uint32_t TileCountZ = Heightfield.TileCountZ;
	if (Heightfield.bValid && TileCountX > 0u && TileCountZ > 0u
		&& DirtyBoundsTiles.size() == Heightfield.TileMinHeights.size())
	{
		for (std::size_t Index = 0; Index < DirtyBoundsTiles.size(); ++Index)
		{
			if (DirtyBoundsTiles[Index] == 0u)
			{
				continue;
			}
			TerrainDetail::RebuildTileBoundsAt(Heightfield,
				static_cast<std::uint32_t>(Index % TileCountX),
				static_cast<std::uint32_t>(Index / TileCountX));
		}
		// O(TileCount^2) == 16 K floats on a 2049 x 2049 field: the reduction never costs a scan of the
		// height field itself.
		TerrainDetail::RecomputeGlobalHeightRange(Heightfield);
	}
	std::fill(DirtyBoundsTiles.begin(), DirtyBoundsTiles.end(), std::uint8_t{ 0 });
	bTileBoundsDirty.store(false, std::memory_order_relaxed);
}

bool FTerrainModule::ApplyHeightDeltaRect(const FTerrainTexelRect& Rect,
	std::span<const float> DeltaHeights)
{
	if (!ValidateEditRect(Rect, DeltaHeights.size()))
	{
		return false;
	}

	const std::uint32_t Res = Heightfield.Resolution;
	const float         HeightScale = Config.HeightScale;
	float* const        Base        = Heightfield.Heights.data();
	// Lock-free, disjoint from every other in-flight edit: this is the O(area) part.
	for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
	{
		const std::size_t Destination =
			static_cast<std::size_t>(Rect.OffsetZ + Row) * Res + Rect.OffsetX;
		const std::size_t Source = static_cast<std::size_t>(Row) * Rect.Width;
		for (std::uint32_t Column = 0; Column < Rect.Width; ++Column)
		{
			float&       Target = Base[Destination + Column];
			const float  Value  = Target + DeltaHeights[Source + Column];
			Target = (Value > 0.0f) ? ((Value < HeightScale) ? Value : HeightScale) : 0.0f;
		}
	}

	MarkRegionPending(Rect, ETerrainDirtyChannelMask::Heightmap);

	// Wave 1A: a registered collision body sees this edit on the VERY NEXT query -- the physics service
	// rebuilds only the tiles the rectangle overlaps, so a brush stamp costs O(area) and never O(field).
	// An unregistered terrain pays four relaxed atomic loads and returns immediately.
	(void)SyncHeightfieldCollisionRegion(Rect);
	return true;
}

bool FTerrainModule::SetHeightRect(const FTerrainTexelRect& Rect, std::span<const float> Heights)
{
	if (!ValidateEditRect(Rect, Heights.size()))
	{
		return false;
	}

	const std::uint32_t Res = Heightfield.Resolution;
	const float         HeightScale = Config.HeightScale;
	float* const        Base        = Heightfield.Heights.data();
	for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
	{
		const std::size_t Destination =
			static_cast<std::size_t>(Rect.OffsetZ + Row) * Res + Rect.OffsetX;
		const std::size_t Source = static_cast<std::size_t>(Row) * Rect.Width;
		for (std::uint32_t Column = 0; Column < Rect.Width; ++Column)
		{
			const float Value = Heights[Source + Column];
			Base[Destination + Column] =
				(Value > 0.0f) ? ((Value < HeightScale) ? Value : HeightScale) : 0.0f;
		}
	}

	MarkRegionPending(Rect, ETerrainDirtyChannelMask::Heightmap);

	// Wave 1A: same immediate collision sync as `ApplyHeightDeltaRect` (see the comment there).
	(void)SyncHeightfieldCollisionRegion(Rect);
	return true;
}

bool FTerrainModule::SetSplatRect(const FTerrainTexelRect& Rect,
	std::span<const std::uint8_t> SplatWeights8)
{
	if (!ValidateEditRect(Rect, SplatWeights8.size() / KTerrainMaxMaterialLayers))
	{
		return false;
	}
	// An 8-byte-texel write means the caller must supply whole texels, not a truncated tail.
	const std::size_t Required =
		static_cast<std::size_t>(Rect.Width) * Rect.Height * KTerrainMaxMaterialLayers;
	if (SplatWeights8.size() < Required)
	{
		return false;
	}

	const std::uint32_t Res        = Heightfield.Resolution;
	const std::size_t   RowBytes   = static_cast<std::size_t>(Rect.Width) * KTerrainMaxMaterialLayers;
	std::uint8_t* const Base       = Heightfield.Splat.data();
	for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
	{
		const std::size_t Destination =
			(static_cast<std::size_t>(Rect.OffsetZ + Row) * Res + Rect.OffsetX)
			* KTerrainMaxMaterialLayers;
		const std::size_t Source = static_cast<std::size_t>(Row) * RowBytes;
		std::memcpy(Base + Destination, SplatWeights8.data() + Source, RowBytes);
	}

	MarkRegionPending(Rect, ETerrainDirtyChannelMask::AllSplat);
	return true;
}

bool FTerrainModule::HasPendingDirtyRegions() const noexcept
{
	const std::lock_guard<std::mutex> Guard(EditSyncMutex);
	return !PendingDirtyRegions.empty();
}

std::size_t FTerrainModule::CopyPendingDirtyRegions(std::span<FTerrainDirtyRegion> OutRegions) const
{
	if (OutRegions.empty())
	{
		return 0u;
	}
	const std::lock_guard<std::mutex> Guard(EditSyncMutex);
	const std::size_t Count = (std::min)(OutRegions.size(), PendingDirtyRegions.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutRegions[Index] = PendingDirtyRegions[Index];
	}
	return Count;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 1A: terrain collision (the anonymous `Physics` bridge)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The contract, in one sentence: the terrain exports its lattice as NUMBERS, the physics service owns the
// collision body, and this module is the thin bookkeeping in between -- no link dependency, no per-frame
// cost, and a process without `Physics.dll` simply answers `false` to every call below.

bool FTerrainModule::ExportHeightfieldCollisionDesc(FTerrainHeightfieldCollisionDesc& OutDesc) const
{
	OutDesc = FTerrainHeightfieldCollisionDesc{};
	if (!bInitialized || !Heightfield.bValid || Heightfield.Resolution < 2u
		|| Heightfield.Heights.empty())
	{
		return false;
	}

	const std::uint32_t Resolution = Heightfield.Resolution;
	const float         CellSizeX  = Config.WorldSizeX / static_cast<float>(Resolution);
	const float         CellSizeZ  = Config.WorldSizeZ / static_cast<float>(Resolution);
	if (!(CellSizeX > 0.0f) || !(CellSizeZ > 0.0f))
	{
		return false;
	}

	// SAMPLE `(0, 0)` is the CENTRE of height texel `(0, 0)`: `AddressAxis` maps the world coordinate to
	// `uv * Resolution - 0.5`, so texel 0 sits half a cell inside the world rectangle. Getting this offset
	// right is what makes `SampleHeightfield` agree with `SampleHeight` at every texel centre.
	OutDesc.Heights     = std::span<const float>(Heightfield.Heights.data(), Heightfield.Heights.size());
	OutDesc.ResolutionX = Resolution;
	OutDesc.ResolutionZ = Resolution;
	OutDesc.Origin      = FVec3{ (-0.5f * Config.WorldSizeX) + (0.5f * CellSizeX), 0.0f,
							 (-0.5f * Config.WorldSizeZ) + (0.5f * CellSizeZ) };
	OutDesc.CellSizeX   = CellSizeX;
	OutDesc.CellSizeZ   = CellSizeZ;
	OutDesc.HeightScale = 1.0f; // the CPU field is already in metres
	OutDesc.LayerMask   = CollisionLayerMask.load(std::memory_order_relaxed);
	// `ESurfaceType::Dirt` == 5 in the physics header's FROZEN order: a footstep on terrain is dirt, not
	// concrete, and this byte is the only thing the two plugins have to agree on.
	OutDesc.SurfaceTypeOrdinal = 5u;
	OutDesc.UserTag            = 0u;
	return true;
}

bool FTerrainModule::RegisterHeightfieldCollision(std::uint32_t LayerMask)
{
	CollisionLayerMask.store(LayerMask, std::memory_order_relaxed);

	IPhysicsService* Physics = GetPhysicsService();
	if (Physics == nullptr)
	{
		// No `Physics.dll` in this process: nothing to register, and the terrain stays fully usable.
		CollisionHandleIndex.store(0u, std::memory_order_relaxed);
		CollisionHandleGeneration.store(0u, std::memory_order_relaxed);
		CollisionServiceToken.store(nullptr, std::memory_order_relaxed);
		return false;
	}

	// Re-registering is "replace", never "add a second body": the old one is dropped first when it is
	// still addressable. A DIFFERENT service instance (hot reload / reinstall) cannot address it at all,
	// so the handle is dropped without touching a pointer whose lifetime is over.
	FPhysicsHeightfieldHandle Previous;
	Previous.Index      = CollisionHandleIndex.load(std::memory_order_relaxed);
	Previous.Generation = CollisionHandleGeneration.load(std::memory_order_relaxed);
	if (Previous.IsValid() && (static_cast<const void*>(Physics) == CollisionServiceToken.load(
			std::memory_order_relaxed)))
	{
		(void)Physics->RemoveStaticHeightfield(Previous);
	}

	const FPhysicsHeightfieldHandle Handle = RegisterTerrainHeightfieldCollision(*Physics, *this, LayerMask);
	CollisionHandleIndex.store(Handle.Index, std::memory_order_relaxed);
	CollisionHandleGeneration.store(Handle.Generation, std::memory_order_relaxed);
	CollisionServiceToken.store((Handle.IsValid() ? static_cast<const void*>(Physics) : nullptr),
		std::memory_order_relaxed);
	return Handle.IsValid();
}

bool FTerrainModule::SyncHeightfieldCollisionRegion(const FTerrainTexelRect& Rect)
{
	IPhysicsService* Physics = GetPhysicsService();
	FPhysicsHeightfieldHandle Handle;
	Handle.Index      = CollisionHandleIndex.load(std::memory_order_relaxed);
	Handle.Generation = CollisionHandleGeneration.load(std::memory_order_relaxed);
	if (Physics == nullptr || !Handle.IsValid()
		|| (static_cast<const void*>(Physics) != CollisionServiceToken.load(std::memory_order_relaxed)))
	{
		return false;
	}

	if (SyncTerrainHeightfieldCollisionRegion(*Physics, *this, Handle, Rect))
	{
		return true;
	}

	// The body is gone (a `Physics` reinstall, a `Clear()`, a rejected region): rebuild it from the CURRENT
	// field, which already contains the edit that triggered this sync. An edit must never leave the world
	// standing on a collision surface that stopped matching the render mesh.
	return RegisterHeightfieldCollision(CollisionLayerMask.load(std::memory_order_relaxed));
}

bool FTerrainModule::ReleaseHeightfieldCollision()
{
	FPhysicsHeightfieldHandle Handle;
	Handle.Index      = CollisionHandleIndex.load(std::memory_order_relaxed);
	Handle.Generation = CollisionHandleGeneration.load(std::memory_order_relaxed);

	IPhysicsService* Physics = GetPhysicsService();
	bool bReleased = false;
	if (Physics != nullptr && Handle.IsValid()
		&& (static_cast<const void*>(Physics) == CollisionServiceToken.load(std::memory_order_relaxed)))
	{
		bReleased = ReleaseTerrainHeightfieldCollision(*Physics, Handle);
	}

	CollisionHandleIndex.store(0u, std::memory_order_relaxed);
	CollisionHandleGeneration.store(0u, std::memory_order_relaxed);
	CollisionServiceToken.store(nullptr, std::memory_order_relaxed);
	return bReleased;
}

bool FTerrainModule::IsHeightfieldCollisionRegistered() const noexcept
{
	FPhysicsHeightfieldHandle Handle;
	Handle.Index      = CollisionHandleIndex.load(std::memory_order_relaxed);
	Handle.Generation = CollisionHandleGeneration.load(std::memory_order_relaxed);
	return Handle.IsValid() && GetPhysicsService() != nullptr
		&& (static_cast<const void*>(GetPhysicsService())
			== CollisionServiceToken.load(std::memory_order_relaxed));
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
	// M7 Phase 1: `TransferSrc` so a partial-edit readback / capture can pull the resident height field
	// back with `IRHICommandList::CopyTextureToBuffer` (zero `vkDeviceWaitIdle`) instead of a blocking
	// `IRHI::ReadbackTexture` that rejects float formats anyway.
	HeightDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| ERHITextureUsage::TransferSrc;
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
		// `TransferSrc` for the same M7 Phase 1 reason as the height map: a partial edit can be verified /
		// captured back through the frame-recorded `CopyTextureToBuffer`.
		SplatDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
			| ERHITextureUsage::TransferSrc;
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
	// The size is the GENERATED block size of `TerrainFrame.block` (`KTerrainBlockBytes`, 544 B), not a
	// copy of `sizeof`: the buffer the GPU reads and the `layout(std140)` offsets it reads it with are the
	// same arithmetic. The `static_assert` next to `FTerrainGpuFrame` proves the two agree.
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(TerrainDetail::KTerrainBlockBytes);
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

	// ── 5) The GLSL -> SPIR-V bridge (the shader-program library owns it; this plugin never sees a
	//       GLSL compiler) ───────────────────────────────────────────────────────────────────────────
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::vector<std::uint32_t> ShadowFragmentSpirv;
	std::vector<std::uint32_t> RvtFragmentSpirv;
	std::vector<std::uint32_t> BakeSpirv;
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Terrain",
			"the five terrain stages cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(TerrainShaders::BuildVertexGlsl(), EShaderStageType::Vertex,
			"Terrain.Vertex", VertexSpirv)
		|| !ShaderLib->AcquireGlslStage(TerrainShaders::BuildFragmentGlsl(),
			EShaderStageType::Fragment, "Terrain.Fragment", FragmentSpirv)
		|| !ShaderLib->AcquireGlslStage(TerrainShaders::BuildShadowFragmentGlsl(),
			EShaderStageType::Fragment, "Terrain.ShadowFragment", ShadowFragmentSpirv)
		|| !ShaderLib->AcquireGlslStage(TerrainShaders::BuildRvtFragmentGlsl(),
			EShaderStageType::Fragment, "Terrain.RvtFragment", RvtFragmentSpirv)
		|| !ShaderLib->AcquireGlslStage(TerrainShaders::BuildBakeGlsl(), EShaderStageType::Compute,
			"Terrain.RvtBake", BakeSpirv))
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
	BakeDesc.PushConstantBytes = TerrainDetail::KTerrainBakeBlockBytes;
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
		ReleaseDirtyUploadStaging();
	}

	// The Stage 3A bridge owns ONLY its own buffers: the material PSOs are the service's property.
	ReleaseMaterialResources();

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
	// A8: `w` carries the caller's LINEAR IRRADIANCE (the number the fragment stage multiplies by NdotL).
	// The retired `1.0f` was a placeholder, and the retired `KTerrainMaterialSunIntensity = 3.2f` was a
	// plugin-side sun that no scene could author. The value comes from the call site, exactly like UE's
	// deferred decal / landscape stages take the light's illuminance from the scene's own light.
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z, Desc.SunIrradiance };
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
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(TerrainDetail::KTerrainShadowBlockBytes);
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
// M7 Phase 1: NON-BLOCKING dirty-rectangle GPU upload
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The upload path never stalls the device, and that is the whole point of it:
//   - the staging memory is `CpuToGpu` and PERSISTENTLY MAPPED, so `IRHI::UploadBuffer` is a `memcpy`
//     (`GetBlockingUploadCount()` does not move -- it only counts staging copies + fence waits);
//   - the transfer is recorded into the CALLER's command list with `CopyBufferToTexture`, which submits
//     nothing and waits for nothing (`IRHI::ReadbackCount()` does not move either);
//   - the slice is chosen by FRAME SLOT, so a frame in flight still reads the bytes it was handed while the
//     next frame packs the next slice.
//
// The staging ring is created LAZILY on the first `RecordDirtyUploads`: a process that never edits terrain
// allocates not one byte, which is what keeps every pre-existing resource census unchanged.

/// @brief Merges dirty rectangles whose union is worth the extra texels, so a brush stroke costs one copy.
///
/// The acceptance rule is the plan's: merge when `unionArea <= 1.5 * (areaA + areaB)`. Without that bound
/// two small stamps on opposite corners of the map would merge into one FULL-MAP upload -- the exact
/// regression a naive "bounding box of everything" coalescer produces.
void CoalesceTerrainDirtyRegions(std::vector<FTerrainDirtyRegion>& InOut)
{
	bool bMerged = true;
	while (bMerged && InOut.size() > 1u)
	{
		bMerged = false;
		const std::size_t WorkLimit = (std::min)(InOut.size(), KTerrainMaxDirtyUploadRects);
		for (std::size_t Left = 0; Left < WorkLimit && !bMerged; ++Left)
		{
			for (std::size_t Right = Left + 1u; Right < InOut.size(); ++Right)
			{
				const FTerrainTexelRect& A = InOut[Left].Rect;
				const FTerrainTexelRect& B = InOut[Right].Rect;
				const std::uint32_t MinX = (std::min)(A.OffsetX, B.OffsetX);
				const std::uint32_t MinZ = (std::min)(A.OffsetZ, B.OffsetZ);
				const std::uint32_t MaxX =
					(std::max)(A.OffsetX + A.Width, B.OffsetX + B.Width);
				const std::uint32_t MaxZ =
					(std::max)(A.OffsetZ + A.Height, B.OffsetZ + B.Height);
				const std::uint64_t UnionArea =
					static_cast<std::uint64_t>(MaxX - MinX) * (MaxZ - MinZ);
				const std::uint64_t SumArea = static_cast<std::uint64_t>(A.Width) * A.Height
					+ static_cast<std::uint64_t>(B.Width) * B.Height;
				if (UnionArea * 2u > SumArea * 3u)
				{
					continue;
				}
				InOut[Left].Rect = FTerrainTexelRect{ MinX, MinZ, MaxX - MinX, MaxZ - MinZ };
				// The union of the channel masks is CORRECT even for a rect one edit never touched: the CPU
				// arrays are always the current truth, so uploading the merged rectangle for both channels
				// re-sends a few unchanged texels instead of losing an edit.
				InOut[Left].Channels = InOut[Left].Channels | InOut[Right].Channels;
				InOut.erase(InOut.begin() + static_cast<std::ptrdiff_t>(Right));
				bMerged = true;
				break;
			}
		}
	}
}

bool FTerrainModule::EnsureDirtyUploadStaging(IRHI& Rhi)
{
	if (!DirtyUploadStagingBuffers.empty())
	{
		return true;
	}
	std::size_t Slots = Rhi.GetFramesInFlight();
	Slots = (Slots < 1u) ? 1u : ((Slots > KTerrainMaxDirtyStagingSlots) ? KTerrainMaxDirtyStagingSlots : Slots);
	for (std::size_t Slot = 0; Slot < Slots; ++Slot)
	{
		FRHIBufferDesc StagingDesc{};
		StagingDesc.SizeBytes = KTerrainDirtyStagingBytes;
		StagingDesc.Usage     = ERHIBufferUsage::TransferSrc;
		// Persistently mapped: the ONLY reason `UploadBuffer` here is a `memcpy` and not a fence wait.
		StagingDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		StagingDesc.DebugName = "Terrain.DirtyUploadStaging";
		const FRHIBufferHandle Staging = Rhi.CreateBuffer(StagingDesc);
		if (!Staging.IsValid())
		{
			MAHO_LOG_ERROR("Terrain", "the dirty-upload staging ring could not be created");
			ReleaseDirtyUploadStaging();
			return false;
		}
		DirtyUploadStagingBuffers.push_back(Staging);
	}
	return true;
}

void FTerrainModule::ReleaseDirtyUploadStaging()
{
	if (RHI != nullptr)
	{
		for (FRHIBufferHandle& Staging : DirtyUploadStagingBuffers)
		{
			if (Staging.IsValid())
			{
				RHI->DestroyBuffer(Staging);
			}
			Staging = FRHIBufferHandle{};
		}
	}
	DirtyUploadStagingBuffers.clear();
}

void FTerrainModule::PackDirtyChannelBytes(const FTerrainTexelRect& Rect,
	ETerrainDirtyChannelMask Channel, std::vector<std::byte>& OutPacked) const
{
	const std::uint32_t Res      = Heightfield.Resolution;
	const std::size_t   RowBytes = static_cast<std::size_t>(Rect.Width) * KTerrainSourceTexelBytes;
	OutPacked.resize(RowBytes * Rect.Height);

	if (Channel == ETerrainDirtyChannelMask::Heightmap)
	{
		// `R32_SFloat` rows are already tightly packed: one `memcpy` per row.
		for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
		{
			const float* Source = Heightfield.Heights.data()
				+ static_cast<std::size_t>(Rect.OffsetZ + Row) * Res + Rect.OffsetX;
			std::memcpy(OutPacked.data() + static_cast<std::size_t>(Row) * RowBytes, Source, RowBytes);
		}
		return;
	}

	// `Splat0` carries ecology channels 0..3 and `Splat1` channels 4..7: the on-GPU texel is FOUR of the
	// eight interleaved CPU bytes, so this is a strided gather, not a row copy.
	const std::uint32_t ChannelBase =
		(Channel == ETerrainDirtyChannelMask::Splat0) ? 0u : 4u;
	for (std::uint32_t Row = 0; Row < Rect.Height; ++Row)
	{
		const std::uint8_t* Source = Heightfield.Splat.data()
			+ ((static_cast<std::size_t>(Rect.OffsetZ + Row) * Res + Rect.OffsetX)
				* KTerrainMaxMaterialLayers) + ChannelBase;
		std::byte* Destination = OutPacked.data() + static_cast<std::size_t>(Row) * RowBytes;
		for (std::uint32_t Column = 0; Column < Rect.Width; ++Column)
		{
			std::memcpy(Destination + static_cast<std::size_t>(Column) * KTerrainSourceTexelBytes,
				Source + static_cast<std::size_t>(Column) * KTerrainMaxMaterialLayers,
				KTerrainSourceTexelBytes);
		}
	}
}

bool FTerrainModule::RecordDirtyUploads(IRHI& Rhi, IRHICommandList& List,
	const FTerrainDirtyUploadDesc& Desc, std::span<FTerrainDirtyRegion> OutUploadedRegions,
	std::size_t* OutUploadedCount)
{
	if (OutUploadedCount != nullptr)
	{
		*OutUploadedCount = 0u;
	}
	FlushDirtyTileBounds();

	if (!bGpuReady || !Heightfield.bValid || !HeightmapTexture.IsValid() || !SplatTextures[0].IsValid()
		|| !SplatTextures[1].IsValid())
	{
		return false;
	}

	// 1) Snapshot the queue. Its PREFIX is exactly what this pass plans; a rectangle a concurrent edit
	//    appends while we plan lands AFTER the prefix and is preserved by the erase in step 6.
	std::vector<FTerrainDirtyRegion> Snapshot;
	{
		const std::lock_guard<std::mutex> Guard(EditSyncMutex);
		Snapshot = PendingDirtyRegions;
	}
	if (Snapshot.empty())
	{
		return false;
	}
	// The PREFIX this pass consumes is the RAW snapshot size: coalescing shrinks the working copy, but the
	// queue still holds one entry per edit, so erasing `Snapshot.size()` AFTER a merge would strand the
	// merged-away entries as permanently pending.
	const std::size_t SnapshotCount = Snapshot.size();

	// 2) Coalesce neighbouring rects (bounding-box merge, 1.5x area bound).
	CoalesceTerrainDirtyRegions(Snapshot);

	// 3) Turn EVERY coalesced rect into per-channel TILE STRIPS that each fit the budget. Splitting is what
	//    makes a full 2049 x 2049 `R32_SFloat` upload (16.8 MiB) impossible to wedge: it becomes 5 strips.
	//
	//    The split runs on BOTH axes, because a budget can be smaller than ONE row of a wide rect (`64 * 4 ==
	//    256 B`): a row-only split would emit an oversized strip the recorder can never take, which is an
	//    infinite loop, not a frame of latency. A one-texel floor keeps forward progress at `Budget >= 4`
	//    (a sub-texel budget cannot be honoured by a texel copy anyway).
	std::uint64_t Budget = (Desc.MaxUploadBytes > 0u) ? Desc.MaxUploadBytes : KTerrainDirtyStagingBytes;
	Budget = (Budget > KTerrainDirtyStagingBytes) ? KTerrainDirtyStagingBytes : Budget;
	Budget = (Budget < KTerrainSourceTexelBytes) ? KTerrainSourceTexelBytes : Budget;

	struct FUploadStrip
	{
		FTerrainTexelRect        Rect{};
		ETerrainDirtyChannelMask Channel = ETerrainDirtyChannelMask::None;
	};

	// The FULL split, unscheduled tail included: this list -- not a truncated plan -- is what step 6 puts
	// back on the queue, so a budget cut costs a frame of latency instead of losing the region forever.
	std::vector<FUploadStrip> AllStrips;
	for (const FTerrainDirtyRegion& Region : Snapshot)
	{
		if (Region.Rect.IsEmpty())
		{
			continue;
		}
		const std::uint64_t RowBytes =
			static_cast<std::uint64_t>(Region.Rect.Width) * KTerrainSourceTexelBytes;
		std::uint32_t ColumnsPerStrip = Region.Rect.Width;
		std::uint32_t RowsPerStrip    = 1u;
		if (RowBytes <= Budget)
		{
			// Full-width row bands: the common case, and the one a 4 MiB budget turns into 5 copies.
			RowsPerStrip = static_cast<std::uint32_t>((std::min)(Budget / RowBytes,
				static_cast<std::uint64_t>(Region.Rect.Height)));
			RowsPerStrip = (RowsPerStrip < 1u) ? 1u : RowsPerStrip;
		}
		else
		{
			// `Budget < RowBytes`: cut the row into column chunks, then stack as many of those rows as fit.
			ColumnsPerStrip = static_cast<std::uint32_t>(Budget / KTerrainSourceTexelBytes);
			ColumnsPerStrip = (ColumnsPerStrip < 1u) ? 1u : ColumnsPerStrip;
			RowsPerStrip    = static_cast<std::uint32_t>((std::min)(
				Budget / (static_cast<std::uint64_t>(ColumnsPerStrip) * KTerrainSourceTexelBytes),
				static_cast<std::uint64_t>(Region.Rect.Height)));
			RowsPerStrip = (RowsPerStrip < 1u) ? 1u : RowsPerStrip;
		}
		for (std::uint32_t RowOffset = 0; RowOffset < Region.Rect.Height; RowOffset += RowsPerStrip)
		{
			const std::uint32_t StripRows =
				(std::min)(RowsPerStrip, Region.Rect.Height - RowOffset);
			for (std::uint32_t ColumnOffset = 0; ColumnOffset < Region.Rect.Width;
				 ColumnOffset += ColumnsPerStrip)
			{
				const std::uint32_t StripColumns =
					(std::min)(ColumnsPerStrip, Region.Rect.Width - ColumnOffset);
				for (const ETerrainDirtyChannelMask Channel :
					{ ETerrainDirtyChannelMask::Heightmap, ETerrainDirtyChannelMask::Splat0,
						ETerrainDirtyChannelMask::Splat1 })
				{
					if (!HasTerrainDirtyChannel(Region.Channels, Channel))
					{
						continue;
					}
					FUploadStrip Strip{};
					Strip.Rect = FTerrainTexelRect{ Region.Rect.OffsetX + ColumnOffset,
						Region.Rect.OffsetZ + RowOffset, StripColumns, StripRows };
					Strip.Channel = Channel;
					AllStrips.push_back(Strip);
				}
			}
		}
	}
	if (AllStrips.empty())
	{
		return false;
	}

	// 3b) The prefix this frame's budget (and copy cap) allows. Every strip is already <= the budget, so at
	//     least one is always planned: a pass ALWAYS makes forward progress, never a livelock.
	std::vector<FUploadStrip> Plan;
	std::uint64_t             PlannedBytes = 0;
	for (const FUploadStrip& Strip : AllStrips)
	{
		const std::uint64_t StripBytes =
			static_cast<std::uint64_t>(Strip.Rect.Width) * Strip.Rect.Height * KTerrainSourceTexelBytes;
		if (Plan.size() >= KTerrainMaxDirtyUploadRects
			|| (!Plan.empty() && PlannedBytes + StripBytes > Budget))
		{
			break;
		}
		Plan.push_back(Strip);
		PlannedBytes += StripBytes;
	}

	// 4) Pick this frame slot's staging slice and transition the touched textures ONCE (Vulkan requires the
	//    layout change outside the copies, and a validation error here would be a real bug, not a warning).
	if (!EnsureDirtyUploadStaging(Rhi))
	{
		return false;
	}
	std::size_t Slot = Desc.FrameSlot;
	if (Slot >= DirtyUploadStagingBuffers.size())
	{
		Slot %= DirtyUploadStagingBuffers.size();
	}
	const FRHIBufferHandle Staging = DirtyUploadStagingBuffers[Slot];
	if (!Staging.IsValid())
	{
		return false;
	}

	bool bHeightDirty = false;
	bool bSplat0Dirty = false;
	bool bSplat1Dirty = false;
	for (const FUploadStrip& Strip : Plan)
	{
		bHeightDirty = bHeightDirty || (Strip.Channel == ETerrainDirtyChannelMask::Heightmap);
		bSplat0Dirty = bSplat0Dirty || (Strip.Channel == ETerrainDirtyChannelMask::Splat0);
		bSplat1Dirty = bSplat1Dirty || (Strip.Channel == ETerrainDirtyChannelMask::Splat1);
	}

	const ERHITextureState EntryState = Desc.TextureState;
	if (bHeightDirty)
	{
		List.TransitionTexture(HeightmapTexture, EntryState, ERHITextureState::TransferDst);
	}
	if (bSplat0Dirty)
	{
		List.TransitionTexture(SplatTextures[0], EntryState, ERHITextureState::TransferDst);
	}
	if (bSplat1Dirty)
	{
		List.TransitionTexture(SplatTextures[1], EntryState, ERHITextureState::TransferDst);
	}

	// 5) Pack + record. Every slice boundary stays on a 4-byte texel block, which is exactly what
	//    `CopyBufferToTexture` asserts before it emits `vkCmdCopyBufferToImage`.
	std::vector<std::byte>           Packed;
	std::vector<FTerrainDirtyRegion> Uploaded;
	std::uint64_t                    StagingOffset = 0;
	std::uint64_t                    UploadedTexels = 0;
	std::size_t                      RecordedStrips = 0;
	for (const FUploadStrip& Strip : Plan)
	{
		PackDirtyChannelBytes(Strip.Rect, Strip.Channel, Packed);
		StagingOffset = (StagingOffset + (KTerrainSourceTexelBytes - 1u))
			& ~static_cast<std::uint64_t>(KTerrainSourceTexelBytes - 1u);
		if (StagingOffset + Packed.size() > KTerrainDirtyStagingBytes)
		{
			break;
		}
		const FRHITextureHandle Target = (Strip.Channel == ETerrainDirtyChannelMask::Heightmap)
			? HeightmapTexture
			: SplatTextures[(Strip.Channel == ETerrainDirtyChannelMask::Splat0) ? 0u : 1u];
		if (!Rhi.UploadBuffer(Staging, std::span<const std::byte>(Packed.data(), Packed.size()),
				StagingOffset))
		{
			break;
		}

		FRHITextureCopyRegion Region{};
		Region.MipLevel       = 0u;
		Region.BaseArrayLayer = 0u;
		Region.LayerCount     = 1u;
		Region.DstOffset      = FRHIOffset3D{ static_cast<std::int32_t>(Strip.Rect.OffsetX),
			static_cast<std::int32_t>(Strip.Rect.OffsetZ), 0 };
		Region.Extent         = FRHIExtent3D{ Strip.Rect.Width, Strip.Rect.Height, 1u };
		List.CopyBufferToTexture(Staging, Target, Region, StagingOffset);
		StagingOffset += Packed.size();
		++RecordedStrips;
		UploadedTexels += static_cast<std::uint64_t>(Strip.Rect.Width) * Strip.Rect.Height;

		// Report the region ONCE even when it was uploaded on two channels: the caller converts it to a UV
		// rectangle for RVT invalidation, and a duplicated rect would double every dirty page request.
		bool bAlreadyReported = false;
		for (FTerrainDirtyRegion& Reported : Uploaded)
		{
			if (Reported.Rect.OffsetX == Strip.Rect.OffsetX
				&& Reported.Rect.OffsetZ == Strip.Rect.OffsetZ
				&& Reported.Rect.Width == Strip.Rect.Width
				&& Reported.Rect.Height == Strip.Rect.Height)
			{
				Reported.Channels = Reported.Channels | Strip.Channel;
				bAlreadyReported  = true;
				break;
			}
		}
		if (!bAlreadyReported)
		{
			Uploaded.push_back(FTerrainDirtyRegion{ Strip.Rect, Strip.Channel });
		}
	}

	if (bHeightDirty)
	{
		List.TransitionTexture(HeightmapTexture, ERHITextureState::TransferDst, EntryState);
	}
	if (bSplat0Dirty)
	{
		List.TransitionTexture(SplatTextures[0], ERHITextureState::TransferDst, EntryState);
	}
	if (bSplat1Dirty)
	{
		List.TransitionTexture(SplatTextures[1], ERHITextureState::TransferDst, EntryState);
	}

	// 6) Consume exactly the snapshot prefix and re-queue whatever this pass could not record, so nothing is
	//    ever dropped: a budget that ran out costs a frame of latency, never an edit.
	{
		const std::lock_guard<std::mutex> Guard(EditSyncMutex);
		if (PendingDirtyRegions.size() >= SnapshotCount)
		{
			PendingDirtyRegions.erase(PendingDirtyRegions.begin(),
				PendingDirtyRegions.begin() + static_cast<std::ptrdiff_t>(SnapshotCount));
		}
		else
		{
			PendingDirtyRegions.clear();
		}
		// `Plan` is the recorded prefix of `AllStrips`, so `AllStrips[RecordedStrips..)` is exactly the
		// unscheduled tail (budget/copy-cap cut) PLUS any planned strip the recorder could not take: re-queue
		// all of it, never just the planned remainder.
		std::vector<FTerrainDirtyRegion> Leftovers;
		Leftovers.reserve(AllStrips.size() - RecordedStrips);
		for (std::size_t Index = RecordedStrips; Index < AllStrips.size(); ++Index)
		{
			Leftovers.push_back(FTerrainDirtyRegion{ AllStrips[Index].Rect, AllStrips[Index].Channel });
		}
		if (!Leftovers.empty())
		{
			PendingDirtyRegions.insert(PendingDirtyRegions.begin(), Leftovers.begin(), Leftovers.end());
		}
		PendingRegionCount.store(static_cast<std::uint32_t>((std::min)(PendingDirtyRegions.size(),
			static_cast<std::size_t>(0xFFFFFFFFu))), std::memory_order_relaxed);
		Stats.PendingDirtyRegionCount = PendingRegionCount.load(std::memory_order_relaxed);
	}

	// 7) Publish the observables the acceptance gate asserts on.
	if (RecordedStrips > 0u)
	{
		++Stats.DirtyUploadPasses;
		Stats.DirtyRectsUploaded += static_cast<std::uint64_t>(Uploaded.size());
		Stats.DirtyTexelsUploaded += UploadedTexels;
	}
	if (OutUploadedCount != nullptr)
	{
		*OutUploadedCount = Uploaded.size();
	}
	if (!OutUploadedRegions.empty())
	{
		const std::size_t Count = (std::min)(Uploaded.size(), OutUploadedRegions.size());
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			OutUploadedRegions[Index] = Uploaded[Index];
		}
	}
	return RecordedStrips > 0u;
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

	// ── Stage 3A: the `Plugins/Rendering/Material` route ───────────────────────────────────────────────────
	//
	// Taken ONLY while a material instance is bound AND its `TerrainCdlod` permutation resolved for the
	// formats the module was configured with. The material's generated vertex stage displaces the lattice
	// (its `vertexOffsetCode` owns the height) and its fragment stage writes the `{InstanceId + 1,
	// MaterialFlags}` VISIBILITY pair; the material's tile-binned compute resolve is what turns that into
	// PURE LINEAR HDR `SceneColor`. This plugin never encodes, tonemaps or gamma-corrects a material pixel.
	//
	// Everything else -- no `Material.dll`, no GPU half of it, a stale generation, a `UsageFlags`-pruned
	// permutation, or a colour target with no terrain raster pass -- falls through to the pre-existing
	// native path below and is COUNTED, never silent.
	if (IsTerrainMaterialInstanceIdBound(MaterialInstanceId))
	{
		if (EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat)
			&& EnsureMaterialDrawResources(Rhi) && RecordMaterialTerrainPass(Rhi, List, Desc))
		{
			return true;
		}
		++Stats.MaterialFallbacks;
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
			Desc.ShadowStrength, 0.0f, 0.0f };
		// The ambient source is the CALLER's sky irradiance, never a plugin-side fraction of the sun (the
		// retired `ShadowAmbient`). Negative radiance is not a light source, so it saturates at zero -- the
		// same domain guard `FoliageModule.cpp` applies to the identical field.
		Block2.SkyIrradiance = FVec4{ (std::max)(Desc.SkyIrradiance.X, 0.0f),
			(std::max)(Desc.SkyIrradiance.Y, 0.0f), (std::max)(Desc.SkyIrradiance.Z, 0.0f), 0.0f };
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
	// `KTerrainBinding` is the generated `binding = 0` of `TerrainFrame.block`: the one number the shader
	// declares and this call fills.
	List.BindUniformBuffer(TerrainDetail::KTerrainBinding, Block);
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
			List.BindUniformBuffer(TerrainDetail::KTerrainShadowBinding, ShadowBlock);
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Stage 3A: the `Plugins/Rendering/Material` bridge
// ══════════════════════════════════════════════════════════════════════════════════════════════════

IMaterialService* FTerrainModule::ProbeMaterialService() noexcept
{
	// HEADER-ONLY and null-checking: `GetMaterialService()` walks the service registry, so this plugin
	// links no `Material.lib` and a cook / CLI / server process without the plugin simply gets `nullptr`.
	return Maho::GetMaterialService();
}

void FTerrainModule::SetMaterialInstance(std::uint32_t InMaterialInstanceId)
{
	// A generation of `0` means "unbound" no matter what the index says, so a caller cannot accidentally
	// bind instance 7 of generation 0 and then wonder why the native path is still live.
	const std::uint32_t Requested = IsTerrainMaterialInstanceIdBound(InMaterialInstanceId)
		? InMaterialInstanceId
		: KTerrainNoMaterialInstance;
	// The idempotency guard must ALSO require a LIVE binding. `Shutdown()` releases the PSO and clears
	// `bMaterialPipelineLive` but keeps the requested id, so a caller that re-`Initialize`s the module and
	// re-binds the SAME instance (the ordinary "reopen the world" sequence, and what a test that reuses
	// the material allocator produces) used to hit the early `return` below: the PSO was never resolved
	// again and `IsUsingMaterialPipeline()` stayed `false` forever. Falling through re-queries the
	// service's own pipeline cache -- a hash lookup, never a recompile.
	if (Requested == MaterialInstanceId
		&& (Requested == KTerrainNoMaterialInstance || bMaterialPipelineLive))
	{
		return;
	}
	MaterialInstanceId = Requested;

	// A binding change invalidates every cached PSO of this module. The SERVICE keeps its own pipeline
	// cache, so the re-query below is a hash lookup, never a recompile.
	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialDepthPipeline = FRHIPipelineHandle{};
	MaterialPsoInstanceId      = KTerrainNoMaterialInstance;
	MaterialDepthPsoInstanceId = KTerrainNoMaterialInstance;
	MaterialServiceAtResolution      = nullptr;
	MaterialDepthServiceAtResolution = nullptr;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	if (Requested == KTerrainNoMaterialInstance)
	{
		MAHO_LOG_INFO("Terrain", "material binding cleared: the native DirectDraw / RvtAtlas path is live");
		return;
	}

	// Eager resolution against the formats the module itself was configured with, so
	// `IsUsingMaterialPipeline()` answers meaningfully BEFORE the first pass. A recorder whose target
	// formats differ re-resolves on its first draw (the formats are part of the cache key).
	if (!EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat))
	{
		MAHO_LOG_WARN("Terrain",
			"material instance {:#x} did not resolve a TerrainCdlod PSO (no Material plugin / no GPU half "
			"/ a stale generation / a pruned permutation): the native path stays live",
			static_cast<unsigned long long>(Requested));
	}
	else
	{
		MAHO_LOG_INFO("Terrain",
			"material instance {:#x} bound: shading through {} x {} (pure linear HDR, no re-encode)",
			static_cast<unsigned long long>(Requested), ToString(EVertexFactoryType::TerrainCdlod),
			ToString(MaterialPsoPassType));
	}
}

bool FTerrainModule::EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat)
{
	if (!IsTerrainMaterialInstanceIdBound(MaterialInstanceId))
	{
		return false;
	}

	// The probe comes FIRST so a hot-reloaded `Material.dll` (a DIFFERENT service object, with a brand
	// new ShaderMap) can never be shadowed by a PSO handle that belongs to the unloaded instance.
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady())
	{
		MaterialPipeline           = FRHIPipelineHandle{};
		MaterialPsoInstanceId      = KTerrainNoMaterialInstance;
		MaterialServiceAtResolution = nullptr;
		bMaterialPipelineLive      = false;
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
	MaterialPsoInstanceId = KTerrainNoMaterialInstance;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	// There is exactly ONE raster pass a terrain material can produce, and it needs a visibility buffer.
	EMaterialPassType PassType = EMaterialPassType::VisBufferRaster;
	if (!TerrainMaterialPassForFormat(ColorFormat, PassType))
	{
		// A colour / depth-only target: no `TerrainCdlod` raster permutation exists (see the helper's
		// comment), so the native stage keeps the frame instead of a material that would have no PSO.
		return false;
	}

	// The two numbers the packed id carries become the material service's generation-checked handle.
	FMaterialInstanceHandle Handle{};
	Handle.Index      = TerrainMaterialInstanceIndex(MaterialInstanceId);
	Handle.Generation = TerrainMaterialInstanceGeneration(MaterialInstanceId);

	FMaterialPipelineTargetDesc Target{};
	Target.ColorFormat       = ColorFormat;
	Target.DepthFormat       = DepthFormat;
	Target.bDepthTest        = true;
	Target.bDepthWrite       = true;
	// Terrain is two-sided (a cliff wall seen from below must not vanish), and it is OPAQUE: the material's
	// own alpha-clip lives in its generated fragment stage, not in the blend state.
	Target.CullMode          = ERHICullMode::None;
	Target.FrontFace         = ERHIFrontFace::CounterClockwise;
	Target.BlendMode         = ERHIBlendModeType::Opaque;
	Target.PushConstantBytes = KMaterialPushConstantBytes;

	MaterialPipeline      = Material->GetOrFallbackGraphicsPipeline(Handle,
		EVertexFactoryType::TerrainCdlod, PassType, Target);
	MaterialPsoInstanceId = MaterialInstanceId;
	MaterialPsoColorFormat = ColorFormat;
	MaterialPsoDepthFormat = DepthFormat;
	MaterialPsoPassType    = PassType;
	MaterialServiceAtResolution = Material;
	bMaterialPipelineLive  = MaterialPipeline.IsValid();
	Stats.bUsingMaterialPipeline = bMaterialPipelineLive;
	return bMaterialPipelineLive;
}

bool FTerrainModule::EnsureMaterialDepthPipeline()
{
	if (!IsTerrainMaterialInstanceIdBound(MaterialInstanceId))
	{
		return false;
	}

	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady())
	{
		MaterialDepthPipeline      = FRHIPipelineHandle{};
		MaterialDepthPsoInstanceId = KTerrainNoMaterialInstance;
		return false;
	}
	if (MaterialDepthPipeline.IsValid() && MaterialDepthPsoInstanceId == MaterialInstanceId
		&& MaterialDepthServiceAtResolution == Material)
	{
		return true;
	}
	MaterialDepthPipeline      = FRHIPipelineHandle{};
	MaterialDepthPsoInstanceId = KTerrainNoMaterialInstance;

	FMaterialInstanceHandle Handle{};
	Handle.Index      = TerrainMaterialInstanceIndex(MaterialInstanceId);
	Handle.Generation = TerrainMaterialInstanceGeneration(MaterialInstanceId);

	// A depth-only target: no colour attachment at all. `DepthOnly` is the pass whose emitted geometry is
	// the SAME displaced lattice the colour pass draws (a terrain material carries a `vertexOffsetCode`),
	// which is what keeps the CSM cascades free of the "shadow does not match the ground" break.
	FMaterialPipelineTargetDesc Target{};
	Target.ColorFormat       = ERHIFormat::Unknown;
	Target.DepthFormat       = Config.DepthFormat;
	Target.bDepthTest        = true;
	Target.bDepthWrite       = true;
	Target.CullMode          = ERHICullMode::None;
	Target.FrontFace         = ERHIFrontFace::CounterClockwise;
	Target.BlendMode         = ERHIBlendModeType::Opaque;
	Target.PushConstantBytes = KMaterialPushConstantBytes;

	MaterialDepthPipeline      = Material->GetOrFallbackGraphicsPipeline(Handle,
		EVertexFactoryType::TerrainCdlod, EMaterialPassType::DepthOnly, Target);
	MaterialDepthPsoInstanceId = MaterialInstanceId;
	MaterialDepthServiceAtResolution = Material;
	return MaterialDepthPipeline.IsValid();
}

bool FTerrainModule::CreateMaterialContractMesh(IRHI& Rhi)
{
	if (MaterialVertices.IsValid())
	{
		return true;
	}
	const std::uint32_t Grid = (Config.PatchGridSize > 0u) ? Config.PatchGridSize : 16u;
	const std::uint32_t Side = Grid + 1u;

	// The lattice is the SAME `[0, 1] x [0, 1]` patch the native vertex stage decodes from a `float2`,
	// expressed in the frozen 64 B material contract so the generated vertex shader can fetch it. `y` is
	// zero: `TerrainCdlod` derives the height from the material's `vertexOffsetCode`, exactly like UE's
	// `LandscapeVertexFactory` -- the plugin owns the lattice, the material owns the displacement.
	std::vector<FTerrainMaterialVertex> Vertices(static_cast<std::size_t>(Side) * Side);
	for (std::uint32_t J = 0; J < Side; ++J)
	{
		for (std::uint32_t I = 0; I < Side; ++I)
		{
			const float U = static_cast<float>(I) / static_cast<float>(Grid);
			const float V = static_cast<float>(J) / static_cast<float>(Grid);
			FTerrainMaterialVertex& Vertex = Vertices[static_cast<std::size_t>(J) * Side + I];
			Vertex.Position[0] = U;
			Vertex.Position[1] = 0.0f;
			Vertex.Position[2] = V;
			Vertex.Uv0[0]      = U;
			Vertex.Uv0[1]      = V;
			Vertex.Normal[0]   = 0.0f;
			Vertex.Normal[1]   = 1.0f;
			Vertex.Normal[2]   = 0.0f;
			Vertex.Tangent[0]  = 1.0f;
			Vertex.Tangent[1]  = 0.0f;
			Vertex.Tangent[2]  = 0.0f;
			Vertex.Tangent[3]  = 1.0f;
			Vertex.Color[0]    = 1.0f;
			Vertex.Color[1]    = 1.0f;
			Vertex.Color[2]    = 1.0f;
			Vertex.Color[3]    = 1.0f;
		}
	}

	FRHIBufferDesc VertexDesc{};
	VertexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FTerrainMaterialVertex)) * Vertices.size();
	VertexDesc.Usage = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
	VertexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	VertexDesc.DebugName = "Terrain.MaterialLattice";
	MaterialVertices = Rhi.CreateBuffer(VertexDesc);
	if (!MaterialVertices.IsValid()
		|| !Rhi.UploadBuffer(MaterialVertices,
			std::as_bytes(std::span<const FTerrainMaterialVertex>(Vertices.data(), Vertices.size()))))
	{
		MAHO_LOG_ERROR("Terrain", "the 64 B material lattice could not be created / uploaded");
		return false;
	}
	return true;
}

bool FTerrainModule::EnsureMaterialDrawResources(IRHI& Rhi)
{
	if (!CreateMaterialContractMesh(Rhi))
	{
		return false;
	}
	while (MaterialFrameBlocks.size() < KTerrainMaterialFrameSlots)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FMaterialFrameConstants));
		BlockDesc.Usage     = ERHIBufferUsage::Uniform;
		BlockDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Terrain.MaterialFrameConstants";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Terrain", "the material UBO 0 ring could not be created");
			return false;
		}
		MaterialFrameBlocks.push_back(Block);
	}
	return true;
}

FMaterialFrameConstants FTerrainModule::BuildMaterialFrameConstants(const FTerrainDrawDesc& Desc,
	const IMaterialService& Material) noexcept
{
	FMaterialFrameConstants Block;
	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	// The inverse is only consumed by the tile-binned COMPUTE resolve's depth reconstruction, which a
	// raster pass never runs; the identity keeps the block well-formed and finite instead of publishing
	// the zeros a default-constructed `FMat4` would otherwise hide behind.
	const FMat4 Inverse = FMat4::Identity();
	// A8: the light context carries the CALLER's irradiance. The `3.2f` that used to sit in this slot was
	// the plugin's own sun -- a fourth lighting calibration in a code base that already had the scene's
	// authored lux and the `Atmosphere` unit block -- and nothing in any level could author it.
	Block.SetLight(Desc.ViewProj, Inverse, Desc.CameraPos, 0.0f, Sun, Desc.SunIrradiance,
		FVec3{ 1.0f, 0.96f, 0.90f }, FVec3{ 0.05f, 0.07f, 0.11f }, 0.0f, 0.0f, 0.35f, 0.5f,
		static_cast<float>(Desc.Extent.Width), static_cast<float>(Desc.Extent.Height), 1.0f);

	// `Globals` is NOT decoration: it publishes where the four `MaterialParamSSBO` regions actually start.
	// The SERVICE owns the layout, so it is the only correct source for this value.
	Block.Globals = Material.GetGlobalConstants();
	return Block;
}

FRHIBufferHandle FTerrainModule::UploadMaterialFrameBlock(IRHI& Rhi,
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

bool FTerrainModule::RecordMaterialTerrainPass(IRHI& Rhi, IRHICommandList& List,
	const FTerrainDrawDesc& Desc)
{
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady() || !MaterialPipeline.IsValid())
	{
		return false;
	}

	// The ONE unified parameter buffer of this frame slot: every value, texture reference and piece of
	// per-instance custom data a material shader reads comes from here. Without it a generated shader
	// would index an unbound Set 0 slot -- a validation error, not a fallback.
	const FRHIBufferHandle ParamSsbo = Material->GetMaterialParamSSBO(Desc.MaterialFrameSlot);
	if (!ParamSsbo.IsValid())
	{
		return false;
	}

	// 1) The CDLOD cut: the SAME selection the native path runs, so the two routes can never disagree
	//    about WHICH patches exist (only about how their surface is shaded).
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

	// 2) `UBO 0` (`FMaterialFrameConstants`): the region map plus the unified light context.
	const FRHIBufferHandle FrameBlock = UploadMaterialFrameBlock(Rhi,
		BuildMaterialFrameConstants(Desc, *Material));
	if (!FrameBlock.IsValid())
	{
		return false;
	}

	// 3) Record.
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

	// `BindPipeline` RESETS the deferred Set 0 bindings, and so does `PushConstants`, so the per-patch
	// order below is Pipeline -> push constants -> descriptors -> draw. Re-binding four descriptors per
	// patch is a cache hit on the RHI side; the alternative (one huge draw) cannot express a CDLOD cut.
	const bool bBindless     = Rhi.GetCapabilities().bBindless;
	const std::uint32_t InstanceIndex = Material->GetInstanceIndex(FMaterialInstanceHandle{
		TerrainMaterialInstanceIndex(MaterialInstanceId),
		TerrainMaterialInstanceGeneration(MaterialInstanceId) });

	List.BeginRendering(Info);
	List.BindVertexBuffer(0, MaterialVertices);
	List.BindIndexBuffer(IndexBuffer, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const FTerrainPatchInstance& Node = Nodes[Index];

		// The patch's placement rides in the FROZEN `mat4 Model` (the standard-VF contract), never in a
		// private push block: `translate(WorldOffset.x, 0, WorldOffset.y) * scale(ScaleXZ, 1, ScaleXZ)`
		// maps the unit lattice onto exactly the quad `SelectCdlodNodes` selected.
		const FMat4 Model =
			FMat4::Translation(FVec3{ Node.WorldOffset.X, 0.0f, Node.WorldOffset.Y })
			* FMat4::Scale(FVec3{ Node.ScaleXZ, 1.0f, Node.ScaleXZ });

		FTerrainMaterialPush Push{};
		std::memcpy(Push.Model, Model.M, sizeof(Push.Model));
		Push.InstanceId = InstanceIndex;

		List.BindPipeline(MaterialPipeline);
		List.PushConstants(MaterialPipeline, 0u,
			static_cast<std::uint32_t>(sizeof(Push)), &Push);
		List.BindUniformBuffer(0, FrameBlock);
		List.BindStorageBuffer(0, ParamSsbo);
		if (!bBindless)
		{
			// A Desktop-tier material PSO declares the four reserved defaults in Set 0 slots 0..3.
			List.BindSampledTexture(0, Material->GetDefaultWhiteTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(1, Material->GetDefaultBlackTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(2, Material->GetDefaultNormalTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(3, Material->GetDefaultOrmTexture(),
				ERHISamplerType::LinearRepeat);
		}
		List.DrawIndexed(IndexCount);
	}
	List.EndRendering();

	++Stats.MaterialPasses;
	Stats.DrawnPatchCount = Count;
	Stats.DrawnTriangleCount += static_cast<std::uint64_t>(Count) * (IndexCount / 3u);
	return true;
}

bool FTerrainModule::RecordMaterialTerrainDepthPass(IRHI& Rhi, IRHICommandList& List,
	const FTerrainDepthPassDesc& Desc, std::span<const FTerrainPatchInstance> Nodes)
{
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady() || !MaterialDepthPipeline.IsValid())
	{
		return false;
	}
	const FRHIBufferHandle ParamSsbo = Material->GetMaterialParamSSBO(Desc.MaterialFrameSlot);
	if (!ParamSsbo.IsValid())
	{
		return false;
	}

	FTerrainDrawDesc FrameDesc{};
	FrameDesc.ViewProj      = Desc.ViewProj;
	FrameDesc.CameraPos     = Desc.CameraPos;
	FrameDesc.SunDirection  = FVec3{ 0.0f, 1.0f, 0.0f };
	FrameDesc.Extent        = Desc.Extent;
	FrameDesc.RvtId         = KInvalidVirtualTextureId;
	const FRHIBufferHandle FrameBlock = UploadMaterialFrameBlock(Rhi,
		BuildMaterialFrameConstants(FrameDesc, *Material));
	if (!FrameBlock.IsValid())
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
	Info.RenderArea = Desc.Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>();
	Info.DepthAttachment = &DepthAttachment;

	const bool bSubViewport = Desc.ViewportWidth > 0u && Desc.ViewportHeight > 0u;
	const std::uint32_t ViewX = bSubViewport ? Desc.ViewportX : 0u;
	const std::uint32_t ViewY = bSubViewport ? Desc.ViewportY : 0u;
	const std::uint32_t ViewW = bSubViewport ? Desc.ViewportWidth : Desc.Extent.Width;
	const std::uint32_t ViewH = bSubViewport ? Desc.ViewportHeight : Desc.Extent.Height;

	const bool bBindless = Rhi.GetCapabilities().bBindless;
	const std::uint32_t InstanceIndex = Material->GetInstanceIndex(FMaterialInstanceHandle{
		TerrainMaterialInstanceIndex(MaterialInstanceId),
		TerrainMaterialInstanceGeneration(MaterialInstanceId) });

	List.BeginRendering(Info);
	List.BindVertexBuffer(0, MaterialVertices);
	List.BindIndexBuffer(IndexBuffer, 0u, true);
	List.SetViewport(static_cast<float>(ViewX), static_cast<float>(ViewY),
		static_cast<float>(ViewW), static_cast<float>(ViewH));
	List.SetScissor(static_cast<std::int32_t>(ViewX), static_cast<std::int32_t>(ViewY), ViewW, ViewH);

	for (const FTerrainPatchInstance& Node : Nodes)
	{
		const FMat4 Model =
			FMat4::Translation(FVec3{ Node.WorldOffset.X, 0.0f, Node.WorldOffset.Y })
			* FMat4::Scale(FVec3{ Node.ScaleXZ, 1.0f, Node.ScaleXZ });

		FTerrainMaterialPush Push{};
		std::memcpy(Push.Model, Model.M, sizeof(Push.Model));
		Push.InstanceId = InstanceIndex;

		// The SAME matrix vocabulary as the colour pass, so the depth the cascade writes and the surface it
		// shadows can never drift (a mismatch is exactly the "shadow boundary cut" a CSM cascade shows).
		List.BindPipeline(MaterialDepthPipeline);
		List.PushConstants(MaterialDepthPipeline, 0u,
			static_cast<std::uint32_t>(sizeof(Push)), &Push);
		List.BindUniformBuffer(0, FrameBlock);
		List.BindStorageBuffer(0, ParamSsbo);
		if (!bBindless)
		{
			List.BindSampledTexture(0, Material->GetDefaultWhiteTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(1, Material->GetDefaultBlackTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(2, Material->GetDefaultNormalTexture(),
				ERHISamplerType::LinearRepeat);
			List.BindSampledTexture(3, Material->GetDefaultOrmTexture(),
				ERHISamplerType::LinearRepeat);
		}
		List.DrawIndexed(IndexCount);
	}
	List.EndRendering();
	return true;
}

void FTerrainModule::ReleaseMaterialResources()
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

	// The PSOs are `Material.dll`'s property: it owns and caches them, and destroying one here would
	// corrupt its ShaderMap. Dropping the HANDLE is all this module may do, and it makes the next pass
	// re-resolve (a service-side cache hit).
	MaterialPipeline           = FRHIPipelineHandle{};
	MaterialDepthPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId      = KTerrainNoMaterialInstance;
	MaterialDepthPsoInstanceId = KTerrainNoMaterialInstance;
	MaterialServiceAtResolution      = nullptr;
	MaterialDepthServiceAtResolution = nullptr;
	bMaterialPipelineLive      = false;
	Stats.bUsingMaterialPipeline = false;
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

	// ── Stage 3A: the material `DepthOnly` route ────────────────────────────────────────────────
	//
	// The material's position-only PSO draws the SAME displaced lattice as the colour pass, which is what
	// keeps a CSM cascade from cutting a shadow boundary the visible surface never had. When it cannot
	// resolve, the native `PositionOnly` pipeline below still writes correct depth for the native
	// geometry -- a counted fallback, never a hole in the shadow atlas.
	if (IsTerrainMaterialInstanceIdBound(MaterialInstanceId))
	{
		if (EnsureMaterialDepthPipeline() && EnsureMaterialDrawResources(Rhi)
			&& RecordMaterialTerrainDepthPass(Rhi, List, Desc,
				std::span<const FTerrainPatchInstance>(Nodes.data(), Count)))
		{
			++Stats.DepthPasses;
			++Stats.MaterialPasses;
			return true;
		}
		++Stats.MaterialFallbacks;
	}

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
	List.BindUniformBuffer(TerrainDetail::KTerrainBinding, Block);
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
