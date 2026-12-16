/// @file Authorised swept movement and distance-clocked point events.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ControlledLocomotion.h>

#include <chrono>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using Ctx = Test::FCaseContext;
using E = ELocomotionStatus;
constexpr FCharacterConfig Config{ 0.25f, 0.5f, 1, 0, 9, 0.2f, KPi / 4 };
const auto Wall = FSpatialShape::Box({ 2, 1 }, { 3.25f, -10, -10 }, { 4, 10, 10 });
constexpr FVec3 Slide{ 6, 4, 0 };
constexpr FObjectEvent Sentinel{ 77, 77 };

void CheckTravel(Ctx& C, const FSpatialIndex& Index, const FObjectPlayback& Clip)
{
	FLocomotionState State;
	std::array<FObjectEvent, 4> Events;
	Events.fill(Sentinel);
	const auto Short = AdvanceLocomotion(Index, Config, Clip, State, 1, Slide, {}, 4, 1,
		std::span{ Events }.first(2));
	MAHO_TEST_REQUIRE(C, Short.Status == E::PlaybackFailed && Short.Playback == EPlaybackStatus::InsufficientCapacity
		&& State.Step == 0 && State.Tick == 0 && State.Pose.Center.X == 0 && State.Pose.Center.Y == 0
		&& Events[0] == Sentinel && Events[1] == Sentinel);

	const auto R = AdvanceLocomotion(Index, Config, Clip, State, 1, Slide, {}, 4, 1, Events);
	const std::array<FObjectEvent, 4> Expected{ { { 1, 11 }, { 4, 22 }, { 5, 11 }, Sentinel } };
	MAHO_TEST_REQUIRE(C, R.Completed() && R.Motion.Blocker == Wall.Id && R.Distance == 5
		&& R.Frame.EventCount == 3 && R.Frame.Pose.Translation.Y == 1 && Events == Expected
		&& State.Step == 1 && State.Tick == 5 && State.Fraction == 0
		&& State.Pose.Center.X == 3 && State.Pose.Center.Y == 4);
	const auto Turn = FQuat::FromAxisAngle({ 0, 1, 0 }, KPi / 2);
	const auto Pinned = AdvanceLocomotion(Index, Config, Clip, State, 2, { 1, 0, 0 }, Turn, 3, 1, {});
	MAHO_TEST_REQUIRE(C, Pinned.Completed() && Pinned.Motion.Blocker == Wall.Id && Pinned.Distance == 0
		&& Pinned.Frame.EventCount == 0 && State.Tick == 5 && std::abs(State.Pose.Rotation.Y - Turn.Y) < 1e-6f);
	for (std::uint64_t I = 1; I <= 16; ++I)
	{
		const auto Next = AdvanceLocomotion(Index, Config, Clip, State, 2 + I, { -0.25f, 0, 0 }, {}, 3, 1, Events);
		MAHO_TEST_REQUIRE(C, Next.Completed() && State.Tick == 5 + static_cast<std::int64_t>(I / 4)
			&& State.Fraction == static_cast<double>(I % 4) * 0.25
			&& Next.Frame.EventCount == static_cast<std::size_t>(I == 12 || I == 16));
	}
}

void CheckBounds(Ctx& C, const FSpatialIndex& Index, const FObjectPlayback& Clip)
{
	FLocomotionState State;
	State.Fraction = 0.25;
	std::array Events{ Sentinel };
	const auto Try = [&](std::uint64_t Step, double Scale, std::uint32_t Budget = 4)
	{
		return AdvanceLocomotion(Index, Config, Clip, State, Step, Slide, {}, Budget, Scale, Events);
	};
	MAHO_TEST_CHECK(C, Try(0, 1).Status == E::UnexpectedStep && Try(2, 1).Status == E::UnexpectedStep);
	MAHO_TEST_CHECK(C, Try(1, 1, 1).Status == E::MotionFailed);
	MAHO_TEST_CHECK(C, Try(1, 0).Status == E::InvalidInput);
	MAHO_TEST_CHECK(C, Try(1, std::numeric_limits<double>::quiet_NaN()).Status == E::InvalidInput);
	MAHO_TEST_CHECK(C, Try(1, 0x1p32).Status == E::TravelOverflow);
	MAHO_TEST_CHECK(C, Try(1, (std::numeric_limits<double>::max)()).Status == E::TravelOverflow);
	State.Tick = (std::numeric_limits<std::int64_t>::max)();
	MAHO_TEST_CHECK(C, Try(1, 1).Playback == EPlaybackStatus::TimeOverflow);
	MAHO_TEST_CHECK(C, Events[0] == Sentinel && State.Pose.Center.X == 0 && State.Step == 0 && State.Fraction == 0.25);
	State.Fraction = 1;
	MAHO_TEST_CHECK(C, Try(1, 1).Status == E::InvalidInput);
	State.Step = (std::numeric_limits<std::uint64_t>::max)();
	MAHO_TEST_CHECK(C, Try(0, 1).Status == E::UnexpectedStep);
}

void CheckOrders(Ctx& C, const FSpatialIndex& Index, const FObjectPlayback& Clip)
{
	TControlCommands<FVec3> Orders(3, 3, 4);
	constexpr FControlKey A{ { 1, 1 }, 1 }, B{ { 1, 1 }, 3 }, D{ { 1, 2 }, 1 };
	const auto Grant = [&](FControlKey Key) { return Orders.Grant(Orders.Bind(Orders.Register(Key), { 2, 1 })); };
	const auto GB = Grant(B), GD = Grant(D), GA = Grant(A);
	FLocomotionState State;
	std::array<FObjectEvent, 4> Events{};
	const auto Run = [&](FControlKey Key, std::uint64_t Step)
	{
		return AdvanceControlledLocomotion(Orders, Key, Index, Config, Clip, State, Step, {}, 4, 1, Events);
	};
	MAHO_TEST_REQUIRE(C, Orders.BeginStep(1) && Orders.Submit(GD, 1, 0, {})
		&& Orders.Submit(GA, 1, 2, {}) && Orders.Submit(GB, 1, 0, Slide)
		&& Orders.Submit(GA, 1, 1, {}));
	MAHO_TEST_REQUIRE(C, !Run(B, 1).Completed() && Orders.Prepare());
	MAHO_TEST_REQUIRE(C, !Run(A, 1).Completed() && !Run({ { 1, 1 }, 2 }, 1).Completed()
		&& !Run(B, 2).Completed() && State.Step == 0);
	MAHO_TEST_REQUIRE(C, Run(B, 1).Completed() && State.Tick == 5 && State.Pose.Center.X == 3
		&& Run(B, 1).Status == E::UnexpectedStep && Orders.Commit());
}

void Locomotion(Ctx& C)
{
	FSpatialIndex Index;
	FObjectPlayback Clip;
	constexpr std::array Keys{ FRigidKey{}, FRigidKey{ 2, { { 0, 2, 0 } } }, FRigidKey{ 4, {} } };
	constexpr std::array Markers{ FObjectMarker{ 0, 22 }, FObjectMarker{ 1, 11 } };
	MAHO_TEST_REQUIRE(C, Index.Build(std::array{ Wall }) && Clip.Build(4, true, Keys, {}, Markers));
	FObjectPlayback Finite;
	MAHO_TEST_REQUIRE(C, Finite.Build(4, false, Keys, {}, Markers) && !Clip.AtEnd(4) && Finite.AtEnd(4));
	FLocomotionState End;
	End.Tick = 3;
	End.Fraction = 0.75;
	for (std::uint64_t Step = 1; Step <= 4; ++Step)
	{
		const auto R = AdvanceLocomotion(Index, Config, Finite, End, Step, { -0.5f, 0, 0 }, {}, 3, 1, {});
		MAHO_TEST_REQUIRE(C, R.Completed() && R.Distance == 0.5 && End.Tick == 4 && End.Fraction == 0);
	}
	CheckTravel(C, Index, Clip);
	if (!C.IsAborted()) { CheckBounds(C, Index, Clip); }
	if (!C.IsAborted()) { CheckOrders(C, Index, Clip); }
	if (C.IsAborted()) { return; }

	std::array<FObjectEvent, 3> Events{};
	std::array<long long, 101> Ns{};
	bool Good = true;
	using Clock = std::chrono::steady_clock;
	const auto Before = FMemory::CaptureSnapshot();
	for (auto& Sample : Ns)
	{
		const auto Start = Clock::now();
		for (int I = 0; I < 64; ++I)
		{
			FLocomotionState State;
			const auto R = AdvanceLocomotion(Index, Config, Clip, State, 1, Slide, {}, 4, 1, Events);
			Good &= R.Completed() && State.Tick == 5 && Events[2].Tick == 5;
		}
		Sample = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Start).count() / 64;
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Good && Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	std::sort(Ns.begin(), Ns.end());
	C.Report("slide + 3 markers ns/step (64 per batch) p50=" + std::to_string(Ns[50])
		+ " p99=" + std::to_string(Ns[99]));
}
} // namespace

MAHO_TEST_CASE("World.Locomotion", Locomotion)
