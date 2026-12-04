/// @file
/// @brief Anonymous `SurfaceCache.dll`: the CPU six-face card projector, the binary-buddy atlas, the
///        static G-Buffer capture / temporal Compute relighting split and the sky `TextureCube` + L2 SH
///        bake.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `BuildMeshCards` / `CaptureCardGBuffer` and every value
///     type they produce run in a CLI / cook process that has no `RHI` and no renderer, so the module's
///     `Startup` refuses nothing that does not exist and `Initialize` (the GPU half) is a separate,
///     explicit step the host performs once its device is up.
///   - **The GPU half is one `IRenderFeature` at `Setup`.** `SurfaceCache.Relight` is recorded before
///     every `Scene3D` pass, so a consumer that samples the radiance atlas this frame already sees the
///     slice this frame re-lit. The feature ALSO has an explicit entry point (`RelightCards`) into the
///     caller's own command list, which is what a host uses to drive the cache outside the frame graph;
///     both paths record the SAME `RecordRelightDispatch`, so they cannot drift.
///   - **Capture and relight are separate resources, not separate code paths.** `UploadCardGBuffer`
///     writes `Albedo / Normal / Depth` (geometry), `SurfaceCache.Relight` reads them and writes
///     `Radiance` (lighting). Rotating the sun therefore re-runs a few microseconds of compute instead
///     of a single draw — the whole point of the mechanism.
///   - **Uploads never synchronize.** A card's G-Buffer travels into a persistently mapped `CpuToGpu`
///     staging ring (a `memcpy`, which `IRHI` does not count) and then into the atlases through the
///     caller's command list (`CopyBufferToTexture`). No `WaitIdle`, no transient staging, and therefore
///     no `GetBlockingUploadCount()` movement anywhere on this path.
///   - **The radiance rect is zero-cleared when a card is captured**, which is what makes the temporal
///     blend well defined on its very first pass: "no history" is exactly "black", never an uninitialized
///     texel that the `mix()` would propagate as NaN.
#include "BuddyAtlasAllocator.h"
#include "MeshCardBuilder.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <SurfaceCache/ISurfaceCache.h>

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

/// @brief How many `CpuToGpu` staging slots the G-Buffer upload path owns.
///
/// A ring (not one buffer) because several cards may be captured into the same frame's command list:
/// the GPU reads the staging bytes at submit time, so a second upload that reused the same buffer would
/// overwrite the first one's payload before it was ever copied.
constexpr std::size_t KSurfaceCacheStagingSlots = 4;

/// @brief Byte alignment of every staging sub-region (`CopyBufferToTexture` needs texel alignment).
constexpr std::uint64_t KSurfaceCacheStagingAlign = 16;

/// @brief The relight dispatch covers `MaxCardResolution / 8` groups of `8 x 8` texels per card.
constexpr std::uint32_t KSurfaceCacheRelightGroupEdge = 8;

/// @brief The `SurfaceCache.Relight` compute kernel (`#version 450` + `KSurfaceCacheGlsl` + this body).
///
/// It reads the three STATIC atlases and writes the HDR one, one texel per invocation, one workgroup
/// slice per card (`gl_WorkGroupID.z` selects the card in the frame's window).
///
/// Lighting contract (the CPU oracle in the demo reproduces it exactly):
///   `Direct  = SunColorHdr * max(dot(N, L), 0)`
///   `Ambient = SkyAmbientColor * (0.5 + 0.5 * N.y)`
///   `Target  = Albedo * (Direct + Ambient) * (1 + BounceFactor)`
///   `Out     = mix(PrevRadiance, Target, clamp(TemporalHysteresis, 0, 1))`
/// where `N` is the NORMAL ATLAS texel (not the card normal), so a curved card keeps its shading detail.
constexpr const char* KSurfaceCacheRelightGlsl = R"glsl(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform SurfaceCacheLighting
{
  vec4 uSunDirection; // xyz = direction TOWARDS the sun, w unused
  vec4 uSunColorHdr;  // rgb = HDR sun radiance (intensity folded in), w unused
  vec4 uSkyAmbient;   // rgb = hemispheric sky ambient, w unused
  vec4 uParams;       // x = bounce, y = hysteresis, z = atlas size, w = depth tolerance
  vec4 uWindow;       // x = first card slot, y = slot count, z = frame, w = total slots
} uLight;

layout(set = 0, binding = 4) uniform sampler2D uAlbedoAtlas;
layout(set = 0, binding = 5) uniform sampler2D uNormalAtlas;
layout(set = 0, binding = 6) uniform sampler2D uDepthAtlas;
layout(set = 0, binding = 16, rgba16f) uniform image2D uRadianceAtlas;

void main()
{
  int CardSlot = int(uLight.uWindow.x) + int(gl_WorkGroupID.z);
  if (CardSlot >= int(uLight.uWindow.w)) { return; }
  SurfaceCacheCard Card = uSurfaceCacheCards[CardSlot];
  if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { return; }

  int   Edge  = int(Card.AtlasRect.z);
  ivec2 Local = ivec2(int(gl_GlobalInvocationID.x), int(gl_GlobalInvocationID.y));
  if (Local.x >= Edge || Local.y >= Edge) { return; }
  ivec2 Texel = ivec2(Card.AtlasRect.xy) + Local;

  vec4 Albedo = texelFetch(uAlbedoAtlas, Texel, 0);
  vec4 Normal = texelFetch(uNormalAtlas, Texel, 0);
  if (Normal.a <= 0.5)
  {
    // No surface covers this texel: an unlit card region stays black instead of inventing light.
    imageStore(uRadianceAtlas, Texel, vec4(0.0));
    return;
  }

  vec3  N     = normalize(Normal.xyz * 2.0 - 1.0);
  vec3  L     = normalize(uLight.uSunDirection.xyz);
  float NdotL = max(dot(N, L), 0.0);

  vec3 Direct  = uLight.uSunColorHdr.rgb * NdotL;
  vec3 Ambient = uLight.uSkyAmbient.rgb * (0.5 + 0.5 * N.y);
  vec3 Target  = Albedo.rgb * (Direct + Ambient) * (1.0 + uLight.uParams.x);

  // The previous radiance is read from the SAME texel this invocation owns: a read-modify-write with no
  // cross-invocation hazard, and the capture path zero-cleared it, so the first blend is exact.
  vec3 Previous = imageLoad(uRadianceAtlas, Texel).rgb;
  vec3 Blended  = mix(Previous, Target, clamp(uLight.uParams.y, 0.0, 1.0));
  imageStore(uRadianceAtlas, Texel, vec4(Blended, 1.0));
}
)glsl";

/// @brief The 80-byte uniform block `KSurfaceCacheRelightGlsl` declares (five `vec4` rows).
struct FSurfaceCacheRelightUniforms
{
	float SunDirection[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
	float SunColorHdr[4]  = { 0.0f, 0.0f, 0.0f, 0.0f };
	float SkyAmbient[4]   = { 0.0f, 0.0f, 0.0f, 0.0f };
	float Params[4]       = { 0.0f, 1.0f, 0.0f, 0.0f };
	float Window[4]       = { 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FSurfaceCacheRelightUniforms) == 80,
	"the relight uniform block is five vec4 rows: std140 pads a block to 16 bytes, 80 is already legal");

/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
[[nodiscard]] std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Value && Result < (1u << 30))
	{
		Result <<= 1u;
	}
	return Result;
}

/// @brief Rounds `Value` UP to the staging alignment.
[[nodiscard]] std::uint64_t AlignUp(std::uint64_t Value, std::uint64_t Alignment) noexcept
{
	if (Alignment == 0u)
	{
		return Value;
	}
	const std::uint64_t Remainder = Value % Alignment;
	return (Remainder == 0u) ? Value : (Value + Alignment - Remainder);
}

/// @brief Where each of a card's four captured images lives inside one staging slot.
struct FCardStagingLayout
{
	std::uint64_t AlbedoOffset       = 0;
	std::uint64_t NormalOffset       = 0;
	std::uint64_t DepthOffset        = 0;
	std::uint64_t RadianceZeroOffset = 0;
	std::uint64_t TotalBytes         = 0;
};

/// @brief The staging layout of ONE card at the configured maximum resolution.
[[nodiscard]] FCardStagingLayout MakeCardStagingLayout(std::uint32_t MaxResolution)
{
	const std::uint64_t Pixels = static_cast<std::uint64_t>(MaxResolution) * MaxResolution;
	FCardStagingLayout  Layout;
	Layout.AlbedoOffset       = 0;
	Layout.NormalOffset       = AlignUp(Pixels * 4u, KSurfaceCacheStagingAlign);
	Layout.DepthOffset        = AlignUp(Layout.NormalOffset + Pixels * 4u, KSurfaceCacheStagingAlign);
	Layout.RadianceZeroOffset = AlignUp(Layout.DepthOffset + Pixels, KSurfaceCacheStagingAlign);
	Layout.TotalBytes         = AlignUp(Layout.RadianceZeroOffset + Pixels * 8u, KSurfaceCacheStagingAlign);
	return Layout;
}

/// @brief The `ABI` size of one card record (`sizeof` is asserted by the public header).
constexpr std::uint64_t KCardRecordBytes = 96u;

/// @brief The byte size of one relight uniform block, rounded to a comfortable UBO alignment.
constexpr std::uint64_t KLightingBlockBytes = 128u;

class FSurfaceCacheModule;

/// @brief The render-feature adapter: the temporal relight lives in the `Setup` stage.
///
/// The stage is load-bearing rather than cosmetic: `Setup` runs before every `Scene3D` feature, so the
/// card slice this frame re-lit is already in the radiance atlas when a consumer pass samples it.
class FSurfaceCacheFeature final : public Maho::IRenderFeature
{
public:
	explicit FSurfaceCacheFeature(FSurfaceCacheModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "SurfaceCache.Relight"; }

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FSurfaceCacheModule& Owner;
};

/// @brief The anonymous `SurfaceCache` module: `IModule` lifecycle plus the whole service.
class FSurfaceCacheModule final
	: public Maho::IModule
	, public Maho::ISurfaceCacheService
{
public:
	FSurfaceCacheModule();
	~FSurfaceCacheModule() override;

	FSurfaceCacheModule(const FSurfaceCacheModule&)            = delete;
	FSurfaceCacheModule& operator=(const FSurfaceCacheModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ISurfaceCacheService: the CPU half ────────────────────────────────────────────────────
	[[nodiscard]] bool BuildMeshCards(const Maho::FMeshCardBuildDesc& Desc,
		std::vector<Maho::FMeshCardDesc>& OutCards) override;
	[[nodiscard]] bool CaptureCardGBuffer(const Maho::FMeshCardGBufferDesc& Desc,
		Maho::FMeshCardGBuffer& OutGBuffer) override;

	// ── ISurfaceCacheService: the GPU half ────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FSurfaceCacheConfig& Config) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	[[nodiscard]] bool RegisterObject(const Maho::FSurfaceCacheObjectDesc& Desc,
		Maho::FSurfaceCacheObject& OutObject) override;
	[[nodiscard]] bool UnregisterObject(std::uint32_t ObjectId) override;
	[[nodiscard]] bool UploadCardGBuffer(Maho::IRHI& RHI, const Maho::FSurfaceCacheObject& Object,
		std::uint32_t CardIndex, const Maho::FMeshCardGBuffer& GBuffer,
		Maho::IRHICommandList& List) override;
	[[nodiscard]] bool UploadObjectGBuffers(Maho::IRHI& RHI, const Maho::FSurfaceCacheObject& Object,
		std::span<const Maho::FMeshCardGBuffer> GBuffers, Maho::IRHICommandList& List) override;

	void SetLightingParams(const Maho::FSurfaceCacheLightingParams& Params) override
	{
		Lighting = Params;
	}
	[[nodiscard]] Maho::FSurfaceCacheLightingParams GetLightingParams() const noexcept override
	{
		return Lighting;
	}

	[[nodiscard]] std::uint32_t RelightCards(Maho::IRHI& RHI, Maho::IRHICommandList& List,
		std::uint32_t MaxCards) override;

	[[nodiscard]] bool BakeSkyCubeAndSH(const Maho::FSurfaceCacheSkyDesc& Desc, Maho::IRHI& RHI,
		Maho::IRHICommandList& List, Maho::FSkySh9& OutSh) override;

	[[nodiscard]] Maho::FRHITextureHandle GetAlbedoAtlas() const noexcept override
	{
		return AlbedoAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetNormalAtlas() const noexcept override
	{
		return NormalAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetDepthAtlas() const noexcept override
	{
		return DepthAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetRadianceAtlas() const noexcept override
	{
		return RadianceAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetSkyCube() const noexcept override
	{
		return SkyCube;
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetCardBuffer() const noexcept override
	{
		return CardBuffer;
	}
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheCardGpu>& GetCardRecords() const noexcept override
	{
		return CardRecords;
	}
	[[nodiscard]] Maho::FSurfaceCacheStats GetStats() const noexcept override
	{
		return Stats;
	}
	[[nodiscard]] Maho::FSurfaceCacheConfig GetConfig() const noexcept override
	{
		return Config;
	}
	[[nodiscard]] Maho::FSkySh9 GetSkySh() const noexcept override
	{
		return SkySh;
	}

	/// @brief The SAME teardown the feature performs; idempotent and safe to call at any time.
	void ReleaseGpuResources(Maho::IRHI& InRHI);

	/// @brief Records the `SurfaceCache.Relight` pass into the frame graph (the feature's callback).
	void SetupRelightPass(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FSurfaceCacheConfig& InConfig);

	/// @brief Creates (or re-creates) every atlas, buffer and pipeline the current `Config` needs.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the feature when one appears.
	void RebindOptionalServices();

	/// @brief Recomputes every counter the atlas / card set implies.
	void RefreshStats();

	/// @brief Copies the CPU card mirror into the GPU SSBO (a mapped memcpy, never counted).
	void UploadCardRecords();

	/// @brief The `SurfaceCache.Relight` window this frame should cover.
	[[nodiscard]] std::uint32_t PlanRelightWindow(std::uint32_t& OutFirst, std::uint32_t& OutCount,
		std::uint32_t MaxCards) noexcept;

	/// @brief Fills one lighting block, records the barrier, binds and dispatches.
	void RecordRelightDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle LightingBuffer,
		std::uint32_t First, std::uint32_t Count, std::uint64_t Frame);

	/// @brief Lazily creates the sky cube + its staging buffer.
	[[nodiscard]] bool EnsureSkyCube();

	/// @brief The `FRHITextureDesc` of the radiance atlas (needed to import it into the frame graph).
	[[nodiscard]] Maho::FRHITextureDesc MakeRadianceDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeAlbedoDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeNormalDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeDepthDesc() const noexcept;

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*          RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	Maho::FSurfaceCacheConfig Config{};
	bool                       bInitialized      = false;
	bool                       bFeatureRegistered = false;

	Maho::FRHITextureHandle AlbedoAtlas{};
	Maho::FRHITextureHandle NormalAtlas{};
	Maho::FRHITextureHandle DepthAtlas{};
	Maho::FRHITextureHandle RadianceAtlas{};
	Maho::FRHITextureHandle SkyCube{};

	Maho::FRHIBufferHandle              CardBuffer{};
	std::vector<Maho::FRHIBufferHandle> LightingBuffers;
	std::vector<Maho::FRHIBufferHandle> StagingBuffers;
	/// @brief The six-face sky staging buffer (created with the cube, released with it).
	Maho::FRHIBufferHandle              SkyStagingBuffer{};
	std::size_t                         StagingCursor   = 0;
	std::size_t                         LightingCursor  = 0;

	Maho::FRHIComputePipelineHandle RelightPipeline{};

	/// @brief Layout of ONE card's four staging regions inside a staging slot.
	FCardStagingLayout Staging;

	std::uint32_t                        NextObjectId = 1;
	std::uint64_t                        FrameCounter = 0;
	Maho::FSurfaceCacheLightingParams    Lighting{};
	Maho::FSurfaceCacheStats             Stats{};
	Maho::FSkySh9                        SkySh{};
	std::uint32_t                        RelightCursor = 0;
	bool                                 bCardRecordsDirty = false;

	/// @brief Honest layout tracking for the textures the CALLER's command list transitions.
	bool bAlbedoShaderRead     = false;
	bool bNormalShaderRead     = false;
	bool bDepthShaderRead      = false;
	bool bRadianceShaderRead   = false;
	bool bSkyCubeShaderRead    = false;

	std::vector<Maho::FSurfaceCacheCardGpu>          CardRecords;
	std::vector<Maho::FSurfaceCacheObject>           Objects;
	Maho::SurfaceCacheDetail::FCardAtlasAllocator    Allocator;

	FSurfaceCacheFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FSurfaceCacheFeature::FSurfaceCacheFeature(FSurfaceCacheModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FSurfaceCacheFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI)
{
	// The module owns every GPU object and creates them in `Initialize` (the caller decides the atlas
	// budget and the relight slice), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)RHI;
	return true;
}

void FSurfaceCacheFeature::ReleaseResources(Maho::IRHI& RHI)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in which
	// the atlases and the staging ring can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(RHI);
}

void FSurfaceCacheFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	Owner.SetupRelightPass(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FSurfaceCacheModule::FSurfaceCacheModule()
	: Feature(*this)
{
	CardRecords.assign(Maho::KSurfaceCacheMaxCards, Maho::FSurfaceCacheCardGpu{});
	Objects.reserve(Maho::KSurfaceCacheMaxCards);
	LightingBuffers.reserve(8);
	StagingBuffers.reserve(KSurfaceCacheStagingSlots);
}

FSurfaceCacheModule::~FSurfaceCacheModule() = default;

bool FSurfaceCacheModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetSurfaceCache() != nullptr)
	{
		MAHO_LOG_ERROR("SurfaceCache", "an ISurfaceCacheService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a CLI or cook process installs this DLL and drives the whole
	// CPU surface (`BuildMeshCards` / `CaptureCardGBuffer`) with no GPU at all.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::ISurfaceCacheService>(
			static_cast<Maho::ISurfaceCacheService*>(this)))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the ISurfaceCacheService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("SurfaceCache",
		"installed (6-face cards on the {}/{}/{}/{} resolution ladder; binary-buddy atlas; static G-Buffer "
		"+ temporal compute relight; octahedral probes with a {}-texel mirrored guard; sky TextureCube + "
		"9-coefficient L2 SH); relight feature {}",
		Maho::KSurfaceCardMinResolution, Maho::KSurfaceCardMinResolution * 2u,
		Maho::KSurfaceCardMinResolution * 4u, Maho::KSurfaceCardMaxResolution, Maho::KProbeGuardBorder,
		bFeatureRegistered ? "registered (Setup stage)" : "not registered (no renderer installed)");
	return true;
}

void FSurfaceCacheModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	// The relight feature is only registered when a renderer really exists (its `Setup` stage ordering is
	// meaningless without one, and a CLI process must stay install-clean).
	if (!bFeatureRegistered && Render != nullptr)
	{
		bFeatureRegistered = Render->RegisterFeature(&Feature);
		if (!bFeatureRegistered)
		{
			MAHO_LOG_ERROR("SurfaceCache", "RegisterFeature('{}') was rejected", Feature.GetName());
		}
	}
}

void FSurfaceCacheModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the hosted feature registration, then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (bFeatureRegistered)
	{
		if (Maho::IRenderService* RenderService = Maho::GetRenderService())
		{
			(void)RenderService->UnregisterFeature(&Feature);
		}
		bFeatureRegistered = false;
	}

	(void)Context.Services.Unregister<Maho::ISurfaceCacheService>(
		static_cast<Maho::ISurfaceCacheService*>(this));
	MAHO_LOG_INFO("SurfaceCache", "shut down (every atlas, cube and staging buffer released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSurfaceCacheModule::BuildMeshCards(const Maho::FMeshCardBuildDesc& Desc,
	std::vector<Maho::FMeshCardDesc>& OutCards)
{
	if (!Maho::SurfaceCacheDetail::FMeshCardBuilder::Build(Desc, OutCards))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the card projection was refused ({} positions / {} indices)",
			Desc.Positions.size(), Desc.Indices.size());
		return false;
	}
	MAHO_LOG_INFO("SurfaceCache", "projected '{}': {} card(s)",
		(Desc.DebugName != nullptr) ? Desc.DebugName : "mesh", OutCards.size());
	return true;
}

bool FSurfaceCacheModule::CaptureCardGBuffer(const Maho::FMeshCardGBufferDesc& Desc,
	Maho::FMeshCardGBuffer& OutGBuffer)
{
	if (!Maho::SurfaceCacheDetail::FMeshCardBuilder::Rasterize(Desc, OutGBuffer))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the G-Buffer capture was refused (direction {} at {}x{})",
			static_cast<std::uint32_t>(Desc.Card.Direction), Desc.Card.ResolutionX,
			Desc.Card.ResolutionY);
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FSurfaceCacheModule::NormalizeConfig(const Maho::FSurfaceCacheConfig& InConfig)
{
	Config = InConfig;
	// The atlas is a square, power-of-two image so the buddy split is a mask instead of a division.
	Config.AtlasSize = NextPowerOfTwo((std::max)(64u, (std::min)(InConfig.AtlasSize, 4096u)));
	Config.MinBlockSize = NextPowerOfTwo((std::max)(Maho::KSurfaceCardMinResolution,
		(std::min)(InConfig.MinBlockSize, Config.AtlasSize)));
	Config.MaxCards = (std::max)(1u, (std::min)(InConfig.MaxCards, Maho::KSurfaceCacheMaxCards));
	Config.MaxCardResolution = Maho::SurfaceCacheDetail::ClampResolutionCeiling(
		(std::max)(Maho::KSurfaceCardMinResolution,
			(std::min)(InConfig.MaxCardResolution, Maho::KSurfaceCardMaxResolution)));
	Config.MaxRelightCardsPerFrame = (std::max)(1u,
		(std::min)(InConfig.MaxRelightCardsPerFrame, Config.MaxCards));
	Config.DepthTolerance = (InConfig.DepthTolerance > 0.0f)
		? (std::min)(InConfig.DepthTolerance, 0.5f)
		: 0.02f;
	Config.SkyCubeSize = NextPowerOfTwo((std::max)(4u, (std::min)(InConfig.SkyCubeSize, 256u)));
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeAlbedoDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.Albedo";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeNormalDesc() const noexcept
{
	Maho::FRHITextureDesc Desc = MakeAlbedoDesc();
	Desc.DebugName             = "SurfaceCache.Normal";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeDepthDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	// `R8_UNorm` (not `R16_SFloat`) on purpose: it is a MANDATORY storage format on both device tracks,
	// and one byte of card-local depth is far finer than the gate it feeds.
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.Depth";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeRadianceDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.Radiance";
	return Desc;
}

bool FSurfaceCacheModule::EnsureGpuResources()
{
	if (RHI == nullptr)
	{
		return false;
	}

	if (!AlbedoAtlas.IsValid())
	{
		AlbedoAtlas = RHI->CreateTexture(MakeAlbedoDesc());
		if (!AlbedoAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the albedo atlas creation failed");
			return false;
		}
	}
	if (!NormalAtlas.IsValid())
	{
		NormalAtlas = RHI->CreateTexture(MakeNormalDesc());
		if (!NormalAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the normal atlas creation failed");
			return false;
		}
	}
	if (!DepthAtlas.IsValid())
	{
		DepthAtlas = RHI->CreateTexture(MakeDepthDesc());
		if (!DepthAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the depth atlas creation failed");
			return false;
		}
	}
	if (!RadianceAtlas.IsValid())
	{
		RadianceAtlas = RHI->CreateTexture(MakeRadianceDesc());
		if (!RadianceAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the HDR radiance atlas creation failed");
			return false;
		}
	}

	if (!CardBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(Config.MaxCards) * KCardRecordBytes;
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
		// PERSISTENTLY MAPPED: refreshing the card table is a `memcpy`, never a staged upload.
		Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "SurfaceCache.Cards";
		CardBuffer     = RHI->CreateBuffer(Desc);
		if (!CardBuffer.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the card SSBO creation failed");
			return false;
		}
	}

	if (LightingBuffers.empty())
	{
		// One block per ring position, at least EIGHT deep: the feature records one relight per frame (so
		// `FramesInFlight` would be enough), but a caller driving `RelightCards` directly may record
		// several passes into ONE command list with different lighting, and a shallow ring would let the
		// last upload overwrite what an earlier dispatch reads at submit time.
		std::size_t Slots = 8;
		if (Render != nullptr)
		{
			Slots = (std::min)((std::max)(Render->GetFramesInFlight(), std::size_t{ 8 }), std::size_t{ 16 });
		}
		for (std::size_t Slot = 0; Slot < Slots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KLightingBlockBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "SurfaceCache.Lighting";
			LightingBuffers.push_back(RHI->CreateBuffer(Desc));
			if (!LightingBuffers.back().IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "lighting block {} creation failed", Slot);
				return false;
			}
		}
	}

	if (StagingBuffers.empty())
	{
		Staging = MakeCardStagingLayout(Config.MaxCardResolution);
		for (std::size_t Slot = 0; Slot < KSurfaceCacheStagingSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = Staging.TotalBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "SurfaceCache.GBufferStaging";
			StagingBuffers.push_back(RHI->CreateBuffer(Desc));
			if (!StagingBuffers.back().IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "G-Buffer staging slot {} creation failed", Slot);
				return false;
			}
		}
		// The radiance clear region is written ONCE and never touched again: every card's capture can then
		// reuse the same zero bytes as the source of its `CopyBufferToTexture`.
		const std::uint64_t ZeroBytes = static_cast<std::uint64_t>(Config.MaxCardResolution)
			* Config.MaxCardResolution * 8u;
		std::vector<std::byte> Zeros(static_cast<std::size_t>(ZeroBytes), std::byte{ 0 });
		for (const Maho::FRHIBufferHandle& StagingBuffer : StagingBuffers)
		{
			(void)RHI->UploadBuffer(StagingBuffer, std::span<const std::byte>(Zeros), Staging.RadianceZeroOffset);
		}
	}
	return true;
}

bool FSurfaceCacheModule::Initialize(const Maho::FSurfaceCacheConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("SurfaceCache",
			"Initialize needs an IRHI and an IRenderService (the CPU surface needs neither)");
		return false;
	}

	NormalizeConfig(InConfig);
	Objects.clear();
	CardRecords.assign(Config.MaxCards, Maho::FSurfaceCacheCardGpu{});
	Allocator.Initialize(Config.AtlasSize, Config.MinBlockSize, Config.MaxCards);
	Stats = Maho::FSurfaceCacheStats{};
	Stats.MaxRelightCardsPerFrame = Config.MaxRelightCardsPerFrame;
	NextObjectId  = 1;
	FrameCounter  = 0;
	RelightCursor = 0;
	StagingCursor = 0;
	LightingCursor = 0;
	bAlbedoShaderRead   = false;
	bNormalShaderRead   = false;
	bDepthShaderRead    = false;
	bRadianceShaderRead = false;
	bSkyCubeShaderRead  = false;

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	// The relight kernel: the plugin's OWN GLSL plus the PUBLIC snippet, compiled through the renderer's
	// GLSL -> SPIR-V bridge (the plugin ships no shader compiler and no third-party header).
	const std::string Source = std::string("#version 450\n") + Maho::KSurfaceCacheGlsl
		+ KSurfaceCacheRelightGlsl;
	std::vector<std::uint32_t> Spirv;
	if (!Render->CompileGlslStageToSpirv(Source, Maho::EShaderStageType::Compute, Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.Relight kernel failed to compile");
		ReleaseGpuResources(*RHI);
		return false;
	}
	Maho::FRHIComputePipelineDesc PipelineDesc{};
	PipelineDesc.ComputeSpirv              = Spirv;
	PipelineDesc.PushConstantBytes         = 0;
	PipelineDesc.UniformBindingCount       = 1; // set 0 binding 0  = the lighting block
	PipelineDesc.SampledTextureBindingCount = 3; // set 0 bindings 4/5/6 = albedo / normal / depth
	PipelineDesc.StorageBufferBindingCount = 1; // set 0 binding 12    = the card table
	PipelineDesc.StorageImageBindingCount  = 1; // set 0 binding 16    = the HDR radiance atlas
	PipelineDesc.DebugName                 = "SurfaceCache.Relight";
	RelightPipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
	if (!RelightPipeline.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.Relight pipeline creation failed");
		ReleaseGpuResources(*RHI);
		return false;
	}

	UploadCardRecords();
	bInitialized = true;
	RefreshStats();
	MAHO_LOG_INFO("SurfaceCache",
		"GPU initialized: {}x{} atlas (leaf {}), 4 image(s), {} card slot(s), relight budget {} card(s)/frame",
		Config.AtlasSize, Config.AtlasSize, Config.MinBlockSize, Config.MaxCards,
		Config.MaxRelightCardsPerFrame);
	return true;
}

void FSurfaceCacheModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FSurfaceCacheModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FSurfaceCacheModule::ReleaseGpuResources(Maho::IRHI& InRHI)
{
	// IDEMPOTENT: every handle is checked, destroyed once and cleared, so the renderer's
	// `ReleaseResources` and this module's `Shutdown` can both call it in either order.
	if (AlbedoAtlas.IsValid())
	{
		InRHI.DestroyTexture(AlbedoAtlas);
	}
	AlbedoAtlas = {};
	if (NormalAtlas.IsValid())
	{
		InRHI.DestroyTexture(NormalAtlas);
	}
	NormalAtlas = {};
	if (DepthAtlas.IsValid())
	{
		InRHI.DestroyTexture(DepthAtlas);
	}
	DepthAtlas = {};
	if (RadianceAtlas.IsValid())
	{
		InRHI.DestroyTexture(RadianceAtlas);
	}
	RadianceAtlas = {};
	if (SkyCube.IsValid())
	{
		InRHI.DestroyTexture(SkyCube);
	}
	SkyCube = {};
	if (SkyStagingBuffer.IsValid())
	{
		InRHI.DestroyBuffer(SkyStagingBuffer);
	}
	SkyStagingBuffer = {};
	if (CardBuffer.IsValid())
	{
		InRHI.DestroyBuffer(CardBuffer);
	}
	CardBuffer = {};
	for (Maho::FRHIBufferHandle& LightingBuffer : LightingBuffers)
	{
		if (LightingBuffer.IsValid())
		{
			InRHI.DestroyBuffer(LightingBuffer);
		}
		LightingBuffer = {};
	}
	LightingBuffers.clear();
	for (Maho::FRHIBufferHandle& StagingBuffer : StagingBuffers)
	{
		if (StagingBuffer.IsValid())
		{
			InRHI.DestroyBuffer(StagingBuffer);
		}
		StagingBuffer = {};
	}
	StagingBuffers.clear();
	// The relight pipeline came out of the RENDERER's compute-PSO cache (`GetOrCreateComputePipeline`),
	// so it is NOT destroyed here: the renderer owns it and releases it in its own shutdown.
	RelightPipeline = {};

	Objects.clear();
	CardRecords.assign(Maho::KSurfaceCacheMaxCards, Maho::FSurfaceCacheCardGpu{});
	Allocator.Reset();
	Stats = Maho::FSurfaceCacheStats{};
	SkySh = Maho::FSkySh9{};
	RelightCursor       = 0;
	StagingCursor       = 0;
	LightingCursor      = 0;
	NextObjectId        = 1;
	FrameCounter        = 0;
	bCardRecordsDirty   = false;
	bAlbedoShaderRead   = false;
	bNormalShaderRead   = false;
	bDepthShaderRead    = false;
	bRadianceShaderRead = false;
	bSkyCubeShaderRead  = false;
	bInitialized        = false;
}

void FSurfaceCacheModule::RefreshStats()
{
	const Maho::FBinaryBuddyAtlasStats AtlasStats = Allocator.GetStats();
	Stats.ObjectCount             = static_cast<std::uint32_t>(Objects.size());
	Stats.LiveCards               = Allocator.GetLiveCount();
	Stats.AtlasAllocatedBlocks    = AtlasStats.AllocatedBlocks;
	Stats.AtlasFreeBlocks         = AtlasStats.FreeBlocks;
	Stats.AtlasLargestFreeBlock   = AtlasStats.LargestFreeBlock;
	Stats.AtlasFragmentationPercent = AtlasStats.FragmentationPercent;
	Stats.RelightCursor           = RelightCursor;
	Stats.MaxRelightCardsPerFrame = Config.MaxRelightCardsPerFrame;
}

void FSurfaceCacheModule::UploadCardRecords()
{
	if (!CardBuffer.IsValid())
	{
		return;
	}
	(void)RHI->UploadBuffer(CardBuffer,
		std::as_bytes(std::span<const Maho::FSurfaceCacheCardGpu>(CardRecords.data(),
			CardRecords.size())));
	bCardRecordsDirty = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Object registration + static G-Buffer capture
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSurfaceCacheModule::RegisterObject(const Maho::FSurfaceCacheObjectDesc& Desc,
	Maho::FSurfaceCacheObject& OutObject)
{
	OutObject = Maho::FSurfaceCacheObject{};
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("SurfaceCache", "RegisterObject before Initialize");
		return false;
	}
	if (Desc.Cards.empty())
	{
		MAHO_LOG_ERROR("SurfaceCache", "RegisterObject needs at least one card");
		return false;
	}
	if (Desc.Cards.size() > static_cast<std::size_t>(Config.MaxCards))
	{
		MAHO_LOG_ERROR("SurfaceCache", "an object of {} cards exceeds the {} slot budget",
			Desc.Cards.size(), Config.MaxCards);
		return false;
	}
	for (const Maho::FMeshCardDesc& Card : Desc.Cards)
	{
		if (!Card.IsValid() || Card.ResolutionX > Config.MaxCardResolution
			|| Card.ResolutionY > Config.MaxCardResolution)
		{
			MAHO_LOG_ERROR("SurfaceCache",
				"card {} is invalid or above the {} texel resolution ceiling",
				static_cast<std::uint32_t>(Card.Direction), Config.MaxCardResolution);
			return false;
		}
	}

	++FrameCounter;
	const std::uint32_t ObjectId = NextObjectId++;

	Maho::FSurfaceCacheObject Object;
	Object.ObjectId  = ObjectId;
	Object.Cards     = Desc.Cards;
	Object.BaseColor = Desc.BaseColor;
	Object.CardRects.resize(Desc.Cards.size());

	for (std::uint32_t CardIndex = 0; CardIndex < Desc.Cards.size(); ++CardIndex)
	{
		const Maho::FMeshCardDesc& Card = Desc.Cards[CardIndex];
		std::uint32_t              Slot = Maho::KSurfaceCacheInvalidIndex;
		Maho::FAtlasRect           Rect;
		bool                       bEvicted = false;
		Maho::SurfaceCacheDetail::FCardAtlasResidency Evicted;
		if (!Allocator.Acquire(ObjectId, CardIndex, Card.ResolutionX, FrameCounter,
				Desc.bAllowEviction, Slot, Rect, bEvicted, Evicted))
		{
			MAHO_LOG_ERROR("SurfaceCache",
				"the physical atlas cannot hold card {} of '{}' ({} texels)", CardIndex,
				(Desc.DebugName != nullptr) ? Desc.DebugName : "object", Card.ResolutionX);
			// Roll back: the object never became visible, so its blocks must not stay allocated.
			std::vector<std::uint32_t> Rollback;
			Allocator.ReleaseObject(ObjectId, Rollback);
			RefreshStats();
			return false;
		}
		if (bEvicted && Evicted.ObjectId != ObjectId
			&& Evicted.ObjectId != Maho::KSurfaceCacheInvalidIndex)
		{
			// The evicted card's GPU record now points at texels that belong to somebody else: clear it
			// FIRST so a frame in flight can never sample another object's surface.
			if (Evicted.SlotIndex != Maho::KSurfaceCacheInvalidIndex
				&& Evicted.SlotIndex < CardRecords.size())
			{
				CardRecords[Evicted.SlotIndex] = Maho::FSurfaceCacheCardGpu{};
			}
			for (Maho::FSurfaceCacheObject& Live : Objects)
			{
				if (Live.ObjectId == Evicted.ObjectId && Evicted.CardIndex < Live.Cards.size())
				{
					Live.CardRects[Evicted.CardIndex] = Maho::FAtlasRect{};
				}
			}
			MAHO_LOG_WARN("SurfaceCache", "evicted card {} of object {} to make room",
				Evicted.CardIndex, Evicted.ObjectId);
		}

		Object.CardRects[CardIndex] = Rect;
		const std::uint32_t Flags = static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid);
		CardRecords[Slot]         = Maho::MakeSurfaceCacheCardGpu(Card, Rect, ObjectId, Flags);
		bCardRecordsDirty         = true;
	}

	Objects.push_back(Object);
	UploadCardRecords();
	RefreshStats();
	OutObject = Object;
	MAHO_LOG_INFO("SurfaceCache", "registered object {} ('{}') with {} card(s), {} live card(s)",
		ObjectId, (Desc.DebugName != nullptr) ? Desc.DebugName : "object", Object.Cards.size(),
		Stats.LiveCards);
	return true;
}

bool FSurfaceCacheModule::UnregisterObject(std::uint32_t ObjectId)
{
	if (!bInitialized)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Objects.size(); ++Index)
	{
		if (Objects[Index].ObjectId != ObjectId)
		{
			continue;
		}
		std::vector<std::uint32_t> Released;
		Allocator.ReleaseObject(ObjectId, Released);
		for (const std::uint32_t Slot : Released)
		{
			CardRecords[Slot] = Maho::FSurfaceCacheCardGpu{};
		}
		Objects.erase(Objects.begin() + static_cast<std::ptrdiff_t>(Index));
		UploadCardRecords();
		RefreshStats();
		MAHO_LOG_INFO("SurfaceCache", "unregistered object {} ({} card slot(s) returned)", ObjectId,
			Released.size());
		return true;
	}
	return false;
}

bool FSurfaceCacheModule::UploadCardGBuffer(Maho::IRHI& Rhi, const Maho::FSurfaceCacheObject& Object,
	std::uint32_t CardIndex, const Maho::FMeshCardGBuffer& GBuffer, Maho::IRHICommandList& List)
{
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("SurfaceCache", "UploadCardGBuffer before Initialize");
		return false;
	}
	if (!AlbedoAtlas.IsValid() || !NormalAtlas.IsValid() || !DepthAtlas.IsValid()
		|| !RadianceAtlas.IsValid() || StagingBuffers.empty())
	{
		return false;
	}
	if (CardIndex >= Object.Cards.size() || CardIndex >= Object.CardRects.size())
	{
		MAHO_LOG_ERROR("SurfaceCache", "card index {} is out of range for object {}", CardIndex,
			Object.ObjectId);
		return false;
	}
	const std::uint32_t Slot = Allocator.FindSlot(Object.ObjectId, CardIndex);
	if (Slot == Maho::KSurfaceCacheInvalidIndex)
	{
		MAHO_LOG_ERROR("SurfaceCache", "object {} card {} has no atlas residency", Object.ObjectId,
			CardIndex);
		return false;
	}
	const Maho::FAtlasRect Rect = Object.CardRects[CardIndex];
	if (!Rect.IsValid() || !GBuffer.IsValid() || GBuffer.Width != Rect.Size
		|| GBuffer.Height != Rect.Size)
	{
		MAHO_LOG_ERROR("SurfaceCache",
			"the captured G-Buffer ({}x{}) does not match the card's atlas rect ({} texels)",
			GBuffer.Width, GBuffer.Height, Rect.Size);
		return false;
	}
	if (Rect.Size > Config.MaxCardResolution)
	{
		return false;
	}

	// ── 1) The staging memcpy: a `CpuToGpu` write, never a blocking upload ──────────────────────
	const std::size_t StagingSlot = StagingCursor % StagingBuffers.size();
	++StagingCursor;
	const Maho::FRHIBufferHandle StagingBuffer = StagingBuffers[StagingSlot];
	if (!StagingBuffer.IsValid())
	{
		return false;
	}
	const Maho::FRHITextureCopyRegion FullCard = [&Rect]()
	{
		Maho::FRHITextureCopyRegion Region{};
		Region.MipLevel       = 0;
		Region.BaseArrayLayer = 0;
		Region.LayerCount     = 1;
		Region.DstOffset      = Maho::FRHIOffset3D{ static_cast<std::int32_t>(Rect.X),
				 static_cast<std::int32_t>(Rect.Y), 0 };
		Region.Extent         = Maho::FRHIExtent3D{ Rect.Size, Rect.Size, 1 };
		return Region;
	}();

	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Albedo.data()),
				GBuffer.Albedo.size()),
			Staging.AlbedoOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the albedo staging write failed");
		return false;
	}
	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Normal.data()),
				GBuffer.Normal.size()),
			Staging.NormalOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the normal staging write failed");
		return false;
	}
	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Depth.data()),
				GBuffer.Depth.size()),
			Staging.DepthOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the depth staging write failed");
		return false;
	}

	// ── 2) Three frame-recorded copies into the card's atlas rect ───────────────────────────────
	const auto RecordCopy = [&](Maho::FRHITextureHandle Texture, bool& bShaderRead,
								std::uint64_t SourceOffset)
	{
		const Maho::ERHITextureState OldState = bShaderRead ? Maho::ERHITextureState::ShaderRead
															: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(Texture, OldState, Maho::ERHITextureState::TransferDst);
		List.CopyBufferToTexture(StagingBuffer, Texture, FullCard, SourceOffset);
		List.TransitionTexture(Texture, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);
		bShaderRead = true;
	};
	RecordCopy(AlbedoAtlas, bAlbedoShaderRead, Staging.AlbedoOffset);
	RecordCopy(NormalAtlas, bNormalShaderRead, Staging.NormalOffset);
	RecordCopy(DepthAtlas, bDepthShaderRead, Staging.DepthOffset);

	// ── 3) Zero-clear the card's HDR radiance rect: "no history" is black, never garbage ────────
	{
		const Maho::ERHITextureState OldState = bRadianceShaderRead
			? Maho::ERHITextureState::ShaderRead
			: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(RadianceAtlas, OldState, Maho::ERHITextureState::TransferDst);
		List.CopyBufferToTexture(StagingBuffer, RadianceAtlas, FullCard, Staging.RadianceZeroOffset);
		List.TransitionTexture(RadianceAtlas, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);
		bRadianceShaderRead = true;
	}

	CardRecords[Slot].Meta[3] |= static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded);
	bCardRecordsDirty = true;
	UploadCardRecords();

	++Stats.UploadBatches;
	Stats.UploadedCards += 1u;
	Stats.UploadBytes   += static_cast<std::uint64_t>(GBuffer.Albedo.size() + GBuffer.Normal.size()
		+ GBuffer.Depth.size() + static_cast<std::size_t>(Rect.Size) * Rect.Size * 8u);
	return true;
}

bool FSurfaceCacheModule::UploadObjectGBuffers(Maho::IRHI& Rhi, const Maho::FSurfaceCacheObject& Object,
	std::span<const Maho::FMeshCardGBuffer> GBuffers, Maho::IRHICommandList& List)
{
	if (GBuffers.size() != Object.Cards.size())
	{
		MAHO_LOG_ERROR("SurfaceCache", "UploadObjectGBuffers needs one G-Buffer per card ({} vs {})",
			GBuffers.size(), Object.Cards.size());
		return false;
	}
	bool bAllUploaded = true;
	for (std::uint32_t CardIndex = 0; CardIndex < GBuffers.size(); ++CardIndex)
	{
		bAllUploaded = UploadCardGBuffer(Rhi, Object, CardIndex, GBuffers[CardIndex], List)
			&& bAllUploaded;
	}
	return bAllUploaded;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The temporal compute relight
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FSurfaceCacheModule::PlanRelightWindow(std::uint32_t& OutFirst, std::uint32_t& OutCount,
	std::uint32_t MaxCards) noexcept
{
	OutFirst = 0;
	OutCount = 0;
	if (!bInitialized || !RelightPipeline.IsValid() || CardRecords.empty())
	{
		return 0;
	}
	std::uint32_t Budget = (MaxCards == 0u) ? Config.MaxRelightCardsPerFrame : MaxCards;
	Budget = (std::max)(1u, (std::min)(Budget, static_cast<std::uint32_t>(CardRecords.size())));
	OutFirst = RelightCursor % static_cast<std::uint32_t>(CardRecords.size());
	OutCount = (std::min)(Budget, static_cast<std::uint32_t>(CardRecords.size()));
	// A window that would run past the end of the table is clamped, not wrapped: `gl_WorkGroupID.z` is a
	// contiguous slice, and the cursor's modulo makes the NEXT call start at the table's head.
	if (OutFirst + OutCount > static_cast<std::uint32_t>(CardRecords.size()))
	{
		OutCount = static_cast<std::uint32_t>(CardRecords.size()) - OutFirst;
	}
	return OutCount;
}

void FSurfaceCacheModule::RecordRelightDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle LightingBuffer, std::uint32_t First, std::uint32_t Count,
	std::uint64_t Frame)
{
	if (!RelightPipeline.IsValid() || Count == 0u)
	{
		return;
	}
	// The uniform block for THIS dispatch (a mapped memcpy; the ring keeps frames in flight apart).
	Maho::FSurfaceCacheLightingParams Params = Lighting;
	const Maho::FVec3 Sun = Params.SunDirection.Normalized();
	FSurfaceCacheRelightUniforms Uniforms;
	Uniforms.SunDirection[0] = (Sun.LengthSq() > 0.0f) ? Sun.X : 0.0f;
	Uniforms.SunDirection[1] = (Sun.LengthSq() > 0.0f) ? Sun.Y : 1.0f;
	Uniforms.SunDirection[2] = (Sun.LengthSq() > 0.0f) ? Sun.Z : 0.0f;
	Uniforms.SunColorHdr[0]  = Params.SunColorHdr.X;
	Uniforms.SunColorHdr[1]  = Params.SunColorHdr.Y;
	Uniforms.SunColorHdr[2]  = Params.SunColorHdr.Z;
	Uniforms.SkyAmbient[0]   = Params.SkyAmbientColor.X;
	Uniforms.SkyAmbient[1]   = Params.SkyAmbientColor.Y;
	Uniforms.SkyAmbient[2]   = Params.SkyAmbientColor.Z;
	Uniforms.Params[0]       = (std::max)(0.0f, Params.BounceFactor);
	Uniforms.Params[1]       = (std::max)(0.0f, (std::min)(Params.TemporalHysteresis, 1.0f));
	Uniforms.Params[2]       = static_cast<float>(Config.AtlasSize);
	Uniforms.Params[3]       = Config.DepthTolerance;
	Uniforms.Window[0]       = static_cast<float>(First);
	Uniforms.Window[1]       = static_cast<float>(Count);
	Uniforms.Window[2]       = static_cast<float>(Frame);
	Uniforms.Window[3]       = static_cast<float>(CardRecords.size());
	(void)RHI->UploadBuffer(LightingBuffer,
		std::as_bytes(std::span<const FSurfaceCacheRelightUniforms>(&Uniforms, 1)));

	List.BindComputePipeline(RelightPipeline);
	List.BindUniformBuffer(0, LightingBuffer);
	List.BindSampledTexture(0, AlbedoAtlas, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(1, NormalAtlas, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2, DepthAtlas, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(0, CardBuffer);
	List.BindStorageTexture(0, RadianceAtlas);

	const std::uint32_t Groups =
		(Config.MaxCardResolution + KSurfaceCacheRelightGroupEdge - 1u) / KSurfaceCacheRelightGroupEdge;
	List.Dispatch(Groups, Groups, Count);
}

std::uint32_t FSurfaceCacheModule::RelightCards(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	std::uint32_t MaxCards)
{
	(void)Rhi;
	std::uint32_t First = 0;
	std::uint32_t Count = 0;
	if (PlanRelightWindow(First, Count, MaxCards) == 0u || LightingBuffers.empty())
	{
		return 0u;
	}
	++FrameCounter;
	if (bCardRecordsDirty)
	{
		UploadCardRecords();
	}
	const Maho::FRHIBufferHandle LightingBuffer =
		LightingBuffers[LightingCursor % LightingBuffers.size()];
	++LightingCursor;

	// The radiance atlas is the ONLY image this pass writes, and the caller's list is the authority on
	// its layout: read -> write -> read, so a frame in flight can never observe a GENERAL image while the
	// shader expects `TRANSFER_DST`/`SHADER_READ`.
	const Maho::ERHITextureState OldState = bRadianceShaderRead ? Maho::ERHITextureState::ShaderRead
															   : Maho::ERHITextureState::Undefined;
	List.TransitionTexture(RadianceAtlas, OldState, Maho::ERHITextureState::StorageWrite);
	RecordRelightDispatch(List, LightingBuffer, First, Count, FrameCounter);
	List.TransitionTexture(RadianceAtlas, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bRadianceShaderRead = true;

	std::uint32_t Live = 0;
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(CardRecords.size());
	for (std::uint32_t Slot = First; Slot < First + Count && Slot < SlotCount; ++Slot)
	{
		const std::uint32_t Flags = CardRecords[Slot].Meta[3];
		Live += ((Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)) != 0u
					&& (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded)) != 0u)
			? 1u
			: 0u;
		Allocator.Touch(Slot, FrameCounter);
	}
	RelightCursor = (First + Count) % static_cast<std::uint32_t>(CardRecords.size());
	++Stats.RelightPasses;
	Stats.RelitCards += Live;
	RefreshStats();
	return Live;
}

void FSurfaceCacheModule::SetupRelightPass(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized || !RelightPipeline.IsValid() || !RadianceAtlas.IsValid()
		|| !CardBuffer.IsValid() || LightingBuffers.empty())
	{
		return;
	}
	std::uint32_t First = 0;
	std::uint32_t Count = 0;
	if (PlanRelightWindow(First, Count, 0u) == 0u)
	{
		return;
	}
	++FrameCounter;

	const std::size_t SlotIndex = (std::min)(static_cast<std::size_t>(Adv.Slot),
		LightingBuffers.size() - 1u);
	const Maho::FRHIBufferHandle LightingBuffer = LightingBuffers[SlotIndex];

	// ── The frame's declarations are resolved BEFORE a single pass is recorded ───────────────────
	const Maho::FRHITextureHandle Albedo   = AlbedoAtlas;
	const Maho::FRHITextureHandle Normal   = NormalAtlas;
	const Maho::FRHITextureHandle Depth    = DepthAtlas;
	const Maho::FRHITextureHandle Radiance = RadianceAtlas;
	const Maho::FRHIBufferHandle  Cards    = CardBuffer;

	const Maho::FRDGTextureHandle AlbedoGraph = RDG.ImportExternalTexture("SurfaceCache.Albedo",
		Albedo, MakeAlbedoDesc(),
		bAlbedoShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle NormalGraph = RDG.ImportExternalTexture("SurfaceCache.Normal",
		Normal, MakeNormalDesc(),
		bNormalShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle DepthGraph = RDG.ImportExternalTexture("SurfaceCache.Depth", Depth,
		MakeDepthDesc(),
		bDepthShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle RadianceGraph = RDG.ImportExternalTexture("SurfaceCache.Radiance",
		Radiance, MakeRadianceDesc(),
		bRadianceShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined);

	Maho::FRHIBufferDesc CardDesc{};
	CardDesc.SizeBytes = static_cast<std::uint64_t>(Config.MaxCards) * KCardRecordBytes;
	CardDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	CardDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle CardGraph = RDG.ImportExternalBuffer("SurfaceCache.Cards", Cards,
		CardDesc, Maho::ERHIBufferState::ShaderRead);

	Maho::FRHIBufferDesc LightingDesc{};
	LightingDesc.SizeBytes = KLightingBlockBytes;
	LightingDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
	LightingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle LightingGraph = RDG.ImportExternalBuffer("SurfaceCache.Lighting",
		LightingBuffer, LightingDesc, Maho::ERHIBufferState::UniformRead);

	if (!RadianceGraph.IsValid() || !CardGraph.IsValid() || !LightingGraph.IsValid())
	{
		return;
	}

	if (bCardRecordsDirty)
	{
		UploadCardRecords();
	}

	const std::uint64_t Frame = FrameCounter;
	(void)RDG.AddPass("SurfaceCache.Relight",
		[AlbedoGraph, NormalGraph, DepthGraph, RadianceGraph, CardGraph, LightingGraph, LightingBuffer,
			First, Count, Frame, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			if (AlbedoGraph.IsValid())
			{
				Pass.ReadTexture(AlbedoGraph, Maho::ERHITextureState::ShaderRead);
			}
			if (NormalGraph.IsValid())
			{
				Pass.ReadTexture(NormalGraph, Maho::ERHITextureState::ShaderRead);
			}
			if (DepthGraph.IsValid())
			{
				Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			}
			Pass.ReadBuffer(CardGraph, Maho::ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(LightingGraph, Maho::ERHIBufferState::UniformRead);
			Pass.WriteTexture(RadianceGraph, Maho::ERHITextureState::StorageWrite);
			return [LightingBuffer, First, Count, Frame, this](const Maho::FRDGPassContext& Context)
			{
				RecordRelightDispatch(Context.CommandList, LightingBuffer, First, Count, Frame);
			};
		});

	// ── Publish: leave the radiance atlas in `ShaderRead` so the NEXT frame's import is telling the
	//    truth. The pass records no commands; it exists for its barrier and its write claim, which is
	//    what orders every consumer pass after the relight.
	(void)RDG.AddPass("SurfaceCache.Publish",
		[RadianceGraph](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.WriteTexture(RadianceGraph, Maho::ERHITextureState::ShaderRead);
			return [](const Maho::FRDGPassContext&) {};
		});

	std::uint32_t Live = 0;
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(CardRecords.size());
	for (std::uint32_t Slot = First; Slot < First + Count && Slot < SlotCount; ++Slot)
	{
		const std::uint32_t Flags = CardRecords[Slot].Meta[3];
		Live += ((Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)) != 0u
					&& (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded)) != 0u)
			? 1u
			: 0u;
		Allocator.Touch(Slot, FrameCounter);
	}
	RelightCursor = (First + Count) % static_cast<std::uint32_t>(CardRecords.size());
	++Stats.RelightPasses;
	Stats.RelitCards += Live;
	RefreshStats();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Sky cube + L2 SH
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSurfaceCacheModule::EnsureSkyCube()
{
	if (!Config.bEnableSkyCube || RHI == nullptr)
	{
		return false;
	}
	if (SkyCube.IsValid())
	{
		return true;
	}
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.SkyCubeSize;
	Desc.Height    = Config.SkyCubeSize;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.Dimension = Maho::ERHITextureDimension::TextureCube;
	Desc.DebugName = "SurfaceCache.SkyCube";
	SkyCube        = RHI->CreateTexture(Desc);
	if (!SkyCube.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the sky TextureCube creation failed");
		return false;
	}
	// The staging buffer lives as long as the cube. Creating one PER BAKE would leave a deferred-destroy
	// handle in flight at device shutdown, which is exactly the "1 leaked handle" this avoids.
	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = static_cast<std::uint64_t>(Config.SkyCubeSize) * Config.SkyCubeSize * 8u * 6u;
	StagingDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "SurfaceCache.SkyStaging";
	SkyStagingBuffer      = RHI->CreateBuffer(StagingDesc);
	if (!SkyStagingBuffer.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the sky staging buffer creation failed");
		RHI->DestroyTexture(SkyCube);
		SkyCube = {};
		return false;
	}
	bSkyCubeShaderRead = false;
	return true;
}

bool FSurfaceCacheModule::BakeSkyCubeAndSH(const Maho::FSurfaceCacheSkyDesc& Desc, Maho::IRHI& Rhi,
	Maho::IRHICommandList& List, Maho::FSkySh9& OutSh)
{
	OutSh = Maho::FSkySh9{};
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("SurfaceCache", "BakeSkyCubeAndSH before Initialize");
		return false;
	}
	if (!EnsureSkyCube())
	{
		return false;
	}
	const std::uint32_t Edge      = Config.SkyCubeSize;
	const std::uint64_t FaceBytes = static_cast<std::uint64_t>(Edge) * Edge * 8u;

	const Maho::FRHIBufferHandle StagingBuffer = SkyStagingBuffer;
	if (!StagingBuffer.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the sky staging buffer is missing");
		return false;
	}

	// ── The CPU bake: every face texel is the analytic radiance in that texel's direction ──────────
	std::vector<std::uint16_t> Half(static_cast<std::size_t>(Edge) * Edge * 4u * 6u, 0u);
	const auto                 ToHalf = [](float Value) -> std::uint16_t
	{
		// A minimal IEEE-754 binary16 conversion (deterministic, no dependency, no rounding surprises).
		std::uint32_t Bits = 0;
		std::memcpy(&Bits, &Value, sizeof(Bits));
		const std::uint32_t Sign     = (Bits >> 16u) & 0x8000u;
		std::int32_t        Exponent = static_cast<std::int32_t>((Bits >> 23u) & 0xFFu) - 127;
		std::uint32_t       Mantissa = Bits & 0x7FFFFFu;
		if (((Bits >> 23u) & 0xFFu) == 0xFFu)
		{
			return static_cast<std::uint16_t>(Sign | 0x7C00u | ((Mantissa != 0u) ? 0x200u : 0u));
		}
		Exponent += 15;
		if (Exponent >= 31)
		{
			return static_cast<std::uint16_t>(Sign | 0x7C00u); // overflow -> infinity
		}
		if (Exponent <= 0)
		{
			if (Exponent < -10)
			{
				return static_cast<std::uint16_t>(Sign);
			}
			Mantissa |= 0x800000u;
			const std::uint32_t Shift = static_cast<std::uint32_t>(14 - Exponent);
			std::uint32_t       Result = Mantissa >> Shift;
			const std::uint32_t Round  = (Mantissa >> (Shift - 1u)) & 1u;
			Result += Round;
			return static_cast<std::uint16_t>(Sign | Result);
		}
		std::uint32_t Result = Sign | (static_cast<std::uint32_t>(Exponent) << 10u)
			| (Mantissa >> 13u);
		const std::uint32_t Round = (Mantissa >> 12u) & 1u;
		Result += Round;
		return static_cast<std::uint16_t>(Result);
	};

	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		for (std::uint32_t Y = 0; Y < Edge; ++Y)
		{
			for (std::uint32_t X = 0; X < Edge; ++X)
			{
				const float U  = (static_cast<float>(X) + 0.5f) / static_cast<float>(Edge);
				const float V  = (static_cast<float>(Y) + 0.5f) / static_cast<float>(Edge);
				const Maho::FVec3 Direction = Maho::SkyCubeFaceDirection(Face, U, V);
				const Maho::FVec3 Color     = Maho::SkyDomeRadiance(Desc.Params, Direction);
				const std::size_t Base = (static_cast<std::size_t>(Face) * Edge * Edge
											 + static_cast<std::size_t>(Y) * Edge + X)
					* 4u;
				Half[Base + 0u] = ToHalf(Color.X);
				Half[Base + 1u] = ToHalf(Color.Y);
				Half[Base + 2u] = ToHalf(Color.Z);
				Half[Base + 3u] = ToHalf(1.0f);
			}
		}
	}
	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(Half.data()),
				Half.size() * sizeof(std::uint16_t)),
			0u))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the sky staging write failed");
		return false;
	}

	const Maho::ERHITextureState OldState = bSkyCubeShaderRead ? Maho::ERHITextureState::ShaderRead
															   : Maho::ERHITextureState::Undefined;
	List.TransitionTexture(SkyCube, OldState, Maho::ERHITextureState::TransferDst);
	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		Maho::FRHITextureCopyRegion Region{};
		Region.MipLevel       = 0;
		Region.BaseArrayLayer = Face;
		Region.LayerCount     = 1;
		// `{0,0,0}` == the whole face: the six faces are packed back to back in the staging buffer.
		Region.Extent         = Maho::FRHIExtent3D{ 0, 0, 0 };
		List.CopyBufferToTexture(StagingBuffer, SkyCube, Region, FaceBytes * Face);
	}
	List.TransitionTexture(SkyCube, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	bSkyCubeShaderRead = true;

	// ── The 9-coefficient L2 SH: a quadrature over the CUBE texels (`4 / (1+u^2+v^2)^{3/2}` solid
	//    angle), of the SUNLESS dome. The sun is the relight's analytic direct term; folding a delta
	//    light into the ambient integral would double-count it and bias every direction by its DC.
	double Accumulator[9][3] = {};
	const double CellDu = 2.0 / static_cast<double>(Edge);
	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		for (std::uint32_t Y = 0; Y < Edge; ++Y)
		{
			for (std::uint32_t X = 0; X < Edge; ++X)
			{
				const double U = (static_cast<double>(X) + 0.5) / static_cast<double>(Edge) * 2.0 - 1.0;
				const double V = (static_cast<double>(Y) + 0.5) / static_cast<double>(Edge) * 2.0 - 1.0;
				const double Denom   = 1.0 + U * U + V * V;
				// The exact solid angle of a cube-face texel: the face is `(1, s, t)`, so
				// `dOmega = ds dt / (1 + s^2 + t^2)^{3/2}` (the `n . r / r^2` Jacobian collapses to
				// exactly this). The six faces integrate to 4*pi, which is what makes the quadrature an
				// energy-correct integral rather than a weighted average.
				const double Solid   = 1.0 / (Denom * std::sqrt(Denom)) * CellDu * CellDu;
				const Maho::FVec3 Direction = Maho::SkyCubeFaceDirection(Face,
					static_cast<float>((static_cast<double>(X) + 0.5) / static_cast<double>(Edge)),
					static_cast<float>((static_cast<double>(Y) + 0.5) / static_cast<double>(Edge)));
				const Maho::FVec3 Color = Maho::SkyDomeGradient(Desc.Params, Direction);
				float             Basis[9];
				Maho::Sh9EvaluateBasis(Direction, Basis);
				for (int Index = 0; Index < 9; ++Index)
				{
					Accumulator[Index][0] += static_cast<double>(Color.X) * Basis[Index] * Solid;
					Accumulator[Index][1] += static_cast<double>(Color.Y) * Basis[Index] * Solid;
					Accumulator[Index][2] += static_cast<double>(Color.Z) * Basis[Index] * Solid;
				}
			}
		}
	}
	const float AmbientScale = (Desc.AmbientScale > 0.0f) ? Desc.AmbientScale : 1.0f;
	for (int Index = 0; Index < 9; ++Index)
	{
		for (int Channel = 0; Channel < 3; ++Channel)
		{
			OutSh.Coefficient[Index][Channel] =
				static_cast<float>(Accumulator[Index][Channel]) * AmbientScale;
		}
	}
	SkySh = OutSh;
	++Stats.SkyBakes;
	return true;
}

} // namespace

// No runtime dependency: the CPU surface is pure value plumbing and the GPU objects are created only
// when the host calls `Initialize`, so nothing here needs `RHI` / `Render` to be installed.
static constexpr const char* KSurfaceCacheDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FSurfaceCacheModule, "SurfaceCache", KSurfaceCacheDependencies)
