/// @file Driver-owned stress with a bounded simulated backend. Durations are host costs only.
#include "TestFramework.h"
#include <Runtime/ComputeGraph.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

namespace
{
using namespace Maho;
using Test::FCaseContext;
using FClock = std::chrono::steady_clock;

struct FCell
{
	explicit FCell(unsigned Value) : Number(Value) { ++Live; }
	~FCell() { --Live; }

	unsigned Number;
	static inline std::atomic<int> Live{ 0 };
};

using FWord = std::shared_ptr<FCell>;
constexpr unsigned Transform(unsigned X) { return 3u * X + 7u; }

struct FJob
{
	FWord In, Out;
	std::uint64_t Key;
};

struct FControlled final : IComputeBackend
{
	struct FSlot
	{
		FComputeTicket Ticket;
		std::weak_ptr<FCell> In, Out;
		unsigned Delay = 0;
		bool bStale = false;
	};

	std::array<FSlot, 2> Slots{};
	bool bFair = false, bLose = false, bInvalid = false;
	std::size_t Offers = 0, Granted = 0, Retired = 0, Busy = 0, Late = 0, Polls = 0;
	std::size_t Reordered = 0, SharedGrants = 0, ShortAt = 0;
	std::uint64_t High = 0;

	EComputeAdmission TrySubmit(FComputeTicket Ticket, const FComputeOperation& Op) noexcept override
	{
		++Offers;
		const auto* Job = Op.Get<FJob>();
		if (!Job || !Ticket.IsValid()) { bInvalid = true; return EComputeAdmission::Invalid; }
		for (auto& Slot : Slots)
		{
			if (Slot.Ticket.IsValid()) { continue; }
			++Granted;
			// A separate stream uses the other slot on every poll. Count the competing
			// grants separately so this traffic cannot inflate the reported short position.
			const bool Independent = bFair && Job->In->Number == 0;
			if (bFair && !Independent) { ++SharedGrants; }
			const auto Delay = bFair ? (Independent || SharedGrants == 1 ? 0u : 1u)
				: (Job->In->Number % 2 == 0 ? 1u : 7u);
			Slot = { Ticket, Job->In, Job->Out, Delay, !bFair && Granted % 5 == 0 };
			if (bFair && Job->Key == 2) { ShortAt = SharedGrants; }
			return EComputeAdmission::Accepted;
		}
		++Busy;
		return EComputeAdmission::Busy;
	}

	FComputeResult Poll(FComputeTicket Ticket, bool) noexcept override
	{
		++Polls;
		for (auto& Slot : Slots)
		{
			if (Slot.Ticket != Ticket) { continue; }
			auto In = Slot.In.lock(), Out = Slot.Out.lock();
			if (!In || !Out) { bInvalid = true; return { Ticket, EComputeStatus::Failed }; }
			if (Slot.bStale)
			{
				Slot.bStale = false;
				++Late;
				return { { Ticket.Generation + 1, Ticket.Sequence }, EComputeStatus::Succeeded };
			}
			if (Slot.Delay) { --Slot.Delay; return {}; }
			// Even cancelled or failed jobs can write their private output before retiring.
			Out->Number = Transform(In->Number);
			Slot = {};
			if (Ticket.Sequence < High) { ++Reordered; }
			else { High = Ticket.Sequence; }
			++Retired;
			if (bLose) { return { Ticket, EComputeStatus::DeviceLost }; }
			return { Ticket, !bFair && In->Number % 23 == 0 ? EComputeStatus::Failed : EComputeStatus::Succeeded };
		}
		bInvalid = true;
		return { Ticket, EComputeStatus::Failed };
	}
};

const FGraphFormat HostFormat{ 1, sizeof(unsigned), {}, 0 };

FGraphValue Key(std::uint64_t Object) { return { Object, 1, 1, 1, 1, 0, 1 }; }

FGraphReplica Cell(FGraphTarget Target, unsigned Number)
{
	return { std::move(Target), FComputeOperation::Make(std::make_shared<FCell>(Number)), sizeof(unsigned) };
}

bool Contains(const FGraphReplica& Value, unsigned Expected)
{
	const auto* Ptr = Value.Storage.Get<FWord>();
	return Ptr && *Ptr && (*Ptr)->Number == Expected;
}

FGraphImplementation Step(const FGraphFormat& In, const FGraphFormat& Out)
{
	FGraphImplementation Impl;
	Impl.Revision = 1;
	Impl.Inputs = { { 1, In } };
	Impl.Outputs = { { 1, Out } };
	if (In != Out) { Impl.Execution = EGraphExecution::Transfer; }
	else
	{
		Impl.Operation = Impl.Contract = 1;
		Impl.Backend = In.Backend;
		Impl.Generation = In.Generation;
		if (In.Generation) { Impl.Execution = EGraphExecution::Device; }
	}
	Impl.Prepare = [Mode = Impl.Execution](const FGraphInvocation& Call, std::span<const FGraphReplica> Inputs,
		std::span<const FGraphTarget> Outputs)
	{
		FGraphWork Work;
		Work.Outputs.push_back(Cell(Outputs[0], 0));
		FJob Job{ *Inputs[0].Storage.Get<FWord>(), *Work.Outputs.front().Storage.Get<FWord>(), Call.Outputs[0].Object };
		if (Mode == EGraphExecution::Device) { Work.Device = FComputeOperation::Make(Job); }
		else if (Mode == EGraphExecution::Transfer) { Job.Out->Number = Job.In->Number; }
		else
		{
			Work.Cpu = [Job](FTaskBuilder& B)
			{
				return [Source = B.Read(Job.In->Number), Target = B.Write(Job.Out->Number)]
				{
					*Target = Transform(*Source);
				};
			};
		}
		return Work;
	};
	return Impl;
}

FGraphRequest Pair(const FGraphFormat& Device, unsigned Id)
{
	FGraphRequest R;
	R.Values = { Key(1), Key(2), Key(3), Key(4) };
	R.Sources = { Cell({ 0, Device }, Id), Cell({ 1, HostFormat }, Id + 17u) };
	R.Tasks = { { 1, 1, { 0 }, { 2 }, {}, Device.Backend }, { 1, 1, { 1 }, { 3 }, {}, "CPU" } };
	R.Targets = { { 2, HostFormat }, { 3, HostFormat } };
	R.Implementations = { Step(Device, Device), Step(HostFormat, HostFormat), Step(Device, HostFormat) };
	return R;
}

void Pressure(FCaseContext& Context)
{
	FControlled Device;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.ComputeCapacity = 4;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	const unsigned Count = Runtime.GetCommandLine().Has("pressure-long") ? 100000u : 10000u;
	std::vector<FComputeTicket> Expected(Count + 1);
	std::vector<unsigned> Seen(Count + 1);
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	std::uint64_t Frame = 0;
	Runtime.GetTaskSystem()->Advance(++Frame);
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Test", Device));
	const FGraphFormat G{ 1, sizeof(unsigned), "Test", Host->FindBackend("Test") };
	unsigned Submitted = 0, Done = 0, Failed = 0, Cancelled = 0, Rejected = 0;
	const auto Driver = std::this_thread::get_id();
	const auto Start = FClock::now();
	while (Submitted < Count || Graphs.InFlight())
	{
		while (Submitted < Count && Graphs.InFlight() < Config.ComputeCapacity)
		{
			const auto Id = Submitted + 1;
			const bool Fail = Id % 23 == 0;
			const bool Cancel = !Fail && Id % 19 == 0;
			auto R = Pair(G, Id);
			const auto Original = R.Sources;
			auto Offer = Graphs.Submit(std::move(R), [&, Original, Id, Fail, Cancel](FGraphResult Result)
			{
				++Done;
				MAHO_TEST_CHECK(Context, Driver == std::this_thread::get_id() && ++Seen[Id] == 1);
				MAHO_TEST_CHECK(Context, Expected[Id].IsValid() && Result.Ticket == Expected[Id]);
				MAHO_TEST_CHECK(Context, Contains(Original[0], Id) && Contains(Original[1], Id + 17u));
				if (Fail || Cancel)
				{
					MAHO_TEST_CHECK(Context, Result.Status == (Fail ? EComputeStatus::Failed : EComputeStatus::Cancelled));
					MAHO_TEST_CHECK(Context, Result.Outputs.empty());
					if (Fail) { ++Failed; }
					else { ++Cancelled; }
					return;
				}
				MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded && Result.CpuTasks == 1
					&& Result.DeviceTasks == 1 && Result.Transfers == 1 && Result.TransferBytes == sizeof(unsigned));
				MAHO_TEST_CHECK(Context, Result.Outputs.size() == 2 && Contains(Result.Outputs[0], Transform(Id))
					&& Contains(Result.Outputs[1], Transform(Id + 17u)));
			});
			MAHO_TEST_REQUIRE(Context, Offer.Admission == EComputeAdmission::Accepted && Offer.Ticket.IsValid());
			Expected[Id] = Offer.Ticket;
			++Submitted;
			if (Cancel) { MAHO_TEST_REQUIRE(Context, Graphs.Cancel(Offer.Ticket) && !Graphs.Cancel(Offer.Ticket)); }
			if (Submitted % 128 == 0) { Runtime.GetTaskSystem()->Advance(++Frame); }
		}
		if (Graphs.InFlight() == Config.ComputeCapacity && Rejected < Count / 10)
		{
			const auto Extra = Graphs.Submit(Pair(G, 1), [&](FGraphResult) { MAHO_TEST_CHECK(Context, false); });
			MAHO_TEST_REQUIRE(Context, Extra.Admission == EComputeAdmission::Busy && !Extra.Ticket.IsValid());
			++Rejected;
		}
		Host->Pump();
		MAHO_TEST_REQUIRE(Context, FClock::now() - Start < std::chrono::seconds(90));
	}
	Host->Drain();
	MAHO_TEST_CHECK(Context, Done == Count && Failed == Count / 23 && Cancelled == Count / 19 - Count / (19 * 23));
	for (unsigned I = 1; I <= Count; ++I) { MAHO_TEST_CHECK(Context, Seen[I] == 1); }
	MAHO_TEST_CHECK(Context, Device.Granted == Device.Retired && !Device.bInvalid && Device.Late
		&& Device.Busy && Device.Reordered && Rejected && !FCell::Live.load());
	std::printf("pressure requests=%u delivered=%u cancelled=%u failed=%u rejected=%u accepted_jobs=%zu "
		"retired_jobs=%zu busy=%zu wrong_ticket=%zu reordered=%zu polls=%zu elapsed_ms=%.3f\n",
		Submitted, Done, Cancelled, Failed, Rejected, Device.Granted, Device.Retired, Device.Busy,
		Device.Late, Device.Reordered, Device.Polls, std::chrono::duration<double, std::milli>(FClock::now() - Start).count());

	Device.bLose = true;
	unsigned Completions = 0;
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(Pair(G, 1), [&](FGraphResult Result)
	{
		++Completions;
		MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::DeviceLost && Result.Outputs.empty());
	}).Ticket.IsValid());
	Host->Drain();
	MAHO_TEST_CHECK(Context, !Host->FindBackend("Test") && Completions == 1);
	Registration.Reset();
	Device.bLose = false;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Test", Device));
	auto Fresh = G;
	Fresh.Generation = Host->FindBackend("Test");
	MAHO_TEST_REQUIRE(Context, Fresh.Generation && Fresh.Generation != G.Generation);
	MAHO_TEST_CHECK(Context, Graphs.Submit(Pair(G, 1), [&](FGraphResult) { ++Completions; }).Error == EGraphError::Stale);
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(Pair(Fresh, 1), [&](FGraphResult Result)
	{
		++Completions;
		MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded && Result.Outputs.size() == 2
			&& Contains(Result.Outputs[0], Transform(1)) && Contains(Result.Outputs[1], Transform(18)));
	}).Ticket.IsValid());
	Host->CloseAndDrain();
	MAHO_TEST_CHECK(Context, !Host->InFlight() && !Graphs.InFlight() && Completions == 2);
	Registration.Reset();
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, Device.Granted == Device.Retired && !Device.bInvalid && !FCell::Live.load());
}

void CancelBlocked(FCaseContext& Context, ICompute& Host, FControlled& Device, const FGraphFormat& G)
{
	auto& Graphs = Host.Graphs();
	Device = {};
	FGraphRequest Holder;
	Holder.Values = { Key(1), Key(2) };
	Holder.Sources.push_back(Cell({ 0, G }, 1)); // the owner stays active for seven pending polls
	Holder.Implementations.push_back(Step(G, G));
	Holder.Tasks.push_back({ 1, 1, { 0 }, { 1 } });
	Holder.Targets.push_back({ 1, G });
	auto Wide = Holder;
	for (unsigned I = 2; I <= 64; ++I)
	{
		Wide.Values.push_back(Key(I + 1));
		Wide.Tasks.push_back({ 1, 1, { 0 }, { I } });
		Wide.Targets.push_back({ I, G });
	}
	FGraphResult A, B, C;
	unsigned Calls = 0;
	const auto Occupied = Graphs.Submit(Holder, [&](FGraphResult In) { ++Calls; A = std::move(In); });
	const auto Blocked = Graphs.Submit(Wide, [&](FGraphResult In) { ++Calls; B = std::move(In); });
	MAHO_TEST_REQUIRE(Context, Occupied.Ticket.IsValid() && Blocked.Ticket.IsValid() && Device.Granted == 1);
	MAHO_TEST_REQUIRE(Context, Graphs.Cancel(Blocked.Ticket));
	Host.Pump();
	MAHO_TEST_REQUIRE(Context, Calls == 1 && B.Ticket == Blocked.Ticket && B.Status == EComputeStatus::Cancelled
		&& B.Outputs.empty() && !B.DeviceTasks && Graphs.InFlight() == 1 && !Device.Retired);
	const auto Retry = Graphs.Submit(Holder, [&](FGraphResult In) { ++Calls; C = std::move(In); });
	MAHO_TEST_REQUIRE(Context, Retry.Ticket.IsValid() && !Graphs.Cancel(Blocked.Ticket) && Graphs.Cancel(Occupied.Ticket));
	Host.Pump();
	MAHO_TEST_CHECK(Context, Calls == 1 && Device.Granted == 1 && !Device.Retired);
	Host.Drain();
	MAHO_TEST_CHECK(Context, Calls == 3 && A.Ticket == Occupied.Ticket && A.Status == EComputeStatus::Cancelled
		&& A.Outputs.empty() && A.DeviceTasks == 1);
	MAHO_TEST_CHECK(Context, C.Ticket == Retry.Ticket && C.Status == EComputeStatus::Succeeded && C.DeviceTasks == 1
		&& C.Outputs.size() == 1 && Contains(C.Outputs[0], Transform(1)) && Contains(Holder.Sources[0], 1));
	MAHO_TEST_CHECK(Context, Device.Granted == 2 && Device.Retired == 2 && !Device.bInvalid && !Device.Busy);
}

void ExerciseQueues(FCaseContext& Context, bool Concurrent)
{
	FControlled Device;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = Concurrent ? 3 : 2;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Test", Device));
	const FGraphFormat G{ 1, sizeof(unsigned), "Test", Host->FindBackend("Test") };
	const bool Long = Runtime.GetCommandLine().Has("pressure-long");
	// One warmup, then increasing widths. Every action and both graphs share one device
	// input. After the first grant each ticket needs exactly one pending poll before success.
	for (unsigned Width : { 8u, 64u, 256u, 1024u, 4096u })
	{
		if (Concurrent && Width != 64) { continue; }
		if (!Long && Width > 1024) { break; }
		Device = {};
		Device.bFair = true;
		FGraphRequest Wide;
		Wide.Values.push_back(Key(1));
		Wide.Sources.push_back(Cell({ 0, G }, Width));
		Wide.Implementations.push_back(Step(G, G));
		auto Short = Wide;
		Short.Values.push_back(Key(2));
		Short.Tasks.push_back({ 1, 1, { 0 }, { 1 } });
		Short.Targets.push_back({ 1, G });
		for (unsigned I = 1; I <= Width; ++I)
		{
			Wide.Values.push_back(Key(I + 2u));
			Wide.Tasks.push_back({ 1, 1, { 0 }, { I } });
			Wide.Targets.push_back({ I, G });
		}
		FGraphRequest Other;
		if (Concurrent)
		{
			Other = Wide;
			for (auto& Value : Other.Values) { Value.Object += Width + 2u; }
			Other.Sources[0] = Cell({ 0, G }, 0);
		}
		FGraphResult FanResult, ShortResult, OtherResult;
		unsigned FanCount = 0, ShortCount = 0, OtherCount = 0;
		const auto Start = FClock::now();
		const auto A = Graphs.Submit(Wide, [&](FGraphResult In) { ++FanCount; FanResult = std::move(In); });
		const auto B = Graphs.Submit(Short, [&](FGraphResult In) { ++ShortCount; ShortResult = std::move(In); });
		FGraphSubmission C;
		if (Concurrent)
		{
			C = Graphs.Submit(Other, [&](FGraphResult In) { ++OtherCount; OtherResult = std::move(In); });
			MAHO_TEST_REQUIRE(Context, C.Ticket.IsValid());
		}
		const auto Submitted = FClock::now();
		MAHO_TEST_REQUIRE(Context, A.Ticket.IsValid() && B.Ticket.IsValid() && Device.SharedGrants == 1);
		unsigned Pumps = 0;
		while (Graphs.InFlight() && Pumps < 4 * Width + 8)
		{
			Host->Pump();
			++Pumps;
		}
		const auto End = FClock::now();
		MAHO_TEST_REQUIRE(Context, !Host->InFlight() && !Graphs.InFlight() && !Device.bInvalid);
		MAHO_TEST_REQUIRE(Context, Device.SharedGrants == Width + 1 && Device.Granted == Device.Retired
			&& Device.Granted == Width + 1 + (Concurrent ? Width : 0u) && !Device.Busy);
		// The wide graph can fill the initial physical slot and acquire it once more
		// on the first sweep. The short graph must win the next available grant.
		MAHO_TEST_CHECK(Context, Device.ShortAt >= 2 && Device.ShortAt <= 3);
		if (Concurrent)
		{
			MAHO_TEST_CHECK(Context, OtherCount == 1 && OtherResult.Ticket == C.Ticket
				&& OtherResult.Status == EComputeStatus::Succeeded && OtherResult.Outputs.size() == Width);
			for (const auto& Out : OtherResult.Outputs) { MAHO_TEST_CHECK(Context, Contains(Out, Transform(0))); }
		}
		MAHO_TEST_CHECK(Context, FanCount == 1 && FanResult.Ticket == A.Ticket && FanResult.Outputs.size() == Width
			&& FanResult.Status == EComputeStatus::Succeeded && FanResult.DeviceTasks == Width);
		for (const auto& Out : FanResult.Outputs) { MAHO_TEST_CHECK(Context, Contains(Out, Transform(Width))); }
		MAHO_TEST_CHECK(Context, ShortCount == 1 && ShortResult.Ticket == B.Ticket && ShortResult.Outputs.size() == 1
			&& ShortResult.Status == EComputeStatus::Succeeded && Contains(ShortResult.Outputs[0], Transform(Width)));
		MAHO_TEST_CHECK(Context, Contains(Wide.Sources[0], Width));
		std::printf("%s width=%u short_grant=%zu grants=%zu polls=%zu pumps=%u submit_us=%.3f "
			"advance_us=%.3f total_us=%.3f\n", Concurrent ? "fairness_three" : "fairness",
			Width, Device.ShortAt, Device.Granted, Device.Polls, Pumps,
			std::chrono::duration<double, std::micro>(Submitted - Start).count(),
			std::chrono::duration<double, std::micro>(End - Submitted).count(),
			std::chrono::duration<double, std::micro>(End - Start).count());
	}

	if (!Concurrent)
	{
		CancelBlocked(Context, *Host, Device, G);
		if (Context.IsAborted()) { return; }
	}

	// Lossless synchronous layout conversions require no external work or device poll.
	for (unsigned Length : { 1u, 4u, 32u, 128u, 512u })
	{
		if (Concurrent || (!Long && Length > 128)) { break; }
		FGraphRequest R;
		R.Values = { Key(1) };
		R.Sources.push_back(Cell({ 0, HostFormat }, Length));
		auto From = HostFormat;
		for (unsigned I = 0; I < Length; ++I)
		{
			auto Next = From;
			++Next.Layout;
			R.Implementations.push_back(Step(From, Next));
			From = Next;
		}
		R.Targets.push_back({ 0, From });
		FGraphResult Done;
		unsigned Calls = 0, Pumps = 0;
		const auto Start = FClock::now();
		const auto Offer = Graphs.Submit(R, [&](FGraphResult In) { ++Calls; Done = std::move(In); });
		MAHO_TEST_REQUIRE(Context, Offer.Ticket.IsValid() && !Calls);
		while (Graphs.InFlight() && Pumps <= Length)
		{
			Host->Pump();
			++Pumps;
		}
		const auto End = FClock::now();
		MAHO_TEST_REQUIRE(Context, Calls == 1 && Done.Ticket == Offer.Ticket && Done.Status == EComputeStatus::Succeeded);
		// A one-wide synchronous chain may add one capacity window per sweep including
		// submission. Completion still belongs to a pump, never to the submit call.
		const auto Window = Config.ComputeCapacity + 1;
		const auto ExpectedPumps = (Length - 1) / Window;
		MAHO_TEST_CHECK(Context, Pumps == (ExpectedPumps ? ExpectedPumps : 1u));
		MAHO_TEST_CHECK(Context, Done.Transfers == Length && Done.TransferBytes == Length * sizeof(unsigned)
			&& !Done.CpuTasks && !Done.DeviceTasks && Done.Outputs.size() == 1 && Contains(Done.Outputs[0], Length));
		std::printf("transfers length=%u pumps=%u total_us=%.3f\n", Length, Pumps,
			std::chrono::duration<double, std::micro>(End - Start).count());
		if (Length == 4)
		{
			// Fill the physical ring with unrelated, delayed work. Both synchronous graphs
			// must still finish in one pump and see accurate graph counts inside callbacks.
			Device = {};
			unsigned Physical = 0, Synchronous = 0;
			for (unsigned I = 0; I < 2; ++I)
			{
				FJob Job{ std::make_shared<FCell>(1u), std::make_shared<FCell>(0u), 1 };
				const auto Ticket = Host->Submit(G.Generation, FComputeOperation::Make(std::move(Job)),
					[&](FComputeResult Result)
					{
						++Physical;
						MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded);
					});
				MAHO_TEST_REQUIRE(Context, Ticket.Ticket.IsValid());
			}
			for (unsigned I = 0; I < 2; ++I)
			{
				const auto Ticket = Graphs.Submit(R, [&](FGraphResult In)
				{
					MAHO_TEST_CHECK(Context, Graphs.InFlight() == 2 - Synchronous && In.Status == EComputeStatus::Succeeded
						&& In.Transfers == Length && In.Outputs.size() == 1 && Contains(In.Outputs[0], Length));
					++Synchronous;
				});
				MAHO_TEST_REQUIRE(Context, Ticket.Ticket.IsValid());
			}
			Host->Pump();
			MAHO_TEST_CHECK(Context, Synchronous == 2 && Physical == 0 && Host->InFlight() == 2);
			Host->Drain();
			MAHO_TEST_CHECK(Context, Physical == 2 && Synchronous == 2 && !Device.bInvalid);
		}
	}
	Registration.Reset();
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, !FCell::Live.load());
}

void Fairness(FCaseContext& Context)
{
	ExerciseQueues(Context, false);
	if (!Context.IsAborted()) { ExerciseQueues(Context, true); }
}

} // namespace

MAHO_TEST_CASE("Runtime.ComputePressure", Pressure)
MAHO_TEST_CASE("Runtime.ComputeFairness", Fairness)
