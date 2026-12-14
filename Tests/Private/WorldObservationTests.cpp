/// @file Group mutation, no-shear hierarchy, lifecycle, snapshot isolation and expiry.
#include "TestFramework.h"

#include <GameWorld/WorldObservation.h>
#include <Runtime/EngineRuntime.h>

#include <limits>

namespace
{
using namespace Maho;
using EStatus = EObservationStatusType;

void CheckRootPoses(Test::FCaseContext& Context, IGameWorld& World)
{
	FWorldObjects Objects;
	const auto ActorId = FEntityGuid::FromName("actor");
	const auto LensId = FEntityGuid::FromName("camera");
	const auto ChildId = FEntityGuid::FromName("child");
	const auto PartId = FEntityGuid::FromName("leaf");
	const auto Gap = World.CreateEntity(FTransformComponent{});
	const auto Actor = World.CreateEntity(FTransformComponent{});
	const auto Extra = World.CreateEntity(FTransformComponent{});
	const auto Lens = World.CreateEntity(FTransformComponent{});
	const auto Child = World.CreateEntity(FTransformComponent{});
	const auto Leaf = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, ActorId, "actor", { Actor, Extra }));
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, LensId, "camera", { Lens }));
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, ChildId, "child", { Child }));
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, PartId, "leaf", { Leaf }));
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(World, Actor, &FTransformComponent::Scale, { 2, 2, 2 }));
	const FTransformComponent Local{ { 1, 0, 0 } };
	MAHO_TEST_REQUIRE(Context, Objects.Attach(World, Child, Actor, Local));
	MAHO_TEST_REQUIRE(Context, Objects.Attach(World, Leaf, Child, Local));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(ChildId, Child));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(ActorId, Extra));
	auto Move = [&](float X)
	{
		const auto* Player = Objects.ResolveRoot(ActorId, Actor);
		const auto* View = Objects.ResolveRoot(LensId, Lens);
		if (!Player || !View)
		{
			return false;
		}
		const FWorldObjects::FRootPose Poses[] = {
			{ *Player, { X, 0, 0 }, { 0, 0, 90 * KDegToRad } },
			{ *View, { X, 1, 0 }, {} }
		};
		return Objects.SetRootPoses(*World.GetRegistry(), Poses);
	};
	const auto& Read = std::as_const(World);
	MAHO_TEST_REQUIRE(Context, Move(4));
	for (const auto Part : { Actor, Extra })
	{
		const auto& T = *Read.GetComponent<FTransformComponent>(Part);
		MAHO_TEST_CHECK(Context, T.Scale.X == 2 && T.Position.X == 4 && T.RotationEuler.Z == 90 * KDegToRad);
	}
	const auto Position = Read.GetComponent<FTransformComponent>(Leaf)->Position;
	MAHO_TEST_CHECK(Context, std::abs(Position.X - 4) < 1e-5f && std::abs(Position.Y - 4) < 1e-5f);

	// Tail compaction and component migration may move a still-live row.
	MAHO_TEST_REQUIRE(Context, World.DestroyEntity(Gap));
	MAHO_TEST_REQUIRE(Context, World.AddComponent(Actor, FVelocityComponent{}));
	MAHO_TEST_REQUIRE(Context, Move(5));
	MAHO_TEST_CHECK(Context, Read.GetComponent<FTransformComponent>(Actor)->Position.X == 5);
	MAHO_TEST_REQUIRE(Context, World.RemoveComponent<FTransformComponent>(Extra));
	MAHO_TEST_CHECK(Context, !Move(6));
	MAHO_TEST_CHECK(Context, Read.GetComponent<FTransformComponent>(Actor)->Position.X == 5);
	MAHO_TEST_REQUIRE(Context, World.AddComponent(Extra, FTransformComponent{}));
	MAHO_TEST_REQUIRE(Context, World.RemoveComponent<FTransformComponent>(Leaf));
	MAHO_TEST_CHECK(Context, !Move(7));
	MAHO_TEST_CHECK(Context, std::abs(Read.GetComponent<FTransformComponent>(Child)->Position.X - 5) < 1e-5f);
	MAHO_TEST_CHECK(Context, Read.GetComponent<FTransformComponent>(Lens)->Position.X == 5);
	MAHO_TEST_REQUIRE(Context, World.AddComponent(Leaf, FTransformComponent{}));
	MAHO_TEST_REQUIRE(Context, Move(8));
	MAHO_TEST_REQUIRE(Context, Objects.Attach(World, Lens, Actor, Local));
	MAHO_TEST_CHECK(Context, !Move(9));
	MAHO_TEST_REQUIRE(Context, Objects.Destroy(World, Lens));
	const auto Replacement = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, LensId, "camera", { Replacement }));
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(LensId, Lens) && Objects.ResolveRoot(LensId, Replacement));
	MAHO_TEST_CHECK(Context, !Move(10));
	MAHO_TEST_CHECK(Context, Read.GetComponent<FTransformComponent>(Replacement)->Position.X == 0);
	Objects.Clear();
	MAHO_TEST_CHECK(Context, !Objects.ResolveRoot(ActorId, Actor) && !Objects.ResolveRoot(LensId, Replacement));
	MAHO_TEST_CHECK(Context, !Move(11));
}

void CheckWorldObservation(Test::FCaseContext& Context)
{
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, World);

	FWorldObjects Objects;
	const auto Instance = FEntityGuid::FromName("world");
	const auto Door = FEntityGuid::FromName("door");
	const auto Hinge = FEntityGuid::FromName("hinge");
	const auto First = World->CreateEntity(FTransformComponent{}, FMeshRenderComponent{});
	const auto Second = World->CreateEntity(FTransformComponent{}, FMeshRenderComponent{});
	const auto Parent = World->CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.Add(*World, Door, "door", { First, Second }));
	MAHO_TEST_REQUIRE(Context, Objects.Add(*World, Hinge, "hinge", { Parent }));
	MAHO_TEST_CHECK(Context, !Objects.Add(*World, Door, "duplicate", { First }));
	MAHO_TEST_CHECK(Context, Objects.Find(First) == Objects.Find(Second));
	MAHO_TEST_REQUIRE(Context, Objects.Edit<FMeshRenderComponent>(*World, Second, [](auto& M) { M.bVisible = false; }));
	MAHO_TEST_CHECK(Context, !World->GetComponent<FMeshRenderComponent>(First)->bVisible);

	// A parent X rotation and child Y rotation do not commute. The transformed
	// X axis points along Y. Parent scale affects offsets but introduces no shear.
	constexpr float Quarter = 90.0f * KDegToRad;
	const FVec3 Scale{ 2, 3, 4 };
	const FVec3 Rotation{ Quarter, 0, 0 };
	const FTransformComponent Local{ { 0, 1, 0 }, { 0, Quarter, 0 }, { 1, 2, 1 } };
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(*World, Parent, &FTransformComponent::Scale, Scale));
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(*World, Parent, &FTransformComponent::RotationEuler, Rotation));
	MAHO_TEST_REQUIRE(Context, Objects.Attach(*World, First, Parent, Local));
	MAHO_TEST_CHECK(Context, !Objects.Attach(*World, Parent, Second, {}));
	for (const auto Part : { First, Second })
	{
		const auto& T = *World->GetComponent<FTransformComponent>(Part);
		const auto Axis = FQuat::FromEulerXYZ(T.RotationEuler).RotateVector({ 1, 0, 0 });
		MAHO_TEST_CHECK(Context, std::abs(Axis.Y - 1) < 1e-5f);
		MAHO_TEST_CHECK(Context, std::abs(T.Position.Z - 3) < 1e-5f);
		MAHO_TEST_CHECK(Context, T.Scale.X == 2 && T.Scale.Y == 6 && T.Scale.Z == 4);
	}
	FWorldHistory History(Instance, 2);
	auto Publish = [&](std::uint64_t Step)
	{
		FWorldObservation Observation;
		Observation.Step = Step;
		return Observation.Capture(*World, Objects) ? History.Publish(std::move(Observation)) : EStatus::Invalid;
	};
	MAHO_TEST_REQUIRE(Context, Publish(0) == EStatus::Available);
	FWorldHistory::FSnapshot Old, Latest;
	MAHO_TEST_REQUIRE(Context, History.Read(Instance, 0, Old) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Old->Events.size() == 2 && Old->Events.front().Type == EWorldEventType::Created);
	MAHO_TEST_CHECK(Context, History.Read(Door, 0, Latest) == EStatus::WrongWorld && !Latest);
	MAHO_TEST_CHECK(Context, History.Read(Instance, 1, Latest) == EStatus::NotCommitted && !Latest);
	MAHO_TEST_REQUIRE(Context, Publish(1) == EStatus::Available);
	MAHO_TEST_REQUIRE(Context, History.Read(Instance, 1, Latest) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Latest->Events.empty());
	Latest.reset();
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(*World, Parent, &FTransformComponent::Position, { 5, 0, 0 }));
	MAHO_TEST_CHECK(Context, Publish(2) == EStatus::Busy);
	MAHO_TEST_CHECK(Context, History.Read(Instance, 2, Latest) == EStatus::NotCommitted);
	Old.reset();
	MAHO_TEST_REQUIRE(Context, Publish(2) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Publish(2) == EStatus::Invalid);
	MAHO_TEST_CHECK(Context, History.Read(Instance, 0, Old) == EStatus::Expired);
	MAHO_TEST_REQUIRE(Context, History.Read(Instance, 2, Latest) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Latest->Events.size() == 2 && Latest->Events.front().Type == EWorldEventType::Changed);
	std::vector<FObservedField> Visible;
	MAHO_TEST_REQUIRE(Context, History.Perceive(Instance, 2, { &Door, 1 }, Visible) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Visible.size() == 9 && Visible.front().Id == Door && Visible.front().Name == "position.x"
		&& std::get<double>(Visible.front().Value) == 5);
	MAHO_TEST_CHECK(Context, History.Perceive(Instance, 2, {}, Visible) == EStatus::Available && Visible.empty());
	MAHO_TEST_REQUIRE(Context, Objects.Destroy(*World, Second));
	MAHO_TEST_CHECK(Context, !World->IsAlive(First) && !World->IsAlive(Second) && !Objects.Find(Door));
	MAHO_TEST_REQUIRE(Context, Publish(3) == EStatus::Available);
	MAHO_TEST_REQUIRE(Context, History.Read(Instance, 3, Latest) == EStatus::Available);
	MAHO_TEST_CHECK(Context, Latest->Events.size() == 1 && Latest->Events.front().Type == EWorldEventType::Destroyed);
	const auto Reused = World->CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.AddSpawn(*World, "door", Reused));
	MAHO_TEST_CHECK(Context, Objects.Find("door")->Id != Door);
	FWorldObservation Bad;
	Bad.Step = 4;
	Bad.Record(Door, "x", std::numeric_limits<double>::quiet_NaN());
	MAHO_TEST_CHECK(Context, History.Publish(std::move(Bad)) == EStatus::Invalid);
	MAHO_TEST_CHECK(Context, Publish(4) == EStatus::Available);
	CheckRootPoses(Context, *World);
}
} // namespace

MAHO_TEST_CASE("World.Observation", CheckWorldObservation)
