/// @file Change windows for state reconstruction and independent bounded input channels.
/// These are local runtime identities. Neither cursors nor type tokens are save data.
#pragma once

#include <ECS/IECS.h>

#include <algorithm>
#include <limits>

namespace Maho
{

/// One completed publication can contain several records in mutation order.
/// A cursor is copied from FChangeWindow::Upper only after successful processing.
struct FChangeCursor
{
	std::uint64_t Session = 0;
	std::uint64_t Revision = 0;
	std::uint64_t Sequence = 0;

	bool operator==(const FChangeCursor&) const = default;
};

/// Historical positions are for index invalidation only. Resolve a handle again
/// before accessing its components. ColumnIntent identifies a whole chunk.
struct FChangeLocation
{
	std::uint32_t ArchetypeId = (std::numeric_limits<std::uint32_t>::max)();
	std::uint32_t ChunkIndex = 0;
	std::uint32_t RowIndex = 0;
};

enum class EEntityChangeType : std::uint8_t
{
	Created, Destroyed, Added, Removed, Relocated, WriteIntent, ColumnIntent
};

struct FEntityChange
{
	std::uint64_t Revision = 0;
	const void* Component = nullptr; ///< Process-local type token for component operations.
	FEntity Entity{};                ///< Invalid for ColumnIntent. Resolve its After chunk.
	FChangeLocation Before{};
	FChangeLocation After{};
	EEntityChangeType Type{};
	bool bStartsBatch = false;
};

enum class EChangeStatusType : std::uint8_t
{
	Disabled,
	Pending,       ///< Mutable access since the last publication. Finish the writers first.
	Rebuild,       ///< First use, different session, clear or overwritten records.
	Ready,
	InvalidCursor, ///< Future position or inconsistent revision.
	Exhausted      ///< Start a new session at a quiescent point.
};

/// First followed by Second is the complete interval (After, Upper]. Both spans
/// borrow journal storage only until the next writer, reconfiguration or teardown.
/// Rebuild has an Upper but no records. Discard old derived state and establish a
/// fresh baseline from live entities in the same protected read phase.
struct FChangeWindow
{
	EChangeStatusType Status = EChangeStatusType::Disabled;
	FChangeCursor Upper{};
	std::span<const FEntityChange> First;
	std::span<const FEntityChange> Second;
};

namespace Detail
{
/// SplitMix64 finalizer (Steele, Lea, Flood). Index and generation often advance together.
[[nodiscard]] constexpr std::uint64_t MixEntityIdentity(FEntity Entity) noexcept
{
	std::uint64_t Key = (static_cast<std::uint64_t>(Entity.Index) << 32) | Entity.Generation;
	Key = (Key ^ (Key >> 30)) * 0xBF58476D1CE4E5B9ull;
	Key = (Key ^ (Key >> 27)) * 0x94D049BB133111EBull;
	return Key ^ (Key >> 31);
}
} // namespace Detail

/// Idempotent one-shot work, scoped to one registry and one system. Distinct
/// generations are distinct wakeups. A full set rejects new identities explicitly.
/// Reentrant wakes during consumption go to the next batch. No concurrent mutation.
/// Two batches of Capacity each. TryWake is expected O(1), worst O(Capacity).
/// Read seals in O(number of distinct pending wakes). Retry is O(1).
class FEntityWakeSet
{
public:
	explicit FEntityWakeSet(std::uint32_t Capacity)
		: Slots(static_cast<std::size_t>(Capacity) * 2)
	{
		Pending.reserve(Capacity);
		Ready.reserve(Capacity);
		Used.reserve(Capacity);
	}

	FEntityWakeSet(const FEntityWakeSet&) = delete;
	FEntityWakeSet& operator=(const FEntityWakeSet&) = delete;

	[[nodiscard]] bool TryWake(FEntity Entity)
	{
		if (!Entity.IsValid() || Slots.empty())
		{
			return false;
		}
		std::size_t Index = Detail::MixEntityIdentity(Entity) % Slots.size();
		while (Slots[Index].IsValid())
		{
			if (Slots[Index] == Entity)
			{
				return true;
			}
			Index = (Index + 1) % Slots.size();
		}
		if (Used.size() == Slots.size() / 2)
		{
			return false;
		}
		Slots[Index] = Entity;
		Used.push_back(Index);
		Pending.push_back(Entity);
		return true;
	}

	/// Retry the same sealed batch until acknowledged. Reset only occupied slots.
	[[nodiscard]] std::span<const FEntity> Read()
	{
		if (Ready.empty())
		{
			for (const auto Index : Used)
			{
				Slots[Index] = {};
			}
			Used.clear();
			Pending.swap(Ready);
		}
		return Ready;
	}

	void Acknowledge() noexcept { Ready.clear(); }

private:
	std::vector<FEntity> Slots;
	std::vector<std::size_t> Used;
	std::vector<FEntity> Pending;
	std::vector<FEntity> Ready;
};

/// Ordered facts are kept separately from state reconstruction and wakeups.
/// One producer/consumer in ordered phases. Store owned values, including any
/// required identity and logical sequence. On full, retain input upstream or
/// reject its operation before mutation. Publish after completing the batch.
/// Size includes pending events. A borrowed Front expires on Pop or teardown.
template<class T>
	requires (std::is_trivially_copyable_v<T> && std::is_trivially_copy_assignable_v<T>)
class TEntityEventQueue
{
public:
	explicit TEntityEventQueue(std::size_t Capacity) : Slots(Capacity) {}
	TEntityEventQueue(const TEntityEventQueue&) = delete;
	TEntityEventQueue& operator=(const TEntityEventQueue&) = delete;

	[[nodiscard]] bool TryPush(const T& Value) noexcept
	{
		if (Count == Slots.size())
		{
			return false;
		}
		Slots[(Head + Count) % Slots.size()].Value = Value;
		++Count;
		return true;
	}

	void Publish() noexcept { Ready = Count; }
	[[nodiscard]] std::size_t Size() const noexcept { return Count; }
	[[nodiscard]] const T* Front() const noexcept { return Ready ? &Slots[Head].Value : nullptr; }

	/// Consume exactly one successfully processed event. Later pushes stay pending.
	[[nodiscard]] bool Pop() noexcept
	{
		if (!Ready)
		{
			return false;
		}
		Head = (Head + 1) % Slots.size();
		--Ready;
		--Count;
		return true;
	}

private:
	struct FSlot { T Value{}; };
	std::vector<FSlot> Slots;
	std::size_t Head = 0;
	std::size_t Count = 0;
	std::size_t Ready = 0;
};

} // namespace Maho
