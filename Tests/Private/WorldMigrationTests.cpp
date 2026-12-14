/// @file Fixed-step migration and sparse cost against a rebuilt spatial scene.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/WorldMigration.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using E = EMigrationStatusType;
using FContext = Test::FCaseContext;
using FMigration = FWorldMigration3d;
using FTicket = FMigration::FTicket;
using FShape = Simulation::FSpatialShape;
using FClock = std::chrono::steady_clock;
constexpr FEntityGuid KWorld{ 19, 55 };
constexpr FWorldCell3d KLeft{ -1, 0, 0 };
constexpr FWorldCell3d KCenter{ 0, 0, 0 };
constexpr FBox3d KOffset{ { -0.25, -0.25, -0.25 }, { 0.25, 0.25, 0.25 } };

struct FSource final : IStreamSource3d
{
	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte>, const std::atomic<bool>&) const override
	{
		std::ranges::fill(Output, static_cast<std::byte>(Ticket.Request));
		return { Ticket, Output.size() };
	}
};

FBox3d Bounds(FVec3d P)
{
	return { P + KOffset.Min, P + KOffset.Max };
}

FShape Box(FEntityGuid Id, FVec3d P)
{
	const auto B = Bounds(P);
	return FShape::Box(Id, FWorldOriginState{}.ToRelativeFloat(B.Min), FWorldOriginState{}.ToRelativeFloat(B.Max));
}

FEntityGuid Id(std::size_t N) { return { 1, N + 1 }; }

struct FScene
{
	IGameWorld& World;
	IECSRegistry& Registry;
	FWorldStreaming3d Stream;
	FSpatialSaveDirectory Save{ KWorld };
	FWorldObjects Objects;
	FWorldActivity3d Activity;
	Simulation::FSpatialIndex Index;
	FMigration::FProxies Proxies;
	FMigration Migration;
	std::vector<FSpatialObjectState> Values;
	std::vector<FEntity> Roots;
	std::vector<FShape> Shapes;
	std::size_t System{};

	FScene(IGameWorld& InWorld, FWorkerPool& Pool)
		: World(InWorld), Registry(*InWorld.GetRegistry()), Stream(Pool, KWorld, {}, { 128, 16, 64, 2 }),
		  Activity(KWorld, Registry), Migration(World, Objects, Stream, Save, Activity, Index, Proxies, {})
	{
		Registry.Clear();
		Registry.BeginFrame(1);
	}

	bool Load(std::uint64_t Step)
	{
		using S = EStreamResultType;
		const std::array Region{ FStreamRegion3d{ { { -255, 1, 1 }, { 511, 1, 1 } } } };
		return Stream.Request(Step, Region) == S::Accepted && Stream.Wait() == S::Ready
			&& Stream.Commit(Step) == S::Committed;
	}

	bool Add(FVec3d P, bool Extra = false)
	{
		auto& Row = Values.emplace_back();
		Row.Id = Id(Values.size() - 1);
		Row.Position = P;
		if (!TryWorldCell({}, P, Row.Cell)) { return false; }
		const auto Make = [&](FVec3d Position)
		{
			return World.CreateEntity(FTransformComponent{ FWorldOriginState{}.ToRelativeFloat(Position) });
		};
		const auto Root = Make(P);
		Roots.push_back(Root);
		std::vector<FEntity> Parts{ Root };
		if (Extra)
		{
			auto Pose = Row.Pose();
			Pose.Position.Y += 2;
			Row.ExtraParts.push_back(Pose);
			Parts.push_back(Make(Pose.Position));
		}
		return Objects.Add(World, Row.Id, {}, std::move(Parts));
	}

	bool Attach(std::size_t Child, std::size_t Parent)
	{
		auto& C = Values.at(Child);
		const auto& P = Values.at(Parent);
		C.Parent = P.Id;
		C.Local.Position = FWorldOriginState{}.ToRelativeFloat(C.Position - P.Position);
		return Objects.Attach(World, Roots[Child], Roots[Parent], C.Local);
	}

	bool Start(bool Watch)
	{
		const auto Source = std::make_shared<FSource>();
		for (int X = -1; X <= 2; ++X)
		{
			const double Low = X * 256.0;
			if (!Stream.Register({ { X, 0, 0 }, { { Low, 0, 0 }, { Low + 256, 256, 256 } },
				0, { 1, 4, 0, Source, {} } })) { return false; }
		}
		if (!Load(1) || !Save.Apply(Values) || !Registry.ConfigureChanges(64)) { return false; }
		const auto Full = Save.BeginSave(ESpatialSaveType::Baseline);
		if (!Full || !Save.Acknowledge(Full)) { return false; }
		std::vector<FActivityCell3d> Cells;
		std::vector<FActivityMember3d> Members;
		for (const auto& Change : Stream.GetChanges())
		{
			Cells.push_back({ Change.Key, 0, Change.After.Request });
		}
		for (const auto& Row : Values)
		{
			const auto* Node = Objects.Find(Row.Id);
			const auto SourceCell = Stream.Acquire(Row.Cell);
			if (!SourceCell || !Node) { return false; }
			for (std::uint32_t Part = 0; Part < Node->Parts.size(); ++Part)
			{
				const auto P = Part ? Row.ExtraParts[Part - 1].Position : Row.Position;
				Shapes.emplace_back(Box(Row.Id, P)).Part = Part;
				Proxies.emplace(Simulation::FSpatialKey{ Row.Id, Part }, KOffset);
				Members.push_back({ Node->Parts[Part], Row.Cell, SourceCell->Ticket.Request, Bounds(P) });
			}
		}
		System = Activity.RegisterSystem(16, Watch ? 1 : 16);
		std::vector<FActivityInterest3d> Interests;
		if (Watch) { Interests.push_back({ System, FBox3d{ { -252, 1, 1 }, { -250, 3, 3 } } }); }
		return Index.BuildScene(KWorld, Shapes, {}, {})
			&& Activity.Publish({ KWorld, 1, 1, Cells, Members, Interests }, Stream.GetPartition()) == EActivityStatusType::Ready;
	}

	FMigrationCommand3d Move(std::size_t N, double X) const
	{
		auto P = Values[N].Position;
		P.X = X;
		return { Id(N), Roots[N], P };
	}

	FMigrationCommand3d Destroy(std::size_t N) const { return { Id(N), Roots[N], {} }; }

	bool At(std::size_t N, double X) const
	{
		const auto Row = Save.Find(Id(N));
		const auto* T = std::as_const(Registry).GetComponent<FTransformComponent>(Roots[N]);
		FWorldCell3d Cell;
		const auto P = Move(N, X).Destination.value();
		if (!Row || Row->Position != P || !T || T->Position.X != X || !TryWorldCell({}, P, Cell)
			|| Row->Cell != Cell || Objects.Find(Roots[N]) != Objects.Find(Id(N))
			|| !Activity.Matches({ Roots[N], Cell, Stream.Acquire(Cell)->Ticket.Request, Bounds(P) }))
		{
			return false;
		}
		Simulation::FSpatialQuery Query;
		Query.Start = T->Position;
		Query.End = T->Position;
		Query.RequiredRevision = Save.Revision();
		const auto Hit = Index.Sweep(Query);
		return Hit.bValid && Hit.bHit && Hit.Id == Id(N) && Activity.GetRevision() == Save.Revision();
	}
};

void CheckGraph(FContext& Context, IGameWorld& World, FWorkerPool& Pool)
{
	FScene S(World, Pool);
	for (const double X : { 5, 262, 272, -251, 43, 47, 58 })
	{
		MAHO_TEST_REQUIRE(Context, S.Add({ X, 2, 2 }, X == 5));
	}
	MAHO_TEST_REQUIRE(Context, S.Attach(1, 0) && S.Attach(2, 1));
	S.Values[0].References = { Id(4) };
	S.Values[4].References = { Id(5) };
	S.Values[5].References = { Id(4) };
	S.Values[5].WeakReferences = { Id(6), Id(19) };
	MAHO_TEST_REQUIRE(Context, S.Start(true));
	const auto Before = S.Registry.ReadChanges({}).Upper;
	const auto Target = S.Activity.Resolve(S.Roots[3]);
	const auto Initial = S.Save.Find(Id(0));
	const auto Unchanged = [&]()
	{
		return S.Save.Find(Id(0)) == Initial && !S.Save.DirtyCount() && S.Save.Revision() == 1
			&& S.Activity.Resolve(S.Roots[3]) == Target && S.Activity.Backlog(S.System).Pending == 1
			&& S.Registry.ReadChanges(Before).Status == EChangeStatusType::Ready
			&& S.Registry.ReadChanges(Before).Upper == Before
			&& S.At(0, 5) && S.At(1, 262) && S.At(2, 272) && S.At(3, -251);
	};
	FTicket Old;
	const auto Capture = [&](auto Commands) { return S.Migration.Capture(Commands, Old); };
	MAHO_TEST_REQUIRE(Context, Unchanged());
	for (const auto X : { 260.0, 580.0, -0.125 })
	{
		const auto Result = Capture(std::array{ S.Move(0, X) });
		MAHO_TEST_REQUIRE_MSG(Context, Result == E::NotResident, std::format("x={} status={}", X, static_cast<int>(Result)));
	}
	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Move(0, 1), S.Move(1, 7) }) == E::Conflict);
	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Move(0, 2), S.Destroy(0) }) == E::Conflict);
	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Move(0, 9), S.Destroy(5) }) == E::InvalidClosure);
	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Move(2, 7) }) == E::Conflict && Unchanged());

	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Move(0, -251) }) == E::Ready
		&& S.Migration.Apply(Old, 1) == E::CapacityExceeded && Unchanged());
	MAHO_TEST_REQUIRE(Context, Capture(std::array{ S.Destroy(4), S.Move(3, 5) }) == E::Ready
		&& S.Migration.Apply(Old, 1) == E::InvalidClosure && Unchanged());
	const auto Commands = std::array{ S.Move(1, 6), S.Move(0, -251), S.Move(3, 5) };
	MAHO_TEST_REQUIRE(Context, Capture(Commands) == E::Ready && Old->Objects().size() == 6
		&& Old->PartsChanged() == 5 && !Old->Objects().contains(Id(6)));
	const auto Select = [] (const IECSRegistry&, FEntity) { return EEntityActivityType::OnChange; };
	MAHO_TEST_REQUIRE(Context, S.Activity.Prepare(S.System, Select) == EActiveSetStatusType::Ready
		&& S.Migration.Apply(Old, 1) == E::Busy && Unchanged());
	S.Activity.Cancel(S.System);
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Old, 2) == E::Stale && Unchanged());
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Old, 1) == E::Committed
		&& S.Migration.Apply(Old, 1) == E::Stale && S.Save.Revision() == 2 && S.Save.DirtyCount() == 4
		&& S.At(0, -251) && S.At(1, 6) && S.At(2, 16) && S.At(3, 5) && S.At(4, 43) && S.At(5, 47));
	const auto Window = S.Registry.ReadChanges(Before);
	MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready && Window.First.size() == 5
		&& Window.Upper.Revision == Before.Revision + 1 && !S.Activity.TryWake(S.System, Target)
		&& S.Activity.Prepare(S.System, Select) == EActiveSetStatusType::Ready
		&& S.Activity.Selection(S.System).size() == 1 && S.Activity.Selection(S.System)[0].Entity == S.Roots[0]
		&& S.Activity.Acknowledge(S.System));

	const auto& Reader = Old->Objects().at(Id(0));
	MAHO_TEST_REQUIRE(Context, Reader.State == Initial && Reader.State->Position.X == 5
		&& Reader.Source->Ticket.Key == KCenter && Reader.Target->Ticket.Key == KLeft
		&& Reader.Shapes.front().A.X == 4.75f && S.Save.Find(Id(0))->ExtraParts.front().Position.X == -251
		&& S.Save.Find(Id(0))->ExtraParts.front().Position.Y == 4);

	FTicket Removal;
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(std::array{ S.Destroy(0), S.Destroy(6), S.Move(1, 12) }, Removal)
		== E::Ready && S.Migration.Apply(Removal, 1) == E::Committed);
	MAHO_TEST_REQUIRE(Context, !S.Objects.Find(Id(0)) && !S.Objects.Find(S.Roots[0]) && !S.Save.Find(Id(0))
		&& !S.Activity.Resolve(S.Roots[0]).Binding && !S.Registry.IsAlive(S.Roots[0])
		&& S.At(1, 12) && S.At(2, 22) && !S.Objects.Find(Id(1))->Parent.IsValid()
		&& !S.Save.Find(Id(1))->Parent.IsValid() && S.Save.Find(Id(5))->WeakReferences.front() == Id(6)
		&& !S.Save.Find(Id(6)) && S.Save.Revision() == 3);
	MAHO_TEST_REQUIRE(Context, S.Index.ReadShapes(Id(0), {}) && S.Index.ReadShapes(Id(6), {}));
	const auto Delta = S.Save.BeginSave(ESpatialSaveType::Delta);
	MAHO_TEST_REQUIRE(Context, Delta && Delta->Revision == 3 && Delta->RecordCount == 5 && S.Save.Acknowledge(Delta));
	const auto Reused = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Reused.Index == S.Roots[6].Index && Reused != S.Roots[6]
		&& !S.Activity.Resolve(Reused).Binding && !S.Objects.Find(Reused)
		&& Removal->Objects().at(Id(6)).Parts.front() == S.Roots[6] && Reader.State == Initial);
}


void CheckExpired(FContext& Context, IGameWorld& World, FWorkerPool& Pool)
{
	FScene S(World, Pool);
	MAHO_TEST_REQUIRE(Context, S.Add({ 5, 2, 2 }) && S.Add({ 7, 2, 2 }) && S.Start(false));
	FTicket Ticket;
	const auto Commands = std::array{ S.Move(0, -7), S.Destroy(1) };
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(std::array{ S.Move(0, 5) }, Ticket) == E::NoChange && !Ticket);
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(Commands, Ticket) == E::Ready);

	FMigration Other(World, S.Objects, S.Stream, S.Save, S.Activity, S.Index, S.Proxies, { { 1, 2, 3 } });
	MAHO_TEST_REQUIRE(Context, Other.Apply(Ticket, 1) == E::Stale);
	MAHO_TEST_REQUIRE(Context, S.Registry.ConfigureChanges(2));
	const auto Before = S.Registry.ReadChanges({}).Upper;
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Ticket, 1) == E::CapacityExceeded && S.At(0, 5) && S.At(1, 7)
		&& S.Registry.ReadChanges(Before).Upper == Before && S.Save.DirtyCount() == 0);
	MAHO_TEST_REQUIRE(Context, S.Registry.ConfigureChanges(16));
	(void)S.Registry.GetComponent<FTransformComponent>(S.Roots[1]);
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Ticket, 1) == E::Busy
		&& S.Registry.ReadChanges({}).Status == EChangeStatusType::Pending
		&& S.Registry.PublishChanges() && S.At(0, 5) && S.At(1, 7));

	const auto Extra = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, S.Objects.Add(World, Id(2), {}, { Extra }) && S.Objects.Attach(World, Extra, S.Roots[0], {})
		&& S.Registry.PublishChanges());
	const auto Cursor = S.Registry.ReadChanges({}).Upper;
	FTicket Invalid;
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Ticket, 1) == E::Stale
		&& S.Migration.Capture(Commands, Invalid) == E::InvalidClosure
		&& S.Migration.Capture(std::array{ S.Destroy(0) }, Invalid) == E::InvalidClosure
		&& S.Objects.Find(Id(2))->Parent == Id(0) && S.Registry.ReadChanges(Cursor).Upper == Cursor
		&& S.At(0, 5) && S.At(1, 7) && S.Save.DirtyCount() == 0);
	MAHO_TEST_REQUIRE(Context, S.Objects.Destroy(World, Extra) && S.Registry.PublishChanges());

	// The logical row stays put while a part is replaced at the same slot.
	MAHO_TEST_REQUIRE(Context, S.Objects.Destroy(World, S.Roots[1]));
	const auto New = World.CreateEntity(FTransformComponent{ { 7, 2, 2 } });
	MAHO_TEST_REQUIRE(Context, New != S.Roots[1] && New.Index == S.Roots[1].Index
		&& S.Objects.Add(World, Id(1), {}, { New }) && S.Registry.PublishChanges());
	MAHO_TEST_REQUIRE(Context, S.Migration.Apply(Ticket, 1) == E::Stale && S.At(0, 5)
		&& S.Objects.Find(New)->Id == Id(1) && S.Registry.IsAlive(New) && !S.Save.DirtyCount());

	for (const auto Key : { KLeft, KCenter })
	{
		FTicket Pending;
		MAHO_TEST_REQUIRE(Context, S.Migration.Capture(std::array{ S.Move(0, -7) }, Pending) == E::Ready);
		const auto& Reader = Pending->Objects().at(Id(0));
		const auto Cell = Key == KLeft ? Reader.Target : Reader.Source;
		MAHO_TEST_REQUIRE(Context, S.Stream.UpdateContent(Key, { 2, 4, 0, std::make_shared<FSource>(), {} })
			&& S.Load(S.Stream.GetRevision() + 1));
		const auto Latest = S.Stream.Acquire(Key);
		MAHO_TEST_REQUIRE(Context, Latest && Latest->Ticket.Request != Cell->Ticket.Request
			&& Latest->Ticket.Version != Cell->Ticket.Version && !Cell->Bytes().empty()
			&& Cell->Bytes().front() == static_cast<std::byte>(Cell->Ticket.Request)
			&& S.Migration.Apply(Pending, 1) == E::Stale && S.Save.Revision() == 1
			&& !S.Save.DirtyCount() && S.Index.Revision() == 1 && S.Activity.GetRevision() == 1);
	}
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(std::array{ S.Move(0, 11) }, Invalid) == E::InvalidClosure);
}

void CheckProxy(FContext& Context, IGameWorld& World, FWorkerPool& Pool)
{
	FScene S(World, Pool);
	MAHO_TEST_REQUIRE(Context, S.Add({ 5, 2, 2 }) && S.Start(false));
	FTicket Ticket;
	const auto Commands = std::array{ S.Move(0, 3) };
	S.Shapes.push_back(Box(Id(0), { 6, 2, 2 }));
	S.Shapes.back().Part = 1;
	MAHO_TEST_REQUIRE(Context, S.Index.BuildScene(KWorld, S.Shapes, {}, {}, 2)
		&& S.Migration.Capture(Commands, Ticket) == E::InvalidShape && !Ticket);
	S.Shapes.pop_back();
	MAHO_TEST_REQUIRE(Context, S.Index.BuildScene(KWorld, S.Shapes, {}, {}, 3)
		&& S.Migration.Capture(Commands, Ticket) == E::Ready
		&& S.Migration.Apply(Ticket, 1) == E::Committed && S.At(0, 3) && S.Save.Revision() == 4);
}

void CheckReload(FContext& Context, IGameWorld& World, FWorkerPool& Pool)
{
	FScene S(World, Pool);
	MAHO_TEST_REQUIRE(Context, S.Add({ 5, 2, 2 }) && S.Start(false));
	FSpatialSaveDirectory Replay(KWorld);
	const auto Base = S.Save.BeginSave(ESpatialSaveType::Baseline);
	MAHO_TEST_REQUIRE(Context, Base && S.Save.Acknowledge(Base) && Replay.Restore(Base->Bytes));
	FTicket Old, Current;
	const auto Move = std::array{ S.Move(0, -7) };
	const auto OldTarget = S.Activity.Resolve(S.Roots[0]);
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(Move, Old) == E::Ready);
	MAHO_TEST_REQUIRE(Context, S.Stream.UpdateContent(KCenter, { 2, 4, 0, std::make_shared<FSource>(), {} })
		&& S.Load(2) && S.Stream.GetChanges().size() == 1);
	const auto Change = S.Stream.GetChanges().front();
	const std::array Cells{ FActivityCell3d{ KCenter, Change.Before.Request, Change.After.Request } };
	const std::array Rows{ FActivityMember3d{ S.Roots[0], KCenter, Change.After.Request,
		Bounds(S.Values[0].Position), Change.Before.Request } };
	S.Registry.BeginFrame(2);
	MAHO_TEST_REQUIRE(Context, S.Activity.Publish({ KWorld, 2, 2, Cells, Rows }, S.Stream.GetPartition())
		== EActivityStatusType::Ready && !S.Activity.TryWake(S.System, OldTarget)
		&& S.Migration.Apply(Old, 2) == E::Stale && S.Migration.Capture(Move, Current) == E::Ready);
	MAHO_TEST_REQUIRE(Context, S.Activity.Publish({ KWorld, 3, 2 }, S.Stream.GetPartition()) == EActivityStatusType::Ready
		&& S.Migration.Apply(Current, 2) == E::Stale && S.Save.Revision() == 1 && S.Index.Revision() == 1);
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(Move, Current) == E::Ready && Current->Revision() == 3
		&& S.Migration.Apply(Current, 2) == E::Committed && S.At(0, -7) && S.Save.Revision() == 4
		&& Old->Objects().at(Id(0)).Source->Ticket == Change.Before);
	const auto Delta = S.Save.BeginSave(ESpatialSaveType::Delta);
	MAHO_TEST_REQUIRE(Context, Delta && Delta->Revision == 4 && Delta->RecordCount == 1
		&& S.Save.Acknowledge(Delta) && !S.Save.DirtyCount() && Replay.Restore(Delta->Bytes)
		&& Replay.Revision() == 4 && *Replay.Find(Id(0)) == *S.Save.Find(Id(0)));
	MAHO_TEST_REQUIRE(Context, S.Migration.Capture(std::array{ S.Move(0, -9) }, Current) == E::Ready
		&& S.Migration.Apply(Current, 2) == E::Committed && S.At(0, -9));
	const auto Later = S.Save.BeginSave(ESpatialSaveType::Delta);
	MAHO_TEST_REQUIRE(Context, Later && S.Save.Acknowledge(Later) && Replay.Restore(Later->Bytes)
		&& Replay.Revision() == 5 && *Replay.Find(Id(0)) == *S.Save.Find(Id(0)));

	FSpatialSaveDirectory::FBatch Batch;
	MAHO_TEST_REQUIRE(Context, Replay.Prepare(S.Values, {}, Batch) && !Replay.Commit(Batch, 0)
		&& !Replay.Commit(Batch, 5) && Replay.Revision() == 5 && !Replay.DirtyCount()
		&& Replay.Commit(Batch) && Replay.Revision() == 6);
	MAHO_TEST_REQUIRE(Context, S.Activity.Publish({ KWorld, (std::numeric_limits<std::uint64_t>::max)(), 2 },
		S.Stream.GetPartition()) == EActivityStatusType::Ready && S.Migration.Capture(Move, Current) == E::Ready
		&& S.Migration.Apply(Current, 2) == E::CapacityExceeded && S.Save.Revision() == 5
		&& S.Index.Revision() == 5 && !S.Save.DirtyCount());
}

void Measure(FContext& Context, IGameWorld& World, FWorkerPool& Pool, std::size_t Count)
{
	FScene S(World, Pool);
	S.Values.reserve(Count);
	for (std::size_t I = 0; I < Count; ++I)
	{
		MAHO_TEST_REQUIRE(Context, S.Add({ static_cast<double>((I % 100) + 1),
			static_cast<double>(((I / 100) % 100) + 1), static_cast<double>((I / 10000) + 1) }));
	}
	MAHO_TEST_REQUIRE(Context, S.Start(false));
	constexpr std::size_t KSamples = 100;
	constexpr std::size_t KMoves = 10;
	Simulation::FSpatialIndex Reference;
	std::array<FMigrationCommand3d, KMoves> Commands;
	std::array<std::uint64_t, KSamples> Sparse{}, Rebuilt{};
	std::uint64_t Allocations{}, RebuildAllocations{}, TicketBytes{};
	const auto Ns = [](auto Start)
	{
		return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Start).count());
	};
	for (std::size_t Step = 1; Step <= KSamples + 2; ++Step)
	{
		S.Registry.BeginFrame(Step);
		const auto Revision = Step + 1;
		for (std::size_t M = 0; M < KMoves; ++M)
		{
			const auto N = M * (Count / KMoves) + M;
			const auto X = S.Values[N].Position.X - (Step % 2 ? 256 : 0);
			Commands[M] = S.Move(N, X);
			S.Shapes[N] = Box(Id(N), *Commands[M].Destination);
		}

		FTicket Ticket;
		const auto Incremental = [&]()
		{
			const auto Before = FMemory::CaptureSnapshot();
			const auto Start = FClock::now();
			if (S.Migration.Capture(Commands, Ticket) != E::Ready) { return false; }
			const auto Captured = FMemory::CaptureSnapshot();
			if (S.Migration.Apply(Ticket, Step) != E::Committed) { return false; }
			const auto Elapsed = Ns(Start);
			if (Step > 2)
			{
				Sparse[Step - 3] = Elapsed;
				Allocations += FMemory::CaptureSnapshot().TotalAllocCount - Before.TotalAllocCount;
				TicketBytes += Captured.TotalCurrentBytes - Before.TotalCurrentBytes;
			}
			return true;
		};
		const auto Full = [&]()
		{
			const auto Before = FMemory::CaptureSnapshot();
			const auto Start = FClock::now();
			if (!Reference.BuildScene(KWorld, S.Shapes, {}, {}, Revision)) { return false; }
			const auto Elapsed = Ns(Start);
			if (Step > 2)
			{
				Rebuilt[Step - 3] = Elapsed;
				RebuildAllocations += FMemory::CaptureSnapshot().TotalAllocCount - Before.TotalAllocCount;
			}
			return true;
		};
		MAHO_TEST_REQUIRE(Context, Step % 2 ? (Incremental() && Full()) : (Full() && Incremental()));
		MAHO_TEST_REQUIRE(Context, Ticket->Objects().size() == KMoves && Ticket->EdgesVisited() == 0
			&& Ticket->PartsChanged() == KMoves && S.Activity.GetWork().MembersTested == KMoves
			&& S.Save.Revision() == Revision && S.Save.DirtyCount() == (Step % 2 ? KMoves : 0));
		for (const auto& Command : Commands)
		{
			const auto N = Command.Id.Low - 1;
			MAHO_TEST_REQUIRE(Context, S.At(N, Command.Destination->X));
			for (const auto Shift : { 0, -256 })
			{
				auto Point = S.Values[N].Position;
				Point.X += Shift;
				Simulation::FSpatialQuery Query;
				Query.Start = Query.End = FWorldOriginState{}.ToRelativeFloat(Point);
				Query.RequiredRevision = Revision;
				const auto Hit = S.Index.Sweep(Query);
				const auto Control = Reference.Sweep(Query);
				MAHO_TEST_REQUIRE(Context, Hit.bValid && Control.bValid && Hit.bHit == Control.bHit
					&& Hit.Id == Control.Id && Hit.bHit == (Point == *Command.Destination));
			}
		}
		std::size_t Seen{};
		bool Same = true;
		S.Index.ForEachLoaded([&](const FShape& Shape)
		{
			const auto& Expected = S.Shapes.at(Seen++);
			Same &= Shape.Id == Expected.Id && Shape.Part == Expected.Part
				&& FSpatialPartPose::Equal(Shape.A, Expected.A) && FSpatialPartPose::Equal(Shape.B, Expected.B);
		}, [&](auto, auto) { Same = false; });
		MAHO_TEST_REQUIRE(Context, Same && Seen == Count);
	}
	std::ranges::sort(Sparse);
	std::ranges::sort(Rebuilt);
	Context.Report(std::format("migrationBench n={} moves={} samples={} sparseMeanNs={} sparseP99Ns={} sparseMaxNs={} "
		"sparseAllocs={} ticketBytes={} rebuildMeanNs={} rebuildP99Ns={} rebuildMaxNs={} rebuildAllocs={} processPeak={}",
		Count, KMoves, KSamples,
		std::accumulate(Sparse.begin(), Sparse.end(), std::uint64_t{}) / KSamples, Sparse[98], Sparse.back(),
		Allocations / KSamples, TicketBytes / KSamples,
		std::accumulate(Rebuilt.begin(), Rebuilt.end(), std::uint64_t{}) / KSamples, Rebuilt[98], Rebuilt.back(),
		RebuildAllocations / KSamples, FMemory::CaptureSnapshot().TotalPeakBytes));
}

void CheckMigration(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, Pool && World);
	CheckGraph(Context, *World, *Pool);
	if (!Context.IsAborted()) { CheckExpired(Context, *World, *Pool); }
	if (!Context.IsAborted()) { CheckProxy(Context, *World, *Pool); }
	if (!Context.IsAborted()) { CheckReload(Context, *World, *Pool); }
	for (const auto Count : { 10000u, 100000u })
	{
		if (!Context.IsAborted()) { Measure(Context, *World, *Pool, Count); }
	}
}
} // namespace

MAHO_TEST_CASE("World.Migration", CheckMigration)
