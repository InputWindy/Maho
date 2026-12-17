/// @file
/// @brief `RHI.dll` module entry: the `IRHI` device service, the dedicated `FThreadedServer("RHI")`
///        affinity thread that serialises every queue/swapchain operation, and the frame protocol
///        (`BeginFrameSlot` -> parallel `AcquireCommandList` -> `SubmitFrameAndPresent`).
///
/// Design invariants enforced here:
///   - The RHI is a STATELESS ASYNC PROCESSOR: it owns a submission thread and never refuses work.
///     There is no `bExiting` gate; shutdown drains via the host's `TaskSystem::Wait()`, then
///     `WaitIdle()` / `ShutdownDevice()`.
///   - `BeginFrameSlot(Slot)` always waits `InFlightFences[Slot]`, so `SubmitFrameAndPresent` MUST leave
///     that fence either already signalled or about to be signalled on EVERY branch (windowed,
///     headless, minimized, out-of-date). `vkResetFences` is only called at the exact point where a
///     `vkQueueSubmit` is guaranteed to follow.
///   - `RenderFinishedSemaphores` is owned by the swapchain and sized by swapchain image count;
///     `InFlightFences` / `ImageAvailableSemaphores` are sized by the single-sourced `K`.

#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <RHI/IRHI.h>
// Platform/IPlatform.h MUST come before the Vulkan headers: `vulkan.h` pulls in `Windows.h`, whose
// `CreateWindow` function-like macro would rewrite `IPlatform::CreateWindow` in the pure interface.
#include <Platform/IPlatform.h>

#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>
#include <Core/Task/ThreadedServer.h>

#include "VulkanCommandList.h"
#include "VulkanContext.h"
#include "VulkanResources.h"
#include "VulkanSwapchain.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

constexpr const char* KVSyncCVar           = "r.VSync";
constexpr const char* KFeatureLevelCVar    = "r.RHI.MaxFeatureLevel";
#if MAHO_DO_CHECK
constexpr const char* KValidationCVar      = "r.RHI.Validation";
#endif

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const auto Left  = static_cast<unsigned char>(Lhs[Index]);
		const auto Right = static_cast<unsigned char>(Rhs[Index]);
		if (std::tolower(Left) != std::tolower(Right))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] ERHIFeatureLevel ParseFeatureLevel(std::string_view Text,
	ERHIFeatureLevel Fallback) noexcept
{
	if (EqualsIgnoreCase(Text, "Desktop"))
	{
		return ERHIFeatureLevel::Desktop;
	}
	if (EqualsIgnoreCase(Text, "HighEnd") || EqualsIgnoreCase(Text, "High-End"))
	{
		return ERHIFeatureLevel::HighEnd;
	}
	return Fallback;
}

/// One graphics slot owns one pool. Recording workers see a stable handle until the next
/// admission. The RHI thread resolves each accepted batch once, even when the graph ends
/// before the slot wraps. Only the retired CPU snapshot is shared outside the RHI thread.
struct FTimestampSlot
{
	VkQueryPool Pool = VK_NULL_HANDLE;
	FTimestampWrites Writes;
	FRHIFrameReceipt Submitted{};
	FRHITimestampSnapshot Current;
	FRHITimestampSnapshot Retired;

	[[nodiscard]] std::uint32_t Capacity() const noexcept
	{
		return static_cast<std::uint32_t>(Writes.States.size());
	}
};

enum class ETimestampPhase : std::uint8_t { Setup, Reserving, Recording };

class FVulkanRHIModule final : public IModule, public IRHI, public IRHIRasterV1,
	public IRHIBufferLimitsV1, public IRHITimestampsV1
{
public:
	FVulkanRHIModule()           = default;
	~FVulkanRHIModule() override = default;

	// ── IModule ──────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override;
	void Shutdown(FModuleContext& ModuleContext) override;

	// ── IRHI lifetime ────────────────────────────────────────────────────────────────────

	bool InitializeForPlatform(std::size_t FramesInFlight, std::size_t ParallelWorkerSlots) override;
	void ShutdownDevice() override;
	bool Resize(std::uint32_t Width, std::uint32_t Height) override;
	void WaitIdle() override;

	// ── IRHI resources ───────────────────────────────────────────────────────────────────

	FRHIBufferHandle  CreateBuffer(const FRHIBufferDesc& Desc) override;
	void              DestroyBuffer(FRHIBufferHandle Buffer) override;
	bool              UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data,
		std::uint64_t DstOffset) override;

	FRHITextureHandle CreateTexture(const FRHITextureDesc& Desc) override;
	void              DestroyTexture(FRHITextureHandle Texture) override;
	bool              UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData,
		const FRHITextureCopyRegion& Region, ERHITextureState FinalState) override;

	FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) override;
	void               DestroyPipeline(FRHIPipelineHandle Pipeline) override;
	bool               GenerateTextureMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState, ERHITextureState FinalState) override;

	std::uint32_t      RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler) override;
	void               UnregisterBindlessTexture(std::uint32_t BindlessIndex) override;

	FRHIComputePipelineHandle CreateComputePipeline(const FRHIComputePipelineDesc& Desc) override;
	void                      DestroyComputePipeline(FRHIComputePipelineHandle Pipeline) override;
	bool                      ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
		std::uint64_t SrcOffset) override;
	bool                      ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8,
		ERHITextureState CurrentState) override;

	[[nodiscard]] double        GetTimestampPeriodNs() const noexcept override
	{
		return TimestampPeriodNs;
	}
	[[nodiscard]] std::uint32_t GetMaxTimestampQueriesPerSlot() const noexcept override
	{
		return MaxTimestampQueries;
	}
	[[nodiscard]] std::uint32_t ReadFrameTimestamps(std::size_t Slot,
		std::span<std::uint64_t> OutTicks) const override;

	[[nodiscard]] std::uint32_t ReserveTimestampQueries(IRHI* Device, std::size_t Slot,
		std::uint32_t Count) override;
	[[nodiscard]] bool ReadTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
		FRHITimestampSnapshot& Out) override;
	[[nodiscard]] bool ReadRetiredTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
		FRHITimestampSnapshot& Out) override;
	[[nodiscard]] std::uint32_t TimestampQueryLimit(const IRHI* Device) const noexcept override
	{
		return Device == this && GetDeviceGeneration() ? TimestampLimit.load(std::memory_order_acquire) : 0;
	}

	// ── IRHI frame execution ─────────────────────────────────────────────────────────────

	bool BeginFrameSlot(std::size_t Slot) override;
	[[nodiscard]] std::uint64_t GetDeviceGeneration() const noexcept override
	{
		return Context.HasFault() ? 0 : DeviceGeneration.load(std::memory_order_acquire);
	}
	[[nodiscard]] std::uint64_t GetWaitIdleCount() const noexcept override { return Context.GetWaitIdleCount(); }
	bool PollFrameEpochs() override;
	IRHICommandList* AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot) override;
	bool SubmitFrameAndPresent(std::size_t Slot, std::span<const FRHICommandListHandle> Lists,
		FRHITextureHandle PresentSrcTexture) override
	{
		return SubmitFrameAndPresent(Slot, Lists, PresentSrcTexture, nullptr);
	}
	bool SubmitFrameAndPresent(std::size_t Slot, std::span<const FRHICommandListHandle> Lists,
		FRHITextureHandle Source, FRHIFrameReceipt* OutReceipt) override;

	// ── IRHI read-only state ─────────────────────────────────────────────────────────────

	[[nodiscard]] bool          IsInitialized() const noexcept override { return bInitialized.load(std::memory_order_acquire); }
	[[nodiscard]] bool          IsHeadless() const noexcept override { return bHeadless.load(std::memory_order_acquire); }
	[[nodiscard]] ERHIFormat    GetSwapchainFormat() const noexcept override;
	[[nodiscard]] FRHIExtent2D  GetSwapchainExtent() const noexcept override;

	[[nodiscard]] ERHIFeatureLevel        GetFeatureLevel() const noexcept override
	{
		return Context.Capabilities().FeatureLevel;
	}
	[[nodiscard]] const FRHICapabilities& GetCapabilities() const noexcept override
	{
		return Context.Capabilities();
	}
	[[nodiscard]] FRHIRasterCapabilities RasterCapabilities(const IRHI* Device) const noexcept override
	{
		if (Device != static_cast<const IRHI*>(this) || !GetDeviceGeneration()) return {};
		return Context.Support().Raster;
	}
	[[nodiscard]] FRHIBufferLimits BufferLimits(const IRHI* Device) const noexcept override
	{
		if (Device != static_cast<const IRHI*>(this) || !IsInitialized() || !GetDeviceGeneration()) return {};
		const auto& S = Context.Support();
		return {S.Limits.maxStorageBufferRange, S.MaxBufferSize, S.MaxMemoryAllocationSize};
	}
	[[nodiscard]] FRHINativeVulkanHandles GetNativeVulkanHandles() const noexcept override;
	// The two validation counters live in `FVulkanContext` and are reset ONLY by `Initialize`, so a host can
	// still read the final numbers AFTER `ShutdownDevice` -- which is exactly what the exit-code decision
	// needs (a validation error raised by the teardown itself must not be swallowed).
	[[nodiscard]] std::uint64_t           GetValidationErrorCount() const noexcept override
	{
		return Context.ValidationErrorCount();
	}
	[[nodiscard]] std::uint64_t GetValidationWarningCount() const noexcept override
	{
		return Context.ValidationWarningCount();
	}
	[[nodiscard]] std::uint64_t GetBlockingUploadCount() const noexcept override
	{
		return Resources.BlockingUploadCount();
	}
	[[nodiscard]] std::uint64_t GetReadbackCount() const noexcept override
	{
		return Resources.BlockingReadbackCount();
	}
	[[nodiscard]] std::uint64_t GetBufferDeviceAddress(FRHIBufferHandle Buffer) const noexcept override
	{
		if (!Context.Capabilities().bBufferDeviceAddress)
		{
			return 0;
		}
		return Resources.GetBufferDeviceAddress(Buffer);
	}

	// ── IRHI explicit frame-ordering epochs (W0-1) ────────────────────────────────────────
	//
	// All five are lock-free reads of atomics written only on the RHI submission thread, so a feature can
	// gate a readback / a staging-slot reuse on them from any worker without ever touching a `VkFence`
	// (which is externally-synchronized and may only be waited from the submission thread).

	[[nodiscard]] std::uint64_t GetCurrentFrameEpoch() const noexcept override
	{
		return CurrentFrameEpoch.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::uint64_t GetCompletedFrameEpoch() const noexcept override
	{
		return CompletedFrameEpoch.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool IsFrameEpochComplete(std::uint64_t Epoch) const noexcept override
	{
		// Epoch 0 == "no submission": there is no GPU work to wait for, so it is complete by definition.
		return Epoch == 0 || Epoch <= CompletedFrameEpoch.load(std::memory_order_acquire);
	}

	[[nodiscard]] bool IsSlotComplete(std::size_t Slot) const noexcept override
	{
		if (Slot >= FramesInFlight || Slot >= KMaxFramesInFlight)
		{
			return false;
		}
		// A slot is idle when the fence of its last submission was already waited, i.e. when the epoch the
		// slot last submitted has been published as complete. A slot that never submitted has both at 0.
		return SlotCompleteEpoch[Slot].load(std::memory_order_acquire)
			>= SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	}

	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept override { return FramesInFlight; }

	// ── IRHI persistent pipeline cache (Wave 2C / W2C.3) ──────────────────────────────────

	bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes) override;
	bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) override;
	void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) override;

	// ── IRHI async compute (Wave 2C / W2C.3) ──────────────────────────────────────────────

	bool             SubmitAsyncCompute(FRHICommandListHandle CommandList,
		std::uint64_t& OutAsyncEpoch) override;
	bool             IsAsyncComputeComplete(std::uint64_t AsyncEpoch) override;
	IRHICommandList* AcquireAsyncComputeCommandList(std::size_t Slot) override;

	// ── IRHI PSO key recording (F5; the input side of prewarm) ─────────────────────────────

	void BeginPSORecording() override;
	void EndPSORecording() override;
	[[nodiscard]] bool IsPSORecording() const noexcept override
	{
		// Lock-free on purpose: a caller may gate its own per-frame logging on this without paying a
		// server round trip. The recording SET itself is only ever touched on the RHI thread.
		return Resources.IsPSORecording();
	}
	bool GetPSOKeySet(std::vector<FPSOKey>& OutKeys) override;
	void GetPSORecordingStats(FRHIPSORecordingStats& OutStats) override;

	// ── IRHI PSO replay / prewarm (F5r; the OUTPUT side of the recorder) ──────────────────

	std::uint32_t RegisterPrewarmGraphicsPipelines(
		std::span<const FRHIGraphicsPipelineDesc> Descs) override;
	std::uint32_t RegisterPrewarmComputePipelines(
		std::span<const FRHIComputePipelineDesc> Descs) override;
	bool EnablePipelinePrewarm(const FRHIPipelinePrewarmConfig& Config) override;
	void DisablePipelinePrewarm() override;
	std::uint32_t RunPipelinePrewarmBatch() override;
	void GetPipelinePrewarmStats(FRHIPipelinePrewarmStats& OutStats) override;
	bool GetPipelinePrewarmMissedKeys(std::vector<FPSOKey>& OutKeys) override;
	void ResetPipelinePrewarm() override;

	// ── IRHI R14 live-handle / leak observability ─────────────────────────────────────────
	//
	// Both read state the resource manager already keeps, so neither marshals onto the server thread:
	// the live count walks four mutex-protected pools, and the reclaimed count is an atomic the shutdown
	// path published. That is what makes them callable from a host's exit path AFTER `ShutdownDevice`,
	// when the server thread would refuse further work.

	[[nodiscard]] std::uint64_t GetLiveResourceCount() const override
	{
		return Resources.LiveResourceCount();
	}
	[[nodiscard]] std::uint64_t GetLastReclaimedLeakCount() const noexcept override
	{
		return Resources.LastReclaimedLeakCount();
	}

private:
	[[nodiscard]] bool InitializeOnServer(std::size_t FramesInFlight,
		std::size_t ParallelWorkerSlots, ERHIFeatureLevel RequestedLevel, bool bEnableValidation,
		bool bHeadlessMode, void* NativeInstance, void* NativeWindow, std::uint32_t Width,
		std::uint32_t Height);
	void               ShutdownOnServer();
	[[nodiscard]] bool CreateFrameSyncObjects();
	void               DestroyFrameSyncObjects();
	[[nodiscard]] bool RecreateFenceSignalled(std::size_t Slot);

	[[nodiscard]] bool SubmitOnServer(std::size_t Slot,
		std::span<const FRHICommandListHandle> Lists, FRHITextureHandle Source,
		FRHIFrameReceipt& Receipt);
	[[nodiscard]] bool SubmitBatch(std::size_t Slot, const VkSubmitInfo& Info, FRHIFrameReceipt& Receipt);
	void AbandonAcquiredImage(std::size_t Slot);
	[[nodiscard]] bool RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
		const FVulkanTexture& PresentTexture);

	/// @brief Creates one `VkQueryPool(TIMESTAMP)` per ring slot (only when the queue family can write
	///        timestamps at all) and hands them to the command-list manager.
	[[nodiscard]] bool CreateTimestampQueryPools();
	void               DestroyTimestampQueryPools();
	[[nodiscard]] bool ResizeTimestampPool(std::size_t Slot, std::uint32_t Capacity);
	[[nodiscard]] bool CaptureTimestamps(std::size_t Slot);
	void               RetireTimestamps(std::size_t Slot);

	[[nodiscard]] ERHIFeatureLevel ResolveRequestedFeatureLevel() const;
	[[nodiscard]] bool             ReadValidationRequest() const;
	[[nodiscard]] int              ReadVSyncRequest() const;
	[[nodiscard]] FRHIExtent2D     QueryWindowExtent() const;
	void                           PublishSwapchainState();

	// ── W0-1: explicit frame-ordering epochs ─────────────────────────────────────────────
	//
	// Four pieces of state, all RHI-thread-written and any-thread-read:
	//   - `CurrentFrameEpoch`    increments by exactly one per ACCEPTED submit;
	//   - `SlotSubmittedEpoch`   is the last epoch a ring slot submitted (`0` = never submitted);
	//   - `SlotCompleteEpoch`    is the highest epoch of that slot whose fence was waited;
	//   - `CompletedFrameEpoch`  is the max over every slot -- what `IsFrameEpochComplete` gates on.
	//
	// The two arrays are FIXED SIZE (`KMaxFramesInFlight`) on purpose: they are valid for the whole device
	// lifetime and survive a `ShutdownDevice` / re-`InitializeForPlatform` cycle, so a lock-free reader can
	// never observe a half-destroyed array. `K` itself is validated against the same ceiling at init.

	/// @brief Publishes a NEW epoch for `Slot` (called once per accepted submission, on the RHI thread).
	void AdvanceSubmittedEpoch(std::size_t Slot) noexcept;
	/// @brief `BeginFrameSlot` reached the point where `Slot`'s fence was waited: publish its completion.
	void PublishSlotCompletion(std::size_t Slot) noexcept;
	/// @brief The device was waited idle: every outstanding epoch is complete (`WaitIdle` / `Shutdown`).
	void PublishAllEpochsComplete() noexcept;
	/// @brief Clears every epoch (a fresh device starts at `0`, exactly like the interface documents).
	void ResetFrameEpochs() noexcept;

	// ── W2C.3: the dedicated async-compute queue ──────────────────────────────────────────
	//
	// Same "publish a monotonic number, never a GPU object" contract as the frame epochs above, with ONE
	// structural difference: the fences live in their OWN ring (`KAsyncComputeFenceRing` of them, keyed by
	// `epoch % ring`) instead of one per frame slot, because an async submission is not tied to a frame
	// slot -- several can overlap the same frame.
	//
	//   - `CurrentAsyncEpoch`   increments by exactly one per ACCEPTED async submit;
	//   - `CompletedAsyncEpoch` is the highest epoch whose fence was observed signalled, advanced ONLY on
	//     the RHI thread (a fence may only be polled by one thread, and that thread owns the queue);
	//   - `AsyncFenceEpochs[i]` is the epoch ring slot `i` currently holds (`0` = free).
	//
	// Because the ring is reused, submitting epoch `E` first WAITS for the fence `E - ring` submitted into
	// the same slot: that is the back-pressure, and it is also what makes `CompletedAsyncEpoch` a
	// contiguous high-water mark rather than "some of them finished".

	[[nodiscard]] bool CreateAsyncComputeObjects();
	void               DestroyAsyncComputeObjects();
	[[nodiscard]] bool SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
		std::uint64_t& OutAsyncEpoch);
	/// @brief Advances `CompletedAsyncEpoch` over every CONTIGUOUS signalled epoch (RHI thread only).
	bool               PollAsyncCompletionsOnServer() noexcept;
	/// @brief `true` when nothing is in flight (RHI thread only; polls first).
	[[nodiscard]] bool IsAsyncComputeIdleOnServer() noexcept;
	/// @brief Destroys + recreates ONE ring fence in the SIGNALLED state (a failed submit must not wedge).
	[[nodiscard]] bool RecreateAsyncFenceSignalled(std::size_t Index);

	/// @brief How many async submissions may be in flight before the oldest one is waited.
	static constexpr std::size_t KAsyncComputeFenceRing = 8;

	FThreadedServer           Server{ "RHI" };
	FVulkanContext            Context;
	FVulkanResourceManager    Resources;
	FVulkanCommandListManager CommandLists;
	FVulkanSwapchain          Swapchain;

	std::size_t       FramesInFlight = 0;
	std::size_t       WorkerSlots    = 0;
	std::atomic<bool> bInitialized{ false };
	std::atomic<std::uint64_t> DeviceGeneration{};
	std::uint64_t LastDeviceGeneration = 0;
	std::array<std::atomic<bool>, KMaxFramesInFlight> Admitted{};
	std::array<std::atomic<ETimestampPhase>, KMaxFramesInFlight> TimestampPhases{};
	std::array<std::atomic<bool>, KMaxFramesInFlight> AcquisitionFailed{};
	std::array<std::uint64_t, KMaxFramesInFlight> QuarantineGraphics{};
	std::array<std::uint64_t, KMaxFramesInFlight> QuarantineAsync{};
	std::atomic<bool> bHeadless{ false };

	std::atomic<bool>          bResizeRequested{ false };
	std::atomic<std::uint32_t> PendingWidth{ 0 };
	std::atomic<std::uint32_t> PendingHeight{ 0 };

	/// @brief The window's client area as the LAST submit observed it (RHI-thread only).
	///
	/// It is what distinguishes "the window is being dragged right now" (the extent changes on every
	/// single submit; the host loop's one `Resize` per frame is already the rebuild) from "the window has
	/// settled at a size the swapchain does not have" (nobody is going to fix it, so the RHI must).
	FRHIExtent2D LastSubmitWindowExtent{};

	// Published read-only state (lock-free for any thread; written only on the RHI thread).
	std::atomic<int>           CachedSwapchainFormat{ static_cast<int>(ERHIFormat::Unknown) };
	std::atomic<std::uint32_t> CachedSwapchainWidth{ 0 };
	std::atomic<std::uint32_t> CachedSwapchainHeight{ 0 };

	std::vector<VkFence>         InFlightFences;
	std::vector<VkSemaphore>     ImageAvailableSemaphores;
	std::vector<VkCommandPool>   PresentCommandPools;
	std::vector<VkCommandBuffer> PresentCommandBuffers;

	/// @brief W0-1 epoch ring (see the accessor block above for the exact publication rules).
	std::atomic<std::uint64_t> CurrentFrameEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedFrameEpoch{ 0 };
	std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotSubmittedEpoch{};
	std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotCompleteEpoch{};

	/// @brief Graphics timestamps. Server scratch is reused sequentially across all slots.
	std::array<FTimestampSlot, KMaxFramesInFlight> TimestampSlots{};
	struct FQueryResult { std::uint64_t Value, Available; };
	std::vector<FQueryResult> TimestampScratch;
	mutable std::mutex TimestampMutex;
	double TimestampPeriodNs{};
	std::uint32_t TimestampValidBits{};
	std::atomic<std::uint32_t> TimestampLimit{};
	std::uint32_t MaxTimestampQueries{};
	std::uint64_t TimestampPoolsCreated{}, TimestampPoolsDestroyed{};

	/// @brief The async-compute fence ring + its published epochs (Wave 2C / W2C.3).
	std::array<VkFence, KAsyncComputeFenceRing> AsyncFences{};
	std::array<std::uint64_t, KAsyncComputeFenceRing> AsyncFenceEpochs{};
	std::atomic<std::uint64_t> CurrentAsyncEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedAsyncEpoch{ 0 };
	std::atomic<std::uint64_t> AsyncSubmitCount{ 0 };

	/// @brief `true` when the async command pool holds a submitted buffer (RHI thread only).
	///
	/// The pool can only be reset once every async submission finished; until then the bucket simply
	/// allocates another command buffer, which is why this flag exists instead of a blocking reset.

};

// ── Module lifecycle ───────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Startup(FModuleContext& ModuleContext)
{
	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		(void)CVars->RegisterInt(KVSyncCVar, 1,
			"0 = mailbox/immediate present (no vsync), 1 = FIFO vsync.", ECVarFlags::Shipping);
		(void)CVars->RegisterString(KFeatureLevelCVar, "HighEnd",
			"Highest allowed RHI feature level: Desktop | HighEnd.",
			ECVarFlags::Shipping);
#if MAHO_DO_CHECK
		(void)CVars->RegisterInt(KValidationCVar, 1,
			"1 = enable the Vulkan validation layer (Debug/Release only; Shipping never loads it).",
			ECVarFlags::None);
#endif
	}

	if (!Server.Initialize())
	{
		MAHO_LOG_ERROR("RHI", "FThreadedServer(\"RHI\") failed to start");
		return false;
	}

	if (!ModuleContext.Services.Register<IRHI>(this))
	{
		MAHO_LOG_ERROR("RHI", "IRHI service registration failed");
		Server.Shutdown();
		return false;
	}

	if (!ModuleContext.Services.Register<IRHIRasterV1>(this))
	{
		ModuleContext.Services.Unregister<IRHI>(this);
		MAHO_LOG_ERROR("RHI", "IRHIRasterV1 service registration failed");
		Server.Shutdown();
		return false;
	}
	if (!ModuleContext.Services.Register<IRHIBufferLimitsV1>(this))
	{
		ModuleContext.Services.Unregister<IRHIRasterV1>(this);
		ModuleContext.Services.Unregister<IRHI>(this);
		MAHO_LOG_ERROR("RHI", "IRHIBufferLimitsV1 service registration failed");
		Server.Shutdown();
		return false;
	}
	if (!ModuleContext.Services.Register<IRHITimestampsV1>(this))
	{
		ModuleContext.Services.Unregister<IRHIBufferLimitsV1>(this);
		ModuleContext.Services.Unregister<IRHIRasterV1>(this);
		ModuleContext.Services.Unregister<IRHI>(this);
		MAHO_LOG_ERROR("RHI", "IRHITimestampsV1 service registration failed");
		Server.Shutdown();
		return false;
	}
	MAHO_LOG_INFO("RHI", "anonymous RHI plugin ready (dedicated 'RHI' submission thread)");
	return true;
}

void FVulkanRHIModule::Shutdown(FModuleContext& ModuleContext)
{
	ModuleContext.Services.Unregister<IRHITimestampsV1>(this);
	ModuleContext.Services.Unregister<IRHIBufferLimitsV1>(this);
	ModuleContext.Services.Unregister<IRHIRasterV1>(this);
	ModuleContext.Services.Unregister<IRHI>(this);

	// Whole device teardown is marshalled onto the RHI thread: no host thread ever touches a queue.
	if (Server.IsRunning())
	{
		Server.Invoke([this]() { ShutdownOnServer(); });
		Server.Shutdown();
	}

	MAHO_LOG_INFO("RHI", "anonymous RHI plugin shut down");
}

// ── Device lifetime ──────────────────────────────────────────────────────────────────────

ERHIFeatureLevel FVulkanRHIModule::ResolveRequestedFeatureLevel() const
{
	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		if (IConsoleVariable* Variable = CVars->Find(KFeatureLevelCVar))
		{
			return ParseFeatureLevel(Variable->GetString(), ERHIFeatureLevel::HighEnd);
		}
	}
	return ERHIFeatureLevel::HighEnd;
}

bool FVulkanRHIModule::ReadValidationRequest() const
{
#if MAHO_DO_CHECK
	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		if (IConsoleVariable* Variable = CVars->Find(KValidationCVar))
		{
			return Variable->GetInt() != 0;
		}
	}
	return true;
#else
	return false;
#endif
}

int FVulkanRHIModule::ReadVSyncRequest() const
{
	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		if (IConsoleVariable* Variable = CVars->Find(KVSyncCVar))
		{
			return Variable->GetInt() != 0 ? 1 : 0;
		}
	}
	return 1;
}

FRHIExtent2D FVulkanRHIModule::QueryWindowExtent() const
{
	FRHIExtent2D Extent{};
	if (IPlatform* Platform = GetPlatform())
	{
		Extent.Width  = Platform->GetWidth();
		Extent.Height = Platform->GetHeight();
	}
	return Extent;
}

bool FVulkanRHIModule::InitializeForPlatform(std::size_t InFramesInFlight,
	std::size_t ParallelWorkerSlots)
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		return GetDeviceGeneration() != 0;
	}
	if (!Server.IsRunning())
	{
		MAHO_LOG_ERROR("RHI", "InitializeForPlatform called before the RHI server started");
		return false;
	}
	if (ParallelWorkerSlots > 4096 || InFramesInFlight == 0 || InFramesInFlight > KMaxFramesInFlight)
	{
		MAHO_LOG_ERROR("RHI", "InitializeForPlatform rejected K={} (allowed 1..{})",
			InFramesInFlight, KMaxFramesInFlight);
		return false;
	}

	const ERHIFeatureLevel RequestedLevel    = ResolveRequestedFeatureLevel();
	const bool             bEnableValidation = ReadValidationRequest();

	IPlatform*  Platform        = GetPlatform();
	const bool  bHeadlessMode   = (Platform == nullptr) || Platform->IsHeadless()
		|| Platform->GetNativeWindowHandle() == nullptr;
	void*       NativeInstance = (Platform != nullptr) ? Platform->GetNativeInstanceHandle() : nullptr;
	void*       NativeWindow   = (Platform != nullptr) ? Platform->GetNativeWindowHandle() : nullptr;
	const std::uint32_t Width  = (Platform != nullptr) ? Platform->GetWidth() : 0;
	const std::uint32_t Height = (Platform != nullptr) ? Platform->GetHeight() : 0;

	const bool bOk = Server.Invoke([&]() -> bool
	{
		return InitializeOnServer(InFramesInFlight, ParallelWorkerSlots, RequestedLevel,
			bEnableValidation, bHeadlessMode, NativeInstance, NativeWindow, Width, Height);
	});

	if (!bOk)
	{
		MAHO_LOG_ERROR("RHI", "device initialization failed (requested tier {})",
			ToString(RequestedLevel));
	}
	return bOk;
}

bool FVulkanRHIModule::InitializeOnServer(std::size_t InFramesInFlight,
	std::size_t ParallelWorkerSlots, ERHIFeatureLevel RequestedLevel, bool bEnableValidation,
	bool bHeadlessMode, void* NativeInstance, void* NativeWindow, std::uint32_t Width,
	std::uint32_t Height)
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		return GetDeviceGeneration() != 0;
	}

	if (LastDeviceGeneration == UINT64_MAX) return false;
	FramesInFlight = InFramesInFlight;
	WorkerSlots    = (std::max)(std::size_t{ 1 }, ParallelWorkerSlots);
	bHeadless.store(bHeadlessMode, std::memory_order_release);
	// A fresh device starts at epoch 0 with nothing submitted, exactly as the interface documents.
	ResetFrameEpochs();

	if (!Context.Initialize(bHeadlessMode, RequestedLevel, bEnableValidation, NativeInstance,
			NativeWindow, FramesInFlight))
	{
		return false;
	}

	Resources.Initialize(Context, FramesInFlight);
	CommandLists.Initialize(Context, Resources, FramesInFlight, WorkerSlots);

	if (!bHeadlessMode)
	{
		// The initial present mode is the process's `r.VSync` request, not a hardcoded FIFO: creating
		// the swapchain with vsync ON and rebuilding it on the first submit (because `r.VSync=0`) would
		// present one extra frame with the wrong mode and pay a full device idle for it.
		Swapchain.Initialize(Context, Width, Height, ReadVSyncRequest());
		if (!Swapchain.IsValid() && !Swapchain.IsMinimized())
		{
			MAHO_LOG_ERROR("RHI", "swapchain creation failed ({}x{})", Width, Height);
			ShutdownOnServer();
			return false;
		}
	}

	if (!CreateFrameSyncObjects())
	{
		ShutdownOnServer();
		return false;
	}
	if (!CreateTimestampQueryPools())
	{
		if (Context.HasFault())
		{
			ShutdownOnServer();
			return false;
		}
		// Profiling is an OPTIONAL capability: a device whose graphics queue family reports
		// `timestampValidBits == 0` still renders, it just cannot be profiled.
		MAHO_LOG_WARN("RHI", "GPU timestamps are unavailable on this device; per-pass profiling is off");
	}
	if (!CreateAsyncComputeObjects())
	{
		// Same contract as the profiler above: an async-compute FAILURE degrades to "the feature is
		// unavailable" (`SubmitAsyncCompute` then returns false), it never takes the device down.
		MAHO_LOG_WARN("RHI", "async compute is unavailable on this device; SubmitAsyncCompute will refuse");
	}

	PublishSwapchainState();
	DeviceGeneration.store(++LastDeviceGeneration, std::memory_order_release);
	bInitialized.store(true, std::memory_order_release);
	return true;
}

bool FVulkanRHIModule::CreateFrameSyncObjects()
{
	const VkDevice Device = Context.GetDevice();

	InFlightFences.assign(FramesInFlight, VK_NULL_HANDLE);
	ImageAvailableSemaphores.assign(FramesInFlight, VK_NULL_HANDLE);
	PresentCommandPools.assign(FramesInFlight, VK_NULL_HANDLE);
	PresentCommandBuffers.assign(FramesInFlight, VK_NULL_HANDLE);

	// Fences start SIGNALLED so the very first BeginFrameSlot passes immediately.
	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	VkSemaphoreCreateInfo SemaphoreInfo{};
	SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		if (vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot]) != VK_SUCCESS
			|| vkCreateSemaphore(Device, &SemaphoreInfo, nullptr,
				   &ImageAvailableSemaphores[Slot]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "frame sync object creation failed for slot {}", Slot);
			return false;
		}

		VkCommandPoolCreateInfo PoolInfo{};
		PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		PoolInfo.queueFamilyIndex = Context.GetGraphicsFamily();
		if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &PresentCommandPools[Slot])
			!= VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "present command pool creation failed for slot {}", Slot);
			return false;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = PresentCommandPools[Slot];
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(Device, &AllocateInfo, &PresentCommandBuffers[Slot])
			!= VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "present command buffer allocation failed for slot {}", Slot);
			return false;
		}
	}
	return true;
}

bool FVulkanRHIModule::CreateTimestampQueryPools()
{
	DestroyTimestampQueryPools();

	TimestampPeriodNs   = 0.0;
	MaxTimestampQueries = 0;

	const VkPhysicalDevice PhysicalDevice = Context.GetPhysicalDevice();
	if (PhysicalDevice == VK_NULL_HANDLE || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	VkPhysicalDeviceProperties Properties{};
	vkGetPhysicalDeviceProperties(PhysicalDevice, &Properties);
	if (!(Properties.limits.timestampPeriod > 0.0f) || !std::isfinite(Properties.limits.timestampPeriod))
	{
		return false;
	}

	// `timestampValidBits == 0` for the submitting family means `vkCmdWriteTimestamp` writes nothing:
	// the queue family is the authority here, not the device limits.
	std::uint32_t FamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(PhysicalDevice, &FamilyCount, nullptr);
	std::vector<VkQueueFamilyProperties> Families(FamilyCount);
	if (FamilyCount == 0)
	{
		return false;
	}
	vkGetPhysicalDeviceQueueFamilyProperties(PhysicalDevice, &FamilyCount, Families.data());

	const std::uint32_t GraphicsFamily = Context.GetGraphicsFamily();
	if (GraphicsFamily >= Families.size() || !Families[GraphicsFamily].timestampValidBits
		|| Families[GraphicsFamily].timestampValidBits > 64)
	{
		return false;
	}

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		if (!ResizeTimestampPool(Slot, KInitialTimestampQueriesPerSlot))
		{
			DestroyTimestampQueryPools();
			return false;
		}
	}
	TimestampPeriodNs = static_cast<double>(Properties.limits.timestampPeriod);
	TimestampValidBits = Families[GraphicsFamily].timestampValidBits;
	MaxTimestampQueries = KInitialTimestampQueriesPerSlot;
	TimestampLimit.store(CommandLists.GraphTimestampLimit(), std::memory_order_release);
	MAHO_LOG_INFO("RHI", "GPU timestamps ready: {} queries x {} slots, {} ns/tick, {} valid bits",
		MaxTimestampQueries, FramesInFlight, TimestampPeriodNs, TimestampValidBits);
	return true;
}

bool FVulkanRHIModule::ResizeTimestampPool(std::size_t Slot, std::uint32_t Capacity)
{
	auto& State = TimestampSlots[Slot];
	const auto Previous = State.Capacity();
	// Prepare bookkeeping first. Failure leaves the original handle, workers and snapshots intact.
	FTimestampWrites Writes;
	try
	{
		Writes.States.resize(Capacity);
	}
	catch (const std::bad_alloc&)
	{
		return false;
	}
	VkQueryPoolCreateInfo Info{};
	Info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	Info.queryType = VK_QUERY_TYPE_TIMESTAMP;
	Info.queryCount = Capacity;
	VkQueryPool Pool = VK_NULL_HANDLE;
	const auto Device = Context.GetDevice();
	if (!Context.CheckResult(vkCreateQueryPool(Device, &Info, nullptr, &Pool))) return false;
	++TimestampPoolsCreated;
	CommandLists.SetTimestampPool(Slot, Pool, Capacity);
	if (State.Pool)
	{
		vkDestroyQueryPool(Device, State.Pool, nullptr);
		++TimestampPoolsDestroyed;
	}
	State.Pool = Pool;
	State.Writes = std::move(Writes);
	(void)Previous;
	MAHO_LOG_INFO("RHI", "GPU timestamp pool slot={} capacity={} previous={} created={} destroyed={}",
		Slot, Capacity, Previous, TimestampPoolsCreated, TimestampPoolsDestroyed);
	return true;
}

std::uint32_t FVulkanRHIModule::ReserveTimestampQueries(IRHI* Device, std::size_t Slot,
	std::uint32_t Count)
{
	const auto Generation = GetDeviceGeneration();
	if (Device != this || !Generation || !Server.IsRunning() || Count == 0 || Count % 2) return 0;
	return Server.Invoke([this, Generation, Slot, Count]() -> std::uint32_t
	{
		if (Generation != GetDeviceGeneration() || !MaxTimestampQueries || Slot >= FramesInFlight
			|| !Admitted[Slot].load(std::memory_order_acquire)) return 0;
		const auto Limit = TimestampQueryLimit(this);
		if (Count > Limit) return 0;
		auto Expected = ETimestampPhase::Setup;
		if (!TimestampPhases[Slot].compare_exchange_strong(Expected, ETimestampPhase::Reserving)) return 0;
		struct FEndReservation
		{
			std::atomic<ETimestampPhase>& Phase;
			~FEndReservation() { Phase.store(ETimestampPhase::Setup, std::memory_order_release); }
		} EndReservation{TimestampPhases[Slot]};
		const auto Previous = TimestampSlots[Slot].Capacity();
		auto Capacity = Previous;
		while (Capacity < Count)
		{
			Capacity = Capacity <= Limit / 2 ? Capacity * 2u : Limit;
		}
		return (Capacity == Previous || ResizeTimestampPool(Slot, Capacity)) ? Capacity : 0;
	});
}

void FVulkanRHIModule::DestroyTimestampQueryPools()
{
	const auto Device = Context.GetDevice();
	const std::lock_guard Lock(TimestampMutex);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		auto& State = TimestampSlots[Slot];
		if (State.Pool && Device)
		{
			CommandLists.SetTimestampPool(Slot, VK_NULL_HANDLE, 0);
			vkDestroyQueryPool(Device, State.Pool, nullptr);
			++TimestampPoolsDestroyed;
		}
		State = {};
	}
	if (TimestampPoolsCreated)
	{
		MAHO_LOG_INFO("RHI", "GPU timestamp pools released: created={} destroyed={} live={}",
			TimestampPoolsCreated, TimestampPoolsDestroyed, TimestampPoolsCreated - TimestampPoolsDestroyed);
	}
	// Shipping strips the logger, but every configuration checks the native handle balance.
	MAHO_VERIFY(TimestampPoolsCreated == TimestampPoolsDestroyed);
	TimestampPoolsCreated = TimestampPoolsDestroyed = 0;
	std::vector<FQueryResult>().swap(TimestampScratch);
	TimestampPeriodNs = 0.0;
	TimestampValidBits = MaxTimestampQueries = 0;
	TimestampLimit.store(0, std::memory_order_release);
}

bool FVulkanRHIModule::CaptureTimestamps(std::size_t Slot)
{
	auto& State = TimestampSlots[Slot];
	if (!State.Submitted.Epoch || !State.Pool) return false;
	auto& Current = State.Current;
	if (Current.Receipt.Epoch) return true;
	const auto Count = State.Writes.HighWater;
	try
	{
		TimestampScratch.resize(Count);
		Current.Ticks.assign(Count, 0);
		Current.Available.assign(Count, 0);
	}
	catch (const std::bad_alloc&)
	{
		return false;
	}

	// Never submit an untouched query to vkGetQueryPoolResults (VUID 09401). RDG resets
	// the entire range, so a dense graph reaches the driver once. General callers can
	// reset separate ranges and leave holes. Only this batch's writes can become available.
	const auto& States = State.Writes.States;
	for (std::uint32_t First = 0; First < Count;)
	{
		while (First < Count && States[First] != ETimestampState::Written) ++First;
		if (First == Count) break;
		auto End = First + 1u;
		while (End < Count && States[End] == ETimestampState::Written) ++End;
		const auto Result = vkGetQueryPoolResults(Context.GetDevice(), State.Pool, First, End - First,
			sizeof(FQueryResult) * (End - First), TimestampScratch.data() + First, sizeof(FQueryResult),
			VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
		if (Result != VK_NOT_READY && !Context.CheckResult(Result)) return false;
		for (auto Index = First; Index < End; ++Index)
		{
			const auto& Raw = TimestampScratch[Index];
			if (Raw.Available)
			{
				Current.Available[Index] = 1;
				Current.Ticks[Index] = Raw.Value;
			}
		}
		First = End;
	}
	Current.Capacity = State.Capacity();
	Current.ValidBits = TimestampValidBits;
	Current.PeriodNs = TimestampPeriodNs;
	Current.Receipt = State.Submitted;
	return true;
}

void FVulkanRHIModule::RetireTimestamps(std::size_t Slot)
{
	if (!MaxTimestampQueries) return;
	auto& State = TimestampSlots[Slot];
	const bool Captured = CaptureTimestamps(Slot);
	const std::lock_guard Lock(TimestampMutex);
	std::swap(State.Retired, State.Current);
	if (!Captured) State.Retired.Receipt = {};
	State.Current.Receipt = {};
	State.Submitted = {};
}

bool FVulkanRHIModule::ReadTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
	FRHITimestampSnapshot& Out)
try
{
	const auto Requested = Receipt;
	Out = {};
	if (Device != this || !Requested.Epoch || !Requested.DeviceGeneration || !Server.IsRunning())
		return false;
	return Server.Invoke([this, Requested, &Out]()
	{
		const auto Slot = Requested.Slot;
		if (Requested.DeviceGeneration != GetDeviceGeneration() || Slot >= FramesInFlight
			|| TimestampSlots[Slot].Submitted.Epoch != Requested.Epoch) return false;
		if (!IsSlotComplete(Slot))
		{
			const auto Result = vkGetFenceStatus(Context.GetDevice(), InFlightFences[Slot]);
			if (Result == VK_NOT_READY || !Context.CheckResult(Result)) return false;
			PublishSlotCompletion(Slot);
		}
		if (!CaptureTimestamps(Slot)) return false;
		Out = TimestampSlots[Slot].Current;
		return true;
	});
}
catch (const std::bad_alloc&)
{
	Out = {};
	return false;
}

bool FVulkanRHIModule::ReadRetiredTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
	FRHITimestampSnapshot& Out)
try
{
	const auto Requested = Receipt;
	Out = {};
	const std::lock_guard Lock(TimestampMutex);
	if (Device != this || !Requested.Epoch || !Requested.DeviceGeneration
		|| Requested.DeviceGeneration != GetDeviceGeneration() || Requested.Slot >= TimestampSlots.size())
		return false;
	const auto& Retired = TimestampSlots[Requested.Slot].Retired;
	if (Retired.Receipt.Epoch != Requested.Epoch || Retired.Receipt.DeviceGeneration != Requested.DeviceGeneration)
		return false;
	Out = Retired;
	return true;
}
catch (const std::bad_alloc&)
{
	Out = {};
	return false;
}

std::uint32_t FVulkanRHIModule::ReadFrameTimestamps(std::size_t Slot,
	std::span<std::uint64_t> OutTicks) const
{
	const std::lock_guard Lock(TimestampMutex);
	if (OutTicks.empty() || !GetDeviceGeneration() || !MaxTimestampQueries || Slot >= FramesInFlight) return 0;
	const auto& Retired = TimestampSlots[Slot].Retired;
	const auto Used = Retired.Receipt.Epoch ? Retired.Ticks.size() : 0;
	const auto Count = (std::min)(OutTicks.size(), (std::max<std::size_t>)(Used, MaxTimestampQueries));
	const auto Copy = (std::min)(Used, Count);
	std::copy_n(Retired.Ticks.begin(), Copy, OutTicks.begin());
	std::fill(OutTicks.begin() + Copy, OutTicks.begin() + Count, 0);
	return static_cast<std::uint32_t>(Count);
}

void FVulkanRHIModule::DestroyFrameSyncObjects()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		for (std::size_t Slot = 0; Slot < PresentCommandPools.size(); ++Slot)
		{
			if (PresentCommandPools[Slot] != VK_NULL_HANDLE)
			{
				// Frees the command buffer allocated from it as well.
				vkDestroyCommandPool(Device, PresentCommandPools[Slot], nullptr);
			}
		}
		for (VkFence Fence : InFlightFences)
		{
			if (Fence != VK_NULL_HANDLE)
			{
				vkDestroyFence(Device, Fence, nullptr);
			}
		}
		for (VkSemaphore Semaphore : ImageAvailableSemaphores)
		{
			if (Semaphore != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(Device, Semaphore, nullptr);
			}
		}
	}

	InFlightFences.clear();
	ImageAvailableSemaphores.clear();
	PresentCommandPools.clear();
	PresentCommandBuffers.clear();

	// After the command-list manager was shut down (its buckets only hold the raw handles), and before
	// the device goes away.
	DestroyTimestampQueryPools();
}

bool FVulkanRHIModule::RecreateFenceSignalled(std::size_t Slot)
{
	if (Slot >= InFlightFences.size())
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}

	if (InFlightFences[Slot] != VK_NULL_HANDLE)
	{
		vkDestroyFence(Device, InFlightFences[Slot], nullptr);
		InFlightFences[Slot] = VK_NULL_HANDLE;
	}

	// A submit that FAILED leaves its fence unsignalled; recreating it signalled is what keeps the
	// next BeginFrameSlot from deadlocking on a fence nothing will ever signal.
	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	return vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot]) == VK_SUCCESS;
}

// ── W0-1: epoch publication (RHI thread only) ──────────────────────────────────────────────

void FVulkanRHIModule::AdvanceSubmittedEpoch(std::size_t Slot) noexcept
{
	if (Slot >= KMaxFramesInFlight)
	{
		return;
	}

	// Exactly ONE epoch per ACCEPTED submission. `fetch_add` hands back the previous value, so the new
	// epoch is that plus one and two submissions can never share a number even if they raced.
	const std::uint64_t Epoch = CurrentFrameEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
	SlotSubmittedEpoch[Slot].store(Epoch, std::memory_order_release);
}

void FVulkanRHIModule::PublishSlotCompletion(std::size_t Slot) noexcept
{
	if (Slot >= KMaxFramesInFlight)
	{
		return;
	}

	const std::uint64_t Submitted = SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	if (Submitted == 0)
	{
		return; // the slot never submitted: nothing to publish, and 0 must not raise the global max
	}

	// Per-slot high-water mark (a slot can be re-used, so it must never move backwards).
	std::uint64_t SlotComplete = SlotCompleteEpoch[Slot].load(std::memory_order_acquire);
	while (SlotComplete < Submitted
		&& !SlotCompleteEpoch[Slot].compare_exchange_weak(SlotComplete, Submitted,
			std::memory_order_acq_rel, std::memory_order_acquire))
	{
		// A failed CAS reloads `SlotComplete`; loop until the stored value already covers `Submitted`.
	}

	// `CompletedFrameEpoch` is the MAX over the slots: with K > 1 the slot that submitted LATER can finish
	// earlier (slot 1's fence may be waited before slot 0's), so the published point is a max-CAS, never a
	// store -- a plain store would let an older slot's completion move the value BACKWARDS.
	std::uint64_t Completed = CompletedFrameEpoch.load(std::memory_order_acquire);
	while (Completed < Submitted
		&& !CompletedFrameEpoch.compare_exchange_weak(Completed, Submitted,
			std::memory_order_acq_rel, std::memory_order_acquire))
	{
		// Same reload-and-retry contract as above.
	}
}

void FVulkanRHIModule::PublishAllEpochsComplete() noexcept
{
	// The device was waited idle, so EVERY submit issued so far has finished: `Current` is the honest
	// completion point and no slot has anything in flight any more.
	const std::uint64_t Current = CurrentFrameEpoch.load(std::memory_order_acquire);
	CompletedFrameEpoch.store(Current, std::memory_order_release);
	for (std::size_t Slot = 0; Slot < KMaxFramesInFlight; ++Slot)
	{
		SlotCompleteEpoch[Slot].store(SlotSubmittedEpoch[Slot].load(std::memory_order_acquire),
			std::memory_order_release);
	}
}

void FVulkanRHIModule::ResetFrameEpochs() noexcept
{
	CurrentFrameEpoch.store(0, std::memory_order_release);
	CompletedFrameEpoch.store(0, std::memory_order_release);
	for (std::size_t Slot = 0; Slot < KMaxFramesInFlight; ++Slot)
	{
		TimestampPhases[Slot].store(ETimestampPhase::Setup, std::memory_order_release);
		Admitted[Slot].store(false, std::memory_order_release);
		AcquisitionFailed[Slot].store(false, std::memory_order_release);
		QuarantineGraphics[Slot] = 0;
		QuarantineAsync[Slot] = 0;
		SlotSubmittedEpoch[Slot].store(0, std::memory_order_release);
		SlotCompleteEpoch[Slot].store(0, std::memory_order_release);
	}
}

// ── W2C.3: async compute (RHI thread only) ────────────────────────────────────────────────

bool FVulkanRHIModule::CreateAsyncComputeObjects()
{
	DestroyAsyncComputeObjects();

	if (!Context.IsInitialized() || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	// The dedicated command POOL lives in the command-list manager (it is a recording pool); this call
	// creates it for `Context::GetComputeFamily()`, i.e. the compute-only family when there is one.
	if (!CommandLists.InitializeAsync())
	{
		MAHO_LOG_ERROR("RHI", "the async-compute command pool could not be created");
		return false;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	// SIGNALLED at creation: the very first submit skips its "wait for the ring's previous user" step, and
	// a teardown on a device that never submitted has nothing to wait for.
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	for (std::size_t Index = 0; Index < KAsyncComputeFenceRing; ++Index)
	{
		if (vkCreateFence(Context.GetDevice(), &FenceInfo, nullptr, &AsyncFences[Index]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "async-compute fence {} creation failed", Index);
			AsyncFences[Index] = VK_NULL_HANDLE;
			DestroyAsyncComputeObjects();
			return false;
		}
		AsyncFenceEpochs[Index] = 0;
	}

	CurrentAsyncEpoch.store(0, std::memory_order_release);
	CompletedAsyncEpoch.store(0, std::memory_order_release);
	AsyncSubmitCount.store(0, std::memory_order_release);


	MAHO_LOG_INFO("RHI",
		"async compute ready: queue family {}{}, {} fence ring", Context.GetComputeFamily(),
		Context.HasDedicatedComputeQueue() ? " (DEDICATED, no graphics)" : " (fallback: main family)",
		KAsyncComputeFenceRing);
	return true;
}

void FVulkanRHIModule::DestroyAsyncComputeObjects()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		for (VkFence& Fence : AsyncFences)
		{
			if (Fence != VK_NULL_HANDLE)
			{
				vkDestroyFence(Device, Fence, nullptr);
			}
			Fence = VK_NULL_HANDLE;
		}
	}
	AsyncFenceEpochs.fill(0);
	CurrentAsyncEpoch.store(0, std::memory_order_release);
	CompletedAsyncEpoch.store(0, std::memory_order_release);


	// The recording pool dies with the device; the manager owns it and is shut down separately, but this
	// call keeps the "no async list outlives its pool" order explicit.
	CommandLists.ShutdownAsync();
}

bool FVulkanRHIModule::RecreateAsyncFenceSignalled(std::size_t Index)
{
	if (Index >= KAsyncComputeFenceRing || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}
	if (AsyncFences[Index] != VK_NULL_HANDLE)
	{
		vkDestroyFence(Context.GetDevice(), AsyncFences[Index], nullptr);
		AsyncFences[Index] = VK_NULL_HANDLE;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	return vkCreateFence(Context.GetDevice(), &FenceInfo, nullptr, &AsyncFences[Index]) == VK_SUCCESS;
}

bool FVulkanRHIModule::PollAsyncCompletionsOnServer() noexcept
{
	const VkDevice Device = Context.GetDevice();
	if (Device == VK_NULL_HANDLE || Context.HasFault()) return false;
	std::uint64_t Completed = CompletedAsyncEpoch.load(std::memory_order_acquire);
	const std::uint64_t Current = CurrentAsyncEpoch.load(std::memory_order_acquire);

	// CONTIGUOUS advance only: a later epoch finishing first must not make `IsAsyncComputeComplete` lie
	// about an earlier one. The ring guarantees that epochs are consumed in submission order.
	while (Completed < Current)
	{
		const std::uint64_t Next  = Completed + 1;
		const std::size_t   Index = static_cast<std::size_t>(Next % KAsyncComputeFenceRing);
		if (AsyncFenceEpochs[Index] != Next || AsyncFences[Index] == VK_NULL_HANDLE) return false;
		const auto Status = vkGetFenceStatus(Device, AsyncFences[Index]);
		if (Status == VK_NOT_READY) break;
		if (!Context.CheckResult(Status)) return false;
		++Completed;
	}

	if (Completed != CompletedAsyncEpoch.load(std::memory_order_relaxed))
	{
		CompletedAsyncEpoch.store(Completed, std::memory_order_release);
	}
	return true;
}

bool FVulkanRHIModule::IsAsyncComputeIdleOnServer() noexcept
{
	if (!PollAsyncCompletionsOnServer()) return false;
	return CompletedAsyncEpoch.load(std::memory_order_acquire)
		>= CurrentAsyncEpoch.load(std::memory_order_acquire);
}

bool FVulkanRHIModule::SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
	std::uint64_t& OutAsyncEpoch)
{
	OutAsyncEpoch = 0;

	if (!GetDeviceGeneration() || !Context.IsInitialized() || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	// The handle MUST be an async recording: a frame list belongs to a pool created for the GRAPHICS
	// family, and submitting it to a compute-only queue is a validation error (and undefined behaviour),
	// so the encoding is checked before anything is queued.
	VkCommandBuffer NativeCommandBuffer = VK_NULL_HANDLE;
	if (!CommandLists.ResolveAsync(CommandList, NativeCommandBuffer))
	{
		MAHO_LOG_ERROR("RHI",
			"SubmitAsyncCompute rejected command list {}/{}: it is not an async-compute recording (use "
			"AcquireAsyncComputeCommandList, whose pool belongs to the compute queue family)",
			CommandList.Index, CommandList.Generation);
		return false;
	}
	if (NativeCommandBuffer == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkQueue Queue = Context.GetComputeQueue();
	if (Queue == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI", "SubmitAsyncCompute has no compute queue on this device");
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	// Publish whatever already finished first: it keeps the ring bookkeeping tight and means a caller that
	// polls `IsAsyncComputeComplete` never has to wait for an unrelated submit to observe the truth.
	if (!PollAsyncCompletionsOnServer() || CurrentAsyncEpoch.load() == UINT64_MAX) return false;

	const std::uint64_t Epoch = CurrentAsyncEpoch.load(std::memory_order_acquire) + 1;
	const std::size_t   Index = static_cast<std::size_t>(Epoch % KAsyncComputeFenceRing);

	// Ring slot reuse: wait for the submission that used it `KAsyncComputeFenceRing` epochs ago. This is
	// the documented back-pressure, and it is also what makes the completed high-water mark contiguous:
	// after this wait every epoch <= Epoch - ring is provably finished.
	if (AsyncFences[Index] == VK_NULL_HANDLE) return false;
	if (AsyncFenceEpochs[Index] > CompletedAsyncEpoch.load(std::memory_order_acquire))
	{
		if (!Context.CheckResult(vkWaitForFences(Device, 1, &AsyncFences[Index], VK_TRUE, UINT64_MAX)))
			return false;
		// Preserve this completion BEFORE reassigning the fence; otherwise a full
		// ring could permanently lose the next contiguous epoch.
		CompletedAsyncEpoch.store(AsyncFenceEpochs[Index], std::memory_order_release);
	}
	if (!Context.CheckResult(vkResetFences(Device, 1, &AsyncFences[Index]))) return false;

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.waitSemaphoreCount   = 0;
	SubmitInfo.commandBufferCount   = 1;
	SubmitInfo.pCommandBuffers      = &NativeCommandBuffer;
	SubmitInfo.signalSemaphoreCount = 0;

	const VkResult Result = vkQueueSubmit(Queue, 1, &SubmitInfo, AsyncFences[Index]);
	if (!Context.CheckResult(Result))
	{
		MAHO_LOG_ERROR("RHI", "async-compute vkQueueSubmit failed: {}", static_cast<int>(Result));
		// The fence was reset and will never be signalled: recreate it signalled so the NEXT submit (and the
		// teardown) cannot wedge on work that was never queued.
		if (!Context.HasFault() && !RecreateAsyncFenceSignalled(Index)) Context.Invalidate();
		AsyncFenceEpochs[Index] = 0;
		return false;
	}

	AsyncFenceEpochs[Index] = Epoch;
	CurrentAsyncEpoch.store(Epoch, std::memory_order_release);
	AsyncSubmitCount.fetch_add(1, std::memory_order_relaxed);
	// The pool now owns a submitted buffer: it may not be reset until this epoch completes.

	OutAsyncEpoch   = Epoch;

	// Opportunistic publication (a very short dispatch is often already done here), never a wait.
	PollAsyncCompletionsOnServer();
	return true;
}

bool FVulkanRHIModule::SubmitAsyncCompute(FRHICommandListHandle CommandList,
	std::uint64_t& OutAsyncEpoch)
{
	OutAsyncEpoch = 0;
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}
	return Server.Invoke([this, CommandList, &OutAsyncEpoch]() -> bool
	{
		return SubmitAsyncComputeOnServer(CommandList, OutAsyncEpoch);
	});
}

bool FVulkanRHIModule::IsAsyncComputeComplete(std::uint64_t AsyncEpoch)
{
	// Epoch 0 is "nothing was ever submitted": trivially complete, exactly like `IsFrameEpochComplete(0)`.
	if (AsyncEpoch == 0)
	{
		return true;
	}
	if (AsyncEpoch > CurrentAsyncEpoch.load(std::memory_order_acquire))
	{
		return false; // never handed out by this device: not complete, and not an error either
	}
	if (AsyncEpoch <= CompletedAsyncEpoch.load(std::memory_order_acquire))
	{
		return true; // published fast path: no server round trip, safe from any thread
	}
	if (!Server.IsRunning())
	{
		return false;
	}

	// The fence may only be polled by the thread that owns the queue, so the answer is produced there.
	// That is why this is a poll (it has a side effect) rather than the lock-free read the frame epochs use.
	bool bComplete = false;
	Server.Invoke([this, AsyncEpoch, &bComplete]()
	{
		PollAsyncCompletionsOnServer();
		bComplete = AsyncEpoch <= CompletedAsyncEpoch.load(std::memory_order_acquire);
	});
	return bComplete;
}

IRHICommandList* FVulkanRHIModule::AcquireAsyncComputeCommandList(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return nullptr;
	}
	if (Slot >= FramesInFlight)
	{
		MAHO_LOG_ERROR("RHI", "AcquireAsyncComputeCommandList rejected slot {} (K = {})", Slot,
			FramesInFlight);
		return nullptr;
	}

	// Deliberately NOT marshalling a per-slot identity: the async bucket owns ONE pool (it is ringed by
	// its own fence ring, not by the frame ring), so `Slot` selects nothing beyond the range check. It
	// stays in the signature because it mirrors `AcquireCommandList` and lets a future per-slot async
	// ring arrive without an ABI change.
	return Server.Invoke([this]() -> IRHICommandList*
	{
		if (!Context.IsInitialized())
		{
			return nullptr;
		}
		// Recycle the pool ONLY when every async submission has finished; otherwise the bucket allocates a
		// fresh command buffer, which is what lets two async passes be recorded before either completes.
		if (!GetDeviceGeneration()) return nullptr;
		if (CommandLists.CanResetAsync() && IsAsyncComputeIdleOnServer())
		{
			if (!CommandLists.ResetAsyncPool()) return nullptr;
		}
		return Context.HasFault() ? nullptr : CommandLists.AcquireAsync();
	});
}

// ── W2C.3: the persistent pipeline cache (thin marshalling onto the RHI thread) ────────────

bool FVulkanRHIModule::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}
	return Server.Invoke([this, CacheBytes]() -> bool
	{
		return Resources.LoadPipelineCacheBytes(CacheBytes);
	});
}

bool FVulkanRHIModule::SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes)
{
	OutCacheBytes.clear();
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}
	return Server.Invoke([this, &OutCacheBytes]() -> bool
	{
		return Resources.SavePipelineCacheBytes(OutCacheBytes);
	});
}

void FVulkanRHIModule::GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats)
{
	OutStats = FRHIPipelineCacheStats{};
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this, &OutStats]()
	{
		Resources.GetPipelineCacheStats(OutStats);
	});
}

// ── F5: PSO key recording (thin marshalling, exactly like the cache block above) ───────────

void FVulkanRHIModule::BeginPSORecording()
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		MAHO_LOG_WARN("RHI", "BeginPSORecording ignored: the device is not initialized");
		return;
	}
	// Marshalled because it CLEARS the session key set, which the RHI thread owns.
	Server.Invoke([this]() { Resources.BeginPSORecording(); });
}

void FVulkanRHIModule::EndPSORecording()
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this]() { Resources.EndPSORecording(); });
}

bool FVulkanRHIModule::GetPSOKeySet(std::vector<FPSOKey>& OutKeys)
{
	OutKeys.clear();
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}
	return Server.Invoke([this, &OutKeys]() { return Resources.GetPSOKeySet(OutKeys); });
}

void FVulkanRHIModule::GetPSORecordingStats(FRHIPSORecordingStats& OutStats)
{
	OutStats = FRHIPSORecordingStats{};
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this, &OutStats]()
	{
		Resources.GetPSORecordingStats(OutStats);
	});
}

// ── F5r: PSO replay / prewarm (thin marshalling, exactly like the blocks above) ────────────
//
// Every entry point is marshalled onto the RHI thread for one reason: that is the only thread allowed to
// touch the `VkPipelineCache` (creation is externally synchronized) and the replay catalog it feeds. A
// disarmed pass costs the caller one call into a function that returns immediately — nothing allocates,
// nothing hashes, and no existing code path even learns this block exists.

std::uint32_t FVulkanRHIModule::RegisterPrewarmGraphicsPipelines(
	std::span<const FRHIGraphicsPipelineDesc> Descs)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		MAHO_LOG_WARN("RHI", "RegisterPrewarmGraphicsPipelines ignored: the device is not initialized");
		return 0;
	}
	// The span addresses CALLER storage, but `Invoke` blocks until the server is done with it, so the
	// pointer stays valid for the whole call and no copy of the descriptors is needed to cross the thread.
	return Server.Invoke([this, Descs]() -> std::uint32_t
	{
		return Resources.RegisterPrewarmGraphicsPipelines(Descs);
	});
}

std::uint32_t FVulkanRHIModule::RegisterPrewarmComputePipelines(
	std::span<const FRHIComputePipelineDesc> Descs)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		MAHO_LOG_WARN("RHI", "RegisterPrewarmComputePipelines ignored: the device is not initialized");
		return 0;
	}
	return Server.Invoke([this, Descs]() -> std::uint32_t
	{
		return Resources.RegisterPrewarmComputePipelines(Descs);
	});
}

bool FVulkanRHIModule::EnablePipelinePrewarm(const FRHIPipelinePrewarmConfig& Config)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		MAHO_LOG_WARN("RHI", "EnablePipelinePrewarm ignored: the device is not initialized");
		return false;
	}
	return Server.Invoke([this, Config]() -> bool
	{
		return Resources.EnablePipelinePrewarm(Config);
	});
}

void FVulkanRHIModule::DisablePipelinePrewarm()
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this]() { Resources.DisablePipelinePrewarm(); });
}

std::uint32_t FVulkanRHIModule::RunPipelinePrewarmBatch()
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return 0;
	}
	return Server.Invoke([this]() -> std::uint32_t
	{
		return Resources.RunPipelinePrewarmBatch();
	});
}

void FVulkanRHIModule::GetPipelinePrewarmStats(FRHIPipelinePrewarmStats& OutStats)
{
	OutStats = FRHIPipelinePrewarmStats{};
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this, &OutStats]() { Resources.GetPipelinePrewarmStats(OutStats); });
}

bool FVulkanRHIModule::GetPipelinePrewarmMissedKeys(std::vector<FPSOKey>& OutKeys)
{
	OutKeys.clear();
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}
	return Server.Invoke([this, &OutKeys]() { return Resources.GetPipelinePrewarmMissedKeys(OutKeys); });
}

void FVulkanRHIModule::ResetPipelinePrewarm()
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this]() { Resources.ResetPipelinePrewarm(); });
}

void FVulkanRHIModule::ShutdownOnServer()
{
	DeviceGeneration.store(0, std::memory_order_release);
	if (!Context.IsInitialized())
	{
		bInitialized.store(false, std::memory_order_release);
		ResetFrameEpochs();
		return;
	}

	if (Context.WaitDeviceIdle()) PublishAllEpochsComplete();

	// W2C.3: the async fences must be destroyed while the device is still alive, and BEFORE the command
	// pools their submissions used (the pool destroy is legal only once nothing references it).
	DestroyAsyncComputeObjects();

	CommandLists.Shutdown();
	Resources.Shutdown();
	Swapchain.Shutdown();
	DestroyFrameSyncObjects();
	Context.Shutdown();

	PublishSwapchainState();
	bInitialized.store(false, std::memory_order_release);
	ResetFrameEpochs();
}

void FVulkanRHIModule::ShutdownDevice()
{
	if (!Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this]() { ShutdownOnServer(); });
}

void FVulkanRHIModule::WaitIdle()
{
	if (!Server.IsRunning())
	{
		return;
	}
	Server.Invoke([this]()
	{
		if (!Context.WaitDeviceIdle()) return;
		// W0-1: the explicit-sync contract -- after `WaitIdle` EVERY submitted epoch is complete, so
		// `IsFrameEpochComplete(GetCurrentFrameEpoch())` is true for every caller that returns from here.
		PublishAllEpochsComplete();
		// W2C.3: the same contract for the async ring. `vkDeviceWaitIdle` covers every queue, so every
		// async submission is finished too -- publish it instead of waiting on eight fences one by one.
		PollAsyncCompletionsOnServer();
		CompletedAsyncEpoch.store(CurrentAsyncEpoch.load(std::memory_order_acquire),
			std::memory_order_release);
	});
}

bool FVulkanRHIModule::Resize(std::uint32_t Width, std::uint32_t Height)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}

	return Server.Invoke([this, Width, Height]() -> bool
	{
		if (!Context.IsInitialized())
		{
			return false;
		}
		if (bHeadless.load(std::memory_order_acquire))
		{
			MAHO_LOG_INFO("RHI", "Resize({}x{}) ignored in headless mode", Width, Height);
			return true;
		}

		// A `Resize` to the extent the swapchain ALREADY has is not a rebuild request: `WaitDeviceIdle` +
		// teardown/recreate would buy nothing. It matters during a drag, where the host forwards a size
		// whose rebuild the previous frame already performed.
		if (Width != 0 && Height != 0 && Swapchain.IsValid()
			&& Swapchain.GetExtent().width == Width && Swapchain.GetExtent().height == Height
			&& Swapchain.GetVSync() == ReadVSyncRequest())
		{
			bResizeRequested.store(false, std::memory_order_release);
			PendingWidth.store(0, std::memory_order_release);
			PendingHeight.store(0, std::memory_order_release);
			return true;
		}

		PendingWidth.store(Width, std::memory_order_release);
		PendingHeight.store(Height, std::memory_order_release);

		if (!Context.WaitDeviceIdle()) return false;
		const bool bOk = Swapchain.Recreate(Width, Height, ReadVSyncRequest());
		// A FAILED create is not final: the surface can go out of date between the capabilities query and
		// `vkCreateSwapchainKHR` (exactly what a live drag does). Keep the request armed so the next submit
		// retries with a freshly queried extent instead of leaving the window without a swapchain forever.
		bResizeRequested.store(!bOk, std::memory_order_release);
		PublishSwapchainState();
		return bOk;
	});
}

// ── Resource passthrough (serialised on the RHI thread) ────────────────────────────────────

FRHIBufferHandle FVulkanRHIModule::CreateBuffer(const FRHIBufferDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateBuffer(Desc); });
}

void FVulkanRHIModule::DestroyBuffer(FRHIBufferHandle Buffer)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}
	Server.Invoke([this, Buffer]() { (void)Resources.DestroyBuffer(Buffer); });
}

bool FVulkanRHIModule::UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data,
	std::uint64_t DstOffset)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}
	return Server.Invoke([this, Buffer, Data, DstOffset]()
	{
		return Resources.UploadBuffer(Buffer, Data, DstOffset);
	});
}

FRHITextureHandle FVulkanRHIModule::CreateTexture(const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateTexture(Desc); });
}

void FVulkanRHIModule::DestroyTexture(FRHITextureHandle Texture)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}
	Server.Invoke([this, Texture]() { (void)Resources.DestroyTexture(Texture); });
}

bool FVulkanRHIModule::UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData,
	const FRHITextureCopyRegion& Region, ERHITextureState FinalState)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}
	// Marshalled onto the RHI thread: the one-shot staging buffer, the copy and the fence wait all
	// belong to the thread that owns the queue, exactly like `UploadBuffer`.
	return Server.Invoke([this, Texture, PixelData, &Region, FinalState]()
	{
		return Resources.UploadTexture(Texture, PixelData, Region, FinalState);
	});
}

FRHIPipelineHandle FVulkanRHIModule::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateGraphicsPipeline(Desc); });
}

void FVulkanRHIModule::DestroyPipeline(FRHIPipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}
	Server.Invoke([this, Pipeline]() { (void)Resources.DestroyPipeline(Pipeline); });
}

bool FVulkanRHIModule::GenerateTextureMipmaps(FRHITextureHandle Texture,
	ERHITextureState CurrentState, ERHITextureState FinalState)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}
	// Marshalled onto the RHI thread for the same reason an upload is: the one-shot command buffer and
	// the shared upload fence are process-singular, so a mip chain recorded from any other thread would
	// race a frame submit.
	return Server.Invoke([this, Texture, CurrentState, FinalState]()
	{
		return Resources.GenerateTextureMipmaps(Texture, CurrentState, FinalState);
	});
}

std::uint32_t FVulkanRHIModule::RegisterBindlessTexture(FRHITextureHandle Texture,
	ERHISamplerType Sampler)
{
	if (!bInitialized.load(std::memory_order_acquire)
		|| !Context.Capabilities().bBindless)
	{
		return KInvalidBindlessIndex;
	}
	return Server.Invoke([this, Texture, Sampler]()
	{
		return Resources.RegisterBindlessTexture(Texture, Sampler);
	});
}

void FVulkanRHIModule::UnregisterBindlessTexture(std::uint32_t BindlessIndex)
{
	if (!bInitialized.load(std::memory_order_acquire)
		|| !Context.Capabilities().bBindless)
	{
		return;
	}
	Server.Invoke([this, BindlessIndex]()
	{
		Resources.UnregisterBindlessTexture(BindlessIndex);
	});
}

FRHIComputePipelineHandle FVulkanRHIModule::CreateComputePipeline(
	const FRHIComputePipelineDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateComputePipeline(Desc); });
}

void FVulkanRHIModule::DestroyComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}
	Server.Invoke([this, Pipeline]() { (void)Resources.DestroyComputePipeline(Pipeline); });
}

bool FVulkanRHIModule::ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
	std::uint64_t SrcOffset)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}
	// Marshalled onto the RHI thread for the same reason an upload is: the staging fallback owns the
	// shared one-shot command buffer and its fence, and only one thread may ever touch them.
	return Server.Invoke([this, Buffer, OutData, SrcOffset]()
	{
		return Resources.ReadbackBuffer(Buffer, OutData, SrcOffset);
	});
}

bool FVulkanRHIModule::ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}
	// Marshalled onto the RHI thread: the one-shot command buffer + fence and `vkDeviceWaitIdle` are
	// process-singular, so a capture recorded from any other thread would race a frame submit.
	return Server.Invoke([this, Texture, &OutWidth, &OutHeight, &OutRgba8, CurrentState]()
	{
		return Resources.ReadbackTexture(Texture, OutWidth, OutHeight, OutRgba8, CurrentState);
	});
}

// ── Frame protocol ─────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::PollFrameEpochs()
{
	if (!GetDeviceGeneration() || !Server.IsRunning()) return false;
	return Server.Invoke([this]()
	{
		if (!GetDeviceGeneration()) return false;
		for (std::size_t Slot = 0; Slot < InFlightFences.size(); ++Slot)
		{
			if (IsSlotComplete(Slot)) continue;
			if (!InFlightFences[Slot]) return false;
			const auto Result = vkGetFenceStatus(Context.GetDevice(), InFlightFences[Slot]);
			if (Result == VK_NOT_READY) continue;
			if (!Context.CheckResult(Result)) return false;
			PublishSlotCompletion(Slot);
		}
		return true;
	});
}

bool FVulkanRHIModule::BeginFrameSlot(std::size_t Slot)
{
	if (!GetDeviceGeneration() || !Server.IsRunning()) return false;
	return Server.Invoke([this, Slot]()
	{
		if (!GetDeviceGeneration() || Slot >= InFlightFences.size()) return false;
		Admitted[Slot].store(false, std::memory_order_release);
		const VkDevice Device = Context.GetDevice();
		if (!InFlightFences[Slot] || !Context.CheckResult(
				vkWaitForFences(Device, 1, &InFlightFences[Slot], VK_TRUE, UINT64_MAX))) return false;
		PublishSlotCompletion(Slot);

		if (Context.HasFault() || !CommandLists.BeginFrameSlot(Slot)
			|| !PresentCommandPools[Slot]
			|| !Context.CheckResult(vkResetCommandPool(Device, PresentCommandPools[Slot], 0))
			|| !PollAsyncCompletionsOnServer()) return false;

		// A failed command-pool reset must not consume the previous receipt.
		RetireTimestamps(Slot);
		if (Context.HasFault()) return false;
		Resources.SetActiveSlot(Slot);
		// A retry, or repeatedly admitting one slot, need not fence any other slot.
		// Rotate the deferred queues only when both queues passed the watermarks
		// taken at the previous promotion from pending into quarantine.
		if (QuarantineGraphics[Slot] <= GetCompletedFrameEpoch()
			&& QuarantineAsync[Slot] <= CompletedAsyncEpoch.load(std::memory_order_acquire))
		{
			Resources.FlushDeferredDeletes(Slot);
			QuarantineGraphics[Slot] = GetCurrentFrameEpoch();
			QuarantineAsync[Slot] = CurrentAsyncEpoch.load(std::memory_order_acquire);
		}
		AcquisitionFailed[Slot].store(false, std::memory_order_release);
		TimestampPhases[Slot].store(ETimestampPhase::Setup, std::memory_order_release);
		Admitted[Slot].store(true, std::memory_order_release);
		return true;
	});
}

IRHICommandList* FVulkanRHIModule::AcquireCommandList(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (!GetDeviceGeneration() || Slot >= FramesInFlight
		|| !Admitted[Slot].load(std::memory_order_acquire)) return nullptr;
	auto Expected = ETimestampPhase::Setup;
	if (TimestampPhases[Slot].load(std::memory_order_acquire) != ETimestampPhase::Recording
		&& !TimestampPhases[Slot].compare_exchange_strong(Expected, ETimestampPhase::Recording)
		&& Expected != ETimestampPhase::Recording)
	{
		AcquisitionFailed[Slot].store(true, std::memory_order_release);
		return nullptr;
	}
	auto* List = CommandLists.Acquire(Slot, ParallelWorkerSlot);
	if (!List) AcquisitionFailed[Slot].store(true, std::memory_order_release);
	return List;
}

bool FVulkanRHIModule::SubmitFrameAndPresent(std::size_t Slot,
	std::span<const FRHICommandListHandle> Lists, FRHITextureHandle Source,
	FRHIFrameReceipt* OutReceipt)
{
	FRHIFrameReceipt Receipt{};
	const bool bOk = GetDeviceGeneration() && Server.IsRunning()
		&& Server.Invoke([this, Slot, Lists, Source, &Receipt]()
		{
			const bool Ok = SubmitOnServer(Slot, Lists, Source, Receipt);
			// An accepted batch retains its queries even if a subsequent present fails.
			if (Receipt.Epoch && MaxTimestampQueries) TimestampSlots[Slot].Submitted = Receipt;
			return Ok;
		});
	if (OutReceipt) *OutReceipt = Receipt;
	return bOk;
}

bool FVulkanRHIModule::SubmitBatch(std::size_t Slot, const VkSubmitInfo& Info, FRHIFrameReceipt& Receipt)
{
	const auto Generation = GetDeviceGeneration();
	if (!Generation || GetCurrentFrameEpoch() == UINT64_MAX || !InFlightFences[Slot]) return false;
	if (!Context.CheckResult(vkResetFences(Context.GetDevice(), 1, &InFlightFences[Slot]))
		|| !Context.CheckResult(vkQueueSubmit(Context.GetGraphicsQueue(), 1, &Info, InFlightFences[Slot])))
	{
		// The previous slot fence was waited successfully at admission. No new
		// submission owns it. Never reuse an unsignalled or lost fence.
		if (!Context.HasFault() && !RecreateFenceSignalled(Slot)) Context.Invalidate();
		return false;
	}
	AdvanceSubmittedEpoch(Slot);
	Receipt.DeviceGeneration = Generation;
	Receipt.Slot = Slot;
	Receipt.Epoch = SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	return true;
}

void FVulkanRHIModule::AbandonAcquiredImage(std::size_t Slot)
{
	// The acquisition signal must be consumed even on a failed present recording.
	// An empty semaphore drain has no user work and no submission epoch. Retire the
	// entire swapchain (including the acquired image) before the next acquisition.
	bResizeRequested.store(true, std::memory_order_release);
	if (Context.HasFault()) return;
	const VkPipelineStageFlags Stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo Drain{};
	Drain.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	Drain.waitSemaphoreCount = 1;
	Drain.pWaitSemaphores = &ImageAvailableSemaphores[Slot];
	Drain.pWaitDstStageMask = &Stage;
	if (!Context.CheckResult(vkQueueSubmit(Context.GetGraphicsQueue(), 1, &Drain, VK_NULL_HANDLE))
		|| !Context.WaitDeviceIdle())
	{
		Context.Invalidate();
		return;
	}
	(void)Swapchain.Recreate(0, 0, ReadVSyncRequest());
	PublishSwapchainState();
}

bool FVulkanRHIModule::RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
	const FVulkanTexture& PresentTexture)
{
	if (Slot >= PresentCommandBuffers.size() || !PresentCommandBuffers[Slot]
		|| !Swapchain.GetImage(ImageIndex)) return false;
	const VkCommandBuffer CommandBuffer = PresentCommandBuffers[Slot];

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!Context.CheckResult(vkBeginCommandBuffer(CommandBuffer, &BeginInfo)))
	{
		MAHO_LOG_ERROR("RHI", "present command buffer begin failed");
		return false;
	}

	const VkImage SwapchainImage = Swapchain.GetImage(ImageIndex);
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::TransferDst);

		VkImageBlit Blit{};
		Blit.srcSubresource = VkImageSubresourceLayers{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		Blit.srcOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.srcOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(PresentTexture.Width),
			static_cast<std::int32_t>(PresentTexture.Height), 1 };
		Blit.dstSubresource = VkImageSubresourceLayers{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		Blit.dstOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.dstOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(Swapchain.GetExtent().width),
			static_cast<std::int32_t>(Swapchain.GetExtent().height), 1 };

		vkCmdBlitImage(CommandBuffer, PresentTexture.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			SwapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit, VK_FILTER_LINEAR);

		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::TransferDst, ERHITextureState::Present);
	}
	return Context.CheckResult(vkEndCommandBuffer(CommandBuffer));
}

bool FVulkanRHIModule::SubmitOnServer(std::size_t Slot,
	std::span<const FRHICommandListHandle> CommandListHandles, FRHITextureHandle PresentSrcTexture,
	FRHIFrameReceipt& Receipt)
{
	if (!GetDeviceGeneration() || Slot >= InFlightFences.size()
		|| !Admitted[Slot].exchange(false, std::memory_order_acq_rel)
		|| AcquisitionFailed[Slot].load(std::memory_order_acquire)
		|| CommandLists.AcquiredCount(Slot) != CommandListHandles.size())
	{
		return false;
	}

	auto& Writes = TimestampSlots[Slot].Writes;
	Writes.HighWater = 0;
	std::fill(Writes.States.begin(), Writes.States.end(), ETimestampState::Untouched);
	std::vector<VkCommandBuffer> CommandBuffers;
	CommandBuffers.reserve(CommandListHandles.size() + 1);
	std::unordered_set<std::uint32_t> Seen;
	Seen.reserve(CommandListHandles.size());
	for (const FRHICommandListHandle Handle : CommandListHandles)
	{
		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (!Seen.insert(Handle.Index).second || !CommandLists.Resolve(Handle, Slot, CommandBuffer, Writes))
		{
			MAHO_LOG_ERROR("RHI",
				"SubmitFrameAndPresent rejected an invalid or duplicate command list (index={} gen={}) slot={} "
				"currentGeneration={} encodedSlot={} encodedWorker={}",
				Handle.Index, Handle.Generation, Slot,
				CommandLists.GetSlotGeneration(Slot), (Handle.Index >> 24) & 0xFFu,
				(Handle.Index >> 12) & 0xFFFu);
			return false;
		}
		CommandBuffers.push_back(CommandBuffer);
	}

	const bool bPresent  = PresentSrcTexture.IsValid() && !bHeadless.load(std::memory_order_acquire);
	FVulkanTexture PresentTexture;
	if (bPresent && (!Resources.GetTexture(PresentSrcTexture, PresentTexture)
		|| !HasFlag(PresentTexture.Usage, ERHITextureUsage::TransferSrc)
		|| PresentTexture.Aspect != VK_IMAGE_ASPECT_COLOR_BIT)) return false;

	const auto WithoutPresent = [&](ERHIPresentStatus Status)
	{
		Receipt.PresentStatus = Status;
		VkSubmitInfo Info{};
		Info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		Info.commandBufferCount = static_cast<std::uint32_t>(CommandBuffers.size());
		Info.pCommandBuffers = CommandBuffers.data();
		return SubmitBatch(Slot, Info, Receipt) && Status != ERHIPresentStatus::Failed;
	};
	if (!bPresent) return WithoutPresent(ERHIPresentStatus::NotRequested);
	const int VSync = ReadVSyncRequest();

	// The window's client area as the Platform last published it — the ground truth every swapchain has to
	// match. During a live drag this changes on nearly every submit; after a drag it settles. Two different
	// situations, and the difference decides who rebuilds:
	//   - the window MOVED since the last submit: the host loop forwards it once per frame, so rebuilding
	//     here as well would double the `vkDeviceWaitIdle` cost of every dragged frame;
	//   - the window has NOT moved but the swapchain still disagrees (a dropped WM_SIZE, a 0x0 minimize
	//     without a forwarded event, a driver-side OUT_OF_DATE, an app that never forwards at all): nobody
	//     else is going to fix it, so the RHI self-heals with ONE rebuild.
	const FRHIExtent2D Window          = QueryWindowExtent();
	const bool bWindowMatchesSwapchain = Window.Width == Swapchain.GetExtent().width
		&& Window.Height == Swapchain.GetExtent().height;
	const bool bWindowStableSinceLastSubmit = Window.Width == LastSubmitWindowExtent.Width
		&& Window.Height == LastSubmitWindowExtent.Height;
	LastSubmitWindowExtent = Window;

	const bool bSwapchainStale = bPresent && !bWindowMatchesSwapchain
		&& (bWindowStableSinceLastSubmit || !Swapchain.IsValid());

	// Hot `r.VSync` switch / pending Resize / a stale swapchain: rebuild before anything is acquired.
	if (bPresent
		&& (bResizeRequested.load(std::memory_order_acquire) || VSync != Swapchain.GetVSync()
			|| bSwapchainStale))
	{
		if (!Context.WaitDeviceIdle()) return false;
		std::uint32_t RequestedWidth  = PendingWidth.exchange(0);
		std::uint32_t RequestedHeight = PendingHeight.exchange(0);
		if (RequestedWidth == 0 || RequestedHeight == 0)
		{
			// No explicit request (a vsync switch, or the stale-swapchain self-heal): the window's live
			// client area is the size that has to win — including 0x0, which releases the swapchain.
			RequestedWidth  = Window.Width;
			RequestedHeight = Window.Height;
		}
		const bool bRebuilt = Swapchain.Recreate(RequestedWidth, RequestedHeight, VSync);
		// Same retry contract as `Resize`: a transient `VK_ERROR_OUT_OF_DATE_KHR` from a drag in progress
		// must not leave the process without a swapchain for the rest of the run.
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
	}

	if (!Swapchain.IsValid())
	{
		return WithoutPresent(Swapchain.IsMinimized() ? ERHIPresentStatus::Skipped : ERHIPresentStatus::Failed);
	}

	const VkQueue  Queue  = Context.GetGraphicsQueue();

	std::uint32_t  ImageIndex    = 0;
	const VkResult AcquireResult = Swapchain.Acquire(ImageAvailableSemaphores[Slot], ImageIndex);

	if (AcquireResult == VK_ERROR_OUT_OF_DATE_KHR)
	{
		// A FAILED acquire does NOT signal the semaphore, so a fence-only submit is safe here.
		if (!Context.WaitDeviceIdle()) return false;
		// Re-query: this is exactly the case where the window changed between the rebuild above and the
		// acquire, so the earlier `Window` snapshot is already stale.
		const FRHIExtent2D LiveWindow = QueryWindowExtent();
		LastSubmitWindowExtent        = LiveWindow;
		const bool bRebuilt = Swapchain.Recreate(LiveWindow.Width, LiveWindow.Height, VSync);
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
		return WithoutPresent(ERHIPresentStatus::OutOfDate);
	}
	if (AcquireResult != VK_SUCCESS && AcquireResult != VK_SUBOPTIMAL_KHR)
	{
		MAHO_LOG_ERROR("RHI", "vkAcquireNextImageKHR failed: {}", static_cast<int>(AcquireResult));
		bResizeRequested.store(true, std::memory_order_release);
		(void)Context.CheckResult(AcquireResult);
		return WithoutPresent(ERHIPresentStatus::Failed);
	}
	if (AcquireResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}

	// Swapchain image + present blit always travel in the SAME submit as the caller's command lists.
	if (!Swapchain.GetRenderFinishedSemaphore(ImageIndex)
		|| !RecordPresentBlit(Slot, ImageIndex, PresentTexture))
	{
		Receipt.PresentStatus = ERHIPresentStatus::Failed;
		AbandonAcquiredImage(Slot);
		return false;
	}
	CommandBuffers.push_back(PresentCommandBuffers[Slot]);

	const VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		| VK_PIPELINE_STAGE_TRANSFER_BIT;

	VkSemaphore WaitSemaphore = ImageAvailableSemaphores[Slot];
	VkSemaphore SignalSemaphore = Swapchain.GetRenderFinishedSemaphore(ImageIndex);

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.waitSemaphoreCount   = 1;
	SubmitInfo.pWaitSemaphores      = &WaitSemaphore;
	SubmitInfo.pWaitDstStageMask    = &WaitStage;
	SubmitInfo.commandBufferCount   = static_cast<std::uint32_t>(CommandBuffers.size());
	SubmitInfo.pCommandBuffers      = CommandBuffers.data();
	SubmitInfo.signalSemaphoreCount = 1;
	SubmitInfo.pSignalSemaphores    = &SignalSemaphore;

	if (!SubmitBatch(Slot, SubmitInfo, Receipt))
	{
		Receipt.PresentStatus = ERHIPresentStatus::Failed;
		AbandonAcquiredImage(Slot);
		return false;
	}
	const VkResult PresentResult = Swapchain.Present(Queue, ImageIndex);
	if (PresentResult != VK_SUCCESS) bResizeRequested.store(true, std::memory_order_release);
	if (PresentResult == VK_ERROR_OUT_OF_DATE_KHR) Receipt.PresentStatus = ERHIPresentStatus::OutOfDate;
	else if (PresentResult == VK_SUBOPTIMAL_KHR) Receipt.PresentStatus = ERHIPresentStatus::Suboptimal;
	else if (!Context.CheckResult(PresentResult))
	{
		Receipt.PresentStatus = ERHIPresentStatus::Failed;
		MAHO_LOG_ERROR("RHI", "vkQueuePresentKHR failed: {}", static_cast<int>(PresentResult));
		return false;
	}
	else Receipt.PresentStatus = ERHIPresentStatus::Presented;
	return true;
}

// ── Published read-only state ───────────────────────────────────────────────────────────

void FVulkanRHIModule::PublishSwapchainState()
{
	if (bHeadless.load(std::memory_order_acquire) || !Swapchain.IsValid())
	{
		CachedSwapchainFormat.store(static_cast<int>(ERHIFormat::Unknown), std::memory_order_release);
		CachedSwapchainWidth.store(0, std::memory_order_release);
		CachedSwapchainHeight.store(0, std::memory_order_release);
		return;
	}

	CachedSwapchainFormat.store(static_cast<int>(FromVkFormat(Swapchain.GetFormat())),
		std::memory_order_release);
	CachedSwapchainWidth.store(Swapchain.GetExtent().width, std::memory_order_release);
	CachedSwapchainHeight.store(Swapchain.GetExtent().height, std::memory_order_release);
}

ERHIFormat FVulkanRHIModule::GetSwapchainFormat() const noexcept
{
	return static_cast<ERHIFormat>(CachedSwapchainFormat.load(std::memory_order_acquire));
}

FRHIExtent2D FVulkanRHIModule::GetSwapchainExtent() const noexcept
{
	return FRHIExtent2D{
		CachedSwapchainWidth.load(std::memory_order_acquire),
		CachedSwapchainHeight.load(std::memory_order_acquire),
	};
}

FRHINativeVulkanHandles FVulkanRHIModule::GetNativeVulkanHandles() const noexcept
{
	FRHINativeVulkanHandles Handles{};
	Handles.Instance                 = static_cast<void*>(Context.GetInstance());
	Handles.PhysicalDevice           = static_cast<void*>(Context.GetPhysicalDevice());
	Handles.Device                   = static_cast<void*>(Context.GetDevice());
	Handles.GraphicsQueue            = static_cast<void*>(Context.GetGraphicsQueue());
	Handles.GraphicsQueueFamilyIndex = Context.GetGraphicsFamily();
	Handles.ApiVersion               = Context.GetApiVersion();
	return Handles;
}

} // namespace

} // namespace Maho::RHI

static constexpr const char* KRHIDependencies[] = { "Platform", "Config", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RHI::FVulkanRHIModule, "RHI", KRHIDependencies)
