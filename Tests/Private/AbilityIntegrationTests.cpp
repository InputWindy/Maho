/// @file ME-09. The schedule chooses work, data dependencies choose execution order.
#include "TestFramework.h"

#include <GameWorld/CharacterMotion.h>
#include <GameWorld/ControlStep.h>
#include <GameWorld/MotionMix.h>
#include <GameWorld/SkillGroup.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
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
using P = ESkillPhase;
using FOrders = TControlCommands<C>;
using FEffects = TControlValues<float>;
constexpr FEntityGuid KActor{ 1, 1 }, KFloor{ 1, 2 }, KSource{ 2, 1 };
constexpr FCharacterConfig KConfig{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
constexpr float KSeconds = 0.25f;
constexpr auto KDue = FSkillEvent::NoCommand;
constexpr std::array<FSkillGroupEvent, 9> KEvents{ {
	{ 2, { 1, 0, T::Started } }, { 3, { 1, 1, T::Started } },
	{ 2, { 3, KDue, T::Committed } }, { 3, { 3, KDue, T::CommitFailed } },
	{ 1, { 3, 0, T::RejectedIdle } }, { 1, { 3, 1, T::RejectedResource } },
	{ 2, { 3, 2, T::RejectedBusy } },
	{ 2, { 5, KDue, T::Ended } }, { 2, { 6, KDue, T::CooldownExpired } }
} };

struct FAvatar
{
	// Each cost fits the initial balance. No two can both commit.
	std::uint64_t Balance = 8;
	std::array<FSkillSlot, 3> Slots{ {
		{ 1, { 0, 2, 0, 4 }, {} }, { 2, { 2, 2, 3, 5 }, {} }, { 3, { 2, 2, 0, 6 }, {} }
	} };
	FCharacterMotionState Motion{ { 0, 4.25f, 0 } };
	float Wind{};
};

struct FSnapshot
{
	std::uint64_t Balance{};
	float Wind{};
	FSkillExecution First{}, Second{}, Third{};
	bool operator==(const FSnapshot&) const = default;
};

struct FSample
{
	double X{}, Y{};
	FSnapshot State{};
	bool operator==(const FSample&) const = default;
};
using FTrace = std::array<FSample, 7>;

// Observe the two ECS columns independently on the real frame task graph.
struct FObserver final : IGameWorldSystem
{
	FEntity Actor{};
	FSample Seen{};
	std::uint64_t Poses{}, States{};

	std::string_view GetName() const noexcept override { return "AbilityObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto& Read = std::as_const(World);
		const auto* Pose = Read.GetComponent<FTransformComponent>(Actor);
		const auto* Avatar = Read.GetComponent<FAvatar>(Actor);
		if (!Pose || !Avatar) { throw std::runtime_error("missing ability row"); }
		(void)Tasks.AddTask("AbilityPose", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Pose);
			const auto X = Builder.Write(Seen.X);
			const auto Y = Builder.Write(Seen.Y);
			const auto Count = Builder.Write(Poses);
			return [=] { *X = In->Position.X; *Y = In->Position.Y; ++*Count; };
		});
		(void)Tasks.AddTask("AbilityState", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Avatar);
			const auto Out = Builder.Write(Seen.State);
			const auto Count = Builder.Write(States);
			return [=]
			{
				*Out = { In->Balance, In->Wind, In->Slots[0].State, In->Slots[1].State, In->Slots[2].State };
				++*Count;
			};
		});
	}
};

void Replay(Test::FCaseContext& Context, FTrace& Trace, std::uint32_t Workers, bool Reverse, bool Repair)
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
	FSimulationSchedule Schedule(2, 8, 1);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(3, 3, 3);
	FEffects Effects(1, 1, 1);
	TControlStep Driver(Scheduled, Orders, Effects);
	const auto Wind = Effects.Register({ KActor, 4 });
	const auto Gust = Effects.Grant(Effects.Bind(Wind, KSource, 0, 6));
	std::array<FControlGrant, 3> Grants{};
	for (std::size_t I = 0; I < Grants.size(); ++I)
	{
		const auto Index = Reverse ? Grants.size() - 1 - I : I;
		Grants[Index] = Orders.Grant(Orders.Bind(Orders.Register({ KActor, Index + 1 }), KSource));
		MAHO_TEST_REQUIRE(Context, Grants[Index]);
	}

	// Due is key-sorted. Swap both registration order and logical keys.
	FScheduleHandle Move, Skills;
	if (Reverse) { Skills = Schedule.Register({ 1, 1 }, {}, { EAdvanceType::EventDriven }); }
	Move = Schedule.Register({ Reverse ? 2u : 1u, 1 }, { 1, false });
	if (!Reverse) { Skills = Schedule.Register({ 2, 1 }, {}, { EAdvanceType::EventDriven }); }
	MAHO_TEST_REQUIRE(Context, Gust && Move.IsValid() && Skills.IsValid() && World->GetRegistry()->ConfigureChanges(1024)
		&& Scene.EnableScene({ 3, 1 }) && Scene.RequestSteps(Trace.size()));

	FSpatialIndex Geometry;
	FCharacterMotion Motor;
	auto& Dynamic = *Scene.GetScene();
	const FVec3 Low{ -10, -1, -10 }, High{ 10, 0, 10 };
	const auto Box = Dynamic.Library().AddBox(Low, High);
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	std::array<FSceneSpawn3d, 2> Initial{};
	Initial[0].Id = KFloor;
	Initial[0].Collision = FCollisionProxy{ Set };
	Initial[1].Id = KActor;
	Initial[1].Position = { 0, 4.25, 0 };
	MAHO_TEST_REQUIRE(Context, Set.IsValid() && Geometry.Build(std::array{ FSpatialShape::Box(KFloor, Low, High) }));

	std::array<FSkillGroupEvent, KEvents.size()> Events{};
	std::size_t EventCount{}, Commands{};
	std::uint32_t Moves{}, Settlements{}, Deliveries{}, Alarms{}, Repairs{};
	for (std::uint64_t Step = 1; Step <= Trace.size(); ++Step)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(Context, Orders.BeginStep(Step) && Effects.BeginStep(Step));
		const auto Submit = [&](auto Batch)
		{
			if (Reverse) { std::reverse(Batch.begin(), Batch.end()); }
			return Orders.Submit(Batch);
		};
		using F = FOrders::FInput;
		if (Step == 1)
		{
			MAHO_TEST_REQUIRE(Context, Submit(std::array{ F{ Grants[1], Step, 0, C::Start }, F{ Grants[2], Step, 0, C::Start } }));
		}
		if (Step == 3)
		{
			MAHO_TEST_REQUIRE(Context, Submit(std::array{ F{ Grants[0], Step, 0, C::Cancel },
				F{ Grants[0], Step, 1, C::Start }, F{ Grants[1], Step, 0, C::Start } }));
		}
		if (Step == 4) { MAHO_TEST_REQUIRE(Context, Effects.Submit(Gust, Step, 0, 2.f)); }
		MAHO_TEST_REQUIRE(Context, Orders.Prepare() && Effects.Prepare());
		if (!Orders.Prepared().empty()) { MAHO_TEST_REQUIRE(Context, Schedule.Wake(Skills)); }

		FSceneInput3d Input;
		if (Step == 1) { Input.Local = Initial; }
		std::uint64_t Wake{};
		const auto Write = [&](std::span<const FScheduleDue> Due, auto, const FOrders& Requests, const FEffects& Fields)
		{
			const auto Actor = Dynamic.Entities().Find(KActor);
			if (Step == 1)
			{
				Observer.Actor = Actor;
				if (!World->AddComponent(Actor, FAvatar{})) { return false; }
			}
			auto* Row = World->GetComponent<FAvatar>(Actor);
			auto* Pose = World->GetComponent<FTransformComponent>(Actor);
			if (!Row || !Pose) { return false; }
			const FScheduleDue* Settle = nullptr;
			bool Moving = false;
			for (const auto& Work : Due)
			{
				if (Work.TargetStep != Step) { return false; }
				if (Work.Handle == Move && Work.LastStep + 1 == Step) { Moving = true; }
				else if (Work.Handle == Skills && Work.LastStep == Row->Slots[0].State.LastStep) { Settle = &Work; }
				else { return false; }
			}
			if (!Moving || (Settle && (Due.front().Handle == Skills) != Reverse)
				|| (Step == 3 && !(Settle && Settle->bWake && Settle->bEvent))) { return false; }

			// Freeze the opening state. Only the end-of-interval boundary
			// consumes commands, settles deadlines and accepts the next wind.
			auto Next = *Row;
			std::array<FMotionLayer, 2> Layers{};
			std::size_t Count{};
			if (Row->Slots[1].State.Phase == P::Active) { Layers[Count++] = { 2, EMotionMixType::Override, { 6, 0, 0 } }; }
			if (Row->Wind) { Layers[Count++] = { 4, EMotionMixType::Add, { Row->Wind, 0, 0 } }; }
			FCharacterMotionInput Mixed{};
			if (!MixMotion({ { 1, -4, 0 }, { 2, 0, 0 }, {} }, std::span{ Layers }.first(Count), Mixed)) { return false; }
			const auto Motion = Motor.Step(Geometry, KConfig, Next.Motion, Mixed, KSeconds);
			if (!Motion.Completed() || Motion.RemainingSeconds || (Step == 4 &&
				(Motion.Landing != KFloor || Motion.AirSeconds != 0.125 || Motion.GroundSeconds != 0.125))) { return false; }
			++Moves;
			if (Settle)
			{
				std::array<FSkillOrder, 3> Batch{};
				std::size_t Size{};
				for (const auto& Command : Requests.Prepared())
				{
					if (Command.Access.Key.Target != KActor || Size == Batch.size()) { return false; }
					Batch[Size++] = { Command.Access.Key.Instance, Command.Value };
				}
				std::array<FSkillExecution, 3> Scratch{};
				const auto Result = AdvanceSkillGroup(Next.Slots, Next.Balance, Step, std::span{ Batch }.first(Size),
					Scratch, std::span{ Events }.subspan(EventCount));
				if (!Result) { return false; }
				Wake = Result.NextWake;
				EventCount += Result.EventCount;
				Commands += Size;
				++Settlements;
			}
			const auto* Effect = Fields.Read(Wind);
			Next.Wind = Effect ? *Effect : 0.f;
			*Row = Next;
			Pose->Position = Next.Motion.Center;
			if (Step == 3 && Repair)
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
			if (Timers.size() != (Step == 3 || Step == 5 || Step == 6 ? 1u : 0u)) { return false; }
			for (const auto& Timer : Timers)
			{
				if (Timer.Step != Step || Timer.Handle != Skills) { return false; }
				++Alarms;
			}
			return true;
		};
		const auto Current = [](const auto&) { return true; };
		auto Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
		if (Step == 3 && Repair)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed
				&& !Driver.Abort(Step) && Driver.Advance(Host, Step, Current, Write, Deliver).Status == E::Repair
				&& Driver.RetryPublication(Step).Status == E::Repair && Orders.Pending() == 3 && Effects.IsPrepared()
				&& Scene.Clock().CompletedSteps() == 2 && Schedule.CompletedStep() == 2 && Schedule.IsPrepared()
				&& Observer.Seen.State.Balance == 3 && Settlements == 2 && EventCount == 7 && Alarms == 1);
			auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KFloor));
			MAHO_TEST_REQUIRE(Context, Proxy);
			Proxy->Set = Set;
			Result = Driver.RetryPublication(Step);
			++Repairs;
		}
		MAHO_TEST_REQUIRE(Context, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& Schedule.CompletedStep() == Step && !Orders.IsPrepared() && !Effects.IsPrepared() && !Orders.Pending()
			&& Moves == Step && Deliveries == Step && Observer.Poses == Step && Observer.States == Step);
		Trace[Step - 1] = Observer.Seen;
		if (Wake) { MAHO_TEST_REQUIRE(Context, Schedule.QueueEvent(Skills, Wake, 1, 0).IsValid()); }
	}
	MAHO_TEST_REQUIRE(Context, World->UnregisterSystem(&Observer));
	MAHO_TEST_CHECK(Context, Commands == 5 && Settlements == 4 && Alarms == 3 && !Schedule.Stats().PendingEvents
		&& Repairs == (Repair ? 1u : 0u) && EventCount == Events.size() && Events == KEvents);
	Context.Report(std::format("workers={} reversed={} repairs={} commits={} moves={} settlements={} commands={} events={}"
		" timers={} balance={} x={}", Workers, Reverse, Repairs, Schedule.CompletedStep(), Moves, Settlements,
		Commands, EventCount, Alarms, Observer.Seen.State.Balance, Observer.Seen.X));
}

void AbilityIntegration(Test::FCaseContext& Context)
{
	constexpr FSkillExecution Charging{ 1, 3, 0, P::Charging }, Active{ 3, 5, 6, P::Active };
	// SimulationCharacter.h:64-68,254-258 separates the capsule from contact
	// by four scaled epsilons. The first ground segment starts at X=1.5.
	constexpr auto Height = [](float StartX) { return 0.75f + 4 * std::numeric_limits<float>::epsilon() * StartX; };
	// Intervals 4..7 use override alone, override + wind, wind alone, then neither.
	constexpr FTrace Expected{ {
		{ 0.25, 3.25, { 8, 0, { 1 }, Charging, Charging } },
		{ 0.50, 2.25, { 8, 0, { 1 }, Charging, Charging } },
		{ 0.75, 1.25, { 3, 0, { 3 }, Active, { 3 } } },
		{ 2.25, Height(1.50f), { 3, 2, { 3 }, Active, { 3 } } },
		{ 4.25, Height(2.25f), { 3, 2, { 5 }, { 5, 0, 6 }, { 5 } } },
		{ 5.25, Height(4.25f), { 3, 0, { 6 }, { 6 }, { 6 } } },
		{ 5.75, Height(5.25f), { 3, 0, { 6 }, { 6 }, { 6 } } }
	} };
	for (const auto Workers : { 1u, 4u })
	{
		FTrace A{}, B{};
		Replay(Context, A, Workers, false, false);
		if (Context.IsAborted()) { return; }
		Replay(Context, B, Workers, true, Workers == 4);
		if (Context.IsAborted()) { return; }
		for (std::size_t I = 0; I < Expected.size(); ++I)
		{
			MAHO_TEST_CHECK_MSG(Context, A[I] == Expected[I] && B[I] == Expected[I],
				std::format("workers={} step={} x={}/{} y={}/{}", Workers, I + 1, A[I].X, B[I].X, A[I].Y, B[I].Y));
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.AbilityIntegration", AbilityIntegration)
