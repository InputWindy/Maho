/// @file Prepared control tables across real ECS structural acceptance and publication.
#include "TestFramework.h"

#include <GameWorld/ControlStep.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <format>
#include <stdexcept>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FHeld = TControlValues<int>;
using FInterval = TControlValues<int, EControlLifetime::Interval>;
using FEffects = TControlCommands<int>;
using E = EScheduledSceneType;
using P = EPreparationType;
constexpr FEntityGuid KStone{ 1, 1 }, KOther{ 1, 2 }, KA{ 2, 1 }, KB{ 2, 2 };
constexpr double KDelta = 1.0 / 60;

int Sum(std::span<const TControlContribution<int>> Rows) noexcept
{
	int Result{};
	for (const auto& R : Rows) { Result += R.Value; }
	return Result;
}

bool Current(const FPreparationTicket& Ticket) { return Ticket.Revision == 1; }

void CheckGuards(FContext& C, FTaskSystem& Tasks, bool Throw)
{
	FSceneStep3d Scene(nullptr, Tasks, KDelta);
	FSimulationSchedule Schedule(1, 2);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	FHeld First(1, 1, 1);
	FEffects Last(1, 1, 1);
	const auto Target = Last.Register({ KStone });
	const auto Grant = Last.Grant(Last.Bind(Target, KA));
	const auto Host = Tasks.Advance(Tasks.Frame() + 1);
	MAHO_TEST_REQUIRE(C, Grant && Scene.RequestSteps() && First.BeginStep(1) && First.Prepare());
	int Calls{};
	const auto Writer = [&](auto, auto, const auto&...) -> bool
	{
		++Calls;
		if (Throw) { throw std::runtime_error("writer"); }
		return false;
	};
	const auto End = [](auto) { return true; };
	{
		TControlStep Duplicate(Scheduled, First, First);
		MAHO_TEST_CHECK(C, Duplicate.Advance(Host, 1, Current, Writer, End).Status == E::PreparationRejected
			&& !Duplicate.Abort(1) && First.IsPrepared());
	}
	{
		FHeld Future(1, 1, 1);
		MAHO_TEST_REQUIRE(C, Future.BeginStep(2) && Future.Prepare());
		TControlStep Mixed(Scheduled, First, Future);
		MAHO_TEST_CHECK(C, Mixed.Advance(Host, 1, Current, Writer, End).Status == E::PreparationRejected
			&& !Mixed.Abort(1) && First.IsPrepared() && Future.IsPrepared());
	}
	TControlStep Driver(Scheduled, First, Last);
	const auto Try = [&] { return Driver.Advance(Host, 1, Current, Writer, End); };
	MAHO_TEST_CHECK(C, Try().Status == E::PreparationRejected && !Driver.Abort(1));
	MAHO_TEST_REQUIRE(C, Last.BeginStep(1) && Last.Submit(Grant, 1, 0, 2) && Last.Prepare());
	MAHO_TEST_CHECK(C, Driver.Advance(Host, 2, Current, Writer, End).Status == E::PreparationRejected);
	int Visits{};
	Last.Authority().ForEach(Target, [&](const auto&)
	{
		++Visits;
		MAHO_TEST_CHECK(C, Try().Status == E::PreparationRejected && !Driver.Abort(1));
	});
	MAHO_TEST_REQUIRE(C, Visits == 1 && !Calls && First.IsPrepared() && Last.IsPrepared()
		&& !Scene.Clock().CompletedSteps() && !Schedule.IsPrepared());
	const auto Failed = Try();
	MAHO_TEST_CHECK(C, Failed.Status == E::Halted && Failed.Scene.Status == ESceneStepType::WriterFailed
		&& Try().Status == E::Halted && Driver.RetryPublication(1).Status == E::Halted && !Driver.Abort(1)
		&& Calls == 1 && !Scene.Clock().CompletedSteps() && First.IsPrepared() && Last.Pending() == 1);
}

struct FState
{
	int Light{}, SkillA{}, SkillB{}, Effects{}, Charge{}, Events{};
	bool operator==(const FState&) const = default;
};

struct FSample
{
	float Position{};
	FState State{};
	bool operator==(const FSample&) const = default;
};
using FTrace = std::array<FSample, 4>;

// Both tasks read freshly resolved columns after the event boundary.
struct FObserver final : IGameWorldSystem
{
	FEntity Stone{};
	FSample Seen{};
	std::uint32_t Poses{}, States{};

	std::string_view GetName() const noexcept override { return "ControlObserver"; }
	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance&, double) override
	{
		const auto* Pose = std::as_const(World).GetComponent<FTransformComponent>(Stone);
		const auto* Data = std::as_const(World).GetComponent<FState>(Stone);
		if (!Pose || !Data) { throw std::runtime_error("missing stone"); }
		(void)Tasks.AddTask("ControlPose", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Pose);
			const auto Out = Builder.Write(Seen.Position);
			const auto Count = Builder.Write(Poses);
			return [=] { *Out = In->Position.X; ++*Count; };
		});
		(void)Tasks.AddTask("ControlState", [&](FTaskBuilder& Builder)
		{
			const auto In = Builder.Read(*Data);
			const auto Out = Builder.Write(Seen.State);
			const auto Count = Builder.Write(States);
			return [=] { *Out = *In; ++*Count; };
		});
	}
};

void Replay(FContext& C, FTrace& Trace, std::uint32_t Workers, std::uint32_t Budget, bool Reverse)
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
	CheckGuards(C, Tasks, Reverse);
	if (C.IsAborted()) { return; }

	FSceneStep3d Scene(World, Tasks, KDelta);
	FSimulationSchedule Schedule(1, 4, 1);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Scheduled(Scene, Schedule, Queue);
	MAHO_TEST_REQUIRE(C, World->GetRegistry()->ConfigureChanges(1024) && Scene.EnableScene({ 3, 1 }));
	auto& Dynamic = *Scene.GetScene();
	const auto Shape = Dynamic.Library().AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Dynamic.Library().AddSet(std::array{ FProxyBinding{ Shape } });
	const auto Group = Schedule.Register({ 1, 1 }, { 1, false });
	FPreparationTicket Ticket;
	std::array<FSceneSpawn3d, 5> Extras{};
	MAHO_TEST_REQUIRE(C, Set.IsValid() && Group.IsValid() && Schedule.QueueEvent(Group, 2, 1, 7).IsValid()
		&& Queue.Enqueue({ 1, 1, 2, 5 }, Ticket) == P::Accepted && Scene.RequestSteps(Trace.size()));

	FHeld Motion(2, 3, 2), Light(1, 2, 2, Sum), Skills(2, 2, 2);
	FInterval Delta(1, 1, 2, Sum);
	FEffects Effects(1, 1, 3);
	TControlStep Driver(Scheduled, Motion, Light, Skills, Delta, Effects);
	const auto Move = Motion.Register({ KStone });
	const auto Other = Motion.Register({ KOther });
	const auto Player = Motion.Bind(Move, KA);
	const auto Original = Motion.Grant(Player);
	const auto Extra = Motion.Grant(Motion.Bind(Other, KA));
	const auto Glow = Light.Register({ KStone }, EControlMode::Shared);
	const auto L = Light.Grant(Light.Bind(Glow, Reverse ? KB : KA));
	const auto R = Light.Grant(Light.Bind(Glow, Reverse ? KA : KB));
	std::array<FControlEndpoint, 2> Slots{};
	std::array<FControlGrant, 2> SkillInputs{};
	for (std::size_t I = 0; I < 2; ++I)
	{
		const auto J = Reverse ? 1 - I : I;
		Slots[J] = Skills.Register({ KStone, J + 1 });
		SkillInputs[J] = Skills.Grant(Skills.Bind(Slots[J], KA));
	}
	const auto Energy = Delta.Register({ KStone });
	const auto Change = Delta.Grant(Delta.Bind(Energy, KA));
	const auto Play = Effects.Grant(Effects.Bind(Effects.Register({ KStone }), KB));
	FControlBinding Story;
	FEntity Old{};
	std::array<FSceneSpawn3d, 2> Initial{};
	Initial[0].Id = KOther;
	Initial[1].Id = KStone;
	for (auto& Row : Initial) { Row.Collision = FCollisionProxy{ Set }; }
	std::uint64_t Writes{}, Ends{}, Commands{}, Waits{}, Repairs{}, Confirms{};
	std::uint32_t Prepared{};
	std::uint32_t UnexpectedCalls{};
	const auto NoWrite = [&](auto, auto, const auto&...) { ++UnexpectedCalls; return false; };
	const auto NoEvents = [&](auto) { ++UnexpectedCalls; return false; };
	for (std::uint64_t Step = 1; Step <= Trace.size(); ++Step)
	{
		auto Host = Tasks.Advance(Tasks.Frame() + 1);
		if (Step == 2) { Story = Motion.Bind(Move, KB, 10); }
		if (Step == 3) { MAHO_TEST_REQUIRE(C, Motion.Revoke(Story) && Motion.Unregister(Other)); }
		const auto Begin = [&] { return Motion.BeginStep(Step) && Light.BeginStep(Step) && Skills.BeginStep(Step)
			&& Delta.BeginStep(Step) && Effects.BeginStep(Step); };
		const auto Prepare = [&] { return Motion.Prepare() && Light.Prepare() && Skills.Prepare()
			&& Delta.Prepare() && Effects.Prepare(); };
		MAHO_TEST_REQUIRE(C, Begin());
		if (Step == 1)
		{
			MAHO_TEST_REQUIRE(C, Motion.Submit(Original, Step, 0, 3) && Motion.Submit(Extra, Step, 0, 9)
				&& Light.Submit(L, Step, 0, Reverse ? 7 : 4) && Light.Submit(R, Step, 0, Reverse ? 4 : 7)
				&& Skills.Submit(SkillInputs[0], Step, 0, 2) && Skills.Submit(SkillInputs[1], Step, 0, 5));
		}
		if (Step == 2)
		{
			MAHO_TEST_REQUIRE(C, !Motion.Submit(Original, Step, 0, 99) && Motion.Submit(Motion.Grant(Story), Step, 0, 10)
				&& Light.Submit(Reverse ? R : L, Step, 0, 6) && Skills.Submit(SkillInputs[0], Step, 0, 8)
				&& Delta.Submit(Change, Step, 1, -3) && Delta.Submit(Change, Step, 0, 9));
			std::array<FEffects::FInput, 3> Inputs{ { { Play, Step, 0, 4 }, { Play, Step, 1, 1 }, { Play, Step, 2, 3 } } };
			if (Reverse) { std::reverse(Inputs.begin(), Inputs.end()); }
			MAHO_TEST_REQUIRE(C, Effects.Submit(Inputs));
		}
		if (Step == 3) { MAHO_TEST_CHECK(C, !Motion.Submit(Original, Step, 0, 99)); }
		if (Step == 4)
		{
			MAHO_TEST_REQUIRE(C, Motion.Submit(Motion.Grant(Player), Step, 0, -2)
				&& Skills.Submit(SkillInputs[1], Step, 0, 0) && Effects.Submit(Play, Step, 0, 7));
		}
		MAHO_TEST_REQUIRE(C, Prepare());
		FSceneInput3d Input;
		FSceneEdit3d Drop{ Old, std::nullopt };
		if (Step == 1) { Input.Local = Initial; }
		if (Step == 2)
		{
			Input.Local = Extras;
			Input.Edits = { &Drop, 1 };
			while (Prepared < Extras.size())
			{
				const auto Wait = Driver.Advance(Host, Step, Current, NoWrite, NoEvents, Input);
				MAHO_TEST_REQUIRE(C, Wait.Status == E::Waiting && Scene.Clock().CompletedSteps() == 1
					&& Writes == 1 && Effects.Prepared().size() == 3 && Delta.Read(Energy) && *Delta.Read(Energy) == 6);
				++Waits;
				Host = Tasks.Advance(Tasks.Frame() + 1);
				const auto Pump = Queue.Pump({ Budget, 5 }, Current, [&](const auto&, auto BeginIndex, auto Count)
				{
					for (auto I = BeginIndex; I < BeginIndex + Count; ++I)
					{
						Extras[I].Id = { 4, I + 1 };
						Extras[I].Collision = FCollisionProxy{ Set };
						++Prepared;
					}
					return true;
				});
				MAHO_TEST_REQUIRE(C, Pump.Units != 0);
			}
			auto Bad = Extras[0];
			Bad.Source.Request = 1;
			const auto Rejected = Driver.Advance(Host, Step, Current, NoWrite, NoEvents, { { &Bad, 1 } });
			MAHO_TEST_REQUIRE(C, Rejected.Status == E::SceneRejected && Effects.Prepared().size() == 3
				&& World->IsAlive(Old) && Driver.Abort(Step) && !Driver.Abort(Step) && Begin() && Prepare());
		}
		if (Step == 3) { Input.Local = { &Initial[0], 1 }; }

		const auto Write = [&](auto Due, auto Tickets, const FHeld& Movement, const FHeld& Lighting,
			const FHeld& Abilities, const FInterval& Charge, const FEffects& Requests)
		{
			++Writes;
			MAHO_TEST_CHECK(C, !Driver.Abort(Step) && Driver.RetryPublication(Step).Status == E::Busy
				&& Driver.Advance(Host, Step, Current, NoWrite, NoEvents).Status == E::Busy);
			if (Due.size() != 1 || Due[0].Handle != Group || Due[0].TargetStep != Step) { return false; }
			if (Step == 2 && (Tickets.size() != 1 || Tickets[0] != Ticket
				|| !Dynamic.Entities().Find(Extras.back().Id).IsValid())) { return false; }
			const auto Stone = Dynamic.Entities().Find(KStone);
			if (Step == 1)
			{
				Old = Dynamic.Entities().Find(KOther);
				Observer.Stone = Stone;
				if (!World->AddComponent(Stone, FState{})) { return false; }
			}
			// A held intent for the removed row is still visible in step 2.
			// Test generation before access. Rebirth under the same GUID is independent.
			if (Step == 2 && (!Movement.Read(Other) || Dynamic.Entities().Find(KOther).IsValid())) { return false; }
			if (const auto* Speed = Movement.Read(Other); Speed && World->IsAlive(Old))
			{
				auto* Transform = World->GetComponent<FTransformComponent>(Old);
				if (!Transform) { return false; }
				Transform->Position.X += static_cast<float>(*Speed);
			}
			if (Step >= 2 && (World->IsAlive(Old) || World->GetComponent<FTransformComponent>(Old))) { return false; }
			auto* Pose = World->GetComponent<FTransformComponent>(Stone);
			auto* State = World->GetComponent<FState>(Stone);
			const auto* Brightness = Lighting.Read(Glow);
			const auto* A = Abilities.Read(Slots[0]);
			const auto* B = Abilities.Read(Slots[1]);
			if (!Pose || !State || !Brightness || !A || !B) { return false; }
			if (const auto* Speed = Movement.Read(Move)) { Pose->Position.X += static_cast<float>(*Speed); }
			State->Light = *Brightness;
			State->SkillA = *A;
			State->SkillB = *B;
			if (const auto* Increment = Charge.Read(Energy)) { State->Charge += *Increment; }
			for (const auto& Request : Requests.Prepared())
			{
				if (Request.Access.Key.Target != KStone) { return false; }
				State->Effects = State->Effects * 10 + Request.Value;
				++Commands;
			}
			if (Step == 2 && Reverse)
			{
				auto* Proxy = World->GetComponent<FCollisionProxy>(Stone);
				if (!Proxy) { return false; }
				Proxy->Set = {};
			}
			return true;
		};
		const auto Deliver = [&](auto Events)
		{
			++Ends;
			if (Events.size() != (Step == 2 ? 1u : 0u) || Ends != Writes) { return false; }
			for (const auto& Event : Events)
			{
				auto* State = World->GetComponent<FState>(Observer.Stone);
				if (!State || State->Effects != 413 || Event.Step != Step || Event.Payload != 7) { return false; }
				++State->Events;
			}
			return true;
		};
		auto Result = Driver.Advance(Host, Step, Current, Write, Deliver, Input);
		if (Step == 2 && Reverse)
		{
			MAHO_TEST_REQUIRE(C, Result.Status == E::Repair && Result.Scene.Status == ESceneStepType::CatalogFailed
				&& !Driver.Abort(Step) && Driver.Advance(Host, Step, Current, Write, Deliver).Status == E::Repair
				&& Driver.RetryPublication(Step + 1).Status == E::WrongStep && Driver.RetryPublication(Step).Status == E::Repair
				&& Effects.Prepared().size() == 3 && Delta.IsPrepared() && Motion.IsPrepared() && Schedule.IsPrepared()
				&& Scene.Clock().CompletedSteps() == 1 && Writes == 2 && Commands == 3 && Observer.States == 2);
			auto* Proxy = World->GetComponent<FCollisionProxy>(Observer.Stone);
			MAHO_TEST_REQUIRE(C, Proxy);
			Proxy->Set = Set;
			Result = Driver.RetryPublication(Step);
			++Repairs;
		}
		MAHO_TEST_REQUIRE(C, Result.Status == E::Committed && Scene.Clock().CompletedSteps() == Step
			&& Schedule.CompletedStep() == Step && Driver.RetryPublication(Step).Status == E::Busy
			&& !Motion.IsPrepared() && !Skills.IsPrepared() && !Light.IsPrepared() && !Delta.IsPrepared()
			&& !Effects.IsPrepared() && !Effects.Pending() && !Effects.Commit() && !Delta.Commit()
			&& !UnexpectedCalls && Writes == Step && Ends == Step && Observer.Poses == Step && Observer.States == Step);
		++Confirms;
		Trace[Step - 1] = Observer.Seen;
		if (Step == 3)
		{
			const auto Fresh = Dynamic.Entities().Find(KOther);
			const auto* Pose = std::as_const(*World).GetComponent<FTransformComponent>(Fresh);
			MAHO_TEST_REQUIRE(C, Fresh != Old && Pose && Pose->Position.X == 0);
		}
	}
	MAHO_TEST_REQUIRE(C, World->UnregisterSystem(&Observer));
	MAHO_TEST_CHECK(C, Commands == 4 && Confirms == 4 && Waits == (5u + Budget - 1) / Budget
		&& Repairs == (Reverse ? 1u : 0u) && !Queue.Size() && !Schedule.Stats().PendingEvents);
	C.Report(std::format("workers={} reverse={} budget={} waits={} repairs={} writes={} commands={} deliveries={} commits={}",
		Workers, Reverse, Budget, Waits, Repairs, Writes, Commands, Ends, Confirms));
}

void ControlStep(FContext& C)
{
	const FTrace Expected{ {
		{ 3, { 11, 2, 5, 0, 0, 0 } }, { 13, { 13, 8, 5, 413, 6, 1 } },
		{ 13, { 13, 8, 5, 413, 6, 1 } }, { 11, { 13, 8, 0, 4137, 6, 1 } }
	} };
	FTrace A{}, B{};
	Replay(C, A, 1, 1, false);
	if (C.IsAborted()) { return; }
	Replay(C, B, 4, 8, true);
	MAHO_TEST_CHECK(C, A == Expected && B == Expected && A == B);
}
} // namespace

MAHO_TEST_CASE("World.ControlStep", ControlStep)
