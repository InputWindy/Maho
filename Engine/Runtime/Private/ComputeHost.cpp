#include "ComputeHost.h"
#include "ComputeExecution.h"

#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace Maho
{
namespace
{

// A session restart must not alias a ticket kept by the application. Each registered execution
// domain (including the built-in CPU domain) gets a new process-wide generation.
std::uint64_t NewGeneration()
{
	static std::atomic<std::uint64_t> Next{ 1 };
	const std::uint64_t Id = Next.fetch_add(1, std::memory_order_relaxed);
	MAHO_VERIFY(Id != 0);
	return Id;
}

struct FBackend
{
	std::string Name;
	IComputeBackend* Instance;
	std::uint64_t Generation;
	bool bLost = false;
};

using FSlotOwner = std::variant<std::monostate, FComputeCompletion, FGraphActionOwner>;

bool IsBound(const FSlotOwner& Owner)
{
	if (const auto* Direct = std::get_if<FComputeCompletion>(&Owner)) { return static_cast<bool>(*Direct); }
	return std::holds_alternative<FGraphActionOwner>(Owner);
}

struct FSlot
{
	FComputeTicket Ticket;
	IComputeBackend* Backend = nullptr;
	FComputeOperation Operation;
	FSlotOwner Owner;
	bool bCancelled = false;

	FTaskCallable Execute;
	std::atomic<EComputeStatus> CpuStatus{ EComputeStatus::Pending };

	void ExecuteCpu()
	{
		EComputeStatus Status = EComputeStatus::Succeeded;
		try
		{
			Execute();
		}
		catch (...)
		{
			Status = EComputeStatus::Failed;
		}

		// FTaskSystem has no nonblocking handle query. Retire every user capture here. The
		// graph wrapper has only a pointer and touches nothing after publishing this result.
		Execute.Reset();
		CpuStatus.store(Status, std::memory_order_release);
	}
};

class FComputeHost final : public FComputeDriver
{
public:
	FComputeHost(FEngineRuntime& InRuntime, std::size_t Capacity)
		: Runtime(InRuntime), Slots(Capacity), Execution(CreateComputeExecution(*this, Capacity, NewGeneration()))
	{
		Order.reserve(Capacity);
		for (FSlot& Slot : Slots)
		{
			Order.push_back(&Slot);
		}
	}

	IComputeGraphs& Graphs() noexcept override { return *Execution; }

	std::uint64_t FindBackend(std::string_view Name) const noexcept override
	{
		if (OnDriver() && !bClosed)
		{
			for (const FBackend& Backend : Backends)
			{
				if (Backend.Name == Name && !Backend.bLost)
				{
					return Backend.Generation;
				}
			}
		}
		return 0;
	}

	std::size_t InFlight() const noexcept override
	{
		return OnDriver() ? Count : 0;
	}

	FComputeSubmission Submit(std::uint64_t Generation, FComputeOperation Operation,
		FComputeCompletion Completion) override
	{
		const auto Gate = CheckAdmission();
		if (Gate != EComputeAdmission::Accepted)
		{
			return { Gate };
		}
		FDriveGuard Guard(bDriving);
		return StartDevice(Generation, std::move(Operation), std::move(Completion));
	}

	FComputeSubmission StartDevice(std::uint64_t Generation, FComputeOperation Operation, FSlotOwner Owner)
	{
		if (!Operation || !IsBound(Owner))
		{
			return {};
		}
		for (const FBackend& Backend : Backends)
		{
			if (Generation == Backend.Generation && !Backend.bLost)
			{
				FSlot& Slot = Reserve(Generation, std::move(Owner));
				Slot.Backend = Backend.Instance;
				Slot.Operation = std::move(Operation);
				const auto Admission = Backend.Instance->TrySubmit(Slot.Ticket, Slot.Operation);
				if (Admission != EComputeAdmission::Accepted)
				{
					Release(Count - 1);
					return { Admission };
				}
				return { Admission, Slot.Ticket };
			}
		}
		return { EComputeAdmission::Unavailable };
	}

	FComputeSubmission SubmitCpu(FComputeCpuSetup Setup, FComputeCompletion Completion) override
	{
		const auto Gate = CheckAdmission();
		if (Gate != EComputeAdmission::Accepted)
		{
			return { Gate };
		}
		FDriveGuard Guard(bDriving);
		return StartCpu(std::move(Setup), std::move(Completion));
	}

	FComputeSubmission StartCpu(FComputeCpuSetup Setup, FSlotOwner Owner)
	{
		if (!Setup || !IsBound(Owner))
		{
			return {};
		}
		FTaskSystem& Tasks = *Runtime.GetTaskSystem();
		if (Tasks.Frame() == 0)
		{
			return { EComputeAdmission::Unavailable };
		}

		FSlot& Slot = Reserve(CpuGeneration, std::move(Owner));
		Slot.CpuStatus.store(EComputeStatus::Pending, std::memory_order_relaxed);
		bool bSetupComplete = false;
		FTaskHandle Handle;
		try
		{
			Handle = Tasks.AddTask("Runtime.ComputeCpu", [&](FTaskBuilder& Builder)
			{
				Slot.Execute = Setup(Builder);
				if (!Slot.Execute)
				{
					throw EComputeAdmission::Invalid;
				}
				bSetupComplete = true;
				return [&Slot]() { Slot.ExecuteCpu(); };
			});
		}
		catch (...)
		{
			// Only setup exceptions prove that nothing entered the graph. A graph allocation
			// failure after setup can leave a published task and cannot authorize slot reuse.
			if (bSetupComplete)
			{
				ReportFatal("Compute: task graph failed after CPU setup");
			}
			Release(Count - 1);
			return {};
		}
		return { EComputeAdmission::Accepted, Slot.Ticket, Handle };
	}

	FComputeSubmission Launch(std::uint64_t Generation, FGraphWork& Work, FGraphActionOwner Owner) override
	{
		// A graph accepted before CloseAndDrain may still have successors to issue.
		// Leave an unaccepted setup intact for the next progress sweep.
		if (Count == Slots.size())
		{
			return { EComputeAdmission::Busy };
		}
		return Work.Cpu
			? StartCpu(std::move(Work.Cpu), Owner)
			: StartDevice(Generation, Work.Device, Owner);
	}

	bool Cancel(FComputeTicket Ticket) noexcept override
	{
		if (!OnDriver() || bDriving)
		{
			return false;
		}
		return Revoke(Ticket);
	}

	bool Revoke(FComputeTicket Ticket) noexcept override
	{
		for (std::size_t I = 0; I < Count; ++I)
		{
			FSlot& Slot = *Order[I];
			if (Ticket == Slot.Ticket)
			{
				return !std::exchange(Slot.bCancelled, true);
			}
		}
		return false;
	}

	std::size_t Pump() override
	{
		if (!OnDriver() || bDriving || (!Count && !Execution->InFlight()))
		{
			return 0;
		}
		FDriveGuard Guard(bDriving);
		return Progress(false);
	}

	void Drain() override
	{
		// A failed quiescence check cannot permit module unload.
		MAHO_VERIFY(OnDriver() && !bDriving);
		FDriveGuard Guard(bDriving);
		while (Count || Execution->InFlight())
		{
			if (Progress(true) == 0)
			{
				std::this_thread::yield();
			}
		}
		// Only the driver can create new requests. All accepted work and callback stacks
		// have retired. The graph may still be finishing wrappers and publication tasks.
		if (FTaskSystem* Tasks = Runtime.GetTaskSystem())
		{
			Tasks->Wait();
		}
	}

	void CloseAndDrain() override
	{
		MAHO_VERIFY(OnDriver());
		bClosed = true;
		Drain();
	}

private:
	std::size_t Progress(bool bDraining)
	{
		const auto Retired = PollAll();
		return Retired + Execution->Advance(bDraining);
	}

	bool OnDriver() const noexcept override { return Driver == std::this_thread::get_id(); }
	bool Full() const noexcept override { return Count == Slots.size(); }
	bool HasFrame() const noexcept override
	{
		return Runtime.GetTaskSystem() && Runtime.GetTaskSystem()->Frame() != 0;
	}

	bool Alive(std::uint64_t Generation) const noexcept override
	{
		return Generation == 0 || std::any_of(Backends.begin(), Backends.end(), [Generation](const FBackend& Entry)
		{
			return Generation == Entry.Generation && !Entry.bLost;
		});
	}

	std::uint64_t Register(std::string_view Name, IComputeBackend& Backend) override
	{
		if (!OnDriver() || bDriving || bClosed || Name.empty())
		{
			return 0;
		}
		for (const FBackend& Entry : Backends)
		{
			if (Entry.Instance == &Backend || Entry.Name == Name)
			{
				return 0;
			}
		}
		Backends.push_back({ std::string(Name), &Backend, NewGeneration() });
		return Backends.back().Generation;
	}

	void Unregister(std::uint64_t Generation) override
	{
		MAHO_VERIFY(OnDriver() && !bDriving);
		const auto It = std::find_if(Backends.begin(), Backends.end(),
			[Generation](const FBackend& Entry) { return Entry.Generation == Generation; });
		if (It != Backends.end())
		{
			Drain();
			Backends.erase(It);
		}
	}

	EComputeAdmission Gate() const noexcept override
	{
		if (!OnDriver())
		{
			return EComputeAdmission::Unavailable;
		}
		if (bClosed)
		{
			return EComputeAdmission::Closed;
		}
		if (!Runtime.IsInitialized())
		{
			return EComputeAdmission::Unavailable;
		}
		return bDriving ? EComputeAdmission::Busy : EComputeAdmission::Accepted;
	}

	EComputeAdmission CheckAdmission() const noexcept
	{
		const auto State = Gate();
		return State == EComputeAdmission::Accepted && Count == Slots.size() ? EComputeAdmission::Busy : State;
	}

	FSlot& Reserve(std::uint64_t Generation, FSlotOwner&& Owner)
	{
		FSlot& Slot = *Order[Count++];
		MAHO_VERIFY(NextSequence != 0);
		Slot.Ticket = { Generation, NextSequence++ };
		Slot.Owner = std::move(Owner);
		return Slot;
	}

	void Release(std::size_t Index)
	{
		FSlot& Slot = *Order[Index];
		Slot.Owner.emplace<std::monostate>();
		Slot.Operation = {};
		Slot.Backend = nullptr;
		Slot.bCancelled = false;
		std::swap(Order[Index], Order[--Count]);
	}

	std::size_t PollAll()
	{
		const std::size_t Before = Count;
		for (std::size_t I = 0; I < Count;)
		{
			FSlot& Slot = *Order[I];
			auto Result = Slot.Backend
				? Slot.Backend->Poll(Slot.Ticket, Slot.bCancelled)
				: FComputeResult{ Slot.Ticket, Slot.CpuStatus.load(std::memory_order_acquire) };
			if (Result.Status == EComputeStatus::Pending || Result.Ticket != Slot.Ticket)
			{
				++I;
				continue;
			}
			if (Result.Status == EComputeStatus::DeviceLost)
			{
				for (FBackend& Backend : Backends)
				{
					if (Backend.Generation == Result.Ticket.Generation)
					{
						Backend.bLost = true;
					}
				}
			}
			if (Slot.bCancelled && Result.Status == EComputeStatus::Succeeded)
			{
				Result.Status = EComputeStatus::Cancelled;
			}
			if (const auto* Action = std::get_if<FGraphActionOwner>(&Slot.Owner))
			{
				Action->Retire(Result);
			}
			else
			{
				auto* Direct = std::get_if<FComputeCompletion>(&Slot.Owner);
				MAHO_VERIFY(Direct && *Direct);
				try
				{
					(*Direct)(Result);
				}
				catch (...)
				{
					ReportError("Compute: result handler threw");
				}
			}
			Release(I); // process the swapped-in slot on this same pass
		}
		return Before - Count;
	}

	FEngineRuntime& Runtime;
	const std::thread::id Driver = std::this_thread::get_id();
	const std::uint64_t CpuGeneration = NewGeneration();
	std::uint64_t NextSequence = 1;
	bool bClosed = false;
	std::vector<FBackend> Backends;
	std::vector<FSlot> Slots;
	std::vector<FSlot*> Order; // dense live prefix, free suffix. Slots never move.
	std::size_t Count = 0;
	std::unique_ptr<IComputeExecution> Execution;
};

} // namespace

std::unique_ptr<ICompute> CreateComputeHost(FEngineRuntime& Runtime, std::size_t Capacity)
{
	return std::make_unique<FComputeHost>(Runtime, Capacity);
}

} // namespace Maho
