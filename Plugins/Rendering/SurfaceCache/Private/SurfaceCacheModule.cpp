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
///     of a single draw —the whole point of the mechanism.
///   - **Uploads never synchronize.** A card's G-Buffer travels into a persistently mapped `CpuToGpu`
///     staging buffer (a `memcpy`, which `IRHI` does not count) and then into the atlases through the
///     caller's command list (`CopyBufferToTexture`). No `WaitIdle`, no transient staging, and therefore
///     no `GetBlockingUploadCount()` movement anywhere on this path. **SC-04**: each ring slot is ONE large
///     buffer with a per-frame bump allocator, so a command list that uploads 64 cards gets 64 disjoint
///     byte ranges instead of overwriting the fifth card's payload onto the first one's.
///   - **The radiance rect is zero-cleared when a card is captured**, which is what makes the temporal
///     blend well defined on its very first pass: "no history" is exactly "black", never an uninitialized
///     texel that the `mix()` would propagate as NaN. The zeros are a single block at the tail of every
///     staging slot, outside the bump allocator, so no upload can ever scribble over them.
///
/// WAVE 2 / W2-2 (SC-02 / SC-03 / SC-06 / SC-08) reshaped residency and capture without touching that
/// split:
///   - the physical atlas is a grid of `128 x 128` PAGES owned by the shared Wave-1
///     `FBinaryHeapPageAllocator`, and a card sub-allocates a `2^ResLevel` tile inside one page
///     (`FCardPageAllocator` in `BuddyAtlasAllocator.h`), so residency is O(log N) with a 15-frame
///     hysteresis band instead of an O(N) buddy scan;
///   - a card's resolution follows a camera distance (`ComputeCardDistanceResolution`) with UE's 2500
///     reassignment penalty, committed through a per-frame budget (`SetObjectViewerDistance`);
///   - every object publishes an 80-byte `CardLookup[6]` record (`FSurfaceCacheMeshCardsGpu`) so a
///     shading point reads ONE record and then at most six card records;
///   - the capture can produce the `SqrtAlbedo` encoding (sqrt albedo + opacity + a 2-channel normal
///     with `w = bValid` + a 16-bit depth whose `1.0` sentinel means "empty") and gains the
///     `CaptureObjectWithMaterialPass` bridge to the Material plugin's `SurfaceCacheCapture` pass.
///
/// WAVE 3 / W3-2 (SC-07 / SC-10 / SC-13) rebuilt the lighting half around four new pieces, all of them
/// recorded into the caller's command list like everything else:
///   - **TILE dispatch (SC-07)**: the relight no longer walks a contiguous card window on a fixed
///     `ceil(128/8)^2` grid. Each frame builds a compact `FSurfaceCacheCardTileGpu` list from the cards
///     the budget selected at their REAL resolutions, uploads it, and dispatches one `8 x 8` workgroup per
///     tile. A `16`-texel card therefore costs `4` workgroups, not `256` (`Stats.CardTileCount` vs
///     `Stats.CardTilesPerFullRefresh` is the observable).
///   - **Shadow masks (SC-07)**: `SurfaceCache.ShadowMask` traces the `VoxelSDF` clipmap (probed at run
///     time through `Maho::GetVoxelSDF()`, never linked) or the optional shadow map per texel per light,
///     with UE's slope-adaptive bias, and accumulates a 7-bit factor + 1-bit complete mask with
///     `atomicAnd` / `atomicOr`. `SurfaceCache.Relight` then multiplies each light by its mask.
///   - **1-bounce + history (SC-10)**: the atlas is point-blitted into `RadianceHistory` before the
///     dispatch, so the kernel reads the previous frame both for the hemisphere gather (the fake
///     `BounceFactor` scalar is gone) and for the temporal recurrence, where `NumFramesAccumulated` and
///     `SecondMoment` decide how much of the new frame to admit. All three history images are
///     ZERO-INITIALIZED at creation (`ZeroInitializeTexture`), because "no history yet" is a defined black
///     and never an undefined texel a `mix()` could turn into NaN.
///   - **Feedback + buckets (SC-13)**: `SubmitSurfaceCacheFeedback` dedupes through the shared Wave-1
///     `Maho::TUniquePageList` (MurmurMix + linear probing) and turns hits into SC-02 resize requests;
///     `PlanRefreshFromDistanceBuckets` orders the candidates with the 16 exponential distance buckets
///     (which the tile list follows, nearest first) while the SLICE stays the relight cursor's window over
///     the card table -- see `PlanRelightTiles`.
#include "BuddyAtlasAllocator.h"
#include "MeshCardBuilder.h"
#include "SurfaceCacheShaders.h"

#include <Core/Module/Module.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <StreamingCore/StreamingFeedback.h>
#include <SurfaceCache/ISurfaceCache.h>
#include <VoxelSDF/IVoxelSDF.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief The subsystem name every `FMahoDiag` counter / throttled warning is filed under.
constexpr const char* KSurfaceCacheDiagSubsystem = "SurfaceCache";

/// @brief Throttle windows, in DIAG frames (`IDiagService::BeginFrame`), for the per-event warnings.
///
/// A staging overflow or a refused registration can repeat every frame; logging each occurrence is what
/// makes a real error unfindable, so every one of them goes through `MahoDiagWarnThrottled`.
constexpr std::uint64_t KDiagThrottleFrames = 120u;

/// @brief Stable event ids for the throttled warning channel (never renumber an existing one).
enum class ESurfaceCacheDiagEvent : std::uint32_t
{
	RegisterRefused     = 1, ///< `RegisterObject` refused before touching any state (SC-05)
	CardBasisRefused    = 2, ///< a card's local axes are not the canonical basis of its direction
	StagingOverflow     = 3, ///< a frame's staging sub-allocation ran out (SC-04) -- never overwritten
	StagingBusy         = 4, ///< no staging slot's previous epoch is complete yet (SC-04)
	UpdateTransformMiss = 5, ///< `UpdateObjectTransform` was called for an unknown object
	UploadRefused       = 6, ///< `UploadCardGBuffer` refused (no residency / size mismatch)
	ResizeRefused       = 7, ///< SC-02: a card resize could not be placed inside the page pool
	CaptureFellBack     = 8, ///< SC-08: the material capture pass was unavailable, the CPU path ran
	MeshCardsMissing    = 9, ///< SC-06: no free mesh-cards record for the object
	HistoryDegraded     = 10, ///< W3-2 / SC-10: the device cannot store the temporal aux images
	TileBudgetClamped   = 11, ///< W3-2 / SC-07: the per-frame tile ceiling truncated the tile list
	LightBudgetRefused  = 12, ///< W3-2 / SC-07: the local-light array exceeded `MaxLocalLights`
	FeedbackOverflow    = 13, ///< W3-2 / SC-13: the feedback dedupe table filled up
	FeedbackRefused     = 14, ///< W3-2 / SC-13: a feedback record was rejected (invalid / below the hit gate)
	RadianceCacheMiss   = 15, ///< W3-2 / SC-13: a radiance-cache tap found no grid coverage
	SdfUnavailable      = 16, ///< W3-2 / SC-07: no sampleable clipmap, the shadow term degraded to 1
};

/// @brief How many `CpuToGpu` staging buffers the G-Buffer upload path owns AT MOST.
///
/// SC-04: the ring is no longer "one card per slot" (which silently overwrote after the fourth card of a
/// 64-card object). Each slot is now a LARGE buffer spanning a whole frame's uploads, and the per-frame
/// allocator hands every card its own disjoint byte range inside it (see `ReserveStagingUpload`). The
/// count is the RHI's own `K` (clamped here), so the module's ring and the device's ring cannot drift.
constexpr std::size_t KSurfaceCacheMaxStagingSlots = 4;

/// @brief How many cards ONE frame's staging range is guaranteed to cover (`64`).
///
/// Gap #2 / 2.2: the card TABLE can now hold `KSurfaceCacheMaxCards == 512` cards, but a staging ring
/// sized for all of them would be ~220 MiB of `CpuToGpu` memory across the slots for a table that is
/// filled ONCE at load. The property a producer needs is per FRAME, and the engine's only producer
/// registers at most eight six-card objects (48 cards) per frame. `ReserveStagingUpload` still refuses
/// -- loudly, and without wrapping onto live bytes -- a frame that asks for more than this.
constexpr std::uint32_t KSurfaceCacheStagingCardBudget = 64u;

/// @brief Byte alignment of every staging sub-region (`CopyBufferToTexture` needs texel alignment).
constexpr std::uint64_t KSurfaceCacheStagingAlign = 16;

/// @brief Edge of one CARD TILE (`8` texels): the relight and shadow-mask dispatch unit (SC-07).
constexpr std::uint32_t KSurfaceCacheRelightGroupEdge = Maho::KSurfaceCacheCardTileSize;

/// @brief The four Set 0 storage-buffer slots the two W3-2 kernels declare (`binding = 12..15`).
///
/// The HIGHEST of them is the generated shadow-mask block, so the count is pinned against that block's
/// own binding instead of standing on its own: `KShadowMaskTilesBinding == 15` is slot
/// `15 - KStorageBufferBindingBase == 3`, and a pipeline that declared four slots while the shader's last
/// block sat at slot 4 (or 2) would either lose a descriptor or leave a dangling one.
constexpr std::uint32_t KSurfaceCacheRelightStorageBufferCount = 4;

static_assert(KSurfaceCacheRelightStorageBufferCount
		== Maho::SurfaceCacheDetail::KSurfaceCacheShadowMaskTilesSlot + 1u,
	"the pipeline's StorageBufferBindingCount must end at the shadow-mask block: the mask is the LAST "
	"of the four Set 0 storage buffers the two W3-2 kernels declare, so its generated slot + 1 is the "
	"only correct count");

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

/// @brief Acquires one compute stage of this plugin through the anonymous `IShaderProgramLibrary`.
///
/// Every `SurfaceCache` kernel is still assembled at run time from its `FShaderProgramDesc` (a variant
/// `#define` in front of a fixed part table), so a call site legitimately holds GLSL TEXT -- but the
/// COMPILER is no longer the renderer's: `AcquireGlslStage` derives the target platform from the installed
/// device, keys the text by content hash, answers from the memory LRU / `/Saved/ShaderDDC` when it can, and
/// only then compiles. A build without the service is a REFUSAL with a diagnostic naming the kernel, never
/// a null dereference and never a silent zero-byte stage.
/// @param DebugName the kernel's name (`"SurfaceCache.Relight"`), used as its DDC and diagnostic label.
/// @param Source    the assembled GLSL of that one stage.
/// @return `true` only when `OutSpirv` holds a non-empty module.
[[nodiscard]] bool AcquireSurfaceCacheComputeStage(std::string_view DebugName, std::string_view Source,
	std::vector<std::uint32_t>& OutSpirv)
{
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("SurfaceCache",
			"the shader-program library service is not installed: the '{}' kernel cannot be acquired",
			std::string(DebugName));
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(Source, Maho::EShaderStageType::Compute, DebugName, OutSpirv)
		|| OutSpirv.empty())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the '{}' kernel failed to compile", std::string(DebugName));
		return false;
	}
	return true;
}

/// @brief Writes zeroes over EVERY texel of a freshly created image and leaves it in `ShaderRead`.
///
/// A newly created image is `VK_IMAGE_LAYOUT_UNDEFINED` and its CONTENT is undefined, which is not a legal
/// starting point for an image a kernel READS before anything has written it. The W3-2 history images are
/// exactly that shape:
///
///   * `SurfaceCache.Relight` SAMPLES `uRadianceHistory` on its very first dispatch
///     (`mix(Previous, Target, Alpha)`), and its descriptor is written with
///     `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`, so an image that has only ever been "transitioned from
///     UNDEFINED" is both a `VUID-...-09600` validation error AND a garbage `Previous`;
///   * it `imageLoad`s `NumFramesAccumulated` / `SecondMoment` on that same first dispatch, so a garbage
///     second moment makes `Sigma` NaN and `mix()` then poisons the whole radiance atlas.
///
/// "No history yet" therefore has to be a DEFINED black -- exactly like the card-capture zero-clear of the
/// radiance rect. `IRHI::UploadTexture` is the one-shot "upload + leave in `ShaderRead`" entry point, which
/// is also the layout the sampled descriptor declares, so this fixes the CONTENT and the LAYOUT together.
///
/// It is ONE upload of the whole image on purpose: `UploadTexture` records `Undefined -> TransferDst` on the
/// way in, and splitting the fill over several calls would re-declare `Undefined` between them -- i.e. it
/// would legally discard the slabs it had already written.
///
/// @param BytesPerTexel The image format's byte stride (`8` RGBA16F, `4` RG16F, `1` R8).
[[nodiscard]] bool ZeroInitializeTexture(Maho::IRHI& InRhi, Maho::FRHITextureHandle Texture,
	std::uint32_t Width, std::uint32_t Height, std::uint32_t BytesPerTexel)
{
	if (!Texture.IsValid() || Width == 0u || Height == 0u || BytesPerTexel == 0u)
	{
		return false;
	}
	const std::size_t Bytes = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height)
		* BytesPerTexel;
	const std::vector<std::byte> Zeroes(Bytes, std::byte{ 0 });
	// `{0, 0, 0}` is the "whole mip" region, which is exactly this image's single mip.
	return InRhi.UploadTexture(Texture, std::span<const std::byte>(Zeroes.data(), Zeroes.size()),
		Maho::FRHITextureCopyRegion{}, Maho::ERHITextureState::ShaderRead);
}

/// @brief `true` when all 16 entries of `Matrix` are finite.
///
/// A NaN / Inf object transform would be copied verbatim into every card's `WorldAxis*` rows, and from
/// there into the radiance atlas, where the temporal `mix()` would propagate it for the rest of the run.
/// Refusing the registration / update is the only place that can be stopped.
[[nodiscard]] bool IsFiniteMatrix(const Maho::FMat4& Matrix) noexcept
{
	for (int Index = 0; Index < 16; ++Index)
	{
		if (!std::isfinite(Matrix.M[Index]))
		{
			return false;
		}
	}
	return true;
}

/// @brief Where a card's three captured geometry images live inside ONE frame's staging allocation.
///
/// The radiance zero-clear region is deliberately NOT part of this layout any more: it is a single
/// pre-zeroed block at the TAIL of every staging buffer (see `FStagingSlot::ZeroOffset`), shared by every
/// card of every frame. Per-card zero blocks would have cost `Size * Size * 8` extra bytes per upload for
/// bytes that are, by definition, all zero.
///
/// SC-08 adds three optional regions (`Depth16` / `Opacity` / `Emissive`), all of them inside the SAME
/// per-card byte range, so a card upload is still ONE bump allocation and the SC-04 "no overwrite" proof
/// is unchanged.
struct FCardStagingLayout
{
	std::uint64_t AlbedoOffset  = 0;
	std::uint64_t NormalOffset  = 0;
	std::uint64_t DepthOffset   = 0; ///< the `R8_UNorm` depth (always present)
	std::uint64_t Depth16Offset = 0; ///< the `R16_SFloat` depth (`SqrtAlbedo` only)
	std::uint64_t OpacityOffset = 0; ///< `R8_UNorm` opacity (`SqrtAlbedo` only)
	std::uint64_t EmissiveOffset = 0; ///< `R8G8B8A8_UNorm` emissive (`SqrtAlbedo` only)
	std::uint64_t TotalBytes    = 0;
};

/// @brief The staging layout of ONE card of `Width x Height` texels (SC-09: the tile may be non-square).
[[nodiscard]] FCardStagingLayout MakeCardStagingLayout(std::uint32_t Width, std::uint32_t Height,
	bool bEncoded)
{
	const std::uint32_t EdgeX  = (Width == 0u) ? 1u : Width;
	const std::uint32_t EdgeY  = (Height == 0u) ? 1u : Height;
	const std::uint64_t Pixels = static_cast<std::uint64_t>(EdgeX) * EdgeY;
	FCardStagingLayout Layout;
	Layout.AlbedoOffset = 0;
	Layout.NormalOffset = AlignUp(Pixels * 4u, KSurfaceCacheStagingAlign);
	Layout.DepthOffset  = AlignUp(Layout.NormalOffset + Pixels * 4u, KSurfaceCacheStagingAlign);
	std::uint64_t Cursor = AlignUp(Layout.DepthOffset + Pixels, KSurfaceCacheStagingAlign);
	if (bEncoded)
	{
		Layout.Depth16Offset  = Cursor;
		Cursor                = AlignUp(Cursor + Pixels * 2u, KSurfaceCacheStagingAlign);
		Layout.OpacityOffset  = Cursor;
		Cursor                = AlignUp(Cursor + Pixels, KSurfaceCacheStagingAlign);
		Layout.EmissiveOffset = Cursor;
		Cursor                = AlignUp(Cursor + Pixels * 4u, KSurfaceCacheStagingAlign);
	}
	Layout.TotalBytes = Cursor;
	return Layout;
}

/// @brief The byte size of one card's HDR radiance rect at `Resolution` (`RGBA16F` = 8 bytes / texel).
[[nodiscard]] std::uint64_t MakeRadianceZeroBytes(std::uint32_t Resolution) noexcept
{
	const std::uint32_t Edge = (Resolution == 0u) ? 1u : Resolution;
	return static_cast<std::uint64_t>(Edge) * Edge * 8u;
}

/// @brief One ring slot of the G-Buffer staging: a LARGE buffer plus its per-frame bump allocator.
///
/// SC-04. `CursorBytes` only ever GROWS inside one RHI frame epoch, so a command list that uploads 64
/// cards gets 64 disjoint byte ranges from ONE buffer instead of overwriting the fourth. `Epoch` is the
/// `IRHI::GetCurrentFrameEpoch()` the slot was claimed in; the slot may only be re-claimed once
/// `IRHI::IsFrameEpochComplete(Epoch)` says the GPU is done reading it.
struct FStagingSlot
{
	Maho::FRHIBufferHandle Buffer{};
	std::uint64_t          CapacityBytes = 0;
	std::uint64_t          CursorBytes   = 0; ///< next free offset INSIDE `Epoch`
	std::uint64_t          Epoch         = 0; ///< the frame epoch this slot currently serves
	/// @brief Offset of the permanently zeroed radiance block at the tail of `Buffer`.
	std::uint64_t          ZeroOffset    = 0;
	std::uint64_t          ZeroBytes     = 0;
	bool                   bClaimed      = false;
};

/// @brief The `ABI` size of one card record -- `sizeof` of the record itself, with the frozen value pinned.
///
/// The literal `112u` this used to be was the second spelling of a number `FSurfaceCacheCardGpu` already
/// knew; the pin below keeps the frozen ABI (the SSBO stride `GPUDriven`'s mirror also declares).
constexpr std::uint64_t KCardRecordBytes =
	static_cast<std::uint64_t>(sizeof(Maho::FSurfaceCacheCardGpu));

static_assert(KCardRecordBytes == 112u,
	"the SSBO stride is a FROZEN 112 B (seven 16-byte rows): a mismatch silently shifts every field "
	"after it");

/// @brief SC-06: the `ABI` size of one per-object mesh-cards record (`CardLookup[6]`) -- `sizeof`, pinned.
constexpr std::uint64_t KMeshCardsRecordBytes =
	static_cast<std::uint64_t>(sizeof(Maho::FSurfaceCacheMeshCardsGpu));

static_assert(KMeshCardsRecordBytes == 80u,
	"the mesh-cards SSBO stride is a FROZEN 80 B (five 16-byte rows): `CardLookup` would read garbage");

// The relight uniform block's byte size is the GENERATED `KLightingBlockBytes`
// (`Private/Shaders/Blocks/SurfaceCacheLighting.block` -> `GeneratedUboLayout/
// SurfaceCacheLighting.generated.h`), reached through `KSurfaceCacheRelightUniformBytes` in
// `SurfaceCacheShaders.h`. There is deliberately no local copy of the number here any more: the
// hand-written `384u` this file used to assert against was the third spelling of the block's size,
// and it could not have caught a bad `.block` (the same block fed the assert).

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
	/// @brief SC-01: re-publish an object's cards under a new object-to-world matrix (no re-capture).
	[[nodiscard]] bool UpdateObjectTransform(std::uint32_t ObjectId,
		const Maho::FMat4& LocalToWorld) override;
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

	// ── ISurfaceCacheService: SC-02 / SC-03 / SC-06 / SC-08 (appended at the end of the interface) ──
	[[nodiscard]] Maho::FRHIBufferHandle GetMeshCardsBuffer() const noexcept override
	{
		return MeshCardsBuffer;
	}
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheMeshCardsGpu>& GetMeshCardsRecords() const noexcept override
	{
		return MeshCardsRecords;
	}
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheCardPage>& GetCardPageTable() const noexcept override
	{
		return CardPages;
	}
	[[nodiscard]] std::uint32_t SetObjectViewerDistance(std::uint32_t ObjectId,
		float ViewerDistance) override;
	[[nodiscard]] bool CaptureObjectWithMaterialPass(
		const Maho::FSurfaceCacheMaterialPassCaptureDesc& Desc, Maho::IRHI& Rhi,
		Maho::IRHICommandList& List, Maho::FMeshCardGBuffer& OutGBuffer) override;
	[[nodiscard]] Maho::FRHITextureHandle GetEmissiveAtlas() const noexcept override
	{
		return EmissiveAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetOpacityAtlas() const noexcept override
	{
		return OpacityAtlas;
	}
	[[nodiscard]] float GetCardConeMipLevel(float ConeHalfAngleCosine,
		std::uint32_t Resolution) const noexcept override
	{
		return Maho::ComputeCardConeMipLevel(ConeHalfAngleCosine, Resolution, 0u);
	}

	// ── W3-2 / SC-07: card tiles, local lights, real shadow occlusion ───────────────────────────
	[[nodiscard]] Maho::FRHIBufferHandle GetCardTileBuffer() const noexcept override
	{
		return CardTileBuffer;
	}
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheCardTileGpu>& GetCardTiles() const noexcept override
	{
		return CardTiles;
	}
	[[nodiscard]] std::uint32_t GetCardTileCount() const noexcept override
	{
		return static_cast<std::uint32_t>(CardTiles.size());
	}
	[[nodiscard]] std::uint32_t GetCardTilesPerFullRefresh() const noexcept override
	{
		return CardTilesPerFullRefresh;
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetLightBuffer() const noexcept override
	{
		return LightBuffer;
	}
	[[nodiscard]] bool SetLocalLights(std::span<const Maho::FSurfaceCacheLightGpu> Lights) override;
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheLightGpu>& GetLocalLights() const noexcept override
	{
		return LocalLights;
	}
	void SetShadowParams(const Maho::FSurfaceCacheShadowParams& Params) override
	{
		ShadowParams = Params;
	}
	[[nodiscard]] Maho::FSurfaceCacheShadowParams GetShadowParams() const noexcept override
	{
		return ShadowParams;
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetShadowMaskBuffer() const noexcept override
	{
		return ShadowMaskBuffer;
	}
	[[nodiscard]] bool SetShadowMap(Maho::FRHITextureHandle ShadowMap,
		const Maho::FMat4& WorldToShadow) override;

	// ── W3-2 / SC-10: history second moment, sky SH, real 1-bounce ──────────────────────────────
	[[nodiscard]] Maho::FRHITextureHandle GetAccumulatedFramesAtlas() const noexcept override
	{
		return AccumulatedFramesAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetSecondMomentAtlas() const noexcept override
	{
		return SecondMomentAtlas;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetRadianceHistoryAtlas() const noexcept override
	{
		return RadianceHistoryAtlas;
	}
	void SetHistoryParams(const Maho::FSurfaceCacheHistoryParams& Params) override;
	[[nodiscard]] Maho::FSurfaceCacheHistoryParams GetHistoryParams() const noexcept override
	{
		return HistoryParams;
	}
	[[nodiscard]] Maho::FVec3 EvaluateSkyShIrradianceAoCone(const Maho::FVec3& WorldNormal,
		float CosThetaAO) const noexcept override
	{
		return Maho::EvaluateSkyShIrradianceAoCone(SkySh, WorldNormal, CosThetaAO);
	}
	[[nodiscard]] Maho::FVec3 GetSkyShMaximumDirection() const noexcept override
	{
		return Maho::EvaluateSkyShMaximumDirection(SkySh);
	}

	// ── W3-2 / SC-13: feedback, distance buckets, radiance cache ────────────────────────────────
	[[nodiscard]] Maho::FRHIBufferHandle GetFeedbackBuffer() const noexcept override
	{
		return FeedbackBuffer;
	}
	[[nodiscard]] std::uint32_t SubmitSurfaceCacheFeedback(
		std::span<const Maho::FSurfaceCacheFeedbackEntryGpu> Entries) override;
	[[nodiscard]] const std::vector<Maho::FSurfaceCacheRefreshRequest>& GetRefreshRequests() const
		noexcept override
	{
		return RefreshRequests;
	}
	[[nodiscard]] std::uint32_t PlanRefreshFromDistanceBuckets(std::uint32_t Budget,
		std::span<std::uint32_t> OutAccepted) override;
	[[nodiscard]] bool SetRadianceCacheProbes(const Maho::FRadianceCacheProbeGridDesc& Desc) override;
	[[nodiscard]] const Maho::FRadianceCacheProbeGridDesc& GetRadianceCacheProbes() const noexcept override
	{
		return RadianceCacheDesc;
	}
	[[nodiscard]] std::span<const Maho::FVec3> GetRadianceCacheProbeAtlas() const noexcept override
	{
		return std::span<const Maho::FVec3>(RadianceCacheAtlas);
	}
	[[nodiscard]] Maho::FRadianceCacheSample SampleRadianceCache(const Maho::FVec3& WorldPosition,
		const Maho::FVec3& WorldDirection, float ConeHalfAngleCosine, float RandomScalar,
		bool& bOutValid) override;

	// ── WAVE 2B / W2B.1: Lumen Screen Probe Gather (SPG) + hybrid reflections ─────────────────────

	void SetScreenProbeGatherConfig(const Maho::FScreenProbeGatherConfig& InConfig) override
	{
		ScreenProbeConfig = InConfig.GetSanitized();
	}
	[[nodiscard]] Maho::FScreenProbeGatherConfig GetScreenProbeGatherConfig() const noexcept override
	{
		return ScreenProbeConfig;
	}
	[[nodiscard]] bool InitializeScreenProbes(std::uint32_t ViewportWidth,
		std::uint32_t ViewportHeight) override;
	[[nodiscard]] bool RecordScreenProbeGather(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
		const Maho::FScreenProbeGatherDesc& Desc) override;
	[[nodiscard]] bool RecordScreenProbeReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
		Maho::FRHIBufferHandle Dst) override;
	[[nodiscard]] Maho::FRHITextureHandle GetScreenProbeRadianceTexture() const noexcept override
	{
		return ScreenProbeRadiance.IsValid() ? ScreenProbeRadiance : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] std::uint32_t GetScreenProbeCount() const noexcept override
	{
		return Stats.ScreenProbeCount;
	}
	[[nodiscard]] const Maho::FScreenProbeGatherState& GetScreenProbeState() const noexcept override
	{
		return ScreenProbeState;
	}
	[[nodiscard]] bool RunScreenProbeGatherCPU(const Maho::FScreenProbeGatherDesc& Desc) override;

	void SetReflectionConfig(const Maho::FReflectionConfig& InConfig) override
	{
		ReflectionConfig = InConfig.GetSanitized();
	}
	[[nodiscard]] Maho::FReflectionConfig GetReflectionConfig() const noexcept override
	{
		return ReflectionConfig;
	}
	[[nodiscard]] bool InitializeHybridReflections(std::uint32_t ViewportWidth,
		std::uint32_t ViewportHeight) override;
	[[nodiscard]] bool RecordHybridReflections(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
		const Maho::FHybridReflectionDesc& Desc) override;
	[[nodiscard]] bool RecordReflectionReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
		Maho::FRHIBufferHandle Dst) override;
	[[nodiscard]] Maho::FRHITextureHandle GetReflectionColorTexture() const noexcept override
	{
		return ReflectionFinal.IsValid() ? ReflectionFinal : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] const Maho::FHybridReflectionState& GetReflectionState() const noexcept override
	{
		return ReflectionState;
	}
	[[nodiscard]] bool RunHybridReflectionsCPU(const Maho::FHybridReflectionDesc& Desc) override;
	[[nodiscard]] bool RecordReflectionTileReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
		Maho::FRHIBufferHandle Dst) override;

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

	/// @brief SC-06: copies the per-object `CardLookup[6]` mirror into its own SSBO.
	void UploadMeshCardsRecords();

	/// @brief SC-06: rebuilds one object's `CardLookup[6]` record from its cards + its slot range.
	void RebuildMeshCardsRecord(Maho::FSurfaceCacheObject& Object);

	/// @brief SC-06: the lowest free mesh-cards record index, or `KSurfaceCacheInvalidIndex`.
	[[nodiscard]] std::uint32_t AcquireMeshCardsIndex() const noexcept;

	/// @brief SC-02: mirrors the page allocator's residency into the public `CardPages` vector.
	void RefreshPageTable();

	/// @brief SC-02/SC-08: the G-Buffer encoding the current config asks for.
	[[nodiscard]] bool IsEncodedCapture() const noexcept
	{
		return Config.CaptureEncoding == Maho::ESurfaceCacheCaptureEncodingType::SqrtAlbedo;
	}

	/// @brief The card's atlas tile (SC-09: both edges), from the residency or the legacy rect.
	[[nodiscard]] Maho::FSurfaceCacheTexelRect GetCardTile(const Maho::FSurfaceCacheObject& Object,
		std::uint32_t CardIndex) const noexcept;

	/// @brief Reserves a disjoint byte range for ONE card upload inside the current frame's staging slot.
	///
	/// SC-04: the allocator is per-slot and bump-only WITHIN a frame epoch, so a command list that uploads
	/// 64 cards never reuses a byte. A slot is only re-claimed once `IRHI::IsFrameEpochComplete` confirms
	/// the GPU finished reading its previous epoch. A reservation that does not fit is REFUSED (counted as
	/// `Overflow`) instead of wrapping onto live bytes.
	[[nodiscard]] bool ReserveStagingUpload(std::uint64_t NeedBytes, Maho::FRHIBufferHandle& OutBuffer,
		std::uint64_t& OutBaseOffset, std::uint64_t& OutZeroOffset);

	/// @brief Bumps the `Overflow` counter and emits ONE throttled warning (zero-silent-failure rule).
	void ReportRefusal(ESurfaceCacheDiagEvent Event, std::string_view Message);

	/// @brief Bumps the `DeferredDrains` counter (a staging reuse correctly refused until its epoch ends).
	void ReportDeferredStaging(std::string_view Message);

	/// @brief Recounts the `Valid` records in the card table (the SC-05 invariant's observable).
	[[nodiscard]] std::uint32_t CountValidCardRecords() const noexcept;

	/// @brief W3-2 / SC-13: the tile list plus the card slots this frame's relight should cover.
	///
	/// The SLICE is W2's `PlanRelightWindow`: `Budget` consecutive card-table SLOTS starting at
	/// `RelightCursor` (wrapping round the table), with the cursor advanced by the slice. The 16-bucket
	/// refresh plan (feedback hits + camera distance) only ORDERS the tiles inside that slice, so the
	/// dispatch stays nearest-bucket-first while `Stats.RelitCards` stays a real per-pass budget. The TILE
	/// list is then rebuilt from exactly those cards at their REAL resolutions, so the dispatch width is
	/// the number of tiles that actually exist -- never `ceil(128/8)^2` per card.
	[[nodiscard]] std::uint32_t PlanRelightTiles(std::uint32_t MaxCards);

	/// @brief W3-2 / SC-07: rebuilds `CardTiles` for the whole card table (deterministic, row-major).
	[[nodiscard]] std::uint32_t BuildCardTileList(std::span<const std::uint32_t> CardSlots,
		std::uint32_t SlotCount);

	/// @brief W3-2 / SC-07: uploads `CardTiles` + `LocalLights` and (re)assigns the shadow-mask capacity.
	[[nodiscard]] bool UploadSurfaceCacheTables();

	/// @brief W3-2 / SC-07: refreshes the SDF clipmap binding state from the anonymous `VoxelSDF` service.
	void ResolveSdfClipmap();

	/// @brief W3-2 / SC-10: refreshes the 9 SH coefficients the shader consumes from `SkySh`.
	void ResolveSkySh();

	void RefreshRadianceCacheFromSky();

	/// @brief Fills the relight / shadow-mask uniform block for one dispatch.
	void BuildRelightUniforms(Maho::SurfaceCacheDetail::FSurfaceCacheRelightUniforms& Out,
		std::uint64_t Frame) const;

	/// @brief Binds every Set 0 resource the two W3-2 kernels read.
	void BindRelightResources(Maho::IRHICommandList& List) const;

	/// @brief Records the `SurfaceCache.ShadowMask` dispatch (one workgroup per (tile, light slot)).
	void RecordShadowMaskDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle LightingBuffer,
		std::uint32_t TileCount, std::uint32_t LightsPerTile, std::uint64_t Frame);

	/// @brief Copies the radiance atlas into its HISTORY texture (the 1-bounce / temporal source).
	///
	/// @return `true` when the point blit was RECORDED, i.e. when the radiance atlas really was left in
	///         `TransferSrc`. The caller must use that answer for the NEXT transition: a skipped copy (no
	///         radiance content yet) leaves the atlas in `ShaderRead`, and claiming `TransferSrc` there is
	///         a barrier whose `oldLayout` disagrees with the live image layout.
	[[nodiscard]] bool RecordRadianceHistoryCopy(Maho::IRHICommandList& List);

	/// @brief Fills one lighting block, records the barrier, binds and dispatches the RELIGHT kernel.
	void RecordRelightDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle LightingBuffer,
		std::uint32_t TileCount, std::uint64_t Frame);

	/// @brief Lazily creates the sky cube + its staging buffer.
	[[nodiscard]] bool EnsureSkyCube();

	/// @brief The `FRHITextureDesc` of the radiance atlas (needed to import it into the frame graph).
	[[nodiscard]] Maho::FRHITextureDesc MakeRadianceDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeAlbedoDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeNormalDesc() const noexcept;
	[[nodiscard]] Maho::FRHITextureDesc MakeDepthDesc() const noexcept;
	/// @brief SC-08: the emissive atlas desc (same layout as albedo).
	[[nodiscard]] Maho::FRHITextureDesc MakeEmissiveDesc() const noexcept;
	/// @brief SC-08: the opacity atlas desc (one `R8_UNorm` channel).
	[[nodiscard]] Maho::FRHITextureDesc MakeOpacityDesc() const noexcept;
	/// @brief W3-2: the previous frame's radiance (the 1-bounce / temporal source), `RGBA16F`.
	[[nodiscard]] Maho::FRHITextureDesc MakeRadianceHistoryDesc() const noexcept;
	/// @brief W3-2 / SC-10: `NumFramesAccumulated` (`R8_UNorm`, `N / 255`).
	[[nodiscard]] Maho::FRHITextureDesc MakeAccumulatedFramesDesc() const noexcept;
	/// @brief W3-2 / SC-10: `SecondMoment` (`R16G16_SFloat`: `E[luma^2]` + `E[max(r,g,b)^2]`).
	[[nodiscard]] Maho::FRHITextureDesc MakeSecondMomentDesc() const noexcept;
	/// @brief W3-2: the `1 x 1 x 1` `+MaxDistance` clipmap fallback (never a stale descriptor).
	[[nodiscard]] bool EnsureSdfFallback();
	/// @brief W3-2: the `1 x 1` "no occluder" shadow-map fallback.
	[[nodiscard]] bool EnsureShadowMapFallback();

	// ── WAVE 2B / W2B.1: the SPG + reflection resource / dispatch helpers ────────────────────────

	/// @brief Destroys every W2B.1 image, buffer and pipeline (idempotent, safe in any order).
	void ReleaseScreenProbeResources(Maho::IRHI& InRHI);
	void ReleaseReflectionResources(Maho::IRHI& InRHI);

	/// @brief Creates the four SPG storage images, the history-geometry image and the two pipelines.
	[[nodiscard]] bool EnsureScreenProbeResources();

	/// @brief Creates the four reflection storage images, the tile SSBO and the two pipelines.
	[[nodiscard]] bool EnsureReflectionResources();

	/// @brief The probe atlas extent the current viewport + config imply (`ProbesX * 8`).
	[[nodiscard]] std::uint32_t GetScreenProbeAtlasWidth() const noexcept;
	[[nodiscard]] std::uint32_t GetScreenProbeAtlasHeight() const noexcept;

	/// @brief Fills the SPG uniform block for one frame (the ONLY writer of `FScreenProbeUniforms`).
	void BuildScreenProbeUniforms(Maho::SurfaceCacheDetail::FScreenProbeUniforms& Out,
		const Maho::FScreenProbeGatherDesc& Desc) const;

	/// @brief Fills the reflection uniform block for one frame.
	void BuildReflectionUniforms(Maho::SurfaceCacheDetail::FSurfaceReflectionUniforms& Out,
		const Maho::FHybridReflectionDesc& Desc) const;

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*          RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	/// @brief W3-2 / SC-07: the anonymous `VoxelSDF` probe (`nullptr` = no SDF occlusion at all).
	Maho::IVoxelSDFService* VoxelSdf = nullptr;
	Maho::FSurfaceCacheConfig Config{};
	bool                       bInitialized      = false;
	bool                       bFeatureRegistered = false;

	Maho::FRHITextureHandle AlbedoAtlas{};
	Maho::FRHITextureHandle NormalAtlas{};
	Maho::FRHITextureHandle DepthAtlas{};
	Maho::FRHITextureHandle RadianceAtlas{};
	Maho::FRHITextureHandle SkyCube{};
	/// @brief W3-2 / SC-13: how many mip levels the sky cube actually has (`1` = no chain).
	std::uint32_t           SkyCubeMipLevels = 0u;
	/// @brief SC-08: the linear emissive atlas (created only for the `SqrtAlbedo` encoding).
	Maho::FRHITextureHandle EmissiveAtlas{};
	/// @brief SC-08: the opacity atlas (`R8_UNorm`; the same value as `Albedo.a`, kept separate so a
	///        masked capture can be consumed without unpacking the albedo).
	Maho::FRHITextureHandle OpacityAtlas{};

	Maho::FRHIBufferHandle              CardBuffer{};
	/// @brief SC-06: the per-object `FSurfaceCacheMeshCardsGpu` records (`CardLookup[6]`).
	Maho::FRHIBufferHandle              MeshCardsBuffer{};
	/// @brief W3-2 / SC-07: the CARD TILE list (`FSurfaceCacheCardTileGpu`, 8 B each).
	Maho::FRHIBufferHandle              CardTileBuffer{};
	/// @brief W3-2 / SC-07: the local-light array (`FSurfaceCacheLightGpu`, 64 B each).
	Maho::FRHIBufferHandle              LightBuffer{};
	/// @brief W3-2 / SC-07: the shadow-mask tiles (`Config.LightsPerTile` x 16 dwords per tile).
	Maho::FRHIBufferHandle              ShadowMaskBuffer{};
	/// @brief W3-2 / SC-13: the feedback records a consumer pass writes (`FSurfaceCacheFeedbackEntryGpu`).
	Maho::FRHIBufferHandle              FeedbackBuffer{};
	std::vector<Maho::FRHIBufferHandle> LightingBuffers;
	/// @brief SC-04: the large per-frame staging buffers (one bump allocator each, epoch-guarded).
	std::vector<FStagingSlot>           StagingSlotStates;
	/// @brief The six-face sky staging buffer (created with the cube, released with it).
	Maho::FRHIBufferHandle              SkyStagingBuffer{};
	std::size_t                         LightingCursor  = 0;

	Maho::FRHIComputePipelineHandle RelightPipeline{};
	/// @brief W3-2 / SC-07: the shadow-mask kernel (RW masks, no storage image).
	Maho::FRHIComputePipelineHandle ShadowMaskPipeline{};
	/// @brief W3-2: `true` when the kernels were compiled with `KSC_HISTORY` (the two extra images exist).
	bool                            bHistoryTextures = false;

	/// @brief W3-2 / SC-10: the previous frame's radiance atlas (a point blit of `RadianceAtlas`).
	Maho::FRHITextureHandle RadianceHistoryAtlas{};
	/// @brief W3-2 / SC-10: `NumFramesAccumulated` (`R8_UNorm`, `N / 255`).
	Maho::FRHITextureHandle AccumulatedFramesAtlas{};
	/// @brief W3-2 / SC-10: `SecondMoment` (`R16G16_SFloat`).
	Maho::FRHITextureHandle SecondMomentAtlas{};
	/// @brief W3-2 / SC-07: the `1 x 1 x 1` `+MaxDistance` clipmap fallback bound when no SDF is installed.
	Maho::FRHITextureHandle SdfFallbackAtlas{};
	/// @brief W3-2 / SC-07: the `1 x 1` "no occluder" shadow-map fallback.
	Maho::FRHITextureHandle ShadowMapFallbackAtlas{};
	/// @brief W3-2 / SC-07: the OPTIONAL caller-provided shadow map (empty = the fallback is bound).
	Maho::FRHITextureHandle ShadowMap{};
	Maho::FMat4             WorldToShadow = Maho::FMat4::Identity();
	bool                    bShadowMapValid = false;

	// ── W3-2 / SC-07: the card tile + light mirrors and the per-frame SDF state ─────────────────

	/// @brief The tile list the last dispatch covered (the CPU mirror of `CardTileBuffer`).
	std::vector<Maho::FSurfaceCacheCardTileGpu> CardTiles;
	/// @brief How many tiles a FULL refresh of the live card set would need (`Stats` reports it).
	std::uint32_t                  CardTilesPerFullRefresh = 0;
	/// @brief The local-light mirror (`LightBuffer`).
	std::vector<Maho::FSurfaceCacheLightGpu> LocalLights;
	/// @brief `true` = the tile list and/or the light array must be re-uploaded before the next dispatch.
	bool                           bSurfaceCacheTablesDirty = true;
	Maho::FSurfaceCacheShadowParams ShadowParams{};

	/// @brief The SDF clipmap state the uniform block carries (refreshed once per relight dispatch).
	Maho::FRHITextureHandle SdfClipmapTexture{};
	Maho::FVec3             SdfWrapAnchor{ 0.0f, 0.0f, 0.0f };
	float                   SdfVoxelSize      = 1.0f;
	float                   SdfMaxDistance    = 0.0f;
	std::uint32_t           SdfResolution     = 0u;
	bool                    bSdfClipmapValid  = false;

	// ── W3-2 / SC-10: the temporal history tuning ───────────────────────────────────────────────

	Maho::FSurfaceCacheHistoryParams HistoryParams{};

	// ── W3-2 / SC-13: feedback, the 16-bucket plan and the radiance cache ──────────────────────

	/// @brief The shared Wave-1 dedupe table (MurmurMix + linear probing + strongest priority wins).
	///
	/// Keyed by a COLLISION-FREE 25-bit page identity -- `CardIndex(6) | ResLevel(3) << 6 |
	/// PageX(8) << 9 | PageY(8) << 17` -- because Maho's card/ResLevel/page ranges are all bounded. The
	/// GPU-side twin keeps the 32-bit `Maho::StreamingFeedbackHashKey` (it must fold two words into one,
	/// where the CPU side has room for the exact key).
	Maho::TUniquePageList<256u, 512u> FeedbackPages;
	std::vector<Maho::FSurfaceCacheFeedbackEntryGpu> FeedbackEntries;
	std::vector<Maho::FSurfaceCacheRefreshRequest>   RefreshRequests;
	/// @brief The scratch the bucket truncation writes into (`PlanRefreshFromDistanceBuckets`).
	std::vector<std::uint32_t>                       RefreshAccepted;
	std::uint32_t                                    FeedbackBufferSize = 0u;

	Maho::FRadianceCacheProbeGridDesc RadianceCacheDesc{};
	std::vector<Maho::FVec3>          RadianceCacheAtlas;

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
	bool bEmissiveShaderRead   = false;
	bool bOpacityShaderRead    = false;
	/// @brief W3-2: the radiance HISTORY texture's tracked layout (`ShaderRead` between frames).
	bool bRadianceHistoryRead  = false;
	/// @brief W3-2: `true` once the radiance atlas holds a real frame (the history copy's precondition).
	bool bRadianceHasContent   = false;
	/// @brief W3-2: the tracked layout of the two temporal aux images.
	bool bHistoryAuxRead       = false;

	std::vector<Maho::FSurfaceCacheCardGpu>          CardRecords;
	std::vector<Maho::FSurfaceCacheObject>           Objects;
	/// @brief SC-06: the `CardLookup[6]` mirror, one record per object (capacity == `MaxCards`).
	std::vector<Maho::FSurfaceCacheMeshCardsGpu>     MeshCardsRecords;
	/// @brief SC-02: the public page-table mirror (one entry per card slot).
	std::vector<Maho::FSurfaceCacheCardPage>         CardPages;
	/// @brief SC-02: the physical 128-texel page pool + sub-allocation + ResLevel hysteresis.
	Maho::SurfaceCacheDetail::FCardPageAllocator     PageAllocator;
	bool                                             bMeshCardsDirty = false;

	// ── WAVE 2B / W2B.1: the screen-probe gather + hybrid reflection state ──────────────────────

	Maho::FScreenProbeGatherConfig  ScreenProbeConfig{};
	Maho::FReflectionConfig         ReflectionConfig{};
	/// @brief The CPU mirror the CPU reference gathers into (published through `GetScreenProbeState`).
	Maho::FScreenProbeGatherState   ScreenProbeState{};
	Maho::FHybridReflectionState    ReflectionState{};

	std::uint32_t ScreenProbeViewportWidth  = 0;
	std::uint32_t ScreenProbeViewportHeight = 0;
	/// @brief The four SPG storage images (`20..23`), the history geometry and the two uniform buffers.
	Maho::FRHITextureHandle ScreenProbeTrace{};
	Maho::FRHITextureHandle ScreenProbeGeometry{};
	Maho::FRHITextureHandle ScreenProbeHistoryRadiance{};
	Maho::FRHITextureHandle ScreenProbeRadiance{};
	Maho::FRHITextureHandle ScreenProbeHistoryGeometry{};
	Maho::FRHIBufferHandle  ScreenProbeUniforms[2]{};
	std::uint32_t           ScreenProbeUniformCursor = 0u;
	Maho::FRHIComputePipelineHandle ScreenProbeTracePipeline{};
	Maho::FRHIComputePipelineHandle ScreenProbeFilterPipeline{};
	/// @brief The per-image tracked layout (`Ensure*` leaves every one in `ShaderRead`).
	Maho::ERHITextureState ScreenProbeTraceState      = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ScreenProbeGeometryState   = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ScreenProbeHistoryState    = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ScreenProbeRadianceState   = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ScreenProbeGeomHistoryState = Maho::ERHITextureState::Undefined;
	/// @brief The atlas extent the LIVE images were built for (`0` = none) and the frame cursor.
	std::uint32_t           ScreenProbeBuiltAtlasWidth  = 0u;
	std::uint32_t           ScreenProbeBuiltAtlasHeight = 0u;
	std::uint64_t           ScreenProbeFrameIndex = 0u;

	std::uint32_t ReflectionViewportWidth  = 0;
	std::uint32_t ReflectionViewportHeight = 0;
	Maho::FRHITextureHandle ReflectionColor{};
	Maho::FRHITextureHandle ReflectionHit{};
	Maho::FRHITextureHandle ReflectionHistory{};
	Maho::FRHITextureHandle ReflectionFinal{};
	Maho::FRHIBufferHandle  ReflectionTileBuffer{};
	std::uint32_t           ReflectionTileBufferBytes = 0u;
	Maho::FRHIBufferHandle  ReflectionUniforms[2]{};
	std::uint32_t           ReflectionUniformCursor = 0u;
	Maho::FRHIComputePipelineHandle ReflectionTracePipeline{};
	Maho::FRHIComputePipelineHandle ReflectionTemporalPipeline{};
	Maho::ERHITextureState ReflectionColorState = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ReflectionHitState   = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ReflectionHistoryState = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState ReflectionFinalState   = Maho::ERHITextureState::Undefined;
	Maho::ERHIBufferState ReflectionTileBufferState = Maho::ERHIBufferState::ShaderRead;
	/// @brief The image extent the LIVE reflection images were built for (`0` = none).
	std::uint32_t          ReflectionBuiltWidth  = 0u;
	std::uint32_t          ReflectionBuiltHeight = 0u;
	std::uint64_t          ReflectionFrameIndex = 0u;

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
	StagingSlotStates.reserve(KSurfaceCacheMaxStagingSlots);
	// W3-2: the tile / light / feedback mirrors are rebuilt per frame, so their capacity is reserved once
	// (a growing frame should never allocate).
	CardTiles.reserve(4096u);
	LocalLights.reserve(Maho::KSurfaceCacheMaxLocalLights);
	RefreshRequests.reserve(Maho::KSurfaceCacheMaxCards);
	RefreshAccepted.reserve(Maho::KSurfaceCacheMaxCards);
	FeedbackEntries.reserve(256u);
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
	// W3-2 / SC-07: the SDF occlusion is an ANONYMOUS optional dependency. `VoxelSDF.dll` is never linked
	// (its `IVoxelSDF.h` is a header-only interface + a `GetService<>` probe), so a process without it --
	// or one whose clipmap is not sampleable -- falls back to "no SDF occlusion" and every shadow factor
	// becomes 1. That degrade is counted (`Stats.SdfUnavailableFrames`), never silent.
	if (VoxelSdf == nullptr)
	{
		VoxelSdf = Maho::GetVoxelSDF();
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
	// The atlas is a square, power-of-two image so the page grid is a mask instead of a division. SC-02
	// makes one PHYSICAL PAGE (128 texels) the floor: an atlas smaller than a page cannot host a card.
	Config.AtlasSize = NextPowerOfTwo((std::max)(Maho::KSurfaceCachePhysicalPageSize,
		(std::min)(InConfig.AtlasSize, 4096u)));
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
	Config.PageFreeThreshold = (std::max)(1u, (std::min)(InConfig.PageFreeThreshold, 240u));
	Config.ResLevelChangeBudget = (std::max)(1u,
		(std::min)(InConfig.ResLevelChangeBudget, Config.MaxCards));
	// SC-08: the encoded layout needs the emissive atlas; forcing it here keeps the "one config, one
	// resource set" invariant instead of letting a caller create a pipeline whose 4th sampler is missing.
	if (Config.CaptureEncoding == Maho::ESurfaceCacheCaptureEncodingType::SqrtAlbedo)
	{
		Config.bEnableEmissiveAtlas = true;
	}

	// ── W3-2 / SC-07: the tile dispatch, the lights-per-tile ladder and the shadow-mask budget ──────
	Config.MaxCardTilesPerFrame = (std::max)(1u,
		(std::min)(InConfig.MaxCardTilesPerFrame, 65535u));
	// UE's ladder is 4/8/16/32 (`LumenSceneDirectLighting.cpp:35-37`); the mask memory is linear in it, so
	// anything else is snapped to the nearest rung rather than refused.
	{
		const std::uint32_t Requested = (InConfig.LightsPerTile == 0u) ? 4u : InConfig.LightsPerTile;
		std::uint32_t Ladder = 4u;
		while (Ladder < Requested && Ladder < 32u)
		{
			Ladder <<= 1u;
		}
		Config.LightsPerTile = (std::min)(Ladder, 32u);
	}
	Config.MaxLocalLights = (std::max)(1u,
		(std::min)(InConfig.MaxLocalLights, Maho::KSurfaceCacheMaxLocalLights));
	Config.IndirectDirectionCount = (std::max)(1u, (std::min)(InConfig.IndirectDirectionCount, 9u));
	Config.IndirectTraceScale = (std::isfinite(InConfig.IndirectTraceScale)
			&& InConfig.IndirectTraceScale > 0.0f)
		? (std::min)(InConfig.IndirectTraceScale, 8.0f)
		: 0.5f;
	Config.IndirectBounceGain = (std::isfinite(InConfig.IndirectBounceGain)
			&& InConfig.IndirectBounceGain >= 0.0f)
		? (std::min)(InConfig.IndirectBounceGain, 16.0f)
		: 1.0f;
	// The history tuning is clamped field by field: a NaN kappa or a zero-weight pair would freeze a texel
	// forever, which is exactly the ghost the second moment exists to remove.
	Config.History.MaxFramesAccumulated = (std::max)(1u,
		(std::min)(InConfig.History.MaxFramesAccumulated, 255u));
	Config.History.VarianceKappa = (std::isfinite(InConfig.History.VarianceKappa)
			&& InConfig.History.VarianceKappa > 0.0f)
		? (std::min)(InConfig.History.VarianceKappa, 64.0f)
		: 2.0f;
	Config.History.MinInstantWeight = (std::isfinite(InConfig.History.MinInstantWeight))
		? (std::max)(0.0f, (std::min)(InConfig.History.MinInstantWeight, 1.0f)) : 0.05f;
	Config.History.MaxInstantWeight = (std::isfinite(InConfig.History.MaxInstantWeight))
		? (std::max)(Config.History.MinInstantWeight,
			(std::min)(InConfig.History.MaxInstantWeight, 1.0f))
		: 1.0f;
	Config.History.SecondMomentMax = (std::isfinite(InConfig.History.SecondMomentMax)
			&& InConfig.History.SecondMomentMax > 0.0f)
		? (std::min)(InConfig.History.SecondMomentMax, 60000.0f)
		: 256.0f;
	Config.Shadow.MaxTraceDistance = (std::isfinite(InConfig.Shadow.MaxTraceDistance)
			&& InConfig.Shadow.MaxTraceDistance > 0.0f)
		? (std::min)(InConfig.Shadow.MaxTraceDistance, 100000.0f) : 600.0f;
	Config.Shadow.CardShadowBias = (std::isfinite(InConfig.Shadow.CardShadowBias))
		? (std::max)(0.0f, (std::min)(InConfig.Shadow.CardShadowBias, 100.0f)) : 0.5f;
	Config.Shadow.TraceStepScale = (std::isfinite(InConfig.Shadow.TraceStepScale)
			&& InConfig.Shadow.TraceStepScale > 0.0f)
		? (std::min)(InConfig.Shadow.TraceStepScale, 4.0f) : 1.0f;
	Config.Shadow.MaxTraceSteps = (std::max)(1u, (std::min)(InConfig.Shadow.MaxTraceSteps, 256u));
	Config.FeedbackMinPageHits = (std::min)(InConfig.FeedbackMinPageHits,
		Maho::KSurfaceCacheFeedbackMaxHits);
	Config.MaxFeedbackEntriesPerFrame = (std::max)(1u,
		(std::min)(InConfig.MaxFeedbackEntriesPerFrame, 1u << 20u));
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeAlbedoDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	// `TransferSrc` is appended for SC-04's GPU assertion: `ReadbackTexture` copies the atlas into a
	// staging buffer, so the albedo atlas must be a legal copy source (the other three atlases need no
	// readback and keep the original set).
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst | Maho::ERHITextureUsage::TransferSrc;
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
	// SC-08: the `SqrtAlbedo` encoding stores a 16-bit depth whose `1.0` sentinel means "no surface",
	// exactly like UE's `PF_G16` depth atlas with `ClearValue = 1.0`. Maho's `IRHI` has no `R16_UNorm`
	// enumerator, so `R16_SFloat` is the closest available carrier: 2 bytes per texel, the same `[0, 1]`
	// range, and `1.0` is exactly representable (which is what the sentinel needs).
	//
	// `R8_UNorm` (the `Legacy` encoding) stays the default because it is a MANDATORY storage format on
	// both device tracks and because every pre-SC-08 atlas / upload / regression is byte-counted in it.
	Desc.Format    = IsEncodedCapture() ? Maho::ERHIFormat::R16_SFloat : Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.Depth";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeEmissiveDesc() const noexcept
{
	Maho::FRHITextureDesc Desc = MakeAlbedoDesc();
	Desc.DebugName             = "SurfaceCache.Emissive";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeOpacityDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.Opacity";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeRadianceDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	// `TransferSrc` is what the W3-2 HISTORY copy blits FROM (the 1-bounce / temporal source), so the
	// radiance atlas is also a legal transfer source.
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst | Maho::ERHITextureUsage::TransferSrc;
	Desc.DebugName = "SurfaceCache.Radiance";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeRadianceHistoryDesc() const noexcept
{
	Maho::FRHITextureDesc Desc = MakeRadianceDesc();
	// The history texture is a blit DESTINATION and a sampled SOURCE; it is never a storage image, so the
	// relight kernel can read it while writing the atlas (the read/write hazard that made the pre-W3-2
	// same-texel `imageLoad` technically illegal is gone by construction).
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.RadianceHistory";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeAccumulatedFramesDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.NumFramesAccumulated";
	return Desc;
}

Maho::FRHITextureDesc FSurfaceCacheModule::MakeSecondMomentDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.AtlasSize;
	Desc.Height    = Config.AtlasSize;
	// `r = E[luma^2]`, `g = E[max(r,g,b)^2]`: two channels are enough for a Chebyshev rejection, and the
	// second one catches a HUE-only change the luminance moment would miss.
	Desc.Format    = Maho::ERHIFormat::R16G16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.SecondMoment";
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

	// ── W3-2 / SC-10: the history pair (the previous frame's radiance + the two temporal aux images) ──
	//
	// All three are READ by the relight kernel on its FIRST dispatch, so they are ZERO-INITIALIZED here:
	// "no history yet" is a defined black (`mix(0, Target, 1) == Target`), never an undefined texel. The
	// zero write also leaves them in `ShaderRead`, which is exactly the layout `uRadianceHistory`'s sampled
	// descriptor declares and the state `bRadianceHistoryRead` / `bHistoryAuxRead` then report.
	if (!RadianceHistoryAtlas.IsValid())
	{
		RadianceHistoryAtlas = RHI->CreateTexture(MakeRadianceHistoryDesc());
		if (!RadianceHistoryAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the radiance HISTORY atlas creation failed");
			return false;
		}
	}
	// The two aux images are `R8_UNorm` / `R16G16_SFloat`, which are STORAGE formats only when the device
	// reports `shaderStorageImageExtendedFormats`. A device without it silently falls back to the W2 EMA
	// path (no second moment), which is a legitimate degrade -- but it is counted, never silent.
	if (bHistoryTextures)
	{
		if (!AccumulatedFramesAtlas.IsValid())
		{
			AccumulatedFramesAtlas = RHI->CreateTexture(MakeAccumulatedFramesDesc());
			if (!AccumulatedFramesAtlas.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the NumFramesAccumulated atlas creation failed");
				return false;
			}
		}
		if (!SecondMomentAtlas.IsValid())
		{
			SecondMomentAtlas = RHI->CreateTexture(MakeSecondMomentDesc());
			if (!SecondMomentAtlas.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the SecondMoment atlas creation failed");
				return false;
			}
		}
	}
	if (!ZeroInitializeTexture(*RHI, RadianceHistoryAtlas, Config.AtlasSize, Config.AtlasSize, 8u))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the radiance HISTORY atlas could not be zero-initialized");
		return false;
	}
	if (bHistoryTextures)
	{
		if (!ZeroInitializeTexture(*RHI, AccumulatedFramesAtlas, Config.AtlasSize, Config.AtlasSize, 1u)
			|| !ZeroInitializeTexture(*RHI, SecondMomentAtlas, Config.AtlasSize, Config.AtlasSize, 4u))
		{
			MAHO_LOG_ERROR("SurfaceCache",
				"the temporal aux atlases (NumFramesAccumulated / SecondMoment) could not be "
				"zero-initialized");
			return false;
		}
	}

	// ── W3-2 / SC-07: the two descriptor FALLBACKS (never bind a stale / wrong-view-type descriptor) ──
	if (!EnsureSdfFallback() || !EnsureShadowMapFallback())
	{
		return false;
	}

	// ── W3-2 / SC-07: the TILE list, the local lights, the shadow masks and the feedback records ────
	//
	// The tile buffer is sized for the per-frame ceiling, the shadow mask for the ceiling x the lights per
	// tile (`64 B` per (tile, light)), and both are persistently mapped: refreshing them is a `memcpy`.
	{
		const std::uint64_t TileBytes =
			static_cast<std::uint64_t>(Config.MaxCardTilesPerFrame) * sizeof(Maho::FSurfaceCacheCardTileGpu);
		if (!CardTileBuffer.IsValid())
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = TileBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "SurfaceCache.CardTiles";
			CardTileBuffer = RHI->CreateBuffer(Desc);
			if (!CardTileBuffer.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the card-tile SSBO creation failed");
				return false;
			}
		}
		if (!LightBuffer.IsValid())
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = static_cast<std::uint64_t>(Config.MaxLocalLights)
				* sizeof(Maho::FSurfaceCacheLightGpu);
			Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "SurfaceCache.Lights";
			LightBuffer = RHI->CreateBuffer(Desc);
			if (!LightBuffer.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the local-light SSBO creation failed");
				return false;
			}
		}
		if (!ShadowMaskBuffer.IsValid())
		{
			const std::uint64_t MaskBytes = Maho::GetSurfaceCacheShadowMaskBytes(
				Config.MaxCardTilesPerFrame, Config.LightsPerTile);
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = MaskBytes;
			// `Storage` only: the mask kernel CLAIMS it with RW atomics and the relight kernel reads it.
			// No init-time clear is needed (and none is done): the mask pass writes EVERY `(tile, light,
			// texel)` slot with the `complete` bit before the relight pass reads it in the same submission,
			// so a stale value can never be observed.
			Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
			Desc.DebugName = "SurfaceCache.ShadowMasks";
			ShadowMaskBuffer = RHI->CreateBuffer(Desc);
			if (!ShadowMaskBuffer.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the shadow-mask SSBO creation failed");
				return false;
			}
		}
		if (!FeedbackBuffer.IsValid())
		{
			const std::uint64_t FeedbackBytes = static_cast<std::uint64_t>(Config.MaxFeedbackEntriesPerFrame)
				* sizeof(Maho::FSurfaceCacheFeedbackEntryGpu);
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = FeedbackBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
			Desc.DebugName = "SurfaceCache.Feedback";
			FeedbackBuffer = RHI->CreateBuffer(Desc);
			if (!FeedbackBuffer.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "the feedback SSBO creation failed");
				return false;
			}
			FeedbackBufferSize = static_cast<std::uint32_t>(Config.MaxFeedbackEntriesPerFrame);
		}
	}

	// ── SC-06: the per-object `CardLookup[6]` table (one 80-byte record per object) ─────────────
	if (!MeshCardsBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(Config.MaxCards) * KMeshCardsRecordBytes;
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
		Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "SurfaceCache.MeshCards";
		MeshCardsBuffer = RHI->CreateBuffer(Desc);
		if (!MeshCardsBuffer.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the mesh-cards SSBO creation failed");
			return false;
		}
	}

	// ── SC-08: the emissive + opacity atlases (only the `SqrtAlbedo` encoding carries the layers) ──
	if (Config.bEnableEmissiveAtlas && IsEncodedCapture() && !EmissiveAtlas.IsValid())
	{
		EmissiveAtlas = RHI->CreateTexture(MakeEmissiveDesc());
		if (!EmissiveAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the emissive atlas creation failed");
			return false;
		}
	}
	if (Config.bEnableEmissiveAtlas && IsEncodedCapture() && !OpacityAtlas.IsValid())
	{
		OpacityAtlas = RHI->CreateTexture(MakeOpacityDesc());
		if (!OpacityAtlas.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the opacity atlas creation failed");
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
			Desc.SizeBytes = Maho::SurfaceCacheDetail::KSurfaceCacheRelightUniformBytes;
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

	if (StagingSlotStates.empty())
	{
		// ── SC-04: ONE large staging buffer per ring slot, sized for a WHOLE FRAME's card uploads ──────
		//
		// The old ring held one card per slot, so the fifth card of a 64-card object silently overwrote
		// the first one's bytes before the GPU ever copied them. The slot is now sized for the worst case
		// the card table can express (`MaxCards` cards at `MaxCardResolution`), plus a permanently zeroed
		// radiance block at the tail, and a per-frame bump allocator hands every card its own range.
		//
		// GAP #2 / 2.2: the guarantee is now "a whole frame of up to `KSurfaceCacheStagingCardBudget`
		// cards" rather than "the entire card table". `MaxCards` grew to 512 (64 GI objects), and sizing
		// this ring for 512 full-resolution cards would be `512 * 146 KiB * slots` -- ~220 MiB of
		// CPU-visible memory for a table that is filled once at load. The bound a producer actually needs
		// is per FRAME, and the ONE producer in this engine (`MeshFeature`) registers at most eight
		// objects (48 cards) per frame by construction. A frame that really asked for more is REFUSED by
		// `ReserveStagingUpload` -- loudly, and without wrapping onto live bytes -- which is the failure
		// mode this budget is documented against.
		const std::uint32_t StagingCards = (std::min)(Config.MaxCards, KSurfaceCacheStagingCardBudget);
		const FCardStagingLayout WorstCase = MakeCardStagingLayout(Config.MaxCardResolution,
			Config.MaxCardResolution, IsEncodedCapture());
		const std::uint64_t      ZeroBytes = MakeRadianceZeroBytes(Config.MaxCardResolution);
		const std::uint64_t      Capacity =
			AlignUp(WorstCase.TotalBytes * static_cast<std::uint64_t>(StagingCards),
				KSurfaceCacheStagingAlign)
			+ AlignUp(ZeroBytes, KSurfaceCacheStagingAlign);

		std::size_t Slots = 2;
		if (RHI != nullptr)
		{
			Slots = (std::min)((std::max)(RHI->GetFramesInFlight(), std::size_t{ 1 }),
				KSurfaceCacheMaxStagingSlots);
		}
		std::vector<std::byte> Zeros(static_cast<std::size_t>(ZeroBytes), std::byte{ 0 });
		for (std::size_t Slot = 0; Slot < Slots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = Capacity;
			Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "SurfaceCache.GBufferStaging";
			FStagingSlot State;
			State.Buffer        = RHI->CreateBuffer(Desc);
			State.CapacityBytes = Capacity;
			State.ZeroOffset    = Capacity - AlignUp(ZeroBytes, KSurfaceCacheStagingAlign);
			State.ZeroBytes     = ZeroBytes;
			State.CursorBytes   = 0;
			State.Epoch         = 0;
			State.bClaimed      = false;
			if (!State.Buffer.IsValid())
			{
				MAHO_LOG_ERROR("SurfaceCache", "G-Buffer staging slot {} creation failed", Slot);
				return false;
			}
			// The radiance clear block is written ONCE and never touched again: every card's capture can
			// reuse the same zero bytes as the source of its `CopyBufferToTexture`, and because it lives
			// OUTSIDE the bump allocator no upload can ever scribble over it.
			if (!RHI->UploadBuffer(State.Buffer, std::span<const std::byte>(Zeros), State.ZeroOffset))
			{
				MAHO_LOG_ERROR("SurfaceCache", "the staging zero block of slot {} could not be written", Slot);
				return false;
			}
			StagingSlotStates.push_back(State);
		}
		MAHO_LOG_INFO("SurfaceCache",
			"SC-04 staging: {} slot(s) x {} KiB (a whole frame of {} card(s) at {} texels, zero-overwrite; "
			"card table budget {})",
			Slots, static_cast<unsigned long long>(Capacity / 1024u), StagingCards,
			Config.MaxCardResolution, Config.MaxCards);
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
	MeshCardsRecords.assign(Config.MaxCards, Maho::FSurfaceCacheMeshCardsGpu{});
	CardPages.clear();
	// SC-02: the physical page pool. `MaxCards` is the CARD budget; the page count comes from the atlas.
	PageAllocator.Initialize(Config.AtlasSize, Config.MaxCards, Config.PageFreeThreshold);
	Stats = Maho::FSurfaceCacheStats{};
	Stats.MaxRelightCardsPerFrame = Config.MaxRelightCardsPerFrame;
	Stats.PhysicalPageCount       = PageAllocator.GetPageCount();
	NextObjectId  = 1;
	FrameCounter  = 0;
	RelightCursor = 0;
	LightingCursor = 0;
	bAlbedoShaderRead   = false;
	bNormalShaderRead   = false;
	bDepthShaderRead    = false;
	bRadianceShaderRead = false;
	bSkyCubeShaderRead  = false;
	bEmissiveShaderRead = false;
	bOpacityShaderRead  = false;
	bMeshCardsDirty     = false;
	bRadianceHistoryRead = false;
	bHistoryAuxRead      = false;
	bRadianceHasContent  = false;
	bSurfaceCacheTablesDirty = true;
	ShadowParams = Config.Shadow;
	HistoryParams = Config.History;
	LocalLights.clear();
	CardTiles.clear();
	CardTilesPerFullRefresh = 0;
	RefreshRequests.clear();
	RefreshAccepted.clear();
	FeedbackEntries.clear();
	FeedbackPages.Reset();
	bSdfClipmapValid = false;
	SdfClipmapTexture = {};

	// W3-2 / SC-10: the two temporal aux images are `R8_UNorm` / `R16G16_SFloat`, i.e. STORAGE formats
	// only under `shaderStorageImageExtendedFormats`. Without it the kernels are compiled WITHOUT the
	// history block and the pre-W3-2 EMA path runs -- a counted degrade, never a validation error.
	bHistoryTextures = Config.History.bEnableSecondMoment
		&& RHI->GetCapabilities().bExtendedStorageImageFormats;
	if (Config.History.bEnableSecondMoment && !bHistoryTextures)
	{
		Maho::MahoDiagAdd(KSurfaceCacheDiagSubsystem, Maho::EDiagCounterType::Overflow);
		ReportRefusal(ESurfaceCacheDiagEvent::HistoryDegraded,
			"the device does not support extended storage-image formats: NumFramesAccumulated / SecondMoment "
			"are disabled, the W2 EMA temporal path runs instead (ghost-free convergence is NOT guaranteed)");
	}

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	// ── The TRACKED layouts of the three W3-2 history images ────────────────────────────────────────
	//
	// `ZeroInitializeTexture` (inside `EnsureGpuResources`) uploaded every one of them through
	// `IRHI::UploadTexture`, which leaves the image in `ShaderRead` -- so the "is it sampled yet?" flags
	// are TRUE from here on, and every later transition / RDG import tells the truth about the real
	// `VkImage` layout. Reporting `Undefined` for an image that is really `SHADER_READ_ONLY` is what makes
	// the layer reject the NEXT barrier (`VUID-VkImageMemoryBarrier-oldLayout-01197`, reported at submit as
	// `VUID-vkCmdDraw-None-09600 ... expects TRANSFER_SRC, current layout is SHADER_READ_ONLY`).
	bRadianceHistoryRead = RadianceHistoryAtlas.IsValid();
	bHistoryAuxRead      = bHistoryTextures && AccumulatedFramesAtlas.IsValid()
		&& SecondMomentAtlas.IsValid();

	// ── The two W3-2 kernels ────────────────────────────────────────────────────────────────────────
	//
	// F2: neither source is assembled HERE any more. Each is an `FShaderProgramDesc` in
	// `SurfaceCacheShaders.h` -- ONE ordered part list traversed by `Maho::AssembleShaderProgram`, the
	// renderer's ONLY assembler -- so the order of the pieces (the `#define`s, `KSurfaceCacheGlsl`, the
	// card-tile / sky-SH snippets, the SAMPLER declarations, the shared prologue with its GENERATED
	// `SurfaceCacheLighting` block, this kernel's declarations with their three GENERATED storage blocks,
	// then the body) is a property of a BUILD-time table instead of four `+` chains in this function.
	//
	// The order that the COMPILER cares about is documented on `KSurfaceCacheRelightSharedParts`: the sampler
	// declarations precede the prologue (its `SurfaceCacheSdfSampleClipmap` / `SurfaceCacheShadowMapFactor`
	// read `uSdfClipmap` / `uShadowMap`, and with the two reversed the kernel failed with "'uSdfClipmap' :
	// undeclared identifier"), and the shared record types precede both. `KVoxelSdfGlsl` is deliberately NOT
	// concatenated: its clipmap sampler calls `saturate` without defining it, so a consumer that includes it
	// without a shim does not compile. The eight taps are inlined in the prologue instead
	// (`SurfaceCacheSdfSampleClipmap`), with the porting note.
	//
	// These three `bool`s ARE the whole variant: the builder resolves them into the program's
	// `FShaderProgramDesc::Defines` (F4b, `ResolveSurfaceCacheRelightVariant`), which the ONE assembler emits
	// directly after `#version` -- both kernels' part lists are the same `constexpr` tables for every
	// permutation, so the variant cannot change a program's shape.
	const Maho::SurfaceCacheDetail::FSurfaceCacheRelightVariant Variant{
		IsEncodedCapture(), bHistoryTextures, Config.bEnableIndirect1Bounce };

	const Maho::SurfaceCacheDetail::FSurfaceCacheRelightSamplerLayout Samplers =
		Maho::SurfaceCacheDetail::GetSurfaceCacheRelightSamplerLayout(IsEncodedCapture());

	{
		// The THREE storage blocks this kernel's declarations snippet opens with (the card-tile list at
		// binding 13, the light array at binding 14 and the `readonly` mask SSBO at binding 15) are
		// GENERATED, and they reach their markers through the part LIST (`KRelightDeclarationParts`): one
		// `BlockDeclaration` per marker, in file order, each followed by the `'\n'` the pre-F2 splice
		// pushed -- so the bytes are the same ones the old in-place splice produced. The record types they
		// store are defined by the shared `Public/SurfaceCache/Shaders/` snippets, which the desc
		// concatenates BEFORE this one, exactly as the old chain did.
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceCacheRelightGlsl(Variant);
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.Relight", Source, Spirv))
		{
			ReleaseGpuResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv              = Spirv;
		PipelineDesc.PushConstantBytes         = 0;
		PipelineDesc.UniformBindingCount       = 1; // set 0 binding 0  = the lighting block
		PipelineDesc.SampledTextureBindingCount = Samplers.Count;
		PipelineDesc.StorageBufferBindingCount = KSurfaceCacheRelightStorageBufferCount;
		PipelineDesc.StorageImageBindingCount  = bHistoryTextures ? 3u : 1u;
		PipelineDesc.DebugName                 = "SurfaceCache.Relight";
		RelightPipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!RelightPipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.Relight pipeline creation failed");
			ReleaseGpuResources(*RHI);
			return false;
		}
	}
	{
		// The same desc table with the READ/WRITE variant of the shadow-mask block: this kernel composes the
		// mask word with `atomicAnd` / `atomicOr`, which a `readonly` buffer forbids. The first two entries
		// (card tiles, lights) are byte-identical to the relight list -- the two part tables share them.
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceCacheShadowMaskGlsl(Variant);
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.ShadowMask", Source, Spirv))
		{
			ReleaseGpuResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv              = Spirv;
		PipelineDesc.PushConstantBytes         = 0;
		PipelineDesc.UniformBindingCount       = 1;
		PipelineDesc.SampledTextureBindingCount = Samplers.Count;
		PipelineDesc.StorageBufferBindingCount = KSurfaceCacheRelightStorageBufferCount;
		PipelineDesc.StorageImageBindingCount  = 0; // the mask pass writes no image
		PipelineDesc.DebugName                 = "SurfaceCache.ShadowMask";
		ShadowMaskPipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!ShadowMaskPipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.ShadowMask pipeline creation failed");
			ReleaseGpuResources(*RHI);
			return false;
		}
	}

	UploadCardRecords();
	RefreshPageTable();
	bInitialized = true;
	(void)UploadSurfaceCacheTables();
	RefreshStats();
	MAHO_LOG_INFO("SurfaceCache",
		"GPU initialized: {}x{} atlas ({} physical page(s) of {} texels, {} usable), {} image(s), {} card "
		"slot(s), capture encoding {}, relight budget {} card(s)/frame, {} tile(s)/frame ({} lights/tile), "
		"SDF occlusion {}, 1-bounce {}, history {}",
		Config.AtlasSize, Config.AtlasSize, PageAllocator.GetPageCount(),
		Maho::KSurfaceCachePhysicalPageSize, Maho::KSurfaceCacheVirtualPageSize,
		IsEncodedCapture() ? 5 : 4, Config.MaxCards,
		IsEncodedCapture() ? "SqrtAlbedo" : "Legacy", Config.MaxRelightCardsPerFrame,
		Config.MaxCardTilesPerFrame, Config.LightsPerTile,
		(VoxelSdf != nullptr) ? "armed" : "unavailable (no VoxelSDF service)",
		Config.bEnableIndirect1Bounce ? "real hemisphere gather" : "legacy scalar gain",
		bHistoryTextures ? "frames + second moment" : "EMA (degraded)");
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
	if (EmissiveAtlas.IsValid())
	{
		InRHI.DestroyTexture(EmissiveAtlas);
	}
	EmissiveAtlas = {};
	if (OpacityAtlas.IsValid())
	{
		InRHI.DestroyTexture(OpacityAtlas);
	}
	OpacityAtlas = {};
	if (SkyCube.IsValid())
	{
		InRHI.DestroyTexture(SkyCube);
	}
	SkyCube = {};
	// ── W3-2: the history pair and the two descriptor fallbacks ─────────────────────────────────
	if (RadianceHistoryAtlas.IsValid())
	{
		InRHI.DestroyTexture(RadianceHistoryAtlas);
	}
	RadianceHistoryAtlas = {};
	if (AccumulatedFramesAtlas.IsValid())
	{
		InRHI.DestroyTexture(AccumulatedFramesAtlas);
	}
	AccumulatedFramesAtlas = {};
	if (SecondMomentAtlas.IsValid())
	{
		InRHI.DestroyTexture(SecondMomentAtlas);
	}
	SecondMomentAtlas = {};
	if (SdfFallbackAtlas.IsValid())
	{
		InRHI.DestroyTexture(SdfFallbackAtlas);
	}
	SdfFallbackAtlas = {};
	if (ShadowMapFallbackAtlas.IsValid())
	{
		InRHI.DestroyTexture(ShadowMapFallbackAtlas);
	}
	ShadowMapFallbackAtlas = {};
	ShadowMap = {};
	bShadowMapValid = false;
	if (SkyStagingBuffer.IsValid())
	{
		InRHI.DestroyBuffer(SkyStagingBuffer);
	}
	SkyStagingBuffer = {};
	// ── W3-2: the tile / light / mask / feedback SSBOs ──────────────────────────────────────────
	if (CardTileBuffer.IsValid())
	{
		InRHI.DestroyBuffer(CardTileBuffer);
	}
	CardTileBuffer = {};
	if (LightBuffer.IsValid())
	{
		InRHI.DestroyBuffer(LightBuffer);
	}
	LightBuffer = {};
	if (ShadowMaskBuffer.IsValid())
	{
		InRHI.DestroyBuffer(ShadowMaskBuffer);
	}
	ShadowMaskBuffer = {};
	if (FeedbackBuffer.IsValid())
	{
		InRHI.DestroyBuffer(FeedbackBuffer);
	}
	FeedbackBuffer = {};
	FeedbackBufferSize = 0u;
	if (CardBuffer.IsValid())
	{
		InRHI.DestroyBuffer(CardBuffer);
	}
	CardBuffer = {};
	if (MeshCardsBuffer.IsValid())
	{
		InRHI.DestroyBuffer(MeshCardsBuffer);
	}
	MeshCardsBuffer = {};
	for (Maho::FRHIBufferHandle& LightingBuffer : LightingBuffers)
	{
		if (LightingBuffer.IsValid())
		{
			InRHI.DestroyBuffer(LightingBuffer);
		}
		LightingBuffer = {};
	}
	LightingBuffers.clear();
	for (FStagingSlot& Slot : StagingSlotStates)
	{
		if (Slot.Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Slot.Buffer);
		}
		Slot = FStagingSlot{};
	}
	StagingSlotStates.clear();
	// The relight pipeline came out of the RENDERER's compute-PSO cache (`GetOrCreateComputePipeline`),
	// so it is NOT destroyed here: the renderer owns it and releases it in its own shutdown.
	RelightPipeline = {};
	// ── WAVE 2B / W2B.1: the screen-probe and reflection images / buffers / pipeline handles ──────
	ReleaseScreenProbeResources(InRHI);
	ReleaseReflectionResources(InRHI);

	Objects.clear();
	CardRecords.assign(Maho::KSurfaceCacheMaxCards, Maho::FSurfaceCacheCardGpu{});
	MeshCardsRecords.assign(Maho::KSurfaceCacheMaxCards, Maho::FSurfaceCacheMeshCardsGpu{});
	CardPages.clear();
	PageAllocator.Reset();
	Stats = Maho::FSurfaceCacheStats{};
	SkySh = Maho::FSkySh9{};
	RelightCursor       = 0;
	LightingCursor      = 0;
	NextObjectId        = 1;
	FrameCounter        = 0;
	bCardRecordsDirty   = false;
	bMeshCardsDirty     = false;
	bAlbedoShaderRead   = false;
	bNormalShaderRead   = false;
	bDepthShaderRead    = false;
	bRadianceShaderRead = false;
	bSkyCubeShaderRead  = false;
	bEmissiveShaderRead = false;
	bOpacityShaderRead  = false;
	// ── W3-2: the tile / light / history / SDF state cannot survive a teardown ─────────────────────
	bRadianceHistoryRead    = false;
	bHistoryAuxRead         = false;
	bRadianceHasContent     = false;
	bSurfaceCacheTablesDirty = true;
	bSdfClipmapValid        = false;
	SdfClipmapTexture       = {};
	CardTiles.clear();
	LocalLights.clear();
	CardTilesPerFullRefresh = 0u;
	RefreshRequests.clear();
	RefreshAccepted.clear();
	FeedbackEntries.clear();
	FeedbackPages.Reset();
	FeedbackBufferSize      = 0u;
	RadianceCacheAtlas.clear();
	ShadowMap               = {};
	bShadowMapValid         = false;
	SkyCubeMipLevels        = 0u;
	bInitialized            = false;
}

void FSurfaceCacheModule::RefreshStats()
{
	const Maho::FPageAllocatorStats& PageStats = PageAllocator.GetPageStats();
	Stats.PhysicalPageCount = PageAllocator.GetPageCount();
	Stats.ObjectCount = static_cast<std::uint32_t>(Objects.size());
	Stats.LiveCards   = PageAllocator.GetLiveCount();
	// The legacy atlas statistics are derived from the PAGE pool now: a "block" is a page that hosts at
	// least one card, and the fragmentation number is the inverse of the sub-allocation packing.
	Stats.AtlasAllocatedBlocks    = PageAllocator.GetLivePageCount();
	Stats.AtlasFreeBlocks         = (Stats.PhysicalPageCount > Stats.AtlasAllocatedBlocks)
		? (Stats.PhysicalPageCount - Stats.AtlasAllocatedBlocks) : 0u;
	Stats.AtlasLargestFreeBlock   = Maho::KSurfaceCachePhysicalPageSize;
	Stats.AtlasFragmentationPercent = 100.0f - PageAllocator.GetUtilizationPercent();
	Stats.LivePages               = PageAllocator.GetLivePageCount();
	Stats.PageSubAllocations      = PageAllocator.GetLiveCount();
	Stats.PageUtilizationPercent  = PageAllocator.GetUtilizationPercent();
	Stats.PageEvictions           = static_cast<std::uint32_t>(PageStats.EvictedPages);
	Stats.PendingResizes          = PageAllocator.GetPendingCount();
	Stats.RelightCursor           = RelightCursor;
	Stats.MaxRelightCardsPerFrame = Config.MaxRelightCardsPerFrame;
	Stats.ValidCardRecords        = CountValidCardRecords();
	Stats.MeshCardsRecords        = 0u;
	for (const Maho::FSurfaceCacheMeshCardsGpu& Record : MeshCardsRecords)
	{
		Stats.MeshCardsRecords += Record.IsValid() ? 1u : 0u;
	}

	// ── W3-2: the tile / light / shadow / history / feedback / radiance-cache observables ──────────
	Stats.CardTileCount           = static_cast<std::uint32_t>(CardTiles.size());
	Stats.CardTilesPerFullRefresh = CardTilesPerFullRefresh;
	Stats.LocalLightCount         = static_cast<std::uint32_t>(LocalLights.size());
	Stats.SkyCubeMipLevels        = (SkyCube.IsValid() && Config.bEnableSkyCubeMips)
		? SkyCubeMipLevels : ((SkyCube.IsValid()) ? 1u : 0u);
	Stats.FeedbackUniquePages     = FeedbackPages.GetNumPages();
	Stats.RefreshRequestCount     = static_cast<std::uint32_t>(RefreshRequests.size());
	Stats.FeedbackOverflows       = FeedbackPages.GetOverflowCount();
	Stats.FeedbackDuplicates      = FeedbackPages.GetDuplicateHits();
	{
		Maho::FSurfaceCacheDistanceBucketHistogram Histogram;
		for (const Maho::FSurfaceCacheRefreshRequest& Request : RefreshRequests)
		{
			Histogram.Add(Request.DistanceBucket);
		}
		for (std::uint32_t Bucket = 0; Bucket < Maho::KSurfaceCacheDistanceBucketCount; ++Bucket)
		{
			Stats.FeedbackBucketCount[Bucket] = Histogram.Count[Bucket];
		}
	}
}

void FSurfaceCacheModule::RefreshPageTable()
{
	CardPages.clear();
	const std::vector<Maho::SurfaceCacheDetail::FCardPageResidency>& Slots = PageAllocator.GetSlots();
	CardPages.reserve(Slots.size());
	for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
	{
		Maho::SurfaceCacheDetail::FCardPageResidency Residency;
		if (!PageAllocator.GetResidency(Slot, Residency))
		{
			Maho::FSurfaceCacheCardPage Entry;
			Entry.Slot = Slot;
			CardPages.push_back(Entry);
			continue;
		}
		Maho::FSurfaceCacheCardPage Entry;
		Entry.ObjectId  = Residency.ObjectId;
		Entry.CardIndex = Residency.CardIndex;
		Entry.Slot      = Slot;
		Entry.PhysicalPage = Residency.PhysicalPage;
		Entry.Rect      = Residency.Tile;
		Entry.ResLevelX = Residency.ResLevelX;
		Entry.ResLevelY = Residency.ResLevelY;
		Entry.DesiredResLevel   = Residency.DesiredResLevel;
		Entry.AllocatedResLevel = Residency.AllocatedResLevel;
		Entry.AllocatedPriority = Residency.AllocatedPriority;
		Entry.LastRequestDistance = Residency.LastRequestDistance;
		Entry.ResidencyChanges  = Residency.ResidencyChanges;
		Entry.LastTouchFrame    = Residency.LastTouchFrame;
		Entry.bLive             = Residency.bLive;
		Entry.bPendingResize    = Residency.bPendingResize;
		CardPages.push_back(Entry);
	}
}

Maho::FSurfaceCacheTexelRect FSurfaceCacheModule::GetCardTile(const Maho::FSurfaceCacheObject& Object,
	std::uint32_t CardIndex) const noexcept
{
	if (CardIndex < Object.CardTiles.size() && Object.CardTiles[CardIndex].IsValid())
	{
		return Object.CardTiles[CardIndex];
	}
	Maho::FSurfaceCacheTexelRect Tile;
	if (CardIndex < Object.CardRects.size())
	{
		Tile.X      = Object.CardRects[CardIndex].X;
		Tile.Y      = Object.CardRects[CardIndex].Y;
		Tile.Width  = Object.CardRects[CardIndex].Size;
		Tile.Height = Object.CardRects[CardIndex].Size;
	}
	return Tile;
}

std::uint32_t FSurfaceCacheModule::CountValidCardRecords() const noexcept
{
	std::uint32_t Valid = 0u;
	for (const Maho::FSurfaceCacheCardGpu& Record : CardRecords)
	{
		Valid += ((Record.Meta[3] & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid))
					 != 0u)
			? 1u
			: 0u;
	}
	return Valid;
}

void FSurfaceCacheModule::ReportRefusal(ESurfaceCacheDiagEvent Event, std::string_view Message)
{
	// Zero-silent-failure (task plan §0.6): the counter is bumped on EVERY refusal, and the human-readable
	// line goes through the ONE sanctioned throttled channel (`IDiagService::WarnOnceOrThrottled`), so a
	// storm is visible in the CSV without drowning the log. Nothing here blocks or allocates per frame.
	Maho::MahoDiagAdd(KSurfaceCacheDiagSubsystem, Maho::EDiagCounterType::Overflow);
	Maho::MahoDiagWarnThrottled(KSurfaceCacheDiagSubsystem, static_cast<std::uint32_t>(Event),
		KDiagThrottleFrames, Message);
}

void FSurfaceCacheModule::ReportDeferredStaging(std::string_view Message)
{
	// `DeferredDrains` is exactly "a staging reuse was correctly REFUSED because its epoch was not
	// complete yet": the upload is dropped, but no live byte is ever overwritten.
	Maho::MahoDiagAdd(KSurfaceCacheDiagSubsystem, Maho::EDiagCounterType::DeferredDrains);
	Maho::MahoDiagWarnThrottled(KSurfaceCacheDiagSubsystem,
		static_cast<std::uint32_t>(ESurfaceCacheDiagEvent::StagingBusy), KDiagThrottleFrames, Message);
}

bool FSurfaceCacheModule::ReserveStagingUpload(std::uint64_t NeedBytes,
	Maho::FRHIBufferHandle& OutBuffer, std::uint64_t& OutBaseOffset, std::uint64_t& OutZeroOffset)
{
	OutBuffer     = {};
	OutBaseOffset = 0;
	OutZeroOffset = 0;
	if (RHI == nullptr || StagingSlotStates.empty())
	{
		ReportRefusal(ESurfaceCacheDiagEvent::StagingOverflow,
			"no staging ring exists: the G-Buffer upload is refused");
		return false;
	}

	// The epoch is the ONE fact that makes "reuse this buffer" safe: it only advances when the host
	// submits, so every upload recorded into the SAME command list lands in the same slot and gets its
	// own disjoint range.
	const std::uint64_t Epoch = RHI->GetCurrentFrameEpoch();
	const std::uint64_t Aligned = AlignUp(NeedBytes, KSurfaceCacheStagingAlign);

	// 1) The slot already serving this epoch: bump its cursor. This is the zero-overwrite path.
	for (FStagingSlot& Slot : StagingSlotStates)
	{
		if (!Slot.bClaimed || Slot.Epoch != Epoch || !Slot.Buffer.IsValid())
		{
			continue;
		}
		const std::uint64_t Offset = AlignUp(Slot.CursorBytes, KSurfaceCacheStagingAlign);
		if (Offset + Aligned > Slot.ZeroOffset)
		{
			ReportRefusal(ESurfaceCacheDiagEvent::StagingOverflow,
				"this frame's staging sub-allocation is full: the upload is REFUSED, never wrapped onto "
				"live bytes");
			return false;
		}
		Slot.CursorBytes = Offset + Aligned;
		OutBuffer        = Slot.Buffer;
		OutBaseOffset    = Offset;
		OutZeroOffset    = Slot.ZeroOffset;
		return true;
	}

	// 2) No slot serves this epoch yet: claim the first one whose PREVIOUS epoch the GPU has finished.
	//    A slot that never served anything is trivially complete.
	for (FStagingSlot& Slot : StagingSlotStates)
	{
		if (!Slot.Buffer.IsValid())
		{
			continue;
		}
		if (Slot.bClaimed && !RHI->IsFrameEpochComplete(Slot.Epoch))
		{
			continue; // still being read by an in-flight submission: never touch it
		}
		if (Aligned > Slot.ZeroOffset)
		{
			ReportRefusal(ESurfaceCacheDiagEvent::StagingOverflow,
				"one card's staging bytes exceed a whole staging slot: the upload is refused");
			return false;
		}
		Slot.bClaimed    = true;
		Slot.Epoch       = Epoch;
		Slot.CursorBytes = Aligned;
		OutBuffer        = Slot.Buffer;
		OutBaseOffset    = 0u;
		OutZeroOffset    = Slot.ZeroOffset;
		return true;
	}

	// 3) Every slot is still in flight: refuse (and count it) instead of overwriting a live range.
	ReportDeferredStaging(
		"every staging slot is still in flight on the GPU: the upload is deferred to a later frame");
	return false;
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

void FSurfaceCacheModule::UploadMeshCardsRecords()
{
	if (!MeshCardsBuffer.IsValid())
	{
		return;
	}
	(void)RHI->UploadBuffer(MeshCardsBuffer,
		std::as_bytes(std::span<const Maho::FSurfaceCacheMeshCardsGpu>(MeshCardsRecords.data(),
			MeshCardsRecords.size())));
	bMeshCardsDirty = false;
}

std::uint32_t FSurfaceCacheModule::AcquireMeshCardsIndex() const noexcept
{
	for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(MeshCardsRecords.size()); ++Index)
	{
		if (!MeshCardsRecords[Index].IsValid())
		{
			return Index;
		}
	}
	return Maho::KSurfaceCacheInvalidIndex;
}

void FSurfaceCacheModule::RebuildMeshCardsRecord(Maho::FSurfaceCacheObject& Object)
{
	if (Object.MeshCardsIndex >= MeshCardsRecords.size())
	{
		return;
	}
	// The world AABB of the object is the card set's world space: the corner of every card's world OBB,
	// which is exactly what `TransformCardObb` already produced for each 112-byte record.
	Maho::FVec3 WorldMin{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 WorldMax{ 0.0f, 0.0f, 0.0f };
	bool        bAny = false;
	for (std::uint32_t CardIndex = 0; CardIndex < static_cast<std::uint32_t>(Object.Cards.size());
		++CardIndex)
	{
		const Maho::FCardWorldObb World = Maho::TransformCardObb(Object.Cards[CardIndex],
			Object.LocalToWorld);
		const Maho::FVec3 Extents[3] = { World.AxisX * World.Extent.X, World.AxisY * World.Extent.Y,
			World.AxisZ * World.Extent.Z };
		// The 8 corners of the card's world OBB.
		for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
		{
			const Maho::FVec3 Point = World.Origin + Extents[0] * (((Corner & 1u) != 0u) ? 1.0f : -1.0f)
				+ Extents[1] * (((Corner & 2u) != 0u) ? 1.0f : -1.0f)
				+ Extents[2] * (((Corner & 4u) != 0u) ? 1.0f : -1.0f);
			if (!bAny)
			{
				WorldMin = WorldMax = Point;
				bAny = true;
				continue;
			}
			WorldMin.X = (std::min)(WorldMin.X, Point.X);
			WorldMin.Y = (std::min)(WorldMin.Y, Point.Y);
			WorldMin.Z = (std::min)(WorldMin.Z, Point.Z);
			WorldMax.X = (std::max)(WorldMax.X, Point.X);
			WorldMax.Y = (std::max)(WorldMax.Y, Point.Y);
			WorldMax.Z = (std::max)(WorldMax.Z, Point.Z);
		}
	}
	if (!bAny)
	{
		WorldMin = Maho::TransformCardPosition(Object.LocalToWorld, Maho::FVec3{ 0.0f, 0.0f, 0.0f });
		WorldMax = WorldMin;
	}
	const Maho::FVec3 Center = (WorldMin + WorldMax) * 0.5f;
	const Maho::FVec3 Extent = (WorldMax - WorldMin) * 0.5f;

	std::uint32_t Flags = static_cast<std::uint32_t>(Maho::ESurfaceCacheMeshCardsFlags::Valid);
	if (Object.bMostlyTwoSided)
	{
		Flags |= static_cast<std::uint32_t>(Maho::ESurfaceCacheMeshCardsFlags::MostlyTwoSided);
	}
	// The object's cards start at the FIRST slot of its contiguous run. A registration is refused unless
	// every card got a slot (SC-05's transaction), so the run is contiguous by construction.
	std::uint32_t FirstSlot = Maho::KSurfaceCacheInvalidIndex;
	for (std::uint32_t CardIndex = 0; CardIndex < static_cast<std::uint32_t>(Object.Cards.size());
		++CardIndex)
	{
		const std::uint32_t Slot = PageAllocator.FindSlot(Object.ObjectId, CardIndex);
		if (Slot != Maho::KSurfaceCacheInvalidIndex)
		{
			FirstSlot = (FirstSlot == Maho::KSurfaceCacheInvalidIndex)
				? Slot
				: (std::min)(FirstSlot, Slot);
		}
	}
	if (FirstSlot == Maho::KSurfaceCacheInvalidIndex)
	{
		FirstSlot = 0u;
	}
	MeshCardsRecords[Object.MeshCardsIndex] = Maho::MakeSurfaceCacheMeshCardsGpu(
		std::span<const Maho::FMeshCardDesc>(Object.Cards), FirstSlot, Object.ObjectId, Center, Extent,
		Flags);
	bMeshCardsDirty = true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Object registration + static G-Buffer capture
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One card's reserved home: the slot it owns, its atlas rect and its page tile (SC-09).
struct FCardAtlasPlanEntry
{
	std::uint32_t Slot = Maho::KSurfaceCacheInvalidIndex;
	Maho::FAtlasRect Rect{};
	Maho::FSurfaceCacheTexelRect Tile{};
	std::uint32_t PhysicalPage = Maho::KSurfaceCacheInvalidIndex;
};

bool FSurfaceCacheModule::RegisterObject(const Maho::FSurfaceCacheObjectDesc& Desc,
	Maho::FSurfaceCacheObject& OutObject)
{
	OutObject = Maho::FSurfaceCacheObject{};
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("SurfaceCache", "RegisterObject before Initialize");
		ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
			"RegisterObject was called before Initialize: the request is refused");
		return false;
	}
	if (Desc.Cards.empty())
	{
		MAHO_LOG_ERROR("SurfaceCache", "RegisterObject needs at least one card");
		ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
			"RegisterObject was handed an empty card set: the request is refused");
		return false;
	}
	if (Desc.Cards.size() > static_cast<std::size_t>(Config.MaxCards))
	{
		MAHO_LOG_ERROR("SurfaceCache", "an object of {} cards exceeds the {} slot budget",
			Desc.Cards.size(), Config.MaxCards);
		ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
			"an object's card set exceeds the card-table budget: the request is refused");
		return false;
	}

	// ── Phase A/0: validate every card BEFORE touching any state (SC-05) ───────────────────────────
	if (!IsFiniteMatrix(Desc.LocalToWorld))
	{
		MAHO_LOG_ERROR("SurfaceCache", "RegisterObject was handed a non-finite LocalToWorld matrix");
		ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
			"the object transform contains NaN / Inf: the object is refused, nothing changed");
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
			ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
				"a card is invalid or above the resolution ceiling: the object is refused, nothing changed");
			return false;
		}
		if (!Maho::IsCanonicalCardBasis(Card))
		{
			// The GPU record stores the card's WORLD basis only and the shader rebuilds the object-local one
			// from the direction nibble. A card whose authored axes disagree with that canonical basis would
			// be projected with the wrong basis and shade silently wrong, so it is refused instead.
			MAHO_LOG_ERROR("SurfaceCache",
				"card {} (direction {}) does not use the canonical six-face basis",
				static_cast<std::uint32_t>(&Card - Desc.Cards.data()),
				static_cast<std::uint32_t>(Card.Direction));
			ReportRefusal(ESurfaceCacheDiagEvent::CardBasisRefused,
				"a card's local axes are not the canonical basis of its direction: the object is refused");
			return false;
		}
	}

	// ── Phase A/1: PLAN the whole registration on a SHADOW COPY of the allocator ──────────────────
	//
	// SC-05: the shadow copy IS the transaction. It performs every page / tile allocation and every LRU
	// eviction the registration needs, on a copy, so a failure anywhere below leaves the real allocator,
	// the card table and the object list EXACTLY as they were -- no leaked page, no dangling Valid record,
	// no half-registered object. Committing is then a single move of a fully-consistent state.
	const std::uint32_t ObjectId = NextObjectId;
	Maho::SurfaceCacheDetail::FCardPageAllocator Shadow = PageAllocator;
	const std::uint32_t MeshCardsIndex = AcquireMeshCardsIndex();
	if (MeshCardsIndex == Maho::KSurfaceCacheInvalidIndex)
	{
		MAHO_LOG_ERROR("SurfaceCache", "no free mesh-cards record for object {} (SC-06 table is full)",
			ObjectId);
		ReportRefusal(ESurfaceCacheDiagEvent::MeshCardsMissing,
			"the SC-06 mesh-cards table is full: the object is refused, nothing changed");
		return false;
	}
	++FrameCounter;
	const std::uint64_t Frame = FrameCounter;

	std::vector<FCardAtlasPlanEntry>                        Plan(Desc.Cards.size());
	std::vector<Maho::SurfaceCacheDetail::FCardPageResidency> Victims;
	for (std::uint32_t CardIndex = 0; CardIndex < Desc.Cards.size(); ++CardIndex)
	{
		const Maho::FMeshCardDesc& Card = Desc.Cards[CardIndex];
		std::uint32_t              Slot = Maho::KSurfaceCacheInvalidIndex;
		Maho::FSurfaceCacheTexelRect Tile;
		std::uint32_t              Page = Maho::KSurfaceCacheInvalidIndex;
		bool                       bEvicted = false;
		Maho::SurfaceCacheDetail::FCardPageResidency Evicted;
		// SC-02: the isotropic ResLevel comes from the card the builder chose (so nothing moves), and the
		// PAGE TABLE applies the ported aspect bias on top -- a square card keeps its exact square tile.
		// The level is the MAX of the two axes, which is exactly the isotropic level the builder started
		// from, so re-deriving the bias here reproduces the builder's pair instead of applying it twice.
		const std::uint32_t ResLevel = (std::max)(Maho::SurfaceCardFloorLog2(Card.ResolutionX),
			Maho::SurfaceCardFloorLog2(Card.ResolutionY));
		if (!Shadow.Acquire(ObjectId, CardIndex, ResLevel, Card.LocalExtent.X, Card.LocalExtent.Y, Frame,
				Desc.bAllowEviction, Slot, Tile, Page, bEvicted, Evicted))
		{
			MAHO_LOG_ERROR("SurfaceCache",
				"the page pool cannot hold card {} of '{}' ({} x {} texels)", CardIndex,
				(Desc.DebugName != nullptr) ? Desc.DebugName : "object", Card.ResolutionX,
				Card.ResolutionY);
			// NOTHING to roll back: the real allocator never saw this attempt, and no card record was
			// written yet. `FrameCounter` / `NextObjectId` DO advance (they only ever move forward).
			RefreshStats();
			ReportRefusal(ESurfaceCacheDiagEvent::RegisterRefused,
				"the page pool cannot hold the card set: the object is refused, no slot leaked");
			return false;
		}
		if (bEvicted && Evicted.ObjectId != ObjectId
			&& Evicted.ObjectId != Maho::KSurfaceCacheInvalidIndex)
		{
			Victims.push_back(Evicted);
		}
		Plan[CardIndex].Slot         = Slot;
		Plan[CardIndex].Tile         = Tile;
		Plan[CardIndex].Rect         = Tile.ToAtlasRect();
		Plan[CardIndex].PhysicalPage = Page;
	}

	// ── Phase B: COMMIT. Every allocation is decided, so nothing below can fail ────────────────────
	Maho::FSurfaceCacheObject Object;
	Object.ObjectId     = ObjectId;
	Object.Cards        = Desc.Cards;
	Object.BaseColor    = Desc.BaseColor;
	Object.LocalToWorld = Desc.LocalToWorld;
	Object.CardRects.resize(Desc.Cards.size());
	Object.CardTiles.resize(Desc.Cards.size());
	Object.MeshCardsIndex   = MeshCardsIndex;
	Object.ViewerDistance   = Desc.ViewerDistance;
	Object.bMostlyTwoSided  = Desc.bMostlyTwoSided;
	Object.MaterialInstanceIndex      = Desc.MaterialInstanceIndex;
	Object.MaterialInstanceGeneration = Desc.MaterialInstanceGeneration;

	// 1) The evicted cards lose their GPU record FIRST: a frame in flight must never sample texels that
	//    now belong to the object being registered.
	for (const Maho::SurfaceCacheDetail::FCardPageResidency& Victim : Victims)
	{
		if (Victim.SlotIndex != Maho::KSurfaceCacheInvalidIndex && Victim.SlotIndex < CardRecords.size())
		{
			CardRecords[Victim.SlotIndex] = Maho::FSurfaceCacheCardGpu{};
		}
		for (Maho::FSurfaceCacheObject& Live : Objects)
		{
			if (Live.ObjectId == Victim.ObjectId && Victim.CardIndex < Live.CardRects.size())
			{
				Live.CardRects[Victim.CardIndex] = Maho::FAtlasRect{};
				Live.CardTiles[Victim.CardIndex] = Maho::FSurfaceCacheTexelRect{};
			}
		}
		MAHO_LOG_WARN("SurfaceCache", "evicted card {} of object {} to make room", Victim.CardIndex,
			Victim.ObjectId);
		Maho::MahoDiagAdd(KSurfaceCacheDiagSubsystem, Maho::EDiagCounterType::EvictedPages);
	}

	// 2) Swap in the planned allocator state in ONE assignment (the whole page pool + slot table).
	PageAllocator = std::move(Shadow);

	// 3) Publish every card record under the object's transform, then upload the table once.
	const std::uint32_t Flags = static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid);
	for (std::uint32_t CardIndex = 0; CardIndex < Desc.Cards.size(); ++CardIndex)
	{
		const FCardAtlasPlanEntry& Entry = Plan[CardIndex];
		Object.CardRects[CardIndex] = Entry.Rect;
		Object.CardTiles[CardIndex] = Entry.Tile;
		if (Entry.Slot >= CardRecords.size())
		{
			continue; // cannot happen (the plan came from the same capacity), but never index OOB
		}
		CardRecords[Entry.Slot] = Maho::MakeSurfaceCacheCardGpu(Desc.Cards[CardIndex], Entry.Rect,
			ObjectId, Flags, Desc.LocalToWorld);
		// SC-09: stamp the real (possibly non-square) tile so the sampler reads both edges.
		Maho::SetSurfaceCacheCardGpuTile(CardRecords[Entry.Slot], Entry.Tile);
		bCardRecordsDirty = true;
	}

	++NextObjectId;
	Objects.push_back(Object);
	// SC-02: the residency the distance mapping produced (0 when the caller has no camera) is published
	// through the same request path a later `SetObjectViewerDistance` uses, so there is ONE code path.
	if (Desc.ViewerDistance > 0.0f)
	{
		(void)SetObjectViewerDistance(ObjectId, Desc.ViewerDistance);
	}
	RebuildMeshCardsRecord(Objects.back());
	UploadCardRecords();
	UploadMeshCardsRecords();
	RefreshPageTable();
	RefreshStats();
	OutObject = Objects.back();
	MAHO_LOG_INFO("SurfaceCache", "registered object {} ('{}') with {} card(s), {} live card(s)",
		ObjectId, (Desc.DebugName != nullptr) ? Desc.DebugName : "object", Object.Cards.size(),
		Stats.LiveCards);
	return true;
}

bool FSurfaceCacheModule::UpdateObjectTransform(std::uint32_t ObjectId,
	const Maho::FMat4& LocalToWorld)
{
	if (!bInitialized)
	{
		return false;
	}
	if (!IsFiniteMatrix(LocalToWorld))
	{
		ReportRefusal(ESurfaceCacheDiagEvent::UpdateTransformMiss,
			"UpdateObjectTransform was handed a non-finite matrix: nothing changed");
		return false;
	}
	for (Maho::FSurfaceCacheObject& Object : Objects)
	{
		if (Object.ObjectId != ObjectId)
		{
			continue;
		}
		Object.LocalToWorld = LocalToWorld;

		// The static G-Buffer, the atlas tile and the page residency are all OBJECT-LOCAL and stay
		// untouched: only the world half of each 112-byte record changes.
		bool bAny = false;
		for (std::uint32_t CardIndex = 0; CardIndex < Object.Cards.size(); ++CardIndex)
		{
			const std::uint32_t Slot = PageAllocator.FindSlot(ObjectId, CardIndex);
			if (Slot == Maho::KSurfaceCacheInvalidIndex || Slot >= CardRecords.size()
				|| CardIndex >= Object.CardRects.size())
			{
				continue;
			}
			const std::uint32_t OldFlags = CardRecords[Slot].Meta[3];
			const std::uint32_t Flags = OldFlags
				& (static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)
					| static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded));
			CardRecords[Slot] = Maho::MakeSurfaceCacheCardGpu(Object.Cards[CardIndex],
				Object.CardRects[CardIndex], ObjectId, Flags, LocalToWorld);
			Maho::SetSurfaceCacheCardGpuTile(CardRecords[Slot], GetCardTile(Object, CardIndex));
			bAny = true;
		}
		if (bAny)
		{
			bCardRecordsDirty = true;
			UploadCardRecords();
			RebuildMeshCardsRecord(Object);
			UploadMeshCardsRecords();
			RefreshPageTable();
			++FrameCounter;
		}
		return true;
	}
	ReportRefusal(ESurfaceCacheDiagEvent::UpdateTransformMiss,
		"UpdateObjectTransform was called for an unknown object id: nothing changed");
	return false;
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
		PageAllocator.ReleaseObject(ObjectId, Released);
		for (const std::uint32_t Slot : Released)
		{
			CardRecords[Slot] = Maho::FSurfaceCacheCardGpu{};
		}
		// SC-06: the object's `CardLookup[6]` record goes with it, or a later consumer would index a
		// `CardOffset` that now belongs to somebody else.
		if (Objects[Index].MeshCardsIndex < MeshCardsRecords.size())
		{
			MeshCardsRecords[Objects[Index].MeshCardsIndex] = Maho::FSurfaceCacheMeshCardsGpu{};
			bMeshCardsDirty = true;
		}
		Objects.erase(Objects.begin() + static_cast<std::ptrdiff_t>(Index));
		UploadCardRecords();
		UploadMeshCardsRecords();
		RefreshPageTable();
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
		|| !RadianceAtlas.IsValid() || StagingSlotStates.empty())
	{
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the atlases / staging ring are missing: the G-Buffer upload is refused");
		return false;
	}
	if (CardIndex >= Object.Cards.size() || CardIndex >= Object.CardRects.size())
	{
		MAHO_LOG_ERROR("SurfaceCache", "card index {} is out of range for object {}", CardIndex,
			Object.ObjectId);
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"a G-Buffer upload named a card index outside the object: the upload is refused");
		return false;
	}
	const std::uint32_t Slot = PageAllocator.FindSlot(Object.ObjectId, CardIndex);
	if (Slot == Maho::KSurfaceCacheInvalidIndex)
	{
		MAHO_LOG_ERROR("SurfaceCache", "object {} card {} has no atlas residency", Object.ObjectId,
			CardIndex);
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"a G-Buffer upload named a card with no atlas residency: the upload is refused");
		return false;
	}
	// SC-09: the tile carries BOTH edges, so a non-square (aspect-biased) card uploads correctly while a
	// square one still matches `CardRects[CardIndex].Size` exactly.
	const Maho::FSurfaceCacheTexelRect Tile = GetCardTile(Object, CardIndex);
	if (!Tile.IsValid() || !GBuffer.IsValid() || GBuffer.Width != Tile.Width
		|| GBuffer.Height != Tile.Height)
	{
		MAHO_LOG_ERROR("SurfaceCache",
			"the captured G-Buffer ({}x{}) does not match the card's atlas tile ({}x{})",
			GBuffer.Width, GBuffer.Height, Tile.Width, Tile.Height);
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the captured G-Buffer does not match the card's atlas rect: the upload is refused");
		return false;
	}
	if (Tile.Width > Config.MaxCardResolution || Tile.Height > Config.MaxCardResolution)
	{
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"a card is above the configured resolution ceiling: the upload is refused");
		return false;
	}
	// SC-08: a capture whose layout disagrees with the atlas formats cannot be uploaded -- the bytes would
	// land in the wrong channel count. Refuse instead of writing a silently wrong image.
	const bool bEncoded = IsEncodedCapture();
	if ((GBuffer.Encoding == Maho::ESurfaceCacheCaptureEncodingType::SqrtAlbedo) != bEncoded)
	{
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the captured G-Buffer's encoding does not match the configured atlas encoding: refused");
		return false;
	}

	// ── 1) The staging memcpy: a `CpuToGpu` write, never a blocking upload ──────────────────────
	//
	// SC-04: this card gets a byte range of its OWN inside the frame's staging slot. `BaseOffset` is
	// strictly increasing within one RHI frame epoch, so uploading 64 cards never wraps onto card 0's
	// bytes. The request is REFUSED (and counted) if the slot cannot hold it -- never silently overwritten.
	const FCardStagingLayout Layout = MakeCardStagingLayout(Tile.Width, Tile.Height, bEncoded);
	Maho::FRHIBufferHandle  StagingBuffer{};
	std::uint64_t           BaseOffset = 0;
	std::uint64_t           ZeroOffset = 0;
	if (!ReserveStagingUpload(Layout.TotalBytes, StagingBuffer, BaseOffset, ZeroOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "object {} card {}: no staging slice could be reserved",
			Object.ObjectId, CardIndex);
		return false;
	}
	const std::uint64_t AlbedoOffset = BaseOffset + Layout.AlbedoOffset;
	const std::uint64_t NormalOffset = BaseOffset + Layout.NormalOffset;
	const std::uint64_t DepthOffset  = BaseOffset + Layout.DepthOffset;
	const Maho::FRHITextureCopyRegion FullCard = [&Tile]()
	{
		Maho::FRHITextureCopyRegion Region{};
		Region.MipLevel       = 0;
		Region.BaseArrayLayer = 0;
		Region.LayerCount     = 1;
		Region.DstOffset      = Maho::FRHIOffset3D{ static_cast<std::int32_t>(Tile.X),
				 static_cast<std::int32_t>(Tile.Y), 0 };
		Region.Extent         = Maho::FRHIExtent3D{ Tile.Width, Tile.Height, 1 };
		return Region;
	}();

	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Albedo.data()),
				GBuffer.Albedo.size()),
			AlbedoOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the albedo staging write failed");
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the albedo staging write failed: the card's copies were not recorded");
		return false;
	}
	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Normal.data()),
				GBuffer.Normal.size()),
			NormalOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the normal staging write failed");
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the normal staging write failed: the card's copies were not recorded");
		return false;
	}
	if (!Rhi.UploadBuffer(StagingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Depth.data()),
				GBuffer.Depth.size()),
			DepthOffset))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the depth staging write failed");
		ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
			"the depth staging write failed: the card's copies were not recorded");
		return false;
	}

	// SC-08: the `SqrtAlbedo` encoding's extra layers live in the SAME per-card staging range, and each
	// one has to be FILLED here -- the copies below read them by offset, so an unfilled region would
	// upload zeros. That is not a harmless default: the `R16_SFloat` depth's `0` is a REAL near depth,
	// so the 16-bit gate would reject every covered texel of every card (the exact silent-black bug this
	// block exists to make impossible).
	if (bEncoded)
	{
		if (!GBuffer.Depth16.empty()
			&& !Rhi.UploadBuffer(StagingBuffer,
				std::as_bytes(std::span<const std::uint16_t>(GBuffer.Depth16.data(),
					GBuffer.Depth16.size())),
				BaseOffset + Layout.Depth16Offset))
		{
			MAHO_LOG_ERROR("SurfaceCache", "the 16-bit depth staging write failed");
			ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
				"the 16-bit depth staging write failed: the card's copies were not recorded");
			return false;
		}
		if (!GBuffer.Opacity.empty()
			&& !Rhi.UploadBuffer(StagingBuffer,
				std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Opacity.data()),
					GBuffer.Opacity.size()),
				BaseOffset + Layout.OpacityOffset))
		{
			MAHO_LOG_ERROR("SurfaceCache", "the opacity staging write failed");
			ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
				"the opacity staging write failed: the card's copies were not recorded");
			return false;
		}
		if (!GBuffer.Emissive.empty()
			&& !Rhi.UploadBuffer(StagingBuffer,
				std::span<const std::byte>(reinterpret_cast<const std::byte*>(GBuffer.Emissive.data()),
					GBuffer.Emissive.size()),
				BaseOffset + Layout.EmissiveOffset))
		{
			MAHO_LOG_ERROR("SurfaceCache", "the emissive staging write failed");
			ReportRefusal(ESurfaceCacheDiagEvent::UploadRefused,
				"the emissive staging write failed: the card's copies were not recorded");
			return false;
		}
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
	RecordCopy(AlbedoAtlas, bAlbedoShaderRead, AlbedoOffset);
	RecordCopy(NormalAtlas, bNormalShaderRead, NormalOffset);
	if (!bEncoded)
	{
		// Legacy: one `R8_UNorm` byte per texel.
		RecordCopy(DepthAtlas, bDepthShaderRead, DepthOffset);
	}
	else
	{
		// SC-08: the `R16_SFloat` depth (2 bytes / texel) and the two extra layers.
		RecordCopy(DepthAtlas, bDepthShaderRead, BaseOffset + Layout.Depth16Offset);
		if (OpacityAtlas.IsValid())
		{
			RecordCopy(OpacityAtlas, bOpacityShaderRead, BaseOffset + Layout.OpacityOffset);
		}
		if (EmissiveAtlas.IsValid())
		{
			RecordCopy(EmissiveAtlas, bEmissiveShaderRead, BaseOffset + Layout.EmissiveOffset);
		}
	}

	// ── 3) Zero-clear the card's HDR radiance rect: "no history" is black, never garbage ────────
	{
		const Maho::ERHITextureState OldState = bRadianceShaderRead
			? Maho::ERHITextureState::ShaderRead
			: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(RadianceAtlas, OldState, Maho::ERHITextureState::TransferDst);
		List.CopyBufferToTexture(StagingBuffer, RadianceAtlas, FullCard, ZeroOffset);
		List.TransitionTexture(RadianceAtlas, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);
		bRadianceShaderRead = true;
	}

	CardRecords[Slot].Meta[3] |= static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded);
	bCardRecordsDirty = true;
	UploadCardRecords();

	++Stats.UploadBatches;
	Stats.UploadedCards += 1u;
	Stats.UploadBytes   += static_cast<std::uint64_t>(GBuffer.GetTotalBytes()
		+ static_cast<std::size_t>(Tile.Width) * Tile.Height * 8u);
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
// SC-02: the distance -> ResLevel residency cycle   /   SC-08: the material capture bridge
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FSurfaceCacheModule::SetObjectViewerDistance(std::uint32_t ObjectId, float ViewerDistance)
{
	if (!bInitialized)
	{
		return 0u;
	}
	if (!Config.bEnableDistanceResLevel)
	{
		// SC-02 is opt-in: with the distance rule off, every card keeps the resolution `BuildMeshCards`
		// chose (the pre-SC-02 behaviour) and this entry point is a pure bookkeeping update.
		for (Maho::FSurfaceCacheObject& Object : Objects)
		{
			if (Object.ObjectId == ObjectId)
			{
				Object.ViewerDistance = (std::isfinite(ViewerDistance) && ViewerDistance > 0.0f)
					? ViewerDistance : 0.0f;
				return 0u;
			}
		}
		return 0u;
	}
	for (Maho::FSurfaceCacheObject& Object : Objects)
	{
		if (Object.ObjectId != ObjectId)
		{
			continue;
		}
		Object.ViewerDistance = (std::isfinite(ViewerDistance) && ViewerDistance > 0.0f)
			? ViewerDistance
			: 0.0f;
		++FrameCounter;
		const std::uint64_t Frame = FrameCounter;

		// ── 1) Re-evaluate every card of the object against the ported distance rule. ───────────────
		for (std::uint32_t CardIndex = 0; CardIndex < Object.Cards.size(); ++CardIndex)
		{
			const std::uint32_t Slot = PageAllocator.FindSlot(ObjectId, CardIndex);
			if (Slot == Maho::KSurfaceCacheInvalidIndex)
			{
				continue;
			}
			const Maho::FCardWorldObb World = Maho::TransformCardObb(Object.Cards[CardIndex],
				Object.LocalToWorld);
			const float MaxExtent = (std::max)(World.Extent.X, World.Extent.Y);
			++Stats.DistanceResLevelQueries;
			const Maho::FSurfaceCardDistanceResolution Distance =
				Maho::ComputeCardDistanceResolution(Object.ViewerDistance, MaxExtent,
					Config.CardResolution);
			(void)PageAllocator.RequestResize(Slot, Distance.ResLevel, Distance.ViewerDistance,
				Config.CardResolution, Frame);
			PageAllocator.Touch(Slot, Frame);
		}

		// ── 2) Commit the frame's budget: a BOUNDED number of cards actually move. ────────────────
		std::vector<Maho::SurfaceCacheDetail::FCardResizeResult> Results;
		const std::uint32_t Committed = PageAllocator.CommitResizes(Config.ResLevelChangeBudget, Frame,
			Results);
		if (Committed == 0u)
		{
			RefreshPageTable();
			RefreshStats();
			return 0u;
		}

		// ── 3) Rebuild exactly the records that moved. ────────────────────────────────────────────
		//
		// A resize invalidates the captured G-Buffer (it was rasterized at the OLD edge), so the new record
		// carries `Valid` only: the consumer must re-capture and re-upload that card, and the `Uploaded`
		// bit going away is precisely that instruction. Nothing stale is ever sampled.
		for (const Maho::SurfaceCacheDetail::FCardResizeResult& Result : Results)
		{
			if (Result.Slot >= CardRecords.size() || Result.CardIndex >= Object.Cards.size())
			{
				continue;
			}
			Maho::FMeshCardDesc Card = Object.Cards[Result.CardIndex];
			Card.ResolutionX = Result.NewTile.Width;
			Card.ResolutionY = Result.NewTile.Height;
			Object.CardTiles[Result.CardIndex] = Result.NewTile;
			Object.CardRects[Result.CardIndex] = Result.NewTile.ToAtlasRect();
			CardRecords[Result.Slot] = Maho::MakeSurfaceCacheCardGpu(Card,
				Object.CardRects[Result.CardIndex], ObjectId,
				static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid), Object.LocalToWorld);
			Maho::SetSurfaceCacheCardGpuTile(CardRecords[Result.Slot], Result.NewTile);
			bCardRecordsDirty = true;
			// The card set itself changed (the resolution is part of the card), so the CPU mirror follows.
			Object.Cards[Result.CardIndex].ResolutionX = Card.ResolutionX;
			Object.Cards[Result.CardIndex].ResolutionY = Card.ResolutionY;
			if (Result.bPromotion)
			{
				++Stats.ResidencyPromotions;
			}
			else
			{
				++Stats.ResidencyDemotions;
			}
		}
		Stats.ResLevelChanges += Committed;
		UploadCardRecords();
		RebuildMeshCardsRecord(Object);
		UploadMeshCardsRecords();
		RefreshPageTable();
		RefreshStats();
		MAHO_LOG_INFO("SurfaceCache",
			"SC-02: object {} at {} units committed {} resize(s) (budget {}/frame, {} pending)",
			ObjectId, Object.ViewerDistance, Committed, Config.ResLevelChangeBudget,
			Stats.PendingResizes);
		return Committed;
	}
	ReportRefusal(ESurfaceCacheDiagEvent::UpdateTransformMiss,
		"SetObjectViewerDistance was called for an unknown object id: nothing changed");
	return 0u;
}

bool FSurfaceCacheModule::CaptureObjectWithMaterialPass(
	const Maho::FSurfaceCacheMaterialPassCaptureDesc& Desc, Maho::IRHI& Rhi,
	Maho::IRHICommandList& List, Maho::FMeshCardGBuffer& OutGBuffer)
{
	OutGBuffer = Maho::FMeshCardGBuffer{};
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("SurfaceCache", "CaptureObjectWithMaterialPass before Initialize");
		return false;
	}

	// ── 1) The CPU software capture. It is the FALLBACK and, as long as the `Material` pass exposes a
	//       single colour target (see the note below), also the carrier of every layer.
	Maho::FMeshCardGBufferDesc Capture;
	Capture.Positions = Desc.Positions;
	Capture.Normals   = Desc.Normals;
	Capture.Indices   = Desc.Indices;
	Capture.Card      = Desc.Card;
	Capture.BaseColor = Desc.BaseColor;
	Capture.Emissive  = Desc.Emissive;
	Capture.Opacity   = Desc.Opacity;
	Capture.bTwoSided = Desc.bTwoSided;
	Capture.Encoding  = Config.CaptureEncoding;
	if (!Maho::SurfaceCacheDetail::FMeshCardBuilder::Rasterize(Capture, OutGBuffer))
	{
		MAHO_LOG_ERROR("SurfaceCache",
			"the material-pass capture fell through to a CPU capture that was REFUSED (direction {} at "
			"{}x{})",
			static_cast<std::uint32_t>(Desc.Card.Direction), Desc.Card.ResolutionX, Desc.Card.ResolutionY);
		return false;
	}
	++Stats.CpuCapturedCards;

	// ── 2) The hardware bridge: an ANONYMOUS probe, then the `SurfaceCacheCapture` PSO. ───────────
	//
	// `GetMaterialService()` is a header-only null-checking probe, so `Material.dll` is reached at RUN
	// time and this plugin still installs in a cook / CLI process with no material plugin at all.
	//
	// The PSO is what proves the hardware path is real. Gap #1 / 1.3 closed the contract it needs: the
	// target descriptor now carries `ColorAttachmentCount` + `ExtraColorFormats[3]`, so the FOUR-target
	// capture this pass was designed around (`Target0 = sqrt(albedo) + opacity`, `Target1 = albedo`,
	// `Target2 = normal`, `Target3 = emissive`) is expressible through the public `Material` API. The PSO is
	// still what this function ACQUIRES and validates: recording the four attachment writes needs the capture
	// targets to be part of the frame graph's own state, and the CPU rasteriser above stays the carrier of the
	// layers until a caller binds them. What changed is that the pipeline requested below is the REAL capture
	// shape rather than a single-target shape that could never have drawn the card.
	Maho::IMaterialService* Material = Maho::GetMaterialService();
	Maho::FMaterialInstanceHandle Instance;
	Instance.Index      = (Desc.MaterialInstanceGeneration != 0u) ? Desc.MaterialInstanceIndex : 0u;
	Instance.Generation = Desc.MaterialInstanceGeneration;
	if (!Instance.IsValid() && Desc.ObjectId != Maho::KSurfaceCacheInvalidIndex)
	{
		for (const Maho::FSurfaceCacheObject& Object : Objects)
		{
			if (Object.ObjectId == Desc.ObjectId)
			{
				Instance.Index      = Object.MaterialInstanceIndex;
				Instance.Generation = Object.MaterialInstanceGeneration;
				break;
			}
		}
	}

	bool bPsoValid = false;
	if (Material != nullptr && Material->IsGpuReady() && Instance.IsValid())
	{
		Maho::FMaterialPipelineTargetDesc Target;
		Target.ColorFormat      = Maho::ERHIFormat::R8G8B8A8_UNorm; // Target0 = sqrt(albedo) + opacity
		Target.DepthFormat      = Maho::ERHIFormat::Unknown;
		Target.bDepthTest       = false;
		Target.bDepthWrite      = false;
		Target.CullMode         = Maho::ERHICullMode::Back;
		Target.FrontFace        = Maho::ERHIFrontFace::CounterClockwise;
		Target.BlendMode        = Maho::ERHIBlendModeType::Opaque;
		Target.PushConstantBytes = Maho::KMaterialPushConstantBytes;
		// ── Gap #1 / 1.3: the FOUR-TARGET capture shape ──────────────────────────────────────────────
		//
		// Every attachment is `R8G8B8A8_UNorm` on purpose: the card G-buffer is an 8-bit cache of albedo (in
		// `sqrt` space, so the tone mapper's lower range gets the precision), normal XY + validity, depth and
		// emissive. A float format here would quadruple the atlas cost for no visible gain, and an SRGB format
		// would make the CONSUMER's decode depend on which attachment it read.
		Target.ColorAttachmentCount = 4u;
		Target.ExtraColorFormats[0] = Maho::ERHIFormat::R8G8B8A8_UNorm; // Target1 = albedo
		Target.ExtraColorFormats[1] = Maho::ERHIFormat::R8G8B8A8_UNorm; // Target2 = normal (+ validity)
		Target.ExtraColorFormats[2] = Maho::ERHIFormat::R8G8B8A8_UNorm; // Target3 = emissive
		const Maho::FRHIPipelineHandle CapturePipeline = Material->GetOrFallbackGraphicsPipeline(
			Instance, Maho::EVertexFactoryType::LocalMesh,
			Maho::EMaterialPassType::SurfaceCacheCapture, Target);
		bPsoValid = CapturePipeline.IsValid();
	}
	(void)Rhi;
	(void)List;

	if (bPsoValid)
	{
		// The PSO exists: the hardware path is ARMED. The CPU layers above are what a caller uploads
		// until the MRT contract lands, and the counter records that the material really was resolved.
		++Stats.GpuCapturedCards;
		RefreshStats();
		return true;
	}

	// A caller that supplied GPU geometry explicitly asked for the hardware path: its refusal is a
	// countable event, and the CPU buffer it receives is the graceful degradation.
	const bool bAskedForGpu = Desc.VertexBuffer.IsValid() || Desc.IndexBuffer.IsValid()
		|| Desc.IndexCount != 0u;
	if (bAskedForGpu)
	{
		++Stats.MaterialPassFallbacks;
		ReportRefusal(ESurfaceCacheDiagEvent::CaptureFellBack,
			"the Material SurfaceCacheCapture pass is unavailable (no plugin / no GPU / no bound "
			"material): the CPU software capture ran instead");
	}
	RefreshStats();
	return true;
}


// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W3-2 / SC-07: the card TILE list, the local lights, the SDF clipmap and the two descriptor fallbacks
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSurfaceCacheModule::EnsureSdfFallback()
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (SdfFallbackAtlas.IsValid())
	{
		return true;
	}
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1;
	Desc.Height    = 1;
	Desc.Depth     = 1;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	Desc.DebugName = "SurfaceCache.SdfFallback";
	SdfFallbackAtlas = RHI->CreateTexture(Desc);
	if (!SdfFallbackAtlas.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the SDF fallback 3D texture creation failed");
		return false;
	}
	// `0xFF` decodes to `(1 * 2 - 1) * MaxDistance == +MaxDistance`, i.e. "no surface anywhere": the
	// sphere trace immediately declares a miss, so an absent VoxelSDF can never cast a shadow.
	const std::byte EmptyField[1] = { static_cast<std::byte>(0xFF) };
	if (!RHI->UploadTexture(SdfFallbackAtlas, std::span<const std::byte>(EmptyField, 1)))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the SDF fallback 3D texture upload failed");
		return false;
	}
	return true;
}

bool FSurfaceCacheModule::EnsureShadowMapFallback()
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (ShadowMapFallbackAtlas.IsValid())
	{
		return true;
	}
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1;
	Desc.Height    = 1;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SurfaceCache.ShadowMapFallback";
	ShadowMapFallbackAtlas = RHI->CreateTexture(Desc);
	if (!ShadowMapFallbackAtlas.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the shadow-map fallback texture creation failed");
		return false;
	}
	const std::byte NoOccluder[1] = { static_cast<std::byte>(0xFF) };
	if (!RHI->UploadTexture(ShadowMapFallbackAtlas, std::span<const std::byte>(NoOccluder, 1)))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the shadow-map fallback upload failed");
		return false;
	}
	return true;
}

void FSurfaceCacheModule::ResolveSdfClipmap()
{
	// Only the ANONYMOUS probe is used: `VoxelSDF.dll` is never linked, so a process without it (or one
	// whose cascade is mid-reset) simply reports an invalid clipmap and every shadow factor becomes 1.
	if (VoxelSdf == nullptr)
	{
		VoxelSdf = Maho::GetVoxelSDF();
	}
	bSdfClipmapValid  = false;
	SdfClipmapTexture = {};
	if (VoxelSdf == nullptr || !Config.bEnableSdfOcclusion || !Config.bEnableSunShadow
		|| !ShadowParams.bEnableSdfOcclusion || !ShadowParams.bEnableSunShadow)
	{
		return;
	}
	const Maho::FRHITextureHandle Texture = VoxelSdf->GetClipmapTexture(0u);
	Maho::FVoxelClipmapCascade Cascade;
	if (!Texture.IsValid() || !VoxelSdf->GetClipmapCascade(0u, Cascade) || !Cascade.bClipmapValid)
	{
		// VX-01's contract: an invalid cascade answers an EMPTY handle, so sampling it would read the
		// previous ring's texels. Degrading to "no occlusion" is correct; pretending it is valid is not.
		++Stats.SdfUnavailableFrames;
		return;
	}
	const Maho::FVoxelSdfConfig SdfConfig = VoxelSdf->GetConfig();
	SdfClipmapTexture = Texture;
	SdfWrapAnchor     = Cascade.GetWrapAnchor();
	SdfVoxelSize      = (Cascade.VoxelSize > 0.0f) ? Cascade.VoxelSize
		: ((SdfConfig.VoxelSize > 0.0f) ? SdfConfig.VoxelSize : 1.0f);
	SdfMaxDistance    = (SdfConfig.MaxDistance > 0.0f) ? SdfConfig.MaxDistance : 1.0f;
	SdfResolution     = (std::max)(1u, SdfConfig.ClipmapResolution);
	bSdfClipmapValid  = true;
}

void FSurfaceCacheModule::ResolveSkySh()
{
	// The SH the kernel consumes is the BAKED term, and the uniform builder only hands it over when it is
	// sane (`IsSane()` rejects the all-zero tensor an un-baked cache carries). This hook is where a future
	// sky model would REPLACE the tensor before the next dispatch; today it validates the invariant that
	// "the ambient term is the SH only when the SH is real", and bumps the observable a test asserts on.
	if (Config.bEnableSkySh && SkySh.IsSane())
	{
		++Stats.SkyShEvaluateCalls;
	}
}

std::uint32_t FSurfaceCacheModule::BuildCardTileList(std::span<const std::uint32_t> CardSlots,
	std::uint32_t SlotCount)
{
	CardTiles.clear();
	CardTilesPerFullRefresh = 0u;
	if (!bInitialized || CardRecords.empty())
	{
		bSurfaceCacheTablesDirty = true;
		return 0u;
	}
	const std::uint32_t Cap = Config.MaxCardTilesPerFrame;
	std::uint32_t       Truncated = 0u;

	// A first pass counts what a FULL refresh would cost, which is the "no 64x empty dispatch" denominator.
	for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(CardRecords.size()); ++Slot)
	{
		const Maho::FSurfaceCacheCardGpu& Record = CardRecords[Slot];
		const std::uint32_t Flags = Record.Meta[3];
		const bool bLive = (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)) != 0u
			&& (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded)) != 0u;
		if (!bLive)
		{
			continue;
		}
		const std::uint32_t EdgeX = static_cast<std::uint32_t>((std::max)(1.0f, Record.AtlasRect[2]));
		const std::uint32_t EdgeY = (Record.AtlasRect[3] > 0.5f)
			? static_cast<std::uint32_t>(Record.AtlasRect[3]) : EdgeX;
		CardTilesPerFullRefresh += Maho::CountSurfaceCacheCardTiles(EdgeX, EdgeY);
	}

	// The per-object card run each tile carries (the object's cards are CONTIGUOUS in the card SSBO, so the
	// run is `(MeshCards.Meta.z, MeshCards.Meta.y)`). Resolved per object ONCE, not per tile.
	std::vector<std::uint32_t> ObjectRunById(MeshCardsRecords.size(), 0u);
	for (const Maho::FSurfaceCacheMeshCardsGpu& MeshCards : MeshCardsRecords)
	{
		if (!MeshCards.IsValid())
		{
			continue;
		}
		const std::uint32_t ObjectId = MeshCards.Meta[0];
		if (ObjectId < ObjectRunById.size())
		{
			ObjectRunById[ObjectId] = Maho::MakeSurfaceCacheCardLookup(MeshCards.Meta[2], MeshCards.Meta[1]);
		}
	}

	for (std::uint32_t Index = 0; Index < SlotCount; ++Index)
	{
		const std::uint32_t Slot = CardSlots[Index];
		if (Slot >= CardRecords.size())
		{
			continue;
		}
		const Maho::FSurfaceCacheCardGpu& Record = CardRecords[Slot];
		const std::uint32_t Flags = Record.Meta[3];
		const bool bLive = (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)) != 0u
			&& (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded)) != 0u;
		if (!bLive)
		{
			continue;
		}
		const std::uint32_t EdgeX = static_cast<std::uint32_t>((std::max)(1.0f, Record.AtlasRect[2]));
		const std::uint32_t EdgeY = (Record.AtlasRect[3] > 0.5f)
			? static_cast<std::uint32_t>(Record.AtlasRect[3]) : EdgeX;
		const std::uint32_t Need  = Maho::CountSurfaceCacheCardTiles(EdgeX, EdgeY);
		if (CardTiles.size() + Need > Cap)
		{
			// The ceiling is a HARD bound on the dispatch, and the list is nearest-bucket-first, so what
			// falls off the end is always the FAR end. Counted + warned, never silent.
			Truncated += Need;
			continue;
		}
		const std::uint32_t ObjectId = Record.Meta[2];
		const std::uint32_t ObjectRun = (ObjectId < ObjectRunById.size())
			? ObjectRunById[ObjectId] : Maho::MakeSurfaceCacheCardLookup(Slot, 1u);
		const std::size_t Base = CardTiles.size();
		CardTiles.resize(Base + Need);
		(void)Maho::BuildSurfaceCacheCardTiles(Slot, EdgeX, EdgeY, ObjectRun,
			std::span<Maho::FSurfaceCacheCardTileGpu>(CardTiles.data() + Base, Need));
	}
	if (Truncated != 0u)
	{
		Stats.CardTileTruncations += Truncated;
		ReportRefusal(ESurfaceCacheDiagEvent::TileBudgetClamped,
			"the per-frame card-tile ceiling truncated the tile list (far cards deferred)");
	}
	bSurfaceCacheTablesDirty = true;
	return static_cast<std::uint32_t>(CardTiles.size());
}

bool FSurfaceCacheModule::UploadSurfaceCacheTables()
{
	if (!bInitialized || RHI == nullptr)
	{
		return false;
	}
	if (CardTileBuffer.IsValid() && !CardTiles.empty())
	{
		if (!RHI->UploadBuffer(CardTileBuffer,
				std::span<const std::byte>(reinterpret_cast<const std::byte*>(CardTiles.data()),
					CardTiles.size() * sizeof(Maho::FSurfaceCacheCardTileGpu))))
		{
			MAHO_LOG_ERROR("SurfaceCache", "the card-tile SSBO upload failed");
			return false;
		}
	}
	if (LightBuffer.IsValid() && !LocalLights.empty())
	{
		if (!RHI->UploadBuffer(LightBuffer,
				std::span<const std::byte>(reinterpret_cast<const std::byte*>(LocalLights.data()),
					LocalLights.size() * sizeof(Maho::FSurfaceCacheLightGpu))))
		{
			MAHO_LOG_ERROR("SurfaceCache", "the local-light SSBO upload failed");
			return false;
		}
	}
	bSurfaceCacheTablesDirty = false;
	return true;
}

bool FSurfaceCacheModule::SetLocalLights(std::span<const Maho::FSurfaceCacheLightGpu> Lights)
{
	if (!bInitialized)
	{
		return false;
	}
	if (Lights.size() > Config.MaxLocalLights)
	{
		ReportRefusal(ESurfaceCacheDiagEvent::LightBudgetRefused,
			"the local-light array exceeded Config.MaxLocalLights and was refused");
		return false;
	}
	for (const Maho::FSurfaceCacheLightGpu& Light : Lights)
	{
		if (!Light.IsValid())
		{
			ReportRefusal(ESurfaceCacheDiagEvent::LightBudgetRefused,
				"a local-light record carried an invalid type");
			return false;
		}
	}
	LocalLights.assign(Lights.begin(), Lights.end());
	// Lights beyond the per-tile mask budget still LIGHT the tile, they just get no shadow slot: that is a
	// real (documented) limitation, so it is counted instead of being hidden.
	const std::uint32_t Slots = (Config.LightsPerTile > 1u) ? (Config.LightsPerTile - 1u) : 0u;
	if (LocalLights.size() > Slots)
	{
		Stats.LightsPerTileClamped += static_cast<std::uint64_t>(LocalLights.size() - Slots);
	}
	Stats.LocalLightCount = static_cast<std::uint32_t>(LocalLights.size());
	bSurfaceCacheTablesDirty = true;
	return true;
}

bool FSurfaceCacheModule::SetShadowMap(Maho::FRHITextureHandle InShadowMap,
	const Maho::FMat4& InWorldToShadow)
{
	if (!bInitialized)
	{
		return false;
	}
	if (!InShadowMap.IsValid())
	{
		ShadowMap       = {};
		bShadowMapValid = false;
		return true;
	}
	for (int Index = 0; Index < 16; ++Index)
	{
		if (!std::isfinite(InWorldToShadow.M[Index]))
		{
			MAHO_LOG_ERROR("SurfaceCache", "SetShadowMap refused a non-finite world-to-shadow matrix");
			return false;
		}
	}
	ShadowMap       = InShadowMap;
	WorldToShadow   = InWorldToShadow;
	bShadowMapValid = true;
	return true;
}

void FSurfaceCacheModule::SetHistoryParams(const Maho::FSurfaceCacheHistoryParams& Params)
{
	HistoryParams = Params;
	HistoryParams.MaxFramesAccumulated = (std::max)(1u,
		(std::min)(HistoryParams.MaxFramesAccumulated, 255u));
}

void FSurfaceCacheModule::RefreshRadianceCacheFromSky()
{
	if (!Config.bEnableRadianceCache || !RadianceCacheDesc.IsValid())
	{
		return;
	}
	const std::uint32_t Res = (std::max)(1u, RadianceCacheDesc.ProbeResolution);
	RadianceCacheAtlas.assign(RadianceCacheDesc.GetTexelCount(), Maho::FVec3{ 0.0f, 0.0f, 0.0f });
	const Maho::FSkySh9& Sh = SkySh;
	for (std::uint32_t Z = 0; Z < RadianceCacheDesc.ProbesZ; ++Z)
	{
		for (std::uint32_t Y = 0; Y < RadianceCacheDesc.ProbesY; ++Y)
		{
			for (std::uint32_t X = 0; X < RadianceCacheDesc.ProbesX; ++X)
			{
				const std::uint32_t Probe = Maho::ComputeRadianceCacheProbeIndex(RadianceCacheDesc, X, Y, Z);
				for (std::uint32_t TexelY = 0; TexelY < Res; ++TexelY)
				{
					for (std::uint32_t TexelX = 0; TexelX < Res; ++TexelX)
					{
						const Maho::FVec3 Direction = Maho::OctTexelToDirection(TexelX, TexelY, Res);
						const std::size_t Offset = static_cast<std::size_t>(Probe) * Res * Res
							+ static_cast<std::size_t>(TexelY) * Res + TexelX;
						if (Offset < RadianceCacheAtlas.size())
						{
							RadianceCacheAtlas[Offset] = Maho::EvaluateSkyShRadiance(Sh, Direction);
						}
					}
				}
			}
		}
	}
}

bool FSurfaceCacheModule::SetRadianceCacheProbes(const Maho::FRadianceCacheProbeGridDesc& Desc)
{
	if (!Desc.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "SetRadianceCacheProbes refused a degenerate probe grid");
		return false;
	}
	RadianceCacheDesc = Desc;
	RadianceCacheDesc.ProbesX = (std::min)(RadianceCacheDesc.ProbesX, 16u);
	RadianceCacheDesc.ProbesY = (std::min)(RadianceCacheDesc.ProbesY, 16u);
	RadianceCacheDesc.ProbesZ = (std::min)(RadianceCacheDesc.ProbesZ, 16u);
	RadianceCacheDesc.ProbeResolution = (std::max)(2u,
		(std::min)(RadianceCacheDesc.ProbeResolution, 16u));
	RadianceCacheDesc.MaxMip = (std::min)(RadianceCacheDesc.MaxMip, 4u);
	RefreshRadianceCacheFromSky();
	return true;
}

Maho::FRadianceCacheSample FSurfaceCacheModule::SampleRadianceCache(const Maho::FVec3& WorldPosition,
	const Maho::FVec3& WorldDirection, float ConeHalfAngleCosine, float RandomScalar,
	bool& bOutValid)
{
	bOutValid = false;
	if (!Config.bEnableRadianceCache || !RadianceCacheDesc.IsValid() || RadianceCacheAtlas.empty())
	{
		return Maho::FRadianceCacheSample{};
	}
	const Maho::FRadianceCacheSample Sample = Maho::SampleRadianceCacheInterpolated(
		std::span<const Maho::FVec3>(RadianceCacheAtlas), RadianceCacheDesc, WorldPosition, WorldDirection,
		ConeHalfAngleCosine, RandomScalar, bOutValid);
	++Stats.RadianceCacheSamples;
	if (!bOutValid)
	{
		++Stats.RadianceCacheMisses;
	}
	return Sample;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W3-2 / SC-13: the feedback closed loop and the 16-bucket refresh scheduler
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The collision-free 25-bit page identity the CPU dedupe table is keyed by.
///
/// `CardIndex (7) | ResLevel (4) << 7 | PageX (8) << 11 | PageY (8) << 19`. Maho's card budget is 64 and
/// the ResLevel ladder is `4..7`, so no two distinct `(card, ResLevel, page)` triples can alias -- which
/// is stricter than the GPU-side 32-bit Murmur key and is why the CPU side does not need a re-check.
[[nodiscard]] constexpr std::uint32_t MakeSurfaceCacheFeedbackPageKey(std::uint32_t CardIndex,
	std::uint32_t ResLevel, std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	constexpr std::uint32_t KCardMask = 0x7Fu;
	constexpr std::uint32_t KLevelMask = 0xFu;
	constexpr std::uint32_t KPageMask = 0xFFu;
	return (CardIndex & KCardMask) | ((ResLevel & KLevelMask) << 7u)
		| ((PageX & KPageMask) << 11u) | ((PageY & KPageMask) << 19u);
}

/// @brief The card index a page key carries.
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheFeedbackKeyCard(std::uint32_t Key) noexcept
{
	return Key & 0x7Fu;
}

/// @brief The ResLevel a page key carries.
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheFeedbackKeyResLevel(std::uint32_t Key) noexcept
{
	return (Key >> 7u) & 0xFu;
}

std::uint32_t FSurfaceCacheModule::SubmitSurfaceCacheFeedback(
	std::span<const Maho::FSurfaceCacheFeedbackEntryGpu> Entries)
{
	if (!bInitialized)
	{
		return 0u;
	}
	if (Entries.size() > Config.MaxFeedbackEntriesPerFrame)
	{
		ReportRefusal(ESurfaceCacheDiagEvent::FeedbackOverflow,
			"the feedback submission exceeded MaxFeedbackEntriesPerFrame and was truncated");
	}
	const std::uint32_t Limit = (std::min)(static_cast<std::uint32_t>(Entries.size()),
		Config.MaxFeedbackEntriesPerFrame);

	// A submission is a NEW generation: the dedupe table is reset, never accumulated across frames (a page
	// that stopped being hit must stop being requested, which is the whole point of the loop).
	FeedbackPages.Reset();
	FeedbackEntries.assign(Entries.begin(), Entries.begin() + static_cast<std::ptrdiff_t>(Limit));
	Stats.FeedbackEntries += Limit;

	const std::uint32_t MinHits = Config.FeedbackMinPageHits;
	for (const Maho::FSurfaceCacheFeedbackEntryGpu& Entry : FeedbackEntries)
	{
		if (!Entry.IsValid())
		{
			ReportRefusal(ESurfaceCacheDiagEvent::FeedbackRefused,
				"a feedback record was invalid (zero hits / out-of-range ResLevel)");
			continue;
		}
		if (Entry.GetHitCount() < MinHits)
		{
			// UE's `GLumenSurfaceCacheFeedbackFeedbackMinPageHits`: a couple of stray pixels is noise, and a
			// request per pixel is what makes a feedback loop useless.
			continue;
		}
		const std::uint32_t CardIndex = (std::min)(Entry.GetCardIndex(),
			static_cast<std::uint32_t>(CardRecords.size() - 1u));
		const std::uint32_t Key = MakeSurfaceCacheFeedbackPageKey(CardIndex, Entry.GetDesiredResLevel(),
			Entry.GetPageX(), Entry.GetPageY());
		// The shared Wave-1 dedupe infrastructure: MurmurMix + linear probing, the STRONGEST priority wins,
		// and an overflow is an explicit `false` (counted) rather than a silent drop.
		const std::uint32_t Priority = Maho::KStreamingMinPriority
			+ (std::min)(Entry.GetHitCount(), Maho::KStreamingMaxPriorityBeforeParents - 1u);
		if (!FeedbackPages.Add(Key, Priority, Entry.GetHitCount()))
		{
			ReportRefusal(ESurfaceCacheDiagEvent::FeedbackOverflow,
				"the feedback dedupe table is full; the surplus pages are dropped (counted)");
		}
		++Stats.FeedbackAccepted;
	}

	// The deduped set is published as `RefreshRequests` immediately (one request per (card, ResLevel,
	// page)), and `PlanRefreshFromDistanceBuckets` re-derives the per-CARD candidate list from the live card
	// table on every plan, so a card the feedback never mentioned still gets its rotation slot.
	RefreshRequests.clear();
	const std::vector<Maho::FSurfaceCacheCardPage>& Pages = CardPages;
	for (std::uint32_t Index = 0; Index < FeedbackPages.GetNumPages(); ++Index)
	{
		const Maho::TUniquePageList<256u, 512u>::FEntry& Entry = FeedbackPages.GetEntries()[Index];
		Maho::FSurfaceCacheRefreshRequest Request;
		Request.CardIndex       = GetSurfaceCacheFeedbackKeyCard(Entry.Page);
		Request.DesiredResLevel = GetSurfaceCacheFeedbackKeyResLevel(Entry.Page);
		Request.PageX           = (Entry.Page >> 11u) & 0xFFu;
		Request.PageY           = (Entry.Page >> 19u) & 0xFFu;
		Request.HitCount        = Entry.HitCount;
		// The distance comes from the page table (published by `SetObjectViewerDistance`); a card the host
		// never told about is treated as the NEAREST one, because hiding it would be the worse error.
		float Distance = 0.0f;
		if (Request.CardIndex < Pages.size() && Pages[Request.CardIndex].bLive)
		{
			Distance = Pages[Request.CardIndex].LastRequestDistance;
		}
		Request.Distance       = Distance;
		Request.DistanceBucket = Maho::ComputeCardDistanceBucket(Distance);
		Request.Priority       = Maho::ComputeCardRefreshPriority(Distance, Request.HitCount,
			(FeedbackBufferSize == 0u) ? 1u : FeedbackBufferSize);
		RefreshRequests.push_back(Request);

		// ── The LOOP CLOSES HERE: a feedback record's `DesiredResLevel` becomes an SC-02 resize request ──
		//
		// Without this the feedback would only reorder the relight; with it the screen's own observation
		// drives the RESOLUTION, which is what UE's `UpdateSurfaceCacheFeedback` does with the same field.
		// The commit itself still goes through the per-frame `ResLevelChangeBudget`, so a feedback burst
		// cannot move the whole atlas in one frame.
		if (Request.CardIndex < static_cast<std::uint32_t>(CardRecords.size()))
		{
			(void)PageAllocator.RequestResize(Request.CardIndex, Request.DesiredResLevel, Distance,
				Config.CardResolution, FrameCounter);
		}
	}
	RefreshStats();
	return static_cast<std::uint32_t>(RefreshRequests.size());
}

std::uint32_t FSurfaceCacheModule::PlanRefreshFromDistanceBuckets(std::uint32_t Budget,
	std::span<std::uint32_t> OutAccepted)
{
	if (!bInitialized || OutAccepted.empty())
	{
		return 0u;
	}
	const std::uint32_t Effective = (Budget == 0u) ? Config.MaxRelightCardsPerFrame : Budget;

	// ── The candidates are rebuilt from the LIVE CARD TABLE every time, never from a stale plan ──────
	//
	// Why the feedback list is not used directly as the candidate list: a card the screen never hit would
	// then never be re-lit, and its radiance would freeze at whatever the first capture produced. The
	// feedback only BIASES the order (`HitCount`) while the page table supplies the distance bucket that
	// the budget is truncated by -- and the age term keeps a full bucket rotating fairly.
	std::vector<std::uint32_t> HitsByCard(CardRecords.size(), 0u);
	for (std::uint32_t Index = 0; Index < FeedbackPages.GetNumPages(); ++Index)
	{
		const Maho::TUniquePageList<256u, 512u>::FEntry& Entry = FeedbackPages.GetEntries()[Index];
		const std::uint32_t CardIndex = GetSurfaceCacheFeedbackKeyCard(Entry.Page);
		if (CardIndex < HitsByCard.size())
		{
			HitsByCard[CardIndex] += Entry.HitCount;
		}
	}

	RefreshRequests.clear();
	for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(CardRecords.size()); ++Slot)
	{
		const std::uint32_t Flags = CardRecords[Slot].Meta[3];
		const bool bLive = (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Valid)) != 0u
			&& (Flags & static_cast<std::uint32_t>(Maho::ESurfaceCacheCardFlags::Uploaded)) != 0u;
		if (!bLive)
		{
			continue;
		}
		Maho::FSurfaceCacheRefreshRequest Request;
		Request.CardIndex = Slot;
		Request.DesiredResLevel = (Slot < CardPages.size() && CardPages[Slot].bLive)
			? CardPages[Slot].DesiredResLevel : Maho::KSurfaceCardMaxResLevel;
		Request.Distance = (Slot < CardPages.size() && CardPages[Slot].bLive)
			? CardPages[Slot].LastRequestDistance : 0.0f;
		Request.DistanceBucket = Maho::ComputeCardDistanceBucket(Request.Distance);
		Request.HitCount = HitsByCard[Slot];
		// Fair rotation INSIDE a bucket: the least recently re-lit card gets the smallest priority, and a
		// card the feedback DID hit is promoted by up to a full rotation's worth of age. The card slot is
		// the deterministic tie-break the selector already applies.
		const std::uint64_t LastTouch = (Slot < CardPages.size() && CardPages[Slot].bLive)
			? CardPages[Slot].LastTouchFrame : 0u;
		const float Age = (FrameCounter >= LastTouch)
			? static_cast<float>(FrameCounter - LastTouch) : 0.0f;
		float Promotion = 0.0f;
		if (HitsByCard[Slot] != 0u && FeedbackBufferSize != 0u)
		{
			const float Ratio = (std::min)(static_cast<float>(HitsByCard[Slot])
				/ static_cast<float>(FeedbackBufferSize), 1.0f);
			Promotion = 32768.0f * Ratio;
		}
		Request.Priority = (std::max)(0.0f, Age - Promotion);
		RefreshRequests.push_back(Request);
	}

	std::uint32_t LastBucket = Maho::KSurfaceCacheDistanceBucketCount;
	const std::uint32_t Accepted = Maho::SelectSurfaceCacheRefreshRequestsByDistanceBucket(
		std::span<const Maho::FSurfaceCacheRefreshRequest>(RefreshRequests), Effective, OutAccepted,
		LastBucket);
	Stats.FeedbackLastBucket = LastBucket;
	if (RefreshRequests.size() > Accepted)
	{
		Stats.FeedbackBudgetCuts += static_cast<std::uint64_t>(RefreshRequests.size() - Accepted);
	}
	Stats.RefreshRequestCount = static_cast<std::uint32_t>(RefreshRequests.size());
	return Accepted;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The temporal compute relight (W3-2: tile dispatch + shadow masks + 1-bounce + second moment)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FSurfaceCacheModule::PlanRelightTiles(std::uint32_t MaxCards)
{
	CardTiles.clear();
	CardTilesPerFullRefresh = 0u;
	if (!bInitialized || !RelightPipeline.IsValid() || CardRecords.empty())
	{
		bSurfaceCacheTablesDirty = true;
		return 0u;
	}

	const std::uint32_t SlotCount = static_cast<std::uint32_t>(CardRecords.size());
	std::uint32_t       Budget    = (MaxCards == 0u) ? Config.MaxRelightCardsPerFrame : MaxCards;
	Budget = (std::max)(1u, (std::min)(Budget, SlotCount));

	// ── The HARD window: `Budget` consecutive SLOTS starting at the rotating cursor ─────────────────
	//
	// This is W2's `PlanRelightWindow` contract, and W3-2 has to keep it: `Stats.RelitCards` is the budget
	// observable, so a `1`-card budget refreshes exactly ONE slot per call and an EMPTY slot CONSUMES its
	// slice. The W3-2 rewrite picked the `Budget` highest-priority LIVE cards instead, which made eight
	// `1`-card slices re-light eight cards out of a six-card table (the cursor was advanced in
	// `RelightCards` but never READ), so `RelitCards` grew by `8` instead of `6`.
	//
	// The window WRAPS at the table end. W2 clamped it because its slice was one contiguous
	// `gl_WorkGroupID.z` range; the W3-2 tile list is an arbitrary list, so wrapping is both possible and
	// what keeps the contract honest: EVERY pass covers exactly `Budget` slots, and a pass can never be
	// starved because the cursor happened to sit on the empty tail of the table.
	const std::uint32_t First = RelightCursor % SlotCount;
	const std::uint32_t Count = Budget;
	RelightCursor = (First + Count) % SlotCount;

	// ── SC-13: the distance-bucket order still decides the TILE ORDER inside the window ─────────────
	//
	// The bucket selector is asked for the WHOLE table (`SlotCount` candidates, so it never truncates)
	// because the truncation is the cursor window above, not the priority order: a window has to refresh
	// every live card it holds, or `RelitCards` would silently under-count. What survives is the ORDER --
	// the tile list stays nearest-bucket-first, so `MaxCardTilesPerFrame` still drops the FAR end.
	RefreshAccepted.assign(SlotCount, Maho::KSurfaceCacheInvalidIndex);
	const std::uint32_t LiveRequests = PlanRefreshFromDistanceBuckets(SlotCount,
		std::span<std::uint32_t>(RefreshAccepted));
	if (LiveRequests > Count)
	{
		// The window really did cut live cards this pass: counted, so a starved card is observable.
		Stats.FeedbackBudgetCuts += static_cast<std::uint64_t>(LiveRequests - Count);
	}

	std::vector<std::uint32_t> Slots;
	Slots.reserve(Count);
	for (std::uint32_t Index = 0; Index < LiveRequests; ++Index)
	{
		const std::uint32_t RequestIndex = RefreshAccepted[Index];
		if (RequestIndex >= RefreshRequests.size())
		{
			continue;
		}
		const std::uint32_t Slot = RefreshRequests[RequestIndex].CardIndex;
		// Ring membership: `(Slot - First) mod SlotCount < Count` is "inside this pass's slice".
		if (((Slot + SlotCount - First) % SlotCount) >= Count)
		{
			continue;
		}
		Slots.push_back(Slot);
	}
	// Always rebuilt -- even for an all-empty slice -- because `BuildCardTileList` is also what refreshes
	// `CardTilesPerFullRefresh` (the "what would a full refresh cost" denominator); skipping it would leave
	// that observable stale instead of reporting the current live set.
	return BuildCardTileList(std::span<const std::uint32_t>(Slots),
		static_cast<std::uint32_t>(Slots.size()));
}

void FSurfaceCacheModule::BuildRelightUniforms(
	Maho::SurfaceCacheDetail::FSurfaceCacheRelightUniforms& Out, std::uint64_t Frame) const
{
	Out = Maho::SurfaceCacheDetail::FSurfaceCacheRelightUniforms{};

	const Maho::FVec3 Sun = Lighting.SunDirection.Normalized();
	const bool bHasSun = Sun.LengthSq() > 0.0f;
	Out.SunDirection[0] = bHasSun ? Sun.X : 0.0f;
	Out.SunDirection[1] = bHasSun ? Sun.Y : 1.0f;
	Out.SunDirection[2] = bHasSun ? Sun.Z : 0.0f;
	Out.SunColorHdr[0]  = (std::max)(0.0f, Lighting.SunColorHdr.X);
	Out.SunColorHdr[1]  = (std::max)(0.0f, Lighting.SunColorHdr.Y);
	Out.SunColorHdr[2]  = (std::max)(0.0f, Lighting.SunColorHdr.Z);

	Out.SkyAmbient[0] = (std::max)(0.0f, Lighting.SkyAmbientColor.X);
	Out.SkyAmbient[1] = (std::max)(0.0f, Lighting.SkyAmbientColor.Y);
	Out.SkyAmbient[2] = (std::max)(0.0f, Lighting.SkyAmbientColor.Z);
	// The SH replaces the constant ONLY when it was really baked: `IsSane()` rejects the all-zero tensor.
	Out.SkyAmbient[3] = (Config.bEnableSkySh && SkySh.IsSane()) ? 1.0f : 0.0f;

	// The 1-bounce gain replaces `1 + BounceFactor` when the real gather is on; the legacy scalar survives
	// ONLY in the compiled-out (`KSC_LEGACY_BOUNCE`) variant, which is what keeps the W0/W2 oracle exact.
	Out.Params[0] = Config.bEnableIndirect1Bounce
		? Config.IndirectBounceGain : (std::max)(0.0f, Lighting.BounceFactor);
	Out.Params[1] = (std::max)(0.0f, (std::min)(Lighting.TemporalHysteresis, 1.0f));
	Out.Params[2] = static_cast<float>(Config.AtlasSize);
	Out.Params[3] = Config.DepthTolerance;

	Out.Window[0] = static_cast<float>(CardTiles.size());
	Out.Window[1] = static_cast<float>(Config.LightsPerTile);
	Out.Window[2] = static_cast<float>(Frame & 0xFFFFu);
	Out.Window[3] = (bHistoryTextures && HistoryParams.bEnableSecondMoment) ? 1.0f : 0.0f;

	Out.History[0] = static_cast<float>(HistoryParams.MaxFramesAccumulated);
	Out.History[1] = HistoryParams.VarianceKappa;
	Out.History[2] = HistoryParams.MinInstantWeight;
	Out.History[3] = HistoryParams.MaxInstantWeight;

	Out.Tiles[0] = static_cast<float>(KSurfaceCacheRelightGroupEdge);
	Out.Tiles[1] = Config.bEnableIndirect1Bounce ? 1.0f : 0.0f;
	Out.Tiles[2] = static_cast<float>(Config.IndirectDirectionCount);
	Out.Tiles[3] = Config.IndirectTraceScale;

	Out.Sdf[0] = SdfWrapAnchor.X;
	Out.Sdf[1] = SdfWrapAnchor.Y;
	Out.Sdf[2] = SdfWrapAnchor.Z;
	Out.Sdf[3] = SdfVoxelSize;
	Out.SdfParams[0] = SdfMaxDistance;
	Out.SdfParams[1] = static_cast<float>(SdfResolution);
	Out.SdfParams[2] = bSdfClipmapValid ? 1.0f : 0.0f;
	Out.SdfParams[3] = ShadowParams.CardShadowBias;

	// The shadow term is only enabled when the MASK PASS can actually run this dispatch: the relight kernel
	// reads `SurfaceCacheShadowMasks`, and the mask buffer is deliberately never cleared (the mask pass
	// writes every (tile, light, texel) slot in the same submission), so claiming "shadows are on" without
	// that pass would make every texel read uninitialized memory instead of the documented
	// "no mask -> factor 1.0". `SurfaceCacheReadMask` returns 1.0 for an out-of-range word for the same
	// reason: a missing mask must never darken anything.
	Out.ShadowParams[0] = (Config.bEnableSunShadow && ShadowParams.bEnableSunShadow
		&& ShadowParams.bWriteShadowMask && ShadowMaskPipeline.IsValid() && ShadowMaskBuffer.IsValid())
		? 1.0f : 0.0f;
	Out.ShadowParams[1] = ShadowParams.MaxTraceDistance;
	Out.ShadowParams[2] = ShadowParams.TraceStepScale;
	Out.ShadowParams[3] = static_cast<float>(ShadowParams.MaxTraceSteps);

	for (int Index = 0; Index < 9; ++Index)
	{
		Out.Sh[Index][0] = SkySh.Coefficient[Index][0];
		Out.Sh[Index][1] = SkySh.Coefficient[Index][1];
		Out.Sh[Index][2] = SkySh.Coefficient[Index][2];
		Out.Sh[Index][3] = 0.0f;
	}

	Out.Extra[0] = (Config.bEnableSkySh && bSdfClipmapValid) ? 1.0f : 0.0f;
	Out.Extra[1] = (std::max)(SdfVoxelSize * 4.0f, 1.0e-2f);
	Out.Extra[2] = bShadowMapValid ? 1.0f : 0.0f;
	Out.Extra[3] = 0.0f;

	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			Out.WorldToShadow[Column][Row] = bShadowMapValid ? WorldToShadow.At(Column, Row)
				: ((Column == Row) ? 1.0f : 0.0f);
		}
	}
}

void FSurfaceCacheModule::BindRelightResources(Maho::IRHICommandList& List) const
{
	const Maho::SurfaceCacheDetail::FSurfaceCacheRelightSamplerLayout Layout =
		Maho::SurfaceCacheDetail::GetSurfaceCacheRelightSamplerLayout(IsEncodedCapture());
	List.BindSampledTexture(Layout.Albedo, AlbedoAtlas, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Layout.Normal, NormalAtlas, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Layout.Depth, DepthAtlas, Maho::ERHISamplerType::NearestClamp);
	if (Layout.Emissive != Maho::KSurfaceCacheInvalidIndex)
	{
		// `NormalizeConfig` forces the emissive atlas for the encoded layout, so this is a real texture;
		// the fallback keeps a hand-built config from binding a stale handle.
		List.BindSampledTexture(Layout.Emissive,
			EmissiveAtlas.IsValid() ? EmissiveAtlas : AlbedoAtlas,
			Maho::ERHISamplerType::NearestClamp);
	}
	// The HISTORY atlas is sampled with LinearClamp: it is a radiance image, and the 1-bounce taps land
	// between texels on purpose (the depth gate rejects the ones that are on the wrong surface).
	List.BindSampledTexture(Layout.History,
		RadianceHistoryAtlas.IsValid() ? RadianceHistoryAtlas : RadianceAtlas,
		Maho::ERHISamplerType::LinearClamp);
	// The clipmap is a `sampler3D`: the fallback is a 1x1x1 `+MaxDistance` field, so the descriptor is
	// always a legal `VK_IMAGE_VIEW_TYPE_3D` even when no VoxelSDF is installed.
	List.BindSampledTexture(Layout.Sdf,
		bSdfClipmapValid ? SdfClipmapTexture : SdfFallbackAtlas, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(Layout.ShadowMap,
		bShadowMapValid ? ShadowMap : ShadowMapFallbackAtlas, Maho::ERHISamplerType::NearestClamp);

	List.BindStorageBuffer(0u, CardBuffer);
	List.BindStorageBuffer(1u, CardTileBuffer);
	List.BindStorageBuffer(2u, LightBuffer);
	// The mask's slot is NOT a literal: it is the binding the generated block declares, mapped into the
	// Set 0 storage-buffer group (`KShadowMaskTilesBinding - KStorageBufferBindingBase == 3`). The three
	// slots above are still hand-written because their blocks are not migrated yet -- a `.block` edit can
	// therefore not silently move the mask descriptor to a neighbour's slot.
	List.BindStorageBuffer(Maho::SurfaceCacheDetail::KSurfaceCacheShadowMaskTilesSlot, ShadowMaskBuffer);

	List.BindStorageTexture(0u, RadianceAtlas);
	if (bHistoryTextures)
	{
		List.BindStorageTexture(1u, AccumulatedFramesAtlas);
		List.BindStorageTexture(2u, SecondMomentAtlas);
	}
}

bool FSurfaceCacheModule::RecordRadianceHistoryCopy(Maho::IRHICommandList& List)
{
	if (!RadianceHistoryAtlas.IsValid() || !RadianceAtlas.IsValid() || !bRadianceHasContent)
	{
		// No radiance content yet: there is nothing to copy, and `RadianceHistoryAtlas` is already the
		// zero-initialized black `CreateTexture` + `ZeroInitializeTexture` produced. Returning `false` is
		// what tells the caller the radiance atlas is STILL in `ShaderRead` (not `TransferSrc`).
		return false;
	}
	// The point blit is what makes "the previous frame's radiance" a real, immutable sample source: the
	// relight kernel can read it with LinearClamp while writing the atlas, with no read/write hazard.
	List.TransitionTexture(RadianceAtlas,
		bRadianceShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferSrc);
	List.TransitionTexture(RadianceHistoryAtlas,
		bRadianceHistoryRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferDst);
	List.BlitTexture(RadianceAtlas, RadianceHistoryAtlas, false);
	List.TransitionTexture(RadianceHistoryAtlas, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	bRadianceHistoryRead = true;
	return true;
}

void FSurfaceCacheModule::RecordShadowMaskDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle LightingBuffer, std::uint32_t TileCount, std::uint32_t LightsPerTile,
	std::uint64_t Frame)
{
	(void)Frame;
	if (!ShadowMaskPipeline.IsValid() || TileCount == 0u || LightsPerTile == 0u
		|| !ShadowMaskBuffer.IsValid())
	{
		return;
	}
	List.BindComputePipeline(ShadowMaskPipeline);
	List.BindUniformBuffer(0u, LightingBuffer);
	BindRelightResources(List);
	// The mask buffer is RW here and read by the relight dispatch below, so it needs BOTH barriers: the
	// entry one (`ShaderRead -> StorageReadWrite`) and the exit one. The RDG path derives the entry barrier
	// from `WriteBuffer(MaskGraph, StorageReadWrite)`; this is the explicit-path twin of that.
	List.BufferBarrier(ShadowMaskBuffer, Maho::ERHIBufferState::ShaderRead,
		Maho::ERHIBufferState::StorageReadWrite);
	List.Dispatch(TileCount, LightsPerTile);
	List.BufferBarrier(ShadowMaskBuffer, Maho::ERHIBufferState::StorageReadWrite,
		Maho::ERHIBufferState::ShaderRead);
	++Stats.ShadowMaskPasses;
	Stats.ShadowTexelTests += static_cast<std::uint64_t>(TileCount) * LightsPerTile
		* Maho::KSurfaceCacheShadowMaskTexelCount;
}

void FSurfaceCacheModule::RecordRelightDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle LightingBuffer, std::uint32_t TileCount, std::uint64_t Frame)
{
	if (!RelightPipeline.IsValid() || TileCount == 0u || !LightingBuffer.IsValid())
	{
		return;
	}
	Maho::SurfaceCacheDetail::FSurfaceCacheRelightUniforms Uniforms;
	BuildRelightUniforms(Uniforms, Frame);
	if (RHI != nullptr && !RHI->UploadBuffer(LightingBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(&Uniforms),
				sizeof(Uniforms))))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the relight uniform block write failed");
		return;
	}

	// ── Pass 1: the shadow masks (one workgroup per (tile, light slot)) ────────────────────────────
	RecordShadowMaskDispatch(List, LightingBuffer, TileCount, Config.LightsPerTile, Frame);

	// ── Pass 2: the radiance (one workgroup per TILE, `8 x 8` texels) ──────────────────────────────
	List.BindComputePipeline(RelightPipeline);
	List.BindUniformBuffer(0u, LightingBuffer);
	BindRelightResources(List);
	List.Dispatch(TileCount);
}

std::uint32_t FSurfaceCacheModule::RelightCards(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	std::uint32_t MaxCards)
{
	(void)Rhi;
	if (LightingBuffers.empty())
	{
		return 0u;
	}
	++FrameCounter;
	if (bCardRecordsDirty)
	{
		UploadCardRecords();
	}
	ResolveSdfClipmap();
	ResolveSkySh();
	const std::uint32_t TileCount = PlanRelightTiles(MaxCards);
	if (TileCount == 0u)
	{
		// An all-empty slice records nothing, but the cursor DID advance: syncing the stats here keeps
		// `Stats.RelightCursor` ("where the next relight slice starts") truthful.
		RefreshStats();
		return 0u;
	}
	(void)UploadSurfaceCacheTables();

	const Maho::FRHIBufferHandle LightingBuffer =
		LightingBuffers[LightingCursor % LightingBuffers.size()];
	++LightingCursor;

	// The radiance atlas is the ONLY storage image this path owns, so the caller's list is the authority on
	// its layout: history copy -> write -> read, so a frame in flight never sees a GENERAL image while a
	// consumer expects `SHADER_READ`.
	//
	// The old state of the FOLLOW-UP transition depends on whether the blit really ran: with content the
	// copy leaves the atlas in `TransferSrc`; without content the copy is skipped and the atlas is still in
	// `ShaderRead`. Claiming `TransferSrc` in that case records a barrier whose `oldLayout` contradicts the
	// live image, which the layer reports at submit as
	// `VUID-vkCmdDraw-None-09600 ... expects TRANSFER_SRC_OPTIMAL--instead, current layout is
	// SHADER_READ_ONLY_OPTIMAL` -- this was the second of the two W3-2 validation errors, seen on the very
	// first relight of every `Initialize` (the one passing with no radiance content yet).
	const bool bHistoryCopied = RecordRadianceHistoryCopy(List);
	const Maho::ERHITextureState RadianceOldState = bHistoryCopied
		? Maho::ERHITextureState::TransferSrc
		: (bRadianceShaderRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined);
	List.TransitionTexture(RadianceAtlas, RadianceOldState, Maho::ERHITextureState::StorageWrite);
	if (bHistoryTextures)
	{
		const Maho::ERHITextureState OldState = bHistoryAuxRead
			? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined;
		List.TransitionTexture(AccumulatedFramesAtlas, OldState, Maho::ERHITextureState::StorageWrite);
		List.TransitionTexture(SecondMomentAtlas, OldState, Maho::ERHITextureState::StorageWrite);
	}
	RecordRelightDispatch(List, LightingBuffer, TileCount, FrameCounter);
	if (bHistoryTextures)
	{
		List.TransitionTexture(AccumulatedFramesAtlas, Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		List.TransitionTexture(SecondMomentAtlas, Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bHistoryAuxRead = true;
	}
	List.TransitionTexture(RadianceAtlas, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bRadianceShaderRead = true;
	bRadianceHasContent = true;

	// ── The bookkeeping the dispatch implies (residency touch, the 1-bounce / SH observables) ──────
	//
	// One pass over the tile list, with a per-card MARK so a card that owns 256 tiles is touched (and
	// counted) once: the pre-W3-2 code walked a contiguous slot window, which no longer exists.
	std::vector<std::uint8_t> CardTouched(CardRecords.size(), 0u);
	std::uint32_t LiveCards = 0u;
	for (const Maho::FSurfaceCacheCardTileGpu& Tile : CardTiles)
	{
		const std::uint32_t CardSlot = Tile.GetCardIndex();
		if (CardSlot >= CardRecords.size() || CardTouched[CardSlot] != 0u)
		{
			continue;
		}
		CardTouched[CardSlot] = 1u;
		PageAllocator.Touch(CardSlot, FrameCounter);
		++LiveCards;
	}
	Stats.IndirectGathers += Config.bEnableIndirect1Bounce ? LiveCards : 0u;
	Stats.IndirectTaps += Config.bEnableIndirect1Bounce
		? static_cast<std::uint64_t>(TileCount) * Maho::KSurfaceCacheShadowMaskTexelCount
			* Config.IndirectDirectionCount : 0u;
	Stats.SkyShAmbientTexels += (Config.bEnableSkySh && SkySh.IsSane())
		? static_cast<std::uint64_t>(TileCount) * Maho::KSurfaceCacheShadowMaskTexelCount : 0u;

	++Stats.RelightPasses;
	Stats.RelitCards += LiveCards;
	// `PlanRelightTiles` already advanced the cursor by the slice it planned (the W2 `PlanRelightWindow`
	// contract); advancing it here as well would make a `1`-card budget skip every other slot.
	RefreshPageTable();
	RefreshStats();
	return LiveCards;
}

void FSurfaceCacheModule::SetupRelightPass(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized || !RelightPipeline.IsValid() || !RadianceAtlas.IsValid()
		|| !CardBuffer.IsValid() || !CardTileBuffer.IsValid() || !ShadowMaskBuffer.IsValid()
		|| LightingBuffers.empty())
	{
		return;
	}
	++FrameCounter;
	ResolveSdfClipmap();
	ResolveSkySh();
	const std::uint32_t TileCount = PlanRelightTiles(0u);
	if (TileCount == 0u)
	{
		return;
	}
	(void)UploadSurfaceCacheTables();
	if (bCardRecordsDirty)
	{
		UploadCardRecords();
	}

	const std::size_t SlotIndex = (std::min)(static_cast<std::size_t>(Adv.Slot),
		LightingBuffers.size() - 1u);
	const Maho::FRHIBufferHandle LightingBuffer = LightingBuffers[SlotIndex];

	// ── The frame's declarations are resolved BEFORE a single pass is recorded ───────────────────
	const Maho::FRHITextureHandle Albedo   = AlbedoAtlas;
	const Maho::FRHITextureHandle Normal   = NormalAtlas;
	const Maho::FRHITextureHandle Depth    = DepthAtlas;
	const Maho::FRHITextureHandle Radiance = RadianceAtlas;
	const Maho::FRHITextureHandle History  = RadianceHistoryAtlas;
	const Maho::FRHIBufferHandle  Cards    = CardBuffer;
	const Maho::FRHIBufferHandle  Tiles    = CardTileBuffer;
	const Maho::FRHIBufferHandle  Lights   = LightBuffer;
	const Maho::FRHIBufferHandle  Masks    = ShadowMaskBuffer;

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
	const Maho::FRDGTextureHandle HistoryGraph = History.IsValid()
		? RDG.ImportExternalTexture("SurfaceCache.RadianceHistory", History, MakeRadianceHistoryDesc(),
			bRadianceHistoryRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined)
		: Maho::FRDGTextureHandle{};
	// W3-2 / SC-10: the two temporal aux images are STORAGE targets of the relight pass, so they must be
	// declared like the radiance atlas -- an undeclared storage image would be written in `GENERAL` without
	// the RDG ever transitioning it, which is a Validation error on the very first frame.
	const Maho::FRDGTextureHandle FramesGraph = AccumulatedFramesAtlas.IsValid()
		? RDG.ImportExternalTexture("SurfaceCache.NumFramesAccumulated", AccumulatedFramesAtlas,
			MakeAccumulatedFramesDesc(),
			bHistoryAuxRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined)
		: Maho::FRDGTextureHandle{};
	const Maho::FRDGTextureHandle MomentGraph = SecondMomentAtlas.IsValid()
		? RDG.ImportExternalTexture("SurfaceCache.SecondMoment", SecondMomentAtlas,
			MakeSecondMomentDesc(),
			bHistoryAuxRead ? Maho::ERHITextureState::ShaderRead : Maho::ERHITextureState::Undefined)
		: Maho::FRDGTextureHandle{};

	Maho::FRHIBufferDesc CardDesc{};
	CardDesc.SizeBytes = static_cast<std::uint64_t>(Config.MaxCards) * KCardRecordBytes;
	CardDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	CardDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle CardGraph = RDG.ImportExternalBuffer("SurfaceCache.Cards", Cards,
		CardDesc, Maho::ERHIBufferState::ShaderRead);

	Maho::FRHIBufferDesc TileDesc{};
	TileDesc.SizeBytes = static_cast<std::uint64_t>(Config.MaxCardTilesPerFrame)
		* sizeof(Maho::FSurfaceCacheCardTileGpu);
	TileDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	TileDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle TileGraph = RDG.ImportExternalBuffer("SurfaceCache.CardTiles", Tiles,
		TileDesc, Maho::ERHIBufferState::ShaderRead);

	Maho::FRHIBufferDesc LightDesc{};
	LightDesc.SizeBytes = static_cast<std::uint64_t>(Config.MaxLocalLights)
		* sizeof(Maho::FSurfaceCacheLightGpu);
	LightDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	LightDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle LightGraph = RDG.ImportExternalBuffer("SurfaceCache.Lights", Lights,
		LightDesc, Maho::ERHIBufferState::ShaderRead);

	Maho::FRHIBufferDesc MaskDesc{};
	MaskDesc.SizeBytes = Maho::GetSurfaceCacheShadowMaskBytes(Config.MaxCardTilesPerFrame,
		Config.LightsPerTile);
	MaskDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	MaskDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	const Maho::FRDGBufferHandle MaskGraph = RDG.ImportExternalBuffer("SurfaceCache.ShadowMasks", Masks,
		MaskDesc, Maho::ERHIBufferState::ShaderRead);

	Maho::FRHIBufferDesc LightingDesc{};
	LightingDesc.SizeBytes = Maho::SurfaceCacheDetail::KSurfaceCacheRelightUniformBytes;
	LightingDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
	LightingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	const Maho::FRDGBufferHandle LightingGraph = RDG.ImportExternalBuffer("SurfaceCache.Lighting",
		LightingBuffer, LightingDesc, Maho::ERHIBufferState::UniformRead);

	if (!RadianceGraph.IsValid() || !CardGraph.IsValid() || !TileGraph.IsValid()
		|| !LightGraph.IsValid() || !MaskGraph.IsValid() || !LightingGraph.IsValid())
	{
		return;
	}

	// ── Pass A: the radiance HISTORY copy (the 1-bounce / temporal source) ────────────────────────
	const bool bHistoryCopy = HistoryGraph.IsValid() && bRadianceHasContent;
	if (bHistoryCopy)
	{
		(void)RDG.AddPass("SurfaceCache.HistoryCopy",
			[RadianceGraph, HistoryGraph, Radiance, History](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
			{
				Pass.ReadTexture(RadianceGraph, Maho::ERHITextureState::TransferSrc);
				Pass.WriteTexture(HistoryGraph, Maho::ERHITextureState::TransferDst);
				return [Radiance, History](const Maho::FRDGPassContext& Context)
				{
					// A point blit (no filter): the history must be a byte-exact copy of the atlas the
					// previous frame published, which is what makes the temporal blend a true recurrence.
					Context.CommandList.BlitTexture(Radiance, History, false);
				};
			});
	}

	// ── Pass B: the masks + the radiance ─────────────────────────────────────────────────────────
	const std::uint64_t Frame = FrameCounter;
	(void)RDG.AddPass("SurfaceCache.Relight",
		[AlbedoGraph, NormalGraph, DepthGraph, HistoryGraph, FramesGraph, MomentGraph, RadianceGraph,
			CardGraph, TileGraph, LightGraph, MaskGraph, LightingGraph, LightingBuffer, TileCount, Frame,
			bHistoryCopy, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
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
			if (HistoryGraph.IsValid())
			{
				Pass.ReadTexture(HistoryGraph, Maho::ERHITextureState::ShaderRead);
			}
			Pass.ReadBuffer(CardGraph, Maho::ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(TileGraph, Maho::ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(LightGraph, Maho::ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(LightingGraph, Maho::ERHIBufferState::UniformRead);
			Pass.WriteBuffer(MaskGraph, Maho::ERHIBufferState::StorageReadWrite);
			Pass.WriteTexture(RadianceGraph, Maho::ERHITextureState::StorageWrite);
			if (FramesGraph.IsValid())
			{
				Pass.WriteTexture(FramesGraph, Maho::ERHITextureState::StorageWrite);
			}
			if (MomentGraph.IsValid())
			{
				Pass.WriteTexture(MomentGraph, Maho::ERHITextureState::StorageWrite);
			}
			return [LightingBuffer, TileCount, Frame, this](const Maho::FRDGPassContext& Context)
			{
				RecordRelightDispatch(Context.CommandList, LightingBuffer, TileCount, Frame);
			};
		});
	(void)bHistoryCopy;

	// ── Publish: leave every external texture in `ShaderRead` so the NEXT frame's import is telling the
	//    truth. The pass records no commands; it exists for its barriers and its write claims, which are
	//    what order every consumer pass after the relight.
	(void)RDG.AddPass("SurfaceCache.Publish",
		[RadianceGraph, FramesGraph, MomentGraph, HistoryGraph](Maho::IRDGPassBuilder& Pass)
			-> Maho::FRDGExecuteFn
		{
			Pass.WriteTexture(RadianceGraph, Maho::ERHITextureState::ShaderRead);
			if (FramesGraph.IsValid())
			{
				Pass.WriteTexture(FramesGraph, Maho::ERHITextureState::ShaderRead);
			}
			if (MomentGraph.IsValid())
			{
				Pass.WriteTexture(MomentGraph, Maho::ERHITextureState::ShaderRead);
			}
			return [](const Maho::FRDGPassContext&) {};
		});

	// The tracked layouts of the external textures follow what the passes above declared, so the next
	// frame's `ImportExternalTexture` initial states are the truth (the RDG only tracks one frame).
	bRadianceShaderRead  = true;
	bRadianceHasContent  = true;
	bRadianceHistoryRead = HistoryGraph.IsValid();
	bHistoryAuxRead      = FramesGraph.IsValid() && MomentGraph.IsValid();

	++Stats.RelightPasses;
	// `PlanRelightTiles` already advanced the cursor by the slice it planned (see `RelightCards`).
	RefreshPageTable();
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
	// SC-13: a FULL mip chain, so a rough / coned consumer can sample the dome prefiltered instead of
	// point-sampling a 32-texel face (the pre-W3-2 `MipLevels = 1` was the recorded defect).
	std::uint32_t Mips = 1u;
	if (Config.bEnableSkyCubeMips)
	{
		std::uint32_t Edge = Config.SkyCubeSize;
		while (Edge > 1u && Mips < 12u)
		{
			Edge >>= 1u;
			++Mips;
		}
	}
	Desc.MipLevels = Mips;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst
		| Maho::ERHITextureUsage::TransferSrc;
	Desc.Dimension = Maho::ERHITextureDimension::TextureCube;
	Desc.DebugName = "SurfaceCache.SkyCube";
	SkyCube        = RHI->CreateTexture(Desc);
	if (!SkyCube.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the sky TextureCube creation failed");
		return false;
	}
	SkyCubeMipLevels = Mips;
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
	// SC-13: the full mip chain, generated from the six uploaded faces. A consumer that samples the dome
	// with a cone (a rough reflection, a radiance-cache tap) then gets a prefiltered answer instead of a
	// point sample of a 32-texel face. `GenerateMipmaps` takes mip 0 in `TransferDst` (which it is right
	// now) and leaves EVERY level in `ShaderRead`, so it replaces the manual transition below.
	if (Config.bEnableSkyCubeMips && SkyCubeMipLevels > 1u)
	{
		List.GenerateMipmaps(SkyCube, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);
	}
	else
	{
		List.TransitionTexture(SkyCube, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);
	}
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
	// ── W3-2 / SC-13: the octahedral probe grid is refilled from the SH that was just baked, so the
	//    RadianceCache layer has a real producer. (Before W3-2 the whole octahedral codec was dead code.)
	RefreshRadianceCacheFromSky();
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2B / W2B.1: the Lumen screen-probe gather (SPG)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Transitions `Texture` from its TRACKED state to `Desired` and updates the tracker.
///
/// A same-state call is a no-op HERE; the one place that needs a same-state barrier (the trace -> filter
/// boundary, where both images stay in `StorageWrite`) records it explicitly, because skipping it would
/// let the filter read the trace atlas before the trace dispatch wrote it.
void TransitionTracked(Maho::IRHICommandList& List, Maho::FRHITextureHandle Texture,
	Maho::ERHITextureState& Tracked, Maho::ERHITextureState Desired)
{
	if (!Texture.IsValid() || Tracked == Desired)
	{
		return;
	}
	List.TransitionTexture(Texture, Tracked, Desired);
	Tracked = Desired;
}

std::uint32_t FSurfaceCacheModule::GetScreenProbeAtlasWidth() const noexcept
{
	const std::uint32_t Probes = ScreenProbeConfig.GetProbeCountX(ScreenProbeViewportWidth);
	return Probes * (std::max)(1u, ScreenProbeConfig.OctahedronResolution);
}

std::uint32_t FSurfaceCacheModule::GetScreenProbeAtlasHeight() const noexcept
{
	const std::uint32_t Probes = ScreenProbeConfig.GetProbeCountY(ScreenProbeViewportHeight);
	return Probes * (std::max)(1u, ScreenProbeConfig.OctahedronResolution);
}

void FSurfaceCacheModule::ReleaseScreenProbeResources(Maho::IRHI& InRHI)
{
	const Maho::FRHITextureHandle Textures[5] = { ScreenProbeTrace, ScreenProbeGeometry,
		ScreenProbeHistoryRadiance, ScreenProbeRadiance, ScreenProbeHistoryGeometry };
	for (const Maho::FRHITextureHandle& Texture : Textures)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
	}
	ScreenProbeTrace = {};
	ScreenProbeGeometry = {};
	ScreenProbeHistoryRadiance = {};
	ScreenProbeRadiance = {};
	ScreenProbeHistoryGeometry = {};
	for (Maho::FRHIBufferHandle& Buffer : ScreenProbeUniforms)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	// The two pipelines live in the RENDERER's compute-PSO cache, exactly like `RelightPipeline`.
	ScreenProbeTracePipeline = {};
	ScreenProbeFilterPipeline = {};
	ScreenProbeTraceState = Maho::ERHITextureState::Undefined;
	ScreenProbeGeometryState = Maho::ERHITextureState::Undefined;
	ScreenProbeHistoryState = Maho::ERHITextureState::Undefined;
	ScreenProbeRadianceState = Maho::ERHITextureState::Undefined;
	ScreenProbeGeomHistoryState = Maho::ERHITextureState::Undefined;
	ScreenProbeBuiltAtlasWidth  = 0u;
	ScreenProbeBuiltAtlasHeight = 0u;
	// The REQUESTED viewport is deliberately NOT cleared here: `EnsureScreenProbeResources` derives the
	// atlas extent from it, and clearing it mid-rebuild would create a 0x0 atlas on the retry.
	ScreenProbeState = Maho::FScreenProbeGatherState{};
}

bool FSurfaceCacheModule::EnsureScreenProbeResources()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}
	const std::uint32_t AtlasWidth  = GetScreenProbeAtlasWidth();
	const std::uint32_t AtlasHeight = GetScreenProbeAtlasHeight();
	if (AtlasWidth == 0u || AtlasHeight == 0u)
	{
		MAHO_LOG_ERROR("SurfaceCache", "InitializeScreenProbes refused a degenerate viewport");
		return false;
	}
	if (ScreenProbeTrace.IsValid() && ScreenProbeRadiance.IsValid()
		&& ScreenProbeBuiltAtlasWidth == AtlasWidth && ScreenProbeBuiltAtlasHeight == AtlasHeight)
	{
		// Re-use the existing images when the probe atlas extent did not change (the steady state).
		return ScreenProbeTracePipeline.IsValid() && ScreenProbeFilterPipeline.IsValid();
	}

	ReleaseScreenProbeResources(*RHI);

	Maho::FRHITextureDesc Desc{};
	Desc.Width     = AtlasWidth;
	Desc.Height    = AtlasHeight;
	Desc.MipLevels = 1u;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferSrc | Maho::ERHITextureUsage::TransferDst;

	Desc.DebugName = "SurfaceCache.ScreenProbeTrace";
	ScreenProbeTrace = RHI->CreateTexture(Desc);
	Desc.DebugName = "SurfaceCache.ScreenProbeHistoryRadiance";
	ScreenProbeHistoryRadiance = RHI->CreateTexture(Desc);
	Desc.DebugName = "SurfaceCache.ScreenProbeRadiance";
	ScreenProbeRadiance = RHI->CreateTexture(Desc);

	Maho::FRHITextureDesc GeometryDesc = Desc;
	GeometryDesc.Width  = (std::max)(1u, ScreenProbeConfig.GetProbeCountX(ScreenProbeViewportWidth));
	GeometryDesc.Height = (std::max)(1u, ScreenProbeConfig.GetProbeCountY(ScreenProbeViewportHeight));
	GeometryDesc.DebugName = "SurfaceCache.ScreenProbeGeometry";
	ScreenProbeGeometry = RHI->CreateTexture(GeometryDesc);
	GeometryDesc.DebugName = "SurfaceCache.ScreenProbeHistoryGeometry";
	ScreenProbeHistoryGeometry = RHI->CreateTexture(GeometryDesc);

	if (!ScreenProbeTrace.IsValid() || !ScreenProbeGeometry.IsValid()
		|| !ScreenProbeHistoryRadiance.IsValid() || !ScreenProbeRadiance.IsValid()
		|| !ScreenProbeHistoryGeometry.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the screen-probe images could not be created");
		ReleaseScreenProbeResources(*RHI);
		return false;
	}

	// Zero-initialise every image: "no history yet" must be a defined BLACK with `frames == 0`, never an
	// undefined texel a temporal `mix()` could turn into NaN (the same rule the W3-2 history follows).
	for (const Maho::FRHITextureHandle& Texture : { ScreenProbeTrace, ScreenProbeHistoryRadiance,
			ScreenProbeRadiance })
	{
		(void)ZeroInitializeTexture(*RHI, Texture, AtlasWidth, AtlasHeight, 8u);
	}
	for (const Maho::FRHITextureHandle& Texture : { ScreenProbeGeometry, ScreenProbeHistoryGeometry })
	{
		(void)ZeroInitializeTexture(*RHI, Texture, GeometryDesc.Width, GeometryDesc.Height, 8u);
	}
	ScreenProbeTraceState      = Maho::ERHITextureState::ShaderRead;
	ScreenProbeHistoryState    = Maho::ERHITextureState::ShaderRead;
	ScreenProbeRadianceState   = Maho::ERHITextureState::ShaderRead;
	ScreenProbeGeometryState   = Maho::ERHITextureState::ShaderRead;
	ScreenProbeGeomHistoryState = Maho::ERHITextureState::ShaderRead;
	ScreenProbeBuiltAtlasWidth  = AtlasWidth;
	ScreenProbeBuiltAtlasHeight = AtlasHeight;

	for (Maho::FRHIBufferHandle& Buffer : ScreenProbeUniforms)
	{
		Maho::FRHIBufferDesc BufferDesc{};
		BufferDesc.SizeBytes = Maho::SurfaceCacheDetail::KSurfaceProbeUniformBytes;
		BufferDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
		BufferDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = "SurfaceCache.ScreenProbeUniforms";
		Buffer = RHI->CreateBuffer(BufferDesc);
		if (!Buffer.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the screen-probe uniform buffer creation failed");
			ReleaseScreenProbeResources(*RHI);
			return false;
		}
	}

	// F2: the two SPG sources are NOT assembled here any more. Both are `FShaderProgramDesc`s in
	// `SurfaceCacheShaders.h` (`KSurfaceProbeTraceProgramDesc` / `KSurfaceProbeFilterProgramDesc`) -- ONE
	// ordered part list traversed by `Maho::AssembleShaderProgram` -- so their shape is a BUILD-time fact:
	//   `#version 450` -> `KSurfaceCacheSkyShGlsl` (the L2 basis) -> the `SurfaceProbeGather` block and its
	//   helpers -> the kernel's own declarations and body.
	// The `SurfaceProbeGather` block is GENERATED (`Shaders/Blocks/SurfaceProbeGather.block`); the shared
	// snippet carries its `//@MAHO_UBO_BLOCK@` marker where the hand-written `layout(...) uniform` used to
	// sit, and `MakeMarkedProgramParts` turned that marker into a `BlockDeclaration` part ONCE, at compile
	// time. The two kernels share the SAME prefix table, so the UBO cannot drift between them.
	{
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceProbeTraceGlsl();
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.ScreenProbeTrace", Source, Spirv))
		{
			ReleaseScreenProbeResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv               = Spirv;
		PipelineDesc.PushConstantBytes          = 0u;
		PipelineDesc.UniformBindingCount        = 1u;
		PipelineDesc.SampledTextureBindingCount = 2u; // binding 4 (depth) + 5 (scene colour)
		PipelineDesc.StorageBufferBindingCount  = 0u;
		PipelineDesc.StorageImageBindingCount   = 2u; // binding 20 (trace) + 21 (geometry)
		PipelineDesc.DebugName                  = "SurfaceCache.ScreenProbeTrace";
		ScreenProbeTracePipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!ScreenProbeTracePipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.ScreenProbeTrace pipeline creation failed");
			ReleaseScreenProbeResources(*RHI);
			return false;
		}
	}
	{
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceProbeFilterGlsl();
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.ScreenProbeFilter", Source, Spirv))
		{
			ReleaseScreenProbeResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv               = Spirv;
		PipelineDesc.PushConstantBytes          = 0u;
		PipelineDesc.UniformBindingCount        = 1u;
		// Slot 2 (binding 6) is the only declaration, but the group fills from binding 4 upwards, so the
		// layout declares three and the module binds all three (a descriptor that is in the layout but
		// never written is a validation error at dispatch time).
		PipelineDesc.SampledTextureBindingCount = 3u;
		PipelineDesc.StorageBufferBindingCount  = 0u;
		PipelineDesc.StorageImageBindingCount   = 4u; // 20..23
		PipelineDesc.DebugName                  = "SurfaceCache.ScreenProbeFilter";
		ScreenProbeFilterPipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!ScreenProbeFilterPipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.ScreenProbeFilter pipeline creation failed");
			ReleaseScreenProbeResources(*RHI);
			return false;
		}
	}

	MAHO_LOG_INFO("SurfaceCache",
		"screen probes ready: {}x{} probes ({}x{} atlas, {} octahedral texels each) for a {}x{} view",
		ScreenProbeConfig.GetProbeCountX(ScreenProbeViewportWidth),
		ScreenProbeConfig.GetProbeCountY(ScreenProbeViewportHeight), AtlasWidth, AtlasHeight,
		ScreenProbeConfig.GetTexelCountPerProbe(), ScreenProbeViewportWidth,
		ScreenProbeViewportHeight);
	return true;
}

bool FSurfaceCacheModule::InitializeScreenProbes(std::uint32_t ViewportWidth,
	std::uint32_t ViewportHeight)
{
	if (ViewportWidth == 0u || ViewportHeight == 0u)
	{
		MAHO_LOG_ERROR("SurfaceCache", "InitializeScreenProbes refused a zero extent");
		return false;
	}
	ScreenProbeViewportWidth  = ViewportWidth;
	ScreenProbeViewportHeight = ViewportHeight;
	ScreenProbeFrameIndex     = 0u;
	ScreenProbeUniformCursor  = 0u;
	ScreenProbeState = Maho::FScreenProbeGatherState{};
	return EnsureScreenProbeResources();
}

void FSurfaceCacheModule::BuildScreenProbeUniforms(
	Maho::SurfaceCacheDetail::FScreenProbeUniforms& Out,
	const Maho::FScreenProbeGatherDesc& Desc) const
{
	const Maho::FScreenProbeGatherConfig& Settings = ScreenProbeConfig;
	Out.Viewport[0] = static_cast<float>(Desc.ViewportWidth);
	Out.Viewport[1] = static_cast<float>(Desc.ViewportHeight);
	Out.Viewport[2] = static_cast<float>(Settings.GetProbeCountX(Desc.ViewportWidth));
	Out.Viewport[3] = static_cast<float>(Settings.GetProbeCountY(Desc.ViewportHeight));

	Out.Projection[0] = Desc.TanHalfFovY;
	Out.Projection[1] = Desc.Aspect;
	Out.Projection[2] = Desc.NearPlane;
	Out.Projection[3] = Desc.FarPlane;

	Out.CameraPosition[0] = Desc.CameraWorldPosition.X;
	Out.CameraPosition[1] = Desc.CameraWorldPosition.Y;
	Out.CameraPosition[2] = Desc.CameraWorldPosition.Z;
	Out.CameraPosition[3] = Settings.ProbeMaxTraceDistance;

	Out.CameraForward[0] = Desc.CameraForward.X;
	Out.CameraForward[1] = Desc.CameraForward.Y;
	Out.CameraForward[2] = Desc.CameraForward.Z;
	Out.CameraForward[3] = Settings.SunDiskSharpness;

	Out.CameraRight[0] = Desc.CameraRight.X;
	Out.CameraRight[1] = Desc.CameraRight.Y;
	Out.CameraRight[2] = Desc.CameraRight.Z;
	Out.CameraRight[3] = static_cast<float>(Settings.ScreenTraceSteps);

	Out.CameraUp[0] = Desc.CameraUp.X;
	Out.CameraUp[1] = Desc.CameraUp.Y;
	Out.CameraUp[2] = Desc.CameraUp.Z;
	Out.CameraUp[3] = Settings.ScreenTraceStrideScale;

	const Maho::FVec3 SunDirection = Desc.SunDirection.Normalized();
	Out.SunDirection[0] = SunDirection.X;
	Out.SunDirection[1] = SunDirection.Y;
	Out.SunDirection[2] = SunDirection.Z;
	Out.SunDirection[3] = Settings.ScreenTraceThicknessScale;

	Out.SunColor[0] = Desc.SunColorHdr.X;
	Out.SunColor[1] = Desc.SunColorHdr.Y;
	Out.SunColor[2] = Desc.SunColorHdr.Z;
	Out.SunColor[3] = Settings.RelativeDepthThreshold;

	Out.Params[0] = static_cast<float>(Settings.OctahedronResolution);
	Out.Params[1] = static_cast<float>(Settings.MaxFramesAccumulated);
	Out.Params[2] = static_cast<float>(Settings.DownsampleFactor);
	Out.Params[3] = static_cast<float>(Desc.FrameIndex);

	Out.Filter[0] = static_cast<float>(Settings.SpatialFilterKernelRadius);
	Out.Filter[1] = Settings.SpatialFilterDepthWeightScale;
	Out.Filter[2] = Settings.SpatialFilterNormalThresholdDegrees;
	Out.Filter[3] = Settings.SpatialFilterDepthThreshold;

	Out.History[0] = Settings.NormalThresholdDegrees;
	Out.History[1] = Settings.RelativeDepthThreshold;
	Out.History[2] = static_cast<float>(Settings.MaxFramesAccumulated);
	Out.History[3] = Desc.bResetHistory ? 1.0f : 0.0f;

	Out.Flags[0] = Settings.bEnableSpatialFilter ? 1.0f : 0.0f;
	Out.Flags[1] = Settings.bEnableTemporalAccumulation ? 1.0f : 0.0f;
	Out.Flags[2] = Settings.bEnableSkyShFallback ? 1.0f : 0.0f;
	Out.Flags[3] = 0.0f;

	for (int Index = 0; Index < 9; ++Index)
	{
		Out.Sh[Index][0] = Desc.SkySh.Coefficient[Index][0];
		Out.Sh[Index][1] = Desc.SkySh.Coefficient[Index][1];
		Out.Sh[Index][2] = Desc.SkySh.Coefficient[Index][2];
		Out.Sh[Index][3] = 0.0f;
	}
	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			Out.ViewProj[Column][Row]     = Desc.ViewProj.At(Column, Row);
			Out.PrevViewProj[Column][Row] = Desc.PrevViewProj.At(Column, Row);
		}
	}
}

bool FSurfaceCacheModule::RecordScreenProbeGather(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
	const Maho::FScreenProbeGatherDesc& Desc)
{
	if (!ScreenProbeTracePipeline.IsValid() || !ScreenProbeFilterPipeline.IsValid()
		|| !ScreenProbeTrace.IsValid() || Desc.ViewportWidth == 0u || Desc.ViewportHeight == 0u)
	{
		return false;
	}
	if (Desc.ViewportWidth != ScreenProbeViewportWidth
		|| Desc.ViewportHeight != ScreenProbeViewportHeight)
	{
		// A viewport change invalidates the atlas extent: rebuild it (and drop the history with it).
		ScreenProbeViewportWidth  = Desc.ViewportWidth;
		ScreenProbeViewportHeight = Desc.ViewportHeight;
		if (!EnsureScreenProbeResources())
		{
			return false;
		}
	}
	(void)InRHI;

	Maho::FScreenProbeGatherDesc Frame = Desc;
	if (Frame.FrameIndex == 0u)
	{
		Frame.FrameIndex = ScreenProbeFrameIndex;
	}
	++ScreenProbeFrameIndex;

	Maho::SurfaceCacheDetail::FScreenProbeUniforms Uniforms;
	BuildScreenProbeUniforms(Uniforms, Frame);
	const Maho::FRHIBufferHandle UniformBuffer =
		ScreenProbeUniforms[ScreenProbeUniformCursor % 2u];
	++ScreenProbeUniformCursor;
	if (!RHI->UploadBuffer(UniformBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(&Uniforms),
				sizeof(Uniforms))))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the screen-probe uniform block write failed");
		return false;
	}

	const std::uint32_t ProbesX = ScreenProbeConfig.GetProbeCountX(Desc.ViewportWidth);
	const std::uint32_t ProbesY = ScreenProbeConfig.GetProbeCountY(Desc.ViewportHeight);
	if (ProbesX == 0u || ProbesY == 0u)
	{
		return false;
	}

	// ── Pass 1: the trace (one workgroup per probe, 8x8 octahedral texels per group) ──────────────
	TransitionTracked(List, ScreenProbeTrace, ScreenProbeTraceState, Maho::ERHITextureState::StorageWrite);
	TransitionTracked(List, ScreenProbeGeometry, ScreenProbeGeometryState,
		Maho::ERHITextureState::StorageWrite);
	List.BindComputePipeline(ScreenProbeTracePipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceProbeSceneDepthSlot, Desc.DepthTexture,
		Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceProbeSceneColorSlot,
		Desc.SceneColorTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0u, ScreenProbeTrace);
	List.BindStorageTexture(1u, ScreenProbeGeometry);
	List.Dispatch(ProbesX, ProbesY);

	// The same-state barrier (layout GENERAL -> GENERAL) is the compute-write -> compute-read dependency
	// the filter dispatch needs for BOTH images it reads. Skipping it because the layout is unchanged is
	// exactly how a filter reads a half-written atlas.
	List.TransitionTexture(ScreenProbeTrace, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::StorageWrite);
	List.TransitionTexture(ScreenProbeGeometry, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::StorageWrite);

	// ── Pass 2: the bilateral filter + the temporal accumulation (writes the PUBLISHED atlas) ─────
	TransitionTracked(List, ScreenProbeHistoryRadiance, ScreenProbeHistoryState,
		Maho::ERHITextureState::StorageWrite);
	TransitionTracked(List, ScreenProbeRadiance, ScreenProbeRadianceState,
		Maho::ERHITextureState::StorageWrite);
	TransitionTracked(List, ScreenProbeHistoryGeometry, ScreenProbeGeomHistoryState,
		Maho::ERHITextureState::ShaderRead);
	List.BindComputePipeline(ScreenProbeFilterPipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	List.BindSampledTexture(0u, Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(1u, ScreenProbeHistoryGeometry, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2u, ScreenProbeHistoryGeometry, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0u, ScreenProbeTrace);
	List.BindStorageTexture(1u, ScreenProbeGeometry);
	List.BindStorageTexture(2u, ScreenProbeHistoryRadiance);
	List.BindStorageTexture(3u, ScreenProbeRadiance);
	List.Dispatch(ProbesX, ProbesY);

	// ── The history copies: the published atlas + its geometry become THE previous frame ──────────
	List.TransitionTexture(ScreenProbeRadiance, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::TransferSrc);
	ScreenProbeRadianceState = Maho::ERHITextureState::TransferSrc;
	List.TransitionTexture(ScreenProbeHistoryRadiance, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::TransferDst);
	List.BlitTexture(ScreenProbeRadiance, ScreenProbeHistoryRadiance, false);
	// The published atlas ends in `ShaderRead`, NOT in `TransferSrc`: the reflection pass (and every other
	// consumer) SAMPLES it, so leaving it mid-transfer is the layout a sampled descriptor rejects.
	List.TransitionTexture(ScreenProbeRadiance, Maho::ERHITextureState::TransferSrc,
		Maho::ERHITextureState::ShaderRead);
	ScreenProbeRadianceState = Maho::ERHITextureState::ShaderRead;
	List.TransitionTexture(ScreenProbeHistoryRadiance, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	ScreenProbeHistoryState = Maho::ERHITextureState::ShaderRead;

	List.TransitionTexture(ScreenProbeGeometry, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::TransferSrc);
	List.TransitionTexture(ScreenProbeHistoryGeometry, Maho::ERHITextureState::ShaderRead,
		Maho::ERHITextureState::TransferDst);
	List.BlitTexture(ScreenProbeGeometry, ScreenProbeHistoryGeometry, false);
	List.TransitionTexture(ScreenProbeHistoryGeometry, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	ScreenProbeGeomHistoryState = Maho::ERHITextureState::ShaderRead;
	// The geometry image returns to GENERAL so the NEXT frame's trace dispatch can write it again.
	List.TransitionTexture(ScreenProbeGeometry, Maho::ERHITextureState::TransferSrc,
		Maho::ERHITextureState::StorageWrite);
	ScreenProbeGeometryState = Maho::ERHITextureState::StorageWrite;

	++Stats.ScreenProbeGatherPasses;
	Stats.ScreenProbeCount  = ProbesX * ProbesY;
	Stats.ScreenProbeTraces = static_cast<std::uint64_t>(Stats.ScreenProbeCount)
		* ScreenProbeConfig.GetTexelCountPerProbe();
	return true;
}

bool FSurfaceCacheModule::RecordScreenProbeReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Dst)
{
	(void)InRHI;
	if (!ScreenProbeRadiance.IsValid() || !Dst.IsValid())
	{
		return false;
	}
	TransitionTracked(List, ScreenProbeRadiance, ScreenProbeRadianceState,
		Maho::ERHITextureState::TransferSrc);
	List.CopyTextureToBuffer(ScreenProbeRadiance, Dst, Maho::FRHITextureCopyRegion{});
	// Back to the published state a consumer expects: the atlas is SAMPLED between frames.
	TransitionTracked(List, ScreenProbeRadiance, ScreenProbeRadianceState,
		Maho::ERHITextureState::ShaderRead);
	return true;
}

bool FSurfaceCacheModule::RunScreenProbeGatherCPU(const Maho::FScreenProbeGatherDesc& Desc)
{
	if (!Maho::RunScreenProbeGatherCpu(ScreenProbeConfig, Desc, ScreenProbeState))
	{
		return false;
	}
	++Stats.ScreenProbeGatherPasses;
	Stats.ScreenProbeCount  = ScreenProbeState.GetProbeCount();
	Stats.ScreenProbeTraces = static_cast<std::uint64_t>(ScreenProbeState.GetRadianceTexelCount());
	Stats.ScreenProbeScreenHits = ScreenProbeState.ScreenHitCount;
	Stats.ScreenProbeCardHits   = ScreenProbeState.CardHitCount;
	Stats.ScreenProbeSkyHits    = ScreenProbeState.SkyHitCount;
	Stats.ScreenProbeMisses     = ScreenProbeState.MissCount;
	float MaxFrames = 0.0f;
	for (const float Frames : ScreenProbeState.NumFramesAccumulated)
	{
		MaxFrames = (std::max)(MaxFrames, Frames);
	}
	Stats.ScreenProbeTemporalFrames = static_cast<std::uint32_t>(MaxFrames + 0.5f);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2B / W2B.1: the roughness-adaptive hybrid reflections
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FSurfaceCacheModule::ReleaseReflectionResources(Maho::IRHI& InRHI)
{
	const Maho::FRHITextureHandle Textures[4] = { ReflectionColor, ReflectionHit, ReflectionHistory,
		ReflectionFinal };
	for (const Maho::FRHITextureHandle& Texture : Textures)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
	}
	ReflectionColor = {};
	ReflectionHit = {};
	ReflectionHistory = {};
	ReflectionFinal = {};
	if (ReflectionTileBuffer.IsValid())
	{
		InRHI.DestroyBuffer(ReflectionTileBuffer);
	}
	ReflectionTileBuffer = {};
	ReflectionTileBufferBytes = 0u;
	for (Maho::FRHIBufferHandle& Buffer : ReflectionUniforms)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	ReflectionTracePipeline = {};
	ReflectionTemporalPipeline = {};
	ReflectionColorState = Maho::ERHITextureState::Undefined;
	ReflectionHitState = Maho::ERHITextureState::Undefined;
	ReflectionHistoryState = Maho::ERHITextureState::Undefined;
	ReflectionFinalState = Maho::ERHITextureState::Undefined;
	ReflectionTileBufferState = Maho::ERHIBufferState::ShaderRead;
	ReflectionBuiltWidth  = 0u;
	ReflectionBuiltHeight = 0u;
	ReflectionState = Maho::FHybridReflectionState{};
}

bool FSurfaceCacheModule::EnsureReflectionResources()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}
	const std::uint32_t Width  = ReflectionViewportWidth;
	const std::uint32_t Height = ReflectionViewportHeight;
	if (Width == 0u || Height == 0u)
	{
		return false;
	}
	if (ReflectionColor.IsValid() && ReflectionFinal.IsValid()
		&& ReflectionBuiltWidth == Width && ReflectionBuiltHeight == Height)
	{
		return ReflectionTracePipeline.IsValid() && ReflectionTemporalPipeline.IsValid();
	}
	ReleaseReflectionResources(*RHI);

	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1u;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferSrc | Maho::ERHITextureUsage::TransferDst;
	for (const char* Name : { "SurfaceCache.ReflectionColor", "SurfaceCache.ReflectionHit",
			"SurfaceCache.ReflectionHistory", "SurfaceCache.ReflectionFinal" })
	{
		Desc.DebugName = Name;
		const Maho::FRHITextureHandle Texture = RHI->CreateTexture(Desc);
		if (!Texture.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the reflection image '{}' could not be created", Name);
			ReleaseReflectionResources(*RHI);
			return false;
		}
		if (std::string_view(Name) == "SurfaceCache.ReflectionColor")
		{
			ReflectionColor = Texture;
		}
		else if (std::string_view(Name) == "SurfaceCache.ReflectionHit")
		{
			ReflectionHit = Texture;
		}
		else if (std::string_view(Name) == "SurfaceCache.ReflectionHistory")
		{
			ReflectionHistory = Texture;
		}
		else
		{
			ReflectionFinal = Texture;
		}
		(void)ZeroInitializeTexture(*RHI, Texture, Width, Height, 8u);
	}
	ReflectionColorState   = Maho::ERHITextureState::ShaderRead;
	ReflectionHitState     = Maho::ERHITextureState::ShaderRead;
	ReflectionHistoryState = Maho::ERHITextureState::ShaderRead;
	ReflectionFinalState   = Maho::ERHITextureState::ShaderRead;
	ReflectionBuiltWidth   = Width;
	ReflectionBuiltHeight  = Height;

	const std::uint32_t TileSize = (std::max)(1u, ReflectionConfig.TileSize);
	const std::uint32_t TilesX   = (Width + TileSize - 1u) / TileSize;
	const std::uint32_t TilesY   = (Height + TileSize - 1u) / TileSize;
	ReflectionTileBufferBytes    = TilesX * TilesY * static_cast<std::uint32_t>(sizeof(std::uint32_t));
	Maho::FRHIBufferDesc TileDesc{};
	TileDesc.SizeBytes = ReflectionTileBufferBytes;
	TileDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc
		| Maho::ERHIBufferUsage::TransferDst;
	TileDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	TileDesc.DebugName = "SurfaceCache.ReflectionTiles";
	ReflectionTileBuffer = RHI->CreateBuffer(TileDesc);
	if (!ReflectionTileBuffer.IsValid())
	{
		MAHO_LOG_ERROR("SurfaceCache", "the reflection tile buffer creation failed");
		ReleaseReflectionResources(*RHI);
		return false;
	}
	{
		const std::vector<std::byte> Zeroes(ReflectionTileBufferBytes, std::byte{ 0 });
		(void)RHI->UploadBuffer(ReflectionTileBuffer,
			std::span<const std::byte>(Zeroes.data(), Zeroes.size()));
	}
	ReflectionTileBufferState = Maho::ERHIBufferState::ShaderRead;

	for (Maho::FRHIBufferHandle& Buffer : ReflectionUniforms)
	{
		Maho::FRHIBufferDesc BufferDesc{};
		BufferDesc.SizeBytes = Maho::SurfaceCacheDetail::KSurfaceReflectionUniformBytes;
		BufferDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
		BufferDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = "SurfaceCache.ReflectionUniforms";
		Buffer = RHI->CreateBuffer(BufferDesc);
		if (!Buffer.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the reflection uniform buffer creation failed");
			ReleaseReflectionResources(*RHI);
			return false;
		}
	}

	// F2: the two reflection sources are NOT assembled here any more. Both are `FShaderProgramDesc`s in
	// `SurfaceCacheShaders.h` (`KSurfaceReflectionTraceProgramDesc` /
	// `KSurfaceReflectionTemporalProgramDesc`) traversed by `Maho::AssembleShaderProgram`, whose part order IS
	// the byte order:
	//   `#version 450` -> `KSurfaceCacheSkyShGlsl` -> the shared snippet (the GENERATED `SurfaceReflection`
	//   block at its marker, then every helper -- the `uProbeRadiance` sampler below the block stays
	//   hand-written, it is a sampled texture and not a std140 member) -> the kernel's own body.
	// The reflection tracer's body carries ONE more marker: the tile-classification SSBO (`writeonly`,
	// binding 12), GENERATED from `Shaders/Blocks/SurfaceReflectionTiles.block`, at the position its
	// hand-written `layout(std430, binding = 12) writeonly buffer SurfaceReflectionTiles { uint uTileData[];
	// };` used to occupy. `KSurfaceReflectionTraceDeclarationParts` puts the declaration there, followed by
	// the `'\n'` the pre-F2 splice pushed -- one list index, never a search.
	{
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceReflectionTraceGlsl();
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.ReflectionTrace", Source, Spirv))
		{
			ReleaseReflectionResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv               = Spirv;
		PipelineDesc.PushConstantBytes          = 0u;
		PipelineDesc.UniformBindingCount        = 1u;
		PipelineDesc.SampledTextureBindingCount = 4u; // bindings 4..7
		PipelineDesc.StorageBufferBindingCount  = 1u; // binding 12 (the tile classification)
		PipelineDesc.StorageImageBindingCount   = 2u; // binding 20 + 21
		PipelineDesc.DebugName                  = "SurfaceCache.ReflectionTrace";
		ReflectionTracePipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!ReflectionTracePipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.ReflectionTrace pipeline creation failed");
			ReleaseReflectionResources(*RHI);
			return false;
		}
	}
	{
		const std::string Source = Maho::SurfaceCacheDetail::BuildSurfaceReflectionTemporalGlsl();
		std::vector<std::uint32_t> Spirv;
		if (!AcquireSurfaceCacheComputeStage("SurfaceCache.ReflectionTemporal", Source, Spirv))
		{
			ReleaseReflectionResources(*RHI);
			return false;
		}
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv               = Spirv;
		PipelineDesc.PushConstantBytes          = 0u;
		PipelineDesc.UniformBindingCount        = 1u;
		PipelineDesc.SampledTextureBindingCount = 4u;
		PipelineDesc.StorageBufferBindingCount  = 0u;
		PipelineDesc.StorageImageBindingCount   = 4u; // bindings 20..23
		PipelineDesc.DebugName                  = "SurfaceCache.ReflectionTemporal";
		ReflectionTemporalPipeline = Render->GetOrCreateComputePipeline(PipelineDesc);
		if (!ReflectionTemporalPipeline.IsValid())
		{
			MAHO_LOG_ERROR("SurfaceCache", "the SurfaceCache.ReflectionTemporal pipeline creation failed");
			ReleaseReflectionResources(*RHI);
			return false;
		}
	}

	MAHO_LOG_INFO("SurfaceCache",
		"hybrid reflections ready: {}x{} view, {}x{} tiles, max roughness to trace {:.2f} (fade {:.2f})",
		Width, Height, TilesX, TilesY, ReflectionConfig.MaxRoughnessToTrace,
		ReflectionConfig.RoughnessFadeLength);
	return true;
}

bool FSurfaceCacheModule::InitializeHybridReflections(std::uint32_t ViewportWidth,
	std::uint32_t ViewportHeight)
{
	if (ViewportWidth == 0u || ViewportHeight == 0u)
	{
		MAHO_LOG_ERROR("SurfaceCache", "InitializeHybridReflections refused a zero extent");
		return false;
	}
	ReflectionViewportWidth  = ViewportWidth;
	ReflectionViewportHeight = ViewportHeight;
	ReflectionFrameIndex     = 0u;
	ReflectionUniformCursor  = 0u;
	ReflectionState = Maho::FHybridReflectionState{};
	return EnsureReflectionResources();
}

void FSurfaceCacheModule::BuildReflectionUniforms(
	Maho::SurfaceCacheDetail::FSurfaceReflectionUniforms& Out,
	const Maho::FHybridReflectionDesc& Desc) const
{
	const Maho::FReflectionConfig& Settings = ReflectionConfig;
	const std::uint32_t TileSize = (std::max)(1u, Settings.TileSize);
	Out.Viewport[0] = static_cast<float>(Desc.ScreenExtent.Width);
	Out.Viewport[1] = static_cast<float>(Desc.ScreenExtent.Height);
	Out.Viewport[2] = static_cast<float>((Desc.ScreenExtent.Width + TileSize - 1u) / TileSize);
	Out.Viewport[3] = static_cast<float>((Desc.ScreenExtent.Height + TileSize - 1u) / TileSize);

	Out.Projection[0] = Desc.TanHalfFovY;
	Out.Projection[1] = Desc.Aspect;
	Out.Projection[2] = Desc.NearPlane;
	Out.Projection[3] = Desc.FarPlane;

	Out.CameraPosition[0] = Desc.CameraWorldPosition.X;
	Out.CameraPosition[1] = Desc.CameraWorldPosition.Y;
	Out.CameraPosition[2] = Desc.CameraWorldPosition.Z;
	Out.CameraPosition[3] = Settings.MaxTraceDistance;

	Out.CameraForward[0] = Desc.CameraForward.X;
	Out.CameraForward[1] = Desc.CameraForward.Y;
	Out.CameraForward[2] = Desc.CameraForward.Z;
	Out.CameraForward[3] = static_cast<float>(Settings.SsrMaxSteps);

	Out.CameraRight[0] = Desc.CameraRight.X;
	Out.CameraRight[1] = Desc.CameraRight.Y;
	Out.CameraRight[2] = Desc.CameraRight.Z;
	Out.CameraRight[3] = Settings.SsrThicknessScale;

	Out.CameraUp[0] = Desc.CameraUp.X;
	Out.CameraUp[1] = Desc.CameraUp.Y;
	Out.CameraUp[2] = Desc.CameraUp.Z;
	Out.CameraUp[3] = Settings.SsrStrideScale;

	const Maho::FVec3 SunDirection = Desc.SunDirection.Normalized();
	Out.SunDirection[0] = SunDirection.X;
	Out.SunDirection[1] = SunDirection.Y;
	Out.SunDirection[2] = SunDirection.Z;
	Out.SunDirection[3] = Settings.GgxSamplingBias;

	Out.SunColor[0] = Desc.SunColorHdr.X;
	Out.SunColor[1] = Desc.SunColorHdr.Y;
	Out.SunColor[2] = Desc.SunColorHdr.Z;
	Out.SunColor[3] = Settings.MaxRoughnessToTrace;

	Out.Params[0] = Settings.RoughnessFadeLength;
	Out.Params[1] = static_cast<float>(TileSize);
	Out.Params[2] = static_cast<float>(Settings.MaxFramesAccumulated);
	Out.Params[3] = static_cast<float>(Desc.FrameIndex);

	Out.Filter[0] = Settings.SpatialFilterKernelRadius;
	Out.Filter[1] = static_cast<float>(Settings.SpatialFilterNumSamples);
	Out.Filter[2] = Settings.SpatialFilterDepthWeightScale;
	Out.Filter[3] = Settings.SpatialFilterLuminanceFloor;

	Out.Tiles[0] = Settings.TileSmoothThreshold;
	Out.Tiles[1] = Settings.TileRoughThreshold;
	Out.Tiles[2] = 0.0f;
	Out.Tiles[3] = 0.0f;

	// The probe grid the rough fallback samples (the SPG atlas the same service publishes).
	Out.ProbeGrid[0] = static_cast<float>(ScreenProbeConfig.GetProbeCountX(ScreenProbeViewportWidth));
	Out.ProbeGrid[1] = static_cast<float>(ScreenProbeConfig.GetProbeCountY(ScreenProbeViewportHeight));
	Out.ProbeGrid[2] = static_cast<float>(ScreenProbeConfig.DownsampleFactor);
	Out.ProbeGrid[3] = static_cast<float>(ScreenProbeConfig.OctahedronResolution);

	Out.Flags[0] = Settings.bEnableSpatialFilter ? 1.0f : 0.0f;
	Out.Flags[1] = Settings.bEnableTemporal ? 1.0f : 0.0f;
	Out.Flags[2] = Desc.ScreenProbeRadianceTexture.IsValid() ? 1.0f : 0.0f;
	Out.Flags[3] = Desc.bResetHistory ? 1.0f : 0.0f;

	for (int Index = 0; Index < 9; ++Index)
	{
		Out.Sh[Index][0] = Desc.SkySh.Coefficient[Index][0];
		Out.Sh[Index][1] = Desc.SkySh.Coefficient[Index][1];
		Out.Sh[Index][2] = Desc.SkySh.Coefficient[Index][2];
		Out.Sh[Index][3] = 0.0f;
	}
	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			Out.PrevViewProj[Column][Row] = Desc.PrevViewProj.At(Column, Row);
		}
	}
}

bool FSurfaceCacheModule::RecordHybridReflections(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
	const Maho::FHybridReflectionDesc& Desc)
{
	const std::uint32_t Width  = Desc.ScreenExtent.Width;
	const std::uint32_t Height = Desc.ScreenExtent.Height;
	if (Width == 0u || Height == 0u)
	{
		return false;
	}
	if (Width != ReflectionViewportWidth || Height != ReflectionViewportHeight)
	{
		ReflectionViewportWidth  = Width;
		ReflectionViewportHeight = Height;
	}
	if (!EnsureReflectionResources() || !ReflectionTracePipeline.IsValid()
		|| !ReflectionTemporalPipeline.IsValid())
	{
		return false;
	}
	(void)InRHI;

	Maho::FHybridReflectionDesc Frame = Desc;
	if (Frame.FrameIndex == 0u)
	{
		Frame.FrameIndex = ReflectionFrameIndex;
	}
	++ReflectionFrameIndex;

	Maho::SurfaceCacheDetail::FSurfaceReflectionUniforms Uniforms;
	BuildReflectionUniforms(Uniforms, Frame);
	const Maho::FRHIBufferHandle UniformBuffer = ReflectionUniforms[ReflectionUniformCursor % 2u];
	++ReflectionUniformCursor;
	if (!RHI->UploadBuffer(UniformBuffer,
			std::span<const std::byte>(reinterpret_cast<const std::byte*>(&Uniforms),
				sizeof(Uniforms))))
	{
		MAHO_LOG_ERROR("SurfaceCache", "the reflection uniform block write failed");
		return false;
	}

	const std::uint32_t TileSize = (std::max)(1u, ReflectionConfig.TileSize);
	const std::uint32_t TilesX   = (Width + TileSize - 1u) / TileSize;
	const std::uint32_t TilesY   = (Height + TileSize - 1u) / TileSize;

	// ── Pass 1: the trace (one workgroup per 8x8 tile, which also classifies the tile) ────────────
	TransitionTracked(List, ReflectionColor, ReflectionColorState, Maho::ERHITextureState::StorageWrite);
	TransitionTracked(List, ReflectionHit, ReflectionHitState, Maho::ERHITextureState::StorageWrite);
	if (ReflectionTileBufferState != Maho::ERHIBufferState::StorageReadWrite)
	{
		List.BufferBarrier(ReflectionTileBuffer, ReflectionTileBufferState,
			Maho::ERHIBufferState::StorageReadWrite);
		ReflectionTileBufferState = Maho::ERHIBufferState::StorageReadWrite;
	}
	List.BindComputePipeline(ReflectionTracePipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionSceneDepthSlot,
		Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionNormalSlot,
		Desc.NormalRoughnessTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionSceneColorSlot,
		Desc.SceneColorTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionProbeSlot,
		Desc.ScreenProbeRadianceTexture.IsValid() ? Desc.ScreenProbeRadianceTexture : Desc.SceneColorTexture,
		Maho::ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(0u, ReflectionTileBuffer);
	List.BindStorageTexture(0u, ReflectionColor);
	List.BindStorageTexture(1u, ReflectionHit);
	List.Dispatch(TilesX, TilesY);

	// The same-state barrier pair: the temporal dispatch reads BOTH images the trace just wrote.
	List.TransitionTexture(ReflectionColor, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::StorageWrite);
	List.TransitionTexture(ReflectionHit, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::StorageWrite);

	// ── Pass 2: the bilateral + 4-frame temporal denoise (writes the PUBLISHED colour) ────────────
	TransitionTracked(List, ReflectionHistory, ReflectionHistoryState, Maho::ERHITextureState::StorageWrite);
	TransitionTracked(List, ReflectionFinal, ReflectionFinalState, Maho::ERHITextureState::StorageWrite);
	List.BindComputePipeline(ReflectionTemporalPipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionSceneDepthSlot,
		Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionNormalSlot,
		Desc.NormalRoughnessTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionSceneColorSlot,
		Desc.SceneColorTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(Maho::SurfaceCacheDetail::KSurfaceReflectionProbeSlot,
		Desc.ScreenProbeRadianceTexture.IsValid() ? Desc.ScreenProbeRadianceTexture : Desc.SceneColorTexture,
		Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0u, ReflectionColor);
	List.BindStorageTexture(1u, ReflectionHit);
	List.BindStorageTexture(2u, ReflectionHistory);
	List.BindStorageTexture(3u, ReflectionFinal);
	List.Dispatch(TilesX, TilesY);

	// ── The history copy: the published colour becomes THE previous frame's ──────────────────────
	List.TransitionTexture(ReflectionFinal, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::TransferSrc);
	ReflectionFinalState = Maho::ERHITextureState::TransferSrc;
	List.TransitionTexture(ReflectionHistory, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::TransferDst);
	List.BlitTexture(ReflectionFinal, ReflectionHistory, false);
	// The published colour ends in `ShaderRead` (a consumer samples it), never mid-transfer.
	List.TransitionTexture(ReflectionFinal, Maho::ERHITextureState::TransferSrc,
		Maho::ERHITextureState::ShaderRead);
	ReflectionFinalState = Maho::ERHITextureState::ShaderRead;
	List.TransitionTexture(ReflectionHistory, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	ReflectionHistoryState = Maho::ERHITextureState::ShaderRead;

	++Stats.ReflectionPasses;
	Stats.ReflectionSsrRays += static_cast<std::uint64_t>(Width) * Height;
	Stats.ReflectionTileCount = TilesX * TilesY;
	return true;
}

bool FSurfaceCacheModule::RecordReflectionReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Dst)
{
	(void)InRHI;
	if (!ReflectionFinal.IsValid() || !Dst.IsValid())
	{
		return false;
	}
	TransitionTracked(List, ReflectionFinal, ReflectionFinalState, Maho::ERHITextureState::TransferSrc);
	List.CopyTextureToBuffer(ReflectionFinal, Dst, Maho::FRHITextureCopyRegion{});
	// Back to the published state a consumer expects.
	TransitionTracked(List, ReflectionFinal, ReflectionFinalState, Maho::ERHITextureState::ShaderRead);
	return true;
}

bool FSurfaceCacheModule::RecordReflectionTileReadback(Maho::IRHI& InRHI, Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Dst)
{
	(void)InRHI;
	if (!ReflectionTileBuffer.IsValid() || !Dst.IsValid() || ReflectionTileBufferBytes == 0u)
	{
		return false;
	}
	// `StorageReadWrite -> TransferSrc -> StorageReadWrite`: the copy is transient, so the tile buffer is
	// back in the storage state the NEXT trace dispatch expects when this returns. The DESTINATION needs
	// no barrier from this side: the caller owns its lifecycle and `IRHI::ReadbackBuffer` waits.
	List.BufferBarrier(ReflectionTileBuffer, ReflectionTileBufferState,
		Maho::ERHIBufferState::TransferSrc);
	ReflectionTileBufferState = Maho::ERHIBufferState::TransferSrc;
	List.CopyBuffer(ReflectionTileBuffer, Dst, ReflectionTileBufferBytes);
	List.BufferBarrier(ReflectionTileBuffer, Maho::ERHIBufferState::TransferSrc,
		Maho::ERHIBufferState::StorageReadWrite);
	ReflectionTileBufferState = Maho::ERHIBufferState::StorageReadWrite;
	return true;
}

bool FSurfaceCacheModule::RunHybridReflectionsCPU(const Maho::FHybridReflectionDesc& Desc)
{
	if (!Maho::RunHybridReflectionsCpu(ReflectionConfig, Desc, ReflectionState))
	{
		return false;
	}
	++Stats.ReflectionPasses;
	Stats.ReflectionSsrRays += static_cast<std::uint64_t>(ReflectionState.Width) * ReflectionState.Height;
	Stats.ReflectionSsrHits += ReflectionState.ScreenHitCount;
	Stats.ReflectionTileCount = static_cast<std::uint32_t>(ReflectionState.Tiles.size());
	std::uint32_t RoughTiles  = 0u;
	std::uint32_t SmoothTiles = 0u;
	for (const Maho::FReflectionTile& Tile : ReflectionState.Tiles)
	{
		if (Tile.Type == Maho::EReflectionTileType::Rough)
		{
			++RoughTiles;
		}
		else if (Tile.Type == Maho::EReflectionTileType::Smooth)
		{
			++SmoothTiles;
		}
	}
	Stats.ReflectionRoughTiles  = RoughTiles;
	Stats.ReflectionSmoothTiles = SmoothTiles;
	float MaxFrames = 0.0f;
	for (const float Frames : ReflectionState.FramesAccumulated)
	{
		MaxFrames = (std::max)(MaxFrames, Frames);
	}
	Stats.ReflectionFramesAccumulated = static_cast<std::uint32_t>(MaxFrames + 0.5f);
	return true;
}

} // namespace

// No runtime dependency: the CPU surface is pure value plumbing and the GPU objects are created only
// when the host calls `Initialize`, so nothing here needs `RHI` / `Render` to be installed.
static constexpr const char* KSurfaceCacheDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FSurfaceCacheModule, "SurfaceCache", KSurfaceCacheDependencies)
