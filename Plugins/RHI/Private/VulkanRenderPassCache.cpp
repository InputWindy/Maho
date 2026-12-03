/// @file
/// @brief Mobile-tier `VkRenderPass` / `VkFramebuffer` cache implementation, keyed exactly by the
///        attachment description the Dynamic Rendering path receives.

#include "VulkanRenderPassCache.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

void HashCombine(std::size_t& Seed, std::size_t Value) noexcept
{
	Seed ^= Value + 0x9E3779B97F4A7C15ull + (Seed << 6) + (Seed >> 2);
}

} // namespace

bool FVulkanRenderPassKey::operator==(const FVulkanRenderPassKey& Other) const noexcept
{
	if (ColorCount != Other.ColorCount || bHasDepth != Other.bHasDepth)
	{
		return false;
	}
	for (std::uint32_t Index = 0; Index < ColorCount && Index < KMaxColorAttachments; ++Index)
	{
		if (ColorFormats[Index] != Other.ColorFormats[Index]
			|| ColorLoadOps[Index] != Other.ColorLoadOps[Index]
			|| ColorStoreOps[Index] != Other.ColorStoreOps[Index])
		{
			return false;
		}
	}
	if (bHasDepth)
	{
		if (DepthFormat != Other.DepthFormat || DepthLoadOp != Other.DepthLoadOp
			|| DepthStoreOp != Other.DepthStoreOp)
		{
			return false;
		}
	}
	return true;
}

std::size_t FVulkanRenderPassKeyHash::operator()(const FVulkanRenderPassKey& Key) const noexcept
{
	std::size_t Seed = static_cast<std::size_t>(Key.ColorCount);
	HashCombine(Seed, Key.bHasDepth ? 0x9E37u : 0x1u);
	for (std::uint32_t Index = 0; Index < Key.ColorCount && Index < KMaxColorAttachments; ++Index)
	{
		HashCombine(Seed, static_cast<std::size_t>(Key.ColorFormats[Index]));
		HashCombine(Seed, static_cast<std::size_t>(Key.ColorLoadOps[Index]));
		HashCombine(Seed, static_cast<std::size_t>(Key.ColorStoreOps[Index]));
	}
	if (Key.bHasDepth)
	{
		HashCombine(Seed, static_cast<std::size_t>(Key.DepthFormat));
		HashCombine(Seed, static_cast<std::size_t>(Key.DepthLoadOp));
		HashCombine(Seed, static_cast<std::size_t>(Key.DepthStoreOp));
	}
	return Seed;
}

bool FVulkanFramebufferKey::operator==(const FVulkanFramebufferKey& Other) const noexcept
{
	if (RenderPass != Other.RenderPass || ViewCount != Other.ViewCount
		|| Width != Other.Width || Height != Other.Height)
	{
		return false;
	}
	for (std::uint32_t Index = 0; Index < ViewCount && Index < KMaxColorAttachments + 1; ++Index)
	{
		if (Views[Index] != Other.Views[Index])
		{
			return false;
		}
	}
	return true;
}

std::size_t FVulkanFramebufferKeyHash::operator()(const FVulkanFramebufferKey& Key) const noexcept
{
	std::size_t Seed = reinterpret_cast<std::size_t>(Key.RenderPass);
	HashCombine(Seed, static_cast<std::size_t>(Key.ViewCount));
	for (std::uint32_t Index = 0; Index < Key.ViewCount && Index < KMaxColorAttachments + 1; ++Index)
	{
		HashCombine(Seed, reinterpret_cast<std::size_t>(Key.Views[Index]));
	}
	HashCombine(Seed, static_cast<std::size_t>(Key.Width));
	HashCombine(Seed, static_cast<std::size_t>(Key.Height));
	return Seed;
}

FVulkanRenderPassCache::~FVulkanRenderPassCache()
{
	Shutdown();
}

void FVulkanRenderPassCache::Initialize(VkDevice InDevice)
{
	Shutdown();
	Device = InDevice;
}

void FVulkanRenderPassCache::Shutdown()
{
	{
		std::lock_guard Lock(FramebufferMutex);
		if (Device != VK_NULL_HANDLE)
		{
			for (const auto& Entry : Framebuffers)
			{
				if (Entry.second != VK_NULL_HANDLE)
				{
					vkDestroyFramebuffer(Device, Entry.second, nullptr);
				}
			}
		}
		Framebuffers.clear();
	}
	{
		std::lock_guard Lock(RenderPassMutex);
		if (Device != VK_NULL_HANDLE)
		{
			for (const auto& Entry : RenderPasses)
			{
				if (Entry.second != VK_NULL_HANDLE)
				{
					vkDestroyRenderPass(Device, Entry.second, nullptr);
				}
			}
		}
		RenderPasses.clear();
	}
	Device = VK_NULL_HANDLE;
}

VkRenderPass FVulkanRenderPassCache::CreateRenderPassObject(const FVulkanRenderPassKey& Key) const
{
	if (Device == VK_NULL_HANDLE)
	{
		return VK_NULL_HANDLE;
	}

	const std::uint32_t ColorCount = (std::min)(Key.ColorCount, KMaxColorAttachments);
	const bool          bHasDepth  = Key.bHasDepth;

	std::array<VkAttachmentDescription, KMaxColorAttachments + 1> Attachments{};
	std::array<VkAttachmentReference, KMaxColorAttachments>       ColorReferences{};
	VkAttachmentReference                                         DepthReference{};

	std::uint32_t AttachmentCount = 0;
	for (std::uint32_t Index = 0; Index < ColorCount; ++Index)
	{
		VkAttachmentDescription& Attachment = Attachments[AttachmentCount];
		Attachment.flags          = 0;
		Attachment.format         = Key.ColorFormats[Index];
		Attachment.samples        = VK_SAMPLE_COUNT_1_BIT;
		Attachment.loadOp         = Key.ColorLoadOps[Index];
		Attachment.storeOp        = Key.ColorStoreOps[Index];
		Attachment.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		Attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		// The caller already transitioned the image before BeginRendering: no implicit transition.
		Attachment.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		Attachment.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		ColorReferences[Index] = VkAttachmentReference{ AttachmentCount, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
		++AttachmentCount;
	}

	if (bHasDepth)
	{
		VkAttachmentDescription& Attachment = Attachments[AttachmentCount];
		Attachment.flags          = 0;
		Attachment.format         = Key.DepthFormat;
		Attachment.samples        = VK_SAMPLE_COUNT_1_BIT;
		Attachment.loadOp         = Key.DepthLoadOp;
		Attachment.storeOp        = Key.DepthStoreOp;
		Attachment.stencilLoadOp  = Key.DepthLoadOp;
		Attachment.stencilStoreOp = Key.DepthStoreOp;
		Attachment.initialLayout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		Attachment.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		DepthReference = VkAttachmentReference{ AttachmentCount, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
		++AttachmentCount;
	}

	VkSubpassDescription Subpass{};
	Subpass.flags                   = 0;
	Subpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
	Subpass.inputAttachmentCount    = 0;
	Subpass.pInputAttachments       = nullptr;
	Subpass.colorAttachmentCount    = ColorCount;
	Subpass.pColorAttachments       = ColorCount > 0 ? ColorReferences.data() : nullptr;
	Subpass.pResolveAttachments     = nullptr;
	Subpass.pDepthStencilAttachment = bHasDepth ? &DepthReference : nullptr;
	Subpass.preserveAttachmentCount = 0;
	Subpass.pPreserveAttachments    = nullptr;

	// One EXTERNAL -> subpass dependency: it orders the caller's explicit layout transition against the
	// attachment writes inside the pass (the pass itself performs no transition at all).
	VkSubpassDependency Dependency{};
	Dependency.srcSubpass      = VK_SUBPASS_EXTERNAL;
	Dependency.dstSubpass      = 0;
	Dependency.srcStageMask    = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		| VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
	Dependency.dstStageMask    = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		| VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
	Dependency.srcAccessMask   = 0;
	Dependency.dstAccessMask   = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
		| VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	Dependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

	VkRenderPassCreateInfo CreateInfo{};
	CreateInfo.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	CreateInfo.attachmentCount = AttachmentCount;
	CreateInfo.pAttachments    = Attachments.data();
	CreateInfo.subpassCount    = 1;
	CreateInfo.pSubpasses      = &Subpass;
	CreateInfo.dependencyCount = 1;
	CreateInfo.pDependencies   = &Dependency;

	VkRenderPass RenderPass = VK_NULL_HANDLE;
	const VkResult Result   = vkCreateRenderPass(Device, &CreateInfo, nullptr, &RenderPass);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.RenderPassCache",
			"vkCreateRenderPass failed (colors={} depth={} result={})",
			ColorCount, bHasDepth, static_cast<int>(Result));
		return VK_NULL_HANDLE;
	}
	return RenderPass;
}

VkRenderPass FVulkanRenderPassCache::GetOrCreateRenderPass(const FVulkanRenderPassKey& Key)
{
	std::lock_guard Lock(RenderPassMutex);

	if (const auto It = RenderPasses.find(Key); It != RenderPasses.end())
	{
		return It->second;
	}

	VkRenderPass RenderPass = CreateRenderPassObject(Key);
	if (RenderPass != VK_NULL_HANDLE)
	{
		RenderPasses.emplace(Key, RenderPass);
	}
	return RenderPass;
}

VkRenderPass FVulkanRenderPassCache::GetOrCreateCompatibleRenderPass(VkFormat ColorFormat,
	VkFormat DepthFormat)
{
	FVulkanRenderPassKey Key{};
	Key.ColorCount            = ColorFormat == VK_FORMAT_UNDEFINED ? 0u : 1u;
	Key.ColorFormats[0]       = ColorFormat;
	Key.ColorLoadOps[0]       = VK_ATTACHMENT_LOAD_OP_LOAD;
	Key.ColorStoreOps[0]      = VK_ATTACHMENT_STORE_OP_STORE;
	Key.bHasDepth             = DepthFormat != VK_FORMAT_UNDEFINED;
	Key.DepthFormat           = DepthFormat;
	Key.DepthLoadOp           = VK_ATTACHMENT_LOAD_OP_LOAD;
	Key.DepthStoreOp          = VK_ATTACHMENT_STORE_OP_STORE;
	return GetOrCreateRenderPass(Key);
}

VkFramebuffer FVulkanRenderPassCache::GetOrCreateFramebuffer(VkRenderPass RenderPass,
	std::span<const VkImageView> Views, std::uint32_t Width, std::uint32_t Height)
{
	if (RenderPass == VK_NULL_HANDLE || Views.empty() || Views.size() > KMaxColorAttachments + 1)
	{
		return VK_NULL_HANDLE;
	}

	FVulkanFramebufferKey Key{};
	Key.RenderPass = RenderPass;
	Key.ViewCount  = static_cast<std::uint32_t>(Views.size());
	Key.Width      = Width;
	Key.Height     = Height;
	for (std::size_t Index = 0; Index < Views.size(); ++Index)
	{
		Key.Views[Index] = Views[Index];
	}

	std::lock_guard Lock(FramebufferMutex);
	if (const auto It = Framebuffers.find(Key); It != Framebuffers.end())
	{
		return It->second;
	}

	if (Device == VK_NULL_HANDLE)
	{
		return VK_NULL_HANDLE;
	}

	VkFramebufferCreateInfo CreateInfo{};
	CreateInfo.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	CreateInfo.renderPass      = RenderPass;
	CreateInfo.attachmentCount = static_cast<std::uint32_t>(Views.size());
	CreateInfo.pAttachments    = Views.data();
	CreateInfo.width           = Width;
	CreateInfo.height          = Height;
	CreateInfo.layers          = 1;

	VkFramebuffer Framebuffer = VK_NULL_HANDLE;
	const VkResult Result = vkCreateFramebuffer(Device, &CreateInfo, nullptr, &Framebuffer);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.RenderPassCache",
			"vkCreateFramebuffer failed ({}x{}, views={}, result={})",
			Width, Height, Views.size(), static_cast<int>(Result));
		return VK_NULL_HANDLE;
	}

	Framebuffers.emplace(Key, Framebuffer);
	return Framebuffer;
}

void FVulkanRenderPassCache::InvalidateImageView(VkImageView View)
{
	if (View == VK_NULL_HANDLE || Device == VK_NULL_HANDLE)
	{
		return;
	}

	std::lock_guard Lock(FramebufferMutex);
	for (auto It = Framebuffers.begin(); It != Framebuffers.end();)
	{
		const FVulkanFramebufferKey& Key = It->first;
		bool                         bReferenced = false;
		for (std::uint32_t Index = 0; Index < Key.ViewCount && Index < KMaxColorAttachments + 1; ++Index)
		{
			if (Key.Views[Index] == View)
			{
				bReferenced = true;
				break;
			}
		}

		if (!bReferenced)
		{
			++It;
			continue;
		}

		if (It->second != VK_NULL_HANDLE)
		{
			vkDestroyFramebuffer(Device, It->second, nullptr);
		}
		It = Framebuffers.erase(It);
	}
}

std::size_t FVulkanRenderPassCache::GetRenderPassCount() const
{
	std::lock_guard Lock(RenderPassMutex);
	return RenderPasses.size();
}

std::size_t FVulkanRenderPassCache::GetFramebufferCount() const
{
	std::lock_guard Lock(FramebufferMutex);
	return Framebuffers.size();
}

} // namespace Maho::RHI