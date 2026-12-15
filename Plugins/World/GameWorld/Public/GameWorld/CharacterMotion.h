/// @file Explicit velocity segments over one immutable spatial snapshot.
/// See docs/ue_distill/CONTROLLED_EVOLUTION.md and docs/ue_distill/ME06_MOVEMENT.md.
#pragma once

#include <GameWorld/SimulationCharacter.h>

namespace Maho::Simulation
{

enum class ECharacterMotionMode : std::uint8_t { Air, Ground };
enum class ECharacterMotionStatus : std::uint8_t
{
	Completed, InvalidInput, Unavailable, Penetrating, PrecisionLoss, IterationLimit, MotorFailed
};

struct FCharacterMotionState
{
	FVec3 Center{};
	ECharacterMotionMode Mode = ECharacterMotionMode::Air;
};

/// Metres per second in the query frame. Air includes the vertical rate for
/// this linear segment. Ground and external rates are horizontal (+Y up).
struct FCharacterMotionInput
{
	FVec3 AirVelocity{}, GroundVelocity{}, ExternalVelocity{};
};

struct FCharacterMotionResult
{
	ECharacterMotionStatus Status = ECharacterMotionStatus::InvalidInput;
	FEntityGuid Landing{}, Support{}, Blocker{};
	FVec3 Displacement{};
	// StoppedSeconds is the stationary tail of a blocked air sweep. Ground
	// reports the entire motor interval, including any sliding or rest.
	double AirSeconds{}, GroundSeconds{}, StoppedSeconds{}, RemainingSeconds{};
	std::uint32_t Segments{}, Sweeps{};
	FSpatialCounters Counters{};

	[[nodiscard]] bool Completed() const noexcept { return Status == ECharacterMotionStatus::Completed; }
};

/// Reusable scratch for one writer. State belongs to the caller. Air uses one
/// straight sweep and stops at non-landing blockers. Ground uses the existing
/// motor including step-up and sliding, sampling loss of support at segment end.
/// The caller supplies velocities instead of Config.Speed and a jump policy.
/// No trigger collection. On failure, times and hits describe the attempt only.
/// Retry the whole interval from the unchanged state.
class FCharacterMotion
{
	using E = ECharacterMotionStatus;
	using M = ECharacterMotionMode;

public:
	[[nodiscard]] FCharacterMotionResult Step(const FSpatialIndex& Index, const FCharacterConfig& Config,
		FCharacterMotionState& State, const FCharacterMotionInput& Input, float Seconds, std::uint32_t MaxSegments = 2)
	{
		FCharacterMotionResult Out;
		if (!(Seconds > 0 && std::isfinite(Seconds))) { return Out; }
		Out.RemainingSeconds = Seconds;
		const auto Air = Input.AirVelocity + Input.ExternalVelocity;
		const auto Ground = Input.GroundVelocity + Input.ExternalVelocity;
		if (!Config.Valid() || State.Mode > M::Ground || Input.ExternalVelocity.Y != 0 || Input.GroundVelocity.Y != 0
			|| !std::isfinite(State.Center.LengthSq()) || !std::isfinite(Air.LengthSq()) || !std::isfinite(Ground.LengthSq()))
		{
			return Out;
		}
		if (!Index.Revision()) { Out.Status = E::Unavailable; return Out; }

		auto Next = State;
		while (Out.RemainingSeconds > 0)
		{
			if (Out.Segments == MaxSegments) { Out.Status = E::IterationLimit; return Out; }
			++Out.Segments;
			if (Next.Mode == M::Air)
			{
				FSpatialQuery Q;
				Q.Radius = Config.Radius;
				Q.HalfSegment = Config.HalfSegment;
				Q.Start = Next.Center;
				Q.End = Q.Start + Air * Seconds;
				Q.Counters = &Out.Counters;
				Q.bPenetratingOnly = Air.X == 0 && Air.Y == 0 && Air.Z == 0;
				const auto Start = FVec3d::FromFloat(Q.Start);
				const auto Delta = FVec3d::FromFloat(Q.End) - Start;
				if (!Delta.IsFinite() || (Air.Y != 0 && Delta.Y == 0) || (!Q.bPenetratingOnly && Delta.LengthSq() == 0))
				{
					Out.Status = E::PrecisionLoss;
					return Out;
				}
				const auto Hit = Index.Sweep(Q);
				++Out.Sweeps;
				if (!Hit.bValid) { Out.Status = E::Unavailable; return Out; }
				if (Hit.bStartPenetrating) { Out.Status = E::Penetrating; Out.Blocker = Hit.Id; return Out; }

				// UE 5.6 CharacterMovementComponent.cpp:4920-4944,6197-6260.
				// A touching start transfers the whole interval to the ground rule.
				Next.Center = Hit.bHit ? (Start + Delta * Hit.ExactFraction).ToFloat() : Q.End;
				Out.AirSeconds = Seconds * Hit.ExactFraction;
				Out.RemainingSeconds = Seconds * (1.0 - Hit.ExactFraction);
				if (Hit.bHit && Air.Y < 0 && Hit.Normal.Y >= std::cos(Config.MaxSlopeRadians))
				{
					Next.Mode = M::Ground;
					Out.Landing = Out.Support = Hit.Id;
				}
				else if (Hit.bHit)
				{
					Out.Blocker = Hit.Id;
					Out.StoppedSeconds = Out.RemainingSeconds;
					Out.RemainingSeconds = 0;
				}
				continue;
			}

			// Preserve the magnitude of the composed velocity across the motor's
			// unit-direction interface. A stationary character still checks support.
			auto Settings = Config;
			Settings.Speed = Ground.Length();
			const auto Duration = static_cast<float>(Out.RemainingSeconds);
			const auto Goal = Next.Center + Ground * Duration;
			if (Duration <= 0 || !FVec3d::FromFloat(Goal).IsFinite() || ((Ground.X != 0 || Ground.Z != 0)
				&& (Settings.Speed == 0 || (Goal.X == Next.Center.X && Goal.Z == Next.Center.Z))))
			{
				Out.Status = E::PrecisionLoss;
				return Out;
			}
			Motor.State = {};
			Motor.State.Center = Next.Center;
			const auto Direction = Settings.Speed > 0 ? Ground / Settings.Speed : FVec3{};
			if (!Motor.Step(Index, Settings, Direction, false, Duration, false))
			{
				Out.Status = Motor.bIterationLimit ? E::IterationLimit : E::MotorFailed;
				return Out;
			}
			const auto& End = Motor.State;
			Next.Center = End.Center;
			Next.Mode = End.bGrounded ? M::Ground : M::Air;
			Out.Support = End.Support;
			Out.Blocker = End.Blocker;
			Out.Sweeps += End.Sweeps;
			Out.Counters.NodeVisits += End.Counters.NodeVisits;
			Out.Counters.Candidates += End.Counters.Candidates;
			Out.Counters.ExactTests += End.Counters.ExactTests;
			Out.Counters.MeshVisits += End.Counters.MeshVisits;
			Out.Counters.LocalNodeVisits += End.Counters.LocalNodeVisits;
			Out.GroundSeconds = Out.RemainingSeconds;
			Out.RemainingSeconds = 0;
		}
		Out.Displacement = Next.Center - State.Center;
		Out.Status = E::Completed;
		State = Next;
		return Out;
	}

private:
	FCharacterMotor Motor;
};

} // namespace Maho::Simulation
