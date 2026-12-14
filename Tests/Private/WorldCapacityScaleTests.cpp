/// @file Fixed entity workload across chunk layouts. No private capacity formula is used.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/EntityColumns.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <latch>
#include <numeric>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;

constexpr std::size_t KRows = 100000;
constexpr std::size_t KTargets = 10;
constexpr std::size_t KWarmup = 12;
constexpr std::size_t KSamples = 100;
constexpr std::size_t KSteps = KWarmup + KSamples;
enum class EPathType { Full, PackedChanged, PackedSelected, SpreadChanged, SpreadSelected };
constexpr std::array KPaths{ "full", "packedChanged", "packedSelected", "spreadChanged", "spreadSelected" };

template <std::size_t Alignment, int Index>
struct alignas(Alignment) TField
{
	std::uint32_t Value;
};

template <std::size_t Alignment>
struct TTrial
{
	using FPosition = TField<Alignment, 0>;
	using FVelocity = TField<Alignment, 1>;
	using FBias = TField<Alignment, 2>;
	using FStamp = TField<Alignment, 3>;
	static constexpr std::size_t RowBytes = sizeof(FEntity) + 4 * sizeof(FPosition);

	IECSRegistry& Registry;
	std::string_view Layout;
	std::vector<FEntity> Handles;
	std::size_t Chunks = 0;
	std::size_t Capacity = 0;
	std::uint64_t CreateNs = 0;
	std::uint64_t CreateBytes = 0;
	std::uint64_t CreateAllocs = 0;
	std::uint32_t Version = 1;

	TTrial(IECSRegistry& InRegistry, std::string_view Name)
		: Registry(InRegistry), Layout(Name), Handles(KRows) {}

	static constexpr std::uint32_t FinalPosition(std::uint32_t I)
	{
		return I + (I + 3) * static_cast<std::uint32_t>(KSteps);
	}

	void Initialize(FContext& Context)
	{
		// Exclude fixture handles, query scratch and the journal from the build delta.
		Registry.BeginFrame(Version);
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		for (std::uint32_t I = 0; I < KRows; ++I)
		{
			Handles[I] = Registry.CreateEntity(FPosition{ I }, FVelocity{ I + 1 }, FBias{ 2 }, FStamp{});
			MAHO_TEST_REQUIRE(Context, Handles[I].IsValid());
		}
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		CreateNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count());
		CreateBytes = After.TotalCurrentBytes - Before.TotalCurrentBytes;
		CreateAllocs = After.TotalAllocCount - Before.TotalAllocCount;

		std::vector<FEntityChunkView> Views;
		Registry.QueryChunksRaw({}, Views);
		Chunks = Registry.GetChunkCount();
		MAHO_TEST_REQUIRE(Context, Chunks > 1 && Views.size() == Chunks && Registry.GetEntityCount() == KRows);
		Capacity = Views.front().Count();
		MAHO_TEST_REQUIRE(Context, Capacity > 0 && Capacity * RowBytes <= KChunkBytes);
		std::size_t Offset = 0;
		for (const auto& View : Views)
		{
			MAHO_TEST_REQUIRE(Context, Offset < KRows && View.Count() == std::min(Capacity, KRows - Offset));
			for (const auto Entity : View.GetEntities())
			{
				MAHO_TEST_REQUIRE(Context, Handles[Offset++] == Entity);
			}
		}
		MAHO_TEST_REQUIRE(Context, Offset == KRows && Registry.ConfigureChanges(std::max(Chunks, KTargets)));
	}

	void Measure(FContext& Context, EPathType Path)
	{
		const bool Full = Path == EPathType::Full;
		const bool Spread = Path == EPathType::SpreadChanged || Path == EPathType::SpreadSelected;
		const bool Selected = Path == EPathType::PackedSelected || Path == EPathType::SpreadSelected;
		std::array<FActiveEntity, KTargets> Inputs{};
		std::size_t HitChunks = 0;
		std::size_t HitRows = 0;
		std::size_t PreviousChunk = Chunks;
		std::uint64_t Expected = 0;
		for (std::size_t I = 0; I < Inputs.size(); ++I)
		{
			const auto Index = Spread ? I * (KRows / KTargets) : I;
			FChangeLocation Location{};
			MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Handles[Index], Location));
			Inputs[I] = { Handles[Index], Location };
			Expected += FinalPosition(static_cast<std::uint32_t>(Index));
			const auto Chunk = Index / Capacity;
			MAHO_TEST_REQUIRE(Context, Location.ChunkIndex == Chunk && Location.RowIndex == Index % Capacity);
			if (Chunk != PreviousChunk)
			{
				PreviousChunk = Chunk;
				++HitChunks;
				HitRows += std::min(Capacity, KRows - Chunk * Capacity);
			}
		}
		if (Full)
		{
			HitChunks = Chunks;
			HitRows = KRows;
		}
		const auto Visited = Selected ? KTargets : HitRows;
		const auto Records = Full ? Chunks : KTargets;
		auto Cursor = Registry.ReadChanges({}).Upper;
		TEntityColumns<TWrite<FPosition>, TRead<FVelocity>, TRead<FBias>> All(Registry.Query());
		TEntityColumns<TRead<FStamp>, TRead<FPosition>> Exact(Registry.Query());
		std::vector<FEntityChunkView> Views;
		std::array<double, KSamples> Times{};
		FMemorySnapshot Before{};

		for (std::size_t Step = 0; Step < KSteps; ++Step)
		{
			if (Step == KWarmup)
			{
				Before = FMemory::CaptureSnapshot();
			}
			std::size_t Matched = 0;
			std::size_t Rows = 0;
			std::uint64_t Sum = 0;
			bool Valid = true;
			const auto Start = FClock::now();
			Registry.BeginFrame(++Version);
			if (Full)
			{
				Valid = All.ForEachChunk([](FEntityChunkInfo Info, TWriteSpan<FPosition> P,
					TReadSpan<FVelocity> V, TReadSpan<FBias> Bias)
				{
					for (std::size_t I = 0; I < Info.Count(); ++I)
					{
						P[I].Value += V[I].Value + Bias[I].Value;
					}
				});
			}
			else
			{
				for (const auto& Input : Inputs)
				{
					auto* Stamp = Registry.GetComponent<FStamp>(Input.Entity);
					MAHO_TEST_REQUIRE(Context, Stamp);
					Stamp->Value = Version;
				}
				// The same row predicate and reduction must observe the ten current
				// writes, even when a changed chunk also contains older stamps.
				const auto Gather = [&](TReadSpan<FStamp> S, TReadSpan<FPosition> P)
				{
					Rows += S.size();
					for (std::size_t I = 0; I < S.size(); ++I)
					{
						if (S[I].Value == Version)
						{
							++Matched;
							Sum += P[I].Value;
						}
					}
				};
				if (Selected)
				{
					Valid = Exact.ForEachSelected(Inputs, [&](FEntityChunkInfo, TReadSpan<FStamp> S, TReadSpan<FPosition> P)
					{
						Gather(S, P);
					});
				}
				else
				{
					const FChangeFilterDesc Filter{ TypeToken<FStamp>(), Version - 1 };
					Registry.QueryChunksRaw({ {}, {}, {}, { &Filter, 1 }, {} }, Views);
					for (const auto& View : Views)
					{
						Gather(View.ReadColumn<FStamp>(), View.ReadColumn<FPosition>());
					}
				}
			}
			const bool Published = Registry.PublishChanges();
			const auto End = FClock::now();
			if (Step >= KWarmup)
			{
				Times[Step - KWarmup] = std::chrono::duration<double, std::nano>(End - Start).count();
			}
			const auto Window = Registry.ReadChanges(Cursor);
			MAHO_TEST_REQUIRE(Context, Valid && Published && Window.Status == EChangeStatusType::Ready
				&& Window.First.size() + Window.Second.size() == Records);
			Cursor = Window.Upper;
			const auto Bound = Full ? All.Stats().BoundChunks : Selected ? Exact.Stats().BoundChunks : Views.size();
			MAHO_TEST_REQUIRE(Context, Bound == HitChunks && (Full ? All.Stats().Rows == KRows
				: Rows == Visited && Matched == KTargets && Sum == Expected));
		}
		const auto After = FMemory::CaptureSnapshot();
		std::sort(Times.begin(), Times.end());
		Context.Report(std::format("capacityScale layout={} path={} rows={} rowBytes={} capacity={} chunks={}"
			" chunkBytes={} payloadBytes={} createNs={} createBytes={} createAllocs={}"
			" targets={} hitChunks={} visitedRows={} journalRecords={} samples={}"
			" stepP50Ns={:.0f} stepP99Ns={:.0f} stepMeanNs={:.2f} allocs={} frees={} liveBytes={} peakBytes={}",
			Layout, KPaths[static_cast<std::size_t>(Path)], KRows, RowBytes, Capacity, Chunks,
			Chunks * KChunkBytes, KRows * RowBytes, CreateNs, CreateBytes, CreateAllocs,
			Full ? KRows : KTargets, HitChunks, Visited, Records, KSamples,
			Times[KSamples / 2 - 1], Times[KSamples * 99 / 100 - 1],
			std::accumulate(Times.begin(), Times.end(), 0.0) / KSamples,
			After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount,
			After.TotalCurrentBytes, After.TotalPeakBytes));
	}

	void Verify(FContext& Context) const
	{
		const auto& Read = Registry;
		for (std::uint32_t I = 0; I < KRows; ++I)
		{
			const auto* P = Read.GetComponent<FPosition>(Handles[I]);
			const auto* V = Read.GetComponent<FVelocity>(Handles[I]);
			const auto* Bias = Read.GetComponent<FBias>(Handles[I]);
			const auto* Stamp = Read.GetComponent<FStamp>(Handles[I]);
			const auto Last = I % (KRows / KTargets) == 0 ? Version
				: I < KTargets ? Version - 2 * KSteps : 0;
			MAHO_TEST_REQUIRE(Context, P && V && Bias && Stamp && P->Value == FinalPosition(I)
				&& V->Value == I + 1 && Bias->Value == 2 && Stamp->Value == Last);
		}
	}
};

template <std::size_t Alignment>
void RunLayout(FContext& Context, IECSService& Service, std::string_view Name)
{
	auto* Registry = Service.CreateRegistry(Name);
	MAHO_TEST_REQUIRE(Context, Registry);
	{
		TTrial<Alignment> Trial(*Registry, Name);
		Trial.Initialize(Context);
		for (auto Path : { EPathType::Full, EPathType::PackedChanged, EPathType::PackedSelected,
			EPathType::SpreadChanged, EPathType::SpreadSelected })
		{
			if (Context.IsAborted())
			{
				break;
			}
			Trial.Measure(Context, Path);
		}
		if (!Context.IsAborted())
		{
			Trial.Verify(Context);
		}
	}
	MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
}

void CheckCapacityScale(FContext& Context)
{
	std::latch Ready(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	RunLayout<4>(Context, *Service, "narrow");
	if (!Context.IsAborted())
	{
		RunLayout<16>(Context, *Service, "aligned");
	}
}
} // namespace

MAHO_TEST_CASE("World.CapacityScale", CheckCapacityScale)
