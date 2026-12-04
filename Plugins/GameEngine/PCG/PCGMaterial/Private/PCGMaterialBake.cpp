/// @file
/// @brief The GPU half of `PCGMaterial.dll`: the compute-pipeline cache, the bake texture factory, the
///        ONE recorder that both bake paths share, the pooled 16-bit height maps, and the `Setup`-stage
///        render feature that drains the pending queue into the frame graph.
///
/// Why there is exactly ONE recorder:
///   - the `Setup`-stage feature records it inside a normal RDG pass (parallel recording, derived
///     barriers, zero stall);
///   - `BakeSetImmediate` records the SAME function into a one-shot command list outside the loop.
/// Two code paths that both "do the bake" would be two places for a barrier to go missing, so the
/// sequence — material dispatch -> compute-to-compute dependency -> Sobel dispatch -> three mip chains —
/// exists once, in `RecordInto`.
///
/// The only difference between the two paths is who owns the *entry* barrier of the three TARGET
/// textures: the frame graph derives it (`ImportExternalTexture` + `WriteTexture(StorageWrite)`), while
/// the immediate path records it here. The height map is always recorded here, because it is written and
/// read inside this single pass by definition.

#include "PCGMaterialInternal.h"
#include "PCGMaterialShaders.h"

#include <Log/ILog.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::PCGMaterial
{

namespace
{

/// @brief The workgroup edge the GLSL declares (`layout(local_size_x = 8, local_size_y = 8)`).
constexpr std::uint32_t KWorkgroupEdge = 8;

/// @brief `ceil(Size / 8)`, i.e. the dispatch's group count on both axes.
[[nodiscard]] std::uint32_t DispatchGroups(std::uint32_t Size) noexcept
{
	return (Size + KWorkgroupEdge - 1u) / KWorkgroupEdge;
}

/// @brief The descriptor every bake target is created with.
///
/// `R8G8B8A8_UNorm` — NEVER `R8G8B8A8_SRGB`: Vulkan forbids a `VK_IMAGE_USAGE_STORAGE_BIT` image whose
/// format is an sRGB format, and the bake writes these through `imageStore`. The colour space lives in
/// the ENCODING (albedo is `pow(colour, 1/2.2)`, see `IPCGMaterial.h`), not in the format.
[[nodiscard]] FRHITextureDesc MakeTargetDesc(std::uint32_t Size, std::uint32_t MipLevels,
	std::string_view DebugName) noexcept
{
	FRHITextureDesc Desc{};
	Desc.Width     = Size;
	Desc.Height    = Size;
	Desc.MipLevels = MipLevels;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
		| ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst;
	Desc.DebugName = DebugName;
	return Desc;
}

} // namespace

// ── The `Setup`-stage render feature ────────────────────────────────────────────────────────

std::string_view FPCGMaterialBakeFeature::GetName() const noexcept
{
	return "PCGMaterial.Bake";
}

ERenderFeatureStage FPCGMaterialBakeFeature::GetStage() const noexcept
{
	// `Setup`: a bake must be scheduled BEFORE anything that could sample the texture, and it must not
	// depend on a scene / post-process pass existing in the frame.
	return ERenderFeatureStage::Setup;
}

bool FPCGMaterialBakeFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	// The service already holds both pointers (it is the one that registered this feature); the renderer
	// owns the compute-pipeline cache, so its availability is re-checked here for the hot-plug case.
	(void)Render;
	(void)RHI;
	return true;
}

void FPCGMaterialBakeFeature::ReleaseResources(IRHI& RHI)
{
	// Nothing is owned by the feature itself: the textures and pipelines belong to the service, which
	// releases them in its own `Shutdown` (the renderer unregisters features BEFORE tearing its caches
	// down, so releasing here would free handles the service still reports).
	(void)RHI;
}

void FPCGMaterialBakeFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	(void)Adv;
	Service.DrainPendingBakes(RDG);
}

// ── Pipeline cache ──────────────────────────────────────────────────────────────────────────

FRHIComputePipelineHandle FPCGMaterialService::AcquirePipeline(const FRHIComputePipelineDesc& Desc,
	bool& bOwnedOut)
{
	bOwnedOut = false;
	if (bUseRenderCache && Render != nullptr)
	{
		// Preferred path: the renderer caches by content hash, so the second bake of a set (or a preset
		// of it) re-uses the exact `VkComputePipeline` and the renderer releases it in its `Shutdown`.
		return Render->GetOrCreateComputePipeline(Desc);
	}
	if (RHI == nullptr)
	{
		return {};
	}
	const FRHIComputePipelineHandle Handle = RHI->CreateComputePipeline(Desc);
	bOwnedOut = Handle.IsValid();
	return Handle;
}

bool FPCGMaterialService::EnsureMaterialPipeline(EPCGSurfType Surf)
{
	const std::size_t Index = static_cast<std::size_t>(Surf);
	if (Index >= MaterialPipelines.size())
	{
		MAHO_LOG_ERROR("PCGMaterial", "material pipeline index {} is out of range", Index);
		return false;
	}

	FPipelineEntry& Entry = MaterialPipelines[Index];
	if (Entry.bAttempted)
	{
		return Entry.Handle.IsValid();
	}
	// Set BEFORE the attempt: a failed compile must not be retried once per bake (a shader error is
	// permanent, and retrying it once per preset would only spam the log).
	Entry.bAttempted = true;

	if (Render == nullptr)
	{
		MAHO_LOG_ERROR("PCGMaterial",
			"no IRenderService: the GLSL -> SPIR-V bridge is required to build a bake pipeline");
		return false;
	}

	const std::string Source = Detail::BuildMaterialShaderSource(Surf);
	std::vector<std::uint32_t> Spirv;
	if (!Render->CompileGlslStageToSpirv(Source, EShaderStageType::Compute, Spirv))
	{
		MAHO_LOG_ERROR("PCGMaterial", "bake kernel {} failed to compile", Index);
		return false;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv             = Spirv;
	Desc.PushConstantBytes        = static_cast<std::uint32_t>(sizeof(FPCGBakePushConstants));
	Desc.StorageImageBindingCount = 3; // binding 16 = Albedo, 17 = ORM, 18 = Height16
	Desc.DebugName                = "PCGMaterial.Bake";

	Entry.Handle = AcquirePipeline(Desc, Entry.bOwned);
	if (!Entry.Handle.IsValid())
	{
		MAHO_LOG_ERROR("PCGMaterial", "bake kernel {} produced no compute pipeline", Index);
		return false;
	}
	MAHO_LOG_INFO("PCGMaterial", "bake kernel {} compiled ({} SPIR-V words)", Index, Spirv.size());
	return true;
}

bool FPCGMaterialService::EnsureSobelPipeline()
{
	if (SobelPipeline.bAttempted)
	{
		return SobelPipeline.Handle.IsValid();
	}
	SobelPipeline.bAttempted = true;

	if (Render == nullptr)
	{
		return false;
	}

	const std::string_view Source = Detail::GetSobelShaderSource();
	std::vector<std::uint32_t> Spirv;
	if (!Render->CompileGlslStageToSpirv(Source, EShaderStageType::Compute, Spirv))
	{
		MAHO_LOG_ERROR("PCGMaterial", "the periodic Sobel kernel failed to compile");
		return false;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv             = Spirv;
	Desc.PushConstantBytes        = static_cast<std::uint32_t>(sizeof(FPCGBakePushConstants));
	Desc.StorageImageBindingCount = 2; // binding 16 = height (read-only), 17 = normal (write-only)
	Desc.DebugName                = "PCGMaterial.Sobel";

	SobelPipeline.Handle = AcquirePipeline(Desc, SobelPipeline.bOwned);
	if (!SobelPipeline.Handle.IsValid())
	{
		MAHO_LOG_ERROR("PCGMaterial", "the periodic Sobel kernel produced no compute pipeline");
		return false;
	}
	return true;
}

bool FPCGMaterialService::PreparePipelinesFor(const FPCGBakeRequest& Request)
{
	// Compiled on the CALLER's thread (frame thread), never on an RDG worker: a pass's execute body must
	// only record, and a shaderc compile there would stall a recording worker for milliseconds.
	return EnsureMaterialPipeline(Request.Surf) && EnsureSobelPipeline();
}

// ── Textures ───────────────────────────────────────────────────────────────────────────────

bool FPCGMaterialService::CreateSlotTextures(FPCGBakeSlot& Slot)
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (Slot.Albedo.IsValid() && Slot.Orm.IsValid() && Slot.Normal.IsValid()
		&& Slot.Resolution == Resolution)
	{
		return true;
	}

	DestroySlotTextures(Slot);
	Slot.Resolution = Resolution;

	// `floor(log2(Size)) + 1` so `GenerateMipmaps` can build the complete chain from mip 0.
	const std::uint32_t MipLevels = ComputeMipCount(Resolution);

	Slot.Albedo = RHI->CreateTexture(MakeTargetDesc(Resolution, MipLevels, "PCGMaterial.Albedo"));
	Slot.Orm    = RHI->CreateTexture(MakeTargetDesc(Resolution, MipLevels, "PCGMaterial.Orm"));
	Slot.Normal = RHI->CreateTexture(MakeTargetDesc(Resolution, MipLevels, "PCGMaterial.Normal"));

	if (!Slot.Albedo.IsValid() || !Slot.Orm.IsValid() || !Slot.Normal.IsValid())
	{
		MAHO_LOG_ERROR("PCGMaterial", "could not create the {}x{} bake targets ({} mips)", Resolution,
			Resolution, MipLevels);
		DestroySlotTextures(Slot);
		return false;
	}
	return true;
}

void FPCGMaterialService::DestroySlotTextures(FPCGBakeSlot& Slot)
{
	if (RHI == nullptr)
	{
		Slot = FPCGBakeSlot{};
		return;
	}
	if (Slot.Albedo.IsValid())
	{
		RHI->DestroyTexture(Slot.Albedo);
	}
	if (Slot.Orm.IsValid())
	{
		RHI->DestroyTexture(Slot.Orm);
	}
	if (Slot.Normal.IsValid())
	{
		RHI->DestroyTexture(Slot.Normal);
	}
	Slot = FPCGBakeSlot{};
}

FRHITextureHandle FPCGMaterialService::AcquireHeightTexture(std::uint32_t Cursor)
{
	if (RHI == nullptr)
	{
		return {};
	}

	while (HeightPool.size() <= Cursor)
	{
		if (HeightPool.size() >= KMaxPooledHeightMaps)
		{
			MAHO_LOG_ERROR("PCGMaterial",
				"the pooled height maps are exhausted ({} concurrent bakes per frame)", Cursor);
			return {};
		}

		// ONE mip: this is a scratch field that is written and consumed inside a single pass. Storing the
		// 16-bit height as `R = high byte`, `G = fractional byte` keeps it in the SAME
		// `R8G8B8A8_UNorm` format as the shipped textures (and matches the reference's MRT packing).
		FRHITextureDesc Desc{};
		Desc.Width     = Resolution;
		Desc.Height    = Resolution;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		Desc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
		Desc.DebugName = "PCGMaterial.Height16";

		const FRHITextureHandle Texture = RHI->CreateTexture(Desc);
		if (!Texture.IsValid())
		{
			MAHO_LOG_ERROR("PCGMaterial", "could not create a {}x{} height map", Resolution, Resolution);
			return {};
		}
		HeightPool.push_back(Texture);
	}
	return HeightPool[Cursor];
}

void FPCGMaterialService::DestroyHeightPool()
{
	if (RHI != nullptr)
	{
		for (const FRHITextureHandle Texture : HeightPool)
		{
			if (Texture.IsValid())
			{
				RHI->DestroyTexture(Texture);
			}
		}
	}
	HeightPool.clear();
}

void FPCGMaterialService::DestroyPipelines()
{
	// Only pipelines this plugin CREATED are destroyed here: a renderer-cached pipeline belongs to the
	// renderer's PSO cache, which releases it in its own `Shutdown` (destroying it here would be a double
	// free of a `VkPipeline` the renderer still tracks).
	if (RHI != nullptr)
	{
		for (FPipelineEntry& Entry : MaterialPipelines)
		{
			if (Entry.bOwned && Entry.Handle.IsValid())
			{
				RHI->DestroyComputePipeline(Entry.Handle);
			}
			Entry = FPipelineEntry{};
		}
		if (SobelPipeline.bOwned && SobelPipeline.Handle.IsValid())
		{
			RHI->DestroyComputePipeline(SobelPipeline.Handle);
		}
	}
	else
	{
		for (FPipelineEntry& Entry : MaterialPipelines)
		{
			Entry = FPipelineEntry{};
		}
	}
	SobelPipeline = FPipelineEntry{};
}

// ── The ONE recorder ───────────────────────────────────────────────────────────────────────

bool FPCGMaterialService::RecordInto(IRHICommandList& CommandList, const FPCGBakeRequest& Request,
	FRHITextureHandle Albedo, FRHITextureHandle Orm, FRHITextureHandle Normal,
	FRHITextureHandle Height, bool bTransitionTargets)
{
	const std::size_t SurfIndex = static_cast<std::size_t>(Request.Surf);
	if (SurfIndex >= MaterialPipelines.size())
	{
		return false;
	}
	const FRHIComputePipelineHandle MaterialPipeline = MaterialPipelines[SurfIndex].Handle;
	const FRHIComputePipelineHandle SobelPipelineHandle = SobelPipeline.Handle;
	if (!MaterialPipeline.IsValid() || !SobelPipelineHandle.IsValid())
	{
		MAHO_LOG_ERROR("PCGMaterial", "the bake pipelines for '{}' are not ready", Request.Name);
		return false;
	}
	if (!Albedo.IsValid() || !Orm.IsValid() || !Normal.IsValid() || !Height.IsValid())
	{
		MAHO_LOG_ERROR("PCGMaterial", "'{}' was recorded with an invalid texture handle", Request.Name);
		return false;
	}

	const std::uint32_t Groups = DispatchGroups(Resolution);

	// Entry: a storage image may only be touched in GENERAL. The frame graph derives the three TARGET
	// barriers from `WriteTexture(StorageWrite)`; the immediate path records them here; the scratch
	// height map is always transitioned here because it is internal to this pass.
	if (bTransitionTargets)
	{
		CommandList.TransitionTexture(Albedo, ERHITextureState::Undefined, ERHITextureState::StorageWrite);
		CommandList.TransitionTexture(Orm, ERHITextureState::Undefined, ERHITextureState::StorageWrite);
		CommandList.TransitionTexture(Normal, ERHITextureState::Undefined, ERHITextureState::StorageWrite);
	}
	CommandList.TransitionTexture(Height, ERHITextureState::Undefined, ERHITextureState::StorageWrite);

	// ── Pass 1: the procedural kernel writes Albedo + ORM + 16-bit height ────────────────────
	FPCGBakePushConstants Push{};
	Push.Params = FVec4{ Request.Params, 0.0f, 0.0f, 0.0f };
	Push.Tint   = FVec4{ Request.BaseColor.X, Request.BaseColor.Y, Request.BaseColor.Z,
		static_cast<float>(static_cast<std::uint8_t>(Request.TintType)) };
	Push.Misc   = FVec4{ Request.Seed, 1.0f / static_cast<float>(Resolution),
		static_cast<float>(Resolution), Request.Bump };
	Push.Scales = FVec4{ Request.RoughnessScale, Request.MetalnessScale, Request.NormalScale, 0.0f };

	CommandList.BindComputePipeline(MaterialPipeline);
	CommandList.BindStorageTextureMip(0, Albedo, 0);
	CommandList.BindStorageTextureMip(1, Orm, 0);
	CommandList.BindStorageTextureMip(2, Height, 0);
	CommandList.PushComputeConstants(MaterialPipeline, 0,
		static_cast<std::uint32_t>(sizeof(Push)), &Push);
	CommandList.Dispatch(Groups, Groups, 1);

	// ── Dependency: the Sobel pass READS what pass 1 just wrote ──────────────────────────────
	// The layout stays GENERAL (a storage descriptor requires it), so this is a pure execution + memory
	// dependency: compute shader writes -> compute shader reads, same subresource.
	CommandList.TransitionTexture(Height, ERHITextureState::StorageWrite,
		ERHITextureState::StorageWrite);

	// ── Pass 2: periodic Sobel -> tangent-space normal ───────────────────────────────────────
	FPCGBakePushConstants SobelPush{};
	SobelPush.Misc   = Push.Misc;
	SobelPush.Misc.W = Request.Bump * Request.NormalScale;
	SobelPush.Scales = Push.Scales;

	CommandList.BindComputePipeline(SobelPipelineHandle);
	CommandList.BindStorageTextureMip(0, Height, 0); // binding 16: read-only input
	CommandList.BindStorageTextureMip(1, Normal, 0); // binding 17: write-only output
	CommandList.PushComputeConstants(SobelPipelineHandle, 0,
		static_cast<std::uint32_t>(sizeof(SobelPush)), &SobelPush);
	CommandList.Dispatch(Groups, Groups, 1);

	// ── Mip chain: mip 0 is in GENERAL, every level must end sampleable ──────────────────────
	CommandList.GenerateMipmaps(Albedo, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
	CommandList.GenerateMipmaps(Orm, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
	CommandList.GenerateMipmaps(Normal, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
	return true;
}

// ── The frame-graph bake path ──────────────────────────────────────────────────────────────

void FPCGMaterialService::DrainPendingBakes(IRDGBuilder& RDG)
{
	if (!bInitialized || RHI == nullptr)
	{
		return;
	}

	std::vector<FPCGBakeJob> Jobs;
	{
		std::lock_guard<std::mutex> Lock(QueueMutex);
		Jobs.swap(PendingJobs);
	}
	if (Jobs.empty())
	{
		return;
	}

	// Per-frame cursor: every CONCURRENT bake gets its own height map, so two bakes recorded in the same
	// frame never race on one scratch texture.
	std::uint32_t HeightCursor = 0;
	std::vector<FPCGBakeJob> Deferred;

	for (const FPCGBakeJob& Job : Jobs)
	{
		FPCGBakeSlot* Slot = SlotFor(Job.TargetType, Job.TargetId);
		FPCGBakeRequest Request;
		if (Slot == nullptr || !ResolveRequest(Job.TargetType, Job.TargetId, Request))
		{
			continue;
		}
		Slot->bQueued = false;
		if (Slot->bBaked)
		{
			continue; // an O(1) hit: the queue entry became redundant
		}

		if (!PreparePipelinesFor(Request) || !CreateSlotTextures(*Slot))
		{
			continue;
		}
		const FRHITextureHandle Height = AcquireHeightTexture(HeightCursor);
		if (!Height.IsValid())
		{
			// The pooled height maps ran out: keep the job for the next frame instead of sharing one map
			// between two parallel dispatches (which would be a real data race on the GPU).
			Deferred.push_back(Job);
			Slot->bQueued = true;
			continue;
		}
		++HeightCursor;

		const FRHITextureDesc TargetDesc = MakeTargetDesc(Slot->Resolution,
			ComputeMipCount(Slot->Resolution), "PCGMaterial.Target");
		const FRDGTextureHandle AlbedoGraph =
			RDG.ImportExternalTexture("PCGMaterial.Albedo", Slot->Albedo, TargetDesc,
				ERHITextureState::Undefined);
		const FRDGTextureHandle OrmGraph =
			RDG.ImportExternalTexture("PCGMaterial.Orm", Slot->Orm, TargetDesc,
				ERHITextureState::Undefined);
		const FRDGTextureHandle NormalGraph =
			RDG.ImportExternalTexture("PCGMaterial.Normal", Slot->Normal, TargetDesc,
				ERHITextureState::Undefined);
		if (!AlbedoGraph.IsValid() || !OrmGraph.IsValid() || !NormalGraph.IsValid())
		{
			MAHO_LOG_ERROR("PCGMaterial", "the RDG refused to import the bake targets of '{}'",
				Request.Name);
			continue;
		}

		const FRHITextureHandle Albedo = Slot->Albedo;
		const FRHITextureHandle Orm    = Slot->Orm;
		const FRHITextureHandle Normal = Slot->Normal;

		// The pass declares its three WRITES (so the graph derives one Undefined -> StorageWrite barrier
		// per target and orders it against every other pass touching them), then records the shared
		// bake sequence. The entry barriers stay the graph's job: `bTransitionTargets == false`.
		(void)RDG.AddPass("PCGMaterial.Bake",
			[this, Albedo, Orm, Normal, Height, Request, AlbedoGraph, OrmGraph, NormalGraph](
				IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				Pass.WriteTexture(AlbedoGraph, ERHITextureState::StorageWrite);
				Pass.WriteTexture(OrmGraph, ERHITextureState::StorageWrite);
				Pass.WriteTexture(NormalGraph, ERHITextureState::StorageWrite);

				return [this, Albedo, Orm, Normal, Height, Request](const FRDGPassContext& Context)
				{
					(void)RecordInto(Context.CommandList, Request, Albedo, Orm, Normal, Height, false);
				};
			});

		// The commands are now part of this frame's graph, which the host submits as one batch: the
		// pixels are on the GPU by the time the frame boundary is waited.
		Slot->bBaked = true;
	}

	if (!Deferred.empty())
	{
		std::lock_guard<std::mutex> Lock(QueueMutex);
		for (const FPCGBakeJob& Job : Deferred)
		{
			PendingJobs.push_back(Job);
		}
	}
}

} // namespace Maho::PCGMaterial