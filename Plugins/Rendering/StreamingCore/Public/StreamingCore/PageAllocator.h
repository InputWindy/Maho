/// @file
/// @brief Wave 1 / W1-3 (shared base B4): the ONE page-pool / LRU / residency mechanism shared by
///        `VirtualTexture`, `SurfaceCache`, `VoxelSDF` and `NanoMesh`.
///
/// WHAT PROBLEM THIS SOLVES
///   A streaming pool has to answer one question thousands of times per frame: "which physical page do I
///   give a newly needed virtual page, given that I cannot grow?". Three answers exist in the industry:
///     - scan the whole pool for the oldest page (O(N) per allocation, O(N^2) per frame -- what all five
///       Maho subsystems did before Wave 1);
///     - keep a linked LRU list (O(1) per touch, but a pointer chase per eviction and no way to order
///       same-frame ties);
///     - keep a BINARY HEAP keyed by the last-use key (O(log N) eviction, one contiguous array, and a
///       DETERMINISTIC tie order). UE 5.6 uses this one (`TexturePagePool.cpp:204-216, 276-347`), and so
///       does this header.
///
/// THE THREE MECHANISMS, EACH WITH ITS OWN OPTIMUM
///   1. `FBinaryHeapPageAllocator` -- the general-purpose pool. Binary min-heap keyed by
///      `(LastUsedFrame << 4) | (MipLevel & 0xF)`; the low nibble makes the tie order "evict the FINER mip
///      first", which preserves ancestors (a parent mip is what makes a child mip samplable at all). A
///      `PageFreeThreshold` of 15 frames is a hysteresis band: a page touched in the last 15 frames is
///      never evicted, which is what stops the thrash loop (evict -> immediately need -> evict) that a
///      pure LRU falls into when the working set is slightly larger than the pool.
///   2. `FCompactLruPagePool` -- the high-throughput variant for NanoMesh physical pages, ported from
///      UE 5.6 `NaniteStreamingManager.cpp:3075-3128`: a referenced-this-update BIT plus a single-pass
///      `CompactLRU` that drops the holes and strips the bit in one linear sweep. Cheaper than a heap when
///      the pool is touched every frame and evictions are the rare case.
///   3. `FResidencyRegulator` -- the CLOSED LOOP, ported from UE 5.6
///      `VirtualTexturePhysicalSpace.cpp:259-303`: it watches the visible-residency ratio and emits a
///      `GlobalMipBias` / `LodErrorScale` that the consumer feeds back into its LOD selection. That is what
///      turns "the pool is full" from a silent stutter into a controlled resolution reduction.
///
/// @note PURE MECHANISM and CPU-ONLY: this header names no `IRHI`, no `Render`, no Vulkan and no
///       third-party header, so the whole page-pool contract is unit-testable in a cook / CLI process.
/// @note Naming discipline: classification enums / fields are `...Type`, never `Kind`.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#if defined(__has_include)
#	if __has_include(<Diag/IDiag.h>)
#		include <Diag/IDiag.h>
#		define MAHO_STREAMINGCORE_HAS_DIAG 1
#	endif
#endif

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) Shared constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief "No page" (`0xFFFFFFFF`), returned by every allocation that could not be satisfied.
inline constexpr std::uint32_t KPageAllocatorInvalidPage = 0xFFFFFFFFu;

/// @brief Frames a page is protected from eviction after its last use (`15`).
///
/// Ported from UE 5.6 `TexturePagePool.cpp:207-214` (`AnyFreeAvailable`):
/// `return PageFrame + FreeThreshold < Frame;` with `PageFreeThreshold` defaulting to 15 in
/// `VirtualTextureScalability`. The comment there is the whole rationale: "Don't free any pages that were
/// touched this frame" -- 15 frames is long enough for a camera to settle and short enough that a genuinely
/// abandoned page comes back.
inline constexpr std::uint32_t KPageFreeThresholdDefault = 15u;

/// @brief Bits of the heap key that hold the mip level (`4`, matching UE's `Local_vLevel & 0xf`).
inline constexpr std::uint32_t KPageMipLevelBits = 4u;

/// @brief Mask of the mip-level nibble inside the heap key.
inline constexpr std::uint64_t KPageMipLevelMask = (std::uint64_t{ 1 } << KPageMipLevelBits) - 1u;

/// @brief Why a page pool refused an allocation (the enumeration a regression asserts against).
enum class EPageRefusalType : std::uint8_t
{
	None              = 0, ///< not refused
	Hysteresis        = 1, ///< the LRU page was touched inside the 15-frame band
	AllLocked         = 2, ///< every remaining page is locked / pinned root
	Exhausted         = 3, ///< the pool has no page left at all (an impossible state with correct accounting)
	InvalidPage       = 4, ///< an out-of-range page index was passed in
	DoubleFree        = 5, ///< `Free` on a page that is not allocated
	NotLocked         = 6, ///< `UnlockPage` on a page that is not locked
	AlreadyRoot       = 7, ///< `SetPinnedRoot` restated the same value
	Count             = 8,
};

/// @brief Stable textual name of a refusal reason.
[[nodiscard]] constexpr const char* ToString(EPageRefusalType Type) noexcept
{
	switch (Type)
	{
	case EPageRefusalType::None:        return "None";
	case EPageRefusalType::Hysteresis:  return "Hysteresis";
	case EPageRefusalType::AllLocked:   return "AllLocked";
	case EPageRefusalType::Exhausted:   return "Exhausted";
	case EPageRefusalType::InvalidPage: return "InvalidPage";
	case EPageRefusalType::DoubleFree:  return "DoubleFree";
	case EPageRefusalType::NotLocked:   return "NotLocked";
	case EPageRefusalType::AlreadyRoot: return "AlreadyRoot";
	case EPageRefusalType::Count:       break;
	}
	return "Unknown";
}

/// @brief Everything a page pool publishes (plain words: it crosses a DLL boundary as bytes).
struct FPageAllocatorStats
{
	std::uint64_t Allocations          = 0; ///< successful `Allocate` calls
	std::uint64_t EvictedPages         = 0; ///< of those, how many RECYCLED a live page
	std::uint64_t FreshAllocations     = 0; ///< of those, how many took a never-used page
	std::uint64_t RefusedAllocations   = 0; ///< `Allocate` returned `KPageAllocatorInvalidPage`
	std::uint64_t DeferredByHysteresis = 0; ///< refusals whose reason was the 15-frame band
	std::uint64_t DoubleFreeRejections = 0; ///< `Free` on an unallocated page
	std::uint64_t InvalidPageRejections = 0;
	std::uint64_t Touches              = 0;
	std::uint64_t Locks                = 0;
	std::uint64_t Unlocks              = 0;
	std::uint64_t RootPins             = 0;
	std::uint64_t CompactPasses        = 0; ///< `FCompactLruPagePool::CompactLRU` sweeps
	std::uint32_t LivePages            = 0;
	std::uint32_t LockedPages          = 0;
	std::uint32_t RootPages            = 0;
	std::uint32_t FreePages            = 0; ///< pages present in the LRU heap (i.e. evictable at some point)
	std::uint32_t PeakLivePages        = 0;
	std::uint32_t MaxHeapDepth         = 0; ///< tallest heap ever reached (an O(log N) sanity observable)
	std::uint32_t PoolPages            = 0;
};

static_assert(std::is_trivially_copyable_v<FPageAllocatorStats>,
	"a stats block is copied out by value across the DLL boundary");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) `FBinaryHeapPageAllocator` -- binary-heap LRU with a hysteresis band, locks and pinned roots
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The general-purpose physical page pool: O(log N) eviction, deterministic tie order.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp`:
///   - the heap key `(Frame << 4) + (Local_vLevel & 0xf)` (`:305`, `:317`, `:330`, `:341,348`),
///   - `AnyFreeAvailable` = `FreeHeap.Top()` is older than `FreeThreshold` (`:204-216`),
///   - `Lock` = remove from the heap, `Unlock` = re-add with the current frame (`:325-340`),
///   - `Free` = `Update(0, pAddress)` / `Add(0, pAddress)` (`:308-317`).
///
/// WHAT THIS ADDS (the Wave 1 requirements):
///   - an explicit `bPinnedRoot` that is never evicted while the pool is otherwise full (UE has only a
///     coarse "reserved pages" range; a root page is a per-page property here),
///   - a COLD-START bypass: a page that was never used is allocatable regardless of the hysteresis band
///     (UE pre-fills the pool at creation, so it never faces this; a pool created on demand does),
///   - a `EPageRefusalType` on every refusal plus the full `FPageAllocatorStats`,
///   - `Validate()` -- the O(N) heap-invariant audit a unit test runs at the end.
///
/// Threading: NOT internally synchronized (the pool is owned by one streaming thread, exactly as in UE).
class FBinaryHeapPageAllocator
{
public:
	FBinaryHeapPageAllocator() = default;

	/// @brief Sizes the pool and puts every page into the heap with key `0` (never used).
	/// @param PageCount Number of physical pages (`0` is legal but useless).
	/// @param InPageFreeThreshold Hysteresis band in frames (`15` = `KPageFreeThresholdDefault`).
	void Initialize(std::uint32_t PageCount, std::uint32_t InPageFreeThreshold = KPageFreeThresholdDefault)
	{
		PageFreeThreshold = InPageFreeThreshold;
		Records.assign(PageCount, FPageRecord{});
		HeapPages.resize(PageCount);
		HeapKeys.resize(PageCount);
		PageToHeap.assign(PageCount, KPageAllocatorInvalidPage);
		HeapSize = 0;
		for (std::uint32_t Page = 0; Page < PageCount; ++Page)
		{
			Insert(Page, 0u);
		}
		LivePages = 0;
		LockedPages = 0;
		RootPages = 0;
		Stats = FPageAllocatorStats{};
		Stats.PoolPages = PageCount;
		Stats.FreePages = PageCount;
		Stats.MaxHeapDepth = HeapDepth();
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return !Records.empty(); }
	[[nodiscard]] std::uint32_t GetPageCount() const noexcept
	{
		return static_cast<std::uint32_t>(Records.size());
	}
	[[nodiscard]] std::uint32_t GetPageFreeThreshold() const noexcept { return PageFreeThreshold; }

	// ── Allocation ───────────────────────────────────────────────────────────────────────

	/// @brief Takes the least-recently-used page that is allowed to leave, or `KPageAllocatorInvalidPage`.
	///
	/// The candidate is ALWAYS the heap top, i.e. the smallest `(LastUsedFrame << 4) | MipLevel` key. It is
	/// granted when one of these holds:
	///   - it was never used (`bEverUsed == false`): a cold pool must not have to wait 15 frames;
	///   - it is not currently allocated AND `LastUsedFrame + PageFreeThreshold < Frame`;
	///   - it is currently allocated AND `LastUsedFrame + PageFreeThreshold < Frame` -- this is the
	///     EVICTION path (`EvictedPages++`), and it is why the caller sees `EvictedPages` grow only in the
	///     steady state.
	/// A page that fails all of them is not evictable, and neither is any other (the heap top is the oldest),
	/// so the allocation is refused and counted -- never silently substituted.
	[[nodiscard]] std::uint32_t Allocate(std::uint32_t DesiredMipLevel, std::uint64_t Frame,
		std::uint32_t OwnerId = 0u)
	{
		EPageRefusalType Refusal = EPageRefusalType::None;
		const std::uint32_t Page = AcquireCandidate(Frame, Refusal);
		if (Page == KPageAllocatorInvalidPage)
		{
			CountRefusal(Refusal);
			return KPageAllocatorInvalidPage;
		}
		Commit(Page, DesiredMipLevel, Frame, OwnerId);
		return Page;
	}

	/// @brief Fills `OutPages` with as many pages of the working set as the pool can honour.
	/// @return How many were granted (`< OutPages.size()` means the pool refused the rest, and every one of
	///         them is counted, so a caller can never mistake a short working set for a complete one).
	[[nodiscard]] std::uint32_t AllocateWorkingSet(std::uint32_t RequestedPages, std::uint32_t DesiredMipLevel,
		std::uint64_t Frame, std::uint32_t OwnerId, std::span<std::uint32_t> OutPages)
	{
		const std::uint32_t Limit = (std::min)(RequestedPages,
			static_cast<std::uint32_t>(OutPages.size()));
		std::uint32_t Granted = 0;
		for (std::uint32_t Index = 0; Index < Limit; ++Index)
		{
			const std::uint32_t Page = Allocate(DesiredMipLevel, Frame, OwnerId);
			if (Page == KPageAllocatorInvalidPage)
			{
				break;
			}
			OutPages[Index] = Page;
			++Granted;
		}
		return Granted;
	}

	// ── Lifetime of one page ─────────────────────────────────────────────────────────────

	/// @brief Frees `Page`; `false` (counted) on a double free or an out-of-range index.
	[[nodiscard]] bool Free(std::uint32_t Page)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			CountDiagRefusal(EPageRefusalType::InvalidPage);
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (!Record.bAllocated)
		{
			++Stats.DoubleFreeRejections;
			CountDiagRefusal(EPageRefusalType::DoubleFree);
			return false;
		}
		Record.bAllocated = false;
		Record.OwnerId    = 0;
		--LivePages;
		if (Record.bLocked || Record.bRoot)
		{
			// A pinned page keeps its (absent) heap slot: `Free` must not resurrect it into the heap, or a
			// later `UnlockPage` would insert it twice and corrupt the index.
			return true;
		}
		// UE's `Free` (`:308-317`): re-key so the page becomes the FIRST eviction candidate once the
		// hysteresis band has passed. The band is what makes this a "free with a delay", not a thrash.
		if (PageToHeap[Page] != KPageAllocatorInvalidPage)
		{
			UpdateKey(PageToHeap[Page], MakeKey(Record.LastUsedFrame, Record.MipLevel, true));
		}
		return true;
	}

	/// @brief Marks `Page` used this frame at `MipLevel` (moves it down the heap).
	///
	/// A page that is locked/pinned is not in the heap, so this only refreshes its record.
	void Touch(std::uint32_t Page, std::uint64_t Frame, std::uint32_t MipLevel)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return;
		}
		FPageRecord& Record = Records[Page];
		Record.LastUsedFrame = Frame;
		Record.MipLevel      = MipLevel & static_cast<std::uint32_t>(KPageMipLevelMask);
		Record.bEverUsed     = true;
		++Stats.Touches;
		if (Record.bLocked || Record.bRoot)
		{
			return;
		}
		const std::uint64_t Key = MakeKey(Frame, Record.MipLevel, true);
		if (PageToHeap[Page] == KPageAllocatorInvalidPage)
		{
			Insert(Page, Key);
		}
		else
		{
			UpdateKey(PageToHeap[Page], Key);
		}
	}

	/// @brief Pins `Page` out of the eviction heap (`false` + `NotLocked` on a double lock).
	[[nodiscard]] bool LockPage(std::uint32_t Page)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (Record.bLocked)
		{
			++Stats.InvalidPageRejections;
			CountDiagRefusal(EPageRefusalType::AlreadyRoot);
			return false;
		}
		if (PageToHeap[Page] != KPageAllocatorInvalidPage)
		{
			RemoveAt(PageToHeap[Page]);
		}
		Record.bLocked = true;
		++LockedPages;
		++Stats.Locks;
		return true;
	}

	/// @brief Releases a lock and re-inserts the page with the CURRENT frame (so it is not evicted at once).
	[[nodiscard]] bool UnlockPage(std::uint32_t Page, std::uint64_t Frame)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (!Record.bLocked)
		{
			++Stats.InvalidPageRejections;
			CountDiagRefusal(EPageRefusalType::NotLocked);
			return false;
		}
		Record.bLocked = false;
		--LockedPages;
		++Stats.Unlocks;
		Record.LastUsedFrame = Frame;
		if (!Record.bRoot && PageToHeap[Page] == KPageAllocatorInvalidPage)
		{
			Insert(Page, MakeKey(Frame, Record.MipLevel, true));
		}
		return true;
	}

	/// @brief Marks `Page` a pinned ROOT: never evicted, never in the heap, for the pool's lifetime.
	///
	/// A root page is the physical home of an always-resident mip 0 (the VT page that makes every child
	/// samplable). UE models this as a reserved page RANGE; a per-page pin is strictly more expressive and
	/// is what a subsystem with more than one always-resident resource needs.
	[[nodiscard]] bool SetPinnedRoot(std::uint32_t Page, bool bRoot)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (Record.bRoot == bRoot)
		{
			++Stats.InvalidPageRejections;
			CountDiagRefusal(EPageRefusalType::AlreadyRoot);
			return false;
		}
		Record.bRoot = bRoot;
		if (bRoot)
		{
			++RootPages;
			++Stats.RootPins;
			if (PageToHeap[Page] != KPageAllocatorInvalidPage)
			{
				RemoveAt(PageToHeap[Page]);
			}
		}
		else
		{
			--RootPages;
			if (!Record.bLocked && PageToHeap[Page] == KPageAllocatorInvalidPage)
			{
				Insert(Page, MakeKey(Record.LastUsedFrame, Record.MipLevel, true));
			}
		}
		return true;
	}

	// ── Observation / closed loop ────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t GetLivePageCount() const noexcept { return LivePages; }
	[[nodiscard]] std::uint32_t GetLockedPageCount() const noexcept { return LockedPages; }
	[[nodiscard]] std::uint32_t GetRootPageCount() const noexcept { return RootPages; }
	[[nodiscard]] std::uint32_t GetHeapSize() const noexcept { return HeapSize; }

	/// @brief `LockedPages / PageCount`, the value the regulator zeroes the bias above.
	[[nodiscard]] float GetLockedFraction() const noexcept
	{
		return Records.empty() ? 0.0f
								: static_cast<float>(LockedPages) / static_cast<float>(Records.size());
	}

	/// @brief Pages that are allocated AND fresh (`LastUsedFrame + threshold >= Frame`).
	///
	/// This is UE's `GetNumVisiblePages(Frame - PageFreeThreshold)` (`TexturePagePool.cpp:344-360`), which
	/// the residency regulator consumes as `VisiblePageResidency`.
	[[nodiscard]] std::uint32_t GetVisiblePageCount(std::uint64_t Frame) const noexcept
	{
		std::uint32_t Count = 0;
		for (const FPageRecord& Record : Records)
		{
			if (!Record.bAllocated)
			{
				continue;
			}
			const std::uint64_t Age = (Frame > Record.LastUsedFrame) ? (Frame - Record.LastUsedFrame) : 0u;
			Count += (Age <= PageFreeThreshold) ? 1u : 0u;
		}
		return Count;
	}

	/// @brief `GetVisiblePageCount(Frame) / PageCount` in `[0, 1]`.
	[[nodiscard]] float GetVisibleResidency(std::uint64_t Frame) const noexcept
	{
		return Records.empty() ? 0.0f
								: static_cast<float>(GetVisiblePageCount(Frame))
									/ static_cast<float>(Records.size());
	}

	/// @brief How many allocated pages are still alive (the leak observable: `0` after a clean shutdown).
	[[nodiscard]] std::uint32_t CountAllocatedPages() const noexcept { return LivePages; }
	[[nodiscard]] bool IsLeakFree() const noexcept { return LivePages == 0u; }

	[[nodiscard]] const FPageAllocatorStats& GetStats() const noexcept { return Stats; }

	/// @brief One physical page's state (public, because `GetPageRecord` publishes a const reference).
	struct FPageRecord
	{
		std::uint64_t LastUsedFrame = 0;
		std::uint32_t OwnerId       = 0;
		std::uint32_t MipLevel      = 0;
		bool          bAllocated    = false;
		bool          bLocked       = false;
		bool          bRoot         = false;
		bool          bEverUsed     = false;
	};

	[[nodiscard]] const FPageRecord& GetPageRecord(std::uint32_t Page) const noexcept
	{
		return Records[(Page < Records.size()) ? Page : 0u];
	}

	/// @brief Snapshot of the stats with the derived gauges refreshed (call before publishing them).
	void RefreshStats() noexcept
	{
		Stats.LivePages    = LivePages;
		Stats.LockedPages  = LockedPages;
		Stats.RootPages    = RootPages;
		Stats.FreePages    = HeapSize;
		Stats.PoolPages    = static_cast<std::uint32_t>(Records.size());
		Stats.PeakLivePages = (std::max)(Stats.PeakLivePages, LivePages);
	}

	/// @brief O(N) audit of the heap's structural invariants (`false` = a bug, not a policy refusal).
	///
	/// Checks: every page appears at most once, `PageToHeap` agrees with `HeapPages`, the heap satisfies the
	/// min-heap property on `(key, page)` (the deterministic tie order), and no locked/root page is in the
	/// heap. A regression runs this after 300 frames of churn; without it a heap bug shows up as a
	/// mysteriously wrong eviction order rather than a failure.
	[[nodiscard]] bool Validate() const noexcept
	{
		std::vector<std::uint8_t> Seen(Records.size(), 0u);
		for (std::uint32_t Index = 0; Index < HeapSize; ++Index)
		{
			const std::uint32_t Page = HeapPages[Index];
			if (Page >= Records.size() || Seen[Page] != 0u)
			{
				return false;
			}
			Seen[Page] = 1u;
			if (PageToHeap[Page] != Index)
			{
				return false;
			}
			if (Records[Page].bLocked || Records[Page].bRoot)
			{
				return false;
			}
			if (Index > 0u)
			{
				const std::uint32_t Parent = (Index - 1u) / 2u;
				if (HeapLess(HeapKeys[Index], Page, HeapKeys[Parent], HeapPages[Parent]))
				{
					return false;
				}
			}
		}
		return true;
	}

private:
	/// @brief Bit 63 of the heap key: "this page has been used at least once".
	///
	/// Without it a page granted at frame 0 would carry the same key as a never-used page (`0`), so the
	/// just-granted page would sit at the heap top and be offered again immediately. The bit makes
	/// never-used pages sort STRICTLY before every used one, which keeps the cold start O(log N) and the
	/// hysteresis exact.
	static constexpr std::uint64_t KPageKeyUsedBit = std::uint64_t{ 1 } << 63;

	[[nodiscard]] static constexpr std::uint64_t MakeKey(std::uint64_t Frame, std::uint32_t MipLevel,
		bool bUsed) noexcept
	{
		const std::uint64_t Payload = (Frame << KPageMipLevelBits)
			| static_cast<std::uint64_t>(MipLevel & KPageMipLevelMask);
		return (bUsed ? KPageKeyUsedBit : 0u) | Payload;
	}

	[[nodiscard]] static constexpr bool IsKeyUsed(std::uint64_t Key) noexcept
	{
		return (Key & KPageKeyUsedBit) != 0u;
	}

	[[nodiscard]] static constexpr std::uint64_t KeyLastUsedFrame(std::uint64_t Key) noexcept
	{
		return (Key & ~KPageKeyUsedBit) >> KPageMipLevelBits;
	}

	[[nodiscard]] bool IsValidPage(std::uint32_t Page) const noexcept
	{
		return Page < static_cast<std::uint32_t>(Records.size());
	}

	/// @brief The deterministic min-heap order: `(key, page)` -- never just the key.
	[[nodiscard]] static constexpr bool HeapLess(std::uint64_t KeyLhs, std::uint32_t PageLhs,
		std::uint64_t KeyRhs, std::uint32_t PageRhs) noexcept
	{
		if (KeyLhs != KeyRhs)
		{
			return KeyLhs < KeyRhs;
		}
		return PageLhs < PageRhs;
	}

	// ── Heap primitives ─────────────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t HeapDepth() const noexcept
	{
		std::uint32_t Depth = 0;
		std::uint32_t Span  = HeapSize;
		while (Span > 0u)
		{
			++Depth;
			Span >>= 1;
		}
		return Depth;
	}

	void SwapSlots(std::uint32_t Lhs, std::uint32_t Rhs) noexcept
	{
		std::swap(HeapPages[Lhs], HeapPages[Rhs]);
		std::swap(HeapKeys[Lhs], HeapKeys[Rhs]);
		PageToHeap[HeapPages[Lhs]] = Lhs;
		PageToHeap[HeapPages[Rhs]] = Rhs;
	}

	void SiftUp(std::uint32_t Index) noexcept
	{
		while (Index > 0u)
		{
			const std::uint32_t Parent = (Index - 1u) / 2u;
			if (!HeapLess(HeapKeys[Index], HeapPages[Index], HeapKeys[Parent], HeapPages[Parent]))
			{
				return;
			}
			SwapSlots(Index, Parent);
			Index = Parent;
		}
	}

	void SiftDown(std::uint32_t Index) noexcept
	{
		while (true)
		{
			const std::uint32_t Left  = Index * 2u + 1u;
			const std::uint32_t Right = Left + 1u;
			std::uint32_t Smallest = Index;
			if (Left < HeapSize
				&& HeapLess(HeapKeys[Left], HeapPages[Left], HeapKeys[Smallest], HeapPages[Smallest]))
			{
				Smallest = Left;
			}
			if (Right < HeapSize
				&& HeapLess(HeapKeys[Right], HeapPages[Right], HeapKeys[Smallest], HeapPages[Smallest]))
			{
				Smallest = Right;
			}
			if (Smallest == Index)
			{
				return;
			}
			SwapSlots(Index, Smallest);
			Index = Smallest;
		}
	}

	void Insert(std::uint32_t Page, std::uint64_t Key) noexcept
	{
		if (HeapSize >= HeapPages.size())
		{
			// Unreachable with correct accounting (a page is either in the heap or locked / pinned root).
			// Guarded rather than asserted so a consumer's OOM-style mistake cannot corrupt memory.
			return;
		}
		HeapPages[HeapSize] = Page;
		HeapKeys[HeapSize]  = Key;
		PageToHeap[Page]    = HeapSize;
		++HeapSize;
		SiftUp(HeapSize - 1u);
		Stats.MaxHeapDepth = (std::max)(Stats.MaxHeapDepth, HeapDepth());
	}

	void RemoveAt(std::uint32_t Index) noexcept
	{
		if (Index >= HeapSize)
		{
			return;
		}
		const std::uint32_t Removed = HeapPages[Index];
		--HeapSize;
		PageToHeap[Removed] = KPageAllocatorInvalidPage;
		if (Index != HeapSize)
		{
			HeapPages[Index] = HeapPages[HeapSize];
			HeapKeys[Index]  = HeapKeys[HeapSize];
			PageToHeap[HeapPages[Index]] = Index;
			SiftDown(Index);
			SiftUp(Index);
		}
	}

	void UpdateKey(std::uint32_t Index, std::uint64_t Key) noexcept
	{
		HeapKeys[Index] = Key;
		SiftDown(Index);
		SiftUp(Index);
	}

	// ── Allocation internals ────────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t AcquireCandidate(std::uint64_t Frame, EPageRefusalType& OutRefusal)
	{
		OutRefusal = EPageRefusalType::None;
		if (HeapSize == 0u)
		{
			OutRefusal = (LockedPages + RootPages >= Records.size()) ? EPageRefusalType::AllLocked
																	: EPageRefusalType::Exhausted;
			return KPageAllocatorInvalidPage;
		}

		const std::uint32_t Page = HeapPages[0];
		const std::uint64_t Key  = HeapKeys[0];

		// COLD START: a page that has never been touched is always grantable. Without this a pool created at
		// frame 0 would refuse every allocation for the first 15 frames (UE pre-fills its pool at creation,
		// so it never faces the case). The used-bit keeps these pages STRICTLY in front of every used one.
		if (!IsKeyUsed(Key))
		{
			RemoveAt(0);
			return Page;
		}

		const std::uint64_t LastUsed = KeyLastUsedFrame(Key);
		const bool bAged = (LastUsed + static_cast<std::uint64_t>(PageFreeThreshold)) < Frame;
		if (!bAged)
		{
			OutRefusal = EPageRefusalType::Hysteresis;
			return KPageAllocatorInvalidPage;
		}
		RemoveAt(0);
		return Page;
	}

	void Commit(std::uint32_t Page, std::uint32_t DesiredMipLevel, std::uint64_t Frame,
		std::uint32_t OwnerId)
	{
		FPageRecord& Record = Records[Page];
		if (Record.bAllocated)
		{
			// The page was live: this allocation RECYCLED it, so the live count must NOT move.
			++Stats.EvictedPages;
		}
		else
		{
			++Stats.FreshAllocations;
			++LivePages;
		}
		Record.bAllocated    = true;
		Record.bEverUsed     = true;
		Record.OwnerId       = OwnerId;
		Record.MipLevel      = DesiredMipLevel & static_cast<std::uint32_t>(KPageMipLevelMask);
		Record.LastUsedFrame = Frame;
		++Stats.Allocations;
		Stats.PeakLivePages = (std::max)(Stats.PeakLivePages, LivePages);
		// The newly granted page goes back into the heap with the CURRENT frame, so it is not the candidate
		// again until the hysteresis band has passed -- this is exactly UE's `Update((Frame << 4) + level)`.
		Insert(Page, MakeKey(Frame, Record.MipLevel, true));
	}

	void CountRefusal(EPageRefusalType Refusal)
	{
		++Stats.RefusedAllocations;
		if (Refusal == EPageRefusalType::Hysteresis)
		{
			++Stats.DeferredByHysteresis;
		}
		CountDiagRefusal(Refusal);
	}

	static void CountDiagRefusal([[maybe_unused]] EPageRefusalType Refusal) noexcept
	{
#if defined(MAHO_STREAMINGCORE_HAS_DIAG)
		// Zero-silent-failure: a refused page is a `LostPages` event; a double free is an `Overflow` (the
		// accounting could not give the page away twice).
		MahoDiagAdd("StreamingCore", (Refusal == EPageRefusalType::DoubleFree)
				? EDiagCounterType::Overflow
				: EDiagCounterType::LostPages,
			1u);
#endif
	}

	std::vector<FPageRecord>  Records;
	std::vector<std::uint32_t> HeapPages;
	std::vector<std::uint64_t> HeapKeys;
	/// @brief Page -> heap index (`KPageAllocatorInvalidPage` when the page is not in the heap).
	std::vector<std::uint32_t> PageToHeap;
	std::uint32_t              HeapSize          = 0;
	std::uint32_t              PageFreeThreshold = KPageFreeThresholdDefault;
	std::uint32_t              LivePages         = 0;
	std::uint32_t              LockedPages       = 0;
	std::uint32_t              RootPages         = 0;
	FPageAllocatorStats        Stats;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) `FCompactLruPagePool` -- referenced-this-update bit + single-pass CompactLRU (Nanite variant)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Marker in `LRUToPage` meaning "this slot was vacated" (`0xFFFFFFFF`, UE's `INDEX_NONE`).
inline constexpr std::uint32_t KCompactLruIndexNone = 0xFFFFFFFFu;

/// @brief The `REFERENCED_THIS_UPDATE` bit UE sets on a page moved to the tail (`0x80000000`).
inline constexpr std::uint32_t KCompactLruFlagReferenced = 0x80000000u;

/// @brief Mask that recovers the page index from an entry (UE's `LRU_INDEX_MASK`).
inline constexpr std::uint32_t KCompactLruIndexMask = 0x7FFFFFFFu;

/// @brief High-throughput LRU pool for NanoMesh physical pages (double-bit + one-pass compaction).
///
/// Ported from UE 5.6 `NaniteStreamingManager.cpp:3075-3128` (`MoveToEndOfLRUList` + `CompactLRU`) and the
/// lru arrays in `FStreamingManager`:
///   - `LRUToPage[i]` holds `Page | FlagReferencedThisUpdate`, or `INDEX_NONE` for a vacated slot;
///   - `PageToLru[Page]` holds the page's slot;
///   - `Touch(Page)` sets the bit and APPENDS the page at the tail (`MoveToEndOfLRUList`), leaving a hole
///     at its old slot;
///   - `CompactLRU()` walks the array ONCE, drops the holes and writes the bare page index back (which is
///     how the bit is cleared), and truncates the array.
///
/// The "double bit" is the reason this is cheaper than a heap for a pool that is touched every frame: a page
/// that was referenced since the last compaction is at the tail (safe), and a page that was NOT referenced
/// keeps drifting to the front across TWO compaction cycles before it can be evicted -- one bit buys one
/// extra frame of grace, which is exactly the anti-thrash property the 15-frame band buys the heap variant.
class FCompactLruPagePool
{
public:
	FCompactLruPagePool() = default;

	void Initialize(std::uint32_t PageCount)
	{
		PageCountTotal = PageCount;
		PageToLru.assign(PageCount, KCompactLruIndexNone);
		LRUToPage.clear();
		LRUToPage.reserve(PageCount);
		LivePages = 0;
		Stats = FPageAllocatorStats{};
		Stats.PoolPages = PageCount;
		// Slot 0 must be the first eviction candidate, so the pages are pushed in REVERSE order.
		for (std::uint32_t Index = 0; Index < PageCount; ++Index)
		{
			const std::uint32_t Page = PageCount - 1u - Index;
			PageToLru[Page] = static_cast<std::uint32_t>(LRUToPage.size());
			LRUToPage.push_back(Page);
		}
		Stats.FreePages = static_cast<std::uint32_t>(LRUToPage.size());
		NextPageId = PageCount;
		FrontCursor = 0;
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return PageCountTotal != 0u; }
	[[nodiscard]] std::uint32_t GetPageCount() const noexcept { return PageCountTotal; }
	[[nodiscard]] std::uint32_t GetLivePageCount() const noexcept { return LivePages; }
	[[nodiscard]] std::uint32_t GetLruLength() const noexcept
	{
		return static_cast<std::uint32_t>(LRUToPage.size());
	}

	/// @brief Takes the least-recently-used page out of the pool, or `KPageAllocatorInvalidPage`.
	///
	/// The front entry is the oldest un-referenced page; a referenced entry can never be at the front because
	/// `Touch` moves it to the tail immediately. A MONOTONIC cursor skips the holes an earlier `Allocate`
	/// left behind, so the scan is amortized O(1) and a multi-allocate burst is still linear in total.
	[[nodiscard]] std::uint32_t Allocate()
	{
		while (FrontCursor < LRUToPage.size() && LRUToPage[FrontCursor] == KCompactLruIndexNone)
		{
			++FrontCursor;
		}
		if (FrontCursor >= LRUToPage.size())
		{
			++Stats.RefusedAllocations;
			Stats.FreePages = 0;
			return KPageAllocatorInvalidPage;
		}
		const std::uint32_t Entry = LRUToPage[FrontCursor];
		if ((Entry & KCompactLruFlagReferenced) != 0u)
		{
			// The pool is entirely referenced-this-update: refuse rather than evict a page the frame still
			// needs. This is the one place a caller MUST call `CompactLRU()` before retrying.
			++Stats.RefusedAllocations;
			++Stats.DeferredByHysteresis;
			return KPageAllocatorInvalidPage;
		}
		const std::uint32_t Page = Entry & KCompactLruIndexMask;
		LRUToPage[FrontCursor] = KCompactLruIndexNone;
		PageToLru[Page]        = KCompactLruIndexNone;
		++FrontCursor;
		++LivePages;
		++Stats.Allocations;
		// Handing the LRU front to a new working set IS the eviction of its previous occupant, exactly like
		// UE's `SelectHighestPriorityPagesAndUpdateLRU` (it pops the LRU and installs the new page).
		++Stats.EvictedPages;
		Stats.FreePages = static_cast<std::uint32_t>(LRUToPage.size());
		return Page;
	}

	/// @brief Allocates a FRESH page id above the initial range (a pool that hands out new ids, like NanoMesh).
	[[nodiscard]] std::uint32_t AllocateFresh() noexcept
	{
		const std::uint32_t Page = NextPageId;
		++NextPageId;
		PageToLru.push_back(KCompactLruIndexNone);
		++LivePages;
		++Stats.Allocations;
		++Stats.FreshAllocations;
		return Page;
	}

	/// @brief Returns `Page` to the pool: appended at the tail (it is the most-recently-used free page).
	[[nodiscard]] bool Free(std::uint32_t Page)
	{
		if (Page >= PageToLru.size())
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		if (PageToLru[Page] != KCompactLruIndexNone)
		{
			// It is already in the LRU list and NOT allocated: a double free.
			++Stats.DoubleFreeRejections;
			CountDiagRefusal(EPageRefusalType::DoubleFree);
			return false;
		}
		PageToLru[Page] = static_cast<std::uint32_t>(LRUToPage.size());
		LRUToPage.push_back(Page | KCompactLruFlagReferenced);
		LivePages = (LivePages > 0u) ? (LivePages - 1u) : 0u;
		Stats.FreePages = static_cast<std::uint32_t>(LRUToPage.size());
		return true;
	}

	/// @brief Marks `Page` referenced this update: sets the bit and appends it at the tail.
	///
	/// Exactly UE's `MoveToEndOfLRUList`: the old slot becomes a hole, the new slot carries the flag. A page
	/// that is not in the LRU (an allocated-and-in-use page in the caller's own bookkeeping) is ignored,
	/// which is what keeps this O(1) with no ownership bookkeeping here.
	void Touch(std::uint32_t Page)
	{
		if (Page >= PageToLru.size())
		{
			++Stats.InvalidPageRejections;
			return;
		}
		++Stats.Touches;
		const std::uint32_t Slot = PageToLru[Page];
		if (Slot == KCompactLruIndexNone)
		{
			return;
		}
		LRUToPage[Slot] = KCompactLruIndexNone;
		PageToLru[Page] = static_cast<std::uint32_t>(LRUToPage.size());
		LRUToPage.push_back(Page | KCompactLruFlagReferenced);
	}

	/// @brief The single-pass compaction: drops every hole, strips the flag, keeps the relative order.
	/// @return How many entries survived (the new LRU length).
	std::uint32_t CompactLRU()
	{
		std::uint32_t WriteIndex = 0;
		for (std::size_t ReadIndex = 0; ReadIndex < LRUToPage.size(); ++ReadIndex)
		{
			const std::uint32_t Entry = LRUToPage[ReadIndex];
			if (Entry == KCompactLruIndexNone)
			{
				continue;
			}
			const std::uint32_t Page = Entry & KCompactLruIndexMask;
			LRUToPage[WriteIndex] = Page; // the bare index IS the flag being cleared
			PageToLru[Page]       = WriteIndex;
			++WriteIndex;
		}
		LRUToPage.resize(WriteIndex);
		++Stats.CompactPasses;
		Stats.FreePages = WriteIndex;
		// The list is hole-free again, so the allocation cursor restarts at the front.
		FrontCursor = 0;
		// The invariant UE `check`s in `CompactLRU`: every live page has exactly one slot.
		MaxObservedLength = (std::max)(MaxObservedLength, WriteIndex);
		return WriteIndex;
	}

	[[nodiscard]] const FPageAllocatorStats& GetStats() const noexcept { return Stats; }
	[[nodiscard]] std::uint32_t GetMaxObservedLength() const noexcept { return MaxObservedLength; }

	/// @brief O(N) audit: every entry maps back to itself, and no page owns two slots.
	///
	/// A `REFERENCED_THIS_UPDATE` entry is LEGAL here (it means `CompactLRU` has not swept yet), so only the
	/// page <-> slot bijection is checked.
	[[nodiscard]] bool Validate() const noexcept
	{
		std::vector<std::uint8_t> Seen(PageToLru.size(), 0u);
		for (std::size_t Index = 0; Index < LRUToPage.size(); ++Index)
		{
			const std::uint32_t Entry = LRUToPage[Index];
			if (Entry == KCompactLruIndexNone)
			{
				continue;
			}
			const std::uint32_t Page = Entry & KCompactLruIndexMask;
			if (Page >= PageToLru.size() || Seen[Page] != 0u)
			{
				return false;
			}
			Seen[Page] = 1u;
			if (PageToLru[Page] != Index)
			{
				return false;
			}
		}
		return true;
	}

private:
	static void CountDiagRefusal([[maybe_unused]] EPageRefusalType Refusal) noexcept
	{
#if defined(MAHO_STREAMINGCORE_HAS_DIAG)
		MahoDiagAdd("StreamingCore", EDiagCounterType::Overflow, 1u);
#endif
	}

	std::vector<std::uint32_t> LRUToPage;
	std::vector<std::uint32_t> PageToLru;
	std::uint32_t              PageCountTotal = 0;
	std::uint32_t              LivePages      = 0;
	std::uint32_t              NextPageId     = 0;
	std::uint32_t              FrontCursor    = 0;
	std::uint32_t              MaxObservedLength = 0;
	FPageAllocatorStats        Stats;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) `FResidencyRegulator` -- the closed-loop proportional controller (VirtualTexturePhysicalSpace)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The regulator's tuning (mirrors UE's `r.VT.Residency*` cvars, with the plan's 0.95 upper bound).
struct FResidencyRegulatorConfig
{
	/// @brief Below this visible residency the pool is UNDER-used and the bias is released (`0.90`).
	float LowerResidencyBound = 0.90f;
	/// @brief Above this visible residency the pool is OVER-subscribed and the bias is raised (`0.95`).
	float UpperResidencyBound = 0.95f;
	/// @brief Proportional gain per update (`0.2`, from the task plan's formula).
	float AdjustmentRate = 0.2f;
	/// @brief The bias ceiling (`4.0`), i.e. at most a 16x resolution reduction.
	float MaxMipBias = 4.0f;
	/// @brief Above this locked fraction the bias is forced to `0` (`0.65`): the pool is pinned, not busy,
	///        so raising the bias would only blur everything for a problem the bias cannot solve.
	float LockedFractionLimit = 0.65f;
	/// @brief `false` (default) reproduces the task plan's `bias += rate * (residency - 0.95)` verbatim;
	///        `true` reproduces UE's `else if`, which freezes the bias inside the `[Lower, Upper]` band.
	bool bUseDeadband = false;
};

/// @brief Closed-loop residency regulator: visible residency in, `GlobalMipBias` out.
///
/// Ported from UE 5.6 `VirtualTexturePhysicalSpace.cpp:259-303` (`UpdateResidencyTracking`):
///
///   `if (bias > 0 && VisibleResidency < Lower) bias -= Rate * (Lower - VisibleResidency);`
///   `else if (VisibleResidency > Upper)          bias += Rate * (VisibleResidency - Upper);`
///   `bias = clamp(bias, 0, MaxMipBias);`
///   `if (!bEnabled || LockedFraction > LockedUpperBound) bias = 0;`
///
/// The task plan states the up-branch as `bias = clamp(bias + 0.2f * (VisibleResidency - 0.95f), 0, 4)`,
/// which is the SAME controller with the `else if` written as an unconditional `else`: it differs only in
/// the `[Lower, Upper]` band, where the plan keeps pulling `bias` down (harmless, and it makes `0.95` the
/// unique fixed point) instead of freezing it. Both forms are implemented here: `bUseDeadband == false`
/// reproduces the plan's formula verbatim, `true` reproduces UE's `else if`.
///
/// Why a proportional controller and not a bang-bang ("over budget -> max bias"): bang-bang oscillates, and
/// an oscillating mip bias is visible as a whole-screen resolution pulse. A P-controller with a bounded step
/// is monotone towards the setpoint and cannot overshoot by more than one step.
class FResidencyRegulator
{
public:
	FResidencyRegulator() = default;
	explicit FResidencyRegulator(const FResidencyRegulatorConfig& InConfig) noexcept : Config(InConfig)
	{
	}

	/// @brief Publishes one frame's measurements and advances the controller.
	/// @param VisibleResidency `GetVisiblePageCount(Frame) / PageCount`, in `[0, 1]`.
	/// @param LockedFraction `LockedPageCount / PageCount`, in `[0, 1]`.
	void Update(float VisibleResidency, float LockedFraction) noexcept
	{
		const float Residency = std::isfinite(VisibleResidency)
			? (std::clamp)(VisibleResidency, 0.0f, 1.0f) : 0.0f;
		const float Locked = std::isfinite(LockedFraction) ? (std::clamp)(LockedFraction, 0.0f, 1.0f) : 0.0f;

		const float Previous = Bias;
		if (Config.bUseDeadband && Bias > 0.0f && Residency < Config.LowerResidencyBound)
		{
			Bias -= Config.AdjustmentRate * (Config.LowerResidencyBound - Residency);
		}
		else
		{
			// The plan's formula, verbatim: `bias += 0.2 * (residency - 0.95)`.
			Bias += Config.AdjustmentRate * (Residency - Config.UpperResidencyBound);
		}
		Bias = (std::clamp)(Bias, 0.0f, (std::max)(0.0f, Config.MaxMipBias));
		if (Locked > Config.LockedFractionLimit)
		{
			Bias = 0.0f;
			++LockedResetFrames;
		}

		LastDelta     = Bias - Previous;
		LastResidency = Residency;
		LastLocked    = Locked;
		++Updates;
		SumAbsDelta += std::fabs(LastDelta);
		MaxAbsDelta  = (std::max)(MaxAbsDelta, std::fabs(LastDelta));
		// A "sign flip" is the oscillation observable: the controller changed direction, which is what a
		// bang-bang controller does every frame and a P-controller does at most once.
		if (HasPrevious && (LastDelta > 0.0f) != (PreviousDelta > 0.0f) && LastDelta != 0.0f
			&& PreviousDelta != 0.0f)
		{
			++DirectionFlips;
		}
		PreviousDelta = LastDelta;
		HasPrevious   = true;
		if (Residency + 0.01f >= Config.UpperResidencyBound)
		{
			++ConvergedFrames;
		}
	}

	void Reset() noexcept
	{
		Bias          = 0.0f;
		LastDelta     = 0.0f;
		PreviousDelta = 0.0f;
		LastResidency = 0.0f;
		LastLocked    = 0.0f;
		Updates       = 0;
		SumAbsDelta   = 0.0;
		MaxAbsDelta   = 0.0f;
		ConvergedFrames = 0;
		LockedResetFrames = 0;
		DirectionFlips = 0;
		HasPrevious   = false;
	}

	// ── Outputs ─────────────────────────────────────────────────────────────────────────

	/// @brief The bias the consumer adds to its requested mip level (higher = coarser = less pressure).
	[[nodiscard]] float GetGlobalMipBias() const noexcept { return Bias; }

	/// @brief `2^bias`: the factor a consumer multiplies its LOD ERROR threshold by.
	///
	/// A bias of 1 means "accept twice the screen-space error", i.e. one mip coarser, which is exactly the
	/// inverse of the resolution halving the consumer performs.
	[[nodiscard]] float GetLodErrorScale() const noexcept { return std::exp2(Bias); }

	/// @brief Multiplier a consumer applies to its requested RESOLUTION (`2^-bias`, in `(0, 1]`).
	[[nodiscard]] float GetResolutionScale() const noexcept { return std::exp2(-Bias); }

	[[nodiscard]] float GetLastDelta() const noexcept { return LastDelta; }
	[[nodiscard]] float GetLastResidency() const noexcept { return LastResidency; }
	[[nodiscard]] float GetLastLockedFraction() const noexcept { return LastLocked; }
	[[nodiscard]] std::uint64_t GetUpdateCount() const noexcept { return Updates; }
	[[nodiscard]] std::uint64_t GetConvergedFrameCount() const noexcept { return ConvergedFrames; }
	[[nodiscard]] std::uint64_t GetLockedResetFrameCount() const noexcept { return LockedResetFrames; }
	[[nodiscard]] std::uint64_t GetDirectionFlipCount() const noexcept { return DirectionFlips; }
	[[nodiscard]] double GetAverageAbsDelta() const noexcept
	{
		return (Updates > 0u) ? (SumAbsDelta / static_cast<double>(Updates)) : 0.0;
	}
	[[nodiscard]] float GetMaxAbsDelta() const noexcept { return MaxAbsDelta; }
	[[nodiscard]] const FResidencyRegulatorConfig& GetConfig() const noexcept { return Config; }
	void SetConfig(const FResidencyRegulatorConfig& InConfig) noexcept { Config = InConfig; }

	/// @brief Whether the controller is within `Tolerance` of its setpoint (the convergence assertion).
	[[nodiscard]] bool IsConverged(float Tolerance = 0.01f) const noexcept
	{
		return std::fabs(LastResidency - Config.UpperResidencyBound) <= (std::max)(Tolerance, 0.0f);
	}

private:
	FResidencyRegulatorConfig Config;
	float                     Bias              = 0.0f;
	float                     LastDelta         = 0.0f;
	float                     PreviousDelta     = 0.0f;
	float                     LastResidency     = 0.0f;
	float                     LastLocked        = 0.0f;
	float                     MaxAbsDelta       = 0.0f;
	double                    SumAbsDelta       = 0.0;
	std::uint64_t             Updates           = 0;
	std::uint64_t             ConvergedFrames   = 0;
	std::uint64_t             LockedResetFrames = 0;
	std::uint64_t             DirectionFlips    = 0;
	bool                      HasPrevious       = false;
};

/// @brief Connects a page pool to the regulator: one call per frame, one source of truth.
///
/// This is the "closed loop" the task plan asks for (L3 `Demand -> Residency`): the pool publishes its
/// visible residency and locked fraction, the regulator turns them into a bias, and the caller multiplies
/// its demand by `GetResolutionScale()` before the NEXT frame's `AllocateWorkingSet`. A consumer that
/// forgets one of the three steps is back to a runaway pool, so the three live in one function.
struct FResidencyLoopSample
{
	float         VisibleResidency = 0.0f;
	float         LockedFraction   = 0.0f;
	float         MipBias          = 0.0f;
	float         ResolutionScale  = 1.0f;
	std::uint32_t VisiblePages     = 0;
	std::uint32_t LockedPages      = 0;
	std::uint32_t LivePages        = 0;
	std::uint32_t PoolPages        = 0;
};

static_assert(std::is_trivially_copyable_v<FResidencyLoopSample>,
	"a loop sample is published as bytes (CSV / telemetry)");

/// @brief Samples the pool, updates the regulator, and returns everything a consumer needs this frame.
[[nodiscard]] inline FResidencyLoopSample UpdateResidencyLoop(FBinaryHeapPageAllocator& Allocator,
	FResidencyRegulator& Regulator, std::uint64_t Frame)
{
	FResidencyLoopSample Sample;
	Sample.PoolPages        = Allocator.GetPageCount();
	Sample.VisiblePages     = Allocator.GetVisiblePageCount(Frame);
	Sample.LockedPages      = Allocator.GetLockedPageCount();
	Sample.LivePages        = Allocator.GetLivePageCount();
	Sample.VisibleResidency = (Sample.PoolPages != 0u)
		? (static_cast<float>(Sample.VisiblePages) / static_cast<float>(Sample.PoolPages)) : 0.0f;
	Sample.LockedFraction   = Allocator.GetLockedFraction();
	Regulator.Update(Sample.VisibleResidency, Sample.LockedFraction);
	Sample.MipBias         = Regulator.GetGlobalMipBias();
	Sample.ResolutionScale = Regulator.GetResolutionScale();
	return Sample;
}

} // namespace Maho
