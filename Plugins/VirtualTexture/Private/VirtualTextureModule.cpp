/// @file
/// @brief Anonymous `VirtualTexture.dll`: the unified **SVT + RVT** virtual-texture engine.
///
/// Structure (why it is shaped this way):
///   - **One physical pool, one page table per texture.** `Initialize` allocates a FIXED atlas of
///     `PhysicalTilesX * PhysicalTilesY` tiles of `136 x 136` RGBA8 (per layer) plus one multi-mip
///     `R32_UInt` page table per registered virtual texture. Nothing about a virtual texture's SIZE costs
///     VRAM: a 16 384^2 texture with 21 845 pages still only owns one small page-table chain.
///   - **The CPU shadow is the truth.** Every residency change rebuilds the page-table entries for the
///     affected texture (a page that is not resident carries its NEAREST RESIDENT ANCESTOR's tile), and
///     the whole tiny chain is re-uploaded with `IRHICommandList::CopyBufferToTexture`. That precomputed
///     fallback is what makes a shader's `texelFetch` always valid — no branch, no black hole, not even
///     before the first page arrives (the root page is queued at registration).
///   - **Zero blocking, on both device tiers.** Tiles travel `CpuToGpu` staging -> `CopyBufferToTexture`;
///     the feedback ring travels the persistently mapped path in both directions (`UploadBuffer` to
///     clear it, `ReadbackBuffer` to drain it). NO `WaitIdle`, NO staging buffer, and therefore NO bump of
///     `IRHI::GetBlockingUploadCount()` / `GetBlockingReadbackCount()` anywhere in the steady state.
///   - **Layout ownership is the frame graph's.** The plugin never writes a `TransitionTexture` of its
///     own: `VirtualTexture.Update` declares the atlas and the page tables as `TransferDst`,
///     `VirtualTexture.Bake` declares the atlas as `StorageWrite`, and the final
///     `VirtualTexture.Publish` declares them `ShaderRead` with a WRITE claim — which both leaves them in
///     the state the next frame's import assumes and orders every foreign consumer pass after them.
///   - **Independent module.** Nothing here includes, links or names `NanoMesh` / `GPUDriven`: the only
///     neighbours it sees are the engine's mechanisms (`RHI` / `Render` / `VFS` / `Log`), all resolved
///     through the service registry, so `dumpbin /DEPENDENTS VirtualTexture.dll` is
///     `MahoCore.dll + CRT + KERNEL32.dll`.
#include <VirtualTexture/IVirtualTexture.h>
#include <VirtualTexture/VirtualTextureCodec.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::VirtualTexture
{

namespace
{

/// @brief `0xFFFFFFFF` sentinel for "no index / no slot".
constexpr std::uint32_t KInvalidIndex = 0xFFFFFFFFu;

/// @brief How many ring slots the per-frame staging / feedback buffers may cover.
constexpr std::size_t KMaxRingSlots = 16;

/// @brief Hard ceiling on the per-frame page budget (the config is clamped into `[1, this]`).
constexpr std::size_t KMaxPageUploadsPerFrame = 16;

/// @brief Bytes of the `CpuToGpu` staging region reserved for TILE payloads in ONE slot.
constexpr std::size_t KTileStageBase = KMaxPageUploadsPerFrame * KVTTileBytes;

/// @brief Bytes reserved per registered texture for its whole page-table chain.
///
/// The worst legal virtual texture is `KMaxVirtualEdge^2` == `128 x 128` pages, whose fully mipped chain
/// is 21 845 entries == 87 380 bytes. Reserving the maximum keeps the staging layout a pure arithmetic
/// function of the texture's registration index (no allocator, no per-frame bookkeeping), at the cost of
/// well under a megabyte of host-visible memory per ring slot.
constexpr std::size_t KTableStageBytes = 87380;

/// @brief Bytes of ONE slot's staging buffer (`tiles region + one chain per registration slot`).
constexpr std::size_t KStagingBytes =
	KTileStageBase + static_cast<std::size_t>(KVTMaxVirtualTextures) * KTableStageBytes;

/// @brief Words of one feedback ring (`count + KVTMaxFeedbackRequests` entries).
constexpr std::size_t KFeedbackWords = static_cast<std::size_t>(KVTMaxFeedbackRequests) + 1u;

/// @brief Bytes of one feedback ring.
constexpr std::size_t KFeedbackBytes = KFeedbackWords * sizeof(std::uint32_t);

/// @brief Packs one page-table entry exactly as the GLSL snippet decodes it.
[[nodiscard]] constexpr std::uint32_t PackPageEntry(std::uint32_t PhysTileX, std::uint32_t PhysTileY,
	std::uint32_t ResidentMip) noexcept
{
	return (PhysTileX & 0xFFFu) | ((PhysTileY & 0xFFFu) << 12u) | ((ResidentMip & 0x7Fu) << 24u)
		| (1u << 31u);
}

/// @brief The virtual texture id of one feedback request word (`bits 24..31`).
[[nodiscard]] constexpr std::uint32_t RequestVtId(std::uint32_t Word) noexcept
{
	return (Word >> 24u) & 0xFFu;
}

/// @brief The mip level of one feedback request word (`bits 20..23`).
[[nodiscard]] constexpr std::uint32_t RequestMip(std::uint32_t Word) noexcept
{
	return (Word >> 20u) & 0xFu;
}

/// @brief The page Y of one feedback request word (`bits 10..19`).
[[nodiscard]] constexpr std::uint32_t RequestPageY(std::uint32_t Word) noexcept
{
	return (Word >> 10u) & 0x3FFu;
}

/// @brief The page X of one feedback request word (`bits 0..9`).
[[nodiscard]] constexpr std::uint32_t RequestPageX(std::uint32_t Word) noexcept
{
	return Word & 0x3FFu;
}

/// @brief One resident physical tile of the pool.
struct FPhysicalSlot
{
	bool          bOccupied     = false;
	std::uint32_t VtId          = 0;
	std::uint32_t PageIndex     = 0;
	std::uint64_t LastUsedFrame = 0;
	bool          bRoot         = false;
};

/// @brief One virtual page's residency state (the CPU side of the page table).
struct FVirtualPage
{
	bool          bResident     = false;
	bool          bRoot         = false;
	std::uint32_t Slot          = 0;
	std::uint64_t LastUsedFrame = 0;
};

/// @brief Everything the pool knows about ONE registered virtual texture.
struct FVirtualTextureRecord
{
	bool          bLive      = false;
	std::uint32_t VtId       = 0;
	EVirtualTextureSourceType SourceType = EVirtualTextureSourceType::StreamingFile;

	std::uint32_t VirtualWidth  = 0;
	std::uint32_t VirtualHeight = 0;
	std::uint32_t PageCountX    = 0;
	std::uint32_t PageCountY    = 0;
	std::uint32_t MipCount      = 0;
	std::uint32_t TotalPages    = 0;

	/// @brief Per-mip base index into `Pages` / `TableShadow` (`MipOffset[m]`).
	std::vector<std::uint32_t> MipOffset;
	std::vector<std::uint32_t> MipWidth;
	std::vector<std::uint32_t> MipHeight;
	std::vector<FVirtualPage>  Pages;

	/// @brief The packed `R32_UInt` entries, in the exact order the chain is uploaded in.
	std::vector<std::uint32_t> TableShadow;

	/// @brief `TileIndexByPage[pageIndex]` -> index into `Tiles` (`KInvalidIndex` when absent).
	std::vector<std::uint32_t> TileIndexByPage;

	FRHITextureHandle PageTable{};
	bool              bPageTableInitialized = false;
	bool              bTableDirty           = false; ///< residency changed -> shadow must be rebuilt
	bool              bTableNeedsUpload     = false; ///< shadow is newer than the GPU copy

	IVirtualTextureBakeProvider* BakeProvider = nullptr;
	std::string                  VirtualFilePath;
	std::string                  DebugName;
	std::vector<VirtualTextureCodec::FVirtualTextureTile> Tiles;
};

/// @brief A request resolved to a concrete page of a concrete texture.
struct FPendingPage
{
	std::uint32_t VtIndex   = 0;
	std::uint32_t PageIndex = 0;
	bool          bBake     = false;
};

/// @brief A request QUEUED by the CPU (registration / `RequestPage` / `MarkRegionDirty`).
struct FQueuedRequest
{
	std::uint32_t VtIndex   = 0;
	std::uint32_t PageIndex = 0;
	bool          bBake     = false;
};

/// @brief A page the pool decided to bring in THIS frame, with the slot it landed in.
struct FResolvedPage
{
	std::uint32_t VtIndex   = 0;
	std::uint32_t PageIndex = 0;
	std::uint32_t Slot      = 0;
	bool          bBake     = false;
};

/// @brief One SVT tile copy, fully resolved (`file range -> staging -> atlas`).
struct FTileUpload
{
	std::uint32_t StagingOffset = 0;
	std::uint32_t DstX          = 0;
	std::uint32_t DstY          = 0;
	std::uint64_t FileOffset    = 0;
	std::uint64_t ByteSize      = 0;
	std::string   VirtualPath;
};

/// @brief One RVT page bake, fully resolved (which page into which tile).
struct FRvtBake
{
	IVirtualTextureBakeProvider* Provider = nullptr;
	std::uint32_t                DstX     = 0;
	std::uint32_t                DstY     = 0;
	std::uint32_t                PageX    = 0;
	std::uint32_t                PageY    = 0;
	std::uint32_t                MipLevel = 0;
};

/// @brief One mip of one page table, and where its first entry sits inside `Bytes`.
struct FTableMipUpload
{
	std::uint32_t Width      = 0;
	std::uint32_t Height     = 0;
	std::uint32_t MipLevel   = 0;
	std::uint32_t ByteOffset = 0;
};

/// @brief One page table's whole chain, ready to be memcpy'd into staging and copied mip by mip.
struct FTableUploadPlan
{
	FRDGTextureHandle            Graph         = {};
	std::uint64_t                StagingOffset = 0;
	std::vector<std::byte>       Bytes;
	std::vector<FTableMipUpload> Mips;
};

} // namespace

class FVirtualTextureModule;

/// @brief `VirtualTexture.Update` / `.Bake` / `.Publish` live at `ERenderFeatureStage::Setup`.
///
/// The stage is load-bearing, not cosmetic: `Setup` runs before every `Scene3D` feature, so a texture
/// uploaded this frame is already resident (and its page table already rewritten) when the material that
/// samples it is recorded. A consumer never has to know that streaming exists.
class FVirtualTextureFeature final : public IRenderFeature
{
public:
	explicit FVirtualTextureFeature(FVirtualTextureModule& InOwner);

	[[nodiscard]] std::string_view GetName() const noexcept override { return "VirtualTexture.Update"; }
	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		return ERenderFeatureStage::Setup;
	}

	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FVirtualTextureModule& Owner;
};

/// @brief The anonymous `VirtualTexture` module: `IModule` lifecycle plus the whole service.
class FVirtualTextureModule final
	: public Maho::IModule
	, public Maho::IVirtualTextureService
{
public:
	FVirtualTextureModule();
	~FVirtualTextureModule() override;

	FVirtualTextureModule(const FVirtualTextureModule&)            = delete;
	FVirtualTextureModule& operator=(const FVirtualTextureModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IVirtualTextureService ────────────────────────────────────────────────────────────
	bool Initialize(const FVirtualTextureConfig& InConfig) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	FVirtualTextureId RegisterVirtualTexture(const FVirtualTextureDesc& Desc) override;
	bool              UnregisterVirtualTexture(FVirtualTextureId Vt) override;

	void RequestPage(FVirtualTextureId Vt, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t MipLevel) override;
	void MarkRegionDirty(FVirtualTextureId Vt, std::uint32_t MinPageX, std::uint32_t MinPageY,
		std::uint32_t MaxPageX, std::uint32_t MaxPageY, std::uint32_t MipLevel) override;

	[[nodiscard]] FRHITextureHandle     GetPhysicalAtlasTexture(std::uint32_t Layer) const noexcept override;
	[[nodiscard]] FRHITextureHandle     GetPageTableTexture(FVirtualTextureId Vt) const noexcept override;
	[[nodiscard]] FRHIBufferHandle      GetFeedbackBuffer(std::size_t Slot) const noexcept override;
	[[nodiscard]] FVirtualTextureStats  GetStats() const noexcept override;
	[[nodiscard]] FVirtualTextureConfig GetConfig() const noexcept override;

	// ── The frame pump (called by the feature) ────────────────────────────────────────────
	void SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv);
	void ReleaseGpuResources(IRHI& InRHI);

private:
	// ── GPU lifetime ──────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool            EnsureGpuResources();
	[[nodiscard]] FRHITextureDesc MakeAtlasDesc() const noexcept;
	[[nodiscard]] FRHITextureDesc MakePageTableDesc(const FVirtualTextureRecord& Record) const noexcept;

	// ── Registration helpers ──────────────────────────────────────────────────────────────
	[[nodiscard]] bool LoadTileDirectory(FVirtualTextureRecord& Record, const FVirtualTextureDesc& Desc);
	void               BuildMipLayout(FVirtualTextureRecord& Record) const;
	[[nodiscard]] std::uint32_t PageIndexOf(const FVirtualTextureRecord& Record, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY) const noexcept;
	void DecodePageIndex(const FVirtualTextureRecord& Record, std::uint32_t PageIndex,
		std::uint32_t& OutMipLevel, std::uint32_t& OutPageX, std::uint32_t& OutPageY) const noexcept;

	// ── Streaming pump ────────────────────────────────────────────────────────────────────
	void                        DrainFeedback(std::size_t Slot);
	void                        EnqueuePage(std::uint32_t VtIndex, std::uint32_t PageIndex, bool bBake);
	void                        ResolvePendingPages();
	[[nodiscard]] std::uint32_t AcquireSlot(bool bRoot);
	void                        EvictSlot(std::uint32_t SlotIndex);
	void                        RebuildPageTable(FVirtualTextureRecord& Record);
	void                        RefreshStats();

	// ── Recording ─────────────────────────────────────────────────────────────────────────
	void RecordPasses(IRDGBuilder& RDG, std::size_t Slot);

	// ── State ─────────────────────────────────────────────────────────────────────────────
	IRenderService* Render = nullptr;
	IRHI*           RHI    = nullptr;

	FVirtualTextureConfig Config{};
	bool                  bInitialized = false;

	std::array<FRHITextureHandle, KVTMaxLayers> AtlasTextures{};
	std::array<FRHIBufferHandle, KMaxRingSlots> StagingBuffers{};
	std::array<FRHIBufferHandle, KMaxRingSlots> FeedbackBuffers{};
	std::size_t                                 SlotCount = 0;

	std::array<FVirtualTextureRecord, KVTMaxVirtualTextures> Textures{};
	std::vector<FPhysicalSlot>                               PhysicalSlots;

	std::uint32_t NextVtId     = 1;
	std::uint64_t FrameCounter = 0;

	/// @brief Pages the pool decided on THIS frame (frame-thread only, cleared every frame).
	std::vector<FPendingPage>   PendingPages;
	std::vector<FResolvedPage>  ResolvedPages;

	/// @brief CPU-issued requests, drained once per frame (guarded: `RequestPage` is thread-safe).
	std::mutex                  RequestLock;
	std::vector<FQueuedRequest> CpuRequests;

	bool bAtlasInitialized = false;

	FVirtualTextureStats   Stats{};
	FVirtualTextureFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════

FVirtualTextureFeature::FVirtualTextureFeature(FVirtualTextureModule& InOwner)
	: Owner(InOwner)
{
}

bool FVirtualTextureFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	// The module owns every GPU object and creates them in `Initialize` (the caller decides the pool
	// configuration), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)RHI;
	return true;
}

void FVirtualTextureFeature::ReleaseResources(IRHI& RHI)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in
	// which the atlas / page tables / ring buffers can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(RHI);
}

void FVirtualTextureFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.SetupPassesForFrame(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════

FVirtualTextureModule::FVirtualTextureModule()
	: Feature(*this)
{
	PhysicalSlots.reserve(16u * 16u);
	PendingPages.reserve(KMaxPageUploadsPerFrame);
	ResolvedPages.reserve(KMaxPageUploadsPerFrame);
}

FVirtualTextureModule::~FVirtualTextureModule() = default;

bool FVirtualTextureModule::Startup(FModuleContext& Context)
{
	IRenderService* const RenderService = GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IRenderService is absent (Render must be installed first)");
		return false;
	}
	IRHI* const Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IRHI is absent (RHI must be installed first)");
		return false;
	}

	Render = RenderService;
	RHI    = Rhi;

	if (!Context.Services.Register<IVirtualTextureService>(static_cast<IVirtualTextureService*>(this)))
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IVirtualTextureService slot was already taken");
		return false;
	}
	if (!RenderService->RegisterFeature(&Feature))
	{
		MAHO_LOG_ERROR("VirtualTexture", "RegisterFeature('{}') was rejected", Feature.GetName());
		(void)Context.Services.Unregister<IVirtualTextureService>(
			static_cast<IVirtualTextureService*>(this));
		return false;
	}

	MAHO_LOG_INFO("VirtualTexture",
		"installed: SVT (.mvtex streaming) + RVT (runtime bake) behind one page table (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FVirtualTextureModule::Shutdown(FModuleContext& Context)
{
	if (IRenderService* const RenderService = GetRenderService())
	{
		(void)RenderService->UnregisterFeature(&Feature);
	}
	(void)Context.Services.Unregister<IVirtualTextureService>(static_cast<IVirtualTextureService*>(this));

	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MAHO_LOG_INFO("VirtualTexture", "shut down");
}

bool FVirtualTextureModule::Initialize(const FVirtualTextureConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "Initialize before the module was installed");
		return false;
	}

	// Clamp: the atlas must stay inside the page-table entry's 12-bit tile coordinate, and the per-frame
	// budget must fit the staging region the pool reserves for tiles.
	Config.PhysicalTilesX = (std::max)(1u, (std::min)(InConfig.PhysicalTilesX, KVTMaxPhysicalTilesPerAxis));
	Config.PhysicalTilesY = (std::max)(1u, (std::min)(InConfig.PhysicalTilesY, KVTMaxPhysicalTilesPerAxis));
	Config.MaxPagesUploadedPerFrame = (std::max)(1u,
		(std::min)(InConfig.MaxPagesUploadedPerFrame, static_cast<std::uint32_t>(KMaxPageUploadsPerFrame)));
	Config.LayerCount = (std::max)(1u, (std::min)(InConfig.LayerCount, KVTMaxLayers));

	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight());
	SlotCount = (std::min)(FramesInFlight, KMaxRingSlots);

	PhysicalSlots.assign(static_cast<std::size_t>(Config.PhysicalTilesX) * Config.PhysicalTilesY,
		FPhysicalSlot{});
	for (FVirtualTextureRecord& Record : Textures)
	{
		Record = FVirtualTextureRecord{};
	}
	NextVtId          = 1;
	FrameCounter      = 0;
	bAtlasInitialized = false;
	Stats             = FVirtualTextureStats{};
	Stats.PhysicalCapacityPages = static_cast<std::uint32_t>(PhysicalSlots.size());

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	bInitialized = true;
	MAHO_LOG_INFO("VirtualTexture",
		"initialized: pool={}x{} tiles ({} pages, {}x{} px), layers={}, budget={} pages/frame, "
		"staging={} B x {} slots",
		Config.PhysicalTilesX, Config.PhysicalTilesY, Stats.PhysicalCapacityPages,
		Config.PhysicalTilesX * KVTPhysicalTileSize, Config.PhysicalTilesY * KVTPhysicalTileSize,
		Config.LayerCount, Config.MaxPagesUploadedPerFrame,
		static_cast<unsigned long long>(KStagingBytes), SlotCount);
	return true;
}

void FVirtualTextureModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FVirtualTextureModule::IsInitialized() const noexcept
{
	return bInitialized;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// GPU resources
// ══════════════════════════════════════════════════════════════════════════════════════════════

FRHITextureDesc FVirtualTextureModule::MakeAtlasDesc() const noexcept
{
	FRHITextureDesc Desc{};
	Desc.Width     = Config.PhysicalTilesX * KVTPhysicalTileSize;
	Desc.Height    = Config.PhysicalTilesY * KVTPhysicalTileSize;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	// `Storage` is what an RVT bake provider needs (`BindStorageTexture`), `TransferDst` what an SVT
	// tile copy needs, `Sampled` what every consumer needs. One texture, three mechanisms.
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst | ERHITextureUsage::Storage;
	Desc.DebugName = "VirtualTexture.Atlas";
	return Desc;
}

FRHITextureDesc FVirtualTextureModule::MakePageTableDesc(const FVirtualTextureRecord& Record) const
	noexcept
{
	FRHITextureDesc Desc{};
	Desc.Width     = Record.PageCountX;
	Desc.Height    = Record.PageCountY;
	Desc.MipLevels = Record.MipCount;
	Desc.Format    = ERHIFormat::R32_UInt;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = "VirtualTexture.PageTable";
	return Desc;
}

bool FVirtualTextureModule::EnsureGpuResources()
{
	if (RHI == nullptr || SlotCount == 0)
	{
		return false;
	}

	for (std::uint32_t Layer = 0; Layer < Config.LayerCount && Layer < KVTMaxLayers; ++Layer)
	{
		if (AtlasTextures[Layer].IsValid())
		{
			continue;
		}
		AtlasTextures[Layer] = RHI->CreateTexture(MakeAtlasDesc());
		if (!AtlasTextures[Layer].IsValid())
		{
			MAHO_LOG_ERROR("VirtualTexture", "physical atlas creation failed (layer={})", Layer);
			return false;
		}
	}

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		if (!StagingBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = KStagingBytes;
			Desc.Usage     = ERHIBufferUsage::TransferSrc;
			// PERSISTENTLY MAPPED: writing a tile into staging is a `memcpy` + flush, never a staged
			// upload, so a streaming frame never increments `GetBlockingUploadCount()`.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VirtualTexture.TileStaging";
			StagingBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!StagingBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("VirtualTexture", "tile staging buffer creation failed (slot={})", Slot);
				return false;
			}
		}
		if (!FeedbackBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = KFeedbackBytes;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			// The feedback ring is the ONE buffer the CPU and the GPU both write. `CpuToGpu` is the correct
			// memory usage for exactly that reason: it is persistently mapped AND it takes the
			// `UploadBuffer` fast path (memcpy + flush), while `GpuToCpu` would force `UploadBuffer`
			// through a staging copy + fence wait — a BLOCKING upload in every single frame, which is
			// precisely what the streaming contract forbids. `ReadbackBuffer` is a mapped invalidate +
			// memcpy for BOTH usages, so the drain side is equally stall-free.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VirtualTexture.Feedback";
			FeedbackBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!FeedbackBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("VirtualTexture", "feedback ring creation failed (slot={})", Slot);
				return false;
			}
		}
	}

	// The rings start zeroed, so the very first drain reads a legitimate "0 requests".
	const std::vector<std::byte> Zero(KFeedbackBytes, std::byte{ 0 });
	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		(void)RHI->UploadBuffer(FeedbackBuffers[Slot],
			std::span<const std::byte>(Zero.data(), Zero.size()));
	}
	return true;
}

void FVirtualTextureModule::ReleaseGpuResources(IRHI& InRHI)
{
	for (FVirtualTextureRecord& Record : Textures)
	{
		if (Record.PageTable.IsValid())
		{
			InRHI.DestroyTexture(Record.PageTable);
		}
		Record = FVirtualTextureRecord{};
	}
	for (FRHITextureHandle& Atlas : AtlasTextures)
	{
		if (Atlas.IsValid())
		{
			InRHI.DestroyTexture(Atlas);
		}
		Atlas = {};
	}
	for (FRHIBufferHandle& Buffer : StagingBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : FeedbackBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	PhysicalSlots.clear();
	PendingPages.clear();
	ResolvedPages.clear();
	{
		const std::lock_guard<std::mutex> Guard(RequestLock);
		CpuRequests.clear();
	}
	Stats             = FVirtualTextureStats{};
	bAtlasInitialized = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Registration
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualTextureModule::BuildMipLayout(FVirtualTextureRecord& Record) const
{
	Record.MipOffset.assign(Record.MipCount, 0u);
	Record.MipWidth.assign(Record.MipCount, 0u);
	Record.MipHeight.assign(Record.MipCount, 0u);

	std::uint32_t Total = 0;
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		VirtualTextureCodec::GetMipPageCounts(Record.PageCountX, Record.PageCountY, Mip, Width, Height);
		Record.MipOffset[Mip] = Total;
		Record.MipWidth[Mip]  = Width;
		Record.MipHeight[Mip] = Height;
		Total += Width * Height;
	}
	Record.TotalPages = Total;
}

std::uint32_t FVirtualTextureModule::PageIndexOf(const FVirtualTextureRecord& Record,
	std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY) const noexcept
{
	if (MipLevel >= Record.MipCount || PageX >= Record.MipWidth[MipLevel]
		|| PageY >= Record.MipHeight[MipLevel])
	{
		return KInvalidIndex;
	}
	return Record.MipOffset[MipLevel] + PageY * Record.MipWidth[MipLevel] + PageX;
}

void FVirtualTextureModule::DecodePageIndex(const FVirtualTextureRecord& Record,
	std::uint32_t PageIndex, std::uint32_t& OutMipLevel, std::uint32_t& OutPageX,
	std::uint32_t& OutPageY) const noexcept
{
	OutMipLevel = 0;
	OutPageX    = 0;
	OutPageY    = 0;
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const std::uint32_t Count = Record.MipWidth[Mip] * Record.MipHeight[Mip];
		if (PageIndex >= Record.MipOffset[Mip] && PageIndex < Record.MipOffset[Mip] + Count)
		{
			const std::uint32_t Local = PageIndex - Record.MipOffset[Mip];
			OutMipLevel = Mip;
			OutPageX    = Local % Record.MipWidth[Mip];
			OutPageY    = Local / Record.MipWidth[Mip];
			return;
		}
	}
}

bool FVirtualTextureModule::LoadTileDirectory(FVirtualTextureRecord& Record,
	const FVirtualTextureDesc& Desc)
{
	IVirtualFileSystem* const Vfs = GetVFS();
	if (Vfs == nullptr)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an SVT needs the VFS service, and none is installed",
			Desc.DebugName);
		return false;
	}
	if (Desc.VirtualFilePath.empty())
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an SVT needs a VirtualFilePath", Desc.DebugName);
		return false;
	}

	// Read 1: the fixed header. Only 64 bytes — an SVT registration must never pull the archive.
	std::vector<std::byte> HeaderBytes;
	if (!Vfs->ReadFileRange(Desc.VirtualFilePath, 0u, VirtualTextureCodec::KHeaderBytes, HeaderBytes)
		|| HeaderBytes.size() < VirtualTextureCodec::KHeaderBytes)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': '{}' is not a readable archive", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}

	// The archive's REAL size is what the directory's byte ranges must fit inside, so a truncated file is
	// refused instead of trusted. Every built-in VFS backend reports it; when nothing does, `0` means
	// "unknown" and the codec falls back to structural validation of the bytes it was handed.
	std::uint64_t ArchiveBytes = 0;
	FVFSFileInfo  Info{};
	if (Vfs->GetFileInfo(Desc.VirtualFilePath, Info))
	{
		ArchiveBytes = Info.SizeBytes;
	}

	VirtualTextureCodec::FVirtualTextureFileHeader Probe;
	if (!VirtualTextureCodec::DecodeVirtualTextureHeader(HeaderBytes, Probe, ArchiveBytes))
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': '{}' has an invalid .mvtex header", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}

	// Read 2: the whole directory (header + records), never the payload.
	const std::size_t DirectoryBytes = static_cast<std::size_t>(VirtualTextureCodec::KHeaderBytes)
		+ static_cast<std::size_t>(Probe.TileCount) * VirtualTextureCodec::KTileRecordBytes;
	std::vector<std::byte> Directory;
	if (!Vfs->ReadFileRange(Desc.VirtualFilePath, 0u, DirectoryBytes, Directory)
		|| Directory.size() < DirectoryBytes)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': the tile directory of '{}' is truncated", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}

	VirtualTextureCodec::FVirtualTextureFileHeader Header;
	if (!VirtualTextureCodec::DecodeVirtualTextureHeader(Directory, Header, ArchiveBytes))
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': the tile directory of '{}' failed validation",
			Desc.DebugName, Desc.VirtualFilePath);
		return false;
	}

	// The archive must describe EXACTLY the mip chain the descriptor implies, or a page the pool asks for
	// would simply not exist and the texture would silently keep its coarse fallback forever.
	if (Header.VirtualWidth != Record.VirtualWidth || Header.VirtualHeight != Record.VirtualHeight
		|| Header.MipCount != Record.MipCount)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': the archive is {}x{} with {} mips, the descriptor says {}x{} with {}", Desc.DebugName,
			Header.VirtualWidth, Header.VirtualHeight, Header.MipCount, Record.VirtualWidth,
			Record.VirtualHeight, Record.MipCount);
		return false;
	}

	Record.Tiles = std::move(Header.Tiles);
	Record.TileIndexByPage.assign(Record.TotalPages, KInvalidIndex);
	for (std::uint32_t TileIndex = 0; TileIndex < Record.Tiles.size(); ++TileIndex)
	{
		const VirtualTextureCodec::FVirtualTextureTile& Tile = Record.Tiles[TileIndex];
		const std::uint32_t PageIndex = PageIndexOf(Record, Tile.Mip, Tile.PageX, Tile.PageY);
		if (PageIndex != KInvalidIndex)
		{
			Record.TileIndexByPage[PageIndex] = TileIndex;
		}
	}
	return true;
}

FVirtualTextureId FVirtualTextureModule::RegisterVirtualTexture(const FVirtualTextureDesc& Desc)
{
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("VirtualTexture", "RegisterVirtualTexture before Initialize");
		return FVirtualTextureId{};
	}
	if (Desc.VirtualWidth == 0u || Desc.VirtualHeight == 0u
		|| (Desc.VirtualWidth % KVTPageSize) != 0u || (Desc.VirtualHeight % KVTPageSize) != 0u
		|| Desc.VirtualWidth > VirtualTextureCodec::KMaxVirtualEdge
		|| Desc.VirtualHeight > VirtualTextureCodec::KMaxVirtualEdge)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': a virtual texture must be a non-zero multiple of {} texels up to {}", Desc.DebugName,
			KVTPageSize, VirtualTextureCodec::KMaxVirtualEdge);
		return FVirtualTextureId{};
	}
	if (Desc.SourceType == EVirtualTextureSourceType::RuntimeBake && Desc.BakeProvider == nullptr)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an RVT needs a bake provider", Desc.DebugName);
		return FVirtualTextureId{};
	}

	std::uint32_t Index = KInvalidIndex;
	for (std::uint32_t Candidate = 0; Candidate < KVTMaxVirtualTextures; ++Candidate)
	{
		if (!Textures[Candidate].bLive)
		{
			Index = Candidate;
			break;
		}
	}
	if (Index == KInvalidIndex)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': all {} virtual-texture slots are in use", Desc.DebugName,
			KVTMaxVirtualTextures);
		return FVirtualTextureId{};
	}

	FVirtualTextureRecord Record{};
	Record.VirtualWidth  = Desc.VirtualWidth;
	Record.VirtualHeight = Desc.VirtualHeight;
	Record.PageCountX    = Desc.VirtualWidth / KVTPageSize;
	Record.PageCountY    = Desc.VirtualHeight / KVTPageSize;
	Record.MipCount      = VirtualTextureCodec::ComputeMipCount(Record.PageCountX, Record.PageCountY);
	Record.SourceType    = Desc.SourceType;
	Record.BakeProvider  = (Desc.SourceType == EVirtualTextureSourceType::RuntimeBake)
		? Desc.BakeProvider
		: nullptr;
	Record.VirtualFilePath = Desc.VirtualFilePath;
	Record.DebugName       = Desc.DebugName;
	BuildMipLayout(Record);

	Record.Pages.assign(Record.TotalPages, FVirtualPage{});
	Record.TableShadow.assign(Record.TotalPages, 0u);
	// Every page of the coarsest mip is a ROOT page: permanently resident, never evicted. That is the
	// invariant that makes "a virtual texture is never a hole" true by construction.
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const bool bRoot = (Mip + 1u == Record.MipCount);
		for (std::uint32_t Y = 0; Y < Record.MipHeight[Mip]; ++Y)
		{
			for (std::uint32_t X = 0; X < Record.MipWidth[Mip]; ++X)
			{
				Record.Pages[Record.MipOffset[Mip] + Y * Record.MipWidth[Mip] + X].bRoot = bRoot;
			}
		}
	}

	if (Desc.SourceType == EVirtualTextureSourceType::StreamingFile)
	{
		if (!LoadTileDirectory(Record, Desc))
		{
			return FVirtualTextureId{};
		}
	}
	else
	{
		Record.TileIndexByPage.assign(Record.TotalPages, KInvalidIndex);
	}

	Record.PageTable = RHI->CreateTexture(MakePageTableDesc(Record));
	if (!Record.PageTable.IsValid())
	{
		MAHO_LOG_ERROR("VirtualTexture", "'{}': the R32_UInt page table could not be created",
			Desc.DebugName);
		return FVirtualTextureId{};
	}

	Record.VtId                 = NextVtId++;
	Record.bLive                = true;
	Record.bTableDirty          = true;
	Record.bTableNeedsUpload    = true;
	Record.bPageTableInitialized = false;

	const std::uint32_t VtId = Record.VtId;
	const std::uint32_t RootPageCount = Record.MipWidth[Record.MipCount - 1u]
		* Record.MipHeight[Record.MipCount - 1u];
	(void)RootPageCount; // diagnostics only: the log below compiles out in a Shipping build
	const bool bBake = (Record.SourceType == EVirtualTextureSourceType::RuntimeBake);
	Textures[Index]  = std::move(Record);

	// Queue the ROOT pages (the whole coarsest mip) for the very first Update pass. They are deliberately
	// NOT uploaded here: a registration happens at a frame boundary, where the plugin owns no command
	// list, and a blocking one-shot upload would be exactly the `BlockingUploadCounter` bump this pool
	// exists to avoid. `Setup` runs before every consumer, so the root tile is resident before the first
	// sample of this texture.
	{
		const FVirtualTextureRecord& Live = Textures[Index];
		const std::lock_guard<std::mutex> Guard(RequestLock);
		for (std::uint32_t Y = 0; Y < Live.MipHeight[Live.MipCount - 1u]; ++Y)
		{
			for (std::uint32_t X = 0; X < Live.MipWidth[Live.MipCount - 1u]; ++X)
			{
				CpuRequests.push_back(FQueuedRequest{ Index,
					PageIndexOf(Live, Live.MipCount - 1u, X, Y), bBake });
			}
		}
	}

	MAHO_LOG_INFO("VirtualTexture",
		"registered '{}': {}x{} texels, {}x{} pages, {} mips, {} pages total, {} tiles, rootPages={}, "
		"source={}",
		Desc.DebugName, Textures[Index].VirtualWidth, Textures[Index].VirtualHeight,
		Textures[Index].PageCountX, Textures[Index].PageCountY, Textures[Index].MipCount,
		Textures[Index].TotalPages, Textures[Index].Tiles.size(), RootPageCount,
		ToString(Textures[Index].SourceType));

	return FVirtualTextureId{ VtId };
}

bool FVirtualTextureModule::UnregisterVirtualTexture(FVirtualTextureId Vt)
{
	if (!Vt.IsValid())
	{
		return false;
	}
	for (FVirtualTextureRecord& Record : Textures)
	{
		if (!Record.bLive || Record.VtId != Vt.Id)
		{
			continue;
		}
		for (FPhysicalSlot& Slot : PhysicalSlots)
		{
			if (Slot.bOccupied && Slot.VtId == Vt.Id)
			{
				Slot = FPhysicalSlot{};
			}
		}
		if (Record.PageTable.IsValid() && RHI != nullptr)
		{
			RHI->DestroyTexture(Record.PageTable);
		}
		MAHO_LOG_INFO("VirtualTexture", "unregistered '{}' ({} pages released)", Record.DebugName,
			Record.TotalPages);
		Record = FVirtualTextureRecord{};
		RefreshStats();
		return true;
	}
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// CPU-issued requests
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualTextureModule::RequestPage(FVirtualTextureId Vt, std::uint32_t PageX,
	std::uint32_t PageY, std::uint32_t MipLevel)
{
	if (!Vt.IsValid() || !bInitialized)
	{
		return;
	}
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		const FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || Record.VtId != Vt.Id)
		{
			continue;
		}
		const std::uint32_t PageIndex = PageIndexOf(Record, MipLevel, PageX, PageY);
		if (PageIndex == KInvalidIndex)
		{
			return;
		}
		const std::lock_guard<std::mutex> Guard(RequestLock);
		CpuRequests.push_back(FQueuedRequest{ Index, PageIndex, false });
		return;
	}
}

void FVirtualTextureModule::MarkRegionDirty(FVirtualTextureId Vt, std::uint32_t MinPageX,
	std::uint32_t MinPageY, std::uint32_t MaxPageX, std::uint32_t MaxPageY, std::uint32_t MipLevel)
{
	if (!Vt.IsValid() || !bInitialized)
	{
		return;
	}
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		const FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || Record.VtId != Vt.Id)
		{
			continue;
		}
		if (Record.SourceType != EVirtualTextureSourceType::RuntimeBake)
		{
			MAHO_LOG_WARN("VirtualTexture",
				"'{}': MarkRegionDirty on a StreamingFile texture is ignored (nothing to re-bake)",
				Record.DebugName);
			return;
		}
		if (MipLevel >= Record.MipCount)
		{
			return;
		}
		const std::uint32_t MaxX = (std::min)(MaxPageX, Record.MipWidth[MipLevel] - 1u);
		const std::uint32_t MaxY = (std::min)(MaxPageY, Record.MipHeight[MipLevel] - 1u);
		const std::uint32_t MinX = (std::min)(MinPageX, MaxX);
		const std::uint32_t MinY = (std::min)(MinPageY, MaxY);

		const std::lock_guard<std::mutex> Guard(RequestLock);
		for (std::uint32_t Y = MinY; Y <= MaxY; ++Y)
		{
			for (std::uint32_t X = MinX; X <= MaxX; ++X)
			{
				CpuRequests.push_back(
					FQueuedRequest{ Index, PageIndexOf(Record, MipLevel, X, Y), true });
			}
		}
		return;
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The streaming pump
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualTextureModule::EnqueuePage(std::uint32_t VtIndex, std::uint32_t PageIndex, bool bBake)
{
	if (VtIndex >= KVTMaxVirtualTextures || PageIndex == KInvalidIndex)
	{
		return;
	}
	const FVirtualTextureRecord& Record = Textures[VtIndex];
	if (!Record.bLive || PageIndex >= Record.Pages.size())
	{
		return;
	}
	for (FPendingPage& Existing : PendingPages)
	{
		if (Existing.VtIndex == VtIndex && Existing.PageIndex == PageIndex)
		{
			// Already queued: a bake request upgrades a plain stream-in (an edited RVT page must be
			// RE-PRODUCED, not merely fetched), and never the other way around.
			Existing.bBake = Existing.bBake || bBake;
			return;
		}
	}
	PendingPages.push_back(FPendingPage{ VtIndex, PageIndex, bBake });
}

void FVirtualTextureModule::DrainFeedback(std::size_t Slot)
{
	PendingPages.clear();
	ResolvedPages.clear();
	if (RHI == nullptr || Slot >= SlotCount)
	{
		return;
	}

	// ── 1) GPU feedback: a PERSISTENTLY MAPPED read (invalidate + memcpy). No staging buffer, no fence,
	//       no `WaitIdle`, and therefore no `BlockingReadbackCounter` movement. The ring this slot used K
	//       frames ago was written by that frame's consumer pass, and this slot's fence has been waited.
	std::vector<std::byte> Words(KFeedbackBytes, std::byte{ 0 });
	if (FeedbackBuffers[Slot].IsValid() && RHI->ReadbackBuffer(FeedbackBuffers[Slot], Words))
	{
		std::uint32_t Count = 0;
		std::memcpy(&Count, Words.data(), sizeof(Count));
		Count = (std::min)(Count, KVTMaxFeedbackRequests);
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			std::uint32_t Word = 0;
			std::memcpy(&Word,
				Words.data() + (1u + static_cast<std::size_t>(Index)) * sizeof(std::uint32_t),
				sizeof(Word));

			const std::uint32_t VtId = RequestVtId(Word);
			if (VtId == 0u)
			{
				continue;
			}
			Stats.FeedbackRequests += 1u;
			std::uint32_t VtIndex = KInvalidIndex;
			for (std::uint32_t Candidate = 0; Candidate < KVTMaxVirtualTextures; ++Candidate)
			{
				if (Textures[Candidate].bLive && Textures[Candidate].VtId == VtId)
				{
					VtIndex = Candidate;
					break;
				}
			}
			if (VtIndex == KInvalidIndex)
			{
				continue; // a request for a texture that has been unregistered since the shader ran
			}
			const std::uint32_t PageIndex =
				PageIndexOf(Textures[VtIndex], RequestMip(Word), RequestPageX(Word), RequestPageY(Word));
			if (PageIndex == KInvalidIndex)
			{
				continue;
			}
			Textures[VtIndex].Pages[PageIndex].LastUsedFrame = FrameCounter;
			EnqueuePage(VtIndex, PageIndex, false);
		}
	}

	// ── 2) Clear the ring IMMEDIATELY after reading it, on the CPU, through the same persistently mapped
	//       path: a plain memcpy + flush with zero staging and zero device interaction. This is what makes
	//       the ring reusable on the MOBILE (Vulkan 1.1) track too, where `FillBuffer` is a documented
	//       no-op — a command-stream clear would silently never happen there.
	if (FeedbackBuffers[Slot].IsValid())
	{
		const std::vector<std::byte> Zero(KFeedbackBytes, std::byte{ 0 });
		(void)RHI->UploadBuffer(FeedbackBuffers[Slot],
			std::span<const std::byte>(Zero.data(), Zero.size()));
	}

	// ── 3) CPU-issued requests (registration / `RequestPage` / `MarkRegionDirty`).
	{
		std::vector<FQueuedRequest> Requests;
		{
			const std::lock_guard<std::mutex> Guard(RequestLock);
			Requests.swap(CpuRequests);
		}
		for (const FQueuedRequest& Request : Requests)
		{
			EnqueuePage(Request.VtIndex, Request.PageIndex, Request.bBake);
		}
	}

	ResolvePendingPages();

	for (FVirtualTextureRecord& Record : Textures)
	{
		if (Record.bLive && Record.bTableDirty)
		{
			RebuildPageTable(Record);
			Record.bTableDirty       = false;
			Record.bTableNeedsUpload = true;
		}
	}
}

void FVirtualTextureModule::ResolvePendingPages()
{
	const std::uint32_t Budget = Config.MaxPagesUploadedPerFrame;

	for (const FPendingPage& Pending : PendingPages)
	{
		if (ResolvedPages.size() >= Budget)
		{
			break; // the rest stays requested and arrives next frame (bounded hitch, never a spike)
		}
		FVirtualTextureRecord& Record = Textures[Pending.VtIndex];
		if (!Record.bLive || Pending.PageIndex >= Record.Pages.size())
		{
			continue;
		}
		FVirtualPage& Page = Record.Pages[Pending.PageIndex];
		Page.LastUsedFrame = FrameCounter;

		// An RVT page is PRODUCED, never fetched: every one of them is a bake, whatever queued it (a
		// dirty-region edit, the registration's root page, or an ordinary GPU feedback request).
		const bool bRvt = (Record.SourceType == EVirtualTextureSourceType::RuntimeBake);

		if (Page.bResident)
		{
			if (!Pending.bBake)
			{
				continue; // already there: an SVT hit costs nothing, and an RVT hit was already baked
			}
			// A resident RVT page is re-baked IN PLACE: same slot, new contents, page table untouched.
			if (bRvt)
			{
				Stats.RvtBakedPages += 1u;
			}
			ResolvedPages.push_back(
				FResolvedPage{ Pending.VtIndex, Pending.PageIndex, Page.Slot, true });
			continue;
		}

		const std::uint32_t SlotIndex = AcquireSlot(Page.bRoot);
		if (SlotIndex == KInvalidIndex)
		{
			continue; // only root pages are resident: this page genuinely does not fit this frame
		}
		Page.bResident     = true;
		Page.Slot          = SlotIndex;
		Record.bTableDirty = true;

		FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
		Slot.bOccupied      = true;
		Slot.VtId           = Record.VtId;
		Slot.PageIndex      = Pending.PageIndex;
		Slot.bRoot          = Page.bRoot;
		Slot.LastUsedFrame  = FrameCounter;

		Stats.StreamedInPages += 1u;
		if (bRvt)
		{
			Stats.RvtBakedPages += 1u;
		}
		ResolvedPages.push_back(
			FResolvedPage{ Pending.VtIndex, Pending.PageIndex, SlotIndex, bRvt });
	}
}

std::uint32_t FVirtualTextureModule::AcquireSlot(bool bRoot)
{
	(void)bRoot;
	for (std::uint32_t Index = 0; Index < PhysicalSlots.size(); ++Index)
	{
		if (!PhysicalSlots[Index].bOccupied)
		{
			return Index;
		}
	}

	// LRU over the NON-root tiles: a root page is the coarse shell every finer page falls back to, so
	// evicting one would turn a texture into a hole. `PhysicalSlots` is sized to always leave at least one
	// non-root tile for every registration slot, so this scan finds a victim whenever a page can fit.
	std::uint32_t Victim = KInvalidIndex;
	std::uint64_t Oldest = ~0ull;
	for (std::uint32_t Index = 0; Index < PhysicalSlots.size(); ++Index)
	{
		const FPhysicalSlot& Slot = PhysicalSlots[Index];
		if (!Slot.bOccupied || Slot.bRoot)
		{
			continue;
		}
		if (Slot.LastUsedFrame < Oldest)
		{
			Oldest = Slot.LastUsedFrame;
			Victim = Index;
		}
	}
	if (Victim == KInvalidIndex)
	{
		return KInvalidIndex;
	}
	EvictSlot(Victim);
	return Victim;
}

void FVirtualTextureModule::EvictSlot(std::uint32_t SlotIndex)
{
	if (SlotIndex >= PhysicalSlots.size())
	{
		return;
	}
	FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
	if (!Slot.bOccupied)
	{
		return;
	}
	for (FVirtualTextureRecord& Record : Textures)
	{
		if (!Record.bLive || Record.VtId != Slot.VtId)
		{
			continue;
		}
		if (Slot.PageIndex < Record.Pages.size())
		{
			Record.Pages[Slot.PageIndex].bResident = false;
			Record.Pages[Slot.PageIndex].Slot      = 0u;
			// The page table must now name the evicted page's nearest resident ANCESTOR:
			// `RebuildPageTable` derives that purely from the residency flags, so marking the texture
			// dirty is the whole update.
			Record.bTableDirty = true;
		}
		break;
	}
	Stats.EvictedPages += 1u;
	Slot = FPhysicalSlot{};
}

void FVirtualTextureModule::RebuildPageTable(FVirtualTextureRecord& Record)
{
	if (Record.TableShadow.size() != Record.TotalPages)
	{
		Record.TableShadow.assign(Record.TotalPages, 0u);
	}
	const std::uint32_t TilesX = (std::max)(1u, Config.PhysicalTilesX);

	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const std::uint32_t Width  = Record.MipWidth[Mip];
		const std::uint32_t Height = Record.MipHeight[Mip];
		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				const std::uint32_t PageIndex = Record.MipOffset[Mip] + Y * Width + X;
				std::uint32_t       Entry     = 0u;
				// Coarsest-first walk of the ancestor chain: the first RESIDENT level wins, and the
				// deepest level (the root mip, which is never evicted) is the guaranteed backstop.
				for (std::uint32_t Level = Mip; Level < Record.MipCount; ++Level)
				{
					const std::uint32_t Shift     = Level - Mip;
					const std::uint32_t CoverageX = Record.MipWidth[Level];
					const std::uint32_t CoverageY = Record.MipHeight[Level];
					const std::uint32_t AncestorX = (std::min)(X >> Shift, CoverageX - 1u);
					const std::uint32_t AncestorY = (std::min)(Y >> Shift, CoverageY - 1u);
					const std::uint32_t AncestorPage =
						Record.MipOffset[Level] + AncestorY * CoverageX + AncestorX;
					if (AncestorPage >= Record.Pages.size() || !Record.Pages[AncestorPage].bResident)
					{
						continue;
					}
					const std::uint32_t Slot = Record.Pages[AncestorPage].Slot;
					Entry = PackPageEntry(Slot % TilesX, Slot / TilesX, Level);
					break;
				}
				Record.TableShadow[PageIndex] = Entry;
			}
		}
	}
}

void FVirtualTextureModule::RefreshStats()
{
	std::uint32_t Resident = 0;
	for (const FPhysicalSlot& Slot : PhysicalSlots)
	{
		if (Slot.bOccupied)
		{
			++Resident;
		}
	}
	Stats.ResidentPages         = Resident;
	Stats.PhysicalCapacityPages = static_cast<std::uint32_t>(PhysicalSlots.size());
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The frame pump
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FVirtualTextureModule::SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	++FrameCounter;
	if (!bInitialized || RHI == nullptr || SlotCount == 0)
	{
		return;
	}
	const std::size_t Slot = (std::min)(static_cast<std::size_t>(Adv.Slot), SlotCount - 1u);

	bool bAnyLive = false;
	for (const FVirtualTextureRecord& Record : Textures)
	{
		bAnyLive = bAnyLive || Record.bLive;
	}
	if (!bAnyLive)
	{
		return;
	}

	// Everything below happens BEFORE a single pass is recorded, so a page that arrives this frame is
	// already resident (and already in the page table) when this frame's consumer pass is recorded.
	DrainFeedback(Slot);
	RecordPasses(RDG, Slot);
	RefreshStats();
}

void FVirtualTextureModule::RecordPasses(IRDGBuilder& RDG, std::size_t Slot)
{
	const FRHITextureDesc AtlasDesc        = MakeAtlasDesc();
	const std::uint32_t   LayerCount       = (std::min)(Config.LayerCount, KVTMaxLayers);

	std::array<FRDGTextureHandle, KVTMaxLayers> AtlasGraphs{};
	for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
	{
		if (!AtlasTextures[Layer].IsValid())
		{
			continue;
		}
		AtlasGraphs[Layer] = RDG.ImportExternalTexture("VirtualTexture.Atlas", AtlasTextures[Layer],
			AtlasDesc, bAtlasInitialized ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);
	}

	// The page tables, imported FRESH every frame: an external texture arrives with the layout the caller
	// says it is in, and the `Publish` pass below is what guarantees that answer is always `ShaderRead`.
	std::array<FRDGTextureHandle, KVTMaxVirtualTextures> TableGraphs{};
	std::array<bool, KVTMaxVirtualTextures>              TableLive{};
	bool                                                 bAnyTable = false;
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		const FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || !Record.PageTable.IsValid())
		{
			continue;
		}
		TableGraphs[Index] = RDG.ImportExternalTexture("VirtualTexture.PageTable", Record.PageTable,
			MakePageTableDesc(Record),
			Record.bPageTableInitialized ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);
		TableLive[Index] = TableGraphs[Index].IsValid();
		bAnyTable         = bAnyTable || TableLive[Index];
	}

	// ── The frame's work, resolved into plain, self-contained records ────────────────────────────
	std::vector<FTileUpload>      TileUploads;
	std::vector<FRvtBake>         Bakes;
	std::vector<FTableUploadPlan> TablePlans;

	std::uint32_t TileUploadIndex = 0;
	for (const FResolvedPage& Resolved : ResolvedPages)
	{
		if (Resolved.VtIndex >= KVTMaxVirtualTextures || Resolved.Slot >= PhysicalSlots.size())
		{
			continue;
		}
		FVirtualTextureRecord& Record = Textures[Resolved.VtIndex];
		if (!Record.bLive)
		{
			continue;
		}
		if (TileUploadIndex >= KMaxPageUploadsPerFrame)
		{
			break;
		}

		const std::uint32_t DstX = (Resolved.Slot % (std::max)(1u, Config.PhysicalTilesX))
			* KVTPhysicalTileSize;
		const std::uint32_t DstY = (Resolved.Slot / (std::max)(1u, Config.PhysicalTilesX))
			* KVTPhysicalTileSize;

		std::uint32_t PageX    = 0;
		std::uint32_t PageY    = 0;
		std::uint32_t MipLevel = 0;
		DecodePageIndex(Record, Resolved.PageIndex, MipLevel, PageX, PageY);

		if (Record.SourceType == EVirtualTextureSourceType::RuntimeBake)
		{
			if (Record.BakeProvider == nullptr)
			{
				continue;
			}
			FRvtBake Bake{};
			Bake.Provider = Record.BakeProvider;
			Bake.DstX     = DstX;
			Bake.DstY     = DstY;
			Bake.PageX    = PageX;
			Bake.PageY    = PageY;
			Bake.MipLevel = MipLevel;
			Bakes.push_back(Bake);
			++TileUploadIndex;
			continue;
		}

		if (Resolved.PageIndex >= Record.TileIndexByPage.size()
			|| Record.TileIndexByPage[Resolved.PageIndex] == KInvalidIndex
			|| Record.TileIndexByPage[Resolved.PageIndex] >= Record.Tiles.size())
		{
			continue; // the archive does not carry this page: the coarse fallback stays in charge
		}
		const VirtualTextureCodec::FVirtualTextureTile& Tile =
			Record.Tiles[Record.TileIndexByPage[Resolved.PageIndex]];

		FTileUpload Upload{};
		Upload.StagingOffset = TileUploadIndex * KVTTileBytes;
		Upload.DstX          = DstX;
		Upload.DstY          = DstY;
		Upload.FileOffset    = Tile.FileOffset;
		Upload.ByteSize      = Tile.ByteSize;
		Upload.VirtualPath   = Record.VirtualFilePath;
		TileUploads.push_back(std::move(Upload));
		++TileUploadIndex;
	}

	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || !TableLive[Index])
		{
			continue;
		}
		if (!Record.bTableNeedsUpload && Record.bPageTableInitialized)
		{
			continue;
		}
		FTableUploadPlan Plan;
		Plan.Graph         = TableGraphs[Index];
		Plan.StagingOffset = KTileStageBase + static_cast<std::uint64_t>(Index) * KTableStageBytes;
		Plan.Bytes.resize(static_cast<std::size_t>(Record.TotalPages) * sizeof(std::uint32_t));
		if (!Record.TableShadow.empty())
		{
			std::memcpy(Plan.Bytes.data(), Record.TableShadow.data(), Plan.Bytes.size());
		}
		Plan.Mips.reserve(Record.MipCount);
		std::uint32_t ByteOffset = 0;
		for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
		{
			FTableMipUpload MipUpload{};
			MipUpload.Width      = Record.MipWidth[Mip];
			MipUpload.Height     = Record.MipHeight[Mip];
			MipUpload.MipLevel   = Mip;
			MipUpload.ByteOffset = ByteOffset;
			Plan.Mips.push_back(MipUpload);
			ByteOffset += MipUpload.Width * MipUpload.Height
				* static_cast<std::uint32_t>(sizeof(std::uint32_t));
		}
		TablePlans.push_back(std::move(Plan));
		Record.bTableNeedsUpload = false;
	}

	const bool bHasCopies = !TileUploads.empty() || !TablePlans.empty();
	const bool bHasBakes  = !Bakes.empty();

	// ── Pass 1: `VirtualTexture.Update` — SVT tile copies + page-table chain uploads ───────────
	if (bHasCopies)
	{
		const FRHIBufferHandle Staging = StagingBuffers[Slot];
		IRHI* const            Rhi     = RHI;
		IVirtualFileSystem* const Vfs  = GetVFS();

		(void)RDG.AddPass("VirtualTexture.Update",
			[LayerCount, AtlasGraphs, TablePlans = std::move(TablePlans),
				TileUploads = std::move(TileUploads), Staging, Rhi, Vfs](
				IRDGPassBuilder& Pass) mutable -> FRDGExecuteFn
			{
				for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
				{
					if (AtlasGraphs[Layer].IsValid())
					{
						Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::TransferDst);
					}
				}
				for (const FTableUploadPlan& Plan : TablePlans)
				{
					if (Plan.Graph.IsValid())
					{
						// ONE barrier per page table, not one per mip: the whole chain is uploaded in the
						// same pass and the per-pass barrier budget is a hard 24.
						Pass.WriteTexture(Plan.Graph, ERHITextureState::TransferDst);
					}
				}

				return [LayerCount, AtlasGraphs, TablePlans = std::move(TablePlans),
						   TileUploads = std::move(TileUploads), Staging, Rhi, Vfs](
						   const FRDGPassContext& Context)
				{
					if (Rhi == nullptr || !Staging.IsValid())
					{
						return;
					}
					IRHICommandList& List = Context.CommandList;

					// 1) The `.mvtex` bytes: ONE `ReadFileRange` per page, straight into the persistently
					//    mapped staging region. A short read (a corrupt archive) is zero-padded rather than
					//    failing the frame, so a single bad tile degrades to a flat tile, never to a hole.
					std::vector<std::byte> TileBytes;
					for (const FTileUpload& Upload : TileUploads)
					{
						if (Vfs == nullptr)
						{
							break;
						}
						TileBytes.clear();
						if (!Vfs->ReadFileRange(Upload.VirtualPath, Upload.FileOffset,
								static_cast<std::size_t>(Upload.ByteSize), TileBytes))
						{
							continue;
						}
						if (TileBytes.size() < KVTTileBytes)
						{
							TileBytes.resize(KVTTileBytes, std::byte{ 0 });
						}
						(void)Rhi->UploadBuffer(Staging,
							std::span<const std::byte>(TileBytes.data(), KVTTileBytes),
							Upload.StagingOffset);
					}

					// 2) One `vkCmdCopyBufferToImage` per tile per layer: frame-recorded, zero WaitIdle,
					//    zero `BlockingUploadCounter`.
					for (const FTileUpload& Upload : TileUploads)
					{
						FRHITextureCopyRegion Region{};
						Region.MipLevel  = 0;
						Region.DstOffset = FRHIOffset3D{ static_cast<std::int32_t>(Upload.DstX),
							static_cast<std::int32_t>(Upload.DstY), 0 };
						Region.Extent    = FRHIExtent3D{ KVTPhysicalTileSize, KVTPhysicalTileSize, 1 };
						for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
						{
							const FRHITextureHandle Atlas = Context.GetRHITexture(AtlasGraphs[Layer]);
							if (Atlas.IsValid())
							{
								List.CopyBufferToTexture(Staging, Atlas, Region, Upload.StagingOffset);
							}
						}
					}

					// 3) The page-table chains: one staging memcpy per texture and one copy per mip.
					for (const FTableUploadPlan& Plan : TablePlans)
					{
						const FRHITextureHandle Table = Context.GetRHITexture(Plan.Graph);
						if (!Table.IsValid() || Plan.Bytes.empty())
						{
							continue;
						}
						if (!Rhi->UploadBuffer(Staging,
								std::span<const std::byte>(Plan.Bytes.data(), Plan.Bytes.size()),
								Plan.StagingOffset))
						{
							continue;
						}
						for (const FTableMipUpload& MipUpload : Plan.Mips)
						{
							FRHITextureCopyRegion Region{};
							Region.MipLevel = MipUpload.MipLevel;
							// `{0,0,0}` == the WHOLE mip, which is exactly the chain slice that lives at
							// `Plan.StagingOffset + ByteOffset`.
							Region.Extent = FRHIExtent3D{ 0, 0, 0 };
							List.CopyBufferToTexture(Staging, Table, Region,
								Plan.StagingOffset + MipUpload.ByteOffset);
						}
					}
				};
			});
	}

	// ── Pass 2: `VirtualTexture.Bake` — RVT pages produced by a provider ───────────────────────
	if (bHasBakes)
	{
		(void)RDG.AddPass("VirtualTexture.Bake",
			[AtlasGraphs, Bakes = std::move(Bakes)](IRDGPassBuilder& Pass) mutable -> FRDGExecuteFn
			{
				if (AtlasGraphs[0].IsValid())
				{
					Pass.WriteTexture(AtlasGraphs[0], ERHITextureState::StorageWrite);
				}
				return [AtlasGraphs, Bakes = std::move(Bakes)](const FRDGPassContext& Context)
				{
					const FRHITextureHandle Atlas = Context.GetRHITexture(AtlasGraphs[0]);
					if (!Atlas.IsValid())
					{
						return;
					}
					for (const FRvtBake& Bake : Bakes)
					{
						if (Bake.Provider == nullptr)
						{
							continue;
						}
						const FRHIOffset3D Offset{ static_cast<std::int32_t>(Bake.DstX),
							static_cast<std::int32_t>(Bake.DstY), 0 };
						Bake.Provider->OnBakeVirtualPage(Context.CommandList, Atlas, Offset,
							KVTPhysicalTileSize, Bake.PageX, Bake.PageY, Bake.MipLevel);
					}
				};
			});
	}

	// ── Pass 3: `VirtualTexture.Publish` — leave every pooled texture in `ShaderRead` ──────────
	//
	// This pass records NO commands; it exists for its barriers and, more importantly, for its WRITE
	// claims: the ledger orders every foreign consumer pass (a material sampling the atlas, a debug view
	// of the page table) AFTER it, so a consumer can never sample an image that is still in
	// `TRANSFER_DST_OPTIMAL`, and the next frame's `ImportExternalTexture(..., ShaderRead)` is always
	// telling the truth about the layout it finds.
	if (bAnyTable || AtlasGraphs[0].IsValid())
	{
		(void)RDG.AddPass("VirtualTexture.Publish",
			[AtlasGraphs, TableGraphs, TableLive, LayerCount](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
				{
					if (AtlasGraphs[Layer].IsValid())
					{
						Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::ShaderRead);
					}
				}
				for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
				{
					if (TableLive[Index] && TableGraphs[Index].IsValid())
					{
						Pass.WriteTexture(TableGraphs[Index], ERHITextureState::ShaderRead);
					}
				}
				return [](const FRDGPassContext&) {};
			});

		// The NEXT frame's import may now assume `ShaderRead` for every texture this frame published.
		bAtlasInitialized = true;
		for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
		{
			if (TableLive[Index])
			{
				Textures[Index].bPageTableInitialized = true;
			}
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Accessors
// ══════════════════════════════════════════════════════════════════════════════════════════════

FRHITextureHandle FVirtualTextureModule::GetPhysicalAtlasTexture(std::uint32_t Layer) const noexcept
{
	return (Layer < KVTMaxLayers) ? AtlasTextures[Layer] : FRHITextureHandle{};
}

FRHITextureHandle FVirtualTextureModule::GetPageTableTexture(FVirtualTextureId Vt) const noexcept
{
	for (const FVirtualTextureRecord& Record : Textures)
	{
		if (Record.bLive && Record.VtId == Vt.Id)
		{
			return Record.PageTable;
		}
	}
	return FRHITextureHandle{};
}

FRHIBufferHandle FVirtualTextureModule::GetFeedbackBuffer(std::size_t Slot) const noexcept
{
	return (Slot < FeedbackBuffers.size()) ? FeedbackBuffers[Slot] : FRHIBufferHandle{};
}

FVirtualTextureStats FVirtualTextureModule::GetStats() const noexcept
{
	return Stats;
}

FVirtualTextureConfig FVirtualTextureModule::GetConfig() const noexcept
{
	return Config;
}

} // namespace Maho::VirtualTexture

/// The two plugins this DLL cannot come up without. Both are resolved through `GetService<T>()`, never
/// through a `.lib`, so this list is a START ORDER requirement and not a link dependency.
static constexpr const char* KVirtualTextureDependencies[] = { "Render", "RHI", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::VirtualTexture::FVirtualTextureModule, "VirtualTexture",
	KVirtualTextureDependencies)
