/// @file
/// @brief The card <-> atlas residency layer: slots, per-card rects, LRU ages and eviction.
/// @note PRIVATE. `FBinaryBuddyAtlas` (the allocation policy) is a public VALUE type so a caller can
///       drive it with no device; this header is the bookkeeping the module layers on top of it: which
///       slot a card owns, which rect that slot points at, when it was last touched, and which card to
///       evict when the physical atlas is full.
#pragma once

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

} // namespace Maho::SurfaceCacheDetail
