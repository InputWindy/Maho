/// @file
/// @brief Lowest available chunk, row movement and generational lifetime across churn.
/// Timings are measurements only. Selection order and column contents are the contract.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;

struct FRow
{
	std::uint32_t Id;
	std::uint32_t Payload[8]{};
};

struct FMoved {};
struct FSingleRow
{
	std::byte Data[KChunkBytes / 2]{};
};

double ElapsedMs(FClock::time_point Start)
{
	return std::chrono::duration<double, std::milli>(FClock::now() - Start).count();
}

// Always collect fresh views after structural changes. Each value identifies the expected handle.
void CheckRows(Test::FCaseContext& Context, IECSRegistry& Registry, const std::vector<FEntity>& Handles)
{
	std::vector<FEntityChunkView> Chunks;
	Registry.Query().WithAll<FRow>().CollectChunks(Chunks);
	std::size_t Row = 0;
	for (const auto& Chunk : Chunks)
	{
		const auto Values = Chunk.ReadColumn<FRow>();
		for (std::size_t I = 0; I < Chunk.Count(); ++I, ++Row)
		{
			MAHO_TEST_REQUIRE(Context, Row < Handles.size() && Chunk.Entities[I] == Handles[Row]);
			MAHO_TEST_REQUIRE(Context, Values[I].Id == Row && Registry.IsAlive(Handles[Row]));
		}
	}
	MAHO_TEST_CHECK(Context, Row == Handles.size());
}

void CheckScale(Test::FCaseContext& Context, IECSRegistry& Registry, std::uint32_t Count)
{
	std::vector<FEntity> Handles(Count);
	const auto Before = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Handles[I] = Registry.CreateEntity(FRow{ I });
		MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
	}
	const double CreateMs = ElapsedMs(Start);
	const auto Built = FMemory::CaptureSnapshot();
	const auto ChunkCount = Registry.GetChunkCount();
	CheckRows(Context, Registry, Handles);
	MAHO_TEST_REQUIRE(Context, ChunkCount > 1);

	// Prewarm free entity slots and query storage before measuring steady state.
	for (int Pass = 0; Pass < 2; ++Pass)
	{
		const auto Filled = FMemory::CaptureSnapshot();
		const auto RemoveStart = FClock::now();
		for (auto It = Handles.rbegin(); It != Handles.rend(); ++It)
		{
			MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(*It));
		}
		const auto RemoveMs = ElapsedMs(RemoveStart);
		const auto Empty = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Registry.GetEntityCount() == 0 && Registry.GetChunkCount() == ChunkCount);
		const auto RefillStart = FClock::now();
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			Handles[I] = Registry.CreateEntity(FRow{ I });
			MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
		}
		const auto RefillMs = ElapsedMs(RefillStart);
		const auto Refilled = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == ChunkCount);
		CheckRows(Context, Registry, Handles);
		if (Pass == 1)
		{
#if defined(MAHO_BUILD_RELEASE)
			// No payload churn or growth remains in this single-threaded, prewarmed phase.
			MAHO_TEST_CHECK(Context, Empty.TotalAllocCount == Filled.TotalAllocCount);
			MAHO_TEST_CHECK(Context, Refilled.TotalAllocCount == Empty.TotalAllocCount);
#endif
			Context.Report(std::format("chunkReuse rows={} chunks={} createMs={:.4f} removeMs={:.4f} refillMs={:.4f}"
				" createBytes={} createAllocs={} removeAllocs={} refillAllocs={}", Count, ChunkCount,
				CreateMs, RemoveMs, RefillMs, Built.TotalCurrentBytes - Before.TotalCurrentBytes,
				Built.TotalAllocCount - Before.TotalAllocCount, Empty.TotalAllocCount - Filled.TotalAllocCount,
				Refilled.TotalAllocCount - Empty.TotalAllocCount));
		}
	}

	// Make holes in ascending order in two full chunks. A LIFO free list reverses the
	// insertion order. Removing a non-tail also checks the moved entity's row index.
	std::size_t Capacity = 0;
	{
		std::vector<FEntityChunkView> Chunks;
		Registry.Query().WithAll<FRow>().CollectChunks(Chunks);
		MAHO_TEST_REQUIRE(Context, Chunks.size() > 2 && Chunks[0].Count() == Chunks[1].Count());
		Capacity = Chunks[0].Count();
	}
	const FEntity First = Handles[0], Second = Handles[Capacity];
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(First) && Registry.DestroyEntity(Second));
	const auto A = Registry.CreateEntity(FRow{ 0 });
	const auto B = Registry.CreateEntity(FRow{ static_cast<std::uint32_t>(Capacity) });
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && !Registry.IsAlive(First) && !Registry.IsAlive(Second));
	{
		std::vector<FEntityChunkView> Chunks;
		Registry.Query().WithAll<FRow>().CollectChunks(Chunks);
		MAHO_TEST_REQUIRE(Context, Chunks.size() == ChunkCount && Chunks[0].Count() == Capacity
			&& Chunks[1].Count() == Capacity);
		MAHO_TEST_CHECK(Context, Chunks[0].Entities[Capacity - 1] == A && Chunks[1].Entities[Capacity - 1] == B);
	}
	Handles[0] = A;
	Handles[Capacity] = B;
	// Migrate from a mix of full and partial chunks, then refill the vacated archetype.
	for (const auto Entity : Handles)
	{
		MAHO_TEST_REQUIRE(Context, Registry.AddTag<FMoved>(Entity));
	}
	CheckRows(Context, Registry, Handles);
	const auto Both = Registry.GetChunkCount();
	for (const auto Entity : Handles)
	{
		MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FMoved>(Entity));
	}
	MAHO_TEST_CHECK(Context, Registry.GetChunkCount() == Both);
	CheckRows(Context, Registry, Handles);
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, !Registry.IsAlive(A) && Registry.GetChunkCount() == 0);
	const auto Reused = Registry.CreateEntity(FRow{ 0 });
	MAHO_TEST_CHECK(Context, Registry.IsAlive(Reused) && Registry.GetChunkCount() == 1);
}

template<std::size_t I>
struct TTag {};

void CheckSignatures(Test::FCaseContext& Context, IECSRegistry& Registry)
{
	const auto Empty = Registry.CreateEntity();
	const auto OtherEmpty = Registry.CreateEntity();
	MAHO_TEST_REQUIRE(Context, Empty.IsValid() && OtherEmpty.IsValid() && Registry.GetArchetypeCount() == 1);

	// Caller storage, order and duplicate count are not part of the signature.
	std::array Types{ MakeComponentDesc<FRow>(), MakeComponentDesc<FMoved>() };
	const auto First = Registry.CreateEntityRaw(Types, {});
	Types.fill(MakeComponentDesc<FSingleRow>());
	MAHO_TEST_REQUIRE(Context, First.IsValid() && Registry.HasComponent<FRow>(First));
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Types, {}).IsValid());
	const auto Second = Registry.CreateEntity(FMoved{}, FRow{ 1 }, FRow{ 2 });
	MAHO_TEST_REQUIRE(Context, Second.IsValid() && Registry.GetArchetypeCount() == 3);
	MAHO_TEST_REQUIRE(Context, Registry.HasComponent<FRow>(Second) && Registry.GetComponent<FRow>(Second)->Id == 2);
	MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FMoved>(Second) && Registry.AddTag<FMoved>(Second));
	MAHO_TEST_REQUIRE(Context, Registry.GetArchetypeCount() == 4 && Registry.HasComponent<FRow>(Second));
	MAHO_TEST_CHECK(Context, Registry.GetComponent<FRow>(Second)->Id == 2);

	auto Tags = []<std::size_t... I>(std::index_sequence<I...>)
	{
		return std::array{ MakeComponentDesc<TTag<I>>()... };
	}(std::make_index_sequence<KMaxArchetypeComponents + 1>{});
	MAHO_TEST_CHECK(Context, !Registry.CreateEntityRaw(Tags, {}).IsValid());
	MAHO_TEST_CHECK(Context, Registry.GetArchetypeCount() == 4);
	Tags.back() = Tags.front();
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Tags, {}).IsValid());
	std::reverse(Tags.begin(), Tags.end());
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Tags, {}).IsValid());
	MAHO_TEST_CHECK(Context, Registry.GetArchetypeCount() == 5);
	Registry.Clear();
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Tags, {}).IsValid());
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntity().IsValid());
	MAHO_TEST_CHECK(Context, Registry.GetArchetypeCount() == 5);
}

void CheckChunkReuse(Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service != nullptr);
	auto* Signatures = Service->CreateRegistry("Signatures");
	MAHO_TEST_REQUIRE(Context, Signatures != nullptr);
	CheckSignatures(Context, *Signatures);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Signatures));
	for (std::uint32_t Count : { 1000u, 10000u, 100000u })
	{
		auto* Registry = Service->CreateRegistry("ChunkReuse");
		MAHO_TEST_REQUIRE(Context, Registry != nullptr);
		CheckScale(Context, *Registry, Count);
		MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
		if (Context.IsAborted())
		{
			return;
		}
	}

	auto* Registry = Service->CreateRegistry("SingleRow");
	MAHO_TEST_REQUIRE(Context, Registry != nullptr);
	const auto A = Registry->CreateEntity(FSingleRow{});
	const auto B = Registry->CreateEntity(FSingleRow{});
	MAHO_TEST_REQUIRE(Context, Registry->GetChunkCount() == 2);
	MAHO_TEST_REQUIRE(Context, Registry->DestroyEntity(A) && Registry->DestroyEntity(B));
	const auto C = Registry->CreateEntity(FSingleRow{});
	const auto D = Registry->CreateEntity(FSingleRow{});
	std::vector<FEntityChunkView> Chunks;
	Registry->Query().WithAll<FSingleRow>().CollectChunks(Chunks);
	MAHO_TEST_REQUIRE(Context, Chunks.size() == 2 && Registry->GetChunkCount() == 2);
	MAHO_TEST_CHECK(Context, Chunks[0].Entities[0] == C && Chunks[1].Entities[0] == D);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.ChunkReuse", CheckChunkReuse)
