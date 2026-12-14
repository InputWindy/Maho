#include "TestFramework.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/GameplaySession.h"

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
constexpr FCharacterConfig Config{ 0.25f, 0.5f, 5, 5, 9.81f, 0.3f, KPi / 4 };
constexpr FVec3 Start{ 0, 0.75f, 0 };
constexpr FVec3 Right{ 1, 0, 0 };
constexpr float Dt = 1.0f / 60;
const auto Ground = FSpatialShape::Box({ 1, 1 }, { -100, -1, -100 }, { 100, 0, 100 });

void CharacterChecks(Test::FCaseContext& Context)
{
	FSpatialIndex Index;
	const auto Wall = FSpatialShape::Box({ 1, 2 }, { 2, 0, -10 }, { 2.001f, 4, 10 });
	auto Trigger = FSpatialShape::Box({ 1, 3 }, { 0.8f, 0, -1 }, { 0.81f, 2, 1 });
	Trigger.bTrigger = true;
	Trigger.Channels = KTriggerChannel;
	const FSpatialShape Corridor[]{ Ground, Wall, Trigger };
	MAHO_TEST_REQUIRE(Context, Index.Build(Corridor));
	FCharacterMotor Actor;
	Actor.State.Center = Start;
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, 1, true));
	MAHO_TEST_CHECK(Context, Actor.State.bGrounded && Actor.State.Support == Ground.Id);
	MAHO_TEST_CHECK(Context, Actor.State.Blocker == Wall.Id && std::abs(Actor.State.Center.X - 1.75f) < 1e-5f);
	MAHO_TEST_CHECK(Context, Actor.Entered.size() == 1 && Actor.Exited.size() == 1 && Actor.Inside.empty());
	for (int I = 0; I < 60; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, { 1, 0, 1 }, false, Dt, true));
		MAHO_TEST_CHECK(Context, Actor.State.Center.X <= 1.75f && Actor.State.bGrounded);
	}
	MAHO_TEST_CHECK(Context, Actor.State.Center.Z > 3 && Actor.State.Sweeps > 0 && Actor.State.Counters.ExactTests > 0);

	Actor.State = {};
	Actor.State.Center = Start;
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, 0.16f, true));
	MAHO_TEST_CHECK(Context, Actor.Inside.size() == 1 && Actor.Entered.size() == 1 && Actor.Exited.empty());
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, false, Dt, true));
	MAHO_TEST_CHECK(Context, Actor.Inside.size() == 1 && Actor.Entered.empty() && Actor.Exited.empty());
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, 0.16f, true));
	MAHO_TEST_CHECK(Context, Actor.Inside.empty() && Actor.Entered.empty() && Actor.Exited.size() == 1);

	Actor.State = {};
	Actor.State.Center = { 1.8f, 0.75f, 0 }; // tangent floor and deep wall overlap
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, false, Dt, true));
	MAHO_TEST_CHECK(Context, Actor.State.bRecovered && Actor.State.Center.X <= 1.75f);
	Actor.State.Center = { 0, 0.70f, 0 };
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, false, Dt, true));
	MAHO_TEST_CHECK(Context, Actor.State.bRecovered && Actor.State.bGrounded);
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, true, Dt, true));
	MAHO_TEST_CHECK(Context, !Actor.State.bGrounded && Actor.State.Velocity.Y > 0);
	for (int I = 0; I < 90; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, false, Dt, true));
	}
	MAHO_TEST_CHECK(Context, Actor.State.bGrounded && std::abs(Actor.State.Center.Y - Start.Y) < 1e-5f);

	const FSpatialShape Roof[]{ Ground, FSpatialShape::Box({ 2, 1 }, { -1, 2, -1 }, { 1, 2.01f, 1 }) };
	MAHO_TEST_REQUIRE(Context, Index.Build(Roof, 2));
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, {}, true, 0.8f, false));
	MAHO_TEST_CHECK(Context, Actor.State.bHitCeiling && Actor.State.bGrounded);

	const FSpatialShape Stair[]{ Ground, FSpatialShape::Box({ 2, 2 }, { 1, 0, -1 }, { 5, 0.25f, 1 }) };
	MAHO_TEST_REQUIRE(Context, Index.Build(Stair, 3));
	bool Stepped = false;
	for (int I = 0; I < 20; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, Dt, false));
		Stepped |= Actor.State.bStepped;
	}
	MAHO_TEST_CHECK(Context, Stepped && Actor.State.bGrounded && std::abs(Actor.State.Center.Y - 1) < 1e-5f);

	const FSpatialShape HighStair[]{ Ground, FSpatialShape::Box({ 2, 3 }, { 1, 0, -1 }, { 5, 0.31f, 1 }) };
	MAHO_TEST_REQUIRE(Context, Index.Build(HighStair, 4));
	Actor.State = {};
	Actor.State.Center = Start;
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, 0.5f, false));
	MAHO_TEST_CHECK(Context, !Actor.State.bStepped && Actor.State.Center.X <= 0.75f);

	const FSpatialShape Corner[]{ Ground, Wall, FSpatialShape::Box({ 2, 4 }, { -10, 0, 2 }, { 10, 4, 3 }) };
	MAHO_TEST_REQUIRE(Context, Index.Build(Corner, 5));
	Actor.State = {};
	Actor.State.Center = Start;
	MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, { 1, 0, 1 }, false, 1, false));
	MAHO_TEST_CHECK(Context, std::abs(Actor.State.Center.X - 1.75f) < 1e-5f &&
		std::abs(Actor.State.Center.Z - 1.75f) < 1e-5f);

	const FSpatialShape Trapped[]{ Ground, FSpatialShape::Box({ 2, 5 }, { -1, 1.4f, -1 }, { 1, 3, 1 }) };
	MAHO_TEST_REQUIRE(Context, Index.Build(Trapped, 6));
	Actor.State = {};
	Actor.State.Center = Start;
	MAHO_TEST_CHECK(Context, !Actor.Step(Index, Config, {}, false, Dt, false));
	MAHO_TEST_CHECK(Context, Actor.bIterationLimit && Actor.Unresolved.LengthSq() > 0 && Actor.State.Center.Y == Start.Y);

	// Approach a walkable and a steep triangular slope from the same flat approach.
	for (const bool Steep : { false, true })
	{
		const FSpatialShape Ramp[]{ Ground,
			FSpatialShape::Triangle({ 3, 1 }, { 1, 0, -5 }, { 1, 0, 5 }, { 5, Steep ? 8.0f : 2.0f, 0 }) };
		MAHO_TEST_REQUIRE(Context, Index.Build(Ramp, Index.Revision() + 1));
		Actor.State = {};
		Actor.State.Center = Start;
		for (int I = 0; I < 36; ++I)
		{
			MAHO_TEST_REQUIRE(Context, Actor.Step(Index, Config, Right, false, Dt, false));
		}
		MAHO_TEST_CHECK(Context, Steep ? Actor.State.Center.X < 1 && Actor.State.Center.Y < 0.76f
			: Actor.State.Center.X > 2.9f && Actor.State.Center.Y > 1.7f);
	}
}

void CameraChecks(Test::FCaseContext& Context)
{
	FCameraComponent Camera;
	Camera.Target = { 0, 0, -1 };
	Camera.FovYRadians = KPi * 0.5f;
	Camera.NearZ = 1;
	Camera.FarZ = 10;
	const FViewRect Rect{ 20, 30, 200, 100 };
	FSimulationView View;
	const float NaN = std::numeric_limits<float>::quiet_NaN();
	MAHO_TEST_CHECK(Context, !View.Set({}, Camera, {}));
	MAHO_TEST_CHECK(Context, !View.Set({ NaN, 0, 0 }, Camera, Rect));
	MAHO_TEST_CHECK(Context, !View.Set(Camera.Target, Camera, Rect));
	MAHO_TEST_REQUIRE(Context, View.Set({}, Camera, Rect));
	MAHO_TEST_CHECK(Context, !View.Project({ NaN, 0, -2 }).bValid);
	MAHO_TEST_CHECK(Context, !View.ProjectBox({ -1, -1, -2 }, { 1, 1, NaN }).bValid);
	const auto Middle = View.Project({ 0, 0, -3 });
	MAHO_TEST_CHECK(Context, Middle.bInView && Middle.Pixel.X == 120 && Middle.Pixel.Y == 80);
	MAHO_TEST_CHECK(Context, View.Project({ 0, 1, -3 }).Pixel.Y < Middle.Pixel.Y);
	MAHO_TEST_CHECK(Context, !View.Project({ 0, 0, 2 }).bInFront);
	MAHO_TEST_CHECK(Context, !View.Project({ 0, 0, -11 }).bInView);
	const auto Clipped = View.ProjectBox({ -1, -1, -2 }, { 1, 1, 1 });
	MAHO_TEST_CHECK(Context, Clipped.bInView && Clipped.bClipped && std::abs(Clipped.Min.X - 0.25f) < 1e-5f);
	const auto Enclosing = View.ProjectBox({ -50, -50, -50 }, { 50, 50, 50 });
	MAHO_TEST_CHECK(Context, Enclosing.bInView && Enclosing.Min.X == 0 && Enclosing.Max.Y == 1);
	MAHO_TEST_CHECK(Context, !View.ProjectBox({ 0, 0, 1 }, { 1, 1, 2 }).bInView);

	FSpatialIndex Index;
	MAHO_TEST_CHECK(Context, !View.Sight(Index, { 0, 0, -3 }, {}).bKnown);
	const auto Column = FSpatialShape::Box({ 4, 1 }, { -0.1f, -1, -2 }, { 0.1f, 1, -1 });
	MAHO_TEST_REQUIRE(Context, Index.Build(std::span{ &Column, 1u }));
	const auto Blocked = View.Sight(Index, { 0, 0, -3 }, {});
	MAHO_TEST_CHECK(Context, Blocked.bKnown && !Blocked.bClear && Blocked.Blocker == Column.Id);
	MAHO_TEST_CHECK(Context, View.Sight(Index, { 2, 0, -3 }, {}).bClear);

	FFollowCamera Follow{ 4, 0.2f, 0, 0, 0.01f, 2 };
	const auto Wall = FSpatialShape::Box({ 4, 2 }, { -3, -2, 3 }, { 3, 2, 4 });
	MAHO_TEST_REQUIRE(Context, Index.Build(std::span{ &Wall, 1u }, 2));
	MAHO_TEST_REQUIRE(Context, Follow.Update(Index, {}, {}, Camera, Rect, Dt));
	MAHO_TEST_CHECK(Context, Follow.Probe.bHit && std::abs(Follow.Arm - 2.8f) < 1e-5f);
	MAHO_TEST_REQUIRE(Context, Index.Build({}, 3));
	MAHO_TEST_REQUIRE(Context, Follow.Update(Index, {}, {}, Camera, Rect, Dt));
	MAHO_TEST_CHECK(Context, Follow.Arm > 2.8f && Follow.Arm < 4);
	const auto Edge = FSpatialShape::Box({ 4, 3 }, { 1.1f, -0.5f, 2.99f }, { 1.2f, 0.5f, 3.01f });
	MAHO_TEST_REQUIRE(Context, Index.Build(std::span{ &Edge, 1u }, 4));
	MAHO_TEST_REQUIRE(Context, Follow.Update(Index, {}, {}, Camera, Rect, Dt, true));
	MAHO_TEST_CHECK(Context, !Follow.Probe.bHit && Follow.NearPlane.bHit && Follow.NearPlane.Id == Edge.Id);
	MAHO_TEST_REQUIRE(Context, Follow.Update(Index, {}, {}, Camera, { 0, 0, 100, 100 }, Dt));
	MAHO_TEST_CHECK(Context, !Follow.NearPlane.bHit);
	MAHO_TEST_REQUIRE(Context, Index.Build(std::span{ &Wall, 1u }, 5));
	Follow.Yaw = KPi;
	MAHO_TEST_REQUIRE(Context, Follow.Update(Index, {}, {}, Camera, Rect, Dt));
	MAHO_TEST_CHECK(Context, !Follow.Probe.bHit && Follow.Position.Z < -3.99f);
	MAHO_TEST_CHECK(Context, !Follow.Update(Index, {}, { 0, 0, 3.5f }, Camera, Rect, Dt));
}
} // namespace

MAHO_TEST_CASE("Simulation.Character", CharacterChecks)
MAHO_TEST_CASE("Simulation.Camera", CameraChecks)
