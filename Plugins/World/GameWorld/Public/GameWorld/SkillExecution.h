/// @file One skill instance at world-step boundaries. See docs/ME08_EVOLUTION.md
/// and docs/ue_distill/CONTROLLED_EVOLUTION.md for activation vs effect lifetime.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace Maho::Simulation
{

enum class ESkillCommand : std::uint8_t { Start, Cancel };
enum class ESkillPhase : std::uint8_t { Idle, Charging, Active };

struct FSkillRules
{
	std::uint64_t ChargeSteps{}, ActiveSteps{}, CooldownSteps{}, Cost{};
};

struct FSkillExecution
{
	std::uint64_t LastStep{};
	std::uint64_t Deadline{};      // Commit when charging, end when active.
	std::uint64_t CooldownUntil{}; // Independent of execution. Zero means absent.
	ESkillPhase Phase{};

	[[nodiscard]] constexpr std::uint64_t NextWakeStep() const noexcept
	{
		if (!Deadline) { return CooldownUntil; }
		return CooldownUntil ? (std::min)(Deadline, CooldownUntil) : Deadline;
	}

	bool operator==(const FSkillExecution&) const = default;
};

enum class ESkillEventType : std::uint8_t
{
	Started, Cancelled, RejectedBusy, RejectedCooldown, RejectedResource, RejectedIdle,
	Committed, CommitFailed, Ended, CooldownExpired
};

struct FSkillEvent
{
	static constexpr auto NoCommand = (std::numeric_limits<std::size_t>::max)();
	std::uint64_t Step{};
	std::size_t CommandIndex = NoCommand; // Index within this boundary. NoCommand for earlier starts.
	ESkillEventType Type{};
	bool operator==(const FSkillEvent&) const = default;
};

enum class ESkillError : std::uint8_t { None, Step, State, Command, Overflow, Capacity };
struct FSkillResult
{
	ESkillError Error{};
	std::size_t EventCount{};
	explicit operator bool() const noexcept { return Error == ESkillError::None; }
};

namespace SkillDetail
{
using EPhase = ESkillPhase;
using EType = ESkillEventType;
using EError = ESkillError;

[[nodiscard]] inline bool CanCommitAt(const FSkillRules& Rules, std::uint64_t At) noexcept
{
	return (std::max)(Rules.ActiveSteps, Rules.CooldownSteps) <= (std::numeric_limits<std::uint64_t>::max)() - At;
}

[[nodiscard]] inline EError Validate(const FSkillExecution& State, const FSkillRules& Rules, std::uint64_t Step) noexcept
{
	if (Step <= State.LastStep) { return EError::Step; }
	if (State.Phase > EPhase::Active
		|| (State.Phase == EPhase::Idle ? State.Deadline != 0 : State.Deadline <= State.LastStep)
		|| (State.CooldownUntil && (State.CooldownUntil <= State.LastStep || State.Phase == EPhase::Charging)))
	{
		return EError::State;
	}
	if (State.Phase == EPhase::Charging && !CanCommitAt(Rules, State.Deadline)) { return EError::Overflow; }
	return EError::None;
}

inline void Settle(FSkillExecution& Next, const FSkillRules& Rules, std::uint64_t& Balance,
	std::uint64_t Step, const auto& Emit) noexcept
{
	// At most one commit, one end and one expiration per start.
	for (auto At = Next.NextWakeStep(); At && At <= Step; At = Next.NextWakeStep())
	{
		if (At == Next.Deadline)
		{
			if (Next.Phase == EPhase::Charging && Balance >= Rules.Cost)
			{
				Balance -= Rules.Cost;
				Next.Phase = EPhase::Active;
				Next.Deadline = At + Rules.ActiveSteps;
				Next.CooldownUntil = Rules.CooldownSteps ? At + Rules.CooldownSteps : 0;
				Emit(At, EType::Committed);
			}
			else
			{
				Emit(At, Next.Phase == EPhase::Charging ? EType::CommitFailed : EType::Ended);
				Next.Phase = EPhase::Idle;
				Next.Deadline = 0;
			}
		}
		if (At == Next.CooldownUntil)
		{
			Next.CooldownUntil = 0;
			Emit(At, EType::CooldownExpired);
		}
	}
}

[[nodiscard]] inline EError Apply(FSkillExecution& Next, const FSkillRules& Rules, std::uint64_t& Balance,
	std::uint64_t Step, ESkillCommand Command, const auto& Emit) noexcept
{
	switch (Command)
	{
	case ESkillCommand::Start:
		if (Next.Phase != EPhase::Idle) { Emit(Step, EType::RejectedBusy); }
		else if (Next.CooldownUntil) { Emit(Step, EType::RejectedCooldown); }
		else if (Balance < Rules.Cost) { Emit(Step, EType::RejectedResource); }
		else
		{
			if (Rules.ChargeSteps > (std::numeric_limits<std::uint64_t>::max)() - Step
				|| !CanCommitAt(Rules, Step + Rules.ChargeSteps)) { return EError::Overflow; }
			Next.Phase = EPhase::Charging;
			Next.Deadline = Step + Rules.ChargeSteps;
			Emit(Step, EType::Started);
			if (!Rules.ChargeSteps) { Settle(Next, Rules, Balance, Step, Emit); }
		}
		break;
	case ESkillCommand::Cancel:
		if (Next.Phase == EPhase::Idle) { Emit(Step, EType::RejectedIdle); }
		else
		{
			Next.Phase = EPhase::Idle;
			Next.Deadline = 0;
			Emit(Step, EType::Cancelled);
		}
		break;
	default: return EError::Command;
	}
	return EError::None;
}
} // namespace SkillDetail

/// Call once per advancing instance with all its authorized commands for Step.
/// Rules stay fixed during an execution. Inputs, state, resource and output must
/// not alias. A jump assumes no intervening commands or competing resource edits.
/// Use AdvanceSkillGroup for shared resources so every old deadline settles
/// before any new command at the same boundary.
///
/// First settle (LastStep, Step], execution before cooldown on ties. Then settle
/// each command including its zero-duration transitions before the next command.
/// Zero cooldown creates no timer. Cancellation never refunds a commit.
/// Protocol errors leave every output unchanged. Gameplay rejection is an event.
[[nodiscard]] inline FSkillResult AdvanceSkill(FSkillExecution& State, const FSkillRules& Rules,
	std::uint64_t& Resource, std::uint64_t Step, std::span<const ESkillCommand> Commands,
	std::span<FSkillEvent> Events) noexcept
{
	using EError = ESkillError;
	const auto Error = SkillDetail::Validate(State, Rules, Step);
	if (Error != EError::None) { return { Error }; }
	if (Commands.size() > Events.size()) { return { EError::Capacity }; }
	const auto Wake = State.NextWakeStep();
	if (Commands.empty() && (!Wake || Wake > Step))
	{
		State.LastStep = Step;
		return {};
	}

	// Dry-run the same bounded decisions before publishing. No command queue,
	// callback, or variable-sized scratch. Work depends on commands, not step gap.
	auto Evaluate = [&](bool bPublish) -> FSkillResult
	{
		auto Next = State;
		auto Balance = Resource;
		std::size_t Count = 0;
		std::size_t Index = FSkillEvent::NoCommand;
		const auto Emit = [&](std::uint64_t At, ESkillEventType Type)
		{
			if (bPublish) { Events[Count] = { At, Index, Type }; }
			++Count;
		};
		SkillDetail::Settle(Next, Rules, Balance, Step, Emit);
		for (Index = 0; Index < Commands.size(); ++Index)
		{
			const auto Status = SkillDetail::Apply(Next, Rules, Balance, Step, Commands[Index], Emit);
			if (Status != EError::None) { return { Status }; }
		}
		if (Count > Events.size()) { return { EError::Capacity }; }
		if (bPublish)
		{
			Next.LastStep = Step;
			State = Next;
			Resource = Balance;
		}
		return { EError::None, Count };
	};
	const auto Check = Evaluate(false);
	return Check ? Evaluate(true) : Check;
}
} // namespace Maho::Simulation
