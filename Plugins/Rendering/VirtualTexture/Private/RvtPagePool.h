/// @file
/// @brief Deterministic CPU-resident physical page pool for Runtime Virtual Textures.
///
/// The eviction order is UE 5.6 `TexturePagePool.cpp:281-347`: the candidate heap is keyed by
/// `(Frame << 4) | (LocalVLevel & 0xF)` and a stale entry is ignored when the slot was touched again.
/// Slot 0 is permanently reserved as the "no physical page" sentinel (`TexturePagePool.cpp:10`).
#pragma once

#include <VirtualTexture/RvtTypes.h>

#include <cstdint>
#include <queue>
#include <unordered_map>
#include <vector>

namespace Maho::VirtualTextureDetail
{

class FRvtPagePool
{
public:
	struct FEviction
	{
		bool bEvicted = false;
		std::uint32_t Slot = 0;
		std::uint32_t Level = 0;
		std::uint32_t PageX = 0;
		std::uint32_t PageY = 0;
	};

	bool Initialize(const FRvtConfig& Config);
	void Reset();

	/// Exact resident page lookup (only pages whose bake was recorded).
	[[nodiscard]] std::uint32_t FindResident(std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY) const;

	/// Walks the coarse ancestor chain (`PageX >> d`, `PageY >> d`, `Level + d`) and returns the first
	/// resident ancestor. UE writes that coarse page straight into the requested-level page-table
	/// entry (`VirtualTextureSystem.cpp:1929-1944`), which is what keeps a full pool from going black.
	[[nodiscard]] bool FindNearestResidentPage(std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t Level, std::uint32_t& OutLevel, std::uint32_t& OutX, std::uint32_t& OutY,
		std::uint32_t& OutSlot) const;

	/// Reserves a physical slot for `(Level, PageX, PageY)`. The returned slot is allocated but not
	/// resident until `MarkResident` is called after the bake dispatch is recorded. Pending slots are
	/// never evicted. `OutEviction` reports the LRU page that lost its slot, if any.
	[[nodiscard]] std::uint32_t Allocate(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY,
		std::uint64_t Frame, FEviction& OutEviction);

	/// Allocates and pins the coarsest-mip root page; a pinned slot is never chosen by the eviction
	/// heap (UE `TexturePagePool.h:113-116`).
	[[nodiscard]] std::uint32_t PinRootPage(std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY, std::uint64_t Frame, FEviction& OutEviction);

	void Touch(std::uint32_t Slot, std::uint64_t Frame);
	void MarkResident(std::uint32_t Slot, std::uint64_t Frame);

	[[nodiscard]] bool IsResident(std::uint32_t Slot) const;
	[[nodiscard]] bool IsAllocated(std::uint32_t Slot) const;
	[[nodiscard]] std::uint32_t ResidentCount() const;
	[[nodiscard]] std::uint32_t PinnedCount() const;
	[[nodiscard]] std::uint32_t SlotCount() const;
	[[nodiscard]] std::uint32_t UsableCount() const;

private:
	struct FSlot
	{
		bool bAllocated = false;
		bool bResident = false;
		bool bPinned = false;
		std::uint32_t Level = 0;
		std::uint32_t PageX = 0;
		std::uint32_t PageY = 0;
		std::uint64_t LastUse = 0;
		std::uint64_t Key = 0;
	};

	struct FEntry
	{
		std::uint64_t Key = 0;
		std::uint32_t Slot = 0;
	};

	struct FEntryGreater
	{
		bool operator()(const FEntry& A, const FEntry& B) const noexcept
		{
			if (A.Key != B.Key) return A.Key > B.Key;
			return A.Slot > B.Slot;
		}
	};

	[[nodiscard]] static std::uint64_t PageKey(std::uint32_t Level, std::uint32_t PageX,
		std::uint32_t PageY) noexcept;
	[[nodiscard]] static std::uint64_t LruKey(std::uint64_t Frame, std::uint32_t Level) noexcept;
	void PushLru(std::uint32_t Slot);
	[[nodiscard]] std::uint32_t TakeFreeOrEvictSlot(std::uint64_t Frame, FEviction& OutEviction);

	FRvtConfig Config{};
	bool bInitialized = false;
	std::vector<FSlot> Slots;
	/// Every allocated page (pending or resident), keyed by its virtual `(Level, PageX, PageY)`.
	std::unordered_map<std::uint64_t, std::uint32_t> Pages;
	std::priority_queue<FEntry, std::vector<FEntry>, FEntryGreater> Heap;
};

} // namespace Maho::VirtualTextureDetail
