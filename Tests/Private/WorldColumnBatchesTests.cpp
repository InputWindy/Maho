/// @file Blocking ECS column batches, actual Core dependencies and publication order.
#include "TestFramework.h"

#include <Core/Task/TaskTrace.h>
#include <ECS/EntityBatches.h>
#include <ECS/EntityCommandBuffer.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <latch>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
struct FPosition { int X; };
struct FVelocity { int Delta; };
struct FSignal { int Value; };
template <int> struct FGroup {};
using FOutput = TWriteSpan<FPosition>;
using FInput = TReadSpan<FVelocity>;
using FMotion = TEntityBatches<TWrite<FPosition>, TRead<FVelocity>>;
using FReference = TEntityColumns<TWrite<FPosition>, TRead<FVelocity>>;
using FRows = std::array<FEntity, 30>;

void Integrate(FEntityChunkInfo Info, FOutput P, FInput V)
{
	for (std::size_t I = 0; I < Info.Count(); ++I)
	{
		P[I].X += V[I].Delta;
	}
}

void CheckDependencies(FContext& Context, IECSRegistry& Registry, const FRows& Rows)
{
	Registry.BeginFrame(2);
	FMotion Plan(Registry.Query().WithChanged<FSignal>(1));
	auto* Position = Registry.GetComponentLedgerToken<FPosition>();
	auto* Velocity = Registry.GetComponentLedgerToken<FVelocity>();
	auto* Signal = Registry.GetComponentLedgerToken<FSignal>();
	MAHO_TEST_REQUIRE(Context, Position && Velocity && Signal);

	// Keep the sole worker occupied. The queued writer can only run when the
	// submitting thread helps the graph. Filtering before Wait would see zero rows.
	struct FGate
	{
		std::latch Entered{ 1 };
		std::latch Release{ 1 };
	} Gate;
	FWorkerPool Pool(1);
	FTaskSystem Tasks(Pool);
	MAHO_TEST_REQUIRE(Context, !Plan.RunChunks(Tasks, "Unopened", {}, Integrate));
	Pool.Enqueue({ [](void* Data)
	{
		auto& G = *static_cast<FGate*>(Data);
		G.Entered.count_down();
		G.Release.wait();
	}, &Gate });
	Gate.Entered.wait();

	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	(void)Tasks.Advance(1);
	const auto Speed = Tasks.AddTask("Speed", [&](FTaskBuilder& Builder)
	{
		(void)Builder.Write(*Velocity);
		return [] {};
	});
	Tasks.Wait(Speed);
	const auto Writer = Tasks.AddTask("Signal", [&](FTaskBuilder& Builder)
	{
		(void)Builder.Write(*Signal);
		return [&]
		{
			for (const auto Entity : { Rows[0], Rows[6] })
			{
				if (auto* Value = Registry.GetComponent<FSignal>(Entity))
				{
					++Value->Value;
				}
			}
		};
	});
	const bool Applied = Plan.RunChunks(Tasks, "Motion", { 1, 2 }, Integrate, Writer);
	Gate.Release.count_down();
	int Result = -1;
	const auto Reader = Tasks.AddTask("ReadPosition", [&](FTaskBuilder& Builder)
	{
		(void)Builder.Read(*Position);
		return [&]
		{
			if (const auto* P = std::as_const(Registry).GetComponent<FPosition>(Rows[11]))
			{
				Result = P->X;
			}
		};
	});
	Tasks.Wait();
	Trace.StopCaptureWindow();
	MAHO_TEST_REQUIRE(Context, Speed.IsValid() && Writer.IsValid() && Reader.IsValid() && Applied
		&& Plan.Stats().Rows == 12 && Plan.Stats().Batches == 2 && Result == 12);

	std::vector<FTaskTraceNodeRecord> Nodes;
	std::vector<FTaskTraceEdgeRecord> Edges;
	std::vector<FTaskTraceSpanRecord> Spans;
	Trace.CopyNodeRecords(Nodes);
	Trace.CopyEdgeRecords(Edges);
	Trace.CopySpanRecords(Spans);
	MAHO_TEST_REQUIRE(Context, !Trace.GetCaptureStatus().bTruncated && Nodes.size() == 6 && Edges.size() == 7);
	const auto Edge = [&](std::size_t From, std::size_t To)
	{
		return std::ranges::any_of(Edges, [&](const auto& E)
		{
			return E.FromId == Nodes[From].Id && E.ToId == Nodes[To].Id;
		});
	};
	// Two column writers -> each work item -> one join -> subsequent position reader.
	MAHO_TEST_CHECK(Context, Edge(0, 2) && Edge(1, 2) && Edge(0, 3) && Edge(1, 3)
		&& Edge(2, 4) && Edge(3, 4) && Edge(4, 5));
	for (std::size_t I = 2; I <= 4; ++I)
	{
		MAHO_TEST_CHECK(Context, Nodes[I].Name == "Motion" && std::ranges::count_if(Spans, [&](const auto& Span)
		{
			return Span.Category == ETraceSpanCategoryType::Task && Span.Id == Nodes[I].Id;
		}) == 1);
	}
}

bool SameIntent(const FEntityChange& A, const FEntityChange& B)
{
	return A.Type == B.Type && A.Component == B.Component && A.Entity == B.Entity
		&& A.After.ArchetypeId == B.After.ArchetypeId && A.After.ChunkIndex == B.After.ChunkIndex
		&& A.After.RowIndex == B.After.RowIndex && A.bStartsBatch == B.bStartsBatch;
}

void CheckSelection(FContext& Context, IECSRegistry& Registry, FTaskSystem& Tasks, FRows& Rows)
{
	Registry.BeginFrame(3);
	(void)Tasks.Advance(1);
	std::vector<FActiveEntity> Input;
	for (std::size_t I = 0; I < Rows.size(); ++I)
	{
		if (I >= 24 || I % 6 < 2 || I % 6 == 5 || I == 3)
		{
			FChangeLocation Location{};
			MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Rows[I], Location));
			Input.push_back({ Rows[I], Location });
		}
	}
	// Recycle one selected identity and relocate the tail after saving its row.
	const auto Old = Rows[3];
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Old));
	Rows[3] = Registry.CreateEntity(FPosition{}, FVelocity{ 4 }, FSignal{}, FGroup<0>{});
	MAHO_TEST_REQUIRE(Context, Rows[3].IsValid() && Rows[3] != Old && Rows[3].Index == Old.Index);
	Input.push_back({ Rows[6], {} });
	Input.push_back({});
	std::ranges::reverse(Input);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(128));
	auto Cursor = Registry.ReadChanges({}).Upper;
	FMotion Plan(Registry.Query(), EColumnGroupingType::Bitmap);
	const auto Caller = std::this_thread::get_id();
	std::atomic<unsigned> Calls{};
	const auto Count = [&](FEntityChunkInfo, FOutput, FInput) { ++Calls; };
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	const bool BadRows = Plan.RunChunks(Tasks, "InvalidRows", { 0, 1 }, Count);
	const bool BadTasks = Plan.RunSelected(Tasks, "InvalidLimit", { 1, 0 }, Input, Count);
	bool Foreign = false;
	std::thread Other([&] { Foreign = Plan.RunChunks(Tasks, "Foreign", {}, Count); });
	Other.join();
	const bool Empty = Plan.RunSelected(Tasks, "Empty", { 1, 5 }, {}, Count);
	Trace.StopCaptureWindow();
	MAHO_TEST_REQUIRE(Context, !BadRows && !BadTasks && !Foreign && Empty && Calls == 0
		&& Plan.Stats().Rows == 0 && Plan.Stats().Batches == 0 && Plan.Stats().WorkerTasks == 0
		&& Plan.Stats().JoinTasks == 0 && Trace.GetCaptureStatus().NodeCount == 0
		&& Registry.ReadChanges(Cursor).Status == EChangeStatusType::Ready);

	FReference Sync(Registry.Query());
	MAHO_TEST_REQUIRE(Context, Sync.ForEachSelected(Input, Integrate) && Sync.Stats().Rows == 18
		&& Sync.Stats().BoundChunks == 5 && Sync.Stats().Ranges == 9 && Registry.PublishChanges());
	const auto Baseline = Registry.ReadChanges(Cursor);
	MAHO_TEST_REQUIRE(Context, Baseline.Status == EChangeStatusType::Ready);
	std::vector<FEntityChange> Expected(Baseline.First.begin(), Baseline.First.end());
	Expected.insert(Expected.end(), Baseline.Second.begin(), Baseline.Second.end());
	MAHO_TEST_REQUIRE(Context, Expected.size() == 13 && std::ranges::count(Expected,
		EEntityChangeType::WriteIntent, &FEntityChange::Type) == 12 && std::ranges::count(Expected,
		EEntityChangeType::ColumnIntent, &FEntityChange::Type) == 1);
	Cursor = Baseline.Upper;

	// Four partially selected blocks of three rows (two slices each), one full block.
	struct FCase { FColumnBatchPolicy Policy; std::size_t Batches; };
	const FCase Cases[] = {
		{ {}, 1 }, { { 18, 8 }, 1 }, { { 1, 3 }, 3 }, { { 7, 9 }, 2 }, { { 1, (std::numeric_limits<std::size_t>::max)() }, 5 }
	};
	int Steps = 1;
	for (const auto& Case : Cases)
	{
		std::atomic<unsigned> Violations{};
		const auto Move = [&](FEntityChunkInfo Info, FOutput P, FInput V)
		{
			if ((Case.Batches == 1 && Caller != std::this_thread::get_id())
				|| Plan.RunChunks(Tasks, "Nested", {}, Count)
				|| Plan.RunSelected(Tasks, "Nested", {}, Input, Count))
			{
				++Violations;
			}
			Integrate(Info, P, V);
		};
		FColumnBatchTimings Timings{};
		Trace.BeginCaptureWindow({});
		const bool Applied = Plan.RunSelected(Tasks, "Selected", Case.Policy, Input, Move, {}, &Timings);
		Trace.StopCaptureWindow();
		const auto& S = Plan.Stats();
		const auto Workers = Case.Batches == 1 ? 0u : Case.Batches;
		MAHO_TEST_REQUIRE(Context, Applied && Violations == 0 && Calls == 0 && S.Rows == 18
			&& S.BoundChunks == 5 && S.Ranges == 9 && S.Batches == Case.Batches
			&& S.WorkerTasks == Workers && S.JoinTasks == (Workers ? 1u : 0u) && S.ReservedBytes > 0
			&& Trace.GetCaptureStatus().NodeCount == Workers + S.JoinTasks);
		MAHO_TEST_CHECK(Context, Workers ? Timings.InlineNs == 0 : Timings.SubmitNs == 0 && Timings.WaitNs == 0);
		MAHO_TEST_REQUIRE(Context, Registry.ReadChanges(Cursor).Status == EChangeStatusType::Pending
			&& Registry.PublishChanges());
		const auto Window = Registry.ReadChanges(Cursor);
		MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready
			&& Window.First.size() + Window.Second.size() == Expected.size());
		std::size_t Index = 0;
		for (const auto Segment : { Window.First, Window.Second })
		{
			for (const auto& Intent : Segment)
			{
				MAHO_TEST_CHECK(Context, SameIntent(Expected[Index++], Intent));
			}
		}
		Cursor = Window.Upper;
		++Steps;
		for (std::size_t I = 0; I < Rows.size(); ++I)
		{
			const auto* P = std::as_const(Registry).GetComponent<FPosition>(Rows[I]);
			const bool Selected = I >= 24 || I % 6 < 2 || I % 6 == 5;
			const int Initial = I < 12 && I != 3 ? 1 : 0;
			MAHO_TEST_REQUIRE(Context, P && P->X == (Initial + (Selected ? Steps : 0)) * static_cast<int>(I + 1));
		}
	}
}

void CheckCompletion(FContext& Context, IECSRegistry& Registry, FTaskSystem& Tasks)
{
	Registry.BeginFrame(4);
	(void)Tasks.Advance(2);
	FMotion Plan(Registry.Query());
	FReference Sync(Registry.Query());
	std::vector<FEntity> Heads;
	std::vector<int> Values;
	MAHO_TEST_REQUIRE(Context, Sync.ForEachChunk([&](FEntityChunkInfo Info, FOutput P, FInput)
	{
		Heads.push_back(Info.Entities[0]);
		Values.push_back(P[0].X);
	}) && Heads.size() == 5 && Registry.PublishChanges());

	struct FFailure { FEntity Entity; };
	std::atomic<unsigned> Attempts{};
	const auto Fail = [&](FEntityChunkInfo Info, FOutput P, FInput)
	{
		++P[0].X;
		++Attempts;
		if (Info.Entities[0] != Heads.back())
		{
			throw FFailure{ Info.Entities[0] };
		}
	};
	for (const auto Limit : { 1u, 5u })
	{
		const auto Cursor = Registry.ReadChanges({}).Upper;
		Attempts = 0;
		FEntity Failed{};
		try
		{
			(void)Plan.RunChunks(Tasks, "Fail", { 1, Limit }, Fail);
		}
		catch (const FFailure& Error)
		{
			Failed = Error.Entity;
		}
		MAHO_TEST_REQUIRE(Context, Failed == Heads.front() && Attempts == Limit && Registry.PublishChanges());
		const auto Log = Registry.ReadChanges(Cursor);
		// Full-query binding publishes every matched column up front. An inline
		// exception stops immediately, whereas independent batches must all finish.
		MAHO_TEST_REQUIRE(Context, Log.Status == EChangeStatusType::Ready
			&& Log.First.size() + Log.Second.size() == Heads.size());
		for (std::size_t I = 0; I < Heads.size(); ++I)
		{
			Values[I] += (I < Limit ? 1 : 0);
			const auto* P = std::as_const(Registry).GetComponent<FPosition>(Heads[I]);
			MAHO_TEST_REQUIRE(Context, P && P->X == Values[I]);
		}
	}

	// Logical chunk slots, independent of worker identity. Playback is legal
	// only after all producers have relinquished their borrowed column slices.
	FEntityCommandBuffer Commands(Heads.size());
	std::atomic<unsigned> Recorded{};
	const auto Record = [&](FEntityChunkInfo Info, FOutput, FInput)
	{
		const auto Head = Info.Entities[0];
		const auto Slot = std::ranges::find(Heads, Head) - Heads.begin();
		if (Commands.AsParallelWriter(static_cast<std::size_t>(Slot)).DestroyEntity(Head))
		{
			++Recorded;
		}
	};
	MAHO_TEST_REQUIRE(Context, Plan.RunChunks(Tasks, "Deferred", { 1, 5 }, Record)
		&& Recorded == Heads.size() && Commands.CanPlayback() && Commands.CommandCount() == Heads.size());
	for (const auto Head : Heads)
	{
		MAHO_TEST_CHECK(Context, Registry.IsAlive(Head));
	}
	Registry.Playback(Commands);
	for (const auto Head : Heads)
	{
		MAHO_TEST_CHECK(Context, !Registry.IsAlive(Head));
	}
	MAHO_TEST_REQUIRE(Context, Plan.RunChunks(Tasks, "Rebound", { 1, 3 }, Integrate) && Plan.Stats().Rows == 25);
}

void CheckColumnBatches(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service && Runtime.GetTaskSystem());
	auto* Registry = Service->CreateRegistry("Batches");
	MAHO_TEST_REQUIRE(Context, Registry);
	Registry->BeginFrame(1);
	FRows Rows{};
	std::size_t Next = 0;
	const auto Add = [&](auto Group)
	{
		for (int I = 0; I < 6; ++I)
		{
			const FVelocity Speed{ static_cast<int>(Next + 1) };
			Rows[Next++] = Registry->CreateEntity(FPosition{}, Speed, FSignal{}, Group);
		}
	};
	Add(FGroup<0>{});
	Add(FGroup<1>{});
	Add(FGroup<2>{});
	Add(FGroup<3>{});
	Add(FGroup<4>{});
	MAHO_TEST_REQUIRE(Context, std::ranges::all_of(Rows, [](FEntity E) { return E.IsValid(); }));
	CheckDependencies(Context, *Registry, Rows);
	if (!Context.IsAborted())
	{
		CheckSelection(Context, *Registry, *Runtime.GetTaskSystem(), Rows);
	}
	if (!Context.IsAborted())
	{
		CheckCompletion(Context, *Registry, *Runtime.GetTaskSystem());
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.ColumnBatches", CheckColumnBatches)
