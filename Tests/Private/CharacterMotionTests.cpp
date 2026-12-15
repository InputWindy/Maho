/// @file Continuous capsule contact, mode-time conservation and failure isolation.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/CharacterMotion.h>

#include <array>
#include <cmath>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using E = ECharacterMotionStatus;
using M = ECharacterMotionMode;
using FContext = Test::FCaseContext;
constexpr FCharacterConfig Config{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
constexpr FCharacterMotionState Start{ { 0, 2.25f, 0 }, M::Air };
constexpr FCharacterMotionInput Rates{ { 2, -4, 0 }, { 6, 0, 0 }, { 2, 0, 3 } };
constexpr FVec3 OnFloor{ 0, 0.75f, 0 };
const auto Floor = FSpatialShape::Box({ 1, 1 }, { -20, -1, -20 }, { 20, 0, 20 });

bool Near(float A, float B) { return std::abs(A - B) < 1e-5f; }

void Landing(FContext& C)
{
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Floor }));
	FCharacterMotion Solver;
	auto State = Start;
	const auto Hit = Solver.Step(Index, Config, State, Rates, 1);
	// Bottom clearance 1.5 m, vertical rate -4 m/s. x = 2*3/8 + 6*5/8 + 2.
	MAHO_TEST_REQUIRE(C, Hit.Completed() && Hit.AirSeconds == 0.375 && Hit.GroundSeconds == 0.625
		&& Hit.StoppedSeconds == 0 && Hit.RemainingSeconds == 0 && Hit.Segments == 2);
	MAHO_TEST_CHECK(C, Hit.Landing == Floor.Id && Hit.Support == Floor.Id && !Hit.Blocker.IsValid()
		&& Hit.Sweeps > 1 && Hit.Counters.ExactTests > 1 && State.Mode == M::Ground);
	MAHO_TEST_CHECK(C, Near(State.Center.X, 6.5f) && Near(State.Center.Y, 0.75f) && Near(State.Center.Z, 3)
		&& Near(Hit.Displacement.X, 6.5f) && Near(Hit.Displacement.Y, -1.5f));

	State = Start;
	const auto AtEnd = Solver.Step(Index, Config, State, Rates, 0.375f, 1);
	MAHO_TEST_REQUIRE(C, AtEnd.Completed() && AtEnd.Segments == 1 && AtEnd.AirSeconds == 0.375
		&& AtEnd.GroundSeconds == 0 && AtEnd.RemainingSeconds == 0 && AtEnd.Landing == Floor.Id
		&& State.Mode == M::Ground && Near(State.Center.X, 1.5f));
	const auto Later = Solver.Step(Index, Config, State, Rates, 0.625f);
	MAHO_TEST_CHECK(C, Later.Completed() && !Later.Landing.IsValid() && Near(State.Center.X, Hit.Displacement.X)
		&& Near(State.Center.Z, Hit.Displacement.Z));

	State = { OnFloor, M::Air };
	const auto Touching = Solver.Step(Index, Config, State, Rates, 1);
	MAHO_TEST_CHECK(C, Touching.Completed() && Touching.Segments == 2 && Touching.AirSeconds == 0
		&& Touching.GroundSeconds == 1 && Touching.Landing == Floor.Id && Near(State.Center.X, 8));
	const auto Idle = Solver.Step(Index, Config, State, {}, 1);
	MAHO_TEST_CHECK(C, Idle.Completed() && Idle.Support == Floor.Id && Idle.GroundSeconds == 1
		&& Near(Idle.Displacement.X, 0) && Near(Idle.Displacement.Z, 0));
	const FCharacterMotionInput Carry{ {}, {}, { -3, 0, -4 } };
	const auto Carried = Solver.Step(Index, Config, State, Carry, 1);
	MAHO_TEST_CHECK(C, Carried.Completed() && Near(Carried.Displacement.X, -3) && Near(Carried.Displacement.Z, -4));

	bool Good = true;
	const auto Before = FMemory::CaptureSnapshot();
	for (int I = 0; I < 1024; ++I)
	{
		State = Start;
		const auto R = Solver.Step(Index, Config, State, Rates, 1);
		Good &= R.Completed() && R.Sweeps == Hit.Sweeps && R.Counters.ExactTests == Hit.Counters.ExactTests
			&& Near(State.Center.X, 6.5f);
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Good && Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
}

void Obstacles(FContext& C)
{
	const auto Wall = FSpatialShape::Box({ 1, 2 }, { 2, 0, -10 }, { 2.01f, 6, 10 });
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Wall, Floor }));
	FCharacterMotion Solver;
	auto State = Start;
	const FCharacterMotionInput Drift{ {}, {}, { 4, 0, 0 } };
	const auto Air = Solver.Step(Index, Config, State, Drift, 1);
	MAHO_TEST_REQUIRE(C, Air.Completed() && Air.Blocker == Wall.Id && !Air.Landing.IsValid()
		&& State.Mode == M::Air && Near(State.Center.X, 1.75f) && Near(State.Center.Y, Start.Center.Y));
	MAHO_TEST_CHECK(C, Air.AirSeconds == 0.4375 && Air.StoppedSeconds == 0.5625
		&& Air.GroundSeconds == 0 && Air.RemainingSeconds == 0);
	const auto Pinned = Solver.Step(Index, Config, State, Drift, 1);
	MAHO_TEST_CHECK(C, Pinned.Completed() && Pinned.AirSeconds == 0 && Pinned.StoppedSeconds == 1
		&& Pinned.Segments == 1 && Pinned.Blocker == Wall.Id);
	State = Start;
	const auto Both = Solver.Step(Index, Config, State, Rates, 1);
	MAHO_TEST_REQUIRE(C, Both.Completed() && Both.Landing == Floor.Id && Both.Blocker == Wall.Id);
	MAHO_TEST_CHECK(C, Near(State.Center.X, 1.75f) && Near(State.Center.Z, 3) && State.Mode == M::Ground);

	const auto Ledge = FSpatialShape::Box({ 1, 3 }, { -1, -1, -1 }, { 1, 0, 1 });
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Ledge }, 2));
	State = { OnFloor, M::Ground };
	const auto Depart = Solver.Step(Index, Config, State, Drift, 0.5f);
	MAHO_TEST_CHECK(C, Depart.Completed() && !Depart.Support.IsValid() && State.Mode == M::Air
		&& Near(State.Center.X, 2) && Depart.GroundSeconds == 0.5);
	const auto Free = Solver.Step(Index, Config, State, Rates, 0.5f);
	MAHO_TEST_CHECK(C, Free.Completed() && Free.AirSeconds == 0.5 && Near(Free.Displacement.Y, -2));
}

void Reject(FContext& C)
{
	FSpatialIndex Index;
	FCharacterMotion Solver;
	const auto Check = [&](FCharacterMotionState Initial, const FCharacterMotionInput& Input,
		float Seconds, std::uint32_t Limit, E Expected, double Remaining)
	{
		auto State = Initial;
		const auto R = Solver.Step(Index, Config, State, Input, Seconds, Limit);
		MAHO_TEST_CHECK(C, !R.Completed() && R.Status == Expected && R.RemainingSeconds == Remaining
			&& State.Mode == Initial.Mode && FVec3d::FromFloat(Initial.Center) == FVec3d::FromFloat(State.Center));
	};
	Check(Start, Rates, 1, 2, E::Unavailable, 1);
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Floor }));
	Check(Start, Rates, 1, 0, E::IterationLimit, 1);
	Check(Start, Rates, 1, 1, E::IterationLimit, 0.625);
	Check({ OnFloor, M::Air }, Rates, 1, 1, E::IterationLimit, 1);
	Check({ { 0, 0.6f, 0 }, M::Air }, {}, 1, 2, E::Penetrating, 1);
	Check(Start, Rates, 0, 2, E::InvalidInput, 0);
	Check(Start, Rates, std::numeric_limits<float>::infinity(), 2, E::InvalidInput, 0);
	Check(Start, { {}, {}, { 0, 1, 0 } }, 1, 2, E::InvalidInput, 1);
	Check(Start, { {}, { 0, -1, 0 }, {} }, 1, 2, E::InvalidInput, 1);
	Check(Start, { { std::numeric_limits<float>::quiet_NaN(), 0, 0 } }, 1, 2, E::InvalidInput, 1);
	Check(Start, { { 0, -1e-10f, 0 } }, 1, 2, E::PrecisionLoss, 1);
	Check(Start, { { 2, -1e-10f, 0 } }, 1, 2, E::PrecisionLoss, 1);
	Check(Start, { { 2, -4, 0 }, { 1e-10f, 0, 0 } }, 1, 2, E::PrecisionLoss, 0.625);
	const auto Roof = FSpatialShape::Box({ 1, 4 }, { -1, 1.4f, -1 }, { 1, 3, 1 });
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Floor, Roof }, 2));
	Check({ OnFloor, M::Ground }, {}, 1, 2, E::IterationLimit, 1);
}

void CharacterMotion(FContext& C)
{
	Landing(C);
	if (!C.IsAborted()) { Obstacles(C); }
	if (!C.IsAborted()) { Reject(C); }
}
} // namespace

MAHO_TEST_CASE("World.CharacterMotion", CharacterMotion)
