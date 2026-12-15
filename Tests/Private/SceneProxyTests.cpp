/// @file End-to-end ECS, logical identity, exact and broad-phase proxy contracts.
#include "TestFramework.h"

#include <GameWorld/SceneProxy.h>
#include <Runtime/EngineRuntime.h>

#include <cmath>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EProxyType;
constexpr FEntityGuid KWorld{ 9, 11 };
constexpr FEntityGuid KOwner{ 10, 23 };

FProxySetHandle Single(FProxyLibrary& Lib, FProxyShapeHandle Shape, float X = 0)
{
	return Lib.AddSet(std::array{ FProxyBinding{ Shape, 7, FTransform{ { X, 0, 0 } } } });
}

FSpatialRequest Ray(float X)
{
	FSpatialRequest Request;
	Request.Query.Start = { X, 0, -2 };
	Request.Query.End = { X, 0, 2 };
	return Request;
}

template<class T>
std::size_t Count(IECSRegistry& R)
{
	std::size_t Seen{};
	R.Query().ForEach([&](const T&) { ++Seen; });
	return Seen;
}

void CheckDeclarations(FContext& Context, IGameWorld& World)
{
	auto& R = *World.GetRegistry();
	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(64));
	FProxyLibrary Lib(KWorld), Other(KWorld);
	const auto Box = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Foreign = Other.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	MAHO_TEST_REQUIRE(Context, Box.IsValid() && !Lib.Find(Foreign) && !Single(Lib, Foreign).IsValid());
	MAHO_TEST_REQUIRE(Context, !Lib.AddBox({}, {}).IsValid() && !Lib.AddTriangle({}, {}, {}).IsValid());
	MAHO_TEST_REQUIRE(Context, !Lib.AddSet(std::array{ FProxyBinding{ Box, 1 }, FProxyBinding{ Box, 1 } }).IsValid());
	const auto Close = Single(Lib, Box);
	const auto Distant = Single(Lib, Box, 12);
	const auto Pair = Lib.AddSet(std::array{ FProxyBinding{ Box, 9, FTransform{ { 4, 0, 0 } } },
		FProxyBinding{ Box, 2 } });
	MAHO_TEST_REQUIRE(Context, Lib.Find(Pair).size() == 2 && Lib.Find(Pair)[0].Slot == 2);
	const auto A = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{}, FCollisionProxy{ Pair },
		FTriggerProxy{ Close, KTriggerChannel }, FRenderProxy{ Distant }, FAudioProxy{ Close });
	const auto B = R.CreateEntity(FProxyOwner{ KOwner, 1 }, FTransformComponent{ { 8, 0, 0 } },
		FCollisionProxy{ Close }, FNavigationProxy{ Close });
	const auto Bare = R.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, A.IsValid() && B.IsValid() && Bare.IsValid());
	MAHO_TEST_REQUIRE(Context, Count<FCollisionProxy>(R) == 2 && Count<FTriggerProxy>(R) == 1
		&& Count<FRenderProxy>(R) == 1 && Count<FAudioProxy>(R) == 1 && Count<FNavigationProxy>(R) == 1
		&& !R.HasComponent<FProxyOwner>(Bare) && !R.HasComponent<FTriggerProxy>(B)
		&& !R.HasComponent<FNavigationProxy>(A) && !R.HasComponent<FAudioProxy>(B));
	FWorldObjects Objects;
	MAHO_TEST_REQUIRE(Context, Objects.Add(World, KOwner, {}, { A, B }));
	FSceneCatalog C(R, Lib, &Objects);
	MAHO_TEST_REQUIRE(Context, !C.Publish() && !C.Revision());
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && C.Stats().bRebuilt);
	MAHO_TEST_REQUIRE(Context, C.Stats().Entities == 2 && C.Stats().Proxies == 7);
	MAHO_TEST_REQUIRE(Context, C.Bounds(KOwner, E::Collision)->Max.X == 9
		&& C.Bounds(A, E::Collision)->Max.X == 5 && C.Bounds(A, E::Render)->Min.X == 11
		&& C.Bounds(B, E::Navigation)->Min.X == 7 && C.Bounds(A, E::Audio)->Max.X == 1);
	std::size_t AllA{};
	C.ForEach(A, [&](const FSceneProxy&) { ++AllA; });
	MAHO_TEST_REQUIRE(Context, AllA == 5 && C.Bounds(A)->Max.X == 13 && C.Bounds(KOwner)->Min.X == -1);
	const auto Hit = C.Query(E::Collision, Ray(4));
	const auto* Found = C.Find(E::Collision, Hit);
	MAHO_TEST_REQUIRE(Context, Hit.bHit && Hit.Id == KOwner && Hit.Fraction == 0.25f && Found
		&& Found->Entity == A && Found->Part == 0 && Found->Slot == 9 && Found->Shape == Box);
	auto Trigger = Ray(0);
	Trigger.Query.Channel = KTriggerChannel;
	const auto Touch = C.Query(E::Trigger, Trigger);
	MAHO_TEST_REQUIRE(Context, Touch.bHit && Touch.bTrigger && !C.Query(E::Trigger, Ray(0)).bHit);
	MAHO_TEST_REQUIRE(Context, C.Query(E::Render, Trigger).StatusType == ESpatialStatusType::Unsupported);
	auto All = Ray(0);
	All.OperationType = ESpatialOperationType::All;
	All.Query.Start = { -2, 0, 0 };
	All.Query.End = { 10, 0, 0 };
	std::vector<FSpatialHit> Results;
	MAHO_TEST_REQUIRE(Context, C.Query(E::Collision, All, &Results).bHit && Results.size() == 3);
	std::optional<FSceneCatalog> OtherCatalog;
	OtherCatalog.emplace(R, Lib, &Objects);
	MAHO_TEST_REQUIRE(Context, OtherCatalog->Publish() && OtherCatalog->Revision() == C.Revision()
		&& !OtherCatalog->Find(E::Collision, Hit) && !OtherCatalog->Find(E::Collision, Results.front()));
	const auto OtherHit = OtherCatalog->Query(E::Collision, Ray(4));
	MAHO_TEST_REQUIRE(Context, OtherHit.bHit && !C.Find(E::Collision, OtherHit));
	OtherCatalog.emplace(R, Lib, &Objects);
	MAHO_TEST_REQUIRE(Context, OtherCatalog->Publish() && !OtherCatalog->Find(E::Collision, OtherHit));
	const auto* Last = C.Find(E::Collision, Results.back());
	MAHO_TEST_REQUIRE(Context, Last && Last->Entity == B && Last->Part == 1);
	MAHO_TEST_REQUIRE(Context, C.Publish() && C.Stats().Entities == 0 && C.Revision() == Hit.Revision);

	R.GetComponent<FCollisionProxy>(B)->bEnabled = false;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt && C.Stats().Refits == 1);
	MAHO_TEST_REQUIRE(Context, C.Bounds(KOwner, E::Collision)->Max.X == 5 && !C.Bounds(B, E::Collision)
		&& !C.Query(E::Collision, Ray(8)).bHit && C.Bounds(B, E::Navigation).has_value());
	Trigger.Query.RequiredRevision = Hit.Revision;
	MAHO_TEST_REQUIRE(Context, C.Query(E::Trigger, Trigger).StatusType == ESpatialStatusType::Expired);
	MAHO_TEST_REQUIRE(Context, !C.Find(E::Collision, Hit) && !C.Find(E::Trigger, Hit)
		&& !C.Find(E::Collision, C.Query(E::Collision, Ray(8))));
	R.GetComponent<FCollisionProxy>(B)->bEnabled = true;
	R.GetComponent<FCollisionProxy>(A)->Set = Close;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt && C.Stats().Entities == 2
		&& !C.Query(E::Collision, Ray(4)).bHit && C.Query(E::Collision, Ray(8)).bHit);
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FCollisionProxy>(B) && R.PublishChanges() && C.Publish());
	MAHO_TEST_REQUIRE(Context, C.Bounds(KOwner, E::Collision)->Max.X == 1);

	const auto Cursor = C.Cursor();
	const auto Version = C.Revision();
	R.GetComponent<FTransformComponent>(A)->Position.X = 5;
	R.GetComponent<FTriggerProxy>(A)->Set = Single(Other, Foreign);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && !C.Publish() && C.Cursor() == Cursor && C.Revision() == Version);
	Trigger.Query.RequiredRevision = Version;
	MAHO_TEST_REQUIRE(Context, C.Query(E::Collision, Ray(0)).bHit && C.Query(E::Trigger, Trigger).bHit);
	R.GetComponent<FTriggerProxy>(A)->Set = Close;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt && C.Stats().Entities == 1);
	Trigger.Query.RequiredRevision = 0;
	MAHO_TEST_REQUIRE(Context, !C.Query(E::Trigger, Trigger).bHit && C.Query(E::Collision, Ray(5)).bHit);
	Objects.Clear();
	MAHO_TEST_REQUIRE(Context, !C.Publish(true) && C.Query(E::Collision, Ray(5)).bHit);
}

void CheckGeometry(FContext& Context, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(64));
	FProxyLibrary Lib(KWorld);
	const FSpatialTriangle Face{ { -1, -1, 0 }, { 1, -1, 0 }, { 0, 1, 0 } };
	std::array Faces{ Face };
	const auto Mesh = Lib.AddMesh(Faces);
	Faces[0] = {};
	MAHO_TEST_REQUIRE(Context, Mesh.IsValid() && !Lib.AddMesh(Faces).IsValid());
	const auto Triangle = Lib.AddTriangle(Face.A, Face.B, Face.C);
	const auto Box = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Rotated = Lib.AddSet(std::array{ FProxyBinding{ Box, 7, FTransform{ {}, { 0, 0, 0.5f } } } });
	const auto ShapeSet = Lib.AddSet(std::array{ FProxyBinding{ Mesh, 0 }, FProxyBinding{ Mesh, 3, { { 5, 0, 0 } } },
		FProxyBinding{ Triangle, 4, { { 10, 0, 0 } } } });
	const auto A = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{}, FCollisionProxy{ ShapeSet },
		FTriggerProxy{ Single(Lib, Box) }, FRenderProxy{ Rotated });
	FSceneCatalog C(R, Lib);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && C.Bounds(A, E::Render)->Max.X > 1.3);
	FSpatialCounters Counts;
	auto Request = Ray(0);
	Request.Query.Counters = &Counts;
	MAHO_TEST_REQUIRE(Context, C.Query(E::Collision, Request).bHit && Counts.MeshVisits == 1 && Counts.LocalNodeVisits);
	const auto AtFive = C.Query(E::Collision, Ray(5));
	const auto AtTen = C.Query(E::Collision, Ray(10));
	MAHO_TEST_REQUIRE(Context, AtFive.bHit && AtTen.bHit && C.Find(E::Collision, AtFive)->Shape == Mesh
		&& C.Find(E::Collision, AtTen)->Shape == Triangle);
	Request.Query.Start.X = Request.Query.End.X = 0.9f;
	Request.Query.Start.Y = Request.Query.End.Y = 0.9f;
	MAHO_TEST_REQUIRE(Context, !C.Query(E::Collision, Request).bHit);
	const auto Cursor = C.Cursor();
	R.GetComponent<FTransformComponent>(A)->Position.X = 2;
	R.GetComponent<FTriggerProxy>(A)->Set = Rotated;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && !C.Publish() && C.Cursor() == Cursor
		&& C.Query(E::Collision, Ray(0)).bHit && C.Query(E::Trigger, Ray(0)).bHit);
	R.GetComponent<FTriggerProxy>(A)->Set = Single(Lib, Box);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt
		&& C.Query(E::Collision, Ray(2)).bHit && C.Query(E::Trigger, Ray(2)).bHit);
	const auto Small = Lib.AddBox({ -0.25f, -0.25f, -0.25f }, { 0.25f, 0.25f, 0.25f });
	R.GetComponent<FTriggerProxy>(A)->Set = Single(Lib, Small);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt
		&& C.Bounds(A, E::Trigger)->Max.X == 2.25 && C.Bounds(A, E::Render)->Max.X > 3.3);
	R.GetComponent<FTransformComponent>(A)->Scale.X = 0;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && !C.Publish() && C.Query(E::Collision, Ray(2)).bHit);
	R.GetComponent<FTransformComponent>(A)->Scale = { -2, 3, 0.5f };
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && C.Query(E::Collision, Ray(-8)).bHit
		&& C.Query(E::Collision, Ray(-18)).bHit && C.Bounds(A, E::Trigger)->Min.Y == -0.75);
	R.GetComponent<FTransformComponent>(A)->RotationEuler.Z = 0.5f;
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FTriggerProxy>(A) && R.PublishChanges()
		&& C.Publish() && C.Query(E::Collision, Ray(2)).bHit);
}

void CheckJournal(FContext& Context, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(16));
	FProxyLibrary Lib(KWorld);
	const auto Unit = Single(Lib, Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 }));
	const auto Large = Single(Lib, Lib.AddBox({ -100, -100, -100 }, { 100, 100, 100 }));
	FSceneCatalog C(R, Lib);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Query(E::Collision, Ray(0)).bHit);
	const auto A = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{}, FCollisionProxy{ Unit, KAllChannels, false });
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Bounds(A) && !C.Query(E::Collision, Ray(0)).bHit);
	R.GetComponent<FCollisionProxy>(A)->bEnabled = true;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt);
	const auto Old = C.Query(E::Collision, Ray(0));
	MAHO_TEST_REQUIRE(Context, Old.bHit && R.DestroyEntity(A));
	const auto B = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{ { 3, 0, 0 } }, FCollisionProxy{ Unit });
	MAHO_TEST_REQUIRE(Context, A.Index == B.Index && A.Generation != B.Generation && R.PublishChanges()
		&& C.Publish() && !C.Stats().bRebuilt && C.Stats().Entities == 2 && !C.Bounds(A) && !C.Find(E::Collision, Old) && C.Query(E::Collision, Ray(3)).bHit);
	R.Query().ForEachChunk<TWrite<FTransformComponent>>([](FEntityChunkInfo, TWriteSpan<FTransformComponent> Values)
	{
		for (auto& V : Values) { V.Position.X += 5; }
	});
	// Move the original occupant before resolving its changed chunk.
	MAHO_TEST_REQUIRE(Context, R.AddComponent(B, FVelocityComponent{}) && R.PublishChanges()
		&& C.Publish() && !C.Stats().bRebuilt && C.Query(E::Collision, Ray(8)).bHit);
	for (std::uint64_t I = 0; I < 128; ++I)
	{
		const auto Emitter = R.CreateEntity(FProxyOwner{ { 4, I } }, FTransformComponent{}, FAudioProxy{ Large });
		MAHO_TEST_REQUIRE(Context, Emitter.IsValid() && R.PublishChanges());
	}
	MAHO_TEST_REQUIRE(Context, C.Publish() && C.Stats().bRebuilt && C.Stats().Entities == 129);
	const FBox3d Area{ { 8, 0, 0 }, { 8, 0, 0 } };
	std::size_t Seen{};
	FSpatialCounters Counts;
	C.Region(E::Collision, Area, [&](const FSceneProxy&) { ++Seen; }, &Counts);
	MAHO_TEST_REQUIRE(Context, Seen == 1 && Counts.Candidates == 1 && Counts.NodeVisits == 1);
	Seen = 0;
	C.Region(E::Audio, Area, [&](const FSceneProxy&) { ++Seen; });
	MAHO_TEST_REQUIRE(Context, Seen == 128);
	const auto Duplicate = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{}, FRenderProxy{ Unit });
	const auto Cursor = C.Cursor();
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && !C.Publish() && Cursor == C.Cursor() && C.Bounds(B));
	MAHO_TEST_REQUIRE(Context, R.DestroyEntity(Duplicate) && R.DestroyEntity(B) && R.PublishChanges()
		&& C.Publish() && !C.Bounds(B) && !C.Query(E::Collision, Ray(8)).bHit);
	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && C.Stats().bRebuilt && !C.Stats().Proxies);
}

// Build an independent baseline at the same ECS window. Compare ordered
// hit identities after resolving both revision-local ordinals.
bool MatchesBaseline(IECSRegistry& R, FProxyLibrary& Lib, const FSceneCatalog& C)
{
	FSceneCatalog Baseline(R, Lib);
	if (!Baseline.Publish() || !Baseline.Stats().bRebuilt || Baseline.MeshCount() != C.MeshCount()) { return false; }
	for (const auto Type : { E::Collision, E::Trigger })
	{
		const auto Same = [&](const FSpatialHit& A, const FSpatialHit& B)
		{
			if (!A.bValid || !B.bValid || A.bHit != B.bHit) { return false; }
			if (!A.bHit) { return true; }
			const auto* P = C.Find(Type, A);
			const auto* Q = Baseline.Find(Type, B);
			return P && Q && A.Id == B.Id && A.Part == B.Part && A.Face == B.Face && A.ExactFraction == B.ExactFraction
				&& P->Entity == Q->Entity && P->Part == Q->Part && P->Slot == Q->Slot && P->Shape == Q->Shape;
		};
		for (const float X : { 0.0f, 4.0f, 8.0f, 12.0f })
		{
			auto Query = Ray(X);
			if (!Same(C.Query(Type, Query), Baseline.Query(Type, Query))) { return false; }
			Query.OperationType = ESpatialOperationType::All;
			std::vector<FSpatialHit> A, B;
			if (!Same(C.Query(Type, Query, &A), Baseline.Query(Type, Query, &B))
				|| !std::ranges::equal(A, B, Same)) { return false; }
			Query.OperationType = ESpatialOperationType::Rectangle;
			Query.Center = { X, 0, 0 };
			Query.HalfAxisU = { 1, 0, 0 };
			Query.HalfAxisV = { 0, 1, 0 };
			if (!Same(C.Query(Type, Query), Baseline.Query(Type, Query))) { return false; }
		}
	}
	return true;
}

void CheckTranslation(FContext& Context, IECSRegistry& R)
{
	// Both endpoint differences round to D and adding D matches both new
	// endpoints. The rounded width is 256 instead of 257.
	constexpr double D = 0x1p60;
	const FBox3d Old{ { 1, 0, 0 }, { 258, 1, 1 } };
	const FBox3d Rounded{ { D, 0, 0 }, { D + 256, 1, 1 } };
	const FVec3d Shift{ D, 0, 0 };
	MAHO_TEST_REQUIRE(Context, Rounded.Min - Old.Min == Shift && Rounded.Max - Old.Max == Shift
		&& Old.Min + Shift == Rounded.Min && Old.Max + Shift == Rounded.Max);
	MAHO_TEST_CHECK(Context, !ProxyDetail::ExactTranslation(Old, Rounded, Shift)
		&& !ProxyDetail::ExactTranslation(Rounded, Old, -Shift));
	constexpr double Max = (std::numeric_limits<double>::max)();
	const FBox3d Far{ { Max, 0, 0 }, { Max, 0, 0 } }, Near{ -Far.Max, -Far.Min };
	MAHO_TEST_CHECK(Context, !ProxyDetail::ExactTranslation(Near, Far, Far.Min - Near.Min));

	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(64));
	FProxyLibrary Lib(KWorld);
	const auto Unit = Single(Lib, Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 }));
	const auto A = R.CreateEntity(FProxyOwner{ KOwner }, FTransformComponent{}, FCollisionProxy{ Unit },
		FTriggerProxy{ Unit }, FAudioProxy{ Unit });
	const auto B = R.CreateEntity(FProxyOwner{ { 11, 11 } }, FTransformComponent{ { 4, 0, 0 } },
		FCollisionProxy{ Unit }, FTriggerProxy{ Unit });
	const auto Hidden = R.CreateEntity(FProxyOwner{ { 12, 12 } }, FTransformComponent{ { 8, 0, 0 } },
		FCollisionProxy{ Unit, KAllChannels, false });
	FSceneCatalog C(R, Lib);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish());
	const auto Height = C.TreeHeight(E::Collision);
	const auto Move = [&](FEntity Entity, float X) { R.GetComponent<FTransformComponent>(Entity)->Position.X = X; };
	const auto Published = [&](std::size_t Collisions, std::size_t Triggers)
	{
		return R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt
			&& C.BulkRefitLeaves(E::Collision) == Collisions && C.BulkRefitLeaves(E::Trigger) == Triggers
			&& !C.BulkRefitLeaves(E::Audio) && MatchesBaseline(R, Lib, C);
	};
	for (const auto X : { 4.0f, 0.0f })
	{
		Move(A, X);
		Move(B, X + 4);
		Move(Hidden, X + 8);
		MAHO_TEST_REQUIRE(Context, Published(3, 2) && C.TreeHeight(E::Collision) == Height
			&& C.Query(E::Collision, Ray(X)).Id == KOwner && !C.Query(E::Collision, Ray(X + 8)).bHit);
		std::size_t Seen{};
		C.Region(E::Collision, { { X, 0, 0 }, { X + 8, 0, 0 } }, [&](const FSceneProxy&) { ++Seen; });
		MAHO_TEST_CHECK(Context, Seen == 2 && C.Stats().Refits == 5);
	}
	Move(A, 4);
	Move(B, 8);
	MAHO_TEST_REQUIRE(Context, Published(0, 2)); // Hidden collision slot untouched.
	Move(A, 0);
	Move(B, 12);
	Move(Hidden, 4);
	MAHO_TEST_REQUIRE(Context, Published(0, 0)); // Complete coverage, opposite directions.
	Move(A, -4);
	Move(B, 8);
	Move(Hidden, 0);
	R.GetComponent<FCollisionProxy>(Hidden)->bEnabled = true;
	MAHO_TEST_REQUIRE(Context, Published(0, 2) && C.Query(E::Collision, Ray(0)).bHit);
	Move(A, 0);
	Move(B, 12);
	Move(Hidden, 4);
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FAudioProxy>(A) && Published(0, 0));
	Move(A, 4);
	Move(B, 16);
	Move(Hidden, 8);
	const auto Taller = Lib.AddBox({ -1, -1, -1 }, { 1, 1, std::nextafter(1.0f, 2.0f) });
	R.GetComponent<FCollisionProxy>(B)->Set = Single(Lib, Taller);
	MAHO_TEST_REQUIRE(Context, Published(0, 2)); // Only the collision maximum Z differs by one float ULP.
	MAHO_TEST_CHECK(Context, C.Publish() && !C.BulkRefitLeaves(E::Trigger));
}

void CheckTransaction(FContext& Context, IECSRegistry& R)
{
	R.Clear();
	MAHO_TEST_REQUIRE(Context, R.ConfigureChanges(64));
	FProxyLibrary Lib(KWorld);
	const FSpatialTriangle T{ { -1, -1, 0 }, { 1, -1, 0 }, { 0, 1, 0 } };
	const auto Mesh = Lib.AddMesh(std::array{ T, T });
	const auto OtherMesh = Lib.AddMesh(std::array{ T });
	const auto Unit = Lib.AddBox({ -1, -1, -1 }, { 1, 1, 1 });
	const auto Direct = Single(Lib, Unit);
	const auto Shared = Single(Lib, Mesh);
	const auto Replacement = Single(Lib, OtherMesh);
	const auto Pair = Lib.AddSet(std::array{ FProxyBinding{ Mesh, 1 }, FProxyBinding{ Mesh, 7 } });
	const auto Invalid = Lib.AddSet(std::array{ FProxyBinding{ Unit, 7, { {}, { 0, 0, 0.5f } } } });
	const FEntityGuid Second{ 12, 11 };
	// Reverse creation order. Editing A must renumber B, despite B having no journal entry.
	const auto B = R.CreateEntity(FProxyOwner{ KOwner, 8 }, FTransformComponent{}, FCollisionProxy{ Shared });
	const auto A = R.CreateEntity(FProxyOwner{ KOwner, 5 }, FTransformComponent{}, FCollisionProxy{ Shared },
		FTriggerProxy{ Shared });
	const auto D = R.CreateEntity(FProxyOwner{ Second }, FTransformComponent{ { 4, 0, 0 } }, FTriggerProxy{ Direct });
	FSceneCatalog C(R, Lib);
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && C.MeshCount() == 1);
	const auto Old = C.Query(E::Collision, Ray(0));
	const auto Cursor = C.Cursor();
	MAHO_TEST_REQUIRE(Context, Old.bHit && Old.Face == 0 && Old.Part == 0 && C.Find(E::Collision, Old)->Entity == A);

	R.GetComponent<FCollisionProxy>(A)->Set = Pair;
	R.GetComponent<FTriggerProxy>(A)->Set = Replacement;
	R.GetComponent<FTriggerProxy>(D)->Set = Invalid;
	MAHO_TEST_REQUIRE(Context, R.AddComponent(D, FAudioProxy{ Shared }) && R.PublishChanges() && !C.Publish()
		&& C.Cursor() == Cursor && C.Revision() == Old.Revision && C.MeshCount() == 1 && C.Find(E::Collision, Old)
		&& !C.Bounds(D, E::Audio) && C.Query(E::Trigger, Ray(4)).bHit);
	R.GetComponent<FTriggerProxy>(D)->Set = Direct;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt && C.Stats().Entities == 2
		&& C.MeshCount() == 2 && !C.Find(E::Collision, Old) && MatchesBaseline(R, Lib, C));
	auto All = Ray(0);
	All.OperationType = ESpatialOperationType::All;
	std::vector<FSpatialHit> Hits;
	MAHO_TEST_REQUIRE(Context, C.Query(E::Collision, All, &Hits).bHit && Hits.size() == 6);
	for (std::size_t I = 0; I < Hits.size(); ++I)
	{
		const auto* P = C.Find(E::Collision, Hits[I]);
		MAHO_TEST_REQUIRE(Context, P && P->Entity == (I < 4 ? A : B) && P->Slot == (I < 2 ? 1u : 7u)
			&& Hits[I].Part == (I < 4 ? I / 2 : 3) && Hits[I].Face == I % 2);
	}

	// Exchange logical identities, remove a use, destroy a generation and
	// create another on the vacated slot within one journal publication.
	*R.GetComponent<FProxyOwner>(A) = { Second };
	*R.GetComponent<FProxyOwner>(D) = { KOwner, 5 };
	MAHO_TEST_REQUIRE(Context, R.RemoveComponent<FTriggerProxy>(A) && R.DestroyEntity(B));
	const auto New = R.CreateEntity(FProxyOwner{ KOwner, 8 }, FTransformComponent{ { 8, 0, 0 } },
		FCollisionProxy{ Replacement });
	MAHO_TEST_REQUIRE(Context, New.Index == B.Index && New != B && R.PublishChanges() && C.Publish()
		&& !C.Stats().bRebuilt && !C.Bounds(B) && C.Bounds(New) && C.MeshCount() == 2 && MatchesBaseline(R, Lib, C));
	// A broad-only reference does not keep a cooked mesh alive. Disabled
	// declarations retain their component and ordinal but leave exact search.
	R.GetComponent<FCollisionProxy>(A)->Set = Direct;
	R.GetComponent<FCollisionProxy>(New)->bEnabled = false;
	MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt && !C.MeshCount()
		&& C.Bounds(D, E::Audio) && !C.Bounds(New) && MatchesBaseline(R, Lib, C));
	R.GetComponent<FCollisionProxy>(New)->bEnabled = true;
	for (std::size_t I = 0; I < 32; ++I)
	{
		R.GetComponent<FCollisionProxy>(New)->Set = I % 2 ? Shared : Replacement;
		R.GetComponent<FCollisionProxy>(A)->Set = I % 2 ? Direct : Replacement;
		MAHO_TEST_REQUIRE(Context, R.PublishChanges() && C.Publish() && !C.Stats().bRebuilt
			&& C.MeshCount() == 1 && !C.ReorderedRows() && MatchesBaseline(R, Lib, C));
	}
}

void CheckProxy(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, World && World->GetRegistry());
	Context.Report(std::format("Spatial hit bytes={} provenance offset={}", sizeof(FSpatialHit),
		offsetof(FSpatialHit, SourceGeneration)));
	CheckDeclarations(Context, *World);
	if (!Context.IsAborted()) { CheckGeometry(Context, *World->GetRegistry()); }
	if (!Context.IsAborted()) { CheckTransaction(Context, *World->GetRegistry()); }
	if (!Context.IsAborted()) { CheckTranslation(Context, *World->GetRegistry()); }
	if (!Context.IsAborted()) { CheckJournal(Context, *World->GetRegistry()); }
}
} // namespace

MAHO_TEST_CASE("World.SceneProxy", CheckProxy)
