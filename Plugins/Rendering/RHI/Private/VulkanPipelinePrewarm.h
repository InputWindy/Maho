/// @file
/// @brief F5r: the PSO REPLAY half — a catalog of buildable pipeline states plus a demand queue of
///        recorded keys, drained in bounded batches (`IRHI::RunPipelinePrewarmBatch`).
/// @note PRIVATE to `RHI.dll`. This header is pure state + pure bookkeeping: it names NO Vulkan type and
///       performs NO driver call. The single place that turns a catalogued record into a real pipeline is
///       `FVulkanResourceManager::BuildPrewarmPipeline`, which calls the SAME `CreateGraphicsPipeline` /
///       `CreateComputePipeline` the content uses — there is deliberately no second creation branch to
///       keep in sync with the first one.
/// @note Thread ownership: every method is called on the `RHI` submission thread only (the module
///       marshals `IRHI`'s prewarm block there), so none of this is locked.
/// @note FINAL FORM: the catalog below is the *interface* of the supply side, not a stopgap. When PSO
///       descriptors are eventually cooked into the container (the plan's P3/P5 step), the loader simply
///       calls `RegisterGraphics` / `RegisterCompute` with the descriptor records it read from disk
///       instead of a level calling `IRHI::RegisterPrewarm*Pipelines`. Nothing in this file, in the
///       demand queue or in `IRHI`'s prewarm block has to change for that — which is the test that this
///       is the final shape and not a patch (`MAHO_OFFLINE_SHADER_AND_PSO_PIPELINE_PLAN.md` §5.3).
#pragma once

#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho::RHI
{

/// Empty attachment sets encode storage rasterization. Validate before key normalization
/// so an invalid count or attachment state cannot alias a legal prewarm entry.
[[nodiscard]] inline bool ValidRasterLayout(const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	if (Desc.ColorFormat != ERHIFormat::Unknown || Desc.DepthFormat != ERHIFormat::Unknown) return true;
	return Desc.ExtraColorFormats.empty() && !Desc.VertexSpirv.empty() && !Desc.FragmentSpirv.empty()
		&& !Desc.bDepthTest && !Desc.bDepthWrite && !Desc.bDepthBias
		&& ResolvePipelineBlendMode(Desc) == ERHIBlendModeType::Opaque
		&& (Desc.StorageBufferBindingCount != 0 || Desc.StorageImageBindingCount != 0)
		&& Desc.StorageBufferBindingCount <= KMaxStorageBufferBindings
		&& Desc.StorageImageBindingCount <= KMaxStorageImageBindings
		&& Desc.UniformBindingCount <= KMaxUniformBindings
		&& Desc.SampledTextureBindingCount <= KMaxSampledTextureBindings
		&& (Desc.PushConstantBytes % 4u) == 0;
}

/// @brief One catalogued pipeline state: everything a replay needs to REBUILD the descriptor, OWNED.
///
/// The public descriptors (`FRHIGraphicsPipelineDesc` / `FRHIComputePipelineDesc`) carry NON-OWNING spans
/// that address the caller's SPIR-V and vertex-layout storage. A catalog outlives the call that filled
/// it, so it cannot hold one of those as-is — copying the struct would copy the span POINTERS, and a
/// replay a minute later would read freed memory. Every view therefore has an owned twin here
/// (`VertexSpirv` / `FragmentSpirv` / `ComputeSpirv` / `VertexBindings` / `VertexAttributes` /
/// `ExtraColorFormats` / `DebugName`), and `MakeGraphicsDesc` / `MakeComputeDesc` re-attach them.
///
/// @warning `Make*Desc()` returns a descriptor that BORROWS this record's storage. It is valid for the
///          duration of the creation call it feeds and must never be stored.
struct FPipelinePrewarmRecord
{
	/// @brief Identity of the state (`Make*PipelineStateKey` of the descriptor that registered it).
	FPSOKey Key = 0;

	/// @brief `true` for a compute pipeline, `false` for a graphics one.
	bool bCompute = false;

	/// @brief The NORMALIZED Set 0 counts the key was computed with (the creation path clamps the same way).
	FRHIPipelineBindingCounts Counts{};

	std::uint32_t PushConstantBytes = 0;
	bool          bUseBindlessSet1  = false;

	// ── Graphics-only state (ignored for a compute record) ────────────────────────────────
	std::vector<std::uint32_t>       VertexSpirv;
	std::vector<std::uint32_t>       FragmentSpirv;
	std::vector<FRHIVertexBinding>   VertexBindings;
	std::vector<FRHIVertexAttribute> VertexAttributes;
	std::vector<ERHIFormat>          ExtraColorFormats;

	ERHIFormat        ColorFormat       = ERHIFormat::Unknown;
	ERHIFormat        DepthFormat       = ERHIFormat::Unknown;
	ERHIBlendModeType BlendMode         = ERHIBlendModeType::Opaque;
	bool              bAlphaBlend       = false;
	bool              bDepthTest        = true;
	bool              bDepthWrite       = true;
	ERHICompareOp     DepthCompareOp    = ERHICompareOp::Greater;
	ERHICullMode      CullMode          = ERHICullMode::Back;
	ERHIFrontFace     FrontFace         = ERHIFrontFace::CounterClockwise;
	bool              bDepthBias        = false;
	float             DepthBiasConstant = 0.0f;
	float             DepthBiasSlope    = 0.0f;

	// ── Compute-only state (ignored for a graphics record) ────────────────────────────────
	std::vector<std::uint32_t> ComputeSpirv;

	/// @brief Diagnostic name copied from the registration (`DebugName` never enters the key).
	std::string DebugName;

	/// @brief Rebuilds a graphics descriptor whose spans point at THIS record.
	[[nodiscard]] FRHIGraphicsPipelineDesc MakeGraphicsDesc() const;

	/// @brief Rebuilds a compute descriptor whose span points at THIS record.
	[[nodiscard]] FRHIComputePipelineDesc MakeComputeDesc() const;
};

/// @brief Turns one catalogued record into a real pipeline; `true` when the creation path accepted it.
///
/// A plain function pointer + context instead of `std::function` on purpose: the catalog stays a POD-ish
/// value type with no allocator in its signature, and the one caller
/// (`FVulkanResourceManager::RunPipelinePrewarmBatch`) passes `this`.
using FPipelinePrewarmBuildFn = bool (*)(void* Context, const FPipelinePrewarmRecord& Record);

/// @brief The replay catalog + demand queue + progress counters.
///
/// Lifecycle (each step is one `IRHI` call, all on the RHI thread):
///
///   Register*  ──> Catalog[key] = owned descriptor
///   Enable     ──> Demand = (container key set − keys an earlier arming already built), sorted, deduped
///   RunBatch   ──> up to BatchSize demanded keys: build / skip / fail, counted
///   Disable    ──> stops draining, keeps everything readable
///   Reset      ──> drops the catalog and the "already built" set (the `VkPipelineCache` keeps the work)
class FPipelinePrewarmQueue
{
public:
	// ── Catalog ───────────────────────────────────────────────────────────────────────────

	/// @brief Catalogues one graphics state; `true` when it is in the catalog afterwards.
	///
	/// The key and the stored Set 0 counts both come from the SAME public helpers the recorder uses
	/// (`ResolvePipelineBindingCounts` + `MakeGraphicsPipelineStateKey`), so a registered descriptor and a
	/// recorded key meet iff they describe one GPU state — never because two code paths agreed to agree.
	[[nodiscard]] bool RegisterGraphics(const FRHIGraphicsPipelineDesc& Desc);

	/// @brief Catalogues one compute state; `true` when it is in the catalog afterwards.
	[[nodiscard]] bool RegisterCompute(const FRHIComputePipelineDesc& Desc);

	[[nodiscard]] std::size_t CatalogCount() const noexcept { return Catalog.size(); }

	// ── Arming ────────────────────────────────────────────────────────────────────────────

	/// @brief Arms the pass over `DemandKeys`; returns the number of keys this arming will process.
	///
	/// The demand is filtered by `BuiltKeys` (so a re-arm retries only what is still missing), sorted and
	/// de-duplicated — the same determinism rule the persisted key section follows.
	/// @param BatchSizeIn `0` = `KPipelinePrewarmDefaultBatchSize`, otherwise clamped to
	///        `[1, KPipelinePrewarmMaxBatchSize]`.
	std::uint32_t Enable(std::uint32_t BatchSizeIn, std::span<const FPSOKey> DemandKeys);

	void Disable() noexcept;
	void Reset();

	[[nodiscard]] bool IsEnabled() const noexcept { return bEnabled; }

	// ── Draining ──────────────────────────────────────────────────────────────────────────

	/// @brief Processes up to `BatchSize` demanded keys; returns how many pipelines were BUILT.
	///
	/// `Build` is the ONE creation path (see `FPipelinePrewarmBuildFn`); a `false` return is counted as a
	/// failure and the reason has already been logged by that path. A demanded key that is not in the
	/// catalog is counted as SKIPPED and logged here, because nothing downstream ever learns about it.
	/// @param Build Never null in practice; a null callback disarms nothing and yields `0`.
	std::uint32_t RunBatch(FPipelinePrewarmBuildFn Build, void* Context);

	// ── Reporting ─────────────────────────────────────────────────────────────────────────

	void GetStats(FRHIPipelinePrewarmStats& OutStats) const;

	/// @brief Skipped + failed keys of the current arming, ascending and de-duplicated.
	[[nodiscard]] std::vector<FPSOKey> CollectMissedKeys() const;

private:
	/// @brief `Catalog[key]`, created from `Desc` with every view copied into owned storage.
	void FillRecord(FPipelinePrewarmRecord& Record, const FRHIGraphicsPipelineDesc& Desc) const;
	void FillRecord(FPipelinePrewarmRecord& Record, const FRHIComputePipelineDesc& Desc) const;

	/// @brief The arming's demand, ascending and unique.
	std::vector<FPSOKey> Demand;

	/// @brief Catalog keyed by `FPSOKey` (a node-based map: a record's address is stable across inserts,
	/// which is what lets a batch build from a reference into it while the caller may still be registering).
	std::unordered_map<FPSOKey, FPipelinePrewarmRecord> Catalog;

	/// @brief Keys an earlier arming BUILT. Survives `Disable`, dropped by `Reset`.
	std::unordered_set<FPSOKey> BuiltKeys;

	/// @brief Keys this arming could not build (skipped: uncatalogued; failed: creation refused).
	std::vector<FPSOKey> MissedKeys;

	std::size_t   NextIndex = 0;
	std::uint32_t BatchSize = KPipelinePrewarmDefaultBatchSize;

	bool          bEnabled     = false;
	std::uint32_t BuiltCount   = 0;
	std::uint32_t FailedCount  = 0;
	std::uint32_t SkippedCount = 0;
	std::uint32_t BatchCount   = 0;
};

} // namespace Maho::RHI