/// @file
/// @brief Generation-checked handle pools, Set 0 layout cache, per-slot deferred destruction and
///        buffer/texture/pipeline creation for `RHI.dll` (`FVulkanResourceManager`).
/// @note PRIVATE to `RHI.dll`. Nothing here crosses the DLL boundary: the upper layer only ever holds
///       an 8-byte `{Index, Generation}` value handle, so no module can `delete` another module's GPU
///       object.
/// @note Deferred destruction is the core dangling-reference defence. A destroyed resource is removed
///       from its pool IMMEDIATELY (its generation bumps, so new recordings cannot resolve the stale
///       handle) while the underlying `Vk*` object waits two full ring cycles before it is freed.
///       The module gates each rotation on the graphics and compute completion values observed at
///       the previous promotion into quarantine. Merely admitting the slot twice would be insufficient
///       for arbitrary submission order — i.e. every submit that could still reference the object has provably completed.
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanTypes.h"

#include "VulkanPipelinePrewarm.h"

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
#include <unordered_set>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;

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

/// Shared tightly packed buffer/image contract for staging, upload and readback.
/// BC subrectangles start at a block boundary and may end inside the final block
/// only at the edge of a mip. Layer ranges and byte offsets never wrap.
[[nodiscard]] inline bool ResolveTextureCopy(const FVulkanTexture& Image, FRHITextureCopyRegion& Region,
	std::uint64_t Offset, std::uint64_t Capacity, std::uint64_t& Bytes) noexcept
{
	const auto Block = GetFormatTexelBlockBytes(Image.Format);
	if (!Block || Offset % Block || Region.MipLevel >= Image.MipLevels) return false;
	if (!Region.LayerCount) Region.LayerCount = 1;
	if (!FitsRange(Image.ArrayLayers, Region.BaseArrayLayer, Region.LayerCount)) return false;

	const auto Axis = [&](std::uint32_t Size, std::int32_t Start, std::uint32_t& Extent,
		bool bCompressed)
	{
		const auto Limit = (std::max)(1u, Size >> Region.MipLevel);
		if (!Extent) Extent = Limit;
		if (Start < 0 || !FitsRange(Limit, static_cast<std::uint32_t>(Start), Extent)) return false;
		return !bCompressed || (Start % 4 == 0 &&
			(Extent % 4 == 0 || Limit - Extent == static_cast<std::uint32_t>(Start)));
	};
	const bool bBC = IsBlockCompressedFormat(Image.Format);
	if (!Axis(Image.Width, Region.DstOffset.X, Region.Extent.Width, bBC)
		|| !Axis(Image.Height, Region.DstOffset.Y, Region.Extent.Height, bBC)
		|| !Axis(Image.Depth, Region.DstOffset.Z, Region.Extent.Depth, false)) return false;
	Bytes = GetFormatLinearSize(Image.Format, Region.Extent.Width, Region.Extent.Height,
		Region.Extent.Depth, Region.LayerCount);
	return Bytes != 0 && FitsRange(Capacity, Offset, Bytes);
}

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
	bool             bStorageRaster      = false;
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

		// Retain only the generation high-water marks across ShutdownDevice.
		// An exhausted index is retired permanently instead of aliasing generation 1.
		std::uint32_t Index = 0;
		if (!FreeIndices.empty())
		{
			Index = FreeIndices.back();
			FreeIndices.pop_back();
		}
		else
		{
			while (Slots.size() < Generations.size() && Generations[Slots.size()] == UINT32_MAX)
				Slots.emplace_back();
			Index = static_cast<std::uint32_t>(Slots.size());
			Slots.emplace_back();
			if (Index == Generations.size()) Generations.push_back(0);
		}

		FSlot& Slot = Slots[Index];
		Slot.Entry = std::move(Entry);
		Slot.Generation = ++Generations[Index];
		++Live;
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

		Out = std::move(Slot.Entry);
		Slot.Generation = 0;
		Slot.Entry = TEntry{};
		--Live;
		if (Generations[Handle.Index] != UINT32_MAX) FreeIndices.push_back(Handle.Index);
		return true;
	}

	[[nodiscard]] std::size_t LiveCount() const
	{
		std::shared_lock Lock(Mutex);
		return Live;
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
		Drained.reserve(Live);
		for (FSlot& Slot : Slots)
		{
			if (Slot.Generation == 0)
			{
				continue;
			}
			Drained.push_back(std::move(Slot.Entry));
		}
		Slots.clear();
		FreeIndices.clear();
		Live = 0;
		return Drained;
	}

	void Clear()
	{
		std::unique_lock Lock(Mutex);
		Live = 0;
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
	std::vector<std::uint32_t>  Generations;
	std::size_t Live = 0;
};

class FVulkanResourceManager
{
public:
	FVulkanResourceManager() = default;
	~FVulkanResourceManager();

	FVulkanResourceManager(const FVulkanResourceManager&)            = delete;
	FVulkanResourceManager& operator=(const FVulkanResourceManager&) = delete;

	void Initialize(FVulkanContext& InContext, std::size_t FramesInFlight);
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

	// ── Persistent pipeline cache (Wave 2C / W2C.3) ───────────────────────────────────────
	//
	// The DEVICE owns the `VkPipelineCache` (created in `FVulkanContext::CreatePipelineCache`); this
	// class owns everything AROUND it: the two `vkCreate*Pipelines` calls that pass it, the hit / creation
	// counters, and the `header + payload` container the upper layer persists. Splitting it that way is
	// what keeps the cache alive across a `Resources.Shutdown()` (it is a device child, not a resource).

	/// @brief Validates a `header + payload` container and merges its payload into the live cache.
	///
	/// Every rejection reason is enumerated in `IRHI::LoadPipelineCacheBytes`; this is its implementation
	/// (the module only marshals it onto the RHI thread).
	[[nodiscard]] bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes);

	/// @brief Serializes the live cache into a validated `header + payload` container.
	[[nodiscard]] bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) const;

	/// @brief Fills the counter / size / identity snapshot (`IRHI::GetPipelineCacheStats`).
	void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) const;

	// ── F5: PSO key recording (the INPUT side of prewarm) + F5r replay ───────────────────────
	//
	// The only place in the backend that ever touches the recorded key set is
	// `RecordPipelineCreation`, called from the two `Create*Pipeline` functions — i.e. from the ONE
	// pipeline-creation path this DLL has (there is no other `vkCreate*Pipelines` call site, so there is
	// no bypass to close). Everything else here is bookkeeping around that one hook.
	//
	// F5r consumes that bookkeeping from the OUTPUT side: `RunPipelinePrewarmBatch` re-enters the SAME two
	// `Create*Pipeline` functions for the keys a loaded container names, so replay has no creation path of
	// its own to keep in sync.

	/// @brief Starts (or restarts) a recording session: clears the session set, enables the hook.
	///
	/// @note RHI thread only (it mutates the session set). The keys accepted from a previously loaded
	///       container survive, because they are the hit / miss baseline.
	void BeginPSORecording();

	/// @brief Disables the hook; the session's set stays readable for saving. RHI thread only.
	void EndPSORecording() noexcept;

	/// @brief `true` while recording (lock-free atomic read, legal from any thread).
	[[nodiscard]] bool IsPSORecording() const noexcept
	{
		return bPSORecording.load(std::memory_order_relaxed);
	}

	/// @brief Copies the key set `SavePipelineCacheBytes` writes: `loaded ∪ recorded`, ascending.
	[[nodiscard]] bool GetPSOKeySet(std::vector<FPSOKey>& OutKeys) const;

	/// @brief Fills the recorder's counter / size snapshot (`IRHI::GetPSORecordingStats`).
	void GetPSORecordingStats(FRHIPSORecordingStats& OutStats) const;

	// ── F5r: PSO replay / prewarm (the OUTPUT side of the recorder) ─────────────────────────
	//
	// The catalog and the demand queue live in `Prewarm` (see `VulkanPipelinePrewarm.h`); this class adds
	// the ONE thing a queue cannot do itself: turn a catalogued record into a real pipeline. It does that
	// by calling `CreateGraphicsPipeline` / `CreateComputePipeline` — the very functions the content calls
	// — so replay can never drift into a second creation branch. Nothing else in the backend creates a
	// `VkPipeline`, so "the prewarm went through the one path" is a structural fact, not a promise.

	/// @brief Catalogues graphics states (owned copies) for replay; returns how many are NEW.
	std::uint32_t RegisterPrewarmGraphicsPipelines(std::span<const FRHIGraphicsPipelineDesc> Descs);

	/// @brief Catalogues compute states (owned copies) for replay; returns how many are NEW.
	std::uint32_t RegisterPrewarmComputePipelines(std::span<const FRHIComputePipelineDesc> Descs);

	/// @brief Arms the pass over the container's key set (`loaded ∪ recorded`, ascending).
	bool EnablePipelinePrewarm(const FRHIPipelinePrewarmConfig& Config);

	void DisablePipelinePrewarm();

	/// @brief Drains one bounded batch and returns how many pipelines it BUILT.
	std::uint32_t RunPipelinePrewarmBatch();

	void GetPipelinePrewarmStats(FRHIPipelinePrewarmStats& OutStats) const;
	[[nodiscard]] bool GetPipelinePrewarmMissedKeys(std::vector<FPSOKey>& OutKeys) const;

	void ResetPipelinePrewarm();

	// ── Lookup used by the recording path (value copies, no lock held by the caller) ───────

	[[nodiscard]] bool GetBuffer(FRHIBufferHandle Handle, FVulkanBuffer& Out) const;
	[[nodiscard]] bool GetTexture(FRHITextureHandle Handle, FVulkanTexture& Out) const;
	[[nodiscard]] bool GetPipeline(FRHIPipelineHandle Handle, FVulkanPipeline& Out) const;
	[[nodiscard]] bool GetComputePipeline(FRHIComputePipelineHandle Handle,
		FVulkanPipeline& Out) const;

	/// @brief Set 0 layout for the `(U, S, SB, SI)` tuple, created on FIRST use and then shared.
	///
	/// The tuple is the pipeline's declaration of its own Set 0 shape; the four counts each fill one
	/// fixed group of the binding table (0..3 UBO, 4..11 sampled, 12..19 SSBO, 20..23 storage image), so a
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

	// ── R14: live-handle / leak observability ─────────────────────────────────────────────
	//
	// The four handle pools are the ONLY place a live handle can be, because every `Create*` inserts into
	// one of them and every `Destroy*` removes from it. Counting them is therefore the definition of "what
	// the device still owns", not a heuristic over a second bookkeeping table that could drift.

	/// @brief Buffers + textures + graphics pipelines + compute pipelines currently alive.
	///
	/// @note Thread safe (each pool is read under its own shared lock) but NOT atomic as a group: the four
	///       numbers are sampled one after the other, so a creation racing this call can make the sum
	///       briefly disagree with any single instant. That is exactly what a leak gate wants -- it
	///       compares two samples across a frame window, it never asserts on one instantaneous value.
	[[nodiscard]] std::uint64_t LiveResourceCount() const;

	/// @brief How many still-live handles the MOST RECENT `Shutdown` reclaimed (`0` == no leak).
	///
	/// Survives the `Shutdown` that produced it on purpose: the host reads it AFTER `ShutdownDevice`, and
	/// the next `Shutdown` (which the next `Initialize` starts with) is what overwrites it.
	[[nodiscard]] std::uint64_t LastReclaimedLeakCount() const noexcept
	{
		return LastReclaimedLeaks.load(std::memory_order_acquire);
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
	/// @brief `vkGetPipelineCacheData` size in bytes (`0` when there is no cache / the query failed).
	///
	/// The ONE sampling point the hit heuristic uses: called immediately before and after a PSO
	/// creation, so "the payload did not grow" means the driver already had that pipeline resident.
	[[nodiscard]] std::uint64_t QueryPipelineCacheBytes() const noexcept;
	/// @brief Publishes the "a PSO was created through the cache" counters (`Before` = payload bytes).
	void NotePipelineCreated(std::uint64_t CacheBytesBefore) noexcept;

	/// @brief The ONE F5 hook, graphics form: the single flag test, then key + count (a no-op when off).
	///
	/// Called at the end of `CreateGraphicsPipeline`, AFTER the driver accepted the creation — so the
	/// recorded set is exactly "PSOs this process really created" (`BoundPSOsOnly`, the same semantic UE's
	/// `FShaderPipelineCache` uses).
	///
	/// @note The flag test is the FIRST statement and the KEY IS BUILT AFTER IT: a recording-off run pays
	///       one relaxed atomic load and nothing else (no SPIR-V hash, no allocation, no set lookup). The
	///       key is deliberately not computed at the call site, where it would be an unconditionally
	///       evaluated argument.
	/// @note Not `noexcept`: the only non-trivial step is inserting into an `std::unordered_set`, which may
	///       allocate. Marking it `noexcept` would turn a bad_alloc into a `std::terminate` inside pipeline
	///       creation — a worse failure than a missing key.
	void RecordGraphicsPipelineCreation(const FRHIGraphicsPipelineDesc& Desc,
		const FRHIPipelineBindingCounts& Counts);

	/// @brief The compute form of the same hook (`CreateComputePipeline` tail).
	void RecordComputePipelineCreation(const FRHIComputePipelineDesc& Desc,
		const FRHIPipelineBindingCounts& Counts);

	/// @brief Inserts `Key` and bumps hit / miss — the shared tail of both hooks.
	/// @warning Call ONLY while recording is on: it does not test the flag itself (the two hooks above
	///          own that single test, which is what keeps the off-path cost to one load).
	void RecordPipelineCreation(FPSOKey Key);

	/// @brief `loaded ∪ recorded`, ascending and de-duplicated (the exact sequence the file carries).
	///
	/// Sorting is what makes the persisted section DETERMINISTIC: an `unordered_set`'s iteration order is
	/// not part of any contract, so it must never reach a file whose acceptance is "two runs are
	/// byte-identical".
	[[nodiscard]] std::vector<FPSOKey> CollectPSOKeySet() const;

	/// @brief Turns ONE catalogued record into a real pipeline (the prewarm build callback).
	///
	/// The re-check it performs is the whole reason a prewarm can be trusted: the descriptor rebuilt from
	/// the catalog is hashed AGAIN with the same public key function and must reproduce the demanded key.
	/// A mismatch means the catalog drifted from the descriptor format (a field the record does not
	/// carry), which is reported as a FAILED key instead of building a pipeline nobody asked for.
	/// @return `true` when the creation path accepted the (verified) descriptor and the handle was
	///         released again. The `VkPipelineCache` entry — the only artefact a prewarm can leave behind
	///         without an owner for the handle — survives that release by design.
	/// @note Why the handle is released instead of kept: nothing above the RHI can name a prewarmed
	///       pipeline (it was built from a key, not from a call site), so retaining it would only pin GPU
	///       memory nobody can bind. The compile itself is what the prewarm is for, and the driver cache
	///       keeps it. A follow-up batch may add an INTERNAL `key -> handle` pool so a later real creation
	///       is served without even calling `vkCreate*Pipelines` (the plan's "first-frame create count ==
	///       0" criterion); that change is local to this function and `Create*Pipeline`, and it needs no
	///       interface change.
	[[nodiscard]] bool BuildPrewarmPipeline(const FPipelinePrewarmRecord& Record);

	/// @brief `BuildPrewarmPipeline` as a plain function pointer (`FPipelinePrewarmBuildFn`).
	[[nodiscard]] static bool BuildPrewarmPipelineThunk(void* Context,
		const FPipelinePrewarmRecord& Record);

	/// @brief Queue-family sharing recipe for a resource the ASYNC COMPUTE queue may also touch.
	///
	/// Wave 2C / W2C.3. On a device with a dedicated compute-only family, a resource created
	/// `VK_SHARING_MODE_EXCLUSIVE` belongs to one family and touching it from the other one REQUIRES a
	/// release/acquire ownership transfer on every hand-off — bookkeeping the RHI deliberately does not
	/// keep. Declaring both families CONCURRENT is the only form that is correct without it, so that is
	/// what happens here.
	///
	/// @param OutFamilies         Receives `{graphics, compute}` when the recipe is CONCURRENT.
	/// @param bComputeCapableUse  `false` for a resource the compute family cannot legally use at all (a
	///        colour / depth ATTACHMENT, or a depth image): those stay EXCLUSIVE, because declaring a
	///        compute-only family on an image with `COLOR_ATTACHMENT` usage is `VUID-VkImageCreateInfo-
	///        pQueueFamilyIndices-07701`-class illegal.
	/// @return The number of families to declare: `0` == `VK_SHARING_MODE_EXCLUSIVE` (the historical
	///         behaviour, and the only behaviour on a single-family device), `2` == CONCURRENT.
	[[nodiscard]] std::uint32_t GetSharedQueueFamilies(std::array<std::uint32_t, 2>& OutFamilies,
		bool bComputeCapableUse) const noexcept;

	[[nodiscard]] bool CreateSamplers();
	[[nodiscard]] bool CreateUploadPool();
	[[nodiscard]] bool SubmitBlocking(VkCommandBuffer CommandBuffer, bool bUpload);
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

	/// @brief Handles the most recent `Shutdown` had to reclaim (the R14 leak read; see the accessor).
	///
	/// Atomic rather than a plain integer for one reason: the host reads it right after `ShutdownDevice`
	/// returned, while the RHI submission thread still owns the object it lives in -- and nothing
	/// guarantees the reading thread's ordering against that write without the acquire / release pair.
	std::atomic<std::uint64_t> LastReclaimedLeaks{ 0 };

	/// @brief Pipeline-cache observables (Wave 2C / W2C.3), written on the RHI thread only.
	///
	/// Atomics rather than plain integers because `GetPipelineCacheStats` may be read from any thread
	/// (a stats HUD thread, an automated regression) while the RHI thread is creating PSOs.
	std::atomic<std::uint32_t> CachedPipelineCounter{ 0 };
	std::atomic<std::uint32_t> CacheHitCounter{ 0 };
	std::atomic<std::uint32_t> CacheLoadedPayloadBytes{ 0 };
	std::atomic<std::uint32_t> CacheRejectedLoadCounter{ 0 };
	std::atomic<bool>          bCacheLoadedFromBytes{ false };

	/// @brief F5 PSO-key recorder state.
	///
	/// Thread ownership: the two SETS are touched on the RHI thread only (`Begin/EndPSORecording`,
	/// `LoadPipelineCacheBytes`, `SavePipelineCacheBytes` and the creation hook are all marshalled there
	/// or run on it), so they need no lock. The FLAG and the two COUNTERS are atomics because they are
	/// read from any thread without a server round trip.
	///
	/// `Loaded` holds the keys accepted from a container and `Recorded` the keys created in the current
	/// session; the persisted set is their union, which is why re-saving after a load can never lose a
	/// key that this run did not happen to re-create.
	std::atomic<bool>          bPSORecording{ false };
	std::atomic<std::uint64_t> PSOKeyHitCounter{ 0 };
	std::atomic<std::uint64_t> PSOKeyMissCounter{ 0 };
	std::unordered_set<FPSOKey> LoadedPSOKeys;
	std::unordered_set<FPSOKey> RecordedPSOKeys;

	/// @brief F5r: the replay catalog + demand queue (`VulkanPipelinePrewarm.h`).
	///
	/// Empty and disarmed by default, so a process that never arms a prewarm allocates nothing here and
	/// every existing path behaves exactly as before.
	FPipelinePrewarmQueue Prewarm;

	/// @brief `true` only inside `RunPipelinePrewarmBatch`, i.e. while a REPLAYED creation is in flight.
	///
	/// The recording hook is suppressed for those creations on purpose: a prewarm builds a PSO to warm
	/// the driver cache, not because the content used it, so recording it would make `BoundPSOsOnly`
	/// ("only states this run really used") persist a state this run never bound — and the key set would
	/// then feed itself forever. Plain `bool`: it is written and read on the RHI thread only, and the
	/// check lives INSIDE the recording hook, i.e. behind the recorder's own flag, so the recording-off
	/// path still costs exactly one atomic load.
	bool bPrewarmReplayActive = false;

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