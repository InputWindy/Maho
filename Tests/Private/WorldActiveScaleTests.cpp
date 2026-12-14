/// @file CPU scaling across matching world sizes, sparse input and independent readers.
/// The producer knows which state to change. Systems discover work only through Prepare.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityActiveSet.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <latch>
#include <memory>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
constexpr std::uint32_t KTargets = 10;
constexpr std::size_t KWarmup = 10;
constexpr std::size_t KSamples = 101;
using FSamples = std::array<double, KSamples>;

struct FState { std::size_t Owner; };
struct FOutput { std::uint32_t Updates; };
struct FNoise { std::uint32_t Writes; };

struct FScenario
{
	std::size_t Rows;
	bool bSpread;
	std::size_t Systems = 1;
	std::size_t NoiseRows = 0;

	// Two alternating groups per system, all in a single archetype. Layout is
	// checked using real chunk addresses before each timed run.
	std::size_t Index(std::size_t System, std::size_t Target, std::size_t Group) const
	{
		const auto Stride = bSpread ? Rows / KTargets : 2 * Systems;
		return Target * Stride + System * 2 + Group;
	}
};

using FSystems = std::vector<std::unique_ptr<FEntityActiveSet>>;

bool PrepareAll(IECSRegistry& Registry, FSystems& Systems)
{
	for (std::size_t I = 0; I < Systems.size(); ++I)
	{
		const auto Status = Systems[I]->Prepare(Registry, [Owner = I + 1](const IECSRegistry& View, FEntity Entity)
		{
			const auto* State = View.GetComponent<FState>(Entity);
			return State && State->Owner == Owner ? EEntityActivityType::Continuous : EEntityActivityType::Sleeping;
		});
		if (Status != EActiveSetStatusType::Ready)
		{
			return false;
		}
	}
	return true;
}

bool UpdateAll(IECSRegistry& Registry, FSystems& Systems)
{
	for (auto& System : Systems)
	{
		if (System->Selection().size() != KTargets)
		{
			return false;
		}
		for (const auto& Row : System->Selection())
		{
			auto* Output = Registry.GetComponent<FOutput>(Row.Entity);
			if (!Output)
			{
				return false;
			}
			++Output->Updates;
		}
		if (!System->Acknowledge())
		{
			return false;
		}
	}
	return Registry.PublishChanges();
}

// Validate the actual selected identities and chunk distribution in the untimed warmup.
bool CheckSelection(const FScenario& Case, const FSystems& Systems, std::span<const FEntity> Handles,
	std::size_t Group)
{
	for (std::size_t I = 0; I < Systems.size(); ++I)
	{
		const auto Rows = Systems[I]->Selection();
		if (Rows.size() != KTargets)
		{
			return false;
		}
		for (std::size_t J = 0; J < KTargets; ++J)
		{
			const auto Expected = Handles[Case.Index(I, J, Group)];
			if (std::ranges::none_of(Rows, [Expected](const auto& Row) { return Row.Entity == Expected; }))
			{
				return false;
			}
			for (std::size_t K = 0; K < J; ++K)
			{
				if ((Rows[J].Location.ChunkIndex != Rows[K].Location.ChunkIndex) != Case.bSpread)
				{
					return false;
				}
			}
		}
	}
	return true;
}

double Ns(FClock::time_point Begin, FClock::time_point End)
{
	return std::chrono::duration<double, std::nano>(End - Begin).count();
}

struct FWorld
{
	IECSRegistry& Registry;
	FScenario Case;
	std::vector<FEntity> Handles;
	std::vector<std::uint32_t> Expected;
	FSystems Systems;
	std::size_t Group = 0;
	std::size_t Step = 0;

	FWorld(IECSRegistry& InRegistry, FScenario InCase)
		: Registry(InRegistry), Case(InCase), Handles(InCase.Rows), Expected(InCase.Rows) {}

	void SetOwners(std::size_t Bank, bool bEnabled)
	{
		for (std::size_t I = 0; I < Case.Systems; ++I)
		{
			for (std::size_t J = 0; J < KTargets; ++J)
			{
				const auto Entity = Handles[Case.Index(I, J, Bank)];
				Registry.GetComponent<FState>(Entity)->Owner = bEnabled ? I + 1 : 0;
			}
		}
	}

	void RecordExpected()
	{
		for (std::size_t I = 0; I < Case.Systems; ++I)
		{
			for (std::size_t J = 0; J < KTargets; ++J)
			{
				++Expected[Case.Index(I, J, Group)];
			}
		}
	}

	void Initialize(Test::FCaseContext& Context)
	{
		for (auto& Entity : Handles)
		{
			Entity = Registry.CreateEntity(FState{}, FOutput{}, FNoise{});
			MAHO_TEST_REQUIRE(Context, Entity.IsValid());
		}
		SetOwners(Group, true);
		// One common journal holds the preceding outputs, both state groups and unrelated writes.
		const auto Capacity = Case.Systems * KTargets * 3 + Case.NoiseRows;
		const auto Before = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Capacity));
		const auto Logged = FMemory::CaptureSnapshot();
		Systems.reserve(Case.Systems);
		for (std::size_t I = 0; I < Case.Systems; ++I)
		{
			Systems.push_back(std::make_unique<FEntityActiveSet>(KTargets,
				std::initializer_list<const void*>{ TypeToken<FState>() }));
		}
		const auto Ready = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		MAHO_TEST_REQUIRE(Context, PrepareAll(Registry, Systems));
		const auto Time = Ns(Start, FClock::now());
		const auto Built = FMemory::CaptureSnapshot();
		std::size_t Reserved = 0;
		for (const auto& System : Systems)
		{
			const auto& Stats = System->Stats();
			MAHO_TEST_REQUIRE(Context, Stats.bRebuilt && Stats.BaselineRows == Case.Rows
				&& Stats.BaselineChunks == Registry.GetChunkCount() && Stats.Capacity == KTargets);
			Reserved += Stats.ReservedBytes;
		}
		MAHO_TEST_REQUIRE(Context, CheckSelection(Case, Systems, Handles, Group));
		MAHO_TEST_REQUIRE(Context, UpdateAll(Registry, Systems));
		RecordExpected();
		Context.Report(std::format("activeBaseline rows={} spread={} systems={} noise={} scannedRows={} scannedChunks={}"
			" prepareNs={:.0f} prepareAllocs={} journalBytes={} systemBytes={} reservedBytes={} processPeakBytes={}",
			Case.Rows, Case.bSpread, Case.Systems, Case.NoiseRows, Case.Rows * Case.Systems,
			Registry.GetChunkCount() * Case.Systems, Time, Built.TotalAllocCount - Ready.TotalAllocCount,
			Logged.TotalCurrentBytes - Before.TotalCurrentBytes, Ready.TotalCurrentBytes - Logged.TotalCurrentBytes,
			Reserved, Built.TotalPeakBytes));
	}

	void Measure(Test::FCaseContext& Context, bool bRotate)
	{
		const auto Outputs = Case.Systems * KTargets;
		const auto Inputs = (bRotate ? 2 * Outputs : 0) + Case.NoiseRows;
		// A single archetype with no structural churn. Measure actual chunk footprints
		// during warmup from both rotating groups, outside the allocation samples.
		std::vector<std::uint32_t> Touched(Registry.GetChunkCount());
		std::size_t OutputChunks = 0;
		std::size_t SourceChunks = 0;
		FSamples Produce{}, Discover{}, Update{}, Total{};
		auto& Trace = GetTaskTrace();
		Trace.BeginCaptureWindow({});
		std::size_t Classifications = 0;
		FMemorySnapshot Before{};
		for (std::size_t Pass = 0; Pass < KWarmup + KSamples; ++Pass)
		{
			if (Pass == KWarmup)
			{
				Before = FMemory::CaptureSnapshot();
			}
			const auto Start = FClock::now();
			Registry.BeginFrame(++Step);
			if (bRotate)
			{
				SetOwners(Group, false);
				Group ^= 1;
				SetOwners(Group, true);
			}
			for (std::size_t I = 0; I < Case.NoiseRows; ++I)
			{
				++Registry.GetComponent<FNoise>(Handles[I])->Writes;
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto Published = FClock::now();
			MAHO_TEST_REQUIRE(Context, PrepareAll(Registry, Systems));
			const auto Prepared = FClock::now();
			if (Pass < KWarmup)
			{
				MAHO_TEST_REQUIRE(Context, CheckSelection(Case, Systems, Handles, Group));
				for (const auto& System : Systems)
				{
					for (const auto& Row : System->Selection())
					{
						MAHO_TEST_REQUIRE(Context, Row.Location.ChunkIndex < Touched.size());
						Touched[Row.Location.ChunkIndex] |= 1u << (Pass % 2);
					}
				}
				if (Pass == 1)
				{
					OutputChunks = std::ranges::count_if(Touched, [](auto Mask) { return (Mask & 2u) != 0; });
					if (Case.NoiseRows)
					{
						MAHO_TEST_REQUIRE(Context, Case.NoiseRows == Case.Rows);
						SourceChunks = Registry.GetChunkCount();
					}
					else if (bRotate)
					{
						SourceChunks = std::ranges::count_if(Touched, [](auto Mask) { return Mask != 0; });
					}
				}
			}
			MAHO_TEST_REQUIRE(Context, UpdateAll(Registry, Systems));
			const auto End = FClock::now();
			if (Pass >= KWarmup)
			{
				const auto Sample = Pass - KWarmup;
				Produce[Sample] = Ns(Start, Published);
				Discover[Sample] = Ns(Published, Prepared);
				Update[Sample] = Ns(Prepared, End);
				Total[Sample] = Ns(Start, End);
			}

			// The prior output publication also reaches every reader, even in steady motion.
			Classifications = 0;
			for (const auto& System : Systems)
			{
				const auto& Stats = System->Stats();
				MAHO_TEST_REQUIRE(Context, !Stats.bRebuilt && Stats.BaselineRows == 0 && Stats.BaselineChunks == 0
					&& Stats.ColumnRows == 0 && Stats.WakeInputs == 0 && Stats.Retained == KTargets);
				MAHO_TEST_REQUIRE(Context, Stats.Records == Inputs + Outputs && Stats.Selected == KTargets
					&& Stats.FilteredRecords == Outputs + Case.NoiseRows);
				MAHO_TEST_REQUIRE(Context, Stats.Classifications >= KTargets
					&& Stats.Classifications <= KTargets + Inputs - Case.NoiseRows);
				Classifications += Stats.Classifications;
			}
			RecordExpected();
		}
		const auto After = FMemory::CaptureSnapshot();
		Trace.StopCaptureWindow();
		const auto Capture = Trace.GetCaptureStatus();
		MAHO_TEST_REQUIRE(Context, Capture.bCompleted && !Capture.bTruncated && Capture.NodeCount == 0);
		MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
		MAHO_TEST_CHECK(Context, After.TotalCurrentBytes == Before.TotalCurrentBytes);

		// One independent full read after each run, including unselected and short-tail rows.
		const auto& Read = std::as_const(Registry);
		for (std::size_t I = 0; I < Case.Rows; ++I)
		{
			const auto* Output = Read.GetComponent<FOutput>(Handles[I]);
			const auto* Noise = Read.GetComponent<FNoise>(Handles[I]);
			MAHO_TEST_REQUIRE(Context, Output && Output->Updates == Expected[I]);
			MAHO_TEST_REQUIRE(Context, Noise && Noise->Writes == (I < Case.NoiseRows ? Step : 0));
		}
		std::sort(Produce.begin(), Produce.end());
		std::sort(Discover.begin(), Discover.end());
		std::sort(Update.begin(), Update.end());
		std::sort(Total.begin(), Total.end());
		const auto& Stats = Systems.front()->Stats();
		Context.Report(std::format("activeScale rows={} spread={} systems={} rotate={} noise={} samples={}"
			" sourceWrites={} sourceChunks={} recordsRead={} filtered={} classified={} outputRows={} outputChunks={}"
			" chunksPerSystem={}"
			" tasks={} allocs={} processLiveBytes={} processPeakBytes={} produceP50Ns={:.0f} discoverP50Ns={:.0f}"
			" updateP50Ns={:.0f} stepP50Ns={:.0f} stepP99Ns={:.0f} stepMaxNs={:.0f}",
			Case.Rows, Case.bSpread, Case.Systems, bRotate, Case.NoiseRows, KSamples,
			Inputs, SourceChunks, Case.Systems * Stats.Records, Case.Systems * Stats.FilteredRecords, Classifications,
			Case.Systems * Stats.Selected, OutputChunks, Case.bSpread ? KTargets : 1, Capture.NodeCount,
			After.TotalAllocCount - Before.TotalAllocCount, After.TotalCurrentBytes, After.TotalPeakBytes,
			Produce[50], Discover[50], Update[50], Total[50], Total[99], Total.back()));
	}
};

void CheckActiveScale(Test::FCaseContext& Context)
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
	for (const auto Case : { FScenario{ 10000, false }, FScenario{ 10000, true },
		FScenario{ 100000, false }, FScenario{ 100000, true },
		FScenario{ 1000000, false }, FScenario{ 1000000, true },
		FScenario{ 100000, true, 1, 100000 }, FScenario{ 10000, true, 100 } })
	{
		auto* Registry = Service->CreateRegistry("ActiveScale");
		MAHO_TEST_REQUIRE(Context, Registry != nullptr);
		{
			FWorld World(*Registry, Case);
			World.Initialize(Context);
			if (!Context.IsAborted() && !Case.NoiseRows)
			{
				World.Measure(Context, false);
			}
			if (!Context.IsAborted())
			{
				World.Measure(Context, true);
			}
		}
		MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
		if (Context.IsAborted())
		{
			return;
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.ActiveScale", CheckActiveScale)
