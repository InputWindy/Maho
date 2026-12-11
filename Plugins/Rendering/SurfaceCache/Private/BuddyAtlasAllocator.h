/// @file
/// @brief The card <-> atlas residency layer: slots, per-card rects, LRU ages and eviction.
/// @note PRIVATE. `FBinaryBuddyAtlas` (the allocation policy) is a public VALUE type so a caller can
///       drive it with no device; this header is the bookkeeping the module layers on top of it: which
///       slot a card owns, which rect that slot points at, when it was last touched, and which card to
///       evict when the physical atlas is full.
///
/// TWO allocators live here, and both are load-bearing:
///
///   - `FCardAtlasAllocator` -- the pre-SC-02 2D binary buddy. It is kept VERBATIM (and is still the
///     fallback for an atlas smaller than one physical page) because its quadtree coalescing / LRU /
///     "one eviction per call" invariants are what the W0 regressions assert.
///   - `FCardPageAllocator` -- W2-2 / SC-02. The atlas is carved into `128 x 128` PHYSICAL PAGES, the
///     page slots come from the Wave-1 shared `Maho::FBinaryHeapPageAllocator`
///     (`StreamingCore/PageAllocator.h`: binary-heap LRU + the 15-frame hysteresis band + lock / pinned
///     root), and a card sub-allocates a `2^ResLevel` tile INSIDE one page on a `16`-texel grid. That is
///     the `PhysicalPageSize = 128 / VirtualPageSize = 127 / MinResLevel = 3 / MaxResLevel = 11` model of
///     `Lumen.h:38-47`, and it is what makes the residency O(log N) instead of "scan every block".
///
/// The ported SC-02 pieces on top of the pool:
///   - `ComputeCardAspectBiasedResolution` (UE `LumenMeshCards.cpp:1235-1287`) decides the tile's X / Y
///     edges from the card's aspect, so a long thin card stops burning a square allocation;
///   - `ComputeCardDistanceResolution` + `ComputeCardAllocationPriority` (UE
///     `LumenSceneRendering.cpp:723-782`) turn a camera distance into a desired ResLevel and then into a
///     PRIORITY, with the `2500` distance penalty that stops a card on a distance boundary from
///     reallocating every frame;
///   - a resize is PENDING until the per-frame budget commits it, and a pending resize never grows a
///     card while an equal-or-better one is waiting (`ResLevelChangeBudget`).
#pragma once

#include <StreamingCore/PageAllocator.h>
#include <SurfaceCache/ISurfaceCache.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::SurfaceCacheDetail
{

/// @brief One card's residency: the atlas rect it owns plus its LRU age.
struct FCardAtlasResidency
{
	std::uint32_t ObjectId  = KSurfaceCacheInvalidIndex;
	std::uint32_t CardIndex = 0;
	std::uint32_t SlotIndex = KSurfaceCacheInvalidIndex;
	FAtlasRect    Rect{};
	std::uint64_t LastTouchFrame = 0;
	bool          bLive = false;
};

/// @brief Owns the buddy atlas plus the slot table that maps a card to `(slot, rect, age)`.
///
/// The SLOT INDEX is the card's index in the GPU SSBO, so "the card moved in the atlas" is the only
/// thing that ever changes — the shader never renumbers. A slot is recycled only after its rect is
/// returned to the allocator, which is what keeps a stale GPU record from addressing another card's
/// texels: the caller clears the record's `Valid` bit when an eviction happens.
class FCardAtlasAllocator
{
public:
	/// @brief Sizes the atlas and the slot table (idempotent: a second call resets everything).
	void Initialize(std::uint32_t AtlasSize, std::uint32_t MinBlock, std::uint32_t Capacity)
	{
		Atlas.Initialize(AtlasSize, MinBlock);
		Capacity = (std::max)(1u, (std::min)(Capacity, KSurfaceCacheMaxCards));
		Slots.assign(Capacity, FCardAtlasResidency{});
	}

	/// @brief Drops every residency and returns the whole atlas to one root block.
	void Reset()
	{
		for (FCardAtlasResidency& Slot : Slots)
		{
			Slot = FCardAtlasResidency{};
		}
		Atlas.Reset();
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return Atlas.IsInitialized() && !Slots.empty();
	}

	[[nodiscard]] std::uint32_t GetCapacity() const noexcept
	{
		return static_cast<std::uint32_t>(Slots.size());
	}

	/// @brief Acquires a slot + a rect of `Size` for `(ObjectId, CardIndex)`.
	///
	/// When the atlas (or the slot table) is full and `bAllowEviction` is set, the LEAST recently used
	/// block of ANOTHER object is returned and reported through `bOutEvicted` / `OutEvicted`, so the
	/// caller can invalidate that card's GPU record in the same breath.
	[[nodiscard]] bool Acquire(std::uint32_t ObjectId, std::uint32_t CardIndex, std::uint32_t Size,
		std::uint64_t Frame, bool bAllowEviction, std::uint32_t& OutSlot, FAtlasRect& OutRect,
		bool& bOutEvicted, FCardAtlasResidency& OutEvicted)
	{
		OutSlot      = KSurfaceCacheInvalidIndex;
		OutRect      = FAtlasRect{};
		bOutEvicted  = false;
		OutEvicted   = FCardAtlasResidency{};
		if (!IsInitialized())
		{
			return false;
		}

		// Allocate the BLOCK first, then claim a slot. Doing it in this order means at most ONE eviction
		// can ever be needed by a single call (an eviction frees a block AND its slot together), so the
		// caller only ever has to invalidate one GPU record -- a second silent eviction would leave a
		// live card record pointing at somebody else's texels.
		//
		// The eviction NEVER touches the object being registered: losing one of your own cards halfway
		// through `RegisterObject` would leave the object half-resident while still reporting success.
		FAtlasRect Block;
		if (!Atlas.Allocate(Size, Block, Frame))
		{
			if (!bAllowEviction)
			{
				return false;
			}
			FCardAtlasResidency Victim;
			if (!EvictLru(ObjectId, Victim))
			{
				return false;
			}
			bOutEvicted = true;
			OutEvicted  = Victim;
			if (!Atlas.Allocate(Size, Block, Frame))
			{
				return false;
			}
		}

		std::uint32_t Slot = FindFreeSlot();
		if (Slot == KSurfaceCacheInvalidIndex)
		{
			// Every slot is taken but the atlas could still hand out a block: either give the block back
			// or evict (never both, so the "one eviction per call" invariant holds).
			if (!bAllowEviction)
			{
				(void)Atlas.Free(Block);
				return false;
			}
			FCardAtlasResidency Victim;
			if (!EvictLru(ObjectId, Victim))
			{
				(void)Atlas.Free(Block);
				return false;
			}
			bOutEvicted = true;
			OutEvicted  = Victim;
			Slot        = FindFreeSlot();
			if (Slot == KSurfaceCacheInvalidIndex)
			{
				(void)Atlas.Free(Block);
				return false;
			}
		}

		FCardAtlasResidency& Residency = Slots[Slot];
		Residency.ObjectId       = ObjectId;
		Residency.CardIndex      = CardIndex;
		Residency.SlotIndex      = Slot;
		Residency.Rect           = Block;
		Residency.LastTouchFrame = Frame;
		Residency.bLive          = true;
		OutSlot = Slot;
		OutRect = Block;
		return true;
	}

	/// @brief Releases the slot that owns `(ObjectId, CardIndex)` (the block coalesces immediately).
	[[nodiscard]] bool Release(std::uint32_t Slot, std::uint32_t ObjectId, std::uint32_t CardIndex)
	{
		if (Slot >= Slots.size())
		{
			return false;
		}
		FCardAtlasResidency& Residency = Slots[Slot];
		if (!Residency.bLive || Residency.ObjectId != ObjectId || Residency.CardIndex != CardIndex)
		{
			return false;
		}
		(void)Atlas.Free(Residency.Rect);
		Residency = FCardAtlasResidency{};
		return true;
	}

	/// @brief Releases every card of one object (`OutSlots` receives the slots that were freed).
	void ReleaseObject(std::uint32_t ObjectId, std::vector<std::uint32_t>& OutSlots)
	{
		OutSlots.clear();
		for (std::uint32_t Slot = 0; Slot < Slots.size(); ++Slot)
		{
			if (Slots[Slot].bLive && Slots[Slot].ObjectId == ObjectId)
			{
				const FCardAtlasResidency Residency = Slots[Slot];
				(void)Atlas.Free(Residency.Rect);
				Slots[Slot] = FCardAtlasResidency{};
				OutSlots.push_back(Slot);
			}
		}
	}

	/// @brief Finds the slot of a live `(ObjectId, CardIndex)` pair.
	[[nodiscard]] std::uint32_t FindSlot(std::uint32_t ObjectId, std::uint32_t CardIndex) const noexcept
	{
		for (std::uint32_t Slot = 0; Slot < Slots.size(); ++Slot)
		{
			if (Slots[Slot].bLive && Slots[Slot].ObjectId == ObjectId
				&& Slots[Slot].CardIndex == CardIndex)
			{
				return Slot;
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief Stamps a card as "used now" (the LRU age the eviction policy reads).
	void Touch(std::uint32_t Slot, std::uint64_t Frame) noexcept
	{
		if (Slot < Slots.size() && Slots[Slot].bLive)
		{
			Slots[Slot].LastTouchFrame = Frame;
			(void)Atlas.Touch(Slots[Slot].Rect, Frame);
		}
	}

	[[nodiscard]] bool GetResidency(std::uint32_t Slot, FCardAtlasResidency& Out) const noexcept
	{
		if (Slot >= Slots.size() || !Slots[Slot].bLive)
		{
			Out = FCardAtlasResidency{};
			return false;
		}
		Out = Slots[Slot];
		Out.SlotIndex = Slot;
		return true;
	}

	[[nodiscard]] std::uint32_t GetLiveCount() const noexcept
	{
		std::uint32_t Live = 0;
		for (const FCardAtlasResidency& Slot : Slots)
		{
			Live += Slot.bLive ? 1u : 0u;
		}
		return Live;
	}

	[[nodiscard]] FBinaryBuddyAtlasStats GetStats() const noexcept
	{
		return Atlas.GetStats();
	}

	[[nodiscard]] const FBinaryBuddyAtlas& GetAtlas() const noexcept
	{
		return Atlas;
	}

	[[nodiscard]] bool IsLayoutSound() const noexcept
	{
		return Atlas.IsLayoutSound();
	}

private:
	/// @brief Lowest free slot index, or `KSurfaceCacheInvalidIndex`.
	[[nodiscard]] std::uint32_t FindFreeSlot() const noexcept
	{
		for (std::uint32_t Slot = 0; Slot < Slots.size(); ++Slot)
		{
			if (!Slots[Slot].bLive)
			{
				return Slot;
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief Evicts the least recently used block of any OTHER object (the buddy atlas owns the ages).
	///
	/// `ProtectedObjectId` is deliberately excluded: a registration must never evict a card of the object
	/// it is in the middle of registering, or the object would end up half-resident while reporting
	/// success. When the protected object is the only thing left the eviction fails, and the caller gets
	/// a clean `false` instead of a silently truncated card set.
	[[nodiscard]] bool EvictLru(std::uint32_t ProtectedObjectId, FCardAtlasResidency& OutEvicted)
	{
		OutEvicted = FCardAtlasResidency{};
		FAtlasRect    VictimRect;
		std::uint64_t VictimAge = 0u;
		bool          bFound    = false;
		for (const FCardAtlasResidency& Slot : Slots)
		{
			if (!Slot.bLive || Slot.ObjectId == ProtectedObjectId)
			{
				continue;
			}
			if (!bFound || Slot.LastTouchFrame < VictimAge)
			{
				VictimRect = Slot.Rect;
				VictimAge  = Slot.LastTouchFrame;
				bFound     = true;
			}
		}
		if (!bFound)
		{
			return false;
		}
		if (!Atlas.Free(VictimRect))
		{
			return false;
		}
		for (std::uint32_t SlotIndex = 0; SlotIndex < Slots.size(); ++SlotIndex)
		{
			if (Slots[SlotIndex].bLive && Slots[SlotIndex].Rect == VictimRect)
			{
				OutEvicted           = Slots[SlotIndex];
				OutEvicted.SlotIndex = SlotIndex;
				Slots[SlotIndex]     = FCardAtlasResidency{};
				return true;
			}
		}
		return false;
	}

	FBinaryBuddyAtlas                  Atlas;
	std::vector<FCardAtlasResidency>   Slots;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W2-2 / SC-02: the 128-texel PHYSICAL PAGE pool with per-card sub-allocation and ResLevel requests
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One card's PAGE residency: the tile it owns, the page that tile lives in, and its ResLevels.
struct FCardPageResidency
{
	std::uint32_t          ObjectId  = KSurfaceCacheInvalidIndex;
	std::uint32_t          CardIndex = 0;
	std::uint32_t          SlotIndex = KSurfaceCacheInvalidIndex;
	FSurfaceCacheTexelRect Tile{};                       ///< the card's tile, in ATLAS texels
	std::uint32_t          PhysicalPage = KSurfaceCacheInvalidIndex;
	std::uint32_t          ResLevelX = KSurfaceCardMinResLevel; ///< `log2(Tile.Width)`
	std::uint32_t          ResLevelY = KSurfaceCardMinResLevel; ///< `log2(Tile.Height)`
	/// @brief The isotropic ResLevel the DISTANCE mapping wants vs the one the tile was cut at.
	std::uint32_t          DesiredResLevel   = KSurfaceCardMaxResLevel;
	std::uint32_t          AllocatedResLevel = KSurfaceCardMaxResLevel;
	float                  AllocatedPriority = 0.0f;
	float                  LastRequestDistance = 0.0f;
	std::uint32_t          ResidencyChanges = 0;
	std::uint64_t          LastTouchFrame   = 0;
	/// @brief The card's in-plane half extents, kept so a resize can re-derive the aspect bias.
	float                  ExtentU = 1.0f;
	float                  ExtentV = 1.0f;
	bool                   bLive         = false;
	bool                   bPendingResize = false;
};

/// @brief What one committed resize changed (the module rebuilds exactly these card records).
struct FCardResizeResult
{
	std::uint32_t          ObjectId  = KSurfaceCacheInvalidIndex;
	std::uint32_t          CardIndex = 0;
	std::uint32_t          Slot      = KSurfaceCacheInvalidIndex;
	std::uint32_t          OldResLevel = KSurfaceCardMaxResLevel;
	std::uint32_t          NewResLevel = KSurfaceCardMaxResLevel;
	FSurfaceCacheTexelRect OldTile{};
	FSurfaceCacheTexelRect NewTile{};
	bool                   bPromotion = false;
};

/// @brief SC-02: the physical-page residency manager (page pool + sub-allocation + ResLevel hysteresis).
///
/// Why a PAGE pool and not the buddy tree: a buddy block is a power-of-two SQUARE that is either
/// allocated or not, so a `128` card occupies a whole `128` block and an `16` card a whole `16` block --
/// a `64 x 16` card (what the aspect bias produces) cannot be expressed at all. A page is a fixed
/// `128 x 128` frame with an 8x8 grid of `16`-texel cells, so any `(2^Lx, 2^Ly)` tile with `Lx, Ly` in
/// `4..7` fits, several cards share one page, and the memory a card costs is EXACTLY its tile.
///
/// The page SLOTS come from `Maho::FBinaryHeapPageAllocator` (Wave 1 / W1-3): O(log N) LRU eviction with
/// a deterministic tie order, the 15-frame hysteresis band, and `Validate()` for an O(N) audit. This
/// class adds only what a sub-allocated page needs on top: the per-page occupancy bitmap, the
/// aligned-tile search, the card slot table, and the SC-02 ResLevel request / commit cycle.
class FCardPageAllocator
{
public:
	/// @brief The finest tile this allocator cuts: one `16`-texel cell (`2^KSurfaceCardMinResLevel`).
	static constexpr std::uint32_t KTileTexels = KSurfaceCardMinResolution;

	/// @brief Cells per page axis (`128 / 16 == 8`).
	static constexpr std::uint32_t KTilesPerAxis = KSurfaceCachePhysicalPageSize / KTileTexels;

	static_assert(KTilesPerAxis * KTileTexels == KSurfaceCachePhysicalPageSize,
		"a page is an integral number of 16-texel cells");
	static_assert((1u << KSurfaceCardMinResLevel) == KTileTexels,
		"the tile grid is the card ladder's coarse end");

	/// @brief Sizes the pool and the slot table (idempotent: a second call resets everything).
	/// @param AtlasSize The atlas edge, in texels (must be a multiple of `KSurfaceCachePhysicalPageSize`).
	/// @param Capacity  How many CARD slots exist (`Config.MaxCards`), NOT how many pages.
	/// @param PageFreeThreshold The 15-frame hysteresis band the page pool applies.
	void Initialize(std::uint32_t AtlasSize, std::uint32_t Capacity,
		std::uint32_t PageFreeThreshold = KPageFreeThresholdDefault)
	{
		AtlasEdge     = (std::max)(KSurfaceCachePhysicalPageSize, AtlasSize);
		PagesPerAxis  = AtlasEdge / KSurfaceCachePhysicalPageSize;
		PageCount     = PagesPerAxis * PagesPerAxis;
		Pages.Initialize(PageCount, PageFreeThreshold);
		Occupancy.assign(PageCount, std::uint64_t{ 0 });
		ActivePages.clear();
		Capacity = (std::max)(1u, (std::min)(Capacity, KSurfaceCacheMaxCards));
		Slots.assign(Capacity, FCardPageResidency{});
	}

	/// @brief Drops every residency and returns every page to the pool.
	void Reset()
	{
		for (FCardPageResidency& Slot : Slots)
		{
			Slot = FCardPageResidency{};
		}
		std::fill(Occupancy.begin(), Occupancy.end(), std::uint64_t{ 0 });
		ActivePages.clear();
		Pages.Initialize(PageCount, Pages.GetPageFreeThreshold());
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return Pages.IsInitialized() && !Slots.empty() && AtlasEdge != 0u;
	}

	[[nodiscard]] std::uint32_t GetCapacity() const noexcept
	{
		return static_cast<std::uint32_t>(Slots.size());
	}

	[[nodiscard]] std::uint32_t GetPageCount() const noexcept { return PageCount; }
	[[nodiscard]] std::uint32_t GetAtlasEdge() const noexcept { return AtlasEdge; }

	[[nodiscard]] std::uint32_t GetLiveCount() const noexcept
	{
		std::uint32_t Live = 0;
		for (const FCardPageResidency& Slot : Slots)
		{
			Live += Slot.bLive ? 1u : 0u;
		}
		return Live;
	}

	/// @brief Pages that currently host at least one tile.
	[[nodiscard]] std::uint32_t GetLivePageCount() const noexcept
	{
		return static_cast<std::uint32_t>(ActivePages.size());
	}

	/// @brief `sum(tile area) / (live pages * 128^2)` in `[0, 1]` (the SC-02 memory-efficiency observable).
	[[nodiscard]] float GetUtilizationPercent() const noexcept
	{
		if (ActivePages.empty())
		{
			return 0.0f;
		}
		std::uint64_t Used = 0u;
		for (const FCardPageResidency& Slot : Slots)
		{
			if (Slot.bLive)
			{
				Used += static_cast<std::uint64_t>(Slot.Tile.Width) * Slot.Tile.Height;
			}
		}
		const std::uint64_t Total = static_cast<std::uint64_t>(ActivePages.size())
			* KSurfaceCachePhysicalPageSize * KSurfaceCachePhysicalPageSize;
		return (Total == 0u) ? 0.0f : (100.0f * static_cast<float>(Used) / static_cast<float>(Total));
	}

	/// @brief Acquires a tile (and a slot) for `(ObjectId, CardIndex)` at `ResLevel`.
	///
	/// The tile's X / Y edges come from `ComputeCardAspectBiasedResolution (ResLevel, ExtentU, ExtentV)`, so
	/// the SAME call expresses a square card and a `4:1` one. `bOutEvicted` reports the card that had to
	/// give up its tile (never one of `ObjectId`'s own: a registration must not eat itself), so the caller
	/// can invalidate that record in the same breath.
	[[nodiscard]] bool Acquire(std::uint32_t ObjectId, std::uint32_t CardIndex, std::uint32_t ResLevel,
		float ExtentU, float ExtentV, std::uint64_t Frame, bool bAllowEviction,
		std::uint32_t& OutSlot, FSurfaceCacheTexelRect& OutTile, std::uint32_t& OutPage,
		bool& bOutEvicted, FCardPageResidency& OutEvicted)
	{
		OutSlot      = KSurfaceCacheInvalidIndex;
		OutTile      = FSurfaceCacheTexelRect{};
		OutPage      = KSurfaceCacheInvalidIndex;
		bOutEvicted  = false;
		OutEvicted   = FCardPageResidency{};
		if (!IsInitialized())
		{
			return false;
		}

		const std::uint32_t Level = (std::max)(KSurfaceCardMinResLevel,
			(std::min)(ResLevel, KSurfaceCardMaxResLevel));
		const FSurfaceCardResolution Resolution = ComputeCardAspectBiasedResolution(Level, ExtentU, ExtentV);
		const std::uint32_t CellsX = Resolution.GetResolutionX() / KTileTexels;
		const std::uint32_t CellsY = Resolution.GetResolutionY() / KTileTexels;

		std::uint32_t Page   = KSurfaceCacheInvalidIndex;
		std::uint32_t CellX  = 0u;
		std::uint32_t CellY  = 0u;
		if (!AcquireTile(CellsX, CellsY, Level, Frame, ObjectId, Page, CellX, CellY))
		{
			if (!bAllowEviction)
			{
				return false;
			}
			// Evicting a TILE (not a page) is what makes the retry work: the victim's page is already
			// mapped, so the freed tile is immediately reusable -- no page can ever be "returned and
			// re-taken" inside one call, which the pool's 15-frame band would refuse.
			FCardPageResidency Victim;
			if (!EvictLru(ObjectId, Victim))
			{
				return false;
			}
			bOutEvicted = true;
			OutEvicted  = Victim;
			if (!AcquireTile(CellsX, CellsY, Level, Frame, ObjectId, Page, CellX, CellY))
			{
				return false;
			}
		}

		const std::uint32_t Slot = FindFreeSlot();
		if (Slot == KSurfaceCacheInvalidIndex)
		{
			// Every CARD slot is taken. Give the tile back rather than keeping a page hostage (the page is
			// then released when its last tile goes, so the pool does not leak a page on a refused call).
			ClearRect(Page, CellX, CellY, CellsX, CellsY);
			ReleaseEmptyPage(Page);
			if (!bAllowEviction)
			{
				return false;
			}
			FCardPageResidency Victim;
			if (!EvictLru(ObjectId, Victim))
			{
				return false;
			}
			bOutEvicted = true;
			OutEvicted  = Victim;
			if (!AcquireTile(CellsX, CellsY, Level, Frame, ObjectId, Page, CellX, CellY))
			{
				return false;
			}
			const std::uint32_t RetrySlot = FindFreeSlot();
			if (RetrySlot == KSurfaceCacheInvalidIndex)
			{
				ClearRect(Page, CellX, CellY, CellsX, CellsY);
				ReleaseEmptyPage(Page);
				return false;
			}
			return CommitResidency(RetrySlot, ObjectId, CardIndex, Page, CellX, CellY, CellsX, CellsY,
				Level, ExtentU, ExtentV, Frame, OutSlot, OutTile, OutPage);
		}
		return CommitResidency(Slot, ObjectId, CardIndex, Page, CellX, CellY, CellsX, CellsY, Level,
			ExtentU, ExtentV, Frame, OutSlot, OutTile, OutPage);
	}

	/// @brief Releases the tile that `Slot` owns (`false` when the slot does not hold that card).
	[[nodiscard]] bool Release(std::uint32_t Slot, std::uint32_t ObjectId, std::uint32_t CardIndex)
	{
		if (Slot >= Slots.size())
		{
			return false;
		}
		FCardPageResidency& Residency = Slots[Slot];
		if (!Residency.bLive || Residency.ObjectId != ObjectId || Residency.CardIndex != CardIndex)
		{
			return false;
		}
		const std::uint32_t CellsX = (std::max)(1u, Residency.Tile.Width / KTileTexels);
		const std::uint32_t CellsY = (std::max)(1u, Residency.Tile.Height / KTileTexels);
		const std::uint32_t Page   = Residency.PhysicalPage;
		const std::uint32_t CellX  = (Residency.Tile.X - PageOriginX(Page)) / KTileTexels;
		const std::uint32_t CellY  = (Residency.Tile.Y - PageOriginY(Page)) / KTileTexels;
		ClearRect(Page, CellX, CellY, CellsX, CellsY);
		ReleaseEmptyPage(Page);
		Residency = FCardPageResidency{};
		return true;
	}

	/// @brief Releases every card of one object (`OutSlots` receives the slots that were freed).
	void ReleaseObject(std::uint32_t ObjectId, std::vector<std::uint32_t>& OutSlots)
	{
		OutSlots.clear();
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
		{
			if (Slots[Slot].bLive && Slots[Slot].ObjectId == ObjectId)
			{
				const std::uint32_t CardIndex = Slots[Slot].CardIndex;
				(void)Release(Slot, ObjectId, CardIndex);
				OutSlots.push_back(Slot);
			}
		}
	}

	/// @brief Finds the slot of a live `(ObjectId, CardIndex)` pair.
	[[nodiscard]] std::uint32_t FindSlot(std::uint32_t ObjectId, std::uint32_t CardIndex) const noexcept
	{
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
		{
			if (Slots[Slot].bLive && Slots[Slot].ObjectId == ObjectId
				&& Slots[Slot].CardIndex == CardIndex)
			{
				return Slot;
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief Stamps a card as used now (the LRU age the eviction policy reads) and TAKES the page too.
	void Touch(std::uint32_t Slot, std::uint64_t Frame) noexcept
	{
		if (Slot >= Slots.size() || !Slots[Slot].bLive)
		{
			return;
		}
		Slots[Slot].LastTouchFrame = Frame;
		Pages.Touch(Slots[Slot].PhysicalPage, Frame, Slots[Slot].AllocatedResLevel);
	}

	[[nodiscard]] bool GetResidency(std::uint32_t Slot, FCardPageResidency& Out) const noexcept
	{
		if (Slot >= Slots.size() || !Slots[Slot].bLive)
		{
			Out = FCardPageResidency{};
			return false;
		}
		Out = Slots[Slot];
		Out.SlotIndex = Slot;
		return true;
	}

	[[nodiscard]] const std::vector<FCardPageResidency>& GetSlots() const noexcept
	{
		return Slots;
	}

	// ── SC-02: the ResLevel request / commit cycle ───────────────────────────────────────────────

	/// @brief Records that a card WANTS `DesiredResLevel` at `ViewerDistance` (no allocation happens yet).
	///
	/// The priority is `ComputeCardAllocationPriority` (the ported `2500` distance penalty), so a card that
	/// already sits at the right level (`priority == distance`) always outranks one that is about to move.
	/// @return `true` when the request was ACCEPTED (it is now pending), `false` when the card is already at
	///         the desired level.
	[[nodiscard]] bool RequestResize(std::uint32_t Slot, std::uint32_t DesiredResLevel, float ViewerDistance,
		const FSurfaceCardResolutionParams& Params, std::uint64_t Frame)
	{
		if (Slot >= Slots.size() || !Slots[Slot].bLive)
		{
			return false;
		}
		FCardPageResidency& Residency = Slots[Slot];
		const std::uint32_t Level = (std::max)(KSurfaceCardMinResLevel,
			(std::min)(DesiredResLevel, KSurfaceCardMaxResLevel));
		Residency.DesiredResLevel    = Level;
		Residency.LastRequestDistance = ViewerDistance;
		Residency.LastTouchFrame     = Frame;
		if (Level == Residency.AllocatedResLevel)
		{
			Residency.bPendingResize = false;
			Residency.AllocatedPriority = ViewerDistance;
			return false;
		}
		Residency.AllocatedPriority = ComputeCardAllocationPriority(ViewerDistance,
			Residency.AllocatedResLevel, Level, Params);
		Residency.bPendingResize = true;
		return true;
	}

	/// @brief Commits the `Budget` CHEAPEST pending resizes (deterministic order).
	///
	/// Ordering: `AllocatedPriority` ascending, then `ObjectId`, then `CardIndex` -- a total order, so the
	/// same pending set always resolves the same way (the CI determinism red line). A promotion that cannot
	/// find room is left pending (it is retried next frame); a demotion always succeeds because the new
	/// tile is a subset of the old one.
	/// @return How many resizes actually moved (== `OutResults.size()`).
	std::uint32_t CommitResizes(std::uint32_t Budget, std::uint64_t Frame,
		std::vector<FCardResizeResult>& OutResults)
	{
		OutResults.clear();
		if (Budget == 0u)
		{
			return 0u;
		}
		std::vector<std::uint32_t> Pending;
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
		{
			if (Slots[Slot].bLive && Slots[Slot].bPendingResize)
			{
				Pending.push_back(Slot);
			}
		}
		if (Pending.empty())
		{
			return 0u;
		}
		std::stable_sort(Pending.begin(), Pending.end(),
			[this](std::uint32_t Lhs, std::uint32_t Rhs)
			{
				const FCardPageResidency& A = Slots[Lhs];
				const FCardPageResidency& B = Slots[Rhs];
				if (A.AllocatedPriority != B.AllocatedPriority)
				{
					return A.AllocatedPriority < B.AllocatedPriority;
				}
				if (A.ObjectId != B.ObjectId)
				{
					return A.ObjectId < B.ObjectId;
				}
				return A.CardIndex < B.CardIndex;
			});

		std::uint32_t Committed = 0u;
		for (const std::uint32_t Slot : Pending)
		{
			if (Committed >= Budget)
			{
				break;
			}
			FCardResizeResult Result;
			if (!ResizeResidency(Slot, Slots[Slot].DesiredResLevel, Frame, Result))
			{
				continue;
			}
			OutResults.push_back(Result);
			++Committed;
		}
		return Committed;
	}

	[[nodiscard]] std::uint32_t GetPendingCount() const noexcept
	{
		std::uint32_t Pending = 0;
		for (const FCardPageResidency& Slot : Slots)
		{
			Pending += (Slot.bLive && Slot.bPendingResize) ? 1u : 0u;
		}
		return Pending;
	}

	// ── Observation ─────────────────────────────────────────────────────────────────────────────

	/// @brief Refreshes and returns the page pool's stats (the `RefreshStats` pass is explicit).
	[[nodiscard]] const FPageAllocatorStats& GetPageStats() noexcept
	{
		Pages.RefreshStats();
		return Pages.GetStats();
	}

	[[nodiscard]] const FBinaryHeapPageAllocator& GetPagePool() const noexcept { return Pages; }

	/// @brief O(N) audit: every live tile is inside the atlas, no two overlap, every page is consistent.
	[[nodiscard]] bool IsLayoutSound() const noexcept
	{
		for (std::uint32_t Left = 0; Left < static_cast<std::uint32_t>(Slots.size()); ++Left)
		{
			if (!Slots[Left].bLive)
			{
				continue;
			}
			const FSurfaceCacheTexelRect& A = Slots[Left].Tile;
			if (!A.IsValid() || A.MaxX() > AtlasEdge || A.MaxY() > AtlasEdge)
			{
				return false;
			}
			if (Slots[Left].PhysicalPage >= PageCount)
			{
				return false;
			}
			if (A.X < PageOriginX(Slots[Left].PhysicalPage)
				|| A.Y < PageOriginY(Slots[Left].PhysicalPage)
				|| A.MaxX() > PageOriginX(Slots[Left].PhysicalPage) + KSurfaceCachePhysicalPageSize
				|| A.MaxY() > PageOriginY(Slots[Left].PhysicalPage) + KSurfaceCachePhysicalPageSize)
			{
				return false; // a tile that left its own page
			}
			for (std::uint32_t Right = Left + 1u; Right < static_cast<std::uint32_t>(Slots.size()); ++Right)
			{
				if (Slots[Right].bLive && A.Overlaps(Slots[Right].Tile))
				{
					return false;
				}
			}
		}
		for (std::uint32_t Page = 0; Page < PageCount; ++Page)
		{
			if (Occupancy[Page] == 0u)
			{
				continue;
			}
			// An occupied page must be the CURRENT page of at least one live card; bits that no residency
			// owns would be a leaked sub-allocation (the pool would slowly starve with no visible cause).
			bool bOwned = false;
			for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
			{
				if (Slots[Slot].bLive && Slots[Slot].PhysicalPage == Page)
				{
					bOwned = true;
					break;
				}
			}
			if (!bOwned)
			{
				return false;
			}
		}
		return true;
	}

private:
	[[nodiscard]] std::uint32_t PageOriginX(std::uint32_t Page) const noexcept
	{
		return (Page % PagesPerAxis) * KSurfaceCachePhysicalPageSize;
	}

	[[nodiscard]] std::uint32_t PageOriginY(std::uint32_t Page) const noexcept
	{
		return (Page / PagesPerAxis) * KSurfaceCachePhysicalPageSize;
	}

	/// @brief The bitmask of an ALIGNED cell rectangle inside one page's 8x8 grid.
	[[nodiscard]] static std::uint64_t RectMask(std::uint32_t CellX, std::uint32_t CellY,
		std::uint32_t CellsX, std::uint32_t CellsY) noexcept
	{
		std::uint64_t Mask = 0u;
		for (std::uint32_t Y = CellY; Y < CellY + CellsY && Y < KTilesPerAxis; ++Y)
		{
			for (std::uint32_t X = CellX; X < CellX + CellsX && X < KTilesPerAxis; ++X)
			{
				Mask |= std::uint64_t{ 1 } << (Y * KTilesPerAxis + X);
			}
		}
		return Mask;
	}

	/// @brief The first aligned free rectangle across the ACTIVE pages, in page / row-major order.
	[[nodiscard]] bool TryPlaceTile(std::uint32_t CellsX, std::uint32_t CellsY, std::uint32_t& OutPage,
		std::uint32_t& OutCellX, std::uint32_t& OutCellY) const noexcept
	{
		OutPage  = KSurfaceCacheInvalidIndex;
		OutCellX = 0u;
		OutCellY = 0u;
		if (CellsX == 0u || CellsY == 0u || CellsX > KTilesPerAxis || CellsY > KTilesPerAxis)
		{
			return false;
		}
		for (const std::uint32_t Page : ActivePages)
		{
			for (std::uint32_t CellY = 0u; CellY + CellsY <= KTilesPerAxis; CellY += CellsY)
			{
				for (std::uint32_t CellX = 0u; CellX + CellsX <= KTilesPerAxis; CellX += CellsX)
				{
					const std::uint64_t Mask = RectMask(CellX, CellY, CellsX, CellsY);
					if ((Occupancy[Page] & Mask) == 0u)
					{
						OutPage  = Page;
						OutCellX = CellX;
						OutCellY = CellY;
						return true;
					}
				}
			}
		}
		return false;
	}

	/// @brief Places a tile (from the active pages, then from the pool) and returns its page + cell.
	[[nodiscard]] bool AcquireTile(std::uint32_t CellsX, std::uint32_t CellsY, std::uint32_t ResLevel,
		std::uint64_t Frame, std::uint32_t OwnerId, std::uint32_t& OutPage, std::uint32_t& OutCellX,
		std::uint32_t& OutCellY)
	{
		if (TryPlaceTile(CellsX, CellsY, OutPage, OutCellX, OutCellY))
		{
			Occupancy[OutPage] |= RectMask(OutCellX, OutCellY, CellsX, CellsY);
			return true;
		}
		const std::uint32_t Page = Pages.Allocate(ResLevel, Frame, OwnerId);
		if (Page == KPageAllocatorInvalidPage)
		{
			return false;
		}
		InsertActivePage(Page);
		Occupancy[Page] = RectMask(0u, 0u, CellsX, CellsY);
		OutPage  = Page;
		OutCellX = 0u;
		OutCellY = 0u;
		return true;
	}

	/// @brief Commits a placed tile into `Slot` (the last step of `Acquire`, which cannot fail).
	[[nodiscard]] bool CommitResidency(std::uint32_t Slot, std::uint32_t ObjectId, std::uint32_t CardIndex,
		std::uint32_t Page, std::uint32_t CellX, std::uint32_t CellY, std::uint32_t CellsX,
		std::uint32_t CellsY, std::uint32_t ResLevel, float ExtentU, float ExtentV, std::uint64_t Frame,
		std::uint32_t& OutSlot, FSurfaceCacheTexelRect& OutTile, std::uint32_t& OutPage)
	{
		if (Slot >= Slots.size())
		{
			return false;
		}
		const FSurfaceCardResolution Resolution = ComputeCardAspectBiasedResolution(ResLevel, ExtentU, ExtentV);
		FCardPageResidency& Residency = Slots[Slot];
		Residency = FCardPageResidency{};
		Residency.ObjectId  = ObjectId;
		Residency.CardIndex = CardIndex;
		Residency.SlotIndex = Slot;
		Residency.PhysicalPage = Page;
		Residency.Tile.X      = PageOriginX(Page) + CellX * KTileTexels;
		Residency.Tile.Y      = PageOriginY(Page) + CellY * KTileTexels;
		Residency.Tile.Width  = (std::max)(1u, CellsX) * KTileTexels;
		Residency.Tile.Height = (std::max)(1u, CellsY) * KTileTexels;
		Residency.ResLevelX   = Resolution.ResLevelX;
		Residency.ResLevelY   = Resolution.ResLevelY;
		Residency.DesiredResLevel   = ResLevel;
		Residency.AllocatedResLevel = ResLevel;
		Residency.AllocatedPriority = 0.0f;
		Residency.LastRequestDistance = 0.0f;
		Residency.LastTouchFrame    = Frame;
		Residency.ExtentU = (ExtentU > 0.0f) ? ExtentU : 1.0f;
		Residency.ExtentV = (ExtentV > 0.0f) ? ExtentV : 1.0f;
		Residency.bLive   = true;
		OutSlot = Slot;
		OutTile = Residency.Tile;
		OutPage = Page;
		return true;
	}

	/// @brief Moves one card's tile to a new ResLevel (the SC-02 promote / demote primitive).
	[[nodiscard]] bool ResizeResidency(std::uint32_t Slot, std::uint32_t NewResLevel, std::uint64_t Frame,
		FCardResizeResult& OutResult)
	{
		if (Slot >= Slots.size() || !Slots[Slot].bLive)
		{
			return false;
		}
		FCardPageResidency& Residency = Slots[Slot];
		const std::uint32_t OldPage  = Residency.PhysicalPage;
		const std::uint32_t OldCellX = (Residency.Tile.X - PageOriginX(OldPage)) / KTileTexels;
		const std::uint32_t OldCellY = (Residency.Tile.Y - PageOriginY(OldPage)) / KTileTexels;
		const std::uint32_t OldCellsX = (std::max)(1u, Residency.Tile.Width / KTileTexels);
		const std::uint32_t OldCellsY = (std::max)(1u, Residency.Tile.Height / KTileTexels);

		const FSurfaceCardResolution Target =
			ComputeCardAspectBiasedResolution(NewResLevel, Residency.ExtentU, Residency.ExtentV);
		const std::uint32_t NewCellsX = Target.GetResolutionX() / KTileTexels;
		const std::uint32_t NewCellsY = Target.GetResolutionY() / KTileTexels;
		if (NewCellsX == OldCellsX && NewCellsY == OldCellsY)
		{
			Residency.AllocatedResLevel = NewResLevel;
			Residency.DesiredResLevel   = NewResLevel;
			Residency.bPendingResize    = false;
			return false; // nothing moved: the aspect bias already gave this level the same tile
		}

		const bool bPromotion = (NewCellsX > OldCellsX) || (NewCellsY > OldCellsY);
		OutResult.ObjectId   = Residency.ObjectId;
		OutResult.CardIndex  = Residency.CardIndex;
		OutResult.Slot       = Slot;
		OutResult.OldResLevel = Residency.AllocatedResLevel;
		OutResult.NewResLevel = NewResLevel;
		OutResult.OldTile     = Residency.Tile;
		OutResult.bPromotion  = bPromotion;

		if (!bPromotion)
		{
			// DEMOTION: the new rectangle is a subset of the old one and both are power-of-two aligned, so
			// the tile keeps its origin and only its occupancy bits shrink. Always succeeds.
			ClearRect(OldPage, OldCellX, OldCellY, OldCellsX, OldCellsY);
			SetRect(OldPage, OldCellX, OldCellY, NewCellsX, NewCellsY);
			Residency.Tile.Width  = NewCellsX * KTileTexels;
			Residency.Tile.Height = NewCellsY * KTileTexels;
			Residency.ResLevelX   = Target.ResLevelX;
			Residency.ResLevelY   = Target.ResLevelY;
			Residency.AllocatedResLevel = NewResLevel;
			Residency.DesiredResLevel   = NewResLevel;
			Residency.bPendingResize    = false;
			Residency.LastTouchFrame    = Frame;
			++Residency.ResidencyChanges;
			OutResult.NewTile = Residency.Tile;
			return true;
		}

		// PROMOTION: give the old tile up FIRST (so the search can find the bigger rectangle even inside the
		// same page), then place the new one; if that fails the old tile is restored, which always works
		// because it was just vacated and is still aligned.
		ClearRect(OldPage, OldCellX, OldCellY, OldCellsX, OldCellsY);
		std::uint32_t Page  = KSurfaceCacheInvalidIndex;
		std::uint32_t CellX = 0u;
		std::uint32_t CellY = 0u;
		if (!TryPlaceTile(NewCellsX, NewCellsY, Page, CellX, CellY))
		{
			const std::uint32_t Pooled = Pages.Allocate(NewResLevel, Frame, Residency.ObjectId);
			if (Pooled != KPageAllocatorInvalidPage)
			{
				InsertActivePage(Pooled);
				Page  = Pooled;
				CellX = 0u;
				CellY = 0u;
			}
		}
		if (Page == KSurfaceCacheInvalidIndex)
		{
			SetRect(OldPage, OldCellX, OldCellY, OldCellsX, OldCellsY);
			return false; // stays pending, retried next frame
		}
		SetRect(Page, CellX, CellY, NewCellsX, NewCellsY);
		ReleaseEmptyPage(OldPage);
		Residency.PhysicalPage = Page;
		Residency.Tile.X      = PageOriginX(Page) + CellX * KTileTexels;
		Residency.Tile.Y      = PageOriginY(Page) + CellY * KTileTexels;
		Residency.Tile.Width  = NewCellsX * KTileTexels;
		Residency.Tile.Height = NewCellsY * KTileTexels;
		Residency.ResLevelX   = Target.ResLevelX;
		Residency.ResLevelY   = Target.ResLevelY;
		Residency.AllocatedResLevel = NewResLevel;
		Residency.DesiredResLevel   = NewResLevel;
		Residency.bPendingResize    = false;
		Residency.LastTouchFrame    = Frame;
		++Residency.ResidencyChanges;
		OutResult.NewTile = Residency.Tile;
		return true;
	}

	void ClearRect(std::uint32_t Page, std::uint32_t CellX, std::uint32_t CellY, std::uint32_t CellsX,
		std::uint32_t CellsY) noexcept
	{
		if (Page < Occupancy.size())
		{
			Occupancy[Page] &= ~RectMask(CellX, CellY, CellsX, CellsY);
		}
	}

	void SetRect(std::uint32_t Page, std::uint32_t CellX, std::uint32_t CellY, std::uint32_t CellsX,
		std::uint32_t CellsY) noexcept
	{
		if (Page < Occupancy.size())
		{
			Occupancy[Page] |= RectMask(CellX, CellY, CellsX, CellsY);
		}
	}

	/// @brief Returns a page with no tile left to the pool (the 15-frame band then protects it).
	void ReleaseEmptyPage(std::uint32_t Page) noexcept
	{
		if (Page >= Occupancy.size() || Occupancy[Page] != 0u)
		{
			return;
		}
		for (std::size_t Index = 0; Index < ActivePages.size(); ++Index)
		{
			if (ActivePages[Index] == Page)
			{
				ActivePages.erase(ActivePages.begin() + static_cast<std::ptrdiff_t>(Index));
				break;
			}
		}
		(void)Pages.Free(Page);
	}

	void InsertActivePage(std::uint32_t Page)
	{
		const auto Position = std::lower_bound(ActivePages.begin(), ActivePages.end(), Page);
		if (Position != ActivePages.end() && *Position == Page)
		{
			return;
		}
		ActivePages.insert(Position, Page);
	}

	[[nodiscard]] std::uint32_t FindFreeSlot() const noexcept
	{
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
		{
			if (!Slots[Slot].bLive)
			{
				return Slot;
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief Evicts the least recently used card of any OTHER object (never the caller's own).
	[[nodiscard]] bool EvictLru(std::uint32_t ProtectedObjectId, FCardPageResidency& OutEvicted)
	{
		OutEvicted = FCardPageResidency{};
		std::uint32_t Victim = KSurfaceCacheInvalidIndex;
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Slots.size()); ++Slot)
		{
			if (!Slots[Slot].bLive || Slots[Slot].ObjectId == ProtectedObjectId)
			{
				continue;
			}
			if (Victim == KSurfaceCacheInvalidIndex
				|| Slots[Slot].LastTouchFrame < Slots[Victim].LastTouchFrame)
			{
				Victim = Slot;
			}
		}
		if (Victim == KSurfaceCacheInvalidIndex)
		{
			return false;
		}
		OutEvicted = Slots[Victim];
		OutEvicted.SlotIndex = Victim;
		const std::uint32_t Page  = OutEvicted.PhysicalPage;
		const std::uint32_t CellX = (OutEvicted.Tile.X - PageOriginX(Page)) / KTileTexels;
		const std::uint32_t CellY = (OutEvicted.Tile.Y - PageOriginY(Page)) / KTileTexels;
		ClearRect(Page, CellX, CellY, (std::max)(1u, OutEvicted.Tile.Width / KTileTexels),
			(std::max)(1u, OutEvicted.Tile.Height / KTileTexels));
		ReleaseEmptyPage(Page);
		Slots[Victim] = FCardPageResidency{};
		return true;
	}

	FBinaryHeapPageAllocator            Pages;
	std::vector<std::uint64_t>          Occupancy;   ///< per page, one bit per 16-texel cell (8x8)
	std::vector<std::uint32_t>          ActivePages; ///< pages with at least one tile, ASCENDING
	std::vector<FCardPageResidency>     Slots;
	std::uint32_t                       AtlasEdge    = 0u;
	std::uint32_t                       PagesPerAxis = 0u;
	std::uint32_t                       PageCount    = 0u;
};

} // namespace Maho::SurfaceCacheDetail
