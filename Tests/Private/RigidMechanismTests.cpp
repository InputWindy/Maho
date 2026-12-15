/// @file Rigid sensors, one-step motion, structural barriers and constraint frames.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/RigidBodyWorld.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EPhysicsStatus;
using B = ERigidBodyType;
using T = EContactType;
constexpr float Dt = 1.f / 64;

FRigidBodyDesc Box(std::uint64_t Id, B Type, float X = 0)
{
	FRigidBodyDesc D;
	D.Id = { 4, Id };
	D.BodyType = Type;
	D.Position.X = X;
	D.HalfExtents = { .5f, .5f, .5f };
	if (Type == B::Dynamic) { D.Mass = 1; }
	return D;
}

FRigidBodyDesc Ball(std::uint64_t Id, float X = 0)
{
	auto D = Box(Id, B::Dynamic, X);
	D.ShapeType = ERigidShapeType::Sphere;
	D.HalfExtents = {};
	D.Radius = .25f;
	return D;
}

struct FTrace
{
	std::array<float, 101> Cargo{};
	std::array<std::uint64_t, 2> Transitions{};
	std::array<FVec3d, 2> JointMotion{};
	bool operator==(const FTrace&) const = default;
};

void Transit(FContext& C, IPhysics& Physics, FWorkerPool& Pool, FTrace& Trace)
{
	auto Descs = std::array{ Box(1, B::Static), Ball(2, -1.5f), Box(3, B::Kinematic) };
	Descs[0].Sensor = Descs[2].Sensor = true;
	Descs[0].HalfExtents.X = Descs[2].HalfExtents.X = .51f;
	Descs[1].LinearVelocity.X = 8;
	std::array<FRigidState, 3> States{};
	FPhysicsSceneHandle Scene;
	for (auto Capacity : { 1u, 2u })
	{
		MAHO_TEST_REQUIRE(C, Physics.CreateScene(Pool, { Dt, {}, 0, Capacity }, Descs, Scene, States) == E::Completed);
		const auto Cargo = States[1].Handle;
		for (std::uint64_t N = 1; N <= 24; ++N)
		{
			const auto R = Physics.Step(Scene, N);
			// At the beginning of the step the centres are 0.75 m and
			// 0.875 m apart respectively, against a combined 0.76 m.
			if (Capacity == 1 && N == 7)
			{
				FRigidRemoval Removal;
				MAHO_TEST_REQUIRE(C, R.Status == E::Halted && R.Contacts.empty() && R.Changed.empty()
					&& Physics.Step(Scene, N + 1).Status == E::Halted
					&& Physics.RemoveBody(Scene, Cargo, Removal) == E::Halted);
				break;
			}
			MAHO_TEST_REQUIRE(C, R);
			const auto It = std::ranges::find(R.Changed, Cargo, &FRigidState::Handle);
			MAHO_TEST_REQUIRE(C, It != R.Changed.end() && It->LinearVelocity.X == 8
				&& It->Position.X == -1.5f + float(N) * 8 * Dt);
			if (N == 7 || N == 20)
			{
				const auto Type = N == 7 ? T::Enter : T::Exit;
				MAHO_TEST_REQUIRE(C, R.Contacts.size() == 2);
				const auto& Left = R.Contacts[0];
				const auto& Right = R.Contacts[1];
				MAHO_TEST_CHECK(C, Left.Step == N && Right.Step == N && Left.Type == Type && Right.Type == Type
					&& Left.SensorIsA && !Right.SensorIsA && Left.BodyA == States[0].Handle && Left.BodyB == Cargo
					&& Right.BodyA == Cargo && Right.BodyB == States[2].Handle);
				Trace.Transitions[N == 7 ? 0 : 1] = N;
			}
			else { MAHO_TEST_CHECK(C, R.Contacts.empty()); }
		}
		MAHO_TEST_REQUIRE(C, Physics.DestroyScene(Scene) == E::Completed);
	}
}

void Drive(FContext& C, IPhysics& Physics, FWorkerPool& Pool, FTrace& Trace)
{
	using Clock = std::chrono::steady_clock;
	const std::array Descs{ Box(1, B::Kinematic, -.75f), Ball(2), Box(3, B::Kinematic, -4), Ball(4, -10) };
	FPhysicsSceneHandle Scene;
	std::array<FRigidState, 4> States{};
	MAHO_TEST_REQUIRE(C, Physics.CreateScene(Pool, { Dt, {}, 0, 4 }, Descs, Scene, States) == E::Completed);
	const auto Pusher = States[0].Handle, Cargo = States[1].Handle, Link = States[2].Handle, Free = States[3].Handle;
	FKinematicTarget First{ Pusher, { -.6875f, 0, 0 } };
	const FKinematicTarget Second{ Link, { -4, 0, 0 }, { 0, 1, 0, 0 } };
	const std::array Impulses{ FRigidImpulse{ Free, { 0, 1, 0 } } };
	const auto Reject = [&](FKinematicTarget Tail, E Expected)
	{
		MAHO_TEST_CHECK(C, Physics.Step(Scene, 1, Impulses, std::array{ First, Tail }).Status == Expected);
	};
	Reject(First, E::InvalidInput);
	Reject({ Cargo, {} }, E::InvalidInput);
	Reject({ Link, {}, { 0, 0, 0, 0 } }, E::InvalidInput);
	Reject({ Link, { (std::numeric_limits<float>::max)(), 0, 0 } }, E::InvalidInput);
	auto Stale = Second;
	++Stale.Handle.Scene.Serial;
	Reject(Stale, E::StaleHandle);
	MAHO_TEST_CHECK(C, Physics.Step(Scene, 1, Impulses, std::array{ Second, First }).Status == E::InvalidInput
		&& Physics.Step(Scene, 1, std::array{ FRigidImpulse{ Link, { 1, 0, 0 } } }).Status == E::InvalidInput);
	const auto R = Physics.Step(Scene, 1, {}, std::array{ First, Second });
	MAHO_TEST_REQUIRE(C, R && R.Contacts.size() == 1 && R.Contacts.front().Type == T::Found
		&& R.Contacts.front().BodyA == Pusher && R.Contacts.front().BodyB == Cargo);
	const std::array Handles{ Pusher, Cargo, Link, Free };
	MAHO_TEST_REQUIRE(C, Physics.ReadBodies(Scene, Handles, States) == E::Completed);
	MAHO_TEST_CHECK(C, States[0].Position.X == First.Position.X && States[1].LinearVelocity.X == 4
		&& States[1].Position.X == .0625f && std::abs(States[2].Rotation.Y) == 1
		&& States[3].LinearVelocity.Y == 0 && States[3].Position.Y == 0);

	std::array<long long, 101> Samples{};
	std::uint64_t Number = 1;
	auto Push = [&]
	{
		First.Position.X += .0625f;
		return Physics.Step(Scene, ++Number, {}, std::array{ First });
	};
	for (unsigned I = 0; I < 16; ++I) { MAHO_TEST_REQUIRE(C, Push()); }
	const auto Begin = Physics.Stats();
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t I = 0; I < Samples.size(); ++I)
	{
		const auto At = Clock::now();
		const auto Result = Push();
		Samples[I] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - At).count();
		MAHO_TEST_REQUIRE(C, Result && Result.Changed.size() >= 2 && Result.Contacts.empty());
		const auto& Body = Result.Changed[1];
		MAHO_TEST_REQUIRE(C, Body.Handle == Cargo && Body.Position.X == static_cast<float>(Number) * .0625f && Body.LinearVelocity.X == 4);
		Trace.Cargo[I] = Body.Position.X;
	}
	const auto After = FMemory::CaptureSnapshot();
	const auto End = Physics.Stats();
	std::sort(Samples.begin(), Samples.end());
	C.Report(std::format("workers={} kinematic+contact steps={} p50Ns={} p99Ns={} maxNs={} sdkAllocs={} sdkPeak={} hostIncludingSdk={}",
		Pool.GetWorkerCount(), Samples.size(), Samples[50], Samples[99], Samples.back(), End.Allocations - Begin.Allocations,
		End.PeakBytes, After.TotalAllocCount - Before.TotalAllocCount));
	const auto Stop = Physics.Step(Scene, ++Number);
	MAHO_TEST_REQUIRE(C, Stop && Physics.ReadBodies(Scene, Handles, States) == E::Completed);
	const auto Held = std::ranges::find(Stop.Changed, Pusher, &FRigidState::Handle);
	MAHO_TEST_CHECK(C, Held != Stop.Changed.end() && Held->Position.X == First.Position.X && Held->LinearVelocity.X == 0);
	MAHO_TEST_CHECK(C, States[0].Position.X == First.Position.X && States[0].LinearVelocity.X == 0
		&& States[1].LinearVelocity.X == 4 && States[2].AngularVelocity.LengthSq() == 0);
	MAHO_TEST_REQUIRE(C, Physics.DestroyScene(Scene) == E::Completed);
}

void Recycle(FContext& C, IPhysics& Physics, FWorkerPool& Pool)
{
	FPhysicsSceneHandle Scene;
	FRigidRemoval Removed;
	FRigidState Sensor, Body, Added;
	auto Gate = Box(2, B::Static);
	Gate.Sensor = true;
	auto Invalid = Ball(1);
	Invalid.Sensor = true;
	MAHO_TEST_REQUIRE(C, Physics.CreateScene(Pool, { Dt, {}, 0, 1, 2 }, {}, Scene, {}) == E::Completed);
	MAHO_TEST_CHECK(C, Physics.AddBody(Scene, Invalid, Added) == E::InvalidInput && !Added.Id.IsValid());
	Invalid = Box(1, B::Kinematic);
	Invalid.LinearVelocity.X = 1;
	MAHO_TEST_CHECK(C, Physics.AddBody(Scene, Invalid, Added) == E::InvalidInput && !Added.Id.IsValid());
	MAHO_TEST_REQUIRE(C, Physics.AddBody(Scene, Gate, Sensor) == E::Completed
		&& Physics.AddBody(Scene, Gate, Added) == E::InvalidInput
		&& Physics.AddBody(Scene, Ball(1), Body) == E::Completed
		&& Physics.AddBody(Scene, Ball(3), Added) == E::Capacity && !Added.Id.IsValid());
	for (std::uint64_t N = 1; N <= 16; ++N)
	{
		const auto R = Physics.Step(Scene, N);
		MAHO_TEST_REQUIRE(C, R && R.Contacts.size() == 1 && R.Contacts.front().Type == T::Enter
			&& !R.Contacts.front().SensorIsA && R.Contacts.front().BodyA == Body.Handle
			&& R.Contacts.front().BodyB == Sensor.Handle);
		MAHO_TEST_REQUIRE(C, Physics.RemoveBody(Scene, Body.Handle, Removed) == E::Completed
			&& Removed.Handle == Body.Handle && Removed.Id == Body.Id && Removed.CompletedStep == N
			&& Physics.RemoveBody(Scene, Body.Handle, Removed) == E::StaleHandle);
		MAHO_TEST_REQUIRE(C, Physics.AddBody(Scene, Ball(1), Added) == E::Completed && Added.Handle.Slot == Body.Handle.Slot
			&& Added.Handle.Generation == Body.Handle.Generation + 1 && Physics.Stats().Bodies == 2);
		MAHO_TEST_CHECK(C, Physics.Step(Scene, N + 1, std::array{ FRigidImpulse{ Body.Handle, {} } }).Status == E::StaleHandle);
		Body = Added;
	}
	MAHO_TEST_REQUIRE(C, Physics.RemoveBody(Scene, Sensor.Handle, Removed) == E::Completed
		&& Physics.AddBody(Scene, Box(2, B::Static, -.75f), Sensor) == E::Completed);
	const auto Solid = Physics.Step(Scene, 17);
	MAHO_TEST_REQUIRE(C, Solid && Solid.Contacts.size() == 1 && Solid.Contacts.front().Type == T::Found
		&& Physics.RemoveBody(Scene, Sensor.Handle, Removed) == E::Completed);
	const auto Clear = Physics.Step(Scene, 18);
	MAHO_TEST_CHECK(C, Clear && Clear.Contacts.empty() && Physics.DestroyScene(Scene) == E::Completed);
}

void Joints(FContext& C, IPhysics& Physics, FWorkerPool& Pool, FTrace& Trace)
{
	for (auto Type : { ERigidJointType::Prismatic, ERigidJointType::Revolute })
	{
		const bool Rail = Type == ERigidJointType::Prismatic;
		FPhysicsSceneHandle Scene;
		auto Descs = std::array{ Ball(1), Box(2, B::Static, 4) };
		Descs[0].LinearVelocity = { 2, 1, 0 };
		Descs[0].AngularVelocity = { 4, 2, 1 };
		std::array<FRigidState, 2> States{};
		MAHO_TEST_REQUIRE(C, Physics.CreateScene(Pool, { Dt, {}, 0, 2 }, Descs, Scene, States) == E::Completed);
		const auto A = States[0].Handle, Anchor = States[1].Handle;
		FRigidJointDesc Desc{ Type, A };
		if (Rail) { Desc.BodyB = Anchor; Desc.FrameB.Position.X = -4; }
		FRigidJointHandle Joint;
		auto Invalid = Desc;
		Invalid.BodyB = A;
		MAHO_TEST_CHECK(C, Physics.CreateJoint(Scene, Invalid, Joint) == E::InvalidInput && !Joint.IsValid());
		Invalid = Desc;
		++Invalid.BodyA.Generation;
		MAHO_TEST_CHECK(C, Physics.CreateJoint(Scene, Invalid, Joint) == E::StaleHandle);
		Invalid = Desc;
		Invalid.FrameA.Rotation.W = 0;
		MAHO_TEST_CHECK(C, Physics.CreateJoint(Scene, Invalid, Joint) == E::InvalidInput);
		FRigidRemoval Removed;
		MAHO_TEST_REQUIRE(C, Physics.CreateJoint(Scene, Desc, Joint) == E::Completed && Joint.IsValid()
			&& Physics.RemoveBody(Scene, A, Removed) == E::InvalidInput && !Removed.Id.IsValid());
		if (Rail) { MAHO_TEST_CHECK(C, Physics.RemoveBody(Scene, Anchor, Removed) == E::InvalidInput); }
		for (std::uint64_t N = 1; N <= 16; ++N) { MAHO_TEST_REQUIRE(C, Physics.Step(Scene, N)); }
		MAHO_TEST_REQUIRE(C, Physics.ReadBodies(Scene, std::array{ A, Anchor }, States) == E::Completed);
		const auto& Moving = States.front();
		C.Report(std::format("rail={} x={} y={} z={} rotation={},{},{},{}", Rail, Moving.Position.X, Moving.Position.Y,
			Moving.Position.Z, Moving.Rotation.X, Moving.Rotation.Y, Moving.Rotation.Z, Moving.Rotation.W));
		const auto Position = FVec3{ Rail ? .5f : 0.f, 0, 0 };
		MAHO_TEST_CHECK(C, (Moving.Position - Position).Length() < 1e-4f
			&& std::abs(Moving.Rotation.Y) < 1e-4f && std::abs(Moving.Rotation.Z) < 1e-4f
			&& (Rail ? std::abs(Moving.Rotation.X) < 1e-4f : std::abs(Moving.Rotation.X) > .4f));
		Trace.JointMotion[Rail ? 0 : 1] = { Moving.Position.X, Moving.Rotation.X, Moving.Rotation.W };
		const auto Old = Joint;
		MAHO_TEST_REQUIRE(C, Physics.DestroyJoint(Old) == E::Completed && Physics.CreateJoint(Scene, Desc, Joint) == E::Completed
			&& Old != Joint && Physics.DestroyJoint(Old) == E::StaleHandle);
		if (Rail)
		{
			MAHO_TEST_REQUIRE(C, Physics.DestroyJoint(Joint) == E::Completed
				&& Physics.RemoveBody(Scene, A, Removed) == E::Completed && Physics.DestroyScene(Scene) == E::Completed);
		}
		// Keep the live hinge and both actors to exercise unload ordering.
	}
}

struct FSink
{
	std::array<FRigidContactFact, 2> Facts{};
	std::size_t Count{};
	std::size_t Remaining() const { return Facts.size() - Count; }
	bool Append(FRigidContactFact Fact)
	{
		if (!Remaining()) { return false; }
		Facts[Count++] = Fact;
		return true;
	}
};

void Rebind(FContext& C, IPhysics& Physics, FWorkerPool& Pool)
{
	auto Descs = std::array{ Box(1, B::Static), Box(2, B::Kinematic), Box(3, B::Kinematic) };
	Descs[0].Sensor = Descs[2].Sensor = true;
	FPhysicsSceneHandle Scene;
	std::array<FRigidState, 3> Initial{};
	MAHO_TEST_REQUIRE(C, Physics.CreateScene(Pool, { Dt, {}, 0, 2, 4 }, Descs, Scene, Initial) == E::Completed);
	auto* Registry = GetECSService()->CreateRegistry("RigidRebind");
	MAHO_TEST_REQUIRE(C, Registry);
	{
		FProxyLibrary Library({ 3, 2 });
		FSceneEntities3d Rows(*Registry, Library);
		std::array<FRigidBinding, 4> Bindings{};
		FRigidBodyWorld Writer(*Registry, Rows, Scene, Bindings);
		auto Bind = [&](std::size_t Index, std::uint64_t Lifetime)
		{
			const auto& State = Initial[Index];
			if (!Rows.Apply(std::array{ FSceneSpawn3d{ State.Id } }, {}, {}, {})) { return false; }
			const auto Entity = Rows.Find(State.Id);
			Bindings[State.Handle.Slot] = { State.Id, Lifetime, Entity, Descs[Index].Sensor };
			return Registry->AddComponent(Entity, FVelocityComponent{})
				&& Registry->AddComponent(Entity, FRigidBodyComponent{ State.Handle, State.Rotation, 0, State.Sleeping });
		};
		MAHO_TEST_REQUIRE(C, Bind(0, 1) && Bind(1, 2) && Bind(2, 3));
		FRigidRemoval Removed;
		for (std::uint64_t N = 1; N <= 2; ++N)
		{
			Registry->BeginFrame(N);
			const auto R = Physics.Step(Scene, N);
			MAHO_TEST_REQUIRE(C, R && R.Contacts.size() == 2);
			FSink Sink;
			auto Bad = std::array{ R.Contacts.front(), R.Contacts.back() };
			auto Candidate = R;
			Candidate.Contacts = Bad;
			Bad[1].SensorIsA = true;
			MAHO_TEST_REQUIRE(C, !Writer.Write(Candidate, Sink) && !Sink.Count);
			if (N == 2)
			{
				Bad[1] = R.Contacts.back();
				Bad[1].BodyA = Removed.Handle;
				MAHO_TEST_REQUIRE(C, !Writer.Write(Candidate, Sink) && !Sink.Count);
			}
			MAHO_TEST_REQUIRE(C, Writer.Write(R, Sink) && Sink.Count == 2);
			const auto& Left = Sink.Facts.front();
			const auto& Right = Sink.Facts.back();
			MAHO_TEST_CHECK(C, Left.Type == T::Enter && Right.Type == T::Enter && Left.SensorIsA && !Right.SensorIsA
				&& Left.LifetimeB == 2 * N && Right.LifetimeA == 2 * N && Left.LifetimeA == 1 && Right.LifetimeB == 3);
			if (N == 2) { break; }
			const auto Old = Bindings[1];
			MAHO_TEST_REQUIRE(C, Physics.RemoveBody(Scene, Initial[1].Handle, Removed) == E::Completed
				&& Removed.Id == Old.Id && Removed.CompletedStep == N
				&& Rows.Apply({}, std::array{ FSceneEdit3d{ Old.Entity } }, {}, {}));
			Bindings[1] = {};
			MAHO_TEST_REQUIRE(C, Physics.AddBody(Scene, Descs[1], Initial[1]) == E::Completed && Bind(1, 4)
				&& Bindings[1].Entity != Old.Entity && Initial[1].Handle.Generation != Removed.Handle.Generation);
		}
	}
	MAHO_TEST_REQUIRE(C, GetECSService()->DestroyRegistry(Registry) && Physics.DestroyScene(Scene) == E::Completed);
}

void Run(FContext& C, std::uint32_t Workers, FTrace& Trace)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS", "PhysicsPhysX" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Physics = GetService<IPhysics>();
	auto& Pool = *Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(C, Physics && Pool.GetWorkerCount() == Workers);
	Transit(C, *Physics, Pool, Trace);
	if (!C.IsAborted()) { Drive(C, *Physics, Pool, Trace); }
	if (!C.IsAborted()) { Recycle(C, *Physics, Pool); }
	if (!C.IsAborted()) { Rebind(C, *Physics, Pool); }
	if (!C.IsAborted()) { Joints(C, *Physics, Pool, Trace); }
	if (C.IsAborted()) { return; }
	const auto Stats = Physics->Stats();
	MAHO_TEST_CHECK(C, Stats.Scenes == 1 && Stats.Bodies == 2 && !Stats.Errors && !Stats.Warnings);
	Runtime.Shutdown();
	MAHO_TEST_CHECK(C, !GetService<IPhysics>());
}

void RigidMechanisms(FContext& C)
{
	FTrace One{}, Four{};
	Run(C, 1, One);
	if (!C.IsAborted()) { Run(C, 4, Four); }
	if (!C.IsAborted()) { MAHO_TEST_CHECK(C, One == Four); }
}
} // namespace

MAHO_TEST_CASE("Simulation.RigidMechanisms", RigidMechanisms)
