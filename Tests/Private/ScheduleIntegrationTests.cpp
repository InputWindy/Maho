/// @file End-to-end CPU replay and failure boundaries for scheduled scene publication.
#include "TestFramework.h"

#include <GameWorld/ScheduledSceneStep3d.h>
#include <GameWorld/SceneDomains3d.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <format>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EScheduledSceneType;
using S = ESceneStepType;
using P = EPreparationType;
constexpr double KDelta = 1.0 / 60;
constexpr FEntityGuid KWorld{ 83, 1 }, KMarker{ 84, 1 };
constexpr FVec3d KMountain{ 10000, 0, 0 };
constexpr std::uint32_t KRows = 257;
constexpr std::uint64_t KSteps = 16;

bool Current(const FPreparationTicket& T) { return T.Revision == 1; }

void CheckFailures(FContext& C, FTaskSystem& Tasks)
{
	const auto Host = Tasks.Advance(1);
	FSceneStep3d Scene(nullptr, Tasks, KDelta);
	FSimulationSchedule Schedule(2, 4, 2, 0, 1);
	FPreparationQueue Q(2, 2);
	FScheduledSceneStep3d Driver(Scene, Schedule, Q);
	const auto A = Schedule.Register({ 1, 1 }, { 1 });
	const auto B = Schedule.Register({ 1, 2 }, { 1 });
	const auto Event = Schedule.QueueEvent(A, 1, 1, 3);
	FPreparationTicket Ticket;
	MAHO_TEST_REQUIRE(C, Event.IsValid() && B.IsValid() && Q.Enqueue({ 1, 2, 1, 1 }, Ticket) == P::Accepted);
	const auto Throw = [](const auto&) -> bool { throw std::runtime_error("input unavailable"); };
	const auto Write = [](auto, auto) { return true; };
	const auto Deliver = [](auto) { return true; };
	MAHO_TEST_REQUIRE(C, Driver.Advance(Host, 1, Current, Write, Deliver).Status == E::NoStep && Scene.RequestSteps());
	MAHO_TEST_CHECK(C, Driver.Advance(Host, 2, Current, Write, Deliver).Status == E::WrongStep);
	MAHO_TEST_CHECK(C, Driver.Advance(Host, 1, Throw, Write, Deliver).Status == E::PreparationRejected);
	MAHO_TEST_CHECK(C, Driver.Advance(Host, 1, Current, Write, Deliver).Preparation == P::Stale);
	MAHO_TEST_REQUIRE(C, Q.Reopen(1) && Q.Cancel(Ticket));
	MAHO_TEST_REQUIRE(C, Driver.Advance(Host, 1, Current, Write, Deliver).Status == E::ScheduleRejected
		&& !Schedule.IsPrepared() && Schedule.Stats().PendingEvents == 1 && Schedule.Sleep(B));
	MAHO_TEST_CHECK(C, Driver.Advance({}, 1, Current, Write, Deliver).Scene.Status == S::WrongFrame);
	FSceneInput3d Bad;
	Bad.NewOrigin = FVec3d{};
	const auto Refused = Driver.Advance(Host, 1, Current, Write, Deliver, Bad);
	MAHO_TEST_REQUIRE(C, Refused.Status == E::SceneRejected && Refused.Scene.Status == S::InvalidScene
		&& !Schedule.IsPrepared() && Schedule.CompletedStep() == 0 && Scene.Clock().PendingSteps() == 1);
	std::uint32_t Writes{};
	const auto Writer = [&](auto, auto) -> bool { ++Writes; throw std::runtime_error("writer"); };
	const auto Failed = Driver.Advance(Host, 1, Current, Writer, Deliver);
	MAHO_TEST_CHECK(C, Failed.Status == E::Halted && Failed.Scene.Status == S::WriterFailed && Scene.IsHalted()
		&& Driver.Advance(Host, 1, Current, Writer, Deliver).Status == E::Halted && Writes == 1
		&& Driver.RetryPublication(1).Status == E::Halted && Schedule.Stats().PendingEvents == 1
		&& Schedule.CompletedStep() == 0 && Scene.Clock().PendingSteps() == 1);
}

// An identical underlying diagnostic on opposite sides of structural acceptance.
void CheckRegistry(FContext& C, IGameWorld& World, FTaskSystem& Tasks)
{
	auto* Other = GetECSService()->CreateRegistry("ScheduleFailure");
	MAHO_TEST_REQUIRE(C, Other);
	{
		FSceneStep3d Scene(&World, Tasks, KDelta);
		FSimulationSchedule Schedule(1, 1);
		FPreparationQueue Queue(1, 1);
		FScheduledSceneStep3d Driver(Scene, Schedule, Queue);
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		std::uint32_t Calls{};
		const auto Advance = [&]
		{
			return Driver.Advance(Host, 1, Current, [&](auto, auto)
			{
				++Calls;
				return true;
			}, [&](auto) { return World.SetActiveRegistry(Other); });
		};
		MAHO_TEST_REQUIRE(C, Scene.RequestSteps() && World.SetActiveRegistry(Other));
		const auto Before = Advance();
		MAHO_TEST_REQUIRE(C, Before.Status == E::SceneRejected && Before.Scene.Status == S::WrongRegistry
			&& !Calls && !Schedule.IsPrepared() && World.SetActiveRegistry(nullptr));
		const auto After = Advance();
		MAHO_TEST_REQUIRE(C, After.Status == E::Halted && After.Scene.Status == S::WrongRegistry && Calls == 1
			&& World.SetActiveRegistry(nullptr) && Advance().Status == E::Halted && !Schedule.CompletedStep());
	}
	MAHO_TEST_REQUIRE(C, GetECSService()->DestroyRegistry(Other));
}

struct FMotion
{
	std::uint64_t Last{}, Distance{}, Speed{};
	bool operator==(const FMotion&) const = default;
};

using FBodies = std::array<FMotion, 2>;
struct FSignal
{
	std::uint64_t Step, Order, Group, Speed;
	bool operator==(const FSignal&) const = default;
};

constexpr std::array Signals{
	FSignal{ 3, 10, 1, 3 }, FSignal{ 3, 20, 0, 5 }, FSignal{ 3, 30, 0, 7 }, FSignal{ 3, 40, 0, 7 },
	FSignal{ 7, 50, 0, 2 }, FSignal{ 8, 60, 1, 4 }
};

struct FSample
{
	FBodies Bodies{};
	std::uint64_t Proxies{}, EventCount{};
	bool operator==(const FSample&) const = default;
};

struct FReplay
{
	std::array<FSample, KSteps> Steps{};
	std::vector<FSignal> Events;
	bool operator==(const FReplay&) const = default;

	std::uint64_t Checksum() const
	{
		std::uint64_t Value{};
		const auto Feed = [&](std::uint64_t V) { Value = FEntityGuid{ Value, V }.Hash(); };
		for (const auto& Step : Steps)
		{
			for (const auto& B : Step.Bodies) { Feed(B.Last); Feed(B.Distance); Feed(B.Speed); }
			Feed(Step.Proxies);
			Feed(Step.EventCount);
		}
		for (const auto& Event : Events)
		{
			Feed(Event.Step); Feed(Event.Order); Feed(Event.Group); Feed(Event.Speed);
		}
		return Value;
	}
};

// Read the post-event ECS state on the real world graph. Each task owns
// one output and has a separate ECS input. Scene publication joins both.
struct FObserver final : IGameWorldSystem
{
	std::array<FEntity, 2> Members{};
	FBodies Seen{};
	std::array<std::uint32_t, 2> Visits{};

	std::string_view GetName() const noexcept override { return "ScheduleObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		for (std::size_t I = 0; I < Members.size(); ++I)
		{
			const auto* Source = std::as_const(World).GetComponent<FMotion>(Members[I]);
			if (!Source) { throw std::runtime_error("missing motion"); }
			(void)Tasks.AddTask("ObserveMotion", [&](FTaskBuilder& Builder)
			{
				const auto Read = Builder.Read(*Source);
				const auto Out = Builder.Write(Seen[I]);
				const auto Count = Builder.Write(Visits[I]);
				return [=] { *Out = *Read; ++*Count; };
			});
		}
	}
};

void Replay(FContext& C, FReplay& Out, bool Reverse, std::uint32_t Workers, std::uint32_t Budget)
{
	FObserver Observer;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = Workers;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto& Tasks = *Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(C, World && Runtime.GetWorkerPool()->GetWorkerCount() == Workers && World->RegisterSystem(&Observer));
	CheckFailures(C, Tasks);
	if (!C.IsAborted()) { CheckRegistry(C, *World, Tasks); }
	if (C.IsAborted()) { return; }

	FSceneStep3d Scene(World, Tasks, KDelta);
	FSimulationSchedule Schedule(2, 16, 8);
	FPreparationQueue Queue(4, 4);
	FScheduledSceneStep3d Driver(Scene, Schedule, Queue);
	MAHO_TEST_REQUIRE(C, World->GetRegistry()->ConfigureChanges(4096) && Scene.EnableScene(KWorld, nullptr, { KMountain }));
	auto& Dynamic = *Scene.GetScene();
	auto& Library = Dynamic.Library();
	const auto Shape = Library.AddBox({ -0.5, -0.5, -0.5 }, { 0.5, 0.5, 0.5 });
	const auto Set = Library.AddSet(std::array{ FProxyBinding{ Shape } });
	MAHO_TEST_REQUIRE(C, Shape.IsValid() && Set.IsValid());
	FSceneDomains3d Domains(KWorld);
	FSceneDomainHandle3d Domain;
	FSceneSpawn3d Marker;
	Marker.Id = KMarker;
	Marker.Position = { 9992, 0, 0 };
	Marker.Collision = FCollisionProxy{ Set };
	std::vector<FSceneSpawn3d> Rows(KRows);
	std::array<FPreparationTicket, 2> Tickets{};
	std::array<FScheduleHandle, 2> Handles{};
	FBodies Expected{ FMotion{ 0, 0, 1 }, FMotion{ 0, 0, 2 } };
	for (std::uint32_t I = 0; I < 2; ++I)
	{
		const auto Index = Reverse ? 1 - I : I;
		Observer.Members[Index] = World->CreateEntity(Expected[Index]);
		Handles[Index] = Schedule.Register({ 1, Index }, { Index ? 8u : 4u, false },
			Index ? FAdvancePolicy{ EAdvanceType::Bounded, 3 } : FAdvancePolicy{ EAdvanceType::Fixed });
		const auto Units = Index ? KRows - KRows / 2 : KRows / 2;
		MAHO_TEST_REQUIRE(C, Handles[Index].IsValid() && Observer.Members[Index].IsValid()
			&& Queue.Enqueue({ Index + 1, 1, 3, Units, Index }, Tickets[Index]) == P::Accepted);
	}
	for (std::size_t I = 0; I < Signals.size(); ++I)
	{
		const auto& Signal = Signals[Reverse ? Signals.size() - I - 1 : I];
		MAHO_TEST_REQUIRE(C, Schedule.QueueEvent(Handles[Signal.Group], Signal.Step, Signal.Order, Signal.Speed).IsValid());
	}

	std::uint64_t Writes{}, Deliveries{}, Waits{}, UnitsPrepared{}, Repairs{}, HostFrame = Tasks.Frame();
	const auto Prepare = [&](const auto& Ticket, auto Begin, auto Count)
	{
		const auto Offset = Ticket.Id == 1 ? 0u : KRows / 2;
		for (auto I = Offset + Begin; I < Offset + Begin + Count; ++I)
		{
			auto& Row = Rows[I];
			if (Row.Id.IsValid()) { return false; }
			Row.Id = { 85, I + 1 };
			Row.Position = { 10000.0 + I * 4, 0, 0 };
			Row.Collision = FCollisionProxy{ Set };
			++UnitsPrepared;
		}
		return true;
	};
	MAHO_TEST_REQUIRE(C, Scene.RequestSteps(KSteps));
	for (std::uint64_t Step = 1; Step <= KSteps; ++Step)
	{
		auto Host = Tasks.Advance(++HostFrame);
		if (Step == 6) { MAHO_TEST_REQUIRE(C, Schedule.Wake(Handles[1])); }
		const auto EmptyWrite = [](auto, auto) { return true; };
		const auto EmptyDeliver = [](auto) { return true; };
		FPreparationTicket Late;
		const FPreparationWork LateWork{ 99, 1, Step, 1 };
		const bool Corrupt = Reverse && (Step == 1 || Step == 3);
		const auto Write = [&](std::span<const FScheduleDue> Due, std::span<const FPreparationTicket> Group)
		{
			++Writes;
			MAHO_TEST_CHECK(C, Driver.Advance(Host, Step, Current, EmptyWrite, EmptyDeliver).Status == E::Busy
				&& Driver.RetryPublication(Step).Status == E::Busy && Queue.Enqueue(LateWork, Late) == P::Busy);
			if (Step == 3)
			{
				if (!std::equal(Group.begin(), Group.end(), Tickets.begin(), Tickets.end())
					|| !Dynamic.Entities().Find(Rows.back().Id).IsValid()) { return false; }
			}
			else if (!Group.empty()) { return false; }
			std::uint64_t Previous{};
			for (const auto& D : Due)
			{
				if (D.Key.Group >= Handles.size() || D.Handle != Handles[D.Key.Group] || D.TargetStep != Step
					|| D.Key.Group < Previous) { return false; }
				Previous = D.Key.Group + 1;
				auto* Body = World->GetComponent<FMotion>(Observer.Members[D.Key.Group]);
				if (!Body || Body->Last != D.LastStep) { return false; }
				if (!D.ForEachInterval([&](auto Start, auto End)
				{
					if (Body->Last != Start) { return false; }
					Body->Distance += Body->Speed * (End - Start);
					Body->Last = End;
					return true;
				})) { return false; }
			}
			if (Corrupt)
			{
				auto* Proxy = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KMarker));
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Deliver = [&](std::span<const FScheduleEvent> Events)
		{
			++Deliveries;
			for (const auto& Event : Events)
			{
				const auto I = Event.Handle == Handles[0] ? 0u : 1u;
				auto* Body = World->GetComponent<FMotion>(Observer.Members[I]);
				if (!Body || Body->Last != Step || Handles[I] != Event.Handle) { return false; }
				Body->Speed = Event.Payload;
				Out.Events.push_back({ Event.Step, Event.Order, I, Event.Payload });
			}
			return true;
		};
		FSceneInput3d Input;
		FSceneEdit3d Edit;
		if (Step == 1)
		{
			Input.Local = { &Marker, 1 };
			MAHO_TEST_REQUIRE(C, Queue.Check(3, Current) == P::Pending);
			const auto Early = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
			MAHO_TEST_REQUIRE(C, Early.Status == E::PreparationRejected && Early.Preparation == P::Frozen
				&& Queue.Reopen(3) && !Writes && !Schedule.IsPrepared());
			const auto R = Queue.Pump({ 1, 1 }, Current, [&](auto& T, auto Begin, auto Count)
			{
				return Driver.Advance(Host, 1, Current, Write, Deliver, Input).Status == E::Busy && Prepare(T, Begin, Count);
			});
			MAHO_TEST_REQUIRE(C, R.Units == 1 && !Writes);
		}
		if (Step == 3)
		{
			Input.Local = Rows;
			while (UnitsPrepared < KRows)
			{
				const auto Waiting = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
				MAHO_TEST_REQUIRE(C, Waiting.Status == E::Waiting && Waiting.Preparation == P::Pending
					&& Writes == 2 && Deliveries == 2 && Scene.Clock().CompletedSteps() == 2 && !Schedule.IsPrepared()
					&& Schedule.Stats().PendingEvents == Signals.size() && Dynamic.Entities().Size() == 1);
				Host = Tasks.Advance(++HostFrame);
				++Waits;
				MAHO_TEST_REQUIRE(C, Queue.Pump({ Budget, 31 }, Current, Prepare).Units != 0);
			}
			// Reject a malformed local source before world writes, retaining events and all staged work.
			FSceneSpawn3d Invalid = Rows.front();
			Invalid.Source.Request = 1;
			const auto Rejected = Driver.Advance(Host, Step, Current, Write, Deliver, { { &Invalid, 1 } });
			MAHO_TEST_REQUIRE(C, Rejected.Status == E::SceneRejected && Rejected.Scene.Status == S::CommandsRejected
				&& !Schedule.IsPrepared() && Schedule.Stats().PendingEvents == Signals.size() && Queue.Size() == 2
				&& Queue.Pump({ Budget, 31 }, Current, Prepare).Batches == 0 && Writes == 2);
		}
		if (Step == 9)
		{
			Edit = { Dynamic.Entities().Find(Rows.front().Id), FVec3d{ 10002, 0, 0 } };
			Input.Edits = { &Edit, 1 };
		}

		auto Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
		if (Corrupt)
		{
			const auto Pending = Schedule.Stats().PendingEvents;
			MAHO_TEST_REQUIRE(C, Result.Status == E::Repair && Result.Scene.Status == S::CatalogFailed
				&& Scene.IsRepairing() && Schedule.IsPrepared() && Schedule.CompletedStep() == Step - 1
				&& Scene.Clock().CompletedSteps() == Step - 1 && Queue.Size() == 2 && Writes == Step
				&& Observer.Visits[0] == Step && Deliveries == Step && Queue.Enqueue(LateWork, Late) == P::Frozen);
			MAHO_TEST_CHECK(C, Driver.Advance(Host, Step, Current, Write, Deliver, Input).Status == E::Repair
				&& Driver.RetryPublication(Step + 1).Status == E::WrongStep
				&& Driver.RetryPublication(Step).Status == E::Repair && Schedule.Stats().PendingEvents == Pending);
			if (Step == 1)
			{
				auto* Other = GetECSService()->CreateRegistry("ScheduleRepair");
				MAHO_TEST_REQUIRE(C, Other && World->SetActiveRegistry(Other));
				const auto Wrong = Driver.RetryPublication(Step);
				MAHO_TEST_REQUIRE(C, World->SetActiveRegistry(nullptr) && GetECSService()->DestroyRegistry(Other));
				MAHO_TEST_CHECK(C, Wrong.Status == E::Repair && Wrong.Scene.Status == S::WrongRegistry);
				MAHO_TEST_CHECK(C, Queue.Check(3, Current) == P::Frozen);
				const auto R = Queue.Pump({ 1, 1 }, Current, [&](auto& T, auto Begin, auto Count)
				{
					return Driver.RetryPublication(Step).Status == E::Busy && Prepare(T, Begin, Count);
				});
				MAHO_TEST_REQUIRE(C, R.Units == 1);
			}
			auto* Broken = World->GetComponent<FCollisionProxy>(Dynamic.Entities().Find(KMarker));
			MAHO_TEST_REQUIRE(C, Broken && !Broken->Set.IsValid());
			Broken->Set = Set;
			Result = Driver.RetryPublication(Step);
			++Repairs;
		}
		MAHO_TEST_REQUIRE(C, Result.Status == E::Committed && Result.Scene.Status == S::Committed
			&& Result.Preparation == P::Published && !Scene.IsRepairing() && !Schedule.IsPrepared()
			&& Scene.Clock().CompletedSteps() == Step && Schedule.CompletedStep() == Step
			&& Scene.Clock().PendingSteps() == KSteps - Step && Queue.Enqueue(LateWork, Late) == P::WrongStep
			&& Driver.RetryPublication(Step).Status == E::Busy && Queue.Size() == (Step < 3 ? 2u : 0u)
			&& Writes == Step && Deliveries == Step && Observer.Visits[0] == Step && Observer.Visits[1] == Step);

		// Independent scalar oracle. A signal ends an interval before changing the velocity.
		for (std::size_t I = 0; I < Expected.size(); ++I)
		{
			if (Step % (I ? 8 : 4) == 0 || Step == 3 || Step == (I ? 6 : 7))
			{
				auto& Body = Expected[I];
				Body.Distance += Body.Speed * (Step - Body.Last);
				Body.Last = Step;
			}
		}
		for (const auto& Signal : Signals)
		{
			if (Signal.Step == Step) { Expected[Signal.Group].Speed = Signal.Speed; }
		}
		MAHO_TEST_REQUIRE(C, Observer.Seen == Expected && Out.Events.size() + Schedule.Stats().PendingEvents == Signals.size());
		const auto& Catalog = Dynamic.Catalog();
		if (Step == 1) { Domain = Domains.Register(Catalog, KMountain); }
		MAHO_TEST_REQUIRE(C, Domain.IsValid() && Domains.Update(Domain, Catalog));
		const auto Revision = Catalog.Revision();
		const auto Origin = Reverse == (Step % 2 == 0) ? KMountain : FVec3d{};
		MAHO_TEST_REQUIRE(C, Domains.SetObserver(Origin) && Catalog.Revision() == Revision && Dynamic.Origin().Origin == KMountain);
		const FVec3d Start{ Step < 9 ? 10000.0 : 10002.0, 0, -2 }, End{ Start.X, 0, 2 };
		std::uint32_t Hits{};
		MAHO_TEST_REQUIRE(C, Domains.Candidates({ Start, End }, [&](const FSceneDomainView3d& D)
		{
			const auto Hit = D.Cast(EProxyType::Collision, Start, End);
			MAHO_TEST_CHECK(C, D.Handle == Domain && Hit.bHit && Hit.Id == Rows.front().Id && Hit.ExactFraction == 0.375);
			++Hits;
		}) && Hits == (Step < 3 ? 0u : 1u));
		const auto Count = Step < 3 ? 1u : KRows + 1;
		std::array<bool, KRows + 1> Found{};
		MAHO_TEST_REQUIRE(C, Domains.Region(EProxyType::Collision, { { 9900, -1, -1 }, { 11200, 1, 1 } },
			[&](const FSceneDomainView3d& D, const FSceneProxy& Proxy)
		{
			const auto Index = Proxy.Id == KMarker ? 0 : Proxy.Id.Low;
			MAHO_TEST_REQUIRE(C, Index < Count && !Found[Index]);
			Found[Index] = true;
			const auto ExpectedX = Index == 0 ? 9992.0 : Index == 1 && Step >= 9 ? 10002.0 : 9996.0 + 4.0 * double(Index);
			MAHO_TEST_CHECK(C, D.AbsoluteBounds(Proxy).Min.X == ExpectedX - 0.5
				&& (Index == 0 || Proxy.Id == Rows[Index - 1].Id));
		}));
		MAHO_TEST_CHECK(C, std::count(Found.begin(), Found.end(), true) == Count);
		MAHO_TEST_REQUIRE(C, Dynamic.Entities().Size() == Count && World->GetEntityCount() == Count + 2);
		Out.Steps[Step - 1] = { Observer.Seen, Count, Out.Events.size() };
	}
	MAHO_TEST_CHECK(C, std::equal(Out.Events.begin(), Out.Events.end(), Signals.begin(), Signals.end())
		&& Repairs == (Reverse ? 2u : 0u) && UnitsPrepared == KRows && Waits == (KRows - 1 - Repairs / 2 + Budget - 1) / Budget
		&& !Schedule.Stats().PendingEvents && !Scene.Clock().CanStep());
	MAHO_TEST_REQUIRE(C, World->UnregisterSystem(&Observer));
	C.Report(std::format("scheduled workers={} reverse={} budget={} waits={} repairs={} steps={} events={} checksum={:016x}",
		Workers, Reverse, Budget, Waits, Repairs, Writes, Out.Events.size(), Out.Checksum()));
}

void ScheduleIntegration(FContext& C)
{
	FReplay A, B;
	Replay(C, A, false, 1, 7);
	if (C.IsAborted()) { return; }
	Replay(C, B, true, 4, 1024);
	MAHO_TEST_CHECK(C, A == B && A.Checksum() == B.Checksum());
}
} // namespace

MAHO_TEST_CASE("World.ScheduleIntegration", ScheduleIntegration)
