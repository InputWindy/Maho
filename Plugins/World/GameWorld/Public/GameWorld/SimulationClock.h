/// @file
/// @brief Fixed-step simulation clock. The host decides when to display and how much backlog to
///        drain. Only a successfully committed world step advances the authoritative step number.
#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

namespace Maho
{

class FSimulationClock
{
public:
	explicit FSimulationClock(double InStepSeconds) noexcept : StepSeconds(InStepSeconds) {}

	void SetPaused(bool Value) noexcept { bPaused = Value; }
	[[nodiscard]] std::uint64_t CompletedSteps() const noexcept { return Completed; }
	[[nodiscard]] std::uint64_t PendingSteps() const noexcept { return Backlog + Manual; }
	[[nodiscard]] bool CanStep() const noexcept { return Manual != 0 || (!bPaused && Backlog != 0); }
	[[nodiscard]] double ElapsedSeconds() const noexcept { return static_cast<double>(Completed) * StepSeconds; }

	/// Explicit stepping (one or a batch) also works while the real-time clock is paused.
	[[nodiscard]] bool RequestSteps(std::uint64_t Count = 1) noexcept
	{
		if (!CanQueue(Count))
		{
			return false;
		}
		Manual += Count;
		return true;
	}

	/// Keep both the sub-step fraction and unprocessed whole steps. See "Fix Your Timestep!"
	/// (Glenn Fiedler, accumulator). Never lengthen a step or discard a slow frame's time.
	[[nodiscard]] bool Accumulate(double Seconds) noexcept
	{
		if (Seconds < 0 || !std::isfinite(Seconds) || !CanQueue(0))
		{
			return false;
		}
		if (bPaused)
		{
			return true;
		}
		// Compensated summation keeps tiny per-frame increments from disappearing as
		// the sub-step fraction approaches one (e.g. ten input polls per world step).
		const double Increment = Seconds / StepSeconds - Error;
		const double Due = Fraction + Increment;
		if (Due >= 0x1p64)
		{
			return false;
		}
		const auto Whole = static_cast<std::uint64_t>(Due);
		if (!CanQueue(Whole))
		{
			return false;
		}
		Error = (Due - Fraction) - Increment;
		Fraction = Due - static_cast<double>(Whole);
		Backlog += Whole;
		return true;
	}

	[[nodiscard]] bool CommitStep() noexcept
	{
		if (!CanStep())
		{
			return false;
		}
		auto& Selected = Manual != 0 ? Manual : Backlog;
		--Selected;
		++Completed;
		return true;
	}

private:
	[[nodiscard]] bool CanQueue(std::uint64_t Count) const noexcept
	{
		return StepSeconds > 0 && std::isfinite(StepSeconds)
			&& Count <= (std::numeric_limits<std::uint64_t>::max)() - Completed - PendingSteps();
	}

	const double StepSeconds;
	double Fraction = 0.0;
	double Error = 0.0;
	std::uint64_t Completed = 0;
	std::uint64_t Backlog = 0;
	std::uint64_t Manual = 0;
	bool bPaused = false;
};

} // namespace Maho
