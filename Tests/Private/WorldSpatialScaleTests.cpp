/// @file Fixed-step CPU stress and independent oracles. See docs/ME03_SPATIAL_SCALE.md.
#include "TestFramework.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/SimulationTrace.h"

#include <Components/StandardComponents.h>
#include <Core/Memory/Memory.h>
#include <Core/Task/TaskSystem.h>
#include <ECS/EntityActiveGroup.h>
#include <GameWorld/WorldStreaming3d.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <latch>
#include <limits>
#include <numeric>
#include <utility>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FCells = std::vector<FSparseCell3d>;
constexpr std::size_t KWarm = 4, KSamples = 100;
constexpr double KJump = 1048576;
constexpr FWorldGrid3d KGrid{ {}, 1 };

std::int64_t Ns(FClock::time_point From, FClock::time_point To = FClock::now())
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(To - From).count();
}

struct FSamples
{
	std::array<std::int64_t, KSamples> Values{};

	std::string Summary(std::string_view Label) const
	{
		auto Copy = Values;
		std::sort(Copy.begin(), Copy.end());
		const auto Total = std::accumulate(Copy.begin(), Copy.end(), std::int64_t{});
		return std::format("{}Mean={:.2f} {}P99={} {}Max={}", Label, double(Total) / KSamples,
			Label, Copy[(99 * KSamples + 99) / 100 - 1], Label, Copy.back());
	}
};

std::string Memory(const FMemorySnapshot& Before, const FMemorySnapshot& After)
{
	return std::format("allocs={} frees={} liveBytes={} processPeakBytes={}",
		After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount,
		After.TotalCurrentBytes, After.TotalPeakBytes);
}

// Exact integer metres, X-fastest. A second layout keeps every key but makes all trigger volumes overlap.
FVec3d Home(std::size_t I)
{
	return { double(I % 100), double(I / 100 % 10), double(I / 1000) };
}

FSparseCell3d Cell(FVec3d P, bool Dense = false)
{
	const FWorldCell3d Key{ std::int64_t(P.X), std::int64_t(P.Y), std::int64_t(P.Z) };
	return { Key, { Dense ? FVec3d{ -0.5, -0.5, -0.5 } : P, P + FVec3d{ 0.5, 0.5, 0.5 } }, true };
}

bool Equal(const FSparseCell3d& A, const FSparseCell3d& B)
{
	return A.Key == B.Key && A.Bounds.Min == B.Bounds.Min && A.Bounds.Max == B.Bounds.Max
		&& A.bLoaded == B.bLoaded;
}

// Validate membership AND multiplicity in linear time. No assumptions on traversal order.
bool Matches(const FCells& Hits, std::span<std::uint8_t> Seen, std::size_t Stride,
	std::size_t Count, double Offset, bool Dense = false)
{
	if (Hits.size() != Count || Seen.size() < Count)
	{
		return false;
	}
	std::fill_n(Seen.begin(), Count, std::uint8_t{});
	for (const auto& Hit : Hits)
	{
		const auto Key = Hit.Key;
		const auto X = Key.X - std::int64_t(Offset);
		if (X < 0 || X >= 100 || Key.Y < 0 || Key.Y >= 10 || Key.Z < 0 || Key.Z >= 1000)
		{
			return false;
		}
		const auto I = std::size_t(Key.Z * 1000 + Key.Y * 100 + X);
		if (I % Stride || I / Stride >= Count || Seen[I / Stride]++)
		{
			return false;
		}
		auto P = Home(I);
		P.X += Offset;
		if (!Equal(Hit, Cell(P, Dense)))
		{
			return false;
		}
	}
	return true;
}

struct FRoute { std::uint32_t Owner{}; };
struct FInput { std::uint32_t Signals{}; };

struct FScene
{
	IECSRegistry& Registry;
	FSparsePartition3d Index{ KGrid };
	std::vector<FEntity> Entities;
	FCells Hits;
	std::vector<std::uint8_t> Seen;
	std::uint64_t Step{};

	void Build(FContext& Context, std::size_t Count)
	{
		Entities.reserve(Count);
		Hits.reserve(Count);
		Seen.resize(Count);
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto P = Home(I);
			const auto Entity = Registry.CreateEntity(FRoute{}, FInput{},
				FTransformComponent{ { float(P.X), float(P.Y), float(P.Z) } });
			MAHO_TEST_REQUIRE(Context, Entity.IsValid());
			Entities.push_back(Entity);
		}
		const auto Built = FClock::now();
		const auto Registered = FMemory::CaptureSnapshot();
		const auto Begin = FClock::now();
		MAHO_TEST_REQUIRE(Context, Index.Reserve(Count));
		for (std::size_t I = 0; I < Count; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Index.Register(Cell(Home(I))));
		}
		const auto Time = Ns(Begin);
		const auto End = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Index.GetCount() == Count && Index.GetRevision() == Count);
		MAHO_TEST_REQUIRE(Context, !Index.Reserve((std::numeric_limits<std::size_t>::max)()));
		MAHO_TEST_REQUIRE(Context, Index.GetCount() == Count && Index.GetRevision() == Count);
		Context.Report(std::format("scaleBuild rows={} ecsNs={} ecsAllocs={} ecsBytes={} registerNs={}"
			" indexBytes={} outputBytes={} {}", Count, Ns(Start, Built), Registered.TotalAllocCount - Before.TotalAllocCount,
			Registered.TotalCurrentBytes - Before.TotalCurrentBytes, Time, Index.GetAllocatedBytes(),
			Hits.capacity() * sizeof(FSparseCell3d), Memory(Registered, End)));
	}

	void Probe(FContext& Context)
	{
		const auto Count = Entities.size();
		const auto Z = double(Count / 1000);
		const std::array<FBox3d, 5> Regions{
			FBox3d{ { 4.5, 2.5, 0.5 }, { 8, 3, 2 } }, // Touching faces.
			FBox3d{ { 0, 8, Z - 3 }, { 99, 8, Z } },
			FBox3d{ { 47, 0, 0 }, { 47, 9, Z } },
			FBox3d{ { -KJump, 0, 0 }, { -KJump + 10, 10, Z } },
			FBox3d{ { 0, 4.75, 0 }, { 99, 4.75, Z } } // Empty gap between layers.
		};
		FSamples Times, Nodes, Leaves, Outputs;
		const auto Before = FMemory::CaptureSnapshot();
		for (std::size_t R = 0; R < Regions.size(); ++R)
		{
			const auto& Box = Regions[R];
			std::size_t Expected = 0;
			// Exhaust the actual ECS state once per distinct probe. No index or intersection helper.
			for (std::size_t I = 0; I < Count; ++I)
			{
				const auto P = std::as_const(Registry).GetComponent<FTransformComponent>(Entities[I])->Position;
				Seen[I] = P.X <= Box.Max.X && P.X + 0.5 >= Box.Min.X && P.Y <= Box.Max.Y
					&& P.Y + 0.5 >= Box.Min.Y && P.Z <= Box.Max.Z && P.Z + 0.5 >= Box.Min.Z;
				Expected += Seen[I];
			}
			for (std::size_t S = R; S < KSamples; S += Regions.size())
			{
				FSparseQueryStats Stats;
				const auto Start = FClock::now();
				MAHO_TEST_REQUIRE(Context, Index.Query(Box, Hits, &Stats));
				Times.Values[S] = Ns(Start);
				MAHO_TEST_REQUIRE(Context, Stats.Hits == Expected && Hits.size() == Expected
					&& Stats.Hits <= Stats.LeavesTested && Stats.LeavesTested <= Count
					&& Stats.NodesVisited <= 2 * Count - 1);
				Nodes.Values[S] = std::int64_t(Stats.NodesVisited);
				Leaves.Values[S] = std::int64_t(Stats.LeavesTested);
				Outputs.Values[S] = std::int64_t(Stats.Hits);
				for (const auto& Hit : Hits)
				{
					const auto Key = Hit.Key;
					const auto I = std::size_t(Key.X + 100 * Key.Y + 1000 * Key.Z);
					MAHO_TEST_REQUIRE(Context, I < Count && Seen[I] == S / Regions.size() + 1 && Equal(Hit, Cell(Home(I))));
					++Seen[I];
				}
			}
		}
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
		Context.Report(std::format("scaleProbe rows={} samples={} {} {} {} {} {}", Count, KSamples,
			Memory(Before, After), Times.Summary("queryNs"), Nodes.Summary("nodes"), Leaves.Summary("leaves"),
			Outputs.Summary("hits")));
	}

	void Move(FContext& Context, std::uint32_t Systems, std::uint32_t Each, std::size_t Noise = 0)
	{
		const auto Count = Entities.size();
		const auto Active = std::size_t(Systems) * Each;
		const auto Stride = Count / Active;
		MAHO_TEST_REQUIRE(Context, Count % Active == 0 && Noise <= Count);
		// Only the input producer and the out-of-band oracle know the moving actors.
		for (std::size_t I = 0; I < Active; ++I)
		{
			Registry.GetComponent<FRoute>(Entities[I * Stride])->Owner = 1 + std::uint32_t(I % Systems);
		}
		const std::vector<std::uint32_t> Capacities(Systems, Each);
		const auto Before = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Active + Noise));
		const auto Logged = FMemory::CaptureSnapshot();
		FEntityActiveGroup Group(Capacities, { TypeToken<FRoute>() });
		const auto Allocated = FMemory::CaptureSnapshot();
		const auto Route = [](const IECSRegistry& View, FEntity Entity)
		{
			const auto Owner = View.GetComponent<FRoute>(Entity)->Owner;
			return Owner ? FEntityRoute{ Owner - 1, EEntityActivityType::Continuous } : FEntityRoute{};
		};
		const auto Baseline = FClock::now();
		MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EActiveSetStatusType::Ready);
		const auto BaselineNs = Ns(Baseline);
		const auto PreparedBaseline = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Group.Stats().BaselineRows == Count && Group.Stats().Selected == Active);
		for (std::uint32_t I = 0; I < Systems; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Group.Selection(I).size() == Each && Group.Acknowledge(I));
		}
		FSamples Inputs, Prepare, Writes, Queries, Wall, Nodes, Leaves;
		FMemorySnapshot Warm{};
		double Previous = 0;
		const auto& View = std::as_const(Registry);
		const auto FirstRevision = Index.GetRevision();
		for (std::size_t Pass = 0; Pass < KWarm + KSamples; ++Pass)
		{
			if (Pass == KWarm)
			{
				Warm = FMemory::CaptureSnapshot();
			}
			const double Offset = Pass % 2 ? -KJump : KJump;
			const FBox3d Region{ { Offset, 0, 0 }, { Offset + 100, 10, 1000 } };
			FSparseQueryStats Stats;
			const auto Start = FClock::now();
			Registry.BeginFrame(++Step);
			for (std::size_t I = 0; I < Noise; ++I)
			{
				++Registry.GetComponent<FInput>(Entities[I])->Signals;
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto Produced = FClock::now();
			MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EActiveSetStatusType::Ready);
			const auto Prepared = FClock::now();
			for (std::uint32_t I = 0; I < Systems; ++I)
			{
				const auto Selection = Group.Selection(I);
				MAHO_TEST_REQUIRE(Context, Selection.size() == Each);
				for (const auto& Row : Selection)
				{
					auto& P = Registry.GetComponent<FTransformComponent>(Row.Entity)->Position;
					const auto Old = Cell({ P.X, P.Y, P.Z });
					P.X += float(Offset - Previous);
					MAHO_TEST_REQUIRE(Context, Index.Update(Old.Key, Cell({ P.X, P.Y, P.Z })));
				}
				MAHO_TEST_REQUIRE(Context, Group.Acknowledge(I));
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto Written = FClock::now();
			MAHO_TEST_REQUIRE(Context, Index.Query(Region, Hits, &Stats));
			const auto End = FClock::now();
			if (Pass >= KWarm)
			{
				const auto S = Pass - KWarm;
				Inputs.Values[S] = Ns(Start, Produced);
				Prepare.Values[S] = Ns(Produced, Prepared);
				Writes.Values[S] = Ns(Prepared, Written);
				Queries.Values[S] = Ns(Written, End);
				Wall.Values[S] = Ns(Start, End);
				Nodes.Values[S] = std::int64_t(Stats.NodesVisited);
				Leaves.Values[S] = std::int64_t(Stats.LeavesTested);
			}
			const auto& Work = Group.Stats();
			MAHO_TEST_REQUIRE(Context, Work.BaselineRows == 0 && Work.RebuiltConsumers == 0
				&& Work.Records == (Pass ? Active : 0) + Noise && Work.Records == Work.FilteredRecords
				&& Work.Classifications == Active && Work.Retained == Active && Work.Selected == Active);
			MAHO_TEST_REQUIRE(Context, Stats.Hits == Active && Stats.LeavesTested >= Active
				&& Stats.NodesVisited <= 2 * Count - 1 && Matches(Hits, Seen, Stride, Active, Offset));
			MAHO_TEST_REQUIRE(Context, Index.GetRevision() == FirstRevision + (Pass + 1) * Active);
			// The previous remote region has no other occupants.
			if (Pass)
			{
				const FBox3d Empty{ { Previous, 0, 0 }, { Previous + 100, 10, 1000 } };
				MAHO_TEST_REQUIRE(Context, Index.Query(Empty, Hits, &Stats) && Hits.empty()
					&& Stats.NodesVisited == 1 && Stats.LeavesTested == 0);
			}
			Previous = Offset;
		}
		const auto End = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, End.TotalAllocCount == Warm.TotalAllocCount);
		// One extra notification exceeds the exact journal budget, forcing a shared baseline.
		for (std::size_t I = 0; I <= Noise; ++I)
		{
			++Registry.GetComponent<FInput>(Entities[I % Count])->Signals;
		}
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
		const auto BeforeRecovery = FMemory::CaptureSnapshot();
		const auto Recovery = FClock::now();
		MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EActiveSetStatusType::Ready);
		const auto RecoveryNs = Ns(Recovery);
		const auto Recovered = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Group.Stats().RebuiltConsumers == Systems && Group.Stats().BaselineRows == Count
			&& Group.Stats().Selected == Active);
		for (std::uint32_t I = 0; I < Systems; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Group.Selection(I).size() == Each);
			for (const auto& Row : Group.Selection(I))
			{
				MAHO_TEST_REQUIRE(Context, View.GetComponent<FRoute>(Row.Entity)->Owner == I + 1);
			}
			MAHO_TEST_REQUIRE(Context, Group.Acknowledge(I));
		}
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto P = View.GetComponent<FTransformComponent>(Entities[I])->Position;
			const auto H = Home(I);
			const bool Moving = I % Stride == 0;
			MAHO_TEST_REQUIRE(Context, P.X == H.X + (Moving ? Previous : 0) && P.Y == H.Y && P.Z == H.Z);
			if (Moving)
			{
				MAHO_TEST_REQUIRE(Context, Index.Update(Cell({ P.X, P.Y, P.Z }).Key, Cell(H)));
				Registry.GetComponent<FTransformComponent>(Entities[I])->Position.X = float(H.X);
				Registry.GetComponent<FRoute>(Entities[I])->Owner = 0;
			}
		}
		Context.Report(std::format("scaleMove rows={} systems={} each={} noise={} samples={} hits={} records={}"
			" baselineNs={} recoveryNs={} baselineAllocs={} recoveryAllocs={} journalBytes={} groupBytes={}"
			" reservedBytes={} selectionBytes={} {} {} {} {} {} {} {} {}",
			Count, Systems, Each, Noise, KSamples, Active, Active + Noise, BaselineNs, RecoveryNs,
			PreparedBaseline.TotalAllocCount - Allocated.TotalAllocCount,
			Recovered.TotalAllocCount - BeforeRecovery.TotalAllocCount,
			Logged.TotalCurrentBytes - Before.TotalCurrentBytes, Allocated.TotalCurrentBytes - Logged.TotalCurrentBytes,
			Group.Stats().ReservedBytes, Active * sizeof(FActiveEntity), Memory(Warm, End),
			Inputs.Summary("inputNs"), Prepare.Summary("selectNs"),
			Writes.Summary("writeNs"), Queries.Summary("queryNs"), Wall.Summary("stepNs"),
			Nodes.Summary("nodes"), Leaves.Summary("leaves")));
	}

	void Overlap(FContext& Context)
	{
		const auto Count = Entities.size();
		const FBox3d Point{ {}, {} };
		const auto Before = FMemory::CaptureSnapshot();
		const auto Revision = Index.GetRevision();
		const auto Start = FClock::now();
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto Trigger = Cell(Home(I), true);
			MAHO_TEST_REQUIRE(Context, Index.Update(Trigger.Key, Trigger));
		}
		const auto Updated = FClock::now();
		MAHO_TEST_REQUIRE(Context, Index.GetRevision() == Revision + Count);
		FSparseQueryStats Stats;
		const auto Query = [&]()
		{
			return Index.Query(Point, Hits, &Stats) && Stats.NodesVisited == 2 * Count - 1
				&& Stats.LeavesTested == Count && Stats.Hits == Count;
		};
		MAHO_TEST_REQUIRE(Context, Query() && Matches(Hits, Seen, 1, Count, 0, true));
		const auto Begin = FClock::now();
		MAHO_TEST_REQUIRE(Context, Index.Reset());
		for (std::size_t I = 0; I < Count; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Index.Register(Cell(Home(I), true)));
		}
		const auto Rebuilt = FClock::now();
		MAHO_TEST_REQUIRE(Context, Query() && Matches(Hits, Seen, 1, Count, 0, true));
		FSamples Times;
		for (std::size_t I = 0; I < KSamples; ++I)
		{
			const auto Time = FClock::now();
			MAHO_TEST_REQUIRE(Context, Query());
			Times.Values[I] = Ns(Time);
			MAHO_TEST_REQUIRE(Context, Matches(Hits, Seen, 1, Count, 0, true));
		}
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
		Context.Report(std::format("scaleOverlap rows={} writes={} updateNs={} rebuildNs={} samples={}"
			" nodes={} leaves={} hits={} {} {}", Count, Count, Ns(Start, Updated), Ns(Begin, Rebuilt), KSamples,
			Stats.NodesVisited, Stats.LeavesTested, Stats.Hits, Memory(Before, After), Times.Summary("queryNs")));
	}
};

// Compare the player's path analysis to the exact fork/join formula, using only real Core spans.
void ReadTrace(FContext& Context, std::uint64_t Step, std::int64_t& Sum, std::int64_t& Path)
{
	auto& Trace = GetTaskTrace();
	const auto Status = Trace.GetCaptureStatus();
	MAHO_TEST_REQUIRE(Context, Status.bCompleted && !Status.bTruncated && Status.CapturedFrames == 1
		&& Status.NodeCount == 4 && Status.EdgeCount == 4);
	std::vector<FTaskTraceSpanRecord> Spans;
	Trace.CopySpanRecords(Spans);
	const auto Result = SimulationPerf::TraceDetail::LongestPath(Trace, Spans);
	MAHO_TEST_REQUIRE(Context, std::string_view(Result.Status) == "complete");
	constexpr std::array<std::string_view, 4> Names{ "Activate", "West", "East", "Collect" };
	std::array<std::int64_t, 4> Durations{ -1, -1, -1, -1 };
	for (const auto& Span : Spans)
	{
		if (Span.Category != ETraceSpanCategoryType::Task)
		{
			continue;
		}
		const auto It = std::find(Names.begin(), Names.end(), Span.Name);
		MAHO_TEST_REQUIRE(Context, It != Names.end() && Step == Span.Frame && Span.DurationUs >= 0);
		auto& Time = Durations[It - Names.begin()];
		MAHO_TEST_REQUIRE(Context, Time < 0);
		Time = Span.DurationUs;
	}
	MAHO_TEST_REQUIRE(Context, *std::min_element(Durations.begin(), Durations.end()) >= 0);
	Sum = std::accumulate(Durations.begin(), Durations.end(), std::int64_t{});
	Path = Durations[0] + (std::max)(Durations[1], Durations[2]) + Durations[3];
	MAHO_TEST_REQUIRE(Context, Result.DurationUs == std::uint64_t(Path) && Path <= Sum);
}

void GraphScale(FContext& Context, FWorkerPool& Pool)
{
	constexpr std::size_t Count = 10000;
	FTaskGraph Graph(Pool);
	FSparsePartition3d Index(KGrid);
	MAHO_TEST_REQUIRE(Context, Index.Reserve(Count));
	for (std::size_t I = 0; I < Count; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Index.Register(Cell(Home(I))));
	}
	std::array<FCells, 2> Hits;
	std::vector<std::uint8_t> Seen(Count);
	for (auto& Output : Hits)
	{
		Output.reserve(Count / 2);
	}
	auto& Trace = GetTaskTrace();
	std::array<FSamples, 2> Wall{}, Wait{};
	std::array<std::uint64_t, 2> Allocs{}, Frees{};
	FSamples Sum, Path, Delta, Analysis;
	for (std::size_t Pass = 0; Pass < KWarm + KSamples; ++Pass)
	{
		const auto Step = Pass + 1;
		const bool Loaded = Pass % 2 != 0;
		const auto First = (Pass / 2) % 2;
		for (const auto Capture : { First, 1 - First })
		{
			// Restore the same pre-state outside both samples. The two queries own disjoint buffers.
			for (std::size_t I = 0; I < Count; I += 25)
			{
				MAHO_TEST_REQUIRE(Context, Index.SetLoaded(Cell(Home(I)).Key, !Loaded));
			}
			const auto Before = FMemory::CaptureSnapshot();
			std::array<bool, 2> Ok{};
			bool Moved = true;
			std::size_t Resident = 0;
			const auto Begin = FClock::now();
			if (Capture)
			{
				Trace.BeginCaptureWindow({ .MaxFrames = 1 });
				Trace.NotifyFrameBegin(Step);
			}
			const auto Root = Graph.Submit([&]()
			{
				for (std::size_t I = 0; I < Count; I += 25)
				{
					Moved &= Index.SetLoaded(Cell(Home(I)).Key, Loaded);
				}
			}, {}, "Activate", Step);
			std::array<FTaskHandle, 2> Children;
			for (std::size_t I = 0; I < 2; ++I)
			{
				Children[I] = Graph.Submit([&, I]()
				{
					const double X = 50.0 * double(I);
					Ok[I] = Index.Query({ { X, 0, 0 }, { X + 49.5, 10, 10 } }, Hits[I]);
				}, { &Root, 1 }, I ? "East" : "West", Step);
			}
			const auto Join = Graph.Submit([&]()
			{
				for (const auto& Region : Hits)
				{
					for (const auto& Hit : Region)
					{
						Resident += Hit.bLoaded;
					}
				}
			}, Children, "Collect", Step);
			const auto Submitted = FClock::now();
			Graph.Wait();
			const auto Done = FClock::now();
			if (Capture)
			{
				Trace.NotifyFrameEnd(Step);
			}
			const auto End = FClock::now();
			const auto After = FMemory::CaptureSnapshot();
			MAHO_TEST_REQUIRE(Context, Moved && Ok[0] && Ok[1] && Join.IsValid() && Graph.IsCompleted(Join)
				&& !Graph.GetOutstandingCount() && !Trace.IsEnabled() && Resident == (Loaded ? Count : Count - Count / 25));
			std::fill(Seen.begin(), Seen.end(), std::uint8_t{});
			for (std::size_t Side = 0; Side < Hits.size(); ++Side)
			{
				MAHO_TEST_REQUIRE(Context, Hits[Side].size() == Count / 2);
				for (const auto& Hit : Hits[Side])
				{
					const auto Key = Hit.Key;
					const auto I = std::size_t(Key.X + 100 * Key.Y + 1000 * Key.Z);
					MAHO_TEST_REQUIRE(Context, I < Count && !Seen[I]++ && Key.X / 50 == std::int64_t(Side));
					auto Expected = Cell(Home(I));
					Expected.bLoaded = Loaded || I % 25 != 0;
					MAHO_TEST_REQUIRE(Context, Equal(Hit, Expected));
				}
			}
			if (Pass >= KWarm)
			{
				const auto S = Pass - KWarm;
				Wall[Capture].Values[S] = Ns(Begin, End);
				Wait[Capture].Values[S] = Ns(Submitted, Done);
				Allocs[Capture] += After.TotalAllocCount - Before.TotalAllocCount;
				Frees[Capture] += After.TotalFreeCount - Before.TotalFreeCount;
				if (Capture)
				{
					const auto Analyze = FClock::now();
					ReadTrace(Context, Step, Sum.Values[S], Path.Values[S]);
					Analysis.Values[S] = Ns(Analyze);
					if (Context.IsAborted()) return;
				}
			}
		}
	}
	const auto End = FMemory::CaptureSnapshot();
	for (std::size_t S = 0; S < KSamples; ++S)
	{
		Delta.Values[S] = Wall[1].Values[S] - Wall[0].Values[S];
	}
	for (std::size_t I = 0; I < 2; ++I)
	{
		Context.Report(std::format("scaleGraph trace={} rows={} samples={} jobs=4 edges=4 allocs={} frees={}"
			" processPeakBytes={} {} {}", I, Count, KSamples, Allocs[I], Frees[I], End.TotalPeakBytes,
			Wall[I].Summary("wallNs"), Wait[I].Summary("waitNs")));
	}
	Context.Report(std::format("scaleTrace samples={} {} {} {} {}", KSamples, Sum.Summary("taskSumUs"),
		Path.Summary("pathUs"), Delta.Summary("pairedDeltaNs"), Analysis.Summary("analysisNs")));
}

struct FSource final : IStreamSource3d
{
	FEntityGuid WrongWorld{};

	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte>, const std::atomic<bool>&) const override
	{
		if (WrongWorld.IsValid())
		{
			Ticket.World = WrongWorld;
		}
		std::fill(Output.begin(), Output.end(), static_cast<std::byte>(Ticket.Request));
		return { Ticket, Output.size() };
	}
};

void StreamScale(FContext& Context, FWorkerPool& Pool)
{
	using E = EStreamResultType;
	constexpr std::size_t Batch = 16, Bytes = 4096, Jobs = 2;
	constexpr FEntityGuid World{ 13, 17 };
	const std::array Regions{ FStreamRegion3d{ { {}, { Batch - 1, 0, 0 } } } };
	const std::array All{ FStreamRegion3d{ { {}, { Batch, 0, 0 } } } };
	const FStreamBudget3d Budget{ Batch * Bytes, Batch, Jobs * Bytes, Jobs, 0 };
	auto Source = std::make_shared<FSource>();
	FWorldStreaming3d Stream(Pool, World, KGrid, Budget);
	for (std::size_t I = 0; I <= Batch; ++I)
	{
		const auto C = Cell(Home(I));
		MAHO_TEST_REQUIRE(Context, Stream.Register({ C.Key, C.Bounds, 0, { 1, Bytes, 0, Source, {} } }));
	}
	std::array<std::shared_ptr<const FStreamPayload3d>, Batch> Readers;
	FSamples Cycle, Wait;
	FMemorySnapshot Warm{};
	for (std::size_t Pass = 0; Pass < KWarm + KSamples; ++Pass)
	{
		if (Pass == KWarm)
		{
			Warm = FMemory::CaptureSnapshot();
		}
		const auto Step = 2 * Pass + 1;
		const auto Begin = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Request(Step, All) == E::TooLarge && Stream.GetRevision() == Step - 1);
		MAHO_TEST_REQUIRE(Context, Stream.Request(Step, Regions) == E::Accepted);
		if (Pass)
		{
			MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::BlockedByReaders && Stream.GetStats().Backlog == Batch);
			for (std::size_t I = 0; I < Batch; ++I)
			{
				MAHO_TEST_REQUIRE(Context, Readers[I] && Readers[I]->Bytes().front() == static_cast<std::byte>(Readers[I]->Ticket.Request));
				Readers[I].reset();
			}
			MAHO_TEST_REQUIRE(Context, Stream.Pump() == E::Pending);
		}
		// Cancel both dispatched jobs before collecting, regardless of worker completion order.
		Stream.Cancel();
		MAHO_TEST_REQUIRE(Context, Stream.GetStats().InFlight.Entries == Jobs && Stream.GetStats().Readers.Bytes == 0);
		MAHO_TEST_REQUIRE(Context, Stream.Request(Step, Regions) == E::Accepted);
		const auto Requested = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready);
		const auto Ready = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Commit(Step) == E::Committed && Stream.GetChanges().size() == Batch);
		for (std::size_t I = 0; I < Batch; ++I)
		{
			const auto Key = Cell(Home(I)).Key;
			Readers[I] = Stream.Acquire(Key);
			MAHO_TEST_REQUIRE(Context, Readers[I] && Readers[I]->Ticket.Request == Step * Batch + I + 1
				&& Stream.GetChanges()[I].After == Readers[I]->Ticket && !Stream.GetChanges()[I].Before.Request);
		}
		MAHO_TEST_REQUIRE(Context, Stream.Request(Step + 1, {}) == E::Accepted
			&& Stream.Commit(Step + 1) == E::Committed && Stream.GetChanges().size() == Batch);
		const auto End = FClock::now();
		const auto Stats = Stream.GetStats();
		MAHO_TEST_REQUIRE(Context, Stats.Readers.Bytes == Budget.MaxBytes && Stats.Resident.Bytes == 0
			&& Stats.Stale == (Pass + 1) * Jobs && Stats.Cancelled == Stats.Stale && Stats.Rejected == Pass + 1
			&& Stats.Unloads == Batch * (Pass + 1) && Stats.Loads == (Batch + Jobs) * (Pass + 1));
		for (std::size_t I = 0; I < Batch; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Stream.GetChanges()[I].Before == Readers[I]->Ticket
				&& !Stream.GetChanges()[I].After.Request && !Stream.Acquire(Readers[I]->Ticket.Key));
		}
		if (Pass >= KWarm)
		{
			Cycle.Values[Pass - KWarm] = Ns(Begin, End);
			Wait.Values[Pass - KWarm] = Ns(Requested, Ready);
		}
	}
	const auto End = FMemory::CaptureSnapshot();
	Readers.fill(nullptr);
	const auto Stats = Stream.GetStats();
	MAHO_TEST_REQUIRE(Context, !Stats.Bytes() && Stats.PeakBytes == Budget.MaxBytes && Stats.PeakBacklog == Batch);
	Context.Report(std::format("scaleStream samples={} cycles={} rejected={} cancelled={} stale={} loads={} reloads={}"
		" peakBytes={} flightBytes={} peakBacklog={} {} {} {}", KSamples, KSamples + KWarm, Stats.Rejected,
		Stats.Cancelled, Stats.Stale, Stats.Loads, Stats.Reloads, Stats.PeakBytes, Stats.PeakInFlightBytes,
		Stats.PeakBacklog, Memory(Warm, End), Cycle.Summary("cycleNs"), Wait.Summary("waitNs")));

	// Even a correctly sized receipt with matching slot, registration, request and version
	// cannot publish across a world lifetime boundary.
	auto Stale = std::make_shared<FSource>();
	Stale->WrongWorld = World;
	FWorldStreaming3d Next(Pool, { 13, 18 }, KGrid, Budget);
	MAHO_TEST_REQUIRE(Context, Next.Register({ {}, { {}, {} }, 0, { 1, Bytes, 0, Stale, {} } }));
	MAHO_TEST_REQUIRE(Context, Next.Request(1, Regions) == E::Accepted && Next.Wait() == E::SourceFailed);
	MAHO_TEST_REQUIRE(Context, !Next.Acquire({}) && !Next.GetRevision() && Next.GetStats().Failures == 1);
}

void Shutdown(FContext& Context, FEngineRuntime& Runtime, IECSService& Service)
{
	const auto* ServiceType = TypeToken<IECSService>();
	const auto* Component = TypeToken<FTransformComponent>();
	auto* Old = Service.CreateRegistry("Departing");
	MAHO_TEST_REQUIRE(Context, Old && Old->ConfigureChanges(1));
	const auto Stale = Old->CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Stale.IsValid() && Old->PublishChanges());
	const auto Cursor = Old->ReadChanges({}).Upper;
	MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Old));
	auto* Current = Service.CreateRegistry("Current");
	MAHO_TEST_REQUIRE(Context, Current && Current->ConfigureChanges(1));
	const auto Fresh = Current->CreateEntity(FTransformComponent{ { 1, 2, 3 } });
	MAHO_TEST_REQUIRE(Context, Fresh.IsValid() && Fresh.Index == Stale.Index && Current->PublishChanges());
	MAHO_TEST_REQUIRE(Context, Current->ReadChanges(Cursor).Status == EChangeStatusType::Rebuild
		&& !Current->GetComponentConstRaw(Stale, Component));
	const auto* Pose = std::as_const(*Current).GetComponent<FTransformComponent>(Fresh);
	auto* Tasks = Runtime.GetTaskSystem();
	MAHO_TEST_REQUIRE(Context, Tasks && Pose && GetServiceRegistry().FindRaw(ServiceType) == &Service);
	(void)Tasks->Advance(1);
	std::array<float, 64> Results{};
	for (auto& Result : Results)
	{
		(void)Tasks->AddTask("ReadPose", [&](FTaskBuilder& Builder)
		{
			return [Read = Builder.Read(*Pose), Write = Builder.Write(Result)] { *Write = Read->Position.Z; };
		});
	}
	// No explicit Wait here. Runtime must drain the borrowers before the owning DLL goes away.
	Runtime.Shutdown();
	MAHO_TEST_REQUIRE(Context, std::ranges::all_of(Results, [](float Value) { return Value == 3; }));
	MAHO_TEST_REQUIRE(Context, !Runtime.GetTaskSystem() && !Runtime.GetWorkerPool()
		&& !Runtime.GetModules().InstalledCount() && !GetServiceRegistry().FindRaw(ServiceType)
		&& InternTypeToken(TypeSpelling<FTransformComponent>()) == Component);
}

void CheckScale(FContext& Context)
{
	std::latch Workers(2);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS", "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Pool && Pool->GetWorkerCount() == 2 && Service);
	for (int I = 0; I < 2; ++I)
	{
		Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->arrive_and_wait(); }, &Workers });
	}
	Workers.wait();
	GraphScale(Context, *Pool);
	if (Context.IsAborted()) return;
	StreamScale(Context, *Pool);
	if (Context.IsAborted()) return;
	for (const auto Count : { 10000u, 100000u, 1000000u })
	{
		auto* Registry = Service->CreateRegistry("SpatialScale");
		MAHO_TEST_REQUIRE(Context, Registry);
		{
			FScene Scene{ *Registry };
			Scene.Build(Context, Count);
			if (Context.IsAborted()) return;
			Scene.Move(Context, 1, 10);
			if (Context.IsAborted()) return;
			if (Count == 100000)
			{
				Scene.Move(Context, 1, 10, Count);
				if (Context.IsAborted()) return;
			}
			Scene.Move(Context, 1, Count / 100);
			if (Context.IsAborted()) return;
			Scene.Move(Context, 100, 10);
			if (Context.IsAborted()) return;
			Scene.Probe(Context);
			if (Context.IsAborted()) return;
			Scene.Overlap(Context);
			if (Context.IsAborted()) return;
		}
		MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
	}
	Shutdown(Context, Runtime, *Service);
}
} // namespace

MAHO_TEST_CASE("World.SpatialScale", CheckScale)
