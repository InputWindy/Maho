/// @file Independent consumers, structural deltas, retryable wakes and ordered business events.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityPublication.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <latch>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using EStatus = EChangeStatusType;
using EChange = EEntityChangeType;
struct FValue { int Number; };
struct FTag {};

void CheckPublications(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	const auto A = Registry.CreateEntity(FValue{ 0 });
	const auto B = Registry.CreateEntity(FValue{ 1 });
	const auto C = Registry.CreateEntity(FValue{ 2 });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && C.IsValid());
	MAHO_TEST_CHECK(Context, Registry.PublishChanges() && Registry.ReadChanges({}).Status == EStatus::Disabled);

	Registry.BeginFrame(20);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32));
	const auto Initial = Registry.ReadChanges({});
	MAHO_TEST_REQUIRE(Context, Initial.Status == EStatus::Rebuild && Initial.First.empty());
	const auto Slow = Initial.Upper;
	MAHO_TEST_REQUIRE(Context, Registry.Query().WithAll<FValue>().Count() == 3);
	MAHO_TEST_REQUIRE(Context, std::as_const(Registry).GetComponent<FValue>(A)->Number == 0);
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Registry.ReadChanges(Slow).Upper == Slow);

	++Registry.GetComponent<FValue>(A)->Number;
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Slow).Status == EStatus::Pending);
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Early = Registry.ReadChanges(Slow);
	MAHO_TEST_REQUIRE(Context, Early.Status == EStatus::Ready && Early.First.size() == 1);
	MAHO_TEST_CHECK(Context, Early.First[0].Entity == A && Early.First[0].Type == EChange::WriteIntent
		&& Early.First[0].Component == TypeToken<FValue>() && Early.First[0].Revision == Early.Upper.Revision);
	const auto Fast = Early.Upper;
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Slow).Upper == Fast && Registry.ReadChanges(Fast).First.empty());

	// A late overwrite in the same frame must reach both readers on their own schedules.
	MAHO_TEST_REQUIRE(Context, Registry.AddComponent(A, FValue{ 42 }) && Registry.PublishChanges());
	const auto Late = Registry.ReadChanges(Fast);
	const auto Both = Registry.ReadChanges(Slow);
	MAHO_TEST_REQUIRE(Context, Late.Status == EStatus::Ready && Late.First.size() == 1
		&& Both.Status == EStatus::Ready && Both.First.size() == 2 && Late.Upper == Both.Upper);
	MAHO_TEST_CHECK(Context, Late.First[0].Entity == A && Late.First[0].Revision == Fast.Revision + 1
		&& Late.First[0].Type == EChange::WriteIntent && Both.First[0].Revision == Fast.Revision);
	MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FValue>(20).Count() == 0);
	MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FValue>(19).Count() == 3);

	// A query declares its write once per column per chunk. All occupants are candidates.
	Registry.Query().ForEach([](FValue& Value) { ++Value.Number; });
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Columns = Registry.ReadChanges(Late.Upper);
	MAHO_TEST_REQUIRE(Context, Columns.First.size() == 1 && Columns.First[0].Type == EChange::ColumnIntent
		&& Columns.First[0].Component == TypeToken<FValue>() && !Columns.First[0].Entity.IsValid());
	const auto Location = Columns.First[0].After;
	const auto Candidates = Registry.ResolveChangedChunk(Columns.Upper, Location);
	MAHO_TEST_REQUIRE(Context, Candidates.size() == 3 && Candidates[0] == A && Candidates[1] == B && Candidates[2] == C);
	MAHO_TEST_CHECK(Context, Registry.ResolveChangedChunk(Fast, Location).empty());
	MAHO_TEST_CHECK(Context, std::as_const(Registry).GetComponent<FValue>(A)->Number == 43);

	Registry.BeginFrame(21);
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(A));
	MAHO_TEST_CHECK(Context, Registry.ResolveChangedChunk(Columns.Upper, Location).empty());
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Removed = Registry.ReadChanges(Columns.Upper);
	MAHO_TEST_REQUIRE(Context, Removed.Status == EStatus::Ready && Removed.First.size() == 2);
	MAHO_TEST_CHECK(Context, Removed.First[0].Type == EChange::Destroyed && Removed.First[0].Entity == A
		&& Removed.First[0].Before.RowIndex == 0 && !Registry.IsAlive(A));
	MAHO_TEST_CHECK(Context, Removed.First[1].Type == EChange::Relocated && Removed.First[1].Entity == C
		&& Removed.First[1].Before.RowIndex == 2 && Removed.First[1].After.RowIndex == 0);
	MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FValue>(20).Count() == 0);
	MAHO_TEST_CHECK(Context, std::as_const(Registry).GetComponent<FValue>(C)->Number == 3);

	// Tail removal, slot reuse, migration with a hole and return to the original archetype.
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(B));
	const auto D = Registry.CreateEntity(FValue{ 3 });
	MAHO_TEST_REQUIRE(Context, D.Index == B.Index && D.Generation != B.Generation);
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FTag>(C) && Registry.RemoveComponent<FTag>(C));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Changes = Registry.ReadChanges(Removed.Upper);
	MAHO_TEST_REQUIRE(Context, Changes.First.size() == 5);
	const auto Rows = Changes.First;
	MAHO_TEST_CHECK(Context, Rows[0].Type == EChange::Destroyed && Rows[0].Entity == B && Rows[0].Before.RowIndex == 1);
	MAHO_TEST_CHECK(Context, Rows[1].Type == EChange::Created && Rows[1].Entity == D && Rows[1].After.RowIndex == 1);
	MAHO_TEST_CHECK(Context, Rows[2].Type == EChange::Added && Rows[2].Entity == C
		&& Rows[2].Component == TypeToken<FTag>() && Rows[2].Before.ArchetypeId != Rows[2].After.ArchetypeId);
	MAHO_TEST_CHECK(Context, Rows[3].Type == EChange::Relocated && Rows[3].Entity == D
		&& Rows[3].Before.RowIndex == 1 && Rows[3].After.RowIndex == 0);
	MAHO_TEST_CHECK(Context, Rows[4].Type == EChange::Removed && Rows[4].Entity == C
		&& Rows[4].Component == TypeToken<FTag>() && Rows[4].After.ArchetypeId == Rows[2].Before.ArchetypeId);
	MAHO_TEST_CHECK(Context, !Registry.DestroyEntity(B) && !Registry.AddTag<FTag>(B)
		&& !Registry.GetComponent<FValue>(B) && !Registry.RemoveComponent<FTag>(C));
	MAHO_TEST_CHECK(Context, Registry.PublishChanges() && Registry.ReadChanges(Changes.Upper).Upper == Changes.Upper);
}

void CheckOverflow(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(3));
	const auto Start = Registry.ReadChanges({}).Upper;
	const auto A = Registry.CreateEntity(FValue{ 0 });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && Registry.PublishChanges());
	const auto Fast = Registry.ReadChanges(Start).Upper;
	for (int I = 0; I < 3; ++I)
	{
		++Registry.GetComponent<FValue>(A)->Number;
	}
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Full = Registry.ReadChanges(Fast);
	MAHO_TEST_REQUIRE(Context, Full.Status == EStatus::Ready && Full.First.size() == 2 && Full.Second.size() == 1);
	auto Invalid = Fast;
	++Invalid.Sequence;
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Invalid).Status == EStatus::InvalidCursor);
	Invalid = Full.Upper;
	++Invalid.Revision;
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Invalid).Status == EStatus::InvalidCursor);
	Invalid = Full.Upper;
	++Invalid.Sequence;
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Invalid).Status == EStatus::InvalidCursor);
	const auto Slow = Registry.ReadChanges(Start);
	MAHO_TEST_CHECK(Context, Slow.Status == EStatus::Rebuild && Slow.Upper == Full.Upper && Slow.First.empty());
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Slow.Upper).Status == EStatus::Ready);

	// Overflow before publication. No partial state may escape, even if the final world is empty.
	for (int I = 0; I < 4; ++I)
	{
		++Registry.GetComponent<FValue>(A)->Number;
	}
	MAHO_TEST_REQUIRE(Context, Registry.ReadChanges(Full.Upper).Status == EStatus::Pending);
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(A) && Registry.PublishChanges());
	const auto Empty = Registry.ReadChanges(Full.Upper);
	MAHO_TEST_CHECK(Context, Empty.Status == EStatus::Rebuild && Registry.GetEntityCount() == 0);
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntity().IsValid() && Registry.PublishChanges());
	const auto Recovered = Registry.ReadChanges(Empty.Upper);
	MAHO_TEST_CHECK(Context, Recovered.Status == EStatus::Ready && Recovered.First.size() == 1);
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Cleared = Registry.ReadChanges(Recovered.Upper);
	MAHO_TEST_CHECK(Context, Cleared.Status == EStatus::Rebuild && Registry.GetEntityCount() == 0);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Cleared.Upper).Status == EStatus::Disabled);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(1));
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Cleared.Upper).Status == EStatus::Rebuild);
}

void CheckChannels(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	const FEntity A{ 3, 4 }, B{ 3, 5 }, C{ 4, 6 };
	FEntityWakeSet Wakes(2);
	MAHO_TEST_CHECK(Context, !FEntityWakeSet(0).TryWake(A) && !Wakes.TryWake({}));
	MAHO_TEST_REQUIRE(Context, Wakes.TryWake(A) && Wakes.TryWake(A) && Wakes.TryWake(B));
	MAHO_TEST_CHECK(Context, !Wakes.TryWake(C) && Wakes.TryWake(B));
	const auto Batch = Wakes.Read();
	MAHO_TEST_REQUIRE(Context, Batch.size() == 2 && Batch[0] == A && Batch[1] == B);
	MAHO_TEST_REQUIRE(Context, Wakes.TryWake(B) && Wakes.TryWake(C));
	MAHO_TEST_CHECK(Context, Wakes.Read().data() == Batch.data() && Batch[0] == A && Batch[1] == B);
	Wakes.Acknowledge();
	const auto Next = Wakes.Read();
	MAHO_TEST_CHECK(Context, Next.size() == 2 && Next[0] == B && Next[1] == C);
	Wakes.Acknowledge();
	MAHO_TEST_CHECK(Context, Wakes.Read().empty());

	struct FEvent { FEntity Entity; int Value; };
	TEntityEventQueue<FEvent> Events(3);
	MAHO_TEST_CHECK(Context, !TEntityEventQueue<FEvent>(0).TryPush({ A, 1 }));
	MAHO_TEST_REQUIRE(Context, Events.TryPush({ A, 1 }) && Events.TryPush({ A, 1 }) && Events.TryPush({ A, -1 }));
	MAHO_TEST_CHECK(Context, !Events.Front() && !Events.Pop() && !Events.TryPush({ B, 2 }));
	Events.Publish();
	const auto Before = Registry.ReadChanges({}).Upper;
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges() && Registry.ReadChanges(Before).Status == EStatus::Rebuild);
	MAHO_TEST_REQUIRE(Context, Events.Size() == 3 && Events.Front() && Events.Front()->Value == 1);
	MAHO_TEST_REQUIRE(Context, Events.Pop() && Events.TryPush({ B, 2 }));
	MAHO_TEST_REQUIRE(Context, Events.Front()->Value == 1 && Events.Pop());
	MAHO_TEST_REQUIRE(Context, Events.Front()->Value == -1 && Events.Pop());
	MAHO_TEST_CHECK(Context, !Events.Front() && Events.Size() == 1 && !Events.Pop());
	Events.Publish();
	MAHO_TEST_REQUIRE(Context, Events.Front()->Entity == B && Events.Front()->Value == 2 && Events.Pop());
	MAHO_TEST_CHECK(Context, Events.Size() == 0);
}

void CheckSessions(Test::FCaseContext& Context, IECSRegistry& Registry, IECSRegistry& Other)
{
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(1) && Other.ConfigureChanges(1));
	const auto Here = Registry.ReadChanges({}).Upper;
	const auto There = Other.ReadChanges({}).Upper;
	MAHO_TEST_CHECK(Context, Here.Session != There.Session && Here.Revision == There.Revision);
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(There).Status == EStatus::Rebuild);
	MAHO_TEST_CHECK(Context, !Registry.ConfigureChanges((std::numeric_limits<std::size_t>::max)()));
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Here).Status == EStatus::Ready);
}

// Diagnostic medians. Configuration and the initial baseline are outside the timed region.
void CheckUpdateCost(Test::FCaseContext& Context, IECSRegistry& Registry, std::uint32_t Count)
{
	using FClock = std::chrono::steady_clock;
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
	Registry.Clear();
	std::vector<FEntity> Entities(Count);
	for (auto& Entity : Entities)
	{
		Entity = Registry.CreateEntity(FValue{ 0 });
		MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	}
	FEntityWakeSet Wakes(Count);
	std::array<std::array<double, 7>, 2> Times{};
	for (std::size_t Round = 0; Round <= Times.front().size(); ++Round)
	{
		for (std::size_t Run = 0; Run < 2; ++Run)
		{
			const auto Enabled = (Round + Run) % 2;
			MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Enabled ? Count : 0));
			const auto Cursor = Registry.ReadChanges({}).Upper;
			const auto Memory = FMemory::CaptureSnapshot();
			const auto Start = FClock::now();
			for (const FEntity Entity : Entities)
			{
				++Registry.GetComponent<FValue>(Entity)->Number;
			}
			const bool bPublished = Registry.PublishChanges();
			const auto Window = Registry.ReadChanges(Cursor);
			const auto Elapsed = FClock::now() - Start;
			const auto End = FMemory::CaptureSnapshot();
			MAHO_TEST_REQUIRE(Context, bPublished && Window.First.size() == Enabled * Count);
			MAHO_TEST_CHECK(Context, Window.Status == (Enabled ? EStatus::Ready : EStatus::Disabled));
			MAHO_TEST_CHECK(Context, End.TotalAllocCount == Memory.TotalAllocCount);
			if (Round)
			{
				Times[Enabled][Round - 1] = std::chrono::duration<double, std::nano>(Elapsed).count() / Count;
			}
		}
	}
	const auto Memory = FMemory::CaptureSnapshot();
	for (const FEntity Entity : Entities)
	{
		MAHO_TEST_REQUIRE(Context, Wakes.TryWake(Entity) && Wakes.TryWake(Entity));
	}
	const auto Batch = Wakes.Read();
	MAHO_TEST_CHECK(Context, Memory.TotalAllocCount == FMemory::CaptureSnapshot().TotalAllocCount);
	MAHO_TEST_CHECK(Context, std::ranges::equal(Batch, Entities));
	for (auto& Samples : Times)
	{
		std::sort(Samples.begin(), Samples.end());
	}
	Context.Report(std::format("publication rows={} median7 write+publish+read ns/row off={:.3f} on={:.3f} ringBytes={}",
		Count, Times[0][3], Times[1][3], Count * sizeof(FEntityChange)));

	// Compare one publication per write with one per batch. Read a full retained
	// window repeatedly without scanning its contents, as independent readers can.
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Count));
	const auto Cursor = Registry.ReadChanges({}).Upper;
	const auto Start = FClock::now();
	bool bSucceeded = true;
	for (const auto Entity : Entities)
	{
		++Registry.GetComponent<FValue>(Entity)->Number;
		bSucceeded &= Registry.PublishChanges();
	}
	const auto Published = FClock::now();
	std::uint64_t Total = 0;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Total += Registry.ReadChanges(Cursor).First.size();
	}
	const auto Complete = FClock::now();
	MAHO_TEST_REQUIRE(Context, bSucceeded && Total == static_cast<std::uint64_t>(Count) * Count);
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Cursor).Upper.Revision == Count);
	Context.Report(std::format("publication rows={} write+publishEach ns/row={:.3f} fullWindow ns/read={:.3f}",
		Count, std::chrono::duration<double, std::nano>(Published - Start).count() / Count,
		std::chrono::duration<double, std::nano>(Complete - Published).count() / Count));
}

void CheckPublication(Test::FCaseContext& Context)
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
	auto* Registry = Service->CreateRegistry("Publication");
	MAHO_TEST_REQUIRE(Context, Registry != nullptr);
	auto* Other = Service->CreateRegistry("OtherPublication");
	MAHO_TEST_REQUIRE(Context, Other != nullptr);
	CheckPublications(Context, *Registry);
	CheckOverflow(Context, *Registry);
	CheckChannels(Context, *Registry);
	CheckSessions(Context, *Registry, *Other);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Other));
	CheckUpdateCost(Context, *Registry, 10000);
	CheckUpdateCost(Context, *Registry, 100000);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.ECSPublication", CheckPublication)
