#include "RvtPagePool.h"

#include <VirtualTexture/RvtMath.h>

#include <algorithm>

namespace Maho::VirtualTextureDetail
{

std::uint64_t FRvtPagePool::PageKey(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY) noexcept
{
	return (static_cast<std::uint64_t>(Level) << 48)
		| (static_cast<std::uint64_t>(PageY & 0xFFFFFFu) << 24)
		| static_cast<std::uint64_t>(PageX & 0xFFFFFFu);
}

std::uint64_t FRvtPagePool::LruKey(std::uint64_t Frame, std::uint32_t Level) noexcept
{
	return (Frame << 4) | static_cast<std::uint64_t>(Level & 0xFu);
}

bool FRvtPagePool::Initialize(const FRvtConfig& InConfig)
{
	Reset();
	if (InConfig.PhysicalPoolPages < 2)
	{
		return false;
	}
	Config = InConfig;
	Slots.assign(Config.PhysicalPoolPages, FSlot{});
	Slots[0] = FSlot{}; // Slot 0 is the sentinel and is never allocated.
	bInitialized = true;
	return true;
}

void FRvtPagePool::Reset()
{
	Config = FRvtConfig{};
	Slots.clear();
	Pages.clear();
	Heap = decltype(Heap){};
	bInitialized = false;
}

std::uint32_t FRvtPagePool::FindResident(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY) const
{
	if (!bInitialized || Level >= RvtMipCount(Config) || PageX >= RvtLevelPagesX(Config, Level)
		|| PageY >= RvtLevelPagesY(Config, Level))
	{
		return 0;
	}
	const auto It = Pages.find(PageKey(Level, PageX, PageY));
	if (It == Pages.end() || It->second >= Slots.size()) return 0;
	const FSlot& S = Slots[It->second];
	return S.bResident ? It->second : 0;
}

bool FRvtPagePool::FindNearestResidentPage(std::uint32_t RequestX, std::uint32_t RequestY,
	std::uint32_t RequestLevel, std::uint32_t& OutLevel, std::uint32_t& OutX, std::uint32_t& OutY,
	std::uint32_t& OutSlot) const
{
	if (!bInitialized || RequestLevel >= RvtMipCount(Config)) return false;
	for (std::uint32_t Level = RequestLevel; Level < RvtMipCount(Config); ++Level)
	{
		const std::uint32_t Shift = Level - RequestLevel;
		const std::uint32_t X = RequestX >> Shift;
		const std::uint32_t Y = RequestY >> Shift;
		const std::uint32_t Slot = FindResident(Level, X, Y);
		if (Slot != 0)
		{
			OutLevel = Level;
			OutX = X;
			OutY = Y;
			OutSlot = Slot;
			return true;
		}
	}
	return false;
}

void FRvtPagePool::PushLru(std::uint32_t Slot)
{
	if (Slot == 0 || Slot >= Slots.size()) return;
	const FSlot& S = Slots[Slot];
	if (!S.bAllocated || S.bPinned) return;
	Heap.push(FEntry{ S.Key, Slot });
}

std::uint32_t FRvtPagePool::TakeFreeOrEvictSlot(std::uint64_t Frame, FEviction& OutEviction)
{
	OutEviction = FEviction{};
	for (std::uint32_t Slot = 1; Slot < Slots.size(); ++Slot)
	{
		if (!Slots[Slot].bAllocated) return Slot;
	}

	// Lazy min-heap: an entry is valid only while the slot's current key still matches. Pending
	// (allocated but not yet baked) and pinned slots are never eviction candidates.
	while (!Heap.empty())
	{
		const FEntry Entry = Heap.top();
		Heap.pop();
		if (Entry.Slot == 0 || Entry.Slot >= Slots.size()) continue;
		FSlot& S = Slots[Entry.Slot];
		if (!S.bAllocated || !S.bResident || S.bPinned || S.Key != Entry.Key) continue;

		OutEviction.bEvicted = true;
		OutEviction.Slot = Entry.Slot;
		OutEviction.Level = S.Level;
		OutEviction.PageX = S.PageX;
		OutEviction.PageY = S.PageY;

		const auto It = Pages.find(PageKey(S.Level, S.PageX, S.PageY));
		if (It != Pages.end() && It->second == Entry.Slot) Pages.erase(It);
		S = FSlot{};
		return Entry.Slot;
	}
	(void)Frame;
	return 0;
}

std::uint32_t FRvtPagePool::Allocate(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY,
	std::uint64_t Frame, FEviction& OutEviction)
{
	OutEviction = FEviction{};
	if (!bInitialized || Level >= RvtMipCount(Config) || PageX >= RvtLevelPagesX(Config, Level)
		|| PageY >= RvtLevelPagesY(Config, Level))
	{
		return 0;
	}
	const std::uint64_t Key = PageKey(Level, PageX, PageY);
	const auto Existing = Pages.find(Key);
	if (Existing != Pages.end() && Existing->second < Slots.size()
		&& Slots[Existing->second].bAllocated)
	{
		return Existing->second;
	}
	const std::uint32_t Slot = TakeFreeOrEvictSlot(Frame, OutEviction);
	if (Slot == 0) return 0;

	FSlot& S = Slots[Slot];
	S = FSlot{};
	S.bAllocated = true;
	S.bResident = false;
	S.bPinned = false;
	S.Level = Level;
	S.PageX = PageX;
	S.PageY = PageY;
	S.LastUse = Frame;
	S.Key = LruKey(Frame, Level);
	Pages[Key] = Slot;
	PushLru(Slot);
	return Slot;
}

std::uint32_t FRvtPagePool::PinRootPage(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY, std::uint64_t Frame, FEviction& OutEviction)
{
	const std::uint32_t Slot = Allocate(Level, PageX, PageY, Frame, OutEviction);
	if (Slot == 0 || Slot >= Slots.size()) return 0;
	Slots[Slot].bPinned = true;
	return Slot;
}

void FRvtPagePool::Touch(std::uint32_t Slot, std::uint64_t Frame)
{
	if (Slot == 0 || Slot >= Slots.size()) return;
	FSlot& S = Slots[Slot];
	if (!S.bAllocated) return;
	S.LastUse = Frame;
	S.Key = LruKey(Frame, S.Level);
	PushLru(Slot);
}

void FRvtPagePool::MarkResident(std::uint32_t Slot, std::uint64_t Frame)
{
	if (Slot == 0 || Slot >= Slots.size()) return;
	FSlot& S = Slots[Slot];
	if (!S.bAllocated) return;
	S.bResident = true;
	Touch(Slot, Frame);
}

bool FRvtPagePool::IsResident(std::uint32_t Slot) const
{
	return Slot != 0 && Slot < Slots.size() && Slots[Slot].bResident;
}

bool FRvtPagePool::IsAllocated(std::uint32_t Slot) const
{
	return Slot != 0 && Slot < Slots.size() && Slots[Slot].bAllocated;
}

std::uint32_t FRvtPagePool::ResidentCount() const
{
	std::uint32_t Count = 0;
	for (std::uint32_t Slot = 1; Slot < Slots.size(); ++Slot)
		if (Slots[Slot].bResident) ++Count;
	return Count;
}

std::uint32_t FRvtPagePool::PinnedCount() const
{
	std::uint32_t Count = 0;
	for (std::uint32_t Slot = 1; Slot < Slots.size(); ++Slot)
		if (Slots[Slot].bAllocated && Slots[Slot].bPinned) ++Count;
	return Count;
}

std::uint32_t FRvtPagePool::SlotCount() const
{
	return static_cast<std::uint32_t>(Slots.size());
}

std::uint32_t FRvtPagePool::UsableCount() const
{
	return Slots.size() > 1 ? static_cast<std::uint32_t>(Slots.size() - 1) : 0u;
}

} // namespace Maho::VirtualTextureDetail
