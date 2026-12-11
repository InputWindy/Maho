/// @file
/// @brief Swapchain implementation for the windowed tier: format/present-mode selection, recreation on
///        Resize / `r.VSync` change / `VK_ERROR_OUT_OF_DATE_KHR`, and the 0x0 minimized-window defence.

#include "VulkanSwapchain.h"

#include "VulkanContext.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace Maho::RHI
{

namespace
{

/// @brief Clamps a requested extent into the surface's legal window.
[[nodiscard]] VkExtent2D ChooseExtent(const VkSurfaceCapabilitiesKHR& Capabilities,
	std::uint32_t Width, std::uint32_t Height)
{
	std::uint32_t ClampedWidth  = Width;
	std::uint32_t ClampedHeight = Height;
	ClampedWidth  = (std::max)(Capabilities.minImageExtent.width,
		(std::min)(ClampedWidth, Capabilities.maxImageExtent.width));
	ClampedHeight = (std::max)(Capabilities.minImageExtent.height,
		(std::min)(ClampedHeight, Capabilities.maxImageExtent.height));
	return VkExtent2D{ ClampedWidth, ClampedHeight };
}

[[nodiscard]] VkCompositeAlphaFlagBitsKHR ChooseCompositeAlpha(VkCompositeAlphaFlagsKHR Supported)
{
	// OPAQUE is the right default for a game window; fall back through the remaining legal values.
	const std::array<VkCompositeAlphaFlagBitsKHR, 4> Preferences = {
		VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
		VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
		VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
	};
	for (const VkCompositeAlphaFlagBitsKHR Preference : Preferences)
	{
		if ((Supported & Preference) != 0)
		{
			return Preference;
		}
	}
	return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
}

} // namespace

FVulkanSwapchain::~FVulkanSwapchain()
{
	Shutdown();
}

void FVulkanSwapchain::Initialize(FVulkanContext& InContext, std::uint32_t Width, std::uint32_t Height,
	int InitialVSync)
{
	Shutdown();
	Context = &InContext;
	if (Context->IsHeadless() || Context->GetSurface() == VK_NULL_HANDLE)
	{
		return;
	}
	(void)Recreate(Width, Height, InitialVSync);
}

void FVulkanSwapchain::Shutdown()
{
	DestroyObjects();
	Context = nullptr;
}

bool FVulkanSwapchain::ChooseSurfaceFormat(VkFormat& OutFormat, VkColorSpaceKHR& OutColorSpace) const
{
	const VkPhysicalDevice PhysicalDevice = Context->GetPhysicalDevice();
	const VkSurfaceKHR     Surface        = Context->GetSurface();

	std::uint32_t Count = 0;
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(PhysicalDevice, Surface, &Count, nullptr) != VK_SUCCESS
		|| Count == 0)
	{
		return false;
	}
	std::vector<VkSurfaceFormatKHR> Formats(Count);
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(PhysicalDevice, Surface, &Count, Formats.data()) != VK_SUCCESS)
	{
		return false;
	}

	// A single entry without a defined format means "any format is fine" — and "any format" must not
	// be an `*_SRGB` one: see the encoding contract below.
	if (Formats.size() == 1 && Formats[0].format == VK_FORMAT_UNDEFINED)
	{
		OutFormat     = VK_FORMAT_B8G8R8A8_UNORM;
		OutColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
		return true;
	}

	// ENCODING CONTRACT — DO NOT REORDER THIS TABLE.
	//
	// The engine's LDR presentation chain ALREADY produces sRGB-ENCODED values: `RenderKit`'s
	// HDR-resolve / post-process stages call `PostProcessLinearToSrgb` and write the result into the
	// `R8G8B8A8_UNORM` `Scene3DColor`, and `UIFeature` composites that into `GameCompositeColor`
	// (also `R8G8B8A8_UNORM`, same encoded values). `FVulkanRHIModule::RecordPresentBlit` then
	// `vkCmdBlitImage`s that UNORM image into the swapchain image.
	//
	// A swapchain image in an `*_SRGB` format makes that blit perform a linear -> sRGB encode on the
	// way in, so the encoding happens TWICE: the live window ends up ~3.6x too bright (washed-out
	// highlights, grey shadows), while `--capture-out` stays correct because `ReadbackTexture` reads
	// raw UNORM bytes with no format conversion. The swapchain MUST therefore be UNORM.
	//
	// Per the Vulkan spec a swapchain image conservatively "contains" sRGB-encoded values when its
	// color space is `SRGB_NONLINEAR`; UNORM storage with that color space is exactly what the
	// compositor expects, and it adds no conversion. An `*_SRGB` entry is only kept as a late
	// fallback for a surface that offers nothing else.
	const std::array<VkFormat, 4> Preferences = {
		VK_FORMAT_B8G8R8A8_UNORM,
		VK_FORMAT_R8G8B8A8_UNORM,
		VK_FORMAT_B8G8R8A8_SRGB,
		VK_FORMAT_R8G8B8A8_SRGB,
	};
	for (const VkFormat Preferred : Preferences)
	{
		for (const VkSurfaceFormatKHR& Available : Formats)
		{
			// A format the surface only offers together with another color space is UNUSABLE here:
			// skip it and keep walking the table instead of failing the whole window.
			if (Available.format != Preferred
				|| Available.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			{
				continue;
			}
			OutFormat     = Available.format;
			OutColorSpace = Available.colorSpace;
			return true;
		}
	}

	// No table entry is offered with the target color space: take what the surface reports first. The
	// swapchain still works; only the present blit's implicit conversion differs from the ideal above.
	OutFormat     = Formats[0].format;
	OutColorSpace = Formats[0].colorSpace;
	return true;
}

bool FVulkanSwapchain::ChoosePresentMode(int VSync, VkPresentModeKHR& OutMode) const
{
	OutMode = VK_PRESENT_MODE_FIFO_KHR; // Always supported by the specification.
	if (VSync != 0)
	{
		return true;
	}

	const VkPhysicalDevice PhysicalDevice = Context->GetPhysicalDevice();
	const VkSurfaceKHR     Surface        = Context->GetSurface();

	std::uint32_t Count = 0;
	if (vkGetPhysicalDeviceSurfacePresentModesKHR(PhysicalDevice, Surface, &Count, nullptr) != VK_SUCCESS
		|| Count == 0)
	{
		return false;
	}
	std::vector<VkPresentModeKHR> Modes(Count);
	if (vkGetPhysicalDeviceSurfacePresentModesKHR(PhysicalDevice, Surface, &Count, Modes.data())
		!= VK_SUCCESS)
	{
		return false;
	}

	const std::array<VkPresentModeKHR, 2> Preferences = {
		VK_PRESENT_MODE_MAILBOX_KHR,
		VK_PRESENT_MODE_IMMEDIATE_KHR,
	};
	for (const VkPresentModeKHR Preferred : Preferences)
	{
		if (std::find(Modes.begin(), Modes.end(), Preferred) != Modes.end())
		{
			OutMode = Preferred;
			return true;
		}
	}
	return true;
}

bool FVulkanSwapchain::Recreate(std::uint32_t Width, std::uint32_t Height, int VSync)
{
	DestroyObjects();

	if (Context == nullptr || Context->GetSurface() == VK_NULL_HANDLE)
	{
		return true;
	}

	// `0` in either dimension IS the minimized request: the platform publishes 0x0 for a minimized
	// Win32 window, and no swapchain may exist with a zero dimension.
	if (Width == 0 || Height == 0)
	{
		bMinimized = true;
		MAHO_LOG_INFO("RHI.Swapchain", "swapchain released (0x0 / minimized); present is skipped");
		return true;
	}
	return CreateObjects(Width, Height, VSync);
}

bool FVulkanSwapchain::CreateObjects(std::uint32_t Width, std::uint32_t Height, int VSync)
{
	const VkPhysicalDevice PhysicalDevice = Context->GetPhysicalDevice();
	const VkDevice         Device         = Context->GetDevice();
	const VkSurfaceKHR     Surface        = Context->GetSurface();

	VkSurfaceCapabilitiesKHR Capabilities{};
	if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(PhysicalDevice, Surface, &Capabilities) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Swapchain", "vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed");
		return false;
	}

	// 0x0 minimized defence: a minimized Win32 window reports a 0x0 extent, and no swapchain may have
	// a zero dimension. Nothing is created; the module simply skips acquire/present until it returns.
	if (Capabilities.currentExtent.width == 0 || Capabilities.currentExtent.height == 0)
	{
		bMinimized = true;
		Extent     = VkExtent2D{ 0, 0 };
		MAHO_LOG_INFO("RHI.Swapchain", "window minimized (surface extent 0x0); present is skipped");
		return true;
	}

	const VkExtent2D NewExtent = ChooseExtent(Capabilities, Width, Height);
	if (NewExtent.width == 0 || NewExtent.height == 0)
	{
		bMinimized = true;
		Extent     = VkExtent2D{ 0, 0 };
		MAHO_LOG_INFO("RHI.Swapchain", "requested extent 0x0; treating the window as minimized");
		return true;
	}

	VkFormat       NewFormat     = VK_FORMAT_UNDEFINED;
	VkColorSpaceKHR NewColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	if (!ChooseSurfaceFormat(NewFormat, NewColorSpace))
	{
		MAHO_LOG_ERROR("RHI.Swapchain", "surface reports no formats");
		return false;
	}

	VkPresentModeKHR PresentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (!ChoosePresentMode(VSync, PresentMode))
	{
		MAHO_LOG_ERROR("RHI.Swapchain", "surface reports no present modes");
		return false;
	}

	std::uint32_t ImageCount = Capabilities.minImageCount + 1;
	if (Capabilities.maxImageCount > 0 && ImageCount > Capabilities.maxImageCount)
	{
		ImageCount = Capabilities.maxImageCount;
	}

	VkSwapchainCreateInfoKHR CreateInfo{};
	CreateInfo.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	CreateInfo.surface          = Surface;
	CreateInfo.minImageCount    = ImageCount;
	CreateInfo.imageFormat      = NewFormat;
	CreateInfo.imageColorSpace  = NewColorSpace;
	CreateInfo.imageExtent      = NewExtent;
	CreateInfo.imageArrayLayers = 1;
	// Present is a blit into the swapchain image, so TRANSFER_DST is mandatory.
	CreateInfo.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	CreateInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	CreateInfo.preTransform     = Capabilities.currentTransform;
	CreateInfo.compositeAlpha   = ChooseCompositeAlpha(Capabilities.supportedCompositeAlpha);
	CreateInfo.presentMode      = PresentMode;
	CreateInfo.clipped          = VK_TRUE;
	CreateInfo.oldSwapchain     = VK_NULL_HANDLE;

	const VkResult Result = vkCreateSwapchainKHR(Device, &CreateInfo, nullptr, &Swapchain);
	if (Result != VK_SUCCESS)
	{
		Swapchain = VK_NULL_HANDLE;
		// A live drag can invalidate the surface between `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`
		// above and this call (the driver returns `currentExtent` for the size the window had a
		// millisecond ago). That is a TRANSIENT state, not a broken device: the caller keeps its resize
		// request armed and retries on the next frame with a freshly queried extent. Nothing is left
		// half-created here, and no partial object outlives the call.
		if (Result == VK_ERROR_OUT_OF_DATE_KHR || Result == VK_SUBOPTIMAL_KHR
			|| Result == VK_ERROR_SURFACE_LOST_KHR)
		{
			MAHO_LOG_INFO("RHI.Swapchain",
				"vkCreateSwapchainKHR({}x{}) hit a transient surface state: {} (retrying next frame)",
				NewExtent.width, NewExtent.height, static_cast<int>(Result));
		}
		else
		{
			MAHO_LOG_ERROR("RHI.Swapchain", "vkCreateSwapchainKHR({}x{}) failed: {}",
				NewExtent.width, NewExtent.height, static_cast<int>(Result));
		}
		DestroyObjects(); // idempotent: guarantees no stale format/extent is published for a dead swapchain
		return false;
	}

	std::uint32_t ActualCount = 0;
	if (vkGetSwapchainImagesKHR(Device, Swapchain, &ActualCount, nullptr) != VK_SUCCESS
		|| ActualCount == 0)
	{
		MAHO_LOG_ERROR("RHI.Swapchain", "vkGetSwapchainImagesKHR returned no images");
		DestroyObjects();
		return false;
	}
	Images.resize(ActualCount);
	if (vkGetSwapchainImagesKHR(Device, Swapchain, &ActualCount, Images.data()) != VK_SUCCESS)
	{
		DestroyObjects();
		return false;
	}
	Images.resize(ActualCount);

	Views.resize(ActualCount, VK_NULL_HANDLE);
	for (std::uint32_t Index = 0; Index < ActualCount; ++Index)
	{
		VkImageViewCreateInfo ViewInfo{};
		ViewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ViewInfo.image                           = Images[Index];
		ViewInfo.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
		ViewInfo.format                          = NewFormat;
		ViewInfo.components                      = VkComponentMapping{
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
		ViewInfo.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
		ViewInfo.subresourceRange.baseMipLevel   = 0;
		ViewInfo.subresourceRange.levelCount     = 1;
		ViewInfo.subresourceRange.baseArrayLayer = 0;
		ViewInfo.subresourceRange.layerCount     = 1;

		if (vkCreateImageView(Device, &ViewInfo, nullptr, &Views[Index]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Swapchain", "vkCreateImageView(swapchain image {}) failed", Index);
			DestroyObjects();
			return false;
		}
	}

	// One render-finished semaphore PER SWAPCHAIN IMAGE — never one per frame-in-flight slot.
	RenderFinishedSemaphores.resize(ActualCount, VK_NULL_HANDLE);
	VkSemaphoreCreateInfo SemaphoreInfo{};
	SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	for (std::uint32_t Index = 0; Index < ActualCount; ++Index)
	{
		if (vkCreateSemaphore(Device, &SemaphoreInfo, nullptr, &RenderFinishedSemaphores[Index])
			!= VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Swapchain", "vkCreateSemaphore(render finished {}) failed", Index);
			DestroyObjects();
			return false;
		}
	}

	Format      = NewFormat;
	ColorSpace  = NewColorSpace;
	Extent      = NewExtent;
	ActiveVSync = VSync;
	bMinimized  = false;

	MAHO_LOG_INFO("RHI.Swapchain", "created {}x{} ({} images, format={}, presentMode={}, vsync={})",
		Extent.width, Extent.height, ActualCount, static_cast<int>(Format),
		static_cast<int>(PresentMode), ActiveVSync);
	return true;
}

void FVulkanSwapchain::DestroyObjects()
{
	const VkDevice Device = (Context != nullptr) ? Context->GetDevice() : VK_NULL_HANDLE;

	if (Device != VK_NULL_HANDLE)
	{
		for (VkSemaphore Semaphore : RenderFinishedSemaphores)
		{
			if (Semaphore != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(Device, Semaphore, nullptr);
			}
		}
		for (VkImageView View : Views)
		{
			if (View != VK_NULL_HANDLE)
			{
				vkDestroyImageView(Device, View, nullptr);
			}
		}
		if (Swapchain != VK_NULL_HANDLE)
		{
			vkDestroySwapchainKHR(Device, Swapchain, nullptr);
		}
	}

	RenderFinishedSemaphores.clear();
	Views.clear();
	Images.clear();
	Swapchain    = VK_NULL_HANDLE;
	Format       = VK_FORMAT_UNDEFINED;
	Extent       = VkExtent2D{ 0, 0 };
	ActiveVSync  = 1;
	bMinimized   = false;
}

VkResult FVulkanSwapchain::Acquire(VkSemaphore Semaphore, std::uint32_t& OutImageIndex)
{
	OutImageIndex = 0;
	if (!IsValid())
	{
		return VK_ERROR_OUT_OF_DATE_KHR;
	}
	return vkAcquireNextImageKHR(Context->GetDevice(), Swapchain, UINT64_MAX, Semaphore,
		VK_NULL_HANDLE, &OutImageIndex);
}

VkResult FVulkanSwapchain::Present(VkQueue Queue, std::uint32_t ImageIndex)
{
	if (!IsValid() || ImageIndex >= RenderFinishedSemaphores.size())
	{
		return VK_ERROR_OUT_OF_DATE_KHR;
	}

	VkSemaphore   WaitSemaphore = RenderFinishedSemaphores[ImageIndex];
	VkSwapchainKHR SwapchainHandle = Swapchain;

	VkPresentInfoKHR PresentInfo{};
	PresentInfo.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	PresentInfo.waitSemaphoreCount = 1;
	PresentInfo.pWaitSemaphores    = &WaitSemaphore;
	PresentInfo.swapchainCount     = 1;
	PresentInfo.pSwapchains        = &SwapchainHandle;
	PresentInfo.pImageIndices      = &ImageIndex;

	return vkQueuePresentKHR(Queue, &PresentInfo);
}

VkImage FVulkanSwapchain::GetImage(std::uint32_t Index) const
{
	return Index < Images.size() ? Images[Index] : VK_NULL_HANDLE;
}

VkSemaphore FVulkanSwapchain::GetRenderFinishedSemaphore(std::uint32_t Index) const
{
	return Index < RenderFinishedSemaphores.size() ? RenderFinishedSemaphores[Index] : VK_NULL_HANDLE;
}

} // namespace Maho::RHI