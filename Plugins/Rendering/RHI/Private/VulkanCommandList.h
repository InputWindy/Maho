/// @file
/// @brief Lock-free parallel command recording: one `VkCommandPool` + transient `VkDescriptorPool` per
///        `(Slot, ParallelWorkerSlot)` bucket, and the `IRHICommandList` that records into it.
/// @note PRIVATE to `RHI.dll`. A bucket is touched by exactly one worker thread at a time, so the whole
///       recording hot path takes no lock at all; the only synchronization is the per-slot GPU fence
///       that `BeginFrameSlot` waits on before resetting the pools.
/// @note `BeginRendering` / `EndRendering` always use Dynamic Rendering (`vkCmdBeginRendering` /
///       `vkCmdEndRendering`): there is no cached `VkRenderPass` / `VkFramebuffer` path.
#pragma once

#include "VulkanResources.h"
#include "VulkanTypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <source_location>
#include <span>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;

/// @brief Replayed in batch order after all workers join. Untouched gaps in a fresh pool
/// must never be passed to vkGetQueryPoolResults, even with availability enabled.
enum class ETimestampState : std::uint8_t { Untouched, Reset, Written };
struct FTimestampWrites
{
	std::vector<ETimestampState> States;
	std::uint32_t HighWater{};
};

/// @brief Per `(slot, worker)` recording bucket. `DescriptorPool` grows by retiring a full pool and
///        opening a new one; every pool is reset (or destroyed) once per slot cycle.
struct FWorkerCommandBucket
{
	VkCommandPool                 CommandPool      = VK_NULL_HANDLE;
	VkDescriptorPool              DescriptorPool   = VK_NULL_HANDLE;
	std::vector<VkDescriptorPool> RetiredPools;
	std::size_t                   NextFreeIndex    = 0;
	/// @brief The TIMESTAMP query pool of this bucket's ring slot (shared by the slot's workers).
	///
	/// It lives here rather than in the command list because the list is reused across ring cycles: the
	/// pool is a property of the SLOT, the list only records into it.
	VkQueryPool                   TimestampQueryPool = VK_NULL_HANDLE;
	std::uint32_t                 TimestampCapacity = 0;
	/// @brief Lists recorded from this bucket; owned here so a pool and its lists die together.
	std::vector<std::unique_ptr<class FVulkanCommandList>> Lists;
};

class FVulkanCommandList final : public IRHICommandList
{
public:
	FVulkanCommandList(FVulkanContext& InContext, FVulkanResourceManager& InResources,
		FWorkerCommandBucket& InBucket,
		VkCommandBuffer InCommandBuffer, FRHICommandListHandle InHandle);
	~FVulkanCommandList() override = default;

	FVulkanCommandList(const FVulkanCommandList&)            = delete;
	FVulkanCommandList& operator=(const FVulkanCommandList&) = delete;

	[[nodiscard]] FRHICommandListHandle GetHandle() const noexcept override { return Handle; }
	[[nodiscard]] VkCommandBuffer       GetNativeCommandBuffer() const noexcept { return CommandBuffer; }

	/// @brief Re-stamps the handle with the CURRENT slot generation.
	/// @note A list object is reused every ring cycle (its `VkCommandBuffer` is reset, not recreated), so
	///       the generation it was born with is stale from the second cycle on. Re-stamping here is what
	///       makes `FRHICommandListHandle` genuinely generation-checked instead of accidentally frozen.
	void RefreshGeneration(std::uint32_t Generation) noexcept
	{
		Handle.Generation = Generation;
		TimestampOps.clear();
		bRecording = bRendering = bEnded = bConsumed = bFailed = false;
	}
	[[nodiscard]] bool IsRecordingValid() const noexcept override
	{
		return (bRecording || bEnded) && !bFailed;
	}
	void FailRecording() noexcept override { Reject(); }
	[[nodiscard]] bool CanSubmit() const noexcept { return bEnded && !bConsumed && !bFailed; }
	void Consume() noexcept { bConsumed = true; }
	[[nodiscard]] bool HasPendingWork() const noexcept { return !bConsumed && !bFailed; }

	[[nodiscard]] bool AccumulateTimestamps(FTimestampWrites& Writes) const noexcept;

	void Begin() override;
	void End() override;

	void TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState,
		ERHITextureState NewState) override;

	void BeginRendering(const FRHIRenderingInfo& Info) override;
	void EndRendering() override;

	void SetViewport(float X, float Y, float Width, float Height,
		float MinDepth = 0.0f, float MaxDepth = 1.0f) override;
	void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width,
		std::uint32_t Height) override;

	void BindPipeline(FRHIPipelineHandle Pipeline) override;
	void BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0) override;
	void BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		bool bIndex32 = true) override;
	void BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		std::uint64_t Range = 0) override;
	void BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) override;

	void PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset, std::uint32_t SizeBytes,
		const void* Data) override;

	void Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstVertex = 0, std::uint32_t FirstInstance = 0) override;
	void DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstIndex = 0, std::int32_t VertexOffset = 0,
		std::uint32_t FirstInstance = 0) override;
	void DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		std::uint32_t DrawCount, std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) override;
	void DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
		std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) override;

	// ── Compute / explicit barriers / timestamps (B4) ──────────────────────────────────────

	void BindComputePipeline(FRHIComputePipelineHandle Pipeline) override;
	void BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		std::uint64_t Range = 0) override;
	void BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture) override;
	void BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture,
		std::uint32_t MipLevel) override;
	void PushComputeConstants(FRHIComputePipelineHandle Pipeline, std::uint32_t Offset,
		std::uint32_t SizeBytes, const void* Data) override;
	void Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY = 1,
		std::uint32_t GroupCountZ = 1) override;
	void DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset = 0) override;

	void BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
		ERHIBufferState NewState) override;
	void CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst, std::uint64_t SizeBytes,
		std::uint64_t SrcOffset = 0, std::uint64_t DstOffset = 0) override;
	void FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset, std::uint64_t SizeBytes,
		std::uint32_t Data) override;

	void GenerateMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState = ERHITextureState::TransferDst,
		ERHITextureState FinalState   = ERHITextureState::ShaderRead) override;
	void BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter = true) override;

	/// @brief Frame-recorded `vkCmdCopyBufferToImage` (async partial texture upload, zero WaitIdle).
	///
	/// The destination must already be in `TRANSFER_DST_OPTIMAL` (the caller owns the barrier pair) and
	/// the call must be outside a render pass. `Region.Extent == {0,0,0}` resolves to the whole mip of
	/// `Region.MipLevel`. Nothing here submits, waits or touches the RHI's blocking-upload counter.
	void CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t SrcBufferOffset = 0) override;

	/// @brief Frame-recorded `vkCmdCopyImageToBuffer` (async texture readback, zero WaitIdle, zero stall).
	///
	/// The mirror of `CopyBufferToTexture`: the source must already be in `TRANSFER_SRC_OPTIMAL` (the caller
	/// owns the barrier pair), the call must be outside a render pass and `Region.Extent == {0,0,0}` resolves
	/// to the whole mip of `Region.MipLevel`. Nothing here submits, waits or touches the RHI's blocking
	/// readback counter, which is exactly what the async capture paths assert.
	void CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t DstBufferOffset = 0) override;

	void ResetTimestampQueries(std::uint32_t First, std::uint32_t Count) override;
	void WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe) override;

private:
	struct FPendingUniform
	{
		FVulkanBuffer Buffer{};
		std::uint64_t Offset = 0;
		std::uint64_t Range  = 0;
		bool          bBound = false;
	};

	/// @brief One deferred combined-image-sampler binding of Set 0.
	struct FPendingSampledTexture
	{
		FVulkanTexture Texture{};
		VkSampler      Sampler = VK_NULL_HANDLE;
		bool           bBound  = false;
	};

	/// @brief One deferred STORAGE_BUFFER binding of Set 0 (slots 0..7 -> bindings 12..19).
	struct FPendingStorageBuffer
	{
		FVulkanBuffer Buffer{};
		std::uint64_t Offset = 0;
		std::uint64_t Range  = 0;
		bool          bBound = false;
	};

	/// @brief One deferred STORAGE_IMAGE binding of Set 0 (slots 0..3 -> bindings 20..23).
	struct FPendingStorageImage
	{
		FVulkanTexture Texture{};
		/// @brief Which mip level's single-level view this binding points at (`0` for the plain call).
		std::uint32_t  MipLevel = 0;
		bool           bBound   = false;
	};

	[[nodiscard]] bool ResolveTexture(FRHITextureHandle Texture, FVulkanTexture& Out) const;
	/// @brief Writes every bound uniform + sampled texture + SSBO + storage image into one transient
	///        Set 0 and binds it on the CURRENT bind point (graphics or compute).
	void               FlushPendingDescriptors();
	void               ResetPendingBindings();
	[[nodiscard]] bool EnsureDescriptorPool();

	/// Each list owns its operations until submission. A zero ResetCount denotes a single write.
	struct FTimestampOp { std::uint32_t First, ResetCount; };
	std::vector<FTimestampOp> TimestampOps;

	FVulkanContext&         Context;
	FVulkanResourceManager& Resources;
	FWorkerCommandBucket&   Bucket;

	VkCommandBuffer       CommandBuffer = VK_NULL_HANDLE;
	FRHICommandListHandle Handle{};
	void Reject(std::source_location Where = std::source_location::current()) noexcept;
	[[nodiscard]] bool PrepareExecution(VkPipelineBindPoint Point, bool bIndexed = false);
	[[nodiscard]] bool IsAsync() const noexcept;
	bool                  bEnded = false;
	bool                  bConsumed = false;
	bool                  bFailed = false;
	bool                  bHasIndex = false;
	bool                  bRecording = false;
	bool                  bRendering = false;
	bool                  bStorageRaster = false;

	FVulkanPipeline BoundPipeline{};
	bool            bHasBoundPipeline = false;
	/// @brief The bind point `BoundPipeline` was bound with (`GRAPHICS` until a dispatch binds one).
	VkPipelineBindPoint BoundBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;

	std::array<FPendingUniform, KMaxUniformBindings>               PendingUniforms{};
	std::array<FPendingSampledTexture, KMaxSampledTextureBindings> PendingSampledTextures{};
	std::array<FPendingStorageBuffer, KMaxStorageBufferBindings>   PendingStorageBuffers{};
	std::array<FPendingStorageImage, KMaxStorageImageBindings>     PendingStorageImages{};
	bool                                                          bDescriptorsDirty = false;
};

class FVulkanCommandListManager
{
public:
	FVulkanCommandListManager() = default;
	~FVulkanCommandListManager();

	FVulkanCommandListManager(const FVulkanCommandListManager&)            = delete;
	FVulkanCommandListManager& operator=(const FVulkanCommandListManager&) = delete;

	void Initialize(FVulkanContext& InContext, FVulkanResourceManager& InResources,
		std::size_t FramesInFlight, std::size_t ParallelWorkerSlots);
	/// @brief Destroys every pool. The caller must have made the device idle first.
	void Shutdown();

	/// @brief Waits nothing (the module already waited the slot fence), resets every worker bucket.
	[[nodiscard]] bool BeginFrameSlot(std::size_t Slot);
	[[nodiscard]] std::size_t AcquiredCount(std::size_t Slot) const noexcept;

	/// @brief Hands out the bucket-local list for `(Slot, ParallelWorkerSlot)`; allocation only grows.
	[[nodiscard]] IRHICommandList* Acquire(std::size_t Slot, std::size_t ParallelWorkerSlot);

	/// @brief Replace only this slot's pool, after admission and before worker recording.
	void SetTimestampPool(std::size_t Slot, VkQueryPool Pool, std::uint32_t Capacity) noexcept;
	[[nodiscard]] std::uint32_t GraphTimestampLimit() const noexcept;

	/// @brief Resolves a value handle back to its `VkCommandBuffer` (O(1), generation checked).
	[[nodiscard]] bool Resolve(FRHICommandListHandle Handle, std::size_t Slot,
		VkCommandBuffer& OutCommandBuffer, FTimestampWrites& Writes) const;

	// ── Dedicated async-compute recording bucket (Wave 2C / W2C.3) ─────────────────────────
	//
	// A command buffer may only be submitted to a queue of the family its POOL was created for, and the
	// async compute queue is a DIFFERENT family on a device that has a compute-only one. The async list
	// therefore needs a pool of its own, created for `Context::GetComputeFamily()`; that is the whole
	// reason this bucket exists instead of reusing a frame bucket.

	/// @brief Creates the async pool (for the compute family) + its first list. Idempotent.
	[[nodiscard]] bool InitializeAsync();
	void               ShutdownAsync();

	/// @brief Hands out the next async list, allocating one when the bucket has none left.
	///
	/// Deliberately does NOT reset the pool: only the module knows whether every in-flight async
	/// submission finished, so recycling is `ResetAsyncPool()`'s job.
	[[nodiscard]] IRHICommandList* AcquireAsync();

	/// @brief Resets the async pool and recycles every list it owns (bumps the async generation).
	///
	/// The caller MUST have made every async submission complete first: resetting a pool whose command
	/// buffers are still pending is a validation error and would corrupt the recording.
	[[nodiscard]] bool ResetAsyncPool();
	[[nodiscard]] bool CanResetAsync() const noexcept;

	/// @brief Resolves an async handle (encoded with the `0xFF` slot sentinel) to its command buffer.
	[[nodiscard]] bool ResolveAsync(FRHICommandListHandle Handle,
		VkCommandBuffer& OutCommandBuffer) const;

	[[nodiscard]] VkCommandPool GetAsyncCommandPool() const noexcept
	{
		return AsyncBucket.CommandPool;
	}
	[[nodiscard]] std::size_t GetAsyncCommandListCount() const noexcept
	{
		return AsyncBucket.Lists.size();
	}

	[[nodiscard]] std::uint32_t GetSlotGeneration(std::size_t Slot) const noexcept
	{
		return Slot < SlotGenerations.size() ? SlotGenerations[Slot] : 0u;
	}
	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept { return FramesInFlight; }
	[[nodiscard]] std::size_t GetWorkerSlotCount() const noexcept { return WorkerSlots; }

private:
	FVulkanContext*         Context         = nullptr;
	FVulkanResourceManager* Resources       = nullptr;

	std::size_t FramesInFlight = 0;
	std::size_t WorkerSlots    = 0;

	/// Flat `[Slot * WorkerSlots + Worker]`; sized once so bucket addresses never move.
	std::vector<FWorkerCommandBucket> Buckets;
	// Persist across device reconstruction so older value handles never alias a new list.
	std::array<std::uint32_t, KMaxFramesInFlight> SlotGenerations{};

	/// @brief The async-compute bucket (Wave 2C / W2C.3): ONE pool for the compute queue family.
	///
	/// Fixed-size (not part of `Buckets`) because its submissions are ringed by the async FENCE ring, not
	/// by the frame ring: several async submissions can be in flight without any frame slot being reused.
	FWorkerCommandBucket AsyncBucket;
	std::uint32_t        AsyncGeneration = 0;
};

} // namespace Maho::RHI
