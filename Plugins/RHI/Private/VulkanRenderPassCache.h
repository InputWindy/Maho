/// @file
/// @brief `VkRenderPass` / `VkFramebuffer` cache for the `Mobile` tier (`FVulkanRenderPassCache`).
/// @note PRIVATE to `RHI.dll`, and completely invisible above it: the upper layer always describes a
///       frame with `FRHIRenderingInfo` (the Dynamic Rendering vocabulary). This cache synthesises the
///       legacy objects underneath that description, so one renderer source works on both tiers.
/// @note The layout invariant is what keeps the two tiers semantically identical: because the caller
///       has already transitioned every attachment to `COLOR_ATTACHMENT_OPTIMAL` /
///       `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` before `BeginRendering`, every cached render pass uses
///       exactly those as both `initialLayout` and `finalLayout`. Entering and leaving the render pass
///       therefore never moves an image, so neither `LoadOp::Clear` nor `LoadOp::Load` can produce a
///       layout mismatch against the Dynamic Rendering path.
#pragma once

#include "VulkanTypes.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>

namespace Maho::RHI
{

/// @brief Identity of a `VkRenderPass`: attachment formats AND per-attachment load/store ops.
struct FVulkanRenderPassKey
{
	std::uint32_t       ColorCount = 0;
	VkFormat            ColorFormats[KMaxColorAttachments]{};
	VkAttachmentLoadOp  ColorLoadOps[KMaxColorAttachments]{};
	VkAttachmentStoreOp ColorStoreOps[KMaxColorAttachments]{};
	bool                bHasDepth     = false;
	VkFormat            DepthFormat   = VK_FORMAT_UNDEFINED;
	VkAttachmentLoadOp  DepthLoadOp   = VK_ATTACHMENT_LOAD_OP_LOAD;
	VkAttachmentStoreOp DepthStoreOp  = VK_ATTACHMENT_STORE_OP_STORE;

	[[nodiscard]] bool operator==(const FVulkanRenderPassKey& Other) const noexcept;
};

struct FVulkanRenderPassKeyHash
{
	[[nodiscard]] std::size_t operator()(const FVulkanRenderPassKey& Key) const noexcept;
};

/// @brief Identity of a `VkFramebuffer`: render pass + attachment views + extent.
struct FVulkanFramebufferKey
{
	VkRenderPass  RenderPass = VK_NULL_HANDLE;
	std::uint32_t ViewCount  = 0;
	VkImageView   Views[KMaxColorAttachments + 1]{};
	std::uint32_t Width      = 0;
	std::uint32_t Height     = 0;

	[[nodiscard]] bool operator==(const FVulkanFramebufferKey& Other) const noexcept;
};

struct FVulkanFramebufferKeyHash
{
	[[nodiscard]] std::size_t operator()(const FVulkanFramebufferKey& Key) const noexcept;
};

class FVulkanRenderPassCache
{
public:
	FVulkanRenderPassCache() = default;
	~FVulkanRenderPassCache();

	FVulkanRenderPassCache(const FVulkanRenderPassCache&)            = delete;
	FVulkanRenderPassCache& operator=(const FVulkanRenderPassCache&) = delete;

	void Initialize(VkDevice InDevice);
	void Shutdown();

	/// @brief Exact render pass for one `BeginRendering` description (load/store ops included).
	[[nodiscard]] VkRenderPass GetOrCreateRenderPass(const FVulkanRenderPassKey& Key);

	/// @brief Format-compatible render pass for `vkCreateGraphicsPipelines` on the Mobile tier.
	///        Vulkan render-pass compatibility only depends on attachment formats and sample count, so
	///        the load/store ops of the concrete pass are irrelevant here.
	[[nodiscard]] VkRenderPass GetOrCreateCompatibleRenderPass(VkFormat ColorFormat, VkFormat DepthFormat);

	[[nodiscard]] VkFramebuffer GetOrCreateFramebuffer(VkRenderPass RenderPass,
		std::span<const VkImageView> Views, std::uint32_t Width, std::uint32_t Height);

	/// @brief Drops every cached framebuffer referencing `View`.
	/// @note Called whenever a texture is ACTUALLY destroyed. Drivers recycle `VkImageView` handle
	///       values, so a stale cache entry would silently be a false hit on a brand-new view.
	void InvalidateImageView(VkImageView View);

	[[nodiscard]] std::size_t GetRenderPassCount() const;
	[[nodiscard]] std::size_t GetFramebufferCount() const;

private:
	[[nodiscard]] VkRenderPass CreateRenderPassObject(const FVulkanRenderPassKey& Key) const;

	VkDevice Device = VK_NULL_HANDLE;

	mutable std::mutex RenderPassMutex;
	mutable std::mutex FramebufferMutex;

	std::unordered_map<FVulkanRenderPassKey, VkRenderPass, FVulkanRenderPassKeyHash>    RenderPasses;
	std::unordered_map<FVulkanFramebufferKey, VkFramebuffer, FVulkanFramebufferKeyHash> Framebuffers;
};

} // namespace Maho::RHI