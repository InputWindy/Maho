/// @file Motion arbitration, numeric boundaries and a real mid-step landing.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/MotionMix.h>

#include <array>
#include <cmath>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using E = EMotionMixType;
using FContext = Test::FCaseContext;
constexpr FCharacterMotionInput Base{ { 2, -4, 0 }, { 4, 0, 0 }, { 1, 0, 2 } };
constexpr auto Max = (std::numeric_limits<float>::max)();
constexpr auto Inf = std::numeric_limits<float>::infinity();
constexpr auto NaN = std::numeric_limits<float>::quiet_NaN();

bool Same(const FCharacterMotionInput& A, const FCharacterMotionInput& B)
{
	return FVec3d::FromFloat(A.AirVelocity) == FVec3d::FromFloat(B.AirVelocity)
		&& FVec3d::FromFloat(A.GroundVelocity) == FVec3d::FromFloat(B.GroundVelocity)
		&& FVec3d::FromFloat(A.ExternalVelocity) == FVec3d::FromFloat(B.ExternalVelocity);
}

void CheckOrder(FContext& C)
{
	auto Out = Base;
	MAHO_TEST_REQUIRE(C, MixMotion(Out, {}, Out));
	MAHO_TEST_CHECK(C, Same(Out, { { 3, -4, 2 }, { 5, 0, 2 } }));
	constexpr std::array Layers{
		FMotionLayer{ 0, E::Add, { -2, 0, 1 } },
		FMotionLayer{ 1, E::Override, { 7, 0, 2 }, -7 },
		FMotionLayer{ 4, E::Override, { 6, 0, 7 }, -2 },
		FMotionLayer{ 5, E::Add, { 1, 0, -2 } },
		FMotionLayer{ 9, E::Override, { 10, 0, 1 }, -2 },
		FMotionLayer{ 10, E::Limit, {}, 0, 12 },
		FMotionLayer{ 11, E::Limit, {}, 0, 5 },
		FMotionLayer{ 12, E::Limit, {}, 0, 9 }
	};
	MAHO_TEST_REQUIRE(C, MixMotion(Base, std::span{ Layers }.first(5), Out));
	MAHO_TEST_CHECK(C, Same(Out, { { 6, -4, 8 }, { 6, 0, 8 } }));
	MAHO_TEST_REQUIRE(C, MixMotion(Base, Layers, Out));
	MAHO_TEST_CHECK(C, Same(Out, { { 3, -4, 4 }, { 3, 0, 4 } }));
	// A float accumulator would lose the unit before the two large terms cancel.
	constexpr std::array Ordered{
		FMotionLayer{ 0, E::Add, { 16777216, 0, 0 } },
		FMotionLayer{ 1, E::Add, { 1, 0, 0 } },
		FMotionLayer{ 2, E::Add, { -16777216, 0, 0 } }
	};
	MAHO_TEST_REQUIRE(C, MixMotion({}, Ordered, Out));
	MAHO_TEST_CHECK(C, Out.AirVelocity.X == 1 && Out.GroundVelocity.X == 1);
}

void CheckLimits(FContext& C)
{
	constexpr auto Tiny = std::numeric_limits<float>::denorm_min();
	constexpr FCharacterMotionInput Large{ { Max, -3, 0 }, { Max, 0, 0 }, { Max, 0, 0 } };
	FCharacterMotionInput Out;
	std::array Cap{ FMotionLayer{ 1, E::Limit, {}, 0, 2 } };
	MAHO_TEST_REQUIRE(C, MixMotion(Large, Cap, Out));
	MAHO_TEST_CHECK(C, Same(Out, { { 2, -3, 0 }, { 2, 0, 0 } }));
	constexpr std::array Override{
		FMotionLayer{ 1, E::Override, { Max, 0, Max } },
		FMotionLayer{ 2, E::Limit, {}, 0, 3 }
	};
	MAHO_TEST_REQUIRE(C, MixMotion(Base, Override, Out));
	MAHO_TEST_CHECK(C, Out.AirVelocity.Y == -4 && Out.GroundVelocity.Y == 0
		&& Out.AirVelocity.X == Out.GroundVelocity.X && Out.AirVelocity.Z == Out.GroundVelocity.Z
		&& FVec3d::FromFloat(Out.GroundVelocity).LengthSq() <= 9 && Out.GroundVelocity.X > 2.12f);
	Cap.front().MaxSpeed = 0;
	MAHO_TEST_REQUIRE(C, MixMotion(Base, Cap, Out));
	MAHO_TEST_CHECK(C, Same(Out, { { 0, -4, 0 }, {}, {} }));
	Cap.front().MaxSpeed = Tiny;
	MAHO_TEST_REQUIRE(C, MixMotion(Large, Cap, Out));
	MAHO_TEST_CHECK(C, Same(Out, { { Tiny, -3, 0 }, { Tiny, 0, 0 } }));
	MAHO_TEST_REQUIRE(C, MixMotion({ {}, {}, { Max, 0, Max } }, Cap, Out));
	MAHO_TEST_CHECK(C, FVec3d::FromFloat(Out.GroundVelocity).LengthSq() <= static_cast<double>(Tiny) * Tiny);
}

void CheckErrors(FContext& C)
{
	const auto Reject = [&](FCharacterMotionInput Input, std::span<const FMotionLayer> Layers)
	{
		auto Out = Base;
		MAHO_TEST_CHECK(C, !MixMotion(Input, Layers, Out) && Same(Out, Base));
	};
	Reject({ { 0, NaN, 0 } }, {});
	Reject({ {}, { 0, 1, 0 } }, {});
	Reject({ {}, {}, { 0, 1, 0 } }, {});
	Reject({ {}, {}, { Inf, 0, 0 } }, {});
	Reject({ {}, { Max, 0, 0 } }, {});
	Reject({ { 0, Max, 0 } }, {});
	Reject({ {}, { Max, 0, 0 }, { Max, 0, 0 } }, {});
	constexpr FMotionLayer First{ 1, E::Override, { 1, 0, 0 }, 1 };
	for (const auto Bad : { FMotionLayer{ 1, E::Add }, FMotionLayer{ 0, E::Override },
		FMotionLayer{ 2, static_cast<E>(255) }, FMotionLayer{ 2, E::Add, { 0, 1, 0 } },
		FMotionLayer{ 2, E::Override, { 0, -1, 0 } }, FMotionLayer{ 2, E::Override, { NaN, 0, 0 } },
		FMotionLayer{ 2, E::Add, { Inf, 0, 0 } }, FMotionLayer{ 2, E::Add, {}, 1 },
		FMotionLayer{ 2, E::Limit, { 1, 0, 0 } }, FMotionLayer{ 2, E::Limit, {}, 0, -1 },
		FMotionLayer{ 2, E::Limit, {}, 0, NaN }, FMotionLayer{ 2, E::Limit, {}, 0, Inf } })
	{
		Reject(Base, std::array{ First, Bad });
	}
}

void CheckLanding(FContext& C)
{
	const auto Floor = FSpatialShape::Box({ 1, 4 }, { -20, -1, -20 }, { 20, 0, 20 });
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Floor }));
	constexpr FCharacterConfig Config{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
	constexpr FCharacterMotionState Start{ { 0, 2.25f, 0 }, ECharacterMotionMode::Air };
	constexpr std::array Layers{ FMotionLayer{ 2, E::Add, { 0, 0, -2 } }, FMotionLayer{ 5, E::Limit, {}, 0, 4 } };
	FCharacterMotionInput Out;
	MAHO_TEST_REQUIRE(C, MixMotion(Base, Layers, Out) && Same(Out, { { 3, -4, 0 }, { 4, 0, 0 } }));
	FCharacterMotion Solver;
	auto State = Start;
	const auto Hit = Solver.Step(Index, Config, State, Out, 1);
	// 1.5 m of clearance. Air contributes 3 * 3/8, ground contributes 4 * 5/8.
	MAHO_TEST_REQUIRE(C, Hit.Completed() && Hit.Landing == Floor.Id && Hit.Support == Floor.Id
		&& Hit.AirSeconds == 0.375 && Hit.GroundSeconds == 0.625 && State.Mode == ECharacterMotionMode::Ground);
	MAHO_TEST_CHECK(C, std::abs(State.Center.X - 3.625f) < 1e-5f && std::abs(State.Center.Y - 0.75f) < 1e-5f
		&& State.Center.Z == 0);

	const auto Before = FMemory::CaptureSnapshot();
	for (int I = 0; I < 512; ++I)
	{
		State = Start;
		MAHO_TEST_REQUIRE(C, MixMotion(Base, Layers, Out) && Solver.Step(Index, Config, State, Out, 1).Completed()
			&& std::abs(State.Center.X - 3.625f) < 1e-5f);
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
}

void CheckMotionMix(FContext& C)
{
	CheckOrder(C);
	CheckLimits(C);
	CheckErrors(C);
	CheckLanding(C);
}
} // namespace

MAHO_TEST_CASE("World.MotionMix", CheckMotionMix)
