/// @file Object clocks, absolute two-track blending and ordered point events.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ObjectPlayback.h>

#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using Ctx = Test::FCaseContext;
using D = EPlaybackDirection;
using E = EPlaybackStatus;
constexpr auto MinTime = (std::numeric_limits<std::int64_t>::min)();
constexpr auto MaxTime = (std::numeric_limits<std::int64_t>::max)();
constexpr auto MaxTicks = (std::numeric_limits<std::uint32_t>::max)();
constexpr FVec3 X{ 1, 0, 0 }, Y{ 0, 1, 0 };
constexpr std::array Primary{ FRigidKey{}, FRigidKey{ 3, { X * 6 } }, FRigidKey{ 6, { {}, { 0, 0, 0, -1 } } } };
constexpr std::array Secondary{ FRigidKey{ 0, { Y * 6, { 0, -0.70710678f, 0, -0.70710678f } } } };
constexpr std::array<FObjectMarker, 5> Markers{ { { 0, 1 }, { 0, 3 }, { 2, 4 }, { 5, 2 }, { 5, 6 } } };
constexpr FObjectEvent Sentinel{ 9, 7 };

void CheckWindows(Ctx& C)
{
	FObjectPlayback Clip;
	MAHO_TEST_REQUIRE(C, Clip.Build(6, true, Primary, Secondary, Markers));
	std::array<FObjectEvent, 64> Buffer{};
	for (const auto Base : { MinTime + 50, std::int64_t{}, MaxTime - 50 })
	for (int I = -13; I <= 13; ++I)
	for (int Delta = -25; Delta <= 25; ++Delta)
	{
		const auto From = Base + I;
		const auto To = From + Delta;
		const int Sign = Delta < 0 ? -1 : 1;
		const auto Direction = Delta < 0 ? D::Reverse : D::Forward;
		const auto Travel = static_cast<std::uint32_t>(std::abs(Delta));
		Buffer.fill(Sentinel);
		FObjectFrame Frame;
		MAHO_TEST_REQUIRE(C, Clip.Advance(From, Direction, Travel, 0, Buffer, Frame) == E::Completed && Frame.Tick == To);
		// Independent oracle. Visit every destination tick in playback order.
		std::size_t Written = 0;
		for (auto Time = From; Time != To;)
		{
			Time += Sign;
			for (const auto& M : Markers)
			{
				if (M.Tick != (Time % 6 + 6) % 6) { continue; }
				const FObjectEvent Expected{ Time, M.Id };
				MAHO_TEST_REQUIRE(C, Written < Frame.EventCount && Buffer[Written] == Expected);
				++Written;
			}
		}
		const auto Phase = static_cast<float>((To % 6 + 6) % 6);
		MAHO_TEST_REQUIRE(C, Written == Frame.EventCount && Buffer[Written] == Sentinel
			&& Frame.Pose.Translation.X == 6 - 2 * std::abs(Phase - 3));
		std::array<FObjectEvent, 64> Parts{};
		FObjectFrame Left, Right;
		const auto Split = Travel / 2;
		MAHO_TEST_REQUIRE(C, Clip.Advance(From, Direction, Split, 0, Parts, Left) == E::Completed
			&& Clip.Advance(Left.Tick, Direction, Travel - Split, 0, std::span{ Parts }.subspan(Left.EventCount), Right)
				== E::Completed && Right.Tick == To && Right.Pose.Translation.X == Frame.Pose.Translation.X
			&& Left.EventCount + Right.EventCount == Written
			&& std::equal(Buffer.begin(), Buffer.begin() + Written, Parts.begin()));
		if (Written)
		{
			Buffer.fill(Sentinel);
			Frame = { 99, { Y }, 123 };
			MAHO_TEST_REQUIRE(C, Clip.Advance(From, Direction, Travel, 0, std::span{ Buffer }.first(Written - 1), Frame)
				== E::InsufficientCapacity && Frame.Tick == 99 && Frame.EventCount == 123 && Frame.Pose.Translation.Y == 1);
			for (auto Event : Buffer) { MAHO_TEST_REQUIRE(C, Event == Sentinel); }
		}
	}
}

void CheckBlend(Ctx& C)
{
	FObjectPlayback Clip;
	MAHO_TEST_REQUIRE(C, Clip.Build(6, true, Primary, Secondary, Markers));
	std::array<FObjectEvent, 8> Events{};
	FObjectFrame Frame;
	for (const float W : { 0.0f, 0.25f, 0.5f, 1.0f })
	{
		MAHO_TEST_REQUIRE(C, Clip.Advance(0, D::Forward, 3, W, Events, Frame) == E::Completed);
		MAHO_TEST_CHECK(C, Frame.Tick == 3 && Frame.EventCount == 1 && Events[0].Id == 4);
		const auto Expected = X * (6 * (1 - W)) + Y * (6 * W);
		const auto Axis = FQuat::FromAxisAngle(Y, W * KPi / 2).RotateVector(X);
		MAHO_TEST_CHECK(C, (Frame.Pose.Translation - Expected).Length() < 1e-6f
			&& (Frame.Pose.Rotation.RotateVector(X) - Axis).Length() < 1e-6f);
	}
	// Arrive on two markers and immediately reverse. The departure must not replay either.
	MAHO_TEST_REQUIRE(C, Clip.Advance(-1, D::Forward, 1, 0, Events, Frame) == E::Completed
		&& Frame.EventCount == 2 && Events[0].Id == 1 && Events[1].Id == 3);
	MAHO_TEST_REQUIRE(C, Clip.Advance(Frame.Tick, D::Reverse, 1, 0, Events, Frame) == E::Completed
		&& Frame.EventCount == 2 && Events[0].Id == 2 && Events[1].Id == 6);
	MAHO_TEST_CHECK(C, Clip.Advance(3, D::Paused, MaxTicks, 0, {}, Frame) == E::Completed
		&& Frame.Tick == 3 && !Frame.EventCount && Frame.Pose.Translation.X == 6);
	constexpr std::array Ends{ FObjectMarker{ 0, 1 }, FObjectMarker{ 6, 2 } };
	constexpr std::array Open{ FRigidKey{}, FRigidKey{ 6, { Y } } };
	MAHO_TEST_REQUIRE(C, Clip.Build(6, false, Open, {}, Ends));
	MAHO_TEST_CHECK(C, Clip.Advance(0, D::Forward, MaxTicks, 0, Events, Frame) == E::Completed
		&& Frame.Tick == 6 && Frame.Pose.Translation.Y == 1 && Frame.EventCount == 1 && Events[0].Id == 2);
	MAHO_TEST_CHECK(C, Clip.Advance(6, D::Forward, 1, 0, {}, Frame) == E::Completed && !Frame.EventCount);
	MAHO_TEST_CHECK(C, Clip.Advance(6, D::Reverse, MaxTicks, 0, Events, Frame) == E::Completed
		&& Frame.Tick == 0 && Frame.Pose.Translation.Y == 0 && Frame.EventCount == 1 && Events[0].Id == 1);
	MAHO_TEST_CHECK(C, Clip.Advance(0, D::Reverse, 1, 0, {}, Frame) == E::Completed && !Frame.EventCount);
	MAHO_TEST_CHECK(C, Clip.Advance(7, D::Paused, 0, 0, {}, Frame) == E::Invalid
		&& Clip.Advance(-1, D::Forward, 1, 0, {}, Frame) == E::Invalid
		&& Clip.Advance(0, D::Forward, 1, 1, {}, Frame) == E::Invalid);
}

void CheckErrors(Ctx& C)
{
	FObjectPlayback Clip;
	FObjectFrame Frame{ 42, { X }, 13 };
	std::array Events{ Sentinel };
	MAHO_TEST_REQUIRE(C, Clip.Advance(0, D::Paused, 0, 0, {}, Frame) == E::Invalid);
	MAHO_TEST_REQUIRE(C, Clip.Build(6, true, Primary, Secondary, Markers));
	auto Open = Primary;
	Open.back().Pose.Translation.X = 1;
	MAHO_TEST_CHECK(C, !Clip.Build(6, true, Open));
	Open.back().Pose = { {}, { 0, 1, 0, 0 } };
	MAHO_TEST_CHECK(C, !Clip.Build(6, true, Primary, Open));
	MAHO_TEST_CHECK(C, !Clip.Build(6, true, Primary, {}, std::array{ FObjectMarker{ 6, 1 } }));
	MAHO_TEST_CHECK(C, !Clip.Build(6, false, Primary, {}, std::array{ FObjectMarker{ 7, 1 } }));
	for (auto Bad : { FObjectMarker{ 2, 1 }, FObjectMarker{ 2, 2 }, FObjectMarker{ 1, 3 } })
	{
		MAHO_TEST_CHECK(C, !Clip.Build(6, true, Primary, {}, std::array{ FObjectMarker{ 2, 2 }, Bad }));
	}
	for (float Invalid : { -1.0f, 1.1f, std::numeric_limits<float>::quiet_NaN() })
	{
		MAHO_TEST_CHECK(C, Clip.Advance(1, D::Forward, 1, Invalid, Events, Frame) == E::Invalid);
	}
	MAHO_TEST_CHECK(C, Clip.Advance(1, static_cast<D>(255), 1, 0, Events, Frame) == E::Invalid);
	MAHO_TEST_CHECK(C, Clip.Advance(MaxTime, D::Forward, 1, 0, Events, Frame) == E::TimeOverflow
		&& Clip.Advance(MinTime, D::Reverse, 1, 0, Events, Frame) == E::TimeOverflow);
	MAHO_TEST_REQUIRE(C, Clip.Advance(1, D::Reverse, MaxTicks, 0.5f, Events, Frame) == E::InsufficientCapacity);
	MAHO_TEST_CHECK(C, Frame.Tick == 42 && Frame.Pose.Translation.X == 1 && Frame.EventCount == 13 && Events[0] == Sentinel);
	MAHO_TEST_CHECK(C, Clip.Advance(1, D::Forward, 1, 1, Events, Frame) == E::Completed
		&& Frame.EventCount == 1 && Events[0].Id == 4 && Frame.Pose.Translation.Y == 6);
	MAHO_TEST_REQUIRE(C, Clip.Build(1, true, Secondary, {}, std::array{ FObjectMarker{} }));
	MAHO_TEST_CHECK(C, Clip.Advance(MinTime + 1, D::Reverse, 1, 0, Events, Frame) == E::Completed
		&& Frame.EventCount == 1 && Events[0].Tick == MinTime);
	MAHO_TEST_CHECK(C, Clip.Advance(MaxTime - 1, D::Forward, 1, 0, Events, Frame) == E::Completed
		&& Frame.EventCount == 1 && Events[0].Tick == MaxTime);
	MAHO_TEST_REQUIRE(C, Clip.Build(1, true, Secondary));
	MAHO_TEST_CHECK(C, Clip.Advance(0, D::Forward, MaxTicks, 0, {}, Frame) == E::Completed
		&& Frame.Tick == MaxTicks && !Frame.EventCount);
}

void Measure(Ctx& C)
{
	using Clock = std::chrono::steady_clock;
	constexpr std::size_t N = 101, Batch = 64;
	FObjectPlayback Clip;
	MAHO_TEST_REQUIRE(C, Clip.Build(6, true, Primary, Secondary, Markers));
	std::array<std::int64_t, N> Ns{};
	std::array<FObjectEvent, 10> Events{};
	FObjectFrame Frame;
	MAHO_TEST_REQUIRE(C, Clip.Advance(0, D::Forward, 12, 0.5f, Events, Frame) == E::Completed);
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t I = 0; I < N; ++I)
	{
		const auto Begin = Clock::now();
		for (std::size_t J = 0; J < Batch; ++J)
		{
			const auto From = static_cast<std::int64_t>(I + J);
			MAHO_TEST_REQUIRE(C, Clip.Advance(From, D::Forward, 12, 0.5f, Events, Frame) == E::Completed
				&& Frame.Tick == From + 12 && Frame.EventCount == 10 && Events.back().Tick <= Frame.Tick);
		}
		Ns[I] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Begin).count();
	}
	const auto After = FMemory::CaptureSnapshot();
	std::sort(Ns.begin(), Ns.end());
	MAHO_TEST_CHECK(C, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	C.Report(std::format("playback batch={} ns p50={} p99={} max={} alloc={} free={} processPeakBytes={}",
		Batch, Ns[50], Ns[99], Ns.back(), After.TotalAllocCount - Before.TotalAllocCount,
		After.TotalFreeCount - Before.TotalFreeCount, After.TotalPeakBytes));
}

void CheckPlayback(Ctx& C)
{
	CheckWindows(C);
	CheckBlend(C);
	CheckErrors(C);
	Measure(C);
}
} // namespace

MAHO_TEST_CASE("World.ObjectPlayback", CheckPlayback)
