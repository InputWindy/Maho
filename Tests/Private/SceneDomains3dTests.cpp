/// @file Independent ECS catalogs, absolute lookup and observer cost.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SceneDomains3d.h>
#include <Runtime/EngineRuntime.h>

#include <chrono>
#include <format>
#include <numeric>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using E = EProxyType;
constexpr FEntityGuid KWorld{ 8, 99 };

void WithService(FContext& C, auto Test)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service);
	Test(*Service);
}

struct FLocal
{
	struct FDestroy
	{
		IECSService& Service;
		void operator()(IECSRegistry* R) const { (void)Service.DestroyRegistry(R); }
	};
	std::unique_ptr<IECSRegistry, FDestroy> Registry;
	FProxyLibrary Library{ KWorld };
	FSceneCatalog Catalog;
	FProxySetHandle Set = Library.AddSet(std::array{ FProxyBinding{ Library.AddBox({}, { 2, 2, 2 }) } });

	explicit FLocal(IECSService& Service)
		: Registry(Service.CreateRegistry(), FDestroy{ Service }), Catalog(*Registry, Library) {}

	bool Publish()
	{
		return Registry->ConfigureChanges(64) && Registry->PublishChanges() && Catalog.Publish();
	}

	bool Flush()
	{
		return Registry->PublishChanges() && Catalog.Publish();
	}
};

void CheckDomains(FContext& C)
{
	WithService(C, [&](IECSService& Service)
	{
		FLocal A(Service), B(Service);
		constexpr FVec3d Mountain{ 10000, 2, -5 }, Edge{ 10002, 2, -5 };
		constexpr FVec3d Nan{ 0, std::numeric_limits<double>::quiet_NaN(), 0 };
		constexpr FVec3d Huge{ 0, 0, 1e30 };
		constexpr FBox3d Seam{ Edge, Edge };
		constexpr FBox3d Far{ Mountain, Mountain };
		constexpr FEntityGuid Id{ 2, 9 };
		const auto Add = [&](FLocal& L)
		{
			return L.Registry->CreateEntity(FTransformComponent{}, FProxyOwner{ Id },
				FCollisionProxy{ L.Set }, FTriggerProxy{ L.Set, KTriggerChannel });
		};
		const auto Actor = Add(A);
		FSceneDomains3d Domains(KWorld), Wrong({ 1, 2 });
		MAHO_TEST_REQUIRE(C, Actor.IsValid() && !Domains.Register(A.Catalog, Mountain).IsValid()
			&& A.Publish() && B.Publish() && !Wrong.Register(A.Catalog, Mountain).IsValid()
			&& !Domains.Register(A.Catalog, Nan).IsValid() && !Domains.Register(A.Catalog, Huge).IsValid());
		const auto HA = Domains.Register(A.Catalog, Mountain);
		const auto HB = Domains.Register(B.Catalog, Edge);
		MAHO_TEST_REQUIRE(C, HA.IsValid() && HB.IsValid() && HA != HB && Domains.Size() == 2
			&& !Domains.Register(B.Catalog, {}).IsValid() && !Domains.Update(HA, B.Catalog)
			&& !Wrong.Remove(HA) && !Domains.SetObserver(Nan) && !Domains.SetObserver(Huge)
			&& Domains.World() == KWorld && Domains.SetObserver(Mountain)
			&& Domains.SetObserver(Mountain) && Domains.Observer().RebaseCount == 1);
		const auto Count = [&](FBox3d Area, E Type = E::Collision)
		{
			int N = 0;
			const bool Ok = Domains.Region(Type, Area, [&](const FSceneDomainView3d& D, const FSceneProxy& P)
			{
				MAHO_TEST_CHECK(C, D.Revision == D.Catalog.Revision() && P.Type == Type && P.Id == Id
					&& D.AbsoluteBounds(P).Intersects(Area));
				++N;
			});
			return Ok ? N : N == 0 ? -1 : -2;
		};
		MAHO_TEST_REQUIRE(C, Count(Seam) == 1 && Count(Far) == 1 && Count({}) == 0
			&& Count({ Edge, Mountain }) == -1 && Count({ {}, Nan }) == -1 && Count(Far, E(255)) == -1);
		const auto Second = Add(B);
		MAHO_TEST_REQUIRE(C, Second.IsValid() && B.Flush() && Domains.Pending() == 1 && Count(Far) == -1
			&& Domains.Update(HB, B.Catalog) && Count(Seam) == 2 && Count(Seam, E::Trigger) == 2
			&& B.Catalog.Publish() && !Domains.Pending());

		FSpatialHit Saved;
		const FVec3d From{ 10001, 3, -6 }, To{ 10001, 3, -2 };
		FVec3 Relative;
		MAHO_TEST_REQUIRE(C, !TryWorldRelative({}, From, Relative));
		std::size_t Calls{};
		MAHO_TEST_REQUIRE(C, Domains.Candidates({ From, To }, [&](const FSceneDomainView3d& D)
		{
			++Calls;
			const auto Hit = D.Cast(E::Collision, From, To);
			const auto* P = D.Catalog.Find(E::Collision, Hit);
			FVec3d Point;
			const FVec3d Expected{ 10001, 3, -5 };
			MAHO_TEST_CHECK(C, D.Handle == HA && D.Anchor == Mountain && P && P->Entity == Actor
				&& Hit.bHit && Hit.ExactFraction == 0.25 && !B.Catalog.Find(E::Collision, Hit)
				&& TryWorldAbsolute({ D.Anchor }, Hit.Point, Point) && Point == Expected);
			Saved = Hit;
			FSpatialQuery Settings;
			Settings.Channel = KTriggerChannel;
			const FVec3d Collapsed{ std::nextafter(From.X, Edge.X), From.Y, From.Z };
			MAHO_TEST_CHECK(C, D.Cast(E::Trigger, From, To, Settings).bTrigger
				&& !D.Cast(E::Trigger, From, To).bHit && !D.Cast(E::Collision, {}, To).bValid
				&& !D.Cast(E::Collision, From, Nan).bValid && !D.Cast(E::Collision, From, Collapsed).bValid);
			Settings.RequiredRevision = D.Revision + 1;
			MAHO_TEST_CHECK(C, D.Cast(E::Collision, From, To, Settings).StatusType == ESpatialStatusType::Expired);
			MAHO_TEST_CHECK(C, !Domains.Remove(HA) && !Domains.Update(HB, B.Catalog) && !Domains.SetObserver({})
				&& !B.Catalog.Publish(true) && !A.Catalog.Publish(true) && Count(Seam) == 2);
		}) && Calls == 1);

		// Multiple publications before refresh, including movement beyond the old domain box.
		A.Registry->GetComponent<FTransformComponent>(Actor)->Position.X = 40;
		const FVec3d New{ 10040, 2, -5 };
		const FBox3d Moved{ New, New };
		MAHO_TEST_REQUIRE(C, !A.Catalog.Publish() && Count(Seam) == 2 && A.Flush()
			&& !A.Catalog.Find(E::Collision, Saved) && A.Catalog.Publish(true) && Domains.Pending() == 1
			&& Count(Moved) == -1 && B.Catalog.Publish(true) && Domains.Pending() == 2
			&& Domains.Update(HA, A.Catalog) && Count(Moved) == -1 && Domains.Update(HB, B.Catalog)
			&& Count(Moved) == 1 && Count(Seam) == 1 && Count(Far) == 0);
		A.Registry->GetComponent<FCollisionProxy>(Actor)->bEnabled = false;
		A.Registry->GetComponent<FTriggerProxy>(Actor)->bEnabled = false;
		MAHO_TEST_REQUIRE(C, A.Flush() && Domains.Update(HA, A.Catalog) && Count(Moved) == 0
			&& Domains.Candidates(Moved, [&](const auto&) { ++Calls; }) && Calls == 1
			&& Domains.Remove(HA) && !Domains.Remove(HA));
		const auto Reused = Domains.Register(A.Catalog, Mountain);
		MAHO_TEST_REQUIRE(C, Reused.IsValid() && Reused != HA && !Domains.Update(HA, A.Catalog)
			&& !Domains.Remove(HA));

		// A broad-only lane alone can revive the root. Failed projection must
		// leave queries closed until the invalid update is repaired.
		const auto Wide = A.Library.AddBox({}, { 1e14f, 1, 1 });
		const auto Oversize = A.Library.AddSet(std::array{ FProxyBinding{ Wide } });
		MAHO_TEST_REQUIRE(C, A.Registry->AddComponent(Actor, FAudioProxy{ Oversize }) && A.Flush()
			&& !Domains.Update(Reused, A.Catalog) && Count(Seam) == -1);
		A.Registry->GetComponent<FAudioProxy>(Actor)->Set = A.Set;
		MAHO_TEST_REQUIRE(C, A.Flush());
		const auto Before = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(C, Domains.Update(Reused, A.Catalog));
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(C, Before.TotalAllocCount == After.TotalAllocCount && Count(Moved, E::Audio) == 1
			&& Count(Moved) == 0 && Domains.Remove(Reused));

		// Both destruction orders, including reuse of the same address and revision.
		std::optional<FSceneCatalog> Temp;
		Temp.emplace(*B.Registry, B.Library);
		MAHO_TEST_REQUIRE(C, Temp->Publish());
		const auto Old = Domains.Register(*Temp, {});
		Temp.emplace(*B.Registry, B.Library);
		MAHO_TEST_REQUIRE(C, Old.IsValid() && Temp->Publish() && Count(Seam) == -1
			&& !Domains.Update(Old, *Temp) && Domains.Remove(Old) && Count(Seam) == 1);
		{
			FSceneDomains3d Short(KWorld);
			MAHO_TEST_REQUIRE(C, Short.Register(*Temp, {}).IsValid() && Temp->Publish(true));
		}
		MAHO_TEST_REQUIRE(C, Temp->Publish(true) && Domains.Register(*Temp, {}).IsValid());

		// A positive local interval rounds to its anchor in double. Subtracting
		// first would incorrectly cull it. The next absolute double must miss.
		FLocal Tiny(Service);
		const auto Thin = Tiny.Library.AddBox({ 0.00001f, 0, 0 }, { 0.00002f, 1, 1 });
		const auto Set = Tiny.Library.AddSet(std::array{ FProxyBinding{ Thin } });
		const auto Small = Tiny.Registry->CreateEntity(FTransformComponent{}, FProxyOwner{ Id }, FCollisionProxy{ Set });
		const FVec3d Big{ 0x1p40, 0, 0 };
		const FVec3d Beyond{ std::nextafter(Big.X, Big.X + 1), 0, 0 };
		MAHO_TEST_REQUIRE(C, Small.IsValid() && Tiny.Publish() && Domains.Register(Tiny.Catalog, Big).IsValid()
			&& Count({ Big, Big }) == 1 && Count({ Beyond, Beyond }) == 0);
		const FVec3d Limit{ 0, -0x1p42, 0 };
		MAHO_TEST_REQUIRE(C, Domains.SetObserver({ 0, std::nextafter(Limit.Y, 0.0), 0 })
			&& !Domains.SetObserver(Limit) && !Domains.SetObserver(-Limit));
	});
}

void CheckDomainScale(FContext& C)
{
	WithService(C, [&](IECSService& Service)
	{
		constexpr std::size_t Count = 100, Rows = 1000, Samples = 100, Batch = 100;
		const auto Anchor = [](std::size_t I) { return FVec3d{ double(I + 1) * 10000, 0, 0 }; };
		const auto Position = [](std::size_t J)
		{
			return FVec3d{ double(J % 10) * 4, double(J / 10 % 10) * 4, double(J / 100) * 4 };
		};
		std::array<std::unique_ptr<FLocal>, Count> Scenes;
		FSceneDomains3d Domains(KWorld);
		std::array<FSceneDomainHandle3d, Count> Handles;
		std::size_t Pools{}, Trees{};
		const auto Start = FClock::now();
		for (std::size_t I = 0; I < Count; ++I)
		{
			Scenes[I] = std::make_unique<FLocal>(Service);
			auto& L = *Scenes[I];
			for (std::size_t J = 0; J < Rows; ++J)
			{
				const auto Actor = L.Registry->CreateEntity(FTransformComponent{ Position(J).ToFloat() },
					FProxyOwner{ { I + 1, J + 1 } }, FCollisionProxy{ L.Set });
				MAHO_TEST_REQUIRE(C, Actor.IsValid());
			}
			MAHO_TEST_REQUIRE(C, L.Publish() && L.Catalog.Stats().Proxies == Rows && L.Catalog.Revision() == 1);
			Handles[I] = Domains.Register(L.Catalog, Anchor(I));
			MAHO_TEST_REQUIRE(C, Handles[I].IsValid());
			Pools += L.Catalog.PoolBytes();
			Trees += L.Catalog.TreeBytes();
		}
		const auto Built = FClock::now();
		const auto Verify = [&]
		{
			std::vector<bool> Seen(Count * Rows);
			const FBox3d Whole{ {}, Anchor(Count) + FVec3d{ 40, 40, 40 } };
			bool Good = true;
			const bool Ok = Domains.Region(E::Collision, Whole, [&](const auto& D, const FSceneProxy& P)
			{
				const auto I = P.Id.High - 1, J = P.Id.Low - 1;
				if (I >= Count || J >= Rows || Seen[I * Rows + J]) { Good = false; return; }
				Seen[I * Rows + J] = true;
				const auto Bounds = D.AbsoluteBounds(P);
				Good &= D.Handle == Handles[I] && D.Revision == 1 && P.Bounds.Min == Position(J)
					&& Bounds.Min == Anchor(I) + Position(J) && Bounds.Max == Bounds.Min + FVec3d{ 2, 2, 2 };
			});
			return Ok && Good && std::ranges::all_of(Seen, [](bool V) { return V; });
		};
		MAHO_TEST_REQUIRE(C, Verify());
		const auto Stage = [&](std::string_view Label, auto Operation)
		{
			std::array<std::int64_t, Samples> Times;
			const auto Before = FMemory::CaptureSnapshot();
			for (std::size_t S = 0; S < Samples; ++S)
			{
				const auto Begin = FClock::now();
				for (std::size_t J = 0; J < Batch; ++J)
				{
					if (!Operation(S * Batch + J)) { return false; }
				}
				const auto End = FClock::now();
				Times[S] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Begin).count();
			}
			const auto After = FMemory::CaptureSnapshot();
			const auto Allocations = After.TotalAllocCount - Before.TotalAllocCount;
			const auto Frees = After.TotalFreeCount - Before.TotalFreeCount;
			std::ranges::sort(Times);
			const auto Total = std::accumulate(Times.begin(), Times.end(), std::int64_t{});
			C.Report(std::format("sceneDomains stage={} samples={} batch={} meanBatchNs={:.1f} p99BatchNs={} maxBatchNs={}"
				" allocs={} frees={} liveBytes={} peakBytes={}", Label, Samples, Batch, double(Total) / Samples,
				Times[(99 * Samples + 99) / 100 - 1], Times.back(), Allocations, Frees,
				After.TotalCurrentBytes, After.TotalPeakBytes));
			return !Allocations && !Frees;
		};
		const auto Switch = [&](std::size_t I)
		{
			const auto Target = Anchor(I % Count);
			return Domains.SetObserver(Target) && Domains.Observer().Origin == Target;
		};
		MAHO_TEST_REQUIRE(C, Stage("observer", Switch) && Domains.Observer().RebaseCount == Samples * Batch);
		FSceneDomainCounters3d Stats;
		const auto Probe = [&](std::size_t N)
		{
			const auto I = N % Count, J = (N * 37) % Rows;
			const auto Point = Anchor(I) + Position(J);
			std::size_t Seen{};
			bool Match = true;
			const bool Ok = Domains.Region(E::Collision, { Point, Point }, [&](const auto& D, const auto& P)
			{
				++Seen;
				Match &= D.Handle == Handles[I] && P.Id == FEntityGuid{ I + 1, J + 1 };
			}, &Stats);
			return Ok && Match && Seen == 1;
		};
		MAHO_TEST_REQUIRE(C, Stage("region", Probe) && Stats.Domains.Candidates == Samples * Batch
			&& Stats.Proxies.Candidates == Samples * Batch && Stats.Domains.NodeVisits < Count * Samples * Batch
			&& Stats.Proxies.NodeVisits < Rows * Samples * Batch && Verify());
		std::size_t Refits{}, Bulk{};
		for (const auto& L : Scenes)
		{
			const auto& Catalog = L->Catalog;
			const auto Window = L->Registry->ReadChanges(Catalog.Cursor());
			MAHO_TEST_REQUIRE(C, Window.Status == EChangeStatusType::Ready && Window.Upper == Catalog.Cursor()
				&& Catalog.Revision() == 1 && Window.First.empty() && Window.Second.empty());
			Refits += Catalog.Stats().Refits;
			Bulk += Catalog.BulkRefitLeaves(E::Collision);
		}
		MAHO_TEST_REQUIRE(C, !Refits && !Bulk && !Domains.Pending());
		C.Report(std::format("sceneDomains domains={} proxies={} coldNs={} domainBytes={} poolBytes={} treeBytes={}"
			" domainNodes={} domainCandidates={} proxyNodes={} proxyCandidates={} refits={} bulkLeaves={}",
			Count, Count * Rows, std::chrono::duration_cast<std::chrono::nanoseconds>(Built - Start).count(),
			Domains.ReservedBytes(), Pools, Trees, Stats.Domains.NodeVisits, Stats.Domains.Candidates,
			Stats.Proxies.NodeVisits, Stats.Proxies.Candidates, Refits, Bulk));
	});
}
} // namespace

MAHO_TEST_CASE("World.SceneDomains", CheckDomains)
MAHO_TEST_CASE("World.SceneDomainsScale", CheckDomainScale)
