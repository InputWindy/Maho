/// @file Bounded single-writer simulation schedule. See docs/ME05_SCHEDULE.md.
#pragma once

#include <algorithm>
#include <atomic>
#include <compare>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho::Simulation
{

struct FScheduleKey
{
	std::uint64_t System{};
	std::uint64_t Group{};
	auto operator<=>(const FScheduleKey&) const = default;
};

struct FScheduleRate
{
	std::uint32_t Period{}; // Zero disables periodic work. Signals remain independent.
	bool bStagger = true;   // Absolute phase from Key. Otherwise first deadline is one period from now.
};

enum class EAdvanceType : std::uint8_t
{
	Fixed, Bounded, Analytic, Approximate, EventDriven
};

struct FAdvancePolicy
{
	EAdvanceType Type = EAdvanceType::Fixed;
	std::uint32_t MaxSubstep{}; // Required only for Bounded, in world steps.

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Type <= EAdvanceType::EventDriven && (Type == EAdvanceType::Bounded) == (MaxSubstep != 0);
	}
};

namespace ScheduleDetail
{
using FIndex = std::uint32_t;
inline constexpr FIndex None = (std::numeric_limits<FIndex>::max)();
inline constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();

// Generations protect slot reuse. An independent, never wrapped serial protects
// against reconstructing the schedule at the same address within a loaded module.
struct FOwner
{
	const void* Domain{};
	std::uint64_t Serial{};
	bool operator==(const FOwner&) const = default;

	static FOwner Acquire() noexcept
	{
		static std::atomic<std::uint64_t> Counter{};
		auto Current = Counter.load(std::memory_order_relaxed);
		while (Current != Last)
		{
			if (Counter.compare_exchange_weak(Current, Current + 1, std::memory_order_relaxed))
			{
				return { &Counter, Current + 1 };
			}
		}
		return {};
	}
};

template<class TTag>
struct THandle
{
	FOwner Owner{};
	FIndex Index = None;
	FIndex Generation{};
	[[nodiscard]] bool IsValid() const noexcept { return Owner.Serial && Index != None && Generation; }
	bool operator==(const THandle&) const = default;
};

// Steele, Lea & Flood, SplitMix64 finalizer (as in ECS/EntityPublication.h).
[[nodiscard]] constexpr std::uint64_t Mix(std::uint64_t Value) noexcept
{
	Value = (Value ^ (Value >> 30)) * 0xBF58476D1CE4E5B9ull;
	Value = (Value ^ (Value >> 27)) * 0x94D049BB133111EBull;
	return Value ^ (Value >> 31);
}

[[nodiscard]] constexpr std::uint64_t Hash(FScheduleKey Key) noexcept
{
	return Mix(Mix(Key.System) ^ Key.Group);
}
} // namespace ScheduleDetail

using FScheduleHandle = ScheduleDetail::THandle<FScheduleKey>;
struct FScheduleEvent
{
	FScheduleHandle Handle{};
	std::uint64_t Step{};
	std::uint64_t Order{}; // Globally unique within Step. Payloads may repeat.
	std::uint64_t Payload{};
};
using FScheduleEventHandle = ScheduleDetail::THandle<FScheduleEvent>;

struct FScheduleDue
{
	FScheduleKey Key{};
	FScheduleHandle Handle{};
	std::uint64_t LastStep{};
	std::uint64_t TargetStep{};
	FAdvancePolicy Policy{};
	bool bPeriodic{};
	bool bWake{};
	bool bEvent{};

	/// Visit each (Start, End] in order. A bounded caller can reject an
	/// unaffordable catch-up before any writes using IntervalCount().
	[[nodiscard]] std::uint64_t IntervalCount() const noexcept
	{
		if (TargetStep <= LastStep || !Policy.IsValid()) { return 0; }
		return 1 + (TargetStep - LastStep - 1) / Width();
	}

	template<class TVisit>
	[[nodiscard]] bool ForEachInterval(TVisit&& Visit) const
	{
		if (!IntervalCount()) { return false; }
		const auto Span = Width();
		for (auto Start = LastStep; Start < TargetStep;)
		{
			const auto End = Start + (std::min)(Span, TargetStep - Start);
			if (!Visit(Start, End)) { return false; }
			Start = End;
		}
		return true;
	}

private:
	[[nodiscard]] std::uint64_t Width() const noexcept
	{
		if (Policy.Type == EAdvanceType::Fixed) { return 1; }
		if (Policy.Type == EAdvanceType::Bounded) { return Policy.MaxSubstep; }
		return TargetStep - LastStep;
	}
};

struct FScheduleStats
{
	std::size_t ReservedBytes{};
	std::uint32_t Registered{};
	std::uint32_t PendingEvents{};
	std::uint32_t TimerVisits{}; // Last Prepare, excludes O(1) bucket lookups.
	std::uint32_t EventVisits{};
	std::uint32_t Selected{};
};

namespace ScheduleDetail
{
struct FLinks
{
	FIndex Prev = None;
	FIndex Next = None;
};

// Two intrusive indexes over one preallocated pool. Identity collisions
// use full key equality. Unlink through a handle never walks a chain.
template<class TRecord>
class TWheel
{
	struct FSlot : TRecord
	{
		FLinks Identity;
		FLinks Timer;
		FIndex Generation = 1;
		bool bLive{};
	};

public:
	TWheel(FIndex Capacity, FIndex Span)
		: Slots(Capacity), Heads(Capacity, None), Buckets(Span, None)
	{
		for (auto I = Capacity; I > 0; --I)
		{
			Slots[I - 1].Identity.Next = Free;
			Free = I - 1;
		}
	}

	[[nodiscard]] std::size_t Bytes() const noexcept
	{
		return Slots.capacity() * sizeof(FSlot) + (Heads.capacity() + Buckets.capacity()) * sizeof(FIndex);
	}
	[[nodiscard]] bool Matches(FIndex I, FIndex Generation) const noexcept
	{
		return I < Slots.size() && Slots[I].bLive && Slots[I].Generation == Generation;
	}
	[[nodiscard]] FIndex Generation(FIndex I) const noexcept { return Slots[I].Generation; }
	[[nodiscard]] FIndex First(std::uint64_t Step) const noexcept { return Buckets[Step % Buckets.size()]; }
	[[nodiscard]] FIndex Next(FIndex I) const noexcept { return Slots[I].Timer.Next; }
	[[nodiscard]] FIndex Limit() const noexcept { return static_cast<FIndex>(Slots.size()); }
	[[nodiscard]] const TRecord& operator[](FIndex I) const noexcept { return Slots[I]; }
	[[nodiscard]] TRecord& operator[](FIndex I) noexcept { return Slots[I]; }

	[[nodiscard]] FIndex Find(FScheduleKey Key) const noexcept
	{
		if (Heads.empty()) { return None; }
		for (auto I = Heads[Hash(Key) % Heads.size()]; I != None; I = Slots[I].Identity.Next)
		{
			if (Slots[I].Key() == Key) { return I; }
		}
		return None;
	}

	[[nodiscard]] FIndex Insert(const TRecord& Record) noexcept
	{
		if (Free == None || Find(Record.Key()) != None) { return None; }
		const auto I = Free;
		Free = Slots[I].Identity.Next;
		static_cast<TRecord&>(Slots[I]) = Record;
		Slots[I].bLive = true;
		Link<&FSlot::Identity>(Heads[Hash(Record.Key()) % Heads.size()], I);
		return I;
	}

	void Remove(FIndex I) noexcept
	{
		auto& Slot = Slots[I];
		Unlink<&FSlot::Identity>(Heads[Hash(Slot.Key()) % Heads.size()], I);
		Slot.bLive = false;
		if (Slot.Generation != None)
		{
			++Slot.Generation;
			Slot.Identity.Next = Free;
			Free = I;
		}
	}

	void Arm(FIndex I, std::uint64_t Step) noexcept
	{
		if (Step) { Link<&FSlot::Timer>(Buckets[Step % Buckets.size()], I); }
	}
	void Disarm(FIndex I, std::uint64_t Step) noexcept
	{
		if (Step) { Unlink<&FSlot::Timer>(Buckets[Step % Buckets.size()], I); }
	}

private:
	template<FLinks FSlot::* Links>
	void Link(FIndex& Head, FIndex I) noexcept
	{
		Slots[I].*Links = { None, Head };
		if (Head != None) { (Slots[Head].*Links).Prev = I; }
		Head = I;
	}
	template<FLinks FSlot::* Links>
	void Unlink(FIndex& Head, FIndex I) noexcept
	{
		const auto [Prev, NextIndex] = Slots[I].*Links;
		if (NextIndex != None) { (Slots[NextIndex].*Links).Prev = Prev; }
		if (Prev != None) { (Slots[Prev].*Links).Next = NextIndex; }
		else { Head = NextIndex; }
	}

	std::vector<FSlot> Slots;
	std::vector<FIndex> Heads, Buckets;
	FIndex Free = None;
};

struct FGroup
{
	FScheduleKey Id;
	std::uint64_t LastStep{};
	std::uint64_t PeriodicStep{};
	FAdvancePolicy Policy{};
	FIndex Period{};
	FIndex Pending{};
	FIndex Selection = None;
	bool bWake{};

	[[nodiscard]] FScheduleKey Key() const noexcept { return Id; }
	[[nodiscard]] std::uint64_t Deadline(std::uint64_t Completed) const noexcept
	{
		return bWake ? Completed + 1 : PeriodicStep;
	}
};

struct FSignal : FScheduleEvent
{
	[[nodiscard]] FScheduleKey Key() const noexcept { return { Step, Order }; }
};
} // namespace ScheduleDetail

/// All edits happen between steps. Prepare borrows only the next integer
/// step from the caller's simulation clock. Abort does not undo game writes.
class FSimulationSchedule
{
	using FIndex = ScheduleDetail::FIndex;
	static constexpr auto None = ScheduleDetail::None;
	static constexpr auto Last = ScheduleDetail::Last;

public:
	explicit FSimulationSchedule(FIndex MaxGroups, FIndex WheelSteps, FIndex MaxEvents = 0,
		std::uint64_t CompletedStep = 0, FIndex MaxDue = 0)
		: Span(WheelSteps), Capacity(MaxDue ? (std::min)(MaxGroups, MaxDue) : MaxGroups),
		  Completed(CompletedStep), Groups(MaxGroups, Span), Signals(MaxEvents, Span)
	{
		Ready.reserve(Capacity);
		Ordered.reserve(MaxEvents);
		Metrics.ReservedBytes = Groups.Bytes() + Signals.Bytes()
			+ Ready.capacity() * sizeof(FScheduleDue) + Ordered.capacity() * sizeof(FScheduleEvent);
	}
	FSimulationSchedule(const FSimulationSchedule&) = delete;
	FSimulationSchedule& operator=(const FSimulationSchedule&) = delete;

	[[nodiscard]] bool IsValid() const noexcept { return Span && Owner.Serial; }
	[[nodiscard]] bool IsPrepared() const noexcept { return bPrepared; }
	[[nodiscard]] std::uint64_t CompletedStep() const noexcept { return Completed; }
	[[nodiscard]] const FScheduleStats& Stats() const noexcept { return Metrics; }
	[[nodiscard]] FIndex WheelSteps() const noexcept { return Span; }
	[[nodiscard]] FIndex GroupCapacity() const noexcept { return Groups.Limit(); }

	[[nodiscard]] bool Describe(FScheduleHandle Handle, FScheduleKey& Key, std::uint64_t& LastStep) const noexcept
	{
		if (!Contains(Handle)) { return false; }
		const auto& Group = Groups[Handle.Index];
		Key = Group.Id;
		LastStep = Group.LastStep;
		return true;
	}

	[[nodiscard]] bool Contains(FScheduleHandle Handle) const noexcept
	{
		return Handle.Owner == Owner && Groups.Matches(Handle.Index, Handle.Generation);
	}
	[[nodiscard]] FScheduleHandle Find(FScheduleKey Key) const noexcept
	{
		const auto I = Groups.Find(Key);
		return I == None ? FScheduleHandle{} : HandleAt(I);
	}

	[[nodiscard]] FScheduleHandle Register(FScheduleKey Key, FScheduleRate Rate = {},
		FAdvancePolicy Policy = {}) noexcept
	{
		std::uint64_t Deadline{};
		if (bPrepared || !IsValid() || !NextPeriodic(Key, Rate, Policy, Deadline)) { return {}; }
		const auto I = Groups.Insert({ Key, Completed, Deadline, Policy, Rate.Period });
		if (I == None) { return {}; }
		Groups.Arm(I, Deadline);
		++Metrics.Registered;
		return HandleAt(I);
	}

	/// Pending business events must first be explicitly revoked by their tickets.
	[[nodiscard]] bool Cancel(FScheduleHandle Handle) noexcept
	{
		if (bPrepared || !Contains(Handle)) { return false; }
		const auto I = Handle.Index;
		if (Groups[I].Pending) { return false; }
		Groups.Disarm(I, Groups[I].Deadline(Completed));
		Groups.Remove(I);
		--Metrics.Registered;
		return true;
	}

	[[nodiscard]] bool SetRate(FScheduleHandle Handle, FScheduleRate Rate) noexcept
	{
		if (bPrepared || !Contains(Handle)) { return false; }
		const auto I = Handle.Index;
		auto& Group = Groups[I];
		std::uint64_t Deadline{};
		if (!NextPeriodic(Group.Id, Rate, Group.Policy, Deadline)) { return false; }
		Groups.Disarm(I, Group.Deadline(Completed));
		Group.PeriodicStep = Deadline;
		Group.Period = Rate.Period;
		Groups.Arm(I, Group.Deadline(Completed));
		return true;
	}

	[[nodiscard]] bool CanSetRate(FScheduleHandle Handle, FScheduleRate Rate) const noexcept
	{
		if (bPrepared || !Contains(Handle)) { return false; }
		const auto& Group = Groups[Handle.Index];
		std::uint64_t Deadline{};
		return NextPeriodic(Group.Id, Rate, Group.Policy, Deadline);
	}

	[[nodiscard]] bool Sleep(FScheduleHandle Handle) noexcept { return SetRate(Handle, {}); }
	[[nodiscard]] bool Wake(FScheduleHandle Handle) noexcept { return SetWake(Handle, true); }
	[[nodiscard]] bool CancelWake(FScheduleHandle Handle) noexcept { return SetWake(Handle, false); }

	[[nodiscard]] FScheduleEventHandle QueueEvent(FScheduleHandle Handle, std::uint64_t Step,
		std::uint64_t Order, std::uint64_t Payload) noexcept
	{
		if (bPrepared || !Contains(Handle) || Step <= Completed || Step - Completed > Span) { return {}; }
		const auto I = Signals.Insert({ { Handle, Step, Order, Payload } });
		if (I == None) { return {}; }
		Signals.Arm(I, Step);
		++Groups[Handle.Index].Pending;
		++Metrics.PendingEvents;
		return { Owner, I, Signals.Generation(I) };
	}
	[[nodiscard]] bool CancelEvent(FScheduleEventHandle Ticket) noexcept
	{
		if (bPrepared || Ticket.Owner != Owner || !Signals.Matches(Ticket.Index, Ticket.Generation))
		{
			return false;
		}
		ReleaseSignal(Ticket.Index);
		return true;
	}

	/// Due is in (System, Group) order. Events are in global Order, including
	/// repeated payloads. Both views expire on Abort or Acknowledge.
	[[nodiscard]] std::span<const FScheduleDue> Due() const noexcept { return Ready; }
	[[nodiscard]] std::span<const FScheduleEvent> Events() const noexcept { return Ordered; }

	[[nodiscard]] bool Prepare(std::uint64_t Step)
	{
		if (bPrepared || !IsValid() || Completed == Last || Step != Completed + 1) { return false; }
		Metrics.TimerVisits = Metrics.EventVisits = Metrics.Selected = 0;
		for (auto I = Groups.First(Step); I != None; I = Groups.Next(I))
		{
			++Metrics.TimerVisits;
			const auto& Group = Groups[I];
			if (Group.Deadline(Completed) != Step || (Group.PeriodicStep == Step && Last - Step < Group.Period)
				|| !Select(HandleAt(I), Step, false))
			{
				ResetSelection();
				return false;
			}
		}
		for (auto I = Signals.First(Step); I != None; I = Signals.Next(I))
		{
			++Metrics.EventVisits;
			const auto& Signal = Signals[I];
			if (Signal.Step != Step || !Select(Signal.Handle, Step, true))
			{
				ResetSelection();
				return false;
			}
			Ordered.push_back(Signal);
		}

		// Selection indexes are scratch solely for the gather, never used after sorting.
		const auto Less = [](const auto& A, const auto& B) { return A.Key < B.Key; };
		if (!std::is_sorted(Ready.begin(), Ready.end(), Less))
		{
			std::sort(Ready.begin(), Ready.end(), Less);
		}
		std::sort(Ordered.begin(), Ordered.end(), [](const auto& A, const auto& B) { return A.Order < B.Order; });
		Metrics.Selected = static_cast<FIndex>(Ready.size());
		bPrepared = true;
		return true;
	}

	[[nodiscard]] bool Abort() noexcept
	{
		if (!bPrepared) { return false; }
		ResetSelection();
		return true;
	}

	[[nodiscard]] bool Acknowledge() noexcept
	{
		if (!bPrepared) { return false; }
		const auto Step = Completed + 1;
		for (auto I = Signals.First(Step); I != None; I = Signals.First(Step)) { ReleaseSignal(I); }
		// Head insert in reverse logical order preserves sorted runs for steady cohorts.
		for (auto It = Ready.rbegin(); It != Ready.rend(); ++It)
		{
			const auto I = It->Handle.Index;
			auto& Group = Groups[I];
			Group.LastStep = Step;
			Group.Selection = None;
			if (It->bPeriodic || It->bWake)
			{
				Groups.Disarm(I, Step);
				Group.bWake = false;
				if (It->bPeriodic) { Group.PeriodicStep += Group.Period; }
				Groups.Arm(I, Group.PeriodicStep);
			}
		}
		Completed = Step;
		ClearViews();
		return true;
	}

private:
	[[nodiscard]] FScheduleHandle HandleAt(FIndex I) const noexcept
	{
		return { Owner, I, Groups.Generation(I) };
	}

	bool NextPeriodic(FScheduleKey Key, FScheduleRate Rate, FAdvancePolicy Policy, std::uint64_t& Out) const noexcept
	{
		const auto Period = Rate.Period;
		if (!Policy.IsValid() || Period > Span || (Period && Policy.Type == EAdvanceType::EventDriven))
		{
			return false;
		}
		if (!Period) { Out = 0; return true; }
		std::uint64_t Delay = Period;
		if (Rate.bStagger)
		{
			const auto Phase = ScheduleDetail::Hash(Key) % Period;
			const auto Current = Completed % Period;
			Delay = Phase > Current ? Phase - Current : Period - Current + Phase;
		}
		if (Last - Completed < Delay) { return false; }
		Out = Completed + Delay;
		return true;
	}

	bool SetWake(FScheduleHandle Handle, bool bEnable) noexcept
	{
		if (bPrepared || !Contains(Handle) || Completed == Last) { return false; }
		const auto I = Handle.Index;
		auto& Group = Groups[I];
		if (Group.bWake == bEnable) { return bEnable; }
		Groups.Disarm(I, Group.Deadline(Completed));
		Group.bWake = bEnable;
		Groups.Arm(I, Group.Deadline(Completed));
		return true;
	}

	bool Select(FScheduleHandle Handle, std::uint64_t Step, bool bEvent)
	{
		if (!Contains(Handle)) { return false; }
		auto& Group = Groups[Handle.Index];
		if (Group.Selection == None)
		{
			if (Ready.size() == Capacity) { return false; }
			Group.Selection = static_cast<FIndex>(Ready.size());
			Ready.push_back({ Group.Id, Handle, Group.LastStep, Step, Group.Policy,
				Group.PeriodicStep == Step, Group.bWake, bEvent });
		}
		else if (bEvent) { Ready[Group.Selection].bEvent = true; }
		return true;
	}

	void ReleaseSignal(FIndex I) noexcept
	{
		--Groups[Signals[I].Handle.Index].Pending;
		Signals.Disarm(I, Signals[I].Step);
		Signals.Remove(I);
		--Metrics.PendingEvents;
	}

	void ResetSelection() noexcept
	{
		for (const auto& Row : Ready) { Groups[Row.Handle.Index].Selection = None; }
		ClearViews();
	}
	void ClearViews() noexcept
	{
		Ready.clear();
		Ordered.clear();
		bPrepared = false;
	}

	const ScheduleDetail::FOwner Owner = ScheduleDetail::FOwner::Acquire();
	const FIndex Span;
	const FIndex Capacity;
	std::uint64_t Completed;
	ScheduleDetail::TWheel<ScheduleDetail::FGroup> Groups;
	ScheduleDetail::TWheel<ScheduleDetail::FSignal> Signals;
	std::vector<FScheduleDue> Ready;
	std::vector<FScheduleEvent> Ordered;
	FScheduleStats Metrics;
	bool bPrepared{};
};

} // namespace Maho::Simulation
