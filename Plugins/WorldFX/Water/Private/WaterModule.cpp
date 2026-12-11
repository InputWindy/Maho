/// @file
/// @brief Anonymous `Water.dll`: the Gerstner stack, the Vlachos flowmap, the Beer-Lambert optics, the
///        depth-gated refraction, the two-source foam, the Fresnel / cube reflection, the GGX glitter and
///        the Voronoi seabed caustic.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `WaterClampWaves`, `EvaluateGerstnerCpu`, the absorption /
///     Fresnel / caustic references and the Reverse-Z reconstruction are pure value math (`WaterMath.h` +
///     the public header), so a cook / server / headless process installs this DLL and grades a buoyancy
///     rig with no `IRHI` at all.
///   - **The GPU half owns no geometry and no texture.** The mesh is generated from `gl_VertexIndex` in the
///     vertex stage, and every external texture arrives as a plain `FRHITextureHandle` in
///     `FWaterDrawDesc`. `Initialize` therefore performs ZERO uploads, and a pass performs one `memcpy`
///     into the uniform ring -- which is why `GetBlockingUploadCount()` never moves because of water.
///   - **The pipelines are built for the formats the host declared.** `FWaterConfig::ColorFormat` /
///     `DepthFormat` are read once in `Initialize`, so a pass never builds a PSO while recording.
///   - **Four fragment variants, no unbound sampler.** The optional shoreline SDF and the optional sky cube
///     each select a compiled variant rather than leaving a declared binding empty, which is the difference
///     between a legal pipeline and a validation error on a driver that checks descriptor completeness.
///   - **Reverse-Z throughout.** The water pass depth-tests with `Greater`, clears to `0.0` and reconstructs
///     the seabed through `InvViewProj`, exactly as `FMat4::Perspective` writes it.
///   - **Zero leaked GPU handles.** Every pipeline and buffer is created in `EnsureGpuResources` and
///     destroyed in `ReleaseResources` (idempotent, callable from `Shutdown` or on its own).
///   - **Stage 3A: an OPTIONAL `Plugins/Rendering/Material` route.** When a host binds a material instance
///     (`SetMaterialInstance`) the patch is drawn through the material's generated
///     `WaterGerstner x ForwardTranslucent` stage, whose `WaterOptical` shading model owns the surface
///     optics and writes pure linear HDR straight out of the unified `MaterialParamSSBO`. The probe is
///     header-only and anonymous (`Maho::GetMaterialService()`), so this DLL still imports nothing but
///     MahoCore + CRT + KERNEL32 and a process without `Material.dll` keeps the native optics path.
#include "WaterMath.h"
#include "WaterShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
// Stage 3A: the ONLY place this plugin ever sees a material type. `Material.dll` is never linked (the
// CMake target names the header-only `Material.Interfaces` include path instead), so `GetMaterialService()`
// below is an anonymous run-time probe and a process without the plugin keeps the native optics path.
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Water/IWater.h>

#include <algorithm>
#include <array>
#include <bit>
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
/// would let the next pass's `memcpy` rewrite a block the previous frame is still consuming.
constexpr std::size_t KWaterFrameBlockSlots = 4;

/// @brief How many fragment variants the module compiles (`shore SDF` x `sky cube`).
constexpr std::size_t KWaterShaderVariants = 4;

/// @brief The variant index of `(bShoreSdf, bSkyCube)`.
[[nodiscard]] constexpr std::size_t WaterVariantOf(bool bShoreSdf, bool bSkyCube) noexcept
{
	return (bShoreSdf ? 1u : 0u) | (bSkyCube ? 2u : 0u);
}

/// @brief The `IShaderProgramLibrary` debug name of fragment variant `Variant` of the water optics.
///
/// One name per variant, because the four variants are four DIFFERENT programs (a different binding set
/// and a different `#define` splice): a single shared name would make a compiler diagnostic from the
/// `+Sdf+SkyCube` build look like it came from the plain one. `bQuadTree` separates the two passes that
/// share these optics, so the two `DebugName`s never collide either.
[[nodiscard]] constexpr const char* WaterFragmentProgramName(std::uint32_t Variant,
	bool bQuadTree) noexcept
{
	if (bQuadTree)
	{
		return (Variant == 0u) ? "Water.QuadTreeFragment"
			: (Variant == 1u) ? "Water.QuadTreeFragment+Sdf"
			: (Variant == 2u) ? "Water.QuadTreeFragment+SkyCube"
							  : "Water.QuadTreeFragment+Sdf+SkyCube";
	}
	return (Variant == 0u) ? "Water.SurfaceFragment"
		: (Variant == 1u) ? "Water.SurfaceFragment+Sdf"
		: (Variant == 2u) ? "Water.SurfaceFragment+SkyCube"
						  : "Water.SurfaceFragment+Sdf+SkyCube";
}

// ── W2C.5: the `R16G16B16A16_SFloat` codec the water-info upload needs ─────────────────────────────

/// @brief IEEE-754 binary32 -> binary16, round to nearest (the format `R16G16B16A16_SFloat` stores).
///
/// Written out rather than reached for from another plugin: this DLL's whole point is that it names no
/// `GPUDriven` / `Render` helper, and a hand half-float conversion is 20 lines of bit arithmetic. Handles
/// the normal range, half subnormals (a flow of `1e-5 m/s` must not collapse to zero), overflow to
/// infinity and NaN (a NaN must never be silently turned into a valid-looking `0`).
[[nodiscard]] inline std::uint16_t WaterEncodeHalf(float Value) noexcept
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	const std::uint32_t Abs  = Bits & 0x7FFFFFFFu;

	if (Abs >= 0x7F800000u)
	{
		// Infinity stays infinity; a NaN stays a quiet NaN.
		const std::uint32_t NanBit = (Abs > 0x7F800000u) ? 0x0200u : 0u;
		return static_cast<std::uint16_t>(Sign | 0x7C00u | NanBit);
	}
	if (Abs >= 0x477FF000u) // >= 65520: rounds past the largest finite half
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}

	const std::uint32_t Exponent = (Abs >> 23u) & 0xFFu;
	if (Exponent < 103u) // |v| < 2^-14: a half SUBNORMAL
	{
		const std::uint32_t Mantissa24 = (Abs & 0x7FFFFFu) | 0x800000u;
		const std::uint32_t Shift      = 126u - Exponent;
		if (Shift >= 25u)
		{
			return static_cast<std::uint16_t>(Sign); // below half the smallest half subnormal: rounds to zero
		}
		const std::uint32_t Rounded = (Mantissa24 + (1u << (Shift - 1u))) >> Shift;
		return static_cast<std::uint16_t>(Sign | ((Rounded >= 0x400u) ? 0x400u : Rounded));
	}

	std::uint32_t HalfExponent = Exponent - 112u; // rebias 127 -> 15
	std::uint32_t Mantissa     = (Abs & 0x7FFFFFu) + 0x1000u; // round the 23-bit mantissa to 10 bits
	if ((Mantissa & 0x800000u) != 0u)
	{
		Mantissa      = 0u;
		HalfExponent += 1u;
	}
	if (HalfExponent >= 31u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u); // overflow -> infinity
	}
	return static_cast<std::uint16_t>(Sign | (HalfExponent << 10u) | (Mantissa >> 13u));
}

// ── Stage 3A: the `Plugins/Rendering/Material` bridge ──────────────────────────────────────────────────────────

/// @brief How many `CpuToGpu` material frame-constant (`UBO 0`) slots the bridge ring owns.
constexpr std::size_t KWaterMaterialFrameSlots = 4;

/// @brief The `KMaterialVertexStride`-sized vertex of a material-compatible water patch (`64 B`).
///
/// The water's OWN vertex stage generates the mesh from `gl_VertexIndex` and owns no buffer at all. The
/// material contract has no such escape hatch, so the SAME patch is re-expressed once in the frozen 64 B
/// layout: a `[-0.5, 0.5]^2` lattice whose placement and size ride in the `mat4 Model`, and whose wave
/// displacement comes from the material's `vertexOffsetCode` (the standard-VF equivalent of the plugin's
/// own Gerstner stack).
struct FWaterMaterialVertex
{
	float Position[3] = { 0.0f, 0.0f, 0.0f }; ///< location 0, offset 0  (the flat patch, y == 0)
	float Normal[3]   = { 0.0f, 1.0f, 0.0f }; ///< location 1, offset 12 (flat up: the material tilts it)
	float Uv0[2]      = { 0.0f, 0.0f };       ///< location 2, offset 24 (the patch's normalised UV)
	float Tangent[4]  = { 1.0f, 0.0f, 0.0f, 1.0f }; ///< location 3, offset 32
	float Color[4]    = { 1.0f, 1.0f, 1.0f, 1.0f }; ///< location 4, offset 48
};

static_assert(sizeof(FWaterMaterialVertex) == KMaterialVertexStride,
	"the water patch's material vertex must match the frozen 64 B material vertex contract");
static_assert(offsetof(FWaterMaterialVertex, Normal) == KMaterialVertexAttributes[1].Offset
		&& offsetof(FWaterMaterialVertex, Uv0) == KMaterialVertexAttributes[2].Offset
		&& offsetof(FWaterMaterialVertex, Tangent) == KMaterialVertexAttributes[3].Offset
		&& offsetof(FWaterMaterialVertex, Color) == KMaterialVertexAttributes[4].Offset,
	"the five attribute offsets are the ones the material emitter declares");

/// @brief The push-constant block every generated material shader reads (`mat4 Model` + four `uint32`).
struct FWaterMaterialPush
{
	float         Model[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f };
	std::uint32_t InstanceId         = 0;
	std::uint32_t MaterialFlags      = 0;
	std::uint32_t OutlineColorPacked = 0;
	std::uint32_t Reserved           = 0;
};

static_assert(sizeof(FWaterMaterialPush) == KMaterialPushConstantBytes,
	"the material push-constant block is 64 B of model matrix + 16 B of selectors");

/// @brief The anonymous `Water` module: `IModule` lifecycle plus the whole service.
class FWaterModule final
	: public IModule
	, public IWaterService
{
public:
	FWaterModule() = default;
	~FWaterModule() override = default;

	FWaterModule(const FWaterModule&)            = delete;
	FWaterModule& operator=(const FWaterModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FWaterConfig& InConfig) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] FWaterConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] std::span<const FGerstnerWave> GetWaves() const noexcept override
	{
		return std::span<const FGerstnerWave>(Resolved.Waves.data(),
			static_cast<std::size_t>(Resolved.Count));
	}
	[[nodiscard]] float GetTotalSteepness() const noexcept override { return Resolved.TotalSteepness; }
	[[nodiscard]] bool EvaluateGerstnerCpu(
		float WorldX, float WorldZ, float TimeSeconds, FWaterSurfaceSample& OutSample) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool BuildGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const override;
	[[nodiscard]] bool RecordWaterPass(
		IRHI& Rhi, IRHICommandList& List, const FWaterDrawDesc& Desc) override;
	[[nodiscard]] FWaterStats GetStats() const noexcept override { return Stats; }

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
	void SetClusteredLightSources(FRHIBufferHandle LightGridBuffer, FRHIBufferHandle LightListBuffer,
		FVec4 GridParams) override;
	[[nodiscard]] FWaterClusteredLightSources GetClusteredLightSources() const noexcept override
	{
		return ClusteredLights;
	}

	// ── W2C.5: the adaptive quadtree cut ───────────────────────────────────────────────────────
	//
	// The cut itself is PURE MATH (`BuildWaterQuadTree` in the public header), so the whole geometry
	// decision is gradable with no device; these overrides only add the body's own wave stack / water level
	// to it and the GPU half draws the result out of a `CpuToGpu` node ring.
	void SetQuadTreeConfig(const FWaterQuadTreeConfig& InConfig) override;
	[[nodiscard]] FWaterQuadTreeConfig GetQuadTreeConfig() const noexcept override
	{
		return QuadTreeConfig;
	}
	[[nodiscard]] bool IsQuadTreeReady() const noexcept override { return bQuadTreeReady; }
	[[nodiscard]] std::uint32_t BuildWaterQuadTree(FVec3 CameraPos,
		std::span<const FVec4> FrustumPlanes, const FWaterQuadTreeConfig& InConfig,
		std::span<FWaterQuadTreeNode> OutNodes,
		FWaterQuadTreeBuildStats* OutStats = nullptr) override;
	[[nodiscard]] bool EvaluateWaterQuadTreeVertex(const FWaterQuadTreeNode& Node, float LocalX,
		float LocalZ, float TimeSeconds, FVec3 CameraPos, FVec3& OutWorld) const override;

	// ── W2C.5: the shared water-info image ─────────────────────────────────────────────────────
	[[nodiscard]] bool ConfigureWaterInfo(const FWaterInfoDesc& InDesc) override;
	[[nodiscard]] FWaterInfoDesc GetWaterInfoDesc() const noexcept override { return WaterInfoDesc; }
	[[nodiscard]] bool BakeWaterInfoCpu(const FWaterInfoBakeDesc& Source,
		const FWaterInfoRect& Rect) override;
	[[nodiscard]] bool UploadWaterInfoTexture(bool bFullUpload) override;
	[[nodiscard]] bool RecordWaterInfoUpload(IRHI& Rhi, IRHICommandList& List,
		const FWaterInfoRect& Rect) override;
	[[nodiscard]] FRHITextureHandle GetWaterInfoTexture() const noexcept override
	{
		return WaterInfoTexture;
	}
	[[nodiscard]] FWaterInfoSample SampleWaterInfoCpu(float WorldX, float WorldZ) const override;
	[[nodiscard]] std::uint32_t CopyWaterInfoTexels(std::span<FWaterInfoSample> OutTexels) const override;
	[[nodiscard]] FWaterInfoRect GetWaterInfoDirtyRect() const noexcept override
	{
		return WaterInfoDirtyRect;
	}

	// ── W2C.5: the underwater optics ───────────────────────────────────────────────────────────
	void SetUnderwaterConfig(const FWaterUnderwaterConfig& InConfig) override;
	[[nodiscard]] FWaterUnderwaterConfig GetUnderwaterConfig() const noexcept override
	{
		return UnderwaterConfig;
	}
	[[nodiscard]] FWaterUnderwaterState EvaluateUnderwaterState(FVec3 CameraPos,
		float TimeSeconds) const override;

private:
	/// @brief Creates (or re-creates) the four pipelines and the uniform ring.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Fills the frame block from the configuration and the draw description.
	void FillGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const noexcept;

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FWaterGpuFrame& Frame);

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────

	/// @brief The live material service, or `nullptr` (the header-only anonymous probe).
	[[nodiscard]] static IMaterialService* ProbeMaterialService() noexcept;

	/// @brief Resolves (or re-resolves) the `WaterGerstner x ForwardTranslucent` PSO for the bound instance.
	///
	/// The PSO belongs to `Material.dll` and is NEVER destroyed here; this only caches the handle.
	[[nodiscard]] bool EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat);

	/// @brief Lazily creates the `64 B`-stride patch mesh (`VBO + IBO`) and the `UBO 0` ring.
	[[nodiscard]] bool EnsureMaterialDrawResources(IRHI& Rhi);

	/// @brief Builds the `(MeshResolution + 1)^2` material-contract patch and its index buffer.
	[[nodiscard]] bool CreateMaterialContractMesh(IRHI& Rhi);

	/// @brief Fills the `FMaterialFrameConstants` block (region map + the light context) for one pass.
	[[nodiscard]] FMaterialFrameConstants BuildMaterialFrameConstants(const FWaterDrawDesc& Desc,
		const IMaterialService& Material) const noexcept;

	/// @brief Uploads one `FMaterialFrameConstants` into the ring and returns the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadMaterialFrameBlock(IRHI& Rhi,
		const FMaterialFrameConstants& FrameConstants);

	/// @brief Records the water through the bound material's `ForwardTranslucent` PSO (pure linear HDR).
	[[nodiscard]] bool RecordMaterialWaterPass(IRHI& Rhi, IRHICommandList& List,
		const FWaterDrawDesc& Desc);

	/// @brief Releases every GPU object the bridge owns (never the material service's PSO).
	void ReleaseMaterialResources();

	// ── W2C.5: the adaptive quadtree cut ───────────────────────────────────────────────────────

	/// @brief Compiles the quad-tree vertex stage + the four optics variants into `QuadTreePipelines`.
	///
	/// BEST EFFORT on purpose: a device / shader combination that cannot build them leaves the fixed patch
	/// fully live (the pre-W2C.5 path), so a failure here degrades quality instead of breaking water.
	[[nodiscard]] bool EnsureQuadTreeResources();

	/// @brief Lazily creates (or grows) the four-slot `CpuToGpu` node ring for `RequiredNodes` nodes.
	[[nodiscard]] bool EnsureQuadTreeNodeBlocks(std::size_t RequiredNodes);

	/// @brief Destroys ONLY the node ring (the pipelines stay live: growing the ring is not a fallback).
	void ReleaseQuadTreeNodeBlocks();

	/// @brief Destroys the quad-tree pipelines, the node ring and the scratch buffer.
	void ReleaseQuadTreeResources();

	/// @brief The body's own cut configuration with the water level / amplitude folded in.
	[[nodiscard]] FWaterQuadTreeConfig EffectiveQuadTreeConfig() const noexcept;

	/// @brief Records one adaptive-cut water pass (`FWaterDrawDesc::bUseQuadTree`).
	[[nodiscard]] bool RecordQuadTreeWaterPass(IRHI& Rhi, IRHICommandList& List,
		const FWaterDrawDesc& Desc);

	// ── W2C.5: the shared water-info image ─────────────────────────────────────────────────────

	/// @brief Packs a rectangle of the CPU mirror into `R16G16B16A16_SFloat` bytes (tightly packed rows).
	void PackWaterInfoRegion(const FWaterInfoRect& Rect, std::vector<std::byte>& OutBytes) const;

	/// @brief Lazily creates the four-slot staging ring used by the frame-recorded partial upload.
	[[nodiscard]] bool EnsureWaterInfoStaging(IRHI& Rhi);

	/// @brief Destroys the GPU water-info image and its staging ring (keeps the CPU mirror).
	void ReleaseWaterInfoGpuResources();

	/// @brief Destroys ONLY the staging ring, leaving the water-info texture alive.
	///
	/// `EnsureWaterInfoStaging` grows the ring lazily on the first frame-recorded upload, i.e. LONG after
	/// the image exists; routing that through `ReleaseWaterInfoGpuResources` would destroy the image the
	/// caller is about to record a copy into (a dangling handle, a failed readback and -- with validation
	/// on -- a use of a released `VkImage`).
	void ReleaseWaterInfoStaging();

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FWaterConfig             Config{};
	WaterMath::FResolvedWaves Resolved{};

	bool bInitialized = false;
	bool bGpuReady    = false;

	/// @brief `Variant = (bShoreSdf ? 1 : 0) | (bSkyCube ? 2 : 0)`, see `WaterShaders::BuildFragmentGlsl`.
	std::array<FRHIPipelineHandle, KWaterShaderVariants> Pipelines{};

	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	mutable FWaterStats Stats{};

	// ── Stage 3A: the `Plugins/Rendering/Material` bridge ───────────────────────────────────────────────
	//
	// All zero/false by default == "no material bound", i.e. the native optics path, which is also the
	// ONLY path a process without `Material.dll` can take.

	/// @brief The packed `{Generation, Index}` id last requested (`0` == unbound).
	std::uint32_t MaterialInstanceId = KWaterNoMaterialInstance;

	/// @brief The id / target shape the cached `MaterialPipeline` was resolved FOR.
	std::uint32_t     MaterialPsoInstanceId  = KWaterNoMaterialInstance;
	ERHIFormat        MaterialPsoColorFormat = ERHIFormat::Unknown;
	ERHIFormat        MaterialPsoDepthFormat = ERHIFormat::Unknown;

	/// @brief The resolved PSO. Owned by `Material.dll`: destroyed by the service, never by this module.
	FRHIPipelineHandle MaterialPipeline{};

	/// @brief The service OBJECT the cached handle belongs to (a hot reload replaces it -> re-resolve).
	IMaterialService* MaterialServiceAtResolution = nullptr;

	/// @brief `true` while the last resolution actually produced a live PSO.
	bool bMaterialPipelineLive = false;

	/// @brief The `64 B`-stride patch pair, built lazily (the native stage needs no mesh at all).
	FRHIBufferHandle MaterialVertices{};
	FRHIBufferHandle MaterialIndices{};
	std::uint32_t    MaterialIndexCount = 0;

	/// @brief The `FMaterialFrameConstants` `UBO 0` ring (288 B each), built lazily.
	std::vector<FRHIBufferHandle> MaterialFrameBlocks;
	std::size_t                   MaterialFrameCursor = 0;

	/// @brief The OPTIONAL clustered-light publication (see `SetClusteredLightSources`).
	FWaterClusteredLightSources ClusteredLights{};

	// ── W2C.5: the adaptive quadtree cut ───────────────────────────────────────────────────────

	/// @brief The four `WaterGerstner x (shoreSdf, skyCube)` variants of the INSTANCED quad-tree stage.
	std::array<FRHIPipelineHandle, KWaterShaderVariants> QuadTreePipelines{};

	/// @brief The body's cut configuration (normalised; `CullSurfaceY` / `CullAmplitude` derived).
	FWaterQuadTreeConfig QuadTreeConfig{};

	/// @brief `true` once the quad-tree pipelines were created on this device.
	bool bQuadTreeReady = false;

	/// @brief The `CpuToGpu` node ring: one `MaxNodes * 64` buffer per frame slot.
	std::vector<FRHIBufferHandle> QuadTreeNodeBlocks;
	std::size_t                   QuadTreeNodeCursor   = 0;
	std::size_t                   QuadTreeNodeCapacity = 0;

	/// @brief Per-pass node scratch (reused; never allocated while recording beyond this).
	std::vector<FWaterQuadTreeNode> QuadTreeScratch;

	// ── W2C.5: the shared water-info image ─────────────────────────────────────────────────────

	/// @brief The live (normalised) description of the water-info image.
	FWaterInfoDesc WaterInfoDesc{};

	/// @brief The CPU mirror (`Resolution^2` samples, row-major) the baker writes and the sampler reads.
	std::vector<FWaterInfoSample> WaterInfoTexels;

	/// @brief The GPU image (`R16G16B16A16_SFloat`; invalid in a cook / CLI process).
	FRHITextureHandle WaterInfoTexture{};

	/// @brief The `CpuToGpu` staging ring the frame-recorded partial upload copies from.
	std::vector<FRHIBufferHandle> WaterInfoStaging;
	std::size_t                   WaterInfoStagingCursor = 0;
	std::size_t                   WaterInfoStagingBytes  = 0;

	/// @brief The region baked since the last upload (`IsEmpty()` == the mirror is clean).
	FWaterInfoRect WaterInfoDirtyRect{};

	// ── W2C.5: the underwater optics ───────────────────────────────────────────────────────────

	/// @brief The live (normalised) underwater tuning.
	FWaterUnderwaterConfig UnderwaterConfig{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::Startup(FModuleContext& Context)
{
	if (GetWater() != nullptr)
	{
		MAHO_LOG_ERROR("Water", "an IWaterService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (wave clamp, absorption, Fresnel, Reverse-Z reconstruction) with no GPU at all.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<IWaterService>(static_cast<IWaterService*>(this)))
	{
		MAHO_LOG_ERROR("Water", "the IWaterService slot was rejected by the service registry");
		return false;
	}

	const WaterMath::FResolvedWaves Startup =
		WaterMath::ResolveWaves(WaterMath::NormalizeConfig(Config));
	MAHO_LOG_INFO("Water",
		"installed ({} Gerstner trains, steepness budget {:.3f} -> {:.3f}; Beer-Lambert {:.2f}/{:.2f}/{:.2f}; "
		"F0 {:.3f}; SDF + cube reflection variants {}; mesh {}x{} quads)",
		static_cast<unsigned long long>(Startup.Count),
		static_cast<double>(Startup.RawTotalSteepness), static_cast<double>(Startup.TotalSteepness),
		static_cast<double>(Config.AbsorptionRGB.X), static_cast<double>(Config.AbsorptionRGB.Y),
		static_cast<double>(Config.AbsorptionRGB.Z), static_cast<double>(Config.F0),
		(RHI != nullptr && Render != nullptr) ? "ready" : "CPU-only (no renderer installed)",
		static_cast<unsigned long long>(Config.MeshResolution),
		static_cast<unsigned long long>(Config.MeshResolution));
	return true;
}

void FWaterModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<IWaterService>(static_cast<IWaterService*>(this));
	MAHO_LOG_INFO("Water", "shut down (every pipeline and the uniform ring released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::Initialize(const FWaterConfig& InConfig)
{
	// A second `Initialize` is a legal re-configuration: the GPU side is released first so a device that
	// went away (or a hot-reloaded renderer) can never leave a stale handle behind.
	ReleaseGpuResources();
	Stats = FWaterStats{};

	Config = WaterMath::NormalizeConfig(InConfig);
	Resolved = WaterMath::ResolveWaves(Config);

	Stats.LiveWaveCount = Resolved.Count;
	Stats.TotalSteepness = Resolved.TotalSteepness;
	bInitialized = true;

	// W2C.5: the cut's culling AABB is the BODY's property, so it is derived here (never left to a caller's
	// default): the water level plus the stack's own amplitude, so a crest can never be culled away.
	QuadTreeConfig.CullSurfaceY = Config.WaterLevelY;
	float TotalAmplitude = 0.0f;
	for (std::size_t Index = 0;
		Index < Resolved.Waves.size() && Index < static_cast<std::size_t>(Resolved.Count); ++Index)
	{
		TotalAmplitude += WaterWaveAmplitude(Resolved.Waves[Index].Steepness,
			Resolved.Waves[Index].Wavelength);
	}
	QuadTreeConfig.CullAmplitude = (TotalAmplitude > 0.25f) ? TotalAmplitude : 0.25f;
	QuadTreeConfig = NormalizeWaterQuadTreeConfig(QuadTreeConfig);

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
			MAHO_LOG_ERROR("Water", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("Water",
		"configured: {} live trains, total steepness {:.4f} (raw {:.4f}{}); level {:.2f} m; "
		"Jacobian headroom {:.4f}; gpu {}",
		static_cast<unsigned long long>(Resolved.Count), static_cast<double>(Resolved.TotalSteepness),
		static_cast<double>(Resolved.RawTotalSteepness), Resolved.bClamped ? ", CLAMPED" : "",
		static_cast<double>(Config.WaterLevelY),
		static_cast<double>(WaterMath::JacobianHeadroom(Resolved.TotalSteepness)),
		bGpuReady ? "ready" : "absent");
	return true;
}

void FWaterModule::Shutdown()
{
	ReleaseGpuResources();
	Resolved = WaterMath::FResolvedWaves{};
	Stats = FWaterStats{};
	bInitialized = false;
}

bool FWaterModule::EvaluateGerstnerCpu(
	float WorldX, float WorldZ, float TimeSeconds, FWaterSurfaceSample& OutSample) const
{
	if (!bInitialized)
	{
		return false;
	}
	OutSample = FWaterSurfaceSample{};
	// Explicit namespace qualification: unqualified `EvaluateGerstnerCpu` would find this very member.
	return Maho::EvaluateGerstnerCpu(std::span<const FGerstnerWave>(Resolved.Waves.data(),
										static_cast<std::size_t>(Resolved.Count)),
		WorldX, WorldZ, TimeSeconds, Config.WaterLevelY, OutSample);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::EnsureGpuResources()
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

	// ── 1) The GLSL -> SPIR-V bridge (the shader-program library owns it; this plugin never sees a
	//       GLSL compiler) ───────────────────────────────────────────────────────────────────────────
	std::vector<std::uint32_t> VertexSpirv;
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Water",
			"the water stages cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(WaterShaders::BuildVertexGlsl(), EShaderStageType::Vertex,
			"Water.Vertex", VertexSpirv))
	{
		MAHO_LOG_ERROR("Water", "the water vertex stage failed to compile to SPIR-V");
		return false;
	}

	// ── 2) The four fragment variants (`+SDF` x `+cube`), each with its OWN binding set ────────────
	for (std::uint32_t Variant = 0; Variant < KWaterShaderVariants; ++Variant)
	{
		const bool bShoreSdf = (Variant & 1u) != 0u;
		const bool bSkyCube  = (Variant & 2u) != 0u;

		std::vector<std::uint32_t> FragmentSpirv;
		if (!ShaderLib->AcquireGlslStage(WaterShaders::BuildFragmentGlsl(bShoreSdf, bSkyCube),
				EShaderStageType::Fragment, WaterFragmentProgramName(Variant, false), FragmentSpirv))
		{
			MAHO_LOG_ERROR("Water", "fragment variant {} (sdf {}, cube {}) failed to compile to SPIR-V",
				static_cast<unsigned long long>(Variant), bShoreSdf ? "on" : "off", bSkyCube ? "on" : "off");
			return false;
		}

		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv.data(), VertexSpirv.size());
		Desc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv.data(), FragmentSpirv.size());
		// NO vertex input at all: the mesh is decoded from `gl_VertexIndex`, so there is no buffer to bind
		// and no mesh to upload -- the whole geometry costs zero bytes of bandwidth.
		Desc.VertexBindings = std::span<const FRHIVertexBinding>();
		Desc.VertexAttributes = std::span<const FRHIVertexAttribute>();
		Desc.ColorFormat = Config.ColorFormat;
		Desc.DepthFormat = Config.DepthFormat;
		Desc.PushConstantBytes = WaterDetail::KWaterPassBlockBytes;
		Desc.UniformBindingCount = 1; // 0 = the water frame block
		// 4 = scene colour, 5 = scene depth, 6/7 = the optional SDF / cube.
		Desc.SampledTextureBindingCount = 2u + (bShoreSdf ? 1u : 0u) + (bSkyCube ? 1u : 0u);
		Desc.CullMode = ERHICullMode::None;
		// Reverse-Z: near == 1.0, far == 0.0, so a nearer fragment has the GREATER depth.
		Desc.DepthCompareOp = ERHICompareOp::Greater;
		Desc.bDepthTest = true;
		Desc.bDepthWrite = true;
		Desc.DebugName = "Water.Surface";
		Pipelines[Variant] = Rhi.CreateGraphicsPipeline(Desc);
		if (!Pipelines[Variant].IsValid())
		{
			MAHO_LOG_ERROR("Water", "fragment variant {} pipeline could not be created",
				static_cast<unsigned long long>(Variant));
			return false;
		}
	}

	// ── 3) The per-frame uniform ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ────────────
	// The size is the GENERATED block size of `WaterFrame.block` (`KWaterBlockBytes`, 544 B), not a copy of
	// `sizeof`: the bytes the GPU reads and the `layout(std140)` offsets it reads them with are the same
	// arithmetic, and the `static_assert` in `IWater.h` proves the CPU mirror agrees.
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(WaterDetail::KWaterBlockBytes);
	for (std::size_t Slot = 0; Slot < KWaterFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = BlockBytes;
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Water.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Water", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	bGpuReady = true;
	++Stats.GpuInitializations;

	// ── 4) The W2C.5 quad-tree variants (BEST EFFORT: a failure keeps the fixed patch live) ────────
	if (!EnsureQuadTreeResources())
	{
		MAHO_LOG_WARN("Water",
			"the adaptive quadtree pipelines could not be created on this device: the fixed {}x{} patch "
			"stays live and every quad-tree pass is counted as a fallback",
			static_cast<unsigned long long>(Config.MeshResolution),
			static_cast<unsigned long long>(Config.MeshResolution));
	}

	// ── 5) The W2C.5 water-info image, when a description was configured BEFORE this Initialize ────
	//
	// `ReleaseGpuResources` (which `Initialize` runs first) drops the image with the rest of the device
	// objects, so a host that configured the map earlier gets it back here instead of silently losing it.
	if (WaterInfoDesc.Resolution >= 2u && !WaterInfoTexels.empty() && !WaterInfoTexture.IsValid())
	{
		(void)ConfigureWaterInfo(WaterInfoDesc);
	}
	return true;
}

void FWaterModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIPipelineHandle& Pipeline : Pipelines)
		{
			if (Pipeline.IsValid())
			{
				Rhi.DestroyPipeline(Pipeline);
			}
			Pipeline = FRHIPipelineHandle{};
		}
		for (FRHIBufferHandle& Block : FrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
	}

	// The Stage 3A bridge owns ONLY its own buffers: the material PSO is the service's property.
	ReleaseMaterialResources();

	// W2C.5: the quad-tree pipelines / node ring and the water-info image are plain device objects.
	ReleaseQuadTreeResources();
	ReleaseWaterInfoGpuResources();

	FrameBlocks.clear();
	FrameCursor = 0;
	bGpuReady = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FWaterModule::FillGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const noexcept
{
	OutFrame.ViewProj = Desc.ViewProj;
	OutFrame.InvViewProj = Desc.InvViewProj;
	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z, Desc.TimeSeconds };

	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z, (Desc.SunIntensity > 0.0f) ? Desc.SunIntensity : 0.0f };

	OutFrame.SurfaceParams = FVec4{ Config.WaterLevelY, static_cast<float>(Resolved.Count),
		Resolved.TotalSteepness, Config.MeshWorldSize };
	OutFrame.Absorption = FVec4{ Config.AbsorptionRGB.X, Config.AbsorptionRGB.Y, Config.AbsorptionRGB.Z,
		Config.MaxWaterDepth };
	OutFrame.Optics = FVec4{ Config.F0, Config.Roughness, Config.RefractionStrength, Config.FoamDepth };
	OutFrame.Foam = FVec4{ Config.FoamIntensity, Config.FoamNoiseScale, Desc.ShoreSdfFoamRange,
		(Desc.ShoreSdfWorldSize > 1.0f) ? Desc.ShoreSdfWorldSize : Config.MeshWorldSize };

	// The flow phases are a pure function of time, so the CPU mirror (`WaterFlowPhasesCpu`) and the shader
	// read the same two numbers instead of each deriving `fract()` from a float clock.
	const FWaterFlowPhases Phases = WaterFlowPhasesCpu(Desc.TimeSeconds, Config.FlowSpeed);
	OutFrame.Caustics = FVec4{ Config.CausticsStrength, Config.CausticsScale, Desc.TimeSeconds,
		Config.CausticsDepthFalloff };
	OutFrame.Flow = FVec4{ Config.FlowSpeed, Config.FlowScale, Phases.Phase0, Phases.Phase1 };
	OutFrame.Scatter = FVec4{ Config.ScatterColor.X, Config.ScatterColor.Y, Config.ScatterColor.Z,
		Config.FlowNormalStrength };
	OutFrame.Extent = FVec4{ static_cast<float>(Desc.Extent.Width), static_cast<float>(Desc.Extent.Height),
		(Desc.Extent.Width > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Width)) : 0.0f,
		(Desc.Extent.Height > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Height)) : 0.0f };

	WaterMath::FillWaveRows(Resolved, std::span<FVec4>(OutFrame.Waves.data(), OutFrame.Waves.size()),
		std::span<FVec4>(OutFrame.WavePhase.data(), OutFrame.WavePhase.size()));
}

bool FWaterModule::BuildGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const
{
	if (!bInitialized)
	{
		return false;
	}
	FillGpuFrame(Desc, OutFrame);
	return true;
}

FRHIBufferHandle FWaterModule::UploadFrameBlock(IRHI& Rhi, const FWaterGpuFrame& Frame)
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
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FWaterGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Block;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::RecordWaterPass(IRHI& Rhi, IRHICommandList& List, const FWaterDrawDesc& Desc)
{
	if (!bGpuReady || !Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid()
		|| Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}
	// Both mandatory inputs: without the opaque snapshot there is nothing to refract, and without its
	// Reverse-Z depth there is no water depth at all. The two OPTIONAL inputs select the variant instead.
	if (!Desc.SceneColorTexture.IsValid() || !Desc.SceneDepthTexture.IsValid())
	{
		return false;
	}

	// ── Stage 3A: the `Plugins/Rendering/Material` route ───────────────────────────────────────────────────
	//
	// The `ForwardTranslucent` sub-phase: the material's generated stage owns the whole surface optics and
	// writes PURE LINEAR HDR into the scene colour, so this plugin never encodes, tonemaps or
	// gamma-corrects a material pixel. Every other case -- no `Material.dll`, no GPU half, a stale
	// generation, a `UsageFlags`-pruned `WaterGerstner` permutation -- falls through to the native optics
	// path below and is COUNTED, never silent.
	if (IsWaterMaterialInstanceIdBound(MaterialInstanceId))
	{
		if (EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat)
			&& EnsureMaterialDrawResources(Rhi) && RecordMaterialWaterPass(Rhi, List, Desc))
		{
			return true;
		}
		++Stats.MaterialFallbacks;
	}

	// ── W2C.5: the adaptive quadtree cut ────────────────────────────────────────────────────────
	//
	// The material route keeps precedence (a material pass owns its own geometry), so the cut is only
	// reached when nothing is bound. A `false` here means "no device-side quad-tree pipeline", which falls
	// straight through to the pre-existing fixed patch and is COUNTED.
	if (Desc.bUseQuadTree)
	{
		if (bQuadTreeReady && RecordQuadTreeWaterPass(Rhi, List, Desc))
		{
			return true;
		}
		++Stats.QuadTreeFallbacks;
	}

	const bool bShoreSdf = Desc.ShoreDistanceSdf.IsValid();
	const bool bSkyCube  = Desc.SkyReflectionCube.IsValid();
	const std::size_t Variant = WaterVariantOf(bShoreSdf, bSkyCube);
	const FRHIPipelineHandle Pipeline = Pipelines[Variant];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	// 1) The frame block (`CpuToGpu`, so zero blocking uploads).
	FWaterGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	FWaterPassPush Push{};
	Push.MeshResolution = static_cast<float>(Config.MeshResolution);
	Push.MeshWorldSize = Config.MeshWorldSize;

	// The patch centre (`uMeshParams.zw`) is the WHOLE placement of the mesh:
	//   - anchored: the caller's world centre, so a lake keeps every vertex on a fixed world position;
	//   - open ocean: the eye snapped down to a whole cell, so the patch still follows the eye but a
	//     vertex offset is always a multiple of the cell -- `floor` is what removes the "swimming" that
	//     a raw camera position produces (every frame's vertices would otherwise land between two cells).
	const float CellSize = (Config.MeshWorldSize > 1.0f
			&& Config.MeshResolution > 0u)
		? (Config.MeshWorldSize / static_cast<float>(Config.MeshResolution))
		: 1.0f;
	if (Desc.bAnchorMeshToWorld)
	{
		Push.MeshCenterX = Desc.MeshCenterXZ.X;
		Push.MeshCenterZ = Desc.MeshCenterXZ.Y;
	}
	else
	{
		Push.MeshCenterX = std::floor(Desc.CameraPos.X / CellSize) * CellSize;
		Push.MeshCenterZ = std::floor(Desc.CameraPos.Z / CellSize) * CellSize;
	}

	// 2) Record: transition, clear, bind the four slots, draw the whole patch in ONE call.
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

	// Slot order is the variant's own: 0 = scene colour, 1 = scene depth, then the optional pair. The cube
	// takes the LAST slot, which is what `BuildFragmentGlsl` declares for the `both` case.
	List.BindSampledTexture(0, Desc.SceneColorTexture, ERHISamplerType::LinearClamp);
	//
	// `NearestClamp` for the depth: a reversed-Z depth is a DISTANCE encoded in a float, and a hardware
	// bilinear tap across a silhouette would invent a seabed position that exists nowhere -- the classic
	// halo around a foreground object. One exact texel is the honest read.
	List.BindSampledTexture(1, Desc.SceneDepthTexture, ERHISamplerType::NearestClamp);
	std::uint32_t Slot = 2;
	if (bShoreSdf)
	{
		List.BindSampledTexture(Slot, Desc.ShoreDistanceSdf, ERHISamplerType::LinearClamp);
		++Slot;
	}
	if (bSkyCube)
	{
		List.BindSampledTexture(Slot, Desc.SkyReflectionCube, ERHISamplerType::LinearClamp);
	}

	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);
	List.PushConstants(Pipeline, 0u, WaterDetail::KWaterPassBlockBytes, &Push);

	const std::uint32_t Vertices = Config.MeshResolution * Config.MeshResolution * 6u;
	List.Draw(Vertices);
	List.EndRendering();

	++Stats.WaterPasses;
	Stats.DrawnVertices = Vertices;
	Stats.DrawnTriangles = Config.MeshResolution * Config.MeshResolution * 2u;
	if (!bSkyCube)
	{
		// The caller installed no sky producer: the reflection is the neutral unit-radiance placeholder.
		++Stats.SkyPlaceholderPasses;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Stage 3A: the `Plugins/Rendering/Material` bridge
// ══════════════════════════════════════════════════════════════════════════════════════════════════

IMaterialService* FWaterModule::ProbeMaterialService() noexcept
{
	// HEADER-ONLY and null-checking: `GetMaterialService()` walks the service registry, so this plugin
	// links no `Material.lib` and a cook / CLI / server process without the plugin simply gets `nullptr`.
	return Maho::GetMaterialService();
}

void FWaterModule::SetMaterialInstance(std::uint32_t InMaterialInstanceId)
{
	const std::uint32_t Requested = IsWaterMaterialInstanceIdBound(InMaterialInstanceId)
		? InMaterialInstanceId
		: KWaterNoMaterialInstance;
	// A LIVE binding is part of the idempotency contract: `Shutdown()` drops the PSO and the live flag but
	// keeps the requested id, so re-binding the SAME instance after a re-`Initialize` must re-resolve
	// instead of early-returning into a permanently native path (see the identical Terrain note).
	if (Requested == MaterialInstanceId
		&& (Requested == KWaterNoMaterialInstance || bMaterialPipelineLive))
	{
		return;
	}
	MaterialInstanceId = Requested;

	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId = KWaterNoMaterialInstance;
	MaterialServiceAtResolution = nullptr;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	if (Requested == KWaterNoMaterialInstance)
	{
		MAHO_LOG_INFO("Water", "material binding cleared: the native DirectDraw optics path is live");
		return;
	}

	if (!EnsureMaterialPipeline(Config.ColorFormat, Config.DepthFormat))
	{
		MAHO_LOG_WARN("Water",
			"material instance {:#x} did not resolve a WaterGerstner x ForwardTranslucent PSO (no Material "
			"plugin / no GPU half / a stale generation / a pruned permutation): the native optics path stays "
			"live",
			static_cast<unsigned long long>(Requested));
	}
	else
	{
		MAHO_LOG_INFO("Water",
			"material instance {:#x} bound: surface optics through {} x {} (WaterOptical, pure linear HDR)",
			static_cast<unsigned long long>(Requested), ToString(EVertexFactoryType::WaterGerstner),
			ToString(EMaterialPassType::ForwardTranslucent));
	}
}

bool FWaterModule::EnsureMaterialPipeline(ERHIFormat ColorFormat, ERHIFormat DepthFormat)
{
	if (!IsWaterMaterialInstanceIdBound(MaterialInstanceId))
	{
		return false;
	}

	// The probe comes FIRST so a hot-reloaded `Material.dll` (a DIFFERENT service object, with a brand new
	// ShaderMap) can never be shadowed by a PSO handle that belongs to the unloaded instance.
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady())
	{
		MaterialPipeline            = FRHIPipelineHandle{};
		MaterialPsoInstanceId       = KWaterNoMaterialInstance;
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
	MaterialPsoInstanceId = KWaterNoMaterialInstance;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;

	FMaterialInstanceHandle Handle{};
	Handle.Index      = WaterMaterialInstanceIndex(MaterialInstanceId);
	Handle.Generation = WaterMaterialInstanceGeneration(MaterialInstanceId);

	// `WaterGerstner` is one of the three vertex factories that may appear in the forward-translucent
	// queue (`SupportsForwardTranslucent`), and `ForwardTranslucent` is the ONLY pass it can ever produce:
	// a water surface is never rasterised into the VisBuffer.
	FMaterialPipelineTargetDesc Target{};
	Target.ColorFormat       = ColorFormat;
	Target.DepthFormat       = DepthFormat;
	Target.bDepthTest        = true;
	// Translucent: the water surface must NOT occlude the scene behind it in the colour pass.
	Target.bDepthWrite       = false;
	Target.CullMode          = ERHICullMode::None; // a wave trough seen from inside must not vanish
	Target.FrontFace         = ERHIFrontFace::CounterClockwise;
	Target.BlendMode         = ERHIBlendModeType::AlphaBlend;
	Target.PushConstantBytes = KMaterialPushConstantBytes;

	MaterialPipeline       = Material->GetOrFallbackGraphicsPipeline(Handle,
		EVertexFactoryType::WaterGerstner, EMaterialPassType::ForwardTranslucent, Target);
	MaterialPsoInstanceId  = MaterialInstanceId;
	MaterialPsoColorFormat = ColorFormat;
	MaterialPsoDepthFormat = DepthFormat;
	MaterialServiceAtResolution = Material;
	bMaterialPipelineLive  = MaterialPipeline.IsValid();
	Stats.bUsingMaterialPipeline = bMaterialPipelineLive;
	return bMaterialPipelineLive;
}

bool FWaterModule::CreateMaterialContractMesh(IRHI& Rhi)
{
	if (MaterialVertices.IsValid() && MaterialIndices.IsValid())
	{
		return true;
	}
	const std::uint32_t Resolution = (Config.MeshResolution > 0u) ? Config.MeshResolution : 1u;
	const std::uint32_t Side       = Resolution + 1u;

	std::vector<FWaterMaterialVertex> Vertices(static_cast<std::size_t>(Side) * Side);
	for (std::uint32_t J = 0; J < Side; ++J)
	{
		for (std::uint32_t I = 0; I < Side; ++I)
		{
			const float U = static_cast<float>(I) / static_cast<float>(Resolution);
			const float V = static_cast<float>(J) / static_cast<float>(Resolution);
			FWaterMaterialVertex& Vertex = Vertices[static_cast<std::size_t>(J) * Side + I];
			Vertex.Position[0] = U - 0.5f; // centred, so `Model` scale alone sizes the patch
			Vertex.Position[1] = 0.0f;
			Vertex.Position[2] = V - 0.5f;
			Vertex.Uv0[0]      = U;
			Vertex.Uv0[1]      = V;
		}
	}

	std::vector<std::uint32_t> Indices;
	Indices.reserve(static_cast<std::size_t>(Resolution) * Resolution * 6u);
	for (std::uint32_t J = 0; J < Resolution; ++J)
	{
		for (std::uint32_t I = 0; I < Resolution; ++I)
		{
			const std::uint32_t V00 = J * Side + I;
			const std::uint32_t V10 = V00 + 1u;
			const std::uint32_t V01 = V00 + Side;
			const std::uint32_t V11 = V01 + 1u;
			// Counter-clockwise seen from above (+Y), the water body's front face.
			Indices.push_back(V00);
			Indices.push_back(V01);
			Indices.push_back(V11);
			Indices.push_back(V00);
			Indices.push_back(V11);
			Indices.push_back(V10);
		}
	}

	FRHIBufferDesc VertexDesc{};
	VertexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FWaterMaterialVertex)) * Vertices.size();
	VertexDesc.Usage = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
	VertexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	VertexDesc.DebugName = "Water.MaterialPatch";
	MaterialVertices = Rhi.CreateBuffer(VertexDesc);

	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Indices.size();
	IndexDesc.Usage = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory = ERHIMemoryUsage::GpuOnly;
	IndexDesc.DebugName = "Water.MaterialPatchIndices";
	MaterialIndices = Rhi.CreateBuffer(IndexDesc);

	if (!MaterialVertices.IsValid() || !MaterialIndices.IsValid()
		|| !Rhi.UploadBuffer(MaterialVertices,
			std::as_bytes(std::span<const FWaterMaterialVertex>(Vertices.data(), Vertices.size())))
		|| !Rhi.UploadBuffer(MaterialIndices,
			std::as_bytes(std::span<const std::uint32_t>(Indices.data(), Indices.size()))))
	{
		MAHO_LOG_ERROR("Water", "the 64 B material patch could not be created / uploaded");
		return false;
	}
	MaterialIndexCount = static_cast<std::uint32_t>(Indices.size());
	return true;
}

bool FWaterModule::EnsureMaterialDrawResources(IRHI& Rhi)
{
	if (!CreateMaterialContractMesh(Rhi))
	{
		return false;
	}
	while (MaterialFrameBlocks.size() < KWaterMaterialFrameSlots)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FMaterialFrameConstants));
		BlockDesc.Usage     = ERHIBufferUsage::Uniform;
		BlockDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Water.MaterialFrameConstants";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Water", "the material UBO 0 ring could not be created");
			return false;
		}
		MaterialFrameBlocks.push_back(Block);
	}
	return true;
}

FMaterialFrameConstants FWaterModule::BuildMaterialFrameConstants(const FWaterDrawDesc& Desc,
	const IMaterialService& Material) const noexcept
{
	FMaterialFrameConstants Block;
	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	// `InvViewProj` is REAL here (water needs it for the reverse-Z reconstruction), so the material gets
	// the same inverse the native stage uses instead of a placeholder identity.
	Block.SetLight(Desc.ViewProj, Desc.InvViewProj, Desc.CameraPos, Desc.TimeSeconds, Sun,
		(Desc.SunIntensity > 0.0f) ? Desc.SunIntensity : 0.0f,
		FVec3{ 1.0f, 0.96f, 0.90f }, Config.ScatterColor, 0.0f, 0.0f, 0.35f, 0.5f,
		static_cast<float>(Desc.Extent.Width), static_cast<float>(Desc.Extent.Height), 1.0f);
	Block.Globals = Material.GetGlobalConstants();
	return Block;
}

FRHIBufferHandle FWaterModule::UploadMaterialFrameBlock(IRHI& Rhi,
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

bool FWaterModule::RecordMaterialWaterPass(IRHI& Rhi, IRHICommandList& List,
	const FWaterDrawDesc& Desc)
{
	IMaterialService* Material = ProbeMaterialService();
	if (Material == nullptr || !Material->IsGpuReady() || !MaterialPipeline.IsValid()
		|| !MaterialVertices.IsValid() || !MaterialIndices.IsValid() || MaterialIndexCount == 0u)
	{
		return false;
	}

	const FRHIBufferHandle ParamSsbo = Material->GetMaterialParamSSBO(Desc.MaterialFrameSlot);
	if (!ParamSsbo.IsValid())
	{
		return false;
	}
	const FRHIBufferHandle FrameBlock = UploadMaterialFrameBlock(Rhi,
		BuildMaterialFrameConstants(Desc, *Material));
	if (!FrameBlock.IsValid())
	{
		return false;
	}

	// The patch's placement is the WHOLE surface transform: the anchored / eye-snapped centre from the
	// native path, plus the world size and the water level. `Model` is the standard VF's only per-draw
	// channel, and this is exactly the information the native push block carries.
	const float CellSize = (Config.MeshWorldSize > 1.0f && Config.MeshResolution > 0u)
		? (Config.MeshWorldSize / static_cast<float>(Config.MeshResolution))
		: 1.0f;
	float CenterX = Desc.MeshCenterXZ.X;
	float CenterZ = Desc.MeshCenterXZ.Y;
	if (!Desc.bAnchorMeshToWorld)
	{
		CenterX = std::floor(Desc.CameraPos.X / CellSize) * CellSize;
		CenterZ = std::floor(Desc.CameraPos.Z / CellSize) * CellSize;
	}
	const FMat4 Model = FMat4::Translation(FVec3{ CenterX, Config.WaterLevelY, CenterZ })
		* FMat4::Scale(FVec3{ Config.MeshWorldSize, 1.0f, Config.MeshWorldSize });

	FWaterMaterialPush Push{};
	std::memcpy(Push.Model, Model.M, sizeof(Push.Model));
	Push.InstanceId = Material->GetInstanceIndex(FMaterialInstanceHandle{
		WaterMaterialInstanceIndex(MaterialInstanceId),
		WaterMaterialInstanceGeneration(MaterialInstanceId) });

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

	List.BeginRendering(Info);
	// `BindPipeline` / `PushConstants` reset the deferred Set 0 bindings, so the order is
	// Pipeline -> push constants -> descriptors -> draw.
	List.BindPipeline(MaterialPipeline);
	List.PushConstants(MaterialPipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);
	List.BindUniformBuffer(0, FrameBlock);
	List.BindStorageBuffer(0, ParamSsbo);
	if (!bBindless)
	{
		// A Desktop-tier material PSO declares the four reserved defaults in Set 0 slots 0..3. The scene
		// colour / depth pair reaches the material through the frame block and its own texture parameters,
		// never through a private slot of this plugin's.
		List.BindSampledTexture(0, Material->GetDefaultWhiteTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(1, Material->GetDefaultBlackTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(2, Material->GetDefaultNormalTexture(), ERHISamplerType::LinearRepeat);
		List.BindSampledTexture(3, Material->GetDefaultOrmTexture(), ERHISamplerType::LinearRepeat);
	}
	List.BindVertexBuffer(0, MaterialVertices);
	List.BindIndexBuffer(MaterialIndices, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);
	List.DrawIndexed(MaterialIndexCount);
	List.EndRendering();

	++Stats.MaterialPasses;
	++Stats.WaterPasses;
	Stats.DrawnVertices  = static_cast<std::uint32_t>(MaterialIndexCount);
	Stats.DrawnTriangles = MaterialIndexCount / 3u;
	return true;
}

void FWaterModule::ReleaseMaterialResources()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (MaterialVertices.IsValid())
		{
			Rhi.DestroyBuffer(MaterialVertices);
		}
		if (MaterialIndices.IsValid())
		{
			Rhi.DestroyBuffer(MaterialIndices);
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
	MaterialIndices  = FRHIBufferHandle{};
	MaterialIndexCount = 0;
	MaterialFrameBlocks.clear();
	MaterialFrameCursor = 0;

	// The PSO is `Material.dll`'s property: dropping the HANDLE is all this module may do, and it makes
	// the next pass re-resolve (a service-side cache hit, never a recompile).
	MaterialPipeline      = FRHIPipelineHandle{};
	MaterialPsoInstanceId = KWaterNoMaterialInstance;
	MaterialServiceAtResolution = nullptr;
	bMaterialPipelineLive = false;
	Stats.bUsingMaterialPipeline = false;
}

void FWaterModule::SetClusteredLightSources(FRHIBufferHandle LightGridBuffer,
	FRHIBufferHandle LightListBuffer, FVec4 GridParams)
{
	ClusteredLights.LightGrid  = LightGridBuffer;
	ClusteredLights.LightList  = LightListBuffer;
	ClusteredLights.GridParams = GridParams;
	if (ClusteredLights.IsValid())
	{
		MAHO_LOG_INFO("Water",
			"clustered light sources published ({:.0f}x{:.0f}x{:.0f} froxels, {:.0f} lights): the "
			"forward-translucent lighting pass can light this body from the opaque pass' froxel list",
			static_cast<double>(GridParams.X), static_cast<double>(GridParams.Y),
			static_cast<double>(GridParams.Z), static_cast<double>(GridParams.W));
	}
	else
	{
		MAHO_LOG_INFO("Water", "clustered light sources cleared: the pre-existing optics path is live");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W2C.5: the screen-space adaptive quadtree cut
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FWaterQuadTreeConfig FWaterModule::EffectiveQuadTreeConfig() const noexcept
{
	FWaterQuadTreeConfig Out = NormalizeWaterQuadTreeConfig(QuadTreeConfig);
	// The culling AABB is the BODY's property: the water level and the stack's own amplitude are folded in
	// here so a crest can never be culled away, whatever a caller set in `FWaterQuadTreeConfig`.
	Out.CullSurfaceY = Config.WaterLevelY;
	Out.CullAmplitude = (QuadTreeConfig.CullAmplitude > 0.0f) ? QuadTreeConfig.CullAmplitude : 2.0f;
	return Out;
}

void FWaterModule::SetQuadTreeConfig(const FWaterQuadTreeConfig& InConfig)
{
	QuadTreeConfig = NormalizeWaterQuadTreeConfig(InConfig);
	MAHO_LOG_INFO("Water",
		"quadtree configured: {:.0f} m root, depth {}, {}x{} quads per node, refine {:.1f} m, skirt {:.2f} m, "
		"view {:.0f} m, {} nodes max",
		static_cast<double>(QuadTreeConfig.WorldSize),
		static_cast<unsigned long long>(QuadTreeConfig.MaxDepth),
		static_cast<unsigned long long>(QuadTreeConfig.PatchesPerEdge),
		static_cast<unsigned long long>(QuadTreeConfig.PatchesPerEdge),
		static_cast<double>(QuadTreeConfig.NearRefineDistance),
		static_cast<double>(QuadTreeConfig.SkirtHeight),
		static_cast<double>(QuadTreeConfig.MaxViewDistance),
		static_cast<unsigned long long>(QuadTreeConfig.MaxNodes));
}

std::uint32_t FWaterModule::BuildWaterQuadTree(FVec3 CameraPos, std::span<const FVec4> FrustumPlanes,
	const FWaterQuadTreeConfig& InConfig, std::span<FWaterQuadTreeNode> OutNodes,
	FWaterQuadTreeBuildStats* OutStats)
{
	FWaterQuadTreeConfig Effective = NormalizeWaterQuadTreeConfig(InConfig);
	Effective.CullSurfaceY = Config.WaterLevelY;
	Effective.CullAmplitude = (QuadTreeConfig.CullAmplitude > 0.0f) ? QuadTreeConfig.CullAmplitude : 2.0f;

	++Stats.QuadTreeBuilds;
	const std::uint32_t Count = Maho::BuildWaterQuadTree(CameraPos, FrustumPlanes, Effective, OutNodes,
		OutStats);
	Stats.QuadTreeNodeCount = Count;
	return Count;
}

bool FWaterModule::EvaluateWaterQuadTreeVertex(const FWaterQuadTreeNode& Node, float LocalX,
	float LocalZ, float TimeSeconds, FVec3 CameraPos, FVec3& OutWorld) const
{
	return Maho::EvaluateWaterQuadTreeVertex(Node, LocalX, LocalZ, GetWaves(), Config.WaterLevelY,
		TimeSeconds, CameraPos, OutWorld);
}

bool FWaterModule::EnsureQuadTreeResources()
{
	if (bQuadTreeReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr || !Render->IsInitialized())
	{
		return false;
	}
	IRHI& Rhi = *RHI;

	// ── 1) The instanced node-table vertex stage (ONE compile; the four fragment variants follow) ─────
	std::vector<std::uint32_t> VertexSpirv;
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Water",
			"the quad-tree stages cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(WaterShaders::BuildQuadTreeVertexGlsl(),
			EShaderStageType::Vertex, "Water.QuadTreeVertex", VertexSpirv))
	{
		MAHO_LOG_ERROR("Water", "the quad-tree vertex stage failed to compile to SPIR-V");
		return false;
	}

	for (std::uint32_t Variant = 0; Variant < KWaterShaderVariants; ++Variant)
	{
		const bool bShoreSdf = (Variant & 1u) != 0u;
		const bool bSkyCube  = (Variant & 2u) != 0u;

		std::vector<std::uint32_t> FragmentSpirv;
		if (!ShaderLib->AcquireGlslStage(WaterShaders::BuildFragmentGlsl(bShoreSdf, bSkyCube),
				EShaderStageType::Fragment, WaterFragmentProgramName(Variant, true), FragmentSpirv))
		{
			MAHO_LOG_ERROR("Water", "quad-tree fragment variant {} failed to compile",
				static_cast<unsigned long long>(Variant));
			ReleaseQuadTreeResources();
			return false;
		}

		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv.data(), VertexSpirv.size());
		Desc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv.data(), FragmentSpirv.size());
		// Still no vertex input: the node's lattice is decoded from `gl_VertexIndex` and the node itself
		// comes out of the SSBO. The patch therefore costs zero bytes of vertex bandwidth here too.
		Desc.VertexBindings = std::span<const FRHIVertexBinding>();
		Desc.VertexAttributes = std::span<const FRHIVertexAttribute>();
		Desc.ColorFormat = Config.ColorFormat;
		Desc.DepthFormat = Config.DepthFormat;
		Desc.PushConstantBytes = WaterDetail::KWaterPassBlockBytes;
		Desc.UniformBindingCount = 1;                     // 0 = the water frame block
		Desc.SampledTextureBindingCount = 2u + (bShoreSdf ? 1u : 0u) + (bSkyCube ? 1u : 0u);
		// ONE Set 0 storage buffer: the node table at slot 0, i.e. `KWaterNodeTableBinding` (12).
		Desc.StorageBufferBindingCount = 1u;
		Desc.CullMode = ERHICullMode::None;
		Desc.DepthCompareOp = ERHICompareOp::Greater;     // Reverse-Z: near == 1.0, far == 0.0
		Desc.bDepthTest = true;
		Desc.bDepthWrite = true;
		Desc.DebugName = "Water.SurfaceQuadTree";
		QuadTreePipelines[Variant] = Rhi.CreateGraphicsPipeline(Desc);
		if (!QuadTreePipelines[Variant].IsValid())
		{
			MAHO_LOG_ERROR("Water", "quad-tree pipeline variant {} could not be created",
				static_cast<unsigned long long>(Variant));
			ReleaseQuadTreeResources();
			return false;
		}
	}

	bQuadTreeReady = true;
	return true;
}

bool FWaterModule::EnsureQuadTreeNodeBlocks(std::size_t RequiredNodes)
{
	if (RHI == nullptr)
	{
		return false;
	}
	const std::size_t Nodes = (RequiredNodes == 0u) ? 1u : RequiredNodes;
	if (!QuadTreeNodeBlocks.empty() && QuadTreeNodeCapacity >= Nodes)
	{
		return true;
	}
	// ONLY the ring is rebuilt: the pipelines are a device-lifetime object and must survive a capacity
	// change, or a re-configured cut would silently lose the quad-tree path.
	ReleaseQuadTreeNodeBlocks();

	IRHI& Rhi = *RHI;
	const std::uint64_t Bytes = static_cast<std::uint64_t>(Nodes) * KWaterQuadTreeNodeBytes;
	for (std::size_t Slot = 0; Slot < KWaterFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = Bytes;
		// `Storage` because the vertex stage reads it as an SSBO; `CpuToGpu` so a pass is a plain memcpy
		// into persistently mapped memory (no blocking upload, no staging copy).
		BlockDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		BlockDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Water.QuadTreeNodeTable";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Water", "the quad-tree node ring could not be created ({} nodes)", 
				static_cast<unsigned long long>(Nodes));
			ReleaseQuadTreeNodeBlocks();
			return false;
		}
		QuadTreeNodeBlocks.push_back(Block);
	}
	QuadTreeNodeCapacity = Nodes;
	QuadTreeNodeCursor = 0;
	return true;
}

void FWaterModule::ReleaseQuadTreeNodeBlocks()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIBufferHandle& Block : QuadTreeNodeBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
	}
	QuadTreeNodeBlocks.clear();
	QuadTreeNodeCursor   = 0;
	QuadTreeNodeCapacity = 0;
}

void FWaterModule::ReleaseQuadTreeResources()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIPipelineHandle& Pipeline : QuadTreePipelines)
		{
			if (Pipeline.IsValid())
			{
				Rhi.DestroyPipeline(Pipeline);
			}
			Pipeline = FRHIPipelineHandle{};
		}
	}
	ReleaseQuadTreeNodeBlocks();
	// The scratch keeps its CAPACITY (a re-`Initialize` re-uses it) but never its stale nodes.
	QuadTreeScratch.clear();
	bQuadTreeReady = false;
}

bool FWaterModule::RecordQuadTreeWaterPass(IRHI& Rhi, IRHICommandList& List,
	const FWaterDrawDesc& Desc)
{
	const bool bShoreSdf = Desc.ShoreDistanceSdf.IsValid();
	const bool bSkyCube  = Desc.SkyReflectionCube.IsValid();
	const std::size_t Variant = WaterVariantOf(bShoreSdf, bSkyCube);
	const FRHIPipelineHandle Pipeline = QuadTreePipelines[Variant];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	const FWaterQuadTreeConfig Cut = EffectiveQuadTreeConfig();
	if (!EnsureQuadTreeNodeBlocks(Cut.MaxNodes))
	{
		return false;
	}

	// ── 1) The deterministic cut (the same CPU code a cook / test grades) ─────────────────────────
	if (QuadTreeScratch.size() < Cut.MaxNodes)
	{
		QuadTreeScratch.resize(Cut.MaxNodes);
	}
	std::array<FVec4, KWaterQuadTreeFrustumPlaneCount> Planes{};
	WaterExtractFrustumPlanes(Desc.ViewProj, std::span<FVec4>(Planes.data(), Planes.size()));

	FWaterQuadTreeBuildStats BuildStats{};
	const std::uint32_t NodeCount = BuildWaterQuadTree(Desc.CameraPos,
		std::span<const FVec4>(Planes.data(), Planes.size()), Cut,
		std::span<FWaterQuadTreeNode>(QuadTreeScratch.data(), Cut.MaxNodes), &BuildStats);

	// ── 2) The node ring slot (`CpuToGpu`: a memcpy, never a blocking upload) ─────────────────────
	const std::size_t Slot = QuadTreeNodeCursor % QuadTreeNodeBlocks.size();
	++QuadTreeNodeCursor;
	const FRHIBufferHandle NodeBlock = QuadTreeNodeBlocks[Slot];
	if (NodeCount > 0u
		&& !Rhi.UploadBuffer(NodeBlock,
			std::as_bytes(std::span<const FWaterQuadTreeNode>(QuadTreeScratch.data(), NodeCount))))
	{
		return false;
	}

	// ── 3) The frame block, exactly as the fixed patch uploads it ─────────────────────────────────
	FWaterGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	FWaterPassPush Push{};
	Push.MeshResolution = static_cast<float>(Cut.PatchesPerEdge);
	Push.MeshWorldSize  = Cut.WorldSize;
	// The cut already carries every node's world rectangle, so the patch centre is informational here; it
	// still names the eye so a debug view can draw it.
	Push.MeshCenterX = Desc.CameraPos.X;
	Push.MeshCenterZ = Desc.CameraPos.Z;

	// ── 4) Record ────────────────────────────────────────────────────────────────────────────────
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
	// `KWaterBinding` is the generated `binding = 0` of the frame block; the node table's slot is
	// `WaterShaders::KWaterNodeTableSlot`, i.e. exactly the Set 0 storage slot its generated
	// `binding = 12` (`KWaterNodeTableBinding`) is derived from.
	List.BindUniformBuffer(WaterDetail::KWaterBinding, Block);
	List.BindStorageBuffer(WaterShaders::KWaterNodeTableSlot, NodeBlock);

	List.BindSampledTexture(0, Desc.SceneColorTexture, ERHISamplerType::LinearClamp);
	// `NearestClamp` for the same reason as the fixed patch: bilinear taps across a silhouette would invent
	// a seabed position that exists nowhere.
	List.BindSampledTexture(1, Desc.SceneDepthTexture, ERHISamplerType::NearestClamp);
	std::uint32_t TextureSlot = 2;
	if (bShoreSdf)
	{
		List.BindSampledTexture(TextureSlot, Desc.ShoreDistanceSdf, ERHISamplerType::LinearClamp);
		++TextureSlot;
	}
	if (bSkyCube)
	{
		List.BindSampledTexture(TextureSlot, Desc.SkyReflectionCube, ERHISamplerType::LinearClamp);
	}

	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);
	List.PushConstants(Pipeline, 0u, WaterDetail::KWaterPassBlockBytes, &Push);

	// ONE instanced draw for the whole cut: `gl_InstanceIndex` selects the node out of the SSBO and the
	// vertex stage decodes that node's lattice + its four skirt strips from `gl_VertexIndex`.
	const std::uint32_t VerticesPerNode = WaterQuadTreeVertexCount(Cut);
	List.Draw(VerticesPerNode, NodeCount);
	List.EndRendering();

	++Stats.WaterPasses;
	++Stats.QuadTreePasses;
	Stats.DrawnVertices  = VerticesPerNode * NodeCount;
	Stats.DrawnTriangles = (VerticesPerNode / 3u) * NodeCount;
	if (!bSkyCube)
	{
		// The caller installed no sky producer: the reflection is the neutral unit-radiance placeholder.
		++Stats.SkyPlaceholderPasses;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W2C.5: the shared water-info image
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::ConfigureWaterInfo(const FWaterInfoDesc& InDesc)
{
	ReleaseWaterInfoGpuResources();

	WaterInfoDesc = NormalizeWaterInfoDesc(InDesc);
	const std::size_t TexelCount =
		static_cast<std::size_t>(WaterInfoDesc.Resolution) * WaterInfoDesc.Resolution;
	if (WaterInfoTexels.size() != TexelCount)
	{
		WaterInfoTexels.assign(TexelCount, FWaterInfoSample{});
	}
	// A freshly (re)created image holds nothing, so the whole mirror is dirty until the next bake / upload
	// -- which also means a re-`ConfigureWaterInfo` never silently loses the previous bake's texels.
	WaterInfoDirtyRect = FWaterInfoRect{ 0u, 0u, WaterInfoDesc.Resolution, WaterInfoDesc.Resolution };

	if (RHI == nullptr || !bGpuReady)
	{
		// A cook / CLI process keeps the CPU mirror and never allocates an image -- by design.
		return true;
	}

	FRHITextureDesc Desc{};
	Desc.Width     = WaterInfoDesc.Resolution;
	Desc.Height    = WaterInfoDesc.Resolution;
	Desc.MipLevels = 1;
	Desc.Format    = KWaterInfoTextureFormat;
	// `Sampled` (the consumers fetch it), `TransferDst` (both upload paths write it) and `TransferSrc` (a
	// bake readback / an export). NOT `Storage`: `R16G16B16A16_SFloat` storage writes are an OPTIONAL Vulkan
	// feature, and a CPU bake never needs them -- so the Set 0 storage-image slots 20..23 stay free.
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| ERHITextureUsage::TransferSrc;
	Desc.DebugName = "Water.InfoTexture";
	WaterInfoTexture = RHI->CreateTexture(Desc);
	if (!WaterInfoTexture.IsValid())
	{
		MAHO_LOG_ERROR("Water", "the {}x{} water-info image could not be created",
			static_cast<unsigned long long>(WaterInfoDesc.Resolution),
			static_cast<unsigned long long>(WaterInfoDesc.Resolution));
		return false;
	}
	MAHO_LOG_INFO("Water",
		"water-info image configured: {}x{} RGBA16F over {:.0f} m at ({:.0f}, {:.0f}), depth clamp {:.1f} m",
		static_cast<unsigned long long>(WaterInfoDesc.Resolution),
		static_cast<unsigned long long>(WaterInfoDesc.Resolution),
		static_cast<double>(WaterInfoDesc.WorldSize),
		static_cast<double>(WaterInfoDesc.WorldOriginXZ.X),
		static_cast<double>(WaterInfoDesc.WorldOriginXZ.Y),
		static_cast<double>(WaterInfoDesc.MaxDepth));
	return true;
}

bool FWaterModule::BakeWaterInfoCpu(const FWaterInfoBakeDesc& Source, const FWaterInfoRect& Rect)
{
	if (WaterInfoTexels.empty())
	{
		return false;
	}
	const FWaterInfoRect BakeRect = Rect.IsEmpty()
		? FWaterInfoRect{ 0u, 0u, WaterInfoDesc.Resolution, WaterInfoDesc.Resolution }
		: NormalizeWaterInfoRect(Rect, WaterInfoDesc.Resolution);
	if (BakeRect.IsEmpty())
	{
		return false;
	}
	if (!Maho::BakeWaterInfoCpu(WaterInfoDesc, GetWaves(), Config.WaterLevelY, Source, BakeRect,
			std::span<FWaterInfoSample>(WaterInfoTexels.data(), WaterInfoTexels.size()),
			WaterInfoDesc.Resolution))
	{
		return false;
	}
	WaterInfoDirtyRect = UnionWaterInfoRect(WaterInfoDirtyRect, BakeRect);
	++Stats.WaterInfoBakes;
	return true;
}

void FWaterModule::PackWaterInfoRegion(const FWaterInfoRect& Rect, std::vector<std::byte>& OutBytes) const
{
	const std::uint32_t Resolution = (WaterInfoDesc.Resolution == 0u) ? 1u : WaterInfoDesc.Resolution;
	const FWaterInfoRect Packed = Rect.IsEmpty()
		? FWaterInfoRect{ 0u, 0u, Resolution, Resolution }
		: NormalizeWaterInfoRect(Rect, Resolution);
	const std::size_t Texels = static_cast<std::size_t>(Packed.Width) * Packed.Height;
	OutBytes.assign(Texels * KWaterInfoGpuTexelBytes, std::byte{ 0 });
	if (WaterInfoTexels.size() < static_cast<std::size_t>(Resolution) * Resolution)
	{
		return;
	}

	for (std::uint32_t Row = 0; Row < Packed.Height; ++Row)
	{
		const std::uint32_t TexelZ = Packed.OffsetZ + Row;
		for (std::uint32_t Column = 0; Column < Packed.Width; ++Column)
		{
			const std::uint32_t TexelX = Packed.OffsetX + Column;
			const FWaterInfoSample& Sample =
				WaterInfoTexels[static_cast<std::size_t>(TexelZ) * Resolution + TexelX];
			// `{height, depth, flowX, flowZ}` -> four binary16 halves, i.e. exactly the RGBA16F texel the
			// fragment stage's `WaterInfoFetch` reads back.
			const std::array<std::uint16_t, 4> Halves{ WaterEncodeHalf(Sample.SurfaceHeight),
				WaterEncodeHalf(Sample.TerrainDepth), WaterEncodeHalf(Sample.FlowX),
				WaterEncodeHalf(Sample.FlowZ) };
			const std::size_t Offset =
				(static_cast<std::size_t>(Row) * Packed.Width + Column) * KWaterInfoGpuTexelBytes;
			std::memcpy(OutBytes.data() + Offset, Halves.data(), KWaterInfoGpuTexelBytes);
		}
	}
}

bool FWaterModule::UploadWaterInfoTexture(bool bFullUpload)
{
	if (RHI == nullptr || !WaterInfoTexture.IsValid() || WaterInfoTexels.empty())
	{
		return false;
	}
	const FWaterInfoRect Full{ 0u, 0u, WaterInfoDesc.Resolution, WaterInfoDesc.Resolution };
	const FWaterInfoRect Region = (bFullUpload || WaterInfoDirtyRect.IsEmpty())
		? Full
		: NormalizeWaterInfoRect(WaterInfoDirtyRect, WaterInfoDesc.Resolution);
	if (Region.IsEmpty())
	{
		return false;
	}

	std::vector<std::byte> Bytes;
	PackWaterInfoRegion(Region, Bytes);
	if (Bytes.empty())
	{
		return false;
	}

	FRHITextureCopyRegion CopyRegion{};
	CopyRegion.MipLevel   = 0u;
	CopyRegion.DstOffset  = FRHIOffset3D{ static_cast<std::int32_t>(Region.OffsetX),
		 static_cast<std::int32_t>(Region.OffsetZ), 0 };
	CopyRegion.Extent     = FRHIExtent3D{ Region.Width, Region.Height, 1u };
	if (!RHI->UploadTexture(WaterInfoTexture, std::as_bytes(std::span<const std::byte>(Bytes.data(),
			Bytes.size())), CopyRegion, ERHITextureState::ShaderRead))
	{
		return false;
	}

	++Stats.WaterInfoUploads;
	if (Region.OffsetX == 0u && Region.OffsetZ == 0u && Region.Width == Full.Width
		&& Region.Height == Full.Height)
	{
		++Stats.WaterInfoFullUploads;
	}
	// The dirty set is cleared only when the upload really COVERED it: a partial push that leaves part of
	// the dirty rectangle unwritten must keep it marked, or the next update would silently lose texels.
	if (WaterInfoDirtyRect.IsEmpty()
		|| (Region.OffsetX <= WaterInfoDirtyRect.OffsetX && Region.OffsetZ <= WaterInfoDirtyRect.OffsetZ
			&& Region.OffsetX + Region.Width >= WaterInfoDirtyRect.OffsetX + WaterInfoDirtyRect.Width
			&& Region.OffsetZ + Region.Height >= WaterInfoDirtyRect.OffsetZ + WaterInfoDirtyRect.Height))
	{
		WaterInfoDirtyRect = FWaterInfoRect{};
	}
	return true;
}

bool FWaterModule::EnsureWaterInfoStaging(IRHI& Rhi)
{
	const std::size_t Needed = static_cast<std::size_t>(WaterInfoDesc.Resolution)
		* WaterInfoDesc.Resolution * KWaterInfoGpuTexelBytes;
	if (Needed == 0u)
	{
		return false;
	}
	if (!WaterInfoStaging.empty() && WaterInfoStagingBytes >= Needed)
	{
		return true;
	}
	// Re-splicing the ring must NOT touch the image: the very first frame-recorded upload reaches this
	// point with a live `WaterInfoTexture` that the caller is about to copy into.
	ReleaseWaterInfoStaging();

	for (std::size_t Slot = 0; Slot < KWaterFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc StagingDesc{};
		StagingDesc.SizeBytes = static_cast<std::uint64_t>(Needed);
		StagingDesc.Usage     = ERHIBufferUsage::TransferSrc;
		StagingDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		StagingDesc.DebugName = "Water.InfoStaging";
		const FRHIBufferHandle Staging = Rhi.CreateBuffer(StagingDesc);
		if (!Staging.IsValid())
		{
			MAHO_LOG_ERROR("Water", "the water-info staging ring could not be created ({} bytes)",
				static_cast<unsigned long long>(Needed));
			ReleaseWaterInfoGpuResources();
			return false;
		}
		WaterInfoStaging.push_back(Staging);
	}
	WaterInfoStagingBytes  = Needed;
	WaterInfoStagingCursor = 0;
	return true;
}

bool FWaterModule::RecordWaterInfoUpload(IRHI& Rhi, IRHICommandList& List, const FWaterInfoRect& Rect)
{
	if (!WaterInfoTexture.IsValid() || WaterInfoTexels.empty())
	{
		return false;
	}
	const FWaterInfoRect Region = Rect.IsEmpty()
		? NormalizeWaterInfoRect(WaterInfoDirtyRect, WaterInfoDesc.Resolution)
		: NormalizeWaterInfoRect(Rect, WaterInfoDesc.Resolution);
	if (Region.IsEmpty())
	{
		return false;
	}
	if (!EnsureWaterInfoStaging(Rhi))
	{
		return false;
	}

	const std::size_t Slot = WaterInfoStagingCursor % WaterInfoStaging.size();
	++WaterInfoStagingCursor;
	const FRHIBufferHandle Staging = WaterInfoStaging[Slot];

	std::vector<std::byte> Bytes;
	PackWaterInfoRegion(Region, Bytes);
	if (Bytes.empty()
		|| !Rhi.UploadBuffer(Staging, std::as_bytes(std::span<const std::byte>(Bytes.data(),
			Bytes.size()))))
	{
		return false;
	}

	FRHITextureCopyRegion CopyRegion{};
	CopyRegion.MipLevel  = 0u;
	CopyRegion.DstOffset = FRHIOffset3D{ static_cast<std::int32_t>(Region.OffsetX),
		static_cast<std::int32_t>(Region.OffsetZ), 0 };
	CopyRegion.Extent    = FRHIExtent3D{ Region.Width, Region.Height, 1u };

	// The explicit `ShaderRead -> TransferDst -> ShaderRead` bracket is what makes a PARTIAL upload
	// preserve every texel outside the rectangle (`IRHI::UploadTexture` legitimately discards the rest).
	List.TransitionTexture(WaterInfoTexture, ERHITextureState::ShaderRead, ERHITextureState::TransferDst);
	List.CopyBufferToTexture(Staging, WaterInfoTexture, CopyRegion, 0u);
	List.TransitionTexture(WaterInfoTexture, ERHITextureState::TransferDst, ERHITextureState::ShaderRead);

	++Stats.WaterInfoUploads;
	// A frame-recorded push covers exactly its own rectangle, so the dirty set is cleared only when that
	// rectangle contains all of it.
	if (Rect.IsEmpty() || WaterInfoDirtyRect.IsEmpty()
		|| (Region.OffsetX <= WaterInfoDirtyRect.OffsetX && Region.OffsetZ <= WaterInfoDirtyRect.OffsetZ
			&& Region.OffsetX + Region.Width >= WaterInfoDirtyRect.OffsetX + WaterInfoDirtyRect.Width
			&& Region.OffsetZ + Region.Height >= WaterInfoDirtyRect.OffsetZ + WaterInfoDirtyRect.Height))
	{
		WaterInfoDirtyRect = FWaterInfoRect{};
	}
	return true;
}

void FWaterModule::ReleaseWaterInfoStaging()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIBufferHandle& Staging : WaterInfoStaging)
		{
			if (Staging.IsValid())
			{
				Rhi.DestroyBuffer(Staging);
			}
		}
	}
	WaterInfoStaging.clear();
	WaterInfoStagingCursor = 0;
	WaterInfoStagingBytes  = 0;
}

void FWaterModule::ReleaseWaterInfoGpuResources()
{
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (WaterInfoTexture.IsValid())
		{
			Rhi.DestroyTexture(WaterInfoTexture);
		}
	}
	WaterInfoTexture = FRHITextureHandle{};
	ReleaseWaterInfoStaging();
}

FWaterInfoSample FWaterModule::SampleWaterInfoCpu(float WorldX, float WorldZ) const
{
	if (WaterInfoTexels.empty())
	{
		return FWaterInfoSample{};
	}
	++Stats.WaterInfoQueries;
	return SampleWaterInfoTexels(WaterInfoDesc,
		std::span<const FWaterInfoSample>(WaterInfoTexels.data(), WaterInfoTexels.size()),
		WaterInfoDesc.Resolution, WorldX, WorldZ);
}

std::uint32_t FWaterModule::CopyWaterInfoTexels(std::span<FWaterInfoSample> OutTexels) const
{
	const std::size_t Count = (std::min)(OutTexels.size(), WaterInfoTexels.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutTexels[Index] = WaterInfoTexels[Index];
	}
	return static_cast<std::uint32_t>(Count);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W2C.5: the underwater optics
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FWaterModule::SetUnderwaterConfig(const FWaterUnderwaterConfig& InConfig)
{
	UnderwaterConfig = NormalizeWaterUnderwaterConfig(InConfig);
	MAHO_LOG_INFO("Water",
		"underwater tuning: fog {:.3f}/m, caustic falloff {:.3f}/m, waterline band {:.2f} m, "
		"sun {:.3f}/10 m, threshold {:.3f} m",
		static_cast<double>(UnderwaterConfig.FogExtinction),
		static_cast<double>(UnderwaterConfig.CausticFalloff),
		static_cast<double>(UnderwaterConfig.WaterlineBandHeight),
		static_cast<double>(UnderwaterConfig.SunAttenuation),
		static_cast<double>(UnderwaterConfig.UnderwaterThreshold));
}

FWaterUnderwaterState FWaterModule::EvaluateUnderwaterState(FVec3 CameraPos, float TimeSeconds) const
{
	FWaterUnderwaterState State{};
	// Same wave stack, same level, same expression tree as the mesh and the buoyancy probe: a crest that
	// lifts the surface above the eye flips the state exactly when the pixel above the eye would show water.
	(void)Maho::EvaluateUnderwaterStateCpu(GetWaves(), Config.WaterLevelY, CameraPos, TimeSeconds,
		UnderwaterConfig, Config.AbsorptionRGB, State);
	++Stats.UnderwaterEvaluations;
	return State;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, every external texture arrives as a plain
// handle and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KWaterDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FWaterModule, "Water", KWaterDependencies)
