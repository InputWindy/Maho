/// @file CPU cost of repeating the same character queries through selected ECS columns.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityBatches.h>
#include <GameWorld/CharacterMotion.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KRows = 100'000;
#if defined(_DEBUG)
constexpr std::size_t KWarm = 2, KSamples = 6;
#else
constexpr std::size_t KWarm = 6, KSamples = 102;
#endif
constexpr FEntityGuid KFloor{ 1, 1 }, KWall{ 1, 2 };
constexpr FCharacterConfig KConfig{ 0.25f, 0.5f, 1, 0, 9, 0, KPi / 4 };
constexpr FCharacterMotionInput KRates{ { 2, -4, 0 }, { 6, 0, 0 }, { 1, 0, 0 } };

struct FLaunch { FVec3 Center; };
struct FOutput
{
	FVec3d Center{};
	double Air{};
	std::uint32_t Sweeps{}, Visits{};
	bool Valid{}, Blocked{};
	bool operator==(const FOutput&) const = default;
};

FLaunch Initial(std::size_t I)
{
	return { { 0, 1.25f + static_cast<float>(I % 4) * 0.5f, static_cast<float>(I) / 65536 } };
}

FOutput Solve(FCharacterMotion& Solver, const FSpatialIndex& Index, FLaunch Start, std::uint32_t Visits)
{
	FCharacterMotionState State{ Start.Center };
	const auto Hit = Solver.Step(Index, KConfig, State, KRates, 1);
	const bool Valid = Hit.Completed() && State.Mode == ECharacterMotionMode::Ground && Hit.Segments == 2
		&& Hit.Landing == KFloor && Hit.Support == KFloor && Hit.Counters.ExactTests > 0
		&& Hit.AirSeconds + Hit.GroundSeconds == 1 && !Hit.RemainingSeconds && !Hit.StoppedSeconds;
	return { FVec3d::FromFloat(State.Center), Hit.AirSeconds, Hit.Sweeps, Visits, Valid, Hit.Blocker == KWall };
}

using FTimes = std::array<std::uint64_t, KSamples>;
struct FTrial
{
	FWorkerPool& Pool;
	FTaskSystem Tasks;
	TEntityBatches<TWrite<FOutput>, TRead<FLaunch>> Plan;
	FColumnBatchPolicy Policy;
	std::vector<FCharacterMotion> Solvers;
	FTimes Total{}, Prepare{}, Submit{}, Wait{}, Inline{}, FrameAllocs{};
	std::uint64_t Allocations{}, Frees{}, AdvanceAllocations{}, AdvanceFrees{};

	FTrial(FWorkerPool& Workers, IECSRegistry& R, std::size_t Cap)
		: Pool(Workers), Tasks(Pool), Plan(R.Query()), Policy{ 128, Cap },
		  Solvers(Cap == 1 ? 1 : Pool.GetParallelSlotCount()) {}

	bool Run(IECSRegistry& R, const FSpatialIndex& Index, std::span<const FActiveEntity> Rows, std::size_t Sample)
	{
		const auto Kernel = [&](FEntityChunkInfo Info, TWriteSpan<FOutput> Out, TReadSpan<FLaunch> Input)
		{
			// One scratch per concurrent executor, including the helping submitter.
			// No nested waits or submits. The same slot can safely run later batches.
			auto& Solver = Solvers[Policy.MaxTasks == 1 ? 0 : Pool.GetCurrentParallelSlot()];
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				Out[I] = Solve(Solver, Index, Input[I], Out[I].Visits + 1);
			}
		};

		FColumnBatchTimings Times{};
		const auto FrameStart = FMemory::CaptureSnapshot();
		Tasks.Advance(Tasks.Frame() + 1);
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		R.BeginFrame(R.GetCurrentFrame() + 1);
		const bool Ok = Plan.RunSelected(Tasks, "CharacterMotion", Policy, Rows, Kernel, {}, &Times)
			&& R.PublishChanges();
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		if (Sample >= KWarm)
		{
			const auto S = Sample - KWarm;
			Total[S] = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count());
			Prepare[S] = Times.PrepareNs;
			Submit[S] = Times.SubmitNs;
			Wait[S] = Times.WaitNs;
			Inline[S] = Times.InlineNs;
			FrameAllocs[S] = After.TotalAllocCount - Before.TotalAllocCount;
			Allocations += FrameAllocs[S];
			Frees += After.TotalFreeCount - Before.TotalFreeCount;
			AdvanceAllocations += Before.TotalAllocCount - FrameStart.TotalAllocCount;
			AdvanceFrees += Before.TotalFreeCount - FrameStart.TotalFreeCount;
		}
		const auto& M = Plan.Stats();
		const bool Parallel = Policy.MaxTasks > 1 && Rows.size() > Policy.RowsPerTask;
		return Ok && M.Rows == Rows.size() && M.Batches <= Policy.MaxTasks
			&& (Parallel ? M.WorkerTasks > 1 && M.WorkerTasks == M.Batches && M.JoinTasks == 1
				: !M.WorkerTasks && !M.JoinTasks && M.Batches == (Rows.empty() ? 0u : 1u));
	}

	void Report(FContext& C, std::size_t SelectionBytes, std::uint64_t Sweeps)
	{
		for (auto* Times : { &Total, &Prepare, &Submit, &Wait, &Inline, &FrameAllocs })
		{
			std::sort(Times->begin(), Times->end());
		}
		const auto& M = Plan.Stats();
		// TaskSystem.h:81-99,254-289,347-358. Each frame starts with an empty
		// handle vector. Measure its growth separately on this STL, outside timing.
		std::vector<FTaskHandle> Handles;
		std::size_t Growths{};
		while (Handles.size() < M.WorkerTasks + M.JoinTasks)
		{
			if (Handles.size() == Handles.capacity()) { ++Growths; }
			Handles.push_back({});
		}
		constexpr auto Median = (KSamples - 1) / 2;
		C.Report(std::format("motion rows={} selected={} path={} pool={} cap={} chunks={} ranges={} batches={} tasks={} joins={}"
			" sweeps={} warm={} samples={} p50Ns={} p99Ns={} maxNs={} prepP50Ns={} submitP50Ns={} waitP50Ns={} inlineP50Ns={}"
			" planBytes={} selectionBytes={} solverBytes={} allocs={} frees={} advanceAllocs={} advanceFrees={}"
			" allocsP50={} handleVectorGrowths={}",
			KRows, M.Rows, Policy.MaxTasks == 1 ? "inline" : "batched", Pool.GetWorkerCount(), Policy.MaxTasks,
			M.BoundChunks, M.Ranges, M.Batches, M.WorkerTasks, M.JoinTasks, Sweeps, KWarm, KSamples,
			Total[Median], Total[(KSamples * 99 + 99) / 100 - 1], Total.back(),
			Prepare[Median], Submit[Median], Wait[Median], Inline[Median],
			M.ReservedBytes, SelectionBytes, Solvers.capacity() * sizeof(FCharacterMotion),
			Allocations, Frees, AdvanceAllocations, AdvanceFrees, FrameAllocs[Median], Growths));
	}
};

void Compare(FContext& C, IECSRegistry& R, const FSpatialIndex& Index, FWorkerPool& One, FWorkerPool& Four,
	const std::vector<FEntity>& Actors, std::vector<FOutput>& Expected, std::size_t Active)
{
	// One row per stratum, with four different landing times. Each row's
	// immutable start is replayed every sample, never the previous result.
	std::vector<FActiveEntity> Rows(Active);
	const auto Stride = Active ? KRows / Active : 0;
	const auto Id = [Stride](std::size_t I) { return I * Stride + I % 4; };
	FCharacterMotion Reference;
	std::uint64_t Sweeps{};
	for (std::size_t I = 0; I < Active; ++I)
	{
		const auto J = Id(I);
		Rows[I].Entity = Actors[J];
		MAHO_TEST_REQUIRE(C, R.LocateEntity(Actors[J], Rows[I].Location));
		auto& Out = Expected[J];
		const auto Start = Initial(J);
		Out = Solve(Reference, Index, Start, Out.Visits);
		const double Time = (Start.Center.Y - 0.75) / 4;
		const double X = Time * 3 + (1 - Time) * 7;
		MAHO_TEST_REQUIRE(C, Out.Valid && Out.Sweeps && Out.Air == Time && Out.Blocked == (X > 5.75)
			&& std::abs(Out.Center.X - (std::min)(X, 5.75)) < 1e-5 && std::abs(Out.Center.Y - 0.75) < 1e-5
			&& Out.Center.Z == Start.Center.Z);
		Sweeps += Out.Sweeps;
	}

	// Hold the data and pool fixed while varying fan-out at 10k rows.
	FTrial Direct(One, R, 1), Single(One, R, 8), Parallel(Four, R, 8);
	FTrial Two(Four, R, 2), FourTasks(Four, R, 4), Sixteen(Four, R, 16);
	std::array Paths{ &Direct, &Single, &Parallel, &Two, &FourTasks, &Sixteen };
	auto Trials = std::span{ Paths }.first(Active == 10000 ? 6u : 3u);
	const auto& View = std::as_const(R);
	for (std::size_t Sample = 0; Sample < KWarm + KSamples; ++Sample)
	{
		for (auto* Trial : Trials)
		{
			MAHO_TEST_REQUIRE(C, Trial->Run(R, Index, Rows, Sample));
			std::uint64_t Executed{};
			for (std::size_t I = 0; I < Active; ++I)
			{
				const auto* Result = View.GetComponent<FOutput>(Rows[I].Entity);
				auto& Wanted = Expected[Id(I)];
				++Wanted.Visits;
				MAHO_TEST_REQUIRE(C, Result && *Result == Wanted);
				Executed += Result->Sweeps;
			}
			MAHO_TEST_REQUIRE(C, Executed == Sweeps);
		}
		std::rotate(Trials.begin(), Trials.begin() + 1, Trials.end());
	}
	for (std::size_t I = 0; I < Actors.size(); ++I)
	{
		const auto* Result = View.GetComponent<FOutput>(Actors[I]);
		MAHO_TEST_REQUIRE(C, Result && *Result == Expected[I]);
	}
	for (auto* Trial : Trials) { Trial->Report(C, Rows.capacity() * sizeof(FActiveEntity), Sweeps); }
}

void EvolutionBatches(FContext& C)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service);
	auto* R = Service->CreateRegistry("MotionBatches");
	MAHO_TEST_REQUIRE(C, R);
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{
		FSpatialShape::Box(KFloor, { -20, -1, -20 }, { 20, 0, 20 }),
		FSpatialShape::Box(KWall, { 6, 0, -10 }, { 6.1f, 5, 10 }) }));
	std::vector<FEntity> Actors(KRows);
	std::vector<FOutput> Expected(KRows);
	for (std::size_t I = 0; I < KRows; ++I)
	{
		Actors[I] = R->CreateEntity(Initial(I), FOutput{});
		MAHO_TEST_REQUIRE(C, Actors[I].IsValid());
	}
	MAHO_TEST_REQUIRE(C, R->ConfigureChanges(KRows) && R->PublishChanges());
	FWorkerPool Four(4);
	auto& One = *Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(C, One.GetWorkerCount() == 1 && Four.GetWorkerCount() == 4);
	C.Report("BeginFrame through RunSelected and PublishChanges. Excludes Advance, selection setup and validation. "
		"Wait includes help. Counts per step, FMemory deltas summed over timed samples. Grain 128.");
	for (const auto Active : { 0u, 10u, 1000u, 10000u })
	{
		Compare(C, *R, Index, One, Four, Actors, Expected, Active);
		if (C.IsAborted()) { break; }
	}
	MAHO_TEST_REQUIRE(C, Service->DestroyRegistry(R));
}
} // namespace

MAHO_TEST_CASE("World.EvolutionBatches", EvolutionBatches)
