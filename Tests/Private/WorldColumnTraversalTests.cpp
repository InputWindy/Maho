/// @file Typed column ranges, exact write scope and outer task dependencies.
#include "TestFramework.h"

#include <Core/Task/TaskTrace.h>
#include <ECS/EntityColumns.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <latch>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
struct FPosition { int X; };
struct FVelocity { int Delta; };
struct FCounter { int Value; };
struct FSignal { int Value; };
struct FRequired {};
struct FAlpha {};
struct FBeta {};
struct FBlocked {};

template <typename... Ts>
concept CCanBind = requires { typename TEntityColumns<Ts...>; };
static_assert(!CCanBind<> && !CCanBind<TRead<FBlocked>>);
static_assert(!CCanBind<TRead<FPosition>, TWrite<FPosition>>);
static_assert(!CCanBind<TWrite<FPosition>, TWrite<FPosition>>);

using FMotion = TEntityColumns<TWrite<FPosition>, TRead<FVelocity>>;
using FContext = Test::FCaseContext;

void CheckRanges(FContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(1);
	auto Query = Registry.Query().WithAll<FRequired>().WithAny<FAlpha, FBeta>().WithNone<FBlocked>()
		.WithChanged<FSignal>(1);
	TEntityColumns<TWrite<FPosition>, TRead<FVelocity>, TWrite<FCounter>> Plan(Query);
	Plan.Reserve(16, 7);
	const auto Unexpected = [&](auto...) { MAHO_TEST_CHECK(Context, false); };
	MAHO_TEST_REQUIRE(Context, Plan.ForEachChunk(Unexpected));

	// Two matching chunks. Each of the remaining five violates a different requirement.
	std::vector<FEntity> Entities;
	const auto Add = [&](auto... Tags)
	{
		const auto Index = static_cast<int>(Entities.size());
		Entities.push_back(Registry.CreateEntity(FPosition{ Index }, FVelocity{ 100 + Index },
			FCounter{}, FSignal{}, Tags...));
	};
	for (int I = 0; I < 9; ++I)
	{
		Add(FRequired{}, FAlpha{});
	}
	for (int I = 0; I < 3; ++I)
	{
		Add(FRequired{}, FBeta{});
	}
	Add(FAlpha{});
	Add(FRequired{});
	Add(FRequired{}, FAlpha{}, FBlocked{});
	Add(FRequired{}, FAlpha{}, FBeta{}); // No signal change.
	Entities.push_back(Registry.CreateEntity(FPosition{ 16 }, FCounter{}, FSignal{}, FRequired{}, FAlpha{}));
	Registry.BeginFrame(2);
	for (std::size_t I = 0; I < Entities.size(); ++I)
	{
		MAHO_TEST_REQUIRE(Context, Entities[I].IsValid());
		if (I != 15)
		{
			auto* Signal = Registry.GetComponent<FSignal>(Entities[I]);
			MAHO_TEST_REQUIRE(Context, Signal);
			++Signal->Value;
		}
	}

	Registry.BeginFrame(3);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(64));
	const auto Start = Registry.ReadChanges({}).Upper;
	std::vector<FActiveEntity> Input;
	for (auto I : { 10, 8, 2, 9, 11, 3, 6, 1, 2, 12, 13, 14, 15, 16 })
	{
		Input.push_back({ Entities[I], {} });
	}
	Input.push_back({});
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected({}, Unexpected) && Plan.Stats().Rows == 0);
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(std::span(Input).subspan(9), Unexpected));
	MAHO_TEST_CHECK(Context, Plan.Stats().BoundChunks == 0 && Plan.Stats().Ranges == 0);
	MAHO_TEST_CHECK(Context, Registry.ReadChanges(Start).Status == EChangeStatusType::Ready
		&& Registry.Query().WithChanged<FPosition>(2).Count() == 0);

	std::vector<std::size_t> Lengths;
	const auto Caller = std::this_thread::get_id();
	const auto Integrate = [&](FEntityChunkInfo Info, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V,
		TWriteSpan<FCounter> Counts)
	{
		MAHO_TEST_REQUIRE(Context, Caller == std::this_thread::get_id() && Info.Count() > 0
			&& Info.Count() == P.size() && P.size() == V.size() && V.size() == Counts.size());
		MAHO_TEST_CHECK(Context, !Plan.ForEachChunk(Unexpected) && !Plan.ForEachSelected(Input, Unexpected));
		Lengths.push_back(Info.Count());
		for (std::size_t I = 0; I < Info.Count(); ++I)
		{
			FChangeLocation Location{};
			MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Info.Entities[I], Location)
				&& Location.ArchetypeId == Info.ArchetypeId);
			const auto Id = static_cast<std::size_t>(P[I].X);
			MAHO_TEST_REQUIRE(Context, Id < Entities.size() && Entities[Id] == Info.Entities[I]
				&& V[I].Delta == 100 + P[I].X);
			P[I].X += V[I].Delta;
			++Counts[I].Value;
		}
	};
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(Input, Integrate));
	const auto& Stats = Plan.Stats();
	MAHO_TEST_CHECK(Context, Stats.InputRows == Input.size() && Stats.LocatedRows == Input.size() - 1
		&& Stats.CandidateChunks == 7 && Stats.BoundChunks == 2 && Stats.Ranges == 4 && Stats.Rows == 8);
	std::sort(Lengths.begin(), Lengths.end());
	MAHO_TEST_CHECK(Context, Lengths == std::vector<std::size_t>({ 1, 1, 3, 3 }));
	MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FPosition>(2).Count() == 12
		&& Registry.Query().WithChanged<FCounter>(2).Count() == 12
		&& Registry.Query().WithChanged<FVelocity>(2).Count() == 0);
	MAHO_TEST_REQUIRE(Context, Registry.ReadChanges(Start).Status == EChangeStatusType::Pending
		&& Registry.PublishChanges());

	// Both writes publish five individual identities and one whole chunk, independent of order.
	const auto Window = Registry.ReadChanges(Start);
	MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready
		&& Window.First.size() + Window.Second.size() == 12);
	std::array<unsigned, 9> Individual{};
	unsigned Whole = 0;
	for (const auto Segment : { Window.First, Window.Second })
	{
		for (const auto& Change : Segment)
		{
			const unsigned Bit = Change.Component == TypeToken<FPosition>() ? 1u : 2u;
			MAHO_TEST_REQUIRE(Context, Bit == 1u || Change.Component == TypeToken<FCounter>());
			if (Change.Type == EEntityChangeType::ColumnIntent)
			{
				const auto All = Registry.ResolveChangedChunk(Window.Upper, Change.After);
				MAHO_TEST_REQUIRE(Context, std::ranges::equal(All, std::span(Entities).subspan(9, 3)));
				Whole |= Bit;
			}
			else
			{
				FChangeLocation Location{};
				MAHO_TEST_REQUIRE(Context, Change.Type == EEntityChangeType::WriteIntent
					&& Registry.LocateEntity(Change.Entity, Location) && Location.RowIndex < Individual.size()
					&& Change.Entity == Entities[Location.RowIndex] && Location.RowIndex == Change.After.RowIndex
					&& Location.ArchetypeId == Change.After.ArchetypeId && Location.ChunkIndex == Change.After.ChunkIndex);
				Individual[Location.RowIndex] |= Bit;
			}
		}
	}
	MAHO_TEST_CHECK(Context, Whole == 3);
	const auto& Read = std::as_const(Registry);
	for (std::size_t I = 0; I < Entities.size(); ++I)
	{
		const bool Selected = (I >= 1 && I <= 3) || I == 6 || (I >= 8 && I <= 11);
		if (I < Individual.size())
		{
			MAHO_TEST_CHECK(Context, Individual[I] == (Selected ? 3u : 0u));
		}
		const auto* P = Read.GetComponent<FPosition>(Entities[I]);
		const auto* Counter = Read.GetComponent<FCounter>(Entities[I]);
		const int Index = static_cast<int>(I);
		MAHO_TEST_REQUIRE(Context, P && Counter && Counter->Value == static_cast<int>(Selected)
			&& P->X == (Selected ? 100 + 2 * Index : Index));
	}

	Registry.BeginFrame(4);
	TEntityColumns<TRead<FPosition>, TRead<FVelocity>> Observe(Query);
	std::size_t Seen = 0;
	const auto Count = [&](FEntityChunkInfo Info, TReadSpan<FPosition>, TReadSpan<FVelocity>) { Seen += Info.Count(); };
	MAHO_TEST_REQUIRE(Context, Observe.ForEachSelected(Input, Count) && Seen == 8);
	MAHO_TEST_REQUIRE(Context, Observe.ForEachChunk(Count) && Seen == 20 && Observe.Stats().Ranges == 2);
	MAHO_TEST_CHECK(Context, Registry.PublishChanges() && Registry.ReadChanges(Window.Upper).Upper == Window.Upper
		&& Registry.Query().WithChanged<FPosition>(3).Count() == 0);
	MAHO_TEST_REQUIRE(Context, Plan.ForEachChunk([](FEntityChunkInfo, TWriteSpan<FPosition>,
		TReadSpan<FVelocity>, TWriteSpan<FCounter>) {}));
	MAHO_TEST_CHECK(Context, Plan.Stats().Rows == 12 && Plan.Stats().Ranges == 2
		&& Registry.Query().WithChanged<FPosition>(3).Count() == 12 && Registry.PublishChanges());
	const auto Full = Registry.ReadChanges(Window.Upper);
	MAHO_TEST_REQUIRE(Context, Full.Status == EChangeStatusType::Ready && Full.First.size() + Full.Second.size() == 4);
	for (const auto Segment : { Full.First, Full.Second })
	{
		for (const auto& Change : Segment)
		{
			MAHO_TEST_CHECK(Context, Change.Type == EEntityChangeType::ColumnIntent);
		}
	}
}

void CheckLifetime(FContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(1);
	std::array<FEntity, 6> Entities{};
	for (auto& Entity : Entities)
	{
		Entity = Registry.CreateEntity(FPosition{}, FVelocity{ 2 });
		MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	}
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(32));
	FMotion Plan(Registry.Query().WithNone<FBlocked>());
	FEntityActiveSet Active(6, { TypeToken<FPosition>() });
	const auto Classify = [](const IECSRegistry&, FEntity) { return EEntityActivityType::OnChange; };
	MAHO_TEST_REQUIRE(Context, Active.Prepare(Registry, Classify) == EActiveSetStatusType::Ready);
	const auto Selection = Active.Selection();
	MAHO_TEST_REQUIRE(Context, Selection.size() == Entities.size());
	const std::vector<FActiveEntity> Saved(Selection.begin(), Selection.end());
	const auto Move = [](FEntityChunkInfo, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V)
	{
		for (std::size_t I = 0; I < P.size(); ++I)
		{
			P[I].X += V[I].Delta;
		}
	};
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(Selection, Move) && Plan.Stats().Ranges == 1
		&& Plan.Stats().Rows == 6 && Active.Acknowledge() && Registry.PublishChanges());

	// The original tail moves into the destroyed slot. Migration also invalidates the saved positions.
	MAHO_TEST_REQUIRE(Context, Registry.DestroyEntity(Entities[0]));
	const auto Replacement = Registry.CreateEntity(FPosition{}, FVelocity{ 8 });
	MAHO_TEST_REQUIRE(Context, Replacement.IsValid() && Replacement.Index == Entities[0].Index
		&& Replacement != Entities[0] && Registry.AddTag<FAlpha>(Entities[1])
		&& Registry.RemoveComponent<FVelocity>(Entities[2]) && Registry.AddTag<FBlocked>(Entities[3]));
	FChangeLocation Moved{};
	MAHO_TEST_REQUIRE(Context, Registry.LocateEntity(Entities[5], Moved) && Moved.RowIndex == 0);
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(Saved, Move) && Plan.Stats().LocatedRows == 5
		&& Plan.Stats().Rows == 3 && Plan.Stats().BoundChunks == 2);
	const auto& Read = std::as_const(Registry);
	const auto* NewPosition = Read.GetComponent<FPosition>(Replacement);
	MAHO_TEST_REQUIRE(Context, NewPosition && NewPosition->X == 0);
	for (std::size_t I = 1; I < Entities.size(); ++I)
	{
		const auto* Position = Read.GetComponent<FPosition>(Entities[I]);
		MAHO_TEST_REQUIRE(Context, Position && Position->X == ((I == 2 || I == 3) ? 2 : 4));
	}
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());

	// Failure releases the plan, keeping the issued intent and the write already performed.
	const auto Before = Registry.ReadChanges({}).Upper;
	const std::array Single{ FActiveEntity{ Replacement, {} } };
	struct FFailure {};
	bool Caught = false;
	try
	{
		(void)Plan.ForEachSelected(Single, [](FEntityChunkInfo, TWriteSpan<FPosition> P, TReadSpan<FVelocity>)
		{
			if (P.size() == 1 && ++P[0].X == 1)
			{
				throw FFailure{};
			}
		});
	}
	catch (const FFailure&)
	{
		Caught = true;
	}
	MAHO_TEST_REQUIRE(Context, Caught && NewPosition->X == 1 && Registry.PublishChanges());
	const auto Recovery = Registry.ReadChanges(Before);
	MAHO_TEST_REQUIRE(Context, Recovery.Status == EChangeStatusType::Ready && Recovery.First.size() == 1
		&& Recovery.Second.empty() && Recovery.First[0].Type == EEntityChangeType::WriteIntent
		&& Recovery.First[0].Entity == Replacement);
	MAHO_TEST_REQUIRE(Context, Plan.ForEachSelected(Single, Move) && NewPosition->X == 9);
	Registry.Clear();
	const auto Fresh = Registry.CreateEntity(FPosition{}, FVelocity{ 3 });
	MAHO_TEST_REQUIRE(Context, Fresh.IsValid() && Plan.ForEachSelected(Saved, Move) && Plan.Stats().Rows == 0);
	MAHO_TEST_REQUIRE(Context, Plan.ForEachChunk(Move) && Plan.Stats().Rows == 1);
	const auto* Position = Read.GetComponent<FPosition>(Fresh);
	MAHO_TEST_REQUIRE(Context, Position && Position->X == 3);
}

void CheckDependencies(FContext& Context, IECSRegistry& Registry, FTaskSystem& Tasks)
{
	Registry.BeginFrame(1);
	const auto Entity = Registry.CreateEntity(FPosition{ 4 }, FVelocity{ 5 }, FSignal{});
	MAHO_TEST_REQUIRE(Context, Entity.IsValid());
	Registry.BeginFrame(2);
	FMotion Motion(Registry.Query().WithChanged<FSignal>(1));
	auto* Signal = Registry.GetComponentLedgerToken<FSignal>();
	auto* Position = Registry.GetComponentLedgerToken<FPosition>();
	auto* Velocity = Registry.GetComponentLedgerToken<FVelocity>();
	MAHO_TEST_REQUIRE(Context, Signal && Position && Velocity);
	FTaskBuilder Check;
	Motion.DeclareClaims(Check);
	const auto HasClaim = [&](std::uint8_t* Token, EAccessMode Mode)
	{
		return std::ranges::any_of(Check.DeclaredClaims(), [&](const FAccessClaim& Claim)
		{
			return Claim.Mode == Mode && Claim.BeginAddr == reinterpret_cast<std::uintptr_t>(Token)
				&& Claim.EndAddr == Claim.BeginAddr + 1 && Claim.Region == TypeToken<TRegionId<std::uint8_t, void>>();
		});
	};
	MAHO_TEST_REQUIRE(Context, HasClaim(Signal, EAccessMode::Read) && HasClaim(Position, EAccessMode::Write)
		&& HasClaim(Velocity, EAccessMode::Read) && Check.DeclaredClaims().size() == 3);

	// The first task writes only the filter column. Hold it until submission is complete
	// so collection at setup time would miss this row. Only ledger claims order the tasks.
	std::latch Submitted(1);
	bool Changed = false;
	bool Applied = false;
	int Result = -1;
	const std::array Single{ FActiveEntity{ Entity, {} } };
	auto& Trace = GetTaskTrace();
	Trace.BeginCaptureWindow({});
	(void)Tasks.Advance(1);
	const auto First = Tasks.AddTask("Column.Signal", [&](FTaskBuilder& Builder)
	{
		(void)Builder.Write(*Signal);
		return [&]
		{
			Submitted.wait();
			if (auto* Value = Registry.GetComponent<FSignal>(Entity))
			{
				++Value->Value;
				Changed = true;
			}
		};
	});
	const auto Second = Tasks.AddTask("Column.Apply", [&](FTaskBuilder& Builder)
	{
		Motion.DeclareClaims(Builder);
		return [&]
		{
			Applied = Motion.ForEachSelected(Single, [](FEntityChunkInfo, TWriteSpan<FPosition> P, TReadSpan<FVelocity> V)
			{
				P[0].X += V[0].Delta;
			});
		};
	});
	const auto Third = Tasks.AddTask("Column.Read", [&](FTaskBuilder& Builder)
	{
		(void)Builder.Read(*Position);
		return [&]
		{
			if (const auto* Value = std::as_const(Registry).GetComponent<FPosition>(Entity))
			{
				Result = Value->X;
			}
		};
	});
	Submitted.count_down();
	Tasks.Wait();
	Trace.StopCaptureWindow();
	MAHO_TEST_REQUIRE(Context, First.IsValid() && Second.IsValid() && Third.IsValid()
		&& Changed && Applied && Motion.Stats().Rows == 1 && Result == 9);
	std::vector<FTaskTraceNodeRecord> Nodes;
	std::vector<FTaskTraceEdgeRecord> Edges;
	Trace.CopyNodeRecords(Nodes);
	Trace.CopyEdgeRecords(Edges);
	MAHO_TEST_REQUIRE(Context, !Trace.GetCaptureStatus().bTruncated && Nodes.size() == 3 && Edges.size() == 2);
	MAHO_TEST_CHECK(Context, Edges[0].FromId == Nodes[0].Id && Edges[0].ToId == Nodes[1].Id
		&& Edges[1].FromId == Nodes[1].Id && Edges[1].ToId == Nodes[2].Id);
}

void CheckColumnTraversal(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service && Runtime.GetTaskSystem());
	auto* Registry = Service->CreateRegistry("Columns");
	MAHO_TEST_REQUIRE(Context, Registry);
	CheckRanges(Context, *Registry);
	if (!Context.IsAborted())
	{
		Registry->Clear();
		CheckLifetime(Context, *Registry);
	}
	if (!Context.IsAborted())
	{
		Registry->Clear();
		CheckDependencies(Context, *Registry, *Runtime.GetTaskSystem());
	}
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.ColumnTraversal", CheckColumnTraversal)
