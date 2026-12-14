/// @file Interleaved 05d / 05f CPU costs for the same stable world and write contract.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskSystem.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityBatches.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <numeric>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KWarmup = 10;
constexpr std::size_t KSamples = 120; // Every permutation of the five paths, once.
constexpr std::size_t KSpread = 10;
constexpr auto KName = "BatchScale";

struct FPosition { std::uint32_t X; };
struct FVelocity { std::uint32_t X; };
using FSync = TEntityColumns<TWrite<FPosition>, TRead<FVelocity>>;
using FParallel = TEntityBatches<TWrite<FPosition>, TRead<FVelocity>>;

struct FScenario
{
	std::size_t Rows;
	std::uint32_t Rounds;
	bool bSparse = false;

	[[nodiscard]] bool Includes(std::size_t I) const { return !bSparse || I % (Rows / KSpread) == 0; }
	[[nodiscard]] std::size_t Targets() const { return bSparse ? KSpread : Rows; }
};

// Synthetic dependent arithmetic on the immutable input. The odd increment
// makes every selected row observable, including after unsigned wraparound.
std::uint32_t Increment(std::uint32_t Value, std::uint32_t Rounds)
{
	for (std::uint32_t I = 0; I < Rounds; ++I)
	{
		Value = (Value ^ (Value >> 13)) * 0x9e3779b1u;
	}
	return Value | 1u;
}

struct FKernel
{
	std::uint32_t Rounds;

	// Benchmark only. Keep the per-range call boundary identical on the
	// synchronous and scheduled paths. The inner loop can still inline Increment.
#if defined(_MSC_VER)
	__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
	__attribute__((noinline))
#endif
	void operator()(FEntityChunkInfo Info, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V) const
	{
		for (std::size_t I = 0; I < Info.Count(); ++I)
		{
			P[I].X += Increment(V[I].X, Rounds);
		}
	}
};

enum class EPathType { Sync, Chunk, Four, Sixteen, Capped };
constexpr std::array KPaths{ "sync", "chunk", "x4", "x16", "capped" };

struct FSamples
{
	std::array<std::uint64_t, KSamples> Step{}, Prepare{}, Submit{}, Wait{}, Inline{};
	std::uint64_t Allocs = 0;
	std::uint64_t Frees = 0;
	std::uint64_t AdvanceAllocs = 0;
	std::uint64_t AdvanceFrees = 0;

	void Add(std::size_t Index, std::uint64_t Ns, const FColumnBatchTimings& Times,
		const FMemorySnapshot& Before, const FMemorySnapshot& After)
	{
		Step[Index] = Ns;
		Prepare[Index] = Times.PrepareNs;
		Submit[Index] = Times.SubmitNs;
		Wait[Index] = Times.WaitNs;
		Inline[Index] = Times.InlineNs;
		Allocs += After.TotalAllocCount - Before.TotalAllocCount;
		Frees += After.TotalFreeCount - Before.TotalFreeCount;
	}
};

struct FTraceSample
{
	std::uint64_t StepNs = 0;
	std::int64_t WorkSumUs = 0;
	std::int64_t WorkMaxUs = 0;
	std::int64_t JoinUs = 0;

	// ParallelFor submits one empty join last. Check its fan-in independently
	// of any ledger edges from earlier frames, then match executions by ID.
	bool Check(const FTaskTrace& Trace, std::size_t Workers, std::size_t Joins, std::uint64_t Frame)
	{
		const auto Capture = Trace.GetCaptureStatus();
		if (!Capture.bCompleted || Capture.bTruncated || Capture.NodeCount != Workers + Joins)
		{
			return false;
		}
		std::vector<FTaskTraceNodeRecord> Nodes;
		std::vector<FTaskTraceEdgeRecord> Edges;
		std::vector<FTaskTraceSpanRecord> Spans;
		Trace.CopyNodeRecords(Nodes);
		Trace.CopyEdgeRecords(Edges);
		Trace.CopySpanRecords(Spans);
		if (Nodes.size() != Workers + Joins || std::count_if(Spans.begin(), Spans.end(), [](const auto& Span)
			{ return Span.Category == ETraceSpanCategoryType::Task; }) != static_cast<std::ptrdiff_t>(Nodes.size()))
		{
			return false;
		}
		for (const auto& Node : Nodes)
		{
			const auto Match = [&](const auto& Span)
			{
				return Span.Category == ETraceSpanCategoryType::Task && Span.Id == Node.Id;
			};
			const auto It = std::find_if(Spans.begin(), Spans.end(), Match);
			if (Node.Frame != Frame || Node.Name != KName || It == Spans.end() || It->Frame != Frame
				|| It->DurationUs < 0 || std::find_if(It + 1, Spans.end(), Match) != Spans.end())
			{
				return false;
			}
			if (Node.Id == Nodes.back().Id)
			{
				JoinUs = It->DurationUs;
				continue;
			}
			if (std::count_if(Edges.begin(), Edges.end(), [&](const auto& Edge)
				{ return Edge.FromId == Node.Id && Edge.ToId == Nodes.back().Id; }) != 1)
			{
				return false;
			}
			WorkSumUs += It->DurationUs;
			WorkMaxUs = std::max(WorkMaxUs, It->DurationUs);
		}
		return true;
	}
};

struct FTrial
{
	IECSRegistry& Registry;
	FTaskSystem Tasks;
	FScenario Case;
	EPathType Path;
	std::vector<FEntity> Handles;
	std::vector<FActiveEntity> Selection;
	FSync Sync;
	FParallel Parallel;
	FColumnBatchPolicy Policy{};
	FChangeCursor Cursor{};
	std::size_t BoundChunks = 0;
	std::size_t Batches = 0;
	std::size_t WorkerTasks = 0;
	std::size_t JoinTasks = 0;
	FSamples Samples;
	FTraceSample Traced;

	FTrial(IECSRegistry& InRegistry, FWorkerPool& Pool, FScenario InCase, EPathType InPath)
		: Registry(InRegistry), Tasks(Pool), Case(InCase), Path(InPath), Handles(Case.Rows)
		, Sync(Registry.Query()), Parallel(Registry.Query()) {}

	void Initialize(Test::FCaseContext& Context)
	{
		for (std::size_t I = 0; I < Handles.size(); ++I)
		{
			const auto Value = static_cast<std::uint32_t>(I);
			Handles[I] = Registry.CreateEntity(FPosition{ Value }, FVelocity{ 2 * Value + 1 });
			MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
			if (Case.bSparse && Case.Includes(I))
			{
				FChangeLocation Location{};
				MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Handles[I], Location));
				Selection.push_back({ Handles[I], Location });
			}
		}

		// Derive the grain from the real packed layout. Each spread target
		// occupies a distinct chunk, so both layouts have one range per hit.
		std::vector<FEntityChunkView> Chunks;
		Registry.QueryChunksRaw({}, Chunks);
		MAHO_TEST_REQUIRE(Context, !Chunks.empty());
		const auto Width = Case.bSparse ? std::size_t{ 1 } : Chunks.front().Count();
		BoundChunks = Case.bSparse ? Selection.size() : Chunks.size();
		if (Case.bSparse)
		{
			MAHO_TEST_REQUIRE(Context, Selection.size() == KSpread && Chunks.size() > KSpread);
		}
		if (Path != EPathType::Sync)
		{
			const std::size_t Grain = Path == EPathType::Four ? 4 * Width : Path == EPathType::Sixteen ? 16 * Width : 1;
			Policy = { Grain, Path == EPathType::Capped ? 4 : Case.Targets() };
			const auto Target = std::max(Grain, (Case.Targets() + Policy.MaxTasks - 1) / Policy.MaxTasks);
			const auto ChunksPerTask = (Target + Width - 1) / Width;
			Batches = (BoundChunks + ChunksPerTask - 1) / ChunksPerTask;
			WorkerTasks = Batches > 1 ? Batches : 0;
			JoinTasks = WorkerTasks != 0 ? 1 : 0;
		}
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(BoundChunks));
		Cursor = Registry.ReadChanges({}).Upper;
	}

	bool Run(std::size_t Step)
	{
		const bool bMeasure = Step > KWarmup && Step <= KWarmup + KSamples;
		FColumnBatchTimings Times{};
		const FKernel Body{ Case.Rounds };
		const auto FrameStart = FMemory::CaptureSnapshot();
		Tasks.Advance(Step);
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		Registry.BeginFrame(Step);
		const bool bUpdated = Path == EPathType::Sync
			? (Case.bSparse ? Sync.ForEachSelected(Selection, Body) : Sync.ForEachChunk(Body))
			: (Case.bSparse ? Parallel.RunSelected(Tasks, KName, Policy, Selection, Body, {}, &Times)
				: Parallel.RunChunks(Tasks, KName, Policy, Body, {}, &Times));
		const bool bPublished = Registry.PublishChanges();
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		const auto Ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count());
		if (bMeasure)
		{
			Samples.AdvanceAllocs += Before.TotalAllocCount - FrameStart.TotalAllocCount;
			Samples.AdvanceFrees += Before.TotalFreeCount - FrameStart.TotalFreeCount;
			Samples.Add(Step - KWarmup - 1, Ns, Times, Before, After);
		}
		else if (Step > KWarmup)
		{
			Traced.StepNs = Ns;
		}

		const auto Window = Registry.ReadChanges(Cursor);
		Cursor = Window.Upper;
		if (!bUpdated || !bPublished || Window.Status != EChangeStatusType::Ready
			|| Window.First.size() + Window.Second.size() != BoundChunks)
		{
			return false;
		}
		if (!bMeasure)
		{
			const auto Type = Case.bSparse ? EEntityChangeType::WriteIntent : EEntityChangeType::ColumnIntent;
			for (const auto Records : { Window.First, Window.Second })
			{
				for (const auto& Record : Records)
				{
					if (Record.Type != Type || Record.Component != TypeToken<FPosition>())
					{
						return false;
					}
				}
			}
		}
		const auto Matches = [&](const auto& Stats)
		{
			return Stats.Rows == Case.Targets() && Stats.BoundChunks == BoundChunks && Stats.Ranges == BoundChunks;
		};
		if (Path == EPathType::Sync)
		{
			return Matches(Sync.Stats());
		}
		const auto& Stats = Parallel.Stats();
		return Matches(Stats) && Stats.Batches == Batches && Stats.WorkerTasks == WorkerTasks
			&& Stats.JoinTasks == JoinTasks;
	}

	bool Verify() const
	{
		const auto& View = Registry;
		for (std::size_t I = 0; I < Handles.size(); ++I)
		{
			const auto* Position = View.GetComponent<FPosition>(Handles[I]);
			const auto* Velocity = View.GetComponent<FVelocity>(Handles[I]);
			const auto Initial = static_cast<std::uint32_t>(I);
			const auto Input = 2 * Initial + 1;
			const auto Steps = Case.Includes(I) ? static_cast<std::uint32_t>(KWarmup + KSamples + 1) : 0u;
			if (!Position || !Velocity || Velocity->X != Input
				|| Position->X != Initial + Steps * Increment(Input, Case.Rounds))
			{
				return false;
			}
		}
		return true;
	}

	void Report(Test::FCaseContext& Context, std::uint32_t Workers, const FMemorySnapshot& Process)
	{
		for (auto* Series : { &Samples.Step, &Samples.Prepare, &Samples.Submit, &Samples.Wait, &Samples.Inline })
		{
			std::sort(Series->begin(), Series->end());
		}
		constexpr std::size_t P50 = KSamples / 2 - 1;
		constexpr std::size_t P99 = (KSamples * 99 + 99) / 100 - 1;
		const auto Reserved = Path == EPathType::Sync ? Sync.Stats().ReservedBytes : Parallel.Stats().ReservedBytes;
		const auto& Step = Samples.Step;
		Context.Report(std::format("batchScale workers={} rows={} selected={} rounds={} path={}"
			" boundChunks={} ranges={} batches={} workerTasks={} joinTasks={} samples={} advance=excluded"
			" stepP50Ns={} stepP99Ns={} stepMaxNs={} stepMeanNs={:.2f} perRowNs={:.3f}"
			" prepareP50Ns={} submitP50Ns={} waitP50Ns={} inlineP50Ns={}"
			" allocs={} frees={} advanceAllocs={} advanceFrees={} reservedBytes={} processLiveBytes={} processPeakBytes={}"
			" traceStepNs={} workSumUs={} workMaxUs={} joinUs={}",
			Workers, Case.Rows, Case.Targets(), Case.Rounds, KPaths[static_cast<std::size_t>(Path)],
			BoundChunks, BoundChunks, Batches, WorkerTasks, JoinTasks, KSamples,
			Step[P50], Step[P99], Step.back(), std::accumulate(Step.begin(), Step.end(), 0.0) / KSamples,
			static_cast<double>(Step[P50]) / static_cast<double>(Case.Targets()),
			Samples.Prepare[P50], Samples.Submit[P50], Samples.Wait[P50], Samples.Inline[P50],
			Samples.Allocs, Samples.Frees, Samples.AdvanceAllocs, Samples.AdvanceFrees,
			Reserved, Process.TotalCurrentBytes, Process.TotalPeakBytes,
			Traced.StepNs, Traced.WorkSumUs, Traced.WorkMaxUs, Traced.JoinUs));
	}
};

void Compare(Test::FCaseContext& Context, IECSService& Service, FWorkerPool& Pool, FScenario Case)
{
	std::array<std::unique_ptr<FTrial>, KPaths.size()> Trials{};
	for (std::size_t I = 0; I < Trials.size(); ++I)
	{
		auto* Registry = Service.CreateRegistry("BatchScale");
		MAHO_TEST_REQUIRE(Context, Registry != nullptr);
		Trials[I] = std::make_unique<FTrial>(*Registry, Pool, Case, static_cast<EPathType>(I));
		Trials[I]->Initialize(Context);
		if (Context.IsAborted())
		{
			return;
		}
	}

	auto& Trace = GetTaskTrace();
	MAHO_TEST_REQUIRE(Context, !Trace.IsEnabled());
	std::array Order{ 0u, 1u, 2u, 3u, 4u };
	for (std::size_t Step = 1; Step <= KWarmup + KSamples; ++Step)
	{
		for (const auto I : Order)
		{
			MAHO_TEST_REQUIRE_MSG(Context, Trials[I]->Run(Step),
				std::format("rows={} rounds={} path={} step={}", Case.Rows, Case.Rounds, KPaths[I], Step));
		}
		(void)std::next_permutation(Order.begin(), Order.end());
	}
	const auto Process = FMemory::CaptureSnapshot();

	// A separate capture per path after all timed steps. Do not add CPU spans
	// to the wall clock. The waiting caller can execute work too.
	constexpr auto ExtraStep = KWarmup + KSamples + 1;
	for (auto& Trial : Trials)
	{
		Trace.BeginCaptureWindow({});
		const bool bRan = Trial->Run(ExtraStep);
		Trace.StopCaptureWindow();
		MAHO_TEST_REQUIRE(Context, bRan);
		MAHO_TEST_REQUIRE(Context, Trial->Traced.Check(Trace, Trial->WorkerTasks, Trial->JoinTasks, ExtraStep));
		MAHO_TEST_REQUIRE(Context, Trial->Verify());
		Trial->Report(Context, Pool.GetWorkerCount(), Process);
		auto* Registry = &Trial->Registry;
		Trial.reset();
		MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
	}
}

void CheckBatchScale(Test::FCaseContext& Context)
{
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	for (const auto Workers : { 1u, 4u })
	{
		FWorkerPool Pool(Workers);
		MAHO_TEST_REQUIRE(Context, Pool.GetWorkerCount() == Workers);
		for (const auto Case : { FScenario{ 1007, 0 }, FScenario{ 1007, 32 }, FScenario{ 26007, 0 },
			FScenario{ 26007, 1 }, FScenario{ 26007, 2 }, FScenario{ 26007, 4 }, FScenario{ 26007, 8 },
			FScenario{ 26007, 32 }, FScenario{ 100000, 0, true } })
		{
			Compare(Context, *Service, Pool, Case);
			if (Context.IsAborted())
			{
				return;
			}
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.BatchScale", CheckBatchScale)
