/// @file Replay a fixed trajectory with identical independent reads and different residency limits.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/WorldStreaming3d.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <latch>

namespace
{
using namespace Maho;
using E = EStreamResultType;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KCells = 4096, KPayload = 4096, KScratch = 256;
constexpr std::size_t KSteps = 240, KBatch = 8, KShared = 2 * KBatch;
constexpr std::size_t KCost = KPayload + KScratch;
constexpr FEntityGuid KWorld{ 4, 18 };

struct FSource final : IStreamSource3d
{
	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Bytes,
		std::span<std::byte> Scratch, const std::atomic<bool>&) const override
	{
		if (Bytes.size() != KPayload || Scratch.size() != KScratch)
		{
			return {};
		}
		std::fill(Scratch.begin(), Scratch.end(), static_cast<std::byte>(Ticket.Key.Z));
		for (std::size_t I = 0; I < Bytes.size(); I += Scratch.size())
		{
			std::copy(Scratch.begin(), Scratch.end(), Bytes.data() + I);
		}
		return { Ticket, Bytes.size() };
	}
};

FWorldCell3d Key(std::size_t I) { return { 0, 0, static_cast<std::int64_t>(I) }; }

void Replay(Test::FCaseContext& Context, FWorkerPool& Pool, std::size_t Jobs, std::uint64_t Retain)
{
	const FStreamBudget3d Budget{ (KShared + 1) * KPayload + Jobs * KScratch, KShared + 1,
		Jobs * KCost, Jobs, Retain };
	auto Source = std::make_shared<FSource>();
	FWorldStreaming3d Stream(Pool, KWorld, {}, Budget);
	for (std::size_t I = 0; I < KCells; ++I)
	{
		const FVec3d P{ 0, 0, static_cast<double>(I) };
		FStreamCell3d Slot{ Key(I), { P, P }, 0, { 1, KPayload, KScratch, Source, {} } };
		if (I != KShared)
		{
			Slot.Content.Dependencies.push_back(Key(KShared));
		}
		MAHO_TEST_REQUIRE(Context, Stream.Register(std::move(Slot)));
	}
	std::array<std::size_t, KShared + 1> Last{};
	std::array<std::int64_t, KSteps> Time{};
	std::size_t Visits = 0, Leaves = 0, Edges = 0, PeakResident = 0;
	std::uint64_t ExpectedLoads = 0, ExpectedUnloads = 0;
	std::int64_t Sum = 0, WaitNs = 0;
	const auto Start = FMemory::CaptureSnapshot();
	for (std::size_t Step = 1; Step <= KSteps; ++Step)
	{
		const auto Index = (Step - 1) % 12;
		const auto Low = Index % 2 * KBatch;
		const bool Empty = Index >= 6;
		const double Z = Empty ? -100.0 : static_cast<double>(Low);
		const std::array Regions{ FStreamRegion3d{ { { 0, 0, Z }, { 0, 0, Z + KBatch - 1 } }, {} } };
		const auto Begin = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Request(Step, Regions) == E::Accepted);
		const auto Requested = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready);
		const auto Ready = FClock::now();
		MAHO_TEST_REQUIRE(Context, Stream.Commit(Step) == E::Committed);
		const auto Elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Begin).count();
		Time[Step - 1] = Elapsed;
		Sum += Elapsed;
		WaitNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Ready - Requested).count();
		const auto Plan = Stream.GetPlanStats();
		Visits += Plan.NodesVisited;
		Leaves += Plan.LeavesTested;
		Edges += Plan.EdgesVisited;
		const auto Stats = Stream.GetStats();
		PeakResident = (std::max)(PeakResident, Stats.Resident.Bytes);
		MAHO_TEST_CHECK(Context, Plan.Hits == (Empty ? 0 : KBatch));
		MAHO_TEST_CHECK(Context, Stats.Bytes() <= Budget.MaxBytes && Stats.Entries() <= Budget.MaxEntries);
		std::size_t ExpectedChanges = 0, ExpectedActive = 0;
		for (std::size_t I = 0; I <= KShared; ++I)
		{
			const bool Previous = Last[I] != 0;
			if (!Empty && (I == KShared || (I >= Low && I < Low + KBatch)))
			{
				Last[I] = Step;
			}
			else if (Step - Last[I] > Retain)
			{
				Last[I] = 0;
			}
			const bool Active = Last[I] != 0;
			ExpectedActive += Active;
			ExpectedLoads += Active && !Previous;
			ExpectedUnloads += !Active && Previous;
			MAHO_TEST_REQUIRE(Context, Stream.IsResident(Key(I)) == Active);
			if (Active)
			{
				const auto Payload = Stream.Acquire(Key(I));
				MAHO_TEST_REQUIRE(Context, Payload && Payload->Bytes().back() == static_cast<std::byte>(I));
			}
			if (Previous != Active)
			{
				MAHO_TEST_REQUIRE(Context, ExpectedChanges < Stream.GetChanges().size());
				const auto& Change = Stream.GetChanges()[ExpectedChanges++];
				MAHO_TEST_CHECK(Context, Change.Key == Key(I) && Active == (Change.After.Request != 0));
			}
		}
		MAHO_TEST_CHECK(Context, Stream.GetChanges().size() == ExpectedChanges);
		MAHO_TEST_CHECK(Context, Stats.Resident.Bytes == ExpectedActive * KPayload);
		MAHO_TEST_CHECK(Context, Stats.Loads == ExpectedLoads && Stats.Unloads == ExpectedUnloads);
	}
	const auto End = FMemory::CaptureSnapshot();
	const auto Stats = Stream.GetStats();
	MAHO_TEST_CHECK(Context, Stats.Bytes() == 0 && Stats.PeakBytes <= Budget.MaxBytes);
	MAHO_TEST_CHECK(Context, Stats.PeakInFlight == Jobs && Stats.PeakInFlightBytes == Jobs * KCost);
	MAHO_TEST_CHECK(Context, Stats.Reloads == ExpectedLoads - (KShared + 1));
	MAHO_TEST_CHECK(Context, Stats.MaxUnloadDelay == Retain && Stats.PeakBacklog == KBatch + 1 - Jobs);
	MAHO_TEST_CHECK(Context, Leaves == KSteps / 2 * KBatch && Edges == Leaves);
	std::sort(Time.begin(), Time.end());
	Context.Report(std::format("stream jobs={} retain={} steps={} meanNs={} waitMeanNs={} p99Ns={} maxNs={}"
		" allocs={} peakBytes={} peakResident={} peakFlight={} backlog={} loads={} reloads={} unloads={}"
		" maxDelay={} visits={} leaves={} edges={}",
		Jobs, Retain, KSteps, Sum / KSteps, WaitNs / KSteps, Time[(99 * KSteps + 99) / 100 - 1],
		Time.back(), End.TotalAllocCount - Start.TotalAllocCount, Stats.PeakBytes, PeakResident,
		Stats.PeakInFlightBytes, Stats.PeakBacklog, Stats.Loads, Stats.Reloads, Stats.Unloads,
		Stats.MaxUnloadDelay, Visits, Leaves, Edges));

	// Both empty and active steady phases must reuse the high-water buffers.
	auto Step = KSteps;
	for (double Z : { -100.0, 0.0 })
	{
		const std::array Regions{ FStreamRegion3d{ { { 0, 0, Z }, { 0, 0, Z + KBatch - 1 } }, {} } };
		MAHO_TEST_REQUIRE(Context, Stream.Request(++Step, Regions) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(Step) == E::Committed);
		const auto Stable = FMemory::CaptureSnapshot();
		for (std::size_t I = 0; I < 256; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Stream.Request(++Step, Regions) == E::Accepted);
			MAHO_TEST_REQUIRE(Context, Stream.Commit(Step) == E::Committed && Stream.GetChanges().empty());
		}
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, Stable.TotalAllocCount == After.TotalAllocCount);
		MAHO_TEST_CHECK(Context, Stable.TotalFreeCount == After.TotalFreeCount);
	}
}

void CheckScale(Test::FCaseContext& Context)
{
	std::latch Workers(2);
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Fixture.Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool && Pool->GetWorkerCount() == 2);
	for (int I = 0; I < 2; ++I)
	{
		Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->arrive_and_wait(); }, &Workers });
	}
	Workers.wait();
	for (const auto Id : { 0, 1, 2, 2, 1, 0 })
	{
		Replay(Context, *Pool, Id == 0 ? 1 : 2, Id == 2 ? 3 : 0);
	}
}
} // namespace

MAHO_TEST_CASE("World.StreamingScale", CheckScale)
