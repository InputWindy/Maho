/// @file Compare grouping with a physical scan, including the exact publication order.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityColumns.h>
#include <ECS/EntityGrouping.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <latch>
#include <numeric>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using EGroup = EColumnGroupingType;

struct FPosition { std::uint32_t X; };
struct FVelocity { std::uint32_t X; };
struct FTag {};
using FPlan = TEntityColumns<TWrite<FPosition>, TRead<FVelocity>>;

constexpr std::array KGroups{ EGroup::Comparison, EGroup::Radix, EGroup::Bitmap };
constexpr std::size_t KWarm = 12;
constexpr std::size_t KSamples = 102;
using FSamples = std::array<double, KSamples>;

bool Same(FChangeLocation A, FChangeLocation B)
{
	return A.ArchetypeId == B.ArchetypeId && A.ChunkIndex == B.ChunkIndex && A.RowIndex == B.RowIndex;
}

void Populate(FContext& Context, IECSRegistry& Registry, std::vector<FActiveEntity>& All)
{
	for (std::size_t I = 0; I < All.size(); ++I)
	{
		const auto X = static_cast<std::uint32_t>(I);
		auto& Row = All[I];
		Row.Entity = Registry.CreateEntity(FPosition{ X }, FVelocity{ X + 1 });
		MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Row.Entity, Row.Location));
	}
}

// An independent full scan. No sorting or grouping from the plan is used here.
struct FReference
{
	std::vector<FEntity> Members;
	std::vector<FEntity> Entities;
	std::vector<FChangeLocation> Locations;
	std::vector<std::size_t> Lengths;
	std::vector<FEntityChange> Intents;
	std::size_t Chunks = 0;
	std::size_t Columns = 0;
	std::size_t Live = 0;

	bool Includes(FEntity Entity) const
	{
		return Entity.Index < Members.size() && Members[Entity.Index] == Entity;
	}

	void Gather(FContext& Context, IECSRegistry& Registry, std::span<const FActiveEntity> Input)
	{
		for (const auto& Row : Input)
		{
			if (Registry.IsAlive(Row.Entity))
			{
				++Live;
				if (Row.Entity.Index >= Members.size())
				{
					Members.resize(static_cast<std::size_t>(Row.Entity.Index) + 1);
				}
				Members[Row.Entity.Index] = Row.Entity;
			}
		}
		std::vector<FEntityChunkView> Views;
		Registry.QueryChunksRaw({}, Views);
		for (const auto& View : Views)
		{
			const auto Start = Entities.size();
			bool InRun = false;
			for (const auto Entity : View.GetEntities())
			{
				if (!Includes(Entity))
				{
					InRun = false;
					continue;
				}
				if (!InRun)
				{
					Lengths.push_back(0);
					InRun = true;
				}
				++Lengths.back();
				Entities.push_back(Entity);
				FChangeLocation Location{};
				MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Entity, Location));
				Locations.push_back(Location);
			}
			const auto Hits = Entities.size() - Start;
			Chunks += Hits != 0;
			if (Hits == View.Count())
			{
				++Columns;
				Intents.push_back({ .After = Locations[Start], .Type = EEntityChangeType::ColumnIntent });
			}
			else
			{
				for (auto I = Start; I < Entities.size(); ++I)
				{
					Intents.push_back({ .Entity = Entities[I], .After = Locations[I], .Type = EEntityChangeType::WriteIntent });
				}
			}
		}
	}

	void Check(FContext& Context, IECSRegistry& Registry, FPlan& Plan, std::span<const FActiveEntity> Input) const
	{
		const auto Cursor = Registry.ReadChanges({}).Upper;
		std::size_t Offset = 0;
		std::size_t Run = 0;
		const auto Visit = [&](FEntityChunkInfo Info, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V)
		{
			MAHO_TEST_REQUIRE(Context, Run < Lengths.size() && Info.Count() == Lengths[Run]
				&& P.size() == Info.Count() && V.size() == Info.Count() && Info.ArchetypeId == Locations[Offset].ArchetypeId);
			MAHO_TEST_REQUIRE(Context, std::ranges::equal(Info.Entities, std::span(Entities).subspan(Offset, Info.Count())));
			Offset += Info.Count();
			++Run;
		};
		MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(Input, Visit) && Offset == Entities.size() && Run == Lengths.size());
		const auto& Stats = Plan.Stats();
		MAHO_TEST_REQUIRE(Context, Stats.InputRows == Input.size() && Stats.LocatedRows == Live
			&& Stats.CandidateChunks == Chunks && Stats.BoundChunks == Chunks
			&& Stats.Ranges == Run && Stats.Rows == Offset && Registry.PublishChanges());
		const auto Window = Registry.ReadChanges(Cursor);
		MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready
			&& Window.First.size() + Window.Second.size() == Intents.size());
		std::size_t Index = 0;
		for (const auto Span : { Window.First, Window.Second })
		{
			for (const auto& Actual : Span)
			{
				const auto& Expected = Intents[Index++];
				MAHO_TEST_REQUIRE(Context, Actual.Type == Expected.Type && Actual.Component == TypeToken<FPosition>()
					&& Actual.Entity == Expected.Entity && Same(Actual.After, Expected.After));
			}
		}
	}
};

void CheckReuse(FContext& Context, IECSRegistry& Registry)
{
	// Cross the first 256 chunk indices even at the raw row-width upper bound.
	constexpr auto MaxRows = KChunkBytes / (sizeof(FEntity) + sizeof(FPosition) + sizeof(FVelocity));
	std::vector<FActiveEntity> All(256 * MaxRows + 1);
	Populate(Context, Registry, All);
	MAHO_TEST_REQUIRE(Context, !Context.IsAborted() && All.back().Location.ChunkIndex > 255
		&& All[256].Location.RowIndex == 256);
	// Keep the historical positions. An old tail moves and a slot gets a new identity.
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(All[2].Entity));
	const auto Replacement = Registry.CreateEntity(FPosition{}, FVelocity{ 1 });
	MAHO_TEST_REQUIRE(Context, Replacement.IsValid() && Replacement != All[2].Entity
		&& Replacement.Index == All[2].Entity.Index && Registry.AddTag<FTag>(All[3].Entity)
		&& Registry.AddTag<FTag>(All.back().Entity));

	std::vector<FActiveEntity> Mixed{ {}, All[2], All[3], All.back() };
	for (const auto& Row : All)
	{
		if (Row.Location.ChunkIndex == 1 || Row.Location.RowIndex % 63 == 0 || Row.Location.RowIndex == 256)
		{
			Mixed.push_back(Row);
			Mixed.push_back(Row);
		}
	}
	std::mt19937 Random(73421);
	std::shuffle(Mixed.begin(), Mixed.end(), Random);
	const std::array Ordered{ All[64], All[64], All[65], All[256] };
	const std::array Other{ All[128], All[8], All[7] };
	FReference Ref, Duplicates, Retry;
	Ref.Gather(Context, Registry, Mixed);
	Duplicates.Gather(Context, Registry, Ordered);
	Retry.Gather(Context, Registry, Other);
	MAHO_TEST_REQUIRE(Context, !Context.IsAborted() && Ref.Chunks > 255 && Ref.Columns > 0
		&& Ref.Columns < Ref.Intents.size() && !Ref.Includes(Replacement) && Registry.ConfigureChanges(Mixed.size()));
	for (const auto Group : KGroups)
	{
		FPlan Plan(Registry.Query(), Group);
		Ref.Check(Context, Registry, Plan, Mixed);
		Duplicates.Check(Context, Registry, Plan, Ordered);
		struct FFailure {};
		bool Caught = false;
		try
		{
			(void)Plan.ForEachSelected(Mixed, [](FEntityChunkInfo Info, TWriteSpan<FPosition>, TReadSpan<FVelocity>)
			{
				if (Info.Count())
				{
					throw FFailure{};
				}
			});
		}
		catch (const FFailure&)
		{
			Caught = true;
		}
		MAHO_TEST_REQUIRE(Context, Caught && Registry.PublishChanges());
		FReference{}.Check(Context, Registry, Plan, {});
		Retry.Check(Context, Registry, Plan, Other);
		Ref.Check(Context, Registry, Plan, Mixed);
		if (Context.IsAborted())
		{
			return;
		}
	}
}

struct FTrial
{
	FPlan Plan;
	Maho::Detail::FColumnGrouping Group;
	FSamples Steps{};
	FSamples Groups{};

	FTrial(IECSRegistry& Registry, EGroup Method)
		: Plan(Registry.Query(), Method), Group(Method) {}

	bool MeasureStep(IECSRegistry& Registry, const FReference& Ref, std::span<const FActiveEntity> Input,
		std::size_t Step, std::uint64_t Frame, FChangeCursor& Cursor)
	{
		const auto Start = FClock::now();
		Registry.BeginFrame(Frame);
		const bool Completed = Plan.ForEachSelected(Input,
			[](FEntityChunkInfo Info, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V)
			{
				for (std::size_t I = 0; I < Info.Count(); ++I)
				{
					P[I].X += V[I].X;
				}
			});
		const bool Published = Registry.PublishChanges();
		const auto End = FClock::now();
		if (Step >= KWarm)
		{
			Steps[Step - KWarm] = std::chrono::duration<double, std::nano>(End - Start).count();
		}
		const auto& Stats = Plan.Stats();
		const auto Window = Registry.ReadChanges(Cursor);
		Cursor = Window.Upper;
		return Completed && Published && Stats.InputRows == Input.size() && Stats.LocatedRows == Input.size()
			&& Stats.BoundChunks == Ref.Chunks && Stats.Rows == Ref.Entities.size() && Stats.Ranges == Ref.Lengths.size()
			&& Window.Status == EChangeStatusType::Ready
			&& Window.First.size() + Window.Second.size() == Ref.Intents.size();
	}

	bool MeasureGroup(const FReference& Ref, std::vector<FChangeLocation>& Rows, std::size_t Step)
	{
		const auto Start = FClock::now();
		Group.Order(Rows);
		const auto End = FClock::now();
		if (Step >= KWarm)
		{
			Groups[Step - KWarm] = std::chrono::duration<double, std::nano>(End - Start).count();
		}
		return std::ranges::equal(Rows, Ref.Locations, Same);
	}

	void Report(FContext& Context, const char* Layout, std::size_t Index, const IECSRegistry& Registry,
		const FReference& Ref, bool Shuffled, std::uint64_t Allocations, std::size_t Tasks)
	{
		constexpr std::array Names{ "comparison", "radix", "bitmap" };
		std::sort(Steps.begin(), Steps.end());
		std::sort(Groups.begin(), Groups.end());
		Context.Report(std::format("columnGrouping layout={} path={} rows={} chunks={} targets={} targetChunks={}"
			" ranges={} rowWrites={} columnWrites={} samples={} groupSamples={} tasks={} allocs={} reservedBytes={}"
			" stepP50Ns={:.0f} stepP99Ns={:.0f} stepMeanNs={:.2f} stepMaxNs={:.0f}"
			" groupP50Ns={:.0f} groupP99Ns={:.0f} groupMeanNs={:.2f}",
			Layout, Names[Index], Registry.GetEntityCount(), Registry.GetChunkCount(), Ref.Entities.size(), Ref.Chunks,
			Ref.Lengths.size(), Ref.Intents.size() - Ref.Columns, Ref.Columns, KSamples, Shuffled ? KSamples : 0,
			Tasks, Allocations, Plan.Stats().ReservedBytes, Steps[50], Steps[100],
			std::accumulate(Steps.begin(), Steps.end(), 0.0) / KSamples, Steps.back(), Groups[50], Groups[100],
			std::accumulate(Groups.begin(), Groups.end(), 0.0) / KSamples));
	}
};

void Compare(FContext& Context, IECSService& Service, const char* Layout, std::size_t Count, bool Shuffled,
	bool (*Include)(std::size_t))
{
	auto* Owner = Service.CreateRegistry("ColumnGrouping");
	MAHO_TEST_REQUIRE(Context, Owner);
	auto& Registry = *Owner;
	std::vector<FActiveEntity> All(Count);
	Populate(Context, Registry, All);
	MAHO_TEST_REQUIRE(Context, !Context.IsAborted());
	std::vector<FActiveEntity> Input;
	for (std::size_t I = 0; I < Count; ++I)
	{
		if (Include(I))
		{
			Input.push_back(All[I]);
		}
	}
	if (Shuffled)
	{
		std::mt19937 Random(73421);
		std::shuffle(Input.begin(), Input.end(), Random);
	}
	FReference Ref;
	Ref.Gather(Context, Registry, Input);
	MAHO_TEST_REQUIRE(Context, !Context.IsAborted() && !Input.empty() && Ref.Entities.size() == Input.size()
		&& Registry.ConfigureChanges(Input.size()));
	std::array<FTrial, 3> Trials{ FTrial(Registry, KGroups[0]), FTrial(Registry, KGroups[1]), FTrial(Registry, KGroups[2]) };
	for (auto& Trial : Trials)
	{
		Trial.Plan.Reserve(Input.size(), 0);
		Ref.Check(Context, Registry, Trial.Plan, Input);
		if (Context.IsAborted())
		{
			return;
		}
	}

	// The three plans operate on one identical layout. Rotate through all six orders.
	// No input generation or full-scan verification is inside either clock interval.
	auto Cursor = Registry.ReadChanges({}).Upper;
	std::uint64_t Frame = Registry.GetWriteVersion();
	std::vector<FChangeLocation> Rows;
	Rows.reserve(Input.size());
	std::array Order{ 0u, 1u, 2u };
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	FMemorySnapshot Before{};
	FMemorySnapshot After{};
	std::uint64_t Allocations = 0;
	for (std::size_t Phase = 0; Phase < (Shuffled ? 2u : 1u); ++Phase)
	{
		for (std::size_t Step = 0; Step < KWarm + KSamples; ++Step)
		{
			if (Step == KWarm)
			{
				Before = FMemory::CaptureSnapshot();
			}
			for (const auto Index : Order)
			{
				auto& Trial = Trials[Index];
				if (Phase != 0)
				{
					// The grouping microbenchmark starts with current, valid locations.
					Rows.clear();
					for (const auto& Row : Input)
					{
						Rows.push_back(Row.Location);
					}
				}
				const bool Correct = Phase == 0 ? Trial.MeasureStep(Registry, Ref, Input,
					Step, ++Frame, Cursor) : Trial.MeasureGroup(Ref, Rows, Step);
				if (!Correct)
				{
					Trace.StopCaptureWindow();
					MAHO_TEST_REQUIRE_MSG(Context, false, std::format("layout={} phase={} trial={} step={}", Layout, Phase, Index, Step));
				}
			}
			(void)std::next_permutation(Order.begin(), Order.end());
		}
		After = FMemory::CaptureSnapshot();
		Allocations += After.TotalAllocCount - Before.TotalAllocCount;
		if (Before.TotalAllocCount != After.TotalAllocCount || Before.TotalCurrentBytes != After.TotalCurrentBytes)
		{
			Trace.StopCaptureWindow();
			MAHO_TEST_REQUIRE_MSG(Context, false, std::format("layout={} phase={} allocated during measurement", Layout, Phase));
		}
	}
	Trace.StopCaptureWindow();
	const auto Capture = Trace.GetCaptureStatus();
	MAHO_TEST_REQUIRE(Context, Capture.bCompleted && !Capture.bTruncated && Capture.NodeCount == 0);
	const auto& Read = std::as_const(Registry);
	for (std::size_t I = 0; I < All.size(); ++I)
	{
		const auto* P = Read.GetComponent<FPosition>(All[I].Entity);
		const auto* V = Read.GetComponent<FVelocity>(All[I].Entity);
		const auto Steps = Include(I) ? Trials.size() * (KWarm + KSamples) : 0;
		MAHO_TEST_REQUIRE(Context, P && V && P->X == I + (I + 1) * Steps && V->X == I + 1);
	}
	for (std::size_t I = 0; I < Trials.size(); ++I)
	{
		Trials[I].Report(Context, Layout, I, Read, Ref, Shuffled, Allocations, Capture.NodeCount);
	}
	MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Owner));
}

void CheckGrouping(FContext& Context)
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
	auto* Registry = Service->CreateRegistry("ColumnReuse");
	MAHO_TEST_REQUIRE(Context, Registry);
	CheckReuse(Context, *Registry);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry) && !Context.IsAborted());

	const auto Runs = [](std::size_t I) { return I % 5 != 4; };
	Compare(Context, *Service, "ordered", 10007, false, Runs);
	Compare(Context, *Service, "shuffled", 10007, true, Runs);
	Compare(Context, *Service, "packed", 10007, true, [](std::size_t I) { return I < 10; });
	Compare(Context, *Service, "spread", 10000, true, [](std::size_t I) { return I % 1000 == 0; });
	Compare(Context, *Service, "mixed", 10007, true, [](std::size_t I) { return I < 2048 || I % 31 == 0; });
	Compare(Context, *Service, "all", 10007, true, [](std::size_t) { return true; });
	Compare(Context, *Service, "sparse", 130007, true, [](std::size_t I) { return I % 500 == 0; });
	Compare(Context, *Service, "scattered", 130007, true, [](std::size_t I) { return I % 16 == 0; });
}
} // namespace

MAHO_TEST_CASE("World.ColumnGrouping", CheckGrouping)
