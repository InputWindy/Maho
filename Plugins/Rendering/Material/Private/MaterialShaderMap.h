/// @file
/// @brief The ShaderMap governor: the permutation job table, the SPIR-V state machine, the PSO cache and the
///        built-in checkerboard FALLBACK that keeps a frame legal while a material is still compiling.
///
/// Shape of the state machine (UE `MaterialShared.cpp:1200-1223` + `CacheShaders`):
/// ```text
///   Register()  ->  Pending ──Pump()──> Ready        (SPIR-V + PSO cached, DDC written)
///                      │                  │
///                      └──compile error──> Failed     (the fallback PSO keeps drawing)
///
///   UpdateMaterial() (hot reload)
///        -> the NEW permutation starts Pending while the OLD `Ready` job keeps serving its pipeline
///           until the swap happens at a frame boundary, so nothing ever flashes to the checkerboard.
/// ```
#pragma once

#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief Where one permutation is in its compile life cycle.
enum class EMaterialShaderJobStateType : std::uint8_t
{
	Pending   = 0, ///< queued, no SPIR-V yet
	Compiling = 1, ///< claimed by a pump pass
	Ready     = 2, ///< SPIR-V (and, once requested, a PSO) exist
	Failed    = 3, ///< the compiler rejected it; `Diagnostic` carries the mapped section/line
};

/// @brief One permutation's live state: its key, its bytecode and its diagnostic.
struct FMaterialShaderJob
{
	FMaterialShaderKey  Key{};
	EVertexFactoryType  VertexFactoryType = EVertexFactoryType::LocalMesh;
	EMaterialPassType   PassType          = EMaterialPassType::MaterialShading;
	bool                bBindless         = false;
	std::string         DebugName;

	EMaterialShaderJobStateType State = EMaterialShaderJobStateType::Pending;

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::vector<std::uint32_t> ComputeSpirv;

	FMaterialCompileDiagnostic Diagnostic{};

	/// @brief `true` when every stage this pass needs has bytecode.
	[[nodiscard]] bool HasAllStages() const noexcept
	{
		if (PassType == EMaterialPassType::MaterialShading)
		{
			return !ComputeSpirv.empty();
		}
		return !VertexSpirv.empty() && !FragmentSpirv.empty();
	}
};

/// @brief One cached PSO: keyed by the job plus the render-state / format sub-key it was created with.
struct FMaterialPipelineEntry
{
	std::uint64_t      SubKey = 0;
	FRHIPipelineHandle Handle{};
};

/// @brief One cached COMPUTE PSO.
struct FMaterialComputePipelineEntry
{
	std::uint64_t               SubKey = 0;
	FRHIComputePipelineHandle   Handle{};
};

/// @brief The process-wide permutation + pipeline table.
class FMaterialShaderMapRegistry
{
public:
	/// @brief How many distinct fallback (checkerboard) pipelines the cache may hold.
	static constexpr std::size_t KMaxFallbackPipelines = 32;

	/// @brief Registers (or returns) the job for this permutation identity.
	/// @return The job index.
	std::size_t Register(const FMaterialShaderKey& Key, EVertexFactoryType VFType,
		EMaterialPassType PassType, bool bBindless, std::string DebugName);

	/// @brief Runs `CompileOne` for up to `MaxJobs` pending jobs; returns how many it attempted.
	///
	/// The callback owns the actual emission + `IRenderService` call (this class never links `shaderc`), and
	/// returns `true` on success. A job is moved to `Compiling` before the callback and to `Ready` / `Failed`
	/// after it, so a re-entrant pump can never compile the same permutation twice.
	std::uint32_t Pump(const std::function<bool(FMaterialShaderJob&)>& CompileOne, std::uint32_t MaxJobs);

	/// @brief Marks a job as needing (re)compilation — the hot-reload entry point.
	void Invalidate(std::size_t JobIndex);

	[[nodiscard]] FMaterialShaderJob* FindJob(std::size_t JobIndex) noexcept;
	[[nodiscard]] FMaterialShaderJob* FindByIdentity(const FMaterialHash128& Identity) noexcept;

	[[nodiscard]] std::uint32_t CountPending() const noexcept;
	[[nodiscard]] std::uint32_t CountReady() const noexcept;
	[[nodiscard]] std::uint32_t GetCompileAttempts() const noexcept { return CompileAttempts; }
	[[nodiscard]] std::uint32_t GetPipelineCacheHits() const noexcept { return PipelineCacheHits; }

	// ── PSO caches ────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] FRHIPipelineHandle FindGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey) noexcept;
	void StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey, FRHIPipelineHandle Handle);

	[[nodiscard]] FRHIComputePipelineHandle FindComputePipeline(std::size_t JobIndex,
		std::uint64_t SubKey) noexcept;
	void StoreComputePipeline(std::size_t JobIndex, std::uint64_t SubKey,
		FRHIComputePipelineHandle Handle);

	[[nodiscard]] FRHIPipelineHandle FindFallbackPipeline(std::uint64_t SubKey) noexcept;
	void StoreFallbackPipeline(std::uint64_t SubKey, FRHIPipelineHandle Handle);

	[[nodiscard]] std::size_t GetGraphicsPipelineCount() const noexcept;
	[[nodiscard]] std::size_t GetComputePipelineCount() const noexcept;

	/// @brief Drops every job and pipeline (used by `Shutdown`; the caller destroys the handles).
	void Reset();

	[[nodiscard]] std::vector<FMaterialShaderJob>& Jobs() noexcept { return JobList; }
	[[nodiscard]] const std::vector<FMaterialShaderJob>& Jobs() const noexcept { return JobList; }

	/// @brief DESTROYS every cached pipeline through `RHI`, then drops the bookkeeping.
	///
	/// M3 / F6.3 ownership rule: since `Material` creates its pipelines with `IRHI::CreateGraphicsPipeline`
	/// / `CreateComputePipeline` (it no longer asks `IRenderService`, which cached them for the renderer),
	/// THIS module owns every handle and must release it. A handle dropped without a destroy is a leak,
	/// and `IRHI`'s own counter is what the "0 GPU handle leaks" acceptance criterion reads.
	void ReleasePipelines(IRHI& RHI);

private:
	std::vector<FMaterialShaderJob> JobList;
	std::unordered_map<std::uint64_t, std::size_t> JobIndexByIdentity;
	std::unordered_map<std::uint64_t, std::vector<FMaterialPipelineEntry>> GraphicsPipelines;
	std::unordered_map<std::uint64_t, std::vector<FMaterialComputePipelineEntry>> ComputePipelines;
	std::vector<FMaterialPipelineEntry> FallbackPipelines;

	std::uint32_t CompileAttempts    = 0;
	std::uint32_t PipelineCacheHits  = 0;
};

} // namespace Maho::MaterialDetail
