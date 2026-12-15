/// @file CPU rigid bodies, host workers, ordered contacts and lifetime fences.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Physics/IPhysics.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <thread>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using E = EPhysicsStatus;
constexpr float Dt = 1.f / 64;
constexpr FPhysicsSceneConfig Falling{ Dt, { 0, -8, 0 }, 0, 16 };

FRigidBodyDesc Ball(std::uint64_t Id, FVec3 P, float Mass = 1)
{
	FRigidBodyDesc D;
	D.Id = { 1, Id };
	D.BodyType = ERigidBodyType::Dynamic;
	D.ShapeType = ERigidShapeType::Sphere;
	D.Position = P;
	D.Radius = 0.5f;
	D.Mass = Mass;
	return D;
}

FRigidBodyDesc Box(std::uint64_t Id, FVec3 P, FVec3 Half, float Mass = 0)
{
	FRigidBodyDesc D;
	D.Id = { 1, Id };
	D.BodyType = Mass ? ERigidBodyType::Dynamic : ERigidBodyType::Static;
	D.Position = P;
	D.HalfExtents = Half;
	D.Mass = Mass;
	D.StaticFriction = D.DynamicFriction = 1;
	return D;
}

void CheckInputs(FContext& C, IPhysics& Service, FWorkerPool& Pool)
{
	auto Bodies = std::array{ Ball(1, {}), Ball(2, { 8, 0, 0 }, 2), Box(3, { 16, 0, 0 }, { 1, 1, 1 }) };
	FPhysicsSceneHandle Scene;
	std::array<FRigidState, 3> Initial{};
	const FPhysicsSceneConfig Config{ Dt, {}, 5, 4 };
	auto Bad = Bodies;
	Bad[2].Id = Bad[1].Id;
	MAHO_TEST_CHECK(C, Service.CreateScene(Pool, Config, Bad, Scene, Initial) == E::InvalidInput
		&& !Scene.IsValid() && !Initial[0].Handle.IsValid());
	Bad = Bodies;
	Bad[1].Mass = 0;
	MAHO_TEST_CHECK(C, Service.CreateScene(Pool, Config, Bad, Scene, Initial) == E::InvalidInput);
	Bad = Bodies;
	Bad[1].Radius = 1e-30f;
	MAHO_TEST_CHECK(C, Service.CreateScene(Pool, Config, Bad, Scene, Initial) == E::InvalidInput);
	Bad[1] = Box(2, {}, { 1e18f, 1e18f, 1e18f }, 1e6f);
	MAHO_TEST_CHECK(C, Service.CreateScene(Pool, Config, Bad, Scene, Initial) == E::InvalidInput);
	Bad = Bodies;
	Bad[1].Rotation.W = 2;
	MAHO_TEST_CHECK(C, Service.CreateScene(Pool, Config, Bad, Scene, Initial) == E::InvalidInput);
	MAHO_TEST_REQUIRE(C, Service.CreateScene(Pool, Config, Bodies, Scene, Initial) == E::Completed && Scene.IsValid());
	const auto A = Initial[0].Handle, B = Initial[1].Handle, Fixed = Initial[2].Handle;
	const auto J = FVec3{ 4, 0, 0 };
	const std::array Commands{ FRigidImpulse{ A, J }, FRigidImpulse{ B, J } };
	auto Stale = B;
	++Stale.Generation;
	MAHO_TEST_CHECK(C, Service.Step(Scene, 5).Status == E::WrongStep && Service.Step(Scene, 7).Status == E::WrongStep);
	const auto Reject = [&](FRigidImpulse Tail, E Expected)
	{
		MAHO_TEST_CHECK(C, Service.Step(Scene, 6, std::array{ Commands.front(), Tail }).Status == Expected);
	};
	Reject({ Stale, J }, E::StaleHandle);
	Reject({ Fixed, J }, E::InvalidInput);
	Reject({ A, J }, E::InvalidInput);
	Reject({ B, { 0, 0, std::numeric_limits<float>::infinity() } }, E::InvalidInput);

	E ThreadStatus{};
	std::thread Other([&] { ThreadStatus = Service.Step(Scene, 6).Status; });
	Other.join();
	MAHO_TEST_CHECK(C, ThreadStatus == E::WrongThread);
	const auto R = Service.Step(Scene, 6, Commands);
	MAHO_TEST_REQUIRE(C, R && R.Changed.size() == 2 && R.Contacts.empty() && R.Scene == Scene && R.Step == 6
		&& R.Changed[0].Handle == A && R.Changed[1].Handle == B && Service.Step(Scene, 6, Commands).Status == E::WrongStep);
	std::array<FRigidState, 3> States{};
	MAHO_TEST_REQUIRE(C, Service.ReadBodies(Scene, std::array{ B, A, Stale }, States) == E::StaleHandle
		&& !States[0].Id.IsValid() && Service.ReadBodies(Scene, std::array{ B, A, Fixed }, States) == E::Completed);
	MAHO_TEST_CHECK(C, States[0].LinearVelocity.X == 2 && States[1].LinearVelocity.X == 4
		&& States[0].Position.X == 8 + 2 * Dt && States[1].Position.X == 4 * Dt && States[2].Position.X == 16);
	const auto Old = Scene;
	MAHO_TEST_REQUIRE(C, Service.DestroyScene(Scene) == E::Completed && Service.DestroyScene(Old) == E::StaleHandle
		&& Service.CreateScene(Pool, Config, Bodies, Scene, Initial) == E::Completed && Scene != Old);
	MAHO_TEST_CHECK(C, Service.Step(Scene, 6, Commands).Status == E::StaleHandle
		&& Service.Step(Old, 6).Status == E::StaleHandle && Service.DestroyScene(Scene) == E::Completed);
}

void CheckContact(FContext& C, IPhysics& Service, FWorkerPool& Pool)
{
	// Two isolated equal-mass pairs in a head-on elastic collision.
	std::array Bodies{ Ball(1, { -0.5f, 0, 0 }), Ball(2, { 0.5f, 0, 0 }),
		Ball(3, { -0.5f, 0, 5 }), Ball(4, { 0.5f, 0, 5 }) };
	for (auto& D : Bodies)
	{
		D.Restitution = 1;
		D.LinearVelocity.X = D.Position.X < 0 ? 2.f : -2.f;
	}
	std::array<FRigidState, 4> Initial{};
	FPhysicsSceneHandle Scene;
	for (auto Capacity : { 1u, 2u })
	{
		MAHO_TEST_REQUIRE(C, Service.CreateScene(Pool, { 1.f / 32, {}, 0, Capacity }, Bodies, Scene, Initial) == E::Completed);
		const auto R = Service.Step(Scene, 1);
		if (Capacity == 1)
		{
			MAHO_TEST_CHECK(C, R.Status == E::Halted && R.Contacts.empty() && R.Changed.empty()
				&& Service.Step(Scene, 1).Status == E::Halted && Service.Step(Scene, 2).Status == E::Halted
				&& Service.ReadBodies(Scene, {}, {}) == E::Halted);
		}
		else
		{
			MAHO_TEST_REQUIRE(C, R && R.Contacts.size() == 2 && R.Changed.size() == 4);
			for (std::size_t I = 0; I < 2; ++I)
			{
				const auto& Pair = R.Contacts[I];
				MAHO_TEST_CHECK(C, Pair.Step == 1 && Pair.Type == EContactType::Found
					&& Pair.A == Bodies[2 * I].Id && Pair.B == Bodies[2 * I + 1].Id
					&& Pair.BodyA == Initial[2 * I].Handle && Pair.BodyB == Initial[2 * I + 1].Handle
					&& R.Changed[2 * I].Position.X == -0.5625f && R.Changed[2 * I + 1].Position.X == 0.5625f
					&& std::abs(R.Changed[2 * I].LinearVelocity.X + 2) < 1e-4f
					&& std::abs(R.Changed[2 * I + 1].LinearVelocity.X - 2) < 1e-4f);
			}
			const auto Next = Service.Step(Scene, 2);
			MAHO_TEST_REQUIRE(C, Next && Next.Contacts.size() == 2 && Next.Changed.size() == 4
				&& Next.Contacts[0].Type == EContactType::Lost && Next.Contacts[1].Type == EContactType::Lost);
			for (std::size_t I = 0; I < 2; ++I)
			{
				const auto& Pair = Next.Contacts[I];
				MAHO_TEST_CHECK(C, Pair.Step == 2 && Pair.BodyA == Initial[2 * I].Handle && Pair.BodyB == Initial[2 * I + 1].Handle
					&& Next.Changed[2 * I].Position.X == -0.625f && Next.Changed[2 * I + 1].Position.X == 0.625f);
			}
		}
		MAHO_TEST_REQUIRE(C, Service.DestroyScene(Scene) == E::Completed);
	}
}

void CheckRest(FContext& C, IPhysics& Service, FWorkerPool& Pool)
{
	const auto Floor = Box(1, { 0, -1, 0 }, { 50, 1, 50 });
	auto Bodies = std::array{ Floor, Box(2, { 0, 1, 0 }, { 0.5f, 0.5f, 0.5f }, 1),
		Box(3, { 0, 2.5f, 0 }, { 0.5f, 0.5f, 0.5f }, 1), Ball(4, { 4, 3, 0 }),
		Box(5, { -8, 0.5f, 0 }, { 0.5f, 0.5f, 0.5f }, 1) };
	Bodies[4].LinearVelocity.X = 2;
	FPhysicsSceneHandle Scene;
	std::array<FRigidState, 5> States{};
	MAHO_TEST_REQUIRE(C, Service.CreateScene(Pool, Falling, Bodies, Scene, States) == E::Completed);
	const auto A = States[1].Handle, B = States[2].Handle, D = States[3].Handle, Slider = States[4].Handle;
	bool Slept{}, Supported{};
	for (std::uint64_t Step = 1; Step <= 512; ++Step)
	{
		const auto R = Service.Step(Scene, Step);
		MAHO_TEST_REQUIRE(C, R);
		for (const auto& State : R.Changed)
		{
			if (State.Handle == D && State.Sleeping) { Slept = true; }
		}
		for (const auto& Pair : R.Contacts)
		{
			if (Pair.BodyA == A && Pair.BodyB == B && Pair.Type == EContactType::Found) { Supported = true; }
		}
		if (Step == 8)
		{
			MAHO_TEST_REQUIRE(C, Service.ReadBodies(Scene, std::array{ D }, std::span{ States }.first(1)) == E::Completed);
			MAHO_TEST_CHECK(C, States[0].LinearVelocity.Y == -1 && States[0].Position.Y < 3 && States[0].Position.Y > 2.9f);
		}
	}
	std::array<FRigidState, 4> Rest{};
	MAHO_TEST_REQUIRE(C, Service.ReadBodies(Scene, std::array{ A, B, D, Slider }, Rest) == E::Completed);
	MAHO_TEST_CHECK(C, Slept && Supported && Rest[2].Sleeping && std::abs(Rest[2].Position.Y - 0.5f) < 0.01f
		&& std::abs(Rest[0].Position.Y - 0.5f) < 0.02f && std::abs(Rest[1].Position.Y - 1.5f) < 0.02f
		&& Rest[3].Position.X > -8 && Rest[3].Position.X < -7 && std::abs(Rest[3].LinearVelocity.X) < 0.01f);
	const auto Wake = Service.Step(Scene, 513, std::array{ FRigidImpulse{ D, { 0, 4, 0 } } });
	MAHO_TEST_REQUIRE(C, Wake && std::ranges::any_of(Wake.Changed, [&](const auto& Row)
	{
		return Row.Handle == D && !Row.Sleeping && Row.LinearVelocity.Y > 3;
	}));
	MAHO_TEST_CHECK(C, Service.DestroyScene(Scene) == E::Completed);
}

// Same logical bodies in both runs. Exclude transient scene handles from
// the comparison. Ordering is checked against identity on every active step.
struct FTrace
{
	std::array<FVec3d, 256> FallingPositions{}, RestPositions{};
	std::array<std::uint64_t, 256> FirstContact{}, FirstSleep{};
	FVec3d WakeVelocity{};
	bool operator==(const FTrace&) const = default;
};

void CheckBatch(FContext& C, IPhysics& Service, FWorkerPool& Pool, FTrace& Trace)
{
	using Clock = std::chrono::steady_clock;
	constexpr std::size_t N = 256;
	std::array<FRigidBodyDesc, N + 1> Bodies{};
	std::array<FRigidState, N + 1> Initial{};
	std::array<FRigidBodyHandle, N> Handles{};
	Bodies[0] = Box(1, { 0, -1, 0 }, { 50, 1, 50 });
	for (std::size_t I = 0; I < N; ++I)
	{
		Bodies[I + 1] = Ball(I + 2, { static_cast<float>(I % 16) * 2, 32, static_cast<float>(I / 16) * 2 });
	}
	FPhysicsSceneHandle Scene;
	auto Config = Falling;
	Config.MaxContacts = N;
	MAHO_TEST_REQUIRE(C, Service.CreateScene(Pool, Config, Bodies, Scene, Initial) == E::Completed);
	for (std::size_t I = 0; I < N; ++I) { Handles[I] = Initial[I + 1].Handle; }

	std::uint64_t Number = 0;
	for (; Number < 32; ) { MAHO_TEST_REQUIRE(C, Service.Step(Scene, ++Number)); }
	const auto Measure = [&](bool Sleeping)
	{
		std::array<long long, 101> Samples{};
		const auto Before = FMemory::CaptureSnapshot();
		const auto Begin = Service.Stats();
		bool Good = true;
		for (auto& Ns : Samples)
		{
			const auto At = Clock::now();
			const auto R = Service.Step(Scene, ++Number);
			Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - At).count();
			if (!R || R.Changed.size() != (Sleeping ? 0 : N) || !R.Contacts.empty()) { return false; }
			for (std::size_t I = 0; I < R.Changed.size(); ++I)
			{
				const auto& Row = R.Changed[I];
				Good &= Row.Handle == Handles[I] && !Row.Sleeping && Row.LinearVelocity.Y == -8 * Dt * static_cast<float>(Number);
				Trace.FallingPositions[I] = FVec3d::FromFloat(Row.Position);
			}
		}
		const auto End = Service.Stats();
		const auto After = FMemory::CaptureSnapshot();
		std::sort(Samples.begin(), Samples.end());
		C.Report(std::format("workers={} dynamic={} asleep={} ns p50={} p99={} max={} jobs={} sdk_allocs={} sdk_peak={} host_including_sdk_allocs={}",
			Pool.GetWorkerCount(), N, Sleeping, Samples[50], Samples[99], Samples.back(), End.Tasks - Begin.Tasks,
			End.Allocations - Begin.Allocations, End.PeakBytes, After.TotalAllocCount - Before.TotalAllocCount));
		return Good;
	};
	MAHO_TEST_REQUIRE(C, Measure(false));
	while (Number < 512)
	{
		const auto R = Service.Step(Scene, ++Number);
		MAHO_TEST_REQUIRE(C, R);
		for (const auto& Pair : R.Contacts)
		{
			MAHO_TEST_REQUIRE(C, Pair.BodyA == Initial.front().Handle && Pair.BodyB.Slot >= 1 && Pair.BodyB.Slot <= N);
			auto& First = Trace.FirstContact[Pair.BodyB.Slot - 1];
			if (Pair.Type == EContactType::Found && !First) { First = Number; }
		}
		for (const auto& Row : R.Changed)
		{
			MAHO_TEST_REQUIRE(C, Row.Handle.Slot >= 1 && Row.Handle.Slot <= N);
			auto& First = Trace.FirstSleep[Row.Handle.Slot - 1];
			if (Row.Sleeping && !First) { First = Number; }
		}
	}
	MAHO_TEST_REQUIRE(C, Measure(true) && Service.ReadBodies(Scene, Handles, std::span{ Initial }.subspan(1)) == E::Completed);
	for (std::size_t I = 0; I < N; ++I)
	{
		const auto& Row = Initial[I + 1];
		Trace.RestPositions[I] = FVec3d::FromFloat(Row.Position);
		MAHO_TEST_REQUIRE(C, Row.Sleeping && Row.Handle == Handles[I] && std::abs(Row.Position.Y - 0.5f) < 0.01f
			&& Trace.FirstContact[I] && Trace.FirstSleep[I] > Trace.FirstContact[I]);
	}
	const auto Wake = Service.Step(Scene, ++Number, std::array{ FRigidImpulse{ Handles.back(), { 0, 4, 0 } } });
	MAHO_TEST_REQUIRE(C, Wake && Wake.Changed.size() == 1 && Wake.Changed[0].Handle == Handles.back()
		&& !Wake.Changed[0].Sleeping && Wake.Changed[0].LinearVelocity.Y > 3);
	Trace.WakeVelocity = FVec3d::FromFloat(Wake.Changed[0].LinearVelocity);
	MAHO_TEST_CHECK(C, Service.DestroyScene(Scene) == E::Completed);
}

void Exercise(FContext& C, std::uint32_t Workers, FPhysicsSceneHandle& Last, FTrace& Trace)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "PhysicsPhysX" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Service = GetService<IPhysics>();
	auto& Pool = *Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(C, Service && Pool.GetWorkerCount() == Workers);
	CheckInputs(C, *Service, Pool);
	if (!C.IsAborted()) { CheckContact(C, *Service, Pool); }
	if (!C.IsAborted()) { CheckRest(C, *Service, Pool); }
	if (!C.IsAborted()) { CheckBatch(C, *Service, Pool, Trace); }
	if (C.IsAborted()) { return; }
	MAHO_TEST_REQUIRE(C, !Service->Stats().Scenes && !Service->Stats().Bodies);

	using Clock = std::chrono::steady_clock;
	FPhysicsSceneHandle Scene;
	std::array<FRigidState, 1> Initial{};
	MAHO_TEST_REQUIRE(C, Service->CreateScene(Pool, Falling, std::array{ Ball(1, {}) }, Scene, Initial) == E::Completed
		&& Scene != Last && Service->Step(Last, 1).Status == E::StaleHandle && Service->Step(Scene, 1));
	Last = Scene;
	std::array<long long, 201> Samples{};
	const auto Before = FMemory::CaptureSnapshot();
	const auto Begin = Service->Stats();
	std::uint64_t Step = 1;
	bool Good = true;
	for (auto& Ns : Samples)
	{
		const auto At = Clock::now();
		const auto R = Service->Step(Scene, ++Step);
		Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - At).count();
		Good &= R && R.Changed.size() == 1 && R.Changed[0].LinearVelocity.Y == -8 * Dt * static_cast<float>(Step);
	}
	const auto End = Service->Stats();
	const auto After = FMemory::CaptureSnapshot();
	std::sort(Samples.begin(), Samples.end());
	MAHO_TEST_CHECK(C, Good && End.Tasks > Begin.Tasks && !End.Errors && !End.Warnings && End.Scenes == 1 && End.Bodies == 1);
	C.Report(std::format("workers={} ns p50={} p99={} max={} jobs={} sdk_allocs={} sdk_peak={} host_including_sdk_allocs={}",
		Workers, Samples[100], Samples[198], Samples.back(), End.Tasks - Begin.Tasks,
		End.Allocations - Begin.Allocations, End.PeakBytes, After.TotalAllocCount - Before.TotalAllocCount));
	// Deliberately leave the scene live to exercise shutdown after the last task.
	Runtime.Shutdown();
	MAHO_TEST_CHECK(C, !GetService<IPhysics>());
}

void RigidBackend(FContext& C)
{
	FPhysicsSceneHandle Last;
	FTrace A{}, B{};
	Exercise(C, 1, Last, A);
	if (!C.IsAborted()) { Exercise(C, 4, Last, B); }
	if (!C.IsAborted()) { MAHO_TEST_CHECK(C, A == B); }
}
} // namespace

MAHO_TEST_CASE("Simulation.RigidBackend", RigidBackend)
