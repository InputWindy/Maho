/// @file CPU traversal costs for an already selected, structure-stable set.
/// Each path gets identical state and writes its own registry. No discovery is timed.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityColumns.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <latch>
#include <memory>
#include <numeric>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KWarmup = 12;
constexpr std::size_t KSamples = 102; // 17 complete permutations of three paths.
constexpr std::size_t KTargets = 10;

struct FPosition { std::uint32_t X; };
struct FVelocity { std::uint32_t X; };
using FPlan = TEntityColumns<TWrite<FPosition>, TRead<FVelocity>>;

enum class EPathType { Direct, Selected, Full };
enum class ELayoutType { Packed, Spread, Runs, Shuffled, All };

struct FScenario
{
	std::size_t Rows;
	ELayoutType Layout;

	bool Includes(std::size_t I) const
	{
		switch (Layout)
		{
		case ELayoutType::Packed: return I < KTargets;
		case ELayoutType::Spread: return I % (Rows / KTargets) == 0;
		case ELayoutType::Runs:
		case ELayoutType::Shuffled: return I % 5 != 4;
		case ELayoutType::All: return true;
		}
		return false;
	}

	const char* Name() const
	{
		switch (Layout)
		{
		case ELayoutType::Packed: return "packed";
		case ELayoutType::Spread: return "spread";
		case ELayoutType::Runs: return "runs";
		case ELayoutType::Shuffled: return "shuffled";
		case ELayoutType::All: return "all";
		}
		return "";
	}
};

struct FTrial
{
	IECSRegistry& Registry;
	FScenario Case;
	EPathType Path;
	std::vector<FEntity> Handles;
	std::vector<FActiveEntity> Selection;
	std::unique_ptr<FPlan> Plan;
	std::size_t ExpectedChunks = 0;
	std::size_t ExpectedRanges = 0;
	std::size_t RowWrites = 0;
	std::size_t ColumnWrites = 0;
	std::uint64_t JournalBytes = 0;
	FChangeCursor Cursor{};
	std::array<double, KSamples> Times{};

	FTrial(IECSRegistry& InRegistry, FScenario InCase, EPathType InPath)
		: Registry(InRegistry), Case(InCase), Path(InPath), Handles(Case.Rows) {}

	void Initialize(Test::FCaseContext& Context)
	{
		for (std::size_t I = 0; I < Handles.size(); ++I)
		{
			const auto Value = static_cast<std::uint32_t>(I);
			Handles[I] = Registry.CreateEntity(FPosition{ Value }, FVelocity{ Value + 1 });
			MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
		}

		// Establish the physical layout and the oracle before timing. No borrowed
		// view survives this function. Chunk capacity is deliberately unspecified.
		std::vector<FEntityChunkView> Chunks;
		Registry.QueryChunksRaw({}, Chunks);
		MAHO_TEST_REQUIRE(Context, !Chunks.empty() && Chunks.size() == Registry.GetChunkCount());
		std::size_t I = 0;
		for (const auto& Chunk : Chunks)
		{
			std::size_t Hits = 0;
			bool bInRun = false;
			for (const auto Entity : Chunk.GetEntities())
			{
				MAHO_TEST_REQUIRE(Context, I < Handles.size() && Entity == Handles[I]);
				const bool bInclude = Case.Includes(I++);
				if (bInclude)
				{
					FChangeLocation Location{};
					MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Entity, Location));
					Selection.push_back({ Entity, Location });
					++Hits;
					ExpectedRanges += !bInRun;
				}
				bInRun = bInclude;
			}
			ExpectedChunks += Hits != 0;
			if (Hits == Chunk.Count() && Path != EPathType::Direct)
			{
				++ColumnWrites;
			}
			else
			{
				RowWrites += Hits;
			}
		}
		MAHO_TEST_REQUIRE(Context, I == Case.Rows && !Selection.empty());
		if (Case.Layout == ELayoutType::Packed || Case.Layout == ELayoutType::Spread)
		{
			const bool Packed = Case.Layout == ELayoutType::Packed;
			// When stride is shorter than a chunk, consecutive hits can share a
			// chunk. Otherwise every hit selects a distinct chunk.
			const auto Last = (KTargets - 1) * (Case.Rows / KTargets);
			const auto Count = Packed ? 1 : (std::min)(KTargets, 1 + Last / Chunks.front().Count());
			MAHO_TEST_REQUIRE(Context, Selection.size() == KTargets && ExpectedChunks == Count
				&& ExpectedRanges == (Packed ? 1 : KTargets) && ExpectedChunks < Chunks.size());
		}
		else if (Case.Layout == ELayoutType::All)
		{
			MAHO_TEST_REQUIRE(Context, ExpectedChunks == Chunks.size() && ExpectedRanges == ExpectedChunks
				&& Chunks.back().Count() < Chunks.front().Count());
		}
		else
		{
			MAHO_TEST_REQUIRE(Context, ExpectedRanges > ExpectedChunks);
		}
		if (Case.Layout == ELayoutType::Shuffled)
		{
			std::mt19937 Random(73421);
			std::shuffle(Selection.begin(), Selection.end(), Random);
		}

		// Equal retention on all paths, sufficient for one publication even when
		// the direct baseline issues one write per row on entirely selected chunks.
		const auto Before = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Selection.size()));
		JournalBytes = FMemory::CaptureSnapshot().TotalCurrentBytes - Before.TotalCurrentBytes;
		Cursor = Registry.ReadChanges({}).Upper;
		if (Path != EPathType::Direct)
		{
			Plan = std::make_unique<FPlan>(Registry.Query());
			Plan->Reserve(Path == EPathType::Full ? 0 : Selection.size(), Path == EPathType::Full ? ExpectedChunks : 0);
		}
	}

	bool Direct()
	{
		for (const auto& Row : Selection)
		{
			auto* Position = Registry.GetComponent<FPosition>(Row.Entity);
			const auto* Velocity = std::as_const(Registry).GetComponent<FVelocity>(Row.Entity);
			if (!Position || !Velocity)
			{
				return false;
			}
			Position->X += Velocity->X;
		}
		return true;
	}

	bool Run(std::size_t Step)
	{
		const auto Integrate = [](FEntityChunkInfo Info, TWriteSpan<FPosition> Positions, TReadSpan<FVelocity> Velocities)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				Positions[I].X += Velocities[I].X;
			}
		};

		const auto Start = FClock::now();
		Registry.BeginFrame(Step);
		const bool bUpdated = Path == EPathType::Direct ? Direct()
			: Path == EPathType::Selected ? Plan->ForEachSelected(Selection, Integrate)
			: Plan->ForEachChunk(Integrate);
		const bool bPublished = Registry.PublishChanges();
		const auto End = FClock::now();
		if (Step > KWarmup)
		{
			Times[Step - KWarmup - 1] = std::chrono::duration<double, std::nano>(End - Start).count();
		}
		if (!bUpdated || !bPublished)
		{
			return false;
		}

		if (Plan)
		{
			const auto& Stats = Plan->Stats();
			const auto InputRows = Path == EPathType::Selected ? Selection.size() : 0;
			if (Stats.InputRows != InputRows || Stats.LocatedRows != InputRows || Stats.Rows != Selection.size()
				|| Stats.CandidateChunks != ExpectedChunks || Stats.BoundChunks != ExpectedChunks
				|| Stats.Ranges != ExpectedRanges)
			{
				return false;
			}
		}

		const auto Window = Registry.ReadChanges(Cursor);
		if (Window.Status != EChangeStatusType::Ready
			|| Window.First.size() + Window.Second.size() != RowWrites + ColumnWrites)
		{
			return false;
		}
		Cursor = Window.Upper;
		// Check record types during warmup without re-reading the whole log
		// between measured iterations.
		if (Step <= KWarmup)
		{
			std::size_t Rows = 0;
			std::size_t Columns = 0;
			for (const auto Records : { Window.First, Window.Second })
			{
				for (const auto& Record : Records)
				{
					if (Record.Component != TypeToken<FPosition>())
					{
						return false;
					}
					Rows += Record.Type == EEntityChangeType::WriteIntent;
					Columns += Record.Type == EEntityChangeType::ColumnIntent;
				}
			}
			return Rows == RowWrites && Columns == ColumnWrites;
		}
		return true;
	}

	bool Verify() const
	{
		const auto& View = Registry;
		for (std::size_t I = 0; I < Handles.size(); ++I)
		{
			const auto* Position = View.GetComponent<FPosition>(Handles[I]);
			const auto* Velocity = View.GetComponent<FVelocity>(Handles[I]);
			const auto Steps = Case.Includes(I) ? KWarmup + KSamples : 0;
			if (!Position || !Velocity || Velocity->X != I + 1 || Position->X != I + (I + 1) * Steps)
			{
				return false;
			}
		}
		return true;
	}

	void Report(Test::FCaseContext& Context, std::size_t Tasks, const FMemorySnapshot& Before, const FMemorySnapshot& After)
	{
		const auto* PathName = Path == EPathType::Direct ? "direct" : Path == EPathType::Selected ? "selected" : "full";
		std::sort(Times.begin(), Times.end());
		// Nearest-rank quantiles for 102 observations.
		Context.Report(std::format("columnScale layout={} path={} rows={} chunks={} targets={} targetChunks={}"
			" boundChunks={} ranges={} rowWrites={} columnWrites={} samples={} tasks={} allocs={} reservedBytes={}"
			" journalBytes={} processLiveBytes={} processPeakBytes={} stepP50Ns={:.0f} stepP99Ns={:.0f}"
			" stepMaxNs={:.0f} stepMeanNs={:.2f} perRowNs={:.3f}",
			Case.Name(), PathName, Case.Rows, Registry.GetChunkCount(), Selection.size(), ExpectedChunks,
			Plan ? Plan->Stats().BoundChunks : 0, Plan ? Plan->Stats().Ranges : 0, RowWrites, ColumnWrites,
			KSamples, Tasks, After.TotalAllocCount - Before.TotalAllocCount, Plan ? Plan->Stats().ReservedBytes : 0,
			JournalBytes, After.TotalCurrentBytes, After.TotalPeakBytes, Times[50], Times[100], Times.back(),
			std::accumulate(Times.begin(), Times.end(), 0.0) / KSamples,
			Times[50] / static_cast<double>(Selection.size())));
	}
};

void Compare(Test::FCaseContext& Context, IECSService& Service, FScenario Case)
{
	std::array<std::unique_ptr<FTrial>, 3> Trials{};
	const std::size_t Count = Case.Layout == ELayoutType::All ? 3 : 2;
	for (std::size_t I = 0; I < Count; ++I)
	{
		auto* Registry = Service.CreateRegistry("ColumnScale");
		MAHO_TEST_REQUIRE(Context, Registry != nullptr);
		Trials[I] = std::make_unique<FTrial>(*Registry, Case, static_cast<EPathType>(I));
		Trials[I]->Initialize(Context);
		if (Context.IsAborted())
		{
			return;
		}
	}

	std::array Order{ 0u, 1u, 2u };
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	FMemorySnapshot Before{};
	for (std::size_t Step = 1; Step <= KWarmup + KSamples; ++Step)
	{
		if (Step == KWarmup + 1)
		{
			Before = FMemory::CaptureSnapshot();
		}
		for (auto Index : std::span(Order).first(Count))
		{
			if (!Trials[Index]->Run(Step))
			{
				Trace.StopCaptureWindow();
				MAHO_TEST_REQUIRE_MSG(Context, false, std::format("layout={} path={} step={}", Case.Name(), Index, Step));
			}
		}
		(void)std::next_permutation(Order.begin(), Order.begin() + Count);
	}
	const auto After = FMemory::CaptureSnapshot();
	Trace.StopCaptureWindow();
	const auto Capture = Trace.GetCaptureStatus();
	MAHO_TEST_REQUIRE(Context, Capture.bCompleted && !Capture.bTruncated && Capture.NodeCount == 0);
	MAHO_TEST_REQUIRE(Context, Before.TotalAllocCount == After.TotalAllocCount
		&& Before.TotalCurrentBytes == After.TotalCurrentBytes);
	for (std::size_t I = 0; I < Count; ++I)
	{
		auto& Trial = Trials[I];
		MAHO_TEST_REQUIRE(Context, Trial->Verify());
		Trial->Report(Context, Capture.NodeCount, Before, After);
		auto* Registry = &Trial->Registry;
		Trial.reset();
		MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
	}
}

void CheckColumnScale(Test::FCaseContext& Context)
{
	std::latch WorkerReady(1);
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
	MAHO_TEST_REQUIRE(Context, Pool != nullptr);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &WorkerReady });
	WorkerReady.wait();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	using ELayout = ELayoutType;
	for (const auto Case : { FScenario{ 10000, ELayout::Packed }, FScenario{ 10000, ELayout::Spread },
		FScenario{ 11000, ELayout::Spread },
		FScenario{ 100000, ELayout::Packed }, FScenario{ 100000, ELayout::Spread },
		FScenario{ 1000000, ELayout::Packed }, FScenario{ 1000000, ELayout::Spread },
		FScenario{ 10007, ELayout::Runs }, FScenario{ 10007, ELayout::Shuffled }, FScenario{ 10007, ELayout::All } })
	{
		Compare(Context, *Service, Case);
		if (Context.IsAborted())
		{
			return;
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.ColumnScale", CheckColumnScale)
