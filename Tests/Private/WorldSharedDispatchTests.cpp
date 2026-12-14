/// @file Verify exclusive routing against independently acknowledged single-consumer selections.
#include "TestFramework.h"

#include <ECS/EntityActiveGroup.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <format>
#include <random>
#include <vector>

namespace
{
using namespace Maho;
using EMode = EEntityActivityType;
using EStatus = EActiveSetStatusType;
using FWakes = std::span<const FEntity>;
struct FState { std::uint32_t Consumer; EMode Mode; };
struct FNoise { int Value; };
struct FExtra {};

FEntityRoute Route(const IECSRegistry& Source, FEntity Entity)
{
	const auto* State = Source.GetComponent<FState>(Entity);
	return State ? FEntityRoute{ State->Consumer, State->Mode } : FEntityRoute{};
}

// Compare the complete multiset and validate every delivered address in the current publication.
bool Matches(const IECSRegistry& Source, const FEntityActiveGroup& Group, std::size_t I,
	std::vector<FEntity> Expected)
{
	const auto Upper = Source.ReadChanges({}).Upper;
	std::vector<FEntity> Actual;
	for (const auto& Item : Group.Selection(I))
	{
		const auto Rows = Source.ResolveChangedChunk(Upper, Item.Location);
		if (Item.Location.RowIndex >= Rows.size() || Rows[Item.Location.RowIndex] != Item.Entity)
		{
			return false;
		}
		Actual.push_back(Item.Entity);
	}
	const auto Earlier = [](FEntity A, FEntity B)
	{
		return A.Index != B.Index ? A.Index < B.Index : A.Generation < B.Generation;
	};
	std::sort(Actual.begin(), Actual.end(), Earlier);
	std::sort(Expected.begin(), Expected.end(), Earlier);
	return Group.IsPrepared(I) && Actual == Expected;
}

bool Closed(const FEntityActiveGroup& Group, std::size_t I, FChangeCursor Cursor)
{
	return !Group.IsPrepared(I) && Group.Selection(I).empty() && Group.Cursor(I) == Cursor;
}

void CheckWindows(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(20);
	const FState Fast{ 0, EMode::OnChange };
	const FState Slow{ 1, EMode::OnChange };
	const auto A = Registry.CreateEntity(Fast, FNoise{});
	const auto B = Registry.CreateEntity(Slow, FNoise{});
	const auto C = Registry.CreateEntity(Slow, FNoise{});
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && C.IsValid());
	FEntityActiveGroup Group(std::array{ 3u, 3u }, { TypeToken<FState>() });
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Disabled);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(5));
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Group.Stats().RebuiltConsumers == 2 && Group.Stats().BaselineRows == 3
		&& Group.Stats().BaselineChunks == 1 && Group.Stats().Classifications == 3 && Group.Stats().Selected == 3);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { A }) && Matches(Registry, Group, 1, { B, C }));
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(1) && Group.Acknowledge(0));
	MAHO_TEST_CHECK(Context, !Group.Acknowledge(0) && !Group.Cancel(1) && Group.Stats().Selected == 3);
	const auto Start = Group.Cursor(0);

	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, FNoise{ 1 }));
	MAHO_TEST_CHECK(Context, Group.Prepare(Registry, Route) == EStatus::Pending
		&& Closed(Group, 0, Start) && Closed(Group, 1, Start));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Group.Stats().Records == 1 && Group.Stats().FilteredRecords == 1
		&& Group.Stats().Selected == 0 && Group.Stats().Classifications == 0);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
	const auto Lag = Group.Cursor(1);
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, Fast) && Registry.AddComponent(B, Slow)
		&& Registry.AddComponent(A, Fast) && Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready && Group.Acknowledge(0));
	const auto Latest = Group.Cursor(0);
	MAHO_TEST_CHECK(Context, Latest != Lag && !Group.SetEnabled(0, false) && Group.Prepare(Registry, Route) == EStatus::Busy);
	MAHO_TEST_CHECK(Context, !Group.Cancel(0) && !Group.Acknowledge(0) && Closed(Group, 0, Latest) && Matches(Registry, Group, 1, { B }));
	MAHO_TEST_REQUIRE(Context, Group.Cancel(1) && Closed(Group, 1, Lag));
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, {}) && Matches(Registry, Group, 1, { B }));
	MAHO_TEST_REQUIRE(Context, Group.Cancel(1) && Group.Acknowledge(0));

	// Old records for A precede its fresh record across a physical wrap. Test both revision gates
	// and the ordering of the gate relative to deduplication. B has since switched consumers.
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(B, Fast) && Registry.AddComponent(A, Fast)
		&& Registry.PublishChanges());
	const auto Window = Registry.ReadChanges(Lag);
	MAHO_TEST_REQUIRE(Context, !Window.First.empty() && !Window.Second.empty());
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Group.Stats().Records == 5 && Group.Stats().RebuiltConsumers == 0
		&& Matches(Registry, Group, 0, { A, B }) && Matches(Registry, Group, 1, {}));
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
	const auto Paused = Group.Cursor(1);
	MAHO_TEST_REQUIRE(Context, Group.SetEnabled(1, false));
	for (int Step = 0; Step < 6; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, Registry.AddComponent(B, Fast) && Registry.PublishChanges()
			&& Group.Prepare(Registry, Route) == EStatus::Ready);
		MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { B }) && Closed(Group, 1, Paused)
			&& !Group.Acknowledge(1) && Group.Stats().Records == 1 && Group.Stats().RebuiltConsumers == 0);
		MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0));
	}
	MAHO_TEST_REQUIRE(Context, Group.SetEnabled(1, true) && Registry.AddComponent(A, Fast) && Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { A }) && Matches(Registry, Group, 1, { C })
		&& Group.Stats().RebuiltConsumers == 1 && Group.Stats().BaselineRows == 3 && Group.Stats().Records == 1);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(1) && Group.Acknowledge(0));
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Group.Stats().RebuiltConsumers == 2 && Group.Stats().BaselineRows == 0
		&& Matches(Registry, Group, 0, {}) && Matches(Registry, Group, 1, {}));
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
}

void CheckCapacityAndWakes(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32));
	const auto A = Registry.CreateEntity(FState{ 0, EMode::Continuous });
	const auto B = Registry.CreateEntity(FState{ 0, EMode::Sleeping });
	const auto C = Registry.CreateEntity(FState{ 1, EMode::Sleeping });
	const auto D = Registry.CreateEntity(FState{ 1, EMode::OnChange });
	const auto E = Registry.CreateEntity(FState{ 99, EMode::Excluded });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && C.IsValid()
		&& D.IsValid() && E.IsValid() && Registry.PublishChanges());
	FEntityActiveGroup Group(std::array{ 1u, 2u }, {});
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { A }) && Matches(Registry, Group, 1, { D }));
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
	FEntityWakeSet Requests(3);
	MAHO_TEST_REQUIRE(Context, Requests.TryWake(B) && Requests.TryWake(E) && Requests.TryWake(C));
	const std::array Wrong{ B, B, E, KInvalidEntity };
	const std::array SealedWakes{ Requests.Read(), FWakes(Wrong) };
	const auto Before = Group.Cursor(0);
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(D, FState{ 1, EMode::OnChange }) && Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route, SealedWakes) == EStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, Closed(Group, 0, Before) && !Group.Acknowledge(0) && !Group.Cancel(0)
		&& Matches(Registry, Group, 1, { D }));
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(1));

	// Reuse the same sealed batch on retry. A's retained membership must not move to group 1.
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, FState{ 1, EMode::Sleeping }) && Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route, SealedWakes) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { B }) && Matches(Registry, Group, 1, {})
		&& Group.Stats().Retained == 1 && Group.Stats().WakeInputs == 7);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
	Requests.Acknowledge();
	const std::array Duplicates{ C, C, A, A };
	const std::array Targeted{ FWakes{}, FWakes(Duplicates) };
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route, Targeted) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, {}) && Matches(Registry, Group, 1, { C, A })
		&& Group.Stats().Retained == 0);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));

	FEntityActiveGroup Zero(std::array{ 0u, 0u }, {});
	MAHO_TEST_REQUIRE(Context, Zero.Prepare(Registry, Route) == EStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, Matches(Registry, Zero, 0, {}) && Closed(Zero, 1, {}));
	MAHO_TEST_REQUIRE(Context, Zero.Acknowledge(0));
	Registry.Clear();
}

void CheckFailure(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	const auto A = Registry.CreateEntity(FState{ 0, EMode::OnChange });
	const auto B = Registry.CreateEntity(FState{ 1, EMode::OnChange });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && Registry.PublishChanges());
	FEntityActiveGroup Empty({}, {});
	MAHO_TEST_CHECK(Context, Empty.Prepare(Registry, Route) == EStatus::Ready && Empty.Stats().BaselineRows == 0
		&& Closed(Empty, 0, {}) && !Empty.Acknowledge(0) && !Empty.SetEnabled(0, true) && !Empty.Cancel(0));
	FEntityActiveGroup Group(std::array{ 1u, 1u }, {});
	MAHO_TEST_CHECK(Context, Closed(Group, 2, {}) && !Group.Acknowledge(2) && !Group.Cancel(2)
		&& !Group.SetEnabled(2, false));
	MAHO_TEST_REQUIRE(Context, Group.SetEnabled(0, false) && Group.SetEnabled(1, false));
	MAHO_TEST_CHECK(Context, Group.Prepare(Registry, Route) == EStatus::Ready && Closed(Group, 0, {})
		&& Closed(Group, 1, {}) && Group.Stats().Classifications == 0 && Group.Stats().BaselineRows == 0);
	MAHO_TEST_REQUIRE(Context, Group.SetEnabled(0, true) && Group.SetEnabled(1, true));
	const std::array<FWakes, 1> WrongSize{};
	MAHO_TEST_CHECK(Context, Group.Prepare(Registry, Route, WrongSize) == EStatus::InvalidRoute
		&& Closed(Group, 0, {}) && Closed(Group, 1, {}));
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready
		&& Group.Acknowledge(0) && Group.Acknowledge(1));
	const auto Before = Group.Cursor(0);
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, FState{ 0, EMode::Continuous })
		&& Registry.AddComponent(B, FState{ 1, EMode::OnChange }) && Registry.PublishChanges());
	const auto BadRoute = [B](const IECSRegistry& Source, FEntity Entity)
	{
		return Entity == B ? FEntityRoute{ 2, EMode::Sleeping } : Route(Source, Entity);
	};
	MAHO_TEST_CHECK(Context, Group.Prepare(Registry, BadRoute) == EStatus::InvalidRoute
		&& Closed(Group, 0, Before) && Closed(Group, 1, Before));
	struct FInterrupted {};
	int Calls = 0;
	bool Caught = false;
	try
	{
		(void)Group.Prepare(Registry, [&](const IECSRegistry& Source, FEntity Entity)
		{
			MAHO_TEST_CHECK(Context, Closed(Group, 0, Before) && Closed(Group, 1, Before));
			MAHO_TEST_CHECK(Context, Group.Prepare(Registry, Route) == EStatus::Busy && !Group.SetEnabled(1, false));
			if (++Calls == 2)
			{
				throw FInterrupted{};
			}
			return Route(Source, Entity);
		});
	}
	catch (const FInterrupted&)
	{
		Caught = true;
	}
	MAHO_TEST_REQUIRE(Context, Caught && Calls == 2 && Closed(Group, 0, Before)
		&& Closed(Group, 1, Before) && !Group.Acknowledge(0) && !Group.Cancel(1));
	MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Group, 0, { A }) && Matches(Registry, Group, 1, { B })
		&& Group.Stats().Retained == 0 && Group.Stats().Records == 2);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32) && Group.Prepare(Registry, Route) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Group.Stats().RebuiltConsumers == 2 && Group.Stats().BaselineRows == 2);
	MAHO_TEST_REQUIRE(Context, Group.Acknowledge(0) && Group.Acknowledge(1));
}

// Drive the same publications through three independent consumers. Their windows can differ
// after a pause or cancellation. Keep each consumer's external wake input until it acknowledges.
void CheckReference(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(48));
	constexpr std::uint32_t Count = 96;
	constexpr std::array Caps{ Count, Count, Count };
	constexpr std::array Modes{ EMode::Continuous, EMode::OnChange, EMode::Sleeping, EMode::Excluded };
	std::mt19937 Random(73421);
	const auto NextState = [&]() -> FState
	{
		return { static_cast<std::uint32_t>(Random() % Caps.size()), Modes[Random() % Modes.size()] };
	};
	std::array<FEntity, Count> Rows;
	for (auto& Entity : Rows)
	{
		Entity = Registry.CreateEntity(NextState(), FNoise{});
		MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	}
	FEntityActiveGroup Group(Caps, { TypeToken<FState>() });
	FEntityActiveSet First(Count, { TypeToken<FState>() });
	FEntityActiveSet Second(Count, { TypeToken<FState>() });
	FEntityActiveSet Third(Count, { TypeToken<FState>() });
	const std::array Reference{ &First, &Second, &Third };
	std::array<std::vector<FEntity>, Caps.size()> Pending;
	std::array<FWakes, Caps.size()> Wakes;
	std::array<bool, Caps.size()> Enabled{};
	for (int Round = 0; Round < 128; ++Round)
	{
		Registry.BeginFrame(30u + static_cast<std::uint64_t>(Round / 2));
		if (Round % 8 == 2)
		{
			Registry.Query().ForEachChunk<TWrite<FState>>([](FEntityChunkInfo, TWriteSpan<FState>) {});
		}
		for (int Op = 0; Op < 16; ++Op)
		{
			auto& Row = Rows[Random() % Count];
			switch (Random() % 6u)
			{
			case 0:
			case 1:
				MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Row, NextState()));
				break;
			case 2:
				MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Row, FNoise{ Round }));
				break;
			case 3:
				MAHO_TEST_REQUIRE(Context, Registry.HasComponent<FExtra>(Row)
					? Registry.RemoveComponent<FExtra>(Row) : Registry.AddTag<FExtra>(Row));
				break;
			case 4:
				Pending[Random() % Caps.size()].push_back(Row);
				MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Row));
				Row = Registry.CreateEntity(NextState(), FNoise{});
				MAHO_TEST_REQUIRE(Context, Row.IsValid());
				break;
			default:
				Pending[Random() % Caps.size()].push_back(Row);
				break;
			}
		}
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
		for (std::size_t I = 0; I < Caps.size(); ++I)
		{
			Wakes[I] = Pending[I];
			Enabled[I] = Random() % 4u != 0;
			MAHO_TEST_REQUIRE(Context, Group.SetEnabled(I, Enabled[I]));
		}
		MAHO_TEST_REQUIRE(Context, Group.Prepare(Registry, Route, Wakes) == EStatus::Ready);
		std::size_t Total = 0;
		std::size_t Rebuilt = 0;
		std::size_t Records = 0;
		for (std::size_t I = 0; I < Caps.size(); ++I)
		{
			auto& Set = *Reference[I];
			MAHO_TEST_REQUIRE(Context, Group.Cursor(I) == Set.Cursor());
			if (!Enabled[I])
			{
				MAHO_TEST_REQUIRE(Context, Closed(Group, I, Set.Cursor()));
				continue;
			}
			const auto Classify = [I](const IECSRegistry& Source, FEntity Entity)
			{
				const auto Target = Route(Source, Entity);
				return Target.Consumer == I ? Target.Activity : EMode::Excluded;
			};
			MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify, Wakes[I]) == EStatus::Ready);
			std::vector<FEntity> Expected;
			for (const auto& Item : Set.Selection())
			{
				Expected.push_back(Item.Entity);
			}
			MAHO_TEST_REQUIRE_MSG(Context, Matches(Registry, Group, I, Expected),
				std::format("seed=73421 round={} consumer={}", Round, I));
			Total += Expected.size();
			Rebuilt += Set.Stats().bRebuilt ? 1u : 0u;
			Records = (std::max)(Records, Set.Stats().Records);
			if (Random() % 4u == 0)
			{
				Set.Cancel();
				MAHO_TEST_REQUIRE(Context, Group.Cancel(I));
			}
			else
			{
				MAHO_TEST_REQUIRE(Context, Set.Acknowledge() && Group.Acknowledge(I));
				Pending[I].clear();
			}
			MAHO_TEST_REQUIRE(Context, Closed(Group, I, Set.Cursor()));
		}
		MAHO_TEST_REQUIRE_MSG(Context, Group.Stats().Selected == Total && Group.Stats().RebuiltConsumers == Rebuilt
			&& Group.Stats().Records == Records && Group.Stats().BaselineRows == (Rebuilt ? Count : 0),
			std::format("seed=73421 round={}", Round));
	}
}

void CheckSharedDispatch(Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	auto* Registry = Service->CreateRegistry("Dispatch");
	MAHO_TEST_REQUIRE(Context, Registry != nullptr);
	for (auto Run : { CheckWindows, CheckCapacityAndWakes, CheckFailure, CheckReference })
	{
		Run(Context, *Registry);
		if (Context.IsAborted())
		{
			break;
		}
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.SharedDispatch", CheckSharedDispatch)
