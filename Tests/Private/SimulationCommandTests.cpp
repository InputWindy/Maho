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
}
} // namespace

MAHO_TEST_CASE("Simulation.StepCommands", CheckStepCommands)
