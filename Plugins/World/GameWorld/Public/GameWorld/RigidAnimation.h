/// @file CPU rigid tracks and stateless root extraction. See docs/ANIMATION_RIGID_TRACKS.md.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho::Simulation
{
struct FRigidPose
{
	FVec3 Translation{};
	FQuat Rotation{};
};

struct FRigidKey
{
	std::uint32_t Tick{};
	FRigidPose Pose{};
};

namespace RigidAnimationDetail
{
// Double precision through interpolation, relative transforms and loop powers.
// See docs/ue_distill/ANIMATION_ROOT_MOTION.md for UE 5.6.1 references.
struct FRotation
{
	FVec3d V{};
	double W{ 1 };

	static FRotation From(FQuat Q) noexcept { return { { Q.X, Q.Y, Q.Z }, Q.W }; }

	double Dot(FRotation B) const noexcept { return V.Dot(B.V) + W * B.W; }
	bool IsUnit() const noexcept { return std::abs(Dot(*this) - 1) <= 8 * std::numeric_limits<float>::epsilon(); }
	FRotation Conjugate() const noexcept { return { -V, W }; }
	FRotation Unit() const noexcept
	{
		const auto Scale = 1 / std::sqrt(Dot(*this));
		return { V * Scale, W * Scale };
	}

	FQuat ToFloat() const noexcept
	{
		return { static_cast<float>(V.X), static_cast<float>(V.Y), static_cast<float>(V.Z), static_cast<float>(W) };
	}

	static FVec3d Cross(FVec3d A, FVec3d B) noexcept
	{
		return { A.Y * B.Z - A.Z * B.Y, A.Z * B.X - A.X * B.Z, A.X * B.Y - A.Y * B.X };
	}

	// Same Hamilton product and vector action as Math/IMath.h FQuat.
	FRotation operator*(FRotation B) const noexcept
	{
		return FRotation{ B.V * W + V * B.W + Cross(V, B.V), W * B.W - V.Dot(B.V) }.Unit();
	}

	FVec3d Rotate(FVec3d P) const noexcept
	{
		const auto T = Cross(V, P) * 2;
		return P + T * W + Cross(V, T);
	}

	// UE Core/Private/Math/UnrealMath.cpp:1226-1255, Quat.h:660-662.
	FRotation Slerp(FRotation B, double T) const noexcept
	{
		const auto Cos = Dot(B);
		double Left = 1 - T;
		double Right = Cos < 0 ? -T : T;
		if (std::abs(Cos) < 0.9999)
		{
			const auto Angle = std::acos(std::abs(Cos));
			const auto Scale = 1 / std::sin(Angle);
			Left = std::sin(Left * Angle) * Scale;
			Right = std::sin(Right * Angle) * Scale;
		}
		return FRotation{ V * Left + B.V * Right, W * Left + B.W * Right }.Unit();
	}
};

inline bool Fits(FVec3d V) noexcept
{
	constexpr auto Max = (std::numeric_limits<float>::max)();
	return std::abs(V.X) <= Max && std::abs(V.Y) <= Max && std::abs(V.Z) <= Max;
}

struct FTransformD
{
	FVec3d P{};
	FRotation Q{};

	static FTransformD From(FRigidPose Pose) noexcept
	{
		return { FVec3d::FromFloat(Pose.Translation), FRotation::From(Pose.Rotation).Unit() };
	}

	FRigidPose ToFloat() const noexcept { return { P.ToFloat(), Q.ToFloat() }; }

	// UE Core/Private/Math/Transform.cpp:169-199, unit scale.
	FTransformD RelativeTo(const FTransformD& Base) const noexcept
	{
		const auto Inv = Base.Q.Conjugate();
		return { Inv.Rotate(P - Base.P), Inv * Q };
	}

	FTransformD operator*(const FTransformD& B) const noexcept
	{
		return { P + Q.Rotate(B.P), Q * B.Q };
	}
};

inline FTransformD Sample(std::span<const FRigidKey> Keys, std::uint32_t Tick) noexcept
{
	if (Keys.size() == 1 || !Tick) { return FTransformD::From(Keys.front().Pose); }
	const auto It = std::lower_bound(Keys.begin(), Keys.end(), Tick,
		[](const FRigidKey& Key, std::uint32_t At) { return Key.Tick < At; });
	const auto B = FTransformD::From(It->Pose);
	if (It->Tick == Tick) { return B; }
	const auto& Prev = *(It - 1);
	const auto A = FTransformD::From(Prev.Pose);
	const auto T = static_cast<double>(Tick - Prev.Tick) / (It->Tick - Prev.Tick);
	return { { std::lerp(A.P.X, B.P.X, T), std::lerp(A.P.Y, B.P.Y, T), std::lerp(A.P.Z, B.P.Z, T) },
		A.Q.Slerp(B.Q, T) };
}

struct FPhase
{
	std::int64_t Cycle;
	std::uint32_t Tick;
};

inline FPhase Split(std::int64_t Time, std::int64_t Duration) noexcept
{
	const auto Rem = Time % Duration;
	return { Time / Duration - (Rem < 0), static_cast<std::uint32_t>(Rem < 0 ? Rem + Duration : Rem) };
}

inline FTransformD Forward(std::span<const FRigidKey> Keys, FPhase A, FPhase B) noexcept
{
	const auto Start = Sample(Keys, A.Tick);
	const auto End = Sample(Keys, B.Tick);
	if (A.Cycle == B.Cycle) { return End.RelativeTo(Start); }

	const auto First = FTransformD::From(Keys.front().Pose);
	const auto Last = FTransformD::From(Keys.back().Pose);
	auto Result = Last.RelativeTo(Start);
	// Unsigned difference spans even the entire signed time axis. One seam
	// already accounted for above. Fold whole cycles into the tail in O(log n).
	auto Whole = static_cast<std::uint64_t>(B.Cycle) - static_cast<std::uint64_t>(A.Cycle) - 1;
	if (Whole)
	{
		auto Power = Last.RelativeTo(First);
		for (;;)
		{
			if (Whole & 1) { Result = Result * Power; }
			Whole >>= 1;
			if (!Whole) { break; }
			Power = Power * Power;
		}
	}
	return B.Tick ? Result * End.RelativeTo(First) : Result;
}
} // namespace RigidAnimationDetail

/// Shared immutable during sampling. Build at an exclusive asset boundary.
/// Times are whole ticks in the caller's clip clock. Track zero is the root.
class FRigidAnimation
{
public:
	FRigidAnimation() = default;
	FRigidAnimation(const FRigidAnimation&) = delete;
	FRigidAnimation& operator=(const FRigidAnimation&) = delete;
	FRigidAnimation(FRigidAnimation&& Other) noexcept { *this = std::move(Other); }
	FRigidAnimation& operator=(FRigidAnimation&& Other) noexcept
	{
		if (this != &Other)
		{
			Length = std::exchange(Other.Length, 0);
			Keys = std::move(Other.Keys);
			Offsets = std::move(Other.Offsets);
		}
		return *this;
	}

	[[nodiscard]] std::uint32_t DurationTicks() const noexcept { return Length; }
	[[nodiscard]] std::size_t TrackCount() const noexcept { return Length ? Offsets.size() - 1 : 0; }

	/// Own a copy. A single key at zero is constant, otherwise require [0, Duration].
	/// Invalid data leaves the old clip intact. Allocation failures propagate.
	[[nodiscard]] bool Build(std::uint32_t Duration, std::span<const std::span<const FRigidKey>> Tracks)
	{
		if (!Duration || Tracks.empty() || Tracks.size() >= Offsets.max_size()) { return false; }
		std::size_t Count = 0;
		for (const auto Track : Tracks)
		{
			if (Track.empty() || Track.front().Tick || (Track.size() > 1 && Track.back().Tick != Duration)
				|| Track.size() > Keys.max_size() - Count) { return false; }
			for (std::size_t I = 0; I < Track.size(); ++I)
			{
				const auto& Key = Track[I];
				if ((I && Track[I - 1].Tick >= Key.Tick) || !FVec3d::FromFloat(Key.Pose.Translation).IsFinite()
					|| !RigidAnimationDetail::FRotation::From(Key.Pose.Rotation).IsUnit()) { return false; }
			}
			Count += Track.size();
		}

		std::vector<FRigidKey> Data;
		std::vector<std::size_t> Starts;
		Data.reserve(Count);
		Starts.reserve(Tracks.size() + 1);
		for (const auto Track : Tracks)
		{
			Starts.push_back(Data.size());
			Data.insert(Data.end(), Track.begin(), Track.end());
		}
		Starts.push_back(Data.size());
		Offsets.swap(Starts);
		Keys.swap(Data);
		Length = Duration;
		return true;
	}

	/// Parent-space transforms. Lock to identity when the first root frame
	/// defines the actor frame and movement is consumed separately.
	[[nodiscard]] bool SamplePose(std::uint32_t Tick, bool LockRoot, std::span<FRigidPose> Out) const noexcept
	{
		if (!Length || Tick > Length || Out.size() != TrackCount()) { return false; }
		if (LockRoot) { Out.front() = {}; }
		for (std::size_t I = LockRoot ? 1 : 0; I < Out.size(); ++I)
		{
			Out[I] = RigidAnimationDetail::Sample(Track(I), Tick).ToFloat();
		}
		return true;
	}

	/// Local delta only. Arbitrary signed windows when looping, otherwise
	/// both endpoints must lie in the clip. Failure leaves Local unchanged.
	[[nodiscard]] bool ExtractRootMotion(std::int64_t From, std::int64_t To, bool Loop, FRigidPose& Local) const noexcept
	{
		using namespace RigidAnimationDetail;
		if (!Length || (!Loop && (From < 0 || To < 0 || From > Length || To > Length))) { return false; }
		if (From == To || Track(0).size() == 1) { Local = {}; return true; }
		const auto Phase = [&](std::int64_t T)
		{
			return Loop ? Split(T, Length) : FPhase{ 0, static_cast<std::uint32_t>(T) };
		};
		auto Delta = Forward(Track(0), Phase((std::min)(From, To)), Phase((std::max)(From, To)));
		if (From > To) { Delta = FTransformD{}.RelativeTo(Delta); }
		if (!Fits(Delta.P)) { return false; }
		Local = Delta.ToFloat();
		return true;
	}

private:
	std::span<const FRigidKey> Track(std::size_t I) const noexcept
	{
		return std::span{ Keys }.subspan(Offsets[I], Offsets[I + 1] - Offsets[I]);
	}

	std::vector<FRigidKey> Keys;
	std::vector<std::size_t> Offsets;
	std::uint32_t Length{};
};

/// Project translation in metres using the confirmed actor orientation.
/// The solver owns composition of LocalRotation on the right. No pose writes.
[[nodiscard]] inline bool MapRootMotion(FQuat Confirmed, const FRigidPose& Local,
	FVec3& WorldTranslation, FQuat& LocalRotation) noexcept
{
	using namespace RigidAnimationDetail;
	const auto Frame = FRotation::From(Confirmed);
	const auto Rotation = FRotation::From(Local.Rotation);
	if (!Frame.IsUnit() || !Rotation.IsUnit()) { return false; }
	const auto World = Frame.Unit().Rotate(FVec3d::FromFloat(Local.Translation));
	if (!Fits(World)) { return false; }
	WorldTranslation = World.ToFloat();
	LocalRotation = Rotation.Unit().ToFloat();
	return true;
}
} // namespace Maho::Simulation
