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
#include "VulkanRenderPassCache.h"
#include "VulkanResources.h"
#include "VulkanSwapchain.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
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
	if (EqualsIgnoreCase(Text, "Mobile"))
	{
		return ERHIFeatureLevel::Mobile;
	}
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

class FVulkanRHIModule final : public IModule, public IRHI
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

	// ── IRHI frame execution ─────────────────────────────────────────────────────────────

	void BeginFrameSlot(std::size_t Slot) override;
	IRHICommandList* AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot) override;
	bool SubmitFrameAndPresent(std::size_t Slot, std::span<const FRHICommandListHandle> CommandLists,
		FRHITextureHandle PresentSrcTexture) override;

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
	[[nodiscard]] FRHINativeVulkanHandles GetNativeVulkanHandles() const noexcept override;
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
		std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture);
	[[nodiscard]] bool SubmitWithoutPresent(std::size_t Slot,
		const std::vector<VkCommandBuffer>& CommandBuffers);
	void               RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
		FRHITextureHandle PresentSrcTexture);

	/// @brief Creates one `VkQueryPool(TIMESTAMP)` per ring slot (only when the queue family can write
	///        timestamps at all) and hands them to the command-list manager.
	[[nodiscard]] bool CreateTimestampQueryPools();
	void               DestroyTimestampQueryPools();
	/// @brief `vkGetQueryPoolResults` on slot `Slot`'s pool, AFTER its fence was waited (CPU only).
	/// @param UsedQueries How many queries the previous round actually wrote (`0` = nothing to read).
	void               CaptureTimestamps(std::size_t Slot, std::uint32_t UsedQueries);

	[[nodiscard]] ERHIFeatureLevel ResolveRequestedFeatureLevel() const;
	[[nodiscard]] bool             ReadValidationRequest() const;
	[[nodiscard]] int              ReadVSyncRequest() const;
	[[nodiscard]] FRHIExtent2D     QueryWindowExtent() const;
	void                           PublishSwapchainState();

	FThreadedServer           Server{ "RHI" };
	FVulkanContext            Context;
	FVulkanRenderPassCache    RenderPassCache;
	FVulkanResourceManager    Resources;
	FVulkanCommandListManager CommandLists;
	FVulkanSwapchain          Swapchain;

	std::size_t       FramesInFlight = 0;
	std::size_t       WorkerSlots    = 0;
	std::atomic<bool> bInitialized{ false };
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

	/// @brief Per ring slot `VkQueryPool(VK_QUERY_TYPE_TIMESTAMP)` (`VK_NULL_HANDLE` when unsupported).
	std::vector<VkQueryPool> TimestampQueryPools;

	/// @brief Per ring slot, the ticks captured from the slot's PREVIOUS round (`BeginFrameSlot` fills it).
	mutable std::mutex                      TimestampMutex;
	std::vector<std::vector<std::uint64_t>> SlotTimestampTicks;

	/// @brief `VkPhysicalDeviceLimits::timestampPeriod` (`0.0` when timestamps are unusable here).
	double        TimestampPeriodNs = 0.0;
	std::uint32_t MaxTimestampQueries = 0;

	/// @brief Per slot: the highest query index written since the last capture, plus one.
	///
	/// Recording is parallel (one command list per worker) while the capture is serial, so the counter
	/// is a max-CAS atomic. Its whole job is to narrow `vkGetQueryPoolResults` to the queries this slot
	/// has actually written AND reset — asking for an untouched query is a validation error
	/// (`VUID-vkGetQueryPoolResults-None-09401`), not a harmless read of zeros.
	std::unique_ptr<std::atomic<std::uint32_t>[]> SlotQueryHighWater;

	/// @brief Pointer view of the same array, for the command-list manager.
	std::vector<std::atomic<std::uint32_t>*>       SlotQueryHighWaterView;
};

// ── Module lifecycle ───────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Startup(FModuleContext& ModuleContext)
{
	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		(void)CVars->RegisterInt(KVSyncCVar, 1,
			"0 = mailbox/immediate present (no vsync), 1 = FIFO vsync.", ECVarFlags::Shipping);
		(void)CVars->RegisterString(KFeatureLevelCVar, "HighEnd",
			"Highest allowed RHI feature level: Mobile | Desktop | HighEnd.",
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

	MAHO_LOG_INFO("RHI", "anonymous RHI plugin ready (dedicated 'RHI' submission thread)");
	return true;
}

void FVulkanRHIModule::Shutdown(FModuleContext& ModuleContext)
{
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
		return true;
	}
	if (!Server.IsRunning())
	{
		MAHO_LOG_ERROR("RHI", "InitializeForPlatform called before the RHI server started");
		return false;
	}
	if (InFramesInFlight == 0 || InFramesInFlight > KMaxFramesInFlight)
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
		return true;
	}

	FramesInFlight = InFramesInFlight;
	WorkerSlots    = (std::max)(std::size_t{ 1 }, ParallelWorkerSlots);
	bHeadless.store(bHeadlessMode, std::memory_order_release);

	if (!Context.Initialize(bHeadlessMode, RequestedLevel, bEnableValidation, NativeInstance,
			NativeWindow, FramesInFlight))
	{
		return false;
	}

	RenderPassCache.Initialize(Context.GetDevice());
	Resources.Initialize(Context, RenderPassCache, FramesInFlight);
	CommandLists.Initialize(Context, Resources, RenderPassCache, FramesInFlight, WorkerSlots);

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
		// Profiling is an OPTIONAL capability: a device whose graphics queue family reports
		// `timestampValidBits == 0` still renders, it just cannot be profiled.
		MAHO_LOG_WARN("RHI", "GPU timestamps are unavailable on this device; per-pass profiling is off");
	}

	PublishSwapchainState();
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
	if (!(Properties.limits.timestampPeriod > 0.0f))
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
	if (GraphicsFamily >= Families.size() || Families[GraphicsFamily].timestampValidBits == 0)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	VkQueryPoolCreateInfo PoolInfo{};
	PoolInfo.sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	PoolInfo.queryType  = VK_QUERY_TYPE_TIMESTAMP;
	PoolInfo.queryCount = KMaxTimestampQueriesPerSlot;

	TimestampQueryPools.assign(FramesInFlight, VK_NULL_HANDLE);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		if (vkCreateQueryPool(Device, &PoolInfo, nullptr, &TimestampQueryPools[Slot]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "timestamp query pool creation failed for slot {}", Slot);
			DestroyTimestampQueryPools();
			return false;
		}
	}

	{
		const std::lock_guard Lock(TimestampMutex);
		SlotTimestampTicks.assign(FramesInFlight,
			std::vector<std::uint64_t>(KMaxTimestampQueriesPerSlot, 0));
	}

	// Per-slot "highest query written" counters: recording is parallel, so they are atomics, and the
	// command-list buckets of one slot share the same counter object.
	SlotQueryHighWater     = std::make_unique<std::atomic<std::uint32_t>[]>(FramesInFlight);
	SlotQueryHighWaterView.assign(FramesInFlight, nullptr);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		SlotQueryHighWater[Slot].store(0, std::memory_order_relaxed);
		SlotQueryHighWaterView[Slot] = &SlotQueryHighWater[Slot];
	}

	// The recording side reaches its slot's pool through the per-(slot, worker) bucket it already owns.
	CommandLists.SetTimestampPools(std::span<const VkQueryPool>(TimestampQueryPools));
	CommandLists.SetTimestampHighWater(std::span<std::atomic<std::uint32_t>*>(SlotQueryHighWaterView));

	TimestampPeriodNs   = static_cast<double>(Properties.limits.timestampPeriod);
	MaxTimestampQueries = KMaxTimestampQueriesPerSlot;

	MAHO_LOG_INFO("RHI", "GPU timestamps ready: {} queries x {} slots, {} ns/tick", MaxTimestampQueries,
		FramesInFlight, TimestampPeriodNs);
	return true;
}

void FVulkanRHIModule::DestroyTimestampQueryPools()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		for (VkQueryPool& Pool : TimestampQueryPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyQueryPool(Device, Pool, nullptr);
			}
			Pool = VK_NULL_HANDLE;
		}
	}
	TimestampQueryPools.clear();
	SlotQueryHighWater.reset();
	SlotQueryHighWaterView.clear();

	const std::lock_guard Lock(TimestampMutex);
	SlotTimestampTicks.clear();
	TimestampPeriodNs   = 0.0;
	MaxTimestampQueries = 0;
}

void FVulkanRHIModule::CaptureTimestamps(std::size_t Slot, std::uint32_t UsedQueries)
{
	if (Slot >= TimestampQueryPools.size() || TimestampQueryPools[Slot] == VK_NULL_HANDLE
		|| MaxTimestampQueries == 0)
	{
		return;
	}

	// Nothing was written on this slot's previous round: publishing zeros is the honest answer, and it
	// keeps `vkGetQueryPoolResults` away from queries that were never reset (a validation error).
	if (UsedQueries == 0)
	{
		const std::lock_guard Lock(TimestampMutex);
		std::vector<std::uint64_t>& Ticks = SlotTimestampTicks[Slot];
		Ticks.assign(MaxTimestampQueries, 0);
		return;
	}

	const std::uint32_t QueryCount = (std::min)(UsedQueries, MaxTimestampQueries);

	// `value, availability` per query: the availability word is what makes a partially used pool safe —
	// a query reset but never written (a frame with fewer passes than the budget) reports unavailable
	// and is stored as 0 instead of the driver's leftover garbage.
	std::vector<std::uint64_t> Raw(static_cast<std::size_t>(QueryCount) * 2, 0);
	const VkResult Result = vkGetQueryPoolResults(Context.GetDevice(), TimestampQueryPools[Slot], 0,
		QueryCount, Raw.size() * sizeof(std::uint64_t), Raw.data(), 2 * sizeof(std::uint64_t),
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);

	if (Result != VK_SUCCESS && Result != VK_NOT_READY)
	{
		return; // a lost device / unused pool: keep the previous snapshot rather than publish garbage
	}

	const std::lock_guard Lock(TimestampMutex);
	std::vector<std::uint64_t>& Ticks = SlotTimestampTicks[Slot];
	if (Ticks.size() != MaxTimestampQueries)
	{
		Ticks.assign(MaxTimestampQueries, 0);
	}
	for (std::uint32_t Query = 0; Query < MaxTimestampQueries; ++Query)
	{
		// Queries beyond the written range keep a 0, so a pass pair that was not recorded is skipped by
		// the RDG's `end > start` test instead of being reported as a bogus duration.
		Ticks[Query] = (Query < QueryCount && Raw[Query * 2 + 1] != 0) ? Raw[Query * 2] : 0;
	}
}

std::uint32_t FVulkanRHIModule::ReadFrameTimestamps(std::size_t Slot,
	std::span<std::uint64_t> OutTicks) const
{
	if (OutTicks.empty())
	{
		return 0;
	}

	const std::lock_guard Lock(TimestampMutex);
	if (Slot >= SlotTimestampTicks.size())
	{
		return 0;
	}

	const std::vector<std::uint64_t>& Ticks = SlotTimestampTicks[Slot];
	const std::size_t Count = (std::min)(OutTicks.size(), Ticks.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutTicks[Index] = Ticks[Index];
	}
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

void FVulkanRHIModule::ShutdownOnServer()
{
	if (!Context.IsInitialized())
	{
		bInitialized.store(false, std::memory_order_release);
		return;
	}

	Context.WaitDeviceIdle();

	CommandLists.Shutdown();
	// Framebuffers must go before the image views they reference, and the swapchain before the device.
	RenderPassCache.Shutdown();
	Resources.Shutdown();
	Swapchain.Shutdown();
	DestroyFrameSyncObjects();
	Context.Shutdown();

	PublishSwapchainState();
	bInitialized.store(false, std::memory_order_release);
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
	Server.Invoke([this]() { Context.WaitDeviceIdle(); });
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

		Context.WaitDeviceIdle();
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
		|| Context.Capabilities().FeatureLevel == ERHIFeatureLevel::Mobile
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
		|| Context.Capabilities().FeatureLevel == ERHIFeatureLevel::Mobile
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

void FVulkanRHIModule::BeginFrameSlot(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}

	Server.Invoke([this, Slot]()
	{
		if (!Context.IsInitialized() || Slot >= InFlightFences.size())
		{
			return;
		}

		const VkDevice Device = Context.GetDevice();
		if (InFlightFences[Slot] != VK_NULL_HANDLE)
		{
			(void)vkWaitForFences(Device, 1, &InFlightFences[Slot], VK_TRUE, UINT64_MAX);
		}

		// The fence above IS the completion guarantee for this slot's previous submission, so the
		// timestamps that submission wrote are readable RIGHT NOW — with no `vkDeviceWaitIdle` and no
		// extra stall. This is the whole "async profiling" contract: read the previous round here, let
		// the frame's first command list reset the pool, and never block on a query mid-frame.
		const std::uint32_t UsedQueries =
			(SlotQueryHighWater != nullptr && Slot < FramesInFlight)
			? SlotQueryHighWater[Slot].exchange(0, std::memory_order_acq_rel)
			: 0u;
		CaptureTimestamps(Slot, UsedQueries);

		Resources.SetActiveSlot(Slot);
		Resources.FlushDeferredDeletes(Slot);
		CommandLists.BeginFrameSlot(Slot);

		if (Slot < PresentCommandPools.size() && PresentCommandPools[Slot] != VK_NULL_HANDLE)
		{
			(void)vkResetCommandPool(Device, PresentCommandPools[Slot], 0);
		}
	});
}

IRHICommandList* FVulkanRHIModule::AcquireCommandList(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return nullptr;
	}
	// Deliberately NOT marshalled: this is the lock-free parallel recording path.
	return CommandLists.Acquire(Slot, ParallelWorkerSlot);
}

bool FVulkanRHIModule::SubmitFrameAndPresent(std::size_t Slot,
	std::span<const FRHICommandListHandle> CommandListsToSubmit, FRHITextureHandle PresentSrcTexture)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return false;
	}

	return Server.Invoke([this, Slot, CommandListsToSubmit, PresentSrcTexture]() -> bool
	{
		return SubmitOnServer(Slot, CommandListsToSubmit, PresentSrcTexture);
	});
}

bool FVulkanRHIModule::SubmitWithoutPresent(std::size_t Slot,
	const std::vector<VkCommandBuffer>& CommandBuffers)
{
	if (Slot >= InFlightFences.size() || InFlightFences[Slot] == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.waitSemaphoreCount   = 0;
	SubmitInfo.commandBufferCount   = static_cast<std::uint32_t>(CommandBuffers.size());
	SubmitInfo.pCommandBuffers      = CommandBuffers.empty() ? nullptr : CommandBuffers.data();
	SubmitInfo.signalSemaphoreCount = 0;

	// Fence reset happens here, immediately before the submit that signals it.
	(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
	const VkResult Result = vkQueueSubmit(Context.GetGraphicsQueue(), 1, &SubmitInfo,
		InFlightFences[Slot]);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "headless/off-screen vkQueueSubmit failed: {}",
			static_cast<int>(Result));
		(void)RecreateFenceSignalled(Slot);
		return false;
	}
	return true;
}

void FVulkanRHIModule::RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
	FRHITextureHandle PresentSrcTexture)
{
	if (Slot >= PresentCommandBuffers.size() || PresentCommandBuffers[Slot] == VK_NULL_HANDLE)
	{
		return;
	}

	const VkCommandBuffer CommandBuffer = PresentCommandBuffers[Slot];
	const bool            bUseSync2     = Context.Capabilities().bSynchronization2;

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "present command buffer begin failed");
		return;
	}

	const VkImage SwapchainImage = Swapchain.GetImage(ImageIndex);
	FVulkanTexture PresentTexture;
	const bool     bBlit = PresentSrcTexture.IsValid()
		&& Resources.GetTexture(PresentSrcTexture, PresentTexture)
		&& PresentTexture.Width > 0 && PresentTexture.Height > 0;

	if (bBlit)
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::TransferDst, bUseSync2);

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
			ERHITextureState::TransferDst, ERHITextureState::Present, bUseSync2);
	}
	else
	{
		// No usable source texture: still hand the image over to the presentation engine legally.
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::Present, bUseSync2);
	}

	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "present command buffer end failed");
	}
}

bool FVulkanRHIModule::SubmitOnServer(std::size_t Slot,
	std::span<const FRHICommandListHandle> CommandListHandles, FRHITextureHandle PresentSrcTexture)
{
	if (!Context.IsInitialized() || Slot >= InFlightFences.size())
	{
		return false;
	}

	std::vector<VkCommandBuffer> CommandBuffers;
	CommandBuffers.reserve(CommandListHandles.size() + 1);
	for (const FRHICommandListHandle Handle : CommandListHandles)
	{
		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (!CommandLists.Resolve(Handle, Slot, CommandBuffer))
		{
			MAHO_LOG_ERROR("RHI",
				"SubmitFrameAndPresent rejected a stale command list (index={} gen={}) slot={} "
				"currentGeneration={} encodedSlot={} encodedWorker={}",
				Handle.Index, Handle.Generation, Slot,
				CommandLists.GetSlotGeneration(Slot), (Handle.Index >> 24) & 0xFFu,
				(Handle.Index >> 12) & 0xFFFu);
			return false;
		}
		CommandBuffers.push_back(CommandBuffer);
	}

	const bool bPresent  = PresentSrcTexture.IsValid() && !bHeadless.load(std::memory_order_acquire);
	const int  VSync     = ReadVSyncRequest();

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
		Context.WaitDeviceIdle();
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

	if (!bPresent || !Swapchain.IsValid())
	{
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}

	const VkDevice Device = Context.GetDevice();
	const VkQueue  Queue  = Context.GetGraphicsQueue();

	std::uint32_t  ImageIndex    = 0;
	const VkResult AcquireResult = Swapchain.Acquire(ImageAvailableSemaphores[Slot], ImageIndex);

	if (AcquireResult == VK_ERROR_OUT_OF_DATE_KHR)
	{
		// A FAILED acquire does NOT signal the semaphore, so a fence-only submit is safe here.
		Context.WaitDeviceIdle();
		// Re-query: this is exactly the case where the window changed between the rebuild above and the
		// acquire, so the earlier `Window` snapshot is already stale.
		const FRHIExtent2D LiveWindow = QueryWindowExtent();
		LastSubmitWindowExtent        = LiveWindow;
		const bool bRebuilt = Swapchain.Recreate(LiveWindow.Width, LiveWindow.Height, VSync);
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (AcquireResult != VK_SUCCESS && AcquireResult != VK_SUBOPTIMAL_KHR)
	{
		MAHO_LOG_ERROR("RHI", "vkAcquireNextImageKHR failed: {}", static_cast<int>(AcquireResult));
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (AcquireResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}

	// Swapchain image + present blit always travel in the SAME submit as the caller's command lists.
	RecordPresentBlit(Slot, ImageIndex, PresentSrcTexture);
	if (Slot < PresentCommandBuffers.size() && PresentCommandBuffers[Slot] != VK_NULL_HANDLE)
	{
		CommandBuffers.push_back(PresentCommandBuffers[Slot]);
	}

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

	(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
	const VkResult SubmitResult = vkQueueSubmit(Queue, 1, &SubmitInfo, InFlightFences[Slot]);
	if (SubmitResult != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "vkQueueSubmit failed: {}", static_cast<int>(SubmitResult));
		(void)RecreateFenceSignalled(Slot);
		return false;
	}

	const VkResult PresentResult = Swapchain.Present(Queue, ImageIndex);
	if (PresentResult == VK_ERROR_OUT_OF_DATE_KHR || PresentResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}
	else if (PresentResult != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "vkQueuePresentKHR failed: {}", static_cast<int>(PresentResult));
	}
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