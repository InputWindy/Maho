/// @file
/// @brief Immutable batch graph, implementation catalogue and executable plan.
#pragma once

#include <Runtime/ICompute.h>

#include <functional>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace Maho
{

inline constexpr std::size_t KGraphNone = (std::numeric_limits<std::size_t>::max)();
inline constexpr std::uint64_t KGraphUnlimited = (std::numeric_limits<std::uint64_t>::max)();

// Identity includes the complete range. All fields except First and Count must be nonzero.
struct FGraphValue
{
	std::uint64_t Object = 0, Generation = 0, Version = 0, Type = 0, Domain = 0, First = 0, Count = 0;
	bool operator==(const FGraphValue&) const = default;
};

struct FGraphFormat
{
	std::uint64_t Layout = 0, Stride = 0; // nonzero, physical bytes = Count * Stride
	std::string Backend;                // empty + generation zero denotes host memory
	std::uint64_t Generation = 0;
	bool operator==(const FGraphFormat&) const = default;
};

struct FGraphPort
{
	std::uint64_t Type = 0;
	FGraphFormat Format;
	bool operator==(const FGraphPort&) const = default;
};

struct FGraphTarget
{
	std::size_t Value = KGraphNone; // index into Request.Values
	FGraphFormat Format;
	bool operator==(const FGraphTarget&) const = default;
};

struct FGraphReplica
{
	FGraphTarget Target;
	FComputeOperation Storage; // immutable owning payload, including for an empty domain
	std::uint64_t Capacity = 0; // bytes
};

struct FGraphTask
{
	std::uint64_t Operation = 0, Contract = 0;
	std::vector<std::size_t> Inputs, Outputs; // ordered logical references
	std::vector<std::byte> Parameters;
	std::string RequiredBackend; // empty = automatic, "CPU" = host task, otherwise device name
	bool bReusable = false; // explicit proof of pure interchangeable results over the declared inputs
	bool operator==(const FGraphTask&) const = default;
};

enum class EGraphExecution : std::uint8_t { Cpu, Device, Transfer };

// Borrowed only for Supports and Prepare. Transfers have one input and one output with identical
// logical identity, and no parameters. Inputs contain immutable physical replicas during Prepare.
struct FGraphInvocation
{
	std::span<const FGraphValue> Inputs, Outputs;
	std::span<const std::byte> Parameters;
};

struct FGraphWork
{
	std::vector<FGraphReplica> Outputs; // fresh private storage in declared port order
	FComputeCpuSetup Cpu;
	FComputeOperation Device;
	// A Transfer prepares its outputs synchronously on the driver (e.g. a mapped copy).
};

struct FGraphImplementation
{
	// Operation == Contract == 0 denotes an explicit lossless conversion.
	std::uint64_t Operation = 0, Contract = 0, Revision = 0;
	std::vector<FGraphPort> Inputs, Outputs;
	EGraphExecution Execution = EGraphExecution::Cpu;
	std::string Backend; // device execution only
	std::uint64_t Generation = 0;
	std::uint64_t Cost = 0, ScratchBytes = 0;
	// Pure predicates. If absent, all shapes matching the port types are legal.
	std::function<bool(const FGraphInvocation&)> Supports;
	// Called on the driver. Input views expire on return. Never retain borrowed spans.
	std::function<FGraphWork(const FGraphInvocation&, std::span<const FGraphReplica>,
		std::span<const FGraphTarget>)> Prepare;
};

struct FGraphRequest
{
	std::vector<FGraphValue> Values;
	std::vector<FGraphReplica> Sources;
	std::vector<FGraphTask> Tasks;
	std::vector<FGraphTarget> Targets;
	std::vector<FGraphImplementation> Implementations;
	std::uint64_t MaxCost = KGraphUnlimited, MaxBytes = KGraphUnlimited;
	std::uint64_t SearchBudget = 65536; // maximum candidate extensions, not elapsed time
};

struct FGraphAction
{
	std::size_t Task = KGraphNone; // KGraphNone for conversion
	std::size_t Implementation = KGraphNone;
	std::vector<std::size_t> Inputs, Outputs; // physical slot indices into Plan.Slots
	std::vector<std::size_t> Dependencies;   // predecessor action indices
};

enum class EGraphError : std::uint8_t
{
	None, Invalid, Cycle, MissingInput, Unsupported, Stale, Budget, Overflow, SearchLimit
};

struct FGraphPlan
{
	EGraphError Error = EGraphError::Invalid;
	std::vector<FGraphTarget> Slots; // first Request.Sources.size() slots correspond to sources
	std::vector<FGraphAction> Actions; // topological, conversions included
	std::vector<std::size_t> Targets; // slot indices in Request.Targets order
	std::uint64_t Cost = 0, Bytes = 0, Explored = 0; // Bytes includes private outputs and scratch
	bool Exhaustive = false;
};

struct FGraphSubmission
{
	EComputeAdmission Admission = EComputeAdmission::Invalid;
	FComputeTicket Ticket{};
	EGraphError Error = EGraphError::None;
};

struct FGraphResult
{
	FComputeTicket Ticket{};
	EComputeStatus Status = EComputeStatus::Pending;
	FGraphPlan Plan;
	std::vector<FGraphReplica> Outputs; // all targets on success, empty on failure
	std::uint64_t CpuTasks = 0, DeviceTasks = 0, Transfers = 0, TransferBytes = 0;
};

using FGraphCompletion = TUniqueFunction<void(FGraphResult)>;

class IComputeGraphs
{
public:
	virtual ~IComputeGraphs() = default;
	[[nodiscard]] virtual FGraphPlan Plan(const FGraphRequest& Request) const = 0;
	[[nodiscard]] virtual FGraphSubmission Submit(FGraphRequest Request, FGraphCompletion Completion) = 0;
	virtual bool Cancel(FComputeTicket Ticket) = 0;
	[[nodiscard]] virtual std::size_t InFlight() const noexcept = 0;
};

} // namespace Maho
