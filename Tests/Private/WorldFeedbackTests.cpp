/// @file A committed observation and an ordered batch drive the next authorized command.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SkillExecution.h>
#include <GameWorld/WorldFeedbackStep.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <format>
#include <latch>
#include <optional>
#include <stdexcept>
#include <variant>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EScheduledSceneType;
using C = ESkillCommand;
using T = ESkillEventType;
using P = ESkillPhase;
using FOrders = TControlCommands<C>;
using FFact = std::variant<T, std::uint64_t>;
using FLoop = TWorldFeedbackStep<FFact, FOrders>;
constexpr FEntityGuid KActor{ 1, 1 }, KSource{ 2, 1 };
constexpr double KSeconds = 1.0 / 60;
constexpr auto Current = [](const FPreparationTicket& Ticket) { return Ticket.Revision == 1; };

// Failing inside either callback cannot expose a prefix, even when the
// application returns true after running out of space.
void CheckOverflow(FContext& Context, FTaskSystem& Tasks, bool DuringWrite)
{
	FSceneStep3d Scene(nullptr, Tasks, KSeconds);
	FSimulationSchedule Schedule(1, 2);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 1);
	TControlStep Driver(Scheduled, Orders);
	const auto Host = Tasks.Advance(Tasks.Frame() + 1);
	MAHO_TEST_REQUIRE(Context, Scene.RequestSteps() && Orders.BeginStep(1) && Orders.Prepare());
	unsigned Calls{};
	const auto Write = [&](auto& Sink, auto, auto, const FOrders&)
	{
		++Calls;
		if (!Sink.Append(T::Started) || Sink.Remaining()) { return false; }
		if (DuringWrite) { (void)Sink.Append(T::Committed); }
		return true;
	};
	const auto Deliver = [&](auto& Sink, auto)
	{
		++Calls;
		(void)Sink.Append(T::Committed);
		return true;
	};
	{
		FLoop Invalid(Driver, 0, 1);
		MAHO_TEST_REQUIRE(Context, Invalid.Advance(Host, 1, Current, Write, Deliver).Status == E::PreparationRejected
			&& !Calls && Orders.IsPrepared());
	}
	FLoop Loop(Driver, 2, 1);
	MAHO_TEST_REQUIRE(Context, Loop.Capacity() == 1 && Loop.Abort(1) && Orders.BeginStep(1) && Orders.Prepare());
	const auto Result = Loop.Advance(Host, 1, Current, Write, Deliver);
	MAHO_TEST_CHECK(Context, Result.Status == E::Halted && Result.Scene.Status == ESceneStepType::WriterFailed
		&& Calls == (DuringWrite ? 1u : 2u) && !Loop.PendingStep() && !Loop.PendingReaders()
		&& !Loop.Consume(0, 1, [](auto, auto) { return true; }) && !Loop.Abort(1)
		&& Loop.RetryPublication(1).Status == E::Halted && Loop.Advance(Host, 1, Current, Write, Deliver).Status == E::Halted);
}

struct FState
{
	FSkillExecution Skill{};
	std::uint64_t Balance = 6;
	bool operator==(const FState&) const = default;
};

struct FObserver final : IGameWorldSystem
{
	FEntity Actor{};
	FState Seen{};
	unsigned Samples{};

	std::string_view GetName() const noexcept override { return "FeedbackObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto* Row = std::as_const(World).GetComponent<FState>(Actor);
		if (!Row) { throw std::runtime_error("missing feedback state"); }
		(void)Tasks.AddTask("SampleSkill", [&](FTaskBuilder& Builder)
		{
			const auto Input = Builder.Read(*Row);
			const auto Output = Builder.Write(Seen);
			const auto Count = Builder.Write(Samples);
			return [=] { *Output = *Input; ++*Count; };
		});
	}
};

constexpr std::array<FState, 4> KStates{ {
	{ { 1, 5, 0, P::Active }, 4 }, { { 2 }, 4 }, { { 3 }, 4 }, { { 4, 8, 0, P::Active }, 2 }
} };
// Step 1 contains two equal pulses, followed by a skill start and a timer.
// Cancellation leaves step 3 with no facts. Its empty batch enables a restart.
constexpr std::array<FFact, 8> KFacts{ T::RejectedIdle, T::RejectedIdle, T::Started, T::Committed,
	std::uint64_t{ 17 }, T::Cancelled, T::Started, T::Committed };
constexpr std::array<std::size_t, 5> KOffsets{ 0, 5, 6, 6, 8 };

void Replay(FContext& Context, std::uint32_t Workers, bool Reverse)
{
	FObserver Observer;
	std::latch WorkersReady(Workers);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto& Tasks = *Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, World && Pool && Pool->GetWorkerCount() == Workers && World->RegisterSystem(&Observer));
	// The allocation counters are process-wide. Wait for every worker to
	// finish naming its thread before measuring feedback consumption.
	for (std::uint32_t I = 0; I < Workers; ++I)
	{
		Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->arrive_and_wait(); }, &WorkersReady });
	}
	WorkersReady.wait();
	CheckOverflow(Context, Tasks, Reverse);
	if (Context.IsAborted()) { return; }

	FSceneStep3d Scene(World, Tasks, KSeconds);
	FSimulationSchedule Schedule(1, 4, 1);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 3);
	TControlStep Control(Scheduled, Orders);
	FLoop Loop(Control, 2, 5);
	const auto Grant = Orders.Grant(Orders.Bind(Orders.Register({ KActor }), KSource));
	const auto Group = Schedule.Register({ 1, 1 }, { 1, false });
	FPreparationTicket Ticket;
	MAHO_TEST_REQUIRE(Context, Grant && Group.IsValid() && Schedule.QueueEvent(Group, 1, 1, 17).IsValid()
		&& Queue.Enqueue({ 1, 1, 1, 1 }, Ticket) == EPreparationType::Accepted && Scene.RequestSteps(KStates.size())
		&& World->GetRegistry()->ConfigureChanges(1024) && Scene.EnableScene({ 3, 1 }));
	auto& Dynamic = *Scene.GetScene();
	const auto Box = Dynamic.Library().AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	FSceneSpawn3d Spawn{};
	Spawn.Id = KActor;
	Spawn.Collision = FCollisionProxy{ Set };
	MAHO_TEST_REQUIRE(Context, Set.IsValid());

	unsigned Writes{}, Ends{}, Unexpected{}, Commands{}, Repairs{}, Retries{};
	std::array<std::size_t, 2> Totals{};
	std::optional<C> Decision;
	const auto UnexpectedRead = [&](auto, auto) { ++Unexpected; return true; };
	for (std::uint64_t Step = 1; Step <= KStates.size(); ++Step)
	{
		auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(Context, Orders.BeginStep(Step));
		FSceneInput3d Input;
		if (Step == 1)
		{
			Input.Local = { &Spawn, 1 };
			using F = FOrders::FInput;
			std::array Batch{ F{ Grant, Step, 0, C::Cancel }, F{ Grant, Step, 1, C::Cancel }, F{ Grant, Step, 2, C::Start } };
			if (Reverse) { std::reverse(Batch.begin(), Batch.end()); }
			MAHO_TEST_REQUIRE(Context, Orders.Submit(Batch));
		}
		else if (Decision)
		{
			MAHO_TEST_REQUIRE(Context, Orders.Submit(Grant, Step, 0, *Decision));
			Decision.reset();
		}
		const auto Write = [&](FLoop::FSink& Sink, auto Due, auto Tickets, const FOrders& Requests)
		{
			++Writes;
			if (Due.size() != 1 || Due[0].Handle != Group || Due[0].TargetStep != Step
				|| (Step == 1 && (Tickets.size() != 1 || Tickets[0] != Ticket))
				|| Loop.PendingReaders() || Loop.Consume(0, Step, UnexpectedRead)) { return false; }
			if (Step == 1)
			{
				Observer.Actor = Dynamic.Entities().Find(KActor);
				if (!World->AddComponent(Observer.Actor, FState{})) { return false; }
			}
			auto* State = World->GetComponent<FState>(Observer.Actor);
			if (!State) { return false; }
			std::array<C, 3> Actions{};
			std::size_t Count{};
			for (const auto& Row : Requests.Prepared())
			{
				if (Row.Access.Key.Target != KActor || Count == Actions.size()) { return false; }
				Actions[Count++] = Row.Value;
				++Commands;
			}
			std::array<FSkillEvent, 4> Events{};
			const auto Result = AdvanceSkill(State->Skill, { 0, 4, 0, 2 }, State->Balance, Step,
				std::span{ Actions }.first(Count), Events);
			if (!Result) { return false; }
			for (const auto& Event : std::span{ Events }.first(Result.EventCount))
			{
				if (Event.Step != Step || !Sink.Append(Event.Type)) { return false; }
			}
			if (Reverse && Step == 1)
			{
				auto* Proxy = World->GetComponent<FCollisionProxy>(Observer.Actor);
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Deliver = [&](auto& Sink, auto Timers)
		{
			++Ends;
			for (const auto& Timer : Timers)
			{
				if (Timer.Handle != Group || Timer.Step != Step || !Sink.Append(Timer.Payload)) { return false; }
			}
			return true;
		};
		const auto Attempt = [&] { return Loop.Advance(Host, Step, Current, Write, Deliver, Input); };
		MAHO_TEST_REQUIRE(Context, Attempt().Status == E::PreparationRejected && !Loop.PendingStep() && Orders.Prepare());
		if (Step == 1)
		{
			MAHO_TEST_REQUIRE(Context, Attempt().Status == E::Waiting && !Loop.Consume(0, Step, UnexpectedRead)
				&& !Loop.PendingReaders() && !Writes && !Ends && Orders.Pending() == 3);
			Host = Tasks.Advance(Tasks.Frame() + 1);
			const auto Pump = Queue.Pump({ 1, 1 }, Current, [](auto, auto, auto) { return true; });
			MAHO_TEST_REQUIRE(Context, Pump.Units == 1);
		}
		auto Result = Attempt();
		if (Reverse && Step == 1)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed
				&& Observer.Seen == KStates[0] && !Scene.Clock().CompletedSteps() && !Schedule.CompletedStep()
				&& !Loop.Abort(Step) && Attempt().Status == E::Repair && Loop.RetryPublication(2).Status == E::WrongStep);
			for (unsigned I = 0; I < 2; ++I)
			{
				MAHO_TEST_REQUIRE(Context, Loop.RetryPublication(Step).Status == E::Repair && !Loop.PendingStep()
					&& !Loop.Consume(0, Step, UnexpectedRead) && !Loop.Consume(1, Step, UnexpectedRead)
					&& Writes == 1 && Ends == 1 && Orders.Pending() == 3);
				++Repairs;
			}
			auto* Proxy = World->GetComponent<FCollisionProxy>(Observer.Actor);
			MAHO_TEST_REQUIRE(Context, Proxy);
			Proxy->Set = Set;
			Result = Loop.RetryPublication(Step);
		}
		MAHO_TEST_REQUIRE(Context, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& Schedule.CompletedStep() == Step && !Orders.Pending() && !Orders.IsPrepared()
			&& Observer.Samples == Step && Observer.Seen == KStates[Step - 1] && Writes == Step && Ends == Step
			&& Loop.PendingStep() == Step && Loop.PendingReaders() == 2 && !Loop.IsPending(2, Step)
			&& !Loop.IsPending(0, Step - 1) && !Loop.Consume(0, Step - 1, UnexpectedRead) && !Loop.Consume(2, Step, UnexpectedRead));

		const auto Expected = std::span{ KFacts }.subspan(KOffsets[Step - 1], KOffsets[Step] - KOffsets[Step - 1]);
		const std::size_t First = Reverse ? 1 : 0;
		const auto Accept = [&](std::size_t Reader)
		{
			return Loop.Consume(Reader, Step, [&](auto At, auto Facts)
			{
				if (At != Step || !std::ranges::equal(Facts, Expected) || !Loop.IsPending(Reader, Step)
					|| Loop.Consume(1 - Reader, Step, UnexpectedRead) || Loop.Abort(Step)
					|| Loop.RetryPublication(Step).Status != E::Busy || Attempt().Status != E::Busy) { return false; }
				// Only reader zero controls the next step. It sees both the
				// committed level and the otherwise unrecoverable pulses.
				if (!Reader)
				{
					if (Observer.Seen.Skill.Phase == P::Active && std::ranges::count(Facts, FFact{ T::RejectedIdle }) == 2)
					{
						Decision = C::Cancel;
					}
					if (Observer.Seen.Balance >= 2 && Facts.empty()) { Decision = C::Start; }
				}
				Totals[Reader] += Facts.size();
				return true;
			});
		};
		const auto Before = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Accept(First) && !Loop.IsPending(First, Step) && Loop.IsPending(1 - First, Step)
			&& !Loop.Consume(First, Step, UnexpectedRead) && Loop.PendingReaders() == 1);
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount);
		if (Step == 1)
		{
			const auto Slow = 1 - First;
			bool Caught{};
			try
			{
				(void)Loop.Consume(Slow, Step, [](auto, auto) -> bool { throw std::runtime_error("reader"); });
			}
			catch (const std::runtime_error&) { Caught = true; }
			MAHO_TEST_REQUIRE(Context, Caught && !Loop.Consume(Slow, Step, [&](auto At, auto Facts)
			{
				if (At == Step && std::ranges::equal(Facts, Expected)) { ++Retries; }
				return false;
			}));
			MAHO_TEST_REQUIRE(Context, Retries == 1 && Loop.PendingReaders() == 1 && Loop.IsPending(Slow, Step)
				&& !Loop.IsPending(First, Step) && !Loop.Abort(Step + 1)
				&& Loop.Advance(Host, Step + 1, Current, Write, Deliver).Status == E::Busy);
		}
		MAHO_TEST_REQUIRE(Context, Accept(1 - First) && !Loop.PendingStep() && !Loop.PendingReaders()
			&& !Loop.Consume(1 - First, Step, UnexpectedRead) && !Unexpected);
	}
	MAHO_TEST_REQUIRE(Context, World->UnregisterSystem(&Observer));
	MAHO_TEST_CHECK(Context, Totals[0] == KFacts.size() && Totals[1] == KFacts.size() && Commands == 5
		&& Repairs == (Reverse ? 2u : 0u) && !Schedule.Stats().PendingEvents && !Queue.Size());
	Context.Report(std::format("workers={} reverse={} repair_failures={} writes={} deliveries={} commands={}"
		" readers=2 facts={}/{} balance={} deadline={}", Workers, Reverse, Repairs, Writes, Ends, Commands,
		Totals[0], Totals[1], Observer.Seen.Balance, Observer.Seen.Skill.Deadline));
}

void FeedbackStep(FContext& Context)
{
	for (const auto Workers : { 1u, 4u })
	{
		for (const auto Reverse : { false, true })
		{
			Replay(Context, Workers, Reverse);
			if (Context.IsAborted()) { return; }
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.FeedbackStep", FeedbackStep)
