/// @file
/// @brief Vulkan instance / physical-device / logical-device / VMA ownership (`FVulkanContext`),
///        including the real two-tier hardware probe that decides `Mobile` vs `Desktop` vs `HighEnd`.
/// @note PRIVATE to `RHI.dll`. This is one of only two TUs that ever sees `vulkan.h` types, and the
///       ONLY TU that defines `VMA_IMPLEMENTATION`.
/// @note The probe is deliberately staged: a throw-away 1.3 instance is used to interrogate the
///       hardware BEFORE the real instance is created, because the instance's `apiVersion` is itself a
///       consequence of the hardware tier (`Mobile` really is a Vulkan 1.1 instance — that is what
///       makes the Validation Layer able to prove the Mobile path never touches a 1.3 entry point).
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
	ERHIFeatureLevel HardwareLevel        = ERHIFeatureLevel::Mobile;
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
	std::uint32_t    MaxPushConstantBytes         = 128;
	std::uint32_t    MaxTextureDimension2D = 4096;
	std::uint32_t    ApiVersion           = VK_API_VERSION_1_1;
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
	void WaitDeviceIdle() const;

private:
	/// @brief One candidate produced by the hardware probe (before a surface exists).
	struct FProbeCandidate
	{
		ERHIFeatureLevel    HardwareLevel = ERHIFeatureLevel::Mobile;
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
	[[nodiscard]] bool DeviceSupportsSurface(VkPhysicalDevice Physical, std::uint32_t QueueFamily) const;
	[[nodiscard]] bool DeviceHasExtension(VkPhysicalDevice Physical, const char* Name) const;

	// ── Instance / device lifetime ────────────────────────────────────────────────────────

	[[nodiscard]] bool LoaderInstanceVersion(std::uint32_t& OutVersion) const;
	[[nodiscard]] bool CreateProbeInstance(VkInstance& OutInstance) const;
	[[nodiscard]] bool CreateInstance(bool bEnableValidation, const std::vector<const char*>& Extensions);
	[[nodiscard]] bool CreateSurface(void* NativeInstance, void* NativeWindow);
	[[nodiscard]] bool PickPhysicalDevice(const FProbeCandidate& Preferred);
	[[nodiscard]] bool CreateLogicalDevice(ERHIFeatureLevel EffectiveLevel);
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
	VmaAllocator             Allocator         = VK_NULL_HANDLE;
	std::uint32_t            ApiVersion        = VK_API_VERSION_1_1;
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