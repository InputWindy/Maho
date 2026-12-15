/// @file Absolute rigid targets and point events. See docs/OBJECT_PLAYBACK.md.
#pragma once

#include <GameWorld/RigidAnimation.h>

#include <array>

namespace Maho::Simulation
{
enum class EPlaybackDirection : std::uint8_t { Paused, Forward, Reverse };
enum class EPlaybackStatus : std::uint8_t { Completed, Invalid, TimeOverflow, InsufficientCapacity };

struct FObjectMarker
{
	std::uint32_t Tick{}, Id{};
};

struct FObjectEvent
{
	std::int64_t Tick{};
	std::uint32_t Id{};
	bool operator==(const FObjectEvent&) const = default;
};

struct FObjectFrame
{
	std::int64_t Tick{};
	FRigidPose Pose{};
	std::size_t EventCount{};
};

/// Immutable during playback. The owner commits the proposed time and
/// publishes the events only after the corresponding world step succeeds.
class FObjectPlayback
{
	using FTrack = std::span<const FRigidKey>;
	using FPhase = RigidAnimationDetail::FPhase;
	using E = EPlaybackStatus;

public:
	/// One clock and event stream for both tracks. A loop has one seam marker
	/// phase (zero), and each track must close without a pose discontinuity.
	[[nodiscard]] bool Build(std::uint32_t Duration, bool Loop, FTrack Primary, FTrack Secondary = {},
		std::span<const FObjectMarker> Markers = {})
	{
		for (std::size_t I = 0; I < Markers.size(); ++I)
		{
			const auto& M = Markers[I];
			if (M.Tick > Duration || (Loop && M.Tick == Duration)) { return false; }
			if (I)
			{
				const auto& Prev = Markers[I - 1];
				if (M.Tick < Prev.Tick || (M.Tick == Prev.Tick && M.Id <= Prev.Id)) { return false; }
			}
		}
		if (Loop && (!Closed(Primary) || (!Secondary.empty() && !Closed(Secondary)))) { return false; }
		const std::array Tracks{ Primary, Secondary };
		FRigidAnimation Clip;
		if (!Clip.Build(Duration, std::span{ Tracks }.first(Secondary.empty() ? 1 : 2))) { return false; }
		std::vector<FObjectMarker> Pending(Markers.begin(), Markers.end());
		Animation = std::move(Clip);
		Points.swap(Pending);
		Looping = Loop;
		return true;
	}

	/// Only a finite, built clip has a terminal sample.
	[[nodiscard]] bool AtEnd(std::int64_t Tick) const noexcept
	{
		return !Looping && Animation.DurationTicks() && Tick == Animation.DurationTicks();
	}

	/// Ticks measures travel in clip ticks. Weight selects the second track.
	/// Forward (From, To], reverse [To, From), ascending IDs at each time.
	/// On failure neither output changes. No internal clock or allocation.
	[[nodiscard]] EPlaybackStatus Advance(std::int64_t From, EPlaybackDirection Direction, std::uint32_t Ticks,
		float Weight, std::span<FObjectEvent> Events, FObjectFrame& Out) const noexcept
	{
		const std::int64_t Duration = Animation.DurationTicks();
		if (!Duration || (!Looping && (From < 0 || From > Duration)) || !(Weight >= 0 && Weight <= 1)
			|| (Animation.TrackCount() == 1 && Weight != 0)) { return E::Invalid; }
		const std::int64_t Travel = Ticks;
		auto To = From;
		switch (Direction)
		{
		case EPlaybackDirection::Paused:
			break;
		case EPlaybackDirection::Forward:
			if (From > (std::numeric_limits<std::int64_t>::max)() - Travel) { return E::TimeOverflow; }
			To = Looping ? From + Travel : (std::min)(From + Travel, Duration);
			break;
		case EPlaybackDirection::Reverse:
			if (From < (std::numeric_limits<std::int64_t>::min)() + Travel) { return E::TimeOverflow; }
			To = Looping ? From - Travel : (std::max)(From - Travel, std::int64_t{});
			break;
		default:
			return E::Invalid;
		}

		const auto Phase = [&](std::int64_t Time)
		{
			return Looping ? RigidAnimationDetail::Split(Time, Duration)
				: FPhase{ 0, static_cast<std::uint32_t>(Time) };
		};
		const auto A = Phase(From);
		const auto B = Phase(To);
		const bool Reverse = To < From;
		std::size_t Cursor{}, Count{};
		if (From != To && !Points.empty())
		{
			Cursor = Rank(A.Tick, Reverse);
			const auto End = Rank(B.Tick, Reverse);
			if (A.Cycle == B.Cycle)
			{
				Count = Reverse ? Cursor - End : End - Cursor;
				if (Count > Events.size()) { return E::InsufficientCapacity; }
			}
			else
			{
				// Cycle distance is bounded by the unsigned 32-bit travel.
				const auto Whole = static_cast<std::size_t>((Reverse ? A.Cycle - B.Cycle : B.Cycle - A.Cycle) - 1);
				const auto Tail = Reverse ? Cursor : Points.size() - Cursor;
				const auto Head = Reverse ? Points.size() - End : End;
				if (Tail > Events.size() || Head > Events.size() - Tail
					|| Whole > (Events.size() - Tail - Head) / Points.size()) { return E::InsufficientCapacity; }
				Count = Tail + Head + Whole * Points.size();
			}
		}

		std::array<FRigidPose, 2> Poses;
		if (!Animation.SamplePose(B.Tick, false, std::span{ Poses }.first(Animation.TrackCount()))) { return E::Invalid; }
		const auto Target = Weight == 0 ? Poses[0] : Weight == 1 ? Poses[1] : Blend(Poses[0], Poses[1], Weight);
		if (Count) { Emit(From, A.Tick, Reverse, Cursor, Events.first(Count)); }
		Out = { To, Target, Count };
		return E::Completed;
	}

private:
	static bool Closed(FTrack Track) noexcept
	{
		if (Track.empty()) { return false; }
		const auto& First = Track.front().Pose;
		const auto& Last = Track.back().Pose;
		const auto A = First.Rotation;
		const auto B = Last.Rotation;
		return FVec3d::FromFloat(First.Translation) == FVec3d::FromFloat(Last.Translation)
			&& ((A.X == B.X && A.Y == B.Y && A.Z == B.Z && A.W == B.W)
				|| (A.X == -B.X && A.Y == -B.Y && A.Z == -B.Z && A.W == -B.W));
	}

	static FRigidPose Blend(FRigidPose A, FRigidPose B, double Weight) noexcept
	{
		using RigidAnimationDetail::FTransformD;
		const auto First = FTransformD::From(A);
		const auto Last = FTransformD::From(B);
		return FTransformD{ First.P * (1 - Weight) + Last.P * Weight,
			First.Q.Slerp(Last.Q, Weight) }.ToFloat();
	}

	std::size_t Rank(std::uint32_t Tick, bool Reverse) const noexcept
	{
		const auto It = std::partition_point(Points.begin(), Points.end(), [=](const FObjectMarker& M)
		{
			return Reverse ? M.Tick < Tick : M.Tick <= Tick;
		});
		return static_cast<std::size_t>(It - Points.begin());
	}

	void Emit(std::int64_t Time, std::int64_t Phase, bool Reverse, std::size_t Cursor,
		std::span<FObjectEvent> Events) const noexcept
	{
		// Walk complete time groups. Derive each time from its predecessor,
		// avoiding cycle * duration outside the signed range near INT64_MIN.
		std::size_t Written = 0;
		while (Written < Events.size())
		{
			if (Reverse && !Cursor) { Cursor = Points.size(); }
			if (!Reverse && Cursor == Points.size()) { Cursor = 0; }
			const std::int64_t Tick = Points[Reverse ? Cursor - 1 : Cursor].Tick;
			auto Distance = Reverse ? Phase - Tick : Tick - Phase;
			if (Distance <= 0) { Distance += Animation.DurationTicks(); }
			Time += Reverse ? -Distance : Distance;
			Phase = Tick;
			auto Begin = Cursor;
			auto End = Cursor;
			if (Reverse)
			{
				while (Begin && Points[Begin - 1].Tick == Tick) { --Begin; }
				Cursor = Begin;
			}
			else
			{
				while (End < Points.size() && Points[End].Tick == Tick) { ++End; }
				Cursor = End;
			}
			for (auto I = Begin; I < End; ++I) { Events[Written++] = { Time, Points[I].Id }; }
		}
	}

	FRigidAnimation Animation;
	std::vector<FObjectMarker> Points;
	bool Looping{};
};
} // namespace Maho::Simulation
