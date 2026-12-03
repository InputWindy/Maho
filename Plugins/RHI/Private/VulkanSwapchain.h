/// @file
/// @brief `VkSurfaceKHR` / `VkSwapchainKHR` ownership: format & present-mode selection, dynamic
///        Resize, `r.VSync` hot switching, and the 0x0 minimized-window defence.
/// @note PRIVATE to `RHI.dll`. Every entry point runs on the RHI server thread; the caller guarantees
///       the device is idle before `Recreate` (the module does a `vkDeviceWaitIdle`).
/// @note `RenderFinishedSemaphores` is sized by `SwapchainImages.size()` — NEVER by the frame ring
///       depth `K`: a semaphore is signalled per PRESENTED IMAGE, and Vulkan 1.3 Validation reports a
///       hard error for a render-finished semaphore that is still signalled when it is re-waited.
#pragma once

#include "VulkanTypes.h"

#include <cstdint>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;

class FVulkanSwapchain
{
public:
	FVulkanSwapchain() = default;
	~FVulkanSwapchain();

	FVulkanSwapchain(const FVulkanSwapchain&)            = delete;
	FVulkanSwapchain& operator=(const FVulkanSwapchain&) = delete;

	/// @param InitialVSync The present mode the process resolved BEFORE the device was created
	///        (`r.VSync`); passing it in avoids creating a FIFO swapchain and then rebuilding it on the
	///        very first submit just because `r.VSync=0` was requested.
	void Initialize(FVulkanContext& InContext, std::uint32_t Width, std::uint32_t Height,
		int InitialVSync = 1);
	void Shutdown();

	/// @brief Destroys and rebuilds the swapchain at `Width` x `Height`.
	/// @note `0` in either dimension means MINIMIZED: the swapchain is released and `IsMinimized()`
	///       becomes true until a non-zero size is supplied again. That is the same state a minimized
	///       Win32 window produces (the platform publishes 0x0), so both paths share one defence.
	/// @return true when the swapchain is either valid again or legitimately minimized.
	bool Recreate(std::uint32_t Width, std::uint32_t Height, int VSync);

	[[nodiscard]] VkResult Acquire(VkSemaphore Semaphore, std::uint32_t& OutImageIndex);
	[[nodiscard]] VkResult Present(VkQueue Queue, std::uint32_t ImageIndex);

	[[nodiscard]] bool         IsValid() const noexcept { return Swapchain != VK_NULL_HANDLE && !bMinimized; }
	[[nodiscard]] bool         IsMinimized() const noexcept { return bMinimized; }
	[[nodiscard]] VkFormat     GetFormat() const noexcept { return Format; }
	[[nodiscard]] VkExtent2D   GetExtent() const noexcept { return Extent; }
	[[nodiscard]] int          GetVSync() const noexcept { return ActiveVSync; }
	[[nodiscard]] std::size_t  GetImageCount() const noexcept { return Images.size(); }
	[[nodiscard]] VkImage      GetImage(std::uint32_t Index) const;
	[[nodiscard]] VkSemaphore  GetRenderFinishedSemaphore(std::uint32_t Index) const;

private:
	void DestroyObjects();
	[[nodiscard]] bool CreateObjects(std::uint32_t Width, std::uint32_t Height, int VSync);
	[[nodiscard]] bool ChooseSurfaceFormat(VkFormat& OutFormat, VkColorSpaceKHR& OutColorSpace) const;
	[[nodiscard]] bool ChoosePresentMode(int VSync, VkPresentModeKHR& OutMode) const;

	FVulkanContext* Context = nullptr;

	VkSwapchainKHR Swapchain     = VK_NULL_HANDLE;
	VkFormat       Format        = VK_FORMAT_UNDEFINED;
	VkColorSpaceKHR ColorSpace   = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	VkExtent2D     Extent{ 0, 0 };
	int            ActiveVSync   = 1;
	bool           bMinimized    = false;

	std::vector<VkImage>     Images;
	std::vector<VkImageView> Views;
	std::vector<VkSemaphore> RenderFinishedSemaphores;
};

} // namespace Maho::RHI