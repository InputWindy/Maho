/// @file
/// @brief The CLUSTER BATCH bidirectional queue (HW / SW raster split) of the virtual-geometry path
///        (Wave 2B / W2B.4, closing M22 / M23), as the pure-CPU twin of `GPUDriven.ClusterBatch`.
///
/// THE PROBLEM THIS SOLVES
///   The cull used to classify a visible cluster as HW or SW and then write it into TWO separate windows of
///   the command buffer, each sized up-front. Two consequences:
///     * a frame whose far field is all micro-triangles (a forest / a city block seen from 2 km) fills the SW
///       window and OVERFLOWS while the HW window sits half empty -- the geometry is silently dropped even
///       though the frame has spare capacity;
///     * the opposite frame (a close-up of a mountain) wastes the SW window entirely.
///   UE's answer (`NaniteClusterCulling.usf:628-658`) is ONE buffer with TWO growing ends: the SW clusters are
///   appended from the LOW address (`VisibleClusters[ClusterOffsetSW]`) and the HW clusters from the HIGH
///   address (`VisibleClusters[(MaxVisibleClusters - 1) - ClusterOffsetHW]`). One allocation serves both
///   classes, so the split adapts to the frame for free -- the memory is whatever the frame needs, not a
///   guess made at resource-creation time.
///
/// THE COLLISION, AND WHY IT IS A *COUNTED* EVENT
///   Two ends growing toward each other can meet in the middle. UE detects it AFTER the fact, in a 1-thread
///   pass (`NaniteClusterCulling.usf:932-945`, `CalculateSafeRasterizerArgs`): if
///   `TotalSW + TotalHW > MaxVisibleClusters`, the OVERLAPPING middle range is TRIMMED from both ends
///   (`MaxClustersSW = max(Max - OffsetSW - TotalHW, 0)`, symmetrically for HW) and the trimmed counts are what
///   the rasteriser is dispatched with. Nothing is silently overwritten: a slot is only ever written when its
///   index is inside `[0, Capacity)`, and the trim happens before any draw reads the list.
///
///   This header mirrors BOTH halves: `AddToClusterBatch` (the push, with the in-range guard) and
///   `CalculateClusterBatchArgs` (the post-pass trim), so a regression can drive the collision on purpose and
///   observe that it is trimmed instead of corrupting a neighbour.
///
/// PORTED FROM UE 5.6 (read-only; never modified)
///   - `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:628-658` (`EmitVisibleCluster`).
///   - `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:908-950` (`CalculateSafeRasterizerArgs`).
#pragma once

// `UnpackVisBuffer64Depth` / `PackVisBuffer64`: the depth-extraction half below decodes the SAME 64-bit record
// the software rasteriser writes, so the two halves can never disagree about where the depth lives.
#include <GPUDriven/SwRaster.h>

#include <algorithm>
#include <cstdint>
#include <span>

namespace Maho
{

// ── The one buffer: a header, then the slots ─────────────────────────────────────────────────────
//
//   words[0 .. 7]                 the header (atomic cursors + the drained counters)
//   words[8 .. 8 + Capacity - 1]  the slots (`Capacity` cluster indices)
//
// The header is 8 words (32 B) on purpose: 32 B is a `minStorageBufferOffsetAlignment`, so a consumer can
// bind the SLOT region at `byte 32` as its own storage buffer when it wants a zero-based view.

/// @brief `words[0]`: the number of SW clusters pushed from the LOW address (atomic).
inline constexpr std::uint32_t KGPUDrivenClusterBatchSwWord = 0u;

/// @brief `words[1]`: the number of HW clusters pushed from the HIGH address (atomic).
inline constexpr std::uint32_t KGPUDrivenClusterBatchHwWord = 1u;

/// @brief `words[2]`: pushes refused because the queue was already full (atomic).
inline constexpr std::uint32_t KGPUDrivenClusterBatchOverflowWord = 2u;

/// @brief `words[3]`: slot writes refused because the index left `[0, Capacity)` (atomic).
inline constexpr std::uint32_t KGPUDrivenClusterBatchOutOfRangeWord = 3u;

/// @brief `words[4]`: clusters the trim removed (written by `CalculateClusterBatchArgs`).
inline constexpr std::uint32_t KGPUDrivenClusterBatchTrimmedWord = 4u;

/// @brief `words[5]`: `1` when the trim ran this frame (the "the queue collided" flag).
inline constexpr std::uint32_t KGPUDrivenClusterBatchCollisionWord = 5u;

/// @brief `words[6]`: the SW count the rasteriser was dispatched with (post-trim).
inline constexpr std::uint32_t KGPUDrivenClusterBatchSafeSwWord = 6u;

/// @brief `words[7]`: the HW count the rasteriser was dispatched with (post-trim).
inline constexpr std::uint32_t KGPUDrivenClusterBatchSafeHwWord = 7u;

/// @brief How many `uint32` words the header occupies (the slot region starts right after it).
inline constexpr std::uint32_t KGPUDrivenClusterBatchHeaderWords = 8u;

/// @brief The largest queue a caller may publish (`2^20` slots == 4 MiB of `uint32`).
inline constexpr std::uint32_t KGPUDrivenClusterBatchMaxCapacity = 1u << 20;

/// @brief How many `uint32` words a batch of `Capacity` slots needs (header included).
[[nodiscard]] constexpr std::uint32_t ClusterBatchWordCount(std::uint32_t Capacity) noexcept
{
	return KGPUDrivenClusterBatchHeaderWords
		+ ((Capacity > 0u) ? ((std::min)(Capacity, KGPUDrivenClusterBatchMaxCapacity)) : 0u);
}

/// @brief The slot index a push writes: SW ascends from `0`, HW descends from `Capacity - 1`.
///
/// This is the whole "bidirectional" mechanism, expressed as one `constexpr` function so the CPU twin, the
/// kernel and a test all derive the index from the SAME expression (a test that re-implemented the flip would
/// agree with itself, not with the shader).
[[nodiscard]] constexpr std::int64_t ClusterBatchSlotIndex(std::uint32_t Capacity, bool bSoftware,
	std::uint32_t LocalIndex) noexcept
{
	if (bSoftware)
	{
		return static_cast<std::int64_t>(LocalIndex);
	}
	return static_cast<std::int64_t>(Capacity) - 1 - static_cast<std::int64_t>(LocalIndex);
}

/// @brief The outcome of one push (the CPU twin's return value; the kernel has no return channel).
enum class EGPUDrivenClusterBatchPushType : std::uint32_t
{
	/// @brief The push wrote its slot.
	Accepted = 0u,

	/// @brief The queue was full: nothing was written (and the overflow counter was bumped).
	Overflow = 1u,

	/// @brief The computed index left `[0, Capacity)`: nothing was written.
	OutOfRange = 2u,
};

/// @brief Appends one cluster to the bidirectional batch (the CPU twin of `AddToClusterBatch`).
///
/// @param BatchWords  The live batch: `ClusterBatchWordCount(Capacity)` words (header first).
/// @param Capacity    The slot capacity.
/// @param ClusterIndex The visible cluster index to append.
/// @param bSoftware   `true` appends from the LOW end (SW raster), `false` from the HIGH end (HW raster).
/// @param OutSlot     Receives the slot index when the push is `Accepted`.
///
/// The two cursors are independent (exactly like UE's `VisibleClustersArgsSWHW[0]` / `[HWCounterIndex]`), so
/// a push never has to read the other class's counter -- that is why the kernel can do it with ONE atomic.
[[nodiscard]] inline EGPUDrivenClusterBatchPushType AddToClusterBatch(std::span<std::uint32_t> BatchWords,
	std::uint32_t Capacity, std::uint32_t ClusterIndex, bool bSoftware, std::uint32_t& OutSlot) noexcept
{
	OutSlot = 0u;
	if (Capacity == 0u || BatchWords.size() < ClusterBatchWordCount(Capacity))
	{
		return EGPUDrivenClusterBatchPushType::OutOfRange;
	}
	const std::uint32_t CursorWord = bSoftware ? KGPUDrivenClusterBatchSwWord : KGPUDrivenClusterBatchHwWord;
	const std::uint32_t LocalIndex = BatchWords[CursorWord];
	// The cursor is bumped FIRST, exactly like the `atomicAdd` the kernel performs: a push that cannot fit is
	// still COUNTED (that is what `Overflow` means), so a saturated frame reports itself instead of looping.
	BatchWords[CursorWord] = LocalIndex + 1u;

	if (LocalIndex >= Capacity)
	{
		++BatchWords[KGPUDrivenClusterBatchOverflowWord];
		return EGPUDrivenClusterBatchPushType::Overflow;
	}
	const std::int64_t Slot = ClusterBatchSlotIndex(Capacity, bSoftware, LocalIndex);
	if (Slot < 0 || Slot >= static_cast<std::int64_t>(Capacity))
	{
		++BatchWords[KGPUDrivenClusterBatchOutOfRangeWord];
		return EGPUDrivenClusterBatchPushType::OutOfRange;
	}
	BatchWords[KGPUDrivenClusterBatchHeaderWords + static_cast<std::size_t>(Slot)] = ClusterIndex;
	OutSlot = static_cast<std::uint32_t>(Slot);
	return EGPUDrivenClusterBatchPushType::Accepted;
}

/// @brief The two dispatch counts a batch produces after the collision trim.
struct FGPUDrivenClusterBatchArgs
{
	/// @brief The SW clusters the SW rasteriser may draw (post-trim).
	std::uint32_t SwCount = 0u;

	/// @brief The HW clusters the HW rasteriser may draw (post-trim).
	std::uint32_t HwCount = 0u;

	/// @brief How many clusters the trim removed (`0` = the queue never collided).
	std::uint32_t TrimmedCount = 0u;

	/// @brief `true` when the two ends met in the middle and the overlap was trimmed.
	bool bCollision = false;

	[[nodiscard]] std::uint32_t GetTotalCount() const noexcept { return SwCount + HwCount; }
};

/// @brief The post-pass trim (`NaniteClusterCulling.usf:932-950`, `CalculateSafeRasterizerArgs`).
///
/// The two ends can meet when `SwPushed + HwPushed > Capacity`. The OVERLAPPING middle range is removed from
/// BOTH sides, symmetrically, so the surviving ranges are exactly the slots `[0, SwCount)` and
/// `[Capacity - HwCount, Capacity)` and can never share a slot.
///
/// @param Capacity  The slot capacity.
/// @param SwPushed  The SW cursor (how many SW clusters were pushed).
/// @param HwPushed  The HW cursor (how many HW clusters were pushed).
[[nodiscard]] inline FGPUDrivenClusterBatchArgs CalculateClusterBatchArgs(std::uint32_t Capacity,
	std::uint32_t SwPushed, std::uint32_t HwPushed) noexcept
{
	FGPUDrivenClusterBatchArgs Args{};
	Args.SwCount = SwPushed;
	Args.HwCount = HwPushed;
	const std::uint64_t Total = static_cast<std::uint64_t>(SwPushed) + static_cast<std::uint64_t>(HwPushed);
	if (Total <= static_cast<std::uint64_t>(Capacity))
	{
		return Args;
	}

	// The exact UE expressions, in signed arithmetic: `max(Capacity - OffsetSW - TotalHW, 0)`.
	const std::int64_t CapacitySigned = static_cast<std::int64_t>(Capacity);
	const std::int64_t TotalSw        = static_cast<std::int64_t>(SwPushed);
	const std::int64_t TotalHw        = static_cast<std::int64_t>(HwPushed);
	const std::int64_t MaxSw = (std::max)(CapacitySigned - TotalHw, static_cast<std::int64_t>(0));
	const std::int64_t MaxHw = (std::max)(CapacitySigned - TotalSw, static_cast<std::int64_t>(0));
	const std::int64_t SafeSw = (std::min)(TotalSw, MaxSw);
	const std::int64_t SafeHw = (std::min)(TotalHw, MaxHw);

	Args.SwCount      = static_cast<std::uint32_t>((std::max)(SafeSw, static_cast<std::int64_t>(0)));
	Args.HwCount      = static_cast<std::uint32_t>((std::max)(SafeHw, static_cast<std::int64_t>(0)));
	Args.bCollision   = true;
	Args.TrimmedCount = static_cast<std::uint32_t>(Total - static_cast<std::uint64_t>(Args.SwCount)
		- static_cast<std::uint64_t>(Args.HwCount));
	return Args;
}

/// @brief Writes the trim result into the batch header (the observable a frame-boundary drain reads).
inline void StoreClusterBatchArgs(std::span<std::uint32_t> BatchWords,
	const FGPUDrivenClusterBatchArgs& Args) noexcept
{
	if (BatchWords.size() <= KGPUDrivenClusterBatchSafeHwWord)
	{
		return;
	}
	BatchWords[KGPUDrivenClusterBatchTrimmedWord]   = Args.TrimmedCount;
	BatchWords[KGPUDrivenClusterBatchCollisionWord] = Args.bCollision ? 1u : 0u;
	BatchWords[KGPUDrivenClusterBatchSafeSwWord]    = Args.SwCount;
	BatchWords[KGPUDrivenClusterBatchSafeHwWord]    = Args.HwCount;
}

/// @brief `true` when the SURVIVING slot ranges cannot share a slot (the property the trim guarantees).
[[nodiscard]] inline bool ClusterBatchRangesAreDisjoint(std::uint32_t Capacity, std::uint32_t SwCount,
	std::uint32_t HwCount) noexcept
{
	if (SwCount > Capacity || HwCount > Capacity)
	{
		return false;
	}
	return static_cast<std::uint64_t>(SwCount) + static_cast<std::uint64_t>(HwCount)
		<= static_cast<std::uint64_t>(Capacity);
}

/// @brief One visible cluster handed to the batch kernel (16 B: one `uvec4` in `std430`).
///
/// The floats travel as their BIT PATTERNS (`floatBitsToUint` on the device), so the split decision the kernel
/// makes is the same comparison the CPU twin makes: an index-as-float would lose precision past 2^24 and a
/// re-encoded float would not be the caller's value.
struct alignas(16) FGPUDrivenClusterBatchProbeRecord
{
	/// @brief The cluster index the batch stores in its slot.
	std::uint32_t ClusterIndex = 0u;

	/// @brief The cluster's projected screen AREA in pixels (diagnostics / a secondary sort key).
	float ScreenArea = 0.0f;

	/// @brief The cluster's projected longest EDGE in pixels: what the HW/SW split compares.
	float EdgeLength = 0.0f;

	/// @brief Reserved (keeps the record `uvec4`-shaped).
	std::uint32_t Reserved = 0u;
};

static_assert(sizeof(FGPUDrivenClusterBatchProbeRecord) == 16u,
	"the probe's cluster record must stay 16 B: the kernel reads it as `uvec4 uClusters[]`");

/// @brief What a batch really did this frame (each field a counter, never a re-derivation).
struct FGPUDrivenClusterBatchStats
{
	/// @brief The slot capacity the queue was published with.
	std::uint32_t Capacity = 0u;

	/// @brief SW clusters pushed (the low-address cursor).
	std::uint32_t SwPushed = 0u;

	/// @brief HW clusters pushed (the high-address cursor).
	std::uint32_t HwPushed = 0u;

	/// @brief The SW count the rasteriser is dispatched with (post-trim).
	std::uint32_t SwDispatched = 0u;

	/// @brief The HW count the rasteriser is dispatched with (post-trim).
	std::uint32_t HwDispatched = 0u;

	/// @brief Pushes the queue refused because it was full.
	std::uint32_t OverflowCount = 0u;

	/// @brief Slot writes the range guard refused.
	std::uint32_t OutOfRangeCount = 0u;

	/// @brief Clusters the collision trim removed (`0` on every healthy frame).
	std::uint32_t TrimmedCount = 0u;

	/// @brief `true` when the two ends met and the overlap was trimmed.
	bool bCollision = false;

	/// @brief `true` when the batch really recorded a pass this frame (never a switch value).
	bool bActive = false;
};

// ── The optional SW depth extraction (VisBuffer64 -> depth target) ───────────────────────────────
//
// The software rasteriser's nearest fragment lives in ONE 64-bit record per pixel (`PackVisBuffer64`), while
// every later pass (the HZB, the volumetric fog, a translucent pass) tests against a DEPTH TEXTURE. The module
// bridges them with a graphics pass (`GPUDriven.EmitDepthTargets`) because only a fragment stage can perform
// a real depth test. The probe path below is the deterministic EXTRACTION half of that bridge: it copies the
// packed depth of every non-empty record into an `R32_SFloat` target, which is what a compute-only caller (a
// bake, a headless capture) needs, and it is what the acceptance run diff-compares against the CPU twin.

/// @brief The CPU twin of `GPUDriven.ClusterBatch`'s depth-extraction branch.
///
/// @param VisBuffer64 The packed records (`0` = no geometry).
/// @param OutDepth    `Pixels` floats (`0` where no record exists).
/// @return How many pixels received a depth (the observable: it must equal the record count).
[[nodiscard]] inline std::uint32_t ExtractSwDepth(std::span<const std::uint64_t> VisBuffer64,
	std::span<float> OutDepth) noexcept
{
	std::uint32_t Written = 0u;
	const std::size_t Count = (std::min)(VisBuffer64.size(), OutDepth.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if (VisBuffer64[Index] == 0ull)
		{
			OutDepth[Index] = 0.0f;
			continue;
		}
		OutDepth[Index] = UnpackVisBuffer64Depth(VisBuffer64[Index]);
		++Written;
	}
	return Written;
}

} // namespace Maho
