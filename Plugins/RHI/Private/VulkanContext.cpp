/// @file
/// @brief Vulkan device bring-up for `RHI.dll`: staged hardware probe, instance/device creation,
///        Validation Layer + `VK_EXT_debug_utils` wiring, and VMA ownership.
///
/// The baseline is Vulkan 1.3 Core. The probe runs on a throw-away instance and the REAL instance is
/// created with `VK_API_VERSION_1_3` + `dynamicRendering` / `synchronization2` requested
/// unconditionally; a loader or device that cannot provide Vulkan 1.3 is rejected outright.

#define VMA_IMPLEMENTATION
#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanContext.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::RHI
{

namespace
{

constexpr const char* KValidationLayerName = "VK_LAYER_KHRONOS_validation";

/// @brief `VkResult` -> stable text for diagnostics (never used to drive control flow).
[[nodiscard]] const char* VkResultToString(VkResult Result)
{
	switch (Result)
	{
	case VK_SUCCESS:                        return "VK_SUCCESS";
	case VK_NOT_READY:                      return "VK_NOT_READY";
	case VK_TIMEOUT:                        return "VK_TIMEOUT";
	case VK_EVENT_SET:                      return "VK_EVENT_SET";
	case VK_EVENT_RESET:                    return "VK_EVENT_RESET";
	case VK_INCOMPLETE:                     return "VK_INCOMPLETE";
	case VK_ERROR_OUT_OF_HOST_MEMORY:       return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:     return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED:    return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST:              return "VK_ERROR_DEVICE_LOST";
	case VK_ERROR_MEMORY_MAP_FAILED:        return "VK_ERROR_MEMORY_MAP_FAILED";
	case VK_ERROR_LAYER_NOT_PRESENT:        return "VK_ERROR_LAYER_NOT_PRESENT";
	case VK_ERROR_EXTENSION_NOT_PRESENT:    return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT:      return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER:      return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_TOO_MANY_OBJECTS:         return "VK_ERROR_TOO_MANY_OBJECTS";
	case VK_ERROR_FORMAT_NOT_SUPPORTED:     return "VK_ERROR_FORMAT_NOT_SUPPORTED";
	case VK_ERROR_SURFACE_LOST_KHR:         return "VK_ERROR_SURFACE_LOST_KHR";
	case VK_ERROR_OUT_OF_DATE_KHR:          return "VK_ERROR_OUT_OF_DATE_KHR";
	case VK_SUBOPTIMAL_KHR:                 return "VK_SUBOPTIMAL_KHR";
	default:                                return "VK_ERROR_UNKNOWN";
	}
}

} // namespace

FVulkanContext::~FVulkanContext()
{
	Shutdown();
}

void FVulkanContext::WaitDeviceIdle() const
{
	if (Device != VK_NULL_HANDLE)
	{
		(void)vkDeviceWaitIdle(Device);
	}
}

bool FVulkanContext::LoaderInstanceVersion(std::uint32_t& OutVersion) const
{
	OutVersion = VK_API_VERSION_1_0;
	const auto Enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
		vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
	if (Enumerate == nullptr)
	{
		return true; // Pre-1.1 loader: 1.0 is the honest answer.
	}
	return Enumerate(&OutVersion) == VK_SUCCESS;
}

bool FVulkanContext::HasInstanceExtension(const char* Name) const
{
	std::uint32_t Count = 0;
	if (vkEnumerateInstanceExtensionProperties(nullptr, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		return false;
	}
	std::vector<VkExtensionProperties> Available(Count);
	if (vkEnumerateInstanceExtensionProperties(nullptr, &Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkExtensionProperties& Extension : Available)
	{
		if (std::strcmp(Extension.extensionName, Name) == 0)
		{
			return true;
		}
	}
	return false;
}

bool FVulkanContext::HasValidationLayer() const
{
	std::uint32_t Count = 0;
	if (vkEnumerateInstanceLayerProperties(&Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		return false;
	}
	std::vector<VkLayerProperties> Available(Count);
	if (vkEnumerateInstanceLayerProperties(&Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkLayerProperties& Layer : Available)
	{
		if (std::strcmp(Layer.layerName, KValidationLayerName) == 0)
		{
			return true;
		}
	}
	return false;
}

bool FVulkanContext::DeviceHasExtension(VkPhysicalDevice Physical, const char* Name) const
{
	std::uint32_t Count = 0;
	if (vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, nullptr) != VK_SUCCESS
		|| Count == 0)
	{
		return false;
	}
	std::vector<VkExtensionProperties> Available(Count);
	if (vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkExtensionProperties& Extension : Available)
	{
		if (std::strcmp(Extension.extensionName, Name) == 0)
		{
			return true;
		}
	}
	return false;
}

std::int32_t FVulkanContext::ScorePhysicalDevice(const VkPhysicalDeviceProperties& Properties) const
{
	std::int32_t Score = 0;
	switch (Properties.deviceType)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   Score = 4000; break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: Score = 3000; break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    Score = 2000; break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU:            Score = 1000; break;
	default:                                     Score = 500;  break;
	}
	// A newer core version wins over an older one of the same device class.
	Score += static_cast<std::int32_t>(VK_API_VERSION_MINOR(Properties.apiVersion));
	return Score;
}

std::uint32_t FVulkanContext::FindGraphicsQueueFamily(VkPhysicalDevice Physical) const
{
	std::uint32_t Count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, nullptr);
	if (Count == 0)
	{
		return UINT32_MAX;
	}
	std::vector<VkQueueFamilyProperties> Families(Count);
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, Families.data());

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		if ((Families[Index].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0)
		{
			continue;
		}
		if (Surface != VK_NULL_HANDLE && !DeviceSupportsSurface(Physical, Index))
		{
			continue;
		}
		return Index;
	}
	return UINT32_MAX;
}

bool FVulkanContext::DeviceSupportsSurface(VkPhysicalDevice Physical, std::uint32_t QueueFamily) const
{
	if (Surface == VK_NULL_HANDLE)
	{
		return true;
	}
	VkBool32 bSupported = VK_FALSE;
	const VkResult Result = vkGetPhysicalDeviceSurfaceSupportKHR(Physical, QueueFamily, Surface, &bSupported);
	return Result == VK_SUCCESS && bSupported == VK_TRUE;
}

FVulkanDeviceSupport FVulkanContext::QueryDeviceSupport(VkPhysicalDevice Physical,
	std::uint32_t ApiCeiling) const
{
	FVulkanDeviceSupport Support{};

	VkPhysicalDeviceProperties Properties{};
	vkGetPhysicalDeviceProperties(Physical, &Properties);
	Support.ApiVersion            = Properties.apiVersion;
	Support.MaxPushConstantBytes  = Properties.limits.maxPushConstantsSize;
	Support.MaxTextureDimension2D = Properties.limits.maxImageDimension2D;

	// Anisotropic filtering is a CORE 1.0 FEATURE, so it has to be enabled at `vkCreateDevice` and it
	// has to be probed as a feature rather than inferred from a limit: a device may report a usable
	// `maxSamplerAnisotropy` while not exposing the feature, and creating an anisotropic sampler then
	// fails (or, worse, validates as an unenabled feature).
	//
	// NOTE: the BOOLEAN lives in `VkPhysicalDeviceFeatures::samplerAnisotropy`; `VkPhysicalDeviceLimits`
	// only carries `maxSamplerAnisotropy` (there is no `limits.samplerAnisotropy` member in the Vulkan
	// headers -- referring to one is a compile error).
	VkPhysicalDeviceFeatures CoreFeatures{};
	vkGetPhysicalDeviceFeatures(Physical, &CoreFeatures);
	Support.bSamplerAnisotropy = CoreFeatures.samplerAnisotropy == VK_TRUE
		&& Properties.limits.maxSamplerAnisotropy > 1.0f;
	Support.MaxSamplerAnisotropy = (std::max)(1.0f, Properties.limits.maxSamplerAnisotropy);
	// R32_SFloat is a MANDATORY `STORAGE_IMAGE` format, but the narrow post-processing formats
	// (R16_SFloat, R16G16_SFloat, R8_UNorm) need this core 1.0 feature, so it is probed here and
	// requested at `vkCreateDevice` below.
	Support.bExtendedStorageImageFormats = CoreFeatures.shaderStorageImageExtendedFormats == VK_TRUE;
	Support.bMultiDrawIndirect = CoreFeatures.multiDrawIndirect == VK_TRUE
		&& CoreFeatures.drawIndirectFirstInstance == VK_TRUE;

	const bool bCanQuery12 = ApiCeiling >= VK_API_VERSION_1_2 && Properties.apiVersion >= VK_API_VERSION_1_2;
	const bool bCanQuery13 = ApiCeiling >= VK_API_VERSION_1_3 && Properties.apiVersion >= VK_API_VERSION_1_3;

	if (bCanQuery12)
	{
		VkPhysicalDeviceVulkan13Features Features13{};
		Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
		VkPhysicalDeviceVulkan12Features Features12{};
		Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
		Features12.pNext = bCanQuery13 ? static_cast<void*>(&Features13) : nullptr;

		VkPhysicalDeviceFeatures2 Features2{};
		Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
		Features2.pNext = &Features12;
		vkGetPhysicalDeviceFeatures2(Physical, &Features2);

		Support.bBindless = Features12.descriptorIndexing == VK_TRUE
			&& Features12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE
			&& Features12.runtimeDescriptorArray == VK_TRUE
			&& Features12.descriptorBindingPartiallyBound == VK_TRUE
			&& Features12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
		Support.bBufferDeviceAddress = Features12.bufferDeviceAddress == VK_TRUE;
		Support.bDrawIndirectCount   = Features12.drawIndirectCount == VK_TRUE;

		if (bCanQuery13)
		{
			Support.bDynamicRendering  = Features13.dynamicRendering == VK_TRUE;
			Support.bSynchronization2  = Features13.synchronization2 == VK_TRUE;
		}
	}

	Support.bRayTracing = DeviceHasExtension(Physical, "VK_KHR_acceleration_structure")
		&& (DeviceHasExtension(Physical, "VK_KHR_ray_query")
			|| DeviceHasExtension(Physical, "VK_KHR_ray_tracing_pipeline"));
	Support.bMeshShaders = DeviceHasExtension(Physical, "VK_EXT_mesh_shader");

	// The baseline is Vulkan 1.3 Core: only a device that offers 1.3 with Dynamic Rendering and
	// Synchronization2 is a legal candidate. `HardwareLevel` therefore never falls back below
	// `Desktop`; `HighEnd` merely adds Bindless + BDA on top of it.
	Support.HardwareLevel = ERHIFeatureLevel::Desktop;
	if (Support.bBindless && Support.bBufferDeviceAddress)
	{
		Support.HardwareLevel = ERHIFeatureLevel::HighEnd;
	}
	return Support;
}

bool FVulkanContext::CreateProbeInstance(VkInstance& OutInstance) const
{
	OutInstance = VK_NULL_HANDLE;

	std::uint32_t LoaderVersion = VK_API_VERSION_1_0;
	if (!LoaderInstanceVersion(LoaderVersion))
	{
		MAHO_LOG_ERROR("RHI", "vkEnumerateInstanceVersion failed; the Vulkan loader is unusable");
		return false;
	}
	// Vulkan 1.3 Core is the floor: Dynamic Rendering + Synchronization2 are required unconditionally.
	if (LoaderVersion < VK_API_VERSION_1_3)
	{
		MAHO_LOG_ERROR("RHI", "Vulkan loader only supports {}.{}, RHI needs at least 1.3",
			VK_API_VERSION_MAJOR(LoaderVersion), VK_API_VERSION_MINOR(LoaderVersion));
		return false;
	}

	const std::uint32_t ProbeVersion = (std::min)(LoaderVersion,
		static_cast<std::uint32_t>(VK_API_VERSION_1_3));

	VkApplicationInfo ApplicationInfo{};
	ApplicationInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	ApplicationInfo.pApplicationName   = "MahoRHICapabilityProbe";
	ApplicationInfo.applicationVersion = 1;
	ApplicationInfo.pEngineName        = "Maho";
	ApplicationInfo.engineVersion      = 1;
	ApplicationInfo.apiVersion         = ProbeVersion;

	VkInstanceCreateInfo CreateInfo{};
	CreateInfo.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	CreateInfo.pApplicationInfo = &ApplicationInfo;

	const VkResult Result = vkCreateInstance(&CreateInfo, nullptr, &OutInstance);
	if (Result != VK_SUCCESS)
	{
		OutInstance = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI", "probe vkCreateInstance failed: {}", VkResultToString(Result));
		return false;
	}
	return true;
}

FVulkanContext::FProbeCandidate FVulkanContext::ProbeHardware() const
{
	FProbeCandidate Best{};

	VkInstance Probe = VK_NULL_HANDLE;
	if (!CreateProbeInstance(Probe))
	{
		return Best;
	}

	std::uint32_t Count = 0;
	if (vkEnumeratePhysicalDevices(Probe, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		MAHO_LOG_ERROR("RHI", "no Vulkan physical device found");
		vkDestroyInstance(Probe, nullptr);
		return Best;
	}
	std::vector<VkPhysicalDevice> Devices(Count);
	if (vkEnumeratePhysicalDevices(Probe, &Count, Devices.data()) != VK_SUCCESS)
	{
		vkDestroyInstance(Probe, nullptr);
		return Best;
	}

	// The probe instance's version bounds what may legally be queried on it.
	std::uint32_t ProbeVersion = VK_API_VERSION_1_3;
	(void)LoaderInstanceVersion(ProbeVersion);
	ProbeVersion = (std::min)(ProbeVersion, static_cast<std::uint32_t>(VK_API_VERSION_1_3));

	for (VkPhysicalDevice Candidate : Devices)
	{
		if (FindGraphicsQueueFamily(Candidate) == UINT32_MAX)
		{
			continue;
		}

		VkPhysicalDeviceProperties Properties{};
		vkGetPhysicalDeviceProperties(Candidate, &Properties);

		const FVulkanDeviceSupport Support = QueryDeviceSupport(Candidate, ProbeVersion);
		// Vulkan 1.3 Core is the baseline: a device that cannot expose Dynamic Rendering AND
		// Synchronization2 is not a legal target and is skipped with a diagnostic.
		if (Properties.apiVersion < VK_API_VERSION_1_3 || !Support.bDynamicRendering
			|| !Support.bSynchronization2)
		{
			MAHO_LOG_ERROR("RHI",
				"skipping adapter '{}' (api {}.{}): Vulkan 1.3 Core with Dynamic Rendering + "
				"Synchronization2 is required",
				Properties.deviceName, VK_API_VERSION_MAJOR(Properties.apiVersion),
				VK_API_VERSION_MINOR(Properties.apiVersion));
			continue;
		}
		const std::int32_t         Score   = ScorePhysicalDevice(Properties);
		if (Best.bFound && Score <= Best.Score)
		{
			continue; // First device wins a tie: enumeration order is the driver's own preference.
		}

		Best.bFound        = true;
		Best.Score         = Score;
		Best.AdapterName   = Properties.deviceName;
		Best.VendorId      = Properties.vendorID;
		Best.DeviceId      = Properties.deviceID;
		Best.ApiVersion    = Properties.apiVersion;
		Best.Support       = Support;
		Best.HardwareLevel = Support.HardwareLevel;
	}

	vkDestroyInstance(Probe, nullptr);

	if (Best.bFound)
	{
		MAHO_LOG_INFO("RHI", "probed adapter '{}' (api {}.{}, hardware tier {})",
			Best.AdapterName, VK_API_VERSION_MAJOR(Best.ApiVersion),
			VK_API_VERSION_MINOR(Best.ApiVersion), ToString(Best.HardwareLevel));
	}
	return Best;
}

bool FVulkanContext::CreateInstance(bool bEnableValidation,
	const std::vector<const char*>& Extensions)
{
	VkApplicationInfo ApplicationInfo{};
	ApplicationInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	ApplicationInfo.pApplicationName   = "MahoRHI";
	ApplicationInfo.applicationVersion = 1;
	ApplicationInfo.pEngineName        = "Maho";
	ApplicationInfo.engineVersion      = 1;
	ApplicationInfo.apiVersion         = ApiVersion;

	std::vector<const char*> Layers;
	if (bEnableValidation)
	{
		Layers.push_back(KValidationLayerName);
	}

	VkInstanceCreateInfo CreateInfo{};
	CreateInfo.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	CreateInfo.pApplicationInfo        = &ApplicationInfo;
	CreateInfo.enabledExtensionCount   = static_cast<std::uint32_t>(Extensions.size());
	CreateInfo.ppEnabledExtensionNames = Extensions.empty() ? nullptr : Extensions.data();
	CreateInfo.enabledLayerCount       = static_cast<std::uint32_t>(Layers.size());
	CreateInfo.ppEnabledLayerNames     = Layers.empty() ? nullptr : Layers.data();

	const VkResult Result = vkCreateInstance(&CreateInfo, nullptr, &Instance);
	if (Result != VK_SUCCESS)
	{
		Instance = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI", "vkCreateInstance(api {}.{}) failed: {}",
			VK_API_VERSION_MAJOR(ApiVersion), VK_API_VERSION_MINOR(ApiVersion),
			VkResultToString(Result));
		return false;
	}
	return true;
}

bool FVulkanContext::CreateSurface(void* NativeInstance, void* NativeWindow)
{
	if (bHeadless)
	{
		return true;
	}

#if defined(VK_USE_PLATFORM_WIN32_KHR)
	VkWin32SurfaceCreateInfoKHR CreateInfo{};
	CreateInfo.sType     = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	CreateInfo.hinstance = static_cast<HINSTANCE>(NativeInstance);
	CreateInfo.hwnd      = static_cast<HWND>(NativeWindow);

	const VkResult Result = vkCreateWin32SurfaceKHR(Instance, &CreateInfo, nullptr, &Surface);
	if (Result != VK_SUCCESS)
	{
		Surface = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI", "vkCreateWin32SurfaceKHR failed: {}", VkResultToString(Result));
		return false;
	}
	return true;
#else
	(void)NativeInstance;
	(void)NativeWindow;
	MAHO_LOG_ERROR("RHI", "windowed RHI on this platform has no surface implementation");
	return false;
#endif
}

bool FVulkanContext::PickPhysicalDevice(const FProbeCandidate& Preferred)
{
	std::uint32_t Count = 0;
	if (vkEnumeratePhysicalDevices(Instance, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		MAHO_LOG_ERROR("RHI", "no Vulkan physical device found for the real instance");
		return false;
	}
	std::vector<VkPhysicalDevice> Devices(Count);
	if (vkEnumeratePhysicalDevices(Instance, &Count, Devices.data()) != VK_SUCCESS)
	{
		return false;
	}

	FDeviceCandidate Best{};
	for (VkPhysicalDevice Candidate : Devices)
	{
		VkPhysicalDeviceProperties Properties{};
		vkGetPhysicalDeviceProperties(Candidate, &Properties);

		// A 1.3 instance may not be paired with a device that tops out below 1.3.
		if (ApiVersion >= VK_API_VERSION_1_3 && Properties.apiVersion < VK_API_VERSION_1_3)
		{
			continue;
		}
		if (!bHeadless && !DeviceHasExtension(Candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
		{
			continue;
		}
		const std::uint32_t QueueFamily = FindGraphicsQueueFamily(Candidate);
		if (QueueFamily == UINT32_MAX)
		{
			continue;
		}

		std::int32_t Score = ScorePhysicalDevice(Properties);
		if (Properties.vendorID == Preferred.VendorId && Properties.deviceID == Preferred.DeviceId)
		{
			Score += 1000; // Stay on the adapter the hardware probe already characterised.
		}
		if (Best.Device != VK_NULL_HANDLE && Score <= Best.Score)
		{
			continue;
		}

		Best.Device      = Candidate;
		Best.VendorId    = Properties.vendorID;
		Best.DeviceId    = Properties.deviceID;
		Best.ApiVersion  = Properties.apiVersion;
		Best.QueueFamily = QueueFamily;
		Best.AdapterName = Properties.deviceName;
		Best.Score       = Score;
	}

	if (Best.Device == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI", "no physical device satisfies Vulkan 1.3 Core + {}",
			bHeadless ? "headless compute" : "swapchain present");
		return false;
	}

	PhysicalDevice = Best.Device;
	GraphicsFamily = Best.QueueFamily;
	AdapterName    = Best.AdapterName;
	return true;
}

bool FVulkanContext::CreateLogicalDevice(ERHIFeatureLevel EffectiveLevel)
{
	const float Priority = 1.0f;

	VkDeviceQueueCreateInfo QueueCreateInfo{};
	QueueCreateInfo.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	QueueCreateInfo.queueFamilyIndex = GraphicsFamily;
	QueueCreateInfo.queueCount       = 1;
	QueueCreateInfo.pQueuePriorities = &Priority;

	std::vector<const char*> DeviceExtensions;
	if (!bHeadless)
	{
		DeviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
	}

	VkPhysicalDeviceVulkan13Features Features13{};
	Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

	VkPhysicalDeviceVulkan12Features Features12{};
	Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

	void* FeatureChain = nullptr;
	// Vulkan 1.3 Core is unconditional: Dynamic Rendering + Synchronization2 are always enabled.
	Features13.dynamicRendering = VK_TRUE;
	Features13.synchronization2 = VK_TRUE;
	FeatureChain                = &Features13;

	bool bNeedFeatures12 = false;
	if (HardwareSupport.bDrawIndirectCount)
	{
		Features12.drawIndirectCount = VK_TRUE;
		bNeedFeatures12              = true;
	}
	if (EffectiveLevel == ERHIFeatureLevel::HighEnd
		&& HardwareSupport.bBindless && HardwareSupport.bBufferDeviceAddress)
	{
		Features12.descriptorIndexing                                = VK_TRUE;
		Features12.shaderSampledImageArrayNonUniformIndexing         = VK_TRUE;
		Features12.runtimeDescriptorArray                            = VK_TRUE;
		Features12.descriptorBindingPartiallyBound                   = VK_TRUE;
		Features12.descriptorBindingSampledImageUpdateAfterBind      = VK_TRUE;
		Features12.bufferDeviceAddress                               = VK_TRUE;
		bNeedFeatures12                                              = true;
	}
	if (bNeedFeatures12)
	{
		Features12.pNext = &Features13;
		FeatureChain     = &Features12;
	}

	VkDeviceCreateInfo CreateInfo{};
	CreateInfo.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	CreateInfo.pNext                   = FeatureChain;
	CreateInfo.queueCreateInfoCount    = 1;
	CreateInfo.pQueueCreateInfos       = &QueueCreateInfo;
	CreateInfo.enabledExtensionCount   = static_cast<std::uint32_t>(DeviceExtensions.size());
	CreateInfo.ppEnabledExtensionNames = DeviceExtensions.empty() ? nullptr : DeviceExtensions.data();

	// Core 1.0 features stay disabled EXCEPT `samplerAnisotropy` / `shaderStorageImageExtendedFormats`
	// and `multiDrawIndirect` + `drawIndirectFirstInstance`.
	VkPhysicalDeviceFeatures CoreFeatures{};
	CoreFeatures.samplerAnisotropy = HardwareSupport.bSamplerAnisotropy ? VK_TRUE : VK_FALSE;
	CoreFeatures.shaderStorageImageExtendedFormats =
		HardwareSupport.bExtendedStorageImageFormats ? VK_TRUE : VK_FALSE;
	if (HardwareSupport.bMultiDrawIndirect)
	{
		CoreFeatures.multiDrawIndirect         = VK_TRUE;
		CoreFeatures.drawIndirectFirstInstance = VK_TRUE;
	}
	CreateInfo.pEnabledFeatures    = &CoreFeatures;

	const VkResult Result = vkCreateDevice(PhysicalDevice, &CreateInfo, nullptr, &Device);
	if (Result != VK_SUCCESS)
	{
		Device = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI", "vkCreateDevice failed for tier {}: {}",
			ToString(EffectiveLevel), VkResultToString(Result));
		return false;
	}

	vkGetDeviceQueue(Device, GraphicsFamily, 0, &GraphicsQueue);
	return GraphicsQueue != VK_NULL_HANDLE;
}

bool FVulkanContext::CreateAllocator()
{
	VmaAllocatorCreateInfo CreateInfo{};
	CreateInfo.physicalDevice   = PhysicalDevice;
	CreateInfo.device           = Device;
	CreateInfo.instance         = Instance;
	CreateInfo.vulkanApiVersion = ApiVersion;
	if (Caps.bBufferDeviceAddress)
	{
		CreateInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	}

	const VkResult Result = vmaCreateAllocator(&CreateInfo, &Allocator);
	if (Result != VK_SUCCESS)
	{
		Allocator = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI", "vmaCreateAllocator failed: {}", VkResultToString(Result));
		return false;
	}
	return true;
}

void FVulkanContext::FillCapabilities(ERHIFeatureLevel EffectiveLevel)
{
	Caps                       = FRHICapabilities{};
	Caps.FeatureLevel          = EffectiveLevel;
	Caps.bDynamicRendering     = true;
	Caps.bSynchronization2     = true;
	Caps.bBindless             = EffectiveLevel == ERHIFeatureLevel::HighEnd && HardwareSupport.bBindless;
	Caps.bBufferDeviceAddress  = EffectiveLevel == ERHIFeatureLevel::HighEnd && HardwareSupport.bBufferDeviceAddress;
	Caps.bRayTracing           = EffectiveLevel == ERHIFeatureLevel::HighEnd && HardwareSupport.bRayTracing;
	Caps.bMeshShaders          = EffectiveLevel == ERHIFeatureLevel::HighEnd && HardwareSupport.bMeshShaders;
	Caps.bExtendedStorageImageFormats = HardwareSupport.bExtendedStorageImageFormats;
	Caps.bMultiDrawIndirect    = HardwareSupport.bMultiDrawIndirect;
	Caps.bDrawIndirectCount    = HardwareSupport.bDrawIndirectCount;
	Caps.MaxBindlessTextures   = Caps.bBindless ? KMaxBindlessTextures : 0u;
	Caps.MaxPushConstantBytes  = HardwareSupport.MaxPushConstantBytes;
	Caps.MaxTextureDimension2D = HardwareSupport.MaxTextureDimension2D;
}

bool FVulkanContext::Initialize(bool bHeadlessMode, ERHIFeatureLevel RequestedMaxLevel,
	bool bEnableValidation, void* NativeInstance, void* NativeWindow, std::size_t InFramesInFlight)
{
	if (IsInitialized())
	{
		return true;
	}

	bHeadless       = bHeadlessMode;
	FramesInFlight  = InFramesInFlight;
	ValidationErrors.store(0, std::memory_order_relaxed);
	ValidationWarnings.store(0, std::memory_order_relaxed);

	// 1. Interrogate the hardware on a throw-away instance.
	const FProbeCandidate Probe = ProbeHardware();
	if (!Probe.bFound)
	{
		return false;
	}
	HardwareSupport = Probe.Support;

	// 2. Effective tier = min(hardware, requested ceiling).
	const ERHIFeatureLevel EffectiveLevel = static_cast<ERHIFeatureLevel>(
		(std::min)(static_cast<std::uint8_t>(RequestedMaxLevel),
			static_cast<std::uint8_t>(Probe.HardwareLevel)));

	// The instance API version is fixed: the baseline is Vulkan 1.3 Core.
	ApiVersion = static_cast<std::uint32_t>(VK_API_VERSION_1_3);

	// 3. Validation: `MAHO_DO_CHECK` builds only, and only when the layer is actually installed.
	bool bUseValidation = false;
#if MAHO_DO_CHECK
	bUseValidation = bEnableValidation && HasValidationLayer()
		&& HasInstanceExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	if (bEnableValidation && !bUseValidation)
	{
		MAHO_LOG_WARN("RHI", "r.RHI.Validation=1 but VK_LAYER_KHRONOS_validation/VK_EXT_debug_utils "
			"is unavailable; continuing without validation");
	}
#else
	(void)bEnableValidation;
#endif

	// 4. Instance extensions: debug utils when validating, surface extensions only when windowed.
	std::vector<const char*> InstanceExtensions;
	if (bUseValidation)
	{
		InstanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	}
	if (!bHeadless)
	{
#if defined(VK_USE_PLATFORM_WIN32_KHR)
		InstanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
		InstanceExtensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#else
		MAHO_LOG_ERROR("RHI", "windowed RHI on this platform has no surface extension");
		return false;
#endif
	}

	if (!CreateInstance(bUseValidation, InstanceExtensions))
	{
		return false;
	}
	bValidationEnabled = bUseValidation;

	if (bUseValidation && !CreateValidationMessenger())
	{
		MAHO_LOG_WARN("RHI", "VK_EXT_debug_utils messenger creation failed; validation is silent");
		bValidationEnabled = false;
	}

	// 5. Surface, then the physical device that can both render to it and present to it.
	if (!CreateSurface(NativeInstance, NativeWindow))
	{
		Shutdown();
		return false;
	}
	if (!PickPhysicalDevice(Probe))
	{
		Shutdown();
		return false;
	}

	HardwareSupport = QueryDeviceSupport(PhysicalDevice, ApiVersion);
	if (!CreateLogicalDevice(EffectiveLevel))
	{
		Shutdown();
		return false;
	}
	FillCapabilities(EffectiveLevel);
	if (!CreateAllocator())
	{
		Shutdown();
		return false;
	}

	MAHO_LOG_INFO("RHI", "device ready: '{}' tier={} api={}.{} dynamicRendering={} sync2={} "
		"bindless={} bda={} raytracing={} meshshaders={} validation={}",
		AdapterName, ToString(EffectiveLevel),
		VK_API_VERSION_MAJOR(ApiVersion), VK_API_VERSION_MINOR(ApiVersion),
		Caps.bDynamicRendering, Caps.bSynchronization2, Caps.bBindless, Caps.bBufferDeviceAddress,
		Caps.bRayTracing, Caps.bMeshShaders, bValidationEnabled);
	return true;
}

bool FVulkanContext::CreateValidationMessenger()
{
	const auto CreateMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
		vkGetInstanceProcAddr(Instance, "vkCreateDebugUtilsMessengerEXT"));
	if (CreateMessenger == nullptr)
	{
		return false;
	}

	VkDebugUtilsMessengerCreateInfoEXT CreateInfo{};
	CreateInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
	CreateInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	CreateInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
	CreateInfo.pfnUserCallback = &FVulkanContext::DebugCallback;
	CreateInfo.pUserData       = this;

	return CreateMessenger(Instance, &CreateInfo, nullptr, &DebugMessenger) == VK_SUCCESS;
}

void FVulkanContext::DestroyValidationMessenger()
{
	if (DebugMessenger == VK_NULL_HANDLE)
	{
		return;
	}
	const auto DestroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
		vkGetInstanceProcAddr(Instance, "vkDestroyDebugUtilsMessengerEXT"));
	if (DestroyMessenger != nullptr)
	{
		DestroyMessenger(Instance, DebugMessenger, nullptr);
	}
	DebugMessenger = VK_NULL_HANDLE;
}

VKAPI_ATTR VkBool32 VKAPI_CALL FVulkanContext::DebugCallback(
	VkDebugUtilsMessageSeverityFlagBitsEXT      Severity,
	VkDebugUtilsMessageTypeFlagsEXT             Type,
	const VkDebugUtilsMessengerCallbackDataEXT* Data,
	void*                                       UserData)
{
	auto* Context = static_cast<FVulkanContext*>(UserData);
	if (Context == nullptr || Data == nullptr)
	{
		return VK_FALSE;
	}

	const char* Message = Data->pMessage != nullptr ? Data->pMessage : "";
	const char* IdName  = Data->pMessageIdName != nullptr ? Data->pMessageIdName : "Vulkan";

	if ((Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
	{
		Context->ValidationErrors.fetch_add(1, std::memory_order_relaxed);
		MAHO_LOG_ERROR("RHI.Validation", "[{}] {}", IdName, Message);
	}
	else if ((Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0)
	{
		Context->ValidationWarnings.fetch_add(1, std::memory_order_relaxed);
		MAHO_LOG_WARN("RHI.Validation", "[{}] {}", IdName, Message);
	}

	(void)Type;
#if !MAHO_WITH_LOGGING
	// Shipping compiles the log macros out entirely, so these become unreferenced locals.
	(void)Message;
	(void)IdName;
#endif
	return VK_FALSE;
}

void FVulkanContext::Shutdown()
{
	if (Device != VK_NULL_HANDLE)
	{
		(void)vkDeviceWaitIdle(Device);
	}

	if (Allocator != VK_NULL_HANDLE)
	{
		vmaDestroyAllocator(Allocator);
		Allocator = VK_NULL_HANDLE;
	}
	if (Device != VK_NULL_HANDLE)
	{
		vkDestroyDevice(Device, nullptr);
		Device        = VK_NULL_HANDLE;
		GraphicsQueue = VK_NULL_HANDLE;
	}
	if (Surface != VK_NULL_HANDLE)
	{
		vkDestroySurfaceKHR(Instance, Surface, nullptr);
		Surface = VK_NULL_HANDLE;
	}
	DestroyValidationMessenger();
	if (Instance != VK_NULL_HANDLE)
	{
		vkDestroyInstance(Instance, nullptr);
		Instance = VK_NULL_HANDLE;
	}

	PhysicalDevice    = VK_NULL_HANDLE;
	GraphicsFamily    = UINT32_MAX;
	bValidationEnabled = false;
	bHeadless          = false;
	AdapterName.clear();
	Caps = FRHICapabilities{};
}

} // namespace Maho::RHI