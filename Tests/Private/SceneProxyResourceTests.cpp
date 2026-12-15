/// @file Explicit ownership, publication barriers and independent ECS pin accounting.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityColumns.h>
#include <GameWorld/SceneProxy.h>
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
using FClock = std::chrono::steady_clock;
constexpr FEntityGuid KWorld{ 17, 9 };

template<class T>
constexpr bool Exhausts()
{
	const auto End = (std::numeric_limits<T>::max)();
	return ProxyDetail::Successor<T>(End - 1) == End && !ProxyDetail::Successor(End)
		&& !ProxyDetail::Successor(T{});
}
static_assert(Exhausts<std::uint32_t>() && Exhausts<std::uint64_t>());
constexpr FSpatialTriangle KFace{ { -1, -1, 0 }, { 1, -1, 0 }, { 0, 1, 0 } };

FProxySetHandle Single(FProxyLibrary& Lib, FProxyShapeHandle Shape)
{
	return Lib.AddSet(std::array{ FProxyBinding{ Shape } });
}

// No successful allocation can escape this scope with a dead backend.
bool AllocationFails(auto Operation)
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
	try { Operation(); }
	catch (const std::bad_alloc&) { return true; }
	return false;
}

void Ownership(FContext& C, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(16));
	FProxyLibrary Lib(KWorld), Other(KWorld);
	const auto Shape = Lib.AddMesh(std::array{ KFace });
	const auto Foreign = Other.AddMesh(std::array{ KFace });
	const auto Pair = Lib.AddSet(std::array{ FProxyBinding{ Shape, 1 }, FProxyBinding{ Shape, 2 } });
	const auto Second = Single(Lib, Shape);
	MAHO_TEST_REQUIRE(C, Shape.IsValid() && Pair.IsValid() && Second.IsValid() && Lib.Find(Shape));
	const auto Key = Lib.Find(Shape)->Mesh;
	MAHO_TEST_REQUIRE(C, !Lib.Release(Foreign) && !Lib.Release(Single(Other, Foreign))
		&& !Lib.Release(FProxySetHandle{}) && !Lib.Release(FProxyShapeHandle{})
		&& Lib.Release(Shape) && !Lib.Release(Shape) && Lib.Release(Pair) && !Lib.Release(Pair));
	MAHO_TEST_REQUIRE(C, Lib.Collect(R) && Lib.Find(Pair).empty() && Lib.Find(Shape)
		&& Lib.ResourceStats().PendingShapes == 1 && !Lib.ResourceStats().PendingSets);
	MAHO_TEST_REQUIRE(C, AllocationFails([&] { (void)Single(Lib, Shape); }));
	MAHO_TEST_REQUIRE(C, Lib.Release(Second) && Lib.Collect(R) && !Lib.Find(Shape) && !Lib.Release(Shape));
	MAHO_TEST_REQUIRE(C, AllocationFails([&] { (void)Lib.AddBox({}, { 1, 1, 1 }); }));
	const auto New = Lib.AddMesh(std::array{ KFace });
	const auto NewSet = Single(Lib, New);
	MAHO_TEST_REQUIRE(C, Lib.Find(New) && Lib.Find(New)->Mesh.Id != Key.Id
		&& Lib.Find(New)->Mesh.ContentRevision > Key.ContentRevision && Shape != New && Second != NewSet
		&& Lib.ResourceStats().ShapeSlots == 1 && Lib.ResourceStats().SetSlots == 2);
	MAHO_TEST_REQUIRE(C, !Lib.Find(Shape) && Lib.Find(Second).empty() && !Lib.Release(Shape)
		&& !Lib.Release(Second) && !Single(Lib, Shape).IsValid() && Lib.Find(NewSet).size() == 1);
}

void Readers(FContext& C, IECSRegistry& R, IECSRegistry& Foreign)
{
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(16));
	FProxyLibrary Lib(KWorld);
	FSceneCatalog Fast(R, Lib);
	auto Slow = std::make_unique<FSceneCatalog>(R, Lib);
	FSceneCatalog Unpublished(R, Lib);
	const auto Old = Lib.AddBox({}, { 1, 1, 1 });
	const auto New = Lib.AddBox({}, { 2, 2, 2 });
	const auto A = Single(Lib, Old), B = Single(Lib, New);
	const auto E = R.CreateEntity(FTransformComponent{}, FProxyOwner{ KWorld }, FCollisionProxy{ A });
	MAHO_TEST_REQUIRE(C, E.IsValid() && R.PublishChanges() && Fast.Publish() && Slow->Publish()
		&& Lib.Release(A) && Lib.Release(Old) && !Lib.Collect(Foreign) && !Lib.TrackBindings(Foreign));
	MAHO_TEST_REQUIRE(C, AllocationFails([&] { (void)Lib.Collect(R); }) && Lib.Find(Old));
	MAHO_TEST_REQUIRE(C, Lib.Collect(R) && Lib.ResourceStats().bRebuilt && Lib.Find(Old));

	*R.GetComponent<FCollisionProxy>(E) = { B, 0 };
	MAHO_TEST_REQUIRE(C, !Lib.Collect(R) && !Lib.TrackBindings(R) && Lib.Find(Old));
	MAHO_TEST_REQUIRE(C, R.PublishChanges() && !Fast.Publish() && Lib.TrackBindings(R)
		&& !Lib.Collect(R) && Lib.Find(Old) && !Lib.Find(A).empty() && Fast.Bounds(E) && Fast.Bounds(E)->Max.X == 1);
	R.GetComponent<FCollisionProxy>(E)->Channels = KAllChannels;
	MAHO_TEST_REQUIRE(C, R.PublishChanges() && Fast.Publish() && !Lib.Collect(R) && Lib.Find(Old)
		&& Slow->Bounds(E) && Slow->Bounds(E)->Max.X == 1 && Fast.Bounds(E) && Fast.Bounds(E)->Max.X == 2);
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(0) && !Lib.Collect(R) && !Lib.TrackBindings(R) && Lib.Find(Old));
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(16) && !Lib.Collect(R) && Fast.Publish()
		&& !Lib.Collect(R) && Lib.Find(Old) && Slow->Publish() && Lib.Collect(R) && !Lib.Find(Old));

	MAHO_TEST_REQUIRE(C, Lib.Release(B) && Lib.Release(New) && R.DestroyEntity(E) && R.PublishChanges()
		&& Fast.Publish() && !Lib.Collect(R) && Lib.Find(New));
	Slow.reset(); // Unlink a non-head reader. A never-published catalog owns nothing.
	MAHO_TEST_REQUIRE(C, Lib.Collect(R) && !Lib.Find(New) && Lib.Find(B).empty());
}

template<class T>
void Disabled(FContext& C, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(16));
	FProxyLibrary Lib(KWorld);
	const auto Shape = Lib.AddBox({}, { 1, 1, 1 });
	const auto A = Single(Lib, Shape), B = Single(Lib, Shape);
	const auto E = R.CreateEntity(T{ A, KAllChannels, false });
	MAHO_TEST_REQUIRE(C, E.IsValid() && Lib.Release(Shape) && Lib.Release(A)
		&& R.PublishChanges() && Lib.Collect(R) && Lib.Find(A).size() == 1);
	TEntityColumns<TWrite<T>> Plan(R.Query());
	MAHO_TEST_REQUIRE(C, Plan.ForEachChunk([&](FEntityChunkInfo, TWriteSpan<T> Column) { Column[0].Set = B; }));
	MAHO_TEST_REQUIRE(C, Lib.Release(B) && !Lib.Collect(R) && R.PublishChanges());
	MAHO_TEST_REQUIRE(C, AllocationFails([&] { (void)Lib.Collect(R); }) && !Lib.Find(A).empty()
		&& !Lib.Find(B).empty() && Lib.Collect(R) && Lib.Find(A).empty() && !Lib.Find(B).empty());
	MAHO_TEST_REQUIRE(C, R.DestroyEntity(E));
	const auto Reused = R.CreateEntity(T{ B });
	MAHO_TEST_REQUIRE(C, Reused != E && Reused.Index == E.Index && R.PublishChanges() && Lib.Collect(R)
		&& Lib.Find(Shape) && !Lib.ResourceStats().bRebuilt);
	MAHO_TEST_REQUIRE(C, R.RemoveComponent<T>(Reused) && R.PublishChanges() && Lib.Collect(R)
		&& Lib.Find(B).empty() && !Lib.Find(Shape));
}

void MeshVersions(FContext& C, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(8));
	FProxyLibrary Lib(KWorld);
	FSceneCatalog Catalog(R, Lib);
	std::array<FSpatialTriangle, 128> Faces;
	FProxySetHandle Previous{};
	FProxyShapeHandle Retired{};
	FEntity E;
	const auto Start = FMemory::CaptureSnapshot();
	FMemorySnapshot Middle;
	for (std::size_t I = 0; I < 128; ++I)
	{
		const auto Z = float(I % 2);
		for (std::size_t J = 0; J < Faces.size(); ++J)
		{
			const auto X = float(J) * 4;
			Faces[J] = { { X - 1, -1, Z }, { X + 1, -1, Z }, { X, 1, Z } };
		}
		const auto Mesh = Lib.AddMesh(Faces);
		const auto Set = Single(Lib, Mesh);
		if (I == 0)
		{
			E = R.CreateEntity(FProxyOwner{ KWorld }, FTransformComponent{}, FCollisionProxy{ Set }, FTriggerProxy{ Set });
		}
		else
		{
			R.GetComponent<FCollisionProxy>(E)->Set = Set;
			R.GetComponent<FTriggerProxy>(E)->Set = Set;
		}
		MAHO_TEST_REQUIRE(C, E.IsValid() && Set.IsValid() && R.PublishChanges() && Catalog.Publish()
			&& Lib.Release(Set) && Lib.Release(Mesh) && Lib.Collect(R));
		const auto Stats = Lib.ResourceStats();
		MAHO_TEST_REQUIRE(C, Stats.LiveShapes == 1 && Stats.LiveSets == 1 && Stats.ShapeSlots <= 2
			&& Stats.SetSlots <= 2 && !Lib.Find(Retired) && Lib.Find(Previous).empty());
		FSpatialRequest Request;
		Request.Query.Start = { 0, 0, -2 };
		Request.Query.End = { 0, 0, 2 };
		for (auto Type : { EProxyType::Collision, EProxyType::Trigger })
		{
			const auto Hit = Catalog.Query(Type, Request);
			const auto* Proxy = Catalog.Find(Type, Hit);
			MAHO_TEST_REQUIRE(C, Proxy && Proxy->Shape == Mesh && Hit.Fraction == (Z + 2) / 4);
		}
		Retired = Mesh;
		Previous = Set;
		if (I == 63) { Middle = FMemory::CaptureSnapshot(); }
	}
	const auto End = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(C, R.DestroyEntity(E) && R.PublishChanges() && Catalog.Publish() && Lib.Collect(R)
		&& !Lib.Find(Retired) && !Lib.ResourceStats().LiveSets && !Lib.ResourceStats().LiveShapes);
	const auto Empty = FMemory::CaptureSnapshot();
	C.Report(std::format("resources meshVersions=128 faces=128 lanes=2 liveStart={} live64={} live128={} liveEmpty={}"
		" peak={} allocs={} frees={} trackingBytes={}", Start.TotalCurrentBytes, Middle.TotalCurrentBytes,
		End.TotalCurrentBytes, Empty.TotalCurrentBytes, Empty.TotalPeakBytes, End.TotalAllocCount - Start.TotalAllocCount,
		End.TotalFreeCount - Start.TotalFreeCount, Lib.ResourceStats().TrackingBytes));
	MAHO_TEST_REQUIRE(C, End.TotalCurrentBytes == Middle.TotalCurrentBytes && Empty.TotalCurrentBytes < End.TotalCurrentBytes);
}

void Scale(FContext& C, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(0));
	FProxyLibrary Lib(KWorld);
	const auto Shape = Lib.AddBox({}, { 1, 1, 1 });
	const auto A = Single(Lib, Shape), B = Single(Lib, Shape);
	std::array<FEntity, 10> Active;
	for (std::size_t I = 0; I < 100000; ++I)
	{
		const auto E = R.CreateEntity(FAudioProxy{ A });
		MAHO_TEST_REQUIRE(C, E.IsValid());
		if (I % 10000 == 0) { Active[I / 10000] = E; }
	}
	MAHO_TEST_REQUIRE(C, R.ConfigureChanges(13) && R.PublishChanges());

	const auto Measure = [&](std::string_view Stage, std::size_t Samples, auto Prepare, auto Operation)
	{
		std::array<std::int64_t, 100> Times{};
		std::uint64_t Allocations{}, Frees{};
		const auto Start = FMemory::CaptureSnapshot();
		for (std::size_t I = 0; I < Samples; ++I)
		{
			MAHO_TEST_REQUIRE(C, Prepare(I));
			const auto Before = FMemory::CaptureSnapshot();
			const auto Begin = FClock::now();
			const bool Success = Operation();
			const auto End = FClock::now();
			const auto After = FMemory::CaptureSnapshot();
			MAHO_TEST_REQUIRE(C, Success);
			Times[I] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Begin).count();
			Allocations += After.TotalAllocCount - Before.TotalAllocCount;
			Frees += After.TotalFreeCount - Before.TotalFreeCount;
		}
		const auto End = FMemory::CaptureSnapshot();
		const auto S = Lib.ResourceStats();
		std::sort(Times.begin(), Times.begin() + Samples);
		C.Report(std::format("resources rows=100000 stage={} samples={} meanNs={:.1f} p99Ns={} maxNs={}"
			" records={} visits={} allocs={} frees={} trackingBytes={} liveStart={} liveEnd={} peak={}",
			Stage, Samples, double(std::accumulate(Times.begin(), Times.end(), std::int64_t{})) / double(Samples),
			Times[(99 * Samples + 99) / 100 - 1], Times[Samples - 1], S.Records, S.Rows, Allocations, Frees,
			S.TrackingBytes, Start.TotalCurrentBytes, End.TotalCurrentBytes, End.TotalPeakBytes));
		MAHO_TEST_REQUIRE(C, Samples == 1 || Allocations == 0);
	};
	const auto Stable = [](std::size_t) { return true; };
	const auto Collect = [&] { return Lib.Collect(R); };
	const auto Toggle = [&](std::size_t I)
	{
		for (auto E : Active) { R.GetComponent<FAudioProxy>(E)->Set = I % 2 ? A : B; }
		return R.PublishChanges();
	};
	Measure("empty", 100, Stable, Collect);
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && !Lib.ResourceStats().TrackingBytes);
	Measure("warmup", 1, Stable, [&] { return Lib.TrackBindings(R); });
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && Lib.ResourceStats().bRebuilt && Lib.ResourceStats().Rows == 100000);
	MAHO_TEST_REQUIRE(C, Toggle(0) && Lib.TrackBindings(R));
	Measure("continuous", 100, Toggle, [&] { return Lib.TrackBindings(R); });
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && Lib.ResourceStats().Rows == Active.size());

	// A dormant collector leaves its cursor behind. Two ten-row batches
	// overwrite this 13-record journal even with empty Collect calls.
	MAHO_TEST_REQUIRE(C, Toggle(0) && Collect() && !Lib.ResourceStats().Rows
		&& Toggle(1) && Collect() && !Lib.ResourceStats().Rows && Lib.Release(A));
	Measure("overwrite", 1, Stable, Collect);
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && Lib.ResourceStats().bRebuilt && Lib.ResourceStats().Rows == 100000
		&& !Lib.Find(A).empty());
	Measure("held", 100, Stable, Collect);
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && !Lib.ResourceStats().Rows && Lib.ResourceStats().PendingSets == 1);
	Measure("rebind", 100, Toggle, Collect);
	MAHO_TEST_REQUIRE(C, !C.IsAborted() && !Lib.ResourceStats().bRebuilt && Lib.ResourceStats().Rows == Active.size()
		&& Lib.ResourceStats().Records == Active.size() && !Lib.Find(A).empty());

	MAHO_TEST_REQUIRE(C, Lib.Release(B) && Lib.Release(Shape));
	R.Clear();
	MAHO_TEST_REQUIRE(C, R.PublishChanges() && Collect() && !Lib.Find(Shape) && Lib.ResourceStats().FreedSets == 2);
}

void Check(FContext& C)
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
	MAHO_TEST_REQUIRE(C, Fixture.Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Pool = Fixture.Runtime.GetWorkerPool();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service && Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	auto* R = Service->CreateRegistry("Resources");
	auto* Foreign = Service->CreateRegistry("Foreign");
	MAHO_TEST_REQUIRE(C, R && Foreign);
	Ownership(C, *R);
	if (!C.IsAborted()) { Readers(C, *R, *Foreign); }
	if (!C.IsAborted()) { Disabled<FCollisionProxy>(C, *R); }
	if (!C.IsAborted()) { Disabled<FTriggerProxy>(C, *R); }
	if (!C.IsAborted()) { Disabled<FRenderProxy>(C, *R); }
	if (!C.IsAborted()) { Disabled<FNavigationProxy>(C, *R); }
	if (!C.IsAborted()) { Disabled<FAudioProxy>(C, *R); }
	if (!C.IsAborted()) { MeshVersions(C, *R); }
	if (!C.IsAborted()) { Scale(C, *R); }
	MAHO_TEST_REQUIRE(C, Service->DestroyRegistry(Foreign) && Service->DestroyRegistry(R));
}
} // namespace

MAHO_TEST_CASE("World.ProxyResources", Check)
