#include "ComputePlanner.h"

#include <algorithm>
#include <map>
#include <numeric>
#include <tuple>
#include <utility>

namespace Maho
{
namespace
{

using FIndices = std::vector<std::size_t>;
using EError = EGraphError;

bool Valid(const FGraphFormat& Format)
{
	return Format.Layout && Format.Stride && Format.Backend != "CPU"
		&& Format.Backend.empty() == (Format.Generation == 0);
}

bool Current(const ICompute& Host, const FGraphFormat& Format)
{
	return Format.Backend.empty() || Host.FindBackend(Format.Backend) == Format.Generation;
}

bool Add(std::uint64_t& Sum, std::uint64_t Delta)
{
	if (Delta > KGraphUnlimited - Sum) { return false; }
	Sum += Delta;
	return true;
}

struct FValueLess
{
	static auto Key(const FGraphValue& V)
	{
		return std::tie(V.Object, V.Generation, V.Version, V.Type, V.Domain, V.First, V.Count);
	}

	bool operator()(const FGraphValue& A, const FGraphValue& B) const { return Key(A) < Key(B); }
};

struct FPortLess
{
	static auto Key(const FGraphPort& P)
	{
		return std::tie(P.Type, P.Format.Backend, P.Format.Generation, P.Format.Layout, P.Format.Stride);
	}
	bool operator()(const FGraphPort& A, const FGraphPort& B) const { return Key(A) < Key(B); }
};

struct FTargetLess
{
	static auto Key(const FGraphTarget& T)
	{
		return std::tie(T.Value, T.Format.Backend, T.Format.Generation, T.Format.Layout, T.Format.Stride);
	}

	bool operator()(const FGraphTarget& A, const FGraphTarget& B) const { return Key(A) < Key(B); }
};

// Kahn's algorithm over the whole descriptor validates identity and unique writers even in
// culled branches. Only the backwards slice from observations needs an implementation.
EError LiveOrder(const FGraphRequest& R, FIndices& Order)
{
	if (R.Targets.empty()) { return EError::Invalid; }
	const auto N = R.Values.size();
	bool bSorted = true;
	for (std::size_t I = 0; I < N; ++I)
	{
		const auto& V = R.Values[I];
		if (!V.Object || !V.Generation || !V.Version || !V.Type || !V.Domain
			|| V.Count > KGraphUnlimited - V.First) { return EError::Invalid; }
		if (I && !FValueLess{}(R.Values[I - 1], V)) { bSorted = false; }
	}
	// Strictly increasing keys already prove uniqueness. For arbitrary ordering, sort indices
	// once without permuting the caller's values or allocating a tree node per key.
	if (!bSorted)
	{
		FIndices Keys(N);
		std::iota(Keys.begin(), Keys.end(), std::size_t{ 0 });
		std::sort(Keys.begin(), Keys.end(), [&](auto A, auto B) { return FValueLess{}(R.Values[A], R.Values[B]); });
		for (std::size_t I = 1; I < N; ++I)
		{
			if (R.Values[Keys[I - 1]] == R.Values[Keys[I]]) { return EError::Invalid; }
		}
	}

	struct FBinding
	{
		std::size_t Writer = KGraphNone;
		bool bSource = false, bNeeded = false;
		bool Bound() const { return bSource || Writer != KGraphNone; }
	};
	std::vector<FBinding> Bindings(N);
	for (const auto& S : R.Sources)
	{
		if (S.Target.Value >= N || !Valid(S.Target.Format) || !S.Storage) { return EError::Invalid; }
		Bindings[S.Target.Value].bSource = true;
	}
	for (const auto& T : R.Targets)
	{
		if (T.Value >= N || !Valid(T.Format)) { return EError::Invalid; }
		Bindings[T.Value].bNeeded = true;
	}

	const auto Count = R.Tasks.size();
	for (std::size_t I = 0; I < Count; ++I)
	{
		const auto& Task = R.Tasks[I];
		if (!Task.Operation || !Task.Contract || Task.Outputs.empty()) { return EError::Invalid; }
		for (auto V : Task.Outputs)
		{
			if (V >= N || Bindings[V].Bound()) { return EError::Invalid; }
			Bindings[V].Writer = I;
		}
	}
	for (const auto& T : R.Targets)
	{
		if (!Bindings[T.Value].Bound()) { return EError::MissingInput; }
	}

	// A single edge array retains the original per-producer FIFO, including repeated reads.
	// Decrement each occurrence, even when the executable action later deduplicates producers.
	struct FLinks { std::size_t Incoming = 0, First = KGraphNone, Last = KGraphNone; };
	struct FEdge { std::size_t Task, Next = KGraphNone; };
	std::vector<FLinks> Links(Count);
	std::vector<FEdge> Edges;
	Edges.reserve(Count);
	Order.reserve(Count);
	for (std::size_t I = 0; I < Count; ++I)
	{
		for (auto V : R.Tasks[I].Inputs)
		{
			if (V >= N) { return EError::Invalid; }
			if (!Bindings[V].Bound()) { return EError::MissingInput; }
			if (Bindings[V].Writer != KGraphNone)
			{
				auto& Producer = Links[Bindings[V].Writer];
				if (Producer.Last == KGraphNone) { Producer.First = Edges.size(); }
				else { Edges[Producer.Last].Next = Edges.size(); }
				Producer.Last = Edges.size();
				Edges.push_back({ I });
				++Links[I].Incoming;
			}
		}
		if (Links[I].Incoming == 0) { Order.push_back(I); }
	}
	for (std::size_t I = 0; I < Order.size(); ++I)
	{
		for (auto E = Links[Order[I]].First; E != KGraphNone; E = Edges[E].Next)
		{
			const auto Next = Edges[E].Task;
			if (--Links[Next].Incoming == 0) { Order.push_back(Next); }
		}
	}
	if (Order.size() != Count) { return EError::Cycle; }
	for (auto It = Order.rbegin(); It != Order.rend(); ++It)
	{
		const auto& Task = R.Tasks[*It];
		if (std::any_of(Task.Outputs.begin(), Task.Outputs.end(), [&](auto V) { return Bindings[V].bNeeded; }))
		{
			for (auto V : Task.Inputs) { Bindings[V].bNeeded = true; }
		}
		else { *It = KGraphNone; }
	}
	std::erase(Order, KGraphNone);
	return EError::None;
}

EError CheckImplementation(const ICompute& Host, const FGraphImplementation& Impl, bool bCpuReady)
{
	if (!Impl.Prepare || !Impl.Revision || Impl.Outputs.empty()) { return EError::Invalid; }
	if (!Impl.Operation || !Impl.Contract)
	{
		if (Impl.Operation || Impl.Contract || Impl.Inputs.size() != 1 || Impl.Outputs.size() != 1
			|| Impl.Inputs[0].Type != Impl.Outputs[0].Type
			|| Impl.Inputs[0].Format == Impl.Outputs[0].Format) { return EError::Invalid; }
	}
	const bool bTransfer = Impl.Execution == EGraphExecution::Transfer;
	if (Impl.Execution == EGraphExecution::Device)
	{
		if (Impl.Backend.empty() || !Impl.Generation || Impl.Backend == "CPU") { return EError::Invalid; }
	}
	else if ((!bTransfer && Impl.Execution != EGraphExecution::Cpu) || (bTransfer && Impl.Operation)
		|| !Impl.Backend.empty() || Impl.Generation) { return EError::Invalid; }
	for (const auto* Ports : { &Impl.Inputs, &Impl.Outputs })
	{
		for (const auto& P : *Ports)
		{
			if (!P.Type || !Valid(P.Format) || (!bTransfer && (P.Format.Backend != Impl.Backend
				|| P.Format.Generation != Impl.Generation))) { return EError::Invalid; }
			if (!Current(Host, P.Format)) { return EError::Stale; }
		}
	}
	return !bCpuReady && Impl.Execution == EGraphExecution::Cpu ? EError::Unsupported : EError::None;
}

bool Matches(const FGraphRequest& R, const FIndices& Values, const std::vector<FGraphPort>& Ports)
{
	return Values.size() == Ports.size() && std::equal(Values.begin(), Values.end(), Ports.begin(),
		[&](auto V, const auto& Port) { return R.Values[V].Type == Port.Type; });
}

// The search uses one append-only plan and a reversible trail. A frame is either an
// implementation choice for a logical task, or an incoming edge of a requested copy.
// Paths walk backwards to ANY existing copy. Only simple paths are needed: every edge
// preserves the same immutable value, with nonnegative costs and retained storage.
struct FCursor
{
	std::size_t Position = 0;
	std::size_t Implementation = KGraphNone;
	std::size_t Port = 0;
};

struct FChoice
{
	FCursor Resume;
	std::size_t Slots, Actions;
	std::uint64_t Cost, Bytes;
	std::span<const std::size_t> Options;
	std::size_t Next = 0;
	FGraphTarget Need{};
	std::size_t PathStart = KGraphNone;
};

class FPlanner
{
public:
	FPlanner(const ICompute& InHost, const FGraphRequest& Request, bool bReady,
		std::span<FGraphTask> InOwnedTasks = {})
		: Host(InHost), R(Request), bCpuReady(bReady), OwnedTasks(InOwnedTasks) {}

	FGraphPlan Run()
	{
		auto Error = LiveOrder(R, Order);
		if (Error == EError::None) { Error = Bind(); }
		if (Error != EError::None)
		{
			Best.Error = Error;
			return std::move(Best);
		}

		bool bContinue = Advance();
		while (bContinue && !Stack.empty())
		{
			auto& Frame = Stack.back();
			if (Frame.Next == Frame.Options.size())
			{
				Stack.pop_back();
				continue;
			}
			if (Explored == R.SearchBudget) { break; }
			++Explored;
			Restore(Frame);
			const auto Index = Frame.Options[Frame.Next++];
			if (Frame.Next == Frame.Options.size()) { --OpenChoices; }
			if (Frame.PathStart == KGraphNone)
			{
				Cursor.Implementation = Index;
				if (!Charge(Index, R.Tasks[Order[Cursor.Position]].Outputs)) { continue; }
			}
			else if (!ExtendPath(Frame, Index)) { continue; }
			bContinue = Advance();
		}

		Best.Explored = Explored;
		Best.Exhaustive = !bContinue || Stack.empty();
		if (Best.Error != EError::None)
		{
			Best.Error = !Best.Exhaustive ? EError::SearchLimit : Failure;
		}
		return std::move(Best);
	}

private:
	EError Bind()
	{
		// At least one slot per source and one per executed task. Conversions and multi-output
		// tasks can extend the arrays. A small search budget should not reserve a deep trail.
		const auto Depth = static_cast<std::size_t>((std::min<std::uint64_t>)(Order.size(), R.SearchBudget));
		Primary.assign(R.Values.size(), KGraphNone);
		Plan.Slots.reserve(R.Sources.size() + Depth);
		Producers.reserve(R.Sources.size() + Depth);
		Plan.Actions.reserve(Depth);
		Stack.reserve(Depth);
		for (const auto& Source : R.Sources)
		{
			const auto& S = Source.Target;
			if (!Current(Host, S.Format)) { return EError::Stale; }
			if (R.Values[S.Value].Count > KGraphUnlimited / S.Format.Stride) { return EError::Overflow; }
			if (R.Values[S.Value].Count * S.Format.Stride > Source.Capacity
				|| SlotOf(S) != KGraphNone) { return EError::Invalid; }
			if (!Add(Plan.Bytes, Source.Capacity)) { return EError::Overflow; }
			AppendSlot(S, KGraphNone);
		}
		if (Plan.Bytes > R.MaxBytes) { return EError::Budget; }
		InitialBytes = Plan.Bytes;
		for (const auto& T : R.Targets)
		{
			if (!Current(Host, T.Format)) { return EError::Stale; }
		}

		// Stable cost order gives bounded searches a deterministic incumbent. Revision identifies
		// an implementation, not the operation contract shared by alternative implementations.
		FIndices Ready, Stale;
		for (std::size_t I = 0; I < R.Implementations.size(); ++I)
		{
			const auto Error = CheckImplementation(Host, R.Implementations[I], bCpuReady);
			if (Error == EError::Invalid) { return Error; }
			if (Error == EError::Stale) { Stale.push_back(I); }
			if (Error == EError::None) { Ready.push_back(I); }
		}
		std::stable_sort(Ready.begin(), Ready.end(), [&](auto A, auto B)
		{
			return R.Implementations[A].Cost < R.Implementations[B].Cost;
		});
		for (auto I : Ready)
		{
			const auto& K = R.Implementations[I];
			if (K.Operation == 0) { Conversions[K.Outputs[0]].push_back(I); }
		}
		// Candidate indices are immutable during the search. Build all slices before taking
		// spans, and only gather the full invocation when an eligible predicate requires it.
		Candidates.reserve(Order.size());
		Starts.reserve(Order.size() + 1);
		std::vector<FGraphValue> Inputs, Outputs;
		for (auto Task : Order)
		{
			const auto& T = R.Tasks[Task];
			Starts.push_back(Candidates.size());
			const auto Signature = [&](std::size_t I)
			{
				const auto& K = R.Implementations[I];
				return K.Operation == T.Operation && K.Contract == T.Contract
					&& (T.RequiredBackend.empty() || (K.Backend.empty()
						? T.RequiredBackend == "CPU" : T.RequiredBackend == K.Backend))
					&& Matches(R, T.Inputs, K.Inputs) && Matches(R, T.Outputs, K.Outputs);
			};
			Inputs.clear();
			Outputs.clear();
			for (auto I : Ready)
			{
				if (!Signature(I)) { continue; }
				const auto& K = R.Implementations[I];
				if (K.Supports)
				{
					if (Outputs.empty()) // task validation guarantees at least one output
					{
						Inputs.reserve(T.Inputs.size());
						Outputs.reserve(T.Outputs.size());
						for (auto V : T.Inputs) { Inputs.push_back(R.Values[V]); }
						for (auto V : T.Outputs) { Outputs.push_back(R.Values[V]); }
					}
					if (!K.Supports({ Inputs, Outputs, T.Parameters })) { continue; }
				}
				Candidates.push_back(I);
			}
			if (Candidates.size() == Starts.back())
			{
				// Never invoke an obsolete device's callbacks, even for diagnostics.
				return std::any_of(Stale.begin(), Stale.end(), Signature) ? EError::Stale : EError::Unsupported;
			}
		}
		Starts.push_back(Candidates.size());
		// The cheapest remaining computations (ignoring copies) are an admissible lower bound.
		Lower.resize(Order.size() + 1);
		for (std::size_t N = Order.size(); N > 0; --N)
		{
			Lower[N - 1] = Lower[N];
			if (!Add(Lower[N - 1], R.Implementations[Candidates[Starts[N - 1]]].Cost)) { return EError::Overflow; }
		}
		return Lower.front() > R.MaxCost ? EError::Budget : EError::None;
	}

	// Each value's first representation is directly indexed. Only additional formats enter
	// the ordered map. LIFO rollback always removes these before their primary representation.
	std::size_t SlotOf(const FGraphTarget& Target) const
	{
		const auto First = Primary[Target.Value];
		if (First == KGraphNone || Plan.Slots[First].Format == Target.Format) { return First; }
		const auto It = Additional.find(Target);
		return It == Additional.end() ? KGraphNone : It->second;
	}

	void AppendSlot(const FGraphTarget& Target, std::size_t Producer)
	{
		auto& First = Primary[Target.Value];
		if (First == KGraphNone) { First = Plan.Slots.size(); }
		else { Additional.emplace(Target, Plan.Slots.size()); }
		Plan.Slots.push_back(Target);
		Producers.push_back(Producer);
	}

	void Restore(const FChoice& Frame)
	{
		while (Plan.Slots.size() > Frame.Slots)
		{
			const auto& Last = Plan.Slots.back();
			auto& First = Primary[Last.Value];
			if (First == Plan.Slots.size() - 1) { First = KGraphNone; }
			else { Additional.erase(Last); }
			Plan.Slots.pop_back();
		}
		Producers.resize(Frame.Slots);
		Plan.Actions.resize(Frame.Actions);
		Plan.Cost = Frame.Cost;
		Plan.Bytes = Frame.Bytes;
		Cursor = Frame.Resume;
	}

	bool Charge(std::size_t Index, std::span<const std::size_t> Values)
	{
		const auto& K = R.Implementations[Index];
		bool bFits = Add(Plan.Cost, K.Cost) && Add(Plan.Bytes, K.ScratchBytes);
		for (std::size_t I = 0; bFits && I < Values.size(); ++I)
		{
			const auto Stride = K.Outputs[I].Format.Stride;
			const auto Count = R.Values[Values[I]].Count;
			bFits = Count <= KGraphUnlimited / Stride && Add(Plan.Bytes, Count * Stride);
		}
		const auto Next = Cursor.Position < Order.size() ? Cursor.Position + 1 : Order.size();
		auto Bound = Plan.Cost;
		if (!bFits || !Add(Bound, Lower[Next]))
		{
			if (Failure != EError::Budget) { Failure = EError::Overflow; }
			return false;
		}
		if (Bound > R.MaxCost || Plan.Bytes > R.MaxBytes)
		{
			Failure = EError::Budget;
			return false;
		}
		return Best.Error != EError::None || Bound < Best.Cost || (Bound == Best.Cost && Plan.Bytes < Best.Bytes);
	}

	void MapInput(FGraphAction& A, std::size_t I, const FGraphFormat& Format) const
	{
		const auto Slot = SlotOf({ A.Inputs[I], Format });
		A.Inputs[I] = Slot;
		if (Producers.at(Slot) != KGraphNone) { A.Dependencies.push_back(Producers[Slot]); }
	}

	void Commit(FGraphAction A)
	{
		std::sort(A.Dependencies.begin(), A.Dependencies.end());
		A.Dependencies.erase(std::unique(A.Dependencies.begin(), A.Dependencies.end()), A.Dependencies.end());
		Plan.Actions.push_back(std::move(A));
	}

	void ChooseCopy(const FGraphTarget& Need, std::size_t PathStart)
	{
		Choose(Conversions[{ R.Values[Need.Value].Type, Need.Format }], Need, PathStart);
	}

	void Choose(std::span<const std::size_t> Options, FGraphTarget Need = {}, std::size_t PathStart = KGraphNone)
	{
		Stack.push_back({ Cursor, Plan.Slots.size(), Plan.Actions.size(), Plan.Cost, Plan.Bytes,
			Options, 0, std::move(Need), PathStart });
		if (!Options.empty()) { ++OpenChoices; }
	}

	bool ExtendPath(const FChoice& Frame, std::size_t Index)
	{
		const auto& K = R.Implementations[Index];
		const auto& V = R.Values[Frame.Need.Value];
		const FGraphTarget From{ Frame.Need.Value, K.Inputs[0].Format };
		for (std::size_t I = Frame.PathStart; I < Stack.size(); ++I)
		{
			if (Stack[I].Need == From) { return false; }
		}
		if (K.Supports && !K.Supports({ { &V, 1 }, { &V, 1 }, {} })) { return false; }
		if (!Charge(Index, { &Frame.Need.Value, 1 })) { return false; }
		if (SlotOf(From) == KGraphNone)
		{
			ChooseCopy(From, Frame.PathStart);
			return false;
		}

		// Replay this path forward. Subsequent consumers can use every intermediate copy.
		for (std::size_t I = Stack.size(); I > Frame.PathStart; --I)
		{
			const auto& Link = Stack[I - 1];
			FGraphAction A;
			A.Implementation = Link.Options[Link.Next - 1];
			A.Inputs.push_back(Link.Need.Value);
			MapInput(A, 0, R.Implementations[A.Implementation].Inputs[0].Format);
			A.Outputs.push_back(Plan.Slots.size());
			AppendSlot(Link.Need, Plan.Actions.size());
			Commit(std::move(A));
		}
		++Cursor.Port;
		return true;
	}

	// Run straight-line work until a decision point or a complete plan. The explicit stack
	// handles deep chains without a dependency on the driver's native call stack.
	bool Advance()
	{
		while (Cursor.Position < Order.size())
		{
			if (Cursor.Implementation == KGraphNone)
			{
				const auto First = Starts[Cursor.Position];
				Choose(std::span<const std::size_t>(Candidates).subspan(First, Starts[Cursor.Position + 1] - First));
				return true;
			}
			const auto Task = Order[Cursor.Position];
			const auto& T = R.Tasks[Task];
			const auto& K = R.Implementations[Cursor.Implementation];
			while (Cursor.Port < T.Inputs.size())
			{
				const FGraphTarget Need{ T.Inputs[Cursor.Port], K.Inputs[Cursor.Port].Format };
				if (SlotOf(Need) == KGraphNone)
				{
					ChooseCopy(Need, Stack.size());
					return true;
				}
				++Cursor.Port;
			}
			FGraphAction A;
			A.Task = Task;
			A.Implementation = Cursor.Implementation;
			// All input paths are resolved. If neither an implementation nor a conversion
			// can backtrack here, future choices can only restore a prefix containing A.
			// Execution still needs the original task parameters, but maps ports via A.
			if (!OwnedTasks.empty() && OpenChoices == 0)
			{
				A.Inputs = std::move(OwnedTasks[Task].Inputs);
				A.Outputs = std::move(OwnedTasks[Task].Outputs);
			}
			else
			{
				A.Inputs = T.Inputs;
				A.Outputs = T.Outputs;
			}
			for (std::size_t I = 0; I < A.Inputs.size(); ++I) { MapInput(A, I, K.Inputs[I].Format); }
			for (std::size_t I = 0; I < A.Outputs.size(); ++I)
			{
				const auto Value = std::exchange(A.Outputs[I], Plan.Slots.size());
				AppendSlot({ Value, K.Outputs[I].Format }, Plan.Actions.size());
			}
			Commit(std::move(A));
			Cursor = { Cursor.Position + 1 };
		}
		while (Cursor.Port < R.Targets.size())
		{
			if (SlotOf(R.Targets[Cursor.Port]) == KGraphNone)
			{
				ChooseCopy(R.Targets[Cursor.Port], Stack.size());
				return true;
			}
			++Cursor.Port;
		}
		Plan.Targets.clear();
		Plan.Targets.reserve(R.Targets.size());
		for (const auto& Target : R.Targets) { Plan.Targets.push_back(SlotOf(Target)); }
		Plan.Error = EError::None;
		// The incumbent needs a deep copy only if an alternative can still be explored.
		// Taking the last candidate consumes exactly the same search step as backtracking
		// through its exhausted frames, even at the precise budget limit.
		if ((Plan.Cost == Lower.front() && Plan.Bytes == InitialBytes) || OpenChoices == 0)
		{
			Best = std::move(Plan);
			return false;
		}
		Best = Plan;
		return true;
	}

	const ICompute& Host;
	const FGraphRequest& R;
	bool bCpuReady;
	std::span<FGraphTask> OwnedTasks;
	FIndices Order, Producers;
	std::map<FGraphPort, FIndices, FPortLess> Conversions;
	FIndices Candidates, Starts;
	std::vector<std::uint64_t> Lower;
	FIndices Primary;
	std::map<FGraphTarget, std::size_t, FTargetLess> Additional;
	std::vector<FChoice> Stack;
	std::size_t OpenChoices = 0; // frames with untried options, including conversions
	FCursor Cursor;
	FGraphPlan Plan, Best;
	EError Failure = EError::Unsupported;
	std::uint64_t InitialBytes = 0;
	std::uint64_t Explored = 0;
};

} // namespace

FGraphPlan PlanComputeGraph(const ICompute& Host, const FGraphRequest& Request, bool bCpuReady)
{
	try
	{
		return FPlanner(Host, Request, bCpuReady).Run();
	}
	catch (...)
	{
		// Exceptions from domain eligibility checks or allocation leave no executable plan.
		return {};
	}
}

FGraphPlan PlanSubmission(const ICompute& Host, FGraphRequest& Request, bool bCpuReady)
{
	// Submit owns the exception boundary for planning and construction of the run.
	return FPlanner(Host, Request, bCpuReady, Request.Tasks).Run();
}

} // namespace Maho
