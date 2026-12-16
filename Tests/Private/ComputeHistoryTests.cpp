#include "TestFramework.h"

#include <Runtime/ComputeHistory.h>
#include <Runtime/EngineRuntime.h>

#include <cstdio>

namespace
{
using namespace Maho;
using Test::FCaseContext;
using FNumber = std::shared_ptr<int>;

const FGraphFormat HostFormat{ 1, sizeof(int), {}, 0 };

FGraphReplica Number(std::size_t V, int X)
{
	return { { V, HostFormat }, FComputeOperation::Make(std::make_shared<int>(X)), sizeof(int) };
}

int ReadItem(const FGraphDelivery& Item, std::size_t I)
{
	return **Item.Snapshot->Values[I].Storage.Get<FNumber>();
}

void History(FCaseContext& Context)
{
	FEngineConfig Config;
	Config.NumWorkers = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	auto& Graphs = Host->Graphs();
	FGraphStream Stream({ 2, 3, 2, 8 });
	FGraphSubscription Slow, Fast, Display, Extra;
	MAHO_TEST_REQUIRE(Context, Stream.Subscribe(EGraphDelivery::Every, Slow));
	MAHO_TEST_REQUIRE(Context, Stream.Subscribe(EGraphDelivery::Every, Fast));
	MAHO_TEST_REQUIRE(Context, Stream.Subscribe(EGraphDelivery::Latest, Display));
	MAHO_TEST_CHECK(Context, !Stream.Subscribe(EGraphDelivery::Latest, Extra));
	const auto Publish = [&](unsigned Version)
	{
		FGraphRequest R;
		R.Values = { { 1, 1, Version, 1, 1, 0, 1 } };
		R.Sources = { Number(0, static_cast<int>(Version)) };
		R.Targets = { { 0, HostFormat } };
		return Stream.Submit(Graphs, Version, std::move(R));
	};

	for (unsigned V : { 10u, 12u })
	{
		MAHO_TEST_REQUIRE(Context, Publish(V).Admission == EComputeAdmission::Accepted);
		MAHO_TEST_CHECK(Context, Publish(V + 1).Admission == EComputeAdmission::Busy);
		MAHO_TEST_CHECK(Context, !Stream.Read(Fast).Snapshot);
		Host->Drain();
		MAHO_TEST_CHECK(Context, !Stream.Confirm(Fast, V));
		const auto Item = Stream.Read(Fast);
		MAHO_TEST_REQUIRE(Context, Item.Snapshot && Item.Snapshot->Version == V);
		MAHO_TEST_CHECK(Context, Stream.Confirm(Fast, V) && !Stream.Confirm(Fast, V));
	}
	MAHO_TEST_CHECK(Context, Publish(10).Admission == EComputeAdmission::Invalid);
	MAHO_TEST_CHECK(Context, Publish(15).Admission == EComputeAdmission::Busy && Graphs.InFlight() == 0);
	const auto Held = Stream.Read(Slow);
	MAHO_TEST_REQUIRE(Context, Held.Snapshot && Held.Snapshot->Version == 10);
	MAHO_TEST_CHECK(Context, !Stream.Confirm(Slow, 12));
	MAHO_TEST_CHECK(Context, Publish(15).Admission == EComputeAdmission::Busy);
	MAHO_TEST_CHECK(Context, Stream.Confirm(Slow, 10));
	const auto Trial = Publish(15);
	MAHO_TEST_REQUIRE(Context, Trial.Admission == EComputeAdmission::Accepted);
	MAHO_TEST_CHECK(Context, Graphs.Cancel(Trial.Ticket));
	Host->Drain();
	MAHO_TEST_CHECK(Context, Stream.Last().Status == EComputeStatus::Cancelled && Stream.Retained() == 2);
	MAHO_TEST_REQUIRE(Context, Publish(15).Admission == EComputeAdmission::Accepted);
	Host->Drain();
	const auto Latest = Stream.Read(Display);
	MAHO_TEST_REQUIRE(Context, Latest.Snapshot && Latest.Snapshot->Version == 15 && Latest.Skipped == 2);
	MAHO_TEST_CHECK(Context, Stream.Confirm(Display, 15));
	MAHO_TEST_CHECK(Context, ReadItem(Held, 0) == 10 && Held.Snapshot->Values[0].Value.Version == 10);
	MAHO_TEST_REQUIRE(Context, Stream.Read(Slow).Snapshot && Stream.Read(Slow).Snapshot->Version == 12);
	const auto Old = Slow;
	MAHO_TEST_CHECK(Context, Stream.Unsubscribe(Slow) && !Stream.Unsubscribe(Old));
	MAHO_TEST_CHECK(Context, Stream.Subscribe(EGraphDelivery::Every, Slow) && !Stream.Confirm(Old, 12));
	MAHO_TEST_CHECK(Context, !Stream.Read(Slow).Snapshot);
	MAHO_TEST_REQUIRE(Context, Publish(19).Admission == EComputeAdmission::Accepted);
	Host->Drain();
	MAHO_TEST_REQUIRE(Context, Stream.Read(Slow).Snapshot && Stream.Read(Slow).Snapshot->Version == 19);
	MAHO_TEST_CHECK(Context, Stream.Confirm(Slow, 19));
	MAHO_TEST_REQUIRE(Context, Stream.Read(Fast).Snapshot && Stream.Read(Fast).Snapshot->Version == 15);
	MAHO_TEST_CHECK(Context, Stream.Retained() == 2);
}

FGraphImplementation Add(unsigned& Prepared, bool& bFail)
{
	FGraphImplementation K;
	K.Operation = K.Contract = K.Revision = 1;
	K.Inputs = { { 1, HostFormat }, { 1, HostFormat } };
	K.Outputs = { { 1, HostFormat } };
	K.Supports = [](const FGraphInvocation& I)
	{
		return I.Inputs[0].Count == 1 && I.Inputs[1].Count == 1 && I.Outputs.front().Count == 1
			&& I.Parameters.size() == 1;
	};
	K.Prepare = [&](const FGraphInvocation& I, std::span<const FGraphReplica> Inputs,
		std::span<const FGraphTarget> Outputs)
	{
		++Prepared;
		FGraphWork Work;
		if (bFail && Outputs.front().Value == 6) { return Work; }
		const int Bias = std::to_integer<int>(I.Parameters.front());
		const auto A = *Inputs[0].Storage.Get<FNumber>();
		const auto B = *Inputs[1].Storage.Get<FNumber>();
		const auto C = std::make_shared<int>();
		Work.Outputs.push_back({ Outputs.front(), FComputeOperation::Make(C), sizeof(int) });
		Work.Cpu = [A, B, C, Bias](FTaskBuilder& Builder)
		{
			return [X = Builder.Read(*A), Y = Builder.Read(*B), Z = Builder.Write(*C), Bias]
			{
				*Z = *X + *Y + Bias;
			};
		};
		return Work;
	};
	return K;
}

// Two independently versioned ranges, an explicit relation, and a shared predecessor in one range.
void Incremental(FCaseContext& Context)
{
	FEngineConfig Config;
	Config.NumWorkers = 1;
	FEngineRuntime Runtime;
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Host = GetService<ICompute>();
	MAHO_TEST_REQUIRE(Context, Host);
	Runtime.GetTaskSystem()->Advance(1);
	auto& Graphs = Host->Graphs();
	unsigned Prepared = 0;
	bool bFail = false;
	FGraphRequest R;
	for (unsigned I = 0; I < 7; ++I) { R.Values.push_back({ I + 1u, 1, 1, 1, 1, 0, 1 }); }
	R.Values[1].Object = 1;
	R.Values[1].First = 1;
	R.Sources = { Number(0, 10), Number(1, 18), Number(2, 4), Number(3, 6) };
	R.Tasks = { { 1, 1, { 0, 2 }, { 4 }, { std::byte{ 1 } }, {}, true },
		{ 1, 1, { 1, 3 }, { 5 }, { std::byte{ 2 } }, {}, true },
		{ 1, 1, { 4, 2 }, { 6 }, { std::byte{ 3 } }, {}, true } };
	R.Targets = { { 5, HostFormat }, { 6, HostFormat } };
	R.Implementations = { Add(Prepared, bFail) };
	FGraphStream Stream({ 1, 1, 2, 8, true });
	FGraphStream Reference({ 1, 1, 2, 8, false });
	FGraphStream ShortRows({ 1, 1, 1, 8, true }), ShortBytes({ 1, 1, 2, 7, true });
	MAHO_TEST_CHECK(Context, ShortRows.Submit(Graphs, 1, R).Error == EGraphError::Budget);
	MAHO_TEST_CHECK(Context, ShortBytes.Submit(Graphs, 1, R).Error == EGraphError::Budget);
	MAHO_TEST_CHECK(Context, Prepared == 0);
	FGraphSubscription Reader, Oracle;
	MAHO_TEST_REQUIRE(Context, Stream.Subscribe(EGraphDelivery::Every, Reader));
	MAHO_TEST_REQUIRE(Context, Reference.Subscribe(EGraphDelivery::Every, Oracle));

	const auto Compare = [&](unsigned Version, unsigned Tasks, int First, int Second)
	{
		const auto Before = Prepared;
		MAHO_TEST_REQUIRE(Context, Stream.Submit(Graphs, Version, R).Admission == EComputeAdmission::Accepted);
		MAHO_TEST_CHECK(Context, !Stream.ForgetProof());
		Host->Drain();
		MAHO_TEST_CHECK(Context, Stream.Last().CpuTasks == Tasks && Prepared - Before == Tasks);
		MAHO_TEST_REQUIRE(Context, Reference.Submit(Graphs, Version, R).Admission == EComputeAdmission::Accepted);
		Host->Drain();
		MAHO_TEST_CHECK(Context, Reference.Last().CpuTasks == 3);
		const auto A = Stream.Read(Reader), B = Reference.Read(Oracle);
		MAHO_TEST_REQUIRE(Context, A.Snapshot && B.Snapshot && A.Snapshot->Values.size() == 2);
		for (unsigned I = 0; I < 2; ++I)
		{
			MAHO_TEST_CHECK(Context, A.Snapshot->Values[I].Value == B.Snapshot->Values[I].Value);
			MAHO_TEST_CHECK(Context, ReadItem(A, I) == ReadItem(B, I));
		}
		MAHO_TEST_CHECK(Context, ReadItem(A, 0) == First && ReadItem(A, 1) == Second);
		MAHO_TEST_CHECK(Context, !Stream.Read(Oracle).Snapshot && !Stream.Confirm(Oracle, Version));
		MAHO_TEST_CHECK(Context, Stream.Confirm(Reader, Version) && Reference.Confirm(Oracle, Version));
		std::printf("publication %u: tasks %llu / 3, cached producers %zu, values %d %d\n", Version,
			static_cast<unsigned long long>(Stream.Last().CpuTasks), Stream.Last().ReusedTasks, First, Second);
	};

	Compare(1, 3, 26, 22);
	Compare(2, 0, 26, 22);
	++R.Values[1].Version;
	++R.Values[5].Version;
	R.Sources[1] = Number(1, 30);
	Compare(3, 1, 38, 22);
	++R.Values[2].Version; // relation rebound to an equal value, output ids unchanged
	Compare(4, 2, 38, 22);
	R.Tasks[0].Parameters[0] = std::byte{ 2 };
	++R.Values[4].Version;
	++R.Values[6].Version;
	bFail = true;
	MAHO_TEST_REQUIRE(Context, Stream.Submit(Graphs, 5, R).Admission == EComputeAdmission::Accepted);
	Host->Drain();
	MAHO_TEST_CHECK(Context, Stream.Last().Status == EComputeStatus::Failed && !Stream.Read(Reader).Snapshot);
	bFail = false;
	Compare(5, 2, 38, 23);
	Compare(6, 0, 38, 23);
	R.Tasks[0].bReusable = false;
	Compare(7, 2, 38, 23);
	Compare(8, 2, 38, 23);
	R.Tasks[0].bReusable = true;
	++R.Implementations[0].Revision;
	Compare(9, 3, 38, 23);
	MAHO_TEST_CHECK(Context, Stream.ForgetProof());
	Compare(10, 3, 38, 23);
	Compare(11, 0, 38, 23);
	R.MaxBytes = 1;
	MAHO_TEST_CHECK(Context, Stream.Submit(Graphs, 12, R).Error == EGraphError::Budget);

	// The normal plan shares representation P between both kernels and extracts A in H.
	// When A is reused in H and B is dirty, B must use a different implementation.
	// Never ascribe the cold B implementation to that result at the next publication.
	const FGraphFormat P{ 2, sizeof(int), {}, 0 };
	R.MaxBytes = KGraphUnlimited;
	R.Tasks = { { 1, 1, { 0, 2 }, { 4 }, { std::byte{ 1 } }, {}, true },
		{ 2, 1, { 4, 3 }, { 6 }, { std::byte{ 2 } }, {}, true } };
	R.Targets = { { 4, HostFormat }, { 6, HostFormat } };
	auto A = Add(Prepared, bFail);
	A.Cost = 10;
	A.Outputs[0].Format = P;
	auto Cold = Add(Prepared, bFail);
	Cold.Operation = 2;
	Cold.Inputs[0].Format = P;
	auto Warm = Add(Prepared, bFail);
	Warm.Operation = 2;
	Warm.Revision = 2;
	Warm.Cost = 5;
	FGraphImplementation Extract;
	Extract.Revision = 1;
	Extract.Execution = EGraphExecution::Transfer;
	Extract.Inputs = { { 1, P } };
	Extract.Outputs = { { 1, HostFormat } };
	Extract.Prepare = [](const auto&, std::span<const FGraphReplica> Inputs, std::span<const FGraphTarget> Outputs)
	{
		FGraphWork Work;
		Work.Outputs.push_back(Number(Outputs[0].Value, **Inputs[0].Storage.Get<FNumber>()));
		return Work;
	};
	R.Implementations = { A, Cold, Warm, Extract };
	for (unsigned V : { 12u, 13u, 14u, 15u })
	{
		if (V == 13) { ++R.Values[3].Version; }
		MAHO_TEST_REQUIRE(Context, Stream.Submit(Graphs, V, R).Admission == EComputeAdmission::Accepted);
		Host->Drain();
		const auto Item = Stream.Read(Reader);
		MAHO_TEST_REQUIRE(Context, Item.Snapshot && ReadItem(Item, 0) == 15 && ReadItem(Item, 1) == 23);
		MAHO_TEST_CHECK(Context, Stream.Confirm(Reader, V));
		MAHO_TEST_CHECK(Context, Stream.Last().CpuTasks == (V == 15 ? 0u : V == 13 ? 1u : 2u));
		MAHO_TEST_CHECK(Context, Stream.Last().Transfers == (V == 12 || V == 14 ? 1u : 0u));
	}
	// The same rebind is cheaper to rebuild when A costs zero. Both targets remain
	// reusable on the following publication, where both plans again cost zero.
	R.Implementations[0].Cost = 0;
	++R.Values[3].Version;
	for (unsigned V : { 16u, 17u })
	{
		MAHO_TEST_REQUIRE(Context, Stream.Submit(Graphs, V, R).Admission == EComputeAdmission::Accepted);
		Host->Drain();
		const auto Item = Stream.Read(Reader);
		MAHO_TEST_REQUIRE(Context, Item.Snapshot && ReadItem(Item, 0) == 15 && ReadItem(Item, 1) == 23);
		MAHO_TEST_CHECK(Context, Stream.Confirm(Reader, V));
		MAHO_TEST_CHECK(Context, Stream.Last().CpuTasks == (V == 16 ? 2u : 0u));
		MAHO_TEST_CHECK(Context, Stream.Last().Transfers == (V == 16 ? 1u : 0u));
		MAHO_TEST_CHECK(Context, Stream.Last().ReusedTasks == (V == 16 ? 0u : 2u));
	}
}

} // namespace

MAHO_TEST_CASE("Runtime.ComputeHistory", History)
MAHO_TEST_CASE("Runtime.ComputeIncremental", Incremental)
