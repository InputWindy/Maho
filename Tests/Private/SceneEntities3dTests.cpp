/// @file Exclusive ECS staging, absolute positions, residency and sparse cost.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/SceneEntities3d.h>
#include <Runtime/EngineRuntime.h>

#include <chrono>
#include <format>
#include <latch>
#include <numeric>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
constexpr FEntityGuid KWorld{ 39, 41 }, KId{ 13, 5 };
constexpr FWorldCell3d KCell{ -5, 21, 3 };
constexpr FStreamTicket3d KOld{ KWorld, KCell, 1, 2, 1 }, KNext{ KWorld, KCell, 1, 3, 2 };
constexpr std::array KLoad{ FStreamChange3d{ KCell, {}, KOld } };
constexpr std::array KSwap{ FStreamChange3d{ KCell, KOld, KNext } };
constexpr std::array KUnload{ FStreamChange3d{ KCell, KNext, {} } };

void WithRegistry(FContext& C, auto Check)
{
	std::latch WorkerReady(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	// Worker naming allocates. Let the sole worker finish startup before
	// RejectAllocations replaces the process-wide allocator.
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(C, Pool && Pool->GetWorkerCount() == 1);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &WorkerReady });
	WorkerReady.wait();
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(C, World && World->GetRegistry());
	auto& R = *World->GetRegistry();
	R.Clear();
	Check(C, R);
}

FProxySetHandle Unit(FProxyLibrary& L)
{
	return L.AddSet(std::array{ FProxyBinding{ L.AddBox({ -1, -1, -1 }, { 1, 1, 1 }) } });
}

bool RejectAllocations(auto Run)
{
	struct FReject final : IMalloc
	{
		void* Malloc(std::size_t, std::size_t) noexcept override { return nullptr; }
		void Free(void*) noexcept override {}
		const char* GetName() const noexcept override { return "Reject"; }
	} Reject;
	struct FRestore
	{
		IMalloc* Saved;
		~FRestore() { FMemory::SetAllocator(Saved); }
	} Restore{ FMemory::SetAllocator(&Reject) };
	try { return Run(); }
	catch (const std::bad_alloc&) { return false; }
}

void Recycle(FContext& C, IECSRegistry& R)
{
	std::array<FEntity, 1024> Old;
	for (auto& E : Old) { E = R.CreateEntity(FTransformComponent{}); }
	MAHO_TEST_REQUIRE(C, R.GetEntityCount() == Old.size() && !R.PrepareChanges(0, Old.size() + 1));
	MAHO_TEST_REQUIRE(C, RejectAllocations([&]
	{
		for (auto E : Old) { if (!R.DestroyEntity(E) || R.DestroyEntity(E)) { return false; } }
		return true;
	}));
	for (auto It = Old.rbegin(); It != Old.rend(); ++It)
	{
		const auto E = R.CreateEntity(FTransformComponent{});
		MAHO_TEST_REQUIRE(C, E.Index == It->Index && E.Generation != It->Generation && !R.IsAlive(*It));
	}
	R.Clear();
	const auto Top = R.CreateEntity();
	MAHO_TEST_REQUIRE(C, Top.Index == Old.back().Index && R.DestroyEntity(Top) && !R.IsAlive(Top));
}

void CreationFailure(FContext& C, IECSRegistry& R)
{
	FProxyLibrary L(KWorld);
	FSceneEntities3d S(R, L);
	FSceneSpawn3d A{ KId }, B{ KId, 2 };
	A.Source = B.Source = KOld;
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(128) && S.Apply(std::array{ A, B }, {}, KLoad, {}) && R.PublishChanges());
	const auto First = S.Find(KId), Second = S.Find(KId, 2);
	const auto Before = R.ReadChanges({}).Upper;
	// Reserve removal records on an invalid retry. Both replacements reuse
	// keys. Only the second needs a new ECS archetype, so it must fail.
	MAHO_TEST_REQUIRE(C, !S.Apply({}, std::array{ FSceneEdit3d{ First } }, KSwap, {}));
	A.Source = B.Source = KNext;
	B.Audio = FAudioProxy{ Unit(L) };
	MAHO_TEST_REQUIRE(C, !RejectAllocations([&] { return S.Apply(std::array{ A, B }, {}, KSwap, {}); }));
	MAHO_TEST_REQUIRE(C, R.GetEntityCount() == 2 && S.Size() == 2 && S.Find(KId) == First
		&& S.Find(KId, 2) == Second && R.PublishChanges());
	const auto Window = R.ReadChanges(Before);
	MAHO_TEST_REQUIRE(C, Window.First.size() == 2 && Window.First[0].Type == EEntityChangeType::Created
		&& Window.First[1].Type == EEntityChangeType::Destroyed && Window.First[0].Entity == Window.First[1].Entity
		&& !R.IsAlive(Window.First[0].Entity));
	MAHO_TEST_REQUIRE(C, S.Apply(std::array{ A, B }, {}, KSwap, {}) && !R.IsAlive(First) && !R.IsAlive(Second)
		&& S.Apply({}, {}, KUnload, {}) && !S.Size() && !R.GetEntityCount());
}

void RegistryBinding(FContext& C, IECSRegistry& R)
{
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service);
	auto* Other = Service->CreateRegistry("ForeignScene");
	MAHO_TEST_REQUIRE(C, Other && Other->ConfigureChanges(16) && Other->PublishChanges());
	{
		FProxyLibrary L(KWorld);
		FSceneEntities3d Local(R, L);
		FSceneCatalog Foreign(*Other, L);
		bool Rejected{};
		try { FSceneEntities3d Wrong(*Other, L); }
		catch (const std::invalid_argument&) { Rejected = true; }
		MAHO_TEST_CHECK(C, Rejected && !Foreign.Publish() && !L.Collect(*Other) && L.TryBindRegistry(R));
	}
	MAHO_TEST_REQUIRE(C, Service->DestroyRegistry(Other));
}

void Residency(FContext& C, IECSRegistry& R)
{
	FProxyLibrary L(KWorld), Foreign(KWorld);
	FSceneEntities3d S(R, L);
	FSceneCatalog Catalog(R, L);
	const auto Set = Unit(L);
	FSceneSpawn3d Local{ KId }, A{ KId, 1 }, B{ KId, 2 }, D{ KId, 3 };
	A.Source = B.Source = D.Source = KOld;
	A.Collision = FCollisionProxy{ Set };
	A.Trigger = FTriggerProxy{ Set, KTriggerChannel };
	A.Render = FRenderProxy{ Set };
	B.Audio = FAudioProxy{ Set, KAllChannels, false };
	B.Navigation = FNavigationProxy{ Set };
	MAHO_TEST_REQUIRE(C, !S.Apply(std::array{ A }, {}, {}, {}) && !S.Apply({}, {}, KSwap, {})
		&& !S.Apply({}, {}, std::array{ KLoad[0], KLoad[0] }, {}));
	MAHO_TEST_REQUIRE(C, S.Apply(std::array{ A, B, Local, D }, {}, KLoad, {}) && S.Size() == 4);
	const auto EA = S.Find(KId, 1), EB = S.Find(KId, 2), ED = S.Find(KId, 3), EL = S.Find(KId);
	MAHO_TEST_REQUIRE(C, R.HasComponent<FCollisionProxy>(EA) && R.HasComponent<FTriggerProxy>(EA)
		&& R.HasComponent<FRenderProxy>(EA) && !R.HasComponent<FAudioProxy>(EA)
		&& R.HasComponent<FNavigationProxy>(EB) && !R.HasComponent<FCollisionProxy>(EB)
		&& !std::as_const(R).GetComponent<FAudioProxy>(EB)->bEnabled && !R.HasComponent<FRenderProxy>(EL));
	MAHO_TEST_REQUIRE(C, !Catalog.Publish() && R.PublishChanges() && Catalog.Publish() && Catalog.Stats().Proxies == 5);
	const auto Cursor = Catalog.Cursor();
	auto Bad = A;
	Bad.Source = KNext;
	Bad.Audio = FAudioProxy{ Unit(Foreign) };
	A.Source = KNext;
	MAHO_TEST_REQUIRE(C, !S.Apply(std::array{ A, Bad }, {}, KSwap, {}) && !S.Apply(std::array{ A, A }, {}, KSwap, {})
		&& !S.Apply(std::array{ Local }, {}, KSwap, {}) && !S.Apply(std::array{ B }, {}, KSwap, {})
		&& !S.Apply({}, std::array{ FSceneEdit3d{ EA } }, KSwap, {}));
	Bad.Audio.reset();
	Bad.RotationEuler.Z = 0.5f;
	MAHO_TEST_REQUIRE(C, !S.Apply(std::array{ Bad }, {}, KSwap, {}));
	Bad.RotationEuler = {};
	Bad.Collision->Channels = 0;
	MAHO_TEST_REQUIRE(C, !S.Apply(std::array{ Bad }, {}, KSwap, {}) && R.ReadChanges(Cursor).Upper == Cursor
		&& S.Size() == 4 && S.Find(KId, 1) == EA);
	MAHO_TEST_REQUIRE(C, S.Apply({}, std::array{ FSceneEdit3d{ EB } }, {}, {}) && S.Find(KId, 3) == ED);
	MAHO_TEST_REQUIRE(C, S.Apply(std::array{ A }, {}, KSwap, {}) && S.Size() == 2 && !R.IsAlive(EA)
		&& !R.IsAlive(EB) && !R.IsAlive(ED) && S.Find(KId, 1).Index == EB.Index && S.Find(KId) == EL);
	MAHO_TEST_REQUIRE(C, !S.Apply({}, std::array{ FSceneEdit3d{ EB } }, {}, {})
		&& !S.Apply({}, {}, KSwap, {}) && S.Apply({}, {}, KUnload, {}) && S.Size() == 1 && S.Find(KId) == EL);
	MAHO_TEST_REQUIRE(C, S.Apply({}, {}, KLoad, {}) && S.Apply({}, {}, KSwap, {}) && !S.Apply({}, {}, KLoad, {})
		&& S.Apply({}, {}, KUnload, {}) && R.PublishChanges() && Catalog.Publish() && !Catalog.Bounds(KId));
	R.Clear();
}

void Coordinates(FContext& C, IECSRegistry& R)
{
	FProxyLibrary L(KWorld);
	const FVec3d Base{ 200000, -6000000, 1000000 };
	FSceneEntities3d S(R, L, { Base });
	FSceneSpawn3d A{ KId, 0, Base + FVec3d{ 8191.123456, 2, 3 } }, B{ KId, 2, Base };
	B.Scale = { -1, 2, 1 };
	MAHO_TEST_REQUIRE(C, S.Apply(std::array{ A, B }, {}, {}, {}));
	const auto EA = S.Find(KId), EB = S.Find(KId, 2);
	const auto Pose = [&](FEntity E) { return std::as_const(R).GetComponent<FTransformComponent>(E); };
	R.GetComponent<FTransformComponent>(EA)->Position.Y = 5.25f;
	const auto Near = Base + FVec3d{ 8191, 0, 0 };
	for (int I = 0; I < 32; ++I)
	{
		MAHO_TEST_REQUIRE(C, S.Apply({}, {}, {}, Near) && S.Apply({}, {}, {}, Near));
		MAHO_TEST_REQUIRE(C, Pose(EA)->Position.X == static_cast<float>(A.Position.X - Near.X)
			&& Pose(EA)->Position.Y == 5.25f && Pose(EB)->Scale.X == -1);
		MAHO_TEST_REQUIRE(C, S.Apply({}, {}, {}, Base));
	}
	const auto Move = FSceneEdit3d{ EA, Base };
	const auto Far = Base + FVec3d{ 9000, 0, 0 };
	MAHO_TEST_REQUIRE(C, S.Origin().RebaseCount == 64 && R.PublishChanges());
	const auto Cursor = R.ReadChanges({}).Upper;
	MAHO_TEST_REQUIRE(C, !S.Apply({}, std::array{ Move, Move }, {}, {})
		&& !S.Apply({}, std::array{ Move, FSceneEdit3d{ EB, Far } }, {}, {})
		&& !S.Apply({}, {}, {}, Far) && !S.Apply({}, {}, {}, FVec3d{ NAN, 0, 0 })
		&& R.ReadChanges(Cursor).Upper == Cursor && S.Origin().Origin == Base && Pose(EA)->Position.Y == 5.25f);
	MAHO_TEST_REQUIRE(C, S.Apply({}, std::array{ FSceneEdit3d{ EB }, FSceneEdit3d{ EA, Far } }, {}, Far)
		&& !R.IsAlive(EB) && S.Find(KId) == EA && Pose(EA)->Position.X == 0);
	const auto Tiny = L.AddBox({}, { 0.00001f, 1, 1 });
	const auto Set = L.AddSet(std::array{ FProxyBinding{ Tiny } });
	MAHO_TEST_REQUIRE(C, R.AddComponent(EA, FCollisionProxy{ Set }));
	const auto Shift = Far + FVec3d{ 4096, 0, 0 };
	MAHO_TEST_REQUIRE(C, !S.Apply({}, {}, {}, Shift)
		&& !S.Apply({}, std::array{ FSceneEdit3d{ EA, Shift } }, {}, {}) && Pose(EA)->Position.X == 0);
	MAHO_TEST_REQUIRE(C, R.RemoveComponent<FCollisionProxy>(EA) && S.Apply({}, {}, {}, Shift));
	FWorldOriginState Full{};
	Full.RebaseCount = (std::numeric_limits<std::uint64_t>::max)();
	FSceneEntities3d Exhausted(R, L, Full);
	MAHO_TEST_REQUIRE(C, !Exhausted.Apply({}, {}, {}, Shift));
}

void CheckEntities(FContext& Context)
{
	WithRegistry(Context, [](FContext& C, IECSRegistry& R)
	{
		Recycle(C, R);
		if (!C.IsAborted()) { CreationFailure(C, R); }
		if (!C.IsAborted()) { RegistryBinding(C, R); }
		if (!C.IsAborted()) { Residency(C, R); }
		if (!C.IsAborted()) { Coordinates(C, R); }
	});
}

void CheckScale(FContext& Context)
{
	WithRegistry(Context, [](FContext& C, IECSRegistry& R)
	{
		constexpr std::size_t Count = 100000;
		FProxyLibrary L(KWorld);
		const auto Set = Unit(L);
		FSceneEntities3d S(R, L);
		std::vector<FSceneSpawn3d> Input(Count);
		for (std::size_t I = 0; I < Count; ++I)
		{
			Input[I].Id = { 1, I };
			Input[I].Position = { double(I % 500), double(I / 500), 0 };
			Input[I].Collision = FCollisionProxy{ Set };
		}
		MAHO_TEST_REQUIRE(C, R.ConfigureChanges(64));
		const auto Measure = [&](std::string_view Label, std::size_t Samples, auto Run)
		{
			using FClock = std::chrono::steady_clock;
			std::array<std::int64_t, 100> Elapsed{};
			const auto Start = FMemory::CaptureSnapshot();
			for (std::size_t I = 0; I < Samples; ++I)
			{
				const auto Begin = FClock::now();
				const bool Good = Run(I);
				const auto End = FClock::now();
				if (!Good) { return false; }
				Elapsed[I] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Begin).count();
			}
			const auto Done = FMemory::CaptureSnapshot();
			const auto Allocs = Done.TotalAllocCount - Start.TotalAllocCount;
			std::sort(Elapsed.begin(), Elapsed.begin() + Samples);
			const auto Total = std::accumulate(Elapsed.begin(), Elapsed.end(), std::int64_t{});
			C.Report(std::format("sceneEntities rows={} stage={} samples={} meanNs={:.1f} p99Ns={} maxNs={}"
				" allocs={} frees={} deltaBytes={} processLive={} processPeak={}", S.Size(), Label, Samples,
				double(Total) / double(Samples), Elapsed[(99 * Samples + 99) / 100 - 1], Elapsed[Samples - 1],
				Allocs, Done.TotalFreeCount - Start.TotalFreeCount,
				std::int64_t(Done.TotalCurrentBytes) - std::int64_t(Start.TotalCurrentBytes),
				Done.TotalCurrentBytes, Done.TotalPeakBytes));
			return Samples == 1 || !Allocs;
		};
		MAHO_TEST_REQUIRE(C, Measure("spawn", 1, [&](auto) { return S.Apply(Input, {}, {}, {}); }));
		MAHO_TEST_REQUIRE(C, S.Size() == Count && R.GetEntityCount() == Count && R.PublishChanges());
		auto Cursor = R.ReadChanges({}).Upper;
		MAHO_TEST_REQUIRE(C, Measure("empty", 100, [&](auto) { return S.Apply({}, {}, {}, {}); }));
		MAHO_TEST_REQUIRE(C, R.ReadChanges(Cursor).Upper == Cursor);
		std::array<FSceneEdit3d, 10> Edits;
		for (std::size_t I = 0; I < Edits.size(); ++I)
		{
			const auto& Row = Input[I * (Count / Edits.size())];
			Edits[I] = { S.Find(Row.Id), Row.Position };
		}
		const auto Sparse = [&](std::size_t I)
		{
			for (auto& E : Edits) { E.Position->Z = double(I + 1); }
			return S.Apply({}, Edits, {}, {});
		};
		MAHO_TEST_REQUIRE(C, Sparse(0) && R.PublishChanges());
		const auto Window = R.ReadChanges(Cursor);
		MAHO_TEST_REQUIRE(C, Window.First.size() + Window.Second.size() == Edits.size());
		MAHO_TEST_REQUIRE(C, Measure("move10", 100, Sparse));
		const auto Shift = [&](std::size_t I) { return S.Apply({}, {}, {}, FVec3d{ I % 2 ? 0.0 : 1.0, 0, 0 }); };
		MAHO_TEST_REQUIRE(C, Measure("firstRebase", 1, Shift) && Shift(1) && Measure("rebase", 100, Shift));
		MAHO_TEST_REQUIRE(C, S.Origin().RebaseCount == 102 && S.Origin().Origin == FVec3d{});
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto E = S.Find(Input[I].Id);
			const auto* Pose = std::as_const(R).GetComponent<FTransformComponent>(E);
			MAHO_TEST_REQUIRE(C, Pose && Pose->Position.X == Input[I].Position.X && Pose->Position.Y == Input[I].Position.Y
				&& Pose->Position.Z == (I % (Count / Edits.size()) ? 0.0f : 100.0f));
		}
	});
}
} // namespace

MAHO_TEST_CASE("World.SceneEntities", CheckEntities)
MAHO_TEST_CASE("World.SceneEntitiesScale", CheckScale)
