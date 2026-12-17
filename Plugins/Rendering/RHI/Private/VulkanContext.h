/// @file
/// @brief Vulkan instance / physical-device / logical-device / VMA ownership (`FVulkanContext`),
///        including the hardware probe that decides `Desktop` vs `HighEnd`.
/// @note PRIVATE to `RHI.dll`. This is one of only two TUs that ever sees `vulkan.h` types, and the
///       ONLY TU that defines `VMA_IMPLEMENTATION`.
/// @note The probe is deliberately staged: a throw-away 1.3 instance is used to interrogate the
///       hardware BEFORE the real instance is created. The baseline is Vulkan 1.3 Core, so the
///       instance's `apiVersion` is fixed at `VK_API_VERSION_1_3` and a loader / device that cannot
///       provide it is rejected outright.
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Maho::RHI
{

/// @brief What the physical device itself can do, independent of the requested ceiling.
struct FVulkanDeviceSupport
{
	VkPhysicalDeviceLimits Limits{};
	VkDeviceSize MaxBufferSize{};
	VkDeviceSize MaxMemoryAllocationSize{};
	FRHIRasterCapabilities Raster{};
	ERHIFeatureLevel HardwareLevel        = ERHIFeatureLevel::Desktop;
	bool             bDynamicRendering    = false;
	bool             bSynchronization2    = false;
	bool             bBindless            = false;
	bool             bBufferDeviceAddress = false;
	bool             bRayTracing          = false;
	bool             bMeshShaders         = false;
	/// @brief `VkPhysicalDeviceFeatures::samplerAnisotropy` is available AND the device reports a
	///        `maxSamplerAnisotropy` above 1.0 — the two conditions that make an anisotropic sampler
	///        legal. The feature is requested at `vkCreateDevice` only when this is true.
	bool             bSamplerAnisotropy   = false;
	float            MaxSamplerAnisotropy = 1.0f;
	/// @brief `VkPhysicalDeviceFeatures::shaderStorageImageExtendedFormats` (needed for R16_SFloat /
	///        R16G16_SFloat / R8_UNorm as `STORAGE_IMAGE`).
	bool             bExtendedStorageImageFormats = false;
	/// @brief `VkPhysicalDeviceFeatures::multiDrawIndirect` && `drawIndirectFirstInstance`.
	bool             bMultiDrawIndirect           = false;
	/// @brief `VkPhysicalDeviceVulkan12Features::drawIndirectCount` (Vulkan 1.2 core).
	bool             bDrawIndirectCount           = false;
	/// @brief Vulkan 1.2 core `shaderBufferInt64Atomics`: 64-bit atomics on SSBO / BSSBO storage.
	///
	/// Probed unconditionally (it is CORE, not an extension) and requested at `vkCreateDevice` when the
	/// hardware reports it. Wave 3's software rasterizer and the VisBuffer64 bucket want a 64-bit
	/// per-tile counter; a device without it must take the 32-bit path instead of corrupting data.
	bool             bShaderBufferInt64Atomics    = false;
	/// @brief `VK_EXT_shader_image_atomic_int64` present AND `shaderImageInt64Atomics` supported.
	///
	/// OPTIONAL by construction: the extension is only added to the device extension list when this is
	/// true, and the capability bit stays `false` otherwise -- never an enabled-but-unsupported feature.
	/// Never `true` unless `bShaderBufferInt64Atomics` is also `true` (the extension's own dependency).
	bool             bShaderImageInt64Atomics     = false;
	/// @brief `VkPhysicalDeviceFeatures::textureCompressionBC` (Wave 2C / W2C.3).
	///
	/// Core 1.0 feature, but it has to be REQUESTED at `vkCreateDevice` like every other core feature:
	/// a BC image created without it is a `VUID-VkImageCreateInfo-format-04712` validation error even on
	/// hardware that supports the formats. `true` here means "probed AND requested".
	bool             bTextureCompressionBC        = false;
	std::uint32_t    MaxPushConstantBytes         = 128;
	std::uint32_t    MaxTextureDimension2D = 4096;
	std::uint32_t    ApiVersion           = VK_API_VERSION_1_3;
};

class FVulkanContext
{
public:
	FVulkanContext() = default;
	~FVulkanContext();

	FVulkanContext(const FVulkanContext&)            = delete;
	FVulkanContext& operator=(const FVulkanContext&) = delete;

	/// @brief Probes the hardware, then creates instance / surface / device / VMA for the effective
	///        tier `min(hardware, RequestedMaxLevel)`.
	/// @param bHeadless           No surface, no `VK_KHR_swapchain`, but a REAL device either way.
	/// @param bEnableValidation   Honored only in `MAHO_DO_CHECK` builds; ignored when the layer is
	///                            missing (a warning is logged instead of failing the device).
	bool Initialize(bool bHeadless, ERHIFeatureLevel RequestedMaxLevel, bool bEnableValidation,
		void* NativeInstance, void* NativeWindow, std::size_t FramesInFlight);

	void Shutdown();

	[[nodiscard]] bool IsInitialized() const noexcept { return Device != VK_NULL_HANDLE; }

	[[nodiscard]] VkInstance                  GetInstance() const noexcept { return Instance; }
	[[nodiscard]] VkPhysicalDevice            GetPhysicalDevice() const noexcept { return PhysicalDevice; }
	[[nodiscard]] VkDevice                    GetDevice() const noexcept { return Device; }
	[[nodiscard]] VkQueue                     GetGraphicsQueue() const noexcept { return GraphicsQueue; }
	[[nodiscard]] VkSurfaceKHR                GetSurface() const noexcept { return Surface; }
	[[nodiscard]] std::uint32_t               GetGraphicsFamily() const noexcept { return GraphicsFamily; }

	/// @brief The DEDICATED async-compute queue (Wave 2C / W2C.3), `VK_NULL_HANDLE` when there is none.
	///
	/// Non-null only when a queue family exists that has `VK_QUEUE_COMPUTE_BIT` and NOT
	/// `VK_QUEUE_GRAPHICS_BIT`; the async-compute path then submits there. When it is null the path
	/// falls back to `GetGraphicsQueue()`, which is always legal because every async list's pool is
	/// created for whichever family this pair reports.
	[[nodiscard]] VkQueue                     GetComputeQueue() const noexcept { return ComputeQueue; }
	/// @brief Family index `GetComputeQueue()` belongs to (always a valid family after init).
	[[nodiscard]] std::uint32_t               GetComputeFamily() const noexcept { return ComputeFamily; }
	/// @brief `true` when `GetComputeQueue()` is a COMPUTE-only family (not the graphics one).
	[[nodiscard]] bool                        HasDedicatedComputeQueue() const noexcept
	{
		return bDedicatedComputeQueue;
	}

	/// @brief The ONE device-owned `VkPipelineCache` every PSO creation passes (`VK_NULL_HANDLE` before init).
	[[nodiscard]] VkPipelineCache             GetPipelineCache() const noexcept { return PipelineCache; }
	/// @brief `VkPhysicalDeviceProperties::vendorID` (the pipeline-cache container's identity check).
	[[nodiscard]] std::uint32_t               GetVendorId() const noexcept { return VendorId; }
	/// @brief `VkPhysicalDeviceProperties::deviceID` (the pipeline-cache container's identity check).
	[[nodiscard]] std::uint32_t               GetDeviceId() const noexcept { return DeviceId; }

	[[nodiscard]] VmaAllocator                GetAllocator() const noexcept { return Allocator; }
	[[nodiscard]] std::uint32_t               GetApiVersion() const noexcept { return ApiVersion; }
	[[nodiscard]] bool                        IsHeadless() const noexcept { return bHeadless; }
	[[nodiscard]] bool                        IsValidationEnabled() const noexcept { return bValidationEnabled; }
	[[nodiscard]] const FRHICapabilities&     Capabilities() const noexcept { return Caps; }
	[[nodiscard]] const FVulkanDeviceSupport& Support() const noexcept { return HardwareSupport; }
	[[nodiscard]] const std::string&          GetAdapterName() const noexcept { return AdapterName; }

	[[nodiscard]] std::uint64_t ValidationErrorCount() const noexcept
	{
		return ValidationErrors.load(std::memory_order_relaxed);
	}

	[[nodiscard]] std::uint64_t ValidationWarningCount() const noexcept
	{
		return ValidationWarnings.load(std::memory_order_relaxed);
	}

	/// @brief `vkDeviceWaitIdle` (no-op on a torn-down context).
	bool WaitDeviceIdle() const;
	[[nodiscard]] std::uint64_t GetWaitIdleCount() const noexcept
	{
		return WaitIdleCount.load(std::memory_order_relaxed);
	}
	void Invalidate() const noexcept { bFault.store(true, std::memory_order_release); }
	[[nodiscard]] bool HasFault() const noexcept { return bFault.load(std::memory_order_acquire); }
	[[nodiscard]] bool CheckResult(VkResult Result) const noexcept
	{
		if (Result == VK_ERROR_DEVICE_LOST) Invalidate();
		return Result == VK_SUCCESS;
	}

private:
	mutable std::atomic<bool> bFault{};
	mutable std::atomic<std::uint64_t> WaitIdleCount{};
	/// @brief One candidate produced by the hardware probe (before a surface exists).
	struct FProbeCandidate
	{
		ERHIFeatureLevel    HardwareLevel = ERHIFeatureLevel::Desktop;
		FVulkanDeviceSupport Support{};
		std::string         AdapterName;
		std::uint32_t       VendorId    = 0;
		std::uint32_t       DeviceId    = 0;
		std::uint32_t       ApiVersion  = VK_API_VERSION_1_0;
		std::int32_t        Score       = 0;
		bool                bFound      = false;
	};

	/// @brief Fully qualified candidate used when the real instance is already alive.
	struct FDeviceCandidate
	{
		VkPhysicalDevice Device      = VK_NULL_HANDLE;
		std::uint32_t    VendorId    = 0;
		std::uint32_t    DeviceId    = 0;
		std::uint32_t    ApiVersion  = VK_API_VERSION_1_0;
		std::uint32_t    QueueFamily = UINT32_MAX;
		std::string      AdapterName;
		std::int32_t     Score       = 0;
	};

	// ── Hardware interrogation ─────────────────────────────────────────────────────────────

	[[nodiscard]] FProbeCandidate ProbeHardware() const;
	[[nodiscard]] FVulkanDeviceSupport QueryDeviceSupport(VkPhysicalDevice Physical,
		std::uint32_t ApiCeiling) const;
	[[nodiscard]] std::int32_t ScorePhysicalDevice(const VkPhysicalDeviceProperties& Properties) const;
	[[nodiscard]] std::uint32_t FindGraphicsQueueFamily(VkPhysicalDevice Physical) const;
	/// @brief First queue family with `COMPUTE` and WITHOUT `GRAPHICS` (`UINT32_MAX` when none).
	///
	/// The Wave 2C / W2C.3 async-compute probe. A family that also owns `GRAPHICS` is deliberately NOT
	/// accepted: submitting to it would serialize behind the frame's own work, i.e. it would report a
	/// capability it cannot deliver.
	[[nodiscard]] std::uint32_t FindDedicatedComputeQueueFamily(VkPhysicalDevice Physical) const;
	[[nodiscard]] bool DeviceSupportsSurface(VkPhysicalDevice Physical, std::uint32_t QueueFamily) const;
	[[nodiscard]] bool DeviceHasExtension(VkPhysicalDevice Physical, const char* Name) const;

	// ── Instance / device lifetime ────────────────────────────────────────────────────────

	[[nodiscard]] bool LoaderInstanceVersion(std::uint32_t& OutVersion) const;
	[[nodiscard]] bool CreateProbeInstance(VkInstance& OutInstance) const;
	[[nodiscard]] bool CreateInstance(bool bEnableValidation, const std::vector<const char*>& Extensions);
	[[nodiscard]] bool CreateSurface(void* NativeInstance, void* NativeWindow);
	[[nodiscard]] bool PickPhysicalDevice(const FProbeCandidate& Preferred);
	[[nodiscard]] bool CreateLogicalDevice(ERHIFeatureLevel EffectiveLevel);
	/// @brief Creates the device-owned `VkPipelineCache` (Wave 2C / W2C.3).
	///
	/// It starts EMPTY on purpose: `Initialize` never loads a blob itself (the upper layer decides what
	/// file to read), and `IRHI::LoadPipelineCacheBytes` merges one in through `vkMergePipelineCacheData`.
	[[nodiscard]] bool CreatePipelineCache();
	void               DestroyPipelineCache();
	[[nodiscard]] bool CreateAllocator();
	void               DestroyValidationMessenger();
	void               FillCapabilities(ERHIFeatureLevel EffectiveLevel);

	// ── Validation layer ──────────────────────────────────────────────────────────────────

	[[nodiscard]] bool HasInstanceExtension(const char* Name) const;
	[[nodiscard]] bool HasValidationLayer() const;
	[[nodiscard]] bool CreateValidationMessenger();
	static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
		VkDebugUtilsMessageSeverityFlagBitsEXT      Severity,
		VkDebugUtilsMessageTypeFlagsEXT             Type,
		const VkDebugUtilsMessengerCallbackDataEXT* Data,
		void*                                       UserData);

	// ── State ────────────────────────────────────────────────────────────────────────────

	VkInstance               Instance          = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT DebugMessenger    = VK_NULL_HANDLE;
	VkPhysicalDevice         PhysicalDevice    = VK_NULL_HANDLE;
	VkDevice                 Device            = VK_NULL_HANDLE;
	VkQueue                  GraphicsQueue     = VK_NULL_HANDLE;
	VkSurfaceKHR             Surface           = VK_NULL_HANDLE;
	std::uint32_t            GraphicsFamily    = UINT32_MAX;

	/// @brief The dedicated async-compute queue (Wave 2C / W2C.3).
	///
	/// `ComputeFamily == GraphicsFamily` and `ComputeQueue == GraphicsQueue` on the FALLBACK path (no
	/// compute-only family exists), which is what lets the async path always name one queue without a
	/// second code path.
	VkQueue                  ComputeQueue      = VK_NULL_HANDLE;
	std::uint32_t            ComputeFamily     = UINT32_MAX;
	bool                     bDedicatedComputeQueue = false;

	/// @brief The device-owned pipeline cache every `vkCreate*Pipelines` call passes.
	VkPipelineCache          PipelineCache     = VK_NULL_HANDLE;
	std::uint32_t            VendorId          = 0;
	std::uint32_t            DeviceId          = 0;

	VmaAllocator             Allocator         = VK_NULL_HANDLE;
	std::uint32_t            ApiVersion        = VK_API_VERSION_1_3;
	bool                     bHeadless         = false;
	bool                     bValidationEnabled = false;
	std::size_t              FramesInFlight     = 0;
	std::string              AdapterName;
	FRHICapabilities         Caps{};
	FVulkanDeviceSupport     HardwareSupport{};
	std::atomic<std::uint64_t> ValidationErrors{ 0 };
	std::atomic<std::uint64_t> ValidationWarnings{ 0 };
};

} // namespace Maho::RHI
