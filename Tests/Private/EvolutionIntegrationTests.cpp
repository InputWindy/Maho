/// @file Timed door and skill, continuous motion and retry on a single world clock.
#include "TestFramework.h"

#include <GameWorld/CharacterMotion.h>
#include <GameWorld/ControlStep.h>
#include <GameWorld/DoorMotion.h>
#include <GameWorld/SkillExecution.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <format>
#include <limits>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using E = EScheduledSceneType;
using C = ESkillCommand;
using T = ESkillEventType;
using FActions = TControlCommands<C>;
using FTargets = TControlValues<FDoorInput>;
constexpr FEntityGuid KActor{ 1, 1 }, KDoor{ 1, 2 }, KFloor{ 1, 3 }, KSource{ 2, 1 };
constexpr float KSeconds = 0.25f;
constexpr FCharacterConfig KConfig{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
constexpr FDoorTravel KTravel{ 90, 10 };
constexpr FSkillRules KRules{ 2, 2, 4, 3 };
constexpr auto KDue = FSkillEvent::NoCommand;
constexpr std::array KExpectedEvents{
	FSkillEvent{ 1, 0, T::RejectedIdle }, FSkillEvent{ 1, 1, T::Started },
	FSkillEvent{ 3, KDue, T::Committed }, FSkillEvent{ 3, 0, T::RejectedBusy },
	FSkillEvent{ 5, KDue, T::Ended }, FSkillEvent{ 5, 0, T::RejectedCooldown },
	FSkillEvent{ 7, KDue, T::CooldownExpired }
};

struct FAbility
{
	FSkillExecution Skill{};
	std::uint64_t Balance = 5;
	bool operator==(const FAbility&) const = default;
};

struct FSample
{
	float X{}, Y{};
	FAbility Ability{};
	FDoorMotion Door{};
	bool operator==(const FSample&) const = default;
};
using FTrace = std::array<FSample, 8>;

// Observe real ECS rows on the world's task graph, never on a publication retry.
struct FObserver final : IGameWorldSystem
{
	FEntity Actor{}, Door{};
	FSample Seen{};
	std::uint64_t Poses{}, States{};

	std::string_view GetName() const noexcept override { return "EvolutionObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto& Read = std::as_const(World);
		const auto* Pose = Read.GetComponent<FTransformComponent>(Actor);
		const auto* Ability = Read.GetComponent<FAbility>(Actor);
		const auto* Travel = Read.GetComponent<FDoorMotion>(Door);
		if (!Pose || !Ability || !Travel) { throw std::runtime_error("missing evolution row"); }
		(void)Tasks.AddTask("EvolutionPose", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Pose);
			const auto X = Builder.Write(Seen.X);
			const auto Y = Builder.Write(Seen.Y);
			const auto Count = Builder.Write(Poses);
			return [=] { *X = In->Position.X; *Y = In->Position.Y; ++*Count; };
		});
		(void)Tasks.AddTask("EvolutionState", [&](FTaskBuilder& Builder)
		{
			const auto A = Builder.Read(*Ability);
			const auto D = Builder.Read(*Travel);
			const auto Saved = Builder.Write(Seen.Ability);
			const auto Position = Builder.Write(Seen.Door);
			const auto Count = Builder.Write(States);
			return [=] { *Saved = *A; *Position = *D; ++*Count; };
		});
	}
};

void Replay(Test::FCaseContext& Context, FTrace& Trace, std::uint32_t Workers, std::uint32_t Budget, bool Reverse)
{
	FObserver Observer;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto& Tasks = *Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(Context, World && Runtime.GetWorkerPool()->GetWorkerCount() == Workers && World->RegisterSystem(&Observer));

	FSceneStep3d Scene(World, Tasks, KSeconds);
	FSimulationSchedule Schedule(3, 16, 2);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FTargets Targets(1, 1, 1);
	FActions Actions(1, 1, 2);
	TControlStep Driver(Scheduled, Targets, Actions);
	const auto Door = Targets.Register({ KDoor });
	const auto Turn = Targets.Grant(Targets.Bind(Door, KSource));
	const auto Cast = Actions.Grant(Actions.Bind(Actions.Register({ KActor, 1 }), KSource));
	const auto MoveGroup = Schedule.Register({ 1, 1 }, { 1, false });
	const auto SkillGroup = Schedule.Register({ 2, 1 }, {}, { EAdvanceType::EventDriven });
	const auto DoorGroup = Schedule.Register({ 3, 1 }, {}, { EAdvanceType::Analytic });
	MAHO_TEST_REQUIRE(Context, Turn && Cast && MoveGroup.IsValid() && SkillGroup.IsValid() && DoorGroup.IsValid()
		&& World->GetRegistry()->ConfigureChanges(1024) && Scene.EnableScene({ 3, 1 }) && Scene.RequestSteps(Trace.size()));

	// The motor accepts a spatial index. The published scene and the immutable
	// query snapshot use the same stationary floor, with no moving blockers.
	FSpatialIndex Geometry;
	FCharacterMotion Motor;
	auto& Dynamic = *Scene.GetScene();
	const FVec3 Low{ -10, -1, -10 }, High{ 10, 0, 10 };
	const auto Box = Dynamic.Library().AddBox(Low, High);
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	std::array<FSceneSpawn3d, 3> Initial{}, Extras{};
	Initial[0].Id = KFloor;
	Initial[0].Collision = FCollisionProxy{ Set };
	Initial[1].Id = KActor;
	Initial[1].Position = { 0, 3.25, 0 };
	Initial[2].Id = KDoor;
	FPreparationTicket Ticket;
	const auto Current = [](const FPreparationTicket& Item) { return Item.Revision == 1; };
	MAHO_TEST_REQUIRE(Context, Set.IsValid() && Geometry.Build(std::array{ FSpatialShape::Box(KFloor, Low, High) })
		&& Queue.Enqueue({ 1, 1, 3, 3 }, Ticket) == EPreparationType::Accepted);

	FScheduleEventHandle DoorAlarm;
	std::array<FSkillEvent, KExpectedEvents.size()> Events{};
	std::size_t EventCount{};
	std::uint32_t Waits{}, Repairs{}, Writes{}, Deliveries{}, Moves{}, Skills{}, Doors{}, Alarms{}, Commands{};
	for (std::uint64_t Step = 1; Step <= Trace.size(); ++Step)
	{
		auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(Context, Targets.BeginStep(Step) && Actions.BeginStep(Step));
		if (Step == 1)
		{
			std::array<FActions::FInput, 2> Batch{ { { Cast, Step, 0, C::Cancel }, { Cast, Step, 1, C::Start } } };
			if (Reverse) { std::reverse(Batch.begin(), Batch.end()); }
			MAHO_TEST_REQUIRE(Context, Actions.Submit(Batch));
		}
		if (Step == 3) { MAHO_TEST_REQUIRE(Context, Targets.Submit(Turn, Step, 0, { 0, false })); }
		if (Step == 3 || Step == 5) { MAHO_TEST_REQUIRE(Context, Actions.Submit(Cast, Step, 0, C::Start)); }
		MAHO_TEST_REQUIRE(Context, Targets.Prepare() && Actions.Prepare());
		if (!Targets.Changed().empty()) { MAHO_TEST_REQUIRE(Context, Schedule.Wake(DoorGroup)); }
		if (!Actions.Prepared().empty()) { MAHO_TEST_REQUIRE(Context, Schedule.Wake(SkillGroup)); }

		FSceneInput3d Input;
		if (Step == 1) { Input.Local = Initial; }
		if (Step == 3) { Input.Local = Extras; }
		FDoorFeedback DoorResult{};
		std::uint64_t SkillWake{};
		bool DoorUpdated{};
		const auto Write = [&](auto Due, auto Tickets, const FTargets& Intent, const FActions& Requests)
		{
			++Writes;
			if (Step == 3 && (Tickets.size() != 1 || Tickets[0] != Ticket
				|| !Dynamic.Entities().Find(Extras.back().Id).IsValid())) { return false; }
			const auto Actor = Dynamic.Entities().Find(KActor);
			const auto Gate = Dynamic.Entities().Find(KDoor);
			if (Step == 1)
			{
				Observer.Actor = Actor;
				Observer.Door = Gate;
				if (!World->AddComponent(Actor, FAbility{})
					|| !World->AddComponent(Actor, FCharacterMotionState{ { 0, 3.25f, 0 } })
					|| !World->AddComponent(Gate, FDoorMotion{ 0, 0, 90 })) { return false; }
			}

			// Motion consumes the skill phase at the START of the interval.
			// Skill commands and the door snapshot apply at its END.
			for (const auto& Work : Due)
			{
				if (Work.TargetStep != Step) { return false; }
				if (Work.Handle == MoveGroup)
				{
					const auto* Ability = std::as_const(*World).GetComponent<FAbility>(Actor);
					auto* Motion = World->GetComponent<FCharacterMotionState>(Actor);
					auto* Pose = World->GetComponent<FTransformComponent>(Actor);
					if (!Ability || !Motion || !Pose || Work.LastStep + 1 != Step) { return false; }
					const float Boost = Ability->Skill.Phase == ESkillPhase::Active ? 4.f : 0.f;
					const auto Result = Motor.Step(Geometry, KConfig, *Motion, { { 1, -4, 0 }, { 3, 0, 0 }, { Boost, 0, 0 } }, KSeconds);
					if (!Result.Completed() || Result.RemainingSeconds || (Step == 3 &&
						(Result.Landing != KFloor || Result.AirSeconds != 0.125 || Result.GroundSeconds != 0.125))) { return false; }
					Pose->Position = Motion->Center;
					++Moves;
				}
				else if (Work.Handle == SkillGroup)
				{
					auto* Ability = World->GetComponent<FAbility>(Actor);
					if (!Ability || Ability->Skill.LastStep != Work.LastStep) { return false; }
					std::array<C, 2> Batch{};
					std::size_t Size = 0;
					for (const auto& Row : Requests.Prepared())
					{
						if (Row.Access.Key.Target != KActor || Size == Batch.size()) { return false; }
						Batch[Size++] = Row.Value;
						++Commands;
					}
					const auto Result = AdvanceSkill(Ability->Skill, KRules, Ability->Balance, Step,
						std::span{ Batch }.first(Size), std::span{ Events }.subspan(EventCount));
					if (!Result) { return false; }
					EventCount += Result.EventCount;
					SkillWake = Ability->Skill.NextWakeStep();
					++Skills;
				}
				else if (Work.Handle == DoorGroup)
				{
					auto* Travel = World->GetComponent<FDoorMotion>(Gate);
					if (!Travel || Travel->Through != Work.LastStep
						|| !AdvanceDoor(*Travel, KTravel, Step, DoorResult, Intent.Read(Door))) { return false; }
					DoorUpdated = true;
					++Doors;
				}
				else { return false; }
			}
			if (Step == 3 && Reverse)
			{
				auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KFloor));
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Deliver = [&](auto Timers)
		{
			++Deliveries;
			const bool SkillDue = Step == 3 || Step == 5 || Step == 7;
			if (Timers.size() != (SkillDue || Step == 6 ? 1u : 0u)) { return false; }
			for (const auto& Timer : Timers)
			{
				if (Timer.Step != Step || Timer.Handle != (SkillDue ? SkillGroup : DoorGroup)) { return false; }
				++Alarms;
			}
			return true;
		};
		auto Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
		while (Result.Status == E::Waiting)
		{
			MAHO_TEST_REQUIRE(Context, Step == 3 && Writes == 2 && Deliveries == 2 && EventCount == 2
				&& Scene.Clock().CompletedSteps() == 2 && Actions.Prepared().size() == 1 && Targets.Read(Door));
			++Waits;
			Host = Tasks.Advance(Tasks.Frame() + 1);
			const auto Pump = Queue.Pump({ Budget, 3 }, Current, [&](const auto&, auto Begin, auto Count)
			{
				for (auto I = Begin; I < Begin + Count; ++I) { Extras[I].Id = { 4, I + 1 }; }
				return true;
			});
			MAHO_TEST_REQUIRE(Context, Pump.Units);
			Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
		}
		if (Step == 3 && Reverse)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed
				&& !Driver.Abort(Step) && Driver.Advance(Host, Step, Current, Write, Deliver).Status == E::Repair
				&& Driver.RetryPublication(Step).Status == E::Repair && Actions.Pending() == 1 && Targets.IsPrepared()
				&& Scene.Clock().CompletedSteps() == 2 && Schedule.CompletedStep() == 2 && Schedule.IsPrepared()
				&& Observer.Seen.Ability.Balance == 2 && EventCount == 4 && Writes == 3 && Deliveries == 3);
			auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KFloor));
			MAHO_TEST_REQUIRE(Context, Proxy);
			Proxy->Set = Set;
			Result = Driver.RetryPublication(Step);
			++Repairs;
		}
		MAHO_TEST_REQUIRE(Context, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& Schedule.CompletedStep() == Step && !Actions.IsPrepared() && !Targets.IsPrepared() && !Actions.Pending()
			&& Writes == Step && Deliveries == Step && Observer.Poses == Step && Observer.States == Step && Moves == Step);
		Trace[Step - 1] = Observer.Seen;
		MAHO_TEST_CHECK(Context, DoorResult.ArrivedAt == (Step == 6 ? 6u : 0u) && DoorResult.ArrivedPosition == 0);
		// Replace the initial opening deadline only after the reversal publishes.
		if (DoorUpdated && DoorResult.NextWake)
		{
			if (DoorAlarm.IsValid()) { MAHO_TEST_REQUIRE(Context, Schedule.CancelEvent(DoorAlarm)); }
			DoorAlarm = Schedule.QueueEvent(DoorGroup, DoorResult.NextWake, 1, 0);
			MAHO_TEST_REQUIRE(Context, DoorAlarm.IsValid());
		}
		if (SkillWake) { MAHO_TEST_REQUIRE(Context, Schedule.QueueEvent(SkillGroup, SkillWake, 2, 0).IsValid()); }
	}
	MAHO_TEST_REQUIRE(Context, World->UnregisterSystem(&Observer));
	MAHO_TEST_CHECK(Context, Waits == (3u + Budget - 1) / Budget && Repairs == (Reverse ? 1u : 0u)
		&& Skills == 4 && Commands == 4 && Doors == 3 && Alarms == 4 && !Schedule.Stats().PendingEvents
		&& EventCount == Events.size() && Events == KExpectedEvents && !Queue.Size());
	Context.Report(std::format("workers={} reverse={} budget={} waits={} repairs={} writes={} moves={} skills={} doors={}"
		" commands={} events={} alarms={} commits={}", Workers, Reverse, Budget, Waits, Repairs, Writes, Moves,
		Skills, Doors, Commands, EventCount, Alarms, Schedule.CompletedStep()));
}

void EvolutionIntegration(Test::FCaseContext& Context)
{
	// Exact dyadic velocities. Land halfway through step 3. The skill adds
	// 4 m/s over (3,5]. Sleeping rows retain the last evaluated boundary.
	constexpr FAbility Charging{ { 1, 3, 0, ESkillPhase::Charging }, 5 };
	constexpr FAbility Active{ { 3, 5, 7, ESkillPhase::Active }, 2 };
	constexpr FAbility Cooling{ { 5, 0, 7, ESkillPhase::Idle }, 2 };
	constexpr FAbility Ready{ { 7, 0, 0, ESkillPhase::Idle }, 2 };
	constexpr FDoorMotion Opening{ 1, 10, 90 }, Closing{ 3, 30, 0 }, Closed{ 6, 0, 0 };
	// The ground motor retains a scale-dependent separation at rest
	// (SimulationCharacter.h:64-68,254-258). The first ground segment starts
	// at X=0.625 on contact, subsequent segments start at the previous X.
	constexpr auto Height = [](float StartX)
	{
		return 0.75f + 4 * std::numeric_limits<float>::epsilon() * (std::max)(0.75f, StartX);
	};
	constexpr FTrace Expected{ {
		{ 0.25f, 2.25f, Charging, Opening }, { 0.5f, 1.25f, Charging, Opening },
		{ 1, Height(0.625f), Active, Closing }, { 2.75f, Height(1), Active, Closing },
		{ 4.5f, Height(2.75f), Cooling, Closing }, { 5.25f, Height(4.5f), Cooling, Closed },
		{ 6, Height(5.25f), Ready, Closed }, { 6.75f, Height(6), Ready, Closed }
	} };
	FTrace A{}, B{};
	Replay(Context, A, 1, 1, false);
	if (Context.IsAborted()) { return; }
	Replay(Context, B, 4, 4, true);
	MAHO_TEST_CHECK(Context, A == Expected && B == Expected && A == B);
	// Between wakeups a reader projects a copy through its observation step.
	// Only the scheduled writer consumes arrivals or changes the next alarm.
	constexpr std::array Positions{ 10u, 20u, 30u, 20u, 10u, 0u, 0u, 0u };
	for (std::size_t I = 0; I < Positions.size(); ++I)
	{
		auto View = A[I].Door;
		FDoorFeedback Projection{};
		const auto Step = I + 1;
		if (View.Through < Step)
		{
			MAHO_TEST_REQUIRE(Context, AdvanceDoor(View, KTravel, Step, Projection));
		}
		MAHO_TEST_CHECK(Context, View.Through == Step && View.Position == Positions[I]
			&& !Projection.ArrivedAt && A[I].Door == Expected[I].Door);
	}
}
} // namespace

MAHO_TEST_CASE("World.EvolutionIntegration", EvolutionIntegration)
