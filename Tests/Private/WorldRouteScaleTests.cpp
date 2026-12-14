/// @file CPU comparison for a common, mutually exclusive classification rule.
/// Only the input producer and the out-of-band oracle know the target positions.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityActiveGroup.h>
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
constexpr std::size_t KWarm = 12;
constexpr std::size_t KSamples = 102; // 17 repetitions of the six execution orders.
using FSamples = std::array<double, KSamples>;

struct FState { std::size_t Owner; };
struct FNoise { std::uint32_t Writes; };
struct FOutput
{
	std::uint32_t Count;
	std::uint32_t LastOwner;
	bool operator==(const FOutput&) const = default;
};

struct FCase
{
	std::size_t Rows;
	std::uint32_t Consumers;
	std::uint32_t Targets;

	std::size_t Work() const { return static_cast<std::size_t>(Consumers) * Targets; }

	// Each target moves within its own stripe. The stride is coprime to all
	// tested stripe lengths. Consumers use distinct offsets inside each stripe.
	std::size_t Index(std::size_t Step, std::size_t Consumer, std::size_t Target) const
	{
		const auto Width = Rows / Targets;
		return Width * Target + (3571 * Step + Consumer) % Width;
	}
};

enum class EPathType { Independent, Shared, Scan };

const char* Name(EPathType Path)
{
	return Path == EPathType::Independent ? "independent" : Path == EPathType::Shared ? "shared" : "scan";
}

double Ns(FClock::time_point Start, FClock::time_point End)
{
	return std::chrono::duration<double, std::nano>(End - Start).count();
}

FEntityRoute Route(const IECSRegistry& Registry, FEntity Entity)
{
	const auto Owner = Registry.GetComponent<FState>(Entity)->Owner;
	return Owner ? FEntityRoute{ static_cast<std::uint32_t>(Owner - 1), EEntityActivityType::Continuous } : FEntityRoute{};
}

struct FTrial
{
	IECSRegistry& Registry;
	const FCase Case;
	const EPathType Path;
	std::vector<FEntity> Handles;
	std::vector<FOutput> Expected;
	std::unique_ptr<FEntityActiveGroup> Group;
	std::vector<std::unique_ptr<FEntityActiveSet>> Sets;
	std::vector<FEntityChunkView> Chunks;
	std::vector<std::vector<FEntity>> Buckets;
	FSamples Produce{}, Find{}, Apply{}, Total{};
	std::uint64_t JournalBytes = 0;
	std::uint64_t StorageBytes = 0;
	std::uint64_t Allocations = 0;
	std::size_t ScanRows = 0;

	FTrial(IECSRegistry& InRegistry, FCase InCase, EPathType InPath)
		: Registry(InRegistry), Case(InCase), Path(InPath), Handles(Case.Rows), Expected(Case.Rows) {}

	void SetOwners(std::size_t Step, bool bActive, std::uint32_t Shift = 0)
	{
		for (std::uint32_t I = 0; I < Case.Consumers; ++I)
		{
			for (std::uint32_t J = 0; J < Case.Targets; ++J)
			{
				const auto Entity = Handles[Case.Index(Step, I, J)];
				Registry.GetComponent<FState>(Entity)->Owner = bActive ? 1 + (I + Shift) % Case.Consumers : 0;
			}
		}
	}

	bool Initialize()
	{
		for (auto& Entity : Handles)
		{
			Entity = Registry.CreateEntity(FState{}, FOutput{}, FNoise{});
			if (!Entity.IsValid())
			{
				return false;
			}
		}
		SetOwners(0, true);
		const auto Before = FMemory::CaptureSnapshot();
		if (!Registry.ConfigureChanges(Path == EPathType::Scan ? 0 : Case.Work() * 3))
		{
			return false;
		}
		const auto Logged = FMemory::CaptureSnapshot();
		const auto Watched = { TypeToken<FState>() };
		if (Path == EPathType::Shared)
		{
			const std::vector<std::uint32_t> Capacities(Case.Consumers, Case.Targets);
			Group = std::make_unique<FEntityActiveGroup>(Capacities, Watched);
		}
		else if (Path == EPathType::Independent)
		{
			Sets.reserve(Case.Consumers);
			for (std::size_t I = 0; I < Case.Consumers; ++I)
			{
				Sets.push_back(std::make_unique<FEntityActiveSet>(Case.Targets, Watched));
			}
		}
		else
		{
			Chunks.reserve(Registry.GetChunkCount());
			Buckets.resize(Case.Consumers);
			for (auto& Bucket : Buckets)
			{
				Bucket.reserve(Case.Targets);
			}
		}
		JournalBytes = Logged.TotalCurrentBytes - Before.TotalCurrentBytes;
		StorageBytes = FMemory::CaptureSnapshot().TotalCurrentBytes - Logged.TotalCurrentBytes;
		return true;
	}

	bool Prepare()
	{
		if (Group)
		{
			return Group->Prepare(Registry, Route) == EActiveSetStatusType::Ready;
		}
		if (!Sets.empty())
		{
			for (std::size_t I = 0; I < Sets.size(); ++I)
			{
				const auto Classify = [I](const IECSRegistry& View, FEntity Entity)
				{
					const auto Current = Route(View, Entity);
					return Current.Consumer == I ? Current.Activity : EEntityActivityType::Excluded;
				};
				if (Sets[I]->Prepare(Registry, Classify) != EActiveSetStatusType::Ready)
				{
					return false;
				}
			}
			return true;
		}

		// One pass over the entire world. Reuse only caller-owned buffer capacity.
		for (auto& Bucket : Buckets)
		{
			Bucket.clear();
		}
		ScanRows = 0;
		Registry.QueryChunksRaw({}, Chunks);
		for (const auto& Chunk : Chunks)
		{
			const auto States = Chunk.ReadColumn<FState>();
			ScanRows += States.size();
			for (std::size_t I = 0; I < States.size(); ++I)
			{
				if (const auto Owner = States[I].Owner)
				{
					if (Owner > Case.Consumers || Buckets[Owner - 1].size() == Case.Targets)
					{
						return false;
					}
					Buckets[Owner - 1].push_back(Chunk.Entities[I]);
				}
			}
		}
		Chunks.clear();
		return ScanRows == Case.Rows;
	}

	bool Update(std::size_t PerConsumer)
	{
		for (std::uint32_t I = 0; I < Case.Consumers; ++I)
		{
			const auto Write = [&](FEntity Entity)
			{
				auto* Value = Registry.GetComponent<FOutput>(Entity);
				++Value->Count;
				Value->LastOwner = I + 1;
			};
			if (Path == EPathType::Scan)
			{
				if (Buckets[I].size() != PerConsumer)
				{
					return false;
				}
				for (auto Entity : Buckets[I])
				{
					Write(Entity);
				}
				continue;
			}
			const auto Rows = Group ? Group->Selection(I) : Sets[I]->Selection();
			if (Rows.size() != PerConsumer)
			{
				return false;
			}
			for (const auto& Row : Rows)
			{
				Write(Row.Entity);
			}
			if (!(Group ? Group->Acknowledge(I) : Sets[I]->Acknowledge()))
			{
				return false;
			}
		}
		return Registry.PublishChanges();
	}

	FActiveGroupStats Work() const
	{
		if (Group)
		{
			return Group->Stats();
		}
		FActiveGroupStats Sum{};
		if (Path == EPathType::Scan)
		{
			Sum.BaselineRows = ScanRows;
			Sum.Classifications = ScanRows;
			Sum.BaselineChunks = Registry.GetChunkCount();
			for (const auto& Bucket : Buckets)
			{
				Sum.Selected += Bucket.size();
			}
		}
		for (const auto& Set : Sets)
		{
			const auto& S = Set->Stats();
			Sum.RebuiltConsumers += S.bRebuilt;
			Sum.BaselineRows += S.BaselineRows;
			Sum.BaselineChunks += S.BaselineChunks;
			Sum.Records += S.Records;
			Sum.FilteredRecords += S.FilteredRecords;
			Sum.Retained += S.Retained;
			Sum.Classifications += S.Classifications;
			Sum.Selected += S.Selected;
			Sum.ColumnRows += S.ColumnRows;
		}
		return Sum;
	}

	// Exactly K writes per consumer plus a positive check at every expected
	// identity catches duplicates, stale routes and omissions on every step.
	bool Verify(std::size_t Step, std::uint32_t Shift = 0)
	{
		for (std::uint32_t I = 0; I < Case.Consumers; ++I)
		{
			for (std::uint32_t J = 0; J < Case.Targets; ++J)
			{
				const auto Index = Case.Index(Step, I, J);
				auto& Value = Expected[Index];
				++Value.Count;
				Value.LastOwner = 1 + (I + Shift) % Case.Consumers;
				const auto* Actual = std::as_const(Registry).GetComponent<FOutput>(Handles[Index]);
				if (!Actual || *Actual != Value)
				{
					return false;
				}
			}
		}
		return true;
	}

	void Baseline(Test::FCaseContext& Context, std::size_t Step)
	{
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		MAHO_TEST_REQUIRE(Context, Prepare());
		const auto Time = Ns(Start, FClock::now());
		const auto After = FMemory::CaptureSnapshot();
		const auto Stats = Work();
		const auto Passes = Path == EPathType::Independent ? Case.Consumers : 1u;
		MAHO_TEST_REQUIRE(Context, Stats.BaselineRows == Case.Rows * Passes
			&& Stats.BaselineChunks == Registry.GetChunkCount() * Passes
			&& Stats.RebuiltConsumers == (Path == EPathType::Scan ? 0u : Case.Consumers)
			&& Stats.Selected == Case.Work());
		MAHO_TEST_REQUIRE(Context, Update(Case.Targets) && Verify(Step));
		Context.Report(std::format("routeBaseline path={} rows={} consumers={} k={} phase={} rebuilds={}"
			" scannedRows={} chunks={} prepareNs={:.0f} allocs={} journalBytes={} consumerBytes={} processPeakBytes={}",
			Name(Path), Case.Rows, Case.Consumers, Case.Targets, Step ? "overflow" : "initial", Stats.RebuiltConsumers,
			Stats.BaselineRows, Stats.BaselineChunks, Time, After.TotalAllocCount - Before.TotalAllocCount,
			JournalBytes, StorageBytes, After.TotalPeakBytes));
	}

	void Run(Test::FCaseContext& Context, std::size_t Step)
	{
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		Registry.BeginFrame(Step);
		SetOwners(Step - 1, false);
		SetOwners(Step, true);
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
		const auto Published = FClock::now();
		MAHO_TEST_REQUIRE(Context, Prepare());
		const auto Prepared = FClock::now();
		MAHO_TEST_REQUIRE(Context, Update(Case.Targets));
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		if (Step > KWarm)
		{
			const auto Index = Step - KWarm - 1;
			Produce[Index] = Ns(Start, Published);
			Find[Index] = Ns(Published, Prepared);
			Apply[Index] = Ns(Prepared, End);
			Total[Index] = Ns(Start, End);
			Allocations += After.TotalAllocCount - Before.TotalAllocCount;
			MAHO_TEST_REQUIRE(Context, After.TotalCurrentBytes == Before.TotalCurrentBytes);
		}
		const auto Stats = Work();
		const auto Readers = Path == EPathType::Independent ? Case.Consumers : 1u;
		const auto Journal = Path != EPathType::Scan;
		const auto Filtered = Journal ? Case.Work() * Readers : 0;
		MAHO_TEST_REQUIRE(Context, Stats.Selected == Case.Work() && Stats.RebuiltConsumers == 0
			&& Stats.BaselineRows == (Journal ? 0 : Case.Rows) && Stats.ColumnRows == 0
			&& Stats.Records == 3 * Filtered && Stats.FilteredRecords == Filtered
			&& Stats.Retained == (Journal ? Case.Work() : 0));
		MAHO_TEST_REQUIRE(Context, Stats.Classifications >= Case.Work()
			&& Stats.Classifications <= Stats.BaselineRows + Stats.Retained + 2 * Filtered);
		MAHO_TEST_REQUIRE(Context, Verify(Step));
	}

	void Report(Test::FCaseContext& Context, std::size_t Tasks)
	{
		MAHO_TEST_CHECK(Context, Allocations == 0);
		std::sort(Produce.begin(), Produce.end());
		std::sort(Find.begin(), Find.end());
		std::sort(Apply.begin(), Apply.end());
		std::sort(Total.begin(), Total.end());
		const auto Stats = Work();
		Context.Report(std::format("routeScale path={} rows={} consumers={} k={} samples={} sourceWrites={} outputRows={}"
			" scannedRows={} recordsRead={} filtered={} classified={} allocs={} tasks={}"
			" produceP50Ns={:.0f} findP50Ns={:.0f} updateP50Ns={:.0f} stepP50Ns={:.0f} stepP99Ns={:.0f} stepMaxNs={:.0f}",
			Name(Path), Case.Rows, Case.Consumers, Case.Targets, KSamples, 2 * Case.Work(), Stats.Selected,
			Stats.BaselineRows, Stats.Records, Stats.FilteredRecords, Stats.Classifications, Allocations, Tasks,
			Produce[50], Find[50], Apply[50], Total[50], Total[100], Total.back()));
	}

	void CheckRecovery(Test::FCaseContext& Context)
	{
		// The previous outputs plus the two state groups fit exactly. One extra
		// unrelated write puts every consumer just beyond the retention limit.
		constexpr auto Step = KWarm + KSamples + 1;
		Registry.BeginFrame(Step);
		SetOwners(Step - 1, false);
		SetOwners(Step, true);
		++Registry.GetComponent<FNoise>(Handles[Case.Index(Step, 0, 0)])->Writes;
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
		Baseline(Context, Step);
		if (Context.IsAborted())
		{
			return;
		}
		if (Case.Consumers > 1)
		{
			SetOwners(Step, true, 1);
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Prepare());
			MAHO_TEST_REQUIRE(Context, Work().RebuiltConsumers == 0 && Update(Case.Targets) && Verify(Step, 1));
		}
		SetOwners(Step, false);
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Prepare());
		MAHO_TEST_REQUIRE(Context, Work().RebuiltConsumers == 0 && Update(0));
		for (std::size_t I = 0; I < Handles.size(); ++I)
		{
			const auto* Actual = std::as_const(Registry).GetComponent<FOutput>(Handles[I]);
			MAHO_TEST_REQUIRE(Context, Actual && *Actual == Expected[I]);
		}
	}
};

void Compare(Test::FCaseContext& Context, IECSService& Service, FCase Case)
{
	std::array<std::unique_ptr<FTrial>, 3> Trials{};
	for (auto Path : { EPathType::Independent, EPathType::Shared, EPathType::Scan })
	{
		auto* Registry = Service.CreateRegistry(Name(Path));
		MAHO_TEST_REQUIRE(Context, Registry != nullptr);
		auto& Trial = Trials[static_cast<std::size_t>(Path)];
		Trial = std::make_unique<FTrial>(*Registry, Case, Path);
		MAHO_TEST_REQUIRE(Context, Trial->Initialize());
		Trial->Baseline(Context, 0);
		if (Context.IsAborted())
		{
			return;
		}
	}
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	std::array Order{ 0u, 1u, 2u };
	for (std::size_t Step = 1; Step <= KWarm + KSamples; ++Step)
	{
		for (auto Index : Order)
		{
			Trials[Index]->Run(Context, Step);
			if (Context.IsAborted())
			{
				Trace.StopCaptureWindow();
				return;
			}
		}
		(void)std::next_permutation(Order.begin(), Order.end());
	}
	Trace.StopCaptureWindow();
	const auto TraceStats = Trace.GetCaptureStatus();
	MAHO_TEST_REQUIRE(Context, TraceStats.bCompleted && !TraceStats.bTruncated && TraceStats.NodeCount == 0);
	for (auto& Trial : Trials)
	{
		Trial->Report(Context, TraceStats.NodeCount);
		Trial->CheckRecovery(Context);
		auto* Registry = &Trial->Registry;
		Trial.reset();
		MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
		if (Context.IsAborted())
		{
			return;
		}
	}
}

void CheckRouteScale(Test::FCaseContext& Context)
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
	for (const auto Case : { FCase{ 10000, 1, 10 }, FCase{ 100000, 1, 10 }, FCase{ 1000000, 1, 10 },
		FCase{ 10000, 10, 10 }, FCase{ 10000, 100, 10 }, FCase{ 100000, 100, 10 }, FCase{ 1000000, 100, 10 },
		FCase{ 10000, 100, 1 } })
	{
		Compare(Context, *Service, Case);
		if (Context.IsAborted())
		{
			return;
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.RouteScale", CheckRouteScale)
