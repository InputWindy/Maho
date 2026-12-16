#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/PoseReplication.h>

#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EPoseReceive;
constexpr FEntityGuid Id{ 1, 2 };

void CheckPacket(FContext& C)
{
	constexpr FPoseSnapshot A{ Id, 3, 0x01020304, { { 1, -2, 0 } }, -2, 5, 0.5 };
	constexpr unsigned char Reference[]{
		'M','P','S','1', 1,0,0,0,0,0,0,0, 2,0,0,0,0,0,0,0, 3,0,0,0,0,0,0,0,
		4,3,2,1,0,0,0,0, 5,0,0,0,0,0,0,0, 254,255,255,255,255,255,255,255,
		0,0,0,0,0,0,224,63, 0,0,128,63, 0,0,0,192, 0,0,0,0,
		0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,128,63
	};
	FPosePacket Packet;
	static_assert(sizeof(Reference) == Packet.size());
	MAHO_TEST_REQUIRE(C, EncodePoseSnapshot(A, Packet) && std::memcmp(Reference, Packet.data(), Packet.size()) == 0);
	FPoseSnapshot Out;
	MAHO_TEST_REQUIRE(C, DecodePoseSnapshot(Packet, Out) && Out.Id == Id && Out.Lifetime == 3 && Out.Step == A.Step
		&& Out.Tick == -2 && Out.Segment == 5 && Out.Fraction == 0.5 && Out.Pose.Center.Y == -2);
	FPoseReceiver Client(Id, 3);
	for (std::size_t N = 0; N < Packet.size(); ++N)
	{
		MAHO_TEST_REQUIRE(C, Client.Receive(std::span{ Packet }.first(N)) == E::Invalid);
	}
	std::array<std::byte, 89> Extra{};
	std::copy(Packet.begin(), Packet.end(), Extra.begin());
	MAHO_TEST_REQUIRE(C, Client.Receive(Extra) == E::Invalid);

	// Wrong version, invalid lifetime / segment, fraction 1, NaN X and nonunit rotation.
	for (const auto Offset : { 3u, 20u, 36u, 58u, 63u, 87u })
	{
		auto Bad = Packet;
		Bad[Offset] = Offset == 58 ? std::byte{ 240 } : Offset == 63 ? std::byte{ 127 } : std::byte{};
		if (Offset == 63) { Bad[62] = std::byte{ 192 }; }
		Out.Step = 71;
		MAHO_TEST_REQUIRE(C, Client.Receive(Bad) == E::Invalid && !Client.Latest()
			&& !DecodePoseSnapshot(Bad, Out) && Out.Step == 71);
	}
	const auto Reject = [&](FPoseSnapshot S)
	{
		auto Saved = Packet;
		return !EncodePoseSnapshot(S, Saved) && Saved == Packet;
	};
	auto Bad = A;
	Bad.Id = {};
	MAHO_TEST_REQUIRE(C, Reject(Bad));
	Bad = A;
	Bad.Pose.Center.Z = std::numeric_limits<float>::infinity();
	MAHO_TEST_REQUIRE(C, Reject(Bad));
	Bad = A;
	Bad.Fraction = std::numeric_limits<double>::quiet_NaN();
	MAHO_TEST_REQUIRE(C, Reject(Bad));
}

void CheckStream(FContext& C)
{
	FPoseReceiver Client(Id, 11);
	FDisplayPose Show{};
	MAHO_TEST_REQUIRE(C, !Client.Sample(0, 0, Show));
	const auto Send = [&](FPoseSnapshot State)
	{
		FPosePacket Packet;
		return EncodePoseSnapshot(State, Packet) ? Client.Receive(Packet) : E::Invalid;
	};
	const FPoseSnapshot A{ Id, 11, 0, { { 1, 2, -2 } }, 20, 1, 0.25 };
	const FPoseSnapshot B{ Id, 11, 4, { { 5, 2, 2 }, { 0, 1, 0, 0 } }, -4, 1, 0.75 };
	MAHO_TEST_REQUIRE(C, Send(A) == E::Accepted && Send(B) == E::Accepted && Send(B) == E::Stale
		&& Send({ Id, 11, 2 }) == E::Stale && Send({ Id, 10, 100 }) == E::WrongStream
		&& Send({ Id, 12, 100 }) == E::WrongStream && Send({ { 3, 3 }, 11, 10 }) == E::WrongStream);
	MAHO_TEST_REQUIRE(C, Client.Sample(2, 0, Show) && Show.Pose.Center.X == 3 && Show.Pose.Center.Z == 0
		&& Show.Tick == 8.5 && std::abs(Show.Pose.Rotation.Y - std::sqrt(0.5)) < 1e-6
		&& std::abs(Show.Pose.Rotation.W - std::sqrt(0.5)) < 1e-6);
	MAHO_TEST_REQUIRE(C, !Client.Sample(2, 1, Show) && !Client.Sample(2, -0.5, Show)
		&& !Client.Sample(2, std::numeric_limits<double>::quiet_NaN(), Show) && Show.Tick == 8.5);
	MAHO_TEST_REQUIRE(C, Client.Sample(7, 0, Show) && Show.Tick == -3.25 && Client.Latest()->Step == 4);
	constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();
	constexpr auto Max = (std::numeric_limits<float>::max)();
	MAHO_TEST_REQUIRE(C, Send({ Id, 11, Last - 1, { { Max, 0, 0 } }, 1, 3 }) == E::Accepted
		&& Client.Sample(3, 0, Show) && Show.Tick == 1 && Show.Segment == 3 && Show.Pose.Center.X == Max
		&& Send({ Id, 11, Last, {}, 1, 2 }) == E::Stale);
	MAHO_TEST_REQUIRE(C, Send({ Id, 11, Last, { { -Max, 0, 0 }, { 0, 0, 0, -1 } }, 2, 3 }) == E::Accepted
		&& Client.Sample(Last - 1, 0.5, Show) && Show.Tick == 1.5 && Show.Pose.Center.X == 0
		&& Show.Pose.Rotation.W == 1 && Send(A) == E::Stale);
}

void Measure(FContext& C)
{
	using Clock = std::chrono::steady_clock;
	FPoseReceiver Client(Id, 1);
	FPosePacket Packet;
	FDisplayPose Show;
	bool Good = true;
	std::array<long long, 101> Ns{};
	std::uint64_t Step{};
	const auto Before = FMemory::CaptureSnapshot();
	for (auto& Time : Ns)
	{
		const auto Start = Clock::now();
		for (int I = 0; I < 128; ++I)
		{
			const FPoseSnapshot State{ Id, 1, Step, { { static_cast<float>(Step), 0, 0 } } };
			Good &= EncodePoseSnapshot(State, Packet) && Client.Receive(Packet) == E::Accepted
				&& Client.Sample(Step ? Step - 1 : 0, 0.5, Show)
				&& Show.Pose.Center.X == (Step ? static_cast<float>(Step) - 0.5f : 0);
			++Step;
		}
		Time = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Start).count() / 128;
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(C, Good && Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	std::sort(Ns.begin(), Ns.end());
	C.Report(std::format("receiver={}B packet={}B encode+receive+sample ns (128/batch) p50={} p99={} max={}",
		sizeof(Client), Packet.size(), Ns[50], Ns[99], Ns.back()));
}

void PoseReplication(FContext& C)
{
	CheckPacket(C);
	if (!C.IsAborted()) { CheckStream(C); }
	if (!C.IsAborted()) { Measure(C); }
}
} // namespace

MAHO_TEST_CASE("World.PoseReplication", PoseReplication)
