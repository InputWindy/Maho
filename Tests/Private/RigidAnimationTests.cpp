/// @file CPU-only clip, root motion and steady-state sampling checks.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/RigidAnimation.h>

#include <array>
#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FTrack = std::span<const FRigidKey>;

constexpr FVec3 X{ 1, 0, 0 }, Y{ 0, 1, 0 }, Z{ 0, 0, 1 };
constexpr FQuat Turn{ 0, 0.70710678f, 0, 0.70710678f };
constexpr std::array Root{ FRigidKey{}, FRigidKey{ 8, { { 1, 0.25f, 0 }, Turn } } };
constexpr auto Max = (std::numeric_limits<float>::max)();
constexpr auto Inf = std::numeric_limits<float>::infinity();
constexpr auto MinTime = (std::numeric_limits<std::int64_t>::min)();
constexpr auto MaxTime = (std::numeric_limits<std::int64_t>::max)();

bool Near(FVec3 A, FVec3 B)
{
	return (A - B).LengthSq() < 1e-10f;
}

bool SamePose(FRigidPose A, FRigidPose B)
{
	return Near(A.Translation, B.Translation) && Near(A.Rotation.RotateVector(X), B.Rotation.RotateVector(X))
		&& Near(A.Rotation.RotateVector(Y), B.Rotation.RotateVector(Y));
}

FRigidPose Compose(FRigidPose A, FRigidPose B)
{
	return { A.Translation + A.Rotation.RotateVector(B.Translation), A.Rotation * B.Rotation };
}

void CheckSampling(FContext& C)
{
	FRigidAnimation Clip;
	FRigidPose Delta{ Y, Turn };
	MAHO_TEST_CHECK(C, !Clip.ExtractRootMotion(0, 0, true, Delta) && Near(Delta.Translation, Y));
	MAHO_TEST_CHECK(C, !Clip.SamplePose(0, false, {}));

	// Non-identity root frame. Opposite quaternion signs on a constant child rotation.
	std::array Offset{ FRigidKey{ 0, { { 2, 3, 4 }, Turn } }, FRigidKey{ 8, { { 2, 4, 2 }, { 0, 1, 0, 0 } } } };
	constexpr std::array Child{ FRigidKey{ 0, { X, Turn } }, FRigidKey{ 2, { Y, Turn } },
		FRigidKey{ 8, { { 0, 4, 0 }, { 0, -Turn.Y, 0, -Turn.W } } } };
	constexpr std::array Fixed{ FRigidKey{ 0, { Z } } };
	const std::array Tracks{ FTrack{ Offset }, FTrack{ Child }, FTrack{ Fixed } };
	MAHO_TEST_REQUIRE(C, Clip.Build(8, Tracks));
	Offset[0].Pose = {};
	std::array<FRigidPose, 3> Pose{};
	MAHO_TEST_REQUIRE(C, Clip.SamplePose(4, false, Pose));
	MAHO_TEST_CHECK(C, SamePose(Pose[0], { { 2, 3.5f, 3 }, FQuat::FromAxisAngle(Y, KPi * 0.75f) }));
	MAHO_TEST_CHECK(C, SamePose(Pose[1], { Y * 2, Turn }) && SamePose(Pose[2], { Z }));
	MAHO_TEST_REQUIRE(C, Clip.SamplePose(2, true, Pose));
	MAHO_TEST_CHECK(C, SamePose(Pose[0], {}) && SamePose(Pose[1], Child[1].Pose));
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(0, 8, false, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, { { 2, 1, 0 }, Turn }));
	MAHO_TEST_REQUIRE(C, Clip.SamplePose(8, false, Pose));
	MAHO_TEST_CHECK(C, SamePose(Pose[0], Offset[1].Pose) && SamePose(Pose[1], Child[2].Pose));
	MAHO_TEST_CHECK(C, !Clip.SamplePose(9, true, Pose) && !Clip.SamplePose(0, true, std::span{ Pose }.first(2))
		&& SamePose(Pose[0], Offset[1].Pose));

	// Rejected replacements must retain that complete three-track clip.
	MAHO_TEST_CHECK(C, !Clip.Build(0, Tracks) && !Clip.Build(8, {}) && !Clip.Build(8, std::array{ FTrack{} }));
	for (auto Bad : { FRigidKey{ 0 }, FRigidKey{ 9 }, FRigidKey{ 8, { { Inf, 0, 0 } } },
		FRigidKey{ 8, { {}, { 0, 0, 0, 0 } } }, FRigidKey{ 8, { {}, { 0, 2, 0, 0 } } },
		FRigidKey{ 8, { {}, { 0, 0, 0, std::numeric_limits<float>::quiet_NaN() } } } })
	{
		const std::array Invalid{ FRigidKey{}, Bad };
		MAHO_TEST_CHECK(C, !Clip.Build(8, std::array{ FTrack{ Fixed }, FTrack{ Invalid } }));
	}
	constexpr std::array Duplicate{ FRigidKey{}, FRigidKey{ 2 }, FRigidKey{ 2 }, FRigidKey{ 8 } };
	MAHO_TEST_CHECK(C, !Clip.Build(8, std::array{ FTrack{ Duplicate } }));
	MAHO_TEST_REQUIRE(C, Clip.SamplePose(0, false, Pose));
	MAHO_TEST_CHECK(C, SamePose(Pose[0], { { 2, 3, 4 }, Turn }) && SamePose(Pose[2], { Z }));

	FRigidAnimation Moved{ std::move(Clip) };
	MAHO_TEST_CHECK(C, !Clip.TrackCount() && !Clip.DurationTicks() && !Clip.SamplePose(0, true, {})
		&& !Clip.ExtractRootMotion(0, 8, true, Delta));
	MAHO_TEST_CHECK(C, Moved.TrackCount() == 3 && Moved.DurationTicks() == 8 && Moved.SamplePose(8, true, Pose));
	MAHO_TEST_REQUIRE(C, Clip.Build(8, std::array{ FTrack{ Fixed } }));
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(MinTime, MaxTime, true, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, {}));
}

void CheckWindows(FContext& C)
{
	FRigidAnimation Clip;
	MAHO_TEST_REQUIRE(C, Clip.Build(8, std::array{ FTrack{ Root } }));
	FRigidPose Delta;
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(0, 16, true, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, { { 1, 0.5f, -1 }, { 0, 1, 0, 0 } }));
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(-8, 0, true, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, Root[1].Pose));
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(-4, 4, true, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, { { Turn.Y, 0.25f, 0 }, Turn }));
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(0, 2, false, Delta));
	MAHO_TEST_CHECK(C, SamePose(Delta, { { 0.25f, 0.0625f, 0 }, FQuat::FromAxisAngle(Y, KPi / 8) }));
	MAHO_TEST_CHECK(C, !Clip.ExtractRootMotion(-1, 0, false, Delta) && !Clip.ExtractRootMotion(9, 9, false, Delta)
		&& Delta.Translation.X == 0.25f);
	for (std::int64_t A = -19; A <= 19; ++A)
	for (std::int64_t B = -19; B <= 19; ++B)
	{
		FRigidPose Left, Right, Inverse;
		MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(A, B, true, Delta)
			&& Clip.ExtractRootMotion(A, 3, true, Left) && Clip.ExtractRootMotion(3, B, true, Right)
			&& Clip.ExtractRootMotion(B, A, true, Inverse));
		MAHO_TEST_CHECK(C, SamePose(Compose(Left, Right), Delta) && SamePose(Compose(Delta, Inverse), {}));
	}
	// The same next interval may start with a different actual orientation after a constraint.
	MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(0, 8, true, Delta));
	FVec3 World;
	FQuat Local;
	MAHO_TEST_REQUIRE(C, MapRootMotion({}, Delta, World, Local));
	MAHO_TEST_CHECK(C, SamePose({ World, Local }, Root[1].Pose));
	MAHO_TEST_REQUIRE(C, MapRootMotion(Turn, Delta, Delta.Translation, Delta.Rotation));
	MAHO_TEST_CHECK(C, SamePose(Delta, { { 0, 0.25f, -1 }, Turn }));
	MAHO_TEST_CHECK(C, !MapRootMotion({ 0, 0, 0, 0 }, {}, World, Local)
		&& !MapRootMotion({}, { { Inf, 0, 0 } }, World, Local)
		&& !MapRootMotion(FQuat::FromAxisAngle(Y, KPi / 4), { { Max, 0, Max } }, World, Local)
		&& SamePose({ World, Local }, Root[1].Pose));
}

void CheckFrames(FContext& C)
{
	FRigidAnimation Clip;
	// A negative dot must still take the shorter arc. The second track
	// turns exactly 180 degrees, selecting the sign authored by the key.
	constexpr std::array Short{ FRigidKey{}, FRigidKey{ 4, { Z, { 0, -Turn.Y, 0, -Turn.W } } } };
	constexpr std::array Half{ FRigidKey{}, FRigidKey{ 4, { Y, { 0, 0, -1, 0 } } } };
	MAHO_TEST_REQUIRE(C, Clip.Build(4, std::array{ FTrack{ Short }, FTrack{ Half } }));
	std::array<FRigidPose, 2> Pose{};
	FRigidPose Delta;
	MAHO_TEST_REQUIRE(C, Clip.SamplePose(2, false, Pose) && Clip.ExtractRootMotion(0, 2, false, Delta));
	MAHO_TEST_CHECK(C, SamePose(Pose[0], Delta) && SamePose(Delta, { Z * 0.5f, FQuat::FromAxisAngle(Y, KPi / 4) }));
	MAHO_TEST_CHECK(C, Near(Pose[1].Rotation.RotateVector(X), -Y));
	FVec3 World;
	FQuat Local;
	MAHO_TEST_REQUIRE(C, MapRootMotion(FQuat::FromAxisAngle(X, KPi / 2), Delta, World, Local));
	MAHO_TEST_CHECK(C, SamePose({ World, Local }, { -Y * 0.5f, Delta.Rotation }));
	MAHO_TEST_CHECK(C, !MapRootMotion({}, { X, { 0, 0, 0, 0 } }, World, Local)
		&& SamePose({ World, Local }, { -Y * 0.5f, Delta.Rotation }));
}

void CheckLimits(FContext& C)
{
	FRigidAnimation Clip;
	FRigidPose Delta;
	constexpr std::array Linear{ FRigidKey{}, FRigidKey{ 1, { X } } };
	MAHO_TEST_REQUIRE(C, Clip.Build(1, std::array{ FTrack{ Linear } }));
	MAHO_TEST_CHECK(C, Clip.ExtractRootMotion(MaxTime - 1, MaxTime, true, Delta) && Delta.Translation.X == 1);
	MAHO_TEST_CHECK(C, Clip.ExtractRootMotion(MinTime, MaxTime, true, Delta) && Delta.Translation.X == 0x1p64f);
	MAHO_TEST_CHECK(C, Clip.ExtractRootMotion(MaxTime, MinTime, true, Delta) && Delta.Translation.X == -0x1p64f);
	// Endpoints that round to the same float still carry local motion.
	constexpr std::array Far{ FRigidKey{ 0, { { 16777216, 0, 0 } } }, FRigidKey{ 8, { { 16777218, 0, 0 } } } };
	MAHO_TEST_REQUIRE(C, Clip.Build(8, std::array{ FTrack{ Far } }));
	MAHO_TEST_CHECK(C, Clip.ExtractRootMotion(MinTime, MinTime + 1, true, Delta) && Delta.Translation.X == 0.25f);
	constexpr std::array Huge{ FRigidKey{}, FRigidKey{ 2, { { Max, 0, 0 } } } };
	MAHO_TEST_REQUIRE(C, Clip.Build(2, std::array{ FTrack{ Huge } }));
	MAHO_TEST_CHECK(C, Clip.ExtractRootMotion(0, 2, true, Delta) && Delta.Translation.X == Max);
	MAHO_TEST_CHECK(C, !Clip.ExtractRootMotion(0, 4, true, Delta) && Delta.Translation.X == Max);
}

void CheckAnimation(FContext& C)
{
	CheckSampling(C);
	CheckWindows(C);
	CheckFrames(C);
	CheckLimits(C);
}

void CheckScale(FContext& C)
{
	using FClock = std::chrono::steady_clock;
	constexpr std::size_t Bones = 64, Batch = 32, Warm = 5, Samples = 101;
	constexpr std::array<std::int64_t, 3> Cycles{ 2, 1026, 1'000'002 };
	FRigidAnimation Clip;
	std::array<FTrack, Bones> Tracks{};
	Tracks.fill(Root);
	const auto Initial = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(C, Clip.Build(8, Tracks));
	const auto Built = FMemory::CaptureSnapshot();
	std::array<std::array<FRigidPose, Bones>, Batch> Poses{};
	std::array<FRigidPose, Batch> Results{};
	std::array<std::array<std::int64_t, Samples>, Cycles.size() + 1> Times{};
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t S = 0; S < Samples + Warm; ++S)
	for (std::size_t K = 0; K < Times.size(); ++K)
	{
		const auto Row = (S + K) % Times.size();
		const auto Tick = static_cast<std::uint32_t>(1 + S % 7);
		const auto Begin = FClock::now();
		if (Row == Cycles.size())
		{
			for (auto& Pose : Poses) { MAHO_TEST_REQUIRE(C, Clip.SamplePose(Tick, false, Pose)); }
		}
		else
		{
			const auto Start = static_cast<std::int64_t>(S) * 8;
			for (auto& Delta : Results)
			{
				MAHO_TEST_REQUIRE(C, Clip.ExtractRootMotion(Start, Start + Cycles[Row] * 8, true, Delta));
			}
		}
		const auto End = FClock::now();
		if (S >= Warm)
		{
			Times[Row][S - Warm] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Begin).count();
		}
		if (Row == Cycles.size())
		{
			const float Phase = static_cast<float>(Tick) / 8;
			const FRigidPose Expected{ Root[1].Pose.Translation * Phase, FQuat::FromAxisAngle(Y, KPi * Phase / 2) };
			for (const auto& Pose : Poses)
			for (const auto& Bone : Pose) { MAHO_TEST_REQUIRE(C, SamePose(Bone, Expected)); }
		}
		else
		{
			// Each four cycles close a square and rise one metre. Two more
			// cycles finish diagonally opposite with the facing reversed.
			const FRigidPose Expected{ { 1, static_cast<float>(Cycles[Row]) / 4, -1 }, { 0, 1, 0, 0 } };
			for (auto Delta : Results) { MAHO_TEST_REQUIRE(C, SamePose(Delta, Expected)); }
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount
		&& After.TotalCurrentBytes == Before.TotalCurrentBytes);
	C.Report(std::format("bones={} keys={} batch={} warm={} samples={} clipBytes={} processPeakBytes={} alloc={} free={}",
		Bones, Bones * Root.size(), Batch, Warm, Samples, Built.TotalCurrentBytes - Initial.TotalCurrentBytes,
		After.TotalPeakBytes, After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount));
	for (std::size_t Row = 0; Row < Times.size(); ++Row)
	{
		auto& T = Times[Row];
		std::sort(T.begin(), T.end());
		C.Report(std::format("{} ns per batch p50={} p99={} max={}",
			Row < Cycles.size() ? std::format("root cycles={}", Cycles[Row]) : std::string("pose"),
			T[50], T[99], T.back()));
	}
}
} // namespace

MAHO_TEST_CASE("World.RigidAnimation", CheckAnimation)
MAHO_TEST_CASE("World.RigidAnimationScale", CheckScale)
