/// @file CPU-only end-to-end sparse scheduling and budget-invariant scene progression.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SceneDomains3d.h>
#include <GameWorld/ScheduledSceneStep3d.h>
#include <GameWorld/SimulationLOD.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <numeric>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using EResult = EScheduledSceneType;
using EPrep = EPreparationType;
using FDue = std::span<const FScheduleDue>;
using FEvents = std::span<const FScheduleEvent>;
using FTickets = std::span<const FPreparationTicket>;
constexpr FEntityGuid KWorld{ 57, 23 };
constexpr std::uint64_t KSystem = 17;
constexpr double KDelta = 1.0 / 60.0;
constexpr std::uint32_t KRows = 1'000'000, KActive = 10;
constexpr std::size_t KWarm = 32, KSamples = 256;

struct FSpeed { std::uint64_t Units; };
struct FProgress
{
	std::uint64_t Through{}, Value{}, Writes{};
	bool operator==(const FProgress&) const noexcept = default;
};
using FPlan = TEntityColumns<TWrite<FProgress>, TRead<FSpeed>>;

std::int64_t Ns(FClock::time_point Start, FClock::time_point End)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count();
}

// One analytic interval per selected row. The start must be the actual last
// successful write for this identity, regardless of its chunk or frame.
bool Integrate(FScheduledEntities& Members, FPlan& Plan, std::uint64_t Step, std::uint64_t Bonus = 0)
{
	bool Valid = true;
	const bool Ok = Members.ForEachSelected(KSystem, Plan, [&](const FScheduleWindow& Window,
		FEntityChunkInfo Info, TWriteSpan<FProgress> Progress, TReadSpan<FSpeed> Speeds)
	{
		Valid &= Window.Policy.Type == EAdvanceType::Analytic && Window.TargetStep == Step;
		Valid &= Window.ForEachInterval([&](std::uint64_t First, std::uint64_t Last)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				auto& P = Progress[I];
				if (P.Through != First || Last != Step) { return false; }
				P.Value += (Last - First) * Speeds[I].Units + Bonus;
				P.Through = Last;
				++P.Writes;
			}
			return true;
		});
	});
	return Ok && Valid;
}

void CheckSparse(FContext& C, IGameWorld& World, FTaskSystem& Tasks)
{
	auto& R = *World.GetRegistry();
	const auto Baseline = FMemory::CaptureSnapshot();
	std::vector<FEntity> Actors(KRows);
	std::vector<FProgress> Expected(KRows);
	const auto Inputs = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	for (std::uint32_t I = 0; I < KRows; ++I)
	{
		Actors[I] = R.CreateEntity(FProgress{}, FSpeed{ I + 1 });
		MAHO_TEST_REQUIRE(C, Actors[I].IsValid());
	}
	MAHO_TEST_REQUIRE(C, R.GetEntityCount() == KRows && R.GetChunkCount() > KActive
		&& R.ConfigureChanges(KActive * 2) && R.PublishChanges());
	auto Cursor = R.ReadChanges({}).Upper;
	const auto Created = FClock::now();
	const auto Entities = FMemory::CaptureSnapshot();
	FSimulationSchedule Wheel(KRows, 32, 0, 0, KActive);
	FScheduledEntities Members(Wheel, R, KRows, KRows, KActive);
	FPlan Plan(R.Query());
	Plan.Reserve(KActive, 0);
	MAHO_TEST_REQUIRE(C, Wheel.IsValid() && Members.IsValid());
	const auto Reserved = FClock::now();
	const auto Storage = FMemory::CaptureSnapshot();
	for (std::uint32_t I = 0; I < KRows; ++I)
	{
		const auto Group = Wheel.Register({ KSystem, I + 1 }, {}, { EAdvanceType::Analytic });
		MAHO_TEST_REQUIRE(C, Group.IsValid() && Members.Add(Group, Actors[I]));
	}
	const auto Joined = FClock::now();
	const auto Registered = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(C, Wheel.Stats().Registered == KRows && Registered.TotalAllocCount == Storage.TotalAllocCount);
	C.Report(std::format("scheduleMillion rows={} chunks={} createNs={} reserveNs={} registerAndBindNs={}"
		" testBytes={} ecsBytes={} scheduleBytes={} membershipBytes={} planBytes={} reserveDeltaBytes={}"
		" registrationAllocs={} liveBytes={} peakBytes={}", KRows, R.GetChunkCount(), Ns(Start, Created),
		Ns(Created, Reserved), Ns(Reserved, Joined), Inputs.TotalCurrentBytes - Baseline.TotalCurrentBytes,
		Entities.TotalCurrentBytes - Inputs.TotalCurrentBytes, Wheel.Stats().ReservedBytes, Members.Stats().ReservedBytes,
		Plan.Stats().ReservedBytes, Storage.TotalCurrentBytes - Entities.TotalCurrentBytes,
		Registered.TotalAllocCount - Storage.TotalAllocCount, Registered.TotalCurrentBytes, Registered.TotalPeakBytes));

	// Measure the composed driver first. The isolated benchmark continues the
	// same schedule after the driver has released it, with its own ECS barrier.
	const auto Run = [&](bool Moving, FScheduledSceneStep3d* Driver, FSceneStep3d* Scene)
	{
		std::array<std::int64_t, KSamples> Times{};
		std::uint64_t Allocations{}, Frees{}, Timers{}, Located{}, Chunks{}, Ranges{}, Writes{}, Windows{};
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			// One row per stratum. This permutation advances by a stride coprime
			// to the stratum size, visiting distinct rows throughout a run.
			constexpr auto Stride = KRows / KActive;
			static_assert(std::gcd(65537u, Stride) == 1);
			const auto Offset = Moving ? ((S + 1) * 65537) % Stride : 0;
			const auto Index = [&](std::size_t J) { return J * Stride + Offset; };
			const auto Step = Wheel.CompletedStep() + 1;
			const auto Host = Driver ? Tasks.Advance(Tasks.Frame() + 1) : FFrameAdvance{};
			if (!Driver) { R.BeginFrame(Step); }
			const auto Write = [&](FDue Due, FTickets Tickets)
			{
				return Due.size() == KActive && Tickets.empty() && Integrate(Members, Plan, Step);
			};
			const auto Current = [](const FPreparationTicket&) { return false; };
			const auto Deliver = [](FEvents Events) { return Events.empty(); };
			const auto Before = FMemory::CaptureSnapshot();
			const auto Begin = FClock::now();
			for (std::size_t J = 0; J < KActive; ++J)
			{
				if (!Wheel.Wake(Wheel.Find({ KSystem, Index(J) + 1 }))) { return false; }
			}
			const bool Success = Driver
				? Scene->RequestSteps() && Driver->Advance(Host, Step, Current, Write, Deliver).Status == EResult::Committed
				: Wheel.Prepare(Step) && Write(Wheel.Due(), {}) && Wheel.Acknowledge();
			const auto End = FClock::now();
			const auto After = FMemory::CaptureSnapshot();
			if (!Success || Wheel.CompletedStep() != Step || R.GetCurrentFrame() != Step) { return false; }
			if (!Driver && !R.PublishChanges()) { return false; }
			if (Driver && (Scene->Clock().CompletedSteps() != Step || Scene->Clock().PendingSteps())) { return false; }
			const auto& W = Wheel.Stats();
			const auto& M = Members.Stats();
			if (W.Registered != KRows || W.TimerVisits != KActive || W.Selected != KActive || W.EventVisits
				|| M.DueGroups != KActive || M.Windows != 1 || M.InputRows != KActive || M.LocatedRows != KActive
				|| M.CandidateChunks != KActive || M.BoundChunks != KActive || M.Ranges != KActive || M.Rows != KActive)
			{
				return false;
			}
			if (S >= KWarm)
			{
				Times[S - KWarm] = Ns(Begin, End);
				Allocations += After.TotalAllocCount - Before.TotalAllocCount;
				Frees += After.TotalFreeCount - Before.TotalFreeCount;
				Timers += W.TimerVisits;
				Located += M.LocatedRows;
				Chunks += M.BoundChunks;
				Ranges += M.Ranges;
				Writes += M.Rows;
				Windows += M.Windows;
			}

			// Independently prove both the identities touched and the values.
			const auto Log = R.ReadChanges(Cursor);
			if (Log.Status != EChangeStatusType::Ready || Log.First.size() + Log.Second.size() != KActive)
			{
				return false;
			}
			std::array<bool, KActive> Seen{};
			for (const auto Part : { Log.First, Log.Second })
			{
				for (const auto& Record : Part)
				{
					if (Record.Type != EEntityChangeType::WriteIntent || Record.Component != TypeToken<FProgress>())
					{
						return false;
					}
					std::size_t J{};
					while (J < KActive && Actors[Index(J)] != Record.Entity) { ++J; }
					if (J == KActive || Seen[J]) { return false; }
					Seen[J] = true;
					const auto I = Index(J);
					auto& Value = Expected[I];
					Value = { Step, Step * (I + 1), Value.Writes + 1 };
					const auto* Actual = std::as_const(R).GetComponent<FProgress>(Actors[I]);
					if (!Actual || *Actual != Value) { return false; }
				}
			}
			Cursor = Log.Upper;
		}
		std::ranges::sort(Times);
		const auto Memory = FMemory::CaptureSnapshot();
		C.Report(std::format("scheduleMillion path={} targets={} samples={} warm={} p50Ns={} p99Ns={} maxNs={}"
			" timerVisits={} windows={} located={} boundChunks={} ranges={} writes={} allocs={} frees={}"
			" liveBytes={} peakBytes={}", Driver ? "driver" : "selection", Moving ? "rotating" : "fixed",
			KSamples, KWarm, Times[(KSamples - 1) / 2], Times[(KSamples * 99 + 99) / 100 - 1], Times.back(),
			Timers, Windows, Located, Chunks, Ranges, Writes, Allocations, Frees,
			Memory.TotalCurrentBytes, Memory.TotalPeakBytes));
		return !Allocations && !Frees;
	};

	{
		FSceneStep3d Scene(&World, Tasks, KDelta);
		FPreparationQueue Queue(1, 1);
		FScheduledSceneStep3d Driver(Scene, Wheel, Queue);
		MAHO_TEST_REQUIRE(C, Scene.EnableScene(KWorld) && Run(false, &Driver, &Scene) && Run(true, &Driver, &Scene));
	}
	MAHO_TEST_REQUIRE(C, Run(false, nullptr, nullptr) && Run(true, nullptr, nullptr));

	std::uint64_t Total{};
	for (std::size_t I = 0; I < KRows; ++I)
	{
		const auto* Actual = std::as_const(R).GetComponent<FProgress>(Actors[I]);
		const auto* Speed = std::as_const(R).GetComponent<FSpeed>(Actors[I]);
		MAHO_TEST_REQUIRE(C, Actual && *Actual == Expected[I] && Speed && Speed->Units == I + 1);
		Total += Actual->Writes;
	}
	MAHO_TEST_REQUIRE(C, Total == 4 * (KWarm + KSamples) * KActive && R.GetEntityCount() == KRows);
	C.Report(std::format("scheduleMillion verifiedRows={} totalWritesIncludingWarmup={}", KRows, Total));
}

struct FReplayStep
{
	FProgress State;
	std::uint64_t Speed{}, Revision{};
	std::uint32_t Band{};
	bool Periodic{}, Wake{}, Event{};
	bool operator==(const FReplayStep&) const noexcept = default;
};

struct FReplay
{
	std::vector<FReplayStep> Steps;
	std::uint64_t First{}, Waits{}, Prepared{}, Events{};
};

// The first staggered deadline is observed, never hard-coded. The event and
// staged work then share an absolute boundary three steps into an eight-step period.
void CheckMountain(FContext& C, IGameWorld& World, FTaskSystem& Tasks, FPreparationBudget Budget, FReplay& Replay)
{
	constexpr FVec3d Anchor{ 10000, 0, 0 };
	constexpr FEntityGuid Id{ 5, 7 };
	constexpr std::uint32_t Units = 17;
	auto& R = *World.GetRegistry();
	FSceneStep3d Scene(&World, Tasks, KDelta);
	FSimulationSchedule Wheel(1, 8, 2);
	FPreparationQueue Queue(1, 1);
	FScheduledSceneStep3d Driver(Scene, Wheel, Queue);
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(32) && Scene.EnableScene(KWorld, nullptr, { Anchor }));
	auto& Model = *Scene.GetScene();
	auto& Library = Model.Library();
	const auto Shape = Library.AddBox({}, { 1, 1, 1 });
	FSceneSpawn3d Spawn;
	Spawn.Id = Id;
	Spawn.Position = Anchor;
	Spawn.Collision = FCollisionProxy{ Library.AddSet(std::array{ FProxyBinding{ Shape } }) };
	const auto NextHost = [&] { return Tasks.Advance(Tasks.Frame() + 1); };
	MAHO_TEST_REQUIRE(C, Scene.RequestSteps() && Driver.Advance(NextHost(), 1,
		[](const FPreparationTicket&) { return false; },
		[](FDue Due, FTickets Tickets) { return Due.empty() && Tickets.empty(); },
		[](FEvents Events) { return Events.empty(); }, { std::span{ &Spawn, 1 } }).Status == EResult::Committed);
	const auto Actor = Model.Entities().Find(Id);
	MAHO_TEST_REQUIRE(C, Actor.IsValid() && R.AddComponent(Actor, FProgress{ 1 }) && R.AddComponent(Actor, FSpeed{ 1 }));

	const auto& Catalog = Model.Catalog();
	FSceneDomains3d Domains(KWorld);
	const auto Domain = Domains.Register(Catalog, Model.Origin().Origin);
	constexpr std::array Bands{ FSimulationBand{ 4, 6, 1 }, FSimulationBand{ 10000, 11000, 8 } };
	FSimulationLOD LOD(Wheel, 1, Bands);
	FScheduledEntities Members(Wheel, R, 1, 1, 1);
	FPlan Plan(R.Query());
	Plan.Reserve(1, 0);
	FScheduleHandle Group;
	std::size_t Found{};
	MAHO_TEST_REQUIRE(C, Domain.IsValid() && LOD.IsValid() && Members.IsValid()
		&& Domains.Region(EProxyType::Collision, { Anchor, Anchor }, [&](const auto& D, const FSceneProxy& P)
		{
			++Found;
			MAHO_TEST_CHECK(C, D.Handle == Domain && P.Entity == Actor && P.Id == Id);
			Group = LOD.Register({ KSystem, P.Id.Low }, D.AbsoluteBounds(P), { EAdvanceType::Analytic });
		}) && Found == 1 && Group.IsValid() && Members.Add(Group, Actor) && LOD.Band(Group) == Bands.size());

	FPreparationTicket Job;
	std::array<std::uint64_t, Units> Staged{};
	const auto Current = [&](const FPreparationTicket& T) { return T == Job && T.Revision == Catalog.Revision(); };
	const auto Prepare = [&](const FPreparationTicket& T, std::uint32_t Begin, std::uint32_t Count)
	{
		if (!Current(T) || Begin != Replay.Prepared || !Count || Count > Units - Begin) { return false; }
		for (std::size_t I = Begin; I < Begin + Count; ++I) { Staged[I] = I + 1; }
		Replay.Prepared += Count;
		return true;
	};
	std::uint64_t Last = 1, Writes{};
	for (std::uint64_t Step = 2; Step <= 9 + 14; ++Step)
	{
		const auto Offset = Replay.First ? Step - Replay.First : 0;
		const bool Boundary = Offset == 3;
		const bool Near = Offset == 9 || Offset == 10;
		// Remain 10 km away through the first full period. At 5 m the
		// near band persists after entering at 3 m. At 12 km the group sleeps.
		const double Distance = Offset >= 12 ? 12000 : Offset == 11 ? 7 : Offset == 10 ? 5 : Offset == 9 ? 3 : 10000;
		MAHO_TEST_REQUIRE(C, Domains.SetObserver(Anchor - FVec3d{ Distance, 0, 0 })
			&& LOD.SetInterest(Domains.Observer().Origin));
		if (Offset <= 8)
		{
			FVec3 Local;
			MAHO_TEST_REQUIRE(C, Domains.Observer().Origin == FVec3d{}
				&& !TryWorldRelative(Domains.Observer(), Anchor, Local));
		}
		if (Offset == 12) { MAHO_TEST_REQUIRE(C, LOD.Band(Group) == Bands.size() && LOD.Promote(Group, 0)); }
		if (Offset == 13) { MAHO_TEST_REQUIRE(C, LOD.ClearPromotion(Group) && LOD.Wake(Group)); }
		const std::uint32_t Band = Near || Offset == 12 ? 0 : Offset >= 13 ? 2 : 1;
		MAHO_TEST_REQUIRE(C, LOD.Band(Group) == Band && Scene.RequestSteps());
		FReplayStep Result{};
		Result.Band = Band;
		std::size_t Calls{}, Deliveries{};
		bool Selected{};
		const auto Write = [&](FDue Due, FTickets Jobs)
		{
			++Calls;
			if (Due.size() > 1 || Jobs.size() != std::size_t(Boundary)) { return false; }
			if (Boundary && (!Current(Jobs.front()) || Replay.Prepared != Units)) { return false; }
			Selected = !Due.empty();
			if (Selected)
			{
				const auto& D = Due.front();
				if (D.Handle != Group || D.LastStep != Last || D.TargetStep != Step) { return false; }
				Result.Periodic = D.bPeriodic;
				Result.Wake = D.bWake;
				Result.Event = D.bEvent;
			}
			const auto Bonus = Jobs.empty() ? 0 : std::accumulate(Staged.begin(), Staged.end(), std::uint64_t{});
			return Integrate(Members, Plan, Step, Bonus) && Members.Stats().Rows == std::size_t(Selected);
		};
		const auto Deliver = [&](FEvents Events)
		{
			++Deliveries;
			if (!Boundary) { return Events.empty(); }
			if (Events.size() != 2 || Calls != 1) { return false; }
			auto* Speed = R.GetComponent<FSpeed>(Actor);
			if (!Speed) { return false; }
			Speed->Units = 0;
			for (const auto& Event : Events)
			{
				if (Event.Step != Step || Event.Handle != Group || Event.Order != Replay.Events + 1) { return false; }
				Speed->Units = Speed->Units * 10 + Event.Payload;
				++Replay.Events;
			}
			return true;
		};
		for (;;)
		{
			const auto Host = NextHost();
			if (Queue.Size())
			{
				const auto Report = Queue.Pump(Budget, Current, Prepare);
				MAHO_TEST_REQUIRE(C, (Report.Status == EPrep::Ready || Report.Status == EPrep::Pending)
					&& Report.Units <= Budget.FrameUnits && Report.MaxBatch <= Budget.BatchUnits);
			}
			const auto Outcome = Driver.Advance(Host, Step, Current, Write, Deliver);
			if (Outcome.Status == EResult::Committed) { break; }
			MAHO_TEST_REQUIRE(C, Outcome.Status == EResult::Waiting && Outcome.Preparation == EPrep::Pending
				&& Boundary && !Calls && !Deliveries && !Replay.Events && ++Replay.Waits <= Units
				&& Scene.Clock().PendingSteps() == 1 && Scene.Clock().CompletedSteps() == Step - 1
				&& Wheel.CompletedStep() == Step - 1 && !Wheel.IsPrepared() && R.GetCurrentFrame() == Step - 1);
		}
		MAHO_TEST_REQUIRE(C, Calls == 1 && Deliveries == 1 && Scene.Clock().CompletedSteps() == Step
			&& Wheel.CompletedStep() == Step && !Scene.Clock().PendingSteps() && Domains.Update(Domain, Catalog));
		if (!Replay.First && Selected)
		{
			Replay.First = Step;
			MAHO_TEST_REQUIRE(C, Step <= 9 && Result.Periodic && !Result.Wake && !Result.Event
				&& Wheel.QueueEvent(Group, Step + 3, 2, 3).IsValid() && Wheel.QueueEvent(Group, Step + 3, 1, 2).IsValid()
				&& Queue.Enqueue({ Id.Low, Catalog.Revision(), Step + 3, Units }, Job) == EPrep::Accepted);
		}
		const bool Periodic = Replay.First == Step || Offset == 8 || Near || Offset == 12;
		MAHO_TEST_REQUIRE(C, Selected == (Periodic || Boundary || Offset == 13) && Result.Periodic == Periodic
			&& Result.Event == Boundary && (Offset != 13 || Result.Wake));
		if (Selected) { Last = Step; ++Writes; }
		const auto* State = std::as_const(R).GetComponent<FProgress>(Actor);
		const auto* Speed = std::as_const(R).GetComponent<FSpeed>(Actor);
		const auto Expected = Offset < 3 ? Last - 1
			: Replay.First + 2 + Units * (Units + 1) / 2 + (Last - Replay.First - 3) * 23;
		MAHO_TEST_REQUIRE(C, State && Speed && State->Through == Last && State->Writes == Writes
			&& State->Value == Expected && Speed->Units == (Offset < 3 ? 1u : 23u));
		Result.State = *State;
		Result.Speed = Speed->Units;
		Result.Revision = Catalog.Revision();
		Replay.Steps.push_back(Result);
		if (Offset == 14) { break; }
	}
	MAHO_TEST_REQUIRE(C, Replay.First && Replay.Events == 2 && Replay.Prepared == Units
		&& !Queue.Size() && !Wheel.Stats().PendingEvents && !Domains.Pending() && Model.Origin().Origin == Anchor);
	C.Report(std::format("scheduleMillion mountain distanceM=10000 period=8 frameUnits={} batchUnits={} first={} waits={} steps={} writes={}"
		" events={} prepared={} value={}", Budget.FrameUnits, Budget.BatchUnits, Replay.First, Replay.Waits,
		Replay.Steps.size() + 1, Writes, Replay.Events, Replay.Prepared, Replay.Steps.back().State.Value));
}

void CheckScheduleMillion(FContext& C)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, World && Tasks && Service);
	const auto WithRegistry = [&](auto Test)
	{
		auto* Registry = Service->CreateRegistry("ScheduleMillion");
		MAHO_TEST_REQUIRE(C, Registry && World->SetActiveRegistry(Registry));
		Test();
		MAHO_TEST_REQUIRE(C, World->SetActiveRegistry(nullptr) && Service->DestroyRegistry(Registry));
	};
	WithRegistry([&] { CheckSparse(C, *World, *Tasks); });
	if (C.IsAborted()) { return; }
	FReplay Slow, Fast;
	WithRegistry([&] { CheckMountain(C, *World, *Tasks, { 2, 1 }, Slow); });
	if (C.IsAborted()) { return; }
	WithRegistry([&] { CheckMountain(C, *World, *Tasks, { 17, 17 }, Fast); });
	if (C.IsAborted()) { return; }
	MAHO_TEST_REQUIRE(C, Slow.Waits == 6 && !Fast.Waits && Slow.First == Fast.First && Slow.Steps == Fast.Steps);
}
} // namespace

MAHO_TEST_CASE("World.ScheduleMillion", CheckScheduleMillion)
