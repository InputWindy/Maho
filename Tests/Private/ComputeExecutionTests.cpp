/// @file Stable logical calls over real CPU tasks and a driver-controlled device.
#include "TestFramework.h"
#include <Runtime/ComputeGraph.h>
#include <Runtime/ComputeProfile.h>
#include <Runtime/EngineRuntime.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
using Test::FCaseContext;

using FWord = std::shared_ptr<int>;
const FGraphFormat KHost{ 1, sizeof(int), {}, 0 };

FGraphValue Key(std::uint64_t Object)
{
	return { Object, 1, 1, 1, 1, 0, 1 };
}

FGraphReplica Word(FGraphTarget Target, int Value)
{
	return { std::move(Target), FComputeOperation::Make(std::make_shared<int>(Value)), sizeof(int) };
}

int Read(const FGraphReplica& Replica)
{
	return **Replica.Storage.Get<FWord>();
}

struct FIncrement
{
	FWord Input, Output;
};

struct FDelayed final : IComputeBackend
{
	FComputeTicket Active{}, Stale{};
	EComputeStatus Status = EComputeStatus::Succeeded;
	EComputeAdmission Response = EComputeAdmission::Accepted;
	unsigned Wait = 0, Offers = 0;
	bool bCancelled = false, bInvalid = false;
	std::weak_ptr<int> Input, Output;

	EComputeAdmission TrySubmit(FComputeTicket Ticket, const FComputeOperation& Op) noexcept override
	{
		++Offers;
		if (Response != EComputeAdmission::Accepted) { return Response; }
		const auto* Work = Op.Get<FIncrement>();
		if (!Work) { return EComputeAdmission::Invalid; }
		if (Active.IsValid()) { return EComputeAdmission::Busy; }
		Input = Work->Input;
		Output = Work->Output;
		Active = Ticket;
		return EComputeAdmission::Accepted;
	}

	FComputeResult Poll(FComputeTicket Ticket, bool bCancel) noexcept override
	{
		bInvalid |= Ticket != Active || Input.expired() || Output.expired();
		bCancelled |= bCancel;
		if (Stale.IsValid())
		{
			return { std::exchange(Stale, FComputeTicket{}), EComputeStatus::Succeeded };
		}
		if (Wait)
		{
			--Wait;
			return {};
		}
		if (!bInvalid) { *Output.lock() = *Input.lock() + 1; }
		Active = {};
		return { Ticket, Status };
	}
};

FGraphImplementation Increment(const FGraphFormat& Format, unsigned& Preparations)
{
	FGraphImplementation Impl;
	Impl.Operation = Impl.Contract = Impl.Revision = 1;
	Impl.Inputs = Impl.Outputs = { { 1, Format } };
	Impl.Backend = Format.Backend;
	Impl.Generation = Format.Generation;
	const bool bCpu = Impl.Backend.empty();
	Impl.Execution = bCpu ? EGraphExecution::Cpu : EGraphExecution::Device;
	Impl.Prepare = [bCpu, &Preparations](const auto&, std::span<const FGraphReplica> Inputs,
		std::span<const FGraphTarget> Outputs)
	{
		++Preparations;
		FGraphWork Work;
		Work.Outputs.push_back(Word(Outputs.front(), 0));
		FIncrement Op{ *Inputs.front().Storage.Get<FWord>(), *Work.Outputs.front().Storage.Get<FWord>() };
		if (bCpu)
		{
			Work.Cpu = [Op](FTaskBuilder& B)
			{
				return [In = B.Read(*Op.Input), Out = B.Write(*Op.Output)] { *Out = *In + 1; };
			};
		}
		else { Work.Device = FComputeOperation::Make(Op); }
		return Work;
	};
	return Impl;
}

FGraphImplementation Transfer(const FGraphFormat& In, const FGraphFormat& Out)
{
	FGraphImplementation Impl;
	Impl.Inputs = { { 1, In } };
	Impl.Outputs = { { 1, Out } };
	Impl.Revision = 1;
	Impl.Execution = EGraphExecution::Transfer;
	Impl.Prepare = [](const auto&, std::span<const FGraphReplica> Inputs, std::span<const FGraphTarget> Outputs)
	{
		FGraphWork Work;
		Work.Outputs.push_back(Word(Outputs.front(), Read(Inputs.front())));
		return Work;
	};
	return Impl;
}

FGraphRequest One(const FGraphFormat& Format, unsigned& Prepared)
{
	FGraphRequest R;
	R.Values = { Key(1), Key(2) };
	R.Sources = { Word({ 0, Format }, 40) };
	R.Targets = { { 1, Format } };
	R.Implementations = { Increment(Format, Prepared) };
	R.Tasks = { { 1, 1, { 0 }, { 1 } } };
	return R;
}

void Execution(FCaseContext& Context)
{
	unsigned Prepared = 0, Delivered = 0;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	const auto Driver = std::this_thread::get_id();
	auto R = One(KHost, Prepared);
	const auto Callback = [&](FGraphResult Result)
	{
		++Delivered;
		MAHO_TEST_CHECK(Context, std::this_thread::get_id() == Driver);
		MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded && Result.CpuTasks == 2);
		MAHO_TEST_CHECK(Context, Result.Outputs.size() == 1 && Read(Result.Outputs[0]) == 42);
		MAHO_TEST_CHECK(Context, Graphs.Submit(R, [](FGraphResult) {}).Admission == EComputeAdmission::Busy);
		MAHO_TEST_CHECK(Context, Host->Pump() == 0 && !Graphs.Cancel(Result.Ticket));
	};
	MAHO_TEST_CHECK(Context, Graphs.Submit(R, Callback).Admission == EComputeAdmission::Unavailable);
	auto& Tasks = *Runtime.GetTaskSystem();
	Tasks.Advance(1);
	FGraphSubmission Other;
	std::thread Worker([&] { Other = Graphs.Submit(R, Callback); });
	Worker.join();
	MAHO_TEST_CHECK(Context, Other.Admission == EComputeAdmission::Unavailable);
	MAHO_TEST_CHECK(Context, Graphs.Submit(R, {}).Admission == EComputeAdmission::Invalid);
	MAHO_TEST_CHECK(Context, Prepared == 0 && Delivered == 0);
	R.Values.push_back(Key(3));
	R.Tasks.insert(R.Tasks.begin(), FGraphTask{ 1, 1, { 1 }, { 2 } });
	R.Targets[0].Value = 2;
	const auto Submission = Graphs.Submit(R, Callback);
	MAHO_TEST_REQUIRE(Context, Submission.Admission == EComputeAdmission::Accepted && Submission.Ticket.IsValid());
	MAHO_TEST_CHECK(Context, Graphs.InFlight() == 1 && Host->InFlight() == 1 && Prepared == 1);
	MAHO_TEST_CHECK(Context, Graphs.Submit(R, Callback).Admission == EComputeAdmission::Busy);
	MAHO_TEST_CHECK(Context, !Host->Cancel(Submission.Ticket));
	Tasks.Advance(1 + Tasks.FramesInFlight());
	MAHO_TEST_CHECK(Context, Delivered == 0 && Prepared == 1);
	Host->Drain();
	MAHO_TEST_CHECK(Context, Delivered == 1 && Prepared == 2 && !Graphs.InFlight() && !Host->InFlight());

	// More ready roots than physical tickets. Only a single root may have been prepared
	// before the first retirement, and all selected targets must arrive in request order.
	R = One(KHost, Prepared);
	for (std::size_t I = 2; I <= 64; ++I)
	{
		R.Values.push_back(Key(I + 1));
		R.Tasks.push_back({ 1, 1, { 0 }, { I } });
		R.Targets.push_back({ I, KHost });
	}
	const auto Fan = Graphs.Submit(R, [&](FGraphResult Done)
	{
		++Delivered;
		MAHO_TEST_CHECK(Context, Done.Status == EComputeStatus::Succeeded && Done.CpuTasks == 64
			&& Done.Outputs.size() == 64);
		for (std::size_t I = 0; I < Done.Outputs.size(); ++I)
		{
			MAHO_TEST_CHECK(Context, Done.Outputs[I].Target.Value == I + 1 && Read(Done.Outputs[I]) == 41);
		}
	});
	MAHO_TEST_REQUIRE(Context, Fan.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Prepared == 3);
	MAHO_TEST_CHECK(Context, !Graphs.Cancel(Submission.Ticket));
	Host->Drain();
	MAHO_TEST_CHECK(Context, Prepared == 66 && Delivered == 2 && Graphs.InFlight() == 0);
}

void PortMapping(FCaseContext& Context)
{
	FEngineConfig Config;
	Config.NumWorkers = 2;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	Runtime.GetTaskSystem()->Advance(1);
	auto& Graphs = Host->Graphs();

	// The first producer has no path to the consumer's input format. The second
	// can be reached via two copies or one, in that order. Both decisions require
	// restoring the same logical ports after physical actions have been appended.
	const FGraphFormat Via{ 2, sizeof(int), {}, 0 }, Packed{ 3, sizeof(int), {}, 0 }, Dead{ 4, sizeof(int), {}, 0 };
	FGraphRequest R;
	R.Values = { Key(1), Key(2), Key(3), Key(4) };
	R.Sources = { Word({ 3, KHost }, 3) };
	R.Tasks = { { 2, 1, { 1, 2, 1 }, { 0 }, { std::byte{ 10 } } }, { 1, 1, { 3 }, { 2, 1 }, { std::byte{ 1 } } } };
	R.Targets = { { 0, KHost } };
	const auto Original = R.Tasks;
	FGraphImplementation Split;
	Split.Operation = Split.Contract = Split.Revision = 1;
	Split.Inputs = { { 1, Packed } };
	Split.Outputs = { { 1, KHost }, { 1, KHost } };
	Split.Prepare = [](const FGraphInvocation& Call, std::span<const FGraphReplica> Inputs,
		std::span<const FGraphTarget> Outputs)
	{
		FGraphWork Work;
		if (Call.Parameters.size() != 1 || Inputs.size() != 1 || Outputs.size() != 2) { return Work; }
		Work.Outputs = { Word(Outputs[0], 0), Word(Outputs[1], 0) };
		Work.Cpu = [In = *Inputs[0].Storage.Get<FWord>(), A = *Work.Outputs[0].Storage.Get<FWord>(),
			B = *Work.Outputs[1].Storage.Get<FWord>(), Step = std::to_integer<int>(Call.Parameters[0])](FTaskBuilder& T)
		{
			return [X = T.Read(*In), Y = T.Write(*A), Z = T.Write(*B), Step]
			{
				*Y = *X + Step;
				*Z = *X + 2 * Step;
			};
		};
		return Work;
	};
	auto Unusable = Split;
	Unusable.Outputs[0].Format = Dead;
	FGraphImplementation Join;
	Join.Operation = 2;
	Join.Contract = Join.Revision = 1;
	Join.Inputs.assign(3, { 1, KHost });
	Join.Outputs = { { 1, KHost } };
	Join.Prepare = [](const FGraphInvocation& Call, std::span<const FGraphReplica> Inputs,
		std::span<const FGraphTarget> Outputs)
	{
		FGraphWork Work;
		if (Call.Parameters.size() != 1 || Inputs.size() != 3 || Outputs.size() != 1) { return Work; }
		Work.Outputs = { Word(Outputs[0], 0) };
		Work.Cpu = [A = *Inputs[0].Storage.Get<FWord>(), B = *Inputs[1].Storage.Get<FWord>(),
			C = *Inputs[2].Storage.Get<FWord>(), Out = *Work.Outputs[0].Storage.Get<FWord>(),
			Base = std::to_integer<int>(Call.Parameters[0])](FTaskBuilder& T)
		{
			return [X = T.Read(*A), Y = T.Read(*B), Z = T.Read(*C), D = T.Write(*Out), Base]
			{
				*D = (*X * Base + *Y) * Base + *Z;
			};
		};
		return Work;
	};
	R.Implementations = { Unusable, Split, Join, Transfer(KHost, Via), Transfer(Via, Packed), Transfer(KHost, Packed) };

	// Stop at the first complete plan, then exhaust alternatives exactly on budget.
	for (const std::size_t Copies : { 2u, 1u })
	{
		R.SearchBudget = Copies == 2 ? 10 : 12;
		const auto Plan = Graphs.Plan(R);
		MAHO_TEST_REQUIRE(Context, Plan.Error == EGraphError::None && Plan.Actions.size() == Copies + 2);
		MAHO_TEST_CHECK(Context, Plan.Explored == R.SearchBudget && Plan.Exhaustive == (Copies == 1));
		MAHO_TEST_CHECK(Context, Plan.Bytes == (Copies + 4) * sizeof(int));
		const auto& Producer = Plan.Actions[Copies];
		const auto& Consumer = Plan.Actions.back();
		using FIndices = std::vector<std::size_t>;
		MAHO_TEST_CHECK(Context, Producer.Task == 1 && Producer.Implementation == 1 && Producer.Inputs == FIndices{ Copies });
		MAHO_TEST_CHECK(Context, (Producer.Outputs == FIndices{ Copies + 1, Copies + 2 }));
		MAHO_TEST_CHECK(Context, (Consumer.Inputs == FIndices{ Copies + 2, Copies + 1, Copies + 2 }));
		MAHO_TEST_CHECK(Context, Consumer.Dependencies == FIndices{ Copies } && Consumer.Outputs == FIndices{ Copies + 3 });

		FGraphResult Result;
		unsigned Delivered = 0;
		const auto Offer = Graphs.Submit(R, [&](FGraphResult Done) { ++Delivered; Result = std::move(Done); });
		MAHO_TEST_REQUIRE(Context, Offer.Admission == EComputeAdmission::Accepted && !Delivered);
		Host->Drain();
		MAHO_TEST_REQUIRE(Context, Delivered == 1 && Result.Status == EComputeStatus::Succeeded && Result.Outputs.size() == 1);
		MAHO_TEST_CHECK(Context, Result.Transfers == Copies && Result.CpuTasks == 2 && Read(Result.Outputs[0]) == 545);
		const auto& Actual = Result.Plan;
		MAHO_TEST_REQUIRE(Context, Actual.Actions.size() == Plan.Actions.size());
		MAHO_TEST_CHECK(Context, Actual.Slots == Plan.Slots && Actual.Targets == Plan.Targets && Actual.Bytes == Plan.Bytes
			&& Actual.Cost == Plan.Cost && Actual.Explored == Plan.Explored && Actual.Exhaustive == Plan.Exhaustive);
		for (std::size_t I = 0; I < Actual.Actions.size(); ++I)
		{
			const auto& A = Actual.Actions[I];
			const auto& P = Plan.Actions[I];
			MAHO_TEST_CHECK(Context, A.Task == P.Task && A.Implementation == P.Implementation
				&& A.Inputs == P.Inputs && A.Outputs == P.Outputs && A.Dependencies == P.Dependencies);
		}
		MAHO_TEST_CHECK(Context, R.Tasks == Original);
	}
}

void Retirement(FCaseContext& Context)
{
	unsigned Prepared = 0;
	FDelayed Device;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 2;
	std::vector<FGraphResult> Results;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Device", Device));
	const FGraphFormat G{ 1, sizeof(int), "Device", Host->FindBackend("Device") };
	auto R = One(G, Prepared);
	auto Record = [&](FGraphResult Done) { Results.push_back(std::move(Done)); };

	// Two independent graphs share one immutable device replica. The device must never
	// receive a concurrent offer for that replica, even with two host slots available.
	Device.Wait = 2;
	const auto First = Graphs.Submit(R, Record);
	const auto Second = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, First.Ticket.IsValid() && Second.Ticket.IsValid());
	MAHO_TEST_CHECK(Context, Prepared == 1 && Device.Offers == 1);
	const auto OldTicket = Device.Active;
	MAHO_TEST_CHECK(Context, Graphs.Cancel(First.Ticket) && !Graphs.Cancel(First.Ticket));
	MAHO_TEST_CHECK(Context, Host->Pump() == 0 && Device.bCancelled && Prepared == 1);
	MAHO_TEST_CHECK(Context, !Device.Output.expired() && Results.empty() && Device.Offers == 1);
	Host->Pump();
	Host->Pump();
	MAHO_TEST_REQUIRE(Context, Results.size() == 1 && Device.Active.IsValid());
	MAHO_TEST_CHECK(Context, Results[0].Ticket == First.Ticket && Results[0].Status == EComputeStatus::Cancelled
		&& Results[0].Outputs.empty());
	Device.Stale = OldTicket;
	MAHO_TEST_CHECK(Context, Host->Pump() == 0 && Device.Active.IsValid());
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 2 && Results.back().Outputs.size() == 1);
	MAHO_TEST_CHECK(Context, Read(Results.back().Outputs[0]) == 41 && Prepared == 2 && Device.Offers == 2);

	Device.Response = EComputeAdmission::Busy;
	const auto Retry = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, Retry.Ticket.IsValid());
	Host->Pump();
	MAHO_TEST_CHECK(Context, Prepared == 3 && Device.Offers == 4 && Host->InFlight() == 0);
	Device.Response = EComputeAdmission::Accepted;
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 3 && Results.back().Outputs.size() == 1);
	MAHO_TEST_CHECK(Context, Prepared == 3 && Device.Offers == 5 && Read(Results.back().Outputs[0]) == 41);

	Device.Response = EComputeAdmission::Busy;
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(R, Record).Ticket.IsValid());
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 4 && Results.back().Status == EComputeStatus::Failed);
	MAHO_TEST_CHECK(Context, Prepared == 4 && !Host->InFlight() && Graphs.InFlight() == 0);
	Device.Response = EComputeAdmission::Accepted;
	Device.Status = EComputeStatus::DeviceLost;
	const auto Lost = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, Graphs.Cancel(Lost.Ticket));
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 5 && Results.back().Status == EComputeStatus::DeviceLost);
	Registration.Reset();
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Device", Device));
	const auto OldGraph = Graphs.Submit(R, Record);
	MAHO_TEST_CHECK(Context, !OldGraph.Ticket.IsValid() && OldGraph.Error == EGraphError::Stale);
	MAHO_TEST_CHECK(Context, Prepared == 5 && !Graphs.Cancel(Lost.Ticket));
	Device.Status = EComputeStatus::Succeeded;
	const FGraphFormat Next{ 1, sizeof(int), "Device", Host->FindBackend("Device") };
	Runtime.GetTaskSystem()->Advance(1);
	R = One(KHost, Prepared);
	R.Implementations.push_back(Increment(Next, Prepared));
	R.Implementations.push_back(Transfer(KHost, Next));
	R.Implementations.push_back(Transfer(Next, KHost));
	R.Values.push_back(Key(3));
	R.Tasks.front().RequiredBackend = "CPU";
	R.Tasks.push_back({ 1, 1, { 1 }, { 2 }, {}, "Device" });
	R.Targets.front().Value = 2;
	const auto Drain = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, Drain.Ticket.IsValid());
	Runtime.CloseAndDrainCompute();
	MAHO_TEST_REQUIRE(Context, Results.size() == 6 && Results.back().Outputs.size() == 1);
	const auto& Done = Results.back();
	MAHO_TEST_CHECK(Context, Done.Status == EComputeStatus::Succeeded && Read(Done.Outputs[0]) == 42);
	MAHO_TEST_CHECK(Context, Done.CpuTasks == 1 && Done.DeviceTasks == 1 && Done.Transfers == 2
		&& Done.TransferBytes == 2 * sizeof(int) && Prepared == 7 && !Device.bInvalid);
	MAHO_TEST_CHECK(Context, Graphs.Submit(R, Record).Admission == EComputeAdmission::Closed);
}

// RUNTIME_REDESIGN_ACCEPTANCE, section 1. Wait only for an isolated CPU stage.
// The backend has no clock: each Pump below must advance exactly one observable step.
void RoundTrip(FCaseContext& Context)
{
	FDelayed Device;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Tasks = *Runtime.GetTaskSystem();
	Tasks.Advance(1);
	auto& Graphs = Host->Graphs();
	const auto Driver = std::this_thread::get_id();

	unsigned Cpu = 0, Dispatches = 0, Copies = 0, Delivered = 0;
	FGraphResult Result;
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Device", Device));
	const FGraphFormat G{ 1, sizeof(int), "Device", Host->FindBackend("Device") };
	const auto Copy = [&](const FGraphFormat& From, const FGraphFormat& To)
	{
		auto Impl = Transfer(From, To);
		Impl.Prepare = [Prepare = std::move(Impl.Prepare), &Copies](const auto& Call, auto Inputs, auto Outputs)
		{
			++Copies;
			return Prepare(Call, Inputs, Outputs);
		};
		return Impl;
	};
	auto R = One(KHost, Cpu);
	R.Values.insert(R.Values.end(), { Key(3), Key(4) });
	R.Tasks[0].RequiredBackend = "CPU";
	R.Tasks.push_back({ 1, 1, { 1 }, { 2 }, {}, "Device" });
	R.Tasks.push_back({ 1, 1, { 2 }, { 3 }, {}, "CPU" });
	R.Implementations.insert(R.Implementations.end(), { Increment(G, Dispatches), Copy(KHost, G), Copy(G, KHost) });
	R.Targets.front().Value = 3;

	using EStatus = EComputeStatus;
	struct FScenario
	{
		EStatus Report;
		EStatus Expected;
	};
	constexpr FScenario Scenarios[] = {
		{ EStatus::Succeeded, EStatus::Succeeded },
		{ EStatus::Succeeded, EStatus::Cancelled },
		{ EStatus::Failed, EStatus::Failed },
		{ EStatus::DeviceLost, EStatus::DeviceLost }
	};
	FComputeTicket Previous;
	for (const auto& Scenario : Scenarios)
	{
		const bool bCancel = Scenario.Expected != EStatus::Succeeded;
		Cpu = Dispatches = Copies = Delivered = 0;
		Device.Status = Scenario.Report;
		Device.bCancelled = false;
		const auto Before = Device.Offers;
		const auto Submission = Graphs.Submit(R, [&](FGraphResult Done)
		{
			++Delivered;
			MAHO_TEST_CHECK(Context, std::this_thread::get_id() == Driver);
			MAHO_TEST_CHECK(Context, Host->InFlight() == 0 && Graphs.InFlight() == 1);
			Result = std::move(Done);
		});
		MAHO_TEST_REQUIRE(Context, Submission.Admission == EComputeAdmission::Accepted && Submission.Ticket.IsValid());
		Tasks.Wait();
		MAHO_TEST_CHECK(Context, Cpu == 1 && !Dispatches && !Copies && !Delivered);
		MAHO_TEST_CHECK(Context, Host->InFlight() == 1 && Graphs.InFlight() == 1);
		MAHO_TEST_CHECK(Context, Host->Pump() == 1);
		const auto Physical = Device.Active;
		MAHO_TEST_REQUIRE(Context, Physical.IsValid() && Physical.Generation == G.Generation && Physical != Previous);
		{
			const auto Input = Device.Input.lock();
			MAHO_TEST_CHECK(Context, Input && *Input == 41);
		}
		const auto CheckPending = [&]
		{
			MAHO_TEST_CHECK(Context, Host->Pump() == 0 && !Delivered);
			MAHO_TEST_CHECK(Context, Cpu == 1 && Dispatches == 1 && Copies == 1 && Device.Offers == Before + 1);
			MAHO_TEST_CHECK(Context, Device.Active == Physical && !Device.Input.expired() && !Device.Output.expired());
			MAHO_TEST_CHECK(Context, Host->InFlight() == 1 && Graphs.InFlight() == 1);
		};
		Device.Stale = { Submission.Ticket.Generation, Physical.Sequence };
		CheckPending();
		if (Previous.IsValid())
		{
			Device.Stale = Previous;
			CheckPending();
		}
		Previous = Physical;
		if (bCancel)
		{
			MAHO_TEST_CHECK(Context, Graphs.Cancel(Submission.Ticket) && !Graphs.Cancel(Submission.Ticket));
		}
		Device.Wait = 1;
		CheckPending();
		MAHO_TEST_CHECK(Context, Device.bCancelled == bCancel && !Device.Wait && !Device.bInvalid);

		// With cancellation this retires the device and the graph. Otherwise
		// it retires just the device and launches the final CPU consumer.
		MAHO_TEST_CHECK(Context, Host->Pump() == (bCancel ? 2u : 1u));
		MAHO_TEST_CHECK(Context, !Device.Active.IsValid() && !Device.bInvalid);
		if (!bCancel)
		{
			MAHO_TEST_CHECK(Context, !Delivered && Host->InFlight() == 1 && Graphs.InFlight() == 1);
			Tasks.Wait();
			MAHO_TEST_CHECK(Context, Host->Pump() == 2);
		}
		MAHO_TEST_CHECK(Context, Delivered == 1 && !Host->InFlight() && !Graphs.InFlight());
		Host->Drain();
		MAHO_TEST_CHECK(Context, Delivered == 1 && Result.Ticket == Submission.Ticket && Result.Status == Scenario.Expected);
		MAHO_TEST_CHECK(Context, Device.Input.expired() && Device.Output.expired() && Dispatches == 1 && Device.Offers == Before + 1);
		MAHO_TEST_CHECK(Context, Cpu == (bCancel ? 1u : 2u) && Copies == Cpu);
		MAHO_TEST_CHECK(Context, Result.CpuTasks == Cpu && Result.DeviceTasks == 1
			&& Result.Transfers == Copies && Result.TransferBytes == Copies * sizeof(int));
		if (bCancel) { MAHO_TEST_CHECK(Context, Result.Outputs.empty()); }
		else
		{
			MAHO_TEST_CHECK(Context, Result.Outputs.size() == 1 && Result.Outputs.front().Target == R.Targets.front()
				&& Read(Result.Outputs.front()) == 43);
		}
	}
}

// A pending physical operation must still resolve to its original graph
// after both the live slot order and the list of graph instances have changed.
void MixedRetirement(FCaseContext& Context)
{
	FDelayed Direct, Fast, Slow;
	unsigned Prepared = 0;
	FComputeOperation Private;
	struct FObservation
	{
		FComputeTicket Ticket;
		EComputeStatus Status;
		std::size_t Physical, Graphs;
	};
	std::vector<FObservation> Events;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 3;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration A, B, C;
	MAHO_TEST_REQUIRE(Context, A.Bind(*Host, "Direct", Direct) && B.Bind(*Host, "Fast", Fast) && C.Bind(*Host, "Slow", Slow));
	const auto DirectId = Host->FindBackend("Direct");
	const FGraphFormat F{ 1, sizeof(int), "Fast", Host->FindBackend("Fast") };
	const FGraphFormat S{ 1, sizeof(int), "Slow", Host->FindBackend("Slow") };
	const auto Record = [&](FGraphResult Done)
	{
		Events.push_back({ Done.Ticket, Done.Status, Host->InFlight(), Graphs.InFlight() });
		MAHO_TEST_CHECK(Context, Done.DeviceTasks == 1);
		if (Done.Status == EComputeStatus::Succeeded)
		{
			MAHO_TEST_CHECK(Context, Done.Outputs.size() == 1 && Read(Done.Outputs.front()) == 41);
		}
		else { MAHO_TEST_CHECK(Context, Done.Outputs.empty()); }
	};
	const auto SubmitDirect = [&](bool bThrow)
	{
		auto Op = FComputeOperation::Make(FIncrement{ std::make_shared<int>(60), std::make_shared<int>(0) });
		return Host->Submit(DirectId, std::move(Op), [&, bThrow](FComputeResult Done)
		{
			Events.push_back({ Done.Ticket, Done.Status, Host->InFlight(), Graphs.InFlight() });
			const auto Value = Direct.Output.lock();
			MAHO_TEST_CHECK(Context, Value && *Value == 61);
			if (bThrow) { throw std::runtime_error("direct callback"); }
		});
	};
	const auto First = SubmitDirect(true);
	auto Producer = One(F, Prepared);
	auto& Factory = Producer.Implementations.front().Prepare;
	Factory = [Prepare = std::move(Factory), &Private](const auto& Call, auto Inputs, auto Outputs)
	{
		auto Work = Prepare(Call, Inputs, Outputs);
		Private = Work.Outputs.front().Storage;
		return Work;
	};
	const auto Quick = Graphs.Submit(std::move(Producer), Record);
	MAHO_TEST_REQUIRE(Context, First.Ticket.IsValid() && Quick.Ticket.IsValid() && Private);

	// The envelope is already a private output. Capacity is available, but
	// admitting this same envelope as an immutable source would expose a write.
	auto Alias = One(F, Prepared);
	Alias.Values = { Key(2), Key(3) };
	Alias.Sources.front().Storage = std::move(Private);
	const auto Bad = Graphs.Submit(std::move(Alias), Record);
	MAHO_TEST_CHECK(Context, Bad.Admission == EComputeAdmission::Invalid && Bad.Error == EGraphError::Invalid
		&& !Bad.Ticket.IsValid() && Prepared == 1 && Graphs.InFlight() == 1 && Host->InFlight() == 2);

	Slow.Wait = 2;
	const auto Pending = Graphs.Submit(One(S, Prepared), Record);
	MAHO_TEST_REQUIRE(Context, Pending.Ticket.IsValid() && Events.empty());
	MAHO_TEST_CHECK(Context, Host->Pump() == 3 && Slow.Wait == 1 && Direct.Output.expired());
	MAHO_TEST_REQUIRE(Context, Events.size() == 2);
	MAHO_TEST_CHECK(Context, Events[0].Ticket == First.Ticket && Events[0].Status == EComputeStatus::Succeeded
		&& Events[0].Physical == 3 && Events[0].Graphs == 2);
	MAHO_TEST_CHECK(Context, Events[1].Ticket == Quick.Ticket && Events[1].Status == EComputeStatus::Succeeded
		&& Events[1].Physical == 1 && Events[1].Graphs == 2);
	MAHO_TEST_CHECK(Context, Host->InFlight() == 1 && Graphs.InFlight() == 1);

	// Reuse both free slots, with the previous graph slot now serving a direct request.
	const auto Next = SubmitDirect(false);
	Fast.Wait = 1;
	const auto Last = Graphs.Submit(One(F, Prepared), Record);
	MAHO_TEST_REQUIRE(Context, Next.Ticket.IsValid() && Last.Ticket.IsValid());
	MAHO_TEST_CHECK(Context, !Host->Cancel(First.Ticket) && !Graphs.Cancel(Quick.Ticket));
	MAHO_TEST_CHECK(Context, Graphs.Cancel(Pending.Ticket));
	MAHO_TEST_CHECK(Context, Host->Pump() == 1 && Slow.bCancelled && !Direct.bCancelled && !Fast.bCancelled);
	MAHO_TEST_REQUIRE(Context, Events.size() == 3);
	MAHO_TEST_CHECK(Context, Events[2].Ticket == Next.Ticket && Events[2].Status == EComputeStatus::Succeeded
		&& Events[2].Physical == 3 && Events[2].Graphs == 2);
	MAHO_TEST_CHECK(Context, Host->Pump() == 4);
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Events.size() == 5);
	MAHO_TEST_CHECK(Context, Events[3].Ticket == Pending.Ticket && Events[3].Status == EComputeStatus::Cancelled
		&& Events[3].Physical == 0 && Events[3].Graphs == 2);
	MAHO_TEST_CHECK(Context, Events[4].Ticket == Last.Ticket && Events[4].Status == EComputeStatus::Succeeded
		&& Events[4].Physical == 0 && Events[4].Graphs == 1);
	MAHO_TEST_CHECK(Context, !Host->InFlight() && !Graphs.InFlight() && Prepared == 3);
	MAHO_TEST_CHECK(Context, !Direct.bInvalid && !Fast.bInvalid && !Slow.bInvalid);
}

void PreparedRetry(FCaseContext& Context)
{
	FDelayed Device;
	unsigned Prepared = 0;
	std::vector<FComputeTicket> Delivered;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 2;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Device", Device));
	auto R = One({ 1, sizeof(int), "Device", Host->FindBackend("Device") }, Prepared);
	const auto Record = [&](FGraphResult Done)
	{
		Delivered.push_back(Done.Ticket);
		MAHO_TEST_CHECK(Context, Done.Status == EComputeStatus::Succeeded && Done.DeviceTasks == 1
			&& Done.Outputs.size() == 1 && Read(Done.Outputs.front()) == 41);
	};

	// The first run retains its factory result across Busy. The second run
	// borrows the same source before the first run retries, leaving one free slot.
	Device.Response = EComputeAdmission::Busy;
	const auto First = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, First.Ticket.IsValid() && Prepared == 1 && Device.Offers == 1 && !Host->InFlight());
	Device.Response = EComputeAdmission::Accepted;
	Device.Wait = 1;
	const auto Second = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, Second.Ticket.IsValid() && Prepared == 2 && Device.Offers == 2 && Host->InFlight() == 1);
	MAHO_TEST_CHECK(Context, Host->Pump() == 0 && Prepared == 2 && Device.Offers == 2 && Delivered.empty());
	MAHO_TEST_CHECK(Context, Host->Pump() == 2 && Prepared == 2 && Device.Offers == 3 && Host->InFlight() == 1);
	MAHO_TEST_CHECK(Context, Delivered.size() == 1 && Delivered[0] == Second.Ticket);
	MAHO_TEST_CHECK(Context, Host->Pump() == 2 && !Graphs.InFlight() && !Host->InFlight());
	Host->Drain();
	MAHO_TEST_CHECK(Context, Delivered.size() == 2 && Delivered[1] == First.Ticket);
	MAHO_TEST_CHECK(Context, Prepared == 2 && Device.Offers == 3 && !Device.bInvalid);
}

void Profile(FCaseContext& Context)
{
	using namespace std::chrono_literals;
	unsigned Prepared = 0;
	FDelayed First, Second;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration Left, Right;
	MAHO_TEST_REQUIRE(Context, Left.Bind(*Host, "Left", First) && Right.Bind(*Host, "Right", Second));
	const FGraphFormat A{ 1, sizeof(int), "Left", Host->FindBackend("Left") };
	const FGraphFormat B{ 1, sizeof(int), "Right", Host->FindBackend("Right") };
	Runtime.GetTaskSystem()->Advance(1);

	// One immutable query. Keep its mandatory CPU prefix and explicitly copy A -> B.
	auto R = One(KHost, Prepared);
	R.Values.push_back(Key(3));
	R.Values.push_back(Key(4));
	R.Tasks[0].RequiredBackend = "CPU";
	R.Tasks.push_back({ 1, 1, { 1 }, { 2 } });
	R.Tasks.push_back({ 1, 1, { 2 }, { 3 } });
	R.Targets.front().Value = 3;
	R.Implementations.insert(R.Implementations.end(), { Increment(A, Prepared), Increment(B, Prepared),
		Transfer(KHost, A), Transfer(A, B), Transfer(B, KHost) });
	constexpr std::uint64_t Scope = 17;
	FComputeProfile Table(R, Scope, 2, 3);
	MAHO_TEST_CHECK(Context, Table.Add(Graphs, { "Left", "", "" }) == KGraphNone);
	const auto Cpu = Table.Add(Graphs, { "", "CPU", "CPU" });
	const auto Both = Table.Add(Graphs, { "", "Left", "Right" });
	MAHO_TEST_REQUIRE(Context, Cpu == 0 && Both == 1);
	MAHO_TEST_CHECK(Context, Table.Add(Graphs, { "", "", "" }) == KGraphNone);
	MAHO_TEST_CHECK(Context, Table.Choose(Graphs, R, Scope, 1).Trial == KGraphNone && !Prepared);

	// Only elapsed times are synthetic. Exercise real graph tickets, transfers and completion.
	FGraphResult Done;
	const auto Receive = [&](FGraphResult Result) { Done = std::move(Result); };
	MAHO_TEST_CHECK(Context, !Table.SubmitTrial(Graphs, Scope + 1, Both, Receive).Ticket.IsValid());
	for (unsigned Attempt = 0; Attempt < 5; ++Attempt)
	{
		Second.Status = Attempt == 0 ? EComputeStatus::Failed : EComputeStatus::Succeeded;
		const auto Trial = Table.SubmitTrial(Graphs, Scope, Both, Receive);
		MAHO_TEST_REQUIRE(Context, Trial.Ticket.IsValid());
		MAHO_TEST_CHECK(Context, Table.SubmitTrial(Graphs, Scope, Both, Receive).Admission == EComputeAdmission::Busy);
		Host->Drain();
		MAHO_TEST_REQUIRE(Context, Done.Ticket == Trial.Ticket && Done.Status == Second.Status);
		if (Attempt == 1) { Done.Plan.Actions.back().Dependencies.clear(); }
		const auto SampleScope = Attempt == 2 ? Scope + 1 : Scope;
		MAHO_TEST_CHECK(Context, !Table.Record(SampleScope, Both, Done, Attempt == 3 ? -1ns : 1ns, Attempt != 4));
		MAHO_TEST_CHECK(Context, Table.Choose(Graphs, R, Scope, 1).Trial == KGraphNone);
	}

	// The same first sample tests stable ties. A large outlier reverses the mean ordering.
	constexpr std::chrono::nanoseconds Samples[2][3] = { { 50ns, 90ns, 60ns }, { 50ns, 1ns, 999ns } };
	for (std::size_t I = 0; I < 3; ++I)
	{
		for (auto Option : { Cpu, Both })
		{
			const auto Trial = Table.SubmitTrial(Graphs, Scope, Option, Receive);
			MAHO_TEST_REQUIRE(Context, Trial.Ticket.IsValid());
			MAHO_TEST_CHECK(Context, !Table.Record(Scope, Option, Done, 1ns, true)); // previous ticket
			Host->Drain();
			MAHO_TEST_REQUIRE(Context, Done.Ticket == Trial.Ticket && Done.Status == EComputeStatus::Succeeded);
			MAHO_TEST_REQUIRE(Context, Done.Outputs.size() == 1 && Read(Done.Outputs.front()) == 43);
			MAHO_TEST_CHECK(Context, Done.CpuTasks == (Option == Cpu ? 3u : 1u)
				&& Done.DeviceTasks == (Option == Cpu ? 0u : 2u) && Done.Transfers == (Option == Cpu ? 0u : 3u)
				&& Done.TransferBytes == Done.Transfers * sizeof(int));
			MAHO_TEST_REQUIRE(Context, Table.Record(Scope, Option, Done, Samples[Option][I], true));
			MAHO_TEST_CHECK(Context, !Table.Record(Scope, Option, Done, 1ns, true));
		}
		MAHO_TEST_CHECK(Context, Table.Choose(Graphs, R, Scope, I + 2).Trial == KGraphNone);
		if (!I) { MAHO_TEST_CHECK(Context, Table.Choose(Graphs, R, Scope, 1).Trial == Cpu); }
	}
	MAHO_TEST_CHECK(Context, Table.SubmitTrial(Graphs, Scope, Both, Receive).Admission == EComputeAdmission::Busy);
	const auto Best = Table.Choose(Graphs, R, Scope, 3);
	MAHO_TEST_REQUIRE(Context, Best.Trial == Both && Best.Median == 50ns);
	MAHO_TEST_CHECK(Context, Best.Request.Tasks[0].RequiredBackend == "CPU");
	MAHO_TEST_CHECK(Context, Table.Choose(Graphs, R, Scope + 1, 3).Trial == KGraphNone);
	auto Changed = R;
	Changed.Tasks[1].RequiredBackend = "CPU";
	MAHO_TEST_CHECK(Context, Table.Choose(Graphs, Changed, Scope, 3).Trial == KGraphNone);
	Changed = R;
	++Changed.Values.front().Version;
	MAHO_TEST_CHECK(Context, Table.Choose(Graphs, Changed, Scope, 3).Trial == KGraphNone);
	MAHO_TEST_CHECK(Context, Read(R.Sources.front()) == 40 && !First.bInvalid && !Second.bInvalid);

	Right.Reset();
	MAHO_TEST_REQUIRE(Context, Right.Bind(*Host, "Right", Second));
	MAHO_TEST_CHECK(Context, Host->FindBackend("Right") != B.Generation);
	MAHO_TEST_CHECK(Context, Graphs.Submit(Best.Request, Receive).Error == EGraphError::Stale);
	const auto Current = Table.Choose(Graphs, R, Scope, 3);
	MAHO_TEST_REQUIRE(Context, Current.Trial == Cpu && Current.Median == 60ns);
	const auto Replay = Graphs.Submit(Current.Request, Receive);
	Host->Drain();
	MAHO_TEST_CHECK(Context, Replay.Ticket.IsValid() && Done.Ticket == Replay.Ticket && Done.CpuTasks == 3
		&& Done.Transfers == 0 && Done.Outputs.size() == 1 && Read(Done.Outputs.front()) == 43);
}

void Failure(FCaseContext& Context)
{
	unsigned Prepared = 0;
	FDelayed Device;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 2;
	std::vector<FGraphResult> Results;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Device", Device));
	const FGraphFormat G{ 1, sizeof(int), "Device", Host->FindBackend("Device") };
	Runtime.GetTaskSystem()->Advance(1);
	auto Record = [&](FGraphResult Done) { Results.push_back(std::move(Done)); };

	// Fail a sibling after the other result is ready. Do not publish even the valid target.
	auto R = One(KHost, Prepared);
	R.Values.push_back(Key(3));
	R.Values.push_back(Key(4));
	R.Sources.push_back(Word({ 2, G }, 10));
	R.Tasks.push_back({ 1, 1, { 2 }, { 3 } });
	R.Targets.push_back({ 3, G });
	R.Implementations.push_back(Increment(G, Prepared));
	Device.Wait = 1;
	Device.Status = EComputeStatus::Failed;
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(R, Record).Ticket.IsValid());
	Runtime.GetTaskSystem()->Wait();
	Host->Pump();
	MAHO_TEST_CHECK(Context, Results.empty() && Host->InFlight() == 1);
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 1 && Results.back().Status == EComputeStatus::Failed);
	MAHO_TEST_CHECK(Context, Results.back().Outputs.empty() && Results.back().CpuTasks == 1
		&& Results.back().DeviceTasks == 1);

	Device.Response = EComputeAdmission::Unsupported;
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(One(G, Prepared), Record).Ticket.IsValid());
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 2 && Results.back().Status == EComputeStatus::Failed);
	MAHO_TEST_CHECK(Context, Results.back().Outputs.empty() && Results.back().DeviceTasks == 0);

	for (unsigned Fault = 0; Fault < 6; ++Fault)
	{
		R = One(KHost, Prepared);
		R.MaxBytes = 2 * sizeof(int);
		R.Implementations[0].Prepare = [Fault](const auto&, std::span<const FGraphReplica> Inputs,
			std::span<const FGraphTarget> Outputs)
		{
			if (Fault == 0) { throw std::runtime_error("prepare fault"); }
			FGraphWork Work;
			Work.Outputs.push_back(Word(Outputs[0], 0));
			auto& Out = Work.Outputs.front();
			if (Fault == 1) { Out.Storage = Inputs[0].Storage; }
			if (Fault == 2) { --Out.Capacity; }
			if (Fault == 3) { ++Out.Capacity; }
			if (Fault == 4) { Out.Target.Value = 0; }
			Work.Cpu = [](FTaskBuilder&) { return [] { throw std::runtime_error("worker fault"); }; };
			return Work;
		};
		MAHO_TEST_REQUIRE(Context, Graphs.Submit(R, Record).Ticket.IsValid());
		Host->Drain();
		MAHO_TEST_REQUIRE(Context, Results.size() == Fault + 3 && Results.back().Outputs.empty());
		MAHO_TEST_CHECK(Context, Results.back().Status == EComputeStatus::Failed
			&& Results.back().CpuTasks == (Fault == 5 ? 1u : 0u));
	}

	// Identity graph: zero work, still an asynchronous delivery and cancellable until Pump.
	R.Tasks.clear();
	R.Targets[0].Value = 0;
	R.Implementations.clear();
	const auto Identity = Graphs.Submit(R, Record);
	MAHO_TEST_REQUIRE(Context, Identity.Ticket.IsValid() && Results.size() == 8 && Graphs.InFlight() == 1);
	MAHO_TEST_CHECK(Context, Host->Pump() == 1 && Results.size() == 9);
	MAHO_TEST_REQUIRE(Context, Results.back().Status == EComputeStatus::Succeeded && Results.back().Outputs.size() == 1);
	MAHO_TEST_CHECK(Context, Read(Results.back().Outputs.front()) == 40);
	MAHO_TEST_REQUIRE(Context, Graphs.Cancel(Graphs.Submit(R, Record).Ticket));
	Host->Drain();
	MAHO_TEST_CHECK(Context, Results.size() == 10 && Results.back().Status == EComputeStatus::Cancelled
		&& Results.back().Outputs.empty() && Graphs.InFlight() == 0);

	// An identity target cannot expose a device replica borrowed by a concurrent dispatch.
	Device.Response = EComputeAdmission::Accepted;
	Device.Status = EComputeStatus::Succeeded;
	Device.Wait = 1;
	R = One(G, Prepared);
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(R, Record).Ticket.IsValid());
	R.Tasks.clear();
	R.Implementations.clear();
	R.Targets.front().Value = 0;
	MAHO_TEST_REQUIRE(Context, Graphs.Submit(R, Record).Ticket.IsValid());
	Host->Pump();
	MAHO_TEST_CHECK(Context, Results.size() == 10 && Host->InFlight() == 1 && Graphs.InFlight() == 2);
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 12 && !Device.bInvalid);
	MAHO_TEST_CHECK(Context, Results[10].Status == EComputeStatus::Succeeded
		&& Results[11].Status == EComputeStatus::Succeeded && !Graphs.InFlight());
}

} // namespace

MAHO_TEST_CASE("Runtime.ComputeExecution", Execution)
MAHO_TEST_CASE("Runtime.ComputePortMapping", PortMapping)
MAHO_TEST_CASE("Runtime.ComputeProfile", Profile)
MAHO_TEST_CASE("Runtime.ComputeGraphRetirement", Retirement)
MAHO_TEST_CASE("Runtime.ComputeRoundTrip", RoundTrip)
MAHO_TEST_CASE("Runtime.ComputeMixedRetirement", MixedRetirement)
MAHO_TEST_CASE("Runtime.ComputePreparedRetry", PreparedRetry)
MAHO_TEST_CASE("Runtime.ComputeGraphFailure", Failure)
