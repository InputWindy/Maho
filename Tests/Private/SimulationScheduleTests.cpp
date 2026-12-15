/// @file CPU-only logical schedule, retry semantics and steady-state cost.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SimulationClock.h>
#include <GameWorld/SimulationSchedule.h>

#include <array>
#include <chrono>
#include <format>
#include <optional>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FStep = std::uint64_t;
using FIndex = std::uint32_t;

void CheckPolicies(Test::FCaseContext& Context)
{
	using E = EAdvanceType;
	FSimulationSchedule Wheel(5, 5, 1);
	MAHO_TEST_CHECK(Context, !Wheel.Register({}, {}, { E::Bounded }).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.Register({}, {}, { E::Analytic, 2 }).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.Register({}, { 1 }, { E::EventDriven }).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.Register({}, {}, { static_cast<E>(255) }).IsValid());
	constexpr std::array Policies{ FAdvancePolicy{ E::Fixed }, FAdvancePolicy{ E::Bounded, 2 },
		FAdvancePolicy{ E::Analytic }, FAdvancePolicy{ E::Approximate }, FAdvancePolicy{ E::EventDriven } };
	constexpr std::array<FStep, 5> Widths{ 1, 2, 5, 5, 5 };
	for (FIndex I = 0; I < Policies.size(); ++I)
	{
		const bool bSignals = Policies[I].Type == E::EventDriven;
		const auto H = Wheel.Register({ I, 0 }, { bSignals ? 0u : 5u, false }, Policies[I]);
		MAHO_TEST_REQUIRE(Context, H.IsValid());
		if (bSignals)
		{
			MAHO_TEST_REQUIRE(Context, Wheel.QueueEvent(H, 5, 0, 0).IsValid());
			MAHO_TEST_CHECK(Context, !Wheel.SetRate(H, { 1 }));
		}
	}

	FSimulationClock Clock(1.0);
	Clock.SetPaused(true);
	MAHO_TEST_REQUIRE(Context, Clock.Accumulate(100.0) && !Clock.CanStep() && Wheel.CompletedStep() == 0);
	for (FStep Step = 1; Step <= 5; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, Clock.RequestSteps() && Clock.CanStep() && Wheel.Prepare(Clock.CompletedSteps() + 1));
		if (Step < 5)
		{
			MAHO_TEST_CHECK(Context, Wheel.Due().empty() && Wheel.Stats().TimerVisits == 0 && Wheel.Stats().EventVisits == 0);
		}
		else
		{
			MAHO_TEST_REQUIRE(Context, Wheel.Due().size() == Policies.size());
			for (FIndex I = 0; I < Policies.size(); ++I)
			{
				const auto& Row = Wheel.Due()[I];
				MAHO_TEST_REQUIRE(Context, Row.Key.System == I && Row.Policy.Type == Policies[I].Type);
				FStep Cursor = 0, Count = 0;
				const auto Width = Widths[I];
				MAHO_TEST_REQUIRE(Context, Row.ForEachInterval([&](FStep Start, FStep End)
				{
					if (Start != Cursor || End != (std::min)(Start + Width, Step)) { return false; }
					++Count;
					Cursor = End;
					return true;
				}));
				MAHO_TEST_CHECK(Context, Count == Row.IntervalCount() && Cursor == Step);
				MAHO_TEST_CHECK(Context, !Row.ForEachInterval([](FStep, FStep) { return false; }));
			}
		}
		MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && Clock.CommitStep() && !Clock.CanStep());
	}
}

void CheckSignals(Test::FCaseContext& Context, bool bReverse)
{
	FSimulationSchedule Wheel(2, 8, 5);
	const auto First = Wheel.Register({ 3, bReverse ? 2u : 1u }, { 8, false }, { EAdvanceType::Analytic });
	const auto Second = Wheel.Register({ 3, bReverse ? 1u : 2u }, { 8, false }, { EAdvanceType::Analytic });
	const auto A = bReverse ? Second : First;
	const auto B = bReverse ? First : Second;
	MAHO_TEST_REQUIRE(Context, Wheel.QueueEvent(A, 3, 1, 10).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.QueueEvent(B, 3, 1, 0).IsValid());
	for (FStep I = 1; I <= 4; ++I)
	{
		const auto Order = bReverse ? 5 - I : I;
		MAHO_TEST_REQUIRE(Context, Wheel.QueueEvent(Order == 2 ? B : A, 8, Order, Order == 4 ? 40 : 10).IsValid());
	}
	MAHO_TEST_CHECK(Context, !Wheel.Cancel(B) && !Wheel.QueueEvent(B, 1, 3, 0).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.Abort() && !Wheel.Acknowledge() && !Wheel.Prepare(2));
	for (FStep Step = 1; Step <= 16; ++Step)
	{
		if (Step == 8) { MAHO_TEST_REQUIRE(Context, Wheel.Wake(A) && Wheel.Wake(A)); }
		for (int Trial = 0; Trial < 2; ++Trial)
		{
			MAHO_TEST_REQUIRE(Context, Wheel.Prepare(Step));
			MAHO_TEST_CHECK(Context, !Wheel.Prepare(Step) && !Wheel.Cancel(A) && !Wheel.SetRate(A, { 1 })
				&& !Wheel.Wake(B) && !Wheel.QueueEvent(A, Step + 1, 1, 0).IsValid());
			const auto Rows = Wheel.Due();
			const auto Events = Wheel.Events();
			if (Step == 3)
			{
				MAHO_TEST_REQUIRE(Context, Rows.size() == 1 && Events.size() == 1);
				MAHO_TEST_CHECK(Context, Rows[0].Handle == A && Rows[0].bEvent && !Rows[0].bPeriodic
					&& Rows[0].LastStep == 0 && Rows[0].TargetStep == 3 && Events[0].Step == 3);
			}
			else if (Step == 8)
			{
				MAHO_TEST_REQUIRE(Context, Rows.size() == 2 && Events.size() == 4);
				MAHO_TEST_CHECK(Context, Rows[0].Handle == A && Rows[0].bEvent && Rows[0].bWake && Rows[0].bPeriodic
					&& Rows[0].LastStep == 3 && Rows[0].TargetStep == 8);
				MAHO_TEST_CHECK(Context, Rows[1].Handle == B && Rows[1].bEvent && !Rows[1].bWake && Rows[1].bPeriodic
					&& Rows[1].LastStep == 0 && Rows[1].TargetStep == 8);
				for (FIndex I = 0; I < Events.size(); ++I)
				{
					const auto& Event = Events[I];
					MAHO_TEST_CHECK(Context, Event.Step == 8 && Event.Order == I + 1
						&& Event.Payload == (I == 3 ? 40u : 10u) && Event.Handle == (I == 1 ? B : A));
				}
			}
			else if (Step == 16)
			{
				MAHO_TEST_REQUIRE(Context, Rows.size() == 2 && Events.empty());
				for (const auto& Row : Rows)
				{
					MAHO_TEST_CHECK(Context, Row.LastStep == 8 && Row.bPeriodic && !Row.bEvent && !Row.bWake);
				}
			}
			else { MAHO_TEST_CHECK(Context, Rows.empty() && Events.empty()); }
			if (!Trial)
			{
				MAHO_TEST_REQUIRE(Context, Wheel.Abort() && Wheel.CompletedStep() == Step - 1);
			}
			else { MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && Wheel.CompletedStep() == Step); }
			MAHO_TEST_CHECK(Context, Wheel.Due().empty() && Wheel.Events().empty() && !Wheel.Acknowledge());
		}
	}
	MAHO_TEST_CHECK(Context, Wheel.Stats().PendingEvents == 0 && Wheel.Cancel(A) && Wheel.Cancel(B));
}

void CheckLimits(Test::FCaseContext& Context)
{
	FSimulationSchedule Invalid(1, 0), Other(1, 4, 1);
	MAHO_TEST_CHECK(Context, !Invalid.IsValid() && !Invalid.Prepare(1) && !Invalid.Register({}).IsValid());
	std::optional<FSimulationSchedule> Storage(std::in_place, 2, 4, 1, 0, 1);
	auto& Wheel = *Storage;
	const auto A = Wheel.Register({}, { 4, false });
	const auto Foreign = Other.Register({});
	MAHO_TEST_REQUIRE(Context, A.IsValid() && Foreign.IsValid() && !Wheel.Register({}).IsValid());
	MAHO_TEST_CHECK(Context, !Wheel.Contains(Foreign) && !Wheel.Wake(Foreign) && !Other.Cancel(A));
	MAHO_TEST_CHECK(Context, !Wheel.QueueEvent(A, 0, 1, 1).IsValid() && !Wheel.QueueEvent(A, 5, 1, 1).IsValid());
	const auto Ticket = Wheel.QueueEvent(A, 4, 1, 1);
	MAHO_TEST_REQUIRE(Context, Ticket.IsValid() && !Other.CancelEvent(Ticket) && Wheel.CancelEvent(Ticket));
	MAHO_TEST_REQUIRE(Context, Wheel.Cancel(A) && !Wheel.Cancel(A));
	const auto B = Wheel.Register({});
	MAHO_TEST_REQUIRE(Context, B.IsValid() && A.Index == B.Index && A.Generation != B.Generation);
	MAHO_TEST_CHECK(Context, !Wheel.Contains(A) && !Wheel.SetRate(A, { 1 }) && !Wheel.QueueEvent(A, 1, 1, 1).IsValid());
	const auto C = Wheel.Register({ 1, 0 }, { 1 });
	MAHO_TEST_REQUIRE(Context, C.IsValid() && Wheel.Find({}) == B && !Wheel.Register({ 1, 1 }).IsValid());
	const auto Current = Wheel.QueueEvent(B, 1, 1, 1);
	MAHO_TEST_REQUIRE(Context, Current.IsValid() && !Wheel.CancelEvent(Ticket) && !Wheel.Cancel(B));
	MAHO_TEST_REQUIRE(Context, !Wheel.Prepare(1) && Wheel.Stats().PendingEvents == 1 && Wheel.CompletedStep() == 0);
	MAHO_TEST_REQUIRE(Context, Wheel.Due().empty() && Wheel.Events().empty() && Wheel.Sleep(C));
	MAHO_TEST_REQUIRE(Context, Wheel.Prepare(1) && !Wheel.CancelEvent(Current) && Wheel.Due().size() == 1);
	MAHO_TEST_CHECK(Context, Wheel.Due()[0].Handle == B && Wheel.Events().size() == 1);
	MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && !Wheel.CancelEvent(Current));
	MAHO_TEST_REQUIRE(Context, Wheel.Wake(C) && Wheel.SetRate(C, { 4, false }) && Wheel.CancelWake(C));
	MAHO_TEST_CHECK(Context, !Wheel.CancelWake(C) && !Wheel.SetRate(C, { 5 }));
	for (FStep Step = 2; Step <= 5; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, Wheel.Prepare(Step) && Wheel.Due().size() == (Step == 5 ? 1u : 0u));
		MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge());
	}

	const auto End = (std::numeric_limits<FStep>::max)();
	auto& New = Storage.emplace(1, 4, 1, End - 1);
	const auto H = New.Register({}, { 1 });
	MAHO_TEST_REQUIRE(Context, H.IsValid() && !New.Contains(A) && !New.SetRate(H, { 2, false }));
	MAHO_TEST_REQUIRE(Context, !New.Prepare(End) && New.Sleep(H) && New.Wake(H) && New.Prepare(End));
	MAHO_TEST_REQUIRE(Context, New.Acknowledge() && !New.Prepare(0) && !New.Wake(H));
}

// Full scan oracle, intentionally independent of slots, chains and bucket wrap.
void CheckReference(Test::FCaseContext& Context)
{
	struct FModel
	{
		FScheduleHandle Handle;
		FStep Last{}, Next{}, Period{};
	};
	std::array<FModel, 37> Model{};
	FSimulationSchedule Wheel(static_cast<FIndex>(Model.size()), 13, 13);
	for (FIndex I = 0; I < Model.size(); ++I)
	{
		Model[I].Handle = Wheel.Register({ 1, I });
		MAHO_TEST_REQUIRE(Context, Model[I].Handle.IsValid());
	}
	for (FStep Step = 1; Step <= 1300; ++Step)
	{
		auto& Change = Model[(Step * 11) % Model.size()];
		Change.Period = Step % 14;
		Change.Next = Change.Period ? Step - 1 + Change.Period : 0;
		MAHO_TEST_REQUIRE(Context, Wheel.SetRate(Change.Handle, { static_cast<FIndex>(Change.Period), false }));
		auto& Wake = Model[Step * 7 % Model.size()];
		MAHO_TEST_REQUIRE(Context, Wheel.Wake(Wake.Handle));
		const auto Lag = Step % 13;
		const auto Signal = Model[(Step + Lag) % Model.size()].Handle;
		MAHO_TEST_REQUIRE(Context, Wheel.QueueEvent(Signal, Step + Lag, Step, Step).IsValid());
		MAHO_TEST_REQUIRE(Context, Wheel.Prepare(Step));
		std::size_t ExpectedEvents = 0;
		for (auto From = Step > 12 ? Step - 12 : 1; From <= Step; ++From)
		{
			if (From + From % 13 == Step)
			{
				MAHO_TEST_REQUIRE(Context, ExpectedEvents < Wheel.Events().size());
				const auto& Event = Wheel.Events()[ExpectedEvents++];
				MAHO_TEST_REQUIRE(Context, Event.Order == From && Event.Handle == Model[Step % Model.size()].Handle);
			}
		}
		MAHO_TEST_REQUIRE(Context, Wheel.Events().size() == ExpectedEvents);
		std::size_t Selected = 0;
		for (FIndex I = 0; I < Model.size(); ++I)
		{
			auto& Item = Model[I];
			const bool bPeriodic = Item.Next == Step;
			const bool bWake = &Item == &Wake;
			const bool bEvent = ExpectedEvents && I == Step % Model.size();
			if (!bPeriodic && !bWake && !bEvent) { continue; }
			MAHO_TEST_REQUIRE(Context, Selected < Wheel.Due().size());
			const auto& Row = Wheel.Due()[Selected++];
			MAHO_TEST_REQUIRE(Context, Row.Handle == Item.Handle && Row.Key.Group == I
				&& Row.bPeriodic == bPeriodic && Row.bWake == bWake && Row.bEvent == bEvent
				&& Row.TargetStep == Step && Row.LastStep == Item.Last);
			Item.Last = Step;
			if (bPeriodic) { Item.Next += Item.Period; }
		}
		MAHO_TEST_REQUIRE(Context, Wheel.Due().size() == Selected && Wheel.Acknowledge());
	}
}

// Match an already-running wheel to a later join with reversed physical slots.
// Sleep and rejoin must recover the absolute phase without resetting LastStep.
void CheckPhase(Test::FCaseContext& Context)
{
	constexpr FIndex Count = 128, Period = 17;
	FSimulationSchedule Running(Count, Period), Joining(Count, Period, 0, 9);
	std::array<FScheduleHandle, Count> Handles{};
	for (FIndex I = 0; I < Count; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Running.Register({ 7, I }, { Period }).IsValid());
		Handles[Count - 1 - I] = Joining.Register({ 7, Count - 1 - I }, { Period });
		MAHO_TEST_REQUIRE(Context, Handles[Count - 1 - I].IsValid());
	}
	std::array<FStep, Count> Last{};
	const auto Before = FMemory::CaptureSnapshot();
	for (FStep Step = 1; Step <= 128; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, Running.Prepare(Step));
		if (Step > 9)
		{
			if (Step == 29 || Step == 67)
			{
				for (auto H : Handles)
				{
					MAHO_TEST_REQUIRE(Context, Step == 29 ? Joining.Sleep(H) : Joining.SetRate(H, { Period }));
				}
			}
			MAHO_TEST_REQUIRE(Context, Joining.Prepare(Step));
			if (Step >= 29 && Step < 67)
			{
				MAHO_TEST_CHECK(Context, Joining.Due().empty() && !Joining.Stats().TimerVisits);
			}
			else
			{
				MAHO_TEST_REQUIRE(Context, Running.Due().size() == Joining.Due().size());
				for (FIndex I = 0; I < Joining.Due().size(); ++I)
				{
					const auto& Row = Joining.Due()[I];
					MAHO_TEST_REQUIRE(Context, Row.Key == Running.Due()[I].Key && Row.Key.Group < Count);
					auto& Previous = Last[Row.Key.Group];
					MAHO_TEST_REQUIRE(Context, Row.LastStep == (Previous ? Previous : 9) && Row.TargetStep == Step);
					Previous = Step;
				}
			}
			MAHO_TEST_REQUIRE(Context, Joining.Acknowledge());
		}
		MAHO_TEST_REQUIRE(Context, Running.Acknowledge());
	}
	MAHO_TEST_CHECK(Context, Before.TotalAllocCount == FMemory::CaptureSnapshot().TotalAllocCount);
	for (const auto Step : Last) { MAHO_TEST_CHECK(Context, Step > 128 - Period); }
}

void CheckSchedule(Test::FCaseContext& Context)
{
	CheckPolicies(Context);
	if (!Context.IsAborted()) { CheckSignals(Context, false); }
	if (!Context.IsAborted()) { CheckSignals(Context, true); }
	if (!Context.IsAborted()) { CheckLimits(Context); }
	if (!Context.IsAborted()) { CheckReference(Context); }
	if (!Context.IsAborted()) { CheckPhase(Context); }
}

using FClock = std::chrono::steady_clock;
constexpr FIndex KPeriod = 32;
constexpr FIndex KSteps = KPeriod * 8;
constexpr FIndex KP99 = (99 * KSteps + 99) / 100 - 1;

void Measure(Test::FCaseContext& Context, FIndex Count, bool bSparse, bool bStagger)
{
	constexpr FIndex KWakes = 10;
	std::array<FScheduleHandle, KWakes> Wakes{};
	std::vector<FStep> Previous(Count);
	std::array<double, KSteps> Ns{};
	std::array<FIndex, KSteps> Visits{};
	const auto Initial = FMemory::CaptureSnapshot();
	FSimulationSchedule Wheel(Count, KPeriod, 0, 0, bSparse ? KWakes : Count);
	const auto Reserved = FMemory::CaptureSnapshot();
	const auto Begin = FClock::now();
	for (FIndex I = 0; I < Count; ++I)
	{
		const auto H = Wheel.Register({ 1, I }, { bSparse ? 0u : KPeriod, bStagger }, { EAdvanceType::Analytic });
		MAHO_TEST_REQUIRE(Context, H.IsValid());
		const auto Stride = Count / KWakes;
		if (!(I % Stride)) { Wakes[I / Stride] = H; }
	}
	const auto RegistrationNs = std::chrono::duration<double, std::nano>(FClock::now() - Begin).count();
	const auto Built = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Built.TotalAllocCount == Reserved.TotalAllocCount && Wheel.Stats().Registered == Count);

	if (bSparse)
	{
		MAHO_TEST_REQUIRE(Context, Wheel.Prepare(1) && Wheel.Due().empty() && Wheel.Stats().TimerVisits == 0
			&& Wheel.Stats().EventVisits == 0 && Wheel.Abort());
	}
	FStep Total = 0;
	for (FIndex I = 0; I < KSteps + KPeriod; ++I)
	{
		const auto Start = FClock::now();
		if (bSparse)
		{
			for (auto H : Wakes) { MAHO_TEST_REQUIRE(Context, Wheel.Wake(H)); }
		}
		MAHO_TEST_REQUIRE(Context, Wheel.Prepare(I + 1));
		const auto Prepared = FClock::now();
		const auto& Stats = Wheel.Stats();
		MAHO_TEST_REQUIRE(Context, Stats.TimerVisits == Stats.Selected && !Stats.EventVisits
			&& Stats.Selected == Wheel.Due().size() && (!bSparse || Stats.Selected == KWakes));
		for (const auto& Row : Wheel.Due())
		{
			MAHO_TEST_REQUIRE(Context, Row.Key.Group < Count);
			auto& Last = Previous[Row.Key.Group];
			MAHO_TEST_REQUIRE(Context, Last == Row.LastStep && Row.TargetStep == I + 1
				&& (!Last || Row.TargetStep - Last == (bSparse ? 1u : KPeriod)));
			Last = Row.TargetStep;
		}
		const auto Confirm = FClock::now();
		MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge());
		const auto End = FClock::now();
		if (I >= KPeriod)
		{
			Ns[I - KPeriod] = std::chrono::duration<double, std::nano>((Prepared - Start) + (End - Confirm)).count();
			Visits[I - KPeriod] = Stats.TimerVisits;
			Total += Stats.Selected;
		}
	}
	const auto Final = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Final.TotalAllocCount == Built.TotalAllocCount && Final.TotalCurrentBytes == Built.TotalCurrentBytes);
	std::sort(Ns.begin(), Ns.end());
	std::sort(Visits.begin(), Visits.end());
	MAHO_TEST_CHECK(Context, Total == (bSparse ? KWakes * KSteps : Count * KSteps / KPeriod));
	if (bSparse) { MAHO_TEST_CHECK(Context, Visits.back() == KWakes); }
	else if (bStagger) { MAHO_TEST_CHECK(Context, Visits.back() < 2 * Count / KPeriod && Visits.front() > 0); }
	else { MAHO_TEST_CHECK(Context, Visits.back() == Count && Visits[KP99] == Count && Visits.front() == 0); }
	Context.Report(std::format("schedule groups={} sparse={} stagger={} samples={} total={} visitsP99={} visitsMax={}"
		" allocs={} reservedBytes={} liveDeltaBytes={} peakBytes={} registrationNs={:.0f}"
		" stepP50Ns={:.0f} stepP99Ns={:.0f} stepMaxNs={:.0f}",
		Count, bSparse, bStagger, KSteps, Total, Visits[KP99], Visits.back(),
		Final.TotalAllocCount - Reserved.TotalAllocCount, Wheel.Stats().ReservedBytes,
		Final.TotalCurrentBytes - Initial.TotalCurrentBytes, Final.TotalPeakBytes,
		RegistrationNs, Ns[KSteps / 2], Ns[KP99], Ns.back()));
}

void CheckScheduleScale(Test::FCaseContext& Context)
{
	for (auto Count : { 10000u, 100000u, 1000000u })
	{
		Measure(Context, Count, true, false);
		if (Context.IsAborted()) { return; }
	}
	Measure(Context, 100000, false, false);
	if (!Context.IsAborted()) { Measure(Context, 100000, false, true); }
}
} // namespace

MAHO_TEST_CASE("World.SimulationSchedule", CheckSchedule)
MAHO_TEST_CASE("World.ScheduleScale", CheckScheduleScale)
