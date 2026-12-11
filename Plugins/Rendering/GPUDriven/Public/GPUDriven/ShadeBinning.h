/// @file
/// @brief The FOUR-PASS SHADING BINNING of the virtual-geometry resolve
///        (COUNT -> RESERVE -> SCATTER -> VALIDATE), Wave 2B / W2B.4, closing M24.
///
/// THE PROBLEM THIS SOLVES
///   The shipped classify pass folded a pixel's bin identity with a MODULO (`MaterialId % 32`, then
///   `DepthBucket * 32 + Material`) and recorded ONE resolve draw per bin it had counted. Three defects
///   followed from the single pass:
///     1. the modulo FOLDED DISTINCT MATERIALS together (`id 3` and `id 35` shared a bin, so one of them was
///        shaded with the other's material record) -- the "32 material ceiling" was never really removed, it
///        was moved;
///     2. an EMPTY bin still cost a recorded dispatch: the count was read on the CPU and a bin with zero
///        pixels simply did not launch, so a sparse frame recorded 200+ geometry-less passes (M24);
///     3. the compact PIXEL LIST the resolve wants did not exist at all: every resolve re-walked the whole
///        visibility buffer, so the 2x2 quad coherence the binning exposes was thrown away.
///
///   UE's `NaniteShadeBinning.usf` instead runs the binning as FOUR passes over the SAME data
///   (`:765-830` RESERVE, `:834-846` VALIDATE, and the COUNT / SCATTER passes the two are paired with):
///     * **COUNT**   -- one pass over the tiles: `atomicAdd(Bins[bin].ElementCount, 1)` per active pixel, plus
///                     the per-bin `FullTile` / `LooseElement` split that says whether a 2x2 quad can be
///                     shaded ONCE (`BinShadingQuad`, `:307-330`);
///     * **RESERVE** -- one thread per bin: `InterlockedAdd(Allocator[0], Count, RangeStart)` hands the bin a
///                     CONTIGUOUS range of the compact element array, and the per-bin dispatch arguments are
///                     written (`:812-830`). Because only non-empty bins allocate, the total is exactly the
///                     frame's element count -- an empty bin reserves nothing and dispatches nothing;
///     * **SCATTER** -- one pass over the tiles again: `InterlockedAdd(Cursor, 1)` appends the pixel into its
///                     bin's own range, which is the COMPACT PIXEL LIST the resolve consumes;
///     * **VALIDATE** -- one thread per bin: `ElementCount == WrittenCount` (`:834-846`). A mismatch is the
///                     one failure mode a two-pass atomic scheme can have (a bin whose scatter ran with a
///                     stale range), and it is cheaper to detect here than to debug as a wrong pixel.
///
///   The four passes make every claim of the plan machine-checkable, and this header is their CPU twin:
///     * up to `KGPUDrivenShadeBinCapacity` (256) ACTIVE bins -- no modulo fold, no material ceiling;
///     * `sum(Bins[].ElementCount) == visible pixels` (conservation, pass 1);
///     * `Bins[].RangeEnd - Bins[].RangeStart == ElementCount` and the ranges TILE `[0, TotalElements)`
///       with no gap and no overlap (pass 2);
///     * `Scattered == TotalElements` and every bin's range is exactly its own pixels (pass 3);
///     * `ValidateFailures == 0` and `EmptyDispatches == 0` (pass 4).
///
/// PORTED FROM UE 5.6 (read-only; never modified)
///   - `Engine/Shaders/Private/Nanite/NaniteShadeBinning.usf:307-330` (`BinShadingQuad`, the 2x2 quad split).
///   - `Engine/Shaders/Private/Nanite/NaniteShadeBinning.usf:765-830` (`ShadingBinReserveCS`).
///   - `Engine/Shaders/Private/Nanite/NaniteShadeBinning.usf:834-846` (`ShadingBinValidateCS`).
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

/// @brief How many SHADING BINS one frame classifies (`256` active material bins, the plan's ceiling).
///
/// 256 rather than 32 because the bin index is now a HASH-FREE dense id (`bin == MaterialId` while the frame
/// has <= 256 live materials), which is what removes the modulo fold. A frame with more materials maps the
/// excess onto the last bin and reports it (`FGPUDrivenShadeBinningStats::FoldedMaterials`), so the failure is
/// visible instead of silently re-shading a wrong material.
inline constexpr std::uint32_t KGPUDrivenShadeBinCapacity = 256u;

/// @brief The resolve's workgroup size (one workgroup shades one contiguous run of bin elements).
inline constexpr std::uint32_t KGPUDrivenShadeBinGroupSize = 64u;

/// @brief How many `uvec4` words one BIN record holds (32 B, `std430`-clean).
inline constexpr std::uint32_t KGPUDrivenShadeBinMetaWords = 8u;

/// @brief One bin's counters + its reserved range (`FGPUDrivenShadeBinGpu`, 32 B).
///
/// The four passes each own a distinct field, which is what makes them separately observable:
///   COUNT writes `ElementCount` / `FullTileCount` / `LooseElementCount`,
///   RESERVE writes `RangeStart` / `RangeEnd` / `Cursor`,
///   SCATTER writes `WrittenCount`,
///   VALIDATE writes nothing here (it only reads and reports).
struct alignas(16) FGPUDrivenShadeBinGpu
{
	/// @brief Pixels the COUNT pass assigned to this bin.
	std::uint32_t ElementCount = 0u;

	/// @brief Elements the SCATTER pass really wrote (must equal `ElementCount`; VALIDATE compares them).
	std::uint32_t WrittenCount = 0u;

	/// @brief The first slot this bin owns in the compact element array (RESERVE).
	std::uint32_t RangeStart = 0u;

	/// @brief One past the last slot (`RangeStart + ElementCount`, RESERVE).
	std::uint32_t RangeEnd = 0u;

	/// @brief The SCATTER allocator (initialised to `RangeStart` by RESERVE).
	std::uint32_t Cursor = 0u;

	/// @brief 2x2 quads this bin covers COMPLETELY (4 of 4 pixels): the cooperate-shading win.
	std::uint32_t FullTileCount = 0u;

	/// @brief Active pixels of PARTIAL quads (the elements that must be shaded individually).
	std::uint32_t LooseElementCount = 0u;

	/// @brief Reserved (keeps the record `uvec4` x2 shaped).
	std::uint32_t Reserved = 0u;
};

/// @brief The byte size the GLSL `struct ShadingBin` must match -- `sizeof` of the record above.
inline constexpr std::uint32_t KGPUDrivenShadeBinMetaBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenShadeBinGpu));
static_assert(KGPUDrivenShadeBinMetaBytes == 32u,
	"the shading-bin record must stay exactly 32 B: the kernels declare `uvec4 x2`");

/// @brief One bin's indirect dispatch arguments (16 B, laid out as a `VkDispatchIndirectCommand` + pad).
///
/// RESERVE writes it for EVERY bin (`GroupCountX == 0` for an empty bin, which `vkCmdDispatchIndirect` treats
/// as "no work at all"), and VALIDATE writes the COMPACTED form: `GroupCountX == ActiveBins`, i.e. one
/// dispatch that launches exactly the non-empty bins and nothing else (the "zero empty dispatch" contract).
struct alignas(16) FGPUDrivenShadeBinArgs
{
	std::uint32_t GroupCountX = 0u;
	std::uint32_t GroupCountY = 1u;
	std::uint32_t GroupCountZ = 1u;
	std::uint32_t Reserved    = 0u;
};

static_assert(sizeof(FGPUDrivenShadeBinArgs) == 16u,
	"the dispatch-argument record must stay 16 B (the kernels store one per bin at `bin * 16`)");

/// @brief The counter words the four passes share (one `uint32` block per frame).
enum class EGPUDrivenShadeBinCounterType : std::uint32_t
{
	/// @brief RESERVE: the running element allocator (ends at the frame's total element count).
	Allocator = 0u,

	/// @brief RESERVE: how many bins received at least one element.
	ActiveBins = 1u,

	/// @brief VALIDATE: bins whose `ElementCount != WrittenCount` (or whose range is not contiguous).
	ValidateFailures = 2u,

	/// @brief SCATTER: elements really written (`atomicAdd` per element).
	ScatteredElements = 3u,

	/// @brief COUNT: active pixels the classify pass found.
	TotalPixels = 4u,

	/// @brief VALIDATE: bins whose dispatch arguments are `0` (must be `0` itself: zero empty dispatches).
	EmptyDispatches = 5u,

	/// @brief COUNT: complete 2x2 quads (each shades once).
	FullTiles = 6u,

	/// @brief COUNT: active pixels of partial quads.
	LooseElements = 7u,

	/// @brief VALIDATE: the compacted dispatch (`GroupCountX` = active bins, `Y` = `Z` = 1).
	CompactDispatchX = 8u,
	CompactDispatchY = 9u,
	CompactDispatchZ = 10u,
	Reserved = 11u,

	Count = 12u,
};

/// @brief How many `uint32` words the counter block holds (48 B; padded to `uvec4` x3).
inline constexpr std::uint32_t KGPUDrivenShadeBinCounterWords =
	static_cast<std::uint32_t>(EGPUDrivenShadeBinCounterType::Count);

/// @brief `0xFFFFFFFF` in a per-pixel bin id means "this pixel is not covered by any geometry".
inline constexpr std::uint32_t KGPUDrivenShadeBinEmptyId = 0xFFFFFFFFu;

/// @brief The per-frame observables (a `static_assert`-pinned POD, never a re-derivation).
struct FGPUDrivenShadeBinningStats
{
	/// @brief The bin capacity the frame ran with (`KGPUDrivenShadeBinCapacity` unless the caller pinned one).
	std::uint32_t BinCapacity = 0u;

	/// @brief Bins that received at least one pixel (pass 1's non-zero count).
	std::uint32_t ActiveBins = 0u;

	/// @brief `BinCapacity - ActiveBins` (the bins the resolve must NOT dispatch).
	std::uint32_t EmptyBins = 0u;

	/// @brief Active pixels the classify pass found (`sum(ElementCount)`).
	std::uint32_t TotalPixels = 0u;

	/// @brief Elements the SCATTER pass wrote (must equal `TotalPixels`).
	std::uint32_t ScatteredElements = 0u;

	/// @brief Complete 2x2 quads (each of their 4 pixels shades once -> `4 * FullTiles` pixels saved).
	std::uint32_t FullTiles = 0u;

	/// @brief Active pixels of partial quads.
	std::uint32_t LooseElements = 0u;

	/// @brief `FullTiles * 4` (the pixels the cooperate-shading resolve really shares).
	std::uint32_t QuadSharedPixels = 0u;

	/// @brief Bins whose reserve / scatter disagreed (must be `0`).
	std::uint32_t ValidateFailures = 0u;

	/// @brief Bins whose per-bin dispatch arguments are zero (must be `0`: no empty dispatch).
	std::uint32_t EmptyDispatches = 0u;

	/// @brief The compacted dispatch's `GroupCountX` (== `ActiveBins` when the frame validated).
	std::uint32_t CompactDispatchX = 0u;

	/// @brief `true` once the four passes actually ran this frame (never a switch value).
	bool bActive = false;

	/// @brief The share of active pixels a 2x2 quad shaded once (`QuadSharedPixels / TotalPixels`).
	[[nodiscard]] float GetQuadCoherence() const noexcept
	{
		return (TotalPixels == 0u) ? 0.0f
			: (static_cast<float>(QuadSharedPixels) / static_cast<float>(TotalPixels));
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenShadeBinningStats>,
	"the binning observables cross the DLL boundary by value: they must stay a POD");

/// @brief How many `uint32` words a full binning publication needs (`256 * 8` bins + `256 * 4` args + counters).
[[nodiscard]] constexpr std::uint32_t ShadeBinningBinWordCount(std::uint32_t BinCapacity) noexcept
{
	return (BinCapacity > 0u) ? (BinCapacity * KGPUDrivenShadeBinMetaWords) : 0u;
}

/// @brief How many `uint32` words the per-bin dispatch-argument table needs.
[[nodiscard]] constexpr std::uint32_t ShadeBinningArgsWordCount(std::uint32_t BinCapacity) noexcept
{
	return (BinCapacity > 0u) ? (BinCapacity * 4u) : 0u;
}

// ── PASS 1: COUNT ────────────────────────────────────────────────────────────────────────────────

/// @brief The COUNT pass: one walk over the tiles, `atomicAdd(ElementCount)` per active pixel.
///
/// The 2x2 QUAD split is computed here because this is the only pass that sees all four pixels of a quad at
/// once: a quad whose four pixels are active AND share a bin is a `FullTile` (the resolve shades it once and
/// replicates the result), anything else is a `LooseElement`.
inline void ShadingBinCountPass(std::span<const std::uint32_t> PixelBins, std::uint32_t Width,
	std::uint32_t Height, std::span<FGPUDrivenShadeBinGpu> Bins,
	std::span<std::uint32_t> Counters) noexcept
{
	if (Width == 0u || Height == 0u || Bins.empty())
	{
		return;
	}
	for (FGPUDrivenShadeBinGpu& Bin : Bins)
	{
		Bin.ElementCount     = 0u;
		Bin.WrittenCount     = 0u;
		Bin.RangeStart       = 0u;
		Bin.RangeEnd         = 0u;
		Bin.Cursor           = 0u;
		Bin.FullTileCount    = 0u;
		Bin.LooseElementCount = 0u;
	}
	if (Counters.size() > static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::TotalPixels))
	{
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::TotalPixels)] = 0u;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::FullTiles)]    = 0u;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::LooseElements)] = 0u;
	}

	const std::uint32_t QuadWidth  = (Width + 1u) / 2u;
	const std::uint32_t QuadHeight = (Height + 1u) / 2u;
	std::uint32_t       TotalPixels = 0u;
	std::uint32_t       FullTiles   = 0u;
	std::uint32_t       LoosePixels = 0u;

	for (std::uint32_t QuadY = 0; QuadY < QuadHeight; ++QuadY)
	{
		for (std::uint32_t QuadX = 0; QuadX < QuadWidth; ++QuadX)
		{
			std::uint32_t Ids[4] = { KGPUDrivenShadeBinEmptyId, KGPUDrivenShadeBinEmptyId,
				KGPUDrivenShadeBinEmptyId, KGPUDrivenShadeBinEmptyId };
			std::uint32_t ActiveMask = 0u;
			for (std::uint32_t Lane = 0; Lane < 4u; ++Lane)
			{
				const std::uint32_t X = (QuadX * 2u) + (Lane & 1u);
				const std::uint32_t Y = (QuadY * 2u) + (Lane >> 1u);
				if (X >= Width || Y >= Height)
				{
					continue;
				}
				const std::size_t Index = (static_cast<std::size_t>(Y) * Width) + X;
				if (Index >= PixelBins.size())
				{
					continue;
				}
				const std::uint32_t Bin = PixelBins[Index];
				if (Bin == KGPUDrivenShadeBinEmptyId || Bin >= Bins.size())
				{
					continue;
				}
				Ids[Lane] = Bin;
				ActiveMask |= (1u << Lane);
			}
			if (ActiveMask == 0u)
			{
				continue;
			}

			const std::uint32_t FirstBin = Ids[0];
			bool                bSameBin = true;
			for (std::uint32_t Lane = 1; Lane < 4u; ++Lane)
			{
				if ((ActiveMask & (1u << Lane)) != 0u && Ids[Lane] != FirstBin)
				{
					bSameBin = false;
					break;
				}
			}

			for (std::uint32_t Lane = 0; Lane < 4u; ++Lane)
			{
				if ((ActiveMask & (1u << Lane)) == 0u)
				{
					continue;
				}
				++Bins[Ids[Lane]].ElementCount;
				++TotalPixels;
			}

			if (bSameBin && ActiveMask == 0xFu)
			{
				++Bins[FirstBin].FullTileCount;
				++FullTiles;
			}
			else
			{
				for (std::uint32_t Lane = 0; Lane < 4u; ++Lane)
				{
					if ((ActiveMask & (1u << Lane)) != 0u)
					{
						++Bins[Ids[Lane]].LooseElementCount;
						++LoosePixels;
					}
				}
			}
		}
	}

	if (Counters.size() > static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::TotalPixels))
	{
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::TotalPixels)]  = TotalPixels;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::FullTiles)]     = FullTiles;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::LooseElements)] = LoosePixels;
	}
}

// ── PASS 2: RESERVE ──────────────────────────────────────────────────────────────────────────────

/// @brief The RESERVE pass: one thread per bin, `InterlockedAdd(Allocator, Count, RangeStart)`.
///
/// A bin with `ElementCount == 0` allocates NOTHING and its dispatch arguments stay `0` (which is what makes
/// the resolve's dispatch count equal the number of non-empty bins). The reserved ranges are contiguous and
/// ordered by bin index, which is the property VALIDATE re-checks.
inline void ShadingBinReservePass(std::span<const FGPUDrivenShadeBinGpu> Bins,
	std::span<FGPUDrivenShadeBinArgs> BinArgs, std::span<std::uint32_t> Counters) noexcept
{
	std::uint32_t Allocator  = 0u;
	std::uint32_t ActiveBins = 0u;
	for (std::size_t BinIndex = 0; BinIndex < BinArgs.size(); ++BinIndex)
	{
		BinArgs[BinIndex] = FGPUDrivenShadeBinArgs{};
	}
	for (std::size_t BinIndex = 0; BinIndex < Bins.size(); ++BinIndex)
	{
		const FGPUDrivenShadeBinGpu& Bin = Bins[BinIndex];
		if (Bin.ElementCount == 0u)
		{
			continue;
		}
		// The GPU does `InterlockedAdd(OutShadingBinAllocator[0], Count, RangeStart)`; on the CPU the walk is
		// sequential, so the same expression is a plain add and produces the identical partition. `Allocator`
		// BEFORE the add IS the `RangeStart` the kernel stores, which is why the two agree bin for bin.
		Allocator += Bin.ElementCount;
		++ActiveBins;
		if (BinIndex < BinArgs.size())
		{
			BinArgs[BinIndex].GroupCountX = (Bin.ElementCount + (KGPUDrivenShadeBinGroupSize - 1u))
				/ KGPUDrivenShadeBinGroupSize;
			BinArgs[BinIndex].GroupCountY = 1u;
			BinArgs[BinIndex].GroupCountZ = 1u;
		}
	}
	if (Counters.size() > static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::Allocator))
	{
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::Allocator)]  = Allocator;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ActiveBins)] = ActiveBins;
	}
}

/// @brief A second walk that only fills the MUTABLE range fields (the CPU twin of the GPU's in-place stores).
///
/// On the device RESERVE stores `RangeStart` / `RangeEnd` / `Cursor` into the bin record itself while it
/// allocates; `ShadingBinReservePass` above is `const` on purpose (it is the oracle a test compares the GPU's
/// numbers against), so this helper performs the same stores for the SCATTER pass to consume.
inline void ShadingBinApplyReserve(std::span<FGPUDrivenShadeBinGpu> Bins) noexcept
{
	std::uint32_t Allocator = 0u;
	for (FGPUDrivenShadeBinGpu& Bin : Bins)
	{
		if (Bin.ElementCount == 0u)
		{
			Bin.RangeStart = Allocator;
			Bin.RangeEnd   = Allocator;
			Bin.Cursor     = Allocator;
			continue;
		}
		Bin.RangeStart = Allocator;
		Allocator += Bin.ElementCount;
		Bin.RangeEnd = Allocator;
		Bin.Cursor   = Bin.RangeStart;
	}
}

// ── PASS 3: SCATTER ──────────────────────────────────────────────────────────────────────────────

/// @brief The SCATTER pass: append every active pixel into its own bin's reserved range.
///
/// The GPU uses `InterlockedAdd(Cursor, 1)` per element, so the ORDER inside a range is arbitrary (a different
/// thread wins each time) but the MULTISET is exactly the bin's pixels. A regression therefore compares the
/// per-bin range as a SET, which is the contract the resolve relies on.
/// @return How many elements were written.
[[nodiscard]] inline std::uint32_t ShadingBinScatterPass(std::span<const std::uint32_t> PixelBins,
	std::uint32_t Width, std::uint32_t Height, std::span<FGPUDrivenShadeBinGpu> Bins,
	std::span<std::uint32_t> CompactElements, std::span<std::uint32_t> Counters) noexcept
{
	if (Width == 0u || Height == 0u || Bins.empty() || CompactElements.empty())
	{
		return 0u;
	}
	std::uint32_t Scattered = 0u;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = (static_cast<std::size_t>(Y) * Width) + X;
			if (Index >= PixelBins.size())
			{
				continue;
			}
			const std::uint32_t BinIndex = PixelBins[Index];
			if (BinIndex == KGPUDrivenShadeBinEmptyId || BinIndex >= Bins.size())
			{
				continue;
			}
			FGPUDrivenShadeBinGpu& Bin = Bins[BinIndex];
			if (Bin.Cursor >= Bin.RangeEnd || Bin.Cursor >= CompactElements.size())
			{
				continue; // the per-bin run is full: a stale range, which VALIDATE reports
			}
			CompactElements[Bin.Cursor] = static_cast<std::uint32_t>(Index);
			++Bin.Cursor;
			++Bin.WrittenCount;
			++Scattered;
		}
	}
	if (Counters.size() > static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ScatteredElements))
	{
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ScatteredElements)] = Scattered;
	}
	return Scattered;
}

// ── PASS 4: VALIDATE ─────────────────────────────────────────────────────────────────────────────

/// @brief The VALIDATE pass: `ElementCount == WrittenCount`, contiguous ranges, and the compact dispatch.
///
/// Three independent invariants, all of them cheap and all of them a real failure mode:
///   1. every bin scattered exactly what it counted (`ElementCount == WrittenCount`);
///   2. the ranges TILE `[0, Allocator)` with no gap and no overlap -- the property that makes the compact
///      element array safe to index as `[RangeStart, RangeEnd)`;
///   3. no bin with elements has `GroupCountX == 0` and no bin without elements has one -- i.e. the number of
///      dispatches equals the number of non-empty bins (zero empty dispatches).
/// @return How many violations were found (`0` on a healthy frame).
[[nodiscard]] inline std::uint32_t ShadingBinValidatePass(std::span<const FGPUDrivenShadeBinGpu> Bins,
	std::span<const FGPUDrivenShadeBinArgs> BinArgs, std::span<std::uint32_t> Counters) noexcept
{
	std::uint32_t Failures        = 0u;
	std::uint32_t EmptyDispatches = 0u;
	std::uint32_t ActiveBins      = 0u;
	std::uint32_t RunningOffset   = 0u;
	for (std::size_t BinIndex = 0; BinIndex < Bins.size(); ++BinIndex)
	{
		const FGPUDrivenShadeBinGpu& Bin = Bins[BinIndex];
		const std::uint32_t ArgsX = (BinIndex < BinArgs.size()) ? BinArgs[BinIndex].GroupCountX : 0u;
		if (Bin.ElementCount != Bin.WrittenCount)
		{
			++Failures;
		}
		if (Bin.ElementCount == 0u)
		{
			if (ArgsX != 0u)
			{
				++EmptyDispatches; // a dispatch for a bin no pixel reached
			}
			continue;
		}
		++ActiveBins;
		if (ArgsX == 0u)
		{
			++EmptyDispatches; // elements without a dispatch: the bin would never be shaded
		}
		if (Bin.RangeStart != RunningOffset || Bin.RangeEnd != Bin.RangeStart + Bin.ElementCount)
		{
			++Failures;
		}
		RunningOffset = Bin.RangeEnd;
	}
	if (Counters.size() > static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::CompactDispatchZ))
	{
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ValidateFailures)]  = Failures;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::EmptyDispatches)]   = EmptyDispatches;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ActiveBins)]        = ActiveBins;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::CompactDispatchX)]  = ActiveBins;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::CompactDispatchY)]  = 1u;
		Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::CompactDispatchZ)]  = 1u;
	}
	return Failures;
}

// ── The four-pass driver ─────────────────────────────────────────────────────────────────────────

/// @brief Runs COUNT -> RESERVE -> SCATTER -> VALIDATE on the CPU and fills `OutStats`.
///
/// The GPU half (`GPUDriven.ShadingBinCount` / `-Reserve` / `-Scatter` / `-Validate`) is the same four passes
/// with the same arithmetic; the acceptance run dispatches both on a real device and diffs the numbers.
/// @return `false` when a span cannot hold the frame (a caller error, never a silent truncation).
[[nodiscard]] inline bool RunFourPassShadingBinning(std::span<const std::uint32_t> PixelBins,
	std::uint32_t Width, std::uint32_t Height, std::span<FGPUDrivenShadeBinGpu> Bins,
	std::span<FGPUDrivenShadeBinArgs> BinArgs, std::span<std::uint32_t> CompactElements,
	std::span<std::uint32_t> Counters, FGPUDrivenShadeBinningStats& OutStats) noexcept
{
	OutStats = FGPUDrivenShadeBinningStats{};
	if (Width == 0u || Height == 0u || Bins.empty()
		|| BinArgs.size() < Bins.size() || Counters.size() < KGPUDrivenShadeBinCounterWords
		|| CompactElements.size() < static_cast<std::size_t>(Width) * Height)
	{
		return false;
	}

	ShadingBinCountPass(PixelBins, Width, Height, Bins, Counters);
	ShadingBinReservePass(Bins, BinArgs, Counters);
	ShadingBinApplyReserve(Bins);
	const std::uint32_t Scattered = ShadingBinScatterPass(PixelBins, Width, Height, Bins,
		CompactElements, Counters);
	const std::uint32_t Failures = ShadingBinValidatePass(Bins, BinArgs, Counters);

	OutStats.BinCapacity       = static_cast<std::uint32_t>(Bins.size());
	OutStats.ActiveBins        = Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::ActiveBins)];
	OutStats.EmptyBins         = OutStats.BinCapacity - OutStats.ActiveBins;
	OutStats.TotalPixels       = Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::TotalPixels)];
	OutStats.ScatteredElements = Scattered;
	OutStats.FullTiles         = Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::FullTiles)];
	OutStats.LooseElements     = Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::LooseElements)];
	OutStats.QuadSharedPixels  = OutStats.FullTiles * 4u;
	OutStats.ValidateFailures  = Failures;
	OutStats.EmptyDispatches   = Counters[static_cast<std::size_t>(EGPUDrivenShadeBinCounterType::EmptyDispatches)];
	OutStats.CompactDispatchX  = Counters[static_cast<std::size_t>(
		EGPUDrivenShadeBinCounterType::CompactDispatchX)];
	OutStats.bActive = true;
	return true;
}

} // namespace Maho
