/// @file CPU-only interest deltas and scheduled typed ECS ranges.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/SimulationLOD.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <latch>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FIndex = std::uint32_t;
using FStep = std::uint64_t;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;

struct FValue { FStep Steps{}; };
struct FWeight { FStep Scale = 1; };
struct FMove {};
using FPlan = TEntityColumns<TWrite<FValue>, TRead<FWeight>>;

constexpr FSimulationBand KBands[] = { { 2, 3, 2 }, { 5, 7, 5 } };

void CheckBands(FContext& Context)
{
	FSimulationSchedule Wheel(2, 5, 1);
	for (const auto Band : { FSimulationBand{ 1, 2, 6 }, FSimulationBand{ -1, 2, 1 },
		FSimulationBand{ 2, 1, 1 }, FSimulationBand{ 1, 2, 0 },
		FSimulationBand{ 0, std::numeric_limits<double>::infinity(), 1 } })
	{
		FSimulationLOD Invalid(Wheel, 2, std::span(&Band, 1));
		MAHO_TEST_CHECK(Context, !Invalid.IsValid() && !Invalid.Register({}, {}).IsValid());
	}
	FSimulationLOD LOD(Wheel, 2, KBands);
	const auto H = LOD.Register({ 2, 7 }, { { -1, -1, -1 }, { 1, 1, 1 } });
	MAHO_TEST_REQUIRE(Context, H.IsValid() && LOD.Band(H) == 2u);
	MAHO_TEST_CHECK(Context, !LOD.Register({}, {}, { EAdvanceType::EventDriven }).IsValid());
	const auto Enter = [&](double Z, FIndex Band)
	{
		return LOD.SetInterest({ 0, 0, Z }) && LOD.Band(H) == Band;
	};
	MAHO_TEST_REQUIRE(Context, Enter(6, 1) && Enter(8, 1) && Enter(8.1, 2) && Enter(7, 2));
	MAHO_TEST_REQUIRE(Context, Enter(-3, 0) && Enter(-4, 0) && Enter(-4.1, 1) && Enter(-4, 1));
	MAHO_TEST_REQUIRE(Context, Enter(-4, 1) && !LOD.Stats().NodeVisits && !LOD.Stats().Reevaluated);
	MAHO_TEST_REQUIRE(Context, LOD.Promote(H, 0) && Enter(1e12, 0) && LOD.ClearPromotion(H) && LOD.Band(H) == 2u);
	MAHO_TEST_CHECK(Context, !LOD.Promote(H, 2) && !LOD.SetBounds(H, { { 1, 0, 0 }, {} }));
	const FVec3d Far{ 0, 0, 1e12 };
	MAHO_TEST_REQUIRE(Context, LOD.SetBounds(H, { Far, Far }) && LOD.Band(H) == 0u && LOD.Stats().Reevaluated == 1);
	MAHO_TEST_REQUIRE(Context, LOD.ClearInterest() && LOD.Band(H) == 2u);
	MAHO_TEST_REQUIRE(Context, Wheel.QueueEvent(H, 2, 8, 19).IsValid() && !LOD.Cancel(H));
	MAHO_TEST_REQUIRE(Context, LOD.Wake(H) && Wheel.Prepare(1) && Wheel.Due().size() == 1);
	MAHO_TEST_CHECK(Context, !LOD.SetInterest(Far) && !LOD.SetBounds(H, {}) && !LOD.Promote(H, 0) && !LOD.Cancel(H));
	MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && LOD.SetInterest(Far) && Wheel.Prepare(2));
	MAHO_TEST_REQUIRE(Context, Wheel.Due().size() == 1 && Wheel.Due()[0].LastStep == 1 && Wheel.Due()[0].bEvent);
	MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && LOD.Cancel(H));
	const auto New = LOD.Register({}, {});
	FScheduleKey Key{};
	FStep Last{};
	MAHO_TEST_REQUIRE(Context, New.Index == H.Index && New.Generation != H.Generation && !Wheel.Describe(H, Key, Last)
		&& !LOD.Band(H) && !LOD.Wake(H) && !LOD.SetBounds(H, {}) && !LOD.Cancel(H)
		&& Wheel.Describe(New, Key, Last) && Key.System == 0 && Key.Group == 0 && Last == 2);
	MAHO_TEST_REQUIRE(Context, LOD.SetInterest({}) && LOD.Band(New) == 0u);
	// Without the overdue wake, phase zero at periods 2 and 5 would
	// only run on even multiples of 5 under this alternating input.
	bool bCaughtUp = false;
	for (FStep Step = 3; Step < 500; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, LOD.SetInterest({ Step % 2 ? 0.0 : 4.0, 0, 0 }) && Wheel.Prepare(Step));
		if (!Wheel.Due().empty())
		{
			Last = Step;
			bCaughtUp |= Wheel.Due().front().bWake;
		}
		MAHO_TEST_CHECK(Context, Step - Last < 5);
		MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge());
	}

	MAHO_TEST_REQUIRE(Context, bCaughtUp && Wheel.Cancel(New));
	const auto Reused = LOD.Register({ 2, 7 }, { Far, Far });
	MAHO_TEST_REQUIRE(Context, Reused.Index == New.Index && LOD.SetInterest(Far)
		&& LOD.Stats().Candidates == 1 && LOD.Band(Reused) == 0u);

	const FSimulationBand Wide[] = { { 1e200, 1e200, 1 } };
	FSimulationSchedule W(1, 1);
	FSimulationLOD Huge(W, 1, Wide);
	const auto Origin = Huge.Register({}, {});
	MAHO_TEST_CHECK(Context, Huge.SetInterest({ 1e200, 1e200, 0 }) && Huge.Band(Origin) == 1u
		&& Huge.SetInterest({ 1e200, 0, 0 }) && Huge.Band(Origin) == 0u);

	FSimulationSchedule Tail(2, 5, 0, (std::numeric_limits<FStep>::max)() - 1);
	const FSimulationBand Edges[] = { { 1, 1, 1 }, { 2, 2, 2 } };
	FSimulationLOD Terminal(Tail, 2, Edges);
	const auto First = Terminal.Register({ 0, 2 }, {});
	const auto Second = Terminal.Register({}, { { 2, 0, 0 }, { 2, 0, 0 } });
	// Phase zero would require two more steps at the end of time.
	MAHO_TEST_REQUIRE(Context, First.IsValid() && Second.IsValid() && !Tail.CanSetRate(Second, { 2 }));
	MAHO_TEST_CHECK(Context, !Terminal.SetInterest({}) && Terminal.Band(First) == 2u && !Terminal.Stats().RateChanges);
}

void CheckOracle(FContext& Context)
{
	constexpr FIndex N = 251;
	std::array<FBox3d, N> Boxes{};
	std::array<FScheduleHandle, N> Handles{};
	std::array<FIndex, N> Expected{};
	Expected.fill(2);
	FSimulationSchedule Wheel(N, 5);
	FSimulationLOD LOD(Wheel, N, KBands);
	for (FIndex I = 0; I < N; ++I)
	{
		const FVec3d P{ double(I % 13), double(I / 13 % 7), double(I / 91) };
		Boxes[I] = { P, P + FVec3d{ 0.35, 0.65, 1.5 } };
		Handles[I] = LOD.Register({ 6, I }, Boxes[I]);
		MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
	}
	const auto Classify = [&](FIndex I, FVec3d P)
	{
		const auto D = Boxes[I].DistanceTo(P);
		const auto Previous = Expected[I];
		if (D <= (Previous == 0 ? 3.0 : 2.0)) { Expected[I] = 0; }
		else if (D <= (Previous <= 1 ? 7.0 : 5.0)) { Expected[I] = 1; }
		else { Expected[I] = 2; }
	};
	FVec3d Point{};
	for (FIndex Pass = 0; Pass < 500; ++Pass)
	{
		if (Pass)
		{
			const auto I = Pass % N;
			Boxes[I].Min.Z -= 1;
			Classify(I, Point);
			MAHO_TEST_REQUIRE(Context, LOD.SetBounds(Handles[I], Boxes[I]));
		}
		Point = { double(Pass % 19), double(Pass * 3 % 11), double(Pass * 7 % 13) };
		MAHO_TEST_REQUIRE(Context, LOD.SetInterest(Point));
		for (FIndex I = 0; I < N; ++I)
		{
			Classify(I, Point);
			MAHO_TEST_REQUIRE(Context, LOD.Band(Handles[I]) == Expected[I]);
		}
	}
}

void CheckMembership(FContext& Context, IECSRegistry& Registry, IECSRegistry& Foreign, bool bReverse)
{
	FSimulationSchedule Wheel(4, 4);
	FScheduledEntities Rows(Wheel, Registry, 4, 9, 6);
	for (FStep I = 1; I <= 3; ++I)
	{
		const auto Id = bReverse ? 4 - I : I;
		const auto Type = Id == 3 ? EAdvanceType::Analytic : EAdvanceType::Fixed;
		MAHO_TEST_REQUIRE(Context, Wheel.Register({ 1, Id }, { 1 }, { Type }).IsValid());
	}
	const auto A = Wheel.Find({ 1, 1 });
	const auto B = Wheel.Find({ 1, 2 });
	const auto C = Wheel.Find({ 1, 3 });
	const auto Other = Wheel.Register({ 2, 1 }, {});
	FPlan Plan(Registry.Query().WithChanged<FValue>(0));
	FPlan Unchanged(Registry.Query().WithChanged<FValue>(1));
	Plan.Reserve(6, 0);
	std::array<FEntity, 7> E{};
	for (auto& Item : E) { Item = Registry.CreateEntity(FValue{}, FWeight{}); }
	MAHO_TEST_REQUIRE(Context, Rows.Add(A, E[0]) && Rows.Add(B, E[1]) && Rows.Add(A, E[2])
		&& Rows.Add(B, E[3]) && Rows.Add(C, E[4]) && Rows.Add(C, E[5]) && Rows.Add(C, E[6]));
	MAHO_TEST_CHECK(Context, !Rows.Add(A, E[0]) && !Rows.Add(B, E[0]) && Rows.Add(Other, E[0]));
	MAHO_TEST_REQUIRE(Context, Rows.Resolve(1, E[0]) == A && Rows.Resolve(2, E[0]) == Other);
	MAHO_TEST_REQUIRE(Context, Wheel.Prepare(1) && !Rows.CanSelect(1) && !Rows.Remove(C, E[6]));
	MAHO_TEST_REQUIRE(Context, !Rows.ForEachSelected(1, Plan, [&](auto...) { MAHO_TEST_CHECK(Context, false); }));
	MAHO_TEST_REQUIRE(Context, Wheel.Abort() && Rows.Remove(C, E[6]) && !Rows.Remove(A, E[1]));
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32));
	const auto Cursor = Registry.ReadChanges({}).Upper;
	const auto Update = [&](const FScheduleWindow& Window, FEntityChunkInfo Info, TWriteSpan<FValue> Values,
		TReadSpan<FWeight> Weights)
	{
		MAHO_TEST_CHECK(Context, Window.IntervalCount() > 0 && !Rows.CanSelect(1));
		MAHO_TEST_REQUIRE(Context, Window.ForEachInterval([&](FStep Start, FStep End)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I) { Values[I].Steps += Weights[I].Scale * (End - Start); }
			return true;
		}));
	};
	Registry.BeginFrame(1);
	const auto Alien = Foreign.CreateEntity(FValue{}, FWeight{});
	FPlan Wrong(Foreign.Query());
	MAHO_TEST_REQUIRE(Context, Alien.Index == E[0].Index && Alien != E[0] && !Rows.Add(A, Alien));
	MAHO_TEST_REQUIRE(Context, Wheel.Prepare(1) && Rows.CanSelect(1) && !Rows.ForEachSelected(1, Wrong, Update)
		&& Rows.ForEachSelected(1, Unchanged, Update) && Rows.Stats().Windows == 2 && !Rows.Stats().Rows
		&& Rows.ForEachSelected(1, Plan, Update));
	MAHO_TEST_CHECK(Context, Rows.Stats().Windows == 2 && Rows.Stats().Ranges == 2 && Rows.Stats().Rows == 6);
	MAHO_TEST_REQUIRE(Context, Rows.ForEachSelected(2, Plan, Update) && Rows.Stats().Rows == 0);
	MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && Registry.PublishChanges());
	const auto Journal = Registry.ReadChanges(Cursor);
	MAHO_TEST_REQUIRE(Context, Journal.Status == EChangeStatusType::Ready && Journal.First.size() + Journal.Second.size() == 6);
	for (const auto Segment : { Journal.First, Journal.Second })
	{
		for (const auto& Record : Segment)
		{
			MAHO_TEST_CHECK(Context, Record.Type == EEntityChangeType::WriteIntent && Record.Component == TypeToken<FValue>());
		}
	}

	// Migrate, destroy, reuse and drop a required column between two runs.
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FMove>(E[1]) && Registry.DestroyEntity(E[2])
		&& Registry.RemoveComponent<FWeight>(E[4]));
	const auto New = Registry.CreateEntity(FValue{}, FWeight{});
	MAHO_TEST_REQUIRE(Context, New.Index == E[2].Index && New != E[2] && !Rows.Resolve(1, E[2]).IsValid()
		&& !Rows.Resolve(1, New).IsValid() && !Rows.Add(B, E[2]));
	Registry.BeginFrame(2);
	MAHO_TEST_REQUIRE(Context, Wheel.Wake(Other) && Wheel.Prepare(2) && Rows.ForEachSelected(1, Plan, Update));
	MAHO_TEST_CHECK(Context, Rows.Stats().InputRows == 6 && Rows.Stats().LocatedRows == 5 && Rows.Stats().Rows == 4);
	MAHO_TEST_REQUIRE(Context, Rows.ForEachSelected(2, Plan, Update) && Rows.Stats().Rows == 1 && Wheel.Acknowledge());
	const auto& Read = std::as_const(Registry);
	MAHO_TEST_CHECK(Context, Read.GetComponent<FValue>(E[0])->Steps == 4 && Read.GetComponent<FValue>(E[1])->Steps == 2
		&& Read.GetComponent<FValue>(E[4])->Steps == 1 && Read.GetComponent<FValue>(New)->Steps == 0);
	MAHO_TEST_REQUIRE(Context, Wheel.Cancel(A));
	const auto Again = Wheel.Register({ 1, 1 }, { 1 });
	MAHO_TEST_CHECK(Context, Again.Index == A.Index && !Rows.Add(Again, New) && !Rows.RemoveGroup(Again));
	MAHO_TEST_REQUIRE(Context, Rows.RemoveGroup(A) && Rows.Add(Again, New) && !Rows.RemoveGroup(A)
		&& Rows.Resolve(1, New) == Again && Rows.Resolve(2, E[0]) == Other);
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
}

template<class TRun>
void WithECS(FContext& Context, TRun Run)
{
	std::latch Ready(1);
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Fixture.Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	Run(*Service);
}

void CheckLOD(FContext& Context)
{
	CheckBands(Context);
	if (!Context.IsAborted()) { CheckOracle(Context); }
	if (Context.IsAborted()) { return; }
	WithECS(Context, [&](IECSService& Service)
	{
		for (const auto Reverse : { false, true })
		{
			auto* Registry = Service.CreateRegistry("LOD");
			auto* Foreign = Service.CreateRegistry("LODForeign");
			MAHO_TEST_REQUIRE(Context, Registry && Foreign);
			CheckMembership(Context, *Registry, *Foreign, Reverse);
			MAHO_TEST_CHECK(Context, Service.DestroyRegistry(Foreign));
			MAHO_TEST_CHECK(Context, Service.DestroyRegistry(Registry));
			if (Context.IsAborted()) { return; }
		}
	});
}

void Measure(FContext& Context, IECSRegistry& Registry, bool bSpread)
{
	constexpr FIndex N = 100000, Active = 10, Warm = 16, Samples = 201;
	constexpr FSimulationBand Bands[] = { { 4.5, 4.75, 1 } };
	std::vector<FEntity> Entities(N);
	for (auto& Entity : Entities)
	{
		Entity = Registry.CreateEntity(FValue{}, FWeight{});
		MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	}
	const auto EntityAt = [&](FIndex I)
	{
		return Entities[bSpread ? (I % Active) * (N / Active) + I / Active : I];
	};
	const auto Before = FMemory::CaptureSnapshot();
	FSimulationSchedule Wheel(N, 1, 0, 0, Active);
	FSimulationLOD LOD(Wheel, N, Bands);
	FScheduledEntities Rows(Wheel, Registry, N, N, Active);
	FPlan Plan(Registry.Query());
	Plan.Reserve(Active, 0);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Active));
	const auto Reserved = FMemory::CaptureSnapshot();
	const auto RegisterStart = FClock::now();
	for (FIndex I = N; I > 0; --I)
	{
		const FVec3d P{ double(I - 1), 0, 0 };
		const auto H = LOD.Register({ 3, I - 1 }, { P, P }, { EAdvanceType::Analytic });
		MAHO_TEST_REQUIRE(Context, H.IsValid() && Rows.Add(H, EntityAt(I - 1)));
	}
	const auto RegisterMs = std::chrono::duration<double, std::milli>(FClock::now() - RegisterStart).count();
	const auto Built = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Built.TotalAllocCount == Reserved.TotalAllocCount);

	const auto Update = [](const FScheduleWindow& Window, FEntityChunkInfo Info, TWriteSpan<FValue> Values,
		TReadSpan<FWeight> Weights)
	{
		for (std::size_t I = 0; I < Info.Count(); ++I)
		{
			Values[I].Steps += Weights[I].Scale * (Window.TargetStep - Window.LastStep);
		}
	};
	std::array<double, Samples> Ns{}, InterestNs{};
	std::array<FStep, Active + 1> Expected{};
	std::size_t Nodes = 0, Candidates = 0;
	FMemorySnapshot StartMemory{};
	for (FIndex I = 0; I < Warm + Samples; ++I)
	{
		if (I == Warm) { StartMemory = FMemory::CaptureSnapshot(); }
		const auto Step = I + 1;
		const auto Offset = I % 2;
		const auto Start = FClock::now();
		Registry.BeginFrame(Step);
		MAHO_TEST_REQUIRE(Context, LOD.SetInterest({ 4.5 + Offset, 0, 0 }));
		const auto Moved = FClock::now();
		MAHO_TEST_REQUIRE(Context, Wheel.Prepare(Step) && Rows.ForEachSelected(3, Plan, Update)
			&& Registry.PublishChanges() && Wheel.Acknowledge());
		const auto End = FClock::now();
		for (FIndex J = Offset; J < Offset + Active; ++J) { Expected[J] = Step; }
		if (I < Warm) { continue; }
		Ns[I - Warm] = std::chrono::duration<double, std::nano>(End - Start).count();
		InterestNs[I - Warm] = std::chrono::duration<double, std::nano>(Moved - Start).count();
		const auto& Stats = Rows.Stats();
		const auto& Edits = LOD.Stats();
		Nodes = (std::max)(Nodes, Edits.NodeVisits);
		Candidates = (std::max)(Candidates, Edits.Candidates);
		MAHO_TEST_REQUIRE(Context, Edits.Reevaluated == 2 && Edits.RateChanges == 2
			&& Wheel.Stats().TimerVisits == Active && Stats.InputRows == Active && Stats.LocatedRows == Active
			&& Stats.Rows == Active && Stats.Windows == 2 && Stats.Ranges == (bSpread ? Active : 2u)
			&& Stats.BoundChunks == Stats.Ranges);
	}
	const auto EndMemory = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, StartMemory.TotalAllocCount == EndMemory.TotalAllocCount
		&& StartMemory.TotalCurrentBytes == EndMemory.TotalCurrentBytes && Nodes < N && Candidates == 2);
	for (FIndex I = 0; I < N; ++I)
	{
		const auto* Value = std::as_const(Registry).GetComponent<FValue>(EntityAt(I));
		MAHO_TEST_REQUIRE(Context, Value && Value->Steps == (I <= Active ? Expected[I] : 0));
	}
	std::sort(Ns.begin(), Ns.end());
	std::sort(InterestNs.begin(), InterestNs.end());
	Context.Report(std::format("lod groups={} spread={} samples={} nodesMax={} candidatesMax={} rateChanges={} timers={}"
		" windows={} chunks={} ranges={} rows={} registerMs={:.3f} allocs={} indexBytes={} scheduleBytes={} memberBytes={}"
		" planBytes={} liveDeltaBytes={} peakBytes={} interestP99Ns={:.0f} stepP50Ns={:.0f} stepP99Ns={:.0f} maxNs={:.0f}",
		N, bSpread, Samples, Nodes, Candidates, LOD.Stats().RateChanges, Wheel.Stats().TimerVisits,
		Rows.Stats().Windows, Rows.Stats().BoundChunks, Rows.Stats().Ranges, Rows.Stats().Rows, RegisterMs,
		EndMemory.TotalAllocCount - StartMemory.TotalAllocCount, LOD.Stats().ReservedBytes, Wheel.Stats().ReservedBytes,
		Rows.Stats().ReservedBytes, Plan.Stats().ReservedBytes, EndMemory.TotalCurrentBytes - Before.TotalCurrentBytes,
		EndMemory.TotalPeakBytes, InterestNs[198], Ns[100], Ns[198], Ns.back()));

	// Keep the hot world, then independently exercise a cross-archetype move
	// and same-slot replacement. Neither operation can reuse a stored row.
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FMove>(EntityAt(1)) && Registry.DestroyEntity(EntityAt(2)));
	const auto Replacement = Registry.CreateEntity(FValue{}, FWeight{});
	MAHO_TEST_REQUIRE(Context, Replacement.Index == EntityAt(2).Index && Replacement != EntityAt(2));
	MAHO_TEST_REQUIRE(Context, Wheel.Prepare(Wheel.CompletedStep() + 1) && Rows.ForEachSelected(3, Plan, Update));
	MAHO_TEST_CHECK(Context, Rows.Stats().InputRows == Active && Rows.Stats().LocatedRows == Active - 1
		&& Rows.Stats().Rows == Active - 1 && std::as_const(Registry).GetComponent<FValue>(Replacement)->Steps == 0
		&& std::as_const(Registry).GetComponent<FValue>(EntityAt(1))->Steps == Warm + Samples + 1);
	MAHO_TEST_REQUIRE(Context, Wheel.Acknowledge() && Registry.PublishChanges());
}

void CheckLODScale(FContext& Context)
{
	WithECS(Context, [&](IECSService& Service)
	{
		for (const auto Spread : { false, true })
		{
			auto* Registry = Service.CreateRegistry("LODScale");
			MAHO_TEST_REQUIRE(Context, Registry);
			Measure(Context, *Registry, Spread);
			MAHO_TEST_CHECK(Context, Service.DestroyRegistry(Registry));
			if (Context.IsAborted()) { return; }
		}
	});
}
} // namespace

MAHO_TEST_CASE("World.SimulationLOD", CheckLOD)
MAHO_TEST_CASE("World.SimulationLODScale", CheckLODScale)
