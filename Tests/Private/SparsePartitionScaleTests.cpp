/// @file CPU-only registration and range-query costs at equal contents and bounds.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <Runtime/EngineRuntime.h>
#include <WorldPartition/SparsePartition.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <latch>
#include <limits>
#include <map>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FCells = std::vector<FSparseCell3d>;
using FClock = std::chrono::steady_clock;
constexpr int KCount = 4096;
constexpr int KBatch = 16;
constexpr int KQueries = 64;
constexpr int KSamples = 100;
constexpr int KWarm = 12;
using FTimings = std::array<std::int64_t, KSamples>;

std::int64_t Ns(FClock::time_point Start)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Start).count();
}

// Independent ordered sparse rows. XZ projects to horizontal columns. YZX
// first selects a height layer, then a row. The key is unique in both.
// All benchmark coordinates are small enough to represent quarter metres exactly.
template<bool bLayered>
class TOrderedRows
{
	using FKey = std::array<std::int64_t, 3>;
	struct FLess
	{
		std::size_t* Comparisons;
		bool operator()(const FKey& A, const FKey& B) const noexcept
		{
			++*Comparisons;
			return A < B;
		}
	};

	std::size_t Comparisons{};
	std::map<FKey, FSparseCell3d, FLess> Cells{ FLess{ &Comparisons } };
	FBox3d Reach{};

	static FKey Order(FWorldCell3d Key)
	{
		if constexpr (bLayered)
		{
			return { Key.Y, Key.Z, Key.X };
		}
		else
		{
			return { Key.Z, Key.X, Key.Y };
		}
	}

	void Include(const FSparseCell3d& Cell)
	{
		const FVec3d P{ static_cast<double>(Cell.Key.X), static_cast<double>(Cell.Key.Y),
			static_cast<double>(Cell.Key.Z) };
		Reach.Encapsulate({ Cell.Bounds.Min - P, Cell.Bounds.Max - P });
	}

public:
	explicit TOrderedRows(FWorldGrid3d) {}
	bool Reserve(std::size_t) { return true; }
	bool Register(const FSparseCell3d& Cell)
	{
		Include(Cell);
		return Cells.emplace(Order(Cell.Key), Cell).second;
	}
	bool Update(FWorldCell3d Key, const FSparseCell3d& Cell)
	{
		const auto It = Cells.find(Order(Key));
		if (It == Cells.end() || Key != Cell.Key)
		{
			return false;
		}
		It->second = Cell;
		Include(Cell);
		return true;
	}
	bool Unregister(FWorldCell3d Key) { return Cells.erase(Order(Key)) == 1; }
	bool Query(const FBox3d& Region, FCells& Out, FSparseQueryStats* Stats)
	{
		Comparisons = 0;
		Out.clear();
		*Stats = {};
		const auto Round = [](const FVec3d& P, auto Op)
		{
			return Order({ static_cast<std::int64_t>(Op(P.X)), static_cast<std::int64_t>(Op(P.Y)),
				static_cast<std::int64_t>(Op(P.Z)) });
		};
		auto Low = Round(Region.Min - Reach.Max, [](double A) { return std::floor(A); });
		auto High = Round(Region.Max - Reach.Min, [](double A) { return std::ceil(A); });
		if constexpr (!bLayered)
		{
			Low[2] = (std::numeric_limits<std::int64_t>::min)();
			High[2] = (std::numeric_limits<std::int64_t>::max)();
		}
		auto It = Cells.lower_bound(Low);
		while (It != Cells.end() && It->first[0] <= High[0])
		{
			const auto& [A, B, C] = It->first;
			++Stats->NodesVisited;
			if (B < Low[1] || B > High[1])
			{
				It = Cells.lower_bound({ A + (B > High[1] ? 1 : 0), Low[1], Low[2] });
			}
			else if (C < Low[2] || C > High[2])
			{
				It = Cells.lower_bound({ A, B + (C > High[2] ? 1 : 0), Low[2] });
			}
			else
			{
				++Stats->LeavesTested;
				if (Region.Intersects(It->second.Bounds))
				{
					Out.push_back(It->second);
				}
				++It;
			}
		}
		Stats->NodesVisited += Comparisons;
		Stats->Hits = Out.size();
		return true;
	}
};

enum class ELayoutType { Plane, Tower, Sparse, Empty, Overlap };

FBox3d Fill(ELayoutType Layout, FCells& Model)
{
	for (int I = 0; I < KCount; ++I)
	{
		FWorldCell3d Key{ I % 64, 0, I / 64 };
		if (Layout == ELayoutType::Tower)
		{
			Key = { 0, I, 0 };
		}
		else if (Layout == ELayoutType::Sparse || Layout == ELayoutType::Empty)
		{
			Key = { (I - 2048LL) * 1000000, (I - 2048LL) % 17, (I - 2048LL) % 29 };
		}
		auto P = FVec3d{ static_cast<double>(Key.X), static_cast<double>(Key.Y), static_cast<double>(Key.Z) };
		if (Layout == ELayoutType::Overlap)
		{
			P = {};
		}
		Model.push_back({ Key, { P, P + FVec3d{ 0.5, 0.5, 0.5 } }, I % 2 == 0 });
	}
	if (Layout == ELayoutType::Empty)
	{
		return { { -1e12, 1e5, -1e12 }, { 1e12, 1e12, 1e12 } };
	}
	if (Layout == ELayoutType::Tower)
	{
		return { { 0, 2048, 0 }, { 0, 2051, 0 } };
	}
	return { {}, { 3, 1, 3 } };
}

bool Less(const FSparseCell3d& A, const FSparseCell3d& B)
{
	return std::tie(A.Key.X, A.Key.Y, A.Key.Z) < std::tie(B.Key.X, B.Key.Y, B.Key.Z);
}

bool Matches(FCells& Result, const FCells& Expected)
{
	std::sort(Result.begin(), Result.end(), Less);
	return std::equal(Result.begin(), Result.end(), Expected.begin(), Expected.end(), [](const auto& A, const auto& B)
	{
		return A.Key == B.Key && A.Bounds.Min == B.Bounds.Min && A.Bounds.Max == B.Bounds.Max && A.bLoaded == B.bLoaded;
	});
}

template<typename FIndex>
void Measure(FContext& Context, std::string_view Layout, std::string_view Path, const FCells& Model,
	const FBox3d& Region, const FCells& Expected)
{
	if (Context.IsAborted())
	{
		return;
	}
	FCells Out;
	Out.reserve(Model.size());
	const auto Before = FMemory::CaptureSnapshot();
	const auto StartBuild = FClock::now();
	FIndex Index(FWorldGrid3d{ {}, 1 });
	MAHO_TEST_REQUIRE(Context, Index.Reserve(Model.size()));
	for (const auto& Cell : Model)
	{
		MAHO_TEST_REQUIRE(Context, Index.Register(Cell));
	}
	const auto Build = Ns(StartBuild);
	const auto After = FMemory::CaptureSnapshot();
	const auto Bytes = After.TotalCurrentBytes - Before.TotalCurrentBytes;
	FTimings Read{}, Change{}, Remove{}, Add{};
	FSparseQueryStats Stats{};
	FMemorySnapshot Window{};
	// Reuse the output, and compare values after timing. XZ, layered and 3D
	// return different natural orders, so normalization is outside all timings.
	for (int I = -KWarm; I < KSamples; ++I)
	{
		if (I == 0)
		{
			Window = FMemory::CaptureSnapshot();
		}
		const auto Start = FClock::now();
		std::size_t Hits = 0;
		for (int Query = 0; Query < KQueries; ++Query)
		{
			MAHO_TEST_REQUIRE(Context, Index.Query(Region, Out, &Stats));
			Hits += Stats.Hits;
		}
		const auto Time = Ns(Start);
		if (I >= 0)
		{
			Read[I] = Time;
		}
		MAHO_TEST_REQUIRE(Context, Hits == KQueries * Expected.size() && Matches(Out, Expected));
	}
	const auto End = FMemory::CaptureSnapshot();
	const auto ReadAllocs = End.TotalAllocCount - Window.TotalAllocCount;
	MAHO_TEST_REQUIRE(Context, ReadAllocs == 0);
	for (int I = -KWarm; I < KSamples; ++I)
	{
		if (I == 0)
		{
			Window = FMemory::CaptureSnapshot();
		}
		const auto At = [&](int J) -> const FSparseCell3d& { return Model[((I + KWarm) * KBatch + J) * 193 % KCount]; };
		auto Start = FClock::now();
		for (int J = 0; J < KBatch; ++J)
		{
			auto Cell = At(J);
			Cell.Bounds.Max.X -= 0.25;
			MAHO_TEST_REQUIRE(Context, Index.Update(Cell.Key, Cell));
		}
		const auto Changed = Ns(Start);
		Start = FClock::now();
		for (int J = 0; J < KBatch; ++J)
		{
			MAHO_TEST_REQUIRE(Context, Index.Unregister(At(J).Key));
		}
		const auto Removed = Ns(Start);
		Start = FClock::now();
		for (int J = 0; J < KBatch; ++J)
		{
			MAHO_TEST_REQUIRE(Context, Index.Register(At(J)));
		}
		const auto Added = Ns(Start);
		if (I >= 0)
		{
			Change[I] = Changed;
			Remove[I] = Removed;
			Add[I] = Added;
		}
	}
	const auto Writes = FMemory::CaptureSnapshot();
	if constexpr (std::is_same_v<FIndex, FSparsePartition3d>)
	{
		MAHO_TEST_REQUIRE(Context, Window.TotalAllocCount == Writes.TotalAllocCount &&
			Window.TotalFreeCount == Writes.TotalFreeCount);
	}
	const auto Verify = Stats;
	if constexpr (std::is_same_v<FIndex, FSparsePartition3d>)
	{
		MAHO_TEST_CHECK(Context, Layout != "farEmpty" || (Stats.NodesVisited == 1 && Stats.LeavesTested == 0));
		MAHO_TEST_CHECK(Context, Layout != "tower" || Stats.LeavesTested == Expected.size());
		MAHO_TEST_CHECK(Context, Layout != "overlap" || Stats.LeavesTested == Model.size());
	}
	MAHO_TEST_REQUIRE(Context, Index.Query(Region, Out, &Stats) && Matches(Out, Expected));
	for (auto* Batch : { &Read, &Change, &Remove, &Add })
	{
		std::sort(Batch->begin(), Batch->end());
	}
	Context.Report(std::format("sparsePartition layout={} path={} rows={} samples={} queries={} batch={} bytes={} buildNs={}"
		" buildAllocs={} visits={} candidates={} hits={} queryP50Ns={:.3f} queryP99Ns={:.3f} queryAllocs={}"
		" changeP50Ns={} changeP99Ns={} removeP50Ns={} removeP99Ns={} addP50Ns={} addP99Ns={}"
		" writeAllocs={} writeFrees={}",
		Layout, Path, Model.size(), KSamples, KQueries, KBatch, Bytes, Build, After.TotalAllocCount - Before.TotalAllocCount,
		Verify.NodesVisited, Verify.LeavesTested, Verify.Hits,
		static_cast<double>(Read[49]) / KQueries, static_cast<double>(Read[98]) / KQueries,
		ReadAllocs,
		Change[49], Change[98], Remove[49], Remove[98], Add[49], Add[98],
		Writes.TotalAllocCount - Window.TotalAllocCount, Writes.TotalFreeCount - Window.TotalFreeCount));
}

void CheckScale(FContext& Context)
{
	std::latch Ready(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	constexpr std::array Names{ "plane", "tower", "sparse", "farEmpty", "overlap" };
	for (const auto Layout : { ELayoutType::Plane, ELayoutType::Tower, ELayoutType::Sparse,
		ELayoutType::Empty, ELayoutType::Overlap })
	{
		FCells Model;
		const auto Region = Fill(Layout, Model);
		FCells Expected;
		for (const auto& Cell : Model)
		{
			if (Region.Intersects(Cell.Bounds))
			{
				Expected.push_back(Cell);
			}
		}
		std::sort(Expected.begin(), Expected.end(), Less);
		auto Name = Names[static_cast<std::size_t>(Layout)];
		Measure<TOrderedRows<false>>(Context, Name, "xz", Model, Region, Expected);
		Measure<TOrderedRows<true>>(Context, Name, "layered", Model, Region, Expected);
		Measure<FSparsePartition3d>(Context, Name, "xyz", Model, Region, Expected);
	}
}
} // namespace

MAHO_TEST_CASE("World.SparsePartitionScale", CheckScale)
