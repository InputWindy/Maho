/// @file Two dynamic bodies, a confirmed contact and a next-step impulse.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/RigidBodyWorld.h>
#include <GameWorld/WorldFeedbackStep.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FOrders = TControlCommands<FVec3>;
using FLoop = TWorldFeedbackStep<FRigidContactFact, FOrders>;
using E = EScheduledSceneType;
using P = EPhysicsStatus;
constexpr FEntityGuid KFirst{ 1, 1 }, KSecond{ 1, 2 }, Marker{ 1, 3 };
constexpr FVec3 Push{ 0, 3, 0 };
constexpr float Dt = 1.0f / 32;
constexpr std::size_t Steps = 4;

struct FSample
{
	FTransformComponent Pose{};
	FVelocityComponent Velocity{};
	FRigidBodyComponent Body{};
};

struct FObserver final : IGameWorldSystem
{
	std::array<FRigidBinding, 2> Bindings{};
	std::array<FSample, 2> Seen{};
	std::array<unsigned, 2> Count{};
	std::string_view GetName() const noexcept override { return "RigidObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto& Read = std::as_const(World);
		for (std::size_t I = 0; I < Bindings.size(); ++I)
		{
			const auto Entity = Bindings[I].Entity;
			const auto* Pose = Read.GetComponent<FTransformComponent>(Entity);
			const auto* Velocity = Read.GetComponent<FVelocityComponent>(Entity);
			const auto* Body = Read.GetComponent<FRigidBodyComponent>(Entity);
			if (!Pose || !Velocity || !Body) { throw std::runtime_error("incomplete rigid state"); }
			(void)Tasks.AddTask("RigidProjection", [&](FTaskBuilder& Builder)
			{
				const auto T = Builder.Read(*Pose);
				const auto V = Builder.Read(*Velocity);
				const auto R = Builder.Read(*Body);
				const auto Out = Builder.Write(Seen[I]);
				const auto N = Builder.Write(Count[I]);
				return [=] { *Out = { *T, *V, *R }; ++*N; };
			});
		}
	}
};

bool Same(FVec3 X, FVec3 Y)
{
	return FVec3d::FromFloat(X) == FVec3d::FromFloat(Y);
}

bool Matches(const FSample& Seen, const FRigidState& State, std::uint64_t Step)
{
	const auto Rotation = FQuat::FromEulerXYZ(Seen.Pose.RotationEuler);
	for (const auto Axis : { FVec3{ 1, 0, 0 }, FVec3{ 0, 1, 0 } })
	{
		const auto Expected = State.Rotation.RotateVector(Axis);
		if (!Same(Seen.Body.Rotation.RotateVector(Axis), Expected)
			|| (Rotation.RotateVector(Axis) - Expected).Length() > 1e-5f) { return false; }
	}
	return Seen.Body.Handle == State.Handle && Seen.Body.Sleeping == State.Sleeping
		&& Seen.Body.LastWriteStep == Step && Same(Seen.Pose.Position, State.Position)
		&& Same(Seen.Velocity.LinearVelocity, State.LinearVelocity)
		&& Same(Seen.Velocity.AngularVelocity, State.AngularVelocity);
}

struct FBuffer
{
	std::size_t Space{}, Calls{};
	std::size_t Remaining() const { return Space; }
	bool Append(const FRigidContactFact&) { ++Calls; return true; }
};

void CheckDomains(FContext& Context, const FRigidState& Body)
{
	auto* Service = GetECSService();
	auto* Left = Service->CreateRegistry("RigidLeft");
	auto* Right = Service->CreateRegistry("RigidRight");
	MAHO_TEST_REQUIRE(Context, Left && Right);
	{
		FProxyLibrary One({ 3, 1 }), Two({ 3, 2 });
		FSceneEntities3d Rows(*Left, One), Other(*Right, Two);
		const std::array Spawn{ FSceneSpawn3d{ Body.Id } };
		MAHO_TEST_REQUIRE(Context, Rows.Apply(Spawn, {}, {}, {}) && Other.Apply(Spawn, {}, {}, {}));
		const auto Entity = Rows.Find(Body.Id);
		const auto Twin = Other.Find(Body.Id);
		MAHO_TEST_REQUIRE(Context, Entity.IsValid() && Twin.IsValid() && Entity.Index == Twin.Index && Entity != Twin);
		const std::array Binding{ FRigidBinding{ Body.Id, 1, Entity } };
		const auto Handle = Body.Handle.Scene;
		FRigidBodyWorld Wrong(*Right, Rows, Handle, Binding), Writer(*Left, Rows, Handle, Binding);
		Left->BeginFrame(1);
		Right->BeginFrame(1);
		FBuffer Sink{};
		FPhysicsStepResult Batch{ P::Completed, 1, {}, {}, Handle };
		// Even an empty batch must check the domain without consulting a row.
		MAHO_TEST_REQUIRE(Context, !Wrong.Write(Batch, Sink) && Writer.Write(Batch, Sink) && !Writer.Write(Batch, Sink));
		MAHO_TEST_REQUIRE(Context, Left->AddComponent(Entity, FVelocityComponent{})
			&& Left->AddComponent(Entity, FRigidBodyComponent{ Body.Handle }));
		Batch.Changed = std::span{ &Body, 1 };
		constexpr std::size_t Warm = 10, Samples = 100;
		std::array<std::int64_t, Samples> Times{};
		using Clock = std::chrono::steady_clock;
		auto Before = FMemory::CaptureSnapshot();
		for (std::size_t I = 0; I < Warm + Samples; ++I)
		{
			Batch.Step = I + 2;
			Left->BeginFrame(Batch.Step);
			if (I == Warm) { Before = FMemory::CaptureSnapshot(); }
			const auto Begin = Clock::now();
			const bool Accepted = Writer.Write(Batch, Sink);
			const auto Elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Begin).count();
			MAHO_TEST_REQUIRE(Context, Accepted);
			if (I >= Warm) { Times[I - Warm] = Elapsed; }
		}
		const auto After = FMemory::CaptureSnapshot();
		std::ranges::sort(Times);
		Context.Report(std::format("rigid writeback rows=1 samples={} p50Ns={} p99Ns={} maxNs={} allocs={} frees={}",
			Samples, Times[49], Times[98], Times.back(), After.TotalAllocCount - Before.TotalAllocCount,
			After.TotalFreeCount - Before.TotalFreeCount));
		MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount);
		++Batch.Step;
		Left->BeginFrame(Batch.Step);
		MAHO_TEST_REQUIRE(Context, Rows.Apply({}, {}, {}, FVec3d{ 1, 0, 0 }) && !Writer.Write(Batch, Sink));
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Left) && Service->DestroyRegistry(Right));
}

// Exercise only the projection with private, deliberately invalid batches.
// These checks precede the first real solver call.
bool CheckRejection(IECSRegistry& Registry, FRigidBodyWorld& Bridge, FEntity First,
	std::array<FRigidState, 2> States, bool MissingVelocity)
{
	FBuffer Sink{ 1 };
	const auto& Read = std::as_const(Registry);
	const auto Original = States[0];
	States[0].Position.X = 100;
	States[0].LinearVelocity.Y = 200;
	FContactEvent Contact{ 1, KFirst, KSecond, EContactType::Found, States[0].Handle, States[1].Handle };
	FPhysicsStepResult Batch{ P::Completed, 1, States, std::span{ &Contact, 1 }, Original.Handle.Scene };
	const auto Reject = [&]
	{
		return !Bridge.Write(Batch, Sink) && !Sink.Calls
			&& Same(Read.GetComponent<FTransformComponent>(First)->Position, Original.Position)
			&& Same(Read.GetComponent<FVelocityComponent>(First)->LinearVelocity, Original.LinearVelocity)
			&& !Read.GetComponent<FRigidBodyComponent>(First)->LastWriteStep;
	};
	if (MissingVelocity) { return Reject(); }
	++Batch.Scene.Serial;
	if (!Reject()) { return false; }
	Batch.Scene = Original.Handle.Scene;
	++States[1].Handle.Generation;
	if (!Reject()) { return false; }
	States[1].Handle = Contact.BodyB;
	++Contact.BodyB.Generation;
	if (!Reject()) { return false; }
	Contact.BodyB = States[1].Handle;
	States[1].Rotation = { 0, 0, 0, 0 };
	if (!Reject()) { return false; }
	States[1].Rotation = {};
	Sink.Space = 0;
	return Reject();
}

void Replay(FContext& Context, unsigned Workers, bool Repair)
{
	FObserver Observer;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld", "PhysicsPhysX" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Physics = GetService<IPhysics>();
	auto* World = GetGameWorld();
	auto& Tasks = *Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(Context, World && Physics && World->RegisterSystem(&Observer));
	auto& Registry = *World->GetRegistry();

	std::array<FRigidBodyDesc, 2> Descriptions{};
	for (std::size_t I = 0; I < Descriptions.size(); ++I)
	{
		auto& Row = Descriptions[I];
		Row.Id = I ? KSecond : KFirst;
		Row.BodyType = ERigidBodyType::Dynamic;
		Row.ShapeType = ERigidShapeType::Sphere;
		Row.Position.X = I ? 0.5f : -0.5f;
		Row.Radius = 0.5f;
		Row.Mass = 1;
		Row.Restitution = 1;
		Row.LinearVelocity.X = I ? -2.0f : 2.0f;
		Row.AngularVelocity = { 1, 2, 3 };
	}
	FPhysicsSceneHandle Handle{};
	std::array<FRigidState, 2> Initial{};
	const FPhysicsSceneConfig Settings{ Dt, {}, 0, 2 };
	MAHO_TEST_REQUIRE(Context, Physics->CreateScene(*Runtime.GetWorkerPool(), Settings, Descriptions, Handle, Initial)
		== P::Completed);
	const std::array Handles{ Initial[0].Handle, Initial[1].Handle };
	if (!Repair && Workers == 1) { CheckDomains(Context, Initial[0]); }

	FSceneStep3d Scene(World, Tasks, Dt);
	FSimulationSchedule Schedule(1, 4);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 1);
	TControlStep Control(Scheduled, Orders);
	FLoop Loop(Control, 2, Settings.MaxContacts);
	const auto Grant = Orders.Grant(Orders.Bind(Orders.Register({ KFirst, 11 }), KSecond));
	const auto Move = Schedule.Register({ 1, 1 }, { 1, false });
	MAHO_TEST_REQUIRE(Context, Grant && Move.IsValid() && Registry.ConfigureChanges(1024)
		&& Scene.EnableScene({ 3, 1 }) && Scene.RequestSteps(Steps));
	auto& Dynamic = *Scene.GetScene();
	const auto Box = Dynamic.Library().AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	std::array<FSceneSpawn3d, 3> Spawn{};
	for (std::size_t I = 0; I < Initial.size(); ++I)
	{
		auto& Row = Spawn[Repair ? 1 - I : I];
		Row.Id = Initial[I].Id;
		Row.Position = FVec3d::FromFloat(Initial[I].Position);
	}
	Spawn[2].Id = Marker;
	Spawn[2].Position.Y = 20;
	Spawn[2].Collision = FCollisionProxy{ Set };
	MAHO_TEST_REQUIRE(Context, Set.IsValid());
	std::optional<FRigidBodyWorld> Bridge;
	std::optional<FVec3> Pending;
	unsigned Solves{}, Commands{}, FailedRepairs{};
	std::array<unsigned, 2> Reads{}, Hits{}, Separations{};
	for (std::uint64_t Step = 1; Step <= Steps; ++Step)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(Context, Orders.BeginStep(Step));
		if (Pending)
		{
			MAHO_TEST_REQUIRE(Context, Orders.Submit(Grant, Step, 0, *Pending));
			Pending.reset();
		}
		MAHO_TEST_REQUIRE(Context, Orders.Prepare() && Orders.Prepared().size() == (Step == 2 ? 1u : 0u));
		FSceneInput3d Input;
		if (Step == 1) { Input.Local = Spawn; }
		const bool BreakCatalog = Repair && Step <= 2;
		const auto Write = [&](FLoop::FSink& Sink, auto Due, auto, const FOrders& Requests)
		{
			if (Due.size() != 1 || Due[0].Handle != Move || Due[0].TargetStep != Step
				|| Due[0].LastStep + 1 != Step || Sink.Remaining() < Settings.MaxContacts) { return false; }
			if (Step == 1)
			{
				for (std::size_t I = 0; I < Initial.size(); ++I)
				{
					const auto& S = Initial[I];
					const auto Entity = Dynamic.Entities().Find(S.Id);
					Observer.Bindings[I] = { S.Id, 11 + I, Entity };
					if (!Registry.AddComponent(Entity, FRigidBodyComponent{ S.Handle, S.Rotation, 0, S.Sleeping }))
					{
						return false;
					}
				}
				Bridge.emplace(Registry, Dynamic.Entities(), Handle, Observer.Bindings);
				const auto First = Observer.Bindings[0].Entity;
				for (std::size_t I = 0; I < Initial.size(); ++I)
				{
					const auto& S = Initial[I];
					if (I && !CheckRejection(Registry, *Bridge, First, Initial, true)) { return false; }
					if (!Registry.AddComponent(Observer.Bindings[I].Entity,
						FVelocityComponent{ S.LinearVelocity, S.AngularVelocity })) { return false; }
				}
				if (!CheckRejection(Registry, *Bridge, First, Initial, false)) { return false; }
			}

			std::array<FRigidImpulse, 1> Batch{};
			for (const auto& Command : Requests.Prepared())
			{
				if (Command.Access.Grant != Grant || Command.Access.Key.Target != KFirst || Command.Access.Key.Instance != 11
					|| Command.Access.Source != KSecond || !Same(Command.Value, Push)) { return false; }
				Batch[0] = { Handles[0], Command.Value };
				++Commands;
			}
			const auto Result = Physics->Step(Handle, Step, std::span{ Batch }.first(Requests.Prepared().size()));
			++Solves;
			if (!Bridge->Write(Result, Sink)) { return false; }
			if (BreakCatalog)
			{
				auto* Proxy = Registry.GetComponent<FCollisionProxy>(Dynamic.Entities().Find(Marker));
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Current = [](const auto&) { return true; };
		const auto Deliver = [](auto&, auto Events) { return Events.empty(); };
		auto Result = Loop.Advance(Host, Step, Current, Write, Deliver, Input);
		if (BreakCatalog)
		{
			MAHO_TEST_REQUIRE(Context, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed);
			for (int Attempt = 0; Attempt < 2; ++Attempt)
			{
				MAHO_TEST_REQUIRE(Context, Loop.RetryPublication(Step).Status == E::Repair
					&& Scene.Clock().CompletedSteps() == Step - 1 && Schedule.CompletedStep() == Step - 1
					&& !Loop.PendingStep() && !Loop.Consume(0, Step, [](auto, auto) { return true; })
					&& Orders.IsPrepared() && Orders.Pending() == Step - 1 && Solves == Step && Commands == Step - 1
					&& Observer.Count[0] == Step && Observer.Count[1] == Step);
				++FailedRepairs;
			}
			auto* Proxy = Registry.GetComponent<FCollisionProxy>(Dynamic.Entities().Find(Marker));
			MAHO_TEST_REQUIRE(Context, Proxy);
			Proxy->Set = Set;
			Result = Loop.RetryPublication(Step);
		}
		MAHO_TEST_REQUIRE(Context, Result.Status == E::Committed && Loop.PendingReaders() == 2
			&& Scene.Clock().CompletedSteps() == Step && Schedule.CompletedStep() == Step && Solves == Step);
		std::array<FRigidState, 2> Direct{};
		MAHO_TEST_REQUIRE(Context, Physics->ReadBodies(Handle, Handles, Direct) == P::Completed);
		for (std::size_t I = 0; I < Direct.size(); ++I)
		{
			MAHO_TEST_REQUIRE(Context, Observer.Count[I] == Step && Matches(Observer.Seen[I], Direct[I], Step));
		}
		const auto Momentum = Direct[0].LinearVelocity + Direct[1].LinearVelocity;
		const auto Sum = Direct[0].Position + Direct[1].Position;
		MAHO_TEST_REQUIRE(Context, Direct[0].LinearVelocity.X < 0 && Direct[1].LinearVelocity.X > 0
			&& (Momentum - (Step == 1 ? FVec3{} : Push)).Length() < 1e-5f
			&& (Sum - Push * (Dt * static_cast<float>(Step - 1))).Length() < 1e-5f);
		const auto Accept = [&](unsigned Reader)
		{
			return Loop.Consume(Reader, Step, [&](auto At, auto Facts)
			{
				if (At != Step || Facts.size() != (Step <= 2 ? 1u : 0u)) { return false; }
				for (const auto& Fact : Facts)
				{
					const FRigidContactFact Expected{ Step, KFirst, KSecond, 11, 12, Step == 1 ? EContactType::Found : EContactType::Lost };
					if (Fact != Expected) { return false; }
					if (Fact.Type == EContactType::Found)
					{
						++Hits[Reader];
						if (!Reader) { Pending = Push; }
					}
					else { ++Separations[Reader]; }
				}
				++Reads[Reader];
				return true;
			});
		};
		const auto First = Repair ? 1u : 0u;
		MAHO_TEST_REQUIRE(Context, Accept(First) && !Accept(First) && Loop.PendingReaders() == 1);
		if (Step == 1)
		{
			MAHO_TEST_REQUIRE(Context, !Loop.Consume(1 - First, Step, [](auto, auto) { return false; })
				&& Loop.Advance(Host, Step + 1, Current, Write, Deliver).Status == E::Busy && Solves == Step);
		}
		MAHO_TEST_REQUIRE(Context, Accept(1 - First) && !Loop.PendingReaders());
		Context.Report(std::format("workers={} repair={} step={} x=[{},{}] momentum=[{},{},{}] solves={} impulses={}",
			Workers, Repair, Step, Direct[0].Position.X, Direct[1].Position.X,
			Momentum.X, Momentum.Y, Momentum.Z, Solves, Commands));
	}
	MAHO_TEST_CHECK(Context, Commands == 1 && !Pending && FailedRepairs == (Repair ? 4u : 0u));
	for (unsigned I = 0; I < 2; ++I)
	{
		MAHO_TEST_CHECK(Context, Reads[I] == Steps && Hits[I] == 1 && Separations[I] == 1);
	}
	Bridge.reset();
	MAHO_TEST_CHECK(Context, World->UnregisterSystem(&Observer) && Physics->DestroyScene(Handle) == P::Completed);
	MAHO_TEST_CHECK(Context, !Physics->Stats().Scenes && !Physics->Stats().Warnings && !Physics->Stats().Errors);
}

void RigidBodyWorld(FContext& Context)
{
	for (auto Workers : { 1u, 4u })
	for (bool Repair : { false, true })
	{
		Replay(Context, Workers, Repair);
		if (Context.IsAborted()) { return; }
	}
}
} // namespace

MAHO_TEST_CASE("World.RigidBodyWorld", RigidBodyWorld)
