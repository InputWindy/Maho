/// @file CPU simulation with the real GameWorld task graph, async stream and catalog.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SceneStep3d.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <format>
#include <stdexcept>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = ESceneStepType;
using S = EStreamResultType;
constexpr double KDelta = 1.0 / 60.0;
constexpr FEntityGuid KWorld{ 53, 1 }, KStreamed{ 53, 2 }, KLocal{ 53, 3 };
constexpr FWorldCell3d KCell{ 0, 0, 5 };
constexpr auto KCollision = EProxyType::Collision;
constexpr FStreamBudget3d KBudget{ 16, 4, 8, 2, 0 };

FSpatialRequest Ray(float X)
{
	FSpatialRequest Request;
	Request.Query.Start = { X, 0, -2 };
	Request.Query.End = { X, 0, 2 };
	return Request;
}

struct FSource final : IStreamSource3d
{
	std::atomic<bool> Open{};

	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte>, const std::atomic<bool>& Cancelled) const override
	{
		while (!Open.load() && !Cancelled.load()) { std::this_thread::yield(); }
		if (Cancelled.load() || Ticket.Version == 2 || Output.size() != 1) { return {}; }
		Output[0] = static_cast<std::byte>(Ticket.Version * 12);
		return { Ticket, 1 };
	}
};

struct FDecoder final : ISceneDecoder3d
{
	FProxySetHandle Set{};
	bool Reject{}, Throw{};
	std::size_t Calls{};

	bool Decode(const FStreamPayload3d& Payload, std::vector<FSceneSpawn3d>& Out) override
	{
		++Calls;
		if (!Out.empty() || Payload.Bytes().size() != 1) { return false; }
		auto& Item = Out.emplace_back();
		Item.Id = KStreamed;
		Item.Position.X = std::to_integer<unsigned>(Payload.Bytes().front());
		Item.Collision = FCollisionProxy{ Set, KCameraChannel };
		Item.Source.Request = 123; // Must be replaced by the actual ticket.
		if (Throw) { throw std::runtime_error("invalid bytes"); }
		return !Reject;
	}
};

struct FProbe final : IGameWorldSystem
{
	FEntity Target{};
	std::size_t Submissions{}, Executions{};
	FFrameAdvance Last{};
	double Delta{};
	bool Corrupt{}, Throw{};

	std::string_view GetName() const noexcept override { return "SceneStepProbe"; }

	void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance& Adv, double Dt) override
	{
		++Submissions;
		Last = Adv;
		Delta = Dt;
		// Acquire the journaled write intent on the submit thread. The task
		// only mutates the declared column and its own counter.
		auto* Column = Target.IsValid() ? World.GetComponent<FCollisionProxy>(Target) : nullptr;
		(void)Tasks.AddTask("SceneStepProbe", [&](FTaskBuilder& Builder)
		{
			(void)Builder.Write(Executions);
			if (Column) { (void)Builder.Write(*World.GetComponentLedgerToken<FCollisionProxy>()); }
			return [this, Column, Invalidate = Corrupt]
			{
				++Executions;
				if (Column)
				{
					Column->Channels = KCharacterChannel;
					if (Invalidate) { Column->Set = {}; }
				}
			};
		});
		if (Throw) { throw std::runtime_error("registration failed after submit"); }
	}
};

void StreamedScene(FContext& Context, IGameWorld& World, FTaskSystem& Tasks, FWorkerPool& Pool, FProbe& Probe)
{
	auto& R = *World.GetRegistry();
	FWorldStreaming3d Stream(Pool, KWorld, {}, KBudget);
	FSceneStep3d Driver(&World, Tasks, KDelta);
	const auto& Clock = Driver.Clock();
	MAHO_TEST_REQUIRE(Context, !Driver.EnableScene(KWorld) && R.ConfigureChanges(128));
	MAHO_TEST_REQUIRE(Context, !Driver.EnableScene(KLocal, &Stream) && Driver.EnableScene(KWorld, &Stream));
	auto& Scene = *Driver.GetScene();
	const auto& Catalog = Scene.Catalog();
	auto& Lib = Scene.Library();
	const auto Shape = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto OldSet = Lib.AddSet(std::array{ FProxyBinding{ Shape, 7 } });
	const auto NewSet = Lib.AddSet(std::array{ FProxyBinding{ Shape, 8 } });
	MAHO_TEST_REQUIRE(Context, Shape.IsValid() && OldSet.IsValid() && NewSet.IsValid());
	FDecoder Decoder;
	Decoder.Set = OldSet;
	auto Source = std::make_shared<FSource>();
	const FVec3d Point{ 0, 0, 5 };
	const std::array Region{ FStreamRegion3d{ { Point, Point }, Point } };
	MAHO_TEST_REQUIRE(Context, Stream.Register({ KCell, { Point, Point }, 0, { 1, 1, 0, Source, {} } }));
	FSceneSpawn3d Local;
	Local.Id = KLocal;
	Local.Position.X = 20;
	Local.Collision = FCollisionProxy{ NewSet };
	FSceneInput3d Input;
	Input.Local = { &Local, 1 };
	Input.Decoder = &Decoder;
	Input.bRequireStream = true;
	const auto Retiring = Tasks.Advance(Tasks.Frame() + 1);
	const auto Host = Tasks.Advance(Retiring.Frame + Tasks.FramesInFlight());
	MAHO_TEST_REQUIRE(Context, Host.RetiredFrame == Retiring.Frame);
	std::size_t Writes{};
	const auto Noop = [] { return true; };
	const auto Write = [&]
	{
		++Writes;
		Probe.Target = Scene.Entities().Find(KStreamed);
		return World.GetCurrentFrame() == Writes && World.GetWriteVersion() == Writes
			&& Driver.Advance(Host, Writes, Noop).Status == E::Busy && !Driver.SetPaused(true)
			&& Driver.RetryPublication(Writes).Status == E::Busy;
	};

	MAHO_TEST_REQUIRE(Context, Driver.Accumulate(KDelta) && Driver.SetPaused(true)
		&& Driver.Advance(Host, 1, Write, Input).Status == E::NoStep && Driver.SetPaused(false)
		&& Driver.Advance(Host, 2, Write, Input).Status == E::WrongStep
		&& Driver.Advance({}, 1, Write, Input).Status == E::WrongFrame);
	MAHO_TEST_REQUIRE(Context, Stream.Request(2, Region) == S::Accepted
		&& Driver.Advance(Host, 1, Write, Input).Stream == S::WrongStep);
	MAHO_TEST_REQUIRE(Context, Stream.Request(1, Region) == S::Accepted
		&& Driver.Advance(Host, 1, Write, Input).Stream == S::Pending);
	Source->Open.store(true);
	MAHO_TEST_REQUIRE(Context, Stream.Wait() == S::Ready);
	Decoder.Throw = true;
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Host, 1, Write, Input).Status == E::DecodeFailed);
	Decoder.Throw = false;
	Decoder.Reject = true;
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Host, 1, Write, Input).Status == E::DecodeFailed
		&& !Stream.Acquire(KCell) && !Stream.GetRevision() && !R.GetCurrentFrame() && !R.GetEntityCount());
	Decoder.Reject = false;
	Local.Source.Request = 9;
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Host, 1, Write, Input).Status == E::CommandsRejected);
	Local.Source = {};
	Local.Id = KStreamed;
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Host, 1, Write, Input).Status == E::CommandsRejected
		&& !R.GetEntityCount() && !Writes && !Probe.Submissions && Clock.PendingSteps() == 1);
	Local.Id = KLocal;
	const auto First = Driver.Advance(Host, 1, Write, Input);
	MAHO_TEST_REQUIRE(Context, First.Status == E::Committed && First.Stream == S::Committed
		&& !First.bCollectionDeferred && Clock.CompletedSteps() == 1 && !Clock.CanStep()
		&& Writes == 1 && Probe.Submissions == 1 && Probe.Executions == 1 && Probe.Last.Frame == 1
		&& Probe.Last.Slot == Host.Slot && Probe.Last.RetiredFrame == Host.RetiredFrame && Probe.Delta == KDelta);

	auto OldBytes = Stream.Acquire(KCell);
	const auto Old = Scene.Entities().Find(KStreamed);
	const auto Permanent = Scene.Entities().Find(KLocal);
	const auto Hit = Catalog.Query(KCollision, Ray(12));
	MAHO_TEST_REQUIRE(Context, OldBytes && OldBytes->Ticket.Version == 1 && Old.IsValid() && Permanent.IsValid()
		&& Hit.bHit && Catalog.Find(KCollision, Hit) && Catalog.Find(KCollision, Hit)->Entity == Old
		&& Catalog.Query(KCollision, Ray(20)).Id == KLocal);
	FSceneCatalog Slow(R, Lib);
	MAHO_TEST_REQUIRE(Context, Slow.Publish() && Lib.Release(OldSet));

	MAHO_TEST_REQUIRE(Context, Driver.RequestSteps(3) && Stream.UpdateContent(KCell, { 2, 1, 0, Source, {} })
		&& Stream.Request(2, Region) == S::Accepted);
	Input = {};
	Input.Decoder = &Decoder;
	FSceneStepResult3d Failed{ E::NoStep };
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	do
	{
		Failed = Driver.Advance(Host, 2, Write, Input);
		std::this_thread::yield();
	} while (Failed.Stream == S::Pending && std::chrono::steady_clock::now() < Deadline);
	MAHO_TEST_REQUIRE(Context, Failed.Stream == S::SourceFailed && !Stream.HasRequest()
		&& Driver.Advance(Host, 2, Write, Input).Status == E::StreamNotReady && Writes == 1);

	MAHO_TEST_REQUIRE(Context, Stream.UpdateContent(KCell, { 3, 1, 0, Source, {} })
		&& Stream.Request(2, Region) == S::Accepted && Stream.Wait() == S::Ready);
	const FSceneEdit3d Move{ Permanent, FVec3d{ 26, 0, 0 } };
	Input.Edits = { &Move, 1 };
	Input.NewOrigin = FVec3d{ 32, 0, 0 };
	Decoder.Set = NewSet;
	Probe.Corrupt = true;
	const auto Cursor = Catalog.Cursor();
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Host, 2, Write, Input).Status == E::CatalogFailed);
	const auto Fresh = Scene.Entities().Find(KStreamed);
	const auto Calls = Decoder.Calls;
	MAHO_TEST_REQUIRE(Context, !World.IsAlive(Old) && World.IsAlive(Fresh) && Fresh != Old
		&& Scene.Entities().Origin().Origin.X == 32 && Scene.Origin().Origin.X == 0
		&& Catalog.Cursor() == Cursor && Catalog.Find(KCollision, Hit) && Catalog.Query(KCollision, Ray(12)).bHit
		&& !Catalog.Query(KCollision, Ray(4)).bHit && Stream.Acquire(KCell) == OldBytes
		&& Stream.GetRevision() == 1 && !Stream.GetStats().Readers.Bytes && Clock.CompletedSteps() == 1);
	MAHO_TEST_REQUIRE(Context, Driver.RetryPublication(1).Status == E::WrongStep
		&& Driver.Advance(Host, 2, Write, Input).Status == E::Busy
		&& Driver.RetryPublication(2).Status == E::CatalogFailed && !Driver.SetPaused(true)
		&& Stream.Request(3, {}) == S::Invalid);
	auto* Other = GetECSService()->CreateRegistry("SceneStepOther");
	MAHO_TEST_REQUIRE(Context, Other && World.SetActiveRegistry(Other)
		&& Driver.RetryPublication(2).Status == E::WrongRegistry && !Other->GetCurrentFrame()
		&& World.SetActiveRegistry(nullptr) && GetECSService()->DestroyRegistry(Other));
	Probe.Corrupt = false;
	auto* Repair = R.GetComponent<FCollisionProxy>(Fresh);
	MAHO_TEST_REQUIRE(Context, Repair && !Repair->Set.IsValid());
	Repair->Set = NewSet;
	const auto Repaired = Driver.RetryPublication(2);
	MAHO_TEST_REQUIRE(Context, Repaired.Status == E::Committed && Repaired.Stream == S::Committed
		&& Repaired.bCollectionDeferred && Decoder.Calls == Calls && Writes == 2 && Probe.Submissions == 2
		&& Probe.Executions == 2 && Clock.CompletedSteps() == 2 && Clock.PendingSteps() == 2
		&& Scene.Origin().Origin.X == 32 && !Catalog.Find(KCollision, Hit)
		&& Catalog.Query(KCollision, Ray(4)).Id == KStreamed && Catalog.Query(KCollision, Ray(-6)).Id == KLocal
		&& Stream.Acquire(KCell) && Stream.Acquire(KCell)->Ticket.Version == 3 && Stream.GetStats().Readers.Bytes == 1
		&& OldBytes->Bytes().front() == std::byte{ 12 } && !Lib.Find(OldSet).empty());
	OldBytes.reset();
	MAHO_TEST_REQUIRE(Context, !Stream.GetStats().Readers.Bytes && Slow.Publish() && Stream.Request(3, {}) == S::Accepted);
	const auto Exit = Driver.Advance(Host, 3, Write);
	MAHO_TEST_REQUIRE(Context, Exit.Status == E::Committed && Exit.bCollectionDeferred && !Stream.IsResident(KCell)
		&& !World.IsAlive(Fresh) && Scene.Entities().Size() == 1 && !Catalog.Query(KCollision, Ray(4)).bHit
		&& Catalog.Query(KCollision, Ray(-6)).Id == KLocal && !Lib.Find(OldSet).empty());
	MAHO_TEST_REQUIRE(Context, Slow.Publish());
	const auto Collected = Driver.Advance(Host, 4, Write);
	MAHO_TEST_REQUIRE(Context, Collected.Status == E::Committed && !Collected.bCollectionDeferred
		&& Lib.Find(OldSet).empty() && Lib.ResourceStats().FreedSets == 1 && Writes == 4
		&& Probe.Executions == 4 && Clock.CompletedSteps() == 4 && !Clock.PendingSteps());
}

struct FSamples
{
	using FClock = std::chrono::steady_clock;
	std::array<std::int64_t, 100> Times{};
	std::uint64_t Allocations{}, Frees{}, Live{}, Peak{};
	std::size_t Count{};

	template<class FRun>
	bool Sample(FRun&& Run)
	{
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		const bool Ok = Run();
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		Times[Count++] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count();
		Allocations += After.TotalAllocCount - Before.TotalAllocCount;
		Frees += After.TotalFreeCount - Before.TotalFreeCount;
		Live = After.TotalCurrentBytes;
		Peak = After.TotalPeakBytes;
		return Ok;
	}

	void Report(FContext& Context, std::string_view Name)
	{
		std::sort(Times.begin(), Times.begin() + Count);
		Context.Report(std::format("sceneStep {} samples={} p50Ns={} p99Ns={} maxNs={} allocations={} frees={}"
			" processLiveBytes={} processPeakBytes={}", Name, Count, Times[(Count - 1) / 2],
			Times[(Count * 99 + 99) / 100 - 1], Times[Count - 1], Allocations, Frees, Live, Peak));
	}
};

void Measure(FContext& Context, IGameWorld& World, FTaskSystem& Tasks, FProbe& Probe)
{
	constexpr std::size_t N = 1024;
	FSceneStep3d Driver(&World, Tasks, KDelta);
	MAHO_TEST_REQUIRE(Context, World.GetRegistry()->ConfigureChanges(N * 8) && Driver.EnableScene(KWorld));
	auto& Scene = *Driver.GetScene();
	auto& Lib = Scene.Library();
	const auto Box = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Lib.AddSet(std::array{ FProxyBinding{ Box } });
	std::vector<FSceneSpawn3d> Spawns(N);
	for (std::size_t I = 0; I < N; ++I)
	{
		Spawns[I].Id = { 99, I + 1 };
		Spawns[I].Position.X = double(I) * 4;
		Spawns[I].Collision = FCollisionProxy{ Set };
	}
	Probe.Target = {};
	const auto Initial = Probe.Executions;
	std::size_t WithoutSystem{};
	const auto Run = [&](FSceneInput3d Input, FSamples* Samples)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		const auto Step = Driver.Clock().CompletedSteps() + 1;
		const auto Execute = [&]
		{
			return Driver.RequestSteps() && Driver.Advance(Host, Step, [] { return true; }, Input).Status == E::Committed;
		};
		const bool Ok = Samples ? Samples->Sample(Execute) : Execute();
		return Ok && Probe.Executions == Initial + Step - WithoutSystem && Probe.Last.Frame == Step;
	};

	FSamples First, Empty, Sparse, Rebase, Retire, NoSystems;
	MAHO_TEST_REQUIRE(Context, Run({ Spawns }, &First) && Scene.Entities().Size() == N);
	std::vector<FSceneEdit3d> Remove(N);
	for (std::size_t I = 0; I < N; ++I)
	{
		Remove[I].Entity = Scene.Entities().Find(Spawns[I].Id);
		MAHO_TEST_REQUIRE(Context, Remove[I].Entity.IsValid());
	}
	// Alternate positions to avoid classifying an unchanged coordinate as an edit.
	// Absolute X is independent of the origin.
	for (std::size_t I = 0; I < 104; ++I)
	{
		const bool Warm = I < 4;
		const FSceneEdit3d Move{ Remove.front().Entity, FVec3d{ I % 2 ? 0.0 : -4.0, 0, 0 } };
		const FVec3d Origin{ I % 2 ? 0.0 : 128.0, 0, 0 };
		MAHO_TEST_REQUIRE(Context, Run({}, Warm ? nullptr : &Empty)
			&& Run({ {}, { &Move, 1 } }, Warm ? nullptr : &Sparse)
			&& Run({ {}, {}, Origin }, Warm ? nullptr : &Rebase));
		const auto Hit = Scene.Catalog().Query(KCollision, Ray(static_cast<float>(Move.Position->X - Origin.X)));
		MAHO_TEST_REQUIRE(Context, Hit.bHit && Hit.Id == Spawns.front().Id && Scene.Origin().Origin.X == Origin.X);
	}
	// Control for the task graph's per-frame handle storage. Keep the full
	// dynamic scene in place, changing only the registered system count.
	MAHO_TEST_REQUIRE(Context, World.UnregisterSystem(&Probe));
	for (std::size_t I = 0; I < NoSystems.Times.size(); ++I)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		const auto Step = Driver.Clock().CompletedSteps() + 1;
		MAHO_TEST_REQUIRE(Context, NoSystems.Sample([&]
		{
			return Driver.RequestSteps() && Driver.Advance(Host, Step, [] { return true; }).Status == E::Committed;
		}));
	}
	WithoutSystem = NoSystems.Count;
	MAHO_TEST_REQUIRE(Context, World.RegisterSystem(&Probe));
	MAHO_TEST_REQUIRE(Context, Lib.Release(Box) && Lib.Release(Set) && Run({ {}, Remove }, &Retire)
		&& !Scene.Entities().Size() && !World.GetEntityCount() && !Lib.Find(Box) && Lib.Find(Set).empty()
		&& Lib.ResourceStats().FreedSets == 1 && Lib.ResourceStats().FreedShapes == 1);
	First.Report(Context, "spawn1024");
	Empty.Report(Context, "steady");
	NoSystems.Report(Context, "steadyNoSystems");
	Sparse.Report(Context, "edit1");
	Rebase.Report(Context, "rebase1024");
	Retire.Report(Context, "remove1024+collect");
}

void Scale(FContext& Context, IGameWorld& World, FTaskSystem& Tasks, FProbe& Probe)
{
	constexpr std::size_t N = 100000, Active = 10;
	FSceneStep3d Driver(&World, Tasks, KDelta);
	MAHO_TEST_REQUIRE(Context, World.GetRegistry()->ConfigureChanges(N + 1) && Driver.EnableScene(KWorld));
	auto& Scene = *Driver.GetScene();
	const auto& Catalog = Scene.Catalog();
	auto& Lib = Scene.Library();
	const auto Box = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Set = Lib.AddSet(std::array{ FProxyBinding{ Box } });
	Probe.Target = {};
	const auto Initial = Probe.Executions;
	const auto Run = [&](FSceneInput3d Input, FSamples* Samples)
	{
		const auto Host = Tasks.Advance(Tasks.Frame() + 1);
		const auto Step = Driver.Clock().CompletedSteps() + 1;
		const auto Execute = [&]
		{
			return Driver.RequestSteps() && Driver.Advance(Host, Step, [] { return true; }, Input).Status == E::Committed;
		};
		const bool Ok = Samples ? Samples->Sample(Execute) : Execute();
		return Ok && Probe.Submissions == Initial + Step && Probe.Executions == Initial + Step
			&& Probe.Last.Frame == Step && Driver.Clock().CompletedSteps() == Step;
	};
	const auto Point = [](std::size_t I) { return FVec3d{ double(I % 1000) * 4, double(I / 1000) * 4, 0 }; };
	const auto Id = [](std::size_t I) { return FEntityGuid{ 100, I + 1 }; };
	FSamples Cold, Sparse, Rebase;
	{
		std::vector<FSceneSpawn3d> Spawns(N);
		for (std::size_t I = 0; I < N; ++I)
		{
			Spawns[I].Id = Id(I);
			Spawns[I].Position = Point(I);
			Spawns[I].Collision = FCollisionProxy{ Set };
		}
		MAHO_TEST_REQUIRE(Context, Run({ Spawns }, &Cold) && Scene.Entities().Size() == N
			&& Catalog.Stats().bRebuilt && Catalog.Stats().Proxies == N);
	}
	std::array<FSceneEdit3d, Active> Moves{};
	const auto Index = [](std::size_t I) { return I * (N / Active + 1); };
	for (std::size_t I = 0; I < Active; ++I)
	{
		Moves[I].Entity = Scene.Entities().Find(Id(Index(I)));
		MAHO_TEST_REQUIRE(Context, Moves[I].Entity.IsValid());
	}
	const auto Matches = [&](std::size_t Count)
	{
		const auto Stats = Catalog.Stats();
		if (Stats.bRebuilt || Stats.Records != Count || Stats.Entities != Count
			|| Stats.Proxies != Count || Stats.Refits != Count) { return false; }
		if (Catalog.BulkRefitLeaves(KCollision) != (Count == N ? N : 0)) { return false; }
		for (std::size_t I = 0; I < Active; ++I)
		{
			const auto At = Scene.Origin().ToRelativeFloat(*Moves[I].Position);
			FSpatialRequest Request;
			Request.Query.Start = { At.X, At.Y, At.Z - 2 };
			Request.Query.End = { At.X, At.Y, At.Z + 2 };
			const auto Hit = Catalog.Query(KCollision, Request);
			const auto* Row = Catalog.Find(KCollision, Hit);
			if (!Row || Row->Entity != Moves[I].Entity || Hit.Id != Id(Index(I)) || Hit.Fraction != 0.25f)
			{
				return false;
			}
			Request.Query.Start.Z -= At.Z;
			Request.Query.End.Z -= At.Z;
			if (Catalog.Query(KCollision, Request).bHit) { return false; }
		}
		return true;
	};
	for (std::size_t Step = 0; Step < 104; ++Step)
	{
		for (std::size_t I = 0; I < Active; ++I)
		{
			Moves[I].Position = Point(Index(I));
			Moves[I].Position->Z = Step % 2 ? 8.0 : -8.0;
		}
		MAHO_TEST_REQUIRE(Context, Run({ {}, Moves }, Step < 4 ? nullptr : &Sparse) && Matches(Active));
	}
	MAHO_TEST_REQUIRE(Context, Run({ {}, {}, FVec3d{ 1024, 128, 0 } }, &Rebase) && Matches(N)
		&& Scene.Origin().RebaseCount == 1);
	Cold.Report(Context, "spawn100000");
	Sparse.Report(Context, "edit10of100000");
	Rebase.Report(Context, "rebase100000");
	const auto Stats = Catalog.Stats();
	Context.Report(std::format("sceneStep rebase100000 records={} entities={} refits={} rebuilt={} poolBytes={} treeBytes={} bulkLeaves={}",
		Stats.Records, Stats.Entities, Stats.Refits, Stats.bRebuilt, Catalog.PoolBytes(), Catalog.TreeBytes(),
		Catalog.BulkRefitLeaves(KCollision)));
}

void PlainScene(FContext& Context, IGameWorld& World, FTaskSystem& Tasks, FProbe& Probe)
{
	auto* BoundRegistry = World.GetRegistry();
	const auto Frame = Tasks.Advance(Tasks.Frame() + 1);
	Probe.Target = {};
	FSceneStep3d Driver(&World, Tasks, KDelta);
	const auto Run = [] { return true; };
	const auto Initial = Probe.Executions;
	MAHO_TEST_REQUIRE(Context, !Driver.GetScene() && Driver.RequestSteps(2)
		&& Driver.Advance(Frame, 1, Run).Status == E::Committed && Probe.Executions == Initial + 1
		&& World.GetRegistry()->ReadChanges({}).Status == EChangeStatusType::Disabled);
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(nullptr)
		&& Driver.Advance(Frame, 2, Run).Status == E::WrongRegistry && Probe.Executions == Initial + 1
		&& World.SetActiveRegistry(BoundRegistry));
	Probe.Throw = true;
	MAHO_TEST_REQUIRE(Context, Driver.Advance(Frame, 2, Run).Status == E::WriterFailed
		&& Probe.Executions == Initial + 2 && Driver.Clock().CompletedSteps() == 1
		&& Driver.Advance(Frame, 2, Run).Status == E::Halted && Probe.Submissions == Initial + 2);
	Probe.Throw = false;
}

void CheckSceneStep(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	auto* Tasks = Runtime.GetTaskSystem();
	auto* Pool = Runtime.GetWorkerPool();
	FProbe Probe;
	MAHO_TEST_REQUIRE(Context, World && Tasks && Pool && World->GetRegistry() && World->RegisterSystem(&Probe));
	StreamedScene(Context, *World, *Tasks, *Pool, Probe);
	for (const auto Check : { Measure, Scale, PlainScene })
	{
		if (Context.IsAborted()) { break; }
		auto* Registry = GetECSService()->CreateRegistry("SceneStep");
		MAHO_TEST_REQUIRE(Context, Registry && World->SetActiveRegistry(Registry));
		Check(Context, *World, *Tasks, Probe);
		MAHO_TEST_REQUIRE(Context, World->SetActiveRegistry(nullptr) && GetECSService()->DestroyRegistry(Registry));
	}
	MAHO_TEST_REQUIRE(Context, World->UnregisterSystem(&Probe));
}
} // namespace

MAHO_TEST_CASE("World.SceneStep", CheckSceneStep)
