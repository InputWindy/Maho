/// @file Distance-driven animation after one authorised character interval.
/// See docs/LOCOMOTION_STEP.md for the clip axis and publication contract.
#pragma once

#include <GameWorld/CharacterPoseMotion.h>
#include <GameWorld/ObjectPlayback.h>

namespace Maho::Simulation
{
struct FLocomotionState
{
	FCharacterPose Pose{};
	std::uint64_t Step{};
	std::int64_t Tick{};
	double Fraction{}; // Unconsumed part of one playback tick, in [0, 1).
};

enum class ELocomotionStatus : std::uint8_t
{
	InvalidInput, UnexpectedStep, MotionFailed, TravelOverflow, PlaybackFailed, Completed
};

struct FLocomotionResult
{
	ELocomotionStatus Status = ELocomotionStatus::InvalidInput;
	FCharacterPoseResult Motion{};
	double Distance{};
	EPlaybackStatus Playback = EPlaybackStatus::Invalid;
	FObjectFrame Frame{};

	[[nodiscard]] bool Completed() const noexcept { return Status == ELocomotionStatus::Completed; }
};

/// Inputs have already passed control arbitration. Only the actual change
/// in centre drives the animation. No event or state changes on failure.
[[nodiscard]] inline FLocomotionResult AdvanceLocomotion(const FSpatialIndex& Index,
	const FCharacterConfig& Config, const FObjectPlayback& Clip, FLocomotionState& State,
	std::uint64_t Step, FVec3 WorldDelta, FQuat LocalRotationDelta, std::uint32_t MaxSweeps,
	double TicksPerMetre, std::span<FObjectEvent> Events) noexcept
{
	using E = ELocomotionStatus;
	FLocomotionResult Out;
	if (!Step || State.Step != Step - 1)
	{
		Out.Status = E::UnexpectedStep;
		return Out;
	}
	if (!(State.Fraction >= 0 && State.Fraction < 1 && TicksPerMetre > 0 && std::isfinite(TicksPerMetre)))
	{
		return Out;
	}

	auto Candidate = State.Pose;
	Out.Motion = SolveCharacterPose(Index, Config, Candidate, WorldDelta, LocalRotationDelta, MaxSweeps);
	if (!Out.Motion.Completed())
	{
		Out.Status = E::MotionFailed;
		return Out;
	}

	// Split before adding the residual, preserving sub-tick progress even
	// when this interval spans many complete cycles.
	const auto Delta = FVec3d::FromFloat(Candidate.Center) - FVec3d::FromFloat(State.Pose.Center);
	Out.Distance = std::sqrt(Delta.LengthSq());
	double Whole{};
	auto Fraction = State.Fraction + std::modf(Out.Distance * TicksPerMetre, &Whole);
	if (Fraction >= 1)
	{
		++Whole;
		--Fraction;
	}
	if (Whole > (std::numeric_limits<std::uint32_t>::max)())
	{
		Out.Status = E::TravelOverflow;
		return Out;
	}

	Out.Playback = Clip.Advance(State.Tick, EPlaybackDirection::Forward, static_cast<std::uint32_t>(Whole),
		0, Events, Out.Frame);
	if (Out.Playback != EPlaybackStatus::Completed)
	{
		Out.Status = E::PlaybackFailed;
		return Out;
	}
	State = { Candidate, Step, Out.Frame.Tick, Clip.AtEnd(Out.Frame.Tick) ? 0 : Fraction };
	Out.Status = E::Completed;
	return Out;
}

} // namespace Maho::Simulation
