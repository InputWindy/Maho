#include <Runtime/FrameClock.h>

namespace Maho
{

FFrameClock::FFrameClock(double InMaxDeltaTime) noexcept
	: MaxDeltaTime(InMaxDeltaTime > 0.0 ? InMaxDeltaTime : 0.0)
{
}

void FFrameClock::Reset() noexcept
{
	FrameNumber = 0;
	DeltaTime   = 0.0;
	TotalTime   = 0.0;
	LastTick    = FTimePoint{};
	bStarted    = false;
}

double FFrameClock::Tick() noexcept
{
	const FTimePoint Now = FClock::now();
	++FrameNumber;

	if (!bStarted)
	{
		bStarted  = true;
		LastTick  = Now;
		DeltaTime = 0.0;
		return DeltaTime;
	}

	double Dt = std::chrono::duration<double>(Now - LastTick).count();
	LastTick  = Now;

	if (Dt < 0.0)
	{
		Dt = 0.0;
	}
	if (MaxDeltaTime > 0.0 && Dt > MaxDeltaTime)
	{
		Dt = MaxDeltaTime;
	}

	DeltaTime = Dt;
	TotalTime += DeltaTime;
	return DeltaTime;
}

void FFrameClock::SetMaxDeltaTime(double InMaxDeltaTime) noexcept
{
	MaxDeltaTime = (InMaxDeltaTime > 0.0) ? InMaxDeltaTime : 0.0;
}

} // namespace Maho
