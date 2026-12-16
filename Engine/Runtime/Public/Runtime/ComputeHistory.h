/// @file
/// @brief Driver-thread ordered publication of complete host snapshots with independent readers.
#pragma once

#include <Runtime/ComputeGraph.h>

#include <algorithm>
#include <memory>
#include <utility>

namespace Maho
{

enum class EGraphDelivery : std::uint8_t { Every, Latest };

struct FGraphHistoryLimits
{
	std::size_t Publications;
	std::size_t Readers;
	std::uint64_t Rows;  // sum of target counts across retained publications
	std::uint64_t Bytes; // sum of target payload bytes, including repeated targets
	bool bIncremental = false;
};

struct FGraphPublishedValue
{
	FGraphValue Value;
	FGraphFormat Format;
	FComputeOperation Storage;
};

struct FGraphSnapshot
{
	std::uint64_t Version = 0;
	std::uint64_t Ordinal = 0; // dense successful publication order, independent of Version
	std::uint64_t Rows = 0, Bytes = 0;
	std::vector<FGraphPublishedValue> Values;
};

struct FGraphDelivery
{
	std::shared_ptr<const FGraphSnapshot> Snapshot;
	std::uint64_t Skipped = 0;
};

struct FGraphPublication
{
	std::uint64_t Version = 0;
	EComputeStatus Status = EComputeStatus::Pending;
	FComputeTicket Ticket{};
	std::size_t ReusedTasks = 0;
	std::uint64_t CpuTasks = 0, DeviceTasks = 0, Transfers = 0, TransferBytes = 0;
};

namespace ComputeHistoryInternal
{
// No storage, closures or implementation leases. Compare proof structure, never a digest.
// A descriptor change can conservatively miss a reuse opportunity. Versioned values are
// immutable and a kernel revision must change if its interpretation changes.
struct FStep
{
	FGraphTask Task;
	std::uint64_t Revision = 0;
	EGraphExecution Execution{};
	std::vector<std::size_t> Inputs, Outputs;
	bool operator==(const FStep&) const = default;
};

struct FSlot
{
	FGraphTarget Target;
	FGraphValue Value;
	std::size_t Producer = KGraphNone;
	bool operator==(const FSlot&) const = default;
};

struct FProof
{
	std::vector<FSlot> Slots;
	std::vector<FStep> Steps;
	std::vector<std::size_t> Targets;

	static FProof Capture(const FGraphRequest& R, const FGraphPlan& Plan)
	{
		FProof Proof;
		Proof.Targets = Plan.Targets;
		for (const auto& Target : Plan.Slots) { Proof.Slots.push_back({ Target, R.Values[Target.Value] }); }
		for (const auto& Action : Plan.Actions)
		{
			const auto& Impl = R.Implementations[Action.Implementation];
			for (auto I : Action.Outputs) { Proof.Slots[I].Producer = Proof.Steps.size(); }
			Proof.Steps.push_back({ Action.Task == KGraphNone ? FGraphTask{} : R.Tasks[Action.Task],
				Impl.Revision, Impl.Execution, Action.Inputs, Action.Outputs });
		}
		return Proof;
	}

	// A conversion is lossless. A logical task needs explicit permission and proof for all
	// its inputs, including relation tables and any history affecting future interpretation.
	std::vector<bool> Compare(const FProof& Previous) const
	{
		std::vector<bool> Same(Slots.size());
		for (std::size_t I = 0; I < Slots.size(); ++I)
		{
			Same[I] = I < Previous.Slots.size() && Slots[I] == Previous.Slots[I];
		}
		for (std::size_t I = 0; I < Steps.size(); ++I)
		{
			const auto& Step = Steps[I];
			const auto Valid = [&](auto Slot) { return Same[Slot]; };
			if ((Step.Task.Operation && !Step.Task.bReusable) || I >= Previous.Steps.size()
				|| !(Step == Previous.Steps[I]) || !std::all_of(Step.Inputs.begin(), Step.Inputs.end(), Valid)
				|| !std::all_of(Step.Outputs.begin(), Step.Outputs.end(), Valid))
			{
				for (auto Slot : Step.Outputs) { Same[Slot] = false; }
			}
		}
		return Same;
	}

	std::size_t Substitute(FGraphRequest& R, const FProof& Previous, const FGraphSnapshot& Snapshot) const
	{
		const auto Same = Compare(Previous);
		std::vector<std::size_t> Cached(R.Values.size(), KGraphNone);
		for (std::size_t I = 0; I < Targets.size() && I < Previous.Targets.size(); ++I)
		{
			const auto Slot = Targets[I];
			if (Slot == Previous.Targets[I] && Same[Slot])
			{
				Cached[Slots[Slot].Target.Value] = I;
			}
		}

		// Cut whole producers only. A joint output must never mix two executions.
		const auto Before = R.Tasks.size();
		std::erase_if(R.Tasks, [&](const FGraphTask& Task)
		{
			if (!Task.bReusable || !std::all_of(Task.Outputs.begin(), Task.Outputs.end(),
				[&](auto V) { return Cached[V] != KGraphNone; })) { return false; }
			for (auto V : Task.Outputs)
			{
				const auto& Item = Snapshot.Values[Cached[V]];
				R.Sources.push_back({ { V, Item.Format }, Item.Storage, Item.Value.Count * Item.Format.Stride });
			}
			return true;
		});
		return Before - R.Tasks.size();
	}
};

// A retained target may introduce a cheaper route to another task. Keep the cold proof
// only if every action executed after substitution is an exact subplan of the cold plan.
// Physical slot numbers may change. Each (logical reference, format) has a unique writer.
inline bool IsSubplan(const FGraphPlan& Cold, const FGraphPlan& Reduced, std::size_t ValueCount)
{
	std::vector<std::vector<std::size_t>> Writers(ValueCount);
	for (std::size_t I = 0; I < Cold.Actions.size(); ++I)
	{
		Writers[Cold.Slots[Cold.Actions[I].Outputs.front()].Value].push_back(I);
	}
	const auto Match = [&](const auto& Original, const auto& Current)
	{
		return Original.size() == Current.size() && std::equal(Original.begin(), Original.end(), Current.begin(),
			[&](auto L, auto R) { return Cold.Slots[L] == Reduced.Slots[R]; });
	};
	for (const auto& Action : Reduced.Actions)
	{
		const auto& Before = Writers[Reduced.Slots[Action.Outputs.front()].Value];
		if (std::none_of(Before.begin(), Before.end(), [&](auto I)
		{
			const auto& A = Cold.Actions[I];
			return A.Implementation == Action.Implementation && Match(A.Inputs, Action.Inputs)
				&& Match(A.Outputs, Action.Outputs);
		})) { return false; }
	}
	return true;
}

// A cold Plan can include CPU tasks before the first frame, whereas actual submission may
// then select a different device. Discard evidence whenever execution changed the bindings.
inline bool SameBindings(const FGraphPlan& A, const FGraphPlan& B)
{
	return A.Slots == B.Slots && A.Targets == B.Targets && A.Actions.size() == B.Actions.size()
		&& std::equal(A.Actions.begin(), A.Actions.end(), B.Actions.begin(), [](const auto& L, const auto& R)
		{
			return L.Task == R.Task && L.Implementation == R.Implementation
				&& L.Inputs == R.Inputs && L.Outputs == R.Outputs;
		});
}

struct FSubscriber
{
	EGraphDelivery Delivery;
	std::uint64_t Confirmed;
	std::uint64_t Offered = 0;
	std::uint64_t OfferedVersion = 0;
};

struct FState
{
	explicit FState(FGraphHistoryLimits InLimits) : Limits(InLimits)
	{
		History.reserve(Limits.Publications);
		Readers.reserve(Limits.Readers);
	}

	FGraphHistoryLimits Limits;
	std::vector<std::shared_ptr<const FGraphSnapshot>> History;
	std::vector<std::shared_ptr<FSubscriber>> Readers;
	FGraphPublication Last;
	FProof Proof;
	bool bPending = false;

	// Reserve the suffix that will survive the commit. During execution the previous
	// snapshot remains visible, while the new private result is charged to graph MaxBytes.
	EComputeAdmission Reserve(const FGraphSnapshot& Next, std::size_t& Evict) const
	{
		if (!Limits.Publications || Next.Rows > Limits.Rows || Next.Bytes > Limits.Bytes)
		{
			return EComputeAdmission::Invalid;
		}
		auto Rows = Limits.Rows - Next.Rows;
		auto Bytes = Limits.Bytes - Next.Bytes;
		Evict = History.size();
		while (Evict && History.size() - Evict + 1 < Limits.Publications)
		{
			const auto& Old = *History[Evict - 1];
			if (Old.Bytes > Bytes || Old.Rows > Rows) { break; }
			Bytes -= Old.Bytes;
			Rows -= Old.Rows;
			--Evict;
		}
		for (const auto& Reader : Readers)
		{
			if (Evict && Reader->Delivery == EGraphDelivery::Every
				&& Reader->Confirmed < History[Evict - 1]->Ordinal) { return EComputeAdmission::Busy; }
		}
		return EComputeAdmission::Accepted;
	}
};
} // namespace ComputeHistoryInternal

class FGraphSubscription
{
	friend class FGraphStream;
	std::weak_ptr<ComputeHistoryInternal::FSubscriber> Reader;
};

// All calls and destruction on the same driver as ICompute. Subscribers start immediately
// after the last successful commit. Only explicitly retained external snapshots outlive
// eviction. Release external plugin-owned payloads before module shutdown.
class FGraphStream
{
	using FState = ComputeHistoryInternal::FState;
	using FSubscriber = ComputeHistoryInternal::FSubscriber;
	using FProof = ComputeHistoryInternal::FProof;
public:
	explicit FGraphStream(FGraphHistoryLimits Limits) : State(std::make_shared<FState>(Limits)) {}
	FGraphStream(const FGraphStream&) = delete;
	FGraphStream& operator=(const FGraphStream&) = delete;

	[[nodiscard]] bool Subscribe(EGraphDelivery Delivery, FGraphSubscription& Out)
	{
		if (State->Readers.size() == State->Limits.Readers || !Out.Reader.expired()
			|| (Delivery != EGraphDelivery::Every && Delivery != EGraphDelivery::Latest)) { return false; }
		auto Reader = std::make_shared<FSubscriber>(FSubscriber{ Delivery, Ordinal() });
		State->Readers.push_back(Reader);
		Out.Reader = Reader;
		return true;
	}

	bool Unsubscribe(const FGraphSubscription& Sub)
	{
		return std::erase(State->Readers, Sub.Reader.lock()) != 0;
	}

	[[nodiscard]] FGraphDelivery Read(const FGraphSubscription& Sub)
	{
		const auto Reader = Resolve(Sub);
		if (!Reader || Reader->Confirmed == Ordinal()) { return {}; }
		const auto Behind = Ordinal() - Reader->Confirmed;
		const auto Distance = Reader->Delivery == EGraphDelivery::Every ? Behind : 1;
		const auto& Item = State->History[State->History.size() - static_cast<std::size_t>(Distance)];
		Reader->Offered = Item->Ordinal;
		Reader->OfferedVersion = Item->Version;
		return { Item, Item->Ordinal - Reader->Confirmed - 1 };
	}

	bool Confirm(const FGraphSubscription& Sub, std::uint64_t Version)
	{
		const auto Reader = Resolve(Sub);
		if (!Reader || !Version || Reader->OfferedVersion != Version) { return false; }
		Reader->Confirmed = Reader->Offered;
		Reader->OfferedVersion = 0;
		return true;
	}

	[[nodiscard]] const FGraphPublication& Last() const noexcept { return State->Last; }
	[[nodiscard]] bool Pending() const noexcept { return State->bPending; }
	[[nodiscard]] std::size_t Retained() const noexcept { return State->History.size(); }

	// Explicit eviction: retain the publication itself for readers and drop its reuse proof.
	bool ForgetProof()
	{
		if (Pending()) { return false; }
		State->Proof = {};
		return true;
	}

	[[nodiscard]] FGraphSubmission Submit(IComputeGraphs& Graphs, std::uint64_t Version, FGraphRequest Request)
	{
		if (Pending()) { return { EComputeAdmission::Busy }; }
		if (!Version || Ordinal() == KGraphUnlimited || (!State->History.empty()
			&& Version <= State->History.back()->Version)) { return Invalid(EGraphError::Invalid); }
		try
		{
			const auto Original = Graphs.Plan(Request);
			if (Original.Error != EGraphError::None) { return Invalid(Original.Error); }
			auto Next = std::make_shared<FGraphSnapshot>();
			Next->Version = Version;
			Next->Ordinal = Ordinal() + 1;
			Next->Values.reserve(Request.Targets.size());
			for (std::size_t I = 0; I < Request.Targets.size(); ++I)
			{
				const auto& T = Request.Targets[I];
				if (!T.Format.Backend.empty()) { return Invalid(EGraphError::Unsupported); }
				const auto& V = Request.Values[T.Value];
				const auto Size = V.Count * T.Format.Stride; // overflow excluded by Plan
				if (Size > KGraphUnlimited - Next->Bytes || V.Count > KGraphUnlimited - Next->Rows)
				{
					return Invalid(EGraphError::Overflow);
				}
				if (Original.Targets[I] < Request.Sources.size()
					&& Request.Sources[Original.Targets[I]].Capacity != Size) { return Invalid(EGraphError::Invalid); }
				Next->Bytes += Size;
				Next->Rows += V.Count;
				Next->Values.push_back({ V, T.Format, {} });
			}

			std::size_t Evict = 0;
			const auto Admission = State->Reserve(*Next, Evict);
			if (Admission != EComputeAdmission::Accepted)
			{
				return { Admission, {}, Admission == EComputeAdmission::Busy ? EGraphError::None : EGraphError::Budget };
			}

			std::size_t Reused = 0;
			FProof Proof;
			FGraphPlan Expected;
			if (State->Limits.bIncremental)
			{
				Proof = FProof::Capture(Request, Original);
				Expected = Original;
				if (!State->Proof.Targets.empty())
				{
					auto Reduced = Request;
					Reused = Proof.Substitute(Reduced, State->Proof, *State->History.back());
					if (Reused)
					{
						auto Selected = Graphs.Plan(Reduced);
						// A cached representation can force a costlier implementation downstream.
						if (Selected.Error == EGraphError::None && Selected.Cost <= Original.Cost)
						{
							if (!ComputeHistoryInternal::IsSubplan(Original, Selected, Request.Values.size()))
							{
								Proof = {};
							}
							Request = std::move(Reduced);
							Expected = std::move(Selected);
						}
						else { Reused = 0; }
					}
				}
			}

			// All publication storage exists before submitting any work. Capture state by
			// ownership so dropping the stream during asynchronous cancellation is safe.
			State->bPending = true;
			const auto Submission = Graphs.Submit(std::move(Request),
				[Shared = State, Next, Evict, Reused, Proof = std::move(Proof), Expected = std::move(Expected)]
				(FGraphResult Result) mutable
				{
					if (Result.Status == EComputeStatus::Succeeded)
					{
						for (std::size_t I = 0; I < Next->Values.size(); ++I)
						{
							auto& V = Next->Values[I];
							const auto& Output = Result.Outputs[I];
							if (Output.Capacity != V.Value.Count * V.Format.Stride)
							{
								Result.Status = EComputeStatus::Failed;
								break;
							}
							V.Storage = Output.Storage;
						}
					}
					if (Result.Status == EComputeStatus::Succeeded)
					{
						Shared->History.erase(Shared->History.begin(),
							Shared->History.begin() + static_cast<std::ptrdiff_t>(Evict));
						Shared->History.push_back(Next);
						if (ComputeHistoryInternal::SameBindings(Expected, Result.Plan))
						{
							Shared->Proof = std::move(Proof);
						}
						else { Shared->Proof = {}; }
					}
					Shared->Last = { Next->Version, Result.Status, Result.Ticket, Reused, Result.CpuTasks,
						Result.DeviceTasks, Result.Transfers, Result.TransferBytes };
					Shared->bPending = false;
				});
			if (Submission.Admission != EComputeAdmission::Accepted) { State->bPending = false; }
			return Submission;
		}
		catch (...)
		{
			State->bPending = false;
			return Invalid(EGraphError::Invalid);
		}
	}

private:
	[[nodiscard]] std::shared_ptr<FSubscriber> Resolve(const FGraphSubscription& Sub) const
	{
		const auto Reader = Sub.Reader.lock();
		return std::find(State->Readers.begin(), State->Readers.end(), Reader) != State->Readers.end()
			? Reader : nullptr;
	}

	[[nodiscard]] std::uint64_t Ordinal() const noexcept
	{
		return State->History.empty() ? 0 : State->History.back()->Ordinal;
	}

	static FGraphSubmission Invalid(EGraphError Error)
	{
		return { Error == EGraphError::Unsupported ? EComputeAdmission::Unsupported
			: Error == EGraphError::Stale ? EComputeAdmission::Unavailable : EComputeAdmission::Invalid, {}, Error };
	}

	std::shared_ptr<FState> State;
};

} // namespace Maho
