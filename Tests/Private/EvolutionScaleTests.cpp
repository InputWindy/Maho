/// @file CPU-only door evolution. Four independent registries receive the same
/// resolved step-end snapshots. Only dormant Through stamps may remain lazy.
/// Direction splits the active set but uses the same AdvanceDoor kernel.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <ECS/EntityColumns.h>
#include <GameWorld/DoorMotion.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <memory>
#include <numeric>
#include <random>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FIndex = std::uint32_t;
using FStep = std::uint64_t;
constexpr FIndex KRows = 100'000;
#if defined(_DEBUG)
constexpr FIndex KWarm = 1, KSamples = 2;
#else
constexpr FIndex KWarm = 8, KSamples = 104;
#endif
constexpr FDoorTravel Travel{ 1024, 1 };
static_assert(KWarm + KSamples < Travel.Limit);

enum class EPathType { All, Branch, Active, Direction };
struct FRow { FIndex Id; };
struct FState
{
	FDoorMotion Door{};
	FStep Arrival{};
	FIndex Reached{}, Count{};
	bool operator==(const FState&) const = default;
};
struct FChange
{
	FStep At{};
	FDoorInput Input{};
};
struct FCase
{
	FIndex Active;
	bool Scattered, Switching;
	FIndex Turnover() const { return Switching ? Active / 5 : 0; }
	FIndex Touched() const { return Active + (Active == KRows ? 0 : Turnover()); }
};

std::int64_t Ns(FClock::time_point Start, FClock::time_point End)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count();
}

struct FWork
{
	std::size_t Rows{}, Chunks{}, Ranges{}, Located{}, Calls{}, Arrivals{}, Moves{}, Records{};
	std::int64_t Time{}, Maintenance{};
};

// Maintain one or two dense lists by swap removal. Physical order never
// determines the target or feedback. Changes apply after all column borrows.
struct FMembership { FIndex Group{}, Offset{}; }; // Group zero sleeps.
struct FMove { FIndex Id, Group; };
struct FList
{
	std::vector<FActiveEntity> Members;
	std::vector<FIndex> Ids;
};

struct FTrial
{
	IECSRegistry& R;
	EPathType Path;
	TEntityColumns<TWrite<FState>, TRead<FRow>> Plan;
	TEntityColumns<TRead<FState>, TRead<FRow>> Inspect;
	std::vector<FEntity> Actors;
	std::vector<FMembership> Membership;
	std::array<FList, 2> Lists;
	std::vector<FActiveEntity> Wakes;
	std::vector<FMove> Moves;
	FChangeCursor Cursor{};
	std::array<std::int64_t, KSamples> Times{}, Maintenance{};
	FWork Total{};
	std::uint64_t Allocations{}, Frees{}, JournalBytes{};

	FTrial(IECSRegistry& Registry, EPathType Type)
		: R(Registry), Path(Type), Plan(R.Query(), EColumnGroupingType::Radix), Inspect(R.Query()) {}

	bool Indexed() const { return Path == EPathType::Active || Path == EPathType::Direction; }
	FIndex Group(const FDoorMotion& D) const
	{
		if (D.bBlocked || D.Position == D.Target) { return 0; }
		return Path == EPathType::Direction && D.Position > D.Target ? 2u : 1u;
	}

	std::size_t IndexBytes() const
	{
		auto Bytes = Actors.capacity() * sizeof(FEntity) + Membership.capacity() * sizeof(FMembership)
			+ Wakes.capacity() * sizeof(FActiveEntity) + Moves.capacity() * sizeof(FMove);
		for (const auto& L : Lists)
		{
			Bytes += L.Members.capacity() * sizeof(FActiveEntity) + L.Ids.capacity() * sizeof(FIndex);
		}
		return Bytes;
	}

	bool Initialize()
	{
		if (Indexed()) { Actors.reserve(KRows); }
		for (FIndex I = 0; I < KRows; ++I)
		{
			const auto Entity = R.CreateEntity(FRow{ I }, FState{});
			if (!Entity.IsValid()) { return false; }
			if (Indexed()) { Actors.push_back(Entity); }
		}
		const auto Chunks = R.GetChunkCount();
		Inspect.Reserve(0, Chunks);
		Plan.Reserve(Indexed() ? KRows : 0, Chunks);
		if (Indexed())
		{
			Membership.resize(KRows);
			Moves.reserve(KRows);
			Wakes.reserve(KRows);
			for (FIndex I = 0; I < (Path == EPathType::Direction ? 2u : 1u); ++I)
			{
				Lists[I].Members.reserve(KRows);
				Lists[I].Ids.reserve(KRows);
			}
			// Exercise the plan's lazy radix scratch at capacity before measuring.
			for (auto I = KRows; I; --I) { Wakes.push_back({ Actors[I - 1], {} }); }
			if (!Plan.ForEachSelected(Wakes, [](auto, auto, auto) {})) { return false; }
			Wakes.clear();
		}
		const auto Before = FMemory::CaptureSnapshot();
		if (!R.ConfigureChanges(KRows)) { return false; }
		JournalBytes = FMemory::CaptureSnapshot().TotalCurrentBytes - Before.TotalCurrentBytes;
		return true;
	}

	void Move(FIndex Id, FIndex Next)
	{
		auto& Entry = Membership[Id];
		if (Entry.Group)
		{
			auto& Old = Lists[Entry.Group - 1];
			Old.Members[Entry.Offset] = Old.Members.back();
			Old.Ids[Entry.Offset] = Old.Ids.back();
			Membership[Old.Ids.back()].Offset = Entry.Offset;
			Old.Ids.pop_back();
			Old.Members.pop_back();
		}
		Entry.Group = Next;
		if (Next)
		{
			auto& New = Lists[Next - 1];
			Entry.Offset = static_cast<FIndex>(New.Ids.size());
			New.Ids.push_back(Id);
			New.Members.push_back({ Actors[Id], {} });
		}
	}

	bool Reset(std::span<const FState> Initial, FStep Step)
	{
		Total = {};
		Allocations = Frees = 0;
		for (auto& List : Lists) { List.Ids.clear(); List.Members.clear(); }
		std::fill(Membership.begin(), Membership.end(), FMembership{});
		R.BeginFrame(Step);
		const auto Load = [&](FEntityChunkInfo Info, TWriteSpan<FState> States, TReadSpan<FRow> Rows)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				const auto Id = Rows[I].Id;
				States[I] = Initial[Id];
				if (Indexed()) { Move(Id, Group(States[I].Door)); }
			}
		};
		if (!Plan.ForEachChunk(Load) || !R.PublishChanges()) { return false; }
		Cursor = R.ReadChanges({}).Upper;
		return Plan.Stats().Rows == KRows;
	}

	template<EPathType Type>
	bool Execute(FStep Step, std::span<const FChange> Changes, std::span<const FIndex> InputIds, FWork& Work)
	{
		constexpr bool Selected = Type == EPathType::Active || Type == EPathType::Direction;
		const auto Start = FClock::now();
		R.BeginFrame(Step);
		const auto Edit = FClock::now();
		if constexpr (Selected)
		{
			Moves.clear();
			Wakes.clear();
			for (auto Id : InputIds)
			{
				if (!Membership[Id].Group) { Wakes.push_back({ Actors[Id], {} }); }
			}
		}
		const auto Prepared = FClock::now();
		bool Valid = true;
		const auto Update = [&](FEntityChunkInfo Info, TWriteSpan<FState> States, TReadSpan<FRow> Rows)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				const auto Id = Rows[I].Id;
				auto& State = States[I];
				const auto* Input = Changes[Id].At == Step ? &Changes[Id].Input : nullptr;
				if constexpr (Type == EPathType::Branch)
				{
					if (!Input && !Group(State.Door)) { continue; }
				}
				FDoorFeedback Feedback;
				if (!AdvanceDoor(State.Door, Travel, Step, Feedback, Input)) { Valid = false; return; }
				++Work.Calls;
				if (Feedback.ArrivedAt)
				{
					State.Arrival = Feedback.ArrivedAt;
					State.Reached = Feedback.ArrivedPosition;
					++State.Count;
					++Work.Arrivals;
				}
				if constexpr (Selected)
				{
					if (Input || Feedback.ArrivedAt)
					{
						const auto Next = Group(State.Door);
						if (Membership[Id].Group != Next) { Moves.push_back({ Id, Next }); }
					}
				}
			}
		};
		const auto Collect = [&]
		{
			const auto& Stats = Plan.Stats();
			Work.Rows += Stats.Rows;
			Work.Chunks += Stats.BoundChunks;
			Work.Ranges += Stats.Ranges;
			Work.Located += Stats.LocatedRows;
		};
		if constexpr (Selected)
		{
			const auto Run = [&](const auto& Batch)
			{
				if (Batch.empty()) { return true; }
				if (!Plan.ForEachSelected(Batch, Update)) { return false; }
				Collect();
				return true;
			};
			if (!Run(Lists[0].Members) || !Run(Lists[1].Members) || !Run(Wakes)) { return false; }
		}
		else
		{
			if (!Plan.ForEachChunk(Update)) { return false; }
			Collect();
		}
		const auto Updated = FClock::now();
		if constexpr (Selected)
		{
			for (const auto Change : Moves) { Move(Change.Id, Change.Group); }
			Work.Moves = Moves.size();
		}
		const auto Maintained = FClock::now();
		if (!Valid || !R.PublishChanges()) { return false; }
		Work.Time = Ns(Start, FClock::now());
		// Wake gathering and index edits only. Detecting transitions stays in Update.
		if constexpr (Selected) { Work.Maintenance = Ns(Edit, Prepared) + Ns(Updated, Maintained); }
		return true;
	}

	bool Run(FCase Case, FStep Step, FIndex Sample, std::span<const FChange> Changes, std::span<const FIndex> InputIds)
	{
		FWork W;
		const auto Before = FMemory::CaptureSnapshot();
		const bool Ok = Path == EPathType::All ? Execute<EPathType::All>(Step, Changes, InputIds, W)
			: Path == EPathType::Branch ? Execute<EPathType::Branch>(Step, Changes, InputIds, W)
			: Path == EPathType::Active ? Execute<EPathType::Active>(Step, Changes, InputIds, W)
			: Execute<EPathType::Direction>(Step, Changes, InputIds, W);
		const auto After = FMemory::CaptureSnapshot();
		const auto Window = R.ReadChanges(Cursor);
		Cursor = Window.Upper;
		W.Records = Window.First.size() + Window.Second.size();
		const auto MovesExpected = !Indexed() ? 0u : Case.Active < KRows ? 2 * Case.Turnover()
			: Path == EPathType::Direction ? Case.Turnover() : 0u;
		if (!Ok || W.Calls != (Path == EPathType::All ? KRows : Case.Touched())
			|| W.Rows != (Indexed() ? Case.Touched() : KRows) || W.Located != (Indexed() ? Case.Touched() : 0)
			|| W.Arrivals != Case.Turnover() || W.Moves != MovesExpected
			|| Window.Status != EChangeStatusType::Ready || W.Records < W.Chunks || W.Records > W.Rows)
		{
			return false;
		}
		if (Sample >= KWarm)
		{
			Times[Sample - KWarm] = W.Time;
			Maintenance[Sample - KWarm] = W.Maintenance;
			Allocations += After.TotalAllocCount - Before.TotalAllocCount;
			Frees += After.TotalFreeCount - Before.TotalFreeCount;
			Total.Rows += W.Rows;
			Total.Chunks += W.Chunks;
			Total.Ranges += W.Ranges;
			Total.Located += W.Located;
			Total.Calls += W.Calls;
			Total.Arrivals += W.Arrivals;
			Total.Moves += W.Moves;
			Total.Records += W.Records;
		}
		return true;
	}

	bool Verify(std::span<const FState> Expected)
	{
		bool Valid = true;
		const auto Check = [&](FEntityChunkInfo Info, TReadSpan<FState> States, TReadSpan<FRow> Rows)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				const auto Id = Rows[I].Id;
				auto Actual = States[I];
				const auto& Want = Expected[Id];
				const auto Mode = Group(Want.Door);
				if (!Mode && Actual.Door.Through < Want.Door.Through) { Actual.Door.Through = Want.Door.Through; }
				if (Actual != Want || (Indexed() && Membership[Id].Group != Mode)) { Valid = false; return; }
			}
		};
		return Inspect.ForEachChunk(Check) && Valid && Inspect.Stats().Rows == KRows;
	}

	void Report(FContext& C, FCase Case)
	{
		std::ranges::sort(Times);
		std::ranges::sort(Maintenance);
		constexpr auto Median = (KSamples - 1) / 2;
		constexpr auto Tail = (99 * KSamples + 99) / 100 - 1;
		constexpr std::array Names{ "all", "branch", "active", "direction" };
		C.Report(std::format("evolutionScale active={} scatter={} switching={} path={} p50Ns={} p99Ns={} maxNs={}"
			" indexP50Ns={} indexP99Ns={} rows={} located={} chunks={} ranges={} calls={} inputs={} arrivals={} moves={}"
			" records={} indexBytes={} planBytes={} journalBytes={} allocs={} frees={}",
			Case.Active, Case.Scattered, Case.Switching, Names[static_cast<std::size_t>(Path)], Times[Median],
			Times[Tail], Times.back(), Maintenance[Median], Maintenance[Tail], Total.Rows, Total.Located,
			Total.Chunks, Total.Ranges, Total.Calls, Case.Turnover() * KSamples, Total.Arrivals, Total.Moves, Total.Records,
			IndexBytes(), Plan.Stats().ReservedBytes, JournalBytes, Allocations, Frees));
	}
};

using FTrials = std::array<std::unique_ptr<FTrial>, 4>;

void Compare(FContext& C, FTrials& Trials, FCase Case, FStep& Step)
{
	std::vector<FIndex> Order(KRows), Inputs;
	std::iota(Order.begin(), Order.end(), 0u);
	// Permute logical roles over the physical rows. At full activity this
	// scatters direction and switching membership even when every row moves.
	if (Case.Scattered)
	{
		std::mt19937 Random(83711);
		std::shuffle(Order.begin(), Order.end(), Random);
	}
	const auto ChangesPerStep = Case.Turnover();
	const auto Cohort = Case.Active - ChangesPerStep;
	Inputs.reserve(ChangesPerStep);
	std::vector<FChange> Changes(KRows);
	std::vector<FState> Expected(KRows);
	++Step;
	for (FIndex Rank = 0; Rank < KRows; ++Rank)
	{
		auto& Door = Expected[Order[Rank]].Door;
		Door.Through = Step;
		if (Rank < Cohort)
		{
			if (Rank < Cohort / 2) { Door.Target = Travel.Limit; }
			else { Door.Position = Travel.Limit; }
		}
		else if (Rank < Case.Active) { Door.Position = 1; }
	}
	for (auto& Trial : Trials) { MAHO_TEST_REQUIRE(C, Trial->Reset(Expected, Step)); }
	for (FIndex Sample = 0; Sample < KWarm + KSamples; ++Sample)
	{
		++Step;
		// A fifth of moving doors arrive. Another cohort starts at this
		// boundary, or the same doors reverse when all rows are active.
		Inputs.clear();
		const auto First = Case.Active == KRows || Sample % 2 ? Cohort : Case.Active;
		for (FIndex J = 0; J < ChangesPerStep; ++J)
		{
			const auto Id = Order[First + J];
			const auto Target = 1u - Expected[Id].Door.Target;
			Changes[Id] = { Step, { Target, false } };
			Inputs.push_back(Id);
		}
		for (std::size_t J = 0; J < Trials.size(); ++J)
		{
			auto& Trial = *Trials[(J + Sample) % Trials.size()];
			MAHO_TEST_REQUIRE(C, Trial.Run(Case, Step, Sample, Changes, Inputs));
		}
		// Independent one-unit stepping. Compare every identity, arrival time,
		// position, count and index after each step outside the timing windows.
		for (FIndex I = 0; I < KRows; ++I)
		{
			auto& State = Expected[I];
			auto& Door = State.Door;
			Door.Through = Step;
			if (Door.Position != Door.Target)
			{
				if (Door.Position < Door.Target) { ++Door.Position; }
				else { --Door.Position; }
				if (Door.Position == Door.Target)
				{
					State.Arrival = Step;
					State.Reached = Door.Position;
					++State.Count;
				}
			}
			if (Changes[I].At == Step) { Door.Target = Changes[I].Input.Target; }
		}
		// Rotate the full-table checks too, so no registry is always checked last.
		for (std::size_t J = 0; J < Trials.size(); ++J)
		{
			MAHO_TEST_REQUIRE(C, Trials[(J + Sample / Trials.size()) % Trials.size()]->Verify(Expected));
		}
	}
	for (auto& Trial : Trials)
	{
		Trial->Report(C, Case);
		MAHO_TEST_REQUIRE(C, !Trial->Allocations && !Trial->Frees);
	}
}

void CheckEvolutionScale(FContext& C)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service);
	FTrials Trials;
	constexpr std::array Names{ "AllDoors", "MovingDoors", "ActiveDoors", "DoorDirections" };
	for (std::size_t I = 0; I < Trials.size(); ++I)
	{
		auto* Registry = Service->CreateRegistry(Names[I]);
		MAHO_TEST_REQUIRE(C, Registry);
		Trials[I] = std::make_unique<FTrial>(*Registry, static_cast<EPathType>(I));
		MAHO_TEST_REQUIRE(C, Trials[I]->Initialize());
	}
	C.Report(std::format("evolutionScale rows={} chunks={} warm={} samples={} switchPercent=20",
		KRows, Trials[0]->R.GetChunkCount(), KWarm, KSamples));
	FStep Step{};
	Compare(C, Trials, { 0, false, false }, Step);
	for (auto Count : { 10u, 1000u, KRows })
	for (bool Scatter : { false, true })
	for (bool Switching : { false, true })
	{
		if (C.IsAborted()) { break; }
		Compare(C, Trials, { Count, Scatter, Switching }, Step);
	}
	for (bool Switching : { false, true })
	{
		if (C.IsAborted()) { break; }
		Compare(C, Trials, { 5000, true, Switching }, Step);
		if (!C.IsAborted()) { Compare(C, Trials, { 20000, false, Switching }, Step); }
	}
	C.Report(std::format("evolutionScale processPeakBytes={}", FMemory::CaptureSnapshot().TotalPeakBytes));
	for (auto& Trial : Trials)
	{
		auto* Registry = &Trial->R;
		Trial.reset();
		MAHO_TEST_CHECK(C, Service->DestroyRegistry(Registry));
	}
}
} // namespace

MAHO_TEST_CASE("World.EvolutionScale", CheckEvolutionScale)
