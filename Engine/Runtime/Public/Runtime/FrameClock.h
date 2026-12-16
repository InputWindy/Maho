/// @file
/// @brief Monotonic frame counter and delta-time clock (`FFrameClock`) with optional max-dt clamping.
#pragma once

#include "MahoRuntimeApi.h"

#include <chrono>
#include <cstdint>

namespace Maho
{

class MAHO_MAHORUNTIME_API FFrameClock
{
public:
	/// @param InMaxDeltaTime Optional maximum delta time clamp in seconds (`<= 0.0` disables clamping).
	explicit FFrameClock(double InMaxDeltaTime = 0.0) noexcept;

	/// @brief Resets frame counter to 0 and clears accumulated timings.
	void Reset() noexcept;

	/// @brief Advances to the next monotonic frame (1, 2, ...) and updates `DeltaTime` / `TotalTime`.
	/// @return Clamped `DeltaTime` in seconds for this frame.
	double Tick() noexcept;

	/// @brief Updates the optional maximum delta-time clamp (`<= 0.0` disables clamping).
	void SetMaxDeltaTime(double InMaxDeltaTime) noexcept;

	[[nodiscard]] double        GetMaxDeltaTime() const noexcept { return MaxDeltaTime; }
	[[nodiscard]] std::uint64_t GetFrameNumber() const noexcept { return FrameNumber; }
	[[nodiscard]] double        GetDeltaTime() const noexcept { return DeltaTime; }
	[[nodiscard]] double        GetTotalTime() const noexcept { return TotalTime; }

private:
	using FClock     = std::chrono::steady_clock;
	using FTimePoint = FClock::time_point;

	std::uint64_t FrameNumber  = 0;
	double        DeltaTime    = 0.0;
	double        TotalTime    = 0.0;
	double        MaxDeltaTime = 0.0;
	FTimePoint    LastTick{};
	bool          bStarted     = false;
};

} // namespace Maho
