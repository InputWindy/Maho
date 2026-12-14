/// @file Real runtime, independent byte sources and controlled completion interleavings.
#include "TestFramework.h"

#include <GameWorld/WorldStreaming3d.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;
using E = EStreamResultType;
constexpr FEntityGuid KWorld{ 1, 77 };
constexpr FStreamBudget3d KBudget{ 256, 16, 128, 2, 0 };
constexpr FWorldCell3d A{ 0, 0, 0 }, B{ 0, 0, 4 }, C{ 0, 0, 9 }, D{ 0, 0, 12 };

FStreamCell3d Cell(FWorldCell3d Key, std::shared_ptr<const IStreamSource3d> Source,
	std::vector<FWorldCell3d> Dependencies = {}, std::int32_t Priority = 0)
{
	const FVec3d P{ 0, 0, static_cast<double>(Key.Z) };
	return { Key, { P, P }, Priority, { 1, 4, 0, std::move(Source), std::move(Dependencies) } };
}

auto Range(double Low, double High)
{
	return std::array{ FStreamRegion3d{ { { 0, 0, Low }, { 0, 0, High } }, {} } };
}

template<class T>
bool Until(T Predicate)
{
	const auto End = std::chrono::steady_clock::now() + 10s;
	do
	{
		if (Predicate())
		{
			return true;
		}
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < End);
	return false;
}

struct FGate final : IStreamSource3d
{
	explicit FGate(bool Open = false, bool ObserveCancellation = false)
		: Released(Open), Watch(ObserveCancellation) {}

	mutable std::atomic<std::size_t> Started{};
	mutable std::atomic<bool> SawCancel{};
	std::atomic<bool> Released{};
	bool Watch{};
	bool OnlyFirst{};
	mutable std::mutex Mutex;
	mutable std::vector<FStreamTicket3d> Calls;

	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte>, const std::atomic<bool>& Cancelled) const override
	{
		{
			std::lock_guard Lock(Mutex);
			Calls.push_back(Ticket);
		}
		++Started;
		if ((!OnlyFirst || Ticket.Request == 1) && !Until([&] { return Released.load() || (Watch && Cancelled.load()); }))
		{
			return {};
		}
		SawCancel.store(Cancelled.load());
		std::fill(Output.begin(), Output.end(), static_cast<std::byte>(Ticket.Request));
		return { Ticket, Output.size() };
	}
};

void CheckXY(Test::FCaseContext& Context)
{
	struct FSink final : ICellActivationSink
	{
		bool OnCellLoadRequested(const FCellKey&, const FCellDescriptor&) override { return true; }
		bool OnCellActivateRequested(const FCellKey&, const FCellDescriptor&) override { return true; }
		void OnCellDeactivateRequested(const FCellKey&) override {}
		void OnCellUnloadRequested(const FCellKey&) override {}
	} Sink;

	auto* Service = GetWorldPartitionService();
	MAHO_TEST_REQUIRE(Context, Service);
	struct FReset
	{
		IWorldPartitionService* Service;
		~FReset() { Service->SetActivationSink(nullptr); Service->Reset(); }
	} Reset{ Service };
	Service->SetActivationSink(&Sink);
	FGridDesc Grid;
	Grid.Name = "first";
	Grid.Priority = -1;
	MAHO_TEST_REQUIRE(Context, Service->RegisterGrid(Grid));
	Grid.Name = "second";
	Grid.Priority = 1;
	MAHO_TEST_REQUIRE(Context, Service->RegisterGrid(Grid));
	FCellDescriptor First, Second;
	First.Priority = (std::numeric_limits<std::int32_t>::max)();
	Second.Priority = (std::numeric_limits<std::int32_t>::min)();
	Second.Key.GridIndex = 1;
	auto Earlier = First;
	Earlier.Key.CoordX = -1;
	--Earlier.Priority;
	for (auto Desc : { Second, First, Earlier })
	{
		MAHO_TEST_REQUIRE(Context, Service->RegisterCell(Desc));
	}
	Service->SetStreamingSources(std::array{ FStreamingSourceDesc{} });
	for (const auto& Desc : { Earlier, First, Second })
	{
		MAHO_TEST_CHECK(Context, Service->UpdateStreaming(1, 0, 0) == 1);
		MAHO_TEST_CHECK(Context, Service->NotifyCellLoaded(Desc.Key));
	}
	for (const auto& Desc : { Earlier, First, Second })
	{
		MAHO_TEST_CHECK(Context, Service->UpdateStreaming(0, 1, 0) == 1);
		MAHO_TEST_CHECK(Context, Service->GetCellState(Desc.Key) == ECellStateType::Activated);
	}
	Service->SetStreamingSources({});
	for (const auto& Desc : { Earlier, First, Second })
	{
		MAHO_TEST_CHECK(Context, Service->UpdateStreaming(0, 0, 1) == 1);
		MAHO_TEST_CHECK(Context, Service->GetCellState(Desc.Key) == ECellStateType::Unloaded);
	}
}

void CheckOrder(Test::FCaseContext& Context, FWorkerPool& Pool, bool Reverse)
{
	auto First = std::make_shared<FGate>();
	auto Second = std::make_shared<FGate>();
	FWorldStreaming3d Stream(Pool, KWorld, {}, KBudget);
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(B, Second)));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, First)));
	MAHO_TEST_REQUIRE(Context, Stream.Request(8, Range(0, 4)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Until([&] { return First->Started && Second->Started; }));
	(Reverse ? Second : First)->Released = true;
	MAHO_TEST_REQUIRE(Context, Until([&]
	{
		return Stream.Pump() == E::Pending && Stream.GetStats().Prepared.Entries == 1;
	}));
	MAHO_TEST_CHECK(Context, Stream.Commit(7) == E::WrongStep && Stream.Commit(9) == E::WrongStep);
	MAHO_TEST_CHECK(Context, Stream.Commit(8) == E::Pending);
	MAHO_TEST_CHECK(Context, Stream.GetChanges().empty() && Stream.GetRevision() == 0);
	MAHO_TEST_CHECK(Context, !Stream.IsResident(A) && !Stream.Acquire(B));
	(Reverse ? First : Second)->Released = true;
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready);
	MAHO_TEST_CHECK(Context, !Stream.IsResident(A) && !Stream.IsResident(B));
	MAHO_TEST_REQUIRE(Context, Stream.Commit(8) == E::Committed);
	const auto Changes = Stream.GetChanges();
	MAHO_TEST_REQUIRE(Context, Changes.size() == 2 && Changes[0].Key == A && Changes[1].Key == B);
	MAHO_TEST_CHECK(Context, Changes[0].After.Request == 1 && Changes[1].After.Request == 2);
	MAHO_TEST_CHECK(Context, Stream.GetRevision() == 1 && Stream.GetWorld() == KWorld);
	MAHO_TEST_CHECK(Context, Stream.Commit(8) == E::WrongStep && Stream.Request(8, {}) == E::Invalid);
	MAHO_TEST_REQUIRE(Context, Stream.Request(9, Range(4, 4)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Stream.Commit(9) == E::Committed);
	MAHO_TEST_CHECK(Context, !Stream.IsResident(A) && Stream.IsResident(B));
	MAHO_TEST_REQUIRE(Context, Stream.GetChanges().size() == 1);
	MAHO_TEST_CHECK(Context, Stream.GetChanges()[0].Before.Request == 1 && !Stream.GetChanges()[0].After.Request);
}

void CheckCancellation(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	for (const int Mode : { 0, 1, 2 })
	{
		const bool ReRegister = Mode == 1;
		auto Old = std::make_shared<FGate>();
		Old->OnlyFirst = Mode == 0;
		FWorldStreaming3d Stream(Pool, KWorld, {}, KBudget);
		MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, Old)));
		MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Until([&] { return Old->Started == 1; }));
		MAHO_TEST_CHECK(Context, !Stream.Unregister(A));
		Stream.Cancel();
		MAHO_TEST_CHECK(Context, Stream.GetStats().InFlight.Bytes == 4);
		auto New = std::make_shared<FGate>(true);
		if (ReRegister)
		{
			MAHO_TEST_REQUIRE(Context, Stream.Unregister(A) && Stream.Register(Cell(A, New)));
		}
		else if (Mode == 2)
		{
			auto Content = Cell(A, New).Content;
			++Content.Version;
			MAHO_TEST_REQUIRE(Context, Stream.UpdateContent(A, Content));
		}
		MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(1) == E::Committed);
		const auto Current = Stream.Acquire(A);
		MAHO_TEST_REQUIRE(Context, Current && Current->Ticket.Request == 2);
		MAHO_TEST_CHECK(Context, Current->Ticket.Registration == (ReRegister ? 2u : 1u));
		MAHO_TEST_CHECK(Context, Current->Ticket.Version == (Mode == 2 ? 2u : 1u));
		Old->Released = true;
		MAHO_TEST_REQUIRE(Context, Until([&] { return Stream.Pump() == E::Idle && Stream.GetStats().Stale == 1; }));
		MAHO_TEST_CHECK(Context, Old->SawCancel && Stream.Acquire(A) == Current);
		MAHO_TEST_CHECK(Context, Current->Bytes()[0] == std::byte{2} && Stream.GetStats().Bytes() == 4);
	}
	auto Shutdown = std::make_shared<FGate>(false, true);
	{
		FWorldStreaming3d Stream(Pool, KWorld, {}, KBudget);
		MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, Shutdown)));
		MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Until([&] { return Shutdown->Started == 1; }));
	}
	MAHO_TEST_CHECK(Context, Shutdown->SawCancel);
}

void CheckDependencies(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	auto Source = std::make_shared<FGate>(true);
	auto Budget = KBudget;
	Budget.MaxInFlight = 1;
	FWorldStreaming3d Stream(Pool, KWorld, {}, Budget);
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, Source, { D, D })));
	MAHO_TEST_CHECK(Context, Stream.Request(1, Range(0, 0)) == E::MissingDependency);
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(B, Source, { D }, -1)));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(C, Source, {}, 1)));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(D, Source, { B }, 9)));
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 9)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(1) == E::Committed);
	MAHO_TEST_REQUIRE(Context, Source->Calls.size() == 4);
	const std::array Expected{ D, B, A, C };
	for (std::size_t I = 0; I < Expected.size(); ++I)
	{
		MAHO_TEST_CHECK(Context, Source->Calls[I].Key == Expected[I]);
	}
	MAHO_TEST_REQUIRE(Context, Stream.Request(2, Range(0, 0)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Stream.Commit(2) == E::Committed);
	MAHO_TEST_CHECK(Context, Stream.IsResident(B) && Stream.IsResident(D) && !Stream.IsResident(C));
	MAHO_TEST_CHECK(Context, Stream.GetStats().Loads == 4);
	MAHO_TEST_REQUIRE(Context, Stream.Request(3, {}) == E::Accepted && Stream.Commit(3) == E::Committed);
	MAHO_TEST_CHECK(Context, Stream.GetStats().Bytes() == 0);

	// Drop the highest priority consumer while a shared read is in flight.
	auto Hold = std::make_shared<FGate>();
	FWorldStreaming3d Rerank(Pool, KWorld, {}, Budget);
	MAHO_TEST_REQUIRE(Context, Rerank.Register(Cell(A, Hold, {}, -9)));
	MAHO_TEST_REQUIRE(Context, Rerank.Register(Cell(B, Source, { A, D }, -1)));
	MAHO_TEST_REQUIRE(Context, Rerank.Register(Cell(C, Source, { A }, 0)));
	MAHO_TEST_REQUIRE(Context, Rerank.Register(Cell(D, Source, {}, 1)));
	MAHO_TEST_REQUIRE(Context, Rerank.Request(1, Range(4, 12)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Until([&] { return Hold->Started == 1; }));
	MAHO_TEST_REQUIRE(Context, Rerank.Request(2, Range(9, 12)) == E::Accepted);
	Hold->Released = true;
	MAHO_TEST_REQUIRE(Context, Rerank.Wait() == E::Ready && Rerank.Commit(2) == E::Committed);
	MAHO_TEST_REQUIRE(Context, Source->Calls.size() == 6);
	MAHO_TEST_CHECK(Context, Source->Calls[4].Key == C && Source->Calls[5].Key == D);
	MAHO_TEST_CHECK(Context, !Hold->SawCancel && Hold->Started == 1);
}

void CheckFiles(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	namespace fs = std::filesystem;
	const auto Dir = fs::temp_directory_path() / ("maho_xyz_" +
		std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	MAHO_TEST_REQUIRE(Context, fs::create_directory(Dir));
	const auto Path = Dir / L"单元.bin";
	struct FCleanup
	{
		fs::path File;
		~FCleanup()
		{
			std::error_code Error;
			fs::remove(File, Error);
			fs::remove(File.parent_path(), Error);
		}
	} Cleanup{ Path };
	{
		std::ofstream File(Path, std::ios::binary);
		MAHO_TEST_REQUIRE(Context, File.write("ab\0z", 4));
	}
	auto FileSource = std::make_shared<FStreamFile3d>(Path);
	FWorldStreaming3d Stream(Pool, KWorld, {}, KBudget);
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, FileSource)));
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(1) == E::Committed);
	const auto Old = Stream.Acquire(A);
	MAHO_TEST_REQUIRE(Context, Old && std::memcmp(Old->Bytes().data(), "ab\0z", 4) == 0);

	struct FBad final : IStreamSource3d
	{
		std::atomic<bool> Delay{};
		FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
			std::span<std::byte>, const std::atomic<bool>&) const override
		{
			if (!Until([&] { return !Delay.load(); }))
			{
				return {};
			}
			switch (Ticket.Version)
			{
			case 5: ++Ticket.World.Low; break;
			case 6: ++Ticket.Key.Z; break;
			case 7: ++Ticket.Request; break;
			case 8: ++Ticket.Registration; break;
			case 9: ++Ticket.Version; break;
			default: throw std::runtime_error("source");
			}
			return { Ticket, Output.size() };
		}
	};
	auto Bad = std::make_shared<FBad>();
	for (std::uint64_t Version = 2; Version <= 10; ++Version)
	{
		auto Content = Cell(A, FileSource).Content;
		Content.Version = Version;
		switch (Version)
		{
		case 2: ++Content.Bytes; break;
		case 3: --Content.Bytes; break;
		case 4: Content.Source = std::make_shared<FStreamFile3d>(Dir / "missing"); break;
		default: Content.Source = Bad; break;
		}
		MAHO_TEST_REQUIRE(Context, Stream.UpdateContent(A, Content));
		MAHO_TEST_REQUIRE(Context, Stream.Request(2, Range(0, 0)) == E::Accepted);
		MAHO_TEST_CHECK(Context, Stream.Wait() == E::SourceFailed);
		MAHO_TEST_CHECK(Context, Stream.Acquire(A) == Old && Stream.GetRevision() == 1);
		MAHO_TEST_CHECK(Context, Stream.GetChanges().size() == 1 && Stream.GetStats().Bytes() == 4);
	}
	MAHO_TEST_CHECK(Context, Stream.GetStats().Failures == 9);

	// A successful dependency and a failed root must leave the entire previous revision intact.
	Bad->Delay = true;
	auto Gate = std::make_shared<FGate>(true);
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(C, Gate)));
	auto Broken = Cell(B, Bad, { C });
	Broken.Content.Version = 9;
	MAHO_TEST_REQUIRE(Context, Stream.Register(Broken));
	MAHO_TEST_REQUIRE(Context, Stream.Request(2, Range(4, 4)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Until([&]
	{
		return Stream.Pump() == E::Pending && Stream.GetStats().Prepared.Entries == 1;
	}));
	Bad->Delay = false;
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::SourceFailed);
	MAHO_TEST_REQUIRE(Context, Until([&] { return Stream.Pump() == E::Idle && Stream.GetStats().Bytes() == 4; }));
	MAHO_TEST_CHECK(Context, Stream.Acquire(A) == Old && !Stream.Acquire(B) && !Stream.Acquire(C));
	MAHO_TEST_CHECK(Context, Stream.GetRevision() == 1 && Stream.GetChanges()[0].After == Old->Ticket);
}

void CheckStreaming(Test::FCaseContext& Context)
{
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
	CheckXY(Context);
	CheckOrder(Context, *Pool, false);
	CheckOrder(Context, *Pool, true);
	CheckCancellation(Context, *Pool);
	CheckDependencies(Context, *Pool);
	CheckFiles(Context, *Pool);
}
} // namespace

MAHO_TEST_CASE("World.Streaming3d", CheckStreaming)

namespace
{
constexpr auto KPriority = EStreamSelectionType::ByPriority;

void CheckSelection(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	auto Source = std::make_shared<FGate>(true);
	FWorldStreaming3d Stream(Pool, KWorld, {}, { 8, 2, 8, 2, 100 });
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, Source)));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(B, Source, { C }, -2)));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(C, Source, { B })));
	MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(D, Source, { B, A }, -3)));
	MAHO_TEST_CHECK(Context, Stream.Request(1, Range(0, 12)) == E::TooLarge);
	MAHO_TEST_CHECK(Context, Stream.Request(1, Range(12, 12), KPriority) == E::TooLarge);
	MAHO_TEST_REQUIRE(Context, Stream.GetDeferrals().size() == 1);
	MAHO_TEST_CHECK(Context, Stream.GetDeferrals()[0].Reason == EStreamDeferralType::OversizedClosure);
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
	MAHO_TEST_CHECK(Context, Stream.Request(1, Range(0, 12)) == E::TooLarge);
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(1) == E::Committed);
	MAHO_TEST_CHECK(Context, Stream.Request(2, Range(0, 12), KPriority) == E::NeedsUnload);
	MAHO_TEST_CHECK(Context, Stream.IsResident(A) && Stream.GetStats().Loads == 1);
	MAHO_TEST_REQUIRE(Context, Stream.Request(2, {}, KPriority, false) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Stream.Commit(2) == E::Committed);
	MAHO_TEST_CHECK(Context, !Stream.IsResident(A));
	const std::array Regions{ Range(0, 12)[0], Range(4, 9)[0] };
	MAHO_TEST_REQUIRE(Context, Stream.Request(3, Regions, KPriority) == E::Accepted);
	const auto Plan = Stream.GetPlanStats();
	MAHO_TEST_CHECK(Context, Plan.Roots == 4 && Plan.Hits == 6 && Plan.Selected == 2);
	const auto Deferred = Stream.GetDeferrals();
	MAHO_TEST_REQUIRE(Context, Deferred.size() == 2);
	MAHO_TEST_CHECK(Context, Deferred[0].Key == D && Deferred[0].Reason == EStreamDeferralType::OversizedClosure);
	MAHO_TEST_CHECK(Context, Deferred[1].Key == A && Deferred[1].Reason == EStreamDeferralType::RemainingBudget);
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(3) == E::Committed);
	MAHO_TEST_CHECK(Context, !Stream.IsResident(A) && !Stream.IsResident(D));
	MAHO_TEST_CHECK(Context, Stream.IsResident(B) && Stream.IsResident(C));

	// Shared dependency counted once, a count limit independent of byte capacity.
	FWorldStreaming3d Shared(Pool, KWorld, {}, { 100, 3, 8, 2, 0 });
	MAHO_TEST_REQUIRE(Context, Shared.Register(Cell(A, Source, { D })));
	MAHO_TEST_REQUIRE(Context, Shared.Register(Cell(B, Source, { D })));
	MAHO_TEST_REQUIRE(Context, Shared.Register(Cell(C, Source, { D }, -1)));
	MAHO_TEST_REQUIRE(Context, Shared.Register(Cell(D, Source)));
	MAHO_TEST_REQUIRE(Context, Shared.Request(1, Range(0, 9), KPriority) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Shared.Wait() == E::Ready && Shared.Commit(1) == E::Committed);
	MAHO_TEST_CHECK(Context, Shared.IsResident(A) && !Shared.IsResident(B) && Shared.IsResident(C) && Shared.IsResident(D));
	MAHO_TEST_REQUIRE(Context, Shared.GetDeferrals().size() == 1);
	MAHO_TEST_CHECK(Context, Shared.GetDeferrals()[0].Reason == EStreamDeferralType::RemainingBudget);
	MAHO_TEST_CHECK(Context, Shared.GetStats().Loads == 3 && Shared.GetStats().PeakBacklog == 1);
	MAHO_TEST_REQUIRE(Context, Shared.Request(2, Range(9, 9), KPriority) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Shared.Commit(2) == E::Committed);
	MAHO_TEST_CHECK(Context, Shared.GetStats().Resident.Bytes == 8 && Shared.IsResident(D));

	// Budget alone permits one root. Region priority outranks cell priority, then use XYZ distance and key.
	FWorldStreaming3d Single(Pool, KWorld, {}, { 7, 16, 4, 1, 0 });
	MAHO_TEST_REQUIRE(Context, Single.Register(Cell(A, Source)));
	MAHO_TEST_REQUIRE(Context, Single.Register(Cell(B, Source)));
	MAHO_TEST_REQUIRE(Context, Single.Register(Cell(C, Source, {}, -1)));
	auto NearB = Range(0, 4)[0];
	NearB.Focus.Z = 3;
	NearB.Priority = -1;
	const auto All = Range(0, 9)[0];
	MAHO_TEST_REQUIRE(Context, Single.Request(1, std::array{ All, NearB }, KPriority) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Single.Wait() == E::Ready && Single.Commit(1) == E::Committed);
	MAHO_TEST_CHECK(Context, Single.IsResident(B));
	MAHO_TEST_REQUIRE(Context, Single.Request(2, {}) == E::Accepted && Single.Commit(2) == E::Committed);
	NearB.Focus.Z = 2;
	MAHO_TEST_REQUIRE(Context, Single.Request(3, std::array{ NearB, All }, KPriority) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Single.Wait() == E::Ready && Single.Commit(3) == E::Committed);
	MAHO_TEST_CHECK(Context, Single.IsResident(A));
}

void CheckReaders(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	auto Source = std::make_shared<FGate>(true);
	std::shared_ptr<const FStreamPayload3d> Surviving;
	{
		FWorldStreaming3d Stream(Pool, KWorld, {}, { 8, 2, 8, 2, 0 });
		MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(A, Source)));
		MAHO_TEST_REQUIRE(Context, Stream.Register(Cell(B, Source)));
		MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(1) == E::Committed);
		auto Old = Stream.Acquire(A);
		auto Another = Old;
		auto Next = Cell(A, Source).Content;
		++Next.Version;
		MAHO_TEST_REQUIRE(Context, Stream.UpdateContent(A, Next));
		MAHO_TEST_REQUIRE(Context, Stream.Request(2, Range(0, 0)) == E::Accepted);
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(2) == E::Committed);
		MAHO_TEST_REQUIRE(Context, Stream.GetChanges().size() == 1 && Old);
		MAHO_TEST_CHECK(Context, Stream.GetChanges()[0].Before == Old->Ticket);
		MAHO_TEST_CHECK(Context, Stream.GetChanges()[0].After.Version == 2);
		MAHO_TEST_CHECK(Context, Old->Bytes()[0] == std::byte{1} && Stream.GetStats().Readers.Bytes == 4);
		MAHO_TEST_REQUIRE(Context, Stream.Request(3, Range(0, 4)) == E::Accepted);
		Old.reset();
		MAHO_TEST_CHECK(Context, Stream.Commit(3) == E::BlockedByReaders);
		MAHO_TEST_CHECK(Context, Stream.Wait() == E::BlockedByReaders && Stream.GetStats().Backlog == 1);
		MAHO_TEST_CHECK(Context, Stream.GetStats().Readers.Entries == 1 && Stream.GetRevision() == 2);
		std::thread Reader([Pinned = std::move(Another)]() mutable { Pinned.reset(); });
		Reader.join();
		MAHO_TEST_CHECK(Context, Stream.GetStats().Readers.Bytes == 0);
		MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready && Stream.Commit(3) == E::Committed);
		Surviving = Stream.Acquire(A);
		MAHO_TEST_REQUIRE(Context, Stream.Request(4, {}) == E::Accepted && Stream.Commit(4) == E::Committed);
		MAHO_TEST_CHECK(Context, Stream.GetStats().Readers.Bytes == 4 && !Stream.Acquire(A));
		MAHO_TEST_CHECK(Context, Stream.GetStats().PeakEntries == 2 && Stream.GetStats().PeakBytes == 8);
	}
	MAHO_TEST_REQUIRE(Context, Surviving && Surviving->Ticket.Version == 2);
	MAHO_TEST_CHECK(Context, Surviving->Bytes()[0] == std::byte{2});
}

void CheckPressure(Test::FCaseContext& Context, FWorkerPool& Pool)
{
	auto Hold = std::make_shared<FGate>();
	auto One = Cell(A, Hold);
	One.Content.ScratchBytes = 4;
	FWorldStreaming3d Stream(Pool, KWorld, {}, { 8, 2, 8, 2, 0 });
	MAHO_TEST_REQUIRE(Context, Stream.Register(One));
	auto Huge = Cell(B, Hold);
	Huge.Content.ScratchBytes = (std::numeric_limits<std::size_t>::max)();
	MAHO_TEST_REQUIRE(Context, Stream.Register(Huge));
	MAHO_TEST_CHECK(Context, Stream.Request(1, Range(4, 4)) == E::TooLarge);
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
	MAHO_TEST_REQUIRE(Context, Until([&] { return Hold->Started == 1; }));
	Stream.Cancel();
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Range(0, 0)) == E::Accepted);
	MAHO_TEST_CHECK(Context, Stream.GetStats().ScratchBytes == 4 && Stream.GetStats().Bytes() == 8);
	MAHO_TEST_CHECK(Context, Stream.GetStats().Backlog == 1 && Stream.Pump() == E::Pending);
	Hold->Released = true;
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == E::Ready);
	MAHO_TEST_CHECK(Context, Stream.GetStats().Stale == 1 && Stream.GetStats().Cancelled == 1);
	MAHO_TEST_CHECK(Context, Stream.GetStats().Prepared.Bytes == 4 && Stream.GetStats().ScratchBytes == 0);
	MAHO_TEST_REQUIRE(Context, Stream.Commit(1) == E::Committed);
	MAHO_TEST_CHECK(Context, Stream.GetStats().PeakBytes == 8 && Stream.GetStats().PeakInFlight == 1);
	MAHO_TEST_CHECK(Context, Stream.GetStats().Reloads == 1 && Stream.Acquire(A)->Ticket.Request == 2);
}

void CheckBudget(Test::FCaseContext& Context)
{
	FWorkerPool Pool(2);
	CheckSelection(Context, Pool);
	CheckReaders(Context, Pool);
	CheckPressure(Context, Pool);
}
} // namespace

MAHO_TEST_CASE("World.StreamingBudget", CheckBudget)
