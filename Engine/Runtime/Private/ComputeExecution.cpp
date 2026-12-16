#include "ComputeExecution.h"
#include "ComputePlanner.h"

#include <Core/Base/Fatal.h>

#include <algorithm>
#include <unordered_map>

namespace Maho
{
namespace
{

// One table per driver, shared across concurrently submitted graphs. Keys are valid only
// while a slot owns the envelope. Driver conversions finish before any subsequent offer.
struct FUse
{
	FGraphFormat Format;
	std::size_t Owners = 0;
	bool bPrivate = false;
	bool bDeviceBusy = false;
};

using FUses = std::unordered_map<const void*, FUse>;

struct FNode
{
	std::size_t Missing = 0;
	std::vector<std::size_t> Consumers;
	FGraphWork Work;
	FComputeTicket Ticket;
	bool bPrepared = false;
};

class FRun
{
public:
	FRun(FComputeDriver& InHost, FUses& InUses, FGraphRequest Request, FGraphPlan Plan,
		FGraphCompletion Completion)
		: Host(InHost), Uses(InUses), Description(std::move(Request)), Deliver(std::move(Completion)),
		  Slots(Plan.Slots.size()), Access(Plan.Slots.size()), Nodes(Plan.Actions.size())
	{
		// Each action enters Ready exactly once. No allocation on a completion path.
		Ready.resize(Nodes.size());
		for (std::size_t I = 0; I < Nodes.size(); ++I)
		{
			const auto& Dependencies = Plan.Actions[I].Dependencies;
			Nodes[I].Missing = Dependencies.size();
			if (Dependencies.empty())
			{
				Enqueue(I);
			}
			for (const auto Producer : Dependencies)
			{
				Nodes[Producer].Consumers.push_back(I);
			}
		}
		Result.Plan = std::move(Plan);
	}

	~FRun()
	{
		MAHO_VERIFY(Running == 0);
		for (std::size_t I = 0; I < Access.size(); ++I)
		{
			if (Access[I] && --Access[I]->Owners == 0)
			{
				Uses.erase(Slots[I].Storage.StorageIdentity());
			}
		}
	}

	FRun(const FRun&) = delete;
	FRun& operator=(const FRun&) = delete;

	bool AttachSources()
	{
		for (std::size_t I = 0; I < Description.Sources.size(); ++I)
		{
			if (!Attach(I, std::move(Description.Sources[I]), false))
			{
				return false;
			}
		}
		return true;
	}

	FGraphResult Result;

	void Stop(EComputeStatus Cause)
	{
		if (Result.Status == EComputeStatus::Pending)
		{
			Result.Status = Cause;
			for (const auto& Node : Nodes)
			{
				if (Node.Ticket.IsValid())
				{
					Host.Revoke(Node.Ticket);
				}
			}
		}
		else if (Cause == EComputeStatus::DeviceLost || Result.Status == EComputeStatus::Cancelled)
		{
			// Later errors, including device loss, take precedence over intent to cancel.
			Result.Status = Cause;
		}
	}

	void Issue(bool bDraining) noexcept
	{
		if (Result.Status != EComputeStatus::Pending)
		{
			return;
		}
		try
		{
			// One sweep of the ready ring. Stop at physical capacity instead of preparing
			// every remaining root, which would rescan a wide fan on each retirement.
			const auto Initial = Queued;
			bool bProgress = false;
			for (std::size_t I = 0; I < Initial && !Host.Full(); ++I)
			{
				const auto Index = Ready[Head];
				Head = (Head + 1) % Ready.size();
				--Queued;
				const auto Admission = Offer(Index);
				if (Admission == EComputeAdmission::Busy)
				{
					Enqueue(Index);
				}
				else if (Admission != EComputeAdmission::Accepted)
				{
					Stop(EComputeStatus::Failed);
					return;
				}
				else { bProgress = true; }
			}
			// No physical request remains to free space. A drain cannot depend on future
			// frames or external work. Busy during a normal Pump stays retryable.
			if (bDraining && Queued && !bProgress && Host.InFlight() == 0)
			{
				Stop(EComputeStatus::Failed);
			}
		}
		catch (...)
		{
			Stop(EComputeStatus::Failed);
		}
	}

	bool Finish()
	{
		if (Running || (Result.Status == EComputeStatus::Pending && Queued))
		{
			return false;
		}
		if (Result.Status == EComputeStatus::Pending)
		{
			// A pass-through device target may be borrowed by another graph. Delivery
			// to the application must not race that still-executing dispatch.
			for (const auto Slot : Result.Plan.Targets)
			{
				if (Access[Slot]->bDeviceBusy) { return false; }
			}
			try
			{
				Result.Outputs.reserve(Result.Plan.Targets.size());
				for (const auto Slot : Result.Plan.Targets)
				{
					if (!Host.Alive(Slots[Slot].Target.Format.Generation))
					{
						Result.Status = EComputeStatus::DeviceLost;
						Result.Outputs.clear();
						break;
					}
					Result.Outputs.push_back(Slots[Slot]);
				}
				if (Result.Status == EComputeStatus::Pending)
				{
					Result.Status = EComputeStatus::Succeeded;
				}
			}
			catch (...)
			{
				Result.Outputs.clear();
				Result.Status = EComputeStatus::Failed;
			}
		}
		try
		{
			Deliver(std::move(Result));
		}
		catch (...)
		{
			ReportError("Compute: graph result handler threw");
		}
		return true;
	}

private:
	void Enqueue(std::size_t Index)
	{
		MAHO_VERIFY(Queued < Ready.size());
		Ready[(Head + Queued) % Ready.size()] = Index;
		++Queued;
	}

	bool Attach(std::size_t Index, FGraphReplica Replica, bool bPrivate)
	{
		auto [It, bNew] = Uses.try_emplace(Replica.Storage.StorageIdentity(), FUse{ Replica.Target.Format });
		FUse& Use = It->second;
		if (!bNew && (bPrivate || Use.bPrivate || Use.Format != Replica.Target.Format))
		{
			return false;
		}
		Use.bPrivate = bPrivate;
		++Use.Owners;
		Access[Index] = &Use;
		Slots[Index] = std::move(Replica);
		return true;
	}

	bool Prepare(std::size_t Index, const FGraphAction& Action, const FGraphImplementation& Impl)
	{
		std::vector<FGraphReplica> Inputs;
		std::vector<FGraphValue> InValues, OutValues;
		std::vector<FGraphTarget> Outputs;
		for (const auto Slot : Action.Inputs)
		{
			Inputs.push_back(Slots[Slot]);
			InValues.push_back(Description.Values[Slots[Slot].Target.Value]);
		}
		for (const auto Slot : Action.Outputs)
		{
			const auto& Target = Result.Plan.Slots[Slot];
			Outputs.push_back(Target);
			OutValues.push_back(Description.Values[Target.Value]);
		}
		const auto Parameters = Action.Task == KGraphNone ? std::span<const std::byte>{}
			: std::span<const std::byte>{ Description.Tasks[Action.Task].Parameters };
		const FGraphInvocation Invocation{ InValues, OutValues, Parameters };
		if (Impl.Supports && !Impl.Supports(Invocation))
		{
			return false;
		}
		auto& Node = Nodes[Index];
		Node.Work = Impl.Prepare(Invocation, Inputs, Outputs);
		if (Node.Work.Outputs.size() != Outputs.size()
			|| static_cast<bool>(Node.Work.Cpu) != (Impl.Execution == EGraphExecution::Cpu)
			|| static_cast<bool>(Node.Work.Device) != (Impl.Execution == EGraphExecution::Device))
		{
			return false;
		}
		for (std::size_t I = 0; I < Outputs.size(); ++I)
		{
			auto& Output = Node.Work.Outputs[I];
			const auto Required = OutValues[I].Count * Outputs[I].Format.Stride; // checked by planner
			if (!Output.Storage || Output.Target != Outputs[I] || Output.Capacity < Required
				|| Output.Capacity - Required > Description.MaxBytes - Result.Plan.Bytes)
			{
				return false;
			}
			Result.Plan.Bytes += Output.Capacity - Required;
			if (!Attach(Action.Outputs[I], std::move(Output), true))
			{
				return false;
			}
		}
		Node.Work.Outputs.clear();
		Node.bPrepared = true;
		return true;
	}

	void Complete(std::size_t Index, EComputeStatus Status)
	{
		auto& Node = Nodes[Index];
		const auto& Action = Result.Plan.Actions[Index];
		if (Node.Ticket.IsValid())
		{
			--Running;
			Node.Ticket = {};
			for (const auto Slot : Action.Inputs)
			{
				Access[Slot]->bDeviceBusy = false;
			}
		}
		if (Status != EComputeStatus::Succeeded)
		{
			Stop(Status);
			return;
		}
		if (Result.Status != EComputeStatus::Pending)
		{
			return;
		}
		if (Action.Task == KGraphNone)
		{
			++Result.Transfers;
			const auto& Target = Result.Plan.Slots[Action.Outputs.front()];
			Result.TransferBytes += Description.Values[Target.Value].Count * Target.Format.Stride;
		}
		for (const auto Consumer : Node.Consumers)
		{
			if (--Nodes[Consumer].Missing == 0)
			{
				Enqueue(Consumer);
			}
		}
	}

	EComputeAdmission Offer(std::size_t Index)
	{
		const auto& Action = Result.Plan.Actions[Index];
		const auto& Impl = Description.Implementations[Action.Implementation];
		const auto IsLive = [&](std::size_t Slot) { return Host.Alive(Result.Plan.Slots[Slot].Format.Generation); };
		if (!Host.Alive(Impl.Generation) || !std::all_of(Action.Inputs.begin(), Action.Inputs.end(), IsLive)
			|| !std::all_of(Action.Outputs.begin(), Action.Outputs.end(), IsLive))
		{
			return EComputeAdmission::Unavailable;
		}
		for (const auto Slot : Action.Inputs)
		{
			if (Access[Slot]->bDeviceBusy)
			{
				return EComputeAdmission::Busy;
			}
		}
		auto& Node = Nodes[Index];
		if (!Node.bPrepared && !Prepare(Index, Action, Impl))
		{
			return EComputeAdmission::Invalid;
		}
		if (Impl.Execution == EGraphExecution::Transfer)
		{
			Complete(Index, EComputeStatus::Succeeded);
			return EComputeAdmission::Accepted;
		}
		const auto Submission = Host.Launch(Impl.Generation, Node.Work, [this, Index](FComputeResult Done)
		{
			Complete(Index, Done.Status);
		});
		if (Submission.Admission == EComputeAdmission::Accepted)
		{
			Node.Ticket = Submission.Ticket;
			++Running;
			if (Impl.Execution == EGraphExecution::Device)
			{
				++Result.DeviceTasks;
				for (const auto Slot : Action.Inputs)
				{
					Access[Slot]->bDeviceBusy = true;
				}
			}
			else
			{
				++Result.CpuTasks;
			}
		}
		return Submission.Admission;
	}

	FComputeDriver& Host;
	FUses& Uses;
	FGraphRequest Description;
	FGraphCompletion Deliver;
	std::vector<FGraphReplica> Slots;
	std::vector<FUse*> Access;
	std::vector<FNode> Nodes;
	std::vector<std::size_t> Ready;
	std::size_t Head = 0, Queued = 0, Running = 0;
};

class FComputeExecution final : public IComputeExecution
{
public:
	FComputeExecution(FComputeDriver& InHost, std::size_t InCapacity, std::uint64_t InGeneration)
		: Host(InHost), Capacity(InCapacity), Generation(InGeneration)
	{
		Runs.reserve(Capacity);
	}

	std::size_t InFlight() const noexcept override
	{
		return Host.OnDriver() ? Runs.size() : 0;
	}

	FGraphPlan Plan(const FGraphRequest& Request) const override
	{
		if (Host.Gate() != EComputeAdmission::Accepted)
		{
			return {};
		}
		FComputeDriver::FDriveGuard Guard(Host.bDriving);
		// Standalone planning describes the full catalogue. Actual admission also needs an
		// open frame to dispatch CPU closures and re-evaluates every bound generation.
		try
		{
			return PlanComputeGraph(Host, Request);
		}
		catch (...)
		{
			return {};
		}
	}

	FGraphSubmission Submit(FGraphRequest Request, FGraphCompletion Completion) override
	{
		const auto Gate = Host.Gate();
		if (Gate != EComputeAdmission::Accepted)
		{
			return { Gate };
		}
		if (!Completion)
		{
			return { EComputeAdmission::Invalid, {}, EGraphError::Invalid };
		}
		if (Runs.size() >= Capacity)
		{
			return { EComputeAdmission::Busy };
		}
		FComputeDriver::FDriveGuard Guard(Host.bDriving);
		try
		{
			const bool bCpuReady = Host.HasFrame();
			auto Selected = PlanComputeGraph(Host, Request, bCpuReady);
			if (Selected.Error != EGraphError::None)
			{
				auto Admission = EComputeAdmission::Invalid;
				if (Selected.Error == EGraphError::Unsupported)
				{
					Admission = bCpuReady ? EComputeAdmission::Unsupported : EComputeAdmission::Unavailable;
				}
				else if (Selected.Error == EGraphError::Stale)
				{
					Admission = EComputeAdmission::Unavailable;
				}
				return { Admission, {}, Selected.Error };
			}
			auto Run = std::make_unique<FRun>(Host, Uses, std::move(Request), std::move(Selected), std::move(Completion));
			if (!Run->AttachSources())
			{
				return { EComputeAdmission::Invalid, {}, EGraphError::Invalid };
			}
			MAHO_VERIFY(NextSequence != 0);
			const FComputeTicket Ticket{ Generation, NextSequence++ };
			Run->Result.Ticket = Ticket;
			Runs.push_back(std::move(Run));
			// From this point on even a factory failure delivers one terminal result.
			Runs.back()->Issue(false);
			return { EComputeAdmission::Accepted, Ticket };
		}
		catch (...)
		{
			return { EComputeAdmission::Invalid, {}, EGraphError::Invalid };
		}
	}

	bool Cancel(FComputeTicket Ticket) override
	{
		if (!Host.OnDriver() || Host.bDriving || Ticket.Generation != Generation)
		{
			return false;
		}
		for (const auto& Run : Runs)
		{
			if (Run->Result.Ticket == Ticket && Run->Result.Status == EComputeStatus::Pending)
			{
				Run->Stop(EComputeStatus::Cancelled);
				return true;
			}
		}
		return false;
	}

	std::size_t Advance(bool bDraining) override
	{
		const auto Before = Runs.size();
		for (std::size_t I = 0; I < Runs.size();)
		{
			Runs[I]->Issue(bDraining);
			if (Runs[I]->Finish())
			{
				std::swap(Runs[I], Runs.back());
				Runs.pop_back();
			}
			else
			{
				++I;
			}
		}
		// Rotate priority so a wide graph cannot monopolize a small physical ring.
		if (Runs.size() > 1) { std::rotate(Runs.begin(), Runs.begin() + 1, Runs.end()); }
		return Before - Runs.size();
	}

private:
	FComputeDriver& Host;
	const std::size_t Capacity;
	const std::uint64_t Generation;
	std::uint64_t NextSequence = 1;
	FUses Uses;
	std::vector<std::unique_ptr<FRun>> Runs;
};

} // namespace

std::unique_ptr<IComputeExecution> CreateComputeExecution(
	FComputeDriver& Host, std::size_t Capacity, std::uint64_t Generation)
{
	return std::make_unique<FComputeExecution>(Host, Capacity, Generation);
}

} // namespace Maho
