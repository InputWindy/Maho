#pragma once

#include <Runtime/ComputeGraph.h>

#include <functional>

namespace Maho
{

class FComputeRun;

// The driver owns the run at a stable address. Only the driver can retire
// a ticket, and a run cannot finish while any accepted action is outstanding.
struct FGraphActionOwner
{
	std::reference_wrapper<FComputeRun> Run;
	std::size_t Index;

	void Retire(FComputeResult Done) const noexcept;
};

// Only graph continuations use this lane. The enclosing host holds the same guard while
// invoking predicates, factories, backend methods and callbacks. Public re-entry stays closed.
class FComputeDriver : public ICompute
{
public:
	struct FDriveGuard
	{
		bool& Flag;
		explicit FDriveGuard(bool& InFlag) : Flag(InFlag) { Flag = true; }
		~FDriveGuard() { Flag = false; }
	};

	bool bDriving = false;
	virtual bool OnDriver() const noexcept = 0;
	virtual bool Full() const noexcept = 0;
	virtual bool HasFrame() const noexcept = 0;
	virtual EComputeAdmission Gate() const noexcept = 0;
	virtual bool Alive(std::uint64_t Generation) const noexcept = 0;
	virtual FComputeSubmission Launch(std::uint64_t Generation, FGraphWork& Work, FGraphActionOwner Owner) = 0;
	virtual bool Revoke(FComputeTicket Ticket) noexcept = 0;
};

class IComputeExecution : public IComputeGraphs
{
public:
	// Progress only after the physical slot retirement sweep (never in a backend callback).
	virtual std::size_t Advance(bool bDraining) = 0;
};

[[nodiscard]] std::unique_ptr<IComputeExecution> CreateComputeExecution(
	FComputeDriver& Host, std::size_t Capacity, std::uint64_t Generation);

} // namespace Maho
