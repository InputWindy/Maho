/// @file Shared skill settlement at a single boundary. See docs/ME09_COMPOSITION.md.
#pragma once

#include <GameWorld/SkillExecution.h>

namespace Maho::Simulation
{

struct FSkillSlot
{
	std::uint64_t Instance{};
	FSkillRules Rules{};
	FSkillExecution State{};
};

struct FSkillOrder
{
	std::uint64_t Instance{};
	ESkillCommand Command{};
};

struct FSkillGroupEvent
{
	std::uint64_t Instance{};
	FSkillEvent Event{}; // CommandIndex is the flat Orders index or NoCommand for a prior deadline.
	bool operator==(const FSkillGroupEvent&) const = default;
};

struct FSkillGroupResult
{
	ESkillError Error{};
	std::size_t EventCount{};
	std::uint64_t NextWake{}; // Earliest deadline among all members. Zero means no timer.
	explicit operator bool() const noexcept { return Error == ESkillError::None; }
};

/// Supply the complete, nonempty group by strictly increasing instance number.
/// Orders are grouped in the same order, preserving command order within each
/// instance. Synchronize at every input, external change and earliest deadline.
/// Rules stay fixed during execution. All buffers and Resource must be disjoint.
/// Scratch needs one state per slot. Only a successful call publishes states,
/// balance and the Events prefix. Both scratch buffers may be dirty on failure.
[[nodiscard]] inline FSkillGroupResult AdvanceSkillGroup(std::span<FSkillSlot> Slots,
	std::uint64_t& Resource, std::uint64_t Step, std::span<const FSkillOrder> Orders,
	std::span<FSkillExecution> Scratch, std::span<FSkillGroupEvent> Events) noexcept
{
	using E = ESkillError;
	if (Slots.empty()) { return { E::State }; }
	if (Scratch.size() < Slots.size() || Events.size() < Orders.size()) { return { E::Capacity }; }

	auto Balance = Resource;
	std::size_t Count = 0;
	std::size_t CommandIndex = FSkillEvent::NoCommand;
	std::uint64_t Instance = 0;
	const auto Emit = [&](std::uint64_t At, ESkillEventType Type)
	{
		if (Count < Events.size()) { Events[Count] = { Instance, { At, CommandIndex, Type } }; }
		++Count;
	};

	// Settle every old deadline first. A new instant start on an earlier slot
	// must never spend resources ahead of an already charging later slot.
	for (std::size_t I = 0; I < Slots.size(); ++I)
	{
		const auto& Slot = Slots[I];
		if (I && Slot.Instance <= Slots[I - 1].Instance) { return { E::State }; }
		if (Slot.State.LastStep != Slots.front().State.LastStep) { return { E::Step }; }
		const auto Error = SkillDetail::Validate(Slot.State, Slot.Rules, Step);
		if (Error != E::None) { return { Error }; }
		const auto Due = Slot.State.NextWakeStep();
		if (Due && Due < Step) { return { E::Step }; }
		Scratch[I] = Slot.State;
		if (Due == Step)
		{
			Instance = Slot.Instance;
			SkillDetail::Settle(Scratch[I], Slot.Rules, Balance, Step, Emit);
			if (Count > Events.size()) { return { E::Capacity }; }
		}
	}

	// Merge the two ordered spans once. Unmatched or decreasing orders cannot
	// advance the cursor past the offending row and invalidate the entire batch.
	std::uint64_t NextWake = 0;
	CommandIndex = 0;
	for (std::size_t I = 0; I < Slots.size(); ++I)
	{
		Instance = Slots[I].Instance;
		auto& Next = Scratch[I];
		while (CommandIndex < Orders.size() && Orders[CommandIndex].Instance == Instance)
		{
			const auto Error = SkillDetail::Apply(Next, Slots[I].Rules, Balance, Step, Orders[CommandIndex].Command, Emit);
			if (Error != E::None) { return { Error }; }
			if (Count > Events.size()) { return { E::Capacity }; }
			++CommandIndex;
		}
		Next.LastStep = Step;
		const auto Wake = Next.NextWakeStep();
		if (Wake && (!NextWake || Wake < NextWake)) { NextWake = Wake; }
	}
	if (CommandIndex != Orders.size()) { return { E::Command }; }

	for (std::size_t I = 0; I < Slots.size(); ++I) { Slots[I].State = Scratch[I]; }
	Resource = Balance;
	return { E::None, Count, NextWake };
}

} // namespace Maho::Simulation
