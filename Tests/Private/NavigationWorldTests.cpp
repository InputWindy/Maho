/// @file End-to-end trace derived in docs/NAVIGATION_WORLD.md.
#include "TestFramework.h"

#include <GameWorld/ControlledLocomotion.h>
#include <GameWorld/Navigation.h>
#include <GameWorld/PoseReplication.h>
#include <GameWorld/WorldFeedbackStep.h>
#include <Runtime/EngineRuntime.h>

#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FOrders = TControlCommands<FVec3>;
using FLoop = TWorldFeedbackStep<FEntityGuid, FOrders>;
using EFollow = ENavigationFollowStatus;
constexpr FControlKey Actor{ { 1, 10 }, 7 };
constexpr FEntityGuid KSource{ 1, 1 }, Wall{ 1, 2 };
constexpr FCharacterConfig Config{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
constexpr FVec3 KStart{ 0, 2, 0 }, Goal{ 4, 2, 0 };

bool Same(FVec3 A, FVec3 B)
{
	return FVec3d::FromFloat(A) == FVec3d::FromFloat(B);
}

void RejectCommands(FContext& C, const FObjectPlayback& Clip)
{
	FSpatialIndex Geometry;
	MAHO_TEST_REQUIRE(C, Geometry.Build({}));
	for (unsigned Count = 0; Count <= 2; ++Count)
	{
		FOrders Orders(1, 1, 2);
		const auto Grant = Orders.Grant(Orders.Bind(Orders.Register(Actor), KSource));
		MAHO_TEST_REQUIRE(C, Grant && Orders.BeginStep(1));
		for (unsigned I = 0; I < Count; ++I)
		{
			MAHO_TEST_REQUIRE(C, Orders.Submit(Grant, 1, I, { 2, 0, 0 }));
		}
		FLocomotionState State{ { KStart } };
		std::array<FObjectEvent, 1> Events{};
		const auto Reject = [&](FControlKey Key)
		{
			const auto R = AdvanceControlledLocomotion(Orders, Key, Geometry, Config, Clip, State, 1, {}, 4, 2, Events);
			return !R.Completed() && !State.Step && !State.Tick && Same(State.Pose.Center, KStart) && !Events.front().Id;
		};
		MAHO_TEST_REQUIRE(C, Reject(Actor) && Orders.Prepare() && Reject({ Actor.Target, Actor.Instance + 1 }));
		if (Count != 1) { MAHO_TEST_REQUIRE(C, Reject(Actor)); }
		MAHO_TEST_REQUIRE(C, Orders.Abort());
	}
}

void Replay(FContext& C, const FObjectPlayback& Clip, bool WithWall, std::uint32_t Workers)
{
	FEngineRuntime Runtime;
	FEngineConfig Engine;
	Engine.NumWorkers = Workers;
	Engine.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Engine));
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(C, World && Runtime.GetWorkerPool()->GetWorkerCount() == Workers
		&& World->GetRegistry()->ConfigureChanges(1024));
	auto& Tasks = *Runtime.GetTaskSystem();
	FSceneStep3d Scene(World, Tasks, 1);
	FSimulationSchedule Schedule(1, 4, 1);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 1);
	TControlStep Driver(Scheduled, Orders);
	FLoop Loop(Driver, 1, 1);
	const auto Grant = Orders.Grant(Orders.Bind(Orders.Register(Actor), KSource));
	const auto Task = Schedule.Register({ 1, 1 }, { 1, false });
	const auto Steps = WithWall ? 5u : 2u;
	MAHO_TEST_REQUIRE(C, Grant && Task.IsValid() && Scene.EnableScene({ 3, 1 }) && Scene.RequestSteps(Steps));
	FSceneSpawn3d Spawn{};
	Spawn.Id = Actor.Target;
	Spawn.Position = FVec3d::FromFloat(KStart);
	FSpatialIndex Geometry;
	const std::array Obstacles{ FSpatialShape::Box(Wall, { 1.75f, -1, -0.5f }, { 2.25f, 5, 0.5f }) };
	MAHO_TEST_REQUIRE(C, Geometry.Build(std::span{ Obstacles }.first(WithWall ? 1 : 0)));

	FNavigationGraph Graph;
	FNavigationSearch Search;
	FNavigationPath Path;
	FNavigationFollower AI;
	FNavigationRequest Request{ 1, 1, 0, 3 };
	using Edge = FNavigationEdge;
	const std::array Detour{ Edge{ 0, 1, 4 }, Edge{ 1, 2, 5 }, Edge{ 2, 3, 4 } };
	const auto Points = [](FVec3 From)
	{
		return std::array{ From, FVec3{ From.X, 2, 2 }, FVec3{ 4, 2, 2 }, Goal };
	};
	const std::array Initial{ Detour[0], Detour[1], Detour[2], Edge{ 0, 3, 8 } };
	MAHO_TEST_REQUIRE(C, Graph.Build(Points(KStart), Initial, 1)
		&& Search.Find(Graph, Request, 4, Path).Status == ENavigationStatus::Found && Path.Nodes().size() == 2);

	constexpr std::array<FVec3, 5> Around{ { { 1.5f, 2, 0 }, { 1.5f, 2, 2 }, { 3.5f, 2, 2 }, { 4, 2, 2 }, Goal } };
	constexpr std::array Direct{ FVec3{ 2, 2, 0 }, Goal };
	constexpr std::array Ticks{ 3, 7, 11, 12, 16 };
	FLocomotionState Confirmed{ { KStart } };
	FPoseReceiver Client(Actor.Target, Actor.Instance);
	FPosePacket Delayed{};
	bool Blocked{};
	unsigned Markers{};
	for (std::uint64_t Step = 1; Step <= Steps; ++Step)
	{
		auto Pending = AI;
		const auto From = Confirmed.Pose.Center;
		auto Move = Pending.Update(Graph, Path, Request, From, 2, 0, Blocked);
		if (Move.Status == EFollow::Replan)
		{
			MAHO_TEST_REQUIRE(C, WithWall && Step == 2 && Blocked && Graph.Build(Points(From), Detour, 2));
			Request = { 2, 2, 0, 3 };
			MAHO_TEST_REQUIRE(C, Pending.Update(Graph, Path, Request, From, 2, 0, false).Status == EFollow::Stale
				&& Search.Find(Graph, Request, 4, Path).Status == ENavigationStatus::Found && Path.Nodes().size() == 4);
			Move = Pending.Update(Graph, Path, Request, From, 2, 0, false);
		}
		MAHO_TEST_REQUIRE(C, Move.Status == EFollow::Moving && Orders.BeginStep(Step)
			&& Orders.Submit(Grant, Step, 0, Move.Delta) && Orders.Prepare());

		FSceneInput3d Input;
		bool CrossedMarker{};
		if (Step == 1) { Input.Local = std::span{ &Spawn, 1 }; }
		const auto Write = [&](FLoop::FSink& Sink, auto Due, auto, const FOrders& Batch)
		{
			if (Due.size() != 1 || Due.front().Handle != Task || Due.front().TargetStep != Step) { return false; }
			const auto Entity = Scene.GetScene()->Entities().Find(Actor.Target);
			if (Step == 1 && !World->AddComponent(Entity, Confirmed)) { return false; }
			auto* Row = World->GetComponent<FLocomotionState>(Entity);
			auto* Transform = World->GetComponent<FTransformComponent>(Entity);
			if (!Row || !Transform || !Same(Row->Pose.Center, From)) { return false; }
			std::array<FObjectEvent, 1> Events{};
			const auto R = AdvanceControlledLocomotion(Batch, Actor, Geometry, Config, Clip, *Row, Step, {}, 6, 2, Events);
			if (!R.Completed()) { return false; }
			if (R.Motion.Blocker.IsValid() && !Same(R.Motion.Displacement, Move.Delta)
				&& !Sink.Append(R.Motion.Blocker)) { return false; }
			if (R.Frame.EventCount)
			{
				if (Events.front() != FObjectEvent{ Row->Tick - Row->Tick % 4, 1 }) { return false; }
				CrossedMarker = true;
			}
			Transform->Position = Row->Pose.Center;
			return true;
		};
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		const auto Result = Loop.Advance(Host, Step, [](const auto&) { return true; }, Write,
			[](auto&, auto Events) { return Events.empty(); }, Input);
		MAHO_TEST_REQUIRE(C, Result.Status == EScheduledSceneType::Committed && !Orders.Pending()
			&& Scene.Clock().CompletedSteps() == Step && Schedule.CompletedStep() == Step);
		AI = Pending;
		if (CrossedMarker) { ++Markers; }
		MAHO_TEST_REQUIRE(C, Loop.Consume(0, Step, [&](auto At, auto Facts)
		{
			if (At != Step || Facts.size() > 1 || (!Facts.empty() && Facts.front() != Wall)) { return false; }
			Blocked = !Facts.empty();
			return true;
		}));
		const auto Entity = Scene.GetScene()->Entities().Find(Actor.Target);
		const auto& Read = std::as_const(*World);
		const auto* Row = Read.GetComponent<FLocomotionState>(Entity);
		const auto* Transform = Read.GetComponent<FTransformComponent>(Entity);
		MAHO_TEST_REQUIRE(C, Row && Transform && Same(Transform->Position, Row->Pose.Center));
		Confirmed = *Row;
		const auto Expected = WithWall ? Around[Step - 1] : Direct[Step - 1];
		const auto Tick = WithWall ? Ticks[Step - 1] : static_cast<int>(Step * 4);
		MAHO_TEST_REQUIRE(C, Confirmed.Step == Step && Same(Confirmed.Pose.Center, Expected)
			&& Confirmed.Tick == Tick && Confirmed.Fraction == 0 && Markers == static_cast<unsigned>(Tick / 4)
			&& Blocked == (WithWall && Step == 1));

		FPosePacket Packet;
		MAHO_TEST_REQUIRE(C, EncodePoseSnapshot({ Actor.Target, Actor.Instance, Confirmed.Step, Confirmed.Pose,
			Confirmed.Tick, 1, Confirmed.Fraction }, Packet));
		if (WithWall && Step == 2) { Delayed = Packet; continue; }
		if (WithWall && Step == 4) { continue; }
		MAHO_TEST_REQUIRE(C, Client.Receive(Packet) == EPoseReceive::Accepted && Client.Receive(Packet) == EPoseReceive::Stale);
		if (WithWall && Step == 3)
		{
			FDisplayPose Display;
			MAHO_TEST_REQUIRE(C, Client.Receive(Delayed) == EPoseReceive::Stale && Client.Sample(2, 0, Display)
				&& Same(Display.Pose.Center, { 2.5f, 2, 1 }) && Display.Tick == 7 && Client.Latest()->Step == 3);
		}
	}
	MAHO_TEST_REQUIRE(C, AI.Update(Graph, Path, Request, Confirmed.Pose.Center, 2, 0, Blocked).Status == EFollow::Arrived
		&& Graph.Revision() == (WithWall ? 2u : 1u) && Client.Latest() && Client.Latest()->Step == Steps
		&& Same(Client.Latest()->Pose.Center, Goal) && Client.Latest()->Tick == Confirmed.Tick);
	C.Report(std::format("workers={} wall={} committed={} routes={} markers={} remote_tick={}", Workers, WithWall, Steps,
		Graph.Revision(), Markers, Client.Latest()->Tick));
}

void NavigationWorld(FContext& C)
{
	FObjectPlayback Clip;
	constexpr std::array Keys{ FRigidKey{ 0, {} }, FRigidKey{ 2, { { 0, 1, 0 } } }, FRigidKey{ 4, {} } };
	MAHO_TEST_REQUIRE(C, Clip.Build(4, true, Keys, {}, std::array{ FObjectMarker{ 0, 1 } }));
	RejectCommands(C, Clip);
	for (auto Workers : { 1u, 4u })
	{
		if (!C.IsAborted()) { Replay(C, Clip, false, Workers); }
		if (!C.IsAborted()) { Replay(C, Clip, true, Workers); }
	}
}
} // namespace

MAHO_TEST_CASE("World.NavigationWorld", NavigationWorld)
