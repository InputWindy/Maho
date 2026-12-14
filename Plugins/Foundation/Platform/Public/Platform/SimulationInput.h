/// @file
/// @brief Single-controller input transport shared by CPU simulation and interactive play.
#pragma once

#include <Platform/IPlatform.h>

#include <algorithm>
#include <bitset>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{

/// Host-independent key state. The virtual-key namespace is the same byte range accepted by
/// the keyboard schedule. Press and release can both occur in one step; order determines level.
class FSimulationControls
{
public:
	float MouseDeltaX = 0;
	float MouseDeltaY = 0;

	[[nodiscard]] bool IsDown(std::uint32_t Key) const noexcept { return Key < Down.size() && Down[Key]; }
	[[nodiscard]] bool WasPressed(std::uint32_t Key) const noexcept { return Key < Pressed.size() && Pressed[Key]; }
	[[nodiscard]] bool WasReleased(std::uint32_t Key) const noexcept { return Key < Released.size() && Released[Key]; }

	void Apply(const FInputFrame& Frame) noexcept
	{
		Pressed.reset();
		Released.reset();
		MouseDeltaX = bFocused ? Frame.MouseDeltaX : 0;
		MouseDeltaY = bFocused ? Frame.MouseDeltaY : 0;
		for (const auto& Event : Frame.Events)
		{
			if (Event.Type == EInputEventType::WindowFocus)
			{
				bFocused = Event.bFocused;
				if (!bFocused)
				{
					Released |= Down;
					Pressed.reset();
					Down.reset();
					MouseDeltaX = MouseDeltaY = 0;
				}
				continue;
			}
			const auto Key = Event.KeyCode;
			if (!bFocused || Key >= Down.size())
			{
				continue;
			}
			if (Event.Type == EInputEventType::KeyDown && !Event.bRepeat && !Down[Key])
			{
				Down[Key] = true;
				Pressed[Key] = true;
			}
			else if (Event.Type == EInputEventType::KeyUp && Down[Key])
			{
				Down[Key] = false;
				Released[Key] = true;
			}
		}
	}

private:
	std::bitset<256> Down, Pressed, Released;
	bool bFocused = true;
};

struct FScheduledKey
{
	std::uint64_t FrameNumber = 0; // One-based simulation step, independent of the host frame.
	std::uint32_t KeyCode = 0;
	EInputEventType Type = EInputEventType::KeyDown;
};

class FSimulationInput
{
public:
	/// Timeline must outlive this reader. Source order is the tie-breaker for same-step events.
	explicit FSimulationInput(std::vector<FScheduledKey>& Timeline, bool bUseReplay)
		: bReplay(bUseReplay)
	{
		if (bReplay)
		{
			const auto Before = [](const auto& A, const auto& B) { return A.FrameNumber < B.FrameNumber; };
			if (!std::is_sorted(Timeline.begin(), Timeline.end(), Before))
			{
				std::stable_sort(Timeline.begin(), Timeline.end(), Before);
			}
			Remaining = Timeline;
		}
	}

	/// A render frame can have no world steps. Retain *all* its edges and relative movement
	/// until the next step. Replays are sealed even when their event list is empty.
	[[nodiscard]] bool PushLive(const FInputFrame& Frame)
	{
		if (bReplay || Frame.FrameNumber <= LastSourceFrame)
		{
			return false;
		}
		LastSourceFrame = Frame.FrameNumber;
		Pending.WindowWidth = Frame.WindowWidth;
		Pending.WindowHeight = Frame.WindowHeight;
		Pending.MouseX = Frame.MouseX;
		Pending.MouseY = Frame.MouseY;
		Pending.bCursorLocked = Frame.bCursorLocked;
		Pending.MouseDeltaX += Frame.MouseDeltaX;
		Pending.MouseDeltaY += Frame.MouseDeltaY;
		Pending.Events.insert(Pending.Events.end(), Frame.Events.begin(), Frame.Events.end());
		return true;
	}

	/// A monotonic cursor consumes each edge once. Repeat steps and late records fail without
	/// mutating the previously committed input. No per-step scan or per-event heap node.
	[[nodiscard]] bool BeginStep(std::uint64_t Step)
	{
		if (Step == 0 || Step != Current.FrameNumber + 1
			|| (!Remaining.empty() && Remaining.front().FrameNumber < Step))
		{
			return false;
		}
		Current.Events.clear();
		if (bReplay)
		{
			while (!Remaining.empty() && Remaining.front().FrameNumber == Step)
			{
				auto& Event = Current.Events.emplace_back();
				Event.Type = Remaining.front().Type;
				Event.KeyCode = Remaining.front().KeyCode;
				Remaining = Remaining.subspan(1);
			}
		}
		else
		{
			Current.Events.swap(Pending.Events);
			Current.WindowWidth = Pending.WindowWidth;
			Current.WindowHeight = Pending.WindowHeight;
			Current.MouseX = Pending.MouseX;
			Current.MouseY = Pending.MouseY;
			Current.bCursorLocked = Pending.bCursorLocked;
			Current.MouseDeltaX = Pending.MouseDeltaX;
			Current.MouseDeltaY = Pending.MouseDeltaY;
			Pending.MouseDeltaX = Pending.MouseDeltaY = 0;
		}
		Current.FrameNumber = Step;
		Controls.Apply(Current);
		return true;
	}

	[[nodiscard]] const FInputFrame& GetFrame() const noexcept { return Current; }
	[[nodiscard]] const FSimulationControls& GetControls() const noexcept { return Controls; }

private:
	const bool bReplay;
	std::span<const FScheduledKey> Remaining;
	std::uint64_t LastSourceFrame = 0;
	FInputFrame Current, Pending;
	FSimulationControls Controls;
};

} // namespace Maho
