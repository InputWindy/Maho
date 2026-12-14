/// @file Public query semantics across warmed structural keys, changing filters and sparse chunk occupancy.
#include "TestFramework.h"

#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
struct FA { std::uint32_t Value; };
struct FB { std::uint32_t Value; };
struct FLeft {};
struct FRight {};
struct FSkip {};
struct FMissing { int Value; };

template <typename T>
bool Aligned(TReadSpan<T> Values)
{
	constexpr auto Alignment = (std::max)(std::size_t{ 16 }, alignof(T));
	return !Values.empty() && reinterpret_cast<std::uintptr_t>(Values.data()) % Alignment == 0;
}

void CheckMatching(FContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(1);
	const auto A = TypeToken<FA>();
	const auto B = TypeToken<FB>();
	const auto Missing = TypeToken<FMissing>();
	std::array All{ A, A };
	std::array None{ TypeToken<FSkip>() };
	std::array Any{ TypeToken<FRight>(), TypeToken<FLeft>() };
	FEntityQueryDesc Desc{ All, None, Any, {}, {} };
	std::vector<FEntityChunkView> Views;
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.empty());

	// Only column starts carry padding. Zero-byte tags have no payload.
	constexpr std::size_t Capacity = 1006;
	constexpr std::size_t SingleCapacity = 1342;
	std::array<FEntity, 2 * Capacity + 3> Rows;
	for (std::uint32_t I = 0; I < Rows.size(); ++I)
	{
		Rows[I] = Registry.CreateEntity(FA{ I }, FB{ I + 1 }, FLeft{});
		MAHO_TEST_REQUIRE(Context, Rows[I].IsValid());
	}
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == 3 && Views[0].Count() == Capacity
		&& Views[1].Count() == Capacity && Views[2].Count() == 3);
	std::size_t Row = 0;
	for (const auto& View : Views)
	{
		const auto First = View.ReadColumn<FA>();
		const auto Second = View.ReadColumn<FB>();
		MAHO_TEST_REQUIRE(Context, Aligned(First) && Aligned(Second)
			&& First.size() == View.Count() && Second.size() == View.Count() && View.ReadColumn<FMissing>().empty());
		for (std::size_t I = 0; I < View.Count(); ++I, ++Row)
		{
			MAHO_TEST_REQUIRE(Context, View.Entities[I] == Rows[Row]
				&& First[I].Value == Row && Second[I].Value == Row + 1);
		}
	}

	// Reuse the same structural key in a different order. Only two new
	// archetypes qualify, one of them with two chunks missing B.
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntity(FA{}, FB{}, FSkip{}, FLeft{}).IsValid());
	const auto Right = Registry.CreateEntity(FA{}, FB{}, FRight{});
	MAHO_TEST_REQUIRE(Context, Right.IsValid() && Registry.CreateEntity(FA{}, FB{}).IsValid());
	MAHO_TEST_REQUIRE(Context, Registry.CreateEntity(FB{}, FRight{}).IsValid());
	for (std::size_t I = 0; I < SingleCapacity + 1; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Registry.CreateEntity(FA{}, FRight{}).IsValid());
	}
	std::reverse(Any.begin(), Any.end());
	Desc.WithAll = Desc.WithAll.first(1);
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == 6 && Views[0].Entities[0] == Rows[0]
		&& Views[1].Entities[0] == Rows[Capacity] && Views[2].Entities[0] == Rows[2 * Capacity]
		&& Views[3].Entities[0] == Right && Views[4].Count() == SingleCapacity && Views[5].Count() == 1
		&& Views[4].ReadColumn<FB>().empty() && Views[5].ReadColumn<FB>().empty());

	Registry.BeginFrame(2);
	// Different rows in one chunk satisfy the conjunction. Across two
	// chunks the two writes must never satisfy it.
	MAHO_TEST_REQUIRE(Context, Registry.GetComponent<FA>(Rows[0]) && Registry.GetComponent<FB>(Rows[1])
		&& Registry.GetComponent<FA>(Rows[Capacity]) && Registry.GetComponent<FB>(Rows[2 * Capacity])
		&& Registry.GetComponent<FA>(Right) && Registry.GetComponent<FB>(Right));
	std::array Filters{ FChangeFilterDesc{ A, 1 }, FChangeFilterDesc{ B, 1 } };
	Desc.ChangedFilters = Filters;
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == 2 && Views[0].Count() == Capacity
		&& Views[0].Entities[0] == Rows[0] && Views[1].Entities[0] == Right);

	Registry.BeginFrame(3);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(512));
	auto Cursor = Registry.ReadChanges({}).Upper;
	// The raw descriptor has no length limit. Every repeated threshold is
	// significant. A rejected chunk cannot be stamped by this same query.
	std::array<FChangeFilterDesc, KMaxArchetypeComponents + 2> Many;
	Many.fill({ A, 0 });
	Many.back() = { A, 2 };
	std::array<const void*, KMaxArchetypeComponents + 3> Writes;
	Writes.fill(A);
	Writes.front() = B;
	Writes[1] = Missing;
	Writes.back() = B;
	Desc.ChangedFilters = Many;
	Desc.WriteTypes = Writes;
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.empty() && Registry.ReadChanges(Cursor).Status == EChangeStatusType::Ready);
	Many.back() = { Missing, 0 };
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.empty() && Registry.Query().WithChanged<FA>(2).Count() == 0);

	// Use the same structural cache entry for a different write order and
	// verify every journal record, including across the ring boundary.
	for (int Pass = 0; Pass < 3; ++Pass)
	{
		std::swap(Writes[0], Writes[2]);
		Many.back() = { A, 0 };
		Registry.QueryChunksRaw(Desc, Views);
		MAHO_TEST_REQUIRE(Context, Views.size() == 6 && Registry.PublishChanges());
		const auto Log = Registry.ReadChanges(Cursor);
		MAHO_TEST_REQUIRE(Context, Log.Status == EChangeStatusType::Ready);
		const auto Count = Log.First.size() + Log.Second.size();
		std::size_t Index = 0;
		for (const auto& View : Views)
		{
			FChangeLocation Location{};
			MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(View.Entities[0], Location));
			for (const auto Type : Writes)
			{
				if (Type == Missing || (Type == B && View.ReadColumn<FB>().empty()))
				{
					continue;
				}
				MAHO_TEST_REQUIRE(Context, Index < Count);
				const auto& Record = Index < Log.First.size() ? Log.First[Index] : Log.Second[Index - Log.First.size()];
				MAHO_TEST_REQUIRE(Context, Record.Type == EEntityChangeType::ColumnIntent && Record.Component == Type
					&& Record.After.ArchetypeId == Location.ArchetypeId && Record.After.ChunkIndex == Location.ChunkIndex
					&& Record.bStartsBatch == (Index == 0));
				++Index;
			}
		}
		MAHO_TEST_REQUIRE(Context, Index == Count && Registry.Query().WithChanged<FA>(2).Count() == Rows.size() + SingleCapacity + 2
			&& Registry.Query().WithChanged<FB>(2).Count() == Rows.size() + 1);
		Cursor = Log.Upper;
	}
}

// Two rows fit. Different alignment requirements exercise actual column starts.
struct alignas(64) FWide
{
	std::uint32_t Value;
	std::byte Payload[6000]{};
};
struct alignas(32) FMirror { std::uint32_t Value; };
using FPair = std::array<FEntity, 2>;
using FGrid = std::array<FPair, 130>;

bool MatchesGrid(IECSRegistry& Registry, const FGrid& Grid)
{
	std::vector<FEntityChunkView> Views;
	Registry.Query().WithAll<FWide, FMirror>().WithNone<FSkip>().CollectChunks(Views);
	std::size_t Next = 0;
	for (std::size_t I = 0; I < Grid.size(); ++I)
	{
		if (!Grid[I][0].IsValid())
		{
			continue;
		}
		if (Next >= Views.size())
		{
			return false;
		}
		const auto& View = Views[Next++];
		const auto Values = View.ReadColumn<FWide>();
		const auto Mirror = View.ReadColumn<FMirror>();
		if (View.Count() != (Grid[I][1].IsValid() ? 2u : 1u) || !Aligned(Values) || !Aligned(Mirror)
			|| Values.size() != View.Count() || Mirror.size() != View.Count())
		{
			return false;
		}
		for (std::size_t Row = 0; Row < View.Count(); ++Row)
		{
			const auto Entity = View.Entities[Row];
			FChangeLocation Location{};
			if (Entity != Grid[I][Row] || !Registry.LocateEntity(Entity, Location)
				|| Location.ChunkIndex != I || Location.RowIndex != Row || Location.ArchetypeId != View.ArchetypeId
				|| Values[Row].Value != I || Mirror[Row].Value != I)
			{
				return false;
			}
		}
	}
	return Next == Views.size();
}

void CheckSparseWrites(FContext& Context, IECSRegistry& Registry, const FGrid& Grid)
{
	Registry.BeginFrame(2);
	constexpr std::array Changed{ 0u, 63u, 128u };
	for (const auto Index : Changed)
	{
		MAHO_TEST_REQUIRE(Context, Registry.GetComponent<FMirror>(Grid[Index][0]));
	}
	Registry.BeginFrame(3);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Changed.size()));
	const auto Cursor = Registry.ReadChanges({}).Upper;
	std::array Filters{ FChangeFilterDesc{ TypeToken<FMirror>(), 1 } };
	std::array Writes{ TypeToken<FWide>() };
	std::vector<FEntityChunkView> Views;
	Registry.QueryChunksRaw({ {}, {}, {}, Filters, Writes }, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == Changed.size() && Registry.PublishChanges());
	const auto Log = Registry.ReadChanges(Cursor);
	MAHO_TEST_REQUIRE(Context, Log.Status == EChangeStatusType::Ready && Log.First.size() == Changed.size()
		&& Log.Second.empty());
	for (std::size_t I = 0; I < Changed.size(); ++I)
	{
		const auto& Entry = Log.First[I];
		MAHO_TEST_REQUIRE(Context, Entry.Type == EEntityChangeType::ColumnIntent && Entry.Component == Writes[0]
			&& Entry.After.ArchetypeId == Views[I].ArchetypeId && Entry.After.ChunkIndex == Changed[I]
			&& Views[I].Count() == 1 && Views[I].Entities[0] == Grid[Changed[I]][0]);
	}
	Registry.Query().WithChanged<FWide>(2).CollectChunks(Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == Changed.size() && Registry.Query().WithChanged<FMirror>(2).Count() == 0);
	for (std::size_t I = 0; I < Changed.size(); ++I)
	{
		MAHO_TEST_REQUIRE(Context, Views[I].Entities[0] == Grid[Changed[I]][0]);
	}
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
}

void CheckOccupancy(FContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(1);
	FGrid Grid{};
	const auto Make = [&](std::uint32_t I) { return Registry.CreateEntity(FWide{ I }, FMirror{ I }); };
	for (std::uint32_t I = 0; I < Grid.size(); ++I)
	{
		Grid[I] = { Make(I), Make(I) };
		MAHO_TEST_REQUIRE(Context, Grid[I][0].IsValid() && Grid[I][1].IsValid());
	}
	MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == Grid.size() && MatchesGrid(Registry, Grid));

	// Empty the middle word, then the sides. Remove the first row of
	// each chunk before its tail to exercise the partial state as well.
	for (std::size_t I = 0; I < Grid.size(); ++I)
	{
		MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Grid[I][0]));
		Grid[I] = { Grid[I][1], {} };
	}
	MAHO_TEST_REQUIRE(Context, MatchesGrid(Registry, Grid));
	for (std::size_t I = 64; I < 128; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Grid[I][0]));
		Grid[I] = {};
	}
	MAHO_TEST_REQUIRE(Context, MatchesGrid(Registry, Grid));
	CheckSparseWrites(Context, Registry, Grid);
	if (Context.IsAborted())
	{
		return;
	}
	const auto Migrating = Grid[128][0];
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FSkip>(Migrating));
	Grid[128] = {};
	MAHO_TEST_REQUIRE(Context, MatchesGrid(Registry, Grid) && Registry.Query().WithAll<FSkip>().Count() == 1);
	MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FSkip>(Migrating));
	FChangeLocation Destination{};
	MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Migrating, Destination)
		&& Destination.ChunkIndex == 0 && Destination.RowIndex == 1);
	const auto* Moved = Registry.GetComponent<FWide>(Migrating);
	MAHO_TEST_REQUIRE(Context, Moved && Moved->Value == 128 && Registry.DestroyEntity(Migrating));
	for (auto& Pair : Grid)
	{
		if (Pair[0].IsValid())
		{
			MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Pair[0]));
			Pair = {};
		}
	}
	MAHO_TEST_REQUIRE(Context, Registry.GetEntityCount() == 0 && MatchesGrid(Registry, Grid));
	const auto Retained = Registry.GetChunkCount();
	for (std::uint32_t I = 0; I < Grid.size(); ++I)
	{
		Grid[I] = { Make(I), Make(I) };
		MAHO_TEST_REQUIRE(Context, Grid[I][0].IsValid() && Grid[I][1].IsValid());
		if (I == 64 || I == 128)
		{
			MAHO_TEST_REQUIRE(Context, MatchesGrid(Registry, Grid));
		}
	}
	MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == Retained && MatchesGrid(Registry, Grid));
	Registry.Clear();
	Grid = {};
	MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == 0 && MatchesGrid(Registry, Grid));
	Grid[0][0] = Make(0);
	MAHO_TEST_REQUIRE(Context, Grid[0][0].IsValid() && MatchesGrid(Registry, Grid));
}

void CheckStorage(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	for (const auto Run : { CheckMatching, CheckOccupancy })
	{
		auto* Registry = Service->CreateRegistry("QueryStorage");
		MAHO_TEST_REQUIRE(Context, Registry);
		Run(Context, *Registry);
		MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
		if (Context.IsAborted())
		{
			return;
		}
	}
}
} // namespace

MAHO_TEST_CASE("World.QueryStorage", CheckStorage)
