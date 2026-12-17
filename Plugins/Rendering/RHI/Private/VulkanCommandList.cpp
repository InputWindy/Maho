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

void FVulkanCommandList::Reject(std::source_location Where) noexcept
{
	if (!bFailed)
	{
		(void)Where; // Logging can be compiled out.
		bFailed = true;
		MAHO_LOG_ERROR("RHI.CommandList", "rejected list {}/{} at {} line {}",
			Handle.Index, Handle.Generation, Where.function_name(), Where.line());
	}
}

bool FVulkanCommandList::IsAsync() const noexcept
{
	return (Handle.Index >> KSlotShift) == KAsyncSlotSentinel;
}

bool FVulkanCommandList::PrepareExecution(VkPipelineBindPoint Point, bool bIndexed)
{
	if (!bHasBoundPipeline || BoundBindPoint != Point || (bIndexed && !bHasIndex)
		|| bRendering != (Point == VK_PIPELINE_BIND_POINT_GRAPHICS)
		|| (bRendering && BoundPipeline.bStorageRaster != bStorageRaster))
	{
		Reject();
		return false;
	}
	FlushPendingDescriptors();
	return !bFailed;
}

void FVulkanCommandList::Begin()
{
	if (CommandBuffer == VK_NULL_HANDLE || bRecording || bEnded || bFailed || Context.HasFault())
	{
		Reject();
		return;
	}

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	// Every acquisition owns either a new or a successfully pool-reset command buffer.
	if (!Context.CheckResult(vkBeginCommandBuffer(CommandBuffer, &BeginInfo)))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkBeginCommandBuffer failed");
		Reject();
		return;
	}

	bRecording        = true;
	bRendering        = false;
	bHasBoundPipeline = false;
	bHasIndex = false;
	BoundPipeline     = FVulkanPipeline{};
	BoundBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ResetPendingBindings();
}

void FVulkanCommandList::ResetPendingBindings()
{
	// The first draw/dispatch after binding a pipeline must validate even if
	// the caller supplied no descriptors. Subsequent work can reuse that set.
	bDescriptorsDirty = true;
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
		Reject();
		return;
	}

	if (bRendering)
	{
		Reject();
		vkCmdEndRendering(CommandBuffer);
		bRendering = false;
	}
	if (!Context.CheckResult(vkEndCommandBuffer(CommandBuffer)))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "vkEndCommandBuffer failed");
		Reject();
	}
	bRecording = false;
	bEnded = true;
}

void FVulkanCommandList::TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState,
	ERHITextureState NewState)
{
	if (!bRecording || bFailed || bRendering)
	{
		Reject();
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		Reject();
		return;
	}

	if (NewState == ERHITextureState::Undefined || !RecordImageBarrier(CommandBuffer, Resolved.Image,
		Resolved.Aspect, OldState, NewState, 0, VK_REMAINING_MIP_LEVELS,
		0, VK_REMAINING_ARRAY_LAYERS, IsAsync())) Reject();
}

void FVulkanCommandList::BeginRendering(const FRHIRenderingInfo& Info)
{
	if (!bRecording || bFailed || bRendering || IsAsync() || !Info.RenderArea.Width || !Info.RenderArea.Height)
	{
		Reject();
		return;
	}

	bStorageRaster = Info.ColorAttachments.empty() && !Info.DepthAttachment;
	const auto& Raster = Context.Support().Raster;
	if (Info.RenderArea.Width > Raster.MaxRasterWidth || Info.RenderArea.Height > Raster.MaxRasterHeight
		|| (bStorageRaster && !Raster.bSingleSampleNoAttachments))
	{
		Reject();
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
			Reject();
			return;
		}

		FVulkanTexture Resolved;
		if (!ResolveTexture(Attachment.Texture, Resolved) || !HasFlag(Resolved.Usage, ERHITextureUsage::ColorAttachment)
			|| Resolved.Width < Info.RenderArea.Width || Resolved.Height < Info.RenderArea.Height
			|| Resolved.View == VK_NULL_HANDLE || Resolved.MipLevels != 1)
		{
			Reject();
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
		if (!ResolveTexture(Info.DepthAttachment->Texture, Resolved) || !HasFlag(Resolved.Usage, ERHITextureUsage::DepthStencilAttachment)
			|| Resolved.Width < Info.RenderArea.Width || Resolved.Height < Info.RenderArea.Height
			|| Resolved.View == VK_NULL_HANDLE || Resolved.MipLevels != 1)
		{
			Reject();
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
	if (!bRecording || bFailed || !bRendering)
	{
		Reject();
		return;
	}

	vkCmdEndRendering(CommandBuffer);
	bRendering = false;
}

void FVulkanCommandList::SetViewport(float X, float Y, float Width, float Height, float MinDepth,
	float MaxDepth)
{
	if (!bRecording || bFailed || IsAsync())
	{
		Reject();
		return;
	}
	VkViewport Viewport{ X, Y, Width, Height, MinDepth, MaxDepth };
	vkCmdSetViewport(CommandBuffer, 0, 1, &Viewport);
}

void FVulkanCommandList::SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width,
	std::uint32_t Height)
{
	if (!bRecording || bFailed || IsAsync())
	{
		Reject();
		return;
	}
	VkRect2D Scissor{ VkOffset2D{ X, Y }, VkExtent2D{ Width, Height } };
	vkCmdSetScissor(CommandBuffer, 0, 1, &Scissor);
}

void FVulkanCommandList::BindPipeline(FRHIPipelineHandle Pipeline)
{
	if (!bRecording || bFailed || IsAsync())
	{
		Reject();
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindPipeline referenced a stale pipeline handle ({}/{})",
			Pipeline.Index, Pipeline.Generation);
		Reject();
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
		if (BindlessSet == VK_NULL_HANDLE)
		{
			Reject();
			return;
		}
		{
			vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
				BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
		}
	}
}

void FVulkanCommandList::BindComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindComputePipeline referenced a stale compute handle ({}/{})", Pipeline.Index,
			Pipeline.Generation);
		Reject();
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
		if (BindlessSet == VK_NULL_HANDLE)
		{
			Reject();
			return;
		}
		{
			vkCmdBindDescriptorSets(CommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
				BoundPipeline.Layout, 1, 1, &BindlessSet, 0, nullptr);
		}
	}
}

void FVulkanCommandList::BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset)
{
	if (!bRecording || bFailed || IsAsync())
	{
		Reject();
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved) || !HasFlag(Resolved.Usage, ERHIBufferUsage::Vertex)
		|| Offset >= Resolved.Size)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindVertexBuffer referenced a stale buffer handle");
		Reject();
		return;
	}
	const VkDeviceSize VkOffset = Offset;
	vkCmdBindVertexBuffers(CommandBuffer, Binding, 1, &Resolved.Buffer, &VkOffset);
}

void FVulkanCommandList::BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset,
	bool bIndex32)
{
	if (!bRecording || bFailed || IsAsync())
	{
		Reject();
		return;
	}
	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved) || !HasFlag(Resolved.Usage, ERHIBufferUsage::Index)
		|| Offset >= Resolved.Size || Offset % (bIndex32 ? 4u : 2u))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindIndexBuffer referenced a stale buffer handle");
		Reject();
		return;
	}
	bHasIndex = true;
	vkCmdBindIndexBuffer(CommandBuffer, Resolved.Buffer, Offset,
		bIndex32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
}

void FVulkanCommandList::BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
	std::uint64_t Offset, std::uint64_t Range)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (Binding >= KMaxUniformBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer binding {} exceeds KMaxUniformBindings",
			Binding);
		Reject();
		return;
	}

	FVulkanBuffer Resolved;
	const auto& Limits = Context.Support().Limits;
	if (!Resources.GetBuffer(Buffer, Resolved) || !HasFlag(Resolved.Usage, ERHIBufferUsage::Uniform)
		|| Offset >= Resolved.Size || !FitsRange(Resolved.Size, Offset, Range)
		|| Offset % Limits.minUniformBufferOffsetAlignment
		|| (Range ? Range : Resolved.Size - Offset) > Limits.maxUniformBufferRange)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindUniformBuffer referenced a stale buffer handle");
		Reject();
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
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (Binding >= KMaxSampledTextureBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} exceeds KMaxSampledTextureBindings", Binding);
		Reject();
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		Reject();
		return;
	}

	if (Resolved.View == VK_NULL_HANDLE || !HasFlag(Resolved.Usage, ERHITextureUsage::Sampled))
	{
		// A transfer-only texture has no image view, so it can never be sampled. Reporting it here is
		// what turns a silently-black draw into one actionable line of log output.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindSampledTexture slot {} requires a texture created with ERHITextureUsage::Sampled",
			Binding);
		Reject();
		return;
	}

	PendingSampledTextures[Binding].Texture = Resolved;
	PendingSampledTextures[Binding].Sampler = Resources.GetSampler(Sampler);
	if (!PendingSampledTextures[Binding].Sampler)
	{
		Reject();
		return;
	}
	PendingSampledTextures[Binding].bBound  = true;
	bDescriptorsDirty                       = true;
}

void FVulkanCommandList::PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset,
	std::uint32_t SizeBytes, const void* Data)
{
	if (!bRecording || bFailed || IsAsync() || Data == nullptr || SizeBytes == 0)
	{
		Reject();
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetPipeline(Pipeline, Resolved)
		|| (Offset | SizeBytes) % 4 || !FitsRange(Resolved.PushConstantBytes, Offset, SizeBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushConstants referenced a stale pipeline handle");
		Reject();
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
	return Context.CheckResult(vkCreateDescriptorPool(Device, &CreateInfo, nullptr, &Bucket.DescriptorPool));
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
	const auto Complete = [](const auto& Bindings, std::uint32_t Count)
	{
		for (std::size_t I = 0; I < Bindings.size(); ++I)
			if (Bindings[I].bBound != (I < Count)) return false;
		return Count <= Bindings.size();
	};
	if (!Complete(PendingUniforms, UniformCount) || !Complete(PendingSampledTextures, SampledCount)
		|| !Complete(PendingStorageBuffers, StorageCount) || !Complete(PendingStorageImages, ImageCount))
	{
		Reject();
		return;
	}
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
		Reject();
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
		if (Context.CheckResult(Result))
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
		Reject();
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
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (Binding >= KMaxStorageBufferBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageBuffer slot {} exceeds KMaxStorageBufferBindings", Binding);
		Reject();
		return;
	}

	FVulkanBuffer Resolved;
	const auto& Limits = Context.Support().Limits;
	if (!Resources.GetBuffer(Buffer, Resolved) || !HasFlag(Resolved.Usage, ERHIBufferUsage::Storage)
		|| Offset >= Resolved.Size || !FitsRange(Resolved.Size, Offset, Range)
		|| Offset % Limits.minStorageBufferOffsetAlignment
		|| (Range ? Range : Resolved.Size - Offset) > Limits.maxStorageBufferRange)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageBuffer referenced a stale buffer handle");
		Reject();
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
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (Binding >= KMaxStorageImageBindings)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTexture slot {} exceeds KMaxStorageImageBindings",
			Binding);
		Reject();
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		Reject();
		return;
	}
	if (Resolved.View == VK_NULL_HANDLE || !HasFlag(Resolved.Usage, ERHITextureUsage::Storage))
	{
		// A storage image is bound as an image VIEW in GENERAL; without a view there is no descriptor.
		MAHO_LOG_ERROR("RHI.CommandList",
			"BindStorageTexture slot {} requires a texture created with ERHITextureUsage::Storage",
			Binding);
		Reject();
		return;
	}
	if (MipLevel >= Resolved.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BindStorageTextureMip mip {} out of range (texture has {})",
			MipLevel, Resolved.MipLevels);
		Reject();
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
		Reject();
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
	if (!bRecording || bFailed || Data == nullptr || SizeBytes == 0)
	{
		Reject();
		return;
	}

	FVulkanPipeline Resolved;
	if (!Resources.GetComputePipeline(Pipeline, Resolved)
		|| (Offset | SizeBytes) % 4 || !FitsRange(Resolved.PushConstantBytes, Offset, SizeBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "PushComputeConstants referenced a stale compute handle");
		Reject();
		return;
	}

	vkCmdPushConstants(CommandBuffer, Resolved.Layout, VK_SHADER_STAGE_COMPUTE_BIT, Offset, SizeBytes,
		Data);
}

void FVulkanCommandList::Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY,
	std::uint32_t GroupCountZ)
{
	if (!bRecording || bFailed || bRendering)
	{
		Reject();
		return;
	}
	if (GroupCountX == 0 || GroupCountY == 0 || GroupCountZ == 0)
	{
		return; // a zero-group dispatch has no work
	}
	const auto& Limit = Context.Support().Limits.maxComputeWorkGroupCount;
	if (GroupCountX > Limit[0] || GroupCountY > Limit[1] || GroupCountZ > Limit[2])
	{
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_COMPUTE)) return;
	vkCmdDispatch(CommandBuffer, GroupCountX, GroupCountY, GroupCountZ);
}

void FVulkanCommandList::DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset)
{
	if (!bRecording || bFailed || bRendering)
	{
		Reject();
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DispatchIndirect referenced a stale buffer handle");
		Reject();
		return;
	}
	// Vulkan requires the indirect offset to be 4-byte aligned AND the whole command struct to be in
	// range: both are checked here, so a bad caller is a logged rejection instead of a device fault.
	if ((Offset % 4u) != 0u || !HasFlag(Resolved.Usage, ERHIBufferUsage::Indirect)
		|| !FitsRange(Resolved.Size, Offset, sizeof(FRHIDispatchIndirectCommand)))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DispatchIndirect offset {} is misaligned or exceeds buffer size {}", Offset, Resolved.Size);
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_COMPUTE)) return;
	vkCmdDispatchIndirect(CommandBuffer, Resolved.Buffer, Offset);
}

void FVulkanCommandList::BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
	ERHIBufferState NewState)
{
	if (!bRecording || bFailed || bRendering)
	{
		Reject();
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(Buffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "BufferBarrier referenced a stale buffer handle");
		Reject();
		return;
	}

	if (!RecordBufferBarrier(CommandBuffer, Resolved.Buffer, OldState, NewState, IsAsync())) Reject();
}

void FVulkanCommandList::CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst,
	std::uint64_t SizeBytes, std::uint64_t SrcOffset, std::uint64_t DstOffset)
{
	if (!bRecording || bFailed || bRendering || SizeBytes == 0)
	{
		Reject();
		return;
	}

	FVulkanBuffer Source;
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Src, Source) || !Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer referenced a stale buffer handle");
		Reject();
		return;
	}
	if (!FitsRange(Source.Size, SrcOffset, SizeBytes) || !FitsRange(Destination.Size, DstOffset, SizeBytes)
		|| !HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst)
		|| (Source.Buffer == Destination.Buffer &&
			(SrcOffset > DstOffset ? SrcOffset - DstOffset : DstOffset - SrcOffset) < SizeBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBuffer range overflow ({} bytes at {}/{})", SizeBytes,
			SrcOffset, DstOffset);
		Reject();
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
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer must be called outside a render pass");
		Reject();
		return;
	}

	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer referenced a stale buffer handle");
		Reject();
		return;
	}
	// `vkCmdFillBuffer` requires BOTH the offset and a non-`VK_WHOLE_SIZE` size to be 4-byte aligned;
	// a misaligned fill is a validation error at record time and undefined behaviour on the device, so
	// the contract is enforced here instead of being left to the caller.
	if ((Offset % 4u) != 0u || (SizeBytes != 0 && (SizeBytes % 4u) != 0u))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"FillBuffer range ({} bytes at {}) must be 4-byte aligned", SizeBytes, Offset);
		Reject();
		return;
	}
	const VkDeviceSize VkSize = (SizeBytes == 0) ? VK_WHOLE_SIZE : SizeBytes;
	if (!HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst) || Offset >= Destination.Size
		|| !FitsRange(Destination.Size, Offset, SizeBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "FillBuffer range overflow ({} bytes at {})", SizeBytes,
			Offset);
		Reject();
		return;
	}
	vkCmdFillBuffer(CommandBuffer, Destination.Buffer, Offset, VkSize, Data);
}

void FVulkanCommandList::GenerateMipmaps(FRHITextureHandle Texture, ERHITextureState CurrentState,
	ERHITextureState FinalState)
{
	if (!bRecording || bFailed || bRendering || IsAsync())
	{
		Reject();
		return;
	}

	FVulkanTexture Resolved;
	if (!ResolveTexture(Texture, Resolved))
	{
		Reject();
		return;
	}
	if (Resolved.Image == VK_NULL_HANDLE)
	{
		Reject();
		return;
	}
	if (!HasFlag(Resolved.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Resolved.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"GenerateMipmaps requires ERHITextureUsage::TransferSrc | TransferDst on texture {}/{}",
			Texture.Index, Texture.Generation);
		Reject();
		return;
	}

	// The ONE shared chain recorder (see `RecordMipmapChain`): per-level barriers and linear blits all
	// live there so the command-list path and the one-shot `IRHI::GenerateTextureMipmaps` path cannot
	// drift apart.
	if (!RecordMipmapChain(CommandBuffer, Resolved.Image, Resolved.Aspect, Resolved.Width,
		Resolved.Height, Resolved.MipLevels, CurrentState, FinalState)) Reject();
}

void FVulkanCommandList::BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter)
{
	if (!bRecording || bFailed || bRendering || IsAsync())
	{
		Reject();
		return;
	}

	FVulkanTexture Source;
	FVulkanTexture Destination;
	if (!ResolveTexture(Src, Source) || !ResolveTexture(Dst, Destination))
	{
		Reject();
		return;
	}
	if (Source.Image == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE
		|| Source.Image == Destination.Image || !HasFlag(Source.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Destination.Usage, ERHITextureUsage::TransferDst))
	{
		Reject();
		return;
	}

	// The caller owns the layouts: a blit asserts `TRANSFER_SRC_OPTIMAL` on the source and
	// `TRANSFER_DST_OPTIMAL` on the destination, and silently picking a different layout here would
	// contradict the barriers the upper layer just recorded.
	if (!RecordTextureBlit(CommandBuffer, Source.Image, Source.Aspect, Source.Width, Source.Height,
		Destination.Image, Destination.Aspect, Destination.Width, Destination.Height, bLinearFilter)) Reject();
}

void FVulkanCommandList::CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
	const FRHITextureCopyRegion& Region, std::uint64_t SrcBufferOffset)
{
	// This is the NON-BLOCKING half of the upload story: it only RECORDS a transfer command into the
	// frame's own command buffer. There is deliberately no submit, no fence and no
	// `BlockingUploadCounter` bump below — the streaming paths (VT tiles, Nanite pages) assert exactly
	// that counter stays put while they upload a tile per frame.
	if (!bRecording || bFailed)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires a command list that is recording");
		Reject();
		return;
	}
	// `vkCmdCopyBufferToImage` is a transfer command: recording it inside a dynamic-rendering /
	// render-pass scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture must be called outside a render pass");
		Reject();
		return;
	}

	FVulkanBuffer Source;
	if (!Resources.GetBuffer(Src, Source) || !HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture referenced a stale buffer handle ({}/{})", Src.Index, Src.Generation);
		Reject();
		return;
	}
	FVulkanTexture Destination;
	if (!ResolveTexture(Dst, Destination))
	{
		Reject();
		return;
	}
	if (Source.Buffer == VK_NULL_HANDLE || Destination.Image == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyBufferToTexture referenced an empty buffer / image");
		Reject();
		return;
	}
	if (!HasFlag(Destination.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyBufferToTexture requires ERHITextureUsage::TransferDst on texture {}/{}",
			Dst.Index, Dst.Generation);
		Reject();
		return;
	}

	FRHITextureCopyRegion Resolved = Region;
	std::uint64_t CopyBytes = 0;
	if (!ResolveTextureCopy(Destination, Resolved, SrcBufferOffset, Source.Size, CopyBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "Invalid buffer/image region at mip {} buffer offset {}",
			Region.MipLevel, SrcBufferOffset);
		Reject();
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
	if (!bRecording || bFailed)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires a command list that is recording");
		Reject();
		return;
	}
	// `vkCmdCopyImageToBuffer` is a transfer command: recording it inside a dynamic-rendering / render-pass
	// scope is illegal on both tiers.
	if (bRendering)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer must be called outside a render pass");
		Reject();
		return;
	}

	FVulkanTexture Source;
	if (!ResolveTexture(Src, Source))
	{
		Reject();
		return;
	}
	FVulkanBuffer Destination;
	if (!Resources.GetBuffer(Dst, Destination))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer referenced a stale buffer handle ({}/{})", Dst.Index, Dst.Generation);
		Reject();
		return;
	}
	if (Source.Image == VK_NULL_HANDLE || Destination.Buffer == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "CopyTextureToBuffer referenced an empty image / buffer");
		Reject();
		return;
	}
	if (!HasFlag(Source.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHITextureUsage::TransferSrc on texture {}/{}",
			Src.Index, Src.Generation);
		Reject();
		return;
	}
	if (!HasFlag(Destination.Usage, ERHIBufferUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"CopyTextureToBuffer requires ERHIBufferUsage::TransferDst on buffer {}/{}",
			Dst.Index, Dst.Generation);
		Reject();
		return;
	}

	FRHITextureCopyRegion Resolved = Region;
	std::uint64_t CopyBytes = 0;
	if (!ResolveTextureCopy(Source, Resolved, DstBufferOffset, Destination.Size, CopyBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "Invalid buffer/image region at mip {} buffer offset {}",
			Region.MipLevel, DstBufferOffset);
		Reject();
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
	if (!bRecording || bFailed || bRendering || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		Reject();
		return;
	}
	if (!Count) return;
	if (!FitsRange(Bucket.TimestampCapacity, First, Count))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "ResetTimestampQueries range {}..{} exceeds the {} per-slot "
			"budget", First, std::uint64_t(First) + Count, Bucket.TimestampCapacity);
		Reject();
		return;
	}

	// The reset is recorded into the command stream so it stays ordered with the writes it protects,
	// inside the same submission, and needs no extra host-side synchronization.
	TimestampOps.push_back({First, Count});
	vkCmdResetQueryPool(CommandBuffer, Bucket.TimestampQueryPool, First, Count);
}

void FVulkanCommandList::WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe)
{
	if (!bRecording || bFailed || Bucket.TimestampQueryPool == VK_NULL_HANDLE)
	{
		Reject();
		return;
	}
	if (QueryIndex >= Bucket.TimestampCapacity)
	{
		MAHO_LOG_ERROR("RHI.CommandList", "WriteTimestamp index {} exceeds the {} per-slot budget",
			QueryIndex, Bucket.TimestampCapacity);
		Reject();
		return;
	}

	TimestampOps.push_back({QueryIndex, 0});
	vkCmdWriteTimestamp(CommandBuffer,
		bBottomOfPipe ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		Bucket.TimestampQueryPool, QueryIndex);
}

bool FVulkanCommandList::AccumulateTimestamps(FTimestampWrites& Writes) const noexcept
{
	// Recording order across workers is unrelated to execution order. Validate resets and
	// writes here, in submit order, before passing the batch to the graphics queue.
	for (const auto& Op : TimestampOps)
	{
		if (Op.ResetCount)
		{
			std::fill_n(Writes.States.data() + Op.First, Op.ResetCount, ETimestampState::Reset);
			continue;
		}
		if (Writes.States[Op.First] != ETimestampState::Reset) return false;
		Writes.States[Op.First] = ETimestampState::Written;
		Writes.HighWater = (std::max)(Writes.HighWater, Op.First + 1u);
	}
	return true;
}

void FVulkanCommandList::Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstVertex, std::uint32_t FirstInstance)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_GRAPHICS)) return;
	vkCmdDraw(CommandBuffer, VertexCount, InstanceCount, FirstVertex, FirstInstance);
}

void FVulkanCommandList::DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount,
	std::uint32_t FirstIndex, std::int32_t VertexOffset, std::uint32_t FirstInstance)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
	vkCmdDrawIndexed(CommandBuffer, IndexCount, InstanceCount, FirstIndex, VertexOffset,
		FirstInstance);
}

void FVulkanCommandList::DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	std::uint32_t DrawCount, std::uint32_t Stride)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (!DrawCount) return;
	if (DrawCount > Context.Support().Limits.maxDrawIndirectCount
		|| (DrawCount > 1 && !Context.Capabilities().bMultiDrawIndirect))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(DrawCount={}) requires multiDrawIndirect", DrawCount);
		Reject();
		return;
	}

	FVulkanBuffer Resolved;
	if (!Resources.GetBuffer(ArgBuffer, Resolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList", "DrawIndexedIndirect referenced a stale buffer handle");
		Reject();
		return;
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// Vulkan: the stride must be a multiple of 4 and at least the command size, and EVERY entry the
	// draw may read has to be inside the buffer. A truncated argument list is a device fault, so both
	// are enforced here (`Offset % 4` too: the indirect offset is a 4-byte-aligned address).
	const std::uint64_t ArgumentBytes =
		static_cast<std::uint64_t>(DrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || !HasFlag(Resolved.Usage, ERHIBufferUsage::Indirect)
		|| !FitsRange(Resolved.Size, Offset, ArgumentBytes))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirect(Offset={}, DrawCount={}, Stride={}) does not fit the {} byte buffer",
			Offset, DrawCount, EffectiveStride, Resolved.Size);
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
	vkCmdDrawIndexedIndirect(CommandBuffer, Resolved.Buffer, Offset, DrawCount, EffectiveStride);
}

void FVulkanCommandList::DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
	FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
	std::uint32_t Stride)
{
	if (!bRecording || bFailed)
	{
		Reject();
		return;
	}
	if (!MaxDrawCount) return;
	if (!Context.Capabilities().bDrawIndirectCount || MaxDrawCount > Context.Support().Limits.maxDrawIndirectCount)
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount requires the Vulkan 1.2 drawIndirectCount feature");
		Reject();
		return;
	}

	FVulkanBuffer ArgResolved;
	FVulkanBuffer CountResolved;
	if (!Resources.GetBuffer(ArgBuffer, ArgResolved)
		|| !Resources.GetBuffer(CountBuffer, CountResolved))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount referenced a stale buffer handle");
		Reject();
		return;
	}
	const std::uint32_t EffectiveStride = (Stride == 0)
		? static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand))
		: Stride;
	// `MaxDrawCount` is the CEILING the device may read: the whole `MaxDrawCount * Stride` span has to
	// be in the argument buffer, the count itself is one 4-byte word in the count buffer, and the
	// stride must be a multiple of 4. The GPU's own count is clamped by the hardware, never by us.
	const std::uint64_t ArgumentBytes =
		static_cast<std::uint64_t>(MaxDrawCount - 1u) * EffectiveStride
		+ sizeof(FRHIDrawIndexedIndirectCommand);
	if ((EffectiveStride % 4u) != 0u || EffectiveStride < sizeof(FRHIDrawIndexedIndirectCommand)
		|| (Offset % 4u) != 0u || (CountOffset % 4u) != 0u
		|| !HasFlag(ArgResolved.Usage, ERHIBufferUsage::Indirect)
		|| !HasFlag(CountResolved.Usage, ERHIBufferUsage::Indirect)
		|| !FitsRange(ArgResolved.Size, Offset, ArgumentBytes)
		|| !FitsRange(CountResolved.Size, CountOffset, sizeof(std::uint32_t)))
	{
		MAHO_LOG_ERROR("RHI.CommandList",
			"DrawIndexedIndirectCount(Offset={}, MaxDrawCount={}, Stride={}, CountOffset={}) does not "
			"fit the {}/{} byte buffers",
			Offset, MaxDrawCount, EffectiveStride, CountOffset, ArgResolved.Size, CountResolved.Size);
		Reject();
		return;
	}
	if (!PrepareExecution(VK_PIPELINE_BIND_POINT_GRAPHICS, true)) return;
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
			Bucket.TimestampCapacity = 0;
			Bucket.NextFreeIndex = 0;
		}
	}

	Buckets.clear();
	Context         = nullptr;
	Resources       = nullptr;
	FramesInFlight  = 0;
	WorkerSlots     = 0;
}

static bool ResetBucket(FVulkanContext& Context, FWorkerCommandBucket& Bucket)
{
	const VkDevice Device = Context.GetDevice();
	if (Bucket.CommandPool == VK_NULL_HANDLE
		|| !Context.CheckResult(vkResetCommandPool(Device, Bucket.CommandPool, 0))
		|| (Bucket.DescriptorPool != VK_NULL_HANDLE
			&& !Context.CheckResult(vkResetDescriptorPool(Device, Bucket.DescriptorPool, 0))))
		return false;
	for (auto Pool : Bucket.RetiredPools) vkDestroyDescriptorPool(Device, Pool, nullptr);
	Bucket.RetiredPools.clear();
	Bucket.NextFreeIndex = 0;
	return true;
}

bool FVulkanCommandListManager::BeginFrameSlot(std::size_t Slot)
{
	if (!Context || Slot >= FramesInFlight || SlotGenerations[Slot] == UINT32_MAX) return false;
	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
	{
		if (!ResetBucket(*Context, Buckets[Slot * WorkerSlots + Worker])) return false;
	}
	++SlotGenerations[Slot];
	return true;
}

std::size_t FVulkanCommandListManager::AcquiredCount(std::size_t Slot) const noexcept
{
	std::size_t Count = 0;
	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
		Count += Buckets[Slot * WorkerSlots + Worker].NextFreeIndex;
	return Count;
}

IRHICommandList* FVulkanCommandListManager::Acquire(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (Context == nullptr || Slot >= FramesInFlight)
	{
		return nullptr;
	}

	if (ParallelWorkerSlot >= WorkerSlots) return nullptr;
	const std::size_t Worker = ParallelWorkerSlot;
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
		if (!Context->CheckResult(vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer)))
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

void FVulkanCommandListManager::SetTimestampPool(std::size_t Slot, VkQueryPool Pool,
	std::uint32_t Capacity) noexcept
{
	if (Slot >= FramesInFlight) return;
	for (std::size_t Worker = 0; Worker < WorkerSlots; ++Worker)
	{
		auto& Bucket = Buckets[Slot * WorkerSlots + Worker];
		Bucket.TimestampQueryPool = Pool;
		Bucket.TimestampCapacity = Capacity;
	}
}

std::uint32_t FVulkanCommandListManager::GraphTimestampLimit() const noexcept
{
	// One pair per pass list. Both the worker and local indices occupy twelve bits.
	return static_cast<std::uint32_t>(2u * WorkerSlots * (KLocalMask + 1u));
}

bool FVulkanCommandListManager::Resolve(FRHICommandListHandle Handle, std::size_t Slot,
	VkCommandBuffer& OutCommandBuffer, FTimestampWrites& Writes) const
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
	if (LocalIndex >= Bucket.NextFreeIndex || !Bucket.Lists[LocalIndex]->CanSubmit())
	{
		return false;
	}

	if (!Bucket.Lists[LocalIndex]->AccumulateTimestamps(Writes)) return false;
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

	if (AsyncGeneration == UINT32_MAX) return false;
	++AsyncGeneration;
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
		if (!Context->CheckResult(vkAllocateCommandBuffers(Context->GetDevice(), &AllocateInfo, &CommandBuffer)))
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

bool FVulkanCommandListManager::CanResetAsync() const noexcept
{
	for (std::size_t Index = 0; Index < AsyncBucket.NextFreeIndex; ++Index)
		if (AsyncBucket.Lists[Index]->HasPendingWork()) return false;
	return true;
}

bool FVulkanCommandListManager::ResetAsyncPool()
{
	if (!Context || AsyncGeneration == UINT32_MAX || !ResetBucket(*Context, AsyncBucket)) return false;
	++AsyncGeneration;
	return true;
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
	if (EncodedSlot != KAsyncSlotSentinel || ((Handle.Index >> KWorkerShift) & KLocalMask) != 0)
	{
		return false; // a frame list, not an async one
	}
	const std::uint32_t LocalIndex = Handle.Index & KLocalMask;
	if (LocalIndex >= AsyncBucket.NextFreeIndex || !AsyncBucket.Lists[LocalIndex]->CanSubmit())
	{
		return false;
	}

	// One-time recording. Even a failed submit discards this list.
	AsyncBucket.Lists[LocalIndex]->Consume();
	OutCommandBuffer = AsyncBucket.Lists[LocalIndex]->GetNativeCommandBuffer();
	return OutCommandBuffer != VK_NULL_HANDLE;
}

} // namespace Maho::RHI
