/// @file Optional, single-writer history. The owner serializes collection,
/// publication and read phases with existing ECS task/structure barriers.
#pragma once

#include <ECS/EntityPublication.h>

#include <atomic>

namespace Maho::Detail
{

class FChangeJournal
{
public:
	/// Sessions span all registries owned by this loaded ECS module. They must
	/// never be reused while a cursor from this instance can still exist.
	[[nodiscard]] static std::uint64_t NewSession() noexcept
	{
		static std::atomic<std::uint64_t> Last{ 0 };
		auto Value = Last.load(std::memory_order_relaxed);
		while (Value != KEnd)
		{
			if (Last.compare_exchange_weak(Value, Value + 1, std::memory_order_relaxed))
			{
				return Value + 1;
			}
		}
		return 0;
	}

	FChangeJournal(std::size_t Capacity, std::uint64_t Session)
		: Records(Capacity), Committed{ Session, 0, 0 } {}

	void Append(EEntityChangeType Type, FEntity Entity, const void* Component,
		FChangeLocation Before, FChangeLocation After) noexcept
	{
		if (Advance())
		{
			Records[Slot] = { Committed.Revision + 1, Component, Entity, Before, After, Type,
				Tail == Committed.Sequence + 1 };
		}
	}

	/// Removing a row can change a second entity's address without a column write.
	void Leave(EEntityChangeType Type, FEntity Entity, const void* Component, FChangeLocation Before,
		FChangeLocation After, FEntity Moved, std::uint32_t LastRow) noexcept
	{
		Append(Type, Entity, Component, Before, After);
		if (Moved.IsValid())
		{
			const FChangeLocation From{ Before.ArchetypeId, Before.ChunkIndex, LastRow };
			Append(EEntityChangeType::Relocated, Moved, nullptr, From, Before);
		}
	}

	/// A clear invalidates all derived membership, including an empty final world.
	void Invalidate() noexcept
	{
		if (Advance())
		{
			Floor = Tail;
		}
	}

	[[nodiscard]] bool Publish() noexcept
	{
		if (bExhausted)
		{
			return false;
		}
		if (Committed.Sequence != Tail)
		{
			Committed.Sequence = Tail;
			++Committed.Revision;
		}
		return true;
	}

	[[nodiscard]] bool Fits(std::size_t Writes, std::size_t Destructions) const noexcept
	{
		if (bExhausted || Committed.Revision == KEnd || Tail != Committed.Sequence)
		{
			return false;
		}
		const auto Space = (std::min<std::uint64_t>)(Records.size(), KEnd - Tail);
		return Writes <= Space && Destructions <= (Space - Writes) / 2;
	}

	[[nodiscard]] bool IsCurrent(FChangeCursor Cursor) const noexcept
	{
		return !bExhausted && Tail == Committed.Sequence && Committed == Cursor;
	}

	[[nodiscard]] FChangeWindow Read(FChangeCursor After) const noexcept
	{
		if (bExhausted)
		{
			return { EChangeStatusType::Exhausted };
		}
		if (Tail != Committed.Sequence)
		{
			return { EChangeStatusType::Pending };
		}
		if (After.Session != Committed.Session)
		{
			return { EChangeStatusType::Rebuild, Committed };
		}
		if (After.Sequence > Tail || After.Revision > Committed.Revision)
		{
			return { EChangeStatusType::InvalidCursor };
		}
		const auto Count = Tail - After.Sequence;
		if (After.Sequence < Floor || Count > Records.size())
		{
			return { EChangeStatusType::Rebuild, Committed };
		}
		if (Count == 0)
		{
			return After == Committed ? FChangeWindow{ EChangeStatusType::Ready, Committed }
				: FChangeWindow{ EChangeStatusType::InvalidCursor };
		}
		const auto Start = After.Sequence % Records.size();
		if (!Records[Start].bStartsBatch || After.Revision == Committed.Revision
			|| Records[Start].Revision != After.Revision + 1)
		{
			return { EChangeStatusType::InvalidCursor };
		}
		const auto FirstCount = (std::min)(static_cast<std::size_t>(Count), Records.size() - Start);
		const std::span<const FEntityChange> View(Records);
		return { EChangeStatusType::Ready, Committed, View.subspan(Start, FirstCount),
			View.first(static_cast<std::size_t>(Count) - FirstCount) };
	}

private:
	static constexpr auto KEnd = (std::numeric_limits<std::uint64_t>::max)();

	[[nodiscard]] bool Advance() noexcept
	{
		if (Tail == KEnd || Committed.Revision == KEnd)
		{
			bExhausted = true;
			return false;
		}
		Slot = Tail == 0 || Slot + 1 == Records.size() ? 0 : Slot + 1;
		++Tail;
		return true;
	}

	std::vector<FEntityChange> Records;
	FChangeCursor Committed;
	std::size_t Slot = 0;
	std::uint64_t Tail = 0;
	std::uint64_t Floor = 0;
	bool bExhausted = false;
};

} // namespace Maho::Detail
