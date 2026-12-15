/// @file The confirmed pose drives the next track interval and an authorized timed effect.
/// The independent five-step trace is derived in docs/ROOT_MOTION_WORLD_STEP.md.
#include "TestFramework.h"

#include <GameWorld/CharacterPoseMotion.h>
#include <GameWorld/RigidAnimation.h>
#include <GameWorld/TimedAttribute.h>
#include <GameWorld/WorldFeedbackStep.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <format>
#include <optional>
#include <stdexcept>
#include <variant>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EScheduledSceneType;
using FOrders = TControlCommands<FTimedOrder>;
using FFact = std::variant<FEntityGuid, FTimedEvent>;
using FLoop = TWorldFeedbackStep<FFact, FOrders>;
constexpr FEntityGuid KActor{ 1, 1 }, KWall{ 1, 2 };
constexpr FCharacterConfig KConfig{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
constexpr FQuat KTurn{ 0, 1, 0, 0 };
constexpr std::array<FRigidKey, 6> KRoot{ {
	{ 0, {} }, { 1, { { 4, 1, 2 }, KTurn } }, { 2, { { 2, 1, 2 }, KTurn } },
	{ 3, { { 0, 1, 2 }, KTurn } }, { 4, { { -2, 1, 2 }, KTurn } }, { 5, { { -4, 1, 2 }, KTurn } }
} };
constexpr std::array KBlocked{ 1.75f, -0.25f, -1.25f, -2.25f, -4.25f };
constexpr std::array KFree{ 4.f, 2.f, 0.f, -2.f, -4.f };

struct FActorState
{
	FCharacterPose Pose{ { 0, 2, 0 } };
	std::int64_t Tick{};
	FTimedAttribute Speed{ 1, 1 };
	std::array<FTimedLayer, 1> Layers{};
};

struct FObserver final : IGameWorldSystem
{
	FEntity Actor{};
	FActorState Seen{};
	FTransformComponent Projected{};
	unsigned Samples{}, Projections{};

	std::string_view GetName() const noexcept override { return "RootMotionObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto& Read = std::as_const(World);
		const auto* State = Read.GetComponent<FActorState>(Actor);
		const auto* Transform = Read.GetComponent<FTransformComponent>(Actor);
		if (!State || !Transform) { throw std::runtime_error("missing pose columns"); }
		(void)Tasks.AddTask("ReadRootState", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*State);
			const auto Out = Builder.Write(Seen);
			const auto Count = Builder.Write(Samples);
			return [=] { *Out = *In; ++*Count; };
		});
		(void)Tasks.AddTask("ReadProjection", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Transform);
			const auto Out = Builder.Write(Projected);
			const auto Count = Builder.Write(Projections);
			return [=] { *Out = *In; ++*Count; };
		});
	}
};

bool Same(FVec3 A, FVec3 B)
{
	return FVec3d::FromFloat(A) == FVec3d::FromFloat(B);
}

void Replay(FContext& Context, std::uint32_t Workers, bool Reverse, bool WithWall)
{
	const auto& Expected = WithWall ? KBlocked : KFree;
	FObserver Observer;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto& Tasks = *Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(Context, World && Runtime.GetWorkerPool()->GetWorkerCount() == Workers && World->RegisterSystem(&Observer));

	FSceneStep3d Scene(World, Tasks, 1);
	FSimulationSchedule Schedule(2, 4, 1);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 1);
	TControlStep Control(Scheduled, Orders);
	// One contact, one old pulse and expiration, one new command.
	FLoop Loop(Control, 2, 4);
	const auto Grant = Orders.Grant(Orders.Bind(Orders.Register({ KActor }), KWall));
	const auto Move = Schedule.Register({ Reverse ? 2u : 1u, 1 }, { 1, false });
	const auto Effects = Schedule.Register({ Reverse ? 1u : 2u, 1 }, {}, { EAdvanceType::EventDriven });
	MAHO_TEST_REQUIRE(Context, Grant && Move.IsValid() && Effects.IsValid()
		&& World->GetRegistry()->ConfigureChanges(1024) && Scene.EnableScene({ 3, 1 }) && Scene.RequestSteps(Expected.size()));

	FRigidAnimation Clip;
	const std::array<std::span<const FRigidKey>, 1> Tracks{ KRoot };
	auto& Dynamic = *Scene.GetScene();
	FSpatialIndex Geometry;
	const FVec3 Low{ 2, -10, -10 }, High{ 2.01f, 10, 10 };
	const auto Box = Dynamic.Library().AddBox(Low, High);
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	const std::array Static{ FSpatialShape::Box(KWall, Low, High) };
	std::array<FSceneSpawn3d, 2> Initial{};
	Initial[0].Id = KActor;
	Initial[0].Position = { 0, 2, 0 };
	Initial[1].Id = KWall;
	Initial[1].Collision = FCollisionProxy{ Set };
	MAHO_TEST_REQUIRE(Context, Set.IsValid() && Geometry.Build(std::span{ Static }.first(WithWall ? 1 : 0))
		&& Clip.Build(5, Tracks) && Loop.Capacity() >= 4);

	FCharacterPose Confirmed{ { 0, 2, 0 } };
	std::int64_t Cursor{};
	std::optional<FTimedOrder> Request;
	unsigned Moves{}, Settlements{}, Commands{}, Alarms{}, Repairs{}, Deliveries{};
	std::array<unsigned, 2> Reads{}, FactCounts{};
	std::array<float, 5> Trace{};
	for (std::uint64_t Step = 1; Step <= Expected.size(); ++Step)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(Context, Orders.BeginStep(Step));
		if (Request)
		{
			MAHO_TEST_REQUIRE(Context, Orders.Submit(Grant, Step, 0, *Request));
			Request.reset();
		}
		MAHO_TEST_REQUIRE(Context, Orders.Prepare() && Orders.Prepared().size() == (WithWall && Step == 2 ? 1u : 0u));
		if (!Orders.Prepared().empty()) { MAHO_TEST_REQUIRE(Context, Schedule.Wake(Effects)); }

		FSceneInput3d Input;
		if (Step == 1) { Input.Local = std::span{ Initial }.first(WithWall ? 2 : 1); }
		const bool Repair = WithWall && Reverse && (Step == 1 || Step == 2);
		std::uint64_t Wake{};
		const auto Write = [&](FLoop::FSink& Sink, auto Due, auto, const FOrders& Requests)
		{
			const auto Actor = Dynamic.Entities().Find(KActor);
			if (Step == 1)
			{
				Observer.Actor = Actor;
				if (!World->AddComponent(Actor, FActorState{})) { return false; }
			}
			auto* Row = World->GetComponent<FActorState>(Actor);
			auto* Transform = World->GetComponent<FTransformComponent>(Actor);
			if (!Row || !Transform || Row->Tick != Cursor || !Same(Row->Pose.Center, Confirmed.Center)
				|| Row->Speed.Value != (WithWall && (Step == 3 || Step == 4) ? 0.5 : 1.0)) { return false; }
			bool Moving{}, Settle{};
			for (const auto& Work : Due)
			{
				if (Work.TargetStep != Step) { return false; }
				if (Work.Handle == Move && Work.LastStep + 1 == Step) { Moving = true; }
				else if (Work.Handle == Effects && Work.LastStep == Row->Speed.LastStep
					&& Work.bWake == !Requests.Prepared().empty() && Work.bEvent == (Step == 4)) { Settle = true; }
				else { return false; }
			}
			if (!Moving || Settle != (WithWall && (Step == 2 || Step == 4))) { return false; }

			// Only committed animation feedback seeds extraction and collision.
			auto Next = *Row;
			Next.Pose = Confirmed;
			Next.Tick = Cursor + 1;
			FRigidPose Local;
			FVec3 Translation;
			FQuat Rotation;
			if (!Clip.ExtractRootMotion(Cursor, Next.Tick, false, Local)
				|| !MapRootMotion(Confirmed.Rotation, Local, Translation, Rotation)) { return false; }
			const auto Motion = SolveCharacterPose(Geometry, KConfig, Next.Pose,
				Translation * static_cast<float>(Row->Speed.Value), Rotation, 4);
			if (!Motion.Completed() || !Same(Motion.Displacement, Next.Pose.Center - Confirmed.Center)) { return false; }
			if (Motion.Blocker.IsValid() && !Sink.Append(Motion.Blocker)) { return false; }
			++Moves;
			if (Settle)
			{
				std::array<FTimedOrder, 1> Batch{};
				for (const auto& Command : Requests.Prepared())
				{
					if (Command.Access.Key.Target != KActor || Command.Access.Source != Command.Value.Source
						|| Command.Access.Grant != Grant) { return false; }
					Batch.front() = Command.Value;
					++Commands;
				}
				std::array<FTimedLayer, 1> Scratch{};
				std::array<FTimedEvent, 3> Events{};
				const auto Result = AdvanceTimedAttribute(Next.Speed, Next.Layers, 1, Step,
					std::span{ Batch }.first(Requests.Prepared().size()), Scratch, Events);
				if (!Result) { return false; }
				Wake = Result.NextWake;
				for (const auto& Event : std::span{ Events }.first(Result.EventCount))
				{
					if (!Sink.Append(Event)) { return false; }
				}
				++Settlements;
			}

			// This clip is yaw only. Project the rotated local X axis, keeping
			// the quaternion authoritative across the Euler representation boundary.
			const auto X = Next.Pose.Rotation.RotateVector({ 1, 0, 0 });
			*Row = Next;
			Transform->Position = Next.Pose.Center;
			Transform->RotationEuler = { 0, std::atan2(-X.Z, X.X), 0 };
			if (Repair)
			{
				auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KWall));
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Deliver = [&](auto&, auto Timers)
		{
			++Deliveries;
			if (Timers.size() != (WithWall && Step == 4 ? 1u : 0u)) { return false; }
			for (const auto& Timer : Timers)
			{
				if (Timer.Step != Step || Timer.Handle != Effects) { return false; }
				++Alarms;
			}
			return true;
		};
		const auto Current = [](const auto&) { return true; };
		auto Result = Loop.Advance(Host, Step, Current, Write, Deliver, Input);
		if (Repair)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed);
			for (unsigned I = 0; I < 2; ++I)
			{
				MAHO_TEST_REQUIRE(Context, Loop.RetryPublication(Step).Status == E::Repair
					&& !Loop.PendingStep() && !Loop.Consume(0, Step, [](auto, auto) { return true; })
					&& Scene.Clock().CompletedSteps() == Step - 1 && Schedule.CompletedStep() == Step - 1
					&& Orders.IsPrepared() && Orders.Pending() == Step - 1 && !Schedule.Stats().PendingEvents
					&& Moves == Step && Deliveries == Step && Observer.Samples == Step && Observer.Projections == Step
					&& Cursor == static_cast<std::int64_t>(Step) - 1);
				++Repairs;
			}
			auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KWall));
			MAHO_TEST_REQUIRE(Context, Proxy);
			Proxy->Set = Set;
			Result = Loop.RetryPublication(Step);
		}
		MAHO_TEST_REQUIRE(Context, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& Schedule.CompletedStep() == Step && !Orders.Pending() && !Orders.IsPrepared()
			&& Loop.PendingReaders() == 2 && Moves == Step && Deliveries == Step
			&& Observer.Samples == Step && Observer.Projections == Step && Wake == (WithWall && Step == 2 ? 4u : 0u));
		if (Wake) { MAHO_TEST_REQUIRE(Context, Schedule.QueueEvent(Effects, Wake, 1, 0).IsValid()); }
		const bool Slowed = WithWall && (Step == 2 || Step == 3);
		const auto& Seen = Observer.Seen;
		Trace[Step - 1] = Seen.Pose.Center.X;
		MAHO_TEST_REQUIRE(Context, Seen.Tick == static_cast<std::int64_t>(Step)
			&& Same(Seen.Pose.Center, { Expected[Step - 1], 3, 2 }) && Same(Observer.Projected.Position, Seen.Pose.Center)
			&& Same(Seen.Pose.Rotation.RotateVector({ 1, 0, 0 }), { -1, 0, 0 })
			&& Same(Seen.Pose.Rotation.RotateVector({ 0, 1, 0 }), { 0, 1, 0 })
			&& (FQuat::FromEulerXYZ(Observer.Projected.RotationEuler).RotateVector({ 1, 0, 0 }) + FVec3{ 1, 0, 0 }).Length() < 1e-5f
			&& Seen.Speed.Value == (Slowed ? 0.5 : 1.0) && Seen.Speed.Count == (Slowed ? 1u : 0u)
			&& (!Slowed || Seen.Layers[0].Deadline == 4) && Schedule.Stats().PendingEvents == (Slowed ? 1u : 0u));

		const auto Accept = [&](unsigned Reader)
		{
			return Loop.Consume(Reader, Step, [&](auto At, auto Facts)
			{
				const bool Impact = WithWall && Step == 1;
				const bool Change = WithWall && (Step == 2 || Step == 4);
				if (At != Step || Facts.size() != (Impact || Change ? 1u : 0u)) { return false; }
				if (Impact && Facts.front() != FFact{ KWall }) { return false; }
				if (Change)
				{
					const FTimedEvent ExpectedEvent{ Step, KWall, 1, 1, Step == 2 ? 0 : FTimedEvent::NoCommand,
						1, Step == 2 ? ETimedEventType::Applied : ETimedEventType::Expired };
					if (Facts.front() != FFact{ ExpectedEvent }) { return false; }
				}
				if (Reader == 0)
				{
					for (const auto& Fact : Facts)
					{
						if (const auto* Hit = std::get_if<FEntityGuid>(&Fact))
						{
							Request = FTimedOrder{ ETimedOrderType::Apply, *Hit, 1, 0, 2, 0, 0, 0.5 };
						}
					}
				}
				else
				{
					Confirmed = Seen.Pose;
					Cursor = Seen.Tick;
				}
				++Reads[Reader];
				FactCounts[Reader] += static_cast<unsigned>(Facts.size());
				return true;
			});
		};
		const auto First = Reverse ? 1u : 0u;
		MAHO_TEST_REQUIRE(Context, Accept(First) && Loop.PendingReaders() == 1);
		if (Step == 1)
		{
			MAHO_TEST_REQUIRE(Context, !Loop.Consume(1 - First, Step, [](auto, auto) { return false; })
				&& Loop.IsPending(1 - First, Step) && !Loop.IsPending(First, Step)
				&& Loop.Advance(Host, Step + 1, Current, Write, Deliver).Status == E::Busy && Moves == 1);
		}
		MAHO_TEST_REQUIRE(Context, Accept(1 - First) && !Loop.PendingReaders() && !Accept(First));
	}
	MAHO_TEST_REQUIRE(Context, World->UnregisterSystem(&Observer));
	MAHO_TEST_CHECK(Context, Trace == Expected && Moves == 5 && Cursor == 5 && !Request
		&& Reads[0] == 5 && Reads[1] == 5 && FactCounts[0] == (WithWall ? 3u : 0u) && FactCounts[1] == FactCounts[0]
		&& Commands == (WithWall ? 1u : 0u) && Settlements == (WithWall ? 2u : 0u)
		&& Alarms == (WithWall ? 1u : 0u) && Repairs == (WithWall && Reverse ? 4u : 0u));
	Context.Report(std::format("workers={} wall={} reverse={} failed_retries={} moves={} commands={} alarms={} facts={}/{}"
		" x=[{},{},{},{},{}]", Workers, WithWall, Reverse, Repairs, Moves, Commands, Alarms,
		FactCounts[0], FactCounts[1], Trace[0], Trace[1], Trace[2], Trace[3], Trace[4]));
}

void RootMotionWorld(FContext& Context)
{
	for (const auto Workers : { 1u, 4u })
	{
		for (const auto Reverse : { false, true })
		{
			for (const auto WithWall : { false, true })
			{
				Replay(Context, Workers, Reverse, WithWall);
				if (Context.IsAborted()) { return; }
			}
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.RootMotionWorld", RootMotionWorld)
