/// @file Failed hierarchy edits leave links, local/world poses and write tracking untouched.
#include "TestFramework.h"

#include <ECS/EntityPublication.h>
#include <GameWorld/WorldObservation.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;

void CheckShape(Test::FCaseContext& Context, IGameWorld& World, bool bDeep)
{
	FWorldObjects Objects;
	constexpr std::uint32_t Count = 512;
	const auto Root = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.AddSpawn(World, {}, Root));
	auto Tail = Root;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const auto Child = World.CreateEntity(FTransformComponent{});
		MAHO_TEST_REQUIRE(Context, Objects.AddSpawn(World, {}, Child));
		MAHO_TEST_REQUIRE(Context, Objects.Attach(World, Child, bDeep ? Tail : Root, { { 1, 0, 0 } }));
		Tail = Child;
	}
	const auto Move = [&] { return Objects.SetVector(World, Root, &FTransformComponent::Position, { 2, 0, 0 }); };
	MAHO_TEST_REQUIRE(Context, Move());
	const auto Start = FClock::now();
	MAHO_TEST_REQUIRE(Context, Move());
	const auto End = FClock::now();
	const auto* T = std::as_const(World).GetComponent<FTransformComponent>(Tail);
	MAHO_TEST_REQUIRE(Context, T && T->Position.X == (bDeep ? static_cast<float>(Count + 2) : 3.0f));
	MAHO_TEST_REQUIRE(Context, World.RemoveComponent<FTransformComponent>(Tail));
	const auto Failure = FClock::now();
	MAHO_TEST_REQUIRE(Context, !Objects.SetVector(World, Root, &FTransformComponent::Scale, { 2, 1, 1 }));
	const auto Aborted = FClock::now();
	MAHO_TEST_CHECK(Context, std::as_const(World).GetComponent<FTransformComponent>(Root)->Scale.X == 1);
	Context.Report(std::format("hierarchy deep={} descendants={} commitUs={} rejectedUs={}", bDeep, Count,
		std::chrono::duration<double, std::micro>(End - Start).count(),
		std::chrono::duration<double, std::micro>(Aborted - Failure).count()));
}

void CheckHierarchyCommit(Test::FCaseContext& Context)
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
	auto& Registry = *World->GetRegistry();
	Registry.BeginFrame(1);

	FWorldObjects Objects;
	const auto Root = World->CreateEntity(FTransformComponent{});
	const auto Part = World->CreateEntity(FTransformComponent{});
	const auto Other = World->CreateEntity(FTransformComponent{ { 10, 0, 0 } });
	const auto Child = World->CreateEntity(FTransformComponent{});
	const auto Leaf = World->CreateEntity(FTransformComponent{});
	const auto Extra = World->CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Objects.Add(*World, FEntityGuid::FromName("root"), "root", { Root, Part }));
	MAHO_TEST_REQUIRE(Context, Objects.AddSpawn(*World, "other", Other));
	MAHO_TEST_REQUIRE(Context, Objects.AddSpawn(*World, "child", Child));
	MAHO_TEST_REQUIRE(Context, Objects.Add(*World, FEntityGuid::FromName("leaf"), "leaf", { Leaf, Extra }));
	const FTransformComponent Local{ { 1, 0, 0 } };
	MAHO_TEST_REQUIRE(Context, Objects.Attach(*World, Child, Part, Local));
	MAHO_TEST_REQUIRE(Context, Objects.Attach(*World, Extra, Child, Local));
	FWorldObservation Before;
	MAHO_TEST_REQUIRE(Context, Before.Capture(*World, Objects));
	const auto Saved = *std::as_const(Registry).GetComponent<FTransformComponent>(Extra);
	MAHO_TEST_REQUIRE(Context, World->RemoveComponent<FTransformComponent>(Extra));
	Registry.BeginFrame(2);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(16));
	const auto Baseline = Registry.ReadChanges({}).Upper;
	const auto CheckUnchanged = [&]
	{
		const auto* C = Objects.Find(Child);
		MAHO_TEST_CHECK(Context, C->Parent == Objects.Find(Root)->Id && C->Local.Position.X == 1);
		MAHO_TEST_CHECK(Context, Objects.Find(Other)->Children.empty());
		const auto& Children = Objects.Find(Root)->Children;
		MAHO_TEST_CHECK(Context, Children.size() == 1 && Children.front() == C->Id);
		MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FTransformComponent>(1).Count() == 0);
		// A rejected edit must not leave even an unpublished write intent.
		const auto Window = Registry.ReadChanges(Baseline);
		MAHO_TEST_CHECK(Context, Window.Status == EChangeStatusType::Ready);
		MAHO_TEST_CHECK(Context, Window.First.empty() && Window.Second.empty() && Window.Upper == Baseline);
	};
	MAHO_TEST_CHECK(Context, !Objects.Attach(*World, Child, Other, { { 5, 0, 0 } }));
	CheckUnchanged();
	for (const auto Field : { &FTransformComponent::Position, &FTransformComponent::RotationEuler,
		&FTransformComponent::Scale })
	{
		MAHO_TEST_CHECK(Context, !Objects.SetVector(*World, Child, Field, { 3, 4, 5 }));
		CheckUnchanged();
		MAHO_TEST_CHECK(Context, !Objects.SetVector(*World, Part, Field, { 6, 7, 8 }));
		CheckUnchanged();
	}
	MAHO_TEST_CHECK(Context, !Objects.Attach(*World, Part, Leaf, Local));
	CheckUnchanged();
	MAHO_TEST_REQUIRE(Context, World->AddComponent(Extra, Saved));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	const auto Restored = Registry.ReadChanges(Baseline).Upper;
	FWorldObservation After;
	MAHO_TEST_REQUIRE(Context, After.Capture(*World, Objects));
	MAHO_TEST_CHECK(Context, Before.Fields == After.Fields);

	// Successful reparenting writes the descendants, keeps each link unique and
	// accepts a local field update. The previous root no longer moves the child.
	Registry.BeginFrame(3);
	MAHO_TEST_REQUIRE(Context, Objects.Attach(*World, Child, Other, Local));
	MAHO_TEST_REQUIRE(Context, Registry.PublishChanges());
	{
		const auto Window = Registry.ReadChanges(Restored);
		MAHO_TEST_REQUIRE(Context, Window.Status == EChangeStatusType::Ready && Window.Upper != Restored);
		for (const auto Entity : { Child, Leaf, Extra })
		{
			const auto Matches = [Entity](const FEntityChange& Change)
			{
				return Change.Type == EEntityChangeType::WriteIntent && Change.Entity == Entity
					&& Change.Component == TypeToken<FTransformComponent>();
			};
			MAHO_TEST_CHECK(Context, std::ranges::any_of(Window.First, Matches)
				|| std::ranges::any_of(Window.Second, Matches));
		}
	}
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(0));
	MAHO_TEST_REQUIRE(Context, Objects.Attach(*World, Child, Other, Local));
	MAHO_TEST_CHECK(Context, Objects.Find(Other)->Children.size() == 1 && Objects.Find(Part)->Children.empty());
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(*World, Child, &FTransformComponent::Position, { 3, 0, 0 }));
	MAHO_TEST_REQUIRE(Context, Objects.SetVector(*World, Root, &FTransformComponent::Position, { 5, 0, 0 }));
	MAHO_TEST_CHECK(Context, Registry.Query().WithChanged<FTransformComponent>(2).Count() > 0);
	for (auto Entity : { Leaf, Extra })
	{
		MAHO_TEST_CHECK(Context, std::as_const(Registry).GetComponent<FTransformComponent>(Entity)->Position.X == 14);
	}
	CheckShape(Context, *World, true);
	CheckShape(Context, *World, false);
}
} // namespace

MAHO_TEST_CASE("World.HierarchyCommit", CheckHierarchyCommit)
