/// @file One consumer's bounded continuous membership and current sparse selection.
#pragma once

#include <ECS/EntityPublication.h>

#include <initializer_list>

namespace Maho
{

enum class EEntityActivityType : std::uint8_t
{
	Excluded, Sleeping, Continuous, OnChange
};

enum class EActiveSetStatusType : std::uint8_t
{
	Ready, Pending, Disabled, InvalidCursor, Exhausted, CapacityExceeded, Busy
};

struct FActiveEntity
{
	FEntity Entity;
	FChangeLocation Location;
};

struct FActiveSetStats
{
	bool bRebuilt = false;
	std::size_t BaselineRows = 0;
	std::size_t BaselineChunks = 0;
	std::size_t Records = 0;
	std::size_t FilteredRecords = 0;
	std::size_t ColumnRows = 0;
	std::size_t Retained = 0;
	std::size_t WakeInputs = 0;
	std::size_t Classifications = 0;
	std::size_t Selected = 0;
	std::size_t Capacity = 0;
	std::size_t ReservedBytes = 0;
};

/// A single owner drives Prepare and execution inside a structure-stable phase.
/// Classify is pure and reads only current state. Declare every type whose
/// writes affect classification or should trigger OnChange. Empty watches all.
/// External changes must wake their affected entities or force a new baseline.
class FEntityActiveSet
{
public:
	explicit FEntityActiveSet(std::uint32_t Capacity, std::initializer_list<const void*> Watched)
		: Types(Watched)
		, Slots(static_cast<std::size_t>(Capacity) * 2)
	{
		Selected.reserve(Capacity);
		Used.reserve(Capacity);
		Continuous.reserve(Capacity);
		NextContinuous.reserve(Capacity);
		Metrics.Capacity = Capacity;
		Metrics.ReservedBytes = Types.capacity() * sizeof(const void*) + Slots.capacity() * sizeof(std::uint32_t)
			+ Used.capacity() * sizeof(std::size_t) + Selected.capacity() * sizeof(FActiveEntity)
			+ (Continuous.capacity() + NextContinuous.capacity()) * sizeof(FEntity);
	}

	FEntityActiveSet(const FEntityActiveSet&) = delete;
	FEntityActiveSet& operator=(const FEntityActiveSet&) = delete;

	/// Pass a sealed wake batch. Its owner separately acknowledges the batch
	/// after successful processing. No writes while borrowing journal records.
	template<class Fn>
	[[nodiscard]] EActiveSetStatusType Prepare(IECSRegistry& Registry, Fn&& Classify,
		std::span<const FEntity> Wakes = {})
	{
		using EStatus = EActiveSetStatusType;
		if (bPrepared)
		{
			return EStatus::Busy;
		}
		Metrics = { .Capacity = Metrics.Capacity, .ReservedBytes = Metrics.ReservedBytes };
		const auto Window = Registry.ReadChanges(Committed);
		switch (Window.Status)
		{
		case EChangeStatusType::Pending:       return EStatus::Pending;
		case EChangeStatusType::Disabled:      return EStatus::Disabled;
		case EChangeStatusType::InvalidCursor: return EStatus::InvalidCursor;
		case EChangeStatusType::Exhausted:     return EStatus::Exhausted;
		case EChangeStatusType::Rebuild:       Metrics.bRebuilt = true; break;
		case EChangeStatusType::Ready:         break;
		}

		// A classifier exception or a full selection abandons this attempt.
		// Preserve the exception and the last acknowledged state for retry.
		struct FAttempt
		{
			FEntityActiveSet& Set;
			~FAttempt()
			{
				if (!Set.bPrepared)
				{
					Set.Cancel();
				}
			}
		} Attempt{ *this };

		// Only selected identities consume capacity. An excluded, sleeping or
		// departing candidate cannot crowd out another identity in the same pass.
		const auto Visit = [&](FEntity Entity, EInput Input)
		{
			FChangeLocation Location;
			if (!Registry.LocateEntity(Entity, Location))
			{
				return true;
			}
			// Baseline rows are already unique. Avoid hashing all inactive rows.
			std::size_t Slot = 0;
			if (Input != EInput::Baseline && !Slots.empty())
			{
				Slot = FindSlot(Entity);
				if (Slots[Slot] != 0)
				{
					return true;
				}
			}
			++Metrics.Classifications;
			const auto Activity = Classify(static_cast<const IECSRegistry&>(Registry), Entity);
			if (Activity == EEntityActivityType::Excluded
				|| (Activity == EEntityActivityType::Sleeping && Input != EInput::Wake)
				|| (Activity == EEntityActivityType::OnChange && Input == EInput::Retained))
			{
				return true;
			}
			if (Selected.size() == Metrics.Capacity)
			{
				return false;
			}
			if (Input == EInput::Baseline)
			{
				Slot = FindSlot(Entity);
			}
			Selected.push_back({ Entity, Location });
			Slots[Slot] = static_cast<std::uint32_t>(Selected.size());
			Used.push_back(Slot);
			if (Activity == EEntityActivityType::Continuous)
			{
				NextContinuous.push_back(Entity);
			}
			return true;
		};

		if (!(Metrics.bRebuilt ? Rebuild(Registry, Visit) : Update(Registry, Window, Visit)))
		{
			return EStatus::CapacityExceeded;
		}
		for (const auto Entity : Wakes)
		{
			++Metrics.WakeInputs;
			if (!Visit(Entity, EInput::Wake))
			{
				return EStatus::CapacityExceeded;
			}
		}
		Metrics.Selected = Selected.size();
		Prepared = Window.Upper;
		bPrepared = true;
		return EStatus::Ready;
	}

	/// Unordered. Valid only through the current stable phase until Ack/Cancel.
	[[nodiscard]] std::span<const FActiveEntity> Selection() const noexcept
	{
		return bPrepared ? std::span<const FActiveEntity>(Selected) : std::span<const FActiveEntity>{};
	}
	[[nodiscard]] FChangeCursor Cursor() const noexcept { return Committed; }
	[[nodiscard]] const FActiveSetStats& Stats() const noexcept { return Metrics; }

	[[nodiscard]] bool Acknowledge() noexcept
	{
		if (!bPrepared)
		{
			return false;
		}
		Continuous.swap(NextContinuous);
		Committed = Prepared;
		Cancel();
		return true;
	}

	/// Discard only the working set. A later Prepare reads the same committed
	/// cursor, including any newer publications since this selection.
	void Cancel() noexcept
	{
		for (const auto Index : Used)
		{
			Slots[Index] = 0;
		}
		Used.clear();
		Selected.clear();
		NextContinuous.clear();
		bPrepared = false;
	}

private:
	enum class EInput { Baseline, Retained, Changed, Wake };

	/// Nonzero entries index Selected at offset one. The load factor never
	/// exceeds one half. Expected O(1), worst O(capacity) under collisions.
	[[nodiscard]] std::size_t FindSlot(FEntity Entity) const noexcept
	{
		auto Index = static_cast<std::size_t>(Detail::MixEntityIdentity(Entity) % Slots.size());
		while (Slots[Index] && Selected[Slots[Index] - 1].Entity != Entity)
		{
			if (++Index == Slots.size())
			{
				Index = 0;
			}
		}
		return Index;
	}

	template<class Fn>
	bool Rebuild(IECSRegistry& Registry, const Fn& Visit)
	{
		// Do not retain the full-world scan or any borrowed chunk views.
		std::vector<FEntityChunkView> Chunks;
		Registry.QueryChunksRaw({}, Chunks);
		for (const auto& Chunk : Chunks)
		{
			++Metrics.BaselineChunks;
			for (const auto Entity : Chunk.GetEntities())
			{
				++Metrics.BaselineRows;
				if (!Visit(Entity, EInput::Baseline))
				{
					return false;
				}
			}
		}
		return true;
	}

	template<class Fn>
	bool Update(const IECSRegistry& Registry, const FChangeWindow& Window, const Fn& Visit)
	{
		for (const auto Entity : Continuous)
		{
			++Metrics.Retained;
			if (!Visit(Entity, EInput::Retained))
			{
				return false;
			}
		}
		for (const auto Records : { Window.First, Window.Second })
		{
			for (const auto& Record : Records)
			{
				++Metrics.Records;
				using EChange = EEntityChangeType;
				// Current handles are resolved afresh. A tail swap alone is not
				// a value change. A migration has its own Added/Removed record.
				if (Record.Type == EChange::Relocated || Record.Type == EChange::Destroyed)
				{
					continue;
				}
				if ((Record.Type == EChange::WriteIntent || Record.Type == EChange::ColumnIntent)
					&& !Types.empty() && std::find(Types.begin(), Types.end(), Record.Component) == Types.end())
				{
					++Metrics.FilteredRecords;
					continue;
				}
				if (Record.Type == EChange::ColumnIntent)
				{
					for (const auto Entity : Registry.ResolveChangedChunk(Window.Upper, Record.After))
					{
						++Metrics.ColumnRows;
						if (!Visit(Entity, EInput::Changed))
						{
							return false;
						}
					}
				}
				else if (!Visit(Record.Entity, EInput::Changed))
				{
					return false;
				}
			}
		}
		return true;
	}

	std::vector<const void*> Types;
	std::vector<std::uint32_t> Slots;
	std::vector<std::size_t> Used;
	std::vector<FActiveEntity> Selected;
	std::vector<FEntity> Continuous;
	std::vector<FEntity> NextContinuous;
	FChangeCursor Committed;
	FChangeCursor Prepared;
	FActiveSetStats Metrics;
	bool bPrepared = false;
};

} // namespace Maho
