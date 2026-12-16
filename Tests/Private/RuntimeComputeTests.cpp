/// @file
/// @brief Compute admission, native graph integration and retirement without a device or future frame.
#include "TestFramework.h"

#include <Log/ILog.h>
#include <Runtime/EngineRuntime.h>
#include <Runtime/ICompute.h>

#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using Test::FCaseContext;

void CheckComputeCpu(FCaseContext& Context)
{
	int Source = 0;
	int Output = 0;
	int Observed = 0;
	std::vector<FComputeResult> Results;
	const auto Driver = std::this_thread::get_id();
	const auto Record = [&](FComputeResult Result)
	{
		MAHO_TEST_CHECK(Context, std::this_thread::get_id() == Driver);
		Results.push_back(Result);
	};

	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Compute = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Compute != nullptr);
	MAHO_TEST_CHECK(Context, Runtime.GetWorkerPool()->GetWorkerCount() == 1);
	const auto EmptyWork = [](FTaskBuilder&) { return [] {}; };
	MAHO_TEST_CHECK(Context, Compute->SubmitCpu(EmptyWork, Record).Admission == EComputeAdmission::Unavailable);

	auto& Tasks = *Runtime.GetTaskSystem();
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	Tasks.Advance(1);
	Tasks.AddTask("Produce", [&](FTaskBuilder& Builder)
	{
		return [Write = Builder.Write(Source)] { *Write = 6; };
	});
	MAHO_TEST_CHECK(Context, Compute->Pump() == 0);
	MAHO_TEST_CHECK(Context, Trace.GetCaptureStatus().NodeCount == 1);

	auto Lease = std::make_shared<int>(7);
	std::weak_ptr<int> Witness = Lease;
	const auto Submission = Compute->SubmitCpu([&, Hold = std::move(Lease)](FTaskBuilder& Builder) mutable
	{
		return [Read = Builder.Read(Source), Write = Builder.Write(Output), Factor = std::move(Hold)]
		{
			*Write = *Read * *Factor;
		};
	}, [&](FComputeResult Result)
	{
		MAHO_TEST_CHECK(Context, Witness.expired());
		Record(Result);
	});
	MAHO_TEST_REQUIRE(Context, Submission.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Submission.Task.IsValid() && Submission.Ticket.IsValid());
	bool bSetupInvoked = false;
	const auto Busy = Compute->SubmitCpu([&](FTaskBuilder&)
	{
		bSetupInvoked = true;
		return [] {};
	}, Record);
	MAHO_TEST_CHECK(Context, Busy.Admission == EComputeAdmission::Busy && !bSetupInvoked);
	Tasks.AddTask("Consume", [&](FTaskBuilder& Builder)
	{
		return [Read = Builder.Read(Output), &Observed] { Observed = *Read; };
	});
	Tasks.Wait();
	Trace.SetEnabled(false);
	const auto Capture = Trace.GetCaptureStatus();
	MAHO_TEST_CHECK(Context, Capture.NodeCount == 3 && Capture.EdgeCount == 2 && !Capture.bTruncated);
	MAHO_TEST_CHECK(Context, Observed == 42);
	MAHO_TEST_CHECK(Context, Results.empty() && Compute->InFlight() == 1);
	MAHO_TEST_CHECK(Context, Compute->Pump() == 1);
	MAHO_TEST_REQUIRE(Context, Results.size() == 1);
	MAHO_TEST_CHECK(Context, Results.front().Ticket == Submission.Ticket);
	MAHO_TEST_CHECK(Context, Results.front().Status == EComputeStatus::Succeeded);

	const auto BadSetup = Compute->SubmitCpu([](FTaskBuilder&) -> FTaskCallable
	{
		throw std::runtime_error("setup");
	}, Record);
	MAHO_TEST_CHECK(Context, BadSetup.Admission == EComputeAdmission::Invalid && !BadSetup.Task.IsValid());
	const auto Empty = Compute->SubmitCpu([](FTaskBuilder&) { return FTaskCallable{}; }, Record);
	MAHO_TEST_CHECK(Context, Empty.Admission == EComputeAdmission::Invalid && !Empty.Ticket.IsValid());
	const auto Failed = Compute->SubmitCpu([](FTaskBuilder&)
	{
		return [] { throw std::runtime_error("execute"); };
	}, Record);
	MAHO_TEST_REQUIRE(Context, Failed.Admission == EComputeAdmission::Accepted);
	Compute->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 2);
	MAHO_TEST_CHECK(Context, Results.back().Ticket == Failed.Ticket);
	MAHO_TEST_CHECK(Context, Results.back().Status == EComputeStatus::Failed);
	MAHO_TEST_CHECK(Context, !Compute->Cancel(Failed.Ticket));

	const auto Cancelled = Compute->SubmitCpu(EmptyWork, Record);
	MAHO_TEST_REQUIRE(Context, Cancelled.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Compute->Cancel(Cancelled.Ticket));
	Tasks.Advance(1 + Tasks.FramesInFlight());
	Compute->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 3);
	MAHO_TEST_CHECK(Context, Results.back().Ticket == Cancelled.Ticket);
	MAHO_TEST_CHECK(Context, Results.back().Status == EComputeStatus::Cancelled);
	MAHO_TEST_CHECK(Context, Compute->InFlight() == 0);
}

// One physical slot. An accepted operation owns a private integer until the driver receives it.
// The test backend deliberately retains only a weak reference so early reclamation is observable.
struct FControlledBackend final : IComputeBackend
{
	using FPayload = std::shared_ptr<int>;
	std::weak_ptr<int> Payload;
	FComputeTicket Active{};
	FComputeTicket Stale{};
	EComputeStatus Outcome = EComputeStatus::Succeeded;
	unsigned PendingPolls = 0;
	unsigned Offers = 0;
	bool bSawCancel = false;
	bool bInvalidAccess = false;

	EComputeAdmission TrySubmit(FComputeTicket Ticket, const FComputeOperation& Operation) noexcept override
	{
		++Offers;
		const auto* Value = Operation.Get<FPayload>();
		if (!Value)
		{
			return EComputeAdmission::Unsupported;
		}
		if (Active.IsValid())
		{
			return EComputeAdmission::Busy;
		}
		Active = Ticket;
		Payload = *Value;
		bSawCancel = false;
		return EComputeAdmission::Accepted;
	}

	FComputeResult Poll(FComputeTicket Ticket, bool bCancelRequested) noexcept override
	{
		bInvalidAccess |= Ticket != Active || Payload.expired();
		bSawCancel |= bCancelRequested;
		if (Stale.IsValid())
		{
			return { std::exchange(Stale, FComputeTicket{}), EComputeStatus::Succeeded };
		}
		if (PendingPolls != 0)
		{
			--PendingPolls;
			return {};
		}
		if (auto Value = Payload.lock())
		{
			++*Value;
		}
		Active = {};
		return { Ticket, Outcome };
	}
};

FComputeOperation MakeOperation()
{
	return FComputeOperation::Make(std::make_shared<int>(41));
}

void CheckComputeRetirement(FCaseContext& Context)
{
	FControlledBackend Slow, Fast;
	std::vector<FComputeResult> Results;
	const auto Record = [&](FComputeResult Result) { Results.push_back(Result); };
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.ComputeCapacity = 2;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Compute = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Compute != nullptr);
	FComputeRegistration First, Second;
	MAHO_TEST_REQUIRE(Context, First.Bind(*Compute, "First", Slow));
	MAHO_TEST_CHECK(Context, !Second.Bind(*Compute, "Alias", Slow));
	MAHO_TEST_CHECK(Context, !Second.Bind(*Compute, "First", Fast));
	MAHO_TEST_REQUIRE(Context, Second.Bind(*Compute, "Second", Fast));
	const auto A = Compute->FindBackend("First");
	const auto B = Compute->FindBackend("Second");
	MAHO_TEST_REQUIRE(Context, A && B && A != B);
	FComputeSubmission OffDriver;
	std::thread Worker([&] { OffDriver = Compute->Submit(A, MakeOperation(), Record); });
	Worker.join();
	MAHO_TEST_CHECK(Context, OffDriver.Admission == EComputeAdmission::Unavailable && Slow.Offers == 0);
	const auto Refused = Compute->Submit(A, FComputeOperation::Make(42), Record);
	MAHO_TEST_CHECK(Context, Refused.Admission == EComputeAdmission::Unsupported && !Refused.Ticket.IsValid());
	MAHO_TEST_CHECK(Context, Compute->Submit(A, {}, Record).Admission == EComputeAdmission::Invalid);
	MAHO_TEST_CHECK(Context, Compute->Submit(A, MakeOperation(), {}).Admission == EComputeAdmission::Invalid);
	MAHO_TEST_CHECK(Context, Compute->InFlight() == 0 && Results.empty());

	Slow.PendingPolls = 2;
	const auto Older = Compute->Submit(A, MakeOperation(), Record);
	MAHO_TEST_REQUIRE(Context, Older.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Older.Ticket.Generation == A && Older.Ticket.IsValid() && !Older.Task.IsValid());
	MAHO_TEST_CHECK(Context, Compute->Submit(A, MakeOperation(), Record).Admission == EComputeAdmission::Busy);
	const auto Newer = Compute->Submit(B, MakeOperation(), [&](FComputeResult Result)
	{
		const auto Value = Fast.Payload.lock();
		MAHO_TEST_CHECK(Context, Value && *Value == 42);
		Record(Result);
	});
	MAHO_TEST_REQUIRE(Context, Newer.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Compute->InFlight() == 2 && Results.empty());
	const auto Offers = Fast.Offers;
	MAHO_TEST_CHECK(Context, Compute->Submit(B, MakeOperation(), Record).Admission == EComputeAdmission::Busy);
	MAHO_TEST_CHECK(Context, Fast.Offers == Offers);
	MAHO_TEST_CHECK(Context, Compute->Pump() == 1);
	MAHO_TEST_REQUIRE(Context, Results.size() == 1);
	MAHO_TEST_CHECK(Context, Results.front().Ticket == Newer.Ticket && Results.front().Status == EComputeStatus::Succeeded);
	MAHO_TEST_CHECK(Context, Fast.Payload.expired() && !Slow.Payload.expired());

	MAHO_TEST_CHECK(Context, Compute->Cancel(Older.Ticket));
	MAHO_TEST_CHECK(Context, !Compute->Cancel(Older.Ticket));
	Fast.Stale = Newer.Ticket;
	Fast.Outcome = EComputeStatus::Failed;
	const auto Failed = Compute->Submit(B, MakeOperation(), Record);
	MAHO_TEST_REQUIRE(Context, Failed.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Failed.Ticket.Sequence > Newer.Ticket.Sequence);
	MAHO_TEST_CHECK(Context, Compute->Cancel(Failed.Ticket));
	MAHO_TEST_CHECK(Context, Compute->Pump() == 0);
	MAHO_TEST_CHECK(Context, Compute->InFlight() == 2 && Results.size() == 1);
	MAHO_TEST_CHECK(Context, Slow.bSawCancel && !Slow.Payload.expired() && !Fast.Payload.expired());
	Compute->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 3);
	const auto& Cancelled = Results[1].Ticket == Older.Ticket ? Results[1] : Results[2];
	const auto& Error = Results[1].Ticket == Failed.Ticket ? Results[1] : Results[2];
	MAHO_TEST_CHECK(Context, Cancelled.Ticket == Older.Ticket && Cancelled.Status == EComputeStatus::Cancelled);
	MAHO_TEST_CHECK(Context, Error.Ticket == Failed.Ticket && Error.Status == EComputeStatus::Failed);
	MAHO_TEST_CHECK(Context, Slow.Payload.expired() && Fast.Payload.expired());

	Fast.Outcome = EComputeStatus::DeviceLost;
	const auto Lost = Compute->Submit(B, MakeOperation(), Record);
	MAHO_TEST_REQUIRE(Context, Lost.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Compute->Cancel(Lost.Ticket));
	Compute->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 4);
	MAHO_TEST_CHECK(Context, Results.back().Ticket == Lost.Ticket && Results.back().Status == EComputeStatus::DeviceLost);
	MAHO_TEST_CHECK(Context, Compute->Submit(B, MakeOperation(), Record).Admission == EComputeAdmission::Unavailable);

	Second.Reset();
	MAHO_TEST_REQUIRE(Context, Second.Bind(*Compute, "Second", Fast));
	const auto Next = Compute->FindBackend("Second");
	MAHO_TEST_CHECK(Context, Next != B);
	MAHO_TEST_CHECK(Context, Compute->Submit(B, MakeOperation(), Record).Admission == EComputeAdmission::Unavailable);
	Fast.Outcome = EComputeStatus::Succeeded;
	const auto Recovered = Compute->Submit(Next, MakeOperation(), Record);
	MAHO_TEST_REQUIRE(Context, Recovered.Admission == EComputeAdmission::Accepted);
	Fast.Stale = { B, Recovered.Ticket.Sequence };
	MAHO_TEST_CHECK(Context, !Compute->Cancel(Fast.Stale));
	MAHO_TEST_CHECK(Context, Compute->Pump() == 0 && !Fast.Payload.expired());
	Second.Reset();
	MAHO_TEST_REQUIRE(Context, Results.size() == 5);
	MAHO_TEST_CHECK(Context, Results.back().Ticket == Recovered.Ticket && Results.back().Status == EComputeStatus::Succeeded);
	MAHO_TEST_CHECK(Context, !Slow.bInvalidAccess && !Fast.bInvalidAccess);
	MAHO_TEST_CHECK(Context, Compute->FindBackend("Second") == 0 && Compute->InFlight() == 0);

	MAHO_TEST_REQUIRE(Context, Second.Bind(*Compute, "Second", Fast));
	const auto Throwing = Compute->Submit(A, MakeOperation(), [&](FComputeResult Result)
	{
		Record(Result);
		throw std::runtime_error("completion");
	});
	const auto Other = Compute->Submit(Compute->FindBackend("Second"), MakeOperation(), Record);
	MAHO_TEST_REQUIRE(Context, Throwing.Admission == EComputeAdmission::Accepted && Other.Admission == EComputeAdmission::Accepted);
	Compute->Drain();
	MAHO_TEST_REQUIRE(Context, Results.size() == 7 && Compute->InFlight() == 0);
	MAHO_TEST_CHECK(Context, (Results[5].Ticket == Throwing.Ticket && Results[6].Ticket == Other.Ticket)
		|| (Results[6].Ticket == Throwing.Ticket && Results[5].Ticket == Other.Ticket));
	MAHO_TEST_CHECK(Context, Slow.Payload.expired() && Fast.Payload.expired());
}

void CheckComputeLifecycle(FCaseContext& Context)
{
	FControlledBackend Backend;
	int Published = 0;
	int Deliveries = 0;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "MahoComputeMissingModule" };
	MAHO_TEST_CHECK(Context, !Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, GetService<ICompute>() == nullptr);

	Config.StartupModules = { "Paths", "Config", "Log" };
	Config.ResolveFramesInFlight = [&](FEngineRuntime&) -> std::size_t
	{
		MAHO_TEST_CHECK(Context, GetService<ILog>() != nullptr && GetService<ICompute>() != nullptr);
		throw std::runtime_error("resolve");
	};
	MAHO_TEST_CHECK(Context, !Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	MAHO_TEST_CHECK(Context, GetService<ILog>() == nullptr && GetService<ICompute>() == nullptr);
	MAHO_TEST_CHECK(Context, Runtime.GetModules().InstalledCount() == 0 && Runtime.GetTaskSystem() == nullptr);

	Config.ResolveFramesInFlight = [&](FEngineRuntime&) -> std::size_t
	{
		auto* Candidate = GetService<ICompute>();
		MAHO_TEST_CHECK(Context, Candidate != nullptr);
		if (Candidate)
		{
			FComputeRegistration Temporary;
			MAHO_TEST_CHECK(Context, Temporary.Bind(*Candidate, "Temporary", Backend));
			const auto Offer = Candidate->Submit(Candidate->FindBackend("Temporary"), MakeOperation(), [](FComputeResult) {});
			MAHO_TEST_CHECK(Context, Offer.Admission == EComputeAdmission::Unavailable);
		}
		return 1;
	};
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Compute = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Compute != nullptr);
	MAHO_TEST_CHECK(Context, Compute->FindBackend("Temporary") == 0 && Backend.Offers == 0);
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Compute, "Bound", Backend));
	const auto Generation = Compute->FindBackend("Bound");
	auto& Tasks = *Runtime.GetTaskSystem();
	Tasks.Advance(1);
	Backend.PendingPolls = 3;
	auto Lease = std::make_shared<int>(0);
	std::weak_ptr<int> Witness = Lease;
	const auto Accepted = Compute->Submit(Generation, MakeOperation(), [&, Hold = std::move(Lease)](FComputeResult Result)
	{
		++Deliveries;
		MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded && Hold);
		MAHO_TEST_CHECK(Context, GetService<ILog>() != nullptr);
		Tasks.AddTask("Publish", [&](FTaskBuilder& Builder)
		{
			return [Write = Builder.Write(Published), Value = Backend.Payload.lock()] { *Write = Value ? *Value : -1; };
		});
	});
	MAHO_TEST_REQUIRE(Context, Accepted.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Runtime.GetModules().Uninstall("Log"));
	MAHO_TEST_CHECK(Context, GetService<ILog>() == nullptr);
	MAHO_TEST_CHECK(Context, Published == 42 && Deliveries == 1 && Compute->InFlight() == 0);
	MAHO_TEST_CHECK(Context, Witness.expired() && Backend.Payload.expired() && !Backend.bInvalidAccess);
	MAHO_TEST_CHECK(Context, Compute->Submit(Generation, MakeOperation(), [](FComputeResult) {}).Admission == EComputeAdmission::Closed);
	Compute->CloseAndDrain();
	Runtime.Shutdown();
	MAHO_TEST_CHECK(Context, GetService<ICompute>() == nullptr);

	Config.MaxFrames = 2;
	Config.StartupModules.clear();
	Config.ResolveFramesInFlight = {};
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	Compute = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Compute != nullptr);
	FComputeRegistration Replacement;
	MAHO_TEST_REQUIRE(Context, Replacement.Bind(*Compute, "Bound", Backend));
	Registration.Reset();
	const auto Next = Compute->FindBackend("Bound");
	MAHO_TEST_REQUIRE(Context, Next != 0 && Next != Generation);
	Runtime.Run([&](FEngineRuntime&, const FFrameAdvance& Frame, double)
	{
		MAHO_TEST_CHECK(Context, Deliveries == static_cast<int>(Frame.Frame));
		const auto Offer = Compute->Submit(Next, MakeOperation(), [&](FComputeResult Result)
		{
			MAHO_TEST_CHECK(Context, Result.Status == EComputeStatus::Succeeded);
			++Deliveries;
		});
		MAHO_TEST_CHECK(Context, Offer.Admission == EComputeAdmission::Accepted);
	});
	MAHO_TEST_CHECK(Context, Deliveries == 3 && GetService<ICompute>() == nullptr);
	MAHO_TEST_CHECK(Context, Backend.Payload.expired() && !Backend.bInvalidAccess);
}
} // namespace

MAHO_TEST_CASE("Runtime.ComputeCpu", CheckComputeCpu)
MAHO_TEST_CASE("Runtime.ComputeRetirement", CheckComputeRetirement)
MAHO_TEST_CASE("Runtime.ComputeLifecycle", CheckComputeLifecycle)
