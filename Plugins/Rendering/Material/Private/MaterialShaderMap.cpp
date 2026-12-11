/// @file
/// @brief Implementation of the permutation / pipeline table.
#include "MaterialShaderMap.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief Folds a 128-bit identity into the map key.
[[nodiscard]] std::uint64_t MixIdentity(const FMaterialHash128& Identity) noexcept
{
	const std::uint64_t Mixed = Identity.High * 0x9E3779B97F4A7C15ull
		^ (Identity.Low + 0x7F4A7C159E3779B9ull + (Identity.High << 6) + (Identity.High >> 2));
	return Mixed ^ (Mixed >> 32);
}

} // namespace

std::size_t FMaterialShaderMapRegistry::Register(const FMaterialShaderKey& Key,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless, std::string DebugName)
{
	const FMaterialHash128 Identity = Key.ComputeKey();
	const std::uint64_t MapKey = MixIdentity(Identity);

	const auto Found = JobIndexByIdentity.find(MapKey);
	if (Found != JobIndexByIdentity.end())
	{
		return Found->second;
	}

	FMaterialShaderJob Job;
	Job.Key               = Key;
	Job.VertexFactoryType = VFType;
	Job.PassType          = PassType;
	Job.bBindless         = bBindless;
	Job.DebugName         = std::move(DebugName);
	Job.State             = EMaterialShaderJobStateType::Pending;

	JobList.push_back(std::move(Job));
	const std::size_t Index = JobList.size() - 1u;
	JobIndexByIdentity.emplace(MapKey, Index);
	return Index;
}

void FMaterialShaderMapRegistry::Invalidate(std::size_t JobIndex)
{
	if (JobIndex >= JobList.size())
	{
		return;
	}
	FMaterialShaderJob& Job = JobList[JobIndex];
	Job.State = EMaterialShaderJobStateType::Pending;
	Job.VertexSpirv.clear();
	Job.FragmentSpirv.clear();
	Job.ComputeSpirv.clear();
	Job.Diagnostic = FMaterialCompileDiagnostic{};
}

std::uint32_t FMaterialShaderMapRegistry::Pump(
	const std::function<bool(FMaterialShaderJob&)>& CompileOne, std::uint32_t MaxJobs)
{
	if (!CompileOne || MaxJobs == 0u)
	{
		return 0u;
	}

	std::uint32_t Attempted = 0;
	for (FMaterialShaderJob& Job : JobList)
	{
		if (Attempted >= MaxJobs)
		{
			break;
		}
		if (Job.State != EMaterialShaderJobStateType::Pending)
		{
			continue;
		}

		// The state is claimed BEFORE the callback so a nested pump (a Log handler that pumps, an
		// IRenderService that logs) can never compile the same permutation twice.
		Job.State = EMaterialShaderJobStateType::Compiling;
		++CompileAttempts;
		++Attempted;

		const bool bOk = CompileOne(Job);
		Job.State = (bOk && Job.HasAllStages()) ? EMaterialShaderJobStateType::Ready
		                                        : EMaterialShaderJobStateType::Failed;
	}
	return Attempted;
}

FMaterialShaderJob* FMaterialShaderMapRegistry::FindJob(std::size_t JobIndex) noexcept
{
	return (JobIndex < JobList.size()) ? &JobList[JobIndex] : nullptr;
}

FMaterialShaderJob* FMaterialShaderMapRegistry::FindByIdentity(const FMaterialHash128& Identity) noexcept
{
	const auto Found = JobIndexByIdentity.find(MixIdentity(Identity));
	return (Found != JobIndexByIdentity.end() && Found->second < JobList.size())
		? &JobList[Found->second]
		: nullptr;
}

std::uint32_t FMaterialShaderMapRegistry::CountPending() const noexcept
{
	std::uint32_t Count = 0;
	for (const FMaterialShaderJob& Job : JobList)
	{
		if (Job.State == EMaterialShaderJobStateType::Pending
			|| Job.State == EMaterialShaderJobStateType::Compiling)
		{
			++Count;
		}
	}
	return Count;
}

std::uint32_t FMaterialShaderMapRegistry::CountReady() const noexcept
{
	std::uint32_t Count = 0;
	for (const FMaterialShaderJob& Job : JobList)
	{
		if (Job.State == EMaterialShaderJobStateType::Ready)
		{
			++Count;
		}
	}
	return Count;
}

FRHIPipelineHandle FMaterialShaderMapRegistry::FindGraphicsPipeline(std::size_t JobIndex,
	std::uint64_t SubKey) noexcept
{
	const auto Found = GraphicsPipelines.find(static_cast<std::uint64_t>(JobIndex));
	if (Found == GraphicsPipelines.end())
	{
		return {};
	}
	for (const FMaterialPipelineEntry& Entry : Found->second)
	{
		if (Entry.SubKey == SubKey)
		{
			++PipelineCacheHits;
			return Entry.Handle;
		}
	}
	return {};
}

void FMaterialShaderMapRegistry::StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
	FRHIPipelineHandle Handle)
{
	FMaterialPipelineEntry Entry;
	Entry.SubKey = SubKey;
	Entry.Handle = Handle;
	GraphicsPipelines[static_cast<std::uint64_t>(JobIndex)].push_back(Entry);
}

FRHIComputePipelineHandle FMaterialShaderMapRegistry::FindComputePipeline(std::size_t JobIndex,
	std::uint64_t SubKey) noexcept
{
	const auto Found = ComputePipelines.find(static_cast<std::uint64_t>(JobIndex));
	if (Found == ComputePipelines.end())
	{
		return {};
	}
	for (const FMaterialComputePipelineEntry& Entry : Found->second)
	{
		if (Entry.SubKey == SubKey)
		{
			++PipelineCacheHits;
			return Entry.Handle;
		}
	}
	return {};
}

void FMaterialShaderMapRegistry::StoreComputePipeline(std::size_t JobIndex, std::uint64_t SubKey,
	FRHIComputePipelineHandle Handle)
{
	FMaterialComputePipelineEntry Entry;
	Entry.SubKey = SubKey;
	Entry.Handle = Handle;
	ComputePipelines[static_cast<std::uint64_t>(JobIndex)].push_back(Entry);
}

FRHIPipelineHandle FMaterialShaderMapRegistry::FindFallbackPipeline(std::uint64_t SubKey) noexcept
{
	for (const FMaterialPipelineEntry& Entry : FallbackPipelines)
	{
		if (Entry.SubKey == SubKey)
		{
			++PipelineCacheHits;
			return Entry.Handle;
		}
	}
	return {};
}

void FMaterialShaderMapRegistry::StoreFallbackPipeline(std::uint64_t SubKey, FRHIPipelineHandle Handle)
{
	if (FallbackPipelines.size() >= KMaxFallbackPipelines)
	{
		return;
	}
	FMaterialPipelineEntry Entry;
	Entry.SubKey = SubKey;
	Entry.Handle = Handle;
	FallbackPipelines.push_back(Entry);
}

std::size_t FMaterialShaderMapRegistry::GetGraphicsPipelineCount() const noexcept
{
	std::size_t Count = 0;
	for (const auto& Pair : GraphicsPipelines)
	{
		Count += Pair.second.size();
	}
	return Count;
}

std::size_t FMaterialShaderMapRegistry::GetComputePipelineCount() const noexcept
{
	std::size_t Count = 0;
	for (const auto& Pair : ComputePipelines)
	{
		Count += Pair.second.size();
	}
	return Count;
}

void FMaterialShaderMapRegistry::ReleasePipelines(IRHI& RHI)
{
	// M3 / F6.3: the pipelines are OURS now. Before the split `IRenderService::GetOrCreateGraphicsPipeline`
	// cached every handle in the renderer, which released them in its own `Shutdown`, so dropping the
	// bookkeeping here was correct. Since `Material` calls `IRHI::CreateGraphicsPipeline` /
	// `CreateComputePipeline` directly, nobody else knows these handles exist: every one of them is
	// destroyed HERE (idempotently -- an invalid handle is skipped by `IRHI`), which is what makes
	// "0 GPU handle leaks" a property of this function instead of a hope.
	for (auto& Pair : GraphicsPipelines)
	{
		for (const FMaterialPipelineEntry& Entry : Pair.second)
		{
			if (Entry.Handle.IsValid())
			{
				RHI.DestroyPipeline(Entry.Handle);
			}
		}
	}
	for (auto& Pair : ComputePipelines)
	{
		for (const FMaterialComputePipelineEntry& Entry : Pair.second)
		{
			if (Entry.Handle.IsValid())
			{
				RHI.DestroyComputePipeline(Entry.Handle);
			}
		}
	}
	for (const FMaterialPipelineEntry& Entry : FallbackPipelines)
	{
		if (Entry.Handle.IsValid())
		{
			RHI.DestroyPipeline(Entry.Handle);
		}
	}
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	FallbackPipelines.clear();
}

void FMaterialShaderMapRegistry::Reset()
{
	JobList.clear();
	JobIndexByIdentity.clear();
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	FallbackPipelines.clear();
	CompileAttempts   = 0;
	PipelineCacheHits = 0;
}

} // namespace Maho::MaterialDetail
