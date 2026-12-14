/// @file Stable logical ordering, generational ownership and complete alias removal.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/WorldObjects.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <latch>
#include <limits>
#include <map>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FRows = std::map<FEntityGuid, FLogicalObject>;

void CheckOwnership(FContext& Context, IGameWorld& World)
{
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	auto* A = Service->CreateRegistry("DirectoryA");
	auto* B = Service->CreateRegistry("DirectoryB");
	MAHO_TEST_REQUIRE(Context, A && B && World.SetActiveRegistry(A));
	FWorldObjects Objects;
	const auto One = World.CreateEntity();
	const auto Aux = World.CreateEntity();
	const auto Spare = World.CreateEntity();
	const auto Id = FEntityGuid::FromName("one");
	const auto OtherId = FEntityGuid::FromName("two");
	const auto Extra = FEntityGuid::FromName("aux");
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, Id, "one", { One, Aux }));
	MAHO_TEST_CHECK(Context, !Objects.Add(World, OtherId, "two", { Spare, Spare }));
	MAHO_TEST_CHECK(Context, !Objects.Add(World, OtherId, "two", { Spare, Aux }));
	MAHO_TEST_CHECK(Context, !Objects.Add(World, OtherId, "two", { Spare, FEntity{} }));
	MAHO_TEST_CHECK(Context, !Objects.Find(Spare) && !Objects.Find(OtherId) && !Objects.Find("two"));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(Id, Aux) && !Objects.ResolveRoot(OtherId, One));
	MAHO_TEST_CHECK(Context, Objects.ResolveRoot(Id, One) == Objects.Find(Aux));
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(One, Id));
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(One, Extra));
	FEntityGuid Latest;
	MAHO_TEST_REQUIRE(Context, World.FindGuidByEntity(One, Latest) && Latest == Extra);
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(One, Id));
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(One, Id));
	MAHO_TEST_REQUIRE(Context, World.FindGuidByEntity(One, Latest) && Latest == Id);

	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(B));
	const auto Two = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, One.Index == Two.Index && One.Generation != Two.Generation);
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, OtherId, "two", { Two }));
	MAHO_TEST_CHECK(Context, !World.RegisterEntityGuid(Two, Extra));
	MAHO_TEST_CHECK(Context, Objects.Find(One) == Objects.Find(Id) && Objects.Find(Two) == Objects.Find(OtherId));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(Id, Two));
	MAHO_TEST_REQUIRE(Context, Objects.Ordered().size() == 2);
	MAHO_TEST_CHECK(Context, Objects.Ordered().begin()->first == (std::min)(Id, OtherId));

	// A copied directory must only borrow from its own ordered map.
	FWorldObjects Copy(Objects);
	FWorldObjects Assigned;
	Assigned = Copy;
	Copy.Clear();
	FWorldObjects Moved(std::move(Assigned));
	MAHO_TEST_CHECK(Context, Moved.Find(One) && Moved.Find(One) != Objects.Find(One));
	MAHO_TEST_CHECK(Context, Moved.Find(One) == Moved.Find(Id) && Moved.Find(Two) == Moved.Find("two"));
	Moved.Clear();
	MAHO_TEST_CHECK(Context, !Moved.Find(One) && !Moved.Find(Two));

	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(A));
	MAHO_TEST_REQUIRE(Context, Objects.Destroy(World, One));
	MAHO_TEST_CHECK(Context, !Objects.Find(One) && !Objects.Find(Aux) && !Objects.Find(Id));
	MAHO_TEST_REQUIRE(Context, Objects.ResolveRoot(OtherId, Two));
	const auto Replacement = World.CreateEntity();
	MAHO_TEST_REQUIRE(Context, Replacement.Index == Aux.Index && Replacement.Generation != Aux.Generation);
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, Id, "one", { Replacement }));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(Id, One) && !Objects.ResolveRoot(Id, Aux));
	MAHO_TEST_CHECK(Context, Objects.ResolveRoot(Id, Replacement) == Objects.Find("one"));
	// Release the previous holder through a non-latest alias first.
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(Replacement, Extra));
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(B));
	MAHO_TEST_REQUIRE(Context, World.RegisterEntityGuid(Two, Id));
	FEntity Bound;
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(Extra, Bound) && Bound == Replacement);
	MAHO_TEST_CHECK(Context, World.FindEntityByGuid(Id, Bound) && Bound == Two);
	MAHO_TEST_CHECK(Context, !World.FindGuidByEntity(One, Latest));
	Objects.Clear();
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(nullptr));
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(A));
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(B));
}

void CheckSparseSlots(FContext& Context)
{
	WorldDetail::FPartDirectory Directory;
	FLogicalObject A{}, B{}, C{};
	constexpr auto Max = (std::numeric_limits<std::uint32_t>::max)();
	// Exercise the last sparse row, promotion to a full page, a competing
	// generation across promotion, and repeated 63 <-> 64 churn.
	for (std::uint32_t I = 0; I < 63; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Directory.Add({ 255 - I, 1 }, A));
	}
	MAHO_TEST_REQUIRE(Context, Directory.Add({ 255, 2 }, B));
	MAHO_TEST_REQUIRE(Context, Directory.Add({ 0, 1 }, C));
	Directory.Remove({ 0, 1 });
	const auto Before = FMemory::CaptureSnapshot();
	for (std::uint32_t I = 1; I < 1001; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Directory.Add({ 1, I }, C));
		Directory.Remove({ 1, I });
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
	MAHO_TEST_CHECK(Context, After.TotalFreeCount == Before.TotalFreeCount);
	for (std::uint32_t I = 0; I < 63; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Directory.Find({ 255 - I, 1 }) == &A);
		Directory.Remove({ 255 - I, 1 });
	}
	MAHO_TEST_REQUIRE(Context, Directory.Find({ 255, 2 }) == &B);
	Directory.Remove({ 255, 2 });
	for (const std::uint32_t Index : { 0u, 255u, 256u, (1u << 20) - 1, 1u << 20, Max })
	{
		const FEntity First{ Index, Max }, Second{ Index, 1 }, Third{ Index, 2 };
		MAHO_TEST_REQUIRE(Context, Directory.Add(First, A) && Directory.Add(Second, B) && Directory.Add(Third, C));
		MAHO_TEST_CHECK(Context, !Directory.Add(Second, A) && !Directory.Add(First, C));
		MAHO_TEST_CHECK(Context, !Directory.Find({ Index, 0 }) && !Directory.Find({ Index, 3 }));
		Directory.Remove(Third);
		MAHO_TEST_CHECK(Context, !Directory.Find(Third) && Directory.Find(First) == &A);
		Directory.Remove(First);
		MAHO_TEST_CHECK(Context, !Directory.Find(First) && Directory.Find(Second) == &B);
		Directory.Remove(Second);
		MAHO_TEST_CHECK(Context, !Directory.Find(Second));
	}
}

// Same ordered logical rows for both indexes. The baseline mirrors the two
// lookups in WorldObjects before 04b, including its GUID-only root lookup.
struct FOrderedParts
{
	const FRows& Rows;
	std::map<std::uint64_t, FEntityGuid> Owners;

	static std::uint64_t Key(FEntity Part)
	{
		return (std::uint64_t{ Part.Generation } << 32u) | Part.Index;
	}

	bool Add(FEntity Part, const FLogicalObject& Owner) { return Owners.emplace(Key(Part), Owner.Id).second; }
	void Remove(FEntity Part) { Owners.erase(Key(Part)); }
	const FLogicalObject* Find(FEntity Part) const
	{
		const auto It = Owners.find(Key(Part));
		if (It == Owners.end())
		{
			return nullptr;
		}
		const auto Row = Rows.find(It->second);
		return Row == Rows.end() ? nullptr : &Row->second;
	}
};

template<class T>
void Measure(FContext& Context, std::string_view Layout, std::string_view Path, const FRows& Rows,
	const std::vector<const FLogicalObject*>& Sequence, T& Owners)
{
	const auto Elapsed = [](FClock::time_point Start)
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Start).count();
	};
	const auto Before = FMemory::CaptureSnapshot();
	const auto Begin = FClock::now();
	bool Ok = true;
	for (const auto* Row : Sequence)
	{
		Ok &= Owners.Add(Row->Parts.front(), *Row);
	}
	const auto Build = Elapsed(Begin);
	const auto Bound = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Ok);
	std::vector<const FLogicalObject*> Output(Sequence.size());
	const auto Probe = [&](bool Root)
	{
		std::array<std::int64_t, 100> Times{};
		const auto Initial = FMemory::CaptureSnapshot();
		for (std::size_t Pass = 0; Pass < Times.size() + 4; ++Pass)
		{
			const auto Start = FClock::now();
			for (std::size_t I = 0; I < Sequence.size(); ++I)
			{
				const auto* Row = Sequence[(I * 3121 + Pass) & (Sequence.size() - 1)];
				const auto Part = Row->Parts.front();
				if (!Root)
				{
					Output[I] = Owners.Find(Part);
					continue;
				}
				const FLogicalObject* Found;
				if constexpr (std::is_same_v<T, FOrderedParts>)
				{
					const auto It = Rows.find(Row->Id);
					Found = It == Rows.end() ? nullptr : &It->second;
				}
				else
				{
					Found = Owners.Find(Part);
					if (Found && Found->Id != Row->Id)
					{
						Found = nullptr;
					}
				}
				Output[I] = Found && !Found->Parent.IsValid() && Found->Parts.front() == Part ? Found : nullptr;
			}
			const auto Ns = Elapsed(Start);
			if (Pass >= 4)
			{
				Times[Pass - 4] = Ns;
			}
			for (std::size_t I = 0; I < Sequence.size(); ++I)
			{
				Ok &= Output[I] == Sequence[(I * 3121 + Pass) & (Sequence.size() - 1)];
			}
		}
		const auto End = FMemory::CaptureSnapshot();
		std::sort(Times.begin(), Times.end());
		return std::array<std::uint64_t, 3>{ static_cast<std::uint64_t>(Times[49]),
			static_cast<std::uint64_t>(Times[98]), End.TotalAllocCount - Initial.TotalAllocCount };
	};
	const auto Part = Probe(false);
	const auto Root = Probe(true);
	MAHO_TEST_REQUIRE(Context, Ok);
	const auto Reclaim = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	for (const auto* Row : Sequence)
	{
		Owners.Remove(Row->Parts.front());
	}
	const auto Remove = Elapsed(Start);
	const auto Removed = FMemory::CaptureSnapshot();
	for (const auto* Row : Sequence)
	{
		MAHO_TEST_REQUIRE(Context, !Owners.Find(Row->Parts.front()));
	}
	const auto Freed = Reclaim.TotalCurrentBytes - Removed.TotalCurrentBytes;
	const auto Bytes = Bound.TotalCurrentBytes - Before.TotalCurrentBytes;
	Context.Report(std::format("identityDirectory layout={} path={} rows={} buildNs={} removeNs={} bytes={} "
		"retainedBytes={} allocs={} partP50Ns={} partP99Ns={} rootP50Ns={} rootP99Ns={} queryAllocs={}",
		Layout, Path, Sequence.size(), Build, Remove, Bytes, Bytes - Freed, Bound.TotalAllocCount - Before.TotalAllocCount,
		Part[0], Part[1], Root[0], Root[1], Root[2] + Part[2]));
}

void CheckScale(FContext& Context, std::string_view Layout, std::uint32_t Count, std::uint32_t Stride)
{
	FRows Rows;
	std::vector<const FLogicalObject*> Sequence;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const auto Id = FEntityGuid::FromName("directory", I);
		const FEntity Part{ I * Stride, I + 1 };
		const auto It = Rows.emplace(Id, FLogicalObject{ Id, {}, { Part }, {}, {}, {} }).first;
		Sequence.push_back(&It->second);
	}
	FOrderedParts Ordered{ Rows, {} };
	WorldDetail::FPartDirectory Paged;
	Measure(Context, Layout, "ordered", Rows, Sequence, Ordered);
	Measure(Context, Layout, "paged", Rows, Sequence, Paged);
}

template<class T>
void Churn(FContext& Context, std::string_view Path, T& Owners, FRows& Rows)
{
	auto& First = Rows[FEntityGuid::FromName("first")];
	First.Id = FEntityGuid::FromName("first");
	auto& Second = Rows[FEntityGuid::FromName("second")];
	Second.Id = FEntityGuid::FromName("second");
	constexpr FEntity Fixed{ 8, 1 }, Other{ 9, 2 };
	MAHO_TEST_REQUIRE(Context, Owners.Add(Fixed, First) && Owners.Add(Other, Second));
	Owners.Remove(Other);
	constexpr std::uint32_t KCycles = 10000;
	bool Valid = true;
	const auto Before = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	for (std::uint32_t I = 0; I < KCycles; ++I)
	{
		const FEntity Part{ 9, I + 3 };
		Valid &= Owners.Add(Part, Second);
		Valid &= Owners.Find(Part) == &Second;
		Owners.Remove(Part);
		Valid &= !Owners.Find(Part) && Owners.Find(Fixed) == &First;
	}
	const auto End = FClock::now();
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Valid);
	Owners.Remove(Fixed);
	const auto Allocs = After.TotalAllocCount - Before.TotalAllocCount;
	if constexpr (std::is_same_v<T, WorldDetail::FPartDirectory>)
	{
		MAHO_TEST_CHECK(Context, Allocs == 0 && After.TotalFreeCount == Before.TotalFreeCount);
	}
	Context.Report(std::format("identityChurn path={} cycles={} totalNs={} allocs={} frees={}",
		Path, KCycles, std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count(),
		Allocs, After.TotalFreeCount - Before.TotalFreeCount));
}

void CheckDirectory(FContext& Context)
{
	std::latch Ready(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, World);
	CheckOwnership(Context, *World);
	if (!Context.IsAborted())
	{
		CheckSparseSlots(Context);
		CheckScale(Context, "dense", 4096, 1);
		CheckScale(Context, "sparse", 1024, 256);
		CheckScale(Context, "sharedSlot", 1024, 0);
		CheckScale(Context, "pair", 1024, 128);
		CheckScale(Context, "partial", 1024, 8);
		FRows Rows;
		FOrderedParts Ordered{ Rows, {} };
		WorldDetail::FPartDirectory Paged;
		Churn(Context, "ordered", Ordered, Rows);
		Churn(Context, "paged", Paged, Rows);
	}
}
} // namespace

MAHO_TEST_CASE("World.IdentityDirectory", CheckDirectory)
