/// @file
/// @brief F5r: implementation of the replay catalog / demand queue / batched drain. No Vulkan call in
///        this translation unit on purpose — the pipeline creation it drives lives in the resource
///        manager (the ONE creation path), reached through `FPipelinePrewarmBuildFn`.

#include "VulkanPipelinePrewarm.h"

#include <Log/ILog.h>

#include <algorithm>
#include <utility>

namespace Maho::RHI
{

namespace
{

/// @brief Log category shared by every prewarm line (one grep answers "what did replay do?").
constexpr const char* KPrewarmLogCategory = "RHI.Prewarm";

/// @brief Copies a span into the owned container the catalog keeps.
///
/// Guarded on `empty()` on purpose: an empty span's `begin()` / `end()` may be null pointers, and handing
/// that pair to a container's range `assign` is the kind of "works on every implementation but is UB in
/// the standard" shortcut that a debug-iterator build is entitled to reject. An empty view simply leaves
/// the destination empty.
template <typename TElement>
void CopyView(std::vector<TElement>& Destination, std::span<const TElement> Source)
{
	if (Source.empty())
	{
		return;
	}
	Destination.assign(Source.begin(), Source.end());
}

} // namespace

// ── Descriptor rebuild (the owned record -> the borrowed public descriptor) ─────────────────

FRHIGraphicsPipelineDesc FPipelinePrewarmRecord::MakeGraphicsDesc() const
{
	FRHIGraphicsPipelineDesc Desc{};

	// The six views are re-attached from THIS record's owned storage. Copying the original descriptor
	// wholesale is exactly what the catalog cannot do (its spans address caller storage), which is why the
	// record keeps an owned twin of every one of them.
	Desc.VertexSpirv       = std::span<const std::uint32_t>(VertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(FragmentSpirv);
	Desc.VertexBindings    = std::span<const FRHIVertexBinding>(VertexBindings);
	Desc.VertexAttributes  = std::span<const FRHIVertexAttribute>(VertexAttributes);
	Desc.ExtraColorFormats = std::span<const ERHIFormat>(ExtraColorFormats);
	Desc.DebugName         = DebugName;

	Desc.ColorFormat               = ColorFormat;
	Desc.DepthFormat               = DepthFormat;
	Desc.PushConstantBytes         = PushConstantBytes;
	Desc.UniformBindingCount       = Counts.Uniform;
	Desc.SampledTextureBindingCount = Counts.SampledTexture;
	Desc.StorageBufferBindingCount = Counts.StorageBuffer;
	Desc.StorageImageBindingCount  = Counts.StorageImage;
	Desc.BlendMode                 = BlendMode;
	Desc.bAlphaBlend               = bAlphaBlend;
	Desc.bDepthTest                = bDepthTest;
	Desc.bDepthWrite               = bDepthWrite;
	Desc.DepthCompareOp            = DepthCompareOp;
	Desc.CullMode                  = CullMode;
	Desc.FrontFace                 = FrontFace;
	Desc.bDepthBias                = bDepthBias;
	Desc.DepthBiasConstant         = DepthBiasConstant;
	Desc.DepthBiasSlope            = DepthBiasSlope;
	Desc.bUseBindlessSet1          = bUseBindlessSet1;
	return Desc;
}

FRHIComputePipelineDesc FPipelinePrewarmRecord::MakeComputeDesc() const
{
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = std::span<const std::uint32_t>(ComputeSpirv);
	Desc.PushConstantBytes         = PushConstantBytes;
	Desc.UniformBindingCount       = Counts.Uniform;
	Desc.SampledTextureBindingCount = Counts.SampledTexture;
	Desc.StorageBufferBindingCount = Counts.StorageBuffer;
	Desc.StorageImageBindingCount  = Counts.StorageImage;
	Desc.bUseBindlessSet1          = bUseBindlessSet1;
	Desc.DebugName                 = DebugName;
	return Desc;
}

// ── Catalog ───────────────────────────────────────────────────────────────────────────────

void FPipelinePrewarmQueue::FillRecord(FPipelinePrewarmRecord& Record,
	const FRHIGraphicsPipelineDesc& Desc) const
{
	Record.bCompute          = false;
	Record.Counts            = ResolvePipelineBindingCounts(Desc);
	Record.PushConstantBytes = Desc.PushConstantBytes;
	Record.bUseBindlessSet1  = Desc.bUseBindlessSet1;

	CopyView(Record.VertexSpirv, Desc.VertexSpirv);
	CopyView(Record.FragmentSpirv, Desc.FragmentSpirv);
	CopyView(Record.VertexBindings, Desc.VertexBindings);
	CopyView(Record.VertexAttributes, Desc.VertexAttributes);
	CopyView(Record.ExtraColorFormats, Desc.ExtraColorFormats);
	if (!Desc.DebugName.empty())
	{
		Record.DebugName.assign(Desc.DebugName.data(), Desc.DebugName.size());
	}

	Record.ColorFormat       = Desc.ColorFormat;
	Record.DepthFormat       = Desc.DepthFormat;
	Record.BlendMode         = Desc.BlendMode;
	Record.bAlphaBlend       = Desc.bAlphaBlend;
	Record.bDepthTest        = Desc.bDepthTest;
	Record.bDepthWrite       = Desc.bDepthWrite;
	Record.DepthCompareOp    = Desc.DepthCompareOp;
	Record.CullMode          = Desc.CullMode;
	Record.FrontFace         = Desc.FrontFace;
	Record.bDepthBias        = Desc.bDepthBias;
	Record.DepthBiasConstant = Desc.DepthBiasConstant;
	Record.DepthBiasSlope    = Desc.DepthBiasSlope;
}

void FPipelinePrewarmQueue::FillRecord(FPipelinePrewarmRecord& Record,
	const FRHIComputePipelineDesc& Desc) const
{
	Record.bCompute          = true;
	Record.Counts            = ResolvePipelineBindingCounts(Desc);
	Record.PushConstantBytes = Desc.PushConstantBytes;
	Record.bUseBindlessSet1  = Desc.bUseBindlessSet1;
	CopyView(Record.ComputeSpirv, Desc.ComputeSpirv);
	if (!Desc.DebugName.empty())
	{
		Record.DebugName.assign(Desc.DebugName.data(), Desc.DebugName.size());
	}
}

bool FPipelinePrewarmQueue::RegisterGraphics(const FRHIGraphicsPipelineDesc& Desc)
{
	// The one precondition that makes a record UNBUILDABLE by construction: no vertex stage. It is not
	// duplicated validation of the creation path's full contract — that path stays the single authority
	// for state legality and logs its own reason, which is what `FailedCount` reports. This check exists
	// because a record with no vertex module can never be built, so cataloguing it would turn a caller's
	// mistake into permanent prewarm "failures".
	if (Desc.VertexSpirv.empty())
	{
		MAHO_LOG_ERROR(KPrewarmLogCategory,
			"refused a graphics prewarm record with no vertex shader ('{}')", Desc.DebugName);
		return false;
	}

	const FPSOKey Key = MakeGraphicsPipelineStateKey(Desc);
	if (Catalog.find(Key) != Catalog.end())
	{
		// Idempotent: one GPU state, one record. Keeping the FIRST registration also keeps the key set
		// independent of registration order, which is what the "byte-identical" property leans on.
		return true;
	}

	FPipelinePrewarmRecord Record;
	Record.Key = Key;
	FillRecord(Record, Desc);
	Catalog.emplace(Key, std::move(Record));
	return true;
}

bool FPipelinePrewarmQueue::RegisterCompute(const FRHIComputePipelineDesc& Desc)
{
	if (Desc.ComputeSpirv.empty())
	{
		MAHO_LOG_ERROR(KPrewarmLogCategory,
			"refused a compute prewarm record with no compute shader ('{}')", Desc.DebugName);
		return false;
	}

	const FPSOKey Key = MakeComputePipelineStateKey(Desc);
	if (Catalog.find(Key) != Catalog.end())
	{
		return true;
	}

	FPipelinePrewarmRecord Record;
	Record.Key = Key;
	FillRecord(Record, Desc);
	Catalog.emplace(Key, std::move(Record));
	return true;
}

// ── Arming / disarming ────────────────────────────────────────────────────────────────────

std::uint32_t FPipelinePrewarmQueue::Enable(std::uint32_t BatchSizeIn,
	std::span<const FPSOKey> DemandKeys)
{
	// Clamp, never refuse: a caller that asks for 0 gets the documented default, and one that asks for a
	// million gets the ceiling. Both are logged in the arming line below, so a wrong number is visible.
	if (BatchSizeIn == 0)
	{
		BatchSize = KPipelinePrewarmDefaultBatchSize;
	}
	else
	{
		BatchSize = (BatchSizeIn < KPipelinePrewarmMaxBatchSize) ? BatchSizeIn
			: KPipelinePrewarmMaxBatchSize;
	}

	// Reset the cursor BEFORE the queue is rebuilt: `GetStats` subtracts it from the demand size, and it
	// must never be able to observe a stale position pointing past a smaller queue.
	NextIndex = 0;

	Demand.clear();
	Demand.reserve(DemandKeys.size());
	for (const FPSOKey Key : DemandKeys)
	{
		if (BuiltKeys.find(Key) != BuiltKeys.end())
		{
			// An earlier arming already warmed this one: re-arming must retry what is MISSING, not redo
			// what succeeded (a driver cache hit is cheap but not free, and the progress counters would
			// stop meaning "how far through the set am I").
			continue;
		}
		Demand.push_back(Key);
	}

	// Same determinism rule the persisted key section follows: a prewarm pass must not depend on the
	// iteration order of whatever container the demand came from.
	std::sort(Demand.begin(), Demand.end());
	Demand.erase(std::unique(Demand.begin(), Demand.end()), Demand.end());

	bEnabled     = true;
	BuiltCount   = 0;
	FailedCount  = 0;
	SkippedCount = 0;
	BatchCount   = 0;
	MissedKeys.clear();

	if (Demand.empty())
	{
		MAHO_LOG_WARN(KPrewarmLogCategory,
			"prewarm armed with an EMPTY demand ({} catalogued record(s)): the container carries no key "
			"this pass still has to build",
			Catalog.size());
	}
	else
	{
		MAHO_LOG_INFO(KPrewarmLogCategory,
			"prewarm armed: {} key(s) to process, {} catalogued record(s), batch size {}",
			Demand.size(), Catalog.size(), BatchSize);
	}
	return static_cast<std::uint32_t>(Demand.size());
}

void FPipelinePrewarmQueue::Disable() noexcept
{
	bEnabled = false;
}

void FPipelinePrewarmQueue::Reset()
{
	bEnabled = false;
	Catalog.clear();
	BuiltKeys.clear();
	Demand.clear();
	Demand.shrink_to_fit();
	MissedKeys.clear();
	MissedKeys.shrink_to_fit();
	NextIndex    = 0;
	BatchSize    = KPipelinePrewarmDefaultBatchSize;
	BuiltCount   = 0;
	FailedCount  = 0;
	SkippedCount = 0;
	BatchCount   = 0;
}

// ── Draining ─────────────────────────────────────────────────────────────────────────────

std::uint32_t FPipelinePrewarmQueue::RunBatch(FPipelinePrewarmBuildFn Build, void* Context)
{
	// The whole cost of a disabled pass: one bool test, and it comes FIRST — a process that never asks
	// for a prewarm pays nothing beyond `IsEnabled()` on the (never called) IRHI entry point.
	if (!bEnabled || Build == nullptr || NextIndex >= Demand.size())
	{
		return 0;
	}

	std::uint32_t ProcessedThisBatch = 0;
	std::uint32_t BuiltThisBatch     = 0;
	std::uint32_t SkippedThisBatch   = 0;
	std::uint32_t FailedThisBatch    = 0;

	while (ProcessedThisBatch < BatchSize && NextIndex < Demand.size())
	{
		const FPSOKey Key = Demand[NextIndex];
		++NextIndex;
		++ProcessedThisBatch;

		const auto It = Catalog.find(Key);
		if (It == Catalog.end())
		{
			// "This recorded key names a shader/state this build never registered." It is a real result,
			// not a no-op: counted, named in the log (up to a cap, so a 3000-key set cannot flood it) and
			// listed by `GetPipelinePrewarmMissedKeys`.
			++SkippedCount;
			++SkippedThisBatch;
			MissedKeys.push_back(Key);
			if (SkippedCount <= KPipelinePrewarmMaxLoggedMisses)
			{
				MAHO_LOG_WARN(KPrewarmLogCategory,
					"skipped key {:#018x}: no catalogued descriptor for it (the shader/state it names was "
					"never registered in this build or level)",
					Key);
			}
			continue;
		}

		if (!Build(Context, It->second))
		{
			// The creation path (or the key re-check in `BuildPrewarmPipeline`) already logged WHY; this
			// side only counts and lists, so one failure produces one line, not two.
			++FailedCount;
			++FailedThisBatch;
			MissedKeys.push_back(Key);
			continue;
		}

		++BuiltCount;
		++BuiltThisBatch;
		(void)BuiltKeys.insert(Key);
	}

	++BatchCount;

	if (SkippedThisBatch > KPipelinePrewarmMaxLoggedMisses)
	{
		MAHO_LOG_WARN(KPrewarmLogCategory,
			"batch {}: {} further skipped key(s) not named individually ({} skipped in total so far)",
			BatchCount, SkippedThisBatch - KPipelinePrewarmMaxLoggedMisses, SkippedCount);
	}

	MAHO_LOG_INFO(KPrewarmLogCategory,
		"batch {}: {} key(s) processed ({} built, {} skipped, {} failed); {} of {} done",
		BatchCount, ProcessedThisBatch, BuiltThisBatch, SkippedThisBatch, FailedThisBatch,
		Demand.size() - NextIndex, Demand.size());

	return BuiltThisBatch;
}

// ── Reporting ────────────────────────────────────────────────────────────────────────────

void FPipelinePrewarmQueue::GetStats(FRHIPipelinePrewarmStats& OutStats) const
{
	OutStats = FRHIPipelinePrewarmStats{};
	OutStats.bEnabled             = bEnabled;
	OutStats.BatchSize            = bEnabled ? BatchSize : 0u;
	OutStats.CatalogRecordCount   = static_cast<std::uint32_t>(Catalog.size());
	OutStats.DemandKeyCount       = static_cast<std::uint32_t>(Demand.size());
	OutStats.BuiltCount           = BuiltCount;
	OutStats.FailedCount          = FailedCount;
	OutStats.SkippedCount         = SkippedCount;
	OutStats.ProcessedKeyCount    = BuiltCount + FailedCount + SkippedCount;
	OutStats.RemainingKeyCount    = static_cast<std::uint32_t>(Demand.size() - NextIndex);
	OutStats.BatchCount           = BatchCount;

	// `bComplete` is DERIVED from the queue position, never stored: an empty demand is complete at once,
	// and a pass that was never armed over a non-empty demand must not report "complete" by accident.
	OutStats.bComplete = (NextIndex >= Demand.size());
}

std::vector<FPSOKey> FPipelinePrewarmQueue::CollectMissedKeys() const
{
	std::vector<FPSOKey> Keys = MissedKeys;
	std::sort(Keys.begin(), Keys.end());
	Keys.erase(std::unique(Keys.begin(), Keys.end()), Keys.end());
	return Keys;
}

} // namespace Maho::RHI