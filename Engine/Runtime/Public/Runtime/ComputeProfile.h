/// @file
/// @brief Explicit, bounded end-to-end samples for alternative placements of one immutable query.
#pragma once

#include <Runtime/ComputeGraph.h>

#include <algorithm>
#include <chrono>

namespace Maho
{

struct FGraphPlacement
{
	FGraphRequest Request;
	std::size_t Trial = KGraphNone; // unchanged request if there is no comparable evidence
	std::chrono::nanoseconds Median{};
};

/// Driver-owned. Keep this table local to one measurement context (device, worker count,
/// load, build, timing boundaries). The caller changes Scope when that context changes.
/// An implementation revision must identify its complete contract, including hidden captures.
/// Recheck predicates and physical actions before choosing, even within the same context.
/// No work is replayed automatically. Each sample needs an explicit submission and validation.
class FComputeProfile
{
	struct FTrial
	{
		std::vector<std::string> Required;
		FGraphPlan Plan;
		std::vector<std::chrono::nanoseconds> Sorted;
		FComputeTicket Pending;
	};

public:
	FComputeProfile(FGraphRequest Request, std::uint64_t Scope, std::size_t MaxTrials, std::size_t MaxSamples)
		: Base(std::move(Request)), Context(Scope), TrialLimit(MaxTrials), SampleLimit(MaxSamples) {}
	FComputeProfile(const FComputeProfile&) = delete;
	FComputeProfile& operator=(const FComputeProfile&) = delete;

	/// Each entry names the backend for one task. Empty entries preserve its original constraint.
	[[nodiscard]] std::size_t Add(const IComputeGraphs& Graphs, std::vector<std::string> Required)
	{
		if (Trials.size() >= TrialLimit || !SampleLimit || Required.size() != Base.Tasks.size()) { return KGraphNone; }
		for (std::size_t I = 0; I < Required.size(); ++I)
		{
			const auto& Existing = Base.Tasks[I].RequiredBackend;
			if (Required[I].empty()) { Required[I] = Existing; }
			else if (!Existing.empty() && Required[I] != Existing) { return KGraphNone; }
		}
		auto Plan = Graphs.Plan(Place(Base, Required));
		if (Plan.Error != EGraphError::None) { return KGraphNone; }
		Trials.push_back({ std::move(Required), std::move(Plan), {}, {} });
		return Trials.size() - 1;
	}

	/// At most one pending measurement per option. Time from this call through result readiness.
	[[nodiscard]] FGraphSubmission SubmitTrial(IComputeGraphs& Graphs, std::uint64_t Scope,
		std::size_t Index, FGraphCompletion Completion)
	{
		if (Scope != Context || Index >= Trials.size()) { return {}; }
		auto& Trial = Trials[Index];
		if (Trial.Pending.IsValid() || Trial.Sorted.size() == SampleLimit) { return { EComputeAdmission::Busy }; }
		const auto Offer = Graphs.Submit(Place(Base, Trial.Required), std::move(Completion));
		if (Offer.Admission == EComputeAdmission::Accepted) { Trial.Pending = Offer.Ticket; }
		return Offer;
	}

	/// Supply elapsed time only after checking application results. A failed, stale or
	/// discarded sample consumes the matching ticket without influencing the ranking.
	[[nodiscard]] bool Record(std::uint64_t Scope, std::size_t Index, const FGraphResult& Result,
		std::chrono::nanoseconds Elapsed, bool Verified)
	{
		if (Index >= Trials.size() || !Result.Ticket.IsValid()) { return false; }
		auto& Trial = Trials[Index];
		if (Trial.Pending != Result.Ticket) { return false; }
		Trial.Pending = {};
		if (Scope != Context || !Verified || Elapsed.count() < 0 || Result.Status != EComputeStatus::Succeeded
			|| !SamePlan(Result.Plan, Trial.Plan) || Result.Outputs.size() != Base.Targets.size()) { return false; }
		for (std::size_t I = 0; I < Result.Outputs.size(); ++I)
		{
			if (Result.Outputs[I].Target != Base.Targets[I] || !Result.Outputs[I].Storage) { return false; }
		}
		auto& Samples = Trial.Sorted;
		Samples.insert(std::upper_bound(Samples.begin(), Samples.end(), Elapsed), Elapsed);
		return true;
	}

	/// Nearest-rank p50, registration order on ties. The returned request uses the caller's
	/// current implementations. Normal submission still checks all capabilities and budgets.
	[[nodiscard]] FGraphPlacement Choose(const IComputeGraphs& Graphs, const FGraphRequest& Request,
		std::uint64_t Scope, std::size_t MinSamples) const
	{
		FGraphPlacement Best{ Request };
		if (Scope != Context || !MinSamples || !Matches(Request)) { return Best; }
		for (std::size_t I = 0; I < Trials.size(); ++I)
		{
			const auto& Trial = Trials[I];
			if (Trial.Sorted.size() < MinSamples) { continue; }
			const auto Median = Trial.Sorted[(Trial.Sorted.size() - 1) / 2];
			if (Best.Trial != KGraphNone && Median >= Best.Median) { continue; }
			auto Candidate = Place(Request, Trial.Required);
			if (SamePlan(Graphs.Plan(Candidate), Trial.Plan)) { Best = { std::move(Candidate), I, Median }; }
		}
		return Best;
	}

private:
	static FGraphRequest Place(FGraphRequest Request, const std::vector<std::string>& Required)
	{
		for (std::size_t I = 0; I < Required.size(); ++I) { Request.Tasks[I].RequiredBackend = Required[I]; }
		return Request;
	}

	static bool SamePlan(const FGraphPlan& A, const FGraphPlan& B)
	{
		if (A.Error != EGraphError::None || A.Cost != B.Cost || A.Bytes != B.Bytes || A.Slots != B.Slots
			|| A.Targets != B.Targets || A.Actions.size() != B.Actions.size()) { return false; }
		for (std::size_t I = 0; I < A.Actions.size(); ++I)
		{
			const auto& X = A.Actions[I];
			const auto& Y = B.Actions[I];
			if (X.Task != Y.Task || X.Implementation != Y.Implementation || X.Inputs != Y.Inputs
				|| X.Outputs != Y.Outputs || X.Dependencies != Y.Dependencies) { return false; }
		}
		return true;
	}

	bool Matches(const FGraphRequest& R) const
	{
		if (R.Values != Base.Values || R.Tasks != Base.Tasks || R.Targets != Base.Targets
			|| R.MaxCost != Base.MaxCost || R.MaxBytes != Base.MaxBytes || R.SearchBudget != Base.SearchBudget
			|| R.Sources.size() != Base.Sources.size()
			|| R.Implementations.size() != Base.Implementations.size()) { return false; }
		for (std::size_t I = 0; I < R.Sources.size(); ++I)
		{
			const auto& A = R.Sources[I];
			const auto& B = Base.Sources[I];
			if (A.Target != B.Target || A.Capacity != B.Capacity
				|| A.Storage.StorageIdentity() != B.Storage.StorageIdentity()) { return false; }
		}
		for (std::size_t I = 0; I < R.Implementations.size(); ++I)
		{
			const auto& A = R.Implementations[I];
			const auto& B = Base.Implementations[I];
			if (A.Operation != B.Operation || A.Contract != B.Contract || A.Revision != B.Revision
				|| A.Inputs != B.Inputs || A.Outputs != B.Outputs || A.Execution != B.Execution
				|| A.Backend != B.Backend || A.Generation != B.Generation
				|| A.Cost != B.Cost || A.ScratchBytes != B.ScratchBytes) { return false; }
		}
		return true;
	}

	const FGraphRequest Base;
	const std::uint64_t Context;
	const std::size_t TrialLimit, SampleLimit;
	std::vector<FTrial> Trials;
};

} // namespace Maho
