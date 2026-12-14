/// @file
/// @brief Exercise the same clock, input delivery and controls used by the player and Lua.
#include "TestFramework.h"

#include <GameWorld/SimulationClock.h>
#include <Platform/SimulationInput.h>

#include <limits>
#include <vector>

namespace
{
using namespace Maho;

void CheckStepCommands(Test::FCaseContext& Context)
{
	FSimulationClock Split(1.0);
	for (int I = 0; I < 10; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Split.Accumulate(0.1));
	}
	MAHO_TEST_CHECK(Context, Split.PendingSteps() == 1);

	FSimulationClock Clock(1.0 / 60.0);
	MAHO_TEST_CHECK(Context, !Clock.CommitStep());
	MAHO_TEST_CHECK(Context, !Clock.Accumulate(-1.0));
	MAHO_TEST_CHECK(Context, !Clock.Accumulate(std::numeric_limits<double>::infinity()));
	MAHO_TEST_CHECK(Context, !FSimulationClock(0).RequestSteps());
	MAHO_TEST_CHECK(Context, Clock.Accumulate(1.0 / 120.0) && !Clock.CanStep());
	MAHO_TEST_CHECK(Context, Clock.Accumulate(1.0 / 120.0) && Clock.CanStep());
	MAHO_TEST_CHECK(Context, Clock.CommitStep() && Clock.CompletedSteps() == 1);
	MAHO_TEST_CHECK(Context, Clock.Accumulate(1.0) && Clock.PendingSteps() == 60);
	Clock.SetPaused(true);
	MAHO_TEST_CHECK(Context, Clock.Accumulate(1.0) && !Clock.CanStep());
	MAHO_TEST_CHECK(Context, Clock.RequestSteps() && Clock.CommitStep());
	MAHO_TEST_CHECK(Context, !Clock.CanStep() && Clock.PendingSteps() == 60);
	MAHO_TEST_CHECK(Context, Clock.RequestSteps(2) && Clock.CommitStep() && Clock.CommitStep());
	MAHO_TEST_CHECK(Context, !Clock.CommitStep() && Clock.CompletedSteps() == 4);
	Clock.SetPaused(false);
	MAHO_TEST_CHECK(Context, !Clock.RequestSteps((std::numeric_limits<std::uint64_t>::max)()));
	while (Clock.CanStep())
	{
		MAHO_TEST_REQUIRE(Context, Clock.CommitStep());
	}
	MAHO_TEST_CHECK(Context, Clock.CompletedSteps() == 64 && Clock.ElapsedSeconds() == 64.0 / 60.0);

	constexpr auto Down = EInputEventType::KeyDown;
	constexpr auto Up = EInputEventType::KeyUp;
	constexpr std::uint32_t Key = 0x44;
	std::vector<FScheduledKey> Timeline{ { 4, Key, Up }, { 1, Key, Down }, { 1, Key, Up }, { 2, Key, Down } };
	FSimulationInput Replay(Timeline, true);
	FInputFrame Device;
	Device.FrameNumber = 1;
	Device.MouseDeltaX = 2.0f;
	Device.Events.push_back({ Down, Key });
	MAHO_TEST_CHECK(Context, !Replay.PushLive(Device));
	MAHO_TEST_REQUIRE(Context, Replay.BeginStep(1));
	const auto& Controls = Replay.GetControls();
	MAHO_TEST_CHECK(Context, Controls.WasPressed(Key) && Controls.WasReleased(Key) && !Controls.IsDown(Key));
	MAHO_TEST_CHECK(Context, Controls.MouseDeltaX == 0);
	MAHO_TEST_CHECK(Context, !Replay.BeginStep(1) && !Replay.BeginStep(3));
	MAHO_TEST_CHECK(Context, Replay.BeginStep(2) && Controls.IsDown(Key) && Controls.WasPressed(Key));
	MAHO_TEST_CHECK(Context, Replay.BeginStep(3) && Controls.IsDown(Key) && !Controls.WasPressed(Key));
	MAHO_TEST_CHECK(Context, Replay.BeginStep(4) && !Controls.IsDown(Key) && Controls.WasReleased(Key));
	MAHO_TEST_CHECK(Context, Replay.BeginStep(5) && !Controls.WasReleased(Key));

	std::vector<FScheduledKey> Late{ { 0, Key, Down } };
	FSimulationInput Invalid(Late, true);
	MAHO_TEST_CHECK(Context, !Invalid.BeginStep(1));

	FSimulationInput Live(Timeline, false);
	MAHO_TEST_CHECK(Context, Live.PushLive(Device));
	MAHO_TEST_CHECK(Context, !Live.PushLive(Device));
	Device.FrameNumber = 2;
	Device.MouseDeltaX = 3.0f;
	Device.Events.clear();
	MAHO_TEST_CHECK(Context, Live.PushLive(Device));
	MAHO_TEST_REQUIRE(Context, Live.BeginStep(1));
	const auto& State = Live.GetControls();
	MAHO_TEST_CHECK(Context, State.MouseDeltaX == 5.0f && State.WasPressed(Key) && State.IsDown(Key));
	MAHO_TEST_CHECK(Context, Live.BeginStep(2) && State.MouseDeltaX == 0 && !State.WasPressed(Key) && State.IsDown(Key));
	Device.FrameNumber = 3;
	Device.Events.push_back({ Down, Key });
	Device.Events.back().bRepeat = true;
	MAHO_TEST_CHECK(Context, Live.PushLive(Device) && Live.BeginStep(3) && !State.WasPressed(Key));
	Device.FrameNumber = 4;
	Device.Events = { { EInputEventType::WindowFocus }, { Down, Key } };
	MAHO_TEST_CHECK(Context, Live.PushLive(Device) && Live.BeginStep(4));
	MAHO_TEST_CHECK(Context, !State.IsDown(Key) && !State.WasPressed(Key) && State.MouseDeltaX == 0);
	Device.FrameNumber = 5;
	Device.Events.front().bFocused = true;
	MAHO_TEST_CHECK(Context, Live.PushLive(Device) && Live.BeginStep(5) && State.WasPressed(Key));
	// A pending focus transition discards old motion, preserving later live pumps.
	Device.FrameNumber = 6;
	Device.Events.front().bFocused = false;
	MAHO_TEST_REQUIRE(Context, Live.PushLive(Device));
	Device.FrameNumber = 7;
	Device.Events.front().bFocused = true;
	MAHO_TEST_REQUIRE(Context, Live.PushLive(Device));
	Device.FrameNumber = 8;
	Device.Events.clear();
	Device.MouseDeltaX = 8;
	MAHO_TEST_REQUIRE(Context, Live.PushLive(Device) && Live.BeginStep(6));
	MAHO_TEST_CHECK(Context, State.MouseDeltaX == 8 && State.IsDown(Key));

	constexpr auto Mouse = EInputEventType::MouseMove;
	constexpr auto Focus = EInputEventType::WindowFocus;
	std::vector<FScheduledInput> Commands{
		{ 2, 0, Mouse, false, 20, 30 }, { 1, Key, Down }, { 1, 0, Mouse, false, 1, -1 },
		{ 2, 0, Focus }, { 2, Key, Down }, { 2, 0, Mouse, false, 40, 50 },
		{ 3, 0, Mouse, false, 60, 70 }, { 3, 0, Focus, true }, { 3, 0, Mouse, false, -0.5f, 1.5f },
		{ 3, Key, Down }, { 3, 0, Mouse, false, 2.5f, 0.5f }
	};
	FSimulationInput Playback(Commands, true);
	const auto& Player = Playback.GetControls();
	FSimulationControls Script;
	for (std::uint64_t I = 1; I <= 4; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Playback.BeginStep(I));
		Script.Apply(Playback.GetFrame());
		MAHO_TEST_CHECK(Context, Player.MouseDeltaX == Script.MouseDeltaX && Player.MouseDeltaY == Script.MouseDeltaY);
		MAHO_TEST_CHECK(Context, Player.MouseDeltaX == (I == 1 ? 1 : I == 3 ? 2 : 0));
		MAHO_TEST_CHECK(Context, Player.MouseDeltaY == (I == 1 ? -1 : I == 3 ? 2 : 0));
		MAHO_TEST_CHECK(Context, Player.IsDown(Key) == (I != 2) && Script.IsDown(Key) == Player.IsDown(Key));
		MAHO_TEST_CHECK(Context, Player.WasReleased(Key) == (I == 2) && Script.WasReleased(Key) == Player.WasReleased(Key));
	}
	const float Large = (std::numeric_limits<float>::max)();
	std::vector<FScheduledInput> Overflow{ { 1, 0, Mouse, false, Large }, { 1, 0, Mouse, false, Large } };
	FSimulationInput Bad(Overflow, true);
	MAHO_TEST_CHECK(Context, !Bad.BeginStep(1));
}
} // namespace

MAHO_TEST_CASE("Simulation.StepCommands", CheckStepCommands)
