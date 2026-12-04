/// @file
/// @brief Generation-checked handle pools, Set 0 layout cache, per-slot deferred destruction and
///        buffer/texture/pipeline creation for `RHI.dll` (`FVulkanResourceManager`).
/// @note PRIVATE to `RHI.dll`. Nothing here crosses the DLL boundary: the upper layer only ever holds
///       an 8-byte `{Index, Generation}` value handle, so no module can `delete` another module's GPU
///       object.
/// @note Deferred destruction is the core dangling-reference defence. A destroyed resource is removed
///       from its pool IMMEDIATELY (its generation bumps, so new recordings cannot resolve the stale
///       handle) while the underlying `Vk*` object waits two full ring cycles before it is freed.
///       Two cycles are required, not one: the pending entry is pushed into the CURRENT slot's queue,
///       so only after that slot has been fenced twice has every other slot also been fenced at least
///       once — i.e. every submit that could still reference the object has provably completed.
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanTypes.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;
class FVulkanRenderPassCache;

/// @brief Hard ceiling for one texture's mip chain (`CreateTexture` clamps to it).
///
/// A fixed ceiling is what lets the per-mip storage views live in a value type: the array is part of the
/// texture entry instead of a heap allocation, so a `GetTexture` copy stays a plain memcpy of PODs plus
/// one refcount bump.
inline constexpr std::uint32_t KMaxTextureMipLevels = 16;

/// @brief Single-LEVEL views of a STORAGE texture that owns more than one mip.
///
/// Vulkan forbids a `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` descriptor from pointing at a view whose
/// `levelCount > 1`, so a mip-chain that a compute shader writes level by level (downsample / upsample /
/// blur) must bind a `levelCount == 1` view per level. The full-mip `FVulkanTexture::View` stays what a
/// SAMPLED binding uses; this side table is only for storage bindings.
struct FVulkanStorageMipViews
{
	std::array<VkImageView, KMaxTextureMipLevels> Views{};
	std::uint32_t                                 Count = 0;
};

/// @brief A live `VkBuffer` plus the data every recording thread needs (a value copy is enough).
struct FVulkanBuffer
{
	VkBuffer          Buffer     = VK_NULL_HANDLE;
	VmaAllocation     Allocation = VK_NULL_HANDLE;
	void*             MappedData = nullptr;
	std::uint64_t     Size       = 0;
	ERHIBufferUsage   Usage      = ERHIBufferUsage::None;
	ERHIMemoryUsage   Memory     = ERHIMemoryUsage::GpuOnly;

	/// @brief `vkGetBufferDeviceAddress` result captured at creation (`0` when BDA is unavailable).
	///
	/// Resolved ONCE, because an address never changes for a buffer's lifetime; a per-call query would put a
	/// driver call on the hot path of every GPU-driven pass.
	std::uint64_t     DeviceAddress = 0;
};

struct FVulkanTexture
{
	VkImage           Image      = VK_NULL_HANDLE;
	VkImageView       View       = VK_NULL_HANDLE;
	VmaAllocation     Allocation = VK_NULL_HANDLE;
	std::uint32_t     Width      = 0;
	std::uint32_t     Height     = 0;
	std::uint32_t     MipLevels  = 1;
	ERHIFormat        Format     = ERHIFormat::Unknown;
	VkFormat          VkFormat   = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags Aspect    = VK_IMAGE_ASPECT_COLOR_BIT;
	ERHITextureUsage  Usage      = ERHITextureUsage::None;

	/// @brief Depth of a 3D image (`1` for every 2D / cube texture).
	std::uint32_t     Depth      = 1;
	/// @brief `VkImageCreateInfo::arrayLayers` (`1`, or `6` for a cube).
	std::uint32_t     ArrayLayers = 1;
	/// @brief The dimension the image was created with (`CreateTexture` validates against it).
	ERHITextureDimension Dimension = ERHITextureDimension::Texture2D;

	/// @brief Per-level views, allocated ONLY for `Storage && MipLevels > 1` (empty otherwise).
	///
	/// A `shared_ptr` rather than a member array: the texture entry is copied out of the handle pool on
	/// every bind, and paying 16 pointers for the common (single-mip) case would be pure waste.
	std::shared_ptr<FVulkanStorageMipViews> StorageMipViews;

	/// @brief The image view a STORAGE binding at `MipLevel` must use (`VK_NULL_HANDLE` when invalid).
	///
	/// The per-level table wins whenever it exists: a CUBE texture always has one (a CUBE view is not a
	/// legal storage-image view, so the table carries the `2D_ARRAY` views a compute shader writes), and
	/// a multi-mip 2D / 3D storage texture needs one `levelCount == 1` view per level. A plain single-mip
	/// 2D texture reuses the full `View` (its `levelCount` is already 1).
	[[nodiscard]] VkImageView GetStorageView(std::uint32_t MipLevel) const noexcept
	{
		if (StorageMipViews && MipLevel < StorageMipViews->Count)
		{
			return StorageMipViews->Views[MipLevel];
		}
		return (MipLevel == 0) ? View : VK_NULL_HANDLE;
	}
};

struct FVulkanPipeline
{
	VkPipeline       Pipeline            = VK_NULL_HANDLE;
	VkPipelineLayout Layout              = VK_NULL_HANDLE;
	/// @brief The Set 0 layout the pipeline was created with (bound by every Set 0 flush).
	VkDescriptorSetLayout SetLayout      = VK_NULL_HANDLE;
	std::uint32_t    UniformBindingCount = 0;
	std::uint32_t    SampledTextureBindingCount = 0;
	std::uint32_t    StorageBufferBindingCount  = 0;
	std::uint32_t    StorageImageBindingCount   = 0;
	std::uint32_t    PushConstantBytes   = 0;
	/// @brief `true` when the pipeline layout includes Set 1 (the global Bindless texture table).
	bool             bUseBindlessSet1    = false;	/// @brief `true` for a compute pipeline (`VK_PIPELINE_BIND_POINT_COMPUTE`).
	bool             bCompute            = false;
};

/// @brief Slot pool keyed by a value handle. Readers take a shared lock only long enough to copy the
///        entry out, so parallel command recording never blocks another recorder.
template <typename TEntry, typename TTag>
class TVulkanHandlePool
{
public:
	using FHandle = TRHIHandle<TTag>;

	[[nodiscard]] FHandle Add(TEntry Entry)
	{
		std::unique_lock Lock(Mutex);

		std::uint32_t Index = 0;
		if (!FreeIndices.empty())
		{
			Index = FreeIndices.back();
			FreeIndices.pop_back();
			Slots[Index].Entry = std::move(Entry);
		}
		else
		{
			Index = static_cast<std::uint32_t>(Slots.size());
			Slots.emplace_back();
			Slots.back().Entry = std::move(Entry);
			Slots.back().Generation = 1;
		}

		FSlot& Slot = Slots[Index];
		if (Slot.Generation == 0)
		{
			Slot.Generation = 1; // 0 is reserved for "invalid handle".
		}
		return FHandle{ Index, Slot.Generation };
	}

	[[nodiscard]] bool Get(FHandle Handle, TEntry& Out) const
	{
		std::shared_lock Lock(Mutex);
		if (Handle.Index >= Slots.size())
		{
			return false;
		}
		const FSlot& Slot = Slots[Handle.Index];
		if (Slot.Generation == 0 || Slot.Generation != Handle.Generation)
		{
			return false;
		}
		Out = Slot.Entry;
		return true;
	}

	/// @brief Invalidates the slot and hands the entry back for deferred destruction.
	[[nodiscard]] bool Remove(FHandle Handle, TEntry& Out)
	{
		std::unique_lock Lock(Mutex);
		if (Handle.Index >= Slots.size())
		{
			return false;
		}
		FSlot& Slot = Slots[Handle.Index];
		if (Slot.Generation == 0 || Slot.Generation != Handle.Generation)
		{
			return false;
		}

		Out = Slot.Entry;
		++Slot.Generation;
		if (Slot.Generation == 0)
		{
			Slot.Generation = 1;
		}
		Slot.Entry = TEntry{};
		FreeIndices.push_back(Handle.Index);
		return true;
	}

	[[nodiscard]] std::size_t LiveCount() const
	{
		std::shared_lock Lock(Mutex);
		return Slots.size() - FreeIndices.size();
	}

	/// @brief Detaches EVERY still-live entry (and clears the pool), handing ownership to the caller.
	///
	/// This is the shutdown-side leak reclaimer: an upper layer that forgot to destroy a resource must
	/// not turn into a VMA "all allocation must be freed before the allocator" assert. The caller frees
	/// the entries through its normal deferred-release path, so the exact same `vkDestroy*` sequence
	/// runs — only the trigger differs (a warning instead of a normal destroy call).
	[[nodiscard]] std::vector<TEntry> DrainAll()
	{
		std::unique_lock Lock(Mutex);

		std::vector<TEntry> Drained;
		Drained.reserve(Slots.size() - FreeIndices.size());
		for (FSlot& Slot : Slots)
		{
			if (Slot.Generation == 0)
			{
				continue;
			}
			Drained.push_back(Slot.Entry);
			Slot.Entry = TEntry{};
			++Slot.Generation;
			if (Slot.Generation == 0)
			{
				Slot.Generation = 1;
			}
		}

		Slots.clear();
		FreeIndices.clear();
		return Drained;
	}

	void Clear()
	{
		std::unique_lock Lock(Mutex);
		Slots.clear();
		FreeIndices.clear();
	}

private:
	struct FSlot
	{
		TEntry        Entry{};
		std::uint32_t Generation = 0;
	};

	mutable std::shared_mutex   Mutex;
	std::vector<FSlot>          Slots;
	std::vector<std::uint32_t>  FreeIndices;
};

class FVulkanResourceManager
{
public:
	FVulkanResourceManager() = default;
	~FVulkanResourceManager();

	FVulkanResourceManager(const FVulkanResourceManager&)            = delete;
	FVulkanResourceManager& operator=(const FVulkanResourceManager&) = delete;

	void Initialize(FVulkanContext& InContext, FVulkanRenderPassCache& InRenderPassCache,
		std::size_t FramesInFlight);
	/// @brief Frees every deferred object. The caller must have made the device idle first.
	void Shutdown();

	// ── Resources ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] FRHIBufferHandle   CreateBuffer(const FRHIBufferDesc& Desc);
	[[nodiscard]] bool               DestroyBuffer(FRHIBufferHandle Handle);
	/// @brief `vkGetBufferDeviceAddress` of a live buffer (`0` when BDA is off or the handle is stale).
	[[nodiscard]] std::uint64_t      GetBufferDeviceAddress(FRHIBufferHandle Handle) const noexcept;
	[[nodiscard]] bool               UploadBuffer(FRHIBufferHandle Handle, std::span<const std::byte> Data,
		std::uint64_t DestinationOffset);

	[[nodiscard]] FRHITextureHandle  CreateTexture(const FRHITextureDesc& Desc);
	[[nodiscard]] bool               DestroyTexture(FRHITextureHandle Handle);
	[[nodiscard]] bool               UploadTexture(FRHITextureHandle Handle,
		std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
		ERHITextureState FinalState);

	/// @brief One-shot, blocking mip-chain generation (`IRHI::GenerateTextureMipmaps`).
	///
	/// Records the SAME per-level barrier + blit sequence `IRHICommandList::GenerateMipmaps` records
	/// (`RecordMipmapChain`), but into a transient upload command buffer that is submitted on the shared
	/// upload fence — so an init-time upload / bake can build mips without owning a command list.
	[[nodiscard]] bool GenerateTextureMipmaps(FRHITextureHandle Handle,
		ERHITextureState CurrentState, ERHITextureState FinalState);

	[[nodiscard]] FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc);
	[[nodiscard]] bool               DestroyPipeline(FRHIPipelineHandle Handle);

	[[nodiscard]] FRHIComputePipelineHandle CreateComputePipeline(
		const FRHIComputePipelineDesc& Desc);
	[[nodiscard]] bool DestroyComputePipeline(FRHIComputePipelineHandle Handle);

	/// @brief Copies `OutData.size()` bytes out of `Handle` (`GpuToCpu` = invalidate + memcpy).
	[[nodiscard]] bool ReadbackBuffer(FRHIBufferHandle Handle, std::span<std::byte> OutData,
		std::uint64_t SourceOffset);

	/// @brief Copies mip 0 of `Handle` back as tightly packed RGBA8 (the AI / agent capture path).
	///
	/// Runs entirely on the caller's (RHI) thread: device idle, transient `GpuToCpu` staging buffer,
	/// `CurrentState -> TransferSrc -> copy -> CurrentState`, fence wait, then a `BGRA -> RGBA` swap for
	/// the two B8G8R8A8 formats. The texture is left EXACTLY in `CurrentState`, so the render graph's own
	/// layout tracking is never disturbed by a capture.
	[[nodiscard]] bool ReadbackTexture(FRHITextureHandle Handle, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState);

	// ── Lookup used by the recording path (value copies, no lock held by the caller) ───────

	[[nodiscard]] bool GetBuffer(FRHIBufferHandle Handle, FVulkanBuffer& Out) const;
	[[nodiscard]] bool GetTexture(FRHITextureHandle Handle, FVulkanTexture& Out) const;
	[[nodiscard]] bool GetPipeline(FRHIPipelineHandle Handle, FVulkanPipeline& Out) const;
	[[nodiscard]] bool GetComputePipeline(FRHIComputePipelineHandle Handle,
		FVulkanPipeline& Out) const;

	/// @brief Set 0 layout for the `(U, S, SB, SI)` tuple, created on FIRST use and then shared.
	///
	/// The tuple is the pipeline's declaration of its own Set 0 shape; the four counts each fill one
	/// fixed group of the binding table (0..3 UBO, 4..7 sampled, 8..11 SSBO, 12..15 storage image), so a
	/// compute pipeline and a graphics pipeline that need the same subset share ONE layout object.
	/// @note Called on the RHI thread at pipeline-creation time only (the recording path uses the layout
	///       the pipeline already carries), so the map's lock is never on a hot recording path.
	[[nodiscard]] VkDescriptorSetLayout GetSetLayout(std::uint32_t UniformBindingCount,
		std::uint32_t SampledTextureBindingCount, std::uint32_t StorageBufferBindingCount,
		std::uint32_t StorageImageBindingCount) const;

	/// @brief One of the six built-in shared samplers (`VK_NULL_HANDLE` before `Initialize`).
	[[nodiscard]] VkSampler GetSampler(ERHISamplerType Type) const;

	// ── Global Bindless texture table (Set 1, HighEnd only) ───────────────────────────────

	[[nodiscard]] std::uint32_t         RegisterBindlessTexture(FRHITextureHandle Handle, ERHISamplerType Sampler);
	void                                UnregisterBindlessTexture(std::uint32_t BindlessIndex);
	[[nodiscard]] VkDescriptorSetLayout GetBindlessSetLayout() const noexcept { return BindlessSetLayout; }
	[[nodiscard]] VkDescriptorSet       GetBindlessDescriptorSet() const noexcept { return BindlessDescriptorSet; }

	// ── Deferred destruction ─────────────────────────────────────────────────────────────

	void SetActiveSlot(std::size_t Slot);
	void FlushDeferredDeletes(std::size_t Slot);
	void FlushAllDeferredDeletes();

	[[nodiscard]] std::size_t GetPendingDeleteCount() const;

	/// @brief BLOCKING one-shot uploads performed so far (staging copy + fence wait).
	///
	/// A `CpuToGpu` (persistently mapped) write is a plain `memcpy` and is NOT counted; only the staging path
	/// is, because only it waits for the device. This is the machine-checkable half of the GPU-driven
	/// "steady state never synchronizes" gate — a regression asserts the counter does not move across a
	/// frame window instead of trusting a profiler screenshot.
	[[nodiscard]] std::uint64_t BlockingUploadCount() const noexcept
	{
		return BlockingUploadCounter.load(std::memory_order_relaxed);
	}

	/// @brief BLOCKING device readbacks performed so far (`ReadbackBuffer` / `ReadbackTexture`).
	[[nodiscard]] std::uint64_t BlockingReadbackCount() const noexcept
	{
		return BlockingReadbackCounter.load(std::memory_order_relaxed);
	}

private:
	enum class EDeferredType : std::uint8_t
	{
		Buffer = 0,
		Texture,
		Pipeline,
		ComputePipeline,
	};

	struct FDeferredDelete
	{
		EDeferredType Type = EDeferredType::Buffer;
		FVulkanBuffer Buffer{};
		FVulkanTexture Texture{};
		FVulkanPipeline Pipeline{};
	};

	void PushDeferred(FDeferredDelete&& Entry);
	void ReleaseDeferred(FDeferredDelete& Entry);
	[[nodiscard]] bool CreateSamplers();
	[[nodiscard]] bool CreateUploadPool();
	[[nodiscard]] bool CreateBindlessTable();
	void               DestroyBindlessTable();
	[[nodiscard]] bool CopyThroughStaging(FVulkanBuffer& Destination, std::span<const std::byte> Data,
		std::uint64_t DestinationOffset);
	/// @brief Reads `OutData.size()` bytes out of a `GpuOnly` buffer through a staging copy + fence wait.
	[[nodiscard]] bool CopyBackThroughStaging(const FVulkanBuffer& Source,
		std::span<std::byte> OutData, std::uint64_t SourceOffset);
	/// @brief Records `Undefined -> TransferDst -> copy -> FinalState` for one image and submits it.
	/// @param Region The region with its `Extent` ALREADY resolved (the caller expands `{0,0,0}`).
	[[nodiscard]] bool CopyThroughStagingToImage(const FVulkanTexture& Destination,
		std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
		ERHITextureState FinalState);

	FVulkanContext*         Context          = nullptr;
	FVulkanRenderPassCache* RenderPassCache  = nullptr;
	VkDevice                Device           = VK_NULL_HANDLE;
	VmaAllocator            Allocator        = VK_NULL_HANDLE;

	/// @brief Set 0 layouts, keyed by the packed `(U, S, SB, SI)` tuple and created on first use.
	///
	/// The packing is `U | S << 8 | SB << 16 | SI << 24` (each count is clamped to its `KMax*` ceiling,
	/// i.e. <= 4, so the four fields provably never overlap). A hash map instead of a fixed table is
	/// what lets the compute path declare `(0, 0, 2, 1)` — a shape the original 5x5 uniform/sampled grid
	/// simply had no cell for — without pre-creating the 5^4 = 625 combinations nobody uses.
	mutable std::mutex                                          SetLayoutMutex;
	mutable std::unordered_map<std::uint64_t, VkDescriptorSetLayout> SetLayouts;

	/// @brief The built-in samplers, in `ERHISamplerType` order (the two anisotropic states included).
	std::array<VkSampler, 6> Samplers{};

	// Global Set 1 Bindless sampled-texture table (created only when `Caps.bBindless` is true).
	VkDescriptorSetLayout       BindlessSetLayout     = VK_NULL_HANDLE;
	VkDescriptorPool            BindlessDescriptorPool = VK_NULL_HANDLE;
	VkDescriptorSet             BindlessDescriptorSet = VK_NULL_HANDLE;
	mutable std::mutex          BindlessMutex;
	std::vector<bool>           BindlessOccupied;
	std::vector<std::uint32_t>  BindlessFreeList;
	std::uint32_t               BindlessNextSlot      = 0;

	/// @brief Slots released THIS frame, per ring slot, waiting out the two-cycle quarantine.
	/// A released slot must NOT return to `BindlessFreeList` immediately: a frame still in flight may have a
	/// descriptor bound that points at it, and re-writing that descriptor would make the in-flight draw
	/// sample the NEW texture. These two vectors mirror `Pending` / `Quarantine` exactly, so a slot becomes
	/// reusable only after every ring slot has been fenced at least once since the release — the same
	/// guarantee every other GPU resource here gets.
	std::vector<std::vector<std::uint32_t>> PendingBindless;
	std::vector<std::vector<std::uint32_t>> QuarantineBindless;

	// One-shot upload machinery (only used by GpuOnly `UploadBuffer` / `UploadTexture`, always on the
	// RHI thread). The single fence serialises one-shot transfers against each other, never against a
	// frame submit.
	VkCommandPool UploadCommandPool = VK_NULL_HANDLE;
	VkFence       UploadFence       = VK_NULL_HANDLE;

	/// @brief The two blocking-operation counters (see the accessors above).
	std::atomic<std::uint64_t> BlockingUploadCounter{ 0 };
	std::atomic<std::uint64_t> BlockingReadbackCounter{ 0 };

	TVulkanHandlePool<FVulkanBuffer, FRHIBufferTag>     Buffers;
	TVulkanHandlePool<FVulkanTexture, FRHITextureTag>   Textures;
	TVulkanHandlePool<FVulkanPipeline, FRHIPipelineTag> Pipelines;
	/// @brief Compute pipelines live in their OWN pool so the two handle types can never be confused.
	TVulkanHandlePool<FVulkanPipeline, FRHIComputePipelineTag> ComputePipelines;

	mutable std::mutex                    DeferredMutex;
	std::vector<std::vector<FDeferredDelete>> Pending;
	std::vector<std::vector<FDeferredDelete>> Quarantine;
	std::size_t                           ActiveSlot = 0;
};

} // namespace Maho::RHI