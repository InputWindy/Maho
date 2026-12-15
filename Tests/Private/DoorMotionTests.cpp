/// @file Exact travel, step-end changes and sleeping groups on the simulation clock.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/DoorMotion.h>
#include <GameWorld/SimulationSchedule.h>

#include <algorithm>
#include <array>
#include <limits>
#include <type_traits>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
constexpr FDoorTravel Travel{ 90, 10 };
static_assert(std::is_trivially_copyable_v<FDoorMotion>);

void CheckSchedule(FContext& C)
{
	// A predicted arrival is a revocable wake, never evidence of actual arrival.
	FSimulationSchedule Wheel(1, 12, 2);
	const auto Group = Wheel.Register({ 4, 1 }, {}, { EAdvanceType::Analytic });
	FDoorMotion Door{ 0, 0, 90 };
	std::uint64_t Wake{};
	MAHO_TEST_REQUIRE(C, Group.IsValid() && NextDoorWake(Door, Travel, Wake) && Wake == 9);
	const auto Before = FMemory::CaptureSnapshot();
	auto Ticket = Wheel.QueueEvent(Group, Wake, 2, 0);
	MAHO_TEST_REQUIRE(C, Ticket.IsValid() && Wheel.QueueEvent(Group, 3, 1, 0).IsValid());
	std::uint32_t Visits{}, Arrivals{};
	for (std::uint64_t Step = 1; Step <= 12; ++Step)
	{
		MAHO_TEST_REQUIRE(C, Wheel.Prepare(Step));
		if (Step != 3 && Step != 6)
		{
			MAHO_TEST_REQUIRE(C, Wheel.Due().empty() && Wheel.Events().empty() && !Wheel.Stats().EventVisits
				&& !Wheel.Stats().TimerVisits && Wheel.Acknowledge());
			continue;
		}
		if (Step == 3)
		{
			MAHO_TEST_REQUIRE(C, Wheel.Abort() && !Door.Through && Wheel.Prepare(Step));
		}
		MAHO_TEST_REQUIRE(C, Wheel.Due().size() == 1 && Wheel.Events().size() == 1);
		const auto Due = Wheel.Due().front();
		const bool Reverse = Wheel.Events().front().Order == 1;
		MAHO_TEST_REQUIRE(C, Due.Handle == Group && Due.bEvent && !Due.bPeriodic && Due.LastStep == Door.Through
			&& Due.TargetStep == Step && Due.IntervalCount() == 1 && Reverse == (Step == 3));
		const FDoorInput Close{ 0, false };
		FDoorFeedback Feedback;
		MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, Due.TargetStep, Feedback, Reverse ? &Close : nullptr));
		++Visits;
		Arrivals += Feedback.ArrivedAt != 0;
		MAHO_TEST_REQUIRE(C, Wheel.Acknowledge());
		if (Reverse)
		{
			MAHO_TEST_REQUIRE(C, Door.Position == 30 && Door.Target == 0 && Feedback.NextWake == 6
				&& !Feedback.ArrivedAt && Wheel.CancelEvent(Ticket));
			Ticket = Wheel.QueueEvent(Group, Feedback.NextWake, 2, 0);
			MAHO_TEST_REQUIRE(C, Ticket.IsValid());
		}
		else
		{
			MAHO_TEST_CHECK(C, Door.Position == 0 && Feedback.ArrivedAt == 6
				&& Feedback.ArrivedPosition == 0 && !Feedback.NextWake);
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Visits == 2 && Arrivals == 1 && Door.Through == 6 && Wheel.CompletedStep() == 12
		&& !Wheel.Stats().PendingEvents && Before.TotalAllocCount == After.TotalAllocCount
		&& Before.TotalFreeCount == After.TotalFreeCount);
}

void CheckInterruptions(FContext& C)
{
	FDoorMotion Exact{ 0, 0, 90 };
	auto Each = Exact;
	const FDoorInput Close{ 0, false };
	constexpr std::array Positions{ 10u, 20u, 30u, 20u, 10u, 0u, 0u, 0u };
	FDoorFeedback Feedback;
	for (std::size_t Step = 1; Step <= Positions.size(); ++Step)
	{
		MAHO_TEST_REQUIRE(C, AdvanceDoor(Each, Travel, Step, Feedback, Step == 3 ? &Close : nullptr));
		MAHO_TEST_CHECK(C, Each.Position == Positions[Step - 1] && Feedback.ArrivedAt == (Step == 6 ? 6u : 0u));
	}
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Exact, Travel, 3, Feedback, &Close) && Exact.Position == 30 && !Feedback.ArrivedAt);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Exact, Travel, 8, Feedback) && Exact == Each
		&& Feedback.ArrivedAt == 6 && !Feedback.NextWake);

	// Interrupt a predicted opening at the first external contact. A target
	// change while blocked does not accumulate elapsed motion for later.
	const FDoorInput Block{ 90, true }, Reverse{ 7, true }, Resume{ 7, false }, Open{ 42, false };
	FDoorMotion Door{ 0, 0, 90 };
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 3, Feedback, &Block)
		&& Door.Position == 30 && Door.bBlocked && !Feedback.NextWake && !Feedback.ArrivedAt);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 6, Feedback, &Reverse)
		&& Door.Position == 30 && Door.Target == 7 && !Feedback.NextWake);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 12, Feedback, &Resume)
		&& Door.Position == 30 && !Door.bBlocked && Feedback.NextWake == 15);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 14, Feedback)
		&& Door.Position == 10 && !Feedback.ArrivedAt && Feedback.NextWake == 15);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 15, Feedback, &Open) && Door.Position == 7
		&& Feedback.ArrivedAt == 15 && Feedback.ArrivedPosition == 7 && Feedback.NextWake == 19);
	const FDoorInput Stop{ 27, false };
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Travel, 17, Feedback, &Stop)
		&& Door.Position == 27 && !Feedback.ArrivedAt && !Feedback.NextWake);
}

void CheckWindows(FContext& C)
{
	// Independent integer stepping includes shortened last moves in both directions.
	for (std::uint32_t Speed = 1; Speed <= 9; ++Speed)
	for (std::uint32_t From = 0; From <= 7; ++From)
	for (std::uint32_t To = 0; To <= 7; ++To)
	for (bool Blocked : { false, true })
	{
		const FDoorTravel Rule{ 7, Speed };
		const FDoorMotion Start{ 11, From, To, Blocked };
		std::uint64_t Arrival{};
		auto Position = From;
		for (std::uint64_t Step = 12; Step <= 20; ++Step)
		{
			if (!Blocked && Position != To)
			{
				if (Position < To) { Position += (std::min)(Speed, To - Position); }
				else { Position -= (std::min)(Speed, Position - To); }
				if (Position == To) { Arrival = Step; }
			}
			auto Door = Start;
			FDoorFeedback Result;
			MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, Rule, Step, Result) && Door.Through == Step
				&& Door.Position == Position && Result.ArrivedAt == Arrival
				&& Result.ArrivedPosition == (Arrival ? To : 0));
			if (Blocked || Position == To) { MAHO_TEST_REQUIRE(C, !Result.NextWake); }
			else
			{
				auto Rest = Position < To ? To - Position : Position - To;
				auto Due = Step;
				while (Rest) { Rest -= (std::min)(Rest, Speed); ++Due; }
				MAHO_TEST_REQUIRE(C, Result.NextWake == Due);
			}
		}
	}
}

void CheckLimits(FContext& C)
{
	constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();
	constexpr auto Max = (std::numeric_limits<std::uint32_t>::max)();
	const auto Reject = [&](FDoorMotion Door, FDoorTravel Rule, std::uint64_t Step, const FDoorInput* Input = nullptr)
	{
		const auto Original = Door;
		const FDoorFeedback Sentinel{ 4, 7, 3 };
		auto Out = Sentinel;
		MAHO_TEST_CHECK(C, !AdvanceDoor(Door, Rule, Step, Out, Input) && Door == Original && Out == Sentinel);
	};
	const FDoorInput Invalid{ 91, true }, Reopen{ 90, false };
	const FDoorMotion Start{ 1, 10, 90 };
	Reject(Start, Travel, 1);
	Reject(Start, Travel, 0);
	Reject(Start, { 0, 1 }, 2);
	Reject(Start, { 90, 0 }, 2);
	Reject({ 1, 91, 90 }, Travel, 2);
	Reject({ 1, 10, 91, true }, Travel, 2);
	Reject(Start, Travel, 10, &Invalid);
	Reject({ Last - 1, 10, 0 }, Travel, Last, &Reopen);
	Reject({ Last - 1, 0, 90 }, Travel, Last);
	std::uint64_t Due = 7;
	MAHO_TEST_CHECK(C, !NextDoorWake({ Last - 1, 0, 90 }, Travel, Due) && Due == 7);

	FDoorMotion Door{ Last - Max, 0, Max };
	FDoorFeedback Out;
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, { Max, 1 }, Last - 1, Out)
		&& Door.Position == Max - 1 && Out.NextWake == Last && !Out.ArrivedAt);
	MAHO_TEST_REQUIRE(C, AdvanceDoor(Door, { Max, 1 }, Last, Out)
		&& Door.Position == Max && Out.ArrivedAt == Last && !Out.NextWake);
	Door = { 0, Max, 0 };
	MAHO_TEST_CHECK(C, AdvanceDoor(Door, { Max, Max }, Last, Out)
		&& Door.Position == 0 && Out.ArrivedAt == 1 && !Out.NextWake);
}

void CheckDoor(FContext& C)
{
	CheckSchedule(C);
	CheckInterruptions(C);
	CheckWindows(C);
	CheckLimits(C);
}
} // namespace

MAHO_TEST_CASE("World.DoorMotion", CheckDoor)
