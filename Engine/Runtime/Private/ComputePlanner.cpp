#include "ComputePlanner.h"

#include <algorithm>
#include <map>
#include <set>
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
	std::set<FGraphValue, FValueLess> Keys;
	for (const auto& V : R.Values)
	{
		if (!V.Object || !V.Generation || !V.Version || !V.Type || !V.Domain
			|| V.Count > KGraphUnlimited - V.First || !Keys.insert(V).second) { return EError::Invalid; }
	}

	std::vector<bool> Bound(N), Needed(N);
	FIndices Writer(N, KGraphNone);
	for (const auto& S : R.Sources)
	{
		if (S.Target.Value >= N || !Valid(S.Target.Format) || !S.Storage) { return EError::Invalid; }
		Bound[S.Target.Value] = true;
	}
	for (const auto& T : R.Targets)
	{
		if (T.Value >= N || !Valid(T.Format)) { return EError::Invalid; }
		Needed[T.Value] = true;
	}

	const auto Count = R.Tasks.size();
	for (std::size_t I = 0; I < Count; ++I)
	{
		const auto& Task = R.Tasks[I];
		if (!Task.Operation || !Task.Contract || Task.Outputs.empty()) { return EError::Invalid; }
		for (auto V : Task.Outputs)
		{
			if (V >= N || Bound[V]) { return EError::Invalid; }
			Bound[V] = true;
			Writer[V] = I;
		}
	}
	for (const auto& T : R.Targets)
	{
		if (!Bound[T.Value]) { return EError::MissingInput; }
	}

	std::vector<FIndices> Consumers(Count);
	FIndices Incoming(Count);
	for (std::size_t I = 0; I < Count; ++I)
	{
		for (auto V : R.Tasks[I].Inputs)
		{
			if (V >= N) { return EError::Invalid; }
			if (!Bound[V]) { return EError::MissingInput; }
			if (Writer[V] != KGraphNone)
			{
				Consumers[Writer[V]].push_back(I);
				++Incoming[I];
			}
		}
		if (Incoming[I] == 0) { Order.push_back(I); }
	}
	for (std::size_t I = 0; I < Order.size(); ++I)
	{
		for (auto Next : Consumers[Order[I]])
		{
			if (--Incoming[Next] == 0) { Order.push_back(Next); }
		}
	}
	if (Order.size() != Count) { return EError::Cycle; }
	for (auto It = Order.rbegin(); It != Order.rend(); ++It)
	{
		const auto& Task = R.Tasks[*It];
		if (std::any_of(Task.Outputs.begin(), Task.Outputs.end(), [&](auto V) { return Needed[V]; }))
		{
			for (auto V : Task.Inputs) { Needed[V] = true; }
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

bool Matches(const std::vector<FGraphValue>& Values, const std::vector<FGraphPort>& Ports)
{
	return Values.size() == Ports.size() && std::equal(Values.begin(), Values.end(), Ports.begin(),
		[](const auto& V, const auto& Port) { return V.Type == Port.Type; });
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
	const FIndices* Options;
	std::size_t Next = 0;
	FGraphTarget Need{};
	std::size_t PathStart = KGraphNone;
};

class FPlanner
{
public:
	FPlanner(const ICompute& InHost, const FGraphRequest& Request, bool bReady)
		: Host(InHost), R(Request), bCpuReady(bReady) {}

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
			if (Frame.Next == Frame.Options->size())
			{
				Stack.pop_back();
				continue;
			}
			if (Explored == R.SearchBudget) { break; }
			++Explored;
			Restore(Frame);
			const auto Index = (*Frame.Options)[Frame.Next++];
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
		for (const auto& Source : R.Sources)
		{
			const auto& S = Source.Target;
			if (!Current(Host, S.Format)) { return EError::Stale; }
			if (R.Values[S.Value].Count > KGraphUnlimited / S.Format.Stride) { return EError::Overflow; }
			if (R.Values[S.Value].Count * S.Format.Stride > Source.Capacity
				|| Slots.contains(S)) { return EError::Invalid; }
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
		Candidates.resize(Order.size());
		for (std::size_t N = 0; N < Order.size(); ++N)
		{
			const auto& T = R.Tasks[Order[N]];
			std::vector<FGraphValue> Inputs, Outputs;
			for (auto V : T.Inputs) { Inputs.push_back(R.Values[V]); }
			for (auto V : T.Outputs) { Outputs.push_back(R.Values[V]); }
			const auto Signature = [&](std::size_t I)
			{
				const auto& K = R.Implementations[I];
				return K.Operation == T.Operation && K.Contract == T.Contract
					&& (T.RequiredBackend.empty() || (K.Backend.empty()
						? T.RequiredBackend == "CPU" : T.RequiredBackend == K.Backend))
					&& Matches(Inputs, K.Inputs) && Matches(Outputs, K.Outputs);
			};
			for (auto I : Ready)
			{
				const auto& K = R.Implementations[I];
				if (Signature(I) && (!K.Supports || K.Supports({ Inputs, Outputs, T.Parameters })))
				{
					Candidates[N].push_back(I);
				}
			}
			if (Candidates[N].empty())
			{
				// Never invoke an obsolete device's callbacks, even for diagnostics.
				return std::any_of(Stale.begin(), Stale.end(), Signature) ? EError::Stale : EError::Unsupported;
			}
		}
		// The cheapest remaining computations (ignoring copies) are an admissible lower bound.
		Lower.resize(Order.size() + 1);
		for (std::size_t N = Order.size(); N > 0; --N)
		{
			Lower[N - 1] = Lower[N];
			if (!Add(Lower[N - 1], R.Implementations[Candidates[N - 1].front()].Cost)) { return EError::Overflow; }
		}
		return Lower.front() > R.MaxCost ? EError::Budget : EError::None;
	}

	void AppendSlot(const FGraphTarget& Target, std::size_t Producer)
	{
		Slots.emplace(Target, Plan.Slots.size());
		Plan.Slots.push_back(Target);
		Producers.push_back(Producer);
	}

	void Restore(const FChoice& Frame)
	{
		while (Plan.Slots.size() > Frame.Slots)
		{
			Slots.erase(Plan.Slots.back());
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

	void Input(FGraphAction& A, const FGraphTarget& T) const
	{
		const auto Slot = Slots.at(T);
		A.Inputs.push_back(Slot);
		if (Producers[Slot] != KGraphNone) { A.Dependencies.push_back(Producers[Slot]); }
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

	void Choose(const FIndices& Options, FGraphTarget Need = {}, std::size_t PathStart = KGraphNone)
	{
		Stack.push_back({ Cursor, Plan.Slots.size(), Plan.Actions.size(), Plan.Cost, Plan.Bytes,
			&Options, 0, std::move(Need), PathStart });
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
		if (!Slots.contains(From))
		{
			ChooseCopy(From, Frame.PathStart);
			return false;
		}

		// Replay this path forward. Subsequent consumers can use every intermediate copy.
		for (std::size_t I = Stack.size(); I > Frame.PathStart; --I)
		{
			const auto& Link = Stack[I - 1];
			FGraphAction A;
			A.Implementation = (*Link.Options)[Link.Next - 1];
			Input(A, { Link.Need.Value, R.Implementations[A.Implementation].Inputs[0].Format });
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
				Choose(Candidates[Cursor.Position]);
				return true;
			}
			const auto Task = Order[Cursor.Position];
			const auto& T = R.Tasks[Task];
			const auto& K = R.Implementations[Cursor.Implementation];
			while (Cursor.Port < T.Inputs.size())
			{
				const FGraphTarget Need{ T.Inputs[Cursor.Port], K.Inputs[Cursor.Port].Format };
				if (!Slots.contains(Need))
				{
					ChooseCopy(Need, Stack.size());
					return true;
				}
				++Cursor.Port;
			}
			FGraphAction A;
			A.Task = Task;
			A.Implementation = Cursor.Implementation;
			for (std::size_t I = 0; I < T.Inputs.size(); ++I) { Input(A, { T.Inputs[I], K.Inputs[I].Format }); }
			for (std::size_t I = 0; I < T.Outputs.size(); ++I)
			{
				A.Outputs.push_back(Plan.Slots.size());
				AppendSlot({ T.Outputs[I], K.Outputs[I].Format }, Plan.Actions.size());
			}
			Commit(std::move(A));
			Cursor = { Cursor.Position + 1 };
		}
		while (Cursor.Port < R.Targets.size())
		{
			if (!Slots.contains(R.Targets[Cursor.Port]))
			{
				ChooseCopy(R.Targets[Cursor.Port], Stack.size());
				return true;
			}
			++Cursor.Port;
		}
		Plan.Targets.clear();
		for (const auto& Target : R.Targets) { Plan.Targets.push_back(Slots.at(Target)); }
		Plan.Error = EError::None;
		Best = Plan;
		return Best.Cost != Lower.front() || Best.Bytes != InitialBytes;
	}

	const ICompute& Host;
	const FGraphRequest& R;
	bool bCpuReady;
	FIndices Order, Producers;
	std::map<FGraphPort, FIndices, FPortLess> Conversions;
	std::vector<FIndices> Candidates;
	std::vector<std::uint64_t> Lower;
	std::map<FGraphTarget, std::size_t, FTargetLess> Slots;
	std::vector<FChoice> Stack;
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

} // namespace Maho
