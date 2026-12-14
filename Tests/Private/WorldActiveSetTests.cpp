/// @file Independent, identity-based oracle for sparse System membership and delivery.
#include "TestFramework.h"

#include <ECS/EntityActiveSet.h>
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
struct FState { EMode Mode; };
struct FNoise { int Value; };
struct FBlocked {};
struct FExtra {};

EMode Classify(const IECSRegistry& Registry, FEntity Entity)
{
	const auto* State = Registry.GetComponent<FState>(Entity);
	return State && !Registry.HasComponent<FBlocked>(Entity) ? State->Mode : EMode::Excluded;
}

// Compare the whole multiset, not just a count. Resolve against the published chunk to
// detect stale or swapped row addresses independently of the active set's lookup.
bool Matches(const IECSRegistry& Registry, const FEntityActiveSet& Set, std::vector<FEntity> Expected)
{
	const auto Upper = Registry.ReadChanges({}).Upper;
	std::vector<FEntity> Actual;
	for (const auto& Item : Set.Selection())
	{
		const auto Rows = Registry.ResolveChangedChunk(Upper, Item.Location);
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
	return Actual == Expected && Set.Stats().Selected == Expected.size();
}

void CheckWindows(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(20);
	const auto Moving = Registry.CreateEntity(FState{ EMode::Continuous }, FNoise{});
	const auto Idle = Registry.CreateEntity(FState{ EMode::Sleeping }, FNoise{});
	const auto Dirty = Registry.CreateEntity(FState{ EMode::OnChange }, FNoise{});
	const auto Hidden = Registry.CreateEntity(FState{ EMode::Excluded });
	MAHO_TEST_REQUIRE(Context, Moving.IsValid() && Idle.IsValid() && Dirty.IsValid() && Hidden.IsValid());
	FEntityActiveSet Fast(4, { TypeToken<FState>() });
	FEntityActiveSet Slow(4, {});
	MAHO_TEST_CHECK(Context, Fast.Prepare(Registry, Classify) == EStatus::Disabled && !Fast.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32));
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Fast.Stats().bRebuilt && Fast.Stats().BaselineRows == 4);
	MAHO_TEST_CHECK(Context, Fast.Prepare(Registry, Classify) == EStatus::Busy);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving, Dirty }) && Fast.Cursor() == FChangeCursor{});
	Fast.Cancel();
	MAHO_TEST_CHECK(Context, Fast.Selection().empty() && !Fast.Acknowledge() && Fast.Cursor() == FChangeCursor{});
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify) == EStatus::Ready && Fast.Stats().bRebuilt);
	MAHO_TEST_REQUIRE(Context, Slow.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Fast.Acknowledge() && Slow.Acknowledge());
	const auto Start = Fast.Cursor();

	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Dirty, FNoise{ 1 }));
	MAHO_TEST_CHECK(Context, Fast.Prepare(Registry, Classify) == EStatus::Pending);
	MAHO_TEST_CHECK(Context, Fast.Selection().empty() && !Fast.Acknowledge() && Fast.Cursor() == Start);
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Fast.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving }) && Fast.Stats().FilteredRecords == 1);
	MAHO_TEST_REQUIRE(Context, Fast.Acknowledge());
	MAHO_TEST_CHECK(Context, Fast.Cursor() != Start && Slow.Cursor() == Start);
	MAHO_TEST_REQUIRE(Context, Slow.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Slow, { Moving, Dirty }));
	MAHO_TEST_REQUIRE(Context, Slow.Acknowledge());

	// A second publication in the same step, with one wake also requested during consumption.
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Dirty, FState{ EMode::OnChange }) && Registry.PublishChanges());
	FEntityWakeSet Wakes(4);
	MAHO_TEST_REQUIRE(Context, Wakes.TryWake(Idle) && Wakes.TryWake(Idle) && Wakes.TryWake(Dirty)
		&& Wakes.TryWake(Moving) && Wakes.TryWake(Hidden));
	const auto Before = Fast.Cursor();
	// Abort after the retained member has been selected but before the next candidate is admitted.
	struct FInterrupted {};
	int Attempts = 0;
	bool Caught = false;
	try
	{
		(void)Fast.Prepare(Registry, [&](const IECSRegistry& Source, FEntity Entity)
		{
			MAHO_TEST_CHECK(Context, Fast.Selection().empty());
			if (++Attempts == 2)
			{
				throw FInterrupted{};
			}
			return Classify(Source, Entity);
		});
	}
	catch (const FInterrupted&)
	{
		Caught = true;
	}
	MAHO_TEST_REQUIRE(Context, Caught && Attempts == 2 && Fast.Cursor() == Before
		&& Fast.Selection().empty() && !Fast.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving, Dirty }) && Fast.Stats().Retained == 1);
	Fast.Cancel();
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify, Wakes.Read()) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving, Dirty, Idle }));
	MAHO_TEST_REQUIRE(Context, Wakes.TryWake(Idle));
	Fast.Cancel();
	MAHO_TEST_CHECK(Context, Fast.Cursor() == Before && Fast.Selection().empty());
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify, Wakes.Read()) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving, Dirty, Idle }) && Fast.Stats().WakeInputs == 4);
	MAHO_TEST_REQUIRE(Context, Fast.Acknowledge());
	Wakes.Acknowledge();
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify, Wakes.Read()) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving, Idle }) && Fast.Stats().WakeInputs == 1);
	MAHO_TEST_REQUIRE(Context, Fast.Acknowledge());
	Wakes.Acknowledge();
	MAHO_TEST_REQUIRE(Context, Fast.Prepare(Registry, Classify, Wakes.Read()) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Fast, { Moving }) && Fast.Stats().Retained == 1
		&& Fast.Stats().Records == 0 && Fast.Stats().BaselineRows == 0);
	MAHO_TEST_REQUIRE(Context, Fast.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Slow.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Slow, { Moving, Dirty }));
	MAHO_TEST_REQUIRE(Context, Slow.Acknowledge());
}

void CheckMovement(Test::FCaseContext& Context, IECSRegistry& Registry, IECSRegistry& Other)
{
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(64));
	auto Create = [&] { return Registry.CreateEntity(FState{ EMode::OnChange }, FNoise{}); };
	const auto A = Create();
	const auto B = Create();
	const auto C = Create();
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && C.IsValid() && Registry.PublishChanges());
	FEntityActiveSet Set(4, { TypeToken<FState>() });
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready && Set.Acknowledge());
	FChangeLocation Old;
	MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(C, Old) && Old.RowIndex == 2);
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(A) && Registry.PublishChanges());
	FChangeLocation Current;
	MAHO_TEST_REQUIRE(Context, !Registry.LocateEntity(A, Current) && Registry.LocateEntity(C, Current));
	MAHO_TEST_CHECK(Context, Current.RowIndex == 0);
	Registry.BeginFrame(21);
	const auto Unwritten = [&]
	{
		return Registry.Query().WithAll<FState>().WithChanged<FState>(20).Count() == 0
			&& Registry.ReadChanges(Set.Cursor()).Status == EChangeStatusType::Ready;
	};
	MAHO_TEST_CHECK(Context, Registry.GetEntityCount() == 2 && Unwritten());
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, {}) && Unwritten()); // Relocation alone is not a write.
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	MAHO_TEST_CHECK(Context, Unwritten());

	const auto Reused = Create();
	const auto Foreign = Other.CreateEntity(FState{ EMode::Continuous });
	MAHO_TEST_REQUIRE(Context, Reused.Index == A.Index && Reused != A && Foreign.IsValid());
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { Reused }));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	const std::array Wakes{ A, Foreign, KInvalidEntity, C, C };
	const auto LiveOnly = [&](const IECSRegistry& Source, FEntity Entity)
	{
		MAHO_TEST_CHECK(Context, Source.IsAlive(Entity));
		return Classify(Source, Entity);
	};
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, LiveOnly, Wakes) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { C }));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());

	// Recheck both the current members of the written chunk and an entity that left it.
	Registry.Query().ForEachChunk<TWrite<FState>>([](FEntityChunkInfo, TWriteSpan<FState>) {});
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FExtra>(C) && Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { B, C, Reused }) && Set.Stats().ColumnRows == 2);
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	Registry.Query().ForEach([](FNoise& Noise) { ++Noise.Value; });
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, {}) && Set.Stats().FilteredRecords == 2
		&& Set.Stats().ColumnRows == 0);
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FExtra>(C) && Registry.AddTag<FBlocked>(B));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { C }));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FBlocked>(B) && Registry.RemoveComponent<FState>(C));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { B }));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
}

void CheckBounds(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(3));
	const auto A = Registry.CreateEntity(FState{ EMode::OnChange });
	const auto B = Registry.CreateEntity(FState{ EMode::Sleeping });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && Registry.PublishChanges());
	FEntityActiveSet Set(1, {});
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready && Set.Acknowledge());
	const auto Before = Set.Cursor();
	// Three entries spanning the physical end of the ring, only one distinct target.
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(B, FState{ EMode::Sleeping })
		&& Registry.AddComponent(A, FState{ EMode::Continuous })
		&& Registry.AddComponent(A, FState{ EMode::Continuous }) && Registry.PublishChanges());
	const auto Window = Registry.ReadChanges(Before);
	MAHO_TEST_REQUIRE(Context, !Window.First.empty() && !Window.Second.empty());
	const std::array Wakes{ B, B };
	MAHO_TEST_CHECK(Context, Set.Prepare(Registry, Classify, Wakes) == EStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, Set.Selection().empty() && Set.Cursor() == Before && !Set.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, { A }) && Set.Stats().Records == 3 && !Set.Stats().bRebuilt);
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	const auto Retained = Set.Cursor();
	MAHO_TEST_CHECK(Context, Set.Prepare(Registry, Classify, Wakes) == EStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, Set.Selection().empty() && Set.Cursor() == Retained);

	for (int I = 0; I < 4; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, FState{ EMode::Sleeping }));
	}
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify, Wakes) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Set.Stats().bRebuilt && Matches(Registry, Set, { B }));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
	MAHO_TEST_CHECK(Context, Set.Prepare(Registry, Classify) == EStatus::Disabled);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(16));
	MAHO_TEST_REQUIRE(Context, Set.Prepare(Registry, Classify) == EStatus::Ready && Set.Stats().bRebuilt);
	MAHO_TEST_CHECK(Context, Matches(Registry, Set, {}));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());

	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_CHECK(Context, Set.Stats().bRebuilt && Set.Stats().BaselineRows == 0 && Matches(Registry, Set, {}));
	MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	FEntityActiveSet Empty(0, {});
	MAHO_TEST_REQUIRE(Context, Empty.Prepare(Registry, Classify) == EStatus::Ready && Empty.Acknowledge());
	const auto New = Registry.CreateEntity(FState{ EMode::Continuous });
	MAHO_TEST_REQUIRE(Context, New.IsValid() && Registry.PublishChanges());
	MAHO_TEST_CHECK(Context, Empty.Prepare(Registry, Classify) == EStatus::CapacityExceeded);
	MAHO_TEST_CHECK(Context, Empty.Selection().empty() && !Empty.Acknowledge());
}

// This reference stores logical objects and operations only. It never reads the journal,
// row cache or classifier to compute expected membership. Every round checks all identities.
void CheckReference(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(256));
	struct FExpected
	{
		FEntity Entity;
		EMode Mode;
		bool Blocked = false;
		bool Dirty = false;
		bool Woken = false;
	};
	constexpr std::uint32_t Count = 2048;
	std::vector<FExpected> Model;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const auto Entity = Registry.CreateEntity(FState{ EMode::Continuous }, FNoise{});
		MAHO_TEST_REQUIRE(Context, Entity.IsValid());
		Model.push_back({ Entity, EMode::Continuous });
	}
	FEntityActiveSet Set(Count, { TypeToken<FState>() });
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify) == EStatus::Ready);
	MAHO_TEST_REQUIRE(Context, Set.Stats().BaselineRows == Count && Set.Stats().BaselineChunks > 1);
	std::vector<FEntity> Expected;
	for (const auto& Item : Model)
	{
		Expected.push_back(Item.Entity);
	}
	MAHO_TEST_REQUIRE(Context, Matches(Registry, Set, Expected) && Set.Acknowledge());

	constexpr std::array Modes{ EMode::Excluded, EMode::Sleeping, EMode::Continuous, EMode::OnChange };
	std::mt19937 Random(89327);
	for (int Round = 0; Round < 128; ++Round)
	{
		Registry.BeginFrame(100u + static_cast<std::uint64_t>(Round / 2));
		std::vector<FEntity> Wakes;
		for (int I = 0; I < 64; ++I)
		{
			// Concentrate edits on a small pool to force repeated transitions within a publication.
			auto& Row = Model[Random() % ((I & 1) ? Count : 12u)];
			switch (Random() % 5u)
			{
			case 0:
				Row.Mode = Modes[Random() % Modes.size()];
				MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Row.Entity, FState{ Row.Mode }));
				Row.Dirty = true;
				break;
			case 1:
				MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Row.Entity, FNoise{ Round }));
				break;
			case 2:
				MAHO_TEST_REQUIRE(Context, Row.Blocked ? Registry.RemoveComponent<FBlocked>(Row.Entity)
					: Registry.AddTag<FBlocked>(Row.Entity));
				Row.Blocked = !Row.Blocked;
				Row.Dirty = true;
				break;
			case 3:
				Wakes.push_back(Row.Entity);
				Wakes.push_back(Row.Entity);
				Row.Woken = true;
				break;
			default:
				Wakes.push_back(Row.Entity);
				MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Row.Entity));
				Row.Mode = Modes[Random() % Modes.size()];
				Row.Entity = Registry.CreateEntity(FState{ Row.Mode }, FNoise{});
				MAHO_TEST_REQUIRE(Context, Row.Entity.IsValid());
				Row.Blocked = false;
				Row.Dirty = true;
				Row.Woken = false;
				break;
			}
		}
		Expected.clear();
		for (auto& Row : Model)
		{
			if (!Row.Blocked && Row.Mode != EMode::Excluded && (Row.Woken || Row.Mode == EMode::Continuous
				|| (Row.Dirty && Row.Mode == EMode::OnChange)))
			{
				Expected.push_back(Row.Entity);
			}
			Row.Dirty = Row.Woken = false;
		}
		MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Set.Prepare(Registry, Classify, Wakes) == EStatus::Ready);
		MAHO_TEST_REQUIRE_MSG(Context, !Set.Stats().bRebuilt && Set.Stats().BaselineRows == 0
			&& Matches(Registry, Set, Expected), std::format("seed=89327 round={}", Round));
		MAHO_TEST_REQUIRE(Context, Set.Acknowledge());
	}
}

void CheckActiveSet(Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	auto* Registry = Service->CreateRegistry("Active");
	auto* Other = Service->CreateRegistry("Foreign");
	MAHO_TEST_REQUIRE(Context, Registry && Other);
	CheckWindows(Context, *Registry);
	if (!Context.IsAborted())
	{
		CheckMovement(Context, *Registry, *Other);
	}
	if (!Context.IsAborted())
	{
		CheckBounds(Context, *Registry);
	}
	if (!Context.IsAborted())
	{
		CheckReference(Context, *Registry);
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry) && Service->DestroyRegistry(Other));
}
} // namespace

MAHO_TEST_CASE("World.ActiveSet", CheckActiveSet)
