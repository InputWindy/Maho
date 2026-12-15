/// @file Single-writer, step-gated preparation. See docs/ME05_BUDGET.md.
#pragma once

#include <Core/Task/TaskTrace.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace Maho::Simulation
{

enum class EPreparationSampleType : std::uint8_t
{
	Accepted, Missing, Truncated, Stale, Ambiguous, Invalid
};

/// One representative completed Core task per host frame per cost class.
/// Consume an existing snapshot. Snapshot allocation and capture policy stay in the host.
class FPreparationFeedback
{
public:
	FPreparationFeedback(std::uint32_t ProbeUnits, std::uint64_t LifetimeFrames,
		double SampleWeight, std::int64_t MaxTaskUs)
		: Probe(ProbeUnits), Lifetime(LifetimeFrames), Weight(SampleWeight), Maximum(MaxTaskUs)
	{
		if (!Probe || !Lifetime || !(Weight > 0 && Weight <= 1) || Maximum <= 0)
		{
			throw std::invalid_argument("Invalid preparation feedback policy");
		}
	}

	[[nodiscard]] double CostUs(std::uint64_t Frame) const noexcept
	{
		return Last && Frame >= Last && Frame - Last <= Lifetime ? Estimate : 0;
	}

	[[nodiscard]] double OverheadUs(std::uint64_t Frame) const noexcept
	{
		return CostUs(Frame) ? Overhead : 0;
	}

	/// BatchUs includes submission and join of this one serial task. Zero omits the envelope.
	[[nodiscard]] EPreparationSampleType Observe(const FTaskTraceCaptureStatus& Capture,
		std::span<const FTaskTraceSpanRecord> Records, std::uint64_t HostFrame,
		std::uint64_t TaskFrame, FTaskHandle Handle, std::uint32_t Units, std::int64_t BatchUs = 0) noexcept
	{
		using E = EPreparationSampleType;
		if (Capture.bTruncated) { return E::Truncated; }
		if (!Handle.IsValid() || !Units || !TaskFrame || TaskFrame > HostFrame) { return E::Invalid; }
		if (TaskFrame <= Last || HostFrame - TaskFrame > Lifetime) { return E::Stale; }
		const auto Id = (static_cast<std::uint64_t>(Handle.Generation) << 32) | Handle.Index;
		const FTaskTraceSpanRecord* Found{};
		for (const auto& Span : Records)
		{
			if (Span.Category != ETraceSpanCategoryType::Task || Span.Frame != TaskFrame || Span.Id != Id) { continue; }
			if (Found) { return E::Ambiguous; }
			Found = &Span;
		}
		if (!Found) { return E::Missing; }
		if (Found->DurationUs <= 0 || Found->DurationUs > Maximum || Found->StartUs < 0
			|| (BatchUs && (BatchUs < Found->DurationUs || BatchUs > Maximum))
			|| Found->StartUs > (std::numeric_limits<std::int64_t>::max)() - Found->DurationUs)
		{
			return E::Invalid;
		}
		const double Sample = static_cast<double>(Found->DurationUs) / Units;
		const auto Extra = BatchUs ? static_cast<double>(BatchUs - Found->DurationUs) : 0;
		if (CostUs(HostFrame))
		{
			Deviation = Deviation * (1 - Weight) + std::abs(Sample - Estimate) * Weight;
			Estimate = Estimate * (1 - Weight) + Sample * Weight;
			if (BatchUs) { Overhead = Overhead * (1 - Weight) + Extra * Weight; }
		}
		else
		{
			Estimate = Sample;
			Overhead = Extra;
			Deviation = 0;
		}
		Last = TaskFrame;
		return E::Accepted;
	}

	[[nodiscard]] std::uint32_t Suggest(std::uint64_t Frame, std::int64_t RemainingUs,
		std::uint32_t HardLimit, bool FirstBatch = true) const noexcept
	{
		if (RemainingUs <= 0 || !HardLimit) { return 0; }
		const double Cost = CostUs(Frame);
		if (!Cost) { return FirstBatch ? (std::min)(Probe, HardLimit) : 0; }
		// Reserve the observed non-task time and one mean absolute prediction error.
		const double Units = (static_cast<double>(RemainingUs) - Overhead) / (Cost + Deviation);
		if (Units < 1) { return FirstBatch ? 1u : 0u; }
		return Units >= HardLimit ? HardLimit : static_cast<std::uint32_t>(Units);
	}

private:
	std::uint32_t Probe;
	std::uint64_t Lifetime;
	double Weight;
	std::int64_t Maximum;
	double Estimate{}, Deviation{}, Overhead{};
	std::uint64_t Last{};
};

struct FPreparationBudget
{
	std::uint32_t FrameUnits{}, BatchUnits{};
	std::int64_t SoftLimitUs{}; // Zero selects pure integer budgeting, including when Feedback is supplied.
	std::uint64_t HostFrame{};
	const FPreparationFeedback* Feedback{};
};

struct FPreparationWork
{
	std::uint64_t Id{}, Revision{}, Step{};
	std::uint32_t Units{}, Urgency{};
	bool operator==(const FPreparationWork&) const noexcept = default;
};

struct FPreparationTicket : FPreparationWork
{
	[[nodiscard]] bool operator==(const FPreparationTicket& Other) const noexcept
	{
		return Owner == Other.Owner && Serial == Other.Serial
			&& static_cast<const FPreparationWork&>(*this) == static_cast<const FPreparationWork&>(Other);
	}

private:
	friend class FPreparationQueue;
	struct FDomain {};
	std::shared_ptr<const FDomain> Owner;
	std::uint64_t Serial{};
};

struct FPreparationProgress
{
	std::uint32_t Cursor{};
	std::uint64_t WaitBatches{};
	bool Stale{};
};

enum class EPreparationType : std::uint8_t
{
	Idle, Accepted, Invalid, Duplicate, Full, Exhausted, Frozen, Busy, WrongStep, Stale,
	Pending, Failed, Ready, Published
};

struct FPreparationReport
{
	EPreparationType Status{};
	std::uint32_t Batches{}, Units{}, MaxBatch{}, Promotions{};
	std::uint64_t MaxWaitBatches{}, RemainingUnits{};
	std::int64_t ElapsedUs{}, FirstBatchUs{};
	bool TimedOut{};
};

/// Only metadata lives here. The caller owns immutable inputs and private indexed
/// staging keyed by ticket. Nothing borrowed by a callback may escape that call.
class FPreparationQueue
{
	using E = EPreparationType;
	struct FGuard
	{
		bool& Busy;
		explicit FGuard(bool& In) : Busy(In) { Busy = true; }
		~FGuard() { Busy = false; }
	};

	// Service timestamps replace per-batch writes to all waiting jobs.
	struct FState
	{
		std::uint64_t Served{};
		std::uint32_t Cursor{};
		bool Stale{};
		std::size_t AgeIndex{}, PriorityIndex{};
	};

public:
	FPreparationQueue(std::uint32_t MaxJobs, std::uint32_t MaxWaitBatches)
		: Capacity(MaxJobs), Threshold(MaxWaitBatches)
	{
		Tickets.reserve(Capacity);
		Progress.reserve(Capacity);
		Age.reserve(Capacity);
		Priority.reserve(Capacity);
	}
	FPreparationQueue(const FPreparationQueue&) = delete;
	FPreparationQueue& operator=(const FPreparationQueue&) = delete;

	[[nodiscard]] std::uint64_t NextStep() const noexcept { return Tickets.empty() ? 0 : Tickets.front().Step; }
	[[nodiscard]] std::size_t Size() const noexcept { return Tickets.size(); }
	[[nodiscard]] std::optional<FPreparationProgress> Inspect(const FPreparationTicket& Ticket) const noexcept
	{
		const auto It = std::find(Tickets.begin(), Tickets.end(), Ticket);
		if (It == Tickets.end()) { return {}; }
		const auto& P = Progress[It - Tickets.begin()];
		return FPreparationProgress{ P.Cursor, P.Stale || P.Cursor == It->Units ? 0 : Batch - P.Served, P.Stale };
	}

	[[nodiscard]] E Enqueue(FPreparationWork Work, FPreparationTicket& Out)
	{
		if (Busy) { return E::Busy; }
		if (!Work.Id || !Work.Revision || !Work.Step || !Work.Units) { return E::Invalid; }
		if (Work.Step <= Frozen) { return E::Frozen; }
		if (Work.Step <= Published) { return E::WrongStep; }
		if (Serial == (std::numeric_limits<std::uint64_t>::max)()) { return E::Exhausted; }
		for (const auto& T : Tickets) { if (T.Id == Work.Id) { return E::Duplicate; } }
		if (Tickets.size() == Capacity) { return E::Full; }
		const auto It = std::lower_bound(Tickets.begin(), Tickets.end(), Work, [](const auto& A, const auto& B)
		{
			return std::tie(A.Step, A.Id) < std::tie(B.Step, B.Id);
		});
		FPreparationTicket Ticket;
		static_cast<FPreparationWork&>(Ticket) = Work;
		Ticket.Owner = Domain;
		Ticket.Serial = ++Serial;
		Progress.insert(Progress.begin() + (It - Tickets.begin()), FState{ Batch });
		Tickets.insert(It, Ticket);
		Dirty = true;
		RemainingUnits += Work.Units;
		Out = Ticket;
		return E::Accepted;
	}

	[[nodiscard]] bool Cancel(const FPreparationTicket& Ticket)
	{
		if (Busy || Ticket.Step == Frozen) { return false; }
		const auto It = std::find(Tickets.begin(), Tickets.end(), Ticket);
		if (It == Tickets.end()) { return false; }
		const auto& P = Progress[It - Tickets.begin()];
		RemainingUnits -= It->Units - P.Cursor;
		if (P.Stale) { --StaleJobs; }
		Dirty = true;
		Progress.erase(Progress.begin() + (It - Tickets.begin()));
		Tickets.erase(It);
		return true;
	}

	/// Withdraw the membership seal before revising or cancelling a cohort.
	/// Only legal before the application accepts any write for this step.
	[[nodiscard]] bool Reopen(std::uint64_t Step) noexcept
	{
		if (Busy || !Frozen || Frozen != Step) { return false; }
		Frozen = 0;
		return true;
	}

	/// Current(Ticket) must identify the same immutable input throughout a call.
	/// Prepare(Ticket, Begin, Count) must overwrite its private slice, join any
	/// dispatched work and report success for the whole slice or none of it.
	template<class FCurrent, class FPrepare>
	[[nodiscard]] FPreparationReport Pump(FPreparationBudget Budget, FCurrent&& Current, FPrepare&& Prepare)
	{
		if (Busy) { return { E::Busy }; }
		if (!Budget.BatchUnits || Budget.SoftLimitUs < 0
			|| (Budget.SoftLimitUs && Budget.Feedback && !Budget.HostFrame)) { return { E::Invalid }; }
		FGuard Guard(Busy);
		FPreparationReport Report;
		const auto Start = FTaskTrace::NowMicros();
		if (Dirty && Budget.FrameUnits) { Rebuild(); }
		while (Report.Units < Budget.FrameUnits)
		{
			if (Age.empty() || !Runnable(Age.front())) { break; }
			const auto Oldest = Batch - Progress[Age.front()].Served;
			const bool Promote = Oldest >= Threshold;
			const auto Index = Promote ? Age.front() : Priority.front();
			const auto& Ticket = Tickets[Index];
			auto& State = Progress[Index];
			auto Count = (std::min)({ Budget.FrameUnits - Report.Units, Budget.BatchUnits, Ticket.Units - State.Cursor });
			if (Budget.SoftLimitUs)
			{
				// Always allow one probe, even if bookkeeping alone consumed the allowance.
				const auto Remaining = Budget.SoftLimitUs - (FTaskTrace::NowMicros() - Start);
				if (Remaining <= 0 && Report.Batches) { break; }
				if (Remaining <= 0) { Count = 1; }
				else if (Budget.Feedback)
				{
					Count = Budget.Feedback->Suggest(Budget.HostFrame, Remaining, Count, !Report.Batches);
					if (!Count) { break; }
				}
			}
			if (!Current(Ticket))
			{
				Invalidate(Index);
				Report.Status = E::Stale;
				break;
			}
			++Report.Batches;
			Report.MaxBatch = (std::max)(Report.MaxBatch, Count);
			if (Promote) { ++Report.Promotions; }
			if (Batch == (std::numeric_limits<std::uint64_t>::max)()) { Rebase(); }
			State.Served = ++Batch;
			Sink(Age, State.AgeIndex, &FState::AgeIndex);
			Report.MaxWaitBatches = (std::max)({ Report.MaxWaitBatches, Oldest, Batch - Progress[Age.front()].Served });
			const bool Success = Prepare(Ticket, std::as_const(State.Cursor), std::as_const(Count));
			if (!Current(Ticket))
			{
				Invalidate(Index);
				Report.Status = E::Stale;
				break;
			}
			if (!Success) { Report.Status = E::Failed; break; }
			State.Cursor += Count;
			Report.Units += Count;
			RemainingUnits -= Count;
			if (State.Cursor == Ticket.Units) { Retire(Index); }
			if (Budget.SoftLimitUs && Report.Batches == 1) { Report.FirstBatchUs = FTaskTrace::NowMicros() - Start; }
		}
		Report.RemainingUnits = RemainingUnits;
		if (StaleJobs && Report.Status == E::Idle) { Report.Status = E::Stale; }
		if (Report.Status == E::Idle && !Tickets.empty())
		{
			Report.Status = Report.RemainingUnits ? E::Pending : E::Ready;
		}
		Report.ElapsedUs = FTaskTrace::NowMicros() - Start;
		Report.TimedOut = Budget.SoftLimitUs && Report.ElapsedUs >= Budget.SoftLimitUs;
		return Report;
	}

	/// The first matching Check or Publish freezes this step, even when pending.
	template<class FCurrent>
	[[nodiscard]] E Check(std::uint64_t Step, FCurrent&& Current)
	{
		if (Busy) { return E::Busy; }
		FGuard Guard(Busy);
		std::size_t Count{};
		return Validate(Step, Current, Count);
	}

	/// Apply receives one complete step, ordered by logical ID. False must
	/// leave the publication unchanged. A writing failure needs owner repair.
	template<class FCurrent, class FApply>
	[[nodiscard]] E Publish(std::uint64_t Step, FCurrent&& Current, FApply&& Apply)
	{
		if (Busy) { return E::Busy; }
		FGuard Guard(Busy);
		std::size_t Count{};
		const auto State = Validate(Step, Current, Count);
		if (State != E::Ready) { return State; }
		if (!Apply(std::span<const FPreparationTicket>(Tickets.data(), Count))) { return E::Failed; }
		Published = Step;
		Dirty = true;
		Frozen = 0;
		Tickets.erase(Tickets.begin(), Tickets.begin() + Count);
		Progress.erase(Progress.begin(), Progress.begin() + Count);
		return E::Published;
	}

	/// Fixed-step owners also seal empty steps. Hold the same borrow across
	/// Apply and retain the seal on a failed publication, including repair.
	template<class FCurrent, class FApply>
	[[nodiscard]] E PublishStep(std::uint64_t Step, FCurrent&& Current, FApply&& Apply)
	{
		if (Busy) { return E::Busy; }
		if (!Step || Step <= Published || (NextStep() && NextStep() < Step)) { return E::WrongStep; }
		if (Frozen && Frozen != Step) { return E::Frozen; }
		if (NextStep() == Step) { return Publish(Step, Current, Apply); }
		FGuard Guard(Busy);
		Frozen = Step;
		if (!Apply(std::span<const FPreparationTicket>{})) { return E::Failed; }
		Published = Step;
		Frozen = 0;
		return E::Published;
	}

private:
	using FIndex = std::size_t FState::*;

	[[nodiscard]] bool Runnable(std::size_t I) const noexcept
	{
		return !Progress[I].Stale && Progress[I].Cursor < Tickets[I].Units;
	}

	[[nodiscard]] bool Earlier(std::size_t I, std::size_t J, FIndex Key) const noexcept
	{
		if (!Runnable(I)) { return false; }
		if (!Runnable(J)) { return true; }
		if (Key == &FState::AgeIndex)
		{
			if (Progress[I].Served != Progress[J].Served) { return Progress[I].Served < Progress[J].Served; }
		}
		else if (Tickets[I].Urgency != Tickets[J].Urgency) { return Tickets[I].Urgency > Tickets[J].Urgency; }
		return I < J; // Dense order is (step, id).
	}

	// Service and completion only decrease priority. Repair each affected
	// path in place, keeping the inverse positions valid during every swap.
	void Sink(std::vector<std::size_t>& Heap, std::size_t Pos, FIndex Key) noexcept
	{
		while (Pos < Heap.size() / 2)
		{
			auto Child = Pos * 2 + 1;
			if (Child + 1 < Heap.size() && Earlier(Heap[Child + 1], Heap[Child], Key)) { ++Child; }
			if (!Earlier(Heap[Child], Heap[Pos], Key)) { break; }
			std::swap(Heap[Pos], Heap[Child]);
			Progress[Heap[Pos]].*Key = Pos;
			Progress[Heap[Child]].*Key = Child;
			Pos = Child;
		}
	}

	void Rebuild()
	{
		Age.clear();
		Priority.clear();
		for (std::size_t I = 0; I < Tickets.size(); ++I)
		{
			if (!Runnable(I)) { continue; }
			Progress[I].AgeIndex = Progress[I].PriorityIndex = Age.size();
			Age.push_back(I);
			Priority.push_back(I);
		}
		for (auto N = Age.size() / 2; N; --N)
		{
			Sink(Age, N - 1, &FState::AgeIndex);
			Sink(Priority, N - 1, &FState::PriorityIndex);
		}
		Dirty = false;
	}

	void Retire(std::size_t I) noexcept
	{
		Sink(Age, Progress[I].AgeIndex, &FState::AgeIndex);
		Sink(Priority, Progress[I].PriorityIndex, &FState::PriorityIndex);
	}

	void Invalidate(std::size_t I) noexcept
	{
		auto& State = Progress[I];
		if (State.Stale) { return; }
		State.Stale = true;
		++StaleJobs;
		if (!Dirty && State.Cursor < Tickets[I].Units) { Retire(I); }
	}

	void Rebase() noexcept
	{
		// Age is bounded by Threshold + Capacity, well below 64-bit range.
		const auto Base = Progress[Age.front()].Served;
		for (std::size_t I = 0; I < Tickets.size(); ++I)
		{
			if (Runnable(I)) { Progress[I].Served -= Base; }
		}
		Batch -= Base;
	}

	template<class FCurrent>
	[[nodiscard]] E Validate(std::uint64_t Step, FCurrent& Current, std::size_t& Count)
	{
		if (Tickets.empty()) { return E::Idle; }
		if (Step != NextStep()) { return E::WrongStep; }
		if (Frozen && Frozen != Step) { return E::Frozen; }
		Frozen = Step;
		auto Result = E::Ready;
		while (Count < Tickets.size() && Tickets[Count].Step == Step)
		{
			const auto& Ticket = std::as_const(Tickets[Count]);
			auto& P = Progress[Count++];
			if (P.Stale || !Current(Ticket)) { Invalidate(Count - 1); return E::Stale; }
			if (P.Cursor != Ticket.Units) { Result = E::Pending; }
		}
		return Result;
	}

	const std::uint32_t Capacity, Threshold;
	const std::shared_ptr<const FPreparationTicket::FDomain> Domain = std::make_shared<FPreparationTicket::FDomain>();
	std::vector<FPreparationTicket> Tickets;
	std::vector<FState> Progress;
	std::vector<std::size_t> Age, Priority;
	std::uint64_t Batch{}, RemainingUnits{};
	std::uint32_t StaleJobs{};
	bool Dirty{};
	std::uint64_t Serial{}, Published{}, Frozen{};
	bool Busy{};
};

} // namespace Maho::Simulation
