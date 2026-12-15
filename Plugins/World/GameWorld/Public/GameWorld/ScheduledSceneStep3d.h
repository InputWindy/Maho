/// @file Single-writer composition of the fixed step, due groups and staged work.
/// See docs/ME05_INTEGRATION.md for lifetime, recovery and visibility rules.
#pragma once

#include <GameWorld/SceneStep3d.h>
#include <GameWorld/SimulationBudget.h>
#include <GameWorld/SimulationSchedule.h>

namespace Maho::Simulation
{

enum class EScheduledSceneType : std::uint8_t
{
	Committed, Busy, NoStep, WrongStep, Waiting, PreparationRejected, ScheduleRejected, SceneRejected, Repair, Halted
};

struct FScheduledSceneResult3d
{
	EScheduledSceneType Status;
	FSceneStepResult3d Scene{ ESceneStepType::NoStep };
	EPreparationType Preparation = EPreparationType::Idle;
};

/// Exclusive borrowing. Do not advance the underlying scene or finish the
/// schedule independently. Only edit upcoming work between accepted steps.
class FScheduledSceneStep3d
{
	using E = EScheduledSceneType;
	using P = EPreparationType;
	using FTickets = std::span<const FPreparationTicket>;

public:
	FScheduledSceneStep3d(FSceneStep3d& InScene, FSimulationSchedule& InSchedule, FPreparationQueue& InQueue)
		: Scene(InScene), Schedule(InSchedule), Queue(InQueue) {}
	FScheduledSceneStep3d(const FScheduledSceneStep3d&) = delete;
	FScheduledSceneStep3d& operator=(const FScheduledSceneStep3d&) = delete;

	/// Call Write(Due, Tickets) once after structural acceptance, then
	/// Deliver(Events) once at the step boundary. Both may see empty spans.
	/// Both return bool, and must join borrowed work before returning.
	template<class FCurrent, class FWrite, class FDeliver>
	[[nodiscard]] FScheduledSceneResult3d Advance(const FFrameAdvance& Host, std::uint64_t Step,
		FCurrent&& Current, FWrite&& Write, FDeliver&& Deliver, const FSceneInput3d& Input = {})
	{
		if (Busy) { return { E::Busy }; }
		if (Halted || Scene.IsHalted()) { return { E::Halted }; }
		if (RepairStep) { return { E::Repair }; }
		if (!Scene.Clock().CanStep()) { return { E::NoStep }; }
		if (Step != Scene.Clock().CompletedSteps() + 1) { return { E::WrongStep }; }
		if (Scene.IsRepairing() || Schedule.IsPrepared() || Schedule.CompletedStep() != Step - 1)
		{
			return { E::ScheduleRejected };
		}
		if (Queue.NextStep() && Queue.NextStep() < Step)
		{
			return { E::PreparationRejected, { ESceneStepType::NoStep }, P::WrongStep };
		}
		return Attempt(Step, Current, [&](FTickets Tickets)
		{
			return Scene.Advance(Host, Step, [&]
			{
				return Write(Schedule.Due(), Tickets) && Schedule.IsPrepared()
					&& Deliver(Schedule.Events()) && Schedule.IsPrepared();
			}, Input);
		});
	}

	/// The accepted snapshot remains authoritative during repair. Revalidate
	/// its exact ticket identities without consulting any new input revision.
	[[nodiscard]] FScheduledSceneResult3d RetryPublication(std::uint64_t Step)
	{
		if (Busy) { return { E::Busy }; }
		if (Halted || Scene.IsHalted()) { return { E::Halted }; }
		if (!RepairStep) { return { E::Busy }; }
		if (Step != RepairStep) { return { E::WrongStep }; }
		if (!Scene.IsRepairing() || !Schedule.IsPrepared() || Schedule.CompletedStep() != Step - 1
			|| Scene.Clock().CompletedSteps() != Step - 1 || (Queue.NextStep() && Queue.NextStep() < Step))
		{
			Halted = true;
			return { E::Halted };
		}
		return Attempt(Step, [](const FPreparationTicket&) { return true; },
			[&](FTickets) { return Scene.RetryPublication(Step); });
	}

private:
	// PublishStep also protects an empty step from late enqueue or reentry.
	template<class FCurrent, class FRun>
	[[nodiscard]] FScheduledSceneResult3d Attempt(std::uint64_t Step, FCurrent&& Current, FRun&& Run)
	{
		Busy = true;
		struct FGuard
		{
			bool& Flag;
			~FGuard() { Flag = false; }
		} Guard{ Busy };

		FScheduledSceneResult3d Result{ E::PreparationRejected };
		bool Entered{};
		auto Apply = [&](FTickets Tickets)
		{
			if (RepairStep)
			{
				if (!std::equal(Tickets.begin(), Tickets.end(), Accepted.begin(), Accepted.end()))
				{
					Halted = true;
					Result.Status = E::Halted;
					return false;
				}
			}
			else
			{
				// Allocate before writes, retaining only values, never a task,
				// span, callback or registry row through a failed publication.
				Accepted.assign(Tickets.begin(), Tickets.end());
				if (!Schedule.Prepare(Step)) { Result.Status = E::ScheduleRejected; return false; }
			}
			Entered = true;
			Result.Scene = Run(Tickets);
			if (Result.Scene.Status == ESceneStepType::Committed)
			{
				if (!Schedule.Acknowledge()) { Halted = true; Result.Status = E::Halted; return false; }
				RepairStep = 0;
				Result.Status = E::Committed;
				return true;
			}
			if (Scene.IsRepairing())
			{
				RepairStep = Step;
				Result.Status = E::Repair;
			}
			else if (Scene.IsHalted() || RepairStep || !Schedule.Abort())
			{
				Halted = true;
				Result.Status = E::Halted;
			}
			else { Result.Status = E::SceneRejected; }
			return false;
		};

		try
		{
			Result.Preparation = Queue.PublishStep(Step, Current, Apply);
			if (Result.Preparation == P::Pending) { Result.Status = E::Waiting; }
			if (Result.Preparation == P::Busy) { Result.Status = E::Busy; }
		}
		catch (...)
		{
			// Validation and ticket storage precede Prepare. An unexpected
			// exception during scene work offers no rollback guarantee.
			if (Entered) { Halted = true; Result.Status = E::Halted; }
			else { Result.Preparation = P::Failed; }
		}
		if (!RepairStep) { Accepted.clear(); }
		else if (Result.Status != E::Repair && Result.Status != E::Busy) { Halted = true; Result.Status = E::Halted; }
		return Result;
	}

	FSceneStep3d& Scene;
	FSimulationSchedule& Schedule;
	FPreparationQueue& Queue;
	std::vector<FPreparationTicket> Accepted;
	std::uint64_t RepairStep{};
	bool Busy{}, Halted{};
};

} // namespace Maho::Simulation
