/// @file Query and binding costs at fixed layout, using only the public ECS contract.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <numeric>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FViews = std::vector<FEntityChunkView>;
constexpr std::size_t KSamples = 100;
constexpr std::size_t KRepeat = 16;

template <int I> struct TSmall { std::uint32_t Value; };
struct alignas(64) FWide { std::uint32_t Values[16]; };
using A = TSmall<0>;
using B = TSmall<1>;
using C = TSmall<2>;
using D = TSmall<3>;

struct FLayout
{
	std::string_view Name;
	std::size_t Capacity;
	std::size_t RowBytes; // Entity plus actual payload, excluding tags and padding.
	std::size_t Alignment; // Common observed column alignment, capped at chunk alignment.
	std::size_t LiveChunks;
	std::size_t NewArchetypes = 0;
};

// Each sample is the mean time per call of one group. Cold and incremental
// samples visit a distinct structural key once. Warm calls reuse output storage.
template <typename Fn>
void Measure(FContext& Context, const IECSRegistry& Registry, FLayout Layout, std::string_view Path,
	std::size_t Hits, Fn Run, std::size_t Repeat = KRepeat)
{
	std::array<double, KSamples> Times{};
	bool bValid = true;
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t I = 0; I < KSamples; ++I)
	{
		const auto Start = FClock::now();
		for (std::size_t J = 0; J < Repeat; ++J)
		{
			bValid &= Run(I);
		}
		Times[I] = std::chrono::duration<double, std::nano>(FClock::now() - Start).count()
			/ static_cast<double>(Repeat);
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, bValid);
	std::sort(Times.begin(), Times.end());
	Context.Report(std::format("queryScale layout={} path={} archetypes={} delta={} chunks={} live={} rows={}"
		" hits={} capacity={} rowBytes={} payloadBytes={} alignment={} samples={} repeat={}"
		" p50Ns={:.2f} p99Ns={:.2f} meanNs={:.2f} allocs={} frees={} liveBytes={} peakBytes={}",
		Layout.Name, Path, Registry.GetArchetypeCount(), Layout.NewArchetypes, Registry.GetChunkCount(),
		Layout.LiveChunks, Registry.GetEntityCount(), Hits, Layout.Capacity, Layout.RowBytes,
		Layout.Capacity * Layout.RowBytes, Layout.Alignment, KSamples, Repeat,
		Times[KSamples / 2 - 1], Times[KSamples * 99 / 100 - 1],
		std::accumulate(Times.begin(), Times.end(), 0.0) / static_cast<double>(KSamples),
		After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount,
		After.TotalCurrentBytes, After.TotalPeakBytes));
}

template <typename T>
bool CheckColumn(const FEntityChunkView& View, std::size_t& Alignment)
{
	const auto Column = View.ReadColumn<T>();
	const auto Address = reinterpret_cast<std::uintptr_t>(Column.data());
	Alignment = std::gcd(Alignment, Address);
	return Column.size() == View.Count() && Address != 0 && Address % 16 == 0 && Address % alignof(T) == 0;
}

template <typename... TS>
void Fill(FContext& Context, IECSRegistry& Registry, std::size_t Chunks, FLayout& Layout,
	std::span<const FComponentTypeDesc> Tags = {})
{
	std::vector Types{ MakeComponentDesc<TS>()... };
	Types.insert(Types.end(), Tags.begin(), Tags.end());
	Registry.BeginFrame(1);
	// Discover capacity from the first completed chunk, without duplicating
	// the private layout formula. Do not retain views across structural edits.
	while (Registry.GetChunkCount() < 2)
	{
		MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Types, {}).IsValid());
	}
	FViews Views;
	Registry.QueryChunksRaw({}, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == 2 && Views.front().Count() != 0);
	Layout.Capacity = Views.front().Count();
	Layout.RowBytes = (sizeof(FEntity) + ... + sizeof(TS));
	Layout.Alignment = KChunkAlignment;
	Layout.LiveChunks = Chunks;
	Views.clear();
	while (Registry.GetEntityCount() < Chunks * Layout.Capacity)
	{
		MAHO_TEST_REQUIRE(Context, Registry.CreateEntityRaw(Types, {}).IsValid());
	}
	Registry.QueryChunksRaw({}, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == Chunks && Layout.RowBytes * Layout.Capacity <= KChunkBytes);
	for (const auto& View : Views)
	{
		MAHO_TEST_REQUIRE(Context, View.Count() == Layout.Capacity && (CheckColumn<TS>(View, Layout.Alignment) && ...));
	}
}

// No journal on this path. Measure declaration binding and write stamps
// without charging the independent publication or consumer costs.
void Collect(FContext& Context, IECSRegistry& Registry, const FLayout& Layout, std::string_view Path,
	const FEntityQueryDesc& Desc, FViews& Views, std::size_t Hits)
{
	Registry.QueryChunksRaw(Desc, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == Hits);
	Measure(Context, Registry, Layout, Path, Hits, [&](std::size_t)
	{
		Registry.QueryChunksRaw(Desc, Views);
		return Views.size() == Hits;
	});
}

void MeasurePacked(FContext& Context, IECSRegistry& Registry, FLayout Layout)
{
	FViews Views;
	const std::array All{ TypeToken<A>(), TypeToken<B>(), TypeToken<C>(), TypeToken<D>() };
	const auto Live = Layout.LiveChunks;
	Collect(Context, Registry, Layout, "plain", { All, {}, {}, {}, {} }, Views, Live);
	if (Context.IsAborted() || Live == 0)
	{
		return;
	}
	// Bind four typed spans on views already collected. Touch no payload.
	const auto Rows = Registry.GetEntityCount();
	Measure(Context, Registry, Layout, "bind4", Live, [&](std::size_t)
	{
		std::size_t Bound = 0;
		for (const auto& View : Views)
		{
			Bound += View.ReadColumn<A>().size() + View.ReadColumn<B>().size()
				+ View.ReadColumn<C>().size() + View.ReadColumn<D>().size();
		}
		return Bound == 4 * Rows;
	});

	std::array Changed{ FChangeFilterDesc{ All[0], 0 }, FChangeFilterDesc{ All[1], 0 },
		FChangeFilterDesc{ All[2], 0 }, FChangeFilterDesc{ All[3], 0 } };
	const FEntityQueryDesc Filter{ All, {}, {}, Changed, {} };
	Collect(Context, Registry, Layout, "changed1", { All, {}, {}, { Changed.data(), 1 }, {} }, Views, Live);
	Collect(Context, Registry, Layout, "changed4", Filter, Views, Live);
	Changed.back().SinceFrame = Registry.GetWriteVersion();
	Collect(Context, Registry, Layout, "rejectLast", Filter, Views, 0);
	// Keep three conditions true on every live block and advance only
	// the last one on one in eight. All writes remain outside the timing.
	Registry.BeginFrame(Registry.GetWriteVersion() + 1);
	Registry.QueryChunksRaw({}, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == Live);
	for (std::size_t I = 0; I < Views.size(); I += 8)
	{
		auto* Value = Registry.GetComponent<D>(Views[I].Entities[0]);
		MAHO_TEST_REQUIRE(Context, Value);
		++Value->Value;
	}
	Collect(Context, Registry, Layout, "partial", Filter, Views, (Live + 7) / 8);
	Changed.back().SinceFrame = 0;
	Collect(Context, Registry, Layout, "write1", { All, {}, {}, {}, { All.data(), 1 } }, Views, Live);
	Collect(Context, Registry, Layout, "write4", { All, {}, {}, {}, All }, Views, Live);
	Collect(Context, Registry, Layout, "mixed", { All, {}, {}, Changed, All }, Views, Live);
}

void CheckHoles(FContext& Context, IECSRegistry& Registry, const FLayout& Packed)
{
	const auto Total = Registry.GetChunkCount();
	for (const auto Stride : { 2u, 64u, 0u })
	{
		std::vector<FEntity> Remove;
		{
			FViews Views;
			Registry.QueryChunksRaw({}, Views);
			for (const auto& View : Views)
			{
				FChangeLocation Location{};
				MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(View.Entities[0], Location));
				if (Stride == 0 || Location.ChunkIndex % Stride != 0)
				{
					Remove.insert(Remove.end(), View.Entities, View.Entities + View.Count());
				}
			}
		}
		for (auto It = Remove.rbegin(); It != Remove.rend(); ++It)
		{
			MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(*It));
		}

		auto Layout = Packed;
		Layout.Name = Stride == 2 ? "alternate" : Stride == 64 ? "sparse" : "empty";
		Layout.LiveChunks = Stride == 0 ? 0 : (Total + Stride - 1) / Stride;
		MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == Total
			&& Registry.GetEntityCount() == Layout.LiveChunks * Layout.Capacity);
		MeasurePacked(Context, Registry, Layout);
		if (Context.IsAborted())
		{
			return;
		}
	}
}

void CheckArchetypes(FContext& Context, IECSRegistry& Registry, FLayout Layout)
{
	// Unique, zero-byte tags produce one live chunk per archetype. Distinct
	// always-absent exclusion tokens create independent, equivalent cache keys.
	constexpr std::size_t Original = 512;
	constexpr std::size_t Delta = 64;
	const std::array All{ TypeToken<A>(), TypeToken<B>(), TypeToken<C>(), TypeToken<D>() };
	const auto Grow = [&](std::size_t End)
	{
		for (auto I = Registry.GetEntityCount(); I < End; ++I)
		{
			const auto Tag = InternTypeToken(std::format("QueryScale.Tag.{}", I));
			const std::array Types{ MakeComponentDesc<A>(), MakeComponentDesc<B>(), MakeComponentDesc<C>(),
				MakeComponentDesc<D>(), FComponentTypeDesc{ Tag, 0, 1, "QueryScale.Tag" } };
			if (!Registry.CreateEntityRaw(Types, {}).IsValid())
			{
				return false;
			}
		}
		return Registry.GetChunkCount() == End;
	};
	Registry.BeginFrame(1);
	MAHO_TEST_REQUIRE(Context, Grow(Original));
	FViews Views;
	Views.reserve(Original + Delta);
	std::array<const void*, 2 * KSamples> Absent{};
	for (std::size_t I = 0; I < Absent.size(); ++I)
	{
		Absent[I] = InternTypeToken(std::format("QueryScale.Exclude.{}", I));
	}
	const auto Probe = [&](std::size_t I)
	{
		Registry.QueryChunksRaw({ All, { &Absent[I], 1 }, {}, {}, {} }, Views);
		return Views.size() == Layout.LiveChunks;
	};
	Layout.Name = "many";
	Layout.LiveChunks = Original;
	for (std::size_t I = 0; I < KSamples; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Probe(I));
	}
	Views.clear();
	MAHO_TEST_REQUIRE(Context, Grow(Original + Delta));
	Layout.LiveChunks += Delta;
	// All three measurements return the same 576 views. Only the number
	// of archetypes unknown to each structural key differs.
	Layout.NewArchetypes = Layout.LiveChunks;
	Measure(Context, Registry, Layout, "cold", Layout.LiveChunks,
		[&](std::size_t I) { return Probe(I + KSamples); }, 1);
	Layout.NewArchetypes = Delta;
	Measure(Context, Registry, Layout, "incremental", Layout.LiveChunks, Probe, 1);
	Layout.NewArchetypes = 0;
	Measure(Context, Registry, Layout, "warm", Layout.LiveChunks, Probe, 1);
	MAHO_TEST_REQUIRE(Context, Views.size() == Layout.LiveChunks);
	std::vector<FEntity> Handles;
	Layout.Alignment = KChunkAlignment;
	for (const auto& View : Views)
	{
		MAHO_TEST_REQUIRE(Context, View.Count() == 1 && CheckColumn<A>(View, Layout.Alignment)
			&& CheckColumn<B>(View, Layout.Alignment) && CheckColumn<C>(View, Layout.Alignment)
			&& CheckColumn<D>(View, Layout.Alignment));
		Handles.push_back(View.Entities[0]);
	}
	Views.clear();
	MeasurePacked(Context, Registry, Layout);
	for (const auto Remaining : { 8u, 0u })
	{
		while (Handles.size() > Remaining)
		{
			MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Handles.back()));
			Handles.pop_back();
		}
		Layout.Name = Remaining == 0 ? "manyEmpty" : "manySparse";
		Layout.LiveChunks = Remaining;
		MAHO_TEST_REQUIRE(Context, Registry.GetChunkCount() == Original + Delta
			&& Registry.GetEntityCount() == Remaining);
		MeasurePacked(Context, Registry, Layout);
		if (Context.IsAborted())
		{
			return;
		}
	}
}

template <std::size_t I> struct TTag {};

// Tags increase the signature width without changing the four data columns.
template <std::size_t... Is>
void CheckSignature(FContext& Context, IECSService& Service, std::string_view Name, std::index_sequence<Is...>)
{
	auto* Registry = Service.CreateRegistry(Name);
	MAHO_TEST_REQUIRE(Context, Registry);
	const std::array Tags{ MakeComponentDesc<TTag<Is>>()... };
	FLayout Layout{ Name, 0, 0, 0, 0 };
	Fill<A, B, C, D>(Context, *Registry, 64, Layout, Tags);
	if (!Context.IsAborted())
	{
		MeasurePacked(Context, *Registry, Layout);
	}
	if (!Context.IsAborted())
	{
		std::array Signature{ TypeToken<A>(), TypeToken<B>(), TypeToken<C>(), TypeToken<D>(), TypeToken<TTag<Is>>()... };
		std::sort(Signature.begin(), Signature.end());
		std::array<FChangeFilterDesc, 4 + sizeof...(Is)> Changed{};
		for (std::size_t I = 0; I < Signature.size(); ++I)
		{
			Changed[I] = { Signature[I], 0 };
		}

		FViews Views;
		Collect(Context, *Registry, Layout, "changedAll", { {}, {}, {}, Changed, {} }, Views, Layout.LiveChunks);
		MAHO_TEST_REQUIRE(Context, Views.size() == Layout.LiveChunks);
		Measure(Context, *Registry, Layout, "bindMissing", 0, [&](std::size_t)
		{
			std::size_t Bound = 0;
			for (const auto& View : Views)
			{
				Bound += View.ReadColumn<FWide>().size();
			}
			return Bound == 0;
		});

		// One physical chunk uses the direct query lookup. Recreate exactly
		// the same signature, keeping its measured full capacity for occupancy.
		Views.clear();
		Registry->Clear();
		const std::array Types{ MakeComponentDesc<A>(), MakeComponentDesc<B>(), MakeComponentDesc<C>(),
			MakeComponentDesc<D>(), MakeComponentDesc<TTag<Is>>()... };
		MAHO_TEST_REQUIRE(Context, Registry->CreateEntityRaw(Types, {}).IsValid()
			&& Registry->GetChunkCount() == 1 && Registry->GetEntityCount() == 1);
		Layout.LiveChunks = 1;
		const auto Probe = [&](std::string_view Path, const void* Token, std::size_t Hits)
		{
			const FChangeFilterDesc Filter{ Token, 0 };
			Collect(Context, *Registry, Layout, Path, { {}, {}, {}, { &Filter, 1 }, {} }, Views, Hits);
		};
		Probe("first", Signature.front(), 1);
		Probe("middle", Signature[Signature.size() / 2], 1);
		Probe("last", Signature.back(), 1);
		Probe("missing", TypeToken<FWide>(), 0);
	}
	MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
}

void CheckQueryScale(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);

	auto* Wide = Service->CreateRegistry("Wide");
	MAHO_TEST_REQUIRE(Context, Wide);
	FLayout Aligned{ "wide", 0, 0, 0, 0 };
	Fill<FWide>(Context, *Wide, 64, Aligned);
	if (!Context.IsAborted())
	{
		FViews Views;
		Collect(Context, *Wide, Aligned, "plain", {}, Views, Aligned.LiveChunks);
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Wide) && !Context.IsAborted());

	auto* Storage = Service->CreateRegistry("Packed");
	MAHO_TEST_REQUIRE(Context, Storage);
	FLayout Packed{ "packed", 0, 0, 0, 0 };
	Fill<A, B, C, D>(Context, *Storage, 512, Packed);
	if (!Context.IsAborted())
	{
		MeasurePacked(Context, *Storage, Packed);
	}
	if (!Context.IsAborted())
	{
		CheckHoles(Context, *Storage, Packed);
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Storage) && !Context.IsAborted());

	auto* Many = Service->CreateRegistry("Many");
	MAHO_TEST_REQUIRE(Context, Many);
	CheckArchetypes(Context, *Many, Packed);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Many) && !Context.IsAborted());

	CheckSignature(Context, *Service, "sig8", std::make_index_sequence<8 - 4>{});
	if (!Context.IsAborted())
	{
		CheckSignature(Context, *Service, "sig9", std::make_index_sequence<9 - 4>{});
	}
	if (!Context.IsAborted())
	{
		CheckSignature(Context, *Service, "sig32", std::make_index_sequence<32 - 4>{});
	}
}
} // namespace

MAHO_TEST_CASE("World.QueryScale", CheckQueryScale)
