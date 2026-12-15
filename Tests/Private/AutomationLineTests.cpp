/// @file A timed feeder, a moving ram and a nonblocking receiver. See docs/AUTOMATION_LINE.md.
#include "TestFramework.h"

#include <GameWorld/EventMachine.h>
#include <GameWorld/ObjectPlayback.h>
#include <GameWorld/RigidBodyWorld.h>
#include <GameWorld/TimedAttribute.h>
#include <GameWorld/WorldFeedbackStep.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <format>
#include <variant>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using Ctx = Test::FCaseContext;
using P = EPhysicsStatus;
using D = EPlaybackDirection;
using E = EScheduledSceneType;
constexpr FEntityGuid Ram{ 1, 1 }, Receiver{ 1, 2 }, Cargo{ 1, 3 }, Controller{ 1, 4 };
constexpr float Dt = 1.0f / 32;
constexpr std::uint32_t Period = 20, Stroke = 8, Steps = Period * 3;
constexpr double Cost = 2;

enum EStationType : std::uint32_t { Ready, Pushing, Returning, Stored, Full, Empty, States };
enum ESignalType : std::uint32_t { Permit = 1, Extended, Arrived, Home };
enum EActionType : std::uint32_t { Feed = 1, Retract, Retire, Park };
using FOrders = TControlCommands<std::uint32_t>;
using FFact = std::variant<FObjectEvent, FRigidContactFact, FTimedEvent, FMachineFact>;
using FLoop = TWorldFeedbackStep<FFact, FOrders>;

bool Configure(FEventMachine& Machine, FObjectPlayback& Motion)
{
	using S = EMachineSource;
	using M = EMachineCompare;
	constexpr std::array<FMachineCondition, 4> Conditions{ {
		{ S::CounterPair, M::Less, 0, 0, 0, 1 }, { S::Scalar, M::AtLeast, 0, Cost },
		{ S::CounterPair, M::AtLeast, 0, 0, 0, 1 }, { S::Scalar, M::Less, 0, Cost }
	} };
	constexpr std::array<FMachineRule, 6> Rules{ {
		{ 1, Ready, Permit, Pushing, Feed, 0, 0, 2 },
		{ 2, Ready, Permit, Full, 0, 1, 2, 1 },
		{ 3, Ready, Permit, Empty, 0, 0, 3, 1 },
		{ 4, Pushing, Extended, Returning, Retract },
		{ 5, Returning, Arrived, Stored, Retire },
		{ 6, Stored, Home, Ready, Park }
	} };
	constexpr std::array<FRigidKey, 2> Keys{ { { 0, { { -1.5f, 0, 0 } } }, { Stroke, { { 0.5f, 0, 0 } } } } };
	constexpr std::array<FObjectMarker, 2> Marks{ { { 0, Home }, { Stroke, Extended } } };
	return Machine.Build(States, 1, 2, Rules, Conditions) && Motion.Build(Stroke, false, Keys, {}, Marks);
}

struct FStation
{
	FMachineState Machine{};
	FTimedAttribute Energy{};
	std::uint64_t Supplied{}, Stock{};
	std::int64_t Tick{};
	D Direction{};
	bool Touched{};
	bool operator==(const FStation&) const = default;
};

struct FSample
{
	FStation State{};
	float RamX{}, CargoX{}, CargoSpeed{};
	bool Live{};
	std::vector<FFact> Facts;
	bool operator==(const FSample&) const = default;
};

// The station admits only one item. A second arrival for the same lifetime
// cannot be counted, even if the physics slot is reused by the next item.
struct FContacts
{
	FLoop::FSink& Sink;
	FStation& Next;
	bool Entered{};
	std::size_t Remaining() const { return Sink.Remaining(); }
	bool Append(const FRigidContactFact& Fact)
	{
		if (Fact.B != Cargo || Fact.LifetimeB != Next.Supplied || Fact.LifetimeA != 1) { return false; }
		if (Fact.Type == EContactType::Enter)
		{
			if (Fact.A != Receiver || !Fact.SensorIsA || Entered || !Next.Touched
				|| Next.Stock + 1 != Next.Supplied) { return false; }
			Entered = true;
		}
		else if (Fact.A == Ram && Fact.Type == EContactType::Found) { Next.Touched = true; }
		else if (Fact.A != Ram || Fact.Type != EContactType::Lost) { return false; }
		return Sink.Append(Fact);
	}
};

bool Install(IECSRegistry& Registry, const FSceneEntities3d& Rows, const FRigidState& Body,
	std::uint64_t Lifetime, FRigidBinding& Binding)
{
	const auto Row = Rows.Find(Body.Id);
	Binding = { Body.Id, Lifetime, Row, Body.Id == Receiver };
	return Row.IsValid() && Registry.AddComponent(Row, FRigidBodyComponent{ Body.Handle, Body.Rotation, 0, Body.Sleeping })
		&& Registry.AddComponent(Row, FVelocityComponent{ Body.LinearVelocity, Body.AngularVelocity });
}

bool Charge(FStation& State, std::uint64_t Step, FLoop::FSink& Sink)
{
	if (State.Energy.Value < Cost) { return false; }
	FTimedOrder Debit{ ETimedOrderType::SetBase };
	Debit.Add = State.Energy.Value - Cost;
	std::array<FTimedEvent, 1> Events{};
	const auto Result = AdvanceTimedAttribute(State.Energy, {}, 1, Step, std::array{ Debit }, {}, Events);
	return Result && Result.EventCount == 1 && Events[0].Type == ETimedEventType::BaseSet && Sink.Append(Events[0]);
}

bool Decide(const FEventMachine& Machine, FStation& State, std::uint64_t Step, std::uint64_t Capacity,
	std::span<const FObjectEvent> Markers, bool Entered, bool Due, FLoop::FSink& Sink)
{
	std::array<FMachineInput, 3> Inputs{};
	std::size_t N = 0;
	const auto Add = [&](std::uint32_t Trigger)
	{
		Inputs[N] = { N + 1, Trigger };
		++N;
	};
	for (auto M : Markers) { Add(M.Id); }
	if (Entered) { Add(Arrived); }
	if (Due) { Add(Permit); }
	std::array<FMachineFact, 3> Decisions{};
	const auto Result = Machine.Advance(State.Machine, Step, std::span{ Inputs }.first(N),
		std::array{ State.Energy.Value }, std::array{ State.Stock, Capacity }, Decisions);
	if (!Result || Result.FactCount != N) { return false; }
	for (const auto& Decision : std::span{ Decisions }.first(N))
	{
		if (!Decision.Rule || !Sink.Append(Decision)) { return false; }
		if (Decision.Action == Retire) { ++State.Stock; }
	}
	return true;
}

void Replay(Ctx& C, unsigned Workers, bool Inject, std::uint64_t Capacity, double InitialEnergy,
	std::vector<FSample>& Trace)
{
	FEventMachine Machine;
	FObjectPlayback Motion;
	MAHO_TEST_REQUIRE(C, Configure(Machine, Motion));
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld", "PhysicsPhysX" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto* Physics = GetService<IPhysics>();
	MAHO_TEST_REQUIRE(C, World && Physics && Runtime.GetWorkerPool()->GetWorkerCount() == Workers);
	auto& Tasks = *Runtime.GetTaskSystem();
	auto& Registry = *World->GetRegistry();

	// Zero gravity, no initial velocity, no external impulses. Only the ram can move the load.
	std::array<FRigidBodyDesc, 2> Bodies{};
	Bodies[0].Id = Ram;
	Bodies[0].BodyType = ERigidBodyType::Kinematic;
	Bodies[0].Position.X = -1.5f;
	Bodies[0].HalfExtents = { 0.25f, 1, 1 };
	Bodies[1].Id = Receiver;
	Bodies[1].Position.X = 2;
	Bodies[1].HalfExtents = { 0.375f, 1, 1 };
	Bodies[1].Sensor = true;
	FRigidBodyDesc Load{};
	Load.Id = Cargo;
	Load.BodyType = ERigidBodyType::Dynamic;
	Load.ShapeType = ERigidShapeType::Sphere;
	Load.Radius = 0.25f;
	Load.Position.X = -0.75f;
	Load.Mass = 1;
	FPhysicsSceneHandle Handle{};
	std::array<FRigidState, 2> Initial{};
	constexpr FPhysicsSceneConfig Settings{ Dt, {}, 0, 4, 3 };
	MAHO_TEST_REQUIRE(C, Physics->CreateScene(*Runtime.GetWorkerPool(), Settings, Bodies, Handle, Initial) == P::Completed);

	FSceneStep3d Scene(World, Tasks, Dt);
	FSimulationSchedule Schedule(2, 32);
	const auto Clock = Schedule.Register({ 1, 1 }, { 1, false });
	const auto Timer = Schedule.Register({ 2, 1 }, { Period, false });
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FOrders Orders(1, 1, 1);
	const auto Grant = Orders.Grant(Orders.Bind(Orders.Register({ Ram, 1 }), Controller));
	TControlStep Control(Scheduled, Orders);
	FLoop Loop(Control, 2, Settings.MaxContacts + 5);
	MAHO_TEST_REQUIRE(C, Grant && Clock.IsValid() && Timer.IsValid() && Registry.ConfigureChanges(4096)
		&& Scene.EnableScene({ 2, 1 }) && Scene.RequestSteps(Steps));
	auto& Dynamic = *Scene.GetScene();
	const auto& Rows = Dynamic.Entities();
	const auto Box = Dynamic.Library().AddBox(-Bodies[1].HalfExtents, Bodies[1].HalfExtents);
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Box } });
	MAHO_TEST_REQUIRE(C, Set.IsValid());
	std::array<FSceneSpawn3d, 2> Begin{};
	for (std::size_t I = 0; I < Begin.size(); ++I)
	{
		Begin[I].Id = Bodies[I].Id;
		Begin[I].Position = FVec3d::FromFloat(Bodies[I].Position);
	}
	Begin[1].Trigger = FTriggerProxy{ Set };
	const FSceneSpawn3d Spawn{ Cargo, 0, FVec3d::FromFloat(Load.Position) };
	std::array<FRigidBinding, 3> Bindings{};
	FRigidBodyWorld Bridge(Registry, Rows, Handle, Bindings);
	FRigidBodyHandle Live{}, Removed{};
	FStation Current{};
	Current.Energy = { InitialEnergy, InitialEnergy };
	std::uint32_t Pending{};
	unsigned Solves{}, Repairs{}, Retries{}, Commands{}, Samples{};
	Trace.reserve(Steps);

	for (std::uint64_t Step = 1; Step <= Steps; ++Step)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		MAHO_TEST_REQUIRE(C, Orders.BeginStep(Step) && (!Pending || Orders.Submit(Grant, Step, 0, Pending))
			&& Orders.Prepare() && Orders.Prepared().size() == (Pending ? 1u : 0u));
		const auto Action = Pending;
		Pending = 0;
		if (Action)
		{
			const auto& Cmd = Orders.Prepared().front();
			MAHO_TEST_REQUIRE(C, Cmd.Value == Action && Cmd.Access.Grant == Grant && Cmd.Access.Source == Controller
				&& Cmd.Access.Key.Target == Ram && Cmd.Access.Key.Instance == 1);
			++Commands;
		}
		FSceneInput3d Input{};
		const FSceneEdit3d Erase{ Bindings[2].Entity, std::nullopt };
		if (Step == 1) { Input.Local = Begin; }
		if (Action == Feed) { Input.Local = std::span{ &Spawn, 1 }; }
		if (Action == Retire) { Input.Edits = std::span{ &Erase, 1 }; }
		auto Next = Current;
		bool Entered = false;
		const auto Write = [&](FLoop::FSink& Sink, auto Due, auto, const FOrders&)
		{
			bool Tick = false, PermitDue = false;
			for (const auto& Item : Due)
			{
				if (!Item.bPeriodic || Item.TargetStep != Step) { return false; }
				if (Item.Handle == Clock) { Tick = true; }
				else if (Item.Handle == Timer) { PermitDue = true; }
				else { return false; }
			}
			if (!Tick || PermitDue != (Step % Period == 0)) { return false; }
			if (Step == 1)
			{
				for (std::size_t I = 0; I < Initial.size(); ++I)
				{
					if (!Install(Registry, Rows, Initial[I], 1, Bindings[I])) { return false; }
				}
			}
			if (Action == Feed)
			{
				FRigidState Added;
				if (Live.IsValid() || Current.Tick || Current.Direction != D::Paused || Current.Stock >= Capacity
					|| Physics->AddBody(Handle, Load, Added) != P::Completed || Added.Handle.Slot != 2
					|| Added.Handle == Removed || !Charge(Next, Step, Sink)
					|| !Install(Registry, Rows, Added, ++Next.Supplied, Bindings[2])) { return false; }
				Live = Added.Handle;
				Next.Touched = false;
				Next.Direction = D::Forward;
			}
			else if (Action == Retract) { Next.Direction = D::Reverse; }
			else if (Action == Retire)
			{
				FRigidRemoval End{};
				if (Rows.Find(Cargo).IsValid() || Current.Stock != Current.Supplied
					|| Physics->RemoveBody(Handle, Live, End) != P::Completed || End.Handle != Live
					|| End.Id != Cargo || End.CompletedStep != Step - 1) { return false; }
				Removed = Live;
				Live = {};
				Bindings[2] = {};
			}
			else if (Action == Park)
			{
				if (Live.IsValid() || Current.Tick) { return false; }
				Next.Direction = D::Paused;
			}

			std::array<FObjectEvent, 1> Marks{};
			FObjectFrame Frame;
			++Samples;
			if (Motion.Advance(Current.Tick, Next.Direction, 1, 0, Marks, Frame) != EPlaybackStatus::Completed) { return false; }
			Next.Tick = Frame.Tick;
			if (Frame.EventCount && !Sink.Append(Marks[0])) { return false; }
			const FKinematicTarget Target{ Initial[0].Handle, Frame.Pose.Translation, Frame.Pose.Rotation };
			++Solves;
			const auto Batch = Physics->Step(Handle, Step, {}, std::array{ Target });
			FContacts Contacts{ Sink, Next };
			if (!Bridge.Write(Batch, Contacts)) { return false; }
			Entered = Contacts.Entered;
			if (!Decide(Machine, Next, Step, Capacity, std::span{ Marks }.first(Frame.EventCount),
				Entered, PermitDue, Sink)) { return false; }
			if (Inject && Entered)
			{
				auto* Proxy = Registry.GetComponent<FTriggerProxy>(Bindings[1].Entity);
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Valid = [](const auto&) { return true; };
		const auto Deliver = [](auto&, auto Events) { return Events.empty(); };
		auto Result = Loop.Advance(Host, Step, Valid, Write, Deliver, Input);
		if (Inject && Entered)
		{
			MAHO_TEST_REQUIRE(C, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed
				&& Loop.RetryPublication(Step).Status == E::Repair && !Loop.PendingReaders()
				&& !Loop.Consume(0, Step, [](auto, auto) { return true; }) && Schedule.CompletedStep() == Step - 1
				&& Current.Stock + 1 == Next.Stock && Orders.IsPrepared() && Solves == Step && Samples == Step);
			auto* Proxy = Registry.GetComponent<FTriggerProxy>(Bindings[1].Entity);
			MAHO_TEST_REQUIRE(C, Proxy);
			Proxy->Set = Set;
			Result = Loop.RetryPublication(Step);
			++Repairs;
		}
		MAHO_TEST_REQUIRE_MSG(C, Result.Status == E::Committed && Loop.PendingReaders() == 2 && Solves == Step
			&& Samples == Step && Schedule.CompletedStep() == Step && Scene.Clock().CompletedSteps() == Step,
			std::format("step={} status={} scene={}", Step, static_cast<int>(Result.Status), static_cast<int>(Result.Scene.Status)));
		Current = Next;
		const auto Transit = Live.IsValid() && Current.Machine.State != Stored;
		MAHO_TEST_REQUIRE(C, Current.Stock <= Capacity && Current.Supplied == Current.Stock + (Transit ? 1u : 0u)
			&& Current.Energy.Value == InitialEnergy - Cost * static_cast<double>(Current.Supplied)
			&& Current.Energy.Value >= 0 && Physics->Stats().Bodies == (Live.IsValid() ? 3u : 2u));
		const auto& Read = std::as_const(Registry);
		FSample Sample{};
		Sample.State = Current;
		Sample.Live = Live.IsValid();
		std::array<FRigidState, 2> Direct{};
		const std::array Handles{ Initial[0].Handle, Live };
		const auto Count = Sample.Live ? 2u : 1u;
		MAHO_TEST_REQUIRE(C, Physics->ReadBodies(Handle, std::span{ Handles }.first(Count),
			std::span{ Direct }.first(Count)) == P::Completed);
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto Entity = Bindings[I ? 2 : 0].Entity;
			const auto* Pose = Read.GetComponent<FTransformComponent>(Entity);
			const auto* Velocity = Read.GetComponent<FVelocityComponent>(Entity);
			const auto* Body = Read.GetComponent<FRigidBodyComponent>(Entity);
			MAHO_TEST_REQUIRE(C, Pose && Velocity && Body && Body->Handle == Direct[I].Handle
				&& Pose->Position.X == Direct[I].Position.X && Velocity->LinearVelocity.X == Direct[I].LinearVelocity.X);
		}
		Sample.RamX = Direct[0].Position.X;
		MAHO_TEST_REQUIRE(C, Sample.RamX == -1.5f + 0.25f * static_cast<float>(Current.Tick));
		if (Sample.Live)
		{
			Sample.CargoX = Direct[1].Position.X;
			Sample.CargoSpeed = Direct[1].LinearVelocity.X;
			if (!Current.Touched) { MAHO_TEST_REQUIRE(C, Sample.CargoX == Load.Position.X && Sample.CargoSpeed == 0); }
			if (Entered)
			{
				MAHO_TEST_REQUIRE(C, Current.Touched && Sample.CargoSpeed > 0 && Sample.CargoX > 1.375f);
				C.Report(std::format("receive step={} lifetime={} x={} speed={} stock={} energy={}", Step,
					Current.Supplied, Sample.CargoX, Sample.CargoSpeed, Current.Stock, Current.Energy.Value));
			}
		}
		if (Removed.IsValid())
		{
			MAHO_TEST_REQUIRE(C, Physics->ReadBodies(Handle, std::array{ Removed }, std::span{ Direct }.first(1)) == P::StaleHandle);
		}

		MAHO_TEST_REQUIRE(C, Loop.Consume(1, Step, [&](auto At, auto Facts)
		{
			Sample.Facts.assign(Facts.begin(), Facts.end());
			return At == Step;
		}));
		const auto ReadControl = [&](bool Accept)
		{
			return Loop.Consume(0, Step, [&](auto At, auto Facts)
			{
				if (At != Step || !std::ranges::equal(Facts, Sample.Facts)) { return false; }
				std::uint32_t Staged = 0;
				for (const auto& Fact : Facts)
				{
					const auto* Decision = std::get_if<FMachineFact>(&Fact);
					if (!Decision || !Decision->Action) { continue; }
					if (Staged || Decision->Step != Step) { return false; }
					Staged = Decision->Action;
				}
				if (!Accept) { return false; }
				Pending = Staged;
				return true;
			});
		};
		if (Inject && Entered)
		{
			MAHO_TEST_REQUIRE(C, !ReadControl(false) && !Pending && Loop.PendingReaders() == 1
				&& Loop.Advance(Host, Step + 1, Valid, Write, Deliver).Status == E::Busy && Solves == Step);
			++Retries;
		}
		MAHO_TEST_REQUIRE(C, ReadControl(true) && !ReadControl(true) && !Loop.PendingReaders());
		if (Entered) { MAHO_TEST_REQUIRE(C, Pending == Retire); }
		Trace.push_back(std::move(Sample));
	}
	MAHO_TEST_REQUIRE(C, Current.Supplied == 2 && Current.Stock == 2 && !Live.IsValid() && !Pending && Commands == 8
		&& Current.Machine.State == (Capacity == 2 ? Full : Empty) && Current.Tick == 0 && Current.Direction == D::Paused
		&& Repairs == (Inject ? 2u : 0u) && Retries == Repairs);
	MAHO_TEST_REQUIRE(C, Physics->DestroyScene(Handle) == P::Completed && !Physics->Stats().Scenes && !Physics->Stats().Bodies
		&& !Physics->Stats().Warnings && !Physics->Stats().Errors);
	C.Report(std::format("workers={} capacity={} initialEnergy={} solves={} commands={} repairs={} readerRetries={}",
		Workers, Capacity, InitialEnergy, Solves, Commands, Repairs, Retries));
}

void CheckLine(Ctx& C)
{
	for (const auto Capacity : { 2u, 3u })
	{
		const auto Energy = Capacity == 2 ? 3 * Cost : 2 * Cost;
		std::vector<FSample> Reference;
		Replay(C, 1, false, Capacity, Energy, Reference);
		if (C.IsAborted()) { return; }
		for (const auto Workers : { 1u, 4u })
		for (const auto Inject : { false, true })
		{
			if (Workers == 1 && !Inject) { continue; }
			std::vector<FSample> Trace;
			Replay(C, Workers, Inject, Capacity, Energy, Trace);
			if (C.IsAborted()) { return; }
			MAHO_TEST_CHECK(C, Trace == Reference);
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.AutomationLine", CheckLine)
