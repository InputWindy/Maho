/// @file
/// @brief The CPU half of the Wave-3 streaming rework (NM-04 / NM-05): the O(1) `Cluster -> Page` map, the
///        page-range request fold with parent-page closure, the dirty-range list, the BATCHED install plan and
///        the asynchronous read queue.
///
/// WHAT WAS WRONG (the gap report's NM-04 / NM-05 evidence)
///   * `RefreshStreamingRangeFlags` asked `FindPageOfCluster` for EVERY cluster AND for every member of every
///     cluster's generating group: `O(Clusters x Groups x Pages)` linear scans on the frame thread.
///   * the request fold was a double `O(n^2)` scan of "all assets x all pending pages", with no priority, no
///     range merge and no parent propagation -- so the LRU could evict a page the next frame needed (thrash),
///     and a fine page could arrive before its coarse parent (a one-frame hole).
///   * pages were installed and evicted one at a time, in arrival order: an install could reuse a window an
///     uninstall had not finished releasing, and every residency change re-uploaded the WHOLE range table
///     (`10k clusters x 80 B == 800 KB` per page change).
///
/// WHAT THIS HEADER PROVIDES (each item is a pure function of its inputs, so it is testable without a device)
///   1. `FClusterToPageMap`   -- one `std::vector<u32>` built once per asset from its page table: O(1) lookup.
///   2. `FPageParentClosure`  -- per page, the PARENT page (the page that holds a cluster which generated this
///                               page's clusters), so a request can publish the `Priority + 1` closure UE
///                               documents (`NaniteStreamingManager.cpp:2980-3073`).
///   3. `FStreamingRequestFold` -- a `TUniquePageList`-based dedupe: one entry per page, the strongest
///                               priority wins, the parent travels at `Priority + 1`, and the sorted order is
///                               the consumption order (highest priority first).
///   4. `FDirtyRangeList`     -- ascending, merged `[First, Count)` runs: what `UploadStreamingRanges` uploads
///                               instead of the whole table.
///   5. `FStreamingInstallPlan` -- "ALL uninstalls before ANY install" plus per-key last-writer-wins, the two
///                               ordering rules of `NaniteStreamingManager.cpp:1942-2060`.
///   6. `FStreamingReadQueue` -- one `FTaskSystem` job per `ReadFileRange`, collected on a LATER frame. No
///                               private thread pool, and NO disk IO on the recording thread.
#pragma once

#include <NanoMesh/INanoMesh.h>
#include <StreamingCore/PageAllocator.h>
#include <StreamingCore/StreamingFeedback.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Maho::GPUDrivenStreaming
{

/// @brief The `Page` sentinel of "no page" (`O(1)` lookups answer it).
inline constexpr std::uint32_t KStreamNoPage = 0xFFFFFFFFu;

/// @brief How many distinct pages one frame's request fold can hold (UE's `MaxPendingPages` is 128; the fold is
///        larger on purpose because it dedupes BEFORE the pending budget is applied).
inline constexpr std::uint32_t KStreamMaxFoldPages = 4096u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The O(1) cluster -> page map
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `Clusters.size()` entries, each the ONE page that owns that cluster (NM-05).
///
/// The page table partitions the cluster table into disjoint, ASCENDING runs, so the map can be filled by
/// walking the runs once. A cluster outside every run maps to `KStreamNoPage`, which a consumer must treat as
/// "never resident" rather than "page 0".
class FClusterToPageMap
{
public:
	/// @brief Rebuilds the map from the asset's page table. Returns `false` for a page table that does not
	///        tile the cluster range (a corrupt asset: the caller must reject it, not guess).
	[[nodiscard]] bool Build(std::uint32_t ClusterCount, std::span<const FNanoMeshPageDesc> Pages)
	{
		ClusterToPage.assign(ClusterCount, KStreamNoPage);
		if (ClusterCount == 0u)
		{
			return Pages.empty();
		}
		std::uint32_t Covered = 0u;
		for (const FNanoMeshPageDesc& Page : Pages)
		{
			if (Page.ClusterCount == 0u)
			{
				continue;
			}
			if (Page.FirstCluster >= ClusterCount || Page.ClusterCount > ClusterCount - Page.FirstCluster)
			{
				return false;
			}
			for (std::uint32_t Offset = 0; Offset < Page.ClusterCount; ++Offset)
			{
				std::uint32_t& Entry = ClusterToPage[static_cast<std::size_t>(Page.FirstCluster) + Offset];
				if (Entry != KStreamNoPage)
				{
					return false; // overlapping runs are not a legal page table
				}
				Entry = Page.PageIndex;
				++Covered;
			}
		}
		return Covered == ClusterCount;
	}

	/// @brief The page that owns `Cluster` (`KStreamNoPage` when the cluster is not paged).
	[[nodiscard]] std::uint32_t Find(std::uint32_t Cluster) const noexcept
	{
		return (Cluster < ClusterToPage.size()) ? ClusterToPage[Cluster] : KStreamNoPage;
	}

	[[nodiscard]] bool IsEmpty() const noexcept { return ClusterToPage.empty(); }
	[[nodiscard]] std::size_t GetSize() const noexcept { return ClusterToPage.size(); }

	/// @brief How many clusters the map really resolved (a coverage proof for the test).
	[[nodiscard]] std::uint32_t GetCoveredCount() const noexcept
	{
		std::uint32_t Covered = 0u;
		for (const std::uint32_t Page : ClusterToPage)
		{
			Covered += (Page != KStreamNoPage) ? 1u : 0u;
		}
		return Covered;
	}

private:
	std::vector<std::uint32_t> ClusterToPage;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The parent-page closure
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Per page, the page that must be resident BEFORE it (`KStreamNoPage` for a root page).
///
/// The parent of a page is the page of a cluster that GENERATED one of its clusters: `FNanoCluster::GroupId`
/// names the group a cluster is a child of, and a cluster whose `GeneratingGroupId` equals that group is the
/// parent representation. The walk is O(`Clusters`) with the O(1) page map, and it is deterministic because it
/// takes the FIRST generating cluster in ascending index order.
class FPageParentClosure
{
public:
	/// @brief Builds the closure. `Pages` and `ClusterToPage` must come from the same asset.
	void Build(const FNanoMeshAsset& Asset, const FClusterToPageMap& ClusterToPage)
	{
		ParentPage.assign(Asset.Pages.size(), KStreamNoPage);
		// `Group -> parent cluster` (first generating cluster in ascending order).
		std::vector<std::uint32_t> GroupParentCluster(Asset.Groups.size(), 0xFFFFFFFFu);
		for (std::uint32_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
		{
			const std::uint32_t Group = Asset.Clusters[Cluster].GeneratingGroupId;
			if (Group < GroupParentCluster.size() && GroupParentCluster[Group] == 0xFFFFFFFFu)
			{
				GroupParentCluster[Group] = Cluster;
			}
		}
		for (std::uint32_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
		{
			const std::uint32_t OwnPage = ClusterToPage.Find(Cluster);
			if (OwnPage == KStreamNoPage || OwnPage >= ParentPage.size())
			{
				continue;
			}
			const std::uint32_t Group = Asset.Clusters[Cluster].GroupId;
			if (Group >= GroupParentCluster.size())
			{
				continue; // a top-level cluster: its page is as coarse as the asset gets
			}
			const std::uint32_t ParentCluster = GroupParentCluster[Group];
			if (ParentCluster == 0xFFFFFFFFu)
			{
				continue;
			}
			const std::uint32_t ParentOfParent = ClusterToPage.Find(ParentCluster);
			if (ParentOfParent == KStreamNoPage || ParentOfParent == OwnPage || ParentPage[OwnPage] != KStreamNoPage)
			{
				continue; // resolved once, in ascending cluster order: deterministic and idempotent
			}
			ParentPage[OwnPage] = ParentOfParent;
		}
	}

	[[nodiscard]] std::uint32_t Find(std::uint32_t Page) const noexcept
	{
		return (Page < ParentPage.size()) ? ParentPage[Page] : KStreamNoPage;
	}

	[[nodiscard]] std::size_t GetSize() const noexcept { return ParentPage.size(); }

private:
	std::vector<std::uint32_t> ParentPage;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The request fold (dedupe + priority + parent closure)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Folds one frame's raw feedback hits into UNIQUE page requests with a priority and a parent closure.
///
/// The storage is `Maho::TUniquePageList` (the shared StreamingCore base), which is allocation-free and returns
/// `false` + `OverflowCount++` instead of silently dropping a page when it is full.
class FStreamingRequestFold
{
public:
	/// @brief The raw hit that arrives from the GPU feedback buffer (`(AssetId << 16) | PageIndex` + a count).
	struct FHit
	{
		std::uint32_t Page     = KStreamNoPage;
		std::uint32_t HitCount = 1u;
		std::uint32_t ParentPage = KStreamNoPage;
	};

	/// @brief The strongest priority a non-parent request may carry (the reserved tail is the closure's room).
	static constexpr std::uint32_t KMaxPriority = KStreamingMaxPriorityBeforeParents;

	/// @brief Resets the fold (once per frame).
	void Reset() noexcept
	{
		Pages.Reset();
		MergedHits = 0u;
		RejectedByCapacity = 0u;
	}

	/// @brief Adds one hit. `true` when the fold accepted it (a duplicate only accumulates).
	[[nodiscard]] bool Add(const FHit& Hit) noexcept
	{
		if (Hit.Page == KStreamNoPage)
		{
			return false;
		}
		++MergedHits;
		const std::uint32_t Priority = QuantizePriority(Hit.HitCount);
		const bool bAdded = Pages.AddWithParentClosure(Hit.Page, Priority, Hit.ParentPage, Hit.HitCount);
		if (!bAdded)
		{
			++RejectedByCapacity;
		}
		return bAdded;
	}

	/// @brief The pages in CONSUMPTION order: strongest priority first, ties by page index (deterministic).
	[[nodiscard]] std::size_t BuildConsumptionOrder(std::vector<std::uint32_t>& OutOrder) const
	{
		OutOrder.assign(Pages.GetNumPages(), 0u);
		if (OutOrder.empty())
		{
			return 0u;
		}
		const auto Order = Pages.BuildSortedOrder(std::span<std::uint32_t>(OutOrder.data(), OutOrder.size()));
		return Order;
	}

	[[nodiscard]] std::uint32_t GetUniquePages() const noexcept { return Pages.GetNumPages(); }
	[[nodiscard]] std::uint32_t GetMergedHits() const noexcept { return MergedHits; }
	[[nodiscard]] std::uint32_t GetRejectedByCapacity() const noexcept { return RejectedByCapacity; }
	[[nodiscard]] std::uint32_t GetParentPromotions() const noexcept { return Pages.GetParentPromotions(); }
	[[nodiscard]] const TUniquePageList<KStreamMaxFoldPages, KStreamMaxFoldPages * 2u>& GetPages() const noexcept
	{
		return Pages;
	}

	/// @brief `1 + hitCount`, clamped below the parent-reserved band (`Priority + 1` must stay representable).
	[[nodiscard]] static std::uint32_t QuantizePriority(std::uint32_t HitCount) noexcept
	{
		const std::uint32_t Value = 1u + (std::min)(HitCount, 1024u);
		return (std::min)(Value, KMaxPriority - 1u);
	}

private:
	TUniquePageList<KStreamMaxFoldPages, KStreamMaxFoldPages * 2u> Pages;
	std::uint32_t MergedHits         = 0u;
	std::uint32_t RejectedByCapacity = 0u;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The dirty range list (what a residency change really has to re-upload)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One INCLUSIVE run `[FirstRangeId, FirstRangeId + Count)` of the range table.
struct FDirtyRange
{
	std::uint32_t FirstRangeId = 0u;
	std::uint32_t Count        = 0u;
};

/// @brief Ascending, merged runs of changed range records (NM-05: "only upload the dirty range").
///
/// A page install changes exactly `Page.ClusterCount` records, and those records are contiguous (the page table
/// partitions the cluster table), so a batch of N pages becomes at most N runs -- merged when adjacent. The
/// previous implementation uploaded the whole `ClusterCount` array on EVERY change.
class FDirtyRangeList
{
public:
	void Clear() noexcept
	{
		Ranges.clear();
		AddedRecords = 0u;
	}

	/// @brief Adds one run. `Count == 0` is a no-op.
	void Add(std::uint32_t FirstRangeId, std::uint32_t Count)
	{
		if (Count == 0u)
		{
			return;
		}
		AddedRecords += Count;
		if (!Ranges.empty())
		{
			FDirtyRange& Last = Ranges.back();
			const std::uint64_t LastEnd = static_cast<std::uint64_t>(Last.FirstRangeId) + Last.Count;
			if (static_cast<std::uint64_t>(FirstRangeId) >= Last.FirstRangeId
				&& static_cast<std::uint64_t>(FirstRangeId) <= LastEnd)
			{
				// Overlapping or adjacent: extend (the merge is what keeps a batch O(1) uploads).
				const std::uint64_t NewEnd = (std::max)(LastEnd,
					static_cast<std::uint64_t>(FirstRangeId) + Count);
				Last.Count = static_cast<std::uint32_t>(NewEnd - Last.FirstRangeId);
				return;
			}
		}
		Ranges.push_back(FDirtyRange{ FirstRangeId, Count });
	}

	/// @brief Sorts and merges every run (call once after the batch, before uploading).
	void Finalize()
	{
		if (Ranges.size() < 2u)
		{
			return;
		}
		std::sort(Ranges.begin(), Ranges.end(), [](const FDirtyRange& Lhs, const FDirtyRange& Rhs)		{
			return Lhs.FirstRangeId < Rhs.FirstRangeId;
		});
		std::vector<FDirtyRange> Merged;
		Merged.reserve(Ranges.size());
		for (const FDirtyRange& Range : Ranges)
		{
			if (!Merged.empty())
			{
				FDirtyRange& Last = Merged.back();
				const std::uint64_t LastEnd = static_cast<std::uint64_t>(Last.FirstRangeId) + Last.Count;
				if (static_cast<std::uint64_t>(Range.FirstRangeId) <= LastEnd)
				{
					const std::uint64_t NewEnd = (std::max)(LastEnd,
						static_cast<std::uint64_t>(Range.FirstRangeId) + Range.Count);
					Last.Count = static_cast<std::uint32_t>(NewEnd - Last.FirstRangeId);
					continue;
				}
			}
			Merged.push_back(Range);
		}
		Ranges = std::move(Merged);
	}

	[[nodiscard]] std::uint32_t GetRunCount() const noexcept
	{
		return static_cast<std::uint32_t>(Ranges.size());
	}

	/// @brief Records the list covers after merging (the bytes a delta upload costs / `sizeof(range)`).
	[[nodiscard]] std::uint64_t GetUploadedRecords() const noexcept
	{
		std::uint64_t Total = 0u;
		for (const FDirtyRange& Range : Ranges)
		{
			Total += Range.Count;
		}
		return Total;
	}

	/// @brief Records that were ADDED before merging (diagnostics: how much a batch coalesced).
	[[nodiscard]] std::uint64_t GetAddedRecords() const noexcept { return AddedRecords; }

	[[nodiscard]] std::span<const FDirtyRange> GetRanges() const noexcept
	{
		return std::span<const FDirtyRange>(Ranges.data(), Ranges.size());
	}

private:
	std::vector<FDirtyRange> Ranges;
	std::uint64_t            AddedRecords = 0u;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The batched install plan (ALL uninstalls before ANY install; last writer wins)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One page-level residency change of a batch.
struct FPageChange
{
	std::uint32_t AssetSlot = 0u; ///< Index into the module's per-asset array (its `AssetId` is inside).
	std::uint32_t PageIndex = 0u;
};

/// @brief The ordered ops of one streaming batch (`NaniteStreamingManager.cpp:1942-2060`).
///
/// The two rules, and why they are not optional:
///   * **ALL uninstalls run before ANY install.** An install writes the range records of its page; an uninstall
///     clears them. If an install ran first, the uninstall of a page that was ALSO installed this frame would
///     clear the fresh records (a silently invisible page).
///   * **Last writer wins per (asset, page).** A page that was requested, evicted and requested again in one
///     batch must be installed ONCE, with the LAST request's data -- not twice.
class FStreamingInstallPlan
{
public:
	void Clear() noexcept
	{
		Uninstalls.clear();
		Installs.clear();
	}

	/// @brief Records "install this page". A duplicate is folded into the LAST occurrence.
	void AddInstall(const FPageChange& Change)
	{
		for (FPageChange& Existing : Installs)
		{
			if (Existing.AssetSlot == Change.AssetSlot && Existing.PageIndex == Change.PageIndex)
			{
				Existing = Change; // last writer wins (and the order is preserved)
				return;
			}
		}
		Installs.push_back(Change);
	}

	/// @brief Records "evict this page". An uninstall of a page that is also installed is DROPPED, because the
	///        page ends the batch resident (UE: "only install it to prevent a race").
	void AddUninstall(const FPageChange& Change)
	{
		for (const FPageChange& Install : Installs)
		{
			if (Install.AssetSlot == Change.AssetSlot && Install.PageIndex == Change.PageIndex)
			{
				++DroppedUninstalls; // the page ends the batch resident: installing it wins the race
				return;
			}
		}
		for (const FPageChange& Existing : Uninstalls)
		{
			if (Existing.AssetSlot == Change.AssetSlot && Existing.PageIndex == Change.PageIndex)
			{
				return;
			}
		}
		Uninstalls.push_back(Change);
	}

	[[nodiscard]] bool IsEmpty() const noexcept { return Uninstalls.empty() && Installs.empty(); }
	[[nodiscard]] std::span<const FPageChange> GetUninstalls() const noexcept
	{
		return std::span<const FPageChange>(Uninstalls.data(), Uninstalls.size());
	}
	[[nodiscard]] std::span<const FPageChange> GetInstalls() const noexcept
	{
		return std::span<const FPageChange>(Installs.data(), Installs.size());
	}
	[[nodiscard]] std::uint32_t GetDroppedUninstalls() const noexcept { return DroppedUninstalls; }

	/// @brief Applies the plan: every uninstall first, then every install (the caller supplies the two ops).
	template <typename FApplyUninstall, typename FApplyInstall>
	void Apply(FApplyUninstall&& ApplyUninstall, FApplyInstall&& ApplyInstall) const
	{
		for (const FPageChange& Change : Uninstalls)
		{
			ApplyUninstall(Change);
		}
		for (const FPageChange& Change : Installs)
		{
			ApplyInstall(Change);
		}
	}

private:
	std::vector<FPageChange> Uninstalls;
	std::vector<FPageChange> Installs;
	std::uint32_t            DroppedUninstalls = 0u;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The asynchronous read queue (disk IO off the recording thread, via the host `FTaskSystem`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One `ReadFileRange` in flight (or finished and waiting to be consumed).
struct FPageReadJob
{
	std::string            Path;
	std::uint64_t          Offset = 0u;
	std::uint64_t          Size   = 0u;
	std::uint32_t          AssetSlot = 0u;
	std::uint32_t          PageIndex = 0u;
	std::vector<std::byte> Bytes;
	std::atomic<int>       State{ 0 }; ///< 0 = queued, 1 = done, 2 = failed
	std::uint64_t          Sequence = 0u;
};

/// @brief Posts page reads to the host's flat `FTaskSystem` and collects the finished ones later.
///
/// Contract (the red line the module must not break): NO private thread pool, and NO disk IO on the recording
/// thread while a task system is attached. The pump therefore only POSTS work; `Collect` runs on a LATER frame
/// and hands back the jobs whose state is `done`, so the install of a page is one frame behind its read
/// (which is exactly the 1-2 frame latency UE's `FReadbackManager` has).
///
/// With NO task system (a CLI / cook process, or a host that never advanced a frame) the queue returns `false`
/// from `Post` and the caller performs the read INLINE -- the documented synchronous fallback, never a silent
/// second thread.
class FStreamingReadQueue
{
public:
	/// @brief How many reads may be in flight at once (`MaxPendingPages`-sized, like UE's 128).
	static constexpr std::size_t KMaxInFlight = 128u;

	/// @brief Allocates a job. `nullptr` when the in-flight budget is exhausted (the caller retries next frame).
	[[nodiscard]] std::shared_ptr<FPageReadJob> Acquire(const std::string& Path, std::uint64_t Offset,
		std::uint64_t Size, std::uint32_t AssetSlot, std::uint32_t PageIndex)
	{
		if (InFlight.size() >= KMaxInFlight)
		{
			++RefusedByBudget;
			return nullptr;
		}
		std::shared_ptr<FPageReadJob> Job = std::make_shared<FPageReadJob>();
		Job->Path      = Path;
		Job->Offset    = Offset;
		Job->Size      = Size;
		Job->AssetSlot = AssetSlot;
		Job->PageIndex = PageIndex;
		Job->Sequence  = ++SequenceCounter;
		InFlight.push_back(Job);
		++Posted;
		return Job;
	}

	/// @brief The synchronous body of one read (the fallback, and the body a task system job runs).
	///
	/// Returns `false` and latches `State = 2` when VFS is absent or the range read fails, so a failed read is
	/// never mistaken for an empty page.
	[[nodiscard]] static bool Execute(FPageReadJob& Job, IVirtualFileSystem* Vfs)
	{
		if (Vfs == nullptr || Job.Path.empty() || Job.Size == 0u)
		{
			Job.State.store(2, std::memory_order_release);
			return false;
		}
		std::vector<std::byte> Bytes;
		if (!Vfs->ReadFileRange(Job.Path, Job.Offset, static_cast<std::size_t>(Job.Size), Bytes)
			|| Bytes.size() != Job.Size)
		{
			Job.State.store(2, std::memory_order_release);
			return false;
		}
		Job.Bytes = std::move(Bytes);
		Job.State.store(1, std::memory_order_release);
		return true;
	}

	/// @brief Moves every FINISHED job into `OutDone` (the order is the allocation order, so it is stable).
	///
	/// A failed job is moved too, with `State == 2`, so the caller counts it and logs instead of dropping it.
	void Collect(std::vector<std::shared_ptr<FPageReadJob>>& OutDone)
	{
		std::deque<std::shared_ptr<FPageReadJob>> Remaining;
		for (std::shared_ptr<FPageReadJob>& Job : InFlight)
		{
			const int State = Job->State.load(std::memory_order_acquire);
			if (State == 0)
			{
				Remaining.push_back(std::move(Job));
				continue;
			}
			++Finished;
			if (State == 2)
			{
				++Failed;
			}
			OutDone.push_back(std::move(Job));
		}
		InFlight = std::move(Remaining);
	}

	[[nodiscard]] std::size_t GetInFlightCount() const noexcept { return InFlight.size(); }
	[[nodiscard]] std::uint64_t GetPostedCount() const noexcept { return Posted; }
	[[nodiscard]] std::uint64_t GetFinishedCount() const noexcept { return Finished; }
	[[nodiscard]] std::uint64_t GetFailedCount() const noexcept { return Failed; }
	[[nodiscard]] std::uint64_t GetRefusedByBudget() const noexcept { return RefusedByBudget; }

private:
	std::deque<std::shared_ptr<FPageReadJob>> InFlight;
	std::uint64_t Posted         = 0u;
	std::uint64_t Finished       = 0u;
	std::uint64_t Failed         = 0u;
	std::uint64_t RefusedByBudget = 0u;
	std::uint64_t SequenceCounter = 0u;
};

} // namespace Maho::GPUDrivenStreaming
