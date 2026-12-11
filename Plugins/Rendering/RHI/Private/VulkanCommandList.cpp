/// @file
/// @brief Command-list recording and the `PerSlot x PerWorker` pool manager.

#include "VulkanCommandList.h"

#include "VulkanContext.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

/// @brief `(slot, worker, local)` is bit-packed into the 32-bit handle index: 8 / 12 / 12 bits.
constexpr std::uint32_t KSlotShift   = 24;
constexpr std::uint32_t KWorkerShift = 12;
constexpr std::uint32_t KLocalMask   = 0xFFFu;

/// @brief Slot byte that marks an ASYNC-COMPUTE handle (`Resolve` and `ResolveAsync` are disjoint).
///
/// No frame slot can ever be `0xFF`: `IRHI::InitializeForPlatform` rejects `K > KMaxFramesInFlight` (16).
constexpr std::uint32_t KAsyncSlotSentinel = 0xFFu;

constexpr std::uint32_t KDescriptorSetsPerPool      = 256;
constexpr std::uint32_t KUniformDescriptorsPerPool  = 1024;
constexpr std::uint32_t KSampledDescriptorsPerPool  = 1024;
constexpr std::uint32_t KStorageDescriptorsPerPool  = 1024;

} // namespace

FVulkanCommandList::FVulkanCommandList(FVulkanContext& InContext, FVulkanResourceManager& InResources,
	FWorkerCommandBucket& InBucket,
	VkCommandBuffer InCommandBuffer, FRHICommandListHandle InHandle)
	: Context(InContext)
	, Resources(InResources)
	, Bucket(InBucket)
	, CommandBuffer(InCommandBuffer)
	, Handle(InHandle)
{
}

bool FVulkanCommandList::ResolveTexture(FRHITextureHandle Texture, FVulkanTexture& Out) const
{
	if (!Resources.GetTexture(Texture, Out))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "recording referenced a stale texture handle ({}/{})",
			Texture.Index, Texture.Generation);
		return false;
	}
	return true;
}

void FVulkanCommandList::Begin()
{
	if (CommandBuffer == VK_NULL_HANDLE || bRecording)
	{
		return;
	}

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	// A per-slot pool reset is what normally puts a recycled buffer back into the initial state, and it
	// always runs after that slot's fence was waited. The ASYNC list (Wave 2C / W2C.3) is handed out from
	// a pool that is still live, so it is reset explicitly here: `vkResetCommandBuffer` on an already-
	// initial buffer is a no-op by specification, which makes `Begin()` legal in every reachable state
	// instead of relying on "somebody else reset the pool first".
	(void)vkResetCommandBuffer(CommandBuffer, 0);

	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkBeginCommandBuffer failed");
		return;
	}

	bRecording        = true;
	bRendering        = false;
	bHasBoundPipeline = false;
	BoundPipeline     = FVulkanPipeline{};
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ResetPendingBindings();
}

void FVulkanCommandList::ResetPendingBindings()
{
	bDescriptorsDirty = false;
	for (FPendingUniform& Pending : PendingUniforms)
	{
		Pending = FPendingUniform{};
	}
	for (FPendingSampledTexture& Pending : PendingSampledTextures)
	{
		Pending = FPendingSampledTexture{};
	}
	for (FPendingStorageBuffer& Pending : PendingStorageBuffers)
	{
		Pending = FPendingStorageBuffer{};
	}
	for (FPendingStorageImage& Pending : PendingStorageImages)
	{
		Pending = FPendingStorageImage{};
	}
}

void FVulkanCommandList::End()
{
	if (!bRecording)
	{
		return;
	}

	if (bRendering)
	{
		EndRendering();
	}
	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkEndCommandBuffer failed");
	}
	bRecording = false;
}

void FVulkanCommandList::TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState,
	ERHITextureState NewState)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return;
	}

	RecordImageBarrier(CommandBuffer, Resolved.Image, Resolved.Aspect, OldState, NewState);
}

void FVulkanCommandList::BeginRendering(const FRHIRenderingInfo& Info)
{
	if (!bRecording || bRendering)
	{
		return;
	}

	std::uint32_t                                              ColorCount = 0;
	std::array<VkRenderingAttachmentInfo, KMaxColorAttachments> ColorAttachments{};

	for (const FRHIRenderingColorAttachment& Attachment : Info.ColorAttachments)
	{
		if (ColorCount >= KMaxColorAttachments)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "BeginRendering exceeds {} color attachments",
				KMaxColorAttachments);
			return;
		}

		FVulkanTexture Resolved;
		if (!ResolveTexture(Attachment.Texture, Resolved))
		{
			return;
		}

		VkRenderingAttachmentInfo& Out = ColorAttachments[ColorCount];
		Out.sType         = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		Out.imageView     = Resolved.View;
		Out.imageLayout   = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		Out.loadOp        = ToVkLoadOp(Attachment.LoadOp);
		Out.storeOp       = ToVkStoreOp(Attachment.StoreOp);
		// `VkClearColorValue` is a UNION: writing the `float32` arm of an INTEGER attachment stores the
		// FLOAT BIT PATTERN instead of the integer the caller named, and a visibility buffer / VT page
		// table then reads `0x3F800000` where it asked for `1`. `FRHIClearColor` stays the interface (it
		// carries no format), so the integer arm is selected from the texture's own format and the value
		// is the one the caller spelled (e.g. `{7, 9, 0, 0}` -> `{7u, 9u, 0u, 0u}`).
		if (IsIntegerColorFormat(Resolved.Format))
		{
			Out.clearValue.color.uint32[0] = static_cast<std::uint32_t>(Attachment.ClearValue.R);
			Out.clearValue.color.uint32[1] = static_cast<std::uint32_t>(Attachment.ClearValue.G);
			Out.clearValue.color.uint32[2] = static_cast<std::uint32_t>(Attachment.ClearValue.B);
			Out.clearValue.color.uint32[3] = static_cast<std::uint32_t>(Attachment.ClearValue.A);
		}
		else
		{
			Out.clearValue.color = VkClearColorValue{ { Attachment.ClearValue.R,
				Attachment.ClearValue.G, Attachment.ClearValue.B, Attachment.ClearValue.A } };
		}
		++ColorCount;
	}

	bool                      bHasDepth       = false;
	VkRenderingAttachmentInfo DepthAttachment{};

	if (Info.DepthAttachment != nullptr)
	{
		FVulkanTexture Resolved;
		if (!ResolveTexture(Info.DepthAttachment->Texture, Resolved))
		{
			return;
		}

		DepthAttachment.sType         = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		DepthAttachment.imageView     = Resolved.View;
		DepthAttachment.imageLayout   = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		DepthAttachment.loadOp        = ToVkLoadOp(Info.DepthAttachment->LoadOp);
		DepthAttachment.storeOp       = ToVkStoreOp(Info.DepthAttachment->StoreOp);
		DepthAttachment.clearValue.depthStencil = VkClearDepthStencilValue{
			Info.DepthAttachment->ClearDepth, 0 };
		bHasDepth = true;
	}

	const VkExtent2D Area{ Info.RenderArea.Width, Info.RenderArea.Height };

	// Dynamic Rendering: no render pass, no framebuffer, no attachment objects at all.
	VkRenderingInfo Rendering{};
	Rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
	Rendering.renderArea           = VkRect2D{ VkOffset2D{ 0, 0 }, Area };
	Rendering.layerCount           = 1;
	Rendering.colorAttachmentCount = ColorCount;
	Rendering.pColorAttachments    = ColorCount > 0 ? ColorAttachments.data() : nullptr;
	Rendering.pDepthAttachment     = bHasDepth ? &DepthAttachment : nullptr;

	vkCmdBeginRendering(CommandBuffer, &Rendering);
	bRendering = true;

	if (Area.width > 0 && Area.height > 0)
	{
		// Dynamic viewport/scissor; seeding them from the render area means an upper layer that forgets
		// to set them still records a valid draw instead of undefined state.
		SetViewport(0.0f, 0.0f, static_cast<float>(Area.width), static_cast<float>(Area.height));
		SetScissor(0, 0, Area.width, Area.height);
	}
}

void FVulkanCommandList::EndRendering()
{
	if (!bRecording || !bRendering)
	{
		return;
	}

	vkCmdEndRendering(CommandBuffer);
	bRendering = false;
}

void FVulkanCommandList::SetViewport(float X, float Y, float Width, float Height, float MinDepth,
	float MaxDepth)
{
	if (!bRecording)
	{
		return;
	}
	VkViewport Viewport{ X, Y, Width, Height, MinDepth, MaxDepth };
	vkCmdSetViewport(CommandBuffer, 0, 1, &Viewport);
}

void FVulkanCommandList::SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width,
	std::uint32_t Height)
{
	if (!bRecording)
	{
		return;
	}
	VkRect2D Scissor{ VkOffset2D{ X, Y }, VkExtent2D{ Width, Height } };
	vkCmdSetScissor(CommandBuffer, 0, 1, &Scissor);
}

void FVulkanCommandList::BindPipeline(FRHIPipelineHandle Pipeline)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindPipeline referenced a stale pipeline handle ({}/{})",
			Pipeline.Index, Pipeline.Generation);
		return;
	}

	BoundPipeline     = Resolved;
	bHasBoundPipeline = true;
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ResetPendingBindings();
	vkCmdBindPipeline(CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, BoundPipeline.Pipeline);
	if (BoundPipeline.bUseBindlessSet1)
	{
		const VkDescriptorSet BindlessSet = Resources.GetBindlessDescriptorSet();
		if (BindlessSet != VK_NULL_HANDLE)
		{
			vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
				BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
		}
	}
}

void FVulkanCommandList::BindComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindComputePipeline referenced a stale compute handle ({}/{})", Pipeline.Index,
			Pipeline.Generation);
		return;
	}

	BoundPipeline     = Resolved;
	bHasBoundPipeline = true;
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_COMPUTE;
	ResetPendingBindings();
	vkCmdBindPipeline(CommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, BoundPipeline.Pipeline);
	if (BoundPipeline.bUseBindlessSet1)
	{
		const VkDescriptorSet BindlessSet = Resources.GetBindlessDescriptorSet();
		if (BindlessSet != VK_NULL_HANDLE)
		{
			vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
				BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
		}
	}
}

void FVulkanCommandList::BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset)
{
	if (!bRecording)
	{
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindVertexBuffer referenced a stale buffer handle");
		return;
	}
	const VkDeviceSize VkOffset = Offset;
	vkCmdBindVertexBuffers(CommandBuffer, Binding, 1, &Resolved.Buffer, &VkOffset);
}

void FVulkanCommandList::BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset,
	bool bIndex32)
{
	if (!bRecording)
	{
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindIndexBuffer referenced a stale buffer handle");
		return;
	}
	vkCmdBindIndexBuffer(CommandBuffer, Resolved.Buffer, Offset,
		bIndex32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
}

void FVulkanCommandList::BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset, std::uint64_t Range)
{
	if (!bRecording)
	{
		return;
	}
	if (Binding >= KMaxUniformBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer binding {} exceeds KMaxUniformBindings",
			Binding);
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer referenced a stale buffer handle");
		return;
	}

	PendingUniforms[Binding].Buffer = Resolved;
	PendingUniforms[Binding].Offset = Offset;
	PendingUniforms[Binding].Range  = Range;
	PendingUniforms[Binding].bBound = true;
	bDescriptorsDirty               = true;
}

void FVulkanCommandList::BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
	ERHISamplerType Sampler)
{
	if (!bRecording)
	{
		return;
	}
	if (Binding >= KMaxSampledTextureBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} exceeds KMaxSampledTextureBindings", Binding);
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return;
	}

	if (Resolved.View == VK_NULL_HANDLE)
	{
		// A transfer-only texture has no image view, so it can never be sampled. Reporting it here is
		// what turns a silently-black draw into one actionable line of log output.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} requires a texture created with ERHITextureUsage::Sampled",
			Binding);
		return;
	}

	PendingSampledTextures[Binding].Texture = Resolved;
	PendingSampledTextures[Binding].Sampler = Resources.GetSampler(Sampler);
	PendingSampledTextures[Binding].bBound  = true;
	bDescriptorsDirty                       = true;
}

void FVulkanCommandList::PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset,
	std::uint32_t SizeBytes, const void* Data)
{
	if (!bRecording || Data == nullptr || SizeBytes == 0)
	{
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushConstants referenced a stale pipeline handle");
		return;
	}

	vkCmdPushConstants(CommandBuffer, Resolved.Layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, Offset, SizeBytes, Data);
}

bool FVulkanCommandList::EnsureDescriptorPool()
{
	if (Bucket.DescriptorPool != VK_NULL_HANDLE)
	{
		return true;
	}

	// ONE Set 0 carries all four descriptor types, so ONE pool serves them: a pool that only declares
	// UNIFORM_BUFFER makes `vkAllocateDescriptorSets` fail the moment a pipeline binds a sampled texture
	// OR an SSBO, and that failure is reported as an opaque `VK_ERROR_OUT_OF_POOL_MEMORY`.
	const std::array<VkDescriptorPoolSize, 4> PoolSizes = {
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, KUniformDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, KSampledDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, KStorageDescriptorsPerPool },
		VkDescriptorPoolSize{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, KStorageDescriptorsPerPool },
	};

	VkDescriptorPoolCreateInfo CreateInfo{};
	CreateInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	CreateInfo.maxSets       = KDescriptorSetsPerPool;
	CreateInfo.poolSizeCount = static_cast<std::uint32_t>(PoolSizes.size());
	CreateInfo.pPoolSizes    = PoolSizes.data();

	const VkDevice Device = Context.GetDevice();
	return vkCreateDescriptorPool(Device, &CreateInfo, nullptr, &Bucket.DescriptorPool) == VK_SUCCESS;
}

void FVulkanCommandList::FlushPendingDescriptors()
{
	if (!bHasBoundPipeline || !bDescriptorsDirty)
	{
		return;
	}

	const std::uint32_t UniformCount = BoundPipeline.UniformBindingCount;
	const std::uint32_t SampledCount = BoundPipeline.SampledTextureBindingCount;
	const std::uint32_t StorageCount = BoundPipeline.StorageBufferBindingCount;
	const std::uint32_t ImageCount   = BoundPipeline.StorageImageBindingCount;
	if (UniformCount == 0 && SampledCount == 0 && StorageCount == 0 && ImageCount == 0)
	{
		bDescriptorsDirty = false;
		return;
	}

	// The pipeline already carries the Set 0 layout it was created with, so the recording path never
	// touches the layout cache (and therefore never takes that lock).
	const VkDescriptorSetLayout SetLayout = BoundPipeline.SetLayout;
	if (SetLayout == VK_NULL_HANDLE)
	{
		bDescriptorsDirty = false;
		return;
	}

	const VkDevice Device = Context.GetDevice();

	VkDescriptorSet DescriptorSet = VK_NULL_HANDLE;
	bool            bAllocated    = false;
	for (std::uint32_t Attempt = 0; Attempt < 2 && !bAllocated; ++Attempt)
	{
		if (!EnsureDescriptorPool())
		{
			break;
		}

		VkDescriptorSetAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		AllocateInfo.descriptorPool     = Bucket.DescriptorPool;
		AllocateInfo.descriptorSetCount = 1;
		AllocateInfo.pSetLayouts        = &SetLayout;

		const VkResult Result = vkAllocateDescriptorSets(Device, &AllocateInfo, &DescriptorSet);
		if (Result == VK_SUCCESS)
		{
			bAllocated = true;
			break;
		}
		if (Result != VK_ERROR_OUT_OF_POOL_MEMORY && Result != VK_ERROR_FRAGMENTED_POOL)
		{
			break;
		}

		// Pool exhausted: retire it (it is destroyed on the next slot reset) and open a fresh one.
		Bucket.RetiredPools.push_back(Bucket.DescriptorPool);
		Bucket.DescriptorPool = VK_NULL_HANDLE;
	}

	if (!bAllocated)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "transient descriptor pool allocation failed");
		bDescriptorsDirty = false;
		return;
	}

	constexpr std::uint32_t KMaxWrites = KMaxUniformBindings + KMaxSampledTextureBindings
		+ KMaxStorageBufferBindings + KMaxStorageImageBindings;
	std::array<VkDescriptorBufferInfo, KMaxUniformBindings + KMaxStorageBufferBindings> BufferInfos{};
	std::array<VkDescriptorImageInfo, KMaxSampledTextureBindings + KMaxStorageImageBindings> ImageInfos{};
	std::array<VkWriteDescriptorSet, KMaxWrites>                  Writes{};
	std::uint32_t                                                 WriteCount = 0;

	for (std::uint32_t Binding = 0; Binding < UniformCount && Binding < KMaxUniformBindings; ++Binding)
	{
		if (!PendingUniforms[Binding].bBound)
		{
			continue;
		}

		BufferInfos[Binding].buffer = PendingUniforms[Binding].Buffer.Buffer;
		BufferInfos[Binding].offset = PendingUniforms[Binding].Offset;
		BufferInfos[Binding].range  = PendingUniforms[Binding].Range == 0
			? VK_WHOLE_SIZE
			: PendingUniforms[Binding].Range;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = Binding;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		Writes[WriteCount].pBufferInfo     = &BufferInfos[Binding];
		++WriteCount;
	}

	for (std::uint32_t Slot = 0; Slot < SampledCount && Slot < KMaxSampledTextureBindings; ++Slot)
	{
		const FPendingSampledTexture& Pending = PendingSampledTextures[Slot];
		if (!Pending.bBound || Pending.Texture.View == VK_NULL_HANDLE)
		{
			continue;
		}

		ImageInfos[Slot].sampler     = Pending.Sampler;
		ImageInfos[Slot].imageView   = Pending.Texture.View;
		// `UploadTexture` leaves every texture in this layout (it is also the only state the RDG ever
		// asks a sampled texture for), so the descriptor states it without a second bookkeeping field.
		ImageInfos[Slot].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KMaxUniformBindings + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		Writes[WriteCount].pImageInfo      = &ImageInfos[Slot];
		++WriteCount;
	}

	// Storage buffers (Set 0 slots 8..11). Same bind point, same set: a compute dispatch and a graphics
	// draw read the SSBO group out of ONE descriptor write, which is why the group lives in Set 0.
	for (std::uint32_t Slot = 0; Slot < StorageCount && Slot < KMaxStorageBufferBindings; ++Slot)
	{
		const FPendingStorageBuffer& Pending = PendingStorageBuffers[Slot];
		if (!Pending.bBound)
		{
			continue;
		}

		const std::uint32_t InfoIndex = KMaxUniformBindings + Slot;
		BufferInfos[InfoIndex].buffer = Pending.Buffer.Buffer;
		BufferInfos[InfoIndex].offset = Pending.Offset;
		BufferInfos[InfoIndex].range  = Pending.Range == 0 ? VK_WHOLE_SIZE : Pending.Range;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KStorageBufferBindingBase + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Writes[WriteCount].pBufferInfo     = &BufferInfos[InfoIndex];
		++WriteCount;
	}

	// Storage images (Set 0 slots 0..3 -> bindings 20..23, `KStorageImageBindingBase + i`), always declared in
	// GENERAL: that is the only
	// layout a shader may `imageStore` into, and the RDG/caller is responsible for having transitioned it
	// there. A multi-mip storage texture binds the SINGLE-LEVEL view of the requested mip, never the
	// full-mip view (`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` forbids `levelCount > 1`).
	for (std::uint32_t Slot = 0; Slot < ImageCount && Slot < KMaxStorageImageBindings; ++Slot)
	{
		const FPendingStorageImage& Pending = PendingStorageImages[Slot];
		const VkImageView           ImageView = Pending.bBound
			? Pending.Texture.GetStorageView(Pending.MipLevel)
			: VK_NULL_HANDLE;
		if (ImageView == VK_NULL_HANDLE)
		{
			continue;
		}

		const std::uint32_t InfoIndex = KMaxSampledTextureBindings + Slot;
		ImageInfos[InfoIndex].sampler     = VK_NULL_HANDLE;
		ImageInfos[InfoIndex].imageView   = ImageView;
		ImageInfos[InfoIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		Writes[WriteCount].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Writes[WriteCount].dstSet          = DescriptorSet;
		Writes[WriteCount].dstBinding      = KStorageImageBindingBase + Slot;
		Writes[WriteCount].dstArrayElement = 0;
		Writes[WriteCount].descriptorCount = 1;
		Writes[WriteCount].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		Writes[WriteCount].pImageInfo      = &ImageInfos[InfoIndex];
		++WriteCount;
	}

	if (WriteCount > 0)
	{
		vkUpdateDescriptorSets(Device, WriteCount, Writes.data(), 0, nullptr);
	}

	vkCmdBindDescriptorSets(CommandBuffer, BoundBindPoint, BoundPipeline.Layout,
		0, 1, &DescriptorSet, 0, nullptr);
	bDescriptorsDirty = false;
}

void FVulkanCommandList::BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset, std::uint64_t Range)
{
	if (!bRecording)
	{
		return;
	}
	if (Binding >= KMaxStorageBufferBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageBuffer slot {} exceeds KMaxStorageBufferBindings", Binding);
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageBuffer referenced a stale buffer handle");
		return;
	}

	PendingStorageBuffers[Binding].Buffer = Resolved;
	PendingStorageBuffers[Binding].Offset = Offset;
	PendingStorageBuffers[Binding].Range  = Range;
	PendingStorageBuffers[Binding].bBound = true;
	bDescriptorsDirty                     = true;
}

void FVulkanCommandList::BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture)
{
	BindStorageTextureMip(Binding, Texture, 0);
}

void FVulkanCommandList::BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture,
	std::uint32_t MipLevel)
{
	if (!bRecording)
	{
		return;
	}
	if (Binding >= KMaxStorageImageBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTexture slot {} exceeds KMaxStorageImageBindings",
			Binding);
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return;
	}
	if (Resolved.View == VK_NULL_HANDLE)
	{
		// A storage image is bound as an image VIEW in GENERAL; without a view there is no descriptor.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageTexture slot {} requires a texture created with ERHITextureUsage::Storage",
			Binding);
		return;
	}
	if (MipLevel >= Resolved.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTextureMip mip {} out of range (texture has {})",
			MipLevel, Resolved.MipLevels);
		return;
	}
	// A storage descriptor may not reference a view with `levelCount > 1`. The per-level views exist for
	// exactly the `Storage && MipLevels > 1` textures, so a missing one here is a real creation failure
	// (reported by `CreateTexture`) rather than something to paper over with the full-mip view.
	if (Resolved.GetStorageView(MipLevel) == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageTextureMip has no single-level view for mip {} of texture {}/{}", MipLevel,
			Texture.Index, Texture.Generation);
		return;
	}

	PendingStorageImages[Binding].Texture  = Resolved;
	PendingStorageImages[Binding].MipLevel = MipLevel;
	PendingStorageImages[Binding].bBound   = true;
	bDescriptorsDirty                      = true;
}

void FVulkanCommandList::PushComputeConstants(FRHIComputePipelineHandle Pipeline,
	std::uint32_t Offset, std::uint32_t SizeBytes, const void* Data)
{
	if (!bRecording || Data == nullptr || SizeBytes == 0)
	{
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushComputeConstants referenced a stale compute handle");
		return;
	}

	vkCmdPushConstants(CommandBuffer, Resolved.Layout, VK_SHADER_STAGE_COMPUTE_BIT, Offset, SizeBytes,
		Data);
}

void FVulkanCommandList::Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY,
	std::uint32_t GroupCountZ)
{
	if (!bRecording)
	{
		return;
	}
	if (GroupCountX == 0 || GroupCountY == 0 || GroupCountZ == 0)
	{
		return; // a zero-group dispatch is a no-op, not an error (Vulkan forbids issuing it)
	}
	FlushPendingDescriptors();
	vkCmdDispatch(CommandBuffer, GroupCountX, GroupCountY, GroupCountZ);
}

void FVulkanCommandList::DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DispatchIndirect referenced a stale buffer handle");
		return;
	}
	// Vulkan requires the indirect offset to be 4-byte aligned AND the whole command struct to be in
	// range: both are checked here, so a bad caller is a logged rejection instead of a device fault.
	if ((Offset % 4u) != 0u || Offset + sizeof(FRHIDispatchIndirectCommand) > Resolved.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DispatchIndirect offset {} is misaligned or exceeds buffer size {}", Offset, Resolved.Size);
		return;
	}
	FlushPendingDescriptors();
	vkCmdDispatchIndirect(CommandBuffer, Resolved.Buffer, Offset);
}

void FVulkanCommandList::BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
	ERHIBufferState NewState)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BufferBarrier referenced a stale buffer handle");
		return;
	}

	(void)RecordBufferBarrier(CommandBuffer, Resolved.Buffer, OldState, NewState);
}

void FVulkanCommandList::CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst,
	std::uint64_t SizeBytes, std::uint64_t SrcOffset, std::uint64_t DstOffset)
{
	if (!bRecording || SizeBytes == 0)
	{
		return;
	}

	FVulkanBuffer Source;
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Src, Source) || !Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer referenced a stale buffer handle");
		return;
	}
	if (SrcOffset + SizeBytes > Source.Size || DstOffset + SizeBytes > Destination.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer range overflow ({} bytes at {}/{})", SizeBytes,
			SrcOffset, DstOffset);
		return;
	}

	VkBufferCopy Region{};
	Region.srcOffset = SrcOffset;
	Region.dstOffset = DstOffset;
	Region.size      = SizeBytes;
	vkCmdCopyBuffer(CommandBuffer, Source.Buffer, Destination.Buffer, 1, &Region);
}

void FVulkanCommandList::FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset,
	std::uint64_t SizeBytes, std::uint32_t Data)
{
	if (!bRecording)
	{
		return;
	}
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer must be called outside a render pass");
		return;
	}

	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer referenced a stale buffer handle");
		return;
	}
	// `vkCmdFillBuffer` requires BOTH the offset and a non-`VK_WHOLE_SIZE` size to be 4-byte aligned;
	// a misaligned fill is a validation error at record time and undefined behaviour on the device, so
	// the contract is enforced here instead of being left to the caller.
	if ((Offset % 4u) != 0u || (SizeBytes != 0 && (SizeBytes % 4u) != 0u))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"FillBuffer range ({} bytes at {}) must be 4-byte aligned", SizeBytes, Offset);
		return;
	}
	const VkDeviceSize VkSize = (SizeBytes == 0) ? VK_WHOLE_SIZE : SizeBytes;
	if (SizeBytes > 0 && Offset + SizeBytes > Destination.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer range overflow ({} bytes at {})", SizeBytes,
			Offset);
		return;
	}
	vkCmdFillBuffer(CommandBuffer, Destination.Buffer, Offset, VkSize, Data);
}

void FVulkanCommandList::GenerateMipmaps(FRHITextureHandle Texture, ERHITextureState CurrentState,
	ERHITextureState FinalState)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		return;
	}
	if (Resolved.Image == VK_NULL_HANDLE)
	{
		return;
	}
	if (!HasFlag(Resolved.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Resolved.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"GenerateMipmaps requires ERHITextureUsage::TransferSrc | TransferDst on texture {}/{}",
			Texture.Index, Texture.Generation);
		return;
	}

	// The ONE shared chain recorder (see `RecordMipmapChain`): per-level barriers and linear blits all
	// live there so the command-list path and the one-shot `IRHI::GenerateTextureMipmaps` path cannot
	// drift apart.
	(void)RecordMipmapChain(CommandBuffer, Resolved.Image, Resolved.Aspect, Resolved.Width,
		Resolved.Height, Resolved.MipLevels, CurrentState, FinalState);
}

void FVulkanCommandList::BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter)
{
	if (!bRecording)
	{
		return;
	}

	FVulkanTexture Source;
	FVulkanTexture Destination;
	if (!ResolveTexture(Src, Source) || !ResolveTexture(Dst, Destination))
	{
		return;
	}
	if (Source.Image == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE)
	{
		return;
	}

	// The caller owns the layouts: a blit asserts `TRANSFER_SRC_OPTIMAL` on the source and
	// `TRANSFER_DST_OPTIMAL` on the destination, and silently picking a different layout here would
	// contradict the barriers the upper layer just recorded.
	(void)RecordTextureBlit(CommandBuffer, Source.Image, Source.Aspect, Source.Width, Source.Height,
		Destination.Image, Destination.Aspect, Destination.Width, Destination.Height, bLinearFilter);
}

void FVulkanCommandList::CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t SrcBufferOffset)
{
	// This is the NON-BLOCKING half of the upload story: it only RECORDS a transfer command into the
	// frame's own command buffer. There is deliberately no submit, no fence and no
	// `BlockingUploadCounter` bump below — the streaming paths (VT tiles, Nanite pages) assert exactly
	// that counter stays put while they upload a tile per frame.
	if (!bRecording)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires a command list that is recording");
		return;
	}
	// `vkCmdCopyBufferToImage` is a transfer command: recording it inside a dynamic-rendering /
	// render-pass scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture must be called outside a render pass");
		return;
	}

	FVulkanBuffer Source;
	if (!Resources.GetBuffer(Src, Source))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture referenced a stale buffer handle ({}/{})", Src.Index, Src.Generation);
		return;
	}
	FVulkanTexture Destination;
	if (!ResolveTexture(Dst, Destination))
	{
		return;
	}
	if (Source.Buffer == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture referenced an empty buffer / image");
		return;
	}
	if (!HasFlag(Destination.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires ERHITextureUsage::TransferDst on texture {}/{}",
			Dst.Index, Dst.Generation);
		return;
	}

	if (Region.MipLevel >= Destination.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture mip {} out of range (texture has {})",
			Region.MipLevel, Destination.MipLevels);
		return;
	}
	// The DIMENSION decides which part of the region is meaningful:
	//   * 2D     -- exactly one array layer, `Extent.Depth == 1`;
	//   * 3D     -- one image whose `Extent.Depth` may be a SUB-BLOCK along Z, `DstOffset.Z` in range;
	//   * CUBE   -- `LayerCount` faces starting at `BaseArrayLayer`, each `Width x Height` of one depth.
	// Rejecting an out-of-range value here is what keeps the descriptor / copy ABI honest instead of
	// silently copying into layer 0 of an image the caller thinks is a cube.
	const bool b3D = Destination.Dimension == ERHITextureDimension::Texture3D;
	if (Region.BaseArrayLayer + ((Region.LayerCount == 0) ? 1u : Region.LayerCount)
		> Destination.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture layers {}..{} exceed the texture's {} array layer(s)",
			Region.BaseArrayLayer, Region.BaseArrayLayer + Region.LayerCount, Destination.ArrayLayers);
		return;
	}

	// `{0,0,0}` resolves to the WHOLE mip — the interface's hard requirement (the inherited `{1,1,1}`
	// default would silently upload ONE texel, the bug that once produced a grey screen with every draw
	// issued correctly and zero validation errors).
	const std::uint32_t MipWidth  = (std::max)(1u, Destination.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Destination.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Destination.Depth >> Region.MipLevel);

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
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return;
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture rejected extent {}x{}x{} (a 2D / cube copy is one layer deep)",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return;
	}
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0 || Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint32_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return;
	}

	// The ONE size / alignment rule the blocking upload path uses too (Wave 2C / W2C.3): a BCn format has
	// no "bytes per pixel", so a compressed copy is sized in 4x4 TEXEL BLOCKS and its source offset must be
	// a multiple of the BLOCK size (8 for BC1, 16 for BC5 / BC7) -- a `% bytesPerPixel` check would divide
	// by zero, and a `W * H * bpp` size would transfer four times the bytes the image can hold.
	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Destination.Format);
	if (TexelBlockBytes == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture rejected format {} (not a CPU-copyable colour format)",
			static_cast<int>(Destination.Format));
		return;
	}
	// `VkBufferImageCopy::bufferOffset` must be a multiple of the texel-block size; a misaligned source
	// would be a record-time validation error.
	if ((SrcBufferOffset % TexelBlockBytes) != 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture source offset {} is not a multiple of the {} byte texel block",
			SrcBufferOffset, TexelBlockBytes);
		return;
	}

	const std::uint64_t CopyBytes = GetFormatLinearSize(Destination.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (SrcBufferOffset + CopyBytes > Source.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture range overflow ({} bytes at {} > buffer size {})", CopyBytes,
			SrcBufferOffset, Source.Size);
		return;
	}

	VkBufferImageCopy Copy{};
	Copy.bufferOffset                    = SrcBufferOffset;
	Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
	Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
	Copy.imageSubresource.aspectMask     = Destination.Aspect;
	Copy.imageSubresource.mipLevel       = Resolved.MipLevel;
	Copy.imageSubresource.baseArrayLayer = Resolved.BaseArrayLayer;
	Copy.imageSubresource.layerCount     = Resolved.LayerCount;
	Copy.imageOffset                     = VkOffset3D{ Resolved.DstOffset.X, Resolved.DstOffset.Y,
		Resolved.DstOffset.Z };
	Copy.imageExtent                     = VkExtent3D{ Resolved.Extent.Width, Resolved.Extent.Height,
		Resolved.Extent.Depth };

	// The destination layout is named here, not transitioned: the caller records
	// `TransitionTexture(..., TransferDst)` before this call and the state it leaves the image in after
	// the copy, exactly like `BlitTexture` does.
	vkCmdCopyBufferToImage(CommandBuffer, Source.Buffer, Destination.Image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);
}

void FVulkanCommandList::CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t DstBufferOffset)
{
	// The NON-BLOCKING half of the readback story: it only RECORDS a transfer command into the frame's own
	// command buffer. There is deliberately no submit, no fence and no `BlockingReadbackCounter` bump below
	// -- an async capture path asserts exactly that counter stays put while it pulls one view back per frame,
	// and the bytes only become meaningful once the frame's epoch is complete (`IRHI::IsFrameEpochComplete`).
	if (!bRecording)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires a command list that is recording");
		return;
	}
	// `vkCmdCopyImageToBuffer` is a transfer command: recording it inside a dynamic-rendering / render-pass
	// scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer must be called outside a render pass");
		return;
	}

	FVulkanTexture Source;
	if (!ResolveTexture(Src, Source))
	{
		return;
	}
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer referenced a stale buffer handle ({}/{})", Dst.Index, Dst.Generation);
		return;
	}
	if (Source.Image == VK_NULL_HANDLE || Destination.Buffer == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer referenced an empty image / buffer");
		return;
	}
	if (!HasFlag(Source.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHITextureUsage::TransferSrc on texture {}/{}",
			Src.Index, Src.Generation);
		return;
	}
	if (!HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHIBufferUsage::TransferDst on buffer {}/{}",
			Dst.Index, Dst.Generation);
		return;
	}

	if (Region.MipLevel >= Source.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer mip {} out of range (texture has {})",
			Region.MipLevel, Source.MipLevels);
		return;
	}
	// The DIMENSION decides which part of the region is meaningful, exactly as in `CopyBufferToTexture`:
	//   * 2D     -- exactly one array layer, `Extent.Depth == 1`;
	//   * 3D     -- one image whose `Extent.Depth` may be a SUB-BLOCK along Z, `SrcOffset.Z` in range;
	//   * CUBE   -- `LayerCount` faces starting at `BaseArrayLayer`, each `Width x Height` of one depth.
	const bool b3D = Source.Dimension == ERHITextureDimension::Texture3D;
	if (Region.BaseArrayLayer + ((Region.LayerCount == 0) ? 1u : Region.LayerCount)
		> Source.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer layers {}..{} exceed the texture's {} array layer(s)",
			Region.BaseArrayLayer, Region.BaseArrayLayer + Region.LayerCount, Source.ArrayLayers);
		return;
	}

	// `{0,0,0}` resolves to the WHOLE mip -- the interface's hard requirement, in both directions.
	const std::uint32_t MipWidth  = (std::max)(1u, Source.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Source.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Source.Depth >> Region.MipLevel);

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
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return;
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer rejected extent {}x{}x{} (a 2D / cube copy is one layer deep)",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return;
	}
	// `DstOffset` is reused as the SOURCE image offset (X, Y, Z) inside the mip, exactly as the interface
	// documents: a readback of a sub-rectangle starts at a texel, not at the mip origin.
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0 || Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint32_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return;
	}

	// The ONE size / alignment rule the upload path uses too (Wave 2C / W2C.3): a BCn format has no "bytes
	// per pixel" at all, so the copy is sized in 4x4 TEXEL BLOCKS (`ceil(W/4) * ceil(H/4) * blockBytes`)
	// and the buffer offset must be a multiple of the block size. Re-deriving that here with a bytes-per-
	// pixel product is exactly how a compressed readback ends up a quarter of the bytes it needs.
	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Source.Format);
	if (TexelBlockBytes == 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer rejected format {} (not a CPU-copyable colour format)",
			static_cast<int>(Source.Format));
		return;
	}
	// `VkBufferImageCopy::bufferOffset` must be a multiple of the texel-block size; a misaligned
	// destination would be a record-time validation error.
	if ((DstBufferOffset % TexelBlockBytes) != 0)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer destination offset {} is not a multiple of the {} byte texel block",
			DstBufferOffset, TexelBlockBytes);
		return;
	}

	const std::uint64_t CopyBytes = GetFormatLinearSize(Source.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (DstBufferOffset + CopyBytes > Destination.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer range overflow ({} bytes at {} > buffer size {})", CopyBytes,
			DstBufferOffset, Destination.Size);
		return;
	}

	VkBufferImageCopy Copy{};
	Copy.bufferOffset                    = DstBufferOffset;
	Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
	Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
	Copy.imageSubresource.aspectMask     = Source.Aspect;
	Copy.imageSubresource.mipLevel       = Resolved.MipLevel;
	Copy.imageSubresource.baseArrayLayer = Resolved.BaseArrayLayer;
	Copy.imageSubresource.layerCount     = Resolved.LayerCount;
	Copy.imageOffset                     = VkOffset3D{ Resolved.DstOffset.X, Resolved.DstOffset.Y,
		Resolved.DstOffset.Z };
	Copy.imageExtent                     = VkExtent3D{ Resolved.Extent.Width, Resolved.Extent.Height,
		Resolved.Extent.Depth };

	// The source layout is named here, not transitioned: the caller records
	// `TransitionTexture(..., TransferSrc)` before this call and restores the state it needs afterwards,
	// exactly like `BlitTexture` / `CopyBufferToTexture` do.
	vkCmdCopyImageToBuffer(CommandBuffer, Source.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		Destination.Buffer, 1, &Copy);
}

void FVulkanCommandList::ResetTimestampQueries(std::uint32_t First, std::uint32_t Count)
{
	if (!bRecording || Count == 0 || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		return;
	}
	if (First + Count > KMaxTimestampQueriesPerSlot)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "ResetTimestampQueries range {}..{} exceeds the {} per-slot "
			"budget", First, First + Count, KMaxTimestampQueriesPerSlot);
		return;
	}

	// The reset is recorded into the command stream so it stays ordered with the writes it protects,
	// inside the same submission, and needs no extra host-side synchronization.
	vkCmdResetQueryPool(CommandBuffer, Bucket.TimestampQueryPool, First, Count);
}

void FVulkanCommandList::WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe)
{
	if (!bRecording || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		return;
	}
	if (QueryIndex >= KMaxTimestampQueriesPerSlot)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "WriteTimestamp index {} exceeds the {} per-slot budget",
			QueryIndex, KMaxTimestampQueriesPerSlot);
		return;
	}

	vkCmdWriteTimestamp(CommandBuffer,
		bBottomOfPipe ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		Bucket.TimestampQueryPool, QueryIndex);

	// Publish "how far this round reached" so the slot's readback never asks for a query that was never
	// reset (a fresh pool's queries are NOT readable until they have been reset).
	if (std::atomic<std::uint32_t>* HighWater = Bucket.TimestampHighWater)
	{
		const std::uint32_t Wanted  = QueryIndex + 1u;
		std::uint32_t       Current = HighWater->load(std::memory_order_relaxed);
		while (Wanted > Current
			&& !HighWater->compare_exchange_weak(Current, Wanted, std::memory_order_relaxed))
		{
		}
	}
}

void FVulkanCommandList::Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstVertex, std::uint32_t FirstInstance)
{
	if (!bRecording)
	{
		return;
	}
	FlushPendingDescriptors();
	vkCmdDraw(CommandBuffer, VertexCount, InstanceCount, FirstVertex, FirstInstance);
}

void FVulkanCommandList::DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstIndex, std::int32_t VertexOffset, std::uint32_t FirstInstance)
{
	if (!bRecording)
	{
		return;
	}
	FlushPendingDescriptors();
	vkCmdDrawIndexed(CommandBuffer, IndexCount, InstanceCount, FirstIndex, VertexOffset,
		FirstInstance);
}

void FVulkanCommandList::DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	std::uint32_t DrawCount, std::uint32_t Stride)
{
	if (!bRecording || DrawCount == 0)
	{
		return;
	}
	if (DrawCount > 1 && !Context.Capabilities().bMultiDrawIndirect)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(DrawCount={}) requires multiDrawIndirect", DrawCount);
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DrawIndexedIndirect referenced a stale buffer handle");
		return;
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// Vulkan: the stride must be a multiple of 4 and at least the command size, and EVERY entry the
	// draw may read has to be inside the buffer. A truncated argument list is a device fault, so both
	// are enforced here (`Offset % 4` too: the indirect offset is a 4-byte-aligned address).
	const std::uint64_t LastCommandEnd =
		Offset + static_cast<std::uint64_t>(DrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || LastCommandEnd > Resolved.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(Offset={}, DrawCount={}, Stride={}) does not fit the {} byte buffer",
			Offset, DrawCount, EffectiveStride, Resolved.Size);
		return;
	}
	FlushPendingDescriptors();
	vkCmdDrawIndexedIndirect(CommandBuffer, Resolved.Buffer, Offset, DrawCount, EffectiveStride);
}

void FVulkanCommandList::DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
	std::uint32_t Stride)
{
	if (!bRecording || MaxDrawCount == 0)
	{
		return;
	}
	if (!Context.Capabilities().bDrawIndirectCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount requires the Vulkan 1.2 drawIndirectCount feature");
		return;
	}

	FVulkanBuffer ArgResolved;
	FVulkanBuffer CountResolved;
	if (!Resources.GetBuffer(ArgBuffer, ArgResolved)
		|| !Resources.GetBuffer(CountBuffer, CountResolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount referenced a stale buffer handle");
		return;
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// `MaxDrawCount` is the CEILING the device may read: the whole `MaxDrawCount * Stride` span has to
	// be in the argument buffer, the count itself is one 4-byte word in the count buffer, and the
	// stride must be a multiple of 4. The GPU's own count is clamped by the hardware, never by us.
	const std::uint64_t LastCommandEnd =
		Offset + static_cast<std::uint64_t>(MaxDrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || (CountOffset % 4u) != 0u
		|| LastCommandEnd > ArgResolved.Size
		|| CountOffset + sizeof(std::uint32_t) > CountResolved.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount(Offset={}, MaxDrawCount={}, Stride={}, CountOffset={}) does not "
			"fit the {}/{} byte buffers",
			Offset, MaxDrawCount, EffectiveStride, CountOffset, ArgResolved.Size, CountResolved.Size);
		return;
	}
	FlushPendingDescriptors();
	vkCmdDrawIndexedIndirectCount(CommandBuffer, ArgResolved.Buffer, Offset, CountResolved.Buffer,
		CountOffset, MaxDrawCount, EffectiveStride);
}

// ── Pool manager ───────────────────────────────────────────────────────────────────────────

FVulkanCommandListManager::~FVulkanCommandListManager()
{
	Shutdown();
}

void FVulkanCommandListManager::Initialize(FVulkanContext& InContext,
	FVulkanResourceManager& InResources, std::size_t InFramesInFlight,
	std::size_t InParallelWorkerSlots)
{
	Shutdown();

	Context         = &InContext;
	Resources       = &InResources;
	FramesInFlight  = (std::max)(std::size_t{ 1 }, InFramesInFlight);
	WorkerSlots     = (std::max)(std::size_t{ 1 }, InParallelWorkerSlots);

	Buckets.resize(FramesInFlight * WorkerSlots);
	SlotGenerations.assign(FramesInFlight, 0);

	const VkDevice Device = Context->GetDevice();

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];

			VkCommandPoolCreateInfo PoolInfo{};
			PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			PoolInfo.queueFamilyIndex = Context->GetGraphicsFamily();

			if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &Bucket.CommandPool) != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI.CommandList", "vkCreateCommandPool failed for slot {} worker {}",
					Slot, Worker);
				Bucket.CommandPool = VK_NULL_HANDLE;
			}
		}
	}

	MAHO_LOG_INFO("RHI.CommandList", "recording buckets ready ({} slots x {} workers = {} pools)",
		FramesInFlight, WorkerSlots, Buckets.size());
}

void FVulkanCommandListManager::Shutdown()
{
	// The async bucket first: its pool and lists are host objects that reference the device, and a
	// manager torn down without `DestroyAsyncComputeObjects` must not leak them.
	ShutdownAsync();

	if (Context != nullptr && Context->GetDevice() != VK_NULL_HANDLE)
	{
		const VkDevice Device = Context->GetDevice();
		for (FWorkerCommandBucket& Bucket : Buckets)
		{
			Bucket.Lists.clear();
			for (VkDescriptorPool Pool : Bucket.RetiredPools)
			{
				if (Pool != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorPool(Device, Pool, nullptr);
				}
			}
			Bucket.RetiredPools.clear();
			if (Bucket.DescriptorPool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Bucket.DescriptorPool, nullptr);
			}
			Bucket.DescriptorPool = VK_NULL_HANDLE;
			if (Bucket.CommandPool != VK_NULL_HANDLE)
			{
				vkDestroyCommandPool(Device, Bucket.CommandPool, nullptr);
			}
			Bucket.CommandPool   = VK_NULL_HANDLE;
			Bucket.TimestampQueryPool = VK_NULL_HANDLE;
			Bucket.TimestampHighWater = nullptr;
			Bucket.NextFreeIndex = 0;
		}
	}

	Buckets.clear();
	SlotGenerations.clear();
	Context         = nullptr;
	Resources       = nullptr;
	FramesInFlight  = 0;
	WorkerSlots     = 0;
}

void FVulkanCommandListManager::BeginFrameSlot(std::size_t Slot)
{
	if (Context == nullptr || Slot >= FramesInFlight)
	{
		return;
	}

	++SlotGenerations[Slot];
	if (SlotGenerations[Slot] == 0)
	{
		SlotGenerations[Slot] = 1; // 0 means "invalid handle".
	}

	const VkDevice Device = Context->GetDevice();

	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
	{
		FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];
		if (Bucket.CommandPool != VK_NULL_HANDLE)
		{
			(void)vkResetCommandPool(Device, Bucket.CommandPool, 0);
		}

		if (Bucket.DescriptorPool != VK_NULL_HANDLE)
		{
			(void)vkResetDescriptorPool(Device, Bucket.DescriptorPool, 0);
		}
		for (VkDescriptorPool Pool : Bucket.RetiredPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Pool, nullptr);
			}
		}
		Bucket.RetiredPools.clear();
		Bucket.NextFreeIndex = 0;
	}
}

IRHICommandList* FVulkanCommandListManager::Acquire(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (Context == nullptr || Slot >= FramesInFlight)
	{
		return nullptr;
	}

	const std::size_t Worker = (std::min)(ParallelWorkerSlot, WorkerSlots - 1);
	FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + Worker];

	if (Bucket.NextFreeIndex >= Bucket.Lists.size())
	{
		const std::size_t LocalIndex = Bucket.Lists.size();
		if (LocalIndex > KLocalMask)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "worker bucket exceeded {} command lists", KLocalMask);
			return nullptr;
		}
		if (Bucket.CommandPool == VK_NULL_HANDLE)
		{
			return nullptr;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = Bucket.CommandPool;
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer)
			!= VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "vkAllocateCommandBuffers failed");
			return nullptr;
		}

		const std::uint32_t EncodedIndex = (static_cast<std::uint32_t>(Slot) << KSlotShift)
			| (static_cast<std::uint32_t>(Worker) << KWorkerShift)
			| static_cast<std::uint32_t>(LocalIndex);
		const FRHICommandListHandle Handle{ EncodedIndex, SlotGenerations[Slot] };

		Bucket.Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
			Bucket, CommandBuffer, Handle));
	}

	FVulkanCommandList& Acquired = *Bucket.Lists[Bucket.NextFreeIndex++];
	Acquired.RefreshGeneration(SlotGenerations[Slot]);
	return &Acquired;
}

void FVulkanCommandListManager::SetTimestampPools(std::span<const VkQueryPool> Pools)
{
	for (std::size_t Slot = 0; Slot < FramesInFlight && Slot < Pools.size(); ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			Buckets[Slot * WorkerSlots + Worker].TimestampQueryPool = Pools[Slot];
		}
	}
}

void FVulkanCommandListManager::SetTimestampHighWater(
	std::span<std::atomic<std::uint32_t>*> Counters)
{
	for (std::size_t Slot = 0; Slot < FramesInFlight && Slot < Counters.size(); ++Slot)
	{
		for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		{
			Buckets[Slot * WorkerSlots + Worker].TimestampHighWater = Counters[Slot];
		}
	}
}

bool FVulkanCommandListManager::Resolve(FRHICommandListHandle Handle, std::size_t Slot,
	VkCommandBuffer& OutCommandBuffer) const
{
	OutCommandBuffer = VK_NULL_HANDLE;
	if (Context == nullptr || Slot >= FramesInFlight || Handle.Generation == 0)
	{
		return false;
	}
	if (SlotGenerations[Slot] != Handle.Generation)
	{
		return false;
	}

	const std::uint32_t EncodedSlot   = (Handle.Index >> KSlotShift) & 0xFFu;
	const std::uint32_t EncodedWorker = (Handle.Index >> KWorkerShift) & 0xFFFu;
	const std::uint32_t LocalIndex    = Handle.Index & KLocalMask;
	if (EncodedSlot != Slot || EncodedWorker >= WorkerSlots)
	{
		return false;
	}

	const FWorkerCommandBucket& Bucket = Buckets[Slot * WorkerSlots + EncodedWorker];
	if (LocalIndex >= Bucket.Lists.size())
	{
		return false;
	}

	OutCommandBuffer = Bucket.Lists[LocalIndex]->GetNativeCommandBuffer();
	return OutCommandBuffer != VK_NULL_HANDLE;
}

// ── Async-compute recording bucket (Wave 2C / W2C.3) ──────────────────────────────────────

bool FVulkanCommandListManager::InitializeAsync()
{
	if (Context == nullptr)
	{
		return false;
	}
	if (AsyncBucket.CommandPool != VK_NULL_HANDLE)
	{
		return true; // idempotent: the pool is created once for the device's lifetime
	}

	const VkDevice Device = Context->GetDevice();
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}

	// THE family decision of this whole feature: the pool is created for the COMPUTE family, because a
	// command buffer is only submittable to a queue of its own pool's family. On the fallback path
	// (`bHasDedicatedAsyncComputeQueue == false`) that family IS the graphics one, so nothing changes.
	VkCommandPoolCreateInfo PoolInfo{};
	PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	PoolInfo.queueFamilyIndex = Context->GetComputeFamily();
	if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &AsyncBucket.CommandPool) != VK_SUCCESS)
	{
		AsyncBucket.CommandPool = VK_NULL_HANDLE;
		MAHO_LOG_ERROR("RHI.CommandList", "async-compute vkCreateCommandPool(family {}) failed",
			Context->GetComputeFamily());
		return false;
	}

	AsyncGeneration = 1; // 0 is reserved for "invalid handle"
	AsyncBucket.NextFreeIndex = 0;

	MAHO_LOG_INFO("RHI.CommandList",
		"async-compute recording pool ready (queue family {}), used by SubmitAsyncCompute",
		Context->GetComputeFamily());
	return true;
}

void FVulkanCommandListManager::ShutdownAsync()
{
	if (Context != nullptr && Context->GetDevice() != VK_NULL_HANDLE)
	{
		const VkDevice Device = Context->GetDevice();
		// The lists hold no `VkCommandBuffer` of their own: destroying the pool frees every buffer it
		// allocated, so the list objects must go FIRST (their destructor must not touch the pool).
		AsyncBucket.Lists.clear();
		for (VkDescriptorPool Pool : AsyncBucket.RetiredPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyDescriptorPool(Device, Pool, nullptr);
			}
		}
		AsyncBucket.RetiredPools.clear();
		if (AsyncBucket.DescriptorPool != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorPool(Device, AsyncBucket.DescriptorPool, nullptr);
		}
		AsyncBucket.DescriptorPool = VK_NULL_HANDLE;
		if (AsyncBucket.CommandPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(Device, AsyncBucket.CommandPool, nullptr);
		}
	}
	AsyncBucket = FWorkerCommandBucket{};
	AsyncGeneration = 0;
}

IRHICommandList* FVulkanCommandListManager::AcquireAsync()
{
	if (Context == nullptr || AsyncBucket.CommandPool == VK_NULL_HANDLE || AsyncGeneration == 0)
	{
		return nullptr;
	}

	if (AsyncBucket.NextFreeIndex >= AsyncBucket.Lists.size())
	{
		const std::size_t LocalIndex = AsyncBucket.Lists.size();
		if (LocalIndex > KLocalMask)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "async bucket exceeded {} command lists", KLocalMask);
			return nullptr;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = AsyncBucket.CommandPool;
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.CommandList", "async vkAllocateCommandBuffers failed");
			return nullptr;
		}

		// Slot byte 0xFF is the ASYNC SENTINEL: `Resolve()` (the frame path) rejects it, so an async handle
		// can never be smuggled into `SubmitFrameAndPresent`, and `ResolveAsync()` rejects everything else.
		const std::uint32_t EncodedIndex = (KAsyncSlotSentinel << KSlotShift)
			| static_cast<std::uint32_t>(LocalIndex);
		const FRHICommandListHandle Handle{ EncodedIndex, AsyncGeneration };

		AsyncBucket.Lists.push_back(std::make_unique<FVulkanCommandList>(*Context, *Resources,
			AsyncBucket, CommandBuffer, Handle));
	}

	FVulkanCommandList& Acquired = *AsyncBucket.Lists[AsyncBucket.NextFreeIndex++];
	Acquired.RefreshGeneration(AsyncGeneration);
	return &Acquired;
}

void FVulkanCommandListManager::ResetAsyncPool()
{
	if (Context == nullptr || AsyncBucket.CommandPool == VK_NULL_HANDLE)
	{
		return;
	}
	(void)vkResetCommandPool(Context->GetDevice(), AsyncBucket.CommandPool, 0);
	AsyncBucket.NextFreeIndex = 0;

	// Bumping the generation is what makes every handle handed out BEFORE the reset stale: a caller that
	// kept one would otherwise submit a command buffer the pool has already recycled (validation error).
	++AsyncGeneration;
	if (AsyncGeneration == 0)
	{
		AsyncGeneration = 1;
	}
}

bool FVulkanCommandListManager::ResolveAsync(FRHICommandListHandle Handle,
	VkCommandBuffer& OutCommandBuffer) const
{
	OutCommandBuffer = VK_NULL_HANDLE;
	if (Context == nullptr || Handle.Generation == 0 || AsyncGeneration == 0
		|| Handle.Generation != AsyncGeneration)
	{
		return false;
	}

	const std::uint32_t EncodedSlot = (Handle.Index >> KSlotShift) & 0xFFu;
	if (EncodedSlot != KAsyncSlotSentinel)
	{
		return false; // a frame list, not an async one
	}
	const std::uint32_t LocalIndex = Handle.Index & KLocalMask;
	if (LocalIndex >= AsyncBucket.Lists.size())
	{
		return false;
	}

	OutCommandBuffer = AsyncBucket.Lists[LocalIndex]->GetNativeCommandBuffer();
	return OutCommandBuffer != VK_NULL_HANDLE;
}

} // namespace Maho::RHI