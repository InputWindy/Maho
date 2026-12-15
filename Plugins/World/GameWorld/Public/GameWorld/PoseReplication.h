/// @file Committed movement snapshots. See docs/POSE_REPLICATION.md.
#pragma once

#include <GameWorld/CharacterPoseMotion.h>
#include <GameWorld/RigidAnimation.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace Maho::Simulation
{
struct FPoseSnapshot
{
	FEntityGuid Id{};
	std::uint64_t Lifetime{}, Step{};
	FCharacterPose Pose{};
	std::int64_t Tick{};
	std::uint64_t Segment{ 1 };
	double Fraction{};
};

using FPosePacket = std::array<std::byte, 88>;

namespace PoseReplicationDetail
{
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
static_assert(std::endian::native == std::endian::little || std::endian::native == std::endian::big);
inline constexpr std::uint32_t Magic = 0x3153504d; // MPS1, little endian.

inline bool Valid(const FPoseSnapshot& S) noexcept
{
	return S.Id.IsValid() && S.Lifetime && S.Segment && S.Fraction >= 0 && S.Fraction < 1
		&& FVec3d::FromFloat(S.Pose.Center).IsFinite() && CharacterPoseDetail::Unit(S.Pose.Rotation);
}

// One field order for both directions. Never serialize compiler padding.
template<class TSnapshot, class TTag, class TVisit>
void Fields(TSnapshot& S, TTag& Tag, TVisit Visit) noexcept
{
	auto& P = S.Pose.Center;
	auto& Q = S.Pose.Rotation;
	const auto Walk = [&](auto&... Values)
	{
		static_assert((sizeof(Values) + ...) == FPosePacket{}.size());
		(Visit(Values), ...);
	};
	Walk(Tag, S.Id.High, S.Id.Low, S.Lifetime, S.Step, S.Segment, S.Tick, S.Fraction,
		P.X, P.Y, P.Z, Q.X, Q.Y, Q.Z, Q.W);
}
} // namespace PoseReplicationDetail

/// Copy from one committed step. Every packet is independently decodable.
[[nodiscard]] inline bool EncodePoseSnapshot(const FPoseSnapshot& State, FPosePacket& Out) noexcept
{
	using namespace PoseReplicationDetail;
	if (!Valid(State)) { return false; }
	auto* Dest = Out.data();
	Fields(State, Magic, [&]<class T>(T Value)
	{
		auto Bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(Value);
		if constexpr (std::endian::native == std::endian::big) { std::reverse(Bytes.begin(), Bytes.end()); }
		std::memcpy(Dest, Bytes.data(), sizeof(T));
		Dest += sizeof(T);
	});
	return true;
}

[[nodiscard]] inline bool DecodePoseSnapshot(std::span<const std::byte> Packet, FPoseSnapshot& Out) noexcept
{
	using namespace PoseReplicationDetail;
	if (Packet.size() != FPosePacket{}.size()) { return false; }
	auto* Source = Packet.data();
	FPoseSnapshot Candidate;
	std::uint32_t Tag{};
	Fields(Candidate, Tag, [&]<class T>(T& Value)
	{
		std::array<std::byte, sizeof(T)> Bytes;
		std::memcpy(Bytes.data(), Source, sizeof(T));
		Source += sizeof(T);
		if constexpr (std::endian::native == std::endian::big) { std::reverse(Bytes.begin(), Bytes.end()); }
		Value = std::bit_cast<T>(Bytes);
	});
	if (Tag != Magic || !Valid(Candidate)) { return false; }
	Out = Candidate;
	return true;
}

enum class EPoseReceive : std::uint8_t { Accepted, Invalid, WrongStream, Stale };

struct FDisplayPose
{
	FCharacterPose Pose{};
	double Tick{};
	std::uint64_t Segment{};
};

/// Single writer. Bind the expected lifetime from the session, never from the
/// packet. A new lifetime requires a fresh receiver. Steps must not wrap.
class FPoseReceiver
{
public:
	FPoseReceiver(FEntityGuid Id, std::uint64_t Lifetime) noexcept : Current{ Id, Lifetime } {}

	[[nodiscard]] EPoseReceive Receive(std::span<const std::byte> Packet) noexcept
	{
		FPoseSnapshot Next;
		if (!DecodePoseSnapshot(Packet, Next)) { return EPoseReceive::Invalid; }
		if (Next.Id != Current.Id || Next.Lifetime != Current.Lifetime) { return EPoseReceive::WrongStream; }
		if (bReady && (Next.Step <= Current.Step || Next.Segment < Current.Segment)) { return EPoseReceive::Stale; }
		Previous = bReady && Next.Segment == Current.Segment ? Current : Next;
		Current = Next;
		bReady = true;
		return EPoseReceive::Accepted;
	}

	[[nodiscard]] const FPoseSnapshot* Latest() const noexcept { return bReady ? &Current : nullptr; }

	/// Server step plus substep. Hold the nearest endpoint outside the window.
	/// The visual pose does not generate movement, collisions or animation events.
	[[nodiscard]] bool Sample(std::uint64_t Step, double Fraction, FDisplayPose& Out) const noexcept
	{
		if (!bReady || !(Fraction >= 0 && Fraction < 1)) { return false; }
		const auto Time = [](const FPoseSnapshot& S) { return static_cast<double>(S.Tick) + S.Fraction; };
		if (Step >= Current.Step || Step < Previous.Step || (Step == Previous.Step && Fraction == 0))
		{
			const auto& End = Step >= Current.Step ? Current : Previous;
			Out = { End.Pose, Time(End), End.Segment };
			return true;
		}

		const auto T = (static_cast<double>(Step - Previous.Step) + Fraction)
			/ static_cast<double>(Current.Step - Previous.Step);
		const auto A = FVec3d::FromFloat(Previous.Pose.Center);
		const auto B = FVec3d::FromFloat(Current.Pose.Center);
		const FVec3d Position{ std::lerp(A.X, B.X, T), std::lerp(A.Y, B.Y, T), std::lerp(A.Z, B.Z, T) };
		using Q = RigidAnimationDetail::FRotation;
		const auto Rotation = Q::From(Previous.Pose.Rotation).Unit().Slerp(Q::From(Current.Pose.Rotation).Unit(), T);
		Out = { { Position.ToFloat(), Rotation.ToFloat() }, std::lerp(Time(Previous), Time(Current), T), Current.Segment };
		return true;
	}

private:
	FPoseSnapshot Current, Previous{};
	bool bReady{};
};
} // namespace Maho::Simulation
