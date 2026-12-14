/// @file
/// @brief Resource creation, Set 0 descriptor-set layout cache, and the two-cycle deferred-destruction
///        ring that keeps the GPU from ever touching a freed `VkBuffer` / `VkImage` / `VkPipeline`.

#include "VulkanResources.h"

#include "VulkanContext.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

[[nodiscard]] VmaAllocationCreateInfo MakeHostVisibleAllocation(bool bSequential)
{
	VmaAllocationCreateInfo CreateInfo{};
	CreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	CreateInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT
		| (bSequential ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
					   : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
	return CreateInfo;
}

[[nodiscard]] VmaAllocationCreateInfo MakeDeviceLocalAllocation()
{
	VmaAllocationCreateInfo CreateInfo{};
	CreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	return CreateInfo;
}

/// @brief The four formats `ReadbackTexture` may copy out as tightly packed RGBA8 rows.
///
/// An EXPLICIT list, never `GetFormatBytesPerPixel(...) == 4`: `R32_SFloat`, `R16G16_SFloat` and
/// `R32_UInt` are all 4 bytes per pixel, and letting one of them through would hand a caller an
/// image-shaped blob of float / integer bits instead of rejecting the capture.
[[nodiscard]] bool IsCapturableRgba8Format(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:
	case ERHIFormat::R8G8B8A8_SRGB:
	case ERHIFormat::B8G8R8A8_UNorm:
	case ERHIFormat::B8G8R8A8_SRGB:
		return true;
	default:
		break;
	}
	return false;
}

} // namespace

/// @brief Bytes per pixel of the color formats a CPU-side pixel copy can address (`0` == this format
///        cannot be uploaded from / copied to host pixel data at all, e.g. a depth format).
///
/// Defined OUTSIDE the anonymous namespace (declared in `VulkanTypes.h`) because the recording path
/// sizes a `CopyBufferToTexture`'s transfer and enforces the texel-block alignment of its source offset
/// with the very same table: one answer for both the blocking one-shot upload and the frame-recorded
/// copy, so the two can never disagree about a format's texel size.
///
/// @note The two integer formats are deliberately NOT part of `IsCapturableRgba8Format` above: a
///       `R32_UInt` page table copied out as "RGBA8" would hand a caller four meaningless bytes per entry.
[[nodiscard]] std::uint32_t GetFormatBytesPerPixel(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:
	case ERHIFormat::R8G8B8A8_SRGB:
	case ERHIFormat::B8G8R8A8_UNorm:
	case ERHIFormat::B8G8R8A8_SRGB:
		return 4;
	case ERHIFormat::R16G16B16A16_SFloat:
		return 8;
	case ERHIFormat::R8_UNorm:
		return 1;
	case ERHIFormat::R16_SFloat:
		return 2;
	case ERHIFormat::R32_SFloat:
		return 4;
	case ERHIFormat::R16G16_SFloat:
		return 4;
	case ERHIFormat::R32_UInt:
		return 4; // VT page table entry / packed index
	case ERHIFormat::R32G32_UInt:
		return 8; // visibility buffer {InstanceId, PackedTri}
	case ERHIFormat::D32_SFloat:
	case ERHIFormat::D24_UNorm_S8_UInt:
	case ERHIFormat::Unknown:
		break;
	}
	return 0;
}

FVulkanResourceManager::~FVulkanResourceManager()
{
	Shutdown();
}

std::uint64_t FVulkanResourceManager::LiveResourceCount() const
{
	// The four pools are the ONLY holders of a live handle (every `Create*` inserts into exactly one of
	// them and every `Destroy*` removes from it), so their sizes ARE what the device still owns. Read one
	// after the other: a creation racing this call can make the sum briefly disagree with any single
	// instant, which is harmless for a gate that compares two samples across a frame window.
	return static_cast<std::uint64_t>(Buffers.LiveCount())
		+ static_cast<std::uint64_t>(Textures.LiveCount())
		+ static_cast<std::uint64_t>(Pipelines.LiveCount())
		+ static_cast<std::uint64_t>(ComputePipelines.LiveCount());
}

void FVulkanResourceManager::Initialize(FVulkanContext& InContext, std::size_t FramesInFlight)
{
	Shutdown();

	Context         = &InContext;
	Device          = InContext.GetDevice();
	Allocator       = InContext.GetAllocator();

	const std::size_t Slots = (std::max)(std::size_t{ 1 }, FramesInFlight);
	Pending.assign(Slots, {});
	Quarantine.assign(Slots, {});
	ActiveSlot = 0;

	// The Set 0 layouts are created LAZILY (on the first pipeline that declares a shape), so there is
	// nothing to pre-create here; the samplers and the one-shot upload machinery still are.
	if (!CreateSamplers())
	{
		MAHO_LOG_ERROR("RHI.Resources", "the four built-in samplers could not be created");
	}
	if (!CreateUploadPool())
	{
		MAHO_LOG_ERROR("RHI.Resources", "upload command pool creation failed");
	}
	if (Context->Capabilities().bBindless && !CreateBindlessTable())
	{
		MAHO_LOG_ERROR("RHI.Resources", "global Set 1 bindless table creation failed");
	}
}

VkDescriptorSetLayout FVulkanResourceManager::GetSetLayout(std::uint32_t UniformBindingCount,
	std::uint32_t SampledTextureBindingCount, std::uint32_t StorageBufferBindingCount,
	std::uint32_t StorageImageBindingCount) const
{
	const std::uint32_t Uniforms = (std::min)(UniformBindingCount, KMaxUniformBindings);
	const std::uint32_t Sampled  = (std::min)(SampledTextureBindingCount, KMaxSampledTextureBindings);
	const std::uint32_t Storage  = (std::min)(StorageBufferBindingCount, KMaxStorageBufferBindings);
	const std::uint32_t Images   = (std::min)(StorageImageBindingCount, KMaxStorageImageBindings);

	// Every count is clamped to its `KMax*` ceiling, and the largest of those is 8 (`KMaxStorageBufferBindings`):
	// each field still fits in one byte, so the four counts never alias in the pack.
	const std::uint64_t Key = static_cast<std::uint64_t>(Uniforms)
		| (static_cast<std::uint64_t>(Sampled) << 8)
		| (static_cast<std::uint64_t>(Storage) << 16)
		| (static_cast<std::uint64_t>(Images) << 24);

	{
		const std::lock_guard Lock(SetLayoutMutex);
		if (const auto Existing = SetLayouts.find(Key); Existing != SetLayouts.end())
		{
			return Existing->second;
		}
	}

	// Build it OUTSIDE the lock (a `vkCreateDescriptorSetLayout` is not re-entrant work we want to
	// serialise), then insert-if-absent so two threads racing on the same shape still end up sharing
	// exactly one object: the loser destroys what it built.
	std::vector<VkDescriptorSetLayoutBinding> Bindings;
	Bindings.reserve(KSet0BindingCount);

	// Set 0 is ONE table with four fixed groups; the stage mask names every bind point that may touch
	// it, so the very same layout is legal on a graphics pipeline, a compute pipeline, or both.
	const VkShaderStageFlags StageFlags =
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

	for (std::uint32_t Binding = 0; Binding < Uniforms; ++Binding)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = Binding;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Sampled; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KMaxUniformBindings + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Storage; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KStorageBufferBindingBase + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Images; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KStorageImageBindingBase + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}

	VkDescriptorSetLayoutCreateInfo CreateInfo{};
	CreateInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	CreateInfo.bindingCount = static_cast<std::uint32_t>(Bindings.size());
	CreateInfo.pBindings    = Bindings.empty() ? nullptr : Bindings.data();

	VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
	if (vkCreateDescriptorSetLayout(Device, &CreateInfo, nullptr, &Layout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"vkCreateDescriptorSetLayout(u={}, s={}, sb={}, si={}) failed", Uniforms, Sampled, Storage,
			Images);
		return VK_NULL_HANDLE;
	}

	const std::lock_guard Lock(SetLayoutMutex);
	const auto [It, bInserted] = SetLayouts.emplace(Key, Layout);
	if (!bInserted)
	{
		vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
		return It->second;
	}
	MAHO_LOG_INFO("RHI.Resources", "Set 0 layout created for (u={}, s={}, sb={}, si={}) — {} cached",
		Uniforms, Sampled, Storage, Images, SetLayouts.size());
	return Layout;
}

std::uint32_t FVulkanResourceManager::GetSharedQueueFamilies(
	std::array<std::uint32_t, 2>& OutFamilies, bool bComputeCapableUse) const noexcept
{
	OutFamilies = { UINT32_MAX, UINT32_MAX };
	if (Context == nullptr || !bComputeCapableUse || !Context->HasDedicatedComputeQueue())
	{
		return 0;
	}

	const std::uint32_t GraphicsFamily = Context->GetGraphicsFamily();
	const std::uint32_t ComputeFamily  = Context->GetComputeFamily();
	if (GraphicsFamily == UINT32_MAX || ComputeFamily == UINT32_MAX
		|| GraphicsFamily == ComputeFamily)
	{
		return 0;
	}

	OutFamilies[0] = GraphicsFamily;
	OutFamilies[1] = ComputeFamily;
	return 2;
}

bool FVulkanResourceManager::CreateSamplers()
{
	struct FSamplerState
	{
		VkFilter             Filter;
		VkSamplerAddressMode AddressMode;
		/// @brief `true` requests anisotropic filtering (falls back to isotropic when unsupported).
		bool                 bAnisotropic;
	};
	const std::array<FSamplerState, 6> States = {
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, false },        // LinearRepeat
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false }, // LinearClamp
		FSamplerState{ VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT, false },       // NearestRepeat
		FSamplerState{ VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false },// NearestClamp
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, true },         // LinearRepeatAniso
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, true },  // LinearClampAniso
	};

	// Anisotropy is a device FEATURE that `CreateLogicalDevice` requests only when the probe proved it,
	// so the two anisotropic states degrade to their isotropic twins on hardware without it instead of
	// creating an invalid sampler (which is a validation error, not a soft failure).
	const bool  bCanAnisotropize = (Context != nullptr) && Context->Support().bSamplerAnisotropy;
	const float MaxAnisotropy    = bCanAnisotropize
		? (std::min)(8.0f, Context->Support().MaxSamplerAnisotropy)
		: 1.0f;

	for (std::size_t Index = 0; Index < States.size(); ++Index)
	{
		const bool bAniso = States[Index].bAnisotropic && bCanAnisotropize && MaxAnisotropy > 1.0f;

		VkSamplerCreateInfo CreateInfo{};
		CreateInfo.sType                   = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		CreateInfo.magFilter               = States[Index].Filter;
		CreateInfo.minFilter               = States[Index].Filter;
		CreateInfo.mipmapMode              = (States[Index].Filter == VK_FILTER_LINEAR)
			? VK_SAMPLER_MIPMAP_MODE_LINEAR
			: VK_SAMPLER_MIPMAP_MODE_NEAREST;
		CreateInfo.addressModeU            = States[Index].AddressMode;
		CreateInfo.addressModeV            = States[Index].AddressMode;
		CreateInfo.addressModeW            = States[Index].AddressMode;
		CreateInfo.mipLodBias              = 0.0f;
		CreateInfo.anisotropyEnable        = bAniso ? VK_TRUE : VK_FALSE;
		CreateInfo.maxAnisotropy           = bAniso ? MaxAnisotropy : 1.0f;
		CreateInfo.compareEnable           = VK_FALSE;
		CreateInfo.compareOp               = VK_COMPARE_OP_ALWAYS;
		CreateInfo.minLod                  = 0.0f;
		CreateInfo.maxLod                  = VK_LOD_CLAMP_NONE;
		CreateInfo.borderColor             = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
		CreateInfo.unnormalizedCoordinates = VK_FALSE;

		if (vkCreateSampler(Device, &CreateInfo, nullptr, &Samplers[Index]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkCreateSampler failed for built-in sampler {}",
				static_cast<int>(Index));
			return false;
		}
	}

	MAHO_LOG_INFO("RHI.Resources", "{} built-in samplers ready (anisotropic filtering {})",
		States.size(), bCanAnisotropize ? "ON" : "unavailable, isotropic fallback");
	return true;
}

bool FVulkanResourceManager::CreateUploadPool()
{
	VkCommandPoolCreateInfo PoolInfo{};
	PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	PoolInfo.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
		| VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	PoolInfo.queueFamilyIndex = Context->GetGraphicsFamily();
	if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &UploadCommandPool) != VK_SUCCESS)
	{
		UploadCommandPool = VK_NULL_HANDLE;
		return false;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	if (vkCreateFence(Device, &FenceInfo, nullptr, &UploadFence) != VK_SUCCESS)
	{
		UploadFence = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

bool FVulkanResourceManager::CreateBindlessTable()
{
	if (Device == VK_NULL_HANDLE || Context == nullptr || !Context->Capabilities().bBindless)
	{
		return false;
	}

	VkDescriptorSetLayoutBinding Binding{};
	Binding.binding         = 0;
	Binding.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	Binding.descriptorCount = KMaxBindlessTextures;
	Binding.stageFlags      = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
		| VK_SHADER_STAGE_COMPUTE_BIT;

	const VkDescriptorBindingFlags BindingFlags =
		VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;

	VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
	FlagsInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
	FlagsInfo.bindingCount  = 1;
	FlagsInfo.pBindingFlags = &BindingFlags;

	VkDescriptorSetLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	LayoutInfo.pNext        = &FlagsInfo;
	LayoutInfo.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	LayoutInfo.bindingCount = 1;
	LayoutInfo.pBindings    = &Binding;

	if (vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &BindlessSetLayout) != VK_SUCCESS)
	{
		BindlessSetLayout = VK_NULL_HANDLE;
		return false;
	}

	VkDescriptorPoolSize PoolSize{};
	PoolSize.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	PoolSize.descriptorCount = KMaxBindlessTextures;

	VkDescriptorPoolCreateInfo PoolInfo{};
	PoolInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	PoolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
	PoolInfo.maxSets       = 1;
	PoolInfo.poolSizeCount = 1;
	PoolInfo.pPoolSizes    = &PoolSize;

	if (vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &BindlessDescriptorPool) != VK_SUCCESS)
	{
		DestroyBindlessTable();
		return false;
	}

	VkDescriptorSetAllocateInfo AllocInfo{};
	AllocInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	AllocInfo.descriptorPool     = BindlessDescriptorPool;
	AllocInfo.descriptorSetCount = 1;
	AllocInfo.pSetLayouts        = &BindlessSetLayout;

	if (vkAllocateDescriptorSets(Device, &AllocInfo, &BindlessDescriptorSet) != VK_SUCCESS)
	{
		DestroyBindlessTable();
		return false;
	}

	{
		const std::lock_guard Lock(BindlessMutex);
		BindlessOccupied.assign(KMaxBindlessTextures, false);
		BindlessFreeList.clear();
		BindlessNextSlot = 0;
	}
	MAHO_LOG_INFO("RHI.Resources", "Set 1 global bindless texture table ready ({} slots)",
		KMaxBindlessTextures);
	return true;
}

void FVulkanResourceManager::DestroyBindlessTable()
{
	if (Device != VK_NULL_HANDLE)
	{
		if (BindlessDescriptorPool != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorPool(Device, BindlessDescriptorPool, nullptr);
		}
		if (BindlessSetLayout != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(Device, BindlessSetLayout, nullptr);
		}
	}
	BindlessDescriptorSet  = VK_NULL_HANDLE;
	BindlessDescriptorPool = VK_NULL_HANDLE;
	BindlessSetLayout      = VK_NULL_HANDLE;
	{
		const std::lock_guard Lock(BindlessMutex);
		BindlessOccupied.clear();
		BindlessFreeList.clear();
		BindlessNextSlot = 0;
	}
}

std::uint32_t FVulkanResourceManager::RegisterBindlessTexture(FRHITextureHandle Handle,
	ERHISamplerType Sampler)
{
	if (Device == VK_NULL_HANDLE || BindlessDescriptorSet == VK_NULL_HANDLE)
	{
		return KInvalidBindlessIndex;
	}

	FVulkanTexture Texture;
	if (!Textures.Get(Handle, Texture) || Texture.View == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"RegisterBindlessTexture rejected stale or unsampleable handle ({}/{})", Handle.Index,
			Handle.Generation);
		return KInvalidBindlessIndex;
	}

	const VkSampler VkSamplerHandle = GetSampler(Sampler);
	if (VkSamplerHandle == VK_NULL_HANDLE)
	{
		return KInvalidBindlessIndex;
	}

	std::uint32_t SlotIndex = KInvalidBindlessIndex;
	{
		const std::lock_guard Lock(BindlessMutex);
		if (!BindlessFreeList.empty())
		{
			SlotIndex = BindlessFreeList.back();
			BindlessFreeList.pop_back();
		}
		else if (BindlessNextSlot < KMaxBindlessTextures)
		{
			SlotIndex = BindlessNextSlot++;
		}
		if (SlotIndex < BindlessOccupied.size())
		{
			BindlessOccupied[SlotIndex] = true;
		}
	}

	if (SlotIndex == KInvalidBindlessIndex)
	{
		MAHO_LOG_ERROR("RHI.Resources", "Set 1 bindless texture table exhausted ({} slots)",
			KMaxBindlessTextures);
		return KInvalidBindlessIndex;
	}

	VkDescriptorImageInfo ImageInfo{};
	ImageInfo.sampler     = VkSamplerHandle;
	ImageInfo.imageView   = Texture.View;
	ImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	VkWriteDescriptorSet Write{};
	Write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	Write.dstSet          = BindlessDescriptorSet;
	Write.dstBinding      = 0;
	Write.dstArrayElement = SlotIndex;
	Write.descriptorCount = 1;
	Write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	Write.pImageInfo      = &ImageInfo;
	vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);
	return SlotIndex;
}

void FVulkanResourceManager::UnregisterBindlessTexture(std::uint32_t BindlessIndex)
{
	if (BindlessDescriptorSet == VK_NULL_HANDLE || BindlessIndex >= KMaxBindlessTextures)
	{
		return;
	}
	// The slot is marked free IMMEDIATELY (a second `Unregister` of the same index is a no-op), but it goes
	// onto this frame's RETIRE list rather than straight onto the reusable free list: a frame still in
	// flight may be sampling through that descriptor, and writing a new view into it would make that draw
	// sample the wrong texture. `FlushDeferredDeletes` hands it back to `BindlessFreeList` only after the
	// two-cycle quarantine, i.e. once every ring slot has been fenced since the release.
	const std::lock_guard Lock(BindlessMutex);
	if (BindlessIndex >= BindlessOccupied.size() || !BindlessOccupied[BindlessIndex])
	{
		return;
	}
	BindlessOccupied[BindlessIndex] = false;

	const std::size_t SlotCount = (std::max)(std::size_t{ 1 }, Pending.size());
	if (PendingBindless.size() < SlotCount)
	{
		PendingBindless.resize(SlotCount);
	}
	// BOTH rings must exist before a retire is recorded: `FlushDeferredDeletes` only swaps a slot when
	// `QuarantineBindless.size() > Slot`, so an un-sized quarantine silently turns the whole mechanism into
	// a no-op and every released slot leaks for the lifetime of the process.
	if (QuarantineBindless.size() < SlotCount)
	{
		QuarantineBindless.resize(SlotCount);
	}
	const std::size_t Slot = (std::min)(ActiveSlot, SlotCount - 1u);
	PendingBindless[Slot].push_back(BindlessIndex);
}

void FVulkanResourceManager::Shutdown()
{
	FlushAllDeferredDeletes();

	// Leak reclaimer: whoever still holds a live handle at this point WILL stop holding it (the pool is
	// about to die), so the underlying `Vk*` objects are released here through the normal deferred
	// path — otherwise VMA's "all allocations freed before the allocator" assert fires in the last line
	// of `vmaDestroyAllocator` with no clue which resource leaked.
	std::size_t Leaked = 0;
	// A count alone cannot be acted on: name the first few survivors (dimension / format / usage / size), so
	// a leak report is a diagnosis instead of a hunt. The descriptor text is the same vocabulary
	// `CreateTexture` / `CreateBuffer` diagnostics use.
	std::string LeakDetail;
	const auto AppendLeak = [&LeakDetail](const char* ResourceType, unsigned long long A,
								  unsigned long long B, unsigned long long C, unsigned long long D)
	{
		if (LeakDetail.size() > 512u)
		{
			return;
		}
		char Text[160] = {};
		std::snprintf(Text, sizeof(Text), " [%s %llux%llu fmt=%llu usage=0x%llX]", ResourceType, A, B, C, D);
		LeakDetail += Text;
	};
	{
		std::vector<FVulkanBuffer> Entries = Buffers.DrainAll();
		for (FVulkanBuffer& Entry : Entries)
		{
			if (Entry.Buffer == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			AppendLeak("buf", static_cast<unsigned long long>(Entry.Size), 0ull, 0ull,
				static_cast<unsigned long long>(Entry.Usage));
			FDeferredDelete Delete{};
			Delete.Type   = EDeferredType::Buffer;
			Delete.Buffer = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanTexture> Entries = Textures.DrainAll();
		for (FVulkanTexture& Entry : Entries)
		{
			if (Entry.Image == VK_NULL_HANDLE && Entry.View == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			AppendLeak("tex", static_cast<unsigned long long>(Entry.Width),
				static_cast<unsigned long long>(Entry.Height),
				static_cast<unsigned long long>(Entry.Format),
				static_cast<unsigned long long>(Entry.Usage));
			FDeferredDelete Delete{};
			Delete.Type    = EDeferredType::Texture;
			Delete.Texture = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanPipeline> Entries = Pipelines.DrainAll();
		for (FVulkanPipeline& Entry : Entries)
		{
			if (Entry.Pipeline == VK_NULL_HANDLE && Entry.Layout == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			FDeferredDelete Delete{};
			Delete.Type     = EDeferredType::Pipeline;
			Delete.Pipeline = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanPipeline> Entries = ComputePipelines.DrainAll();
		for (FVulkanPipeline& Entry : Entries)
		{
			if (Entry.Pipeline == VK_NULL_HANDLE && Entry.Layout == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			FDeferredDelete Delete{};
			Delete.Type     = EDeferredType::ComputePipeline;
			Delete.Pipeline = Entry;
			ReleaseDeferred(Delete);
		}
	}
	if (Leaked > 0)
	{
		MAHO_LOG_WARN("RHI.Resources", "Shutdown reclaimed {} leaked GPU resource handle(s) still alive{}",
			Leaked, LeakDetail);
	}

	// R14: publish the number for the host's exit path. Written UNCONDITIONALLY (a clean shutdown
	// publishes `0`), because the reader cannot tell "nothing leaked" from "the store never happened"
	// otherwise, and both would be `0` in the memory it observes.
	LastReclaimedLeaks.store(static_cast<std::uint64_t>(Leaked), std::memory_order_release);

	if (Device != VK_NULL_HANDLE)
	{
		DestroyBindlessTable();
		{
			const std::lock_guard Lock(SetLayoutMutex);
			for (const auto& [Key, Layout] : SetLayouts)
			{
				(void)Key;
				if (Layout != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
				}
			}
			SetLayouts.clear();
		}
		for (VkSampler& Sampler : Samplers)
		{
			if (Sampler != VK_NULL_HANDLE)
			{
				vkDestroySampler(Device, Sampler, nullptr);
			}
			Sampler = VK_NULL_HANDLE;
		}
		if (UploadFence != VK_NULL_HANDLE)
		{
			vkDestroyFence(Device, UploadFence, nullptr);
		}
		if (UploadCommandPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(Device, UploadCommandPool, nullptr);
		}
	}

	UploadFence       = VK_NULL_HANDLE;
	UploadCommandPool = VK_NULL_HANDLE;

	// F5: the recorded key set describes PSOs of a device that is now gone, and the hit / miss baseline
	// belongs to the session. A re-initialized device starts from a clean recorder rather than counting
	// hits against keys whose pipelines no longer exist.
	bPSORecording.store(false, std::memory_order_release);
	LoadedPSOKeys.clear();
	RecordedPSOKeys.clear();
	PSOKeyHitCounter.store(0, std::memory_order_relaxed);
	PSOKeyMissCounter.store(0, std::memory_order_relaxed);

	// F5r: the replay catalog is bound to descriptors of THIS device generation, and its SPIR-V copies are
	// only useful while a prewarm pass can run. Dropping it here keeps the "a re-initialized device starts
	// clean" rule the recorder above follows, and releases the copies instead of leaking them into the
	// next device's lifetime. The persisted `VkPipelineCache` is a device child and is not touched.
	Prewarm.Reset();

	Pending.clear();
	Quarantine.clear();

	Context         = nullptr;
	Device          = VK_NULL_HANDLE;
	Allocator       = VK_NULL_HANDLE;
}

VkSampler FVulkanResourceManager::GetSampler(ERHISamplerType Type) const
{
	const std::size_t Index = static_cast<std::size_t>(Type);
	return Index < Samplers.size() ? Samplers[Index] : VK_NULL_HANDLE;
}

bool FVulkanResourceManager::GetBuffer(FRHIBufferHandle Handle, FVulkanBuffer& Out) const
{
	return Buffers.Get(Handle, Out);
}

bool FVulkanResourceManager::GetTexture(FRHITextureHandle Handle, FVulkanTexture& Out) const
{
	return Textures.Get(Handle, Out);
}

bool FVulkanResourceManager::GetPipeline(FRHIPipelineHandle Handle, FVulkanPipeline& Out) const
{
	return Pipelines.Get(Handle, Out);
}

FRHIBufferHandle FVulkanResourceManager::CreateBuffer(const FRHIBufferDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || Desc.SizeBytes == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateBuffer rejected (device={}, size={})",
			Device != VK_NULL_HANDLE, Desc.SizeBytes);
		return {};
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	// BDA: every buffer created while the device enables `bufferDeviceAddress` advertises the address bit,
	// so a shader can address it through `buffer_reference` without spending a Set 0 descriptor slot. The
	// capability is read once here rather than at each call site.
	const bool bDeviceAddress = (Context != nullptr) && Context->Capabilities().bBufferDeviceAddress;
	BufferInfo.usage = ToVkBufferUsage(Desc.Usage);
	if (bDeviceAddress)
	{
		BufferInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	BufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	// Wave 2C / W2C.3: a buffer the async-compute queue may write must be legal on BOTH families. Every
	// buffer usage bit is device-wide (Vulkan has no per-family buffer usage restriction), so declaring
	// {graphics, compute} CONCURRENT is always valid and removes the ownership-transfer bookkeeping.
	std::array<std::uint32_t, 2> SharedFamilies{};
	const std::uint32_t          SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, true);
	if (SharedFamilyCount > 1)
	{
		BufferInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		BufferInfo.queueFamilyIndexCount = SharedFamilyCount;
		BufferInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}
	if (BufferInfo.usage == 0)
	{
		BufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	}

	VmaAllocationCreateInfo AllocationInfo{};
	switch (Desc.Memory)
	{
	case ERHIMemoryUsage::CpuToGpu:
		AllocationInfo = MakeHostVisibleAllocation(true);
		break;
	case ERHIMemoryUsage::GpuToCpu:
		AllocationInfo = MakeHostVisibleAllocation(false);
		break;
	case ERHIMemoryUsage::GpuOnly:
	default:
		AllocationInfo = MakeDeviceLocalAllocation();
		break;
	}

	VkBuffer          Buffer          = VK_NULL_HANDLE;
	VmaAllocation     Allocation      = VK_NULL_HANDLE;
	VmaAllocationInfo AllocationDetails{};
	const VkResult Result = vmaCreateBuffer(Allocator, &BufferInfo, &AllocationInfo, &Buffer,
		&Allocation, &AllocationDetails);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vmaCreateBuffer(size={}) failed: {}", Desc.SizeBytes,
			static_cast<int>(Result));
		return {};
	}

	FVulkanBuffer Entry{};
	Entry.Buffer     = Buffer;
	Entry.Allocation = Allocation;
	Entry.MappedData = AllocationDetails.pMappedData;
	Entry.Size       = Desc.SizeBytes;
	Entry.Usage      = Desc.Usage;
	Entry.Memory     = Desc.Memory;
	if (bDeviceAddress)
	{
		VkBufferDeviceAddressInfo AddressInfo{};
		AddressInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		AddressInfo.buffer = Buffer;
		Entry.DeviceAddress = vkGetBufferDeviceAddress(Device, &AddressInfo);
	}
	return Buffers.Add(Entry);
}

std::uint64_t FVulkanResourceManager::GetBufferDeviceAddress(FRHIBufferHandle Handle) const noexcept
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		return 0;
	}
	return Entry.DeviceAddress;
}

bool FVulkanResourceManager::DestroyBuffer(FRHIBufferHandle Handle)
{
	FVulkanBuffer Entry;
	if (!Buffers.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyBuffer ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type   = EDeferredType::Buffer;
	Delete.Buffer = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::CopyThroughStaging(FVulkanBuffer& Destination,
	std::span<const std::byte> Data, std::uint64_t DestinationOffset)
{
	if (Data.empty() || Destination.Buffer == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}
	// G1 ("steady state never synchronizes"): this path stages through host-visible memory, submits and
	// WAITS a fence, so it is exactly the stall a per-frame writer must avoid. Counted here so a
	// regression can prove the counter does not move across a steady-state frame window.
	BlockingUploadCounter.fetch_add(1, std::memory_order_relaxed);
	if (DestinationOffset + Data.size() > Destination.Size)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer overflow ({} + {} > {})",
			DestinationOffset, Data.size(), Destination.Size);
		return false;
	}

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = Data.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(true);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging,
			&StagingAllocation, &StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "staging buffer allocation ({}) failed", Data.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		std::memcpy(StagingDetails.pMappedData, Data.data(), Data.size());
		vmaFlushAllocation(Allocator, StagingAllocation, 0, Data.size());

		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				VkBufferCopy Region{};
				Region.srcOffset = 0;
				Region.dstOffset = DestinationOffset;
				Region.size      = Data.size();
				vkCmdCopyBuffer(CommandBuffer, Staging, Destination.Buffer, 1, &Region);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{
					vkResetFences(Device, 1, &UploadFence);

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (vkQueueSubmit(Context->GetGraphicsQueue(), 1, &SubmitInfo, UploadFence)
							== VK_SUCCESS
						&& vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)
							== VK_SUCCESS)
					{
						bSucceeded = true;
					}
				}
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer staging copy failed");
	}
	return bSucceeded;
}

bool FVulkanResourceManager::UploadBuffer(FRHIBufferHandle Handle, std::span<const std::byte> Data,
	std::uint64_t DestinationOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer on an invalid buffer handle");
		return false;
	}
	if (Data.empty())
	{
		return true;
	}

	if (Entry.Memory == ERHIMemoryUsage::CpuToGpu)
	{
		if (Entry.MappedData == nullptr)
		{
			MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer requires a persistently mapped allocation");
			return false;
		}
		if (DestinationOffset + Data.size() > Entry.Size)
		{
			MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer overflow ({} + {} > {})",
				DestinationOffset, Data.size(), Entry.Size);
			return false;
		}
		auto* Destination = static_cast<std::byte*>(Entry.MappedData) + DestinationOffset;
		std::memcpy(Destination, Data.data(), Data.size());
		vmaFlushAllocation(Allocator, Entry.Allocation, DestinationOffset, Data.size());
		return true;
	}

	return CopyThroughStaging(Entry, Data, DestinationOffset);
}

bool FVulkanResourceManager::CopyBackThroughStaging(const FVulkanBuffer& Source,
	std::span<std::byte> OutData, std::uint64_t SourceOffset)
{
	if (OutData.empty() || Source.Buffer == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}
	// G1 companion: a staging readback waits for the device, so it must never happen in a steady-state
	// frame (statistics belong on a delayed counter history, not on a stall).
	BlockingReadbackCounter.fetch_add(1, std::memory_order_relaxed);

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = OutData.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(false);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "readback staging allocation ({}) failed", OutData.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				VkBufferCopy Region{};
				Region.srcOffset = SourceOffset;
				Region.dstOffset = 0;
				Region.size      = OutData.size();
				vkCmdCopyBuffer(CommandBuffer, Source.Buffer, Staging, 1, &Region);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{
					vkResetFences(Device, 1, &UploadFence);

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (vkQueueSubmit(Context->GetGraphicsQueue(), 1, &SubmitInfo, UploadFence)
							== VK_SUCCESS
						&& vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)
							== VK_SUCCESS)
					{
						vmaInvalidateAllocation(Allocator, StagingAllocation, 0, OutData.size());
						std::memcpy(OutData.data(), StagingDetails.pMappedData, OutData.size());
						bSucceeded = true;
					}
				}
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer staging copy failed");
	}
	return bSucceeded;
}

bool FVulkanResourceManager::ReadbackBuffer(FRHIBufferHandle Handle, std::span<std::byte> OutData,
	std::uint64_t SourceOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer on an invalid buffer handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (OutData.empty())
	{
		return true;
	}
	if (SourceOffset + OutData.size() > Entry.Size)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer overflow ({} + {} > {})", SourceOffset,
			OutData.size(), Entry.Size);
		return false;
	}

	// A host-visible readback buffer (`GpuToCpu`, or a `CpuToGpu` ring) is persistently mapped: the only
	// thing needed is to make the GPU's writes visible to the CPU, i.e. invalidate the allocation range.
	if (Entry.MappedData != nullptr)
	{
		vmaInvalidateAllocation(Allocator, Entry.Allocation, SourceOffset, OutData.size());
		std::memcpy(OutData.data(), static_cast<const std::byte*>(Entry.MappedData) + SourceOffset,
			OutData.size());
		return true;
	}

	return CopyBackThroughStaging(Entry, OutData, SourceOffset);
}

bool FVulkanResourceManager::ReadbackTexture(FRHITextureHandle Handle, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (Entry.Image == VK_NULL_HANDLE || Entry.Width == 0 || Entry.Height == 0
		|| UploadCommandPool == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture rejected an empty texture / missing pool");
		return false;
	}

	// Only the tightly packed 4-byte colour formats are capturable: the whole point of this call is an
	// RGBA8 image a human or a multimodal model can look at, and a depth / half-float / single-channel
	// image is not one. The check is an EXPLICIT format list (`R32_SFloat` and `R16G16_SFloat` are also
	// 4 bytes per pixel, so a bytes-per-pixel test would wrongly accept them).
	if (!IsCapturableRgba8Format(Entry.Format))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture rejected format {} (RGBA8 / BGRA8 only)",
			static_cast<int>(Entry.Format));
		return false;
	}
	if (!HasFlag(Entry.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"ReadbackTexture rejected a texture without ERHITextureUsage::TransferSrc");
		return false;
	}

	// The GPU may still be writing this image: an offscreen present target is read one or two frames
	// after the submit that filled it, and a capture must never race that submit.
	//
	// G1: this IS a blocking readback (a full device idle), so it must be counted -- otherwise the "a
	// steady-state frame performs no device readback" assertion is blind to every texture capture.
	BlockingReadbackCounter.fetch_add(1, std::memory_order_relaxed);
	Context->WaitDeviceIdle();

	const std::uint64_t ByteCount =
		static_cast<std::uint64_t>(Entry.Width) * Entry.Height * 4ull;

	// A `GpuToCpu` staging buffer: transfer-destination only, persistently mapped, host-visible.
	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = ByteCount;
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(false);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "texture readback staging allocation ({}) failed", ByteCount);
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				// The caller told us the layout the image is in RIGHT NOW. A render target that was just
				// presented is already `TransferSrc`, so the first barrier is skipped in the common case —
				// and when it is not skipped, recording `Current -> TransferSrc` twice would be an
				// invalid (mismatched) transition.
				if (CurrentState != ERHITextureState::TransferSrc)
				{
					(void)RecordImageBarrier(CommandBuffer, Entry.Image, Entry.Aspect, CurrentState,
						ERHITextureState::TransferSrc);
				}

				VkBufferImageCopy Copy{};
				Copy.bufferOffset                    = 0;
				Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
				Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
				Copy.imageSubresource.aspectMask     = Entry.Aspect;
				Copy.imageSubresource.mipLevel       = 0;
				Copy.imageSubresource.baseArrayLayer = 0;
				Copy.imageSubresource.layerCount     = 1;
				Copy.imageOffset                     = VkOffset3D{ 0, 0, 0 };
				Copy.imageExtent                     = VkExtent3D{ Entry.Width, Entry.Height, 1 };
				vkCmdCopyImageToBuffer(CommandBuffer, Entry.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					Staging, 1, &Copy);

				// Restore the caller's layout: a capture must leave the render graph's state tracking
				// exactly as it found it, or the NEXT frame's own barrier would be a mismatched transition.
				if (CurrentState != ERHITextureState::TransferSrc)
				{
					(void)RecordImageBarrier(CommandBuffer, Entry.Image, Entry.Aspect,
						ERHITextureState::TransferSrc, CurrentState);
				}

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{
					vkResetFences(Device, 1, &UploadFence);

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (vkQueueSubmit(Context->GetGraphicsQueue(), 1, &SubmitInfo, UploadFence)
							== VK_SUCCESS
						&& vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)
							== VK_SUCCESS)
					{
						vmaInvalidateAllocation(Allocator, StagingAllocation, 0, ByteCount);

						OutRgba8.resize(static_cast<std::size_t>(ByteCount));
						std::memcpy(OutRgba8.data(), StagingDetails.pMappedData,
							static_cast<std::size_t>(ByteCount));

						// `BGRA -> RGBA`: the swapchain (and therefore a presented composite target) is
						// usually B8G8R8A8, and a PNG written straight out of it would have red and blue
						// exchanged. Rows are copied verbatim into `R8G8B8A8`, which needs no swap.
						if (Entry.Format == ERHIFormat::B8G8R8A8_UNorm
							|| Entry.Format == ERHIFormat::B8G8R8A8_SRGB)
						{
							for (std::size_t Offset = 0; Offset + 4u <= OutRgba8.size(); Offset += 4u)
							{
								const std::byte Blue  = OutRgba8[Offset + 0u];
								const std::byte Red   = OutRgba8[Offset + 2u];
								OutRgba8[Offset + 0u] = Red;
								OutRgba8[Offset + 2u] = Blue;
							}
						}

						OutWidth   = Entry.Width;
						OutHeight  = Entry.Height;
						bSucceeded = true;
					}
				}
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		OutRgba8.clear();
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture staging copy failed ({}x{})", Entry.Width,
			Entry.Height);
	}
	return bSucceeded;
}

FRHITextureHandle FVulkanResourceManager::CreateTexture(const FRHITextureDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || Desc.Width == 0 || Desc.Height == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateTexture rejected ({}x{})", Desc.Width, Desc.Height);
		return {};
	}

	const bool b3D   = Desc.Dimension == ERHITextureDimension::Texture3D;
	const bool bCube = Desc.Dimension == ERHITextureDimension::TextureCube;
	if (b3D && Desc.Depth == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateTexture rejected a Texture3D with Depth == 0 ({}x{})",
			Desc.Width, Desc.Height);
		return {};
	}
	if (bCube && (Desc.Width != Desc.Height || Desc.Depth != 1))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateTexture rejected a TextureCube that is not square / Depth != 1 ({}x{}x{})",
			Desc.Width, Desc.Height, Desc.Depth);
		return {};
	}
	const std::uint32_t ArrayLayers = bCube ? 6u : 1u;

	const VkFormat Format = ToVkFormat(Desc.Format);
	if (Format == VK_FORMAT_UNDEFINED)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateTexture rejected an unmapped ERHIFormat");
		return {};
	}

	// Wave 2C / W2C.3: a BCn image is only legal on a device that ENABLED `textureCompressionBC`, and it
	// may not be a colour / depth attachment or a storage image (Vulkan grants BC formats SAMPLED +
	// TRANSFER features only). Rejecting here turns a driver-side `VK_ERROR_FORMAT_NOT_SUPPORTED` (or, far
	// worse, a validation error) into one log line, and it is the reason the capability bit exists.
	if (IsBlockCompressedFormat(Desc.Format))
	{
		if (Context == nullptr || !Context->Capabilities().bTextureCompressionBC)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateTexture rejected a block-compressed format: textureCompressionBC is not enabled "
				"(FRHICapabilities::bTextureCompressionBC is false on this device)");
			return {};
		}
		if (HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
			|| HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment)
			|| HasFlag(Desc.Usage, ERHITextureUsage::Storage))
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateTexture rejected a BCn texture with ColorAttachment / DepthStencilAttachment / "
				"Storage usage: a compressed image is a sampled + transfer format only");
			return {};
		}
	}

	VkImageCreateInfo ImageInfo{};
	ImageInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ImageInfo.imageType     = b3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ImageInfo.format        = Format;
	ImageInfo.extent        = VkExtent3D{ Desc.Width, Desc.Height, b3D ? Desc.Depth : 1u };
	ImageInfo.mipLevels     = (Desc.MipLevels > 0) ? Desc.MipLevels : 1;	if (ImageInfo.mipLevels > KMaxTextureMipLevels)
	{
		MAHO_LOG_WARN("RHI.Resources", "CreateTexture clamped MipLevels {} -> {}", ImageInfo.mipLevels,
			KMaxTextureMipLevels);
		ImageInfo.mipLevels = KMaxTextureMipLevels;
	}
	ImageInfo.arrayLayers   = ArrayLayers;
	ImageInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
	ImageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
	ImageInfo.usage         = ToVkImageUsage(Desc.Usage);
	ImageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
	// Wave 2C / W2C.3: a SAMPLED / TRANSFER / STORAGE image the async-compute queue may read or write is
	// declared CONCURRENT on both families. An ATTACHMENT keeps EXCLUSIVE: a compute-only family cannot
	// legally own a colour / depth attachment, so those two usages are mutually exclusive by construction.
	//
	// The array `pQueueFamilyIndices` points at MUST outlive `vmaCreateImage` below, so it is declared at
	// FUNCTION scope. Scoping it to a block here left `ImageInfo` holding a dangling pointer into reclaimed
	// stack, which `vkCreateImage` then read as {VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED} and
	// (rightly) rejected -- the source of the VUID-VkImageCreateInfo-sharingMode-01420 errors and of the
	// follow-on VUID-vkQueueSubmit-pSubmits-04626 "not created allowing concurrent access" violations.
	std::array<std::uint32_t, 2> SharedFamilies{};
	const bool bComputeCapableUse = !HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		&& !HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const std::uint32_t SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, bComputeCapableUse);
	if (SharedFamilyCount > 1)
	{
		ImageInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		ImageInfo.queueFamilyIndexCount = SharedFamilyCount;
		ImageInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}
	ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	// A cube texture must be created CUBE_COMPATIBLE or every later `VK_IMAGE_VIEW_TYPE_CUBE` view
	// creation is a validation error (VUID-VkImageViewCreateInfo-image-01003).
	ImageInfo.flags         = bCube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
	if (ImageInfo.usage == 0)
	{
		ImageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
	}

	const VmaAllocationCreateInfo AllocationInfo = MakeDeviceLocalAllocation();

	VkImage           Image      = VK_NULL_HANDLE;
	VmaAllocation     Allocation = VK_NULL_HANDLE;
	const VkResult    Result     = vmaCreateImage(Allocator, &ImageInfo, &AllocationInfo, &Image,
		&Allocation, nullptr);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vmaCreateImage({}x{}, format={}) failed: {}",
			Desc.Width, Desc.Height, static_cast<int>(Format), static_cast<int>(Result));
		return {};
	}

	const VkImageAspectFlags Aspect = GetAspectFlags(Desc.Format);

	// A VkImageView may only be created for an image whose usage allows it. A transfer-only texture
	// (e.g. a staging target) therefore gets NO view at all instead of an invalid one: Vulkan rejects
	// `vkCreateImageView` on an image created with TRANSFER_DST alone (VUID-VkImageViewCreateInfo-image-04441).
	// A STORAGE image needs a view for exactly the same reason a sampled one does: `BindStorageTexture`
	// writes a `VkDescriptorImageInfo.imageView`, and without a view the descriptor is invalid.
	const bool bNeedsView = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::Sampled)
		|| HasFlag(Desc.Usage, ERHITextureUsage::Storage);

	VkImageView View = VK_NULL_HANDLE;
	if (bNeedsView)
	{
		VkImageViewCreateInfo ViewInfo{};
		ViewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ViewInfo.image                           = Image;
		// The MAIN view is what a sampled binding uses, so it must match the shader's sampler type:
		// `sampler3D` needs a 3D view, `samplerCube` a CUBE view (which reads all 6 layers at once).
		ViewInfo.viewType                        = b3D ? VK_IMAGE_VIEW_TYPE_3D
			: (bCube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D);
		ViewInfo.format                          = Format;
		ViewInfo.components                      = VkComponentMapping{
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
		ViewInfo.subresourceRange.aspectMask     = Aspect;
		ViewInfo.subresourceRange.baseMipLevel   = 0;
		ViewInfo.subresourceRange.levelCount     = ImageInfo.mipLevels;
		ViewInfo.subresourceRange.baseArrayLayer = 0;
		ViewInfo.subresourceRange.layerCount     = ArrayLayers;

		if (vkCreateImageView(Device, &ViewInfo, nullptr, &View) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkCreateImageView for {}x{} texture failed",
				Desc.Width, Desc.Height);
			vmaDestroyImage(Allocator, Image, Allocation);
			return {};
		}
	}

	FVulkanTexture Entry{};
	Entry.Image      = Image;
	Entry.View       = View;
	Entry.Allocation = Allocation;
	Entry.Width      = Desc.Width;
	Entry.Height     = Desc.Height;
	Entry.Depth      = b3D ? Desc.Depth : 1u;
	Entry.ArrayLayers = ArrayLayers;
	Entry.Dimension  = Desc.Dimension;
	Entry.MipLevels  = ImageInfo.mipLevels;
	Entry.Format     = Desc.Format;
	Entry.VkFormat   = Format;
	Entry.Aspect     = Aspect;
	Entry.Usage      = Desc.Usage;

	// A STORAGE texture with a mip chain needs one `levelCount == 1` view PER LEVEL: Vulkan forbids a
	// `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` descriptor from referencing a view with `levelCount > 1`, and a
	// compute downsample / upsample / blur chain writes exactly one level per dispatch. Creating them
	// here — at creation time, on the RHI thread — is what keeps `BindStorageTextureMip` lock-free.
	//
	// A CUBE always gets the table even with ONE mip: `VK_IMAGE_VIEW_TYPE_CUBE` is not a legal STORAGE
	// image view, so the per-level table is the only way a compute shader can write faces through a
	// `VK_IMAGE_VIEW_TYPE_2D_ARRAY` (`image2DArray`) view. A 3D texture's per-level views stay 3D.
	const bool bNeedsStorageViews = HasFlag(Desc.Usage, ERHITextureUsage::Storage)
		&& (ImageInfo.mipLevels > 1 || bCube) && View != VK_NULL_HANDLE;
	if (bNeedsStorageViews)
	{
		auto MipViews = std::make_shared<FVulkanStorageMipViews>();
		for (std::uint32_t Mip = 0; Mip < ImageInfo.mipLevels; ++Mip)
		{
			VkImageViewCreateInfo MipViewInfo{};
			MipViewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			MipViewInfo.image                           = Image;
			MipViewInfo.viewType                        = b3D ? VK_IMAGE_VIEW_TYPE_3D
				: (bCube ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
			MipViewInfo.format                          = Format;
			MipViewInfo.components                      = VkComponentMapping{
				VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
				VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
			MipViewInfo.subresourceRange.aspectMask     = Aspect;
			MipViewInfo.subresourceRange.baseMipLevel   = Mip;
			MipViewInfo.subresourceRange.levelCount     = 1;
			MipViewInfo.subresourceRange.baseArrayLayer = 0;
			MipViewInfo.subresourceRange.layerCount     = ArrayLayers;

			if (vkCreateImageView(Device, &MipViewInfo, nullptr, &MipViews->Views[Mip]) != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI.Resources", "vkCreateImageView for storage mip {} of {}x{} failed",
					Mip, Desc.Width, Desc.Height);
				for (std::uint32_t Created = 0; Created < Mip; ++Created)
				{
					vkDestroyImageView(Device, MipViews->Views[Created], nullptr);
				}
				vkDestroyImageView(Device, View, nullptr);
				vmaDestroyImage(Allocator, Image, Allocation);
				return {};
			}
			++MipViews->Count;
		}
		Entry.StorageMipViews = std::move(MipViews);
	}

	return Textures.Add(Entry);
}

bool FVulkanResourceManager::DestroyTexture(FRHITextureHandle Handle)
{
	FVulkanTexture Entry;
	if (!Textures.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyTexture ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type    = EDeferredType::Texture;
	Delete.Texture = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::CopyThroughStagingToImage(const FVulkanTexture& Destination,
	std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
	ERHITextureState FinalState)
{
	if (Destination.Image == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = PixelData.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(true);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "texture staging allocation ({}) failed", PixelData.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		std::memcpy(StagingDetails.pMappedData, PixelData.data(), PixelData.size());
		vmaFlushAllocation(Allocator, StagingAllocation, 0, PixelData.size());

		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				// The image was created with `initialLayout = UNDEFINED` and nothing has recorded against
				// it yet, so "discard whatever was there" is the correct source state.
				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::Undefined, ERHITextureState::TransferDst);

				VkBufferImageCopy Copy{};
				Copy.bufferOffset                    = 0;
				Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
				Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
				Copy.imageSubresource.aspectMask     = Destination.Aspect;
				Copy.imageSubresource.mipLevel       = Region.MipLevel;
				Copy.imageSubresource.baseArrayLayer = Region.BaseArrayLayer;
				// One layer for a 2D / 3D upload, `1..6` for a cube face range: `vkCmdCopyBufferToImage`
				// packs the layers back-to-back in the source buffer.
				Copy.imageSubresource.layerCount     = (Region.LayerCount == 0) ? 1u : Region.LayerCount;
				Copy.imageOffset                     = VkOffset3D{ Region.DstOffset.X,
					Region.DstOffset.Y, Region.DstOffset.Z };
				Copy.imageExtent                     = VkExtent3D{ Region.Extent.Width,
					Region.Extent.Height, Region.Extent.Depth };
				vkCmdCopyBufferToImage(CommandBuffer, Staging, Destination.Image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);

				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::TransferDst, FinalState);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{
					vkResetFences(Device, 1, &UploadFence);

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (vkQueueSubmit(Context->GetGraphicsQueue(), 1, &SubmitInfo, UploadFence)
							== VK_SUCCESS
						&& vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)
							== VK_SUCCESS)
					{
						bSucceeded = true;
					}
				}
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture staging copy failed ({}x{} mip {})",
			Region.Extent.Width, Region.Extent.Height, Region.MipLevel);
	}
	return bSucceeded;
}

bool FVulkanResourceManager::UploadTexture(FRHITextureHandle Handle,
	std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
	ERHITextureState FinalState)
{
	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (PixelData.empty())
	{
		return true; // nothing to upload is not an error (an empty texture stays as created)
	}

	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Entry.Format);
	if (TexelBlockBytes == 0)
	{
		// `0` covers both "no host layout at all" (depth) and "unknown": a buffer -> image upload of one
		// of those is meaningless rather than "4 bytes". A BCn format answers its BLOCK size here (8 / 16),
		// which is why the check is `GetFormatTexelBlockBytes` and not `GetFormatBytesPerPixel`.
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected format {} (not a color format)",
			static_cast<int>(Entry.Format));
		return false;
	}

	if (Region.MipLevel >= Entry.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture mip {} out of range (texture has {})",
			Region.MipLevel, Entry.MipLevels);
		return false;
	}

	// `{0, 0, 0}` resolves to the WHOLE mip — the convention this interface hard-requires, because the
	// inherited `{1, 1, 1}` default silently uploaded a single texel and produced a grey screen.
	const std::uint32_t MipWidth  = (std::max)(1u, Entry.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Entry.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Entry.Depth >> Region.MipLevel);
	const bool          b3D       = Entry.Dimension == ERHITextureDimension::Texture3D;

	FRHITextureCopyRegion Resolved = Region;
	if (Resolved.Extent.Width == 0)
	{
		Resolved.Extent.Width = MipWidth;
	}
	if (Resolved.Extent.Height == 0)
	{
		Resolved.Extent.Height = MipHeight;
	}
	if (Resolved.Extent.Depth == 0)
	{
		Resolved.Extent.Depth = b3D ? MipDepth : 1u;
	}
	if (Resolved.LayerCount == 0)
	{
		Resolved.LayerCount = 1;
	}

	if (Resolved.Extent.Width == 0 || Resolved.Extent.Height == 0 || Resolved.Extent.Depth == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return false;
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected extent {}x{}x{} (a 2D / cube upload is "
			"one layer deep)", Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return false;
	}
	if (Resolved.BaseArrayLayer + Resolved.LayerCount > Entry.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"UploadTexture rejected layers {}..{} (the texture has {})", Resolved.BaseArrayLayer,
			Resolved.BaseArrayLayer + Resolved.LayerCount, Entry.ArrayLayers);
		return false;
	}
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0
		|| Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint32_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"UploadTexture region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return false;
	}

	// A cube face range is `LayerCount` images of `Width * Height * Depth` texels each; a 3D sub-block is
	// one image of `Width * Height * Depth`. Both are exactly what `vkCmdCopyBufferToImage` consumes.
	//
	// Wave 2C / W2C.3: the size comes from `GetFormatLinearSize`, i.e. the ONE rule that also owns the
	// BCn block arithmetic (`ceil(W / 4) * ceil(H / 4) * blockBytes`). A 136x136 BC1 upload is therefore
	// 9,248 bytes and a span of 9,247 is REJECTED -- the failure mode a hand-rolled `W * H * bpp` has is
	// a silently accepted half-texture.
	const std::uint64_t Needed = GetFormatLinearSize(Entry.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (Needed == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture could not size a {}x{}x{} x{} upload of format {}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth,
			Resolved.LayerCount, static_cast<int>(Entry.Format));
		return false;
	}
	if (static_cast<std::uint64_t>(PixelData.size()) < Needed)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture pixel span too small ({} < {} bytes)",
			PixelData.size(), Needed);
		return false;
	}

	// `Region.SrcOffset` is unused for a buffer -> image upload: the pixel span IS the source region,
	// packed row-major, and `DstOffset` decides where it lands inside the mip.
	return CopyThroughStagingToImage(Entry, PixelData.first(static_cast<std::size_t>(Needed)),
		Resolved, FinalState);
}

bool FVulkanResourceManager::GenerateTextureMipmaps(FRHITextureHandle Handle,
	ERHITextureState CurrentState, ERHITextureState FinalState)
{
	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (Entry.Image == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps rejected an empty texture / missing pool");
		return false;
	}
	// The chain reads mip 0 (TRANSFER_SRC) and writes levels 1..N-1 (TRANSFER_DST), so both usages are a
	// hard requirement. Reporting it here turns a silently-all-black mip chain into one log line.
	if (!HasFlag(Entry.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Entry.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"GenerateTextureMipmaps requires ERHITextureUsage::TransferSrc | TransferDst");
		return false;
	}

	VkCommandBufferAllocateInfo CommandAllocateInfo{};
	CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	CommandAllocateInfo.commandPool        = UploadCommandPool;
	CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	CommandAllocateInfo.commandBufferCount = 1;

	VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
	if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps could not allocate a command buffer");
		return false;
	}

	bool bSucceeded = false;
	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
	{
		(void)RecordMipmapChain(CommandBuffer, Entry.Image, Entry.Aspect, Entry.Width, Entry.Height,
			Entry.MipLevels, CurrentState, FinalState);

		if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
		{
			vkResetFences(Device, 1, &UploadFence);

			VkSubmitInfo SubmitInfo{};
			SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
			SubmitInfo.commandBufferCount = 1;
			SubmitInfo.pCommandBuffers    = &CommandBuffer;

			if (vkQueueSubmit(Context->GetGraphicsQueue(), 1, &SubmitInfo, UploadFence) == VK_SUCCESS
				&& vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX) == VK_SUCCESS)
			{
				bSucceeded = true;
			}
		}
	}
	vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps failed ({}x{}, {} levels)",
			Entry.Width, Entry.Height, Entry.MipLevels);
	}
	return bSucceeded;
}

// ── Persistent pipeline cache (Wave 2C / W2C.3) ───────────────────────────────────────────

std::uint64_t FVulkanResourceManager::QueryPipelineCacheBytes() const noexcept
{
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return 0;
	}
	const VkPipelineCache Cache = Context->GetPipelineCache();
	if (Cache == VK_NULL_HANDLE)
	{
		return 0;
	}

	std::size_t Size = 0;
	if (vkGetPipelineCacheData(Device, Cache, &Size, nullptr) != VK_SUCCESS)
	{
		return 0;
	}
	return static_cast<std::uint64_t>(Size);
}

void FVulkanResourceManager::NotePipelineCreated(std::uint64_t CacheBytesBefore) noexcept
{
	CachedPipelineCounter.fetch_add(1, std::memory_order_relaxed);

	// The hit heuristic, and the reason it is the only honest one available: Vulkan reports no "this PSO
	// came out of the cache" flag, but a creation the driver had to COMPILE appends an entry, so a payload
	// that did not grow was resolved from bytes that were already resident -- which is exactly the
	// first-frame stutter the persisted cache is meant to remove.
	const std::uint64_t After = QueryPipelineCacheBytes();
	if (CacheBytesBefore > 0 && After > 0 && After <= CacheBytesBefore)
	{
		CacheHitCounter.fetch_add(1, std::memory_order_relaxed);
	}
}

// ── F5: PSO key recording ──────────────────────────────────────────────────────────────────

void FVulkanResourceManager::RecordGraphicsPipelineCreation(const FRHIGraphicsPipelineDesc& Desc,
	const FRHIPipelineBindingCounts& Counts)
{
	// The ONLY flag test on the pipeline-creation path, and it comes FIRST: with recording off nothing
	// below runs — no key hash over the SPIR-V, no allocation, no set lookup, not even the argument
	// computation (the key is built HERE, never at the call site). That is what makes "recording off costs
	// one relaxed load" a structural property instead of a promise.
	if (!bPSORecording.load(std::memory_order_relaxed))
	{
		return;
	}
	// F5r: a creation the PREWARM drove is not content usage. Recording it would make `BoundPSOsOnly`
	// persist a state this run never bound, so the key set would keep re-feeding itself. The test sits
	// behind the recorder's own flag, so the normal (recording-off) path is unchanged: ONE load.
	if (bPrewarmReplayActive)
	{
		return;
	}
	RecordPipelineCreation(MakeGraphicsPipelineStateKey(Desc, Counts));
}

void FVulkanResourceManager::RecordComputePipelineCreation(const FRHIComputePipelineDesc& Desc,
	const FRHIPipelineBindingCounts& Counts)
{
	if (!bPSORecording.load(std::memory_order_relaxed))
	{
		return;
	}
	// Same suppression as the graphics hook above (see there for why).
	if (bPrewarmReplayActive)
	{
		return;
	}
	RecordPipelineCreation(MakeComputePipelineStateKey(Desc, Counts));
}

void FVulkanResourceManager::BeginPSORecording()
{
	// A session starts EMPTY: the recorded set means "what THIS run's content created", which is what
	// `BoundPSOsOnly` means and what makes two recordings of the same content comparable. The loaded set
	// is deliberately kept — it is the baseline the hit / miss counters are measured against.
	RecordedPSOKeys.clear();
	RecordedPSOKeys.reserve(LoadedPSOKeys.size() + 64u);
	bPSORecording.store(true, std::memory_order_release);
}

void FVulkanResourceManager::EndPSORecording() noexcept
{
	bPSORecording.store(false, std::memory_order_release);
}

std::vector<FPSOKey> FVulkanResourceManager::CollectPSOKeySet() const
{
	std::vector<FPSOKey> Keys;
	Keys.reserve(LoadedPSOKeys.size() + RecordedPSOKeys.size());
	Keys.insert(Keys.end(), LoadedPSOKeys.begin(), LoadedPSOKeys.end());
	Keys.insert(Keys.end(), RecordedPSOKeys.begin(), RecordedPSOKeys.end());

	// Deterministic order is a FILE FORMAT property, not a convenience: the acceptance gate compares two
	// recordings byte for byte, so hash-map iteration order must never reach the file.
	std::sort(Keys.begin(), Keys.end());
	Keys.erase(std::unique(Keys.begin(), Keys.end()), Keys.end());
	return Keys;
}

bool FVulkanResourceManager::GetPSOKeySet(std::vector<FPSOKey>& OutKeys) const
{
	OutKeys = CollectPSOKeySet();
	return true;
}

void FVulkanResourceManager::GetPSORecordingStats(FRHIPSORecordingStats& OutStats) const
{
	OutStats = FRHIPSORecordingStats{};
	OutStats.bRecording       = IsPSORecording();
	OutStats.RecordedKeyCount = static_cast<std::uint32_t>(RecordedPSOKeys.size());
	OutStats.LoadedKeyCount   = static_cast<std::uint32_t>(LoadedPSOKeys.size());
	OutStats.KeyHitCount      = PSOKeyHitCounter.load(std::memory_order_relaxed);
	OutStats.KeyMissCount     = PSOKeyMissCounter.load(std::memory_order_relaxed);

	// The persisted set is the sorted UNION, so it is measured exactly the way `Save` will serialize it
	// (a key that is both loaded and re-recorded is one entry, not two).
	OutStats.KeySetCount = static_cast<std::uint32_t>(CollectPSOKeySet().size());
	OutStats.SectionBytes = static_cast<std::uint32_t>(KPipelineCacheKeySectionHeaderBytes)
		+ OutStats.KeySetCount * static_cast<std::uint32_t>(sizeof(FPSOKey));
}

void FVulkanResourceManager::RecordPipelineCreation(FPSOKey Key)
{
	// Reached only through `Record*PipelineCreation`, i.e. only while recording: the caller already paid
	// the one flag load.
	// hit == this exact state was already known (it came in with the loaded container, or an earlier PSO
	// in this run already introduced it), i.e. a prewarm pass would have had a key for it.
	const bool bKnown = LoadedPSOKeys.find(Key) != LoadedPSOKeys.end()
		|| RecordedPSOKeys.find(Key) != RecordedPSOKeys.end();
	if (bKnown)
	{
		PSOKeyHitCounter.fetch_add(1, std::memory_order_relaxed);
	}
	else
	{
		PSOKeyMissCounter.fetch_add(1, std::memory_order_relaxed);
	}
	// A hit still inserts: the key must reach the session set even if only the LOADED half knew it, because
	// what Save writes is `loaded ∪ recorded` and the union must survive a session that never re-created
	// every loaded key... which is also why `CollectPSOKeySet` unions the two sets by itself.
	(void)RecordedPSOKeys.insert(Key);
}

// ── F5r: PSO replay / prewarm ──────────────────────────────────────────────────────────────
//
// The recorder above answers "which states did this content create?". Everything below answers the other
// half: "build them again, in bounded batches, before the frame that needs them". The two meet ONLY here:
// `RunPipelinePrewarmBatch` re-enters `CreateGraphicsPipeline` / `CreateComputePipeline` — the same two
// functions every content caller uses — so replay cannot drift into a second creation branch.
//
// The artefact a prewarm leaves behind is NOT a handle (nobody would own it): it is the driver's
// `VkPipelineCache` entry, which is exactly what the later real creation reads back. That is why each
// replayed pipeline is released immediately after it is created.

std::uint32_t FVulkanResourceManager::RegisterPrewarmGraphicsPipelines(
	std::span<const FRHIGraphicsPipelineDesc> Descs)
{
	std::uint32_t Added = 0;
	for (const FRHIGraphicsPipelineDesc& Desc : Descs)
	{
		// `CatalogCount` before / after is how a duplicate (one GPU state, already catalogued) is told
		// apart from a new entry without the queue having to expose a second return value.
		const std::size_t Before = Prewarm.CatalogCount();
		if (Prewarm.RegisterGraphics(Desc) && Prewarm.CatalogCount() != Before)
		{
			++Added;
		}
		// A refused registration (no vertex stage) was logged by the queue; it is not a prewarm failure,
		// because a state that can never be built must not become a key the pass keeps retrying.
	}
	return Added;
}

std::uint32_t FVulkanResourceManager::RegisterPrewarmComputePipelines(
	std::span<const FRHIComputePipelineDesc> Descs)
{
	std::uint32_t Added = 0;
	for (const FRHIComputePipelineDesc& Desc : Descs)
	{
		const std::size_t Before = Prewarm.CatalogCount();
		if (Prewarm.RegisterCompute(Desc) && Prewarm.CatalogCount() != Before)
		{
			++Added;
		}
	}
	return Added;
}

bool FVulkanResourceManager::EnablePipelinePrewarm(const FRHIPipelinePrewarmConfig& Config)
{
	// The DEMAND is the key set the container currently carries — `loaded ∪ recorded`, ascending, i.e.
	// exactly the sequence `SavePipelineCacheBytes` would write. Taking it HERE (not per batch) is what
	// makes the pass a snapshot: keys added to the session afterwards belong to the next arming.
	const std::vector<FPSOKey> Demand = CollectPSOKeySet();
	(void)Prewarm.Enable(Config.BatchSize, Demand);
	return true;
}

void FVulkanResourceManager::DisablePipelinePrewarm()
{
	Prewarm.Disable();
}

std::uint32_t FVulkanResourceManager::RunPipelinePrewarmBatch()
{
	// The disabled path: one bool test and nothing else. A process that never arms a prewarm therefore
	// reaches this function only if it calls it, and pays for a branch when it does.
	if (!Prewarm.IsEnabled())
	{
		return 0;
	}

	// Suppress the recorder for every creation this batch performs (see `bPrewarmReplayActive`): a
	// prewarmed PSO is not a PSO the content used. Restored on the way out so recording and prewarming
	// can be interleaved by a caller that wants both.
	const bool bWasReplaying = bPrewarmReplayActive;
	bPrewarmReplayActive = true;
	const std::uint32_t Built = Prewarm.RunBatch(&FVulkanResourceManager::BuildPrewarmPipelineThunk,
		this);
	bPrewarmReplayActive = bWasReplaying;
	return Built;
}

bool FVulkanResourceManager::GetPipelinePrewarmMissedKeys(std::vector<FPSOKey>& OutKeys) const
{
	OutKeys = Prewarm.CollectMissedKeys();
	return true;
}

void FVulkanResourceManager::GetPipelinePrewarmStats(FRHIPipelinePrewarmStats& OutStats) const
{
	// The queue owns every counter it reports (`bComplete` included: it is DERIVED from the queue
	// position, never stored, so it can never disagree with `RemainingKeyCount`).
	Prewarm.GetStats(OutStats);
}

void FVulkanResourceManager::ResetPipelinePrewarm()
{
	// The `VkPipelineCache` is deliberately NOT touched: the driver entries the pass produced survive, so
	// dropping the catalog between levels releases the SPIR-V copies without throwing the work away.
	Prewarm.Reset();
}

bool FVulkanResourceManager::BuildPrewarmPipelineThunk(void* Context,
	const FPipelinePrewarmRecord& Record)
{
	if (Context == nullptr)
	{
		return false;
	}
	return static_cast<FVulkanResourceManager*>(Context)->BuildPrewarmPipeline(Record);
}

bool FVulkanResourceManager::BuildPrewarmPipeline(const FPipelinePrewarmRecord& Record)
{
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}

	if (Record.bCompute)
	{
		const FRHIComputePipelineDesc Desc = Record.MakeComputeDesc();

		// The drift gate, and the reason a replay can be trusted at all: the descriptor rebuilt from the
		// catalog must STILL hash to the demanded key. If it does not, the record is missing a field that
		// the key function covers — building it would create a pipeline nobody asked for, which is worse
		// than reporting the key as failed.
		if (MakeComputePipelineStateKey(Desc) != Record.Key)
		{
			MAHO_LOG_ERROR("RHI.Prewarm",
				"compute prewarm record '{}' no longer hashes to its own key (the catalog is missing a "
				"field the key function covers); refusing to build it",
				Record.DebugName);
			return false;
		}

		const FRHIComputePipelineHandle Handle = CreateComputePipeline(Desc);
		if (!Handle.IsValid())
		{
			// The creation path logged the reason; releasing a handle we never got is not needed.
			return false;
		}
		(void)DestroyComputePipeline(Handle);
		return true;
	}

	const FRHIGraphicsPipelineDesc Desc = Record.MakeGraphicsDesc();
	if (MakeGraphicsPipelineStateKey(Desc) != Record.Key)
	{
		MAHO_LOG_ERROR("RHI.Prewarm",
			"graphics prewarm record '{}' no longer hashes to its own key (the catalog is missing a field "
			"the key function covers); refusing to build it",
			Record.DebugName);
		return false;
	}

	const FRHIPipelineHandle Handle = CreateGraphicsPipeline(Desc);
	if (!Handle.IsValid())
	{
		return false;
	}
	(void)DestroyPipeline(Handle);
	return true;
}

bool FVulkanResourceManager::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected: this device has no VkPipelineCache");
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	// ONE rejection helper, so every refusal below bumps the same counter and logs the same way: a
	// container that does not pass is never partially merged, which is what stops a foreign / torn file
	// from poisoning the live cache.
	const auto Reject = [this](const char* Reason) -> bool
	{
		// The shipping log level compiles `MAHO_LOG_ERROR`'s argument pack away, so the parameter would be
		// unreferenced there (`/W4` C4100). Counting it as used is the honest fix: the string is still the
		// diagnostic the debug / development builds print.
		(void)Reason;
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected the container: {} (the live cache is left untouched)", Reason);
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	};

	if (CacheBytes.size() < KPipelineCacheHeaderBytes)
	{
		return Reject("shorter than the 32-byte container header");
	}

	FRHIPipelineCacheHeader Header{};
	std::memcpy(&Header, CacheBytes.data(), sizeof(Header));

	if (Header.Magic0 != KPipelineCacheMagic0 || Header.Magic1 != KPipelineCacheMagic1)
	{
		return Reject("magic is not 'MAHOCACH'");
	}
	if (Header.Version != KPipelineCacheVersion)
	{
		// Version 2 made the `PSOKeySet` section MANDATORY. An older file cannot be read as "a v2 file with
		// no keys": that guess would either invent an empty set (silently losing a recording) or make a
		// truncated file look valid — the precise silent drift the whole container exists to prevent. So a
		// version mismatch is a REJECTION with a reason that names which side is behind.
		return Reject(Header.Version < KPipelineCacheVersion
			? "the container was written by an OLDER container version (it has no PSOKeySet section) and is "
			  "refused rather than guessed at"
			: "the container version is NEWER than this build understands");
	}
	if (Header.HeaderBytes != KPipelineCacheHeaderBytes)
	{
		return Reject("header size field disagrees with the container layout");
	}
	if (Header.VendorId != Context->GetVendorId() || Header.DeviceId != Context->GetDeviceId())
	{
		// The cross-driver crash guard: a blob from another GPU must never reach the driver.
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected a container from a DIFFERENT GPU (file {:#x}:{:#x}, this "
			"device {:#x}:{:#x})",
			Header.VendorId, Header.DeviceId, Context->GetVendorId(), Context->GetDeviceId());
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	if (Header.ApiVersion != Context->GetApiVersion())
	{
		return Reject("the payload was produced for a different Vulkan API version");
	}

	// ── Layout: header | payload | PSOKeySet section ─────────────────────────────────────────
	//
	// The section is parsed BEFORE anything reaches the driver, so a file whose key set is missing or
	// malformed is refused as a whole (no partial merge, no half-restored state).
	const std::uint64_t SectionOffset64 = static_cast<std::uint64_t>(KPipelineCacheHeaderBytes)
		+ static_cast<std::uint64_t>(Header.PayloadBytes);
	if (SectionOffset64 > CacheBytes.size())
	{
		return Reject("the payload length field disagrees with the buffer size (torn file)");
	}
	const std::size_t SectionOffset = static_cast<std::size_t>(SectionOffset64);
	if (CacheBytes.size() - SectionOffset < KPipelineCacheKeySectionHeaderBytes)
	{
		return Reject("the trailing PSOKeySet section header is missing (truncated container)");
	}

	FRHIPipelineCacheKeySectionHeader KeyHeader{};
	std::memcpy(&KeyHeader, CacheBytes.data() + SectionOffset, sizeof(KeyHeader));
	if (KeyHeader.Magic != KPipelineCacheKeySectionMagic)
	{
		return Reject("the trailing section is not a 'PSOK' PSOKeySet section");
	}
	if (KeyHeader.Version != KPipelineCacheKeySectionVersion)
	{
		return Reject("the PSOKeySet section version is not the one this build writes");
	}
	if (KeyHeader.HeaderBytes != KPipelineCacheKeySectionHeaderBytes)
	{
		return Reject("the PSOKeySet section header size disagrees with its layout");
	}

	const std::size_t  KeysOffset = SectionOffset + KPipelineCacheKeySectionHeaderBytes;
	const std::uint64_t KeyBytes64 = static_cast<std::uint64_t>(KeyHeader.KeyCount)
		* static_cast<std::uint64_t>(sizeof(FPSOKey));
	if (static_cast<std::uint64_t>(KeysOffset) + KeyBytes64 != CacheBytes.size())
	{
		return Reject("the PSOKeySet key count disagrees with the buffer size (torn file)");
	}
	const std::span<const std::byte> KeyBytes = CacheBytes.subspan(KeysOffset,
		static_cast<std::size_t>(KeyBytes64));
	// UNCONDITIONAL: an empty key array has CRC 0, which is exactly what a `KeyCount == 0` section must
	// carry. Skipping the check for the empty case would let a flipped byte inside the section HEADER (a
	// torn write) pass as "a valid empty key set".
	if (ComputePipelineCacheCrc32(KeyBytes) != KeyHeader.KeysCrc32)
	{
		return Reject("CRC-32 mismatch on the PSOKeySet section (corrupted key set)");
	}

	const std::span<const std::byte> Payload = CacheBytes.subspan(KPipelineCacheHeaderBytes,
		static_cast<std::size_t>(Header.PayloadBytes));
	if (!Payload.empty() && ComputePipelineCacheCrc32(Payload) != Header.PayloadCrc32)
	{
		return Reject("CRC-32 mismatch (corrupted payload)");
	}

	if (!Payload.empty())
	{
		// Vulkan has NO "merge these bytes" entry point: persisted data is only ever consumed through
		// `VkPipelineCacheCreateInfo::initialData`, so the blob is materialized into a TRANSIENT cache and
		// merged into the live one (`vkMergePipelineCaches`), which is the only order that keeps the PSOs
		// this process already compiled. The transient object exists for exactly two driver calls.
		VkPipelineCacheCreateInfo CacheInfo{};
		CacheInfo.sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		CacheInfo.initialDataSize = Payload.size();
		CacheInfo.pInitialData    = Payload.data();

		VkPipelineCache Transient = VK_NULL_HANDLE;
		const VkResult  CreateResult = vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Transient);
		if (CreateResult != VK_SUCCESS || Transient == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"vkCreatePipelineCache(initialData = {} bytes) failed: {}", Payload.size(),
				static_cast<int>(CreateResult));
			CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		const VkResult MergeResult = vkMergePipelineCaches(Device, Context->GetPipelineCache(), 1,
			&Transient);
		vkDestroyPipelineCache(Device, Transient, nullptr);
		if (MergeResult != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkMergePipelineCaches failed: {}",
				static_cast<int>(MergeResult));
			CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
	}

	// The keys become the HIT BASELINE of the next recording session: recording the same content again
	// then reports `KeyMissCount == 0`, which is the round-trip property the acceptance gate asserts.
	// Nothing is created here: the accepted keys are the DEMAND the F5r prewarm pass arms over (see
	// `EnablePipelinePrewarm`), so loading a container never compiles a PSO on the calling thread.
	LoadedPSOKeys.clear();
	LoadedPSOKeys.reserve(KeyHeader.KeyCount);
	for (std::uint32_t Index = 0; Index < KeyHeader.KeyCount; ++Index)
	{
		FPSOKey Key = 0;
		std::memcpy(&Key, KeyBytes.data() + static_cast<std::size_t>(Index) * sizeof(FPSOKey),
			sizeof(FPSOKey));
		LoadedPSOKeys.insert(Key);
	}

	CacheLoadedPayloadBytes.store(Header.PayloadBytes, std::memory_order_relaxed);
	bCacheLoadedFromBytes.store(true, std::memory_order_relaxed);
	MAHO_LOG_INFO("RHI.Resources",
		"pipeline cache container merged: {} payload bytes, {} PSO key(s) ({} total now)",
		Header.PayloadBytes, KeyHeader.KeyCount, QueryPipelineCacheBytes());
	return true;
}

bool FVulkanResourceManager::SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) const
{
	OutCacheBytes.clear();

	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"SavePipelineCacheBytes failed: this device has no VkPipelineCache");
		return false;
	}
	const VkPipelineCache Cache = Context->GetPipelineCache();

	std::size_t Size = 0;
	if (vkGetPipelineCacheData(Device, Cache, &Size, nullptr) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkGetPipelineCacheData(size) failed");
		return false;
	}

	std::vector<std::byte> Payload(Size);
	std::size_t            Written = Size;
	if (Written > 0)
	{
		// The driver may legitimately report FEWER bytes the second time (another thread compiled in
		// between): the returned count is the authoritative length, never the size query.
		if (vkGetPipelineCacheData(Device, Cache, &Written, Payload.data()) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkGetPipelineCacheData(payload) failed");
			return false;
		}
		Payload.resize(Written);
	}
	else
	{
		Payload.clear();
	}

	if (Payload.size() > 0xFFFFFFFFu)
	{
		MAHO_LOG_ERROR("RHI.Resources", "pipeline cache payload is {} bytes; the container is 32-bit",
			Payload.size());
		return false;
	}

	FRHIPipelineCacheHeader Header{};
	Header.VendorId     = Context->GetVendorId();
	Header.DeviceId     = Context->GetDeviceId();
	Header.ApiVersion   = Context->GetApiVersion();
	Header.PayloadBytes = static_cast<std::uint32_t>(Payload.size());
	Header.PayloadCrc32 = ComputePipelineCacheCrc32(
		std::span<const std::byte>(Payload.data(), Payload.size()));

	// ── F5: the trailing `PSOKeySet` section ─────────────────────────────────────────────────
	//
	// Written even when nothing was recorded (`KeyCount == 0`, a 16-byte section): the v2 layout is
	// unconditional, so a reader never has to distinguish "no keys" from "a truncated file".
	const std::vector<FPSOKey> KeySet = CollectPSOKeySet();
	if (KeySet.size() > 0xFFFFFFFFu)
	{
		MAHO_LOG_ERROR("RHI.Resources", "the recorded PSO key set is {} entries; the section is 32-bit",
			KeySet.size());
		return false;
	}
	const std::uint64_t KeysBytes64 = static_cast<std::uint64_t>(KeySet.size())
		* static_cast<std::uint64_t>(sizeof(FPSOKey));
	const std::uint64_t FileBytes64 = static_cast<std::uint64_t>(KPipelineCacheHeaderBytes)
		+ static_cast<std::uint64_t>(Payload.size())
		+ static_cast<std::uint64_t>(KPipelineCacheKeySectionHeaderBytes) + KeysBytes64;
	if (FileBytes64 > 0xFFFFFFFFu)
	{
		MAHO_LOG_ERROR("RHI.Resources", "the container would be {} bytes; its layout is 32-bit",
			FileBytes64);
		return false;
	}

	const std::size_t KeysOffset = KPipelineCacheHeaderBytes + Payload.size()
		+ KPipelineCacheKeySectionHeaderBytes;
	const std::size_t KeysBytes = static_cast<std::size_t>(KeysBytes64);

	OutCacheBytes.resize(static_cast<std::size_t>(FileBytes64));
	std::memcpy(OutCacheBytes.data(), &Header, sizeof(Header));
	if (!Payload.empty())
	{
		std::memcpy(OutCacheBytes.data() + KPipelineCacheHeaderBytes, Payload.data(), Payload.size());
	}

	FRHIPipelineCacheKeySectionHeader KeyHeader{};
	KeyHeader.KeyCount = static_cast<std::uint32_t>(KeySet.size());
	if (KeysBytes > 0)
	{
		std::memcpy(OutCacheBytes.data() + KeysOffset, KeySet.data(), KeysBytes);
		KeyHeader.KeysCrc32 = ComputePipelineCacheCrc32(
			std::span<const std::byte>(OutCacheBytes.data() + KeysOffset, KeysBytes));
	}
	std::memcpy(OutCacheBytes.data() + KPipelineCacheHeaderBytes + Payload.size(), &KeyHeader,
		sizeof(KeyHeader));
	return true;
}

void FVulkanResourceManager::GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) const
{
	OutStats = FRHIPipelineCacheStats{};
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return;
	}

	OutStats.bCacheValid = Context->GetPipelineCache() != VK_NULL_HANDLE;
	if (OutStats.bCacheValid)
	{
		const std::uint64_t Bytes = QueryPipelineCacheBytes();
		OutStats.CacheBytes = (Bytes > 0xFFFFFFFFu) ? 0xFFFFFFFFu
			: static_cast<std::uint32_t>(Bytes);
	}
	// The file is `header + payload` PLUS the trailing `PSOKeySet` section, so `FileBytes` reports what a
	// caller would actually write to disk (the section is `16 + KeySetCount * 8` bytes).
	const std::uint32_t KeySetCount = static_cast<std::uint32_t>(CollectPSOKeySet().size());
	OutStats.FileBytes = OutStats.CacheBytes + KPipelineCacheHeaderBytes
		+ KPipelineCacheKeySectionHeaderBytes + KeySetCount * static_cast<std::uint32_t>(sizeof(FPSOKey));
	OutStats.CachedPipelineCount = CachedPipelineCounter.load(std::memory_order_relaxed);
	OutStats.CacheHitCount       = CacheHitCounter.load(std::memory_order_relaxed);
	OutStats.LoadedPayloadBytes  = CacheLoadedPayloadBytes.load(std::memory_order_relaxed);
	OutStats.RejectedLoadCount   = CacheRejectedLoadCounter.load(std::memory_order_relaxed);
	OutStats.VendorId            = Context->GetVendorId();
	OutStats.DeviceId            = Context->GetDeviceId();
	OutStats.bLoadedFromBytes    = bCacheLoadedFromBytes.load(std::memory_order_relaxed);
}

FRHIPipelineHandle FVulkanResourceManager::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE)
	{
		return {};
	}

	// Depth-only is a first-class shape (ShadowMap / DepthPrepass): NO color attachment at all. Everything
	// below branches on these two predicates instead of assuming a color target exists.
	const bool bHasColor = Desc.ColorFormat != ERHIFormat::Unknown;
	const bool bHasDepth = Desc.DepthFormat != ERHIFormat::Unknown;

	// ── Gap #1 / 1.3: the MULTI-RENDER-TARGET tail ────────────────────────────────────────────────
	//
	// `ColorFormat` is attachment 0; `ExtraColorFormats` appends 1..N. The three constraints below are the
	// whole contract, and each of them is a validation error (or a silently wrong pipeline) if it is guessed
	// at instead of rejected:
	//   * an extra attachment with NO attachment 0 cannot be expressed by a dynamic-rendering pipeline;
	//   * more than `KMaxExtraColorAttachments` exceeds what this engine's capture path declares;
	//   * an `Unknown` entry would make `vkCreateGraphicsPipelines` read past the array or create a pipeline
	//     whose attachment count disagrees with its shader's `out` variables.
	// Rejecting all three HERE means a caller sees the mistake at pipeline creation, not at draw time.
	const std::uint32_t ExtraColorCount = static_cast<std::uint32_t>(Desc.ExtraColorFormats.size());
	if (ExtraColorCount > 0u)
	{
		if (!bHasColor)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateGraphicsPipeline('{}') asked for {} extra colour attachment(s) with no attachment 0",
				Desc.DebugName, ExtraColorCount);
			return {};
		}
		if (ExtraColorCount > KMaxExtraColorAttachments)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateGraphicsPipeline('{}') asked for {} extra colour attachment(s); the ceiling is {}",
				Desc.DebugName, ExtraColorCount, KMaxExtraColorAttachments);
			return {};
		}
		for (std::uint32_t Index = 0; Index < ExtraColorCount; ++Index)
		{
			if (Desc.ExtraColorFormats[Index] == ERHIFormat::Unknown)
			{
				MAHO_LOG_ERROR("RHI.Resources",
					"CreateGraphicsPipeline('{}') colour attachment {} is ERHIFormat::Unknown", Desc.DebugName,
					Index + 1u);
				return {};
			}
		}
	}
	const std::uint32_t ColorAttachmentCount = bHasColor ? (1u + ExtraColorCount) : 0u;

	if (Desc.VertexSpirv.empty())
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateGraphicsPipeline requires a vertex shader stage");
		return {};
	}
	if (!bHasColor && !bHasDepth)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline needs a color format, a depth format, or both");
		return {};
	}
	if (Desc.FragmentSpirv.empty() && bHasColor)
	{
		// A fragment stage is OPTIONAL only where its outputs are irrelevant (a depth-only pass). A color
		// pipeline with no fragment shader would leave its attachment unwritten, which is never intended.
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline requires a fragment shader unless it is a depth-only pipeline");
		return {};
	}

	auto CreateModule = [this](std::span<const std::uint32_t> Spirv, VkShaderModule& OutModule)
	{
		VkShaderModuleCreateInfo CreateInfo{};
		CreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		CreateInfo.codeSize = Spirv.size_bytes();
		CreateInfo.pCode    = Spirv.data();
		return vkCreateShaderModule(Device, &CreateInfo, nullptr, &OutModule) == VK_SUCCESS;
	};

	VkShaderModule VertexModule   = VK_NULL_HANDLE;
	VkShaderModule FragmentModule = VK_NULL_HANDLE;
	if (!CreateModule(Desc.VertexSpirv, VertexModule))
	{
		MAHO_LOG_ERROR("RHI.Resources", "vertex shader module creation failed");
		return {};
	}
	if (!Desc.FragmentSpirv.empty() && !CreateModule(Desc.FragmentSpirv, FragmentModule))
	{
		MAHO_LOG_ERROR("RHI.Resources", "fragment shader module creation failed");
		vkDestroyShaderModule(Device, VertexModule, nullptr);
		return {};
	}

	const std::uint32_t UniformCount = (std::min)(Desc.UniformBindingCount, KMaxUniformBindings);
	const std::uint32_t SampledCount = (std::min)(Desc.SampledTextureBindingCount,
		KMaxSampledTextureBindings);
	const std::uint32_t StorageBufferCount = (std::min)(Desc.StorageBufferBindingCount,
		KMaxStorageBufferBindings);
	const std::uint32_t StorageImageCount = (std::min)(Desc.StorageImageBindingCount,
		KMaxStorageImageBindings);
	// The GRAPHICS path used to hard-code `(U, S, 0, 0)`, so a skinned / instanced pipeline could never
	// declare its SSBO group. It now declares all four groups exactly like the compute path does.
	const VkDescriptorSetLayout SetLayout = GetSetLayout(UniformCount, SampledCount,
		StorageBufferCount, StorageImageCount);
	const auto ReleaseModules = [this, &VertexModule, &FragmentModule]()
	{
		if (FragmentModule != VK_NULL_HANDLE)
		{
			vkDestroyShaderModule(Device, FragmentModule, nullptr);
		}
		if (VertexModule != VK_NULL_HANDLE)
		{
			vkDestroyShaderModule(Device, VertexModule, nullptr);
		}
	};
	if (SetLayout == VK_NULL_HANDLE)
	{
		ReleaseModules();
		return {};
	}

	if (Desc.bUseBindlessSet1 && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline('{}') requested Set 1 Bindless, but Bindless is unavailable on this tier",
			Desc.DebugName);
		ReleaseModules();
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.bUseBindlessSet1 ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.PushConstantBytes > 0 ? &PushRange : nullptr;

	VkPipelineLayout PipelineLayout = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreatePipelineLayout failed");
		ReleaseModules();
		return {};
	}

	std::vector<VkPipelineShaderStageCreateInfo> Stages;
	Stages.reserve(2);
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_VERTEX_BIT;
		Stage.module = VertexModule;
		Stage.pName  = "main";
		Stages.push_back(Stage);
	}
	if (FragmentModule != VK_NULL_HANDLE)
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
		Stage.module = FragmentModule;
		Stage.pName  = "main";
		Stages.push_back(Stage);
	}

	std::vector<VkVertexInputBindingDescription>   BindingDescriptions;
	BindingDescriptions.reserve(Desc.VertexBindings.size());
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		VkVertexInputBindingDescription Description{};
		Description.binding   = Binding.Binding;
		Description.stride    = Binding.Stride;
		Description.inputRate = Binding.bPerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
													 : VK_VERTEX_INPUT_RATE_VERTEX;
		BindingDescriptions.push_back(Description);
	}

	std::vector<VkVertexInputAttributeDescription> AttributeDescriptions;
	AttributeDescriptions.reserve(Desc.VertexAttributes.size());
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		VkVertexInputAttributeDescription Description{};
		Description.location = Attribute.Location;
		Description.binding  = Attribute.Binding;
		Description.format   = ToVkVertexFormat(Attribute.Format);
		Description.offset   = Attribute.Offset;
		AttributeDescriptions.push_back(Description);
	}

	VkPipelineVertexInputStateCreateInfo VertexInput{};
	VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	VertexInput.vertexBindingDescriptionCount =
		static_cast<std::uint32_t>(BindingDescriptions.size());
	VertexInput.pVertexBindingDescriptions = BindingDescriptions.empty() ? nullptr
																		: BindingDescriptions.data();
	VertexInput.vertexAttributeDescriptionCount =
		static_cast<std::uint32_t>(AttributeDescriptions.size());
	VertexInput.pVertexAttributeDescriptions = AttributeDescriptions.empty() ? nullptr
																			: AttributeDescriptions.data();

	VkPipelineInputAssemblyStateCreateInfo InputAssembly{};
	InputAssembly.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	InputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo ViewportState{};
	ViewportState.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	ViewportState.viewportCount = 1;
	ViewportState.scissorCount  = 1;

	VkPipelineRasterizationStateCreateInfo Rasterization{};
	Rasterization.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	Rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	Rasterization.cullMode    = ToVkCullMode(Desc.CullMode);
	Rasterization.frontFace   = ToVkFrontFace(Desc.FrontFace);
	Rasterization.lineWidth   = 1.0f;
	// Depth bias is the ShadowMap acne / decal Z-fighting knob. It is gated on the pipeline actually
	// owning a depth attachment: `depthBiasEnable` without one is meaningless and the Validation Layer
	// flags the state as inconsistent.
	Rasterization.depthBiasEnable         = (bHasDepth && Desc.bDepthBias) ? VK_TRUE : VK_FALSE;
	Rasterization.depthBiasConstantFactor = (bHasDepth && Desc.bDepthBias) ? Desc.DepthBiasConstant : 0.0f;
	Rasterization.depthBiasSlopeFactor    = (bHasDepth && Desc.bDepthBias) ? Desc.DepthBiasSlope : 0.0f;
	Rasterization.depthBiasClamp          = 0.0f;

	VkPipelineMultisampleStateCreateInfo Multisample{};
	Multisample.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	Multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo DepthStencil{};
	DepthStencil.sType            = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	DepthStencil.depthTestEnable  = (bHasDepth && Desc.bDepthTest) ? VK_TRUE : VK_FALSE;
	DepthStencil.depthWriteEnable = (bHasDepth && Desc.bDepthWrite) ? VK_TRUE : VK_FALSE;
	DepthStencil.depthCompareOp   = ToVkCompareOp(Desc.DepthCompareOp);
	DepthStencil.depthBoundsTestEnable = VK_FALSE;
	DepthStencil.stencilTestEnable     = VK_FALSE;

	// `bAlphaBlend` is the pre-enum spelling, kept for every existing caller: it is honoured only when
	// the explicit mode was left at `Opaque`, so setting `BlendMode` always wins. The fold lives in
	// `ResolvePipelineBlendMode` (public header) because the F5 PSO key hashes the SAME effective recipe:
	// two call sites of one rule, never two copies of it.
	const ERHIBlendModeType EffectiveBlend = ResolvePipelineBlendMode(Desc);

	VkPipelineColorBlendAttachmentState ColorBlendAttachment{};
	ColorBlendAttachment.colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
		| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	ColorBlendAttachment.colorBlendOp        = VK_BLEND_OP_ADD;
	ColorBlendAttachment.alphaBlendOp        = VK_BLEND_OP_ADD;
	ColorBlendAttachment.blendEnable         = VK_FALSE;
	ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
	ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
	ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;

	switch (EffectiveBlend)
	{
	case ERHIBlendModeType::Opaque:
		// The source replaces the destination unconditionally (blend disabled).
		break;

	case ERHIBlendModeType::AlphaBlend:
		// Standard straight-alpha blending: colour is weighted by the source alpha and the destination
		// keeps `1 - SrcAlpha`; the alpha CHANNEL accumulates with `One / OneMinusSrcAlpha` so a stack of
		// transparent layers converges to opaque instead of fading out.
		ColorBlendAttachment.blendEnable         = VK_TRUE;
		ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		break;

	case ERHIBlendModeType::Additive:
		// One / One: emissive fire, muzzle flash, rain streaks, light shafts. The destination keeps
		// everything it had and the source is ADDS to it, so overlapping emitters accumulate.
		ColorBlendAttachment.blendEnable         = VK_TRUE;
		ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		break;

	case ERHIBlendModeType::PremultipliedAlpha:
		// One / OneMinusSrcAlpha: the shader has already multiplied its colour by alpha (premultiplied
		// smoke / lit particles), so the source is used verbatim and only occludes what is behind it.
		ColorBlendAttachment.blendEnable         = VK_TRUE;
		ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		break;

	case ERHIBlendModeType::Modulate:
		// DstColor / Zero: `dst = srcColor * dst`. UE's `BLEND_Modulate` (`M_DecalMap_Puddles`) is a
		// multiplicative ABSORPTION, and the fragment stage hands it `mix(vec3(1), Albedo.rgb, Opacity)`,
		// so a coverage of 0 multiplies by exactly 1 (no-op) and a coverage of 1 multiplies by the
		// authored `0.7` (30 % darker). Alpha is left alone (`Zero / One`): a modulate decal must not
		// punch a hole into the destination alpha channel other passes read.
		ColorBlendAttachment.blendEnable         = VK_TRUE;
		ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
		ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
		ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
		ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		break;
	}

	// An INTEGER colour attachment (`R32_UInt` VT page table / `R32G32_UInt` visibility buffer) cannot be
	// blended at all: Vulkan has no blend equation for an unsigned-integer format, so `blendEnable =
	// VK_TRUE` is a pipeline-creation validation error (and a driver fault on hardware that does not
	// reject it). The blend MODE of a data pass is meaningless, so the request is folded away here
	// instead of being pushed back onto every caller as "remember not to set BlendMode on this one".
	// The `One / Zero` factors keep the state obviously equivalent to "blend disabled".
	if (bHasColor && IsIntegerColorFormat(Desc.ColorFormat))
	{
		ColorBlendAttachment.blendEnable         = VK_FALSE;
		ColorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
		ColorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		ColorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	}

	// ── Gap #1 / 1.3: one blend-attachment state + one format per COLOUR ATTACHMENT ───────────────────
	//
	// Attachment 0 is the state computed above. Every EXTRA attachment gets the SAME recipe, except that an
	// INTEGER format folds it to `blendEnable = VK_FALSE` for exactly the same Vulkan reason as above (a
	// multi-target data pass -- a visibility buffer writing `R32G32_UInt` beside colour -- would otherwise be
	// rejected at pipeline creation).
	//
	// Both arrays live on the stack: `KMaxExtraColorAttachments == 3` bounds the pipeline at four attachments,
	// which is the Vulkan FLOOR for `maxColorAttachments`, so a fixed-size array is always sufficient and this
	// path never allocates.
	std::array<VkPipelineColorBlendAttachmentState, 1u + KMaxExtraColorAttachments> ColorBlendAttachments{};
	std::array<VkFormat, 1u + KMaxExtraColorAttachments>                            ColorFormats{};
	if (ColorAttachmentCount > 0u)
	{
		ColorBlendAttachments[0] = ColorBlendAttachment;
		ColorFormats[0]          = ToVkFormat(Desc.ColorFormat);
		for (std::uint32_t Index = 0; Index < ExtraColorCount; ++Index)
		{
			const ERHIFormat ExtraFormat = Desc.ExtraColorFormats[Index];
			ColorFormats[Index + 1u]     = ToVkFormat(ExtraFormat);
			VkPipelineColorBlendAttachmentState Extra = ColorBlendAttachment;
			if (IsIntegerColorFormat(ExtraFormat))
			{
				Extra.blendEnable         = VK_FALSE;
				Extra.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
				Extra.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
				Extra.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
				Extra.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
			}
			ColorBlendAttachments[Index + 1u] = Extra;
		}
	}

	VkPipelineColorBlendStateCreateInfo ColorBlend{};
	ColorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	// A depth-only pipeline has NO color attachment, so the blend state must be empty too: a
	// `attachmentCount` of 1 against a zero colorAttachmentCount in the pipeline-rendering info is a
	// validation error.
	ColorBlend.attachmentCount = ColorAttachmentCount;
	ColorBlend.pAttachments    = bHasColor ? ColorBlendAttachments.data() : nullptr;

	const std::array<VkDynamicState, 2> DynamicStates = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
	};
	VkPipelineDynamicStateCreateInfo DynamicState{};
	DynamicState.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	DynamicState.dynamicStateCount = static_cast<std::uint32_t>(DynamicStates.size());
	DynamicState.pDynamicStates    = DynamicStates.data();

	// Dynamic Rendering describes the attachments in the pipeline itself: `VkPipelineRenderingCreateInfo`
	// is always used, so no `VkRenderPass` compatibility object is needed.
	const VkFormat DepthFormatValue = bHasDepth ? ToVkFormat(Desc.DepthFormat) : VK_FORMAT_UNDEFINED;

	VkPipelineRenderingCreateInfo RenderingCreateInfo{};

	VkGraphicsPipelineCreateInfo PipelineInfo{};
	PipelineInfo.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	PipelineInfo.stageCount          = static_cast<std::uint32_t>(Stages.size());
	PipelineInfo.pStages             = Stages.data();
	PipelineInfo.pVertexInputState   = &VertexInput;
	PipelineInfo.pInputAssemblyState = &InputAssembly;
	PipelineInfo.pViewportState      = &ViewportState;
	PipelineInfo.pRasterizationState = &Rasterization;
	PipelineInfo.pMultisampleState   = &Multisample;
	PipelineInfo.pDepthStencilState  = &DepthStencil;
	PipelineInfo.pColorBlendState    = &ColorBlend;
	PipelineInfo.pDynamicState       = &DynamicState;
	PipelineInfo.layout              = PipelineLayout;

	RenderingCreateInfo.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
	// Depth-only: zero color attachments and a NULL format array (not a one-entry array holding
	// VK_FORMAT_UNDEFINED, which the layer rejects). A multi-target pipeline passes the WHOLE array it built
	// above, attachment 0 first, so `pColorAttachmentFormats[i]` and the shader's `layout(location = i) out`
	// are the same attachment by construction.
	RenderingCreateInfo.colorAttachmentCount    = ColorAttachmentCount;
	RenderingCreateInfo.pColorAttachmentFormats = bHasColor ? ColorFormats.data() : nullptr;
	RenderingCreateInfo.depthAttachmentFormat   = DepthFormatValue;
	PipelineInfo.pNext                          = &RenderingCreateInfo;
	PipelineInfo.renderPass                     = VK_NULL_HANDLE;

	VkPipeline Pipeline = VK_NULL_HANDLE;
	// Wave 2C / W2C.3: the DEVICE-OWNED cache, never `VK_NULL_HANDLE`. The payload size is sampled first
	// so a creation that does not grow it is recorded as a persisted-cache HIT by `NotePipelineCreated`.
	const VkPipelineCache PipelineCache = (Context != nullptr) ? Context->GetPipelineCache()
		: VK_NULL_HANDLE;
	const std::uint64_t   CacheBytesBefore = QueryPipelineCacheBytes();
	const VkResult Result = vkCreateGraphicsPipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);
	ReleaseModules();

	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateGraphicsPipelines failed: {}",
			static_cast<int>(Result));
		vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
		return {};
	}
	NotePipelineCreated(CacheBytesBefore);

	// ── F5: the ONE PSO-key recording hook (graphics) ────────────────────────────────────────
	//
	// Placed AFTER the driver accepted the creation, so the recorded set is exactly "PSO states this
	// process really created" (UE's `BoundPSOsOnly` semantic) — a rejected descriptor is never recorded.
	// The counts passed in are the ones the pipeline was REALLY built with, not the raw descriptor
	// fields, so the key names the pipeline that exists rather than the request that produced it.
	//
	// This call observes only: it cannot reorder, retarget or re-describe the pipeline above. The KEY is
	// built inside the recorder, behind its own flag test, so a recording-off run never pays for the hash.
	RecordGraphicsPipelineCreation(Desc,
		FRHIPipelineBindingCounts{ UniformCount, SampledCount, StorageBufferCount, StorageImageCount });

	FVulkanPipeline Entry{};
	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = PipelineLayout;
	Entry.SetLayout                  = SetLayout;
	Entry.UniformBindingCount        = UniformCount;
	Entry.SampledTextureBindingCount = SampledCount;
	Entry.StorageBufferBindingCount  = StorageBufferCount;
	Entry.StorageImageBindingCount   = StorageImageCount;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.bCompute                   = false;
	return Pipelines.Add(Entry);
}

FRHIComputePipelineHandle FVulkanResourceManager::CreateComputePipeline(
	const FRHIComputePipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE)
	{
		return {};
	}
	if (Desc.ComputeSpirv.empty())
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateComputePipeline requires SPIR-V compute bytecode ('{}')",
			Desc.DebugName);
		return {};
	}

	VkShaderModuleCreateInfo ModuleInfo{};
	ModuleInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	ModuleInfo.codeSize = Desc.ComputeSpirv.size_bytes();
	ModuleInfo.pCode    = Desc.ComputeSpirv.data();

	VkShaderModule Module = VK_NULL_HANDLE;
	if (vkCreateShaderModule(Device, &ModuleInfo, nullptr, &Module) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "compute shader module creation failed ('{}')",
			Desc.DebugName);
		return {};
	}

	const std::uint32_t UniformCount = (std::min)(Desc.UniformBindingCount, KMaxUniformBindings);
	const std::uint32_t SampledCount = (std::min)(Desc.SampledTextureBindingCount,
		KMaxSampledTextureBindings);
	const std::uint32_t StorageCount = (std::min)(Desc.StorageBufferBindingCount,
		KMaxStorageBufferBindings);
	const std::uint32_t ImageCount   = (std::min)(Desc.StorageImageBindingCount,
		KMaxStorageImageBindings);

	const VkDescriptorSetLayout SetLayout = GetSetLayout(UniformCount, SampledCount, StorageCount,
		ImageCount);
	if (SetLayout == VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	if (Desc.bUseBindlessSet1 && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateComputePipeline('{}') requested Set 1 Bindless, but Bindless is unavailable on this tier",
			Desc.DebugName);
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.bUseBindlessSet1 ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.PushConstantBytes > 0 ? &PushRange : nullptr;

	VkPipelineLayout PipelineLayout = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "compute vkCreatePipelineLayout failed ('{}')",
			Desc.DebugName);
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	VkComputePipelineCreateInfo PipelineInfo{};
	PipelineInfo.sType        = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	PipelineInfo.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	PipelineInfo.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	PipelineInfo.stage.module = Module;
	PipelineInfo.stage.pName  = "main";
	PipelineInfo.layout       = PipelineLayout;

	VkPipeline Pipeline = VK_NULL_HANDLE;
	// Same contract as the graphics path: the ONE device-owned cache, plus the before / after payload
	// sample that turns "the persisted bytes saved a compilation" into a counter.
	const VkPipelineCache PipelineCache = (Context != nullptr) ? Context->GetPipelineCache()
		: VK_NULL_HANDLE;
	const std::uint64_t   CacheBytesBefore = QueryPipelineCacheBytes();
	const VkResult Result = vkCreateComputePipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);
	vkDestroyShaderModule(Device, Module, nullptr);

	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateComputePipelines failed ('{}'): {}",
			Desc.DebugName, static_cast<int>(Result));
		vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
		return {};
	}
	NotePipelineCreated(CacheBytesBefore);

	// ── F5: the ONE PSO-key recording hook (compute) ─────────────────────────────────────────
	//
	// Same contract as the graphics hook above: observe a creation the driver already accepted, hash it
	// (only while recording), count hit / miss. Nothing here can change what was created.
	RecordComputePipelineCreation(Desc,
		FRHIPipelineBindingCounts{ UniformCount, SampledCount, StorageCount, ImageCount });

	FVulkanPipeline Entry{};
	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = PipelineLayout;
	Entry.SetLayout                  = SetLayout;
	Entry.UniformBindingCount        = UniformCount;
	Entry.SampledTextureBindingCount = SampledCount;
	Entry.StorageBufferBindingCount  = StorageCount;
	Entry.StorageImageBindingCount   = ImageCount;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.bCompute                   = true;
	return ComputePipelines.Add(Entry);
}

bool FVulkanResourceManager::DestroyComputePipeline(FRHIComputePipelineHandle Handle)
{
	FVulkanPipeline Entry;
	if (!ComputePipelines.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyComputePipeline ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::ComputePipeline;
	Delete.Pipeline = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::GetComputePipeline(FRHIComputePipelineHandle Handle,
	FVulkanPipeline& Out) const
{
	return ComputePipelines.Get(Handle, Out);
}

bool FVulkanResourceManager::DestroyPipeline(FRHIPipelineHandle Handle)
{
	FVulkanPipeline Entry;
	if (!Pipelines.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyPipeline ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::Pipeline;
	Delete.Pipeline = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

void FVulkanResourceManager::SetActiveSlot(std::size_t Slot)
{
	ActiveSlot = (Slot < Pending.size()) ? Slot : 0;
}

void FVulkanResourceManager::PushDeferred(FDeferredDelete&& Entry)
{
	std::lock_guard Lock(DeferredMutex);
	if (Pending.empty())
	{
		ReleaseDeferred(Entry);
		return;
	}
	Pending[ActiveSlot].push_back(std::move(Entry));
}

void FVulkanResourceManager::ReleaseDeferred(FDeferredDelete& Entry)
{
	if (Device == VK_NULL_HANDLE)
	{
		return;
	}

	switch (Entry.Type)
	{
	case EDeferredType::Buffer:
		if (Entry.Buffer.Buffer != VK_NULL_HANDLE)
		{
			vmaDestroyBuffer(Allocator, Entry.Buffer.Buffer, Entry.Buffer.Allocation);
		}
		break;

	case EDeferredType::Texture:
		if (Entry.Texture.View != VK_NULL_HANDLE)
		{
			vkDestroyImageView(Device, Entry.Texture.View, nullptr);
		}
		// The per-level storage views are owned by the texture, so they die with it — a leaked
		// `VkImageView` here would keep the image's memory alive past `vmaDestroyImage`.
		if (Entry.Texture.StorageMipViews)
		{
			for (std::uint32_t Mip = 0; Mip < Entry.Texture.StorageMipViews->Count; ++Mip)
			{
				if (Entry.Texture.StorageMipViews->Views[Mip] != VK_NULL_HANDLE)
				{
					vkDestroyImageView(Device, Entry.Texture.StorageMipViews->Views[Mip], nullptr);
				}
			}
			Entry.Texture.StorageMipViews.reset();
		}
		if (Entry.Texture.Image != VK_NULL_HANDLE)
		{
			vmaDestroyImage(Allocator, Entry.Texture.Image, Entry.Texture.Allocation);
		}
		break;

	case EDeferredType::Pipeline:
		if (Entry.Pipeline.Pipeline != VK_NULL_HANDLE)
		{
			vkDestroyPipeline(Device, Entry.Pipeline.Pipeline, nullptr);
		}
		if (Entry.Pipeline.Layout != VK_NULL_HANDLE)
		{
			vkDestroyPipelineLayout(Device, Entry.Pipeline.Layout, nullptr);
		}
		break;

	case EDeferredType::ComputePipeline:
		// The Set 0 layout is SHARED and owned by the layout cache, so it is never destroyed here.
		if (Entry.Pipeline.Pipeline != VK_NULL_HANDLE)
		{
			vkDestroyPipeline(Device, Entry.Pipeline.Pipeline, nullptr);
		}
		if (Entry.Pipeline.Layout != VK_NULL_HANDLE)
		{
			vkDestroyPipelineLayout(Device, Entry.Pipeline.Layout, nullptr);
		}
		break;
	}
}

void FVulkanResourceManager::FlushDeferredDeletes(std::size_t Slot)
{
	if (Pending.empty() || Slot >= Pending.size())
	{
		return;
	}

	std::vector<FDeferredDelete> ToRelease;
	std::vector<std::uint32_t>   BindlessToFree;
	{
		std::lock_guard Lock(DeferredMutex);
		// Two-cycle ring: what was pushed two BeginFrameSlot calls ago is released now, because by then
		// every slot in the ring has been fenced at least once since the push.
		ToRelease.swap(Quarantine[Slot]);
		Quarantine[Slot] = std::move(Pending[Slot]);
		Pending[Slot].clear();
	}

	// The bindless table uses the same two-cycle quarantine: a slot released K frames ago only becomes
	// reusable now, so no in-flight descriptor can still be pointing at it.
	{
		std::lock_guard Lock(BindlessMutex);
		if (QuarantineBindless.size() > Slot)
		{
			BindlessToFree.swap(QuarantineBindless[Slot]);
			if (PendingBindless.size() > Slot)
			{
				QuarantineBindless[Slot] = std::move(PendingBindless[Slot]);
			}
			BindlessFreeList.insert(BindlessFreeList.end(), BindlessToFree.begin(), BindlessToFree.end());
		}
	}

	for (FDeferredDelete& Entry : ToRelease)
	{
		ReleaseDeferred(Entry);
	}
}

void FVulkanResourceManager::FlushAllDeferredDeletes()
{
	std::vector<FDeferredDelete> ToRelease;
	{
		std::lock_guard Lock(DeferredMutex);
		for (std::size_t Slot = 0; Slot < Pending.size(); ++Slot)
		{
			for (FDeferredDelete& Entry : Pending[Slot])
			{
				ToRelease.push_back(std::move(Entry));
			}
			Pending[Slot].clear();
			for (FDeferredDelete& Entry : Quarantine[Slot])
			{
				ToRelease.push_back(std::move(Entry));
			}
			Quarantine[Slot].clear();
		}
	}

	for (FDeferredDelete& Entry : ToRelease)
	{
		ReleaseDeferred(Entry);
	}

	// The table is being torn down with the device, so every retired slot is simply returned: there is no
	// in-flight frame left to alias it.
	{
		std::lock_guard Lock(BindlessMutex);
		for (std::vector<std::uint32_t>& Retired : PendingBindless)
		{
			BindlessFreeList.insert(BindlessFreeList.end(), Retired.begin(), Retired.end());
			Retired.clear();
		}
		for (std::vector<std::uint32_t>& Retired : QuarantineBindless)
		{
			BindlessFreeList.insert(BindlessFreeList.end(), Retired.begin(), Retired.end());
			Retired.clear();
		}
	}
}

std::size_t FVulkanResourceManager::GetPendingDeleteCount() const
{
	std::lock_guard Lock(DeferredMutex);
	std::size_t Count = 0;
	for (const std::vector<FDeferredDelete>& Slot : Pending)
	{
		Count += Slot.size();
	}
	for (const std::vector<FDeferredDelete>& Slot : Quarantine)
	{
		Count += Slot.size();
	}
	return Count;
}

} // namespace Maho::RHI