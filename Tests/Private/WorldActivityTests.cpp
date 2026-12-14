/// @file Spatial wakeups, revision barriers and sparse fixed-step delivery in a real registry.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/SimulationClock.h>
#include <GameWorld/WorldActivity.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <latch>

namespace
{
using namespace Maho;
using EWorldStatus = EActivityStatusType;
using EMode = EEntityActivityType;
using EResult = EActiveSetStatusType;
constexpr FEntityGuid KWorld{ 31, 1 };
constexpr FWorldCell3d KLeft{ -1, 0, 0 };
constexpr FWorldCell3d KRight{ 0, 0, 0 };

struct FState { EMode Mode; };
struct FNoise { int Value; };

FBox3d Box(double X, double End, double Y = 0)
{
	return { { X, Y, 0 }, { End, Y, 0 } };
}

EMode Classify(const IECSRegistry& Registry, FEntity Entity)
{
	const auto* State = Registry.GetComponent<FState>(Entity);
	return State ? State->Mode : EMode::Excluded;
}

bool Select(FWorldActivity3d& World, std::size_t System, std::initializer_list<FEntity> Expected)
{
	if (World.Prepare(System, Classify) != EResult::Ready || World.Selection(System).size() != Expected.size())
	{
		return false;
	}
	for (const auto Entity : Expected)
	{
		if (std::ranges::count(World.Selection(System), Entity, &FActiveEntity::Entity) != 1)
		{
			return false;
		}
	}
	return true;
}

void CheckTransitions(Test::FCaseContext& Context, IECSRegistry& Registry, IECSRegistry& Foreign)
{
	const auto A = Registry.CreateEntity(FState{ EMode::OnChange }, FNoise{});
	const auto B = Registry.CreateEntity(FState{ EMode::Continuous });
	const auto C = Registry.CreateEntity(FState{ EMode::Sleeping });
	const auto D = Registry.CreateEntity(FState{ EMode::Excluded });
	const auto Other = Foreign.CreateEntity(FState{ EMode::Continuous });
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(16));
	FSparsePartition3d Partition({ {}, 10 });
	// A extends beyond the home cell into the adjacent cell at x=2.
	MAHO_TEST_REQUIRE(Context, Partition.Register({ KLeft, Box(-10, 3), true })
		&& Partition.Register({ KRight, Box(0, 10), true }));
	FWorldActivity3d World(KWorld, Registry);
	const auto Fast = World.RegisterSystem(4, 4, { TypeToken<FState>() });
	const auto Slow = World.RegisterSystem(4, 4);
	const std::array Cells{ FActivityCell3d{ KRight, 0, 4 }, FActivityCell3d{ KLeft, 0, 3 } };
	const std::array Rows{
		FActivityMember3d{ A, KLeft, 3, Box(-1, 2) }, FActivityMember3d{ B, KRight, 4, Box(2, 3) },
		FActivityMember3d{ C, KRight, 4, Box(3, 3) }, FActivityMember3d{ D, KRight, 4, Box(2, 2) } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 1, 0, Cells, Rows }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast)
		&& Select(World, Slow, {}) && World.Acknowledge(Slow));
	const std::array Interest{ FActivityInterest3d{ Fast, Box(2, 3) }, FActivityInterest3d{ Slow, Box(2, 2) } };
	const FActivityPublication3d Update{ KWorld, 2, 1, {}, {}, Interest };
	const auto Target = World.Resolve(A);
	MAHO_TEST_REQUIRE(Context, World.PreparePublish(Update, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.GetRevision() == 1 && !World.TryWake(Fast, Target)
		&& World.Prepare(Fast, Classify) == EResult::Busy && World.Publish(Update, Partition) == EWorldStatus::Busy);
	World.CancelPublish();
	MAHO_TEST_CHECK(Context, World.GetRevision() == 1 && World.Backlog(Fast).Pending == 0);
	MAHO_TEST_REQUIRE(Context, World.Publish(Update, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.GetWork().Queries == 2 && World.GetWork().CellHits == 4);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, { A, B }) && Select(World, Slow, { A, B }));
	MAHO_TEST_CHECK(Context, World.Publish(Update, Partition) == EWorldStatus::Busy && !World.TryWake(Fast, Target));
	World.Cancel(Slow);
	MAHO_TEST_REQUIRE(Context, World.Acknowledge(Fast) && !World.Acknowledge(Slow));
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, { B }) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { A, B }) && World.Acknowledge(Slow));

	// A write outside the watched set is visible only to the unfiltered system.
	++Registry.GetComponent<FNoise>(A)->Value;
	MAHO_TEST_CHECK(Context, World.Prepare(Fast, Classify) == EResult::Pending);
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Select(World, Fast, { B }) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { A, B }) && World.Acknowledge(Slow));
	Registry.GetComponent<FState>(A)->Mode = EMode::OnChange;
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Select(World, Fast, { A, B }) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { A, B }) && World.Acknowledge(Slow));

	// Movement inside a cell is independent of ECS column changes. No-op edits do not wake.
	std::array Move{ FActivityMember3d{ A, KLeft, 3, Box(2.5, 3), 3 } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 3, 1, {}, Move }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.GetWork().Queries == 0 && World.GetWork().MembersTested == 1);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, { A, B }) && World.Acknowledge(Fast)
		&& Select(World, Slow, { B }) && World.Acknowledge(Slow));
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 4, 1, {}, Move }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.GetWork().Notifications == 0 && World.Resolve(A) == Target);
	MAHO_TEST_REQUIRE(Context, World.TryWake(Slow, Target) && World.TryWake(Slow, Target)
		&& World.TryWake(Slow, World.Resolve(D)) && World.TryWake(Slow, World.Resolve(C)));
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { A, B, C }) && World.Acknowledge(Slow));
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { B }) && World.Acknowledge(Slow));

	const auto Alarm = World.Schedule(Fast, Target, 10);
	MAHO_TEST_REQUIRE(Context, Alarm && World.TryWake(Slow, Target));
	const std::array Change{ FActivityCell3d{ KLeft, 3, 0 } };
	Move[0] = { A, KRight, 4, Box(3, 4), 3 };
	MAHO_TEST_REQUIRE(Context, Partition.SetLoaded(KLeft, false));
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 5, 2, Change, Move }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.Backlog(Fast).Scheduled == 0 && World.Backlog(Slow).Occupied == 0
		&& !World.TryWake(Fast, Target) && World.GetMemberCount() == 4);
	const std::array Return{ FActivityCell3d{ KLeft, 0, 9 } };
	Move[0] = { A, KLeft, 9, Box(-1, 2), 4 };
	MAHO_TEST_REQUIRE(Context, Partition.SetLoaded(KLeft, true)
		&& World.Publish({ KWorld, 6, 2, Return, Move }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, !World.TryWake(Slow, Target) && World.Resolve(A).Binding == 6);
	const std::array Higher{ FActivityInterest3d{ Slow, Box(2, 2, 1) } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 7, 2, {}, {}, Higher }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, {}) && World.Acknowledge(Slow));
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, { A, B }) && World.Acknowledge(Fast));

	// Reject the entire batch after a valid retirement and one invalid member.
	const auto Current = World.Resolve(A);
	MAHO_TEST_REQUIRE(Context, World.TryWake(Slow, Current) && World.Schedule(Fast, Current, 100));
	const std::array Replace{ FActivityCell3d{ KLeft, 9, 10 } };
	Move[0] = { Other, KRight, 4, Box(0, 0) };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 8, 2, Replace, Move }, Partition) == EWorldStatus::InvalidMember);
	Move[0] = { A, KRight, 4, Box(-2, 0), 9 };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 8, 2, Replace, Move }, Partition) == EWorldStatus::InvalidMember);
	Move[0] = { A, KRight, 4, Box(2, 2), 3 };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 8, 2, Replace, Move }, Partition) == EWorldStatus::InvalidMember);
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 8, 2, Change }, Partition) == EWorldStatus::InvalidCell);
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 7, 2 }, Partition) == EWorldStatus::InvalidRevision
		&& World.Publish({ KWorld, 8, 1 }, Partition) == EWorldStatus::InvalidRevision);
	MAHO_TEST_CHECK(Context, World.Publish({ { 2, 1 }, 8, 2 }, Partition) == EWorldStatus::InvalidWorld);
	MAHO_TEST_CHECK(Context, World.GetRevision() == 7 && World.Resolve(A) == Current
		&& World.Backlog(Slow).Pending == 1 && World.Backlog(Fast).Scheduled == 1);
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 8, 2, Replace }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, !World.Resolve(A).Binding && World.GetMemberCount() == 3
		&& World.Backlog(Slow).Occupied == 0 && World.Backlog(Fast).Occupied == 0);

	const auto Old = World.Resolve(B);
	MAHO_TEST_REQUIRE(Context, World.TryWake(Fast, Old) && World.Schedule(Fast, Old, 3));
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(B));
	const auto New = Registry.CreateEntity(FState{ EMode::Sleeping });
	MAHO_TEST_REQUIRE(Context, New.Index == B.Index && New != B && Registry.PublishChanges());
	const std::array Swap{ FActivityMember3d{ New, KRight, 4, Box(2, 2) }, FActivityMember3d{ B, KRight, 0, {}, 4 } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 9, 3, {}, Swap }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, !World.TryWake(Fast, Old) && World.Backlog(Fast).Scheduled == 0);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, World.TryWake(Fast, World.Resolve(New)) && Select(World, Fast, { New })
		&& World.Acknowledge(Fast));
	Registry.Clear();
}

void CheckTimers(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	const auto A = Registry.CreateEntity(FState{ EMode::Sleeping });
	const auto B = Registry.CreateEntity(FState{ EMode::Sleeping });
	const auto C = Registry.CreateEntity(FState{ EMode::Sleeping });
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(16));
	FSparsePartition3d Partition;
	MAHO_TEST_REQUIRE(Context, Partition.Register({ KRight, Box(0, 10), true }));
	const std::array Cells{ FActivityCell3d{ KRight, 0, 1 } };
	const std::array Rows{ FActivityMember3d{ A, KRight, 1, Box(0, 0) },
		FActivityMember3d{ B, KRight, 1, Box(1, 1) }, FActivityMember3d{ C, KRight, 1, Box(2, 2) } };
	FWorldActivity3d World(KWorld, Registry);
	const auto Fast = World.RegisterSystem(2, 2);
	const auto Slow = World.RegisterSystem(1, 2);
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 1, 0, Cells, Rows }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast));
	const auto First = World.Resolve(A);
	const auto Second = World.Resolve(B);
	const auto Third = World.Resolve(C);
	auto Alien = First;
	++Alien.World.High;
	MAHO_TEST_CHECK(Context, !World.Schedule(Fast, Alien, 1));
	const auto Old = World.Schedule(Fast, First, 1);
	const auto Alarm = World.Schedule(Fast, First, 501);
	MAHO_TEST_REQUIRE(Context, Alarm && Old && Old != Alarm && !World.Unschedule(Fast, First, Old));
	for (int I = 0; I < 1000; ++I)
	{
		const auto Cancelled = World.Schedule(Fast, Third, 1000000);
		MAHO_TEST_REQUIRE(Context, Cancelled && World.Unschedule(Fast, Third, Cancelled));
	}
	MAHO_TEST_REQUIRE(Context, World.Schedule(Fast, Second, 501) && World.Schedule(Slow, First, 501));
	MAHO_TEST_CHECK(Context, !World.TryWake(Fast, Third) && !World.Schedule(Fast, Third, 1));
	const std::array Large{ FActivityInterest3d{ Fast, Box(0, 2) } };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 2, 1, {}, {}, Large }, Partition) == EWorldStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, World.GetRevision() == 1 && World.Backlog(Fast).Occupied == 2
		&& !World.Backlog(Fast).Pending && World.Backlog(Fast).Scheduled == 2);

	FSimulationClock Clock(1.0 / 60.0);
	MAHO_TEST_REQUIRE(Context, Clock.RequestSteps(500));
	for (std::uint64_t I = 1; I <= 500; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Clock.CommitStep());
		MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, I + 1, Clock.CompletedSteps() }, Partition) == EWorldStatus::Ready);
		MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast));
		MAHO_TEST_CHECK(Context, !World.GetWork().MembersTested && !World.GetWork().Queries
			&& !World.Stats(Fast).Classifications && !World.Stats(Fast).BaselineRows);
	}
	Clock.SetPaused(true);
	MAHO_TEST_REQUIRE(Context, Clock.Accumulate(600.0) && !Clock.CanStep() && Clock.CompletedSteps() == 500);
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 502, Clock.CompletedSteps() }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, Clock.RequestSteps() && Clock.CommitStep() && !Clock.CanStep());
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 503, Clock.CompletedSteps() }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, World.Backlog(Fast).Due == 2 && Select(World, Fast, { A, B }));
	MAHO_TEST_CHECK(Context, World.Selection(Fast).front().Entity == A && !World.Unschedule(Fast, First, Alarm));
	World.Cancel(Fast);
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, { A, B }) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, Select(World, Fast, {}) && World.Acknowledge(Fast));
	MAHO_TEST_REQUIRE(Context, World.TryWake(Slow, Second));
	MAHO_TEST_CHECK(Context, World.Prepare(Slow, Classify) == EResult::CapacityExceeded
		&& World.Selection(Slow).empty() && !World.Acknowledge(Slow));
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 504, 505 }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_CHECK(Context, World.Backlog(Slow).LatestOverdue == 4 && World.Backlog(Slow).LongestWait == 4
		&& World.Backlog(Fast).Occupied == 0);
	const std::array Remove{ FActivityMember3d{ B, KRight, 0, {}, 1 } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 505, 505, {}, Remove }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Select(World, Slow, { A }) && World.Acknowledge(Slow));
	MAHO_TEST_CHECK(Context, World.Backlog(Slow).Occupied == 0);
	Registry.Clear();
}

// Exhaustive comparison of the two committed endpoint states. No cell queries
// or world-side counters participate in this reference.
void CompareEndpoints(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	FSparsePartition3d Partition({ {}, 10 });
	std::array<FActivityCell3d, 4> Cells{};
	for (std::size_t I = 0; I < Cells.size(); ++I)
	{
		const FWorldCell3d Key{ static_cast<std::int64_t>(I), 0, 0 };
		const auto X = static_cast<double>(I) * 10.0;
		MAHO_TEST_REQUIRE(Context, Partition.Register({ Key, Box(X, X + 11.0), true }));
		Cells[I] = { Key, 0, I + 1 };
	}
	std::array<FActivityMember3d, 64> Rows{};
	for (std::size_t I = 0; I < Rows.size(); ++I)
	{
		const auto X = static_cast<double>(I % 40);
		const auto& Cell = Cells[I % 40 / 10];
		Rows[I] = { Registry.CreateEntity(FState{ EMode::OnChange }), Cell.Key, Cell.AfterRequest, Box(X, X + 1) };
	}
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(16));
	FWorldActivity3d World(KWorld, Registry);
	const auto Reader = World.RegisterSystem(64, 64);
	FBox3d Region = Box(0, 3);
	std::array Interest{ FActivityInterest3d{ Reader, Region } };
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 1, 0, Cells, Rows, Interest }, Partition) == EWorldStatus::Ready);
	MAHO_TEST_REQUIRE(Context, World.Prepare(Reader, Classify) == EResult::Ready && World.Acknowledge(Reader));
	const std::array Duplicates{ Interest.front(), Interest.front() };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 2, 1, {}, {}, Duplicates }, Partition) == EWorldStatus::InvalidInterest);
	auto Duplicate = Rows[0];
	Duplicate.BeforeRequest = Duplicate.Request;
	const std::array Repeated{ Duplicate, Duplicate };
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 2, 1, {}, Repeated }, Partition) == EWorldStatus::InvalidMember);
	const std::array Shrink{ FActivityCell3d{ KRight, 1, 1 } };
	MAHO_TEST_REQUIRE(Context, Partition.Update(KRight, { KRight, Box(0, 5), true }));
	MAHO_TEST_CHECK(Context, World.Publish({ KWorld, 2, 1, Shrink }, Partition) == EWorldStatus::InvalidCell);
	MAHO_TEST_REQUIRE(Context, Partition.Update(KRight, { KRight, Box(0, 11), true }));
	for (std::size_t Step = 1; Step <= 128; ++Step)
	{
		const auto Old = Rows;
		const auto Before = Region;
		const auto Begin = static_cast<double>((Step * 7) % 40);
		Region = Box(Begin, Begin + static_cast<double>(Step % 17));
		Interest[0].Bounds = Region;
		std::array<FActivityMember3d, 7> Edits{};
		for (std::size_t I = 0; I < Edits.size(); ++I)
		{
			auto& Row = Rows[(Step * 23 + I * 11) % Rows.size()];
			const auto Index = (Step * 13 + I * 7) % 40;
			const auto X = static_cast<double>(Index);
			const auto& Cell = Cells[Index / 10];
			Row = { Row.Entity, Cell.Key, Cell.AfterRequest, Box(X, X + 1), Row.Request };
			Edits[I] = Row;
		}
		const FActivityPublication3d Update{ KWorld, Step + 1, Step, {}, Edits, Interest };
		MAHO_TEST_REQUIRE(Context, World.Publish(Update, Partition) == EWorldStatus::Ready
			&& World.Prepare(Reader, Classify) == EResult::Ready);
		const auto Selection = World.Selection(Reader);
		std::size_t Expected = 0;
		for (std::size_t I = 0; I < Rows.size(); ++I)
		{
			const auto& Row = Rows[I];
			const bool Inside = Row.Bounds.Min.X <= Region.Max.X && Row.Bounds.Max.X >= Region.Min.X;
			const bool PreviouslyOutside = Old[I].Bounds.Min.X > Before.Max.X || Old[I].Bounds.Max.X < Before.Min.X;
			const bool ExpectedWake = Inside && (PreviouslyOutside || Old[I].Bounds.Min.X != Row.Bounds.Min.X);
			Expected += ExpectedWake;
			MAHO_TEST_REQUIRE(Context, std::ranges::count(Selection, Row.Entity, &FActiveEntity::Entity)
				== static_cast<std::ptrdiff_t>(ExpectedWake));
		}
		MAHO_TEST_REQUIRE(Context, Selection.size() == Expected && World.Acknowledge(Reader));
	}
	Registry.Clear();
}

using FClock = std::chrono::steady_clock;

double Elapsed(FClock::time_point Begin)
{
	return std::chrono::duration<double, std::nano>(FClock::now() - Begin).count();
}

void Measure(Test::FCaseContext& Context, IECSRegistry& Registry, std::size_t Count)
{
	constexpr std::size_t KPerCell = 100;
	constexpr std::uint32_t KCapacity = 512;
	constexpr std::size_t KWarmup = 12;
	constexpr std::size_t KSamples = 101;
	FSparsePartition3d Partition({ {}, static_cast<double>(KPerCell) });
	std::vector<FActivityCell3d> Cells(Count / KPerCell);
	std::vector<FActivityMember3d> Rows(Count);
	MAHO_TEST_REQUIRE(Context, Partition.Reserve(Cells.size()));
	for (std::size_t I = 0; I < Count; ++I)
	{
		const auto Cell = I / KPerCell;
		const FWorldCell3d Key{ static_cast<std::int64_t>(Cell), 0, 0 };
		const auto X = static_cast<double>(I);
		if (I % KPerCell == 0)
		{
			Cells[Cell] = { Key, 0, Cell + 1 };
			MAHO_TEST_REQUIRE(Context, Partition.Register({ Key, Box(X, X + KPerCell), true }));
		}
		Rows[I] = { Registry.CreateEntity(FState{ EMode::OnChange }), Key, Cell + 1, Box(X, X) };
	}
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(64));
	const auto Before = FMemory::CaptureSnapshot();
	FWorldActivity3d World(KWorld, Registry);
	const auto System = World.RegisterSystem(KCapacity, KCapacity, { TypeToken<FState>() });
	const auto Registered = FMemory::CaptureSnapshot();
	const std::array Initial{ FActivityInterest3d{ System, Box(0, 0.5) } };
	const auto Start = FClock::now();
	MAHO_TEST_REQUIRE(Context, World.Publish({ KWorld, 1, 0, Cells, Rows, Initial }, Partition) == EWorldStatus::Ready);
	const auto Load = Elapsed(Start);
	const auto Loaded = FMemory::CaptureSnapshot();
	// One moved row or a point moving between disjoint locations. At an
	// exact shared face a point intersects both closed cell envelopes.
	MAHO_TEST_REQUIRE(Context, World.ConfigureScratch({ .MemberEdits = 1, .QueryHits = 2, .ActionsPerSystem = 2 }));
	const auto Resident = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Resident.TotalCurrentBytes < Loaded.TotalCurrentBytes);
	const auto Scan = FClock::now();
	MAHO_TEST_REQUIRE(Context, Select(World, System, { Rows[0].Entity }) && World.Acknowledge(System));
	const auto Baseline = Elapsed(Scan);
	MAHO_TEST_CHECK(Context, World.Stats(System).BaselineRows == Count);
	Context.Report(std::format("activityInit rows={} loadNs={:.0f} baselineNs={:.0f} systemBytes={} directoryAndScratchBytes={}"
		" residentBytes={} loadAllocs={} processPeakBytes={}", Count, Load, Baseline,
		Registered.TotalCurrentBytes - Before.TotalCurrentBytes, Loaded.TotalCurrentBytes - Registered.TotalCurrentBytes,
		Resident.TotalCurrentBytes - Registered.TotalCurrentBytes,
		Loaded.TotalAllocCount - Registered.TotalAllocCount, Loaded.TotalPeakBytes));

	std::uint64_t Step = 0;
	for (const auto Mode : { 0, 1, 2, 3 })
	{
		std::array<double, KSamples> Times{};
		std::size_t WorstMembers = 0;
		std::size_t WorstNodes = 0;
		FMemorySnapshot Warm{};
		for (std::size_t I = 0; I < KWarmup + KSamples; ++I)
		{
			++Step;
			const auto Index = Mode == 2 ? ((I + 1) * 7919 % Count) : 0;
			const auto X = static_cast<double>(Index);
			const std::array Position{ FActivityInterest3d{ System, Box(X, X) } };
			auto Change = Rows[0];
			Change.BeforeRequest = Change.Request;
			const auto Shift = I % 2 == 0 ? 0.25 : 0.0;
			Change.Bounds = Box(Shift, Shift);
			FActivityPublication3d Update{ KWorld, Step + 1, Step };
			if (Mode == 1)
			{
				Update.Members = std::span(&Change, 1);
			}
			if (Mode == 2)
			{
				Update.Interests = Position;
			}
			if (I == KWarmup)
			{
				Warm = FMemory::CaptureSnapshot();
			}
			const auto Begin = FClock::now();
			if (Mode == 3)
			{
				for (std::size_t J = 0; J < KCapacity; ++J)
				{
					MAHO_TEST_REQUIRE(Context, World.Schedule(System, World.Resolve(Rows[J].Entity), Step));
				}
			}
			MAHO_TEST_REQUIRE(Context, World.Publish(Update, Partition) == EWorldStatus::Ready
				&& World.Prepare(System, Classify) == EResult::Ready);
			const auto Selection = World.Selection(System);
			MAHO_TEST_REQUIRE(Context, Selection.size() == (Mode == 3 ? KCapacity : (Mode == 0 ? 0u : 1u)));
			for (std::size_t J = 0; J < Selection.size(); ++J)
			{
				MAHO_TEST_REQUIRE(Context, Selection[J].Entity == Rows[Index + J].Entity);
			}
			MAHO_TEST_REQUIRE(Context, World.Acknowledge(System));
			if (I >= KWarmup)
			{
				Times[I - KWarmup] = Elapsed(Begin);
			}
			const auto Stats = World.Stats(System);
			const auto& Work = World.GetWork();
			WorstMembers = (std::max)(WorstMembers, Work.MembersTested);
			WorstNodes = (std::max)(WorstNodes, Work.Nodes);
			MAHO_TEST_REQUIRE(Context, !Stats.BaselineRows && !Stats.Records && !Stats.Retained
				&& !World.Backlog(System).Occupied && Stats.Classifications == Stats.Selected);
			MAHO_TEST_REQUIRE(Context, Work.Queries == (Mode == 2 ? 2u : 0u)
				&& Work.MembersTested <= (Mode == 2 ? 4 * KPerCell : (Mode == 1 ? 1u : 0u)));
		}
		const auto End = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, End.TotalAllocCount == Warm.TotalAllocCount
			&& End.TotalCurrentBytes == Warm.TotalCurrentBytes);
		std::sort(Times.begin(), Times.end());
		Context.Report(std::format("activityStep rows={} mode={} maxMembers={} maxNodes={} selected={} allocs={}"
			" p50Ns={:.0f} p99Ns={:.0f} maxNs={:.0f}", Count, Mode, WorstMembers, WorstNodes,
			World.Stats(System).Selected, End.TotalAllocCount - Warm.TotalAllocCount, Times[50], Times[99], Times.back()));
	}
	Registry.Clear();
}

void CheckActivity(Test::FCaseContext& Context)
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
	auto* Registry = Service->CreateRegistry("WorldActivity");
	auto* Foreign = Service->CreateRegistry("Foreign");
	MAHO_TEST_REQUIRE(Context, Registry && Foreign);
	CheckTransitions(Context, *Registry, *Foreign);
	if (!Context.IsAborted())
	{
		CheckTimers(Context, *Registry);
	}
	if (!Context.IsAborted())
	{
		CompareEndpoints(Context, *Registry);
	}
	for (const auto Count : { 10000u, 100000u, 1000000u })
	{
		if (!Context.IsAborted())
		{
			Measure(Context, *Registry, Count);
		}
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry) && Service->DestroyRegistry(Foreign));
}
} // namespace

MAHO_TEST_CASE("World.WorldActivity", CheckActivity)
