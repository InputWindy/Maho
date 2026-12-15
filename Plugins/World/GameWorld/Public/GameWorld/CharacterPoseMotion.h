/// @file One displacement interval for an upright capsule and independent facing.
/// See docs/CHARACTER_POSE_MOTION.md for composition and publication boundaries.
#pragma once

#include <GameWorld/CharacterMotion.h>

namespace Maho::Simulation
{

struct FCharacterPose
{
	FVec3 Center{};
	FQuat Rotation{};
};

struct FCharacterPoseResult
{
	ECharacterMotionStatus Status = ECharacterMotionStatus::InvalidInput;
	FEntityGuid Blocker{}; // First contact, including an exact endpoint touch.
	FVec3 Displacement{};
	std::uint32_t Contacts{}, Sweeps{};
	FSpatialCounters Counters{};

	[[nodiscard]] bool Completed() const noexcept { return Status == ECharacterMotionStatus::Completed; }
};

namespace CharacterPoseDetail
{
using V = FVec3d;

[[nodiscard]] inline bool Unit(FQuat Q) noexcept
{
	const auto NormSq = V{ Q.X, Q.Y, Q.Z }.LengthSq() + static_cast<double>(Q.W) * Q.W;
	return std::abs(NormSq - 1) <= 8 * std::numeric_limits<float>::epsilon();
}

[[nodiscard]] inline bool Fits(V P) noexcept
{
	constexpr auto Max = (std::numeric_limits<float>::max)();
	return std::abs(P.X) <= Max && std::abs(P.Y) <= Max && std::abs(P.Z) <= Max;
}

// UE 5.6 MovementComponent.cpp:711-775,778-810. Retain the crease component
// when projecting onto the next face would send us back through the old face.
[[nodiscard]] inline V Slide(V Remaining, V Normal, V Previous) noexcept
{
	const double Inward = Normal.Dot(Remaining);
	if (Inward >= 0) { return Remaining; }
	const auto Tangent = Remaining - Normal * (Inward / Normal.LengthSq());
	if (Previous.Dot(Normal) <= 0 && Previous.Dot(Tangent) < 0)
	{
		const auto Axis = SpatialDetail::Cross(Normal, Previous);
		if (Axis.LengthSq() > 0) { return Axis * (Axis.Dot(Remaining) / Axis.LengthSq()); }
	}
	return Tangent;
}

// Round a contact centre toward the outside on the axes where conversion
// rounded inward. No shift on an exactly representable wall or touching start.
[[nodiscard]] inline bool ContactCenter(V Exact, V Normal, float Radius, FVec3& Out) noexcept
{
	if (!Fits(Exact)) { return false; }
	Out = Exact.ToFloat();
	const auto Round = [](double X, double N, float& Value)
	{
		if ((Value - X) * N < 0)
		{
			constexpr auto Inf = std::numeric_limits<float>::infinity();
			Value = std::nextafter(Value, N < 0 ? -Inf : Inf);
		}
	};
	Round(Exact.X, Normal.X, Out.X);
	Round(Exact.Y, Normal.Y, Out.Y);
	Round(Exact.Z, Normal.Z, Out.Z);
	return (V::FromFloat(Out) - Exact).LengthSq() < static_cast<double>(Radius) * Radius;
}
} // namespace CharacterPoseDetail

/// WorldDelta is a displacement in metres, already composed for this interval.
/// LocalRotationDelta is right-multiplied once, even for blocked translation.
/// MaxSweeps counts all queries including penetration checks. The caller owns
/// the pose and the immutable index. Failure leaves Pose untouched.
[[nodiscard]] inline FCharacterPoseResult SolveCharacterPose(const FSpatialIndex& Index,
	const FCharacterConfig& Config, FCharacterPose& Pose, FVec3 WorldDelta, FQuat LocalRotationDelta,
	std::uint32_t MaxSweeps) noexcept
{
	using E = ECharacterMotionStatus;
	using V = FVec3d;
	FCharacterPoseResult Out;
	const auto Requested = V::FromFloat(WorldDelta);
	if (!Config.Valid() || !V::FromFloat(Pose.Center).IsFinite() || !Requested.IsFinite()
		|| !CharacterPoseDetail::Unit(Pose.Rotation) || !CharacterPoseDetail::Unit(LocalRotationDelta))
	{
		return Out;
	}

	FSpatialQuery Q;
	Q.Radius = Config.Radius;
	Q.HalfSegment = Config.HalfSegment;
	Q.Counters = &Out.Counters;
	Q.Start = Pose.Center;
	FSpatialHit Hit;
	const auto Sweep = [&](FVec3 End, bool PenetratingOnly)
	{
		if (Out.Sweeps == MaxSweeps) { Out.Status = E::IterationLimit; return false; }
		++Out.Sweeps;
		Q.End = End;
		Q.bPenetratingOnly = PenetratingOnly;
		Hit = Index.Sweep(Q);
		if (!Hit.bValid) { Out.Status = E::Unavailable; return false; }
		if (Hit.bStartPenetrating)
		{
			Out.Status = Out.Sweeps == 1 ? E::Penetrating : E::PrecisionLoss;
			if (!Out.Contacts) { Out.Blocker = Hit.Id; }
			return false;
		}
		return true;
	};

	// A zero-time contact can win the identity tie-break over a different
	// penetrating shape. Check penetration independently before the first move.
	if (!Sweep(Q.Start, true)) { return Out; }
	V Remaining = Requested, Previous{};
	while (Remaining != V{})
	{
		const auto Start = V::FromFloat(Q.Start);
		const auto Goal = Start + Remaining;
		if (!CharacterPoseDetail::Fits(Goal)) { Out.Status = E::PrecisionLoss; return Out; }
		const auto End = Goal.ToFloat();
		const auto Delta = V::FromFloat(End) - Start;
		// A lost input axis can change the first contact. Subsequent projections
		// can contain sub-ulp residuals on otherwise representable tangents.
		if (Delta == V{} || (!Out.Contacts && ((Remaining.X != 0 && Delta.X == 0)
			|| (Remaining.Y != 0 && Delta.Y == 0) || (Remaining.Z != 0 && Delta.Z == 0))))
		{
			Out.Status = E::PrecisionLoss;
			return Out;
		}
		if (!Sweep(End, false)) { return Out; }
		if (!Hit.bHit) { Q.Start = End; break; }

		if (!Out.Contacts) { Out.Blocker = Hit.Id; }
		++Out.Contacts;
		const auto Normal = V::FromFloat(Hit.Normal);
		if (!(Normal.LengthSq() > 0) || !Normal.IsFinite()
			|| !CharacterPoseDetail::ContactCenter(Start + Delta * Hit.ExactFraction, Normal, Q.Radius, Q.Start))
		{
			Out.Status = E::PrecisionLoss;
			return Out;
		}
		Remaining = CharacterPoseDetail::Slide(Delta * (1 - Hit.ExactFraction), Normal, Previous);
		if (Remaining.Dot(Requested) <= 0) { break; }
		Previous = Normal;
	}

	if (Requested != V{} && !Sweep(Q.Start, true)) { return Out; }
	const auto Actual = V::FromFloat(Q.Start) - V::FromFloat(Pose.Center);
	if (!CharacterPoseDetail::Fits(Actual)) { Out.Status = E::PrecisionLoss; return Out; }
	// UE 5.6 CharacterMovementComponent.cpp:2082-2092 applies the equivalent
	// world rotation after translation. Our input is in the initial local frame.
	Pose = { Q.Start, (Pose.Rotation * LocalRotationDelta).Normalized() };
	Out.Displacement = Actual.ToFloat();
	Out.Status = E::Completed;
	return Out;
}

} // namespace Maho::Simulation
