/// @file Three-dimensional swept pose, crease motion and atomic failure.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/CharacterPoseMotion.h>

#include <array>
#include <chrono>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = ECharacterMotionStatus;
constexpr FCharacterConfig Config{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
const auto Wall = FSpatialShape::Box({ 1, 1 }, { 2, -10, -10 }, { 2.01f, 10, 10 });
const auto SideWall = FSpatialShape::Box({ 1, 2 }, { -10, -10, 2 }, { 10, 10, 2.01f });
const auto Turn = FQuat::FromAxisAngle({ 0, 1, 0 }, KPi / 2);
const auto Pitch = FQuat::FromAxisAngle({ 1, 0, 0 }, KPi / 2);

bool Near(FVec3 A, FVec3 B)
{
	return (A - B).Length() < 1e-5f;
}

void CheckPose(FContext& C)
{
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Wall }));
	FCharacterPose Pose{ {}, Turn };
	const auto Slide = SolveCharacterPose(Index, Config, Pose, { 4, 2, 3 }, Pitch, 4);
	MAHO_TEST_REQUIRE(C, Slide.Completed() && Slide.Blocker == Wall.Id && Slide.Contacts == 1
		&& Slide.Sweeps == 4 && Near(Slide.Displacement, { 1.75f, 2, 3 }) && Near(Pose.Center, Slide.Displacement));
	// Pitch takes up to +Z, then yaw takes +Z to +X. Translation is already world-space.
	MAHO_TEST_CHECK(C, Near(Pose.Rotation.RotateVector({ 0, 1, 0 }), { 1, 0, 0 }));
	const auto Pinned = SolveCharacterPose(Index, Config, Pose, { 1, 0, 0 }, Pitch, 3);
	MAHO_TEST_CHECK(C, Pinned.Completed() && Pinned.Blocker == Wall.Id && Near(Pinned.Displacement, {})
		&& Near(Pose.Rotation.RotateVector({ 0, 1, 0 }), { 0, -1, 0 }));
	const auto Spin = SolveCharacterPose(Index, Config, Pose, {}, Pitch, 1);
	MAHO_TEST_CHECK(C, Spin.Completed() && !Spin.Blocker.IsValid() && Near(Spin.Displacement, {})
		&& Near(Pose.Rotation.RotateVector({ 0, 1, 0 }), { -1, 0, 0 }));
	const auto Away = SolveCharacterPose(Index, Config, Pose, { -1, 0, 1 }, {}, 3);
	MAHO_TEST_CHECK(C, Away.Completed() && Away.Contacts == 0 && Near(Pose.Center, { 0.75f, 2, 4 }));
	const auto Touch = SolveCharacterPose(Index, Config, Pose, { 1, 0, 0 }, {}, 3);
	MAHO_TEST_CHECK(C, Touch.Completed() && Touch.Blocker == Wall.Id && Near(Pose.Center, { 1.75f, 2, 4 }));

	// 2 - float(0.3) rounds into the box under round-to-nearest.
	auto Wider = Config;
	Wider.Radius = 0.3f;
	Pose = {};
	for (int I = 0; I < 4; ++I)
	{
		const auto R = SolveCharacterPose(Index, Wider, Pose, { 4, 1, 0 }, {}, 4);
		MAHO_TEST_REQUIRE(C, R.Completed() && R.Blocker == Wall.Id && R.Contacts == 1
			&& static_cast<double>(Pose.Center.X) + Wider.Radius <= 2.0
			&& Near(Pose.Center, { 1.7f, static_cast<float>(I + 1), 0 }));
	}
}

void CheckPlanes(FContext& C)
{
	FSpatialIndex Index;
	// Simultaneous contacts use the identity tie-break independently of input order.
	for (const auto& Shapes : { std::array{ Wall, SideWall }, std::array{ SideWall, Wall } })
	{
		MAHO_TEST_REQUIRE(C, Index.Build(Shapes, Index.Revision() + 1));
		FCharacterPose Pose{};
		const auto R = SolveCharacterPose(Index, Config, Pose, { 4, 2, 4 }, {}, 5);
		MAHO_TEST_REQUIRE(C, R.Completed() && R.Blocker == Wall.Id && R.Contacts == 2
			&& Near(Pose.Center, { 1.75f, 2, 1.75f }));
	}

	// The second wall is z-x=1. Reprojection onto it alone points into the first wall.
	const auto Oblique = FSpatialShape::Triangle({ 2, 1 }, { -10, -10, -9 }, { 10, -10, 11 }, { 0, 20, 1 });
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Oblique, Wall }, 3));
	FCharacterPose Pose{};
	const auto Corner = SolveCharacterPose(Index, Config, Pose, { 4, 2, 4 }, {}, 5);
	MAHO_TEST_REQUIRE(C, Corner.Completed() && Corner.Contacts == 2 && Corner.Blocker == Wall.Id
		&& Near(Pose.Center, { 1.75f, 2, 2.75f - std::sqrt(2.0f) * Config.Radius }));

	// Sloped plane y=x. The lower capsule hemisphere touches at y-x=H+sqrt(2)*R.
	const auto Ramp = FSpatialShape::Triangle({ 2, 2 }, { -12, -12, -10 }, { 12, 12, -10 }, { 0, 0, 20 });
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Ramp }, 4));
	Pose = { { 0, 3, 0 } };
	const auto Slope = SolveCharacterPose(Index, Config, Pose, { 2, -2, 3 }, {}, 4);
	const float X = (3 - Config.HalfSegment - std::sqrt(2.0f) * Config.Radius) / 2;
	MAHO_TEST_REQUIRE(C, Slope.Completed() && Slope.Blocker == Ramp.Id && Slope.Contacts == 1
		&& Near(Pose.Center, { X, 3 - X, 3 }));
}

void CheckFailure(FContext& C)
{
	FSpatialIndex Index;
	const auto Reject = [&](FVec3 Center, FVec3 Delta, FQuat Rotation, std::uint32_t Budget, E Status)
	{
		FCharacterPose Pose{ Center, Pitch };
		const auto R = SolveCharacterPose(Index, Config, Pose, Delta, Rotation, Budget);
		MAHO_TEST_CHECK(C, !R.Completed() && R.Status == Status && R.Sweeps <= Budget
			&& FVec3d::FromFloat(Pose.Center) == FVec3d::FromFloat(Center) && Near(R.Displacement, {})
			&& Pose.Rotation.X == Pitch.X && Pose.Rotation.Y == Pitch.Y
			&& Pose.Rotation.Z == Pitch.Z && Pose.Rotation.W == Pitch.W);
	};
	Reject({}, {}, Turn, 1, E::Unavailable);
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Wall, SideWall }));
	for (std::uint32_t Budget = 0; Budget < 5; ++Budget)
	{
		Reject({}, { 4, 2, 4 }, Turn, Budget, E::IterationLimit);
	}
	Reject({ 1.75f, 0, 2 }, { 1, 1, 0 }, Turn, 5, E::Penetrating);
	Reject({ 2, 0, 0 }, {}, Turn, 5, E::Penetrating);
	Reject({ 1, 0, 0 }, { 1e-12f, 0, 0 }, Turn, 5, E::PrecisionLoss);
	Reject({ 0x1p26f, 0, 0 }, { 1, 1, 0 }, Turn, 5, E::PrecisionLoss);
	constexpr auto Max = (std::numeric_limits<float>::max)();
	Reject({ Max, 0, 0 }, { Max, 0, 0 }, Turn, 5, E::PrecisionLoss);
	Reject({}, { 0, std::numeric_limits<float>::infinity(), 0 }, {}, 5, E::InvalidInput);
	Reject({}, {}, { 0, 0, 0, 0 }, 5, E::InvalidInput);
	Reject({}, {}, { 0, 0, 0, 2 }, 5, E::InvalidInput);
	Reject({}, {}, { std::numeric_limits<float>::quiet_NaN(), 0, 0, 0 }, 5, E::InvalidInput);
	FCharacterPose Invalid{ {}, { 1, 1, 0, 0 } };
	MAHO_TEST_CHECK(C, SolveCharacterPose(Index, Config, Invalid, {}, Turn, 1).Status == E::InvalidInput);
}

void Measure(FContext& C)
{
	using Clock = std::chrono::steady_clock;
	FSpatialIndex Index;
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Wall, SideWall }));
	for (const auto Delta : { FVec3{ 1, 2, 1 }, FVec3{ 4, 2, 1 }, FVec3{ 4, 2, 4 } })
	{
		FCharacterPose Pose{};
		const auto Ref = SolveCharacterPose(Index, Config, Pose, Delta, Turn, 5);
		MAHO_TEST_REQUIRE(C, Ref.Completed());
		std::array<long long, 101> Ns{};
		constexpr int Batch = 64;
		bool Good = true;
		const auto Before = FMemory::CaptureSnapshot();
		for (auto& Sample : Ns)
		{
			const auto Start = Clock::now();
			for (int I = 0; I < Batch; ++I)
			{
				Pose = {};
				const auto R = SolveCharacterPose(Index, Config, Pose, Delta, Turn, 5);
				Good &= R.Completed() && R.Sweeps == Ref.Sweeps && R.Counters.ExactTests == Ref.Counters.ExactTests
					&& Near(Pose.Center, Ref.Displacement);
			}
			Sample = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Start).count() / Batch;
		}
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(C, Good && Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
		std::sort(Ns.begin(), Ns.end());
		C.Report("contacts=" + std::to_string(Ref.Contacts) + " queries=" + std::to_string(Ref.Sweeps)
			+ " exact=" + std::to_string(Ref.Counters.ExactTests) + " ns/solve (64 per batch) p50="
			+ std::to_string(Ns[50]) + " p99=" + std::to_string(Ns[99]) + " max=" + std::to_string(Ns.back()));
	}
}

void CharacterPoseMotion(FContext& C)
{
	CheckPose(C);
	if (!C.IsAborted()) { CheckPlanes(C); }
	if (!C.IsAborted()) { CheckFailure(C); }
	if (!C.IsAborted()) { Measure(C); }
}
} // namespace

MAHO_TEST_CASE("World.CharacterPoseMotion", CharacterPoseMotion)
