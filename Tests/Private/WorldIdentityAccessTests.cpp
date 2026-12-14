/// @file
/// @brief Generation saturation and typed access to real ECS columns, including scheduled writes.
#include "TestFramework.h"

#include "../../Plugins/World/ECS/Private/EntityGeneration.h"
#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;

struct FProbeValue { std::uint32_t Value; };
struct FProbeDelta { std::uint32_t Delta; };
struct FProbeTag {};

template <typename T> concept CMutableColumn = requires(const T& C) { C.template WriteColumn<FProbeValue>(); };
template <typename T> concept CReadableColumn = requires(const T& C) { C.template ReadColumn<FProbeValue>(); };
template <typename T> concept CRawResolver = requires(const T& C) { C.GetColumnDataFn; };
template <typename T> concept CRawHandle = requires(const T& C) { C.ChunkHandle; };
static_assert(sizeof(FEntity) == 8);
static_assert(CReadableColumn<FEntityChunkView> && !CMutableColumn<FEntityChunkView>);
static_assert(!CRawResolver<FEntityChunkView> && !CRawHandle<FEntityChunkView>);
static_assert(!CReadableColumn<FEntityChunkInfo> && !CMutableColumn<FEntityChunkInfo>);
static_assert(!Detail::CChunkAccesses<TRead<FProbeTag>>);
static_assert(!Detail::CChunkAccesses<TRead<FProbeValue>, TWrite<FProbeValue>>);
static_assert(!Detail::CChunkAccesses<TWrite<FProbeValue>, TWrite<FProbeValue>>);
static_assert(std::is_same_v<decltype(std::declval<TReadSpan<FProbeValue>>()[0]), const FProbeValue&>);

void CheckGenerationBoundary(Test::FCaseContext& Context)
{
	// Use the same issuer as ECS without poisoning the live process or exposing a reset hook.
	constexpr std::uint32_t Last = (std::numeric_limits<std::uint32_t>::max)();
	Detail::FEntityGenerationSource Single(Last - 2);
	MAHO_TEST_CHECK(Context, Single.TryAcquire() == Last - 1);
	MAHO_TEST_CHECK(Context, Single.TryAcquire() == Last);
	MAHO_TEST_CHECK(Context, Single.TryAcquire() == 0 && Single.TryAcquire() == 0);

	Detail::FEntityGenerationSource Shared(Last - 64);
	std::array<std::uint32_t, 128> Results{};
	std::array<std::thread, 4> Workers;
	for (std::size_t I = 0; I < Workers.size(); ++I)
	{
		Workers[I] = std::thread([&, I]
		{
			for (std::size_t J = I; J < Results.size(); J += Workers.size())
			{
				Results[J] = Shared.TryAcquire();
			}
		});
	}
	for (auto& Worker : Workers)
	{
		Worker.join();
	}
	std::sort(Results.begin(), Results.end());
	for (std::uint32_t I = 0; I < 64; ++I)
	{
		MAHO_TEST_CHECK(Context, Results[I] == 0 && Results[I + 64] == Last - 63 + I);
	}
	MAHO_TEST_CHECK(Context, Shared.TryAcquire() == 0);
}

template <CComponent T>
std::size_t Changed(IECSRegistry& Registry, std::uint64_t Since)
{
	return Registry.Query().WithAll<T>().WithChanged<T>(Since).Count();
}

void CheckAccess(Test::FCaseContext& Context, IECSRegistry& Registry, FTaskSystem& Tasks)
{
	constexpr std::uint32_t N = 3000;
	Registry.BeginFrame(1);
	for (std::uint32_t I = 0; I < N; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Registry.CreateEntity(FProbeValue{ I }, FProbeDelta{ 3 }, FProbeTag{}).IsValid());
	}
	Registry.BeginFrame(2);
	std::vector<FEntityChunkView> Views;
	Registry.Query().WithAll<FProbeValue>().CollectChunks(Views);
	MAHO_TEST_REQUIRE(Context, Views.size() > 1 && Views.front().Count() > 1);
	const auto First = Views.front().Entities[0];
	const auto FirstCount = Views.front().Count();
	MAHO_TEST_CHECK(Context, Views.front().ReadColumn<FProbeValue>()[0].Value == 0);
	MAHO_TEST_CHECK(Context, Registry.GetComponentRaw(First, TypeToken<FProbeValue>(), false) == nullptr);
	MAHO_TEST_CHECK(Context, Registry.GetComponentConstRaw(First, TypeToken<FProbeValue>()) != nullptr);
	MAHO_TEST_CHECK(Context, Registry.GetComponentRaw(First, TypeToken<FProbeTag>(), true) == nullptr);
	Views.clear();
	std::size_t ReadRows = 0;
	Registry.Query().ForEachChunk<TRead<FProbeValue>>(
		[&](FEntityChunkInfo Info, TReadSpan<FProbeValue> Values)
		{
			MAHO_TEST_REQUIRE(Context, Values.size() == Info.Count());
			ReadRows += Info.Count();
		});
	MAHO_TEST_CHECK(Context, ReadRows == N && Changed<FProbeValue>(Registry, 1) == 0
		&& Changed<FProbeTag>(Registry, 1) == 0);

	auto* Mutable = static_cast<FProbeValue*>(Registry.GetComponentRaw(First, TypeToken<FProbeValue>(), true));
	MAHO_TEST_REQUIRE(Context, Mutable != nullptr);
	Mutable->Value = 100;
	MAHO_TEST_CHECK(Context, Changed<FProbeValue>(Registry, 1) == FirstCount);
	Registry.BeginFrame(3);
	Registry.Query().ForEachChunk<TRead<FProbeDelta>, TWrite<FProbeValue>>(
		[](FEntityChunkInfo Info, TReadSpan<FProbeDelta> Delta, TWriteSpan<FProbeValue> Values)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				Values[I].Value += Delta[I].Delta;
			}
		});
	MAHO_TEST_CHECK(Context, Changed<FProbeValue>(Registry, 2) == N && Changed<FProbeDelta>(Registry, 1) == 0);

	Registry.BeginFrame(4);
	(void)Tasks.Advance(1);
	std::atomic<std::size_t> Visited{};
	const auto Read = Registry.Query().ScheduleChunk<TRead<FProbeValue>>(Tasks, "ECS.Read",
		[&](FEntityChunkInfo, TReadSpan<FProbeValue> Values)
		{
			Visited.fetch_add(Values.size(), std::memory_order_relaxed);
		});
	Tasks.Wait();
	MAHO_TEST_CHECK(Context, Read.IsValid() && Visited == N && Changed<FProbeValue>(Registry, 3) == 0);
	// Cross-terminal write dependency: the multiply must see the earlier add, for every chunk.
	const auto Add = Registry.Query().ScheduleParallel(Tasks, "ECS.Add",
		[](FProbeValue& Value, const FProbeDelta& Delta) { Value.Value += Delta.Delta; });
	const auto Multiply = Registry.Query().ScheduleChunk<TWrite<FProbeValue>>(Tasks, "ECS.Multiply",
		[](FEntityChunkInfo, TWriteSpan<FProbeValue> Values)
		{
			for (auto& Value : Values)
			{
				Value.Value *= 2;
			}
		});
	Tasks.Wait();
	MAHO_TEST_CHECK(Context, Add.IsValid() && Multiply.IsValid());
	MAHO_TEST_CHECK(Context, Changed<FProbeValue>(Registry, 3) == N && Changed<FProbeDelta>(Registry, 1) == 0);
	Registry.BeginFrame(5);
	std::uint32_t Row = 0;
	Registry.Query().ForEach([&](FEntity E, const FProbeValue& Value)
	{
		MAHO_TEST_CHECK(Context, Value.Value == ((E == First ? 100u : Row) + 6u) * 2u);
		++Row;
	});
	MAHO_TEST_CHECK(Context, Row == N && Changed<FProbeValue>(Registry, 4) == 0);

	const auto Empty = Registry.Query().WithNone<FProbeTag>().ScheduleChunk<TWrite<FProbeValue>>(
		Tasks, "ECS.Empty", [](FEntityChunkInfo, TWriteSpan<FProbeValue>) {});
	Tasks.Wait();
	MAHO_TEST_CHECK(Context, !Empty.IsValid() && Changed<FProbeValue>(Registry, 4) == 0);
	// A declared write conservatively stamps even when the callback leaves all values intact.
	const auto Intent = Registry.Query().ScheduleChunk<TWrite<FProbeValue>>(
		Tasks, "ECS.Intent", [](FEntityChunkInfo, TWriteSpan<FProbeValue>) {});
	Tasks.Wait();
	MAHO_TEST_CHECK(Context, Intent.IsValid() && Changed<FProbeValue>(Registry, 4) == N);
	MAHO_TEST_CHECK(Context, Changed<FProbeDelta>(Registry, 1) == 0);
}

void CheckIdentityAccess(Test::FCaseContext& Context)
{
	CheckGenerationBoundary(Context);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service && Runtime.GetTaskSystem());
	auto* A = Service->CreateRegistry("A");
	auto* B = Service->CreateRegistry("B");
	MAHO_TEST_REQUIRE(Context, A && B);
	const auto Old = A->CreateEntity();
	const auto Other = B->CreateEntity();
	MAHO_TEST_REQUIRE(Context, Old.IsValid() && Other.IsValid() && Old.Index == Other.Index && Old != Other);
	MAHO_TEST_CHECK(Context, !A->IsAlive(Other) && !B->IsAlive(Old));
	MAHO_TEST_REQUIRE(Context, A->DestroyEntity(Old));
	const auto Reused = A->CreateEntity();
	MAHO_TEST_CHECK(Context, Reused.IsValid() && Reused.Index == Old.Index && Reused != Other && !A->IsAlive(Old));
	A->Clear();
	CheckAccess(Context, *A, *Runtime.GetTaskSystem());
	MAHO_TEST_CHECK(Context, !A->IsAlive(Old) && !A->IsAlive(Reused) && B->IsAlive(Other));
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(A) && Service->DestroyRegistry(B));
}
} // namespace

MAHO_TEST_CASE("World.IdentityAccess", CheckIdentityAccess)
