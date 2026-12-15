/// @file CPU-only proxy publication, column selection and independent region oracle.
/// See docs/ME04_PROXY_SCALE.md for layout, sampling boundaries and counter units.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityColumns.h>
#include <GameWorld/SceneProxy.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <latch>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KActive = 10, KSamples = 100, KWarm = 4;
constexpr std::size_t KJournal = KActive + 3; // Coprime with the update batch: test both journal spans.
constexpr auto KCollision = EProxyType::Collision;
constexpr auto KTrigger = EProxyType::Trigger;

struct FSeries
{
	std::array<std::int64_t, KSamples> Times{};
	std::size_t Count{};
	std::uint64_t Allocations{}, Frees{}, LiveBytes{}, PeakBytes{};

	// Sample the operation alone. Input writes, validation and reporting are outside both windows.
	template<class Fn>
	bool Run(bool Measure, Fn&& Operation)
	{
		if (!Measure) return Operation();
		if (Count == Times.size()) return false;
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		const bool Ok = Operation();
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		Times[Count++] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count();
		Allocations += After.TotalAllocCount - Before.TotalAllocCount;
		Frees += After.TotalFreeCount - Before.TotalFreeCount;
		LiveBytes = After.TotalCurrentBytes;
		PeakBytes = After.TotalPeakBytes;
		return Ok;
	}

	void Report(FContext& Context, std::string_view Scenario, std::string_view Stage, std::string_view Work)
	{
		MAHO_TEST_REQUIRE(Context, Count > 0 && Count <= Times.size());
		const auto End = Times.begin() + Count;
		std::sort(Times.begin(), End);
		const auto Total = std::accumulate(Times.begin(), End, std::int64_t{});
		Context.Report(std::format("proxyScale {} stage={} samples={} meanNs={:.1f} p99Ns={} maxNs={}"
			" allocs={} frees={} processLiveBytes={} processPeakBytes={} {}", Scenario, Stage, Count,
			double(Total) / double(Count), Times[(99 * Count + 99) / 100 - 1], Times[Count - 1],
			Allocations, Frees, LiveBytes, PeakBytes, Work));
	}
};

struct FScenario
{
	IECSRegistry& Registry;
	const std::size_t Rows;
	const bool Dense;
	FProxyLibrary Library;
	FSceneCatalog Catalog;
	std::vector<FEntity> Entities;
	FProxyShapeHandle Box{};
	FProxySetHandle Single{}, Pair{};
	std::string Label;

	FScenario(IECSRegistry& InRegistry, std::size_t Count, bool IsDense)
		: Registry(InRegistry), Rows(Count), Dense(IsDense), Library({ Count, IsDense ? 2u : 1u }),
		Catalog(Registry, Library), Entities(Count),
		Label(std::format("rows={} layout={} active={}", Count, Dense ? "dense" : "sparse", KActive)) {}

	std::size_t Row(std::size_t I) const { return I * (Rows / KActive); }
	FEntity Actor(std::size_t I) const { return Entities[Row(I)]; }

	FEntity Create(std::size_t I, float Z)
	{
		const FTransformComponent Pose{ { float(I * 8), 0, Z } };
		const FProxyOwner Owner{ { 7, I + 1 }, 5 };
		if (I % (Rows / KActive) == 0)
		{
			return Registry.CreateEntity(Pose, Owner, FCollisionProxy{ Pair, KCharacterChannel },
				FTriggerProxy{ Pair, KTriggerChannel });
		}
		if (Dense) return Registry.CreateEntity(Pose, Owner, FCollisionProxy{ Single, KCharacterChannel });
		return Registry.CreateEntity(Pose);
	}

	std::string Work() const
	{
		const auto& S = Catalog.Stats();
		return std::format("records={} entities={} proxies={} refits={} rebuilt={}",
			S.Records, S.Entities, S.Proxies, S.Refits, S.bRebuilt)
			+ std::format(" reordered={} poolBytes={} treeBytes={} collisionHeight={} triggerHeight={}",
				Catalog.ReorderedRows(), Catalog.PoolBytes(), Catalog.TreeBytes(),
				Catalog.TreeHeight(KCollision), Catalog.TreeHeight(KTrigger));
	}

	void Build(FContext& Context)
	{
		Box = Library.AddBox({}, { 1, 1, 1 });
		const std::array Bindings{ FProxyBinding{ Box, 7 }, FProxyBinding{ Box, 23, { { 3, 0, 0 } } } };
		Single = Library.AddSet(std::span(Bindings).first(1));
		Pair = Library.AddSet(Bindings);
		MAHO_TEST_REQUIRE(Context, Box.IsValid() && Single.IsValid() && Pair.IsValid() && Single != Pair);
		for (std::size_t I = 0; I < Rows; ++I)
		{
			Entities[I] = Create(I, 0);
			MAHO_TEST_REQUIRE(Context, Entities[I].IsValid());
		}
		MAHO_TEST_REQUIRE(Context, Registry.GetEntityCount() == Rows && Registry.ConfigureChanges(KJournal)
			&& Registry.PublishChanges());
		FSeries Cold;
		MAHO_TEST_REQUIRE(Context, Cold.Run(true, [&] { return Catalog.Publish(); }));
		MAHO_TEST_REQUIRE(Context, Catalog.Stats().bRebuilt && Catalog.Cursor() == Registry.ReadChanges({}).Upper);
		MAHO_TEST_REQUIRE(Context, Catalog.PoolBytes() >= Catalog.Stats().Proxies * sizeof(FSceneProxy)
			&& Cold.LiveBytes >= Catalog.PoolBytes() + Catalog.TreeBytes());
		Cold.Report(Context, Label, "cold", Work());
	}

	// Reconstruct every expected result from const ECS rows and the known unit box translations.
	// A distinct bit per binding detects duplicates as well as missing slots, in arbitrary visit order.
	template<class T>
	bool Matches(EProxyType Type, const FBox3d& Region) const
	{
		const auto& View = std::as_const(Registry);
		std::vector<unsigned> Expected(Rows);
		for (std::size_t I = 0; I < Rows; ++I)
		{
			const auto* Component = View.GetComponent<T>(Entities[I]);
			if (!Component || !Component->bEnabled) continue;
			const auto* Pose = View.GetComponent<FTransformComponent>(Entities[I]);
			if (!Pose || (Component->Set != Pair && Component->Set != Single)) return false;
			const auto P = Pose->Position;
			const auto Overlaps = [&](double X)
			{
				return X <= Region.Max.X && X + 1 >= Region.Min.X
					&& P.Y <= Region.Max.Y && P.Y + 1 >= Region.Min.Y
					&& P.Z <= Region.Max.Z && P.Z + 1 >= Region.Min.Z;
			};
			if (Overlaps(P.X)) Expected[I] |= 1;
			if (Component->Set == Pair && Overlaps(P.X + 3)) Expected[I] |= 2;
		}
		bool Valid = true;
		const auto Visit = [&](const FSceneProxy& Item)
		{
			const auto I = Item.Id.Low - 1;
			const unsigned Bit = Item.Slot == 7 ? 1u : Item.Slot == 23 ? 2u : 0u;
			if (I >= Rows || !(Expected[I] & Bit) || Item.Entity != Entities[I])
			{
				Valid = false;
				return;
			}
			Expected[I] ^= Bit;
			const auto* Owner = View.GetComponent<FProxyOwner>(Item.Entity);
			const auto P = View.GetComponent<FTransformComponent>(Item.Entity)->Position;
			const FVec3d Min{ P.X + (Bit == 2 ? 3.0 : 0.0), P.Y, P.Z };
			Valid &= Owner && Owner->Id == Item.Id && Owner->Part == Item.Part && Item.Shape == Box && Item.bEnabled
				&& Item.Type == Type && Item.Channels == View.GetComponent<T>(Item.Entity)->Channels
				&& Item.Bounds.Min == Min && Item.Bounds.Max == Min + FVec3d{ 1, 1, 1 };
		};
		(void)Catalog.Region(Type, Region, Visit);
		return Valid && std::ranges::all_of(Expected, [](unsigned Bits) { return Bits == 0; });
	}

	bool Verify() const
	{
		const FBox3d All{ { -1, -1, -100 }, { double(Rows * 8), 2, 100 } };
		return Matches<FCollisionProxy>(KCollision, All) && Matches<FTriggerProxy>(KTrigger, All);
	}

	void Steady(FContext& Context)
	{
		FSeries Empty, Columns, Updates, Queries;
		const auto StartRevision = Catalog.Revision();
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, Empty.Run(S >= KWarm, [&] { return Catalog.Publish(); }));
			const auto& Stats = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, Catalog.Revision() == StartRevision && !Stats.bRebuilt
				&& !Stats.Records && !Stats.Entities && !Stats.Proxies && !Stats.Refits);
		}
		MAHO_TEST_CHECK(Context, Empty.Allocations == 0);
		Empty.Report(Context, Label, "empty", Work());

		// A single use selects the movers, without looking up any owner or calling the catalog.
		TEntityColumns<TRead<FTriggerProxy>, TWrite<FTransformComponent>> Plan(Registry.Query());
		std::size_t Nodes{}, Candidates{}, Hits{};
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			Registry.BeginFrame(S + 1);
			const bool Measure = S >= KWarm;
			const float Z = S % 2 ? 32.0f : -32.0f;
			const auto Move = [&](FEntityChunkInfo Chunk, TReadSpan<FTriggerProxy> Triggers,
				TWriteSpan<FTransformComponent> Poses)
			{
				for (std::size_t I = 0; I < Chunk.Count(); ++I)
				{
					if (Triggers[I].bEnabled && Triggers[I].Channels == KTriggerChannel)
					{
						Poses[I].Position.Z = Z;
					}
				}
			};
			MAHO_TEST_REQUIRE(Context, Columns.Run(Measure, [&] { return Plan.ForEachChunk(Move); }));
			MAHO_TEST_REQUIRE(Context, Plan.Stats().Rows == KActive && Plan.Stats().BoundChunks == 1);
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto Window = Registry.ReadChanges(Catalog.Cursor());
			MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready && Window.First.size() == 1
				&& Window.Second.empty() && Window.First.front().Type == EEntityChangeType::ColumnIntent);
			MAHO_TEST_REQUIRE(Context, Updates.Run(Measure, [&] { return Catalog.Publish(); }));
			const auto& Stats = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, Catalog.Cursor() == Window.Upper && !Stats.bRebuilt && Stats.Records == 1
				&& Stats.Entities == KActive && Stats.Proxies == 4 * KActive && Stats.Refits == 4 * KActive);

			// Only the ten movers can touch this plane. Copy the fields needed by the untimed check.
			const FBox3d Slab{ { 0, 0, Z + 1.0 }, { double(Rows * 8), 1, Z + 1.0 } };
			struct FResult { FEntity Entity; std::uint64_t Id; std::uint32_t Slot; double MinZ; EProxyType Type; };
			std::array<FResult, 2 * KActive> Found{};
			std::size_t Count{};
			FSpatialCounters Counters;
			MAHO_TEST_REQUIRE(Context, Queries.Run(Measure, [&]
			{
				(void)Catalog.Region(KCollision, Slab, [&](const FSceneProxy& Item)
				{
					if (Count < Found.size())
					{
						Found[Count] = { Item.Entity, Item.Id.Low, Item.Slot, Item.Bounds.Min.Z, Item.Type };
					}
					++Count;
				}, &Counters);
				return Count == Found.size();
			}));
			std::array<unsigned, KActive> Slots{};
			for (const auto& Item : Found)
			{
				const auto I = (Item.Id - 1) / (Rows / KActive);
				MAHO_TEST_REQUIRE(Context, I < KActive && Item.Entity == Actor(I) && Item.MinZ == Z
					&& Item.Type == KCollision && (Item.Slot == 7 || Item.Slot == 23));
				Slots[I] |= Item.Slot == 7 ? 1u : 2u;
			}
			MAHO_TEST_REQUIRE(Context, std::ranges::all_of(Slots, [](unsigned Mask) { return Mask == 3; }));
			MAHO_TEST_REQUIRE(Context, Counters.NodeVisits > 0 && Counters.Candidates >= Count);
			if (Measure)
			{
				Nodes += Counters.NodeVisits;
				Candidates += Counters.Candidates;
				Hits += Count;
			}
			const auto I = S % KActive;
			const auto X = float(Row(I) * 8) + 3.5f;
			FSpatialRequest Request;
			Request.Query.Start = { X, -1, Z + 0.5f };
			Request.Query.End = { X, 3, Z + 0.5f };
			Request.Query.bIncludeTriggers = true;
			Request.Query.Channel = KTriggerChannel;
			const auto Hit = Catalog.Query(KTrigger, Request);
			MAHO_TEST_REQUIRE(Context, Hit.bValid && Hit.bHit && Hit.bTrigger && Hit.Fraction == 0.25f);
			const auto* Source = Catalog.Find(KTrigger, Hit);
			MAHO_TEST_REQUIRE(Context, Source && Source->Entity == Actor(I) && Source->Slot == 23);
			if (S < 2) MAHO_TEST_REQUIRE(Context, Matches<FCollisionProxy>(KCollision, Slab));
		}
		MAHO_TEST_REQUIRE(Context, Verify());
		MAHO_TEST_CHECK(Context, Columns.Allocations == 0 && Updates.Allocations == 0 && Queries.Allocations == 0);
		Columns.Report(Context, Label, "columns", std::format("selected={} chunks={} planBytes={}",
			Plan.Stats().Rows, Plan.Stats().BoundChunks, Plan.Stats().ReservedBytes));
		Updates.Report(Context, Label, "update", Work());
		Queries.Report(Context, Label, "region", std::format("nodesTotal={} candidatesTotal={} hitsTotal={}",
			Nodes, Candidates, Hits));
	}

	// A full-domain trigger query must be independent of the number of static collision boxes.
	void Triggers(FContext& Context)
	{
		FSeries Series;
		const FBox3d All{ { -1, -1, -100 }, { double(Rows * 8), 2, 100 } };
		std::size_t Nodes{}, Candidates{}, Hits{};
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			std::size_t Count{};
			FSpatialCounters Counters;
			MAHO_TEST_REQUIRE(Context, Series.Run(S >= KWarm, [&]
			{
				Catalog.Region(KTrigger, All, [&](const FSceneProxy&) { ++Count; }, &Counters);
				return Count == 2 * KActive;
			}));
			MAHO_TEST_REQUIRE(Context, Counters.Candidates == Count && Counters.NodeVisits > 0
				&& Counters.NodeVisits <= 2 * Count - 1);
			if (S >= KWarm)
			{
				Nodes += Counters.NodeVisits;
				Candidates += Counters.Candidates;
				Hits += Count;
			}
		}
		MAHO_TEST_CHECK(Context, Series.Allocations == 0);
		Series.Report(Context, Label, "triggers", std::format("nodesTotal={} candidatesTotal={} hitsTotal={}",
			Nodes, Candidates, Hits));
	}

	// Keep both slot numbers. Only the trigger consumers opt into a shared geometry replacement.
	void Rebind(FContext& Context)
	{
		const auto Small = Library.AddBox({}, { 0.5f, 1, 1 });
		const auto Narrow = Library.AddSet(std::array{ FProxyBinding{ Small, 7 },
			FProxyBinding{ Small, 23, { { 3, 0, 0 } } } });
		MAHO_TEST_REQUIRE(Context, Small.IsValid() && Small != Box && Narrow.IsValid());
		FSeries Series;
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			for (std::size_t I = 0; I < KActive; ++I)
			{
				auto* Trigger = Registry.GetComponent<FTriggerProxy>(Actor(I));
				MAHO_TEST_REQUIRE(Context, Trigger);
				Trigger->Set = S % 2 ? Pair : Narrow;
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, Series.Run(S >= KWarm, [&] { return Catalog.Publish(); }));
			const auto Stats = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, !Stats.bRebuilt && Stats.Entities == KActive && Stats.Records == KActive
				&& Stats.Proxies == 4 * KActive && Stats.Refits == 2 * KActive);
			for (std::size_t I = 0; I < KActive; ++I)
			{
				const auto Trigger = Catalog.Bounds(Actor(I), KTrigger);
				const auto Collision = Catalog.Bounds(Actor(I), KCollision);
				const auto X = double(Row(I) * 8);
				MAHO_TEST_REQUIRE(Context, Trigger && Trigger->Max.X == X + (S % 2 ? 4 : 3.5)
					&& Collision && Collision->Max.X == X + 4);
			}
		}
		MAHO_TEST_CHECK(Context, Series.Allocations == 0);
		Series.Report(Context, Label, "rebind", Work());
	}

	void Journal(FContext& Context)
	{
		// Publish ten independent row writes per batch to rotate through the ring.
		FSeries Updates, Recovery;
		bool Wrapped = false;
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			for (std::size_t I = 0; I < KActive; ++I)
			{
				auto* Pose = Registry.GetComponent<FTransformComponent>(Actor(I));
				MAHO_TEST_REQUIRE(Context, Pose);
				Pose->Position.Z = (S + I) % 2 ? 8.0f : -8.0f;
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto W = Registry.ReadChanges(Catalog.Cursor());
			MAHO_TEST_REQUIRE(Context, W.Status == EChangeStatusType::Ready && W.First.size() + W.Second.size() == KActive);
			Wrapped |= !W.Second.empty();
			MAHO_TEST_REQUIRE(Context, Updates.Run(S >= KWarm, [&] { return Catalog.Publish(); }));
			const auto& Stats = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, Catalog.Cursor() == W.Upper && !Stats.bRebuilt && Stats.Records == KActive
				&& Stats.Entities == KActive && Stats.Proxies == 4 * KActive && Stats.Refits == 4 * KActive);
		}
		MAHO_TEST_REQUIRE(Context, Wrapped && Verify());
		MAHO_TEST_CHECK(Context, Updates.Allocations == 0);
		Updates.Report(Context, Label, "rows", Work());

		// The dropped first write moves actor 0. All subsequent records concern other actors.
		const std::size_t Samples = Dense ? 3 : KSamples;
		for (std::size_t S = 0; S <= Samples; ++S)
		{
			auto* First = Registry.GetComponent<FTransformComponent>(Actor(0));
			MAHO_TEST_REQUIRE(Context, First);
			First->Position.Z = S % 2 ? 64.0f : -64.0f;
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			for (std::size_t I = 0; I < KJournal; ++I)
			{
				auto* Pose = Registry.GetComponent<FTransformComponent>(Actor(1 + I % (KActive - 1)));
				MAHO_TEST_REQUIRE(Context, Pose);
				Pose->Position.Z = float(I);
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			const auto W = Registry.ReadChanges(Catalog.Cursor());
			MAHO_TEST_REQUIRE(Context, W.Status == EChangeStatusType::Rebuild);
			MAHO_TEST_REQUIRE(Context, Recovery.Run(S != 0, [&] { return Catalog.Publish(); }));
			MAHO_TEST_REQUIRE(Context, Catalog.Cursor() == W.Upper && Catalog.Stats().bRebuilt
				&& Catalog.Stats().Entities == (Dense ? Rows : KActive)
				&& Catalog.Stats().Proxies == (Dense ? Rows - KActive : 0) + 4 * KActive);
			const auto B = Catalog.Bounds(FEntityGuid{ 7, 1 }, KCollision);
			MAHO_TEST_REQUIRE(Context, B && B->Min.Z == (S % 2 ? 64.0 : -64.0));
		}
		MAHO_TEST_REQUIRE(Context, Verify());
		Recovery.Report(Context, Label, "rebuild", Work());
	}

	void Structure(FContext& Context)
	{
		// A component removal may also record the tail entity relocated
		// into its old ECS row. Only one logical group changes layout.
		FSeries ColdRemove, ColdAdd, Remove, Add, Replace, Resize;
		std::string RemoveWork, AddWork;
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			const bool Measure = S >= KWarm;
			const auto Target = Actor(0);
			MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FTriggerProxy>(Target) && Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, (S ? Remove : ColdRemove).Run(!S || Measure, [&] { return Catalog.Publish(); }));
			const auto Removed = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, !Removed.bRebuilt && Removed.Entities >= 1 && Removed.Entities <= 2
				&& Removed.Proxies >= 2 && Removed.Proxies <= 6 && Catalog.ReorderedRows() == 6
				&& !Catalog.Bounds(FEntityGuid{ 7, 1 }, KTrigger));
			if (!S || S + 1 == KWarm + KSamples)
			{
				MAHO_TEST_REQUIRE(Context, Verify());
				if (!S) { ColdRemove.Report(Context, Label, "coldRemove", Work()); }
				else { RemoveWork = Work(); }
			}

			MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Target, FTriggerProxy{ Single, KTriggerChannel })
				&& Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, (S ? Add : ColdAdd).Run(!S || Measure, [&] { return Catalog.Publish(); }));
			const auto Smaller = Catalog.Bounds(FEntityGuid{ 7, 1 }, KTrigger);
			const auto Original = Catalog.Bounds(FEntityGuid{ 7, 1 }, KCollision);
			const auto Added = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, !Added.bRebuilt && Added.Entities == 1 && Added.Proxies == 3
				&& Catalog.ReorderedRows() == 5 && Smaller && Smaller->Max.X == 1 && Original && Original->Max.X == 4);
			if (!S || S + 1 == KWarm + KSamples)
			{
				MAHO_TEST_REQUIRE(Context, Verify());
				if (!S) { ColdAdd.Report(Context, Label, "coldAdd", Work()); }
				else { AddWork = Work(); }
			}

			MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Target));
			Entities[0] = Create(0, 12);
			MAHO_TEST_REQUIRE(Context, Actor(0).IsValid() && Actor(0).Index == Target.Index && Actor(0) != Target
				&& Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, Replace.Run(Measure, [&] { return Catalog.Publish(); }));
			const auto Replaced = Catalog.Stats();
			std::size_t Stale{};
			Catalog.ForEach(Target, KCollision, [&](const FSceneProxy&) { ++Stale; });
			const auto Reborn = Catalog.Bounds(Actor(0), KTrigger);
			MAHO_TEST_REQUIRE(Context, !Replaced.bRebuilt && Replaced.Entities >= 2 && Replaced.Entities <= 3
				&& Replaced.Proxies >= 4 && Replaced.Proxies <= 8 && Catalog.ReorderedRows() == 7
				&& Stale == 0 && Reborn && Reborn->Max.X == 4);
		}
		MAHO_TEST_REQUIRE(Context, Verify());
		Remove.Report(Context, Label, "remove", RemoveWork);
		Add.Report(Context, Label, "add", AddWork);
		Replace.Report(Context, Label, "replace", Work());

		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			for (std::size_t I = 0; I < KActive; ++I)
			{
				auto* C = Registry.GetComponent<FCollisionProxy>(Actor(I));
				MAHO_TEST_REQUIRE(Context, C);
				C->Set = S % 2 ? Pair : Single;
			}
			MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
			MAHO_TEST_REQUIRE(Context, Resize.Run(S >= KWarm, [&] { return Catalog.Publish(); }));
			const auto Stats = Catalog.Stats();
			MAHO_TEST_REQUIRE(Context, !Stats.bRebuilt && Stats.Entities == KActive && Stats.Records == KActive
				&& Stats.Proxies == KActive * (S % 2 ? 4 : 3) && Catalog.ReorderedRows() == 7 * KActive);
			if (S < 2) { MAHO_TEST_REQUIRE(Context, Verify()); }
		}
		MAHO_TEST_REQUIRE(Context, Verify());
		Resize.Report(Context, Label, "resize", Work());
	}
};

void CheckScale(FContext& Context)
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
	auto* Service = GetECSService();
	auto* Pool = Fixture.Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Service && Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	for (const bool Dense : { false, true })
	{
		for (const auto Count : { 10000u, 100000u })
		{
			auto* Registry = Service->CreateRegistry("SceneProxyScale");
			MAHO_TEST_REQUIRE(Context, Registry);
			{
				FScenario Scene(*Registry, Count, Dense);
				Scene.Build(Context);
				if (Context.IsAborted()) return;
				MAHO_TEST_REQUIRE(Context, Scene.Verify());
				Scene.Steady(Context);
				if (Context.IsAborted()) return;
				Scene.Triggers(Context);
				if (Context.IsAborted()) return;
				Scene.Rebind(Context);
				if (Context.IsAborted()) return;
				Scene.Journal(Context);
				if (Context.IsAborted()) return;
				Scene.Structure(Context);
			}
			MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
			if (Context.IsAborted()) return;
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.SceneProxyScale", CheckScale)
