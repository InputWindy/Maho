/// @file Pure graph planning is independent of launching a task or advancing a frame.
#include "TestFramework.h"

#include <Runtime/ComputeGraph.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <cstdio>

namespace
{
using namespace Maho;
using Test::FCaseContext;

struct FModelDevice final : IComputeBackend
{
	EComputeAdmission TrySubmit(FComputeTicket, const FComputeOperation&) noexcept override
	{
		++Submissions;
		return EComputeAdmission::Unsupported;
	}
	FComputeResult Poll(FComputeTicket, bool) noexcept override { return {}; }
	unsigned Submissions = 0;
};

const FGraphFormat H{ 1, 4, {}, 0 };

FGraphValue Data(std::uint64_t Id)
{
	return { Id, 1, 1, 1, 1, 0, 1 };
}

FGraphReplica Source(const FGraphFormat& Format)
{
	return { { 0, Format }, FComputeOperation::Make(std::uint32_t{ 27 }), 4 };
}

FGraphImplementation Kernel(std::uint64_t Id, const FGraphFormat& Format, std::uint64_t Cost)
{
	FGraphImplementation K;
	K.Operation = Id;
	K.Contract = 1;
	K.Revision = 1;
	K.Inputs = K.Outputs = { { 1, Format } };
	K.Execution = Format.Backend.empty() ? EGraphExecution::Cpu : EGraphExecution::Device;
	K.Backend = Format.Backend;
	K.Generation = Format.Generation;
	K.Cost = Cost;
	K.Prepare = [](const auto&, auto, auto) { return FGraphWork{}; };
	return K;
}

FGraphImplementation Copy(const FGraphFormat& From, const FGraphFormat& To, std::uint64_t Cost)
{
	auto K = Kernel(0, H, Cost);
	K.Contract = 0;
	K.Inputs[0].Format = From;
	K.Outputs[0].Format = To;
	K.Execution = EGraphExecution::Transfer;
	return K;
}

void Planner(FCaseContext& Context)
{
	FEngineConfig Config;
	Config.NumWorkers = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host != nullptr);
	FModelDevice Device;
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Model", Device));
	const FGraphFormat G{ 1, 4, "Model", Host->FindBackend("Model") };
	auto& Graphs = Host->Graphs();

	// EXECUTION_PLANNING §1 and §3.1. Fixed units, not measurements.
	FGraphRequest R;
	R.Values = { Data(1), Data(2), Data(3), Data(4) };
	R.Sources = { Source(H) };
	R.Tasks = { { 3, 1, { 2 }, { 3 } }, { 2, 1, { 1 }, { 2 } }, { 1, 1, { 0 }, { 1 } } };
	R.Targets = { { 3, H } };
	R.Implementations = { Kernel(1, H, 1), Kernel(1, G, 3), Kernel(2, H, 8), Kernel(2, G, 2),
		Kernel(3, H, 1), Kernel(3, G, 3), Copy(H, G, 5), Copy(G, H, 5) };
	auto P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Cost == 10);
	MAHO_TEST_CHECK(Context, P.Bytes == 16 && P.Actions.size() == 3);
	R.Targets[0].Format = G;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Cost == 11);
	MAHO_TEST_CHECK(Context, P.Bytes == 20 && P.Actions.size() == 4);
	R.Sources = { Source(G) };
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Cost == 8);
	R.Sources.push_back(Source(H));
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Cost == 8 && P.Bytes == 20 && P.Actions.size() == 3);
	R.Tasks[1].RequiredBackend = "CPU";
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Cost == 15);
	R.Tasks[1].RequiredBackend = "unavailable";
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Unsupported);

	R.Tasks = { { 1, 1, { 0 }, { 1 } }, { 2, 1, { 1 }, { 2 } }, { 3, 1, { 1 }, { 3 } } };
	R.Implementations = { Kernel(1, H, 1), Kernel(1, G, 6), Kernel(2, G, 1), Kernel(3, G, 1),
		Copy(H, G, 4), Copy(G, H, 4) };
	R.Targets = { { 2, G }, { 3, G }, { 2, G } };
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Cost == 7);
	MAHO_TEST_REQUIRE(Context, P.Actions.size() == 4 && P.Actions[1].Task == KGraphNone);
	MAHO_TEST_CHECK(Context, P.Actions[2].Inputs == P.Actions[3].Inputs);
	MAHO_TEST_CHECK(Context, P.Actions[2].Dependencies == std::vector<std::size_t>{ 1 });
	MAHO_TEST_CHECK(Context, P.Actions[3].Dependencies == P.Actions[2].Dependencies);
	MAHO_TEST_CHECK(Context, P.Targets.size() == 3 && P.Targets[0] == P.Targets[2]);
	std::puts("Planner model: H->H 10, G->G 8, H->G 11, shared upload 7 (vs device 8)");

	// One extra scratch byte on host reverses the winner when only 20 bytes are available.
	R.Implementations[0].ScratchBytes = 1;
	R.MaxBytes = 20;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Cost == 8 && P.Bytes == 20 && P.Actions.size() == 3);
	R.MaxCost = 7;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Budget);
	R.MaxBytes = 25;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Cost == 7);

	// Explicit multi-hop conversion, cycle, duplicate source, stale endpoint and exact coverage.
	const FGraphFormat Packed{ 2, 2, {}, 0 };
	const FGraphFormat Alternate{ 3, 4, {}, 0 };
	R = {};
	R.Values = { Data(1) };
	R.Sources = { Source(H) };
	R.Targets = { { 0, G }, { 0, Packed } };
	R.Implementations = { Copy(H, Packed, 2), Copy(Packed, G, 2), Copy(G, Packed, 1),
		Copy(H, G, 3), Copy(Alternate, G, 0), Copy(G, Alternate, 0) };
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Cost == 4 && P.Exhaustive);
	MAHO_TEST_REQUIRE(Context, P.Actions.size() == 2 && P.Bytes == 10);
	R.Implementations[2].Cost = 3;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Cost == 4 && P.Exhaustive);
	MAHO_TEST_REQUIRE(Context, P.Actions.size() == 2 && P.Actions[0].Implementation == 0);
	R.Sources.push_back(Source(H));
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Sources.pop_back();
	R.Sources[0].Capacity = 3;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Sources[0].Capacity = 4;
	R.Targets[0].Format.Generation++;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Stale);
	R.Targets = { { 0, Packed } };
	R.Implementations = { Copy(H, Packed, 3), Copy(H, Packed, 9) };
	R.SearchBudget = 0;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::SearchLimit);
	R.SearchBudget = 1;
	P = Graphs.Plan(R);
	MAHO_TEST_CHECK(Context, P.Error == EGraphError::None && P.Cost == 3 && !P.Exhaustive && P.Explored == 1);

	// No computation or conversion is needed. Unsorted descriptors include an object at
	// two versions. Both primary and additional replicas must preserve caller ordering.
	R = {};
	R.Values = { Data(9), Data(2), Data(9) };
	R.Values[2].Version = 2;
	R.Sources = { Source(H), Source(Packed), Source(G) };
	R.Targets = { { 0, G }, { 0, H }, { 0, Packed }, { 0, G } };
	R.SearchBudget = 0;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && !P.Explored);
	MAHO_TEST_CHECK(Context, P.Actions.empty() && P.Bytes == 12 && !P.Cost);
	MAHO_TEST_CHECK(Context, (P.Targets == std::vector<std::size_t>{ 2, 0, 1, 2 }));
	R.Sources.push_back(Source(Packed));
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Sources.pop_back();
	R.Values[2].Version = 1;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);

	// The first candidate produces H then two additional copies. The next candidate
	// reuses those slot numbers for Packed, G, H. At five steps keep the incumbent.
	R = {};
	R.Values = { Data(2), Data(1) };
	R.Sources = { Source(H), Source(Packed) };
	R.Tasks = { { 1, 1, { 0 }, { 1 } } };
	R.Targets = { { 1, Packed }, { 1, G }, { 1, H }, { 0, Packed } };
	R.Implementations = { Kernel(1, H, 1), Kernel(1, Packed, 3), Copy(H, Packed, 4),
		Copy(Packed, G, 1), Copy(Packed, H, 1) };
	R.SearchBudget = 5;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && !P.Exhaustive && P.Explored == 5);
	MAHO_TEST_CHECK(Context, P.Cost == 6 && P.Bytes == 18 && P.Actions.size() == 3);
	MAHO_TEST_CHECK(Context, (P.Targets == std::vector<std::size_t>{ 3, 4, 2, 1 }));
	R.SearchBudget = 6;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Explored == 6);
	MAHO_TEST_REQUIRE(Context, P.Cost == 5 && P.Bytes == 18 && P.Actions.size() == 3 && P.Slots.size() == 5);
	MAHO_TEST_REQUIRE(Context, (P.Targets == std::vector<std::size_t>{ 2, 3, 4, 1 }));
	for (std::size_t I = 0; I < R.Targets.size(); ++I)
	{
		MAHO_TEST_CHECK(Context, P.Slots[P.Targets[I]] == R.Targets[I]);
	}
	MAHO_TEST_CHECK(Context, P.Actions[0].Inputs == std::vector<std::size_t>{ 1 });
	MAHO_TEST_CHECK(Context, P.Actions[1].Inputs == std::vector<std::size_t>{ 2 });
	MAHO_TEST_CHECK(Context, P.Actions[2].Inputs == std::vector<std::size_t>{ 2 });

	// Predicate spans change size on every task. Repeated reads decrement all incoming
	// edges, but the physical predecessor list must contain the producer exactly once.
	R = {};
	R.Values = { Data(8), Data(6), Data(4), Data(5), Data(2), Data(1) };
	R.Sources = { Source(H) };
	R.Tasks = { { 3, 1, { 1, 1, 2 }, { 3 }, { std::byte{ 11 } } }, { 1, 1, { 1 }, { 4 } },
		{ 2, 1, { 0 }, { 1, 2 }, { std::byte{ 22 } } }, { 4, 1, { 3, 4 }, { 5 } } };
	R.Targets = { { 5, H } };
	for (const auto& Task : R.Tasks)
	{
		auto K = Kernel(Task.Operation, H, 1);
		K.Inputs.resize(Task.Inputs.size(), { 1, H });
		K.Outputs.resize(Task.Outputs.size(), { 1, H });
		K.Supports = [Task, &R](const FGraphInvocation& Invocation)
		{
			if (Invocation.Inputs.size() != Task.Inputs.size() || Invocation.Outputs.size() != Task.Outputs.size()
				|| !std::ranges::equal(Invocation.Parameters, Task.Parameters)) { return false; }
			for (std::size_t I = 0; I < Invocation.Inputs.size(); ++I)
			{
				if (Invocation.Inputs[I] != R.Values[Task.Inputs[I]]) { return false; }
			}
			for (std::size_t I = 0; I < Invocation.Outputs.size(); ++I)
			{
				if (Invocation.Outputs[I] != R.Values[Task.Outputs[I]]) { return false; }
			}
			return true;
		};
		R.Implementations.push_back(std::move(K));
	}
	auto Reject = Kernel(1, H, 0);
	Reject.Supports = [](const auto&) { return false; };
	R.Implementations.push_back(std::move(Reject));
	R.SearchBudget = 4;
	P = Graphs.Plan(R);
	MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive && P.Explored == 4);
	MAHO_TEST_REQUIRE(Context, P.Actions.size() == 4 && P.Cost == 4 && P.Bytes == 24);
	MAHO_TEST_CHECK(Context, P.Actions[0].Task == 2 && P.Actions[1].Task == 0 && P.Actions[2].Task == 1);
	MAHO_TEST_CHECK(Context, P.Actions[1].Dependencies == std::vector<std::size_t>{ 0 });
	MAHO_TEST_CHECK(Context, (P.Actions[3].Dependencies == std::vector<std::size_t>{ 1, 2 }));

	R = {};
	R.Values = { Data(1), Data(2), Data(3) };
	R.Sources = { Source(H) };
	R.Tasks = { { 1, 1, { 0 }, { 1 } }, { 99, 4, { 1 }, { 2 } } };
	R.Targets = { { 1, H } };
	R.Implementations = { Kernel(1, H, 7) };
	R.Implementations[0].Supports = [](const FGraphInvocation& I)
	{
		return I.Inputs[0].Domain == I.Outputs[0].Domain && I.Inputs[0].Count == I.Outputs[0].Count
			&& I.Parameters.empty();
	};
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Cost == 7); // unused unsupported branch
	R.Values[1].Domain = 2;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Unsupported);
	R.Values[1].Domain = 1;
	R.Tasks[0].Parameters = { std::byte{ 1 } };
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Unsupported);
	R.Tasks[0].Parameters.clear();
	R.Values[1].Count = R.Values[0].Count = 0;
	R.Sources[0].Capacity = 0;
	P = Graphs.Plan(R);
	MAHO_TEST_CHECK(Context, P.Error == EGraphError::None && P.Bytes == 0 && P.Cost == 7);
	R.Tasks[1].Outputs[0] = 1;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Tasks[1].Outputs[0] = 2;
	R.Tasks[0].Inputs[0] = 2;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Cycle);
	R.Tasks[0].Inputs[0] = 0;
	R.Values[0].Count = KGraphUnlimited;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Overflow);
	R.Values[0].First = 1;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Values[0] = Data(1);
	R.Sources.clear();
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::MissingInput);
	R.Sources = { Source(H) };
	R.Tasks = { { 1, 1, { 0 }, { 1 } }, { 1, 1, { 1 }, { 2 } } };
	R.Values[1].Count = 1;
	R.Targets = { { 2, H } };
	R.Implementations[0].Cost = KGraphUnlimited;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Overflow);
	R.Implementations[0].Cost = 1;
	R.Implementations[0].ScratchBytes = KGraphUnlimited;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Overflow);
	R.Implementations[0].ScratchBytes = 0;
	R.Targets = { { 999, H } };
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Invalid);
	R.Targets = { { 2, H } };
	Registration.Reset();
	R.Implementations.push_back(Kernel(1, G, 0));
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Cost == 2);
	R.Tasks[1].RequiredBackend = "Model";
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Stale);
	R.Tasks[1].RequiredBackend.clear();
	R.Tasks[0].Operation = 51;
	MAHO_TEST_CHECK(Context, Graphs.Plan(R).Error == EGraphError::Unsupported);
	R.Tasks[0].Operation = 1;

	// A deep chain must not consume an equivalent number of native stack frames.
	constexpr std::size_t Depth = 4096;
	for (std::size_t I = 3; I <= Depth; ++I)
	{
		R.Values.push_back(Data(I + 1));
		R.Tasks.push_back({ 1, 1, { I - 1 }, { I } });
	}
	R.Targets = { { Depth, H } };
	P = Graphs.Plan(R);
	MAHO_TEST_CHECK(Context, P.Exhaustive && P.Cost == Depth && P.Actions.size() == Depth);
	MAHO_TEST_CHECK(Context, Device.Submissions == 0);
}

// Exhaust all binary placements independently. Charge each required value crossing once,
// irrespective of the number of its consumers. No action reconstruction uses planner code.
void PlannerOracle(FCaseContext& Context)
{
	FEngineConfig Config;
	Config.NumWorkers = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host != nullptr);
	FModelDevice Device;
	FComputeRegistration Registration;
	MAHO_TEST_REQUIRE(Context, Registration.Bind(*Host, "Model", Device));
	const FGraphFormat G{ 1, 4, "Model", Host->FindBackend("Model") };

	std::size_t Checked = 0;
	for (unsigned Pattern = 0; Pattern < 64; ++Pattern)
	{
		FGraphRequest R;
		R.Values = { Data(1), Data(2), Data(3), Data(4), Data(5) };
		R.Tasks = { { 1, 1, { 0 }, { 1 } }, { 2, 1, { 1 }, { 2 } },
			{ 3, 1, { 1 }, { 3 } }, { 4, 1, { 2, 3 }, { 4 } } };
		const auto Cost = [Pattern](unsigned I, bool bG)
		{
			return (Pattern * (I + 1) + (bG ? 3 * I : 7)) % 11;
		};
		for (unsigned I = 1; I <= 4; ++I)
		{
			for (bool bG : { false, true })
			{
				auto K = Kernel(I, bG ? G : H, Cost(I, bG));
				if (I == 4) { K.Inputs.push_back({ 1, bG ? G : H }); }
				R.Implementations.push_back(std::move(K));
			}
		}
		const unsigned Up = Pattern % 7, Down = (Pattern / 7) % 9;
		R.Implementations.push_back(Copy(H, G, Up));
		R.Implementations.push_back(Copy(G, H, Down));
		for (unsigned Endpoints = 0; Endpoints < 4; ++Endpoints)
		{
			const bool bSource = (Endpoints & 1u) != 0;
			const bool bTarget = (Endpoints & 2u) != 0;
			R.Sources = { Source(bSource ? G : H) };
			R.Targets = { { 4, bTarget ? G : H } };
			std::pair<std::uint64_t, std::uint64_t> Minimum{ KGraphUnlimited, KGraphUnlimited };
			for (unsigned Mask = 0; Mask < 16; ++Mask)
			{
				const std::array<bool, 5> Domains{ bSource, (Mask & 1) != 0, (Mask & 2) != 0,
					(Mask & 4) != 0, (Mask & 8) != 0 };
				std::uint64_t Work = 0, Bytes = 20;
				for (unsigned I = 1; I <= 4; ++I) { Work += Cost(I, Domains[I]); }
				const auto RequireCopy = [&](unsigned I, bool bNeeded)
				{
					if (bNeeded)
					{
						Work += Domains[I] ? Down : Up;
						Bytes += 4;
					}
				};
				RequireCopy(0, bSource != Domains[1]);
				RequireCopy(1, Domains[1] != Domains[2] || Domains[1] != Domains[3]);
				RequireCopy(2, Domains[2] != Domains[4]);
				RequireCopy(3, Domains[3] != Domains[4]);
				RequireCopy(4, Domains[4] != bTarget);
				Minimum = (std::min)(Minimum, std::make_pair(Work, Bytes));
			}
			const auto P = Host->Graphs().Plan(R);
			MAHO_TEST_REQUIRE(Context, P.Error == EGraphError::None && P.Exhaustive);
			MAHO_TEST_REQUIRE(Context, P.Cost == Minimum.first && P.Bytes == Minimum.second);
			++Checked;
		}
	}
	std::printf("Planner oracle: %zu diamonds x 16 placements, cost and bytes agree\n", Checked);
	MAHO_TEST_CHECK(Context, Checked == 256 && Device.Submissions == 0);
}

} // namespace

MAHO_TEST_CASE("Runtime.ComputePlanner", Planner)
MAHO_TEST_CASE("Runtime.ComputePlannerOracle", PlannerOracle)
