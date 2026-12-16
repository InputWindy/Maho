/// @file
/// @brief Driver-thread compute admission and retirement. See docs/RUNTIME_COMPUTE.md.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/TaskBuilder.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace Maho
{

struct FComputeTicket
{
	std::uint64_t Generation = 0;
	std::uint64_t Sequence   = 0;

	[[nodiscard]] bool IsValid() const noexcept { return Generation != 0 && Sequence != 0; }
	bool operator==(const FComputeTicket&) const noexcept = default;
};

enum class EComputeAdmission : std::uint8_t
{
	Invalid, Accepted, Busy, Unsupported, Unavailable, Closed
};

enum class EComputeStatus : std::uint8_t
{
	Pending, Succeeded, Failed, Cancelled, DeviceLost
};

struct FComputeSubmission
{
	EComputeAdmission Admission = EComputeAdmission::Invalid;
	FComputeTicket    Ticket{};
	FTaskHandle       Task{}; // Only CPU submissions have a task in the host graph.
};

struct FComputeResult
{
	FComputeTicket Ticket{};
	EComputeStatus Status = EComputeStatus::Pending;
};

/// @brief Owning envelope. Each backend defines its accepted types, residency and visibility contract.
/// Types must be shared definitions with external linkage. Hold leases on all referenced storage,
/// including a private result version. No borrowed frame data or writes to live graph resources.
class FComputeOperation
{
public:
	template <typename T>
	[[nodiscard]] static FComputeOperation Make(T Value)
	{
		FComputeOperation Op;
		Op.Data = std::make_shared<const T>(std::move(Value));
		Op.Type = TypeToken<T>();
		return Op;
	}

	template <typename T>
	[[nodiscard]] const T* Get() const noexcept
	{
		return Type == TypeToken<T>() ? static_cast<const T*>(Data.get()) : nullptr;
	}

	explicit operator bool() const noexcept { return Data != nullptr; }

	/// Identity of the owned payload while alive. Copy one envelope to share a resource.
	/// Wrapping the same mutable storage twice defeats ownership and is not supported.
	[[nodiscard]] const void* StorageIdentity() const noexcept { return Data.get(); }

private:
	std::shared_ptr<const void> Data;
	const void* Type = nullptr;
};

class IComputeBackend
{
public:
	virtual ~IComputeBackend() = default;

	/// Rejection guarantees no execution and no retained references. On acceptance the operation
	/// remains alive through delivery. Never wait for a device slot or for a future frame.
	virtual EComputeAdmission TrySubmit(FComputeTicket Ticket, const FComputeOperation& Operation) noexcept = 0;

	/// Nonblocking. Return {} until ALL accesses (including asynchronous callbacks) have ceased.
	/// A terminal result must echo Ticket. Success also proves the operation's promised visibility.
	/// Failure and device loss require retirement too. Poll must progress even without new frames.
	virtual FComputeResult Poll(FComputeTicket Ticket, bool bCancelRequested) noexcept = 0;
};

using FComputeCompletion = TUniqueFunction<void(FComputeResult)>;
using FComputeCpuSetup = TUniqueFunction<FTaskCallable(FTaskBuilder&)>;

class IComputeGraphs;
class FComputeRegistration;

/// @brief All calls are serialized on the runtime driver. Backend calls, setup, completion and
/// capture destruction must not recursively drive this service or unload modules. A completion
/// may submit ordinary tasks with access declarations to publish the matching private version
/// only in an open frame. Backend work can also complete before the first Advance, when AddTask
/// is unavailable and the completion must retain or dispose of the result directly.
class ICompute
{
public:
	virtual ~ICompute() = default;
	[[nodiscard]] virtual std::uint64_t FindBackend(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual std::size_t InFlight() const noexcept = 0;

	/// Each accepted request delivers once on the driver. A rejected request delivers nothing.
	/// CPU setup runs inside AddTask after Advance, with exactly its access and dependency rules.
	[[nodiscard]] virtual FComputeSubmission SubmitCpu(FComputeCpuSetup Setup, FComputeCompletion Completion) = 0;
	[[nodiscard]] virtual FComputeSubmission Submit(std::uint64_t Generation, FComputeOperation Operation,
		FComputeCompletion Completion) = 0;

	/// Revokes successful delivery, never undoes side effects or masks failure.
	virtual bool Cancel(FComputeTicket Ticket) noexcept = 0;
	virtual std::size_t Pump() = 0;
	virtual void Drain() = 0;         // includes CPU publication tasks
	virtual void CloseAndDrain() = 0; // irreversible for this runtime session

private:
	friend class FComputeRegistration;
	virtual std::uint64_t Register(std::string_view Name, IComputeBackend& Backend) = 0;
	virtual void Unregister(std::uint64_t Generation) = 0;

public:
	/// Include Runtime/ComputeGraph.h for the batch graph interface. Graphs and physical
	/// submissions each have ComputeCapacity entries. Pump and Drain progress both layers.
	[[nodiscard]] virtual IComputeGraphs& Graphs() noexcept = 0;
};

/// @brief Bind after constructing the backend. Reset before releasing backend resources.
/// Destruction also rolls back registration when module startup fails without Shutdown.
class FComputeRegistration
{
public:
	FComputeRegistration() = default;
	FComputeRegistration(const FComputeRegistration&) = delete;
	FComputeRegistration& operator=(const FComputeRegistration&) = delete;
	~FComputeRegistration() { Reset(); }

	[[nodiscard]] bool Bind(ICompute& Host, std::string_view Name, IComputeBackend& Backend)
	{
		if (Generation != 0)
		{
			return false;
		}
		Generation = Host.Register(Name, Backend);
		return Generation != 0;
	}

	void Reset()
	{
		if (Generation != 0)
		{
			if (ICompute* Host = GetService<ICompute>())
			{
				Host->Unregister(Generation);
			}
			Generation = 0;
		}
	}

private:
	std::uint64_t Generation = 0;
};

} // namespace Maho
