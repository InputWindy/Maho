/// @file Exact constant-speed travel between world-step boundaries. See docs/ME08_EVOLUTION.md.
#pragma once

#include <cstdint>
#include <limits>

namespace Maho::Simulation
{

/// Position, target and speed share the caller's fixed-point travel unit.
/// Speed is the maximum distance per whole simulation step in either direction.
struct FDoorTravel
{
	std::uint32_t Limit{};
	std::uint32_t Speed{};
};

struct FDoorMotion
{
	std::uint64_t Through{};
	std::uint32_t Position{};
	std::uint32_t Target{};
	bool bBlocked{};
	bool operator==(const FDoorMotion&) const = default;
};

/// The resolved target and external obstruction at a step end. While blocked
/// the door holds its position and remembers the latest target in either direction.
struct FDoorInput
{
	std::uint32_t Target{};
	bool bBlocked{};
};

struct FDoorFeedback
{
	std::uint64_t ArrivedAt{}; // Zero unless movement reached its target in this window.
	std::uint64_t NextWake{};  // Zero means wait for an external change.
	std::uint32_t ArrivedPosition{};
	bool operator==(const FDoorFeedback&) const = default;
};

/// Predict a deadline under unchanged conditions. Invalid ranges, zero speed
/// and deadlines outside the simulation clock are rejected without writing Out.
[[nodiscard]] constexpr bool NextDoorWake(const FDoorMotion& Door, FDoorTravel Travel, std::uint64_t& Out) noexcept
{
	if (!Travel.Limit || !Travel.Speed || Door.Position > Travel.Limit || Door.Target > Travel.Limit) { return false; }
	if (Door.bBlocked || Door.Position == Door.Target)
	{
		Out = 0;
		return true;
	}
	const auto Distance = Door.Target > Door.Position ? Door.Target - Door.Position : Door.Position - Door.Target;
	const auto Steps = 1 + (Distance - 1) / Travel.Speed;
	if (Steps > (std::numeric_limits<std::uint64_t>::max)() - Door.Through) { return false; }
	Out = Door.Through + Steps;
	return true;
}

/// Advance (Door.Through, Through] once, then apply the optional end-of-step
/// snapshot. Split at every change or interaction. Setting a target equal to
/// the current position creates no arrival. Failure leaves both outputs intact.
[[nodiscard]] constexpr bool AdvanceDoor(FDoorMotion& Door, FDoorTravel Travel, std::uint64_t Through,
	FDoorFeedback& Out, const FDoorInput* AtEnd = nullptr) noexcept
{
	FDoorFeedback Feedback{};
	if (Through <= Door.Through || !NextDoorWake(Door, Travel, Feedback.NextWake)) { return false; }
	auto Next = Door;
	if (Feedback.NextWake)
	{
		if (Through >= Feedback.NextWake)
		{
			Next.Position = Door.Target;
			Feedback.ArrivedAt = Feedback.NextWake;
			Feedback.ArrivedPosition = Door.Target;
			Feedback.NextWake = 0;
		}
		else
		{
			// Before the deadline the product is strictly below the remaining distance.
			const auto Delta = static_cast<std::uint32_t>((Through - Door.Through) * Travel.Speed);
			Next.Position = Door.Target > Door.Position ? Door.Position + Delta : Door.Position - Delta;
		}
	}
	Next.Through = Through;
	if (AtEnd)
	{
		Next.Target = AtEnd->Target;
		Next.bBlocked = AtEnd->bBlocked;
		if (!NextDoorWake(Next, Travel, Feedback.NextWake)) { return false; }
	}
	Door = Next;
	Out = Feedback;
	return true;
}

} // namespace Maho::Simulation
