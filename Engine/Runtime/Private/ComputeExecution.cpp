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
	std::size_t First = 0, End = 0; // half-open range of direct consumers
	std::size_t Next = KGraphNone; // exactly one ready, retry or blocked queue at a time
	FGraphWork Work;
	FComputeTicket Ticket;
	bool bPrepared = false;
	bool bTransfer = false;
};

struct FQueue
{
	std::size_t Front = KGraphNone, Back = KGraphNone, Count = 0, Transfers = 0;
};

// The backing arrays belong to one run. Do not keep a borrowed replica, including when
// eligibility or a factory throws. Only capacity survives to the next action.
struct FArguments
{
	std::vector<FGraphReplica> Inputs;
	std::vector<FGraphValue> InValues, OutValues;
	std::vector<FGraphTarget> Outputs;

	struct FScope
	{
		FArguments& Args;
		~FScope()
		{
			Args.Inputs.clear();
			Args.InValues.clear();
			Args.OutValues.clear();
			Args.Outputs.clear();
		}
	};
};

} // namespace

class FComputeRun
{
	friend struct FGraphActionOwner;

public:
	FComputeRun(FComputeDriver& InHost, FUses& InUses, FGraphRequest Request, FGraphPlan Plan,
		FGraphCompletion Completion)
		: Host(InHost), Uses(InUses), Description(std::move(Request)), Deliver(std::move(Completion)),
		  Slots(Plan.Slots.size()), Access(Plan.Slots.size()), Nodes(Plan.Actions.size())
	{
		// Count direct consumers and fill a single adjacency array in stable action order.
		// Ready and retry links live in the nodes. Completion never allocates queue storage.
		for (std::size_t I = 0; I < Nodes.size(); ++I)
		{
			const auto& Dependencies = Plan.Actions[I].Dependencies;
			Nodes[I].Missing = Dependencies.size();
			Nodes[I].bTransfer = Description.Implementations[Plan.Actions[I].Implementation].Execution
				== EGraphExecution::Transfer;
			if (Dependencies.empty()) { Push(Ready, I); }
			for (const auto Producer : Dependencies) { ++Nodes[Producer].End; }
		}
		std::size_t Total = 0;
		for (auto& Node : Nodes)
		{
			const auto Count = Node.End;
			Node.First = Node.End = Total;
			Total += Count;
		}
		Consumers.resize(Total);
		for (std::size_t I = 0; I < Nodes.size(); ++I)
		{
			for (const auto Producer : Plan.Actions[I].Dependencies) { Consumers[Nodes[Producer].End++] = I; }
		}
		Result.Plan = std::move(Plan);
	}

	~FComputeRun()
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

	FComputeRun(const FComputeRun&) = delete;
	FComputeRun& operator=(const FComputeRun&) = delete;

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

	std::size_t Active() const noexcept { return Running; }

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

	void Issue(bool bDraining, std::size_t Capacity) noexcept
	{
		if (Result.Status != EComputeStatus::Pending || (!Ready.Count && Waiting.empty()))
		{
			return;
		}
		try
		{
			// Only the head of a queue behind an exclusive lease needs another attempt.
			// A remaining queue owns no cross-run links and cannot outlive its input slot.
			std::size_t Kept = 0;
			for (const auto Slot : Waiting)
			{
				auto& Queue = Blocked[Slot];
				if (!Access[Slot]->bDeviceBusy) { Push(Ready, Pop(Queue)); }
				if (Queue.Count) { Waiting[Kept++] = Slot; }
			}
			Waiting.resize(Kept);

			// Allow up to one physical window of additional synchronous continuations.
			// A backend refusal stays off the ready list until this sweep ends.
			FQueue Deferred, Retry;
			const auto Limit = Ready.Count + std::min(Capacity, Nodes.size() - Ready.Count);
			bool bProgress = false;
			for (std::size_t I = 0; I < Limit && Ready.Count; ++I)
			{
				// Synchronous transfers occupy no physical slot. Preserve the order of all
				// skipped physical actions, and never prepare them against a full host.
				const bool bFull = Host.Full();
				if (bFull && !Ready.Transfers) { break; }
				const auto Index = Pop(Ready);
				if (bFull && !Nodes[Index].bTransfer)
				{
					Push(Deferred, Index);
					continue;
				}
				std::size_t Conflict = KGraphNone;
				const auto Admission = Offer(Index, Conflict);
				if (Admission == EComputeAdmission::Busy)
				{
					if (Conflict == KGraphNone) { Push(Retry, Index); }
					else
					{
						if (Blocked.empty()) { Blocked.resize(Slots.size()); }
						auto& Queue = Blocked[Conflict];
						if (!Queue.Count) { Waiting.push_back(Conflict); }
						Push(Queue, Index);
					}
				}
				else if (Admission != EComputeAdmission::Accepted)
				{
					Stop(EComputeStatus::Failed);
					return;
				}
				else { bProgress = true; }
			}
			Append(Deferred, Ready);
			Append(Deferred, Retry);
			Ready = Deferred;
			// No physical request remains to free space. A drain cannot depend on future
			// frames or external work. Busy during a normal Pump stays retryable.
			if (bDraining && Ready.Count && !bProgress && Host.InFlight() == 0)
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
		if (Running || (Result.Status == EComputeStatus::Pending && (Ready.Count || !Waiting.empty())))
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
	void Push(FQueue& Queue, std::size_t Index)
	{
		if (Queue.Count) { Nodes[Queue.Back].Next = Index; }
		else { Queue.Front = Index; }
		Queue.Back = Index;
		++Queue.Count;
		Queue.Transfers += Nodes[Index].bTransfer;
	}

	std::size_t Pop(FQueue& Queue)
	{
		const auto Index = Queue.Front;
		Queue.Front = Nodes[Index].Next;
		Nodes[Index].Next = KGraphNone;
		--Queue.Count;
		Queue.Transfers -= Nodes[Index].bTransfer;
		return Index;
	}

	void Append(FQueue& Queue, const FQueue& Tail)
	{
		if (!Tail.Count) { return; }
		if (!Queue.Count) { Queue = Tail; return; }
		Nodes[Queue.Back].Next = Tail.Front;
		Queue.Back = Tail.Back;
		Queue.Count += Tail.Count;
		Queue.Transfers += Tail.Transfers;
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
		FArguments::FScope Clear{ Args };
		auto& [Inputs, InValues, OutValues, Outputs] = Args;
		Inputs.reserve(Action.Inputs.size());
		InValues.reserve(Action.Inputs.size());
		Outputs.reserve(Action.Outputs.size());
		OutValues.reserve(Action.Outputs.size());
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
		for (auto I = Node.First; I < Node.End; ++I)
		{
			const auto Consumer = Consumers[I];
			if (--Nodes[Consumer].Missing == 0)
			{
				Push(Ready, Consumer);
			}
		}
	}

	EComputeAdmission Offer(std::size_t Index, std::size_t& Conflict)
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
				Conflict = Slot;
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
		const auto Submission = Host.Launch(Impl.Generation, Node.Work, { *this, Index });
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
	std::vector<std::size_t> Consumers;
	FArguments Args;
	FQueue Ready;
	std::vector<FQueue> Blocked; // allocated only on an actual conflict
	std::vector<std::size_t> Waiting;
	std::size_t Running = 0;
};

void FGraphActionOwner::Retire(FComputeResult Done) const noexcept
{
	// Launch and ticket registration finish under the same driver guard before PollAll.
	auto& Instance = Run.get();
	MAHO_VERIFY(Instance.Running && Index < Instance.Nodes.size());
	MAHO_VERIFY(Done.Ticket.IsValid() && Instance.Nodes[Index].Ticket == Done.Ticket);
	Instance.Complete(Index, Done.Status);
}

namespace
{

class FComputeExecution final : public IComputeExecution
{
public:
	FComputeExecution(FComputeDriver& InHost, std::size_t InCapacity, std::uint64_t InGeneration)
		: Host(InHost), Capacity(InCapacity), Generation(InGeneration)
	{
		Runs.reserve(Capacity);
		Serviced.reserve(Capacity);
	}

	std::size_t InFlight() const noexcept override
	{
		return Host.OnDriver() ? Runs.size() - Retired : 0;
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
			auto Selected = PlanSubmission(Host, Request, bCpuReady);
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
			auto Run = std::make_unique<FComputeRun>(Host, Uses, std::move(Request), std::move(Selected), std::move(Completion));
			if (!Run->AttachSources())
			{
				return { EComputeAdmission::Invalid, {}, EGraphError::Invalid };
			}
			MAHO_VERIFY(NextSequence != 0);
			const FComputeTicket Ticket{ Generation, NextSequence++ };
			Run->Result.Ticket = Ticket;
			Runs.push_back(std::move(Run));
			// From this point on even a factory failure delivers one terminal result.
			Runs.back()->Issue(false, Capacity);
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
		std::size_t Kept = 0;
		// Stable order in both groups. A pending poll consumes no turn, and a third graph
		// continually gaining unrelated slots cannot reset the priority of a blocked peer.
		for (std::size_t I = 0; I < Before; ++I)
		{
			auto& Run = Runs[I];
			const auto Outstanding = Run->Active();
			Run->Issue(bDraining, Capacity);
			if (Run->Finish())
			{
				Run.reset();
				++Retired; // subsequent callbacks in this sweep must see the updated count
			}
			else if (Before > 1 && Run->Active() > Outstanding)
			{
				Serviced.push_back(std::move(Run));
			}
			else
			{
				if (Kept != I) { Runs[Kept] = std::move(Run); }
				++Kept;
			}
		}
		Runs.resize(Kept);
		for (auto& Run : Serviced) { Runs.push_back(std::move(Run)); }
		Serviced.clear();
		Retired = 0;
		return Before - Runs.size();
	}

private:
	FComputeDriver& Host;
	const std::size_t Capacity;
	const std::uint64_t Generation;
	std::uint64_t NextSequence = 1;
	std::size_t Retired = 0;
	FUses Uses;
	std::vector<std::unique_ptr<FComputeRun>> Runs, Serviced;
};

} // namespace

std::unique_ptr<IComputeExecution> CreateComputeExecution(
	FComputeDriver& Host, std::size_t Capacity, std::uint64_t Generation)
{
	return std::make_unique<FComputeExecution>(Host, Capacity, Generation);
}

} // namespace Maho
