/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave B1 of the P0 character pipeline: the skeleton name /
///        socket table (P1), `IAnimationService::TryFindSocket` (P2), the full-TRS component-space
///        composition that finally propagates a parent's scale (P3), and the new
///        `Plugins/Gameplay/SkeletalRuntime` plugin (asset bridge + double-buffered pose/palette +
///        socket world transform).
///
/// Contract of this header (the same shape every other Sandbox acceptance header follows):
///   1. **Grade the mechanism, not a smoke test.** Every claim of `docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md`
///      §8.4 (T1..T8) is driven with data this suite builds itself and compared against an
///      INDEPENDENT value: a hand-computed position, a hand-computed rotation applied to a basis
///      vector, a `memcmp` of the readable buffers, a generation counter.
///   2. **The fixtures are assets, not descs.** T1 is the only block that feeds `FSkeletonDesc` directly
///      (it grades the registration-time rules); everything else goes through real
///      `FSkeletonAsset` / `FSkeletalMeshAsset` / `FAnimSequenceAsset` values registered into the
///      runtime, so the bridge T7 grades is the bridge the engine uses.
///   3. **No weakening.** The negative cases construct the exact defect (a partial name table, a
///      duplicate bone name, a socket on a bone that does not exist, an unknown socket name) and
///      assert the rejection -- and that the caller's output was not touched.
///   4. **`Expect(...)` from the including translation unit is the only reporting primitive.** This
///      header defines no `Expect`, no `#pragma warning` and no absolute path.
///
/// Include this header AFTER the anonymous namespace that defines `Expect(bool, const char*)`, and
/// call `MahoSandboxWaveB1::RunWaveB1SkeletalRuntimeTests()` once, after the Wave A suite.
#pragma once

#include <Animation/AnimationTypes.h>
#include <Animation/IAnimation.h>
#include <Asset/AssetContainer.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <StandardAssets/SkeletalAssets.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoSandboxWaveB1
{

using Maho::ESkeletalSpaceType;
using Maho::FAnimKeyAsset;
using Maho::FAnimNotifyAsset;
using Maho::FAnimSequenceAsset;
using Maho::FAnimTrackAsset;
using Maho::FAssetGuid;
using Maho::FMat4;
using Maho::FQuat;
using Maho::FSkeletalBoneAsset;
using Maho::FSkeletalInfluenceAsset;
using Maho::FSkeletalInstanceHandle;
using Maho::FSkeletalInstanceView;
using Maho::FSkeletalMeshAsset;
using Maho::FSkeletalRuntimeStats;
using Maho::FSkeletalSectionAsset;
using Maho::FSkeletalSocketAsset;
using Maho::FSkeletalSocketDesc;
using Maho::FSkeletalSocketTransform;
using Maho::FSkeletalVertexAsset;
using Maho::FSkeletonAsset;
using Maho::FSkeletonDesc;
using Maho::FSkeletonHandle;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IAnimationService;
using Maho::ISkeletalRuntime;
using Maho::KInvalidBoneIndex;
using Maho::KInvalidSkeletalBoneIndex;
using Maho::TAssetCodec;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Small, dependency-free assertions
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool WBNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool WBNear(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return WBNear(Left.X, Right.X, Tolerance) && WBNear(Left.Y, Right.Y, Tolerance)
		&& WBNear(Left.Z, Right.Z, Tolerance);
}

/// @brief Component-wise quaternion comparison honouring the `q == -q` identity.
[[nodiscard]] inline bool WBNearQuat(const FQuat& Left, const FQuat& Right,
	float Tolerance) noexcept
{
	const float Dot = (Left.X * Right.X) + (Left.Y * Right.Y) + (Left.Z * Right.Z)
		+ (Left.W * Right.W);
	const float Sign = (Dot < 0.0f) ? -1.0f : 1.0f;
	return WBNear(Left.X, Right.X * Sign, Tolerance) && WBNear(Left.Y, Right.Y * Sign, Tolerance)
		&& WBNear(Left.Z, Right.Z * Sign, Tolerance) && WBNear(Left.W, Right.W * Sign, Tolerance);
}

/// @brief Element-wise matrix comparison (`FMat4` is 16 floats, column-major `M`).
[[nodiscard]] inline bool WBNearMatrix(const FMat4& Left, const FMat4& Right,
	float Tolerance) noexcept
{
	for (int Element = 0; Element < 16; ++Element)
	{
		if (!WBNear(Left.M[Element], Right.M[Element], Tolerance))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] inline FVec3 WBTranslation(const FMat4& Matrix) noexcept
{
	return FVec3{ Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2) };
}

/// @brief The upper-left 3x3 applied to a direction (no translation, no perspective divide).
[[nodiscard]] inline FVec3 WBTransformVector(const FMat4& Matrix, const FVec3& Vector) noexcept
{
	return FVec3{
		Matrix.At(0, 0) * Vector.X + Matrix.At(1, 0) * Vector.Y + Matrix.At(2, 0) * Vector.Z,
		Matrix.At(0, 1) * Vector.X + Matrix.At(1, 1) * Vector.Y + Matrix.At(2, 1) * Vector.Z,
		Matrix.At(0, 2) * Vector.X + Matrix.At(1, 2) * Vector.Y + Matrix.At(2, 2) * Vector.Z };
}

/// @brief Byte comparison of two matrix spans (the determinism gate of T4 / T5).
[[nodiscard]] inline bool WBBytesEqual(std::span<const FMat4> Left,
	std::span<const FMat4> Right) noexcept
{
	return Left.size() == Right.size() && (Left.empty()
		|| std::memcmp(Left.data(), Right.data(), Left.size_bytes()) == 0);
}

/// @brief Element-wise comparison of two matrix spans (the T5 window-equivalence gate; the plan
///        grades that one at 1e-5 because the two decompositions accumulate the clock differently).
[[nodiscard]] inline bool WBNearMatrices(std::span<const FMat4> Left, std::span<const FMat4> Right,
	float Tolerance) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		if (!WBNearMatrix(Left[Index], Right[Index], Tolerance))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] inline std::vector<FMat4> WBCopy(std::span<const FMat4> Source)
{
	return std::vector<FMat4>(Source.begin(), Source.end());
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Fixtures: real assets (the bridge is what T7 grades, so the fixtures must be assets)
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A deterministic, non-zero guid: `High` is a fixed constant, `Low` is the caller's tag.
[[nodiscard]] inline FAssetGuid WBGuid(std::uint64_t Tag) noexcept
{
	return FAssetGuid{ 0x4D41484F00000000ull, Tag };
}

/// @brief `Root -> Spine -> Hand` in the ref pose, with a hand socket 0.5 m along bone X and a root
///        socket at the bone origin.
///
/// No inverse-bind table on purpose: `FSkeletonDesc`'s documented "empty == the palette IS the
/// component-space transform" mode is what makes T3 able to assert the SAME numbers on the CST and on
/// the palette (a real `.mskel` always ships the table, produced by `BuildSkeletonAsset`).
[[nodiscard]] inline FSkeletonAsset WBMakeHandSkeleton()
{
	FSkeletonAsset Skeleton;

	FSkeletalBoneAsset Root;
	Root.Name        = "Root";
	Root.ParentIndex = KInvalidSkeletalBoneIndex;
	Root.RefPosition = FVec3{ 0.0f, 0.0f, 0.0f };

	FSkeletalBoneAsset Spine;
	Spine.Name        = "Spine";
	Spine.ParentIndex = 0u;
	Spine.RefPosition = FVec3{ 0.0f, 1.0f, 0.0f };

	FSkeletalBoneAsset Hand;
	Hand.Name        = "Hand";
	Hand.ParentIndex = 1u;
	Hand.RefPosition = FVec3{ 0.0f, 0.5f, 0.0f };

	Skeleton.Bones = { Root, Spine, Hand };

	FSkeletalSocketAsset HandSocket;
	HandSocket.Name             = "HandSocket";
	HandSocket.BoneName         = "Hand";
	HandSocket.RelativeLocation = FVec3{ 0.5f, 0.0f, 0.0f };

	FSkeletalSocketAsset RootSocket;
	RootSocket.Name     = "RootSocket";
	RootSocket.BoneName = "Root";

	Skeleton.Sockets  = { HandSocket, RootSocket };
	Skeleton.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Skeleton.BoundsMax = FVec3{ 0.0f, 1.5f, 0.0f };
	return Skeleton;
}

/// @brief A two-bone chain whose child sits 1 m up: the T3 fixture (`parent scale 2` must reach it).
[[nodiscard]] inline FSkeletonAsset WBMakeTwoBoneSkeleton(const FVec3& ChildOffset)
{
	FSkeletonAsset Skeleton;

	FSkeletalBoneAsset Root;
	Root.Name        = "Root";
	Root.ParentIndex = KInvalidSkeletalBoneIndex;

	FSkeletalBoneAsset Child;
	Child.Name        = "Child";
	Child.ParentIndex = 0u;
	Child.RefPosition = ChildOffset;

	Skeleton.Bones     = { Root, Child };
	Skeleton.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Skeleton.BoundsMax = FVec3{ 1.0f, 1.0f, 1.0f };
	return Skeleton;
}

[[nodiscard]] inline FAnimKeyAsset WBKey(float Time, const FVec3& Position, const FQuat& Rotation,
	const FVec3& Scale)
{
	FAnimKeyAsset Key;
	Key.Time     = Time;
	Key.Position = Position;
	Key.Rotation = Rotation;
	Key.Scale    = Scale;
	return Key;
}

/// @brief A one-track sequence: a rotation ramp on the spine (T2) or a translation ramp on the root.
[[nodiscard]] inline FAnimSequenceAsset WBMakeSequence(const FAssetGuid& SkeletonGuid, float Length,
	bool bLooping, std::vector<FAnimTrackAsset> Tracks)
{
	FAnimSequenceAsset Sequence;
	Sequence.SkeletonGuid      = SkeletonGuid;
	Sequence.LengthSeconds     = Length;
	Sequence.bLooping          = bLooping;
	Sequence.bExtractRootMotion = false; // no root-motion consumer in B1; keeps the sample pure
	Sequence.RootBoneIndex     = 0u;
	Sequence.Tracks            = std::move(Tracks);
	return Sequence;
}

/// @brief The spine rotates 0 -> 90 deg about +Y over one second, staying at its ref position.
[[nodiscard]] inline FAnimSequenceAsset WBMakeSpineRotationSequence(const FAssetGuid& SkeletonGuid)
{
	FAnimTrackAsset Track;
	Track.BoneIndex = 1u;
	Track.Keys      = {
		WBKey(0.0f, FVec3{ 0.0f, 1.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }),
		WBKey(1.0f, FVec3{ 0.0f, 1.0f, 0.0f },
			FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f),
			FVec3{ 1.0f, 1.0f, 1.0f }) };
	return WBMakeSequence(SkeletonGuid, 1.0f, false, { Track });
}

/// @brief The root walks +1 m on X over one second, looping: the T4 / T5 clock fixture.
[[nodiscard]] inline FAnimSequenceAsset WBMakeRootTranslationSequence(const FAssetGuid& SkeletonGuid)
{
	FAnimTrackAsset Track;
	Track.BoneIndex = 0u;
	Track.Keys      = {
		WBKey(0.0f, FVec3{ 0.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }),
		WBKey(1.0f, FVec3{ 1.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }) };
	return WBMakeSequence(SkeletonGuid, 1.0f, true, { Track });
}

/// @brief A constant-scale sequence: `bTrackChild` also pins the child's own scale.
[[nodiscard]] inline FAnimSequenceAsset WBMakeScaleSequence(const FAssetGuid& SkeletonGuid,
	float ParentScale, bool bTrackChild, float ChildScale)
{
	std::vector<FAnimTrackAsset> Tracks;

	FAnimTrackAsset Parent;
	Parent.BoneIndex = 0u;
	Parent.Keys      = {
		WBKey(0.0f, FVec3{ 0.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ ParentScale, ParentScale, ParentScale }),
		WBKey(1.0f, FVec3{ 0.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ ParentScale, ParentScale, ParentScale }) };
	Tracks.push_back(Parent);

	if (bTrackChild)
	{
		FAnimTrackAsset Child;
		Child.BoneIndex = 1u;
		Child.Keys      = {
			WBKey(0.0f, FVec3{ 1.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
				FVec3{ ChildScale, ChildScale, ChildScale }),
			WBKey(1.0f, FVec3{ 1.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
				FVec3{ ChildScale, ChildScale, ChildScale }) };
		Tracks.push_back(Child);
	}

	return WBMakeSequence(SkeletonGuid, 1.0f, false, std::move(Tracks));
}

/// @brief One triangle fully weighted to the `Hand` bone (global index 2, section-local 0).
[[nodiscard]] inline FSkeletalMeshAsset WBMakeHandMesh(const FAssetGuid& SkeletonGuid)
{
	FSkeletalMeshAsset Mesh;
	Mesh.SkeletonGuid = SkeletonGuid;
	Mesh.MaterialSlotGuids.push_back(WBGuid(0x900u));
	Mesh.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Mesh.BoundsMax = FVec3{ 1.0f, 1.0f, 1.0f };

	Mesh.Vertices.resize(3u);
	for (std::uint32_t Vertex = 0; Vertex < 3u; ++Vertex)
	{
		FSkeletalVertexAsset& Entry = Mesh.Vertices[Vertex];
		Entry.Position = FVec3{ 0.1f * static_cast<float>(Vertex), 0.0f, 0.0f };
		Entry.Normal   = FVec3{ 0.0f, 0.0f, 1.0f };
		Entry.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Entry.UV0      = FVec2{ 0.0f, 0.0f };
		Entry.NumInfluences           = 1u;
		Entry.Influences[0].BoneIndex = 0u; // SECTION-local index into `BoneMap`
		Entry.Influences[0].Weight    = 1.0f;
	}
	Mesh.Indices = { 0u, 1u, 2u };

	FSkeletalSectionAsset Section;
	Section.FirstVertex       = 0u;
	Section.NumVertices       = 3u;
	Section.FirstIndex        = 0u;
	Section.NumTriangles      = 1u;
	Section.MaterialSlot      = 0u;
	Section.MaxBoneInfluences = 1u;
	Section.BoneMap           = { 2u }; // `Hand`
	Mesh.Sections.push_back(Section);
	return Mesh;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// T1 -- the skeleton name table + socket table, and `IAnimationService::TryFindSocket`
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWaveB1SocketTableTests(IAnimationService& Anim)
{
	// ── the registrable desc: three named bones and two sockets ───────────────────────────────
	std::vector<FVec3>         Positions = { FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 1.0f, 0.0f },
		FVec3{ 0.0f, 0.5f, 0.0f } };
	std::vector<FQuat>         Rotations(3u);
	std::vector<FVec3>         Scales(3u, FVec3{ 1.0f, 1.0f, 1.0f });
	std::vector<std::uint32_t> Parents = { KInvalidBoneIndex, 0u, 1u };
	const std::string_view     BoneNames[3] = { "Root", "Spine", "Hand" };

	std::array<FSkeletalSocketDesc, 2> Sockets;
	Sockets[0].Name             = "HandSocket";
	Sockets[0].BoneName         = "Hand";
	Sockets[0].RelativeLocation = FVec3{ 0.5f, 0.0f, 0.0f };
	Sockets[0].RelativeScale    = FVec3{ 1.0f, 1.0f, 1.0f };

	Sockets[1].Name             = "RootSocket";
	Sockets[1].BoneName         = "Root";
	Sockets[1].RelativeLocation = FVec3{ 0.25f, 0.0f, 0.0f };

	FSkeletonDesc Desc;
	Desc.RefPosePositions = Positions;
	Desc.RefPoseRotations = Rotations;
	Desc.RefPoseScales    = Scales;
	Desc.ParentIndices    = Parents;
	Desc.BoneNames        = BoneNames;
	Desc.Sockets          = Sockets;

	Expect(Desc.IsValid(), "T1: a desc with a complete, unique bone-name table and two resolvable "
		"sockets is valid");

	// ── P1 negative cases: every one of them is a REJECTION, never a repaired desc ────────────
	{
		const std::string_view PartialNames[2] = { "Root", "Spine" };
		FSkeletonDesc Partial = Desc;
		Partial.BoneNames     = PartialNames;
		Expect(!Partial.IsValid(), "T1: a PARTIAL bone-name table is rejected (a name table that "
			"answers differently per query is the bug it exists to prevent)");
	}
	{
		const std::string_view DuplicateNames[3] = { "Root", "Root", "Hand" };
		FSkeletonDesc Duplicate = Desc;
		Duplicate.BoneNames     = DuplicateNames;
		Expect(!Duplicate.IsValid(), "T1: two bones with the same name are rejected");
	}
	{
		const std::string_view EmptyNames[3] = { "Root", "", "Hand" };
		FSkeletonDesc Empty = Desc;
		Empty.BoneNames     = EmptyNames;
		Expect(!Empty.IsValid(), "T1: an empty bone name inside a non-empty table is rejected");
	}
	{
		std::array<FSkeletalSocketDesc, 1> BadSocket;
		BadSocket[0].Name     = "Gun";
		BadSocket[0].BoneName = "NoSuchBone";
		FSkeletonDesc Bad = Desc;
		Bad.Sockets       = BadSocket;
		Expect(!Bad.IsValid(), "T1: a socket whose BoneName does not exist is rejected");
	}
	{
		std::array<FSkeletalSocketDesc, 2> DuplicateSockets;
		DuplicateSockets[0].Name     = "Gun";
		DuplicateSockets[0].BoneName = "Hand";
		DuplicateSockets[1].Name     = "Gun";
		DuplicateSockets[1].BoneName = "Root";
		FSkeletonDesc Bad = Desc;
		Bad.Sockets       = DuplicateSockets;
		Expect(!Bad.IsValid(), "T1: two sockets with the same name are rejected");
	}
	{
		std::array<FSkeletalSocketDesc, 1> AnonymousSocket;
		AnonymousSocket[0].BoneName = "Hand";
		FSkeletonDesc Bad = Desc;
		Bad.Sockets       = AnonymousSocket;
		Expect(!Bad.IsValid(), "T1: a socket with an empty name is rejected");
	}

	// ── a rejected table is refused by the SERVICE as a whole (no partial registration) ───────
	{
		std::array<FSkeletalSocketDesc, 1> BadSocket;
		BadSocket[0].Name     = "Gun";
		BadSocket[0].BoneName = "NoSuchBone";
		FSkeletonDesc Bad = Desc;
		Bad.Sockets       = BadSocket;
		Expect(!Anim.RegisterSkeleton(9003u, Bad).IsValid(),
			"T1: RegisterSkeleton refuses a desc whose socket table cannot resolve (the WHOLE table "
			"is rejected)");
	}

	// ── registration + lookup ─────────────────────────────────────────────────────────────────
	const FSkeletonHandle Skeleton = Anim.RegisterSkeleton(9001u, Desc);
	Expect(Skeleton.IsValid() && Anim.GetBoneCount(Skeleton) == 3u,
		"T1: the named skeleton registered with its three bones");

	FSkeletalSocketTransform Found{};
	Expect(Anim.TryFindSocket(Skeleton, "HandSocket", Found),
		"T1: TryFindSocket finds the hand socket");
	Expect(Found.BoneIndex == 2u,
		"T1: the socket resolved to the HAND bone index (2), not to the root");
	Expect(WBNear(Found.RelativeLocation, FVec3{ 0.5f, 0.0f, 0.0f }, 1.0e-6f)
			&& WBNearQuat(Found.RelativeRotation, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }, 1.0e-6f)
			&& WBNear(Found.RelativeScale, FVec3{ 1.0f, 1.0f, 1.0f }, 1.0e-6f)
			&& Found.bForceAlwaysAnimated,
		"T1: the socket's local TRS and its bForceAlwaysAnimated flag came back intact");

	// The "no fallback" contract: an unknown name answers FALSE and every output field is left
	// exactly as the caller left it -- never the component transform, never a same-named bone.
	FSkeletalSocketTransform Miss;
	Miss.BoneIndex        = 0xDEADu;
	Miss.RelativeLocation = FVec3{ 9.0f, 9.0f, 9.0f };
	Miss.RelativeScale    = FVec3{ 7.0f, 7.0f, 7.0f };
	Expect(!Anim.TryFindSocket(Skeleton, "NoSuchSocket", Miss),
		"T1: an unknown socket name answers false");
	Expect(Miss.BoneIndex == 0xDEADu && WBNear(Miss.RelativeLocation, FVec3{ 9.0f, 9.0f, 9.0f }, 0.0f),
		"T1: the failed query did NOT touch the caller's output (no component-transform fallback)");
	Expect(!Anim.TryFindSocket(Skeleton, "", Miss),
		"T1: an EMPTY socket name answers false instead of resolving to something");
	Expect(!Anim.TryFindSocket(Skeleton, "Hand", Miss),
		"T1: a BONE name is not a socket (UE's same-named-bone fallback is deliberately absent)");
	Expect(!Anim.TryFindSocket(FSkeletonHandle{}, "HandSocket", Miss),
		"T1: an invalid skeleton handle answers false");

	// ── an unnamed skeleton: the ONLY legal socket description is "the root bone" ─────────────
	{
		std::array<FSkeletalSocketDesc, 1> RootOnly;
		RootOnly[0].Name             = "RootOnly";
		RootOnly[0].RelativeLocation = FVec3{ 0.25f, 0.0f, 0.0f };

		FSkeletonDesc Unnamed = Desc;
		Unnamed.BoneNames     = {};
		Unnamed.Sockets       = RootOnly;
		Expect(Unnamed.IsValid(),
			"T1: an unnamed skeleton with an EMPTY socket BoneName is valid (it means the root bone)");

		const FSkeletonHandle UnnamedHandle = Anim.RegisterSkeleton(9002u, Unnamed);
		FSkeletalSocketTransform Resolved{};
		Expect(UnnamedHandle.IsValid() && Anim.TryFindSocket(UnnamedHandle, "RootOnly", Resolved)
				&& Resolved.BoneIndex == 0u,
			"T1: the unnamed skeleton's socket resolved to the root bone (index 0)");

		std::array<FSkeletalSocketDesc, 1> NamedOnUnnamed;
		NamedOnUnnamed[0].Name     = "Hand";
		NamedOnUnnamed[0].BoneName = "Hand";
		FSkeletonDesc Bad = Desc;
		Bad.BoneNames     = {};
		Bad.Sockets       = NamedOnUnnamed;
		Expect(!Bad.IsValid(),
			"T1: an unnamed skeleton may NOT hang a socket on a bone name (nothing could resolve it)");

		(void)Anim.UnregisterSkeleton(9002u);
	}

	(void)Anim.UnregisterSkeleton(9001u);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The whole Wave B1 suite
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWaveB1SkeletalRuntimeTests()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 2> Batch = { "Animation", "SkeletalRuntime" };
	Expect(Maho::GetSkeletalRuntime() == nullptr && Maho::GetAnimationService() == nullptr,
		"WaveB1: neither service exists before the plugins are installed");
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SkeletalRuntime")
			&& Modules.IsInstalled("Animation"),
		"WaveB1: InstallBatch loaded Animation.dll and SkeletalRuntime.dll (SkeletalRuntime declares "
		"Animation as a runtime dependency)");

	IAnimationService* const Anim    = Maho::GetAnimationService();
	ISkeletalRuntime* const  Runtime = Maho::GetSkeletalRuntime();
	Expect(Anim != nullptr && Runtime != nullptr && Runtime->IsStarted(),
		"WaveB1: both anonymous services resolve with no GPU and no renderer installed");
	if (Anim == nullptr || Runtime == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	const FSkeletalRuntimeStats EmptyStats = Runtime->GetStats();
	Expect(EmptyStats.Skeletons == 0u && EmptyStats.Meshes == 0u && EmptyStats.Sequences == 0u
			&& EmptyStats.Instances == 0u && EmptyStats.Ticks == 0u
			&& EmptyStats.SocketQueries == 0u,
		"WaveB1: a freshly installed runtime reports zero of everything");

	// ── T1: the name / socket tables and TryFindSocket ───────────────────────────────────────
	RunWaveB1SocketTableTests(*Anim);
	std::printf("[WaveB1] T1 socket table + TryFindSocket done\n");

	// ── the fixtures the rest of the suite registers ─────────────────────────────────────────
	const FAssetGuid HandGuid       = WBGuid(0x101u);
	const FAssetGuid HandCodecGuid  = WBGuid(0x102u);
	const FAssetGuid ScaleGuid      = WBGuid(0x103u);
	const FAssetGuid CombinedGuid   = WBGuid(0x104u);
	const FAssetGuid MeshGuid       = WBGuid(0x105u);

	const FAssetGuid RotSequenceGuid      = WBGuid(0x201u);
	const FAssetGuid RotSequenceCodecGuid = WBGuid(0x202u);
	const FAssetGuid LoopSequenceGuid     = WBGuid(0x203u);
	const FAssetGuid ScaleSequenceGuid    = WBGuid(0x204u);
	const FAssetGuid CombinedSequenceGuid = WBGuid(0x205u);

	const FSkeletonAsset HandSkeleton      = WBMakeHandSkeleton();
	const FSkeletonAsset ScaleSkeleton     = WBMakeTwoBoneSkeleton(FVec3{ 0.0f, 1.0f, 0.0f });
	const FSkeletonAsset CombinedSkeleton  = WBMakeTwoBoneSkeleton(FVec3{ 1.0f, 0.0f, 0.0f });

	Expect(HandSkeleton.IsValid() && ScaleSkeleton.IsValid() && CombinedSkeleton.IsValid(),
		"WaveB1: the three asset fixtures are valid skeletons");
	Expect(Runtime->RegisterSkeleton(HandGuid, HandSkeleton),
		"WaveB1: the runtime accepted the hand skeleton asset");
	Expect(Runtime->RegisterSkeleton(ScaleGuid, ScaleSkeleton)
			&& Runtime->RegisterSkeleton(CombinedGuid, CombinedSkeleton),
		"WaveB1: the runtime accepted both scale fixtures");
	Expect(Runtime->HasSkeleton(HandGuid) && !Runtime->HasSkeleton(WBGuid(0x999u)),
		"WaveB1: HasSkeleton answers for a registered guid and refuses an unknown one");

	const FAnimSequenceAsset RotSequence  = WBMakeSpineRotationSequence(HandGuid);
	const FAnimSequenceAsset LoopSequence = WBMakeRootTranslationSequence(HandGuid);
	Expect(Runtime->RegisterSequence(RotSequenceGuid, RotSequence)
			&& Runtime->RegisterSequence(LoopSequenceGuid, LoopSequence),
		"WaveB1: the rotation and translation clips registered against the hand skeleton");
	Expect(Runtime->RegisterSequence(ScaleSequenceGuid,
			   WBMakeScaleSequence(ScaleGuid, 2.0f, false, 1.0f))
			&& Runtime->RegisterSequence(CombinedSequenceGuid,
				WBMakeScaleSequence(CombinedGuid, 2.0f, true, 3.0f)),
		"WaveB1: the two scale clips registered");
	Expect(!Runtime->RegisterSequence(WBGuid(0x2FFu), WBMakeSpineRotationSequence(WBGuid(0x998u))),
		"WaveB1: a clip whose skeleton is not registered is refused");

	// ── T2: socket mathematics in all three spaces ───────────────────────────────────────────
	{
		// (a) ref pose: a zero-offset socket on the root bone, so `World == ComponentToWorld`.
		const FSkeletalInstanceHandle RefInstance = Runtime->CreateInstance(1u, HandGuid, FAssetGuid{});
		Expect(RefInstance.IsValid(),
			"T2: an instance was created from the skeleton alone (no mesh required)");

		const FMat4 ComponentToWorld = FMat4::MakeTRS(FVec3{ 3.0f, 4.0f, 5.0f },
			FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, 0.5f), FVec3{ 1.0f, 1.0f, 1.0f });
		Expect(Runtime->SetComponentToWorld(RefInstance, ComponentToWorld),
			"T2: ComponentToWorld was accepted");

		FMat4 Out{};
		bool  bStale = false;
		Expect(Runtime->TryGetSocketTransform(RefInstance, "RootSocket",
				   ESkeletalSpaceType::World, Out, bStale),
			"T2: the root socket resolves");
		Expect(WBNearMatrix(Out, ComponentToWorld, 1.0e-5f),
			"T2: HARD: at the unit ref pose `World == SocketLocal * CST * ComponentToWorld` IS "
			"ComponentToWorld (the root socket is the identity)");
		Expect(Runtime->TryGetSocketTransform(RefInstance, "RootSocket",
				   ESkeletalSpaceType::Component, Out, bStale)
				&& WBNearMatrix(Out, FMat4::Identity(), 1.0e-5f),
			"T2: the COMPONENT space of the same socket is the identity (ComponentToWorld is not "
			"applied there)");
		Expect(Runtime->TryGetSocketTransform(RefInstance, "RootSocket",
				   ESkeletalSpaceType::ParentBone, Out, bStale)
				&& WBNearMatrix(Out, FMat4::Identity(), 1.0e-5f),
			"T2: PARENT-BONE space returns the socket local transform alone");
		Expect(!Runtime->TryGetSocketTransform(RefInstance, "NoSuchSocket",
				   ESkeletalSpaceType::World, Out, bStale),
			"T2: an unknown socket on a live instance answers false (no silent fallback)");

		// (b) the parent (spine) rotated 90 deg about +Y, socket 0.5 m along the hand bone's X.
		//   CST[Spine] = T(0,1,0) * Ry(90)
		//   CST[Hand]  = CST[Spine] * T(0,0.5,0)              -> translation (0, 1.5, 0)
		//   Component  = CST[Hand] * T(0.5,0,0)               -> (0,1.5,0) + Ry(90)*(0.5,0,0)
		//                                                      -> (0, 1.5, -0.5)
		//   World      = ComponentToWorld * Component          -> (2,0,0) + (0,1.5,-0.5)
		//                                                      -> (2, 1.5, -0.5)
		// (Column-vector order: the socket offset is bone-local, so the bone multiplies it from the
		// left; `ComponentToWorld` multiplies the component-space point from the left as well. UE
		// writes the same product right-to-left because `FTransform` is row-vector.)
		const FSkeletalInstanceHandle RotInstance = Runtime->CreateInstance(2u, HandGuid,
			FAssetGuid{});
		Expect(RotInstance.IsValid() && Runtime->SetSequence(RotInstance, RotSequenceGuid, false, 0.0f),
			"T2: the rotation clip was bound to the instance");
		Expect(Runtime->TickInstance(RotInstance, 1.0f),
			"T2: the instance evaluated the clip's last frame");
		Expect(Runtime->SetComponentToWorld(RotInstance, FMat4::Translation(FVec3{ 2.0f, 0.0f, 0.0f })),
			"T2: a translation-only ComponentToWorld was accepted");

		FMat4 Component{};
		Expect(Runtime->TryGetSocketTransform(RotInstance, "HandSocket",
				   ESkeletalSpaceType::Component, Component, bStale),
			"T2: the hand socket resolves in component space");
		Expect(WBNear(WBTranslation(Component), FVec3{ 0.0f, 1.5f, -0.5f }, 1.0e-5f),
			"T2: HARD: the hand socket sits at (0, 1.5, -0.5) -- the 90 deg parent rotation really "
			"rotated the 0.5 m socket offset onto -Z (hand-computed Ry(90) * (0.5,0,0))");
		const FVec3 ComponentBasis = WBTransformVector(Component, FVec3{ 1.0f, 0.0f, 0.0f });
		Expect(WBNear(ComponentBasis, FVec3{ 0.0f, 0.0f, -1.0f }, 1.0e-5f),
			"T2: HARD: the socket's rotation is the parent's 90 deg about +Y (X maps onto -Z)");

		FMat4 World{};
		Expect(Runtime->TryGetSocketTransform(RotInstance, "HandSocket", ESkeletalSpaceType::World,
				   World, bStale),
			"T2: the hand socket resolves in world space");
		Expect(WBNear(WBTranslation(World), FVec3{ 2.0f, 1.5f, -0.5f }, 1.0e-5f),
			"T2: HARD: World = Component * ComponentToWorld, i.e. the component translation is added "
			"in world space");

		FMat4 ParentBone{};
		Expect(Runtime->TryGetSocketTransform(RotInstance, "HandSocket",
				   ESkeletalSpaceType::ParentBone, ParentBone, bStale)
				&& WBNear(WBTranslation(ParentBone), FVec3{ 0.5f, 0.0f, 0.0f }, 1.0e-5f),
			"T2: PARENT-BONE space is the socket's own local offset, unaffected by the pose");
	}
	std::printf("[WaveB1] T2 socket math done\n");

	// ── T3: the parent's scale MUST reach its children (the §5-4 gap this wave closes) ───────
	{
		const FSkeletalInstanceHandle ScaleInstance = Runtime->CreateInstance(3u, ScaleGuid,
			FAssetGuid{});
		Expect(ScaleInstance.IsValid()
				&& Runtime->SetSequence(ScaleInstance, ScaleSequenceGuid, false, 0.0f)
				&& Runtime->TickInstance(ScaleInstance, 0.5f),
			"T3: the 2-bone scale fixture evaluated");

		FSkeletalInstanceView View{};
		Expect(Runtime->GetInstanceView(ScaleInstance, View) && View.bPoseValid
				&& View.ComponentSpace.size() == 2u && View.SkinningMatrices.size() == 2u,
			"T3: the view exposes two bones of a valid pose");

		// Parent scale 2, child local translation 1 m: CST[child] = S(2) * T(0,1,0) -> (0, 2, 0).
		// The pre-B1 implementation rebuilt the child from "world position + world rotation + the
		// child's own scale" and produced (0, 1, 0) -- a silent 2x scale loss.
		const FVec3 ChildCst = WBTranslation(View.ComponentSpace[1]);
		Expect(WBNear(ChildCst, FVec3{ 0.0f, 2.0f, 0.0f }, 1.0e-6f),
			"T3: HARD: parent scale 2 + child translation 1 m == 2 m in the CHILD's CST "
			"(UE SkeletalMesh.cpp:2855-2861 full-TRS composition)");
		Expect(ChildCst.Y > 1.5f,
			"T3: HARD: the value is the PROPAGATED one, not the old 1 m");
		Expect(WBNear(WBTranslation(View.SkinningMatrices[1]), FVec3{ 0.0f, 2.0f, 0.0f }, 1.0e-6f),
			"T3: the PALETTE carries the same propagation (this fixture ships no inverse bind, so "
			"palette == CST by contract)");

		// Parent scale 2 AND child scale 3 -> the composed basis is 6 on every axis.
		const FSkeletalInstanceHandle CombinedInstance = Runtime->CreateInstance(4u, CombinedGuid,
			FAssetGuid{});
		Expect(CombinedInstance.IsValid()
				&& Runtime->SetSequence(CombinedInstance, CombinedSequenceGuid, false, 0.0f)
				&& Runtime->TickInstance(CombinedInstance, 0.5f),
			"T3: the combined-scale fixture evaluated");

		FSkeletalInstanceView CombinedView{};
		Expect(Runtime->GetInstanceView(CombinedInstance, CombinedView) && CombinedView.bPoseValid,
			"T3: the combined view is valid");
		const FMat4& CombinedChild = CombinedView.ComponentSpace[1];
		Expect(WBNear(WBTranslation(CombinedChild), FVec3{ 2.0f, 0.0f, 0.0f }, 1.0e-6f),
			"T3: the child's translation is scaled by the parent (1 m -> 2 m)");
		// The X basis of the composed matrix is `S(2) * R * S(3) * e_x` -- a DIRECTION, so the
		// translation must NOT be subtracted here (`WBTransformVector` applies the 3x3 part only).
		const FVec3 CombinedBasis = WBTransformVector(CombinedChild, FVec3{ 1.0f, 0.0f, 0.0f });
		Expect(WBNear(CombinedBasis, FVec3{ 6.0f, 0.0f, 0.0f }, 1.0e-5f),
			"T3: HARD: parent scale 2 * child scale 3 == 6 on the transformed X axis");
	}
	std::printf("[WaveB1] T3 scale propagation done\n");

	// ── T4: evaluation determinism ───────────────────────────────────────────────────────────
	{
		const FSkeletalInstanceHandle First = Runtime->CreateInstance(5u, HandGuid, FAssetGuid{});
		Expect(First.IsValid() && Runtime->SetSequence(First, LoopSequenceGuid, true, 0.0f),
			"T4: the looping fixture instance was bound");
		Expect(Runtime->TickInstance(First, 0.25f), "T4: the first tick advanced the instance");

		FSkeletalInstanceView ViewA{};
		Expect(Runtime->GetInstanceView(First, ViewA) && ViewA.bPoseValid,
			"T4: the first tick produced a valid pose");
		const std::vector<FMat4> CstA  = WBCopy(ViewA.ComponentSpace);
		const std::vector<FMat4> SkinA = WBCopy(ViewA.SkinningMatrices);
		const std::uint64_t      FrameA = ViewA.FrameNumber;
		const std::uint32_t      RevisionA = ViewA.BoneMatrixRevision;

		Expect(Runtime->TickInstance(First, 0.0f), "T4: a dt = 0 tick still evaluates");
		FSkeletalInstanceView ViewB{};
		Expect(Runtime->GetInstanceView(First, ViewB) && ViewB.bPoseValid,
			"T4: the dt = 0 tick produced a valid pose");
		Expect(WBBytesEqual(CstA, ViewB.ComponentSpace),
			"T4: HARD: a dt = 0 tick leaves the readable CST BYTE-identical");
		Expect(WBBytesEqual(SkinA, ViewB.SkinningMatrices),
			"T4: HARD: a dt = 0 tick leaves the readable palette BYTE-identical");
		Expect(ViewB.FrameNumber == FrameA + 1u && ViewB.BoneMatrixRevision == RevisionA + 1u,
			"T4: the frame counter and the bone-matrix revision still advanced by exactly one");

		// A second instance driven by the same clip and the same dt must produce the same bytes:
		// nothing in the evaluation may depend on an address, a hash order or an allocation.
		const FSkeletalInstanceHandle Second = Runtime->CreateInstance(6u, HandGuid, FAssetGuid{});
		Expect(Second.IsValid() && Runtime->SetSequence(Second, LoopSequenceGuid, true, 0.0f)
				&& Runtime->TickInstance(Second, 0.25f) && Runtime->TickInstance(Second, 0.0f),
			"T4: the second instance ran the identical tick sequence");
		FSkeletalInstanceView ViewC{};
		Expect(Runtime->GetInstanceView(Second, ViewC)
				&& WBBytesEqual(CstA, ViewC.ComponentSpace)
				&& WBBytesEqual(SkinA, ViewC.SkinningMatrices),
			"T4: HARD: two instances fed the same clip and dt produce BYTE-identical readable poses");

		// The BATCH entry point walks every live instance in CREATION order and reports a failure
		// honestly: a fixture created earlier has no clip bound, so the aggregate answer is false while
		// the two sequence-bearing instances still advance by exactly one frame.
		const std::uint64_t FrameOfFirst  = ViewB.FrameNumber;
		const std::uint64_t FrameOfSecond = ViewC.FrameNumber;
		Expect(!Runtime->Tick(0.01f),
			"T4: Tick reports FALSE when a live instance cannot advance (it does not claim success "
			"for a partial batch)");
		FSkeletalInstanceView AfterBatchA{};
		FSkeletalInstanceView AfterBatchB{};
		Expect(Runtime->GetInstanceView(First, AfterBatchA) && Runtime->GetInstanceView(Second, AfterBatchB)
				&& AfterBatchA.FrameNumber == FrameOfFirst + 1u
				&& AfterBatchB.FrameNumber == FrameOfSecond + 1u,
			"T4: HARD: Tick still advanced BOTH sequence-bearing instances by exactly one frame");
	}
	std::printf("[WaveB1] T4 determinism done\n");

	// ── T5: the half-open window and the wrap ────────────────────────────────────────────────
	{
		// The clip walks the root +1 m on X over 1 s, so the pose is a pure function of time:
		// `t == 0.1` is `x == 0.1`. That makes the folded window checkable by hand.
		const FSkeletalInstanceHandle Folded = Runtime->CreateInstance(7u, HandGuid, FAssetGuid{});
		Expect(Folded.IsValid() && Runtime->SetSequence(Folded, LoopSequenceGuid, true, 0.9f),
			"T5: the folded instance starts at 0.9 s");
		Expect(Runtime->TickInstance(Folded, 0.2f),
			"T5: the instance ticked across the loop seam in ONE call");
		FSkeletalInstanceView FoldedView{};
		Expect(Runtime->GetInstanceView(Folded, FoldedView) && FoldedView.bPoseValid,
			"T5: the folded tick produced a valid pose");
		Expect(WBNear(WBTranslation(FoldedView.ComponentSpace[0]).X, 0.1f, 1.0e-5f),
			"T5: HARD: `[0.9, 1.1)` folds by Length and samples t = 0.1 (x == 0.1), not t = 1.1 and "
			"not the clamped 1.0");
		const std::vector<FMat4> FoldedCst  = WBCopy(FoldedView.ComponentSpace);
		const std::vector<FMat4> FoldedSkin = WBCopy(FoldedView.SkinningMatrices);

		// The same window split into `[0.9, 1.0)` + `[0.0, 0.1)`: the first sub-tick lands exactly on
		// `Time == Length`, which the half-open rule maps onto time 0.
		const FSkeletalInstanceHandle Split = Runtime->CreateInstance(8u, HandGuid, FAssetGuid{});
		Expect(Split.IsValid() && Runtime->SetSequence(Split, LoopSequenceGuid, true, 0.9f),
			"T5: the split instance starts at 0.9 s too");
		Expect(Runtime->TickInstance(Split, 0.1f), "T5: the first sub-window ticked");
		FSkeletalInstanceView AtSeamView{};
		Expect(Runtime->GetInstanceView(Split, AtSeamView)
				&& WBNear(WBTranslation(AtSeamView.ComponentSpace[0]).X, 0.0f, 1.0e-5f),
			"T5: HARD: `Time == LengthSeconds` IS time 0 (the wrap, not a clamp)");
		Expect(Runtime->TickInstance(Split, 0.1f), "T5: the second sub-window ticked");
		FSkeletalInstanceView SplitView{};
		Expect(Runtime->GetInstanceView(Split, SplitView),
			"T5: the split instance's readable pose is available");
		// 1e-5, not a byte compare: `0.9 + 0.2` folds to a slightly different float than `0.0 + 0.1`
		// (one ulp), so the sampled time is the same value to 1e-7 but not the same bit pattern. The
		// plan grades this equivalence at 1e-5 (§8.4 T5) precisely because of that.
		Expect(WBNearMatrices(FoldedCst, SplitView.ComponentSpace, 1.0e-5f),
			"T5: HARD: `[0.9, 1.1)` == `[0.9, 1.0) + [0.0, 0.1)` -- the CST agrees to 1e-5");
		Expect(WBNearMatrices(FoldedSkin, SplitView.SkinningMatrices, 1.0e-5f),
			"T5: HARD: the palette agrees to 1e-5 across the two window decompositions");
	}
	std::printf("[WaveB1] T5 half-open window done\n");

	// ── T6: the stale gate ───────────────────────────────────────────────────────────────────
	{
		const FSkeletalInstanceHandle Stale = Runtime->CreateInstance(9u, HandGuid, FAssetGuid{});
		Expect(Stale.IsValid(), "T6: the stale-gate instance was created");

		FSkeletalInstanceView UnTicked{};
		Expect(Runtime->GetInstanceView(Stale, UnTicked) && !UnTicked.bPoseValid,
			"T6: a fresh instance reports bPoseValid == false");

		FMat4 Out{};
		bool  bStale = false;
		Expect(Runtime->TryGetSocketTransform(Stale, "HandSocket", ESkeletalSpaceType::World, Out,
				   bStale)
				&& bStale,
			"T6: HARD: before the first tick the socket query answers bOutStale == true (the matrix "
			"is the ref pose, NOT this frame's value)");

		Expect(!Runtime->TickInstance(Stale, 0.016f),
			"T6: a tick with no sequence FAILS instead of silently sampling the ref pose");
		Expect(Runtime->TryGetSocketTransform(Stale, "HandSocket", ESkeletalSpaceType::Component, Out,
				   bStale)
				&& bStale,
			"T6: the failed tick left the gate closed (bOutStale == true)");

		Expect(Runtime->SetSequence(Stale, RotSequenceGuid, false, 0.0f)
				&& Runtime->TickInstance(Stale, 0.25f),
			"T6: the instance evaluated a real clip");
		Expect(Runtime->TryGetSocketTransform(Stale, "HandSocket", ESkeletalSpaceType::Component, Out,
				   bStale)
				&& !bStale,
			"T6: HARD: after a successful tick the same query reports bOutStale == false");

		Expect(!Runtime->TickInstance(Stale, std::numeric_limits<float>::quiet_NaN()),
			"T6: a non-finite dt is a FAILED tick");
		Expect(Runtime->TryGetSocketTransform(Stale, "HandSocket", ESkeletalSpaceType::Component, Out,
				   bStale)
				&& bStale,
			"T6: HARD: a failed tick re-opens the gate -- bPoseValid is latched false and the swap "
			"never happened");
	}
	std::printf("[WaveB1] T6 stale semantics done\n");

	// ── T7: the asset bridge (codec -> decode -> register) ───────────────────────────────────
	{
		// (a) the skeleton round trip through the real `.masset` codec.
		std::vector<std::byte> SkeletonBytes;
		Expect(TAssetCodec<FSkeletonAsset>::EncodePayload(HandSkeleton, SkeletonBytes),
			"T7: the skeleton asset encoded to a `.mskel` payload");
		FSkeletonAsset DecodedSkeleton;
		Expect(TAssetCodec<FSkeletonAsset>::Decode(SkeletonBytes, DecodedSkeleton),
			"T7: the payload decoded back into a skeleton asset");
		Expect(DecodedSkeleton.IsValid() && DecodedSkeleton.Bones.size() == 3u
				&& DecodedSkeleton.Sockets.size() == 2u
				&& DecodedSkeleton.FindBoneIndex("Hand") == 2u,
			"T7: the decoded skeleton is valid and keeps its bones, names and sockets");
		Expect(Runtime->RegisterSkeleton(HandCodecGuid, DecodedSkeleton),
			"T7: the runtime accepted the DECODED skeleton asset");

		// The same clip, rebuilt against the decoded skeleton's guid.
		Expect(Runtime->RegisterSequence(RotSequenceCodecGuid,
				   WBMakeSpineRotationSequence(HandCodecGuid)),
			"T7: a clip bound to the decoded skeleton registered");

		const FSkeletalInstanceHandle Original = Runtime->CreateInstance(10u, HandGuid, FAssetGuid{});
		const FSkeletalInstanceHandle RoundTrip = Runtime->CreateInstance(11u, HandCodecGuid,
			FAssetGuid{});
		Expect(Original.IsValid() && RoundTrip.IsValid()
				&& Runtime->SetSequence(Original, RotSequenceGuid, false, 0.0f)
				&& Runtime->SetSequence(RoundTrip, RotSequenceCodecGuid, false, 0.0f)
				&& Runtime->TickInstance(Original, 0.4f)
				&& Runtime->TickInstance(RoundTrip, 0.4f),
			"T7: both skeletons evaluated the same clip at the same time");

		bool bSocketsMatch = true;
		for (const std::string_view SocketName : { std::string_view{ "HandSocket" },
				 std::string_view{ "RootSocket" } })
		{
			for (const ESkeletalSpaceType Space : { ESkeletalSpaceType::World,
					 ESkeletalSpaceType::Component, ESkeletalSpaceType::ParentBone })
			{
				FMat4 Direct{};
				FMat4 Decoded{};
				bool  bDirectStale = true;
				bool  bDecodedStale = true;
				bSocketsMatch = bSocketsMatch
					&& Runtime->TryGetSocketTransform(Original, SocketName, Space, Direct,
						bDirectStale)
					&& Runtime->TryGetSocketTransform(RoundTrip, SocketName, Space, Decoded,
						bDecodedStale)
					&& WBNearMatrix(Direct, Decoded, 1.0e-6f)
					&& bDirectStale == bDecodedStale;
			}
		}
		Expect(bSocketsMatch,
			"T7: HARD: the codec round trip is field-for-field identical -- every socket, in every "
			"space, resolves to the same transform as the directly registered asset");
		// Not vacuous: the fixture's hand socket really has moved away from the origin at t = 0.4.
		FMat4 Probe{};
		bool  bProbeStale = true;
		Expect(Runtime->TryGetSocketTransform(RoundTrip, "HandSocket",
				   ESkeletalSpaceType::Component, Probe, bProbeStale)
				&& WBTranslation(Probe).Length() > 1.0f,
			"T7: the compared transform is a real posed value (not an identity matrix)");

		// (b) the mesh: only a decoded asset that is valid AGAINST the skeleton may register.
		const FSkeletalMeshAsset HandMesh = WBMakeHandMesh(HandGuid);
		std::vector<std::byte> MeshBytes;
		Expect(TAssetCodec<FSkeletalMeshAsset>::EncodePayload(HandMesh, MeshBytes),
			"T7: the mesh asset encoded to a `.mskm` payload");
		FSkeletalMeshAsset DecodedMesh;
		Expect(TAssetCodec<FSkeletalMeshAsset>::Decode(MeshBytes, DecodedMesh),
			"T7: the mesh payload decoded");
		Expect(DecodedMesh.IsValid(DecodedSkeleton),
			"T7: the decoded mesh is valid AGAINST the decoded skeleton (every BoneMap entry exists)");
		Expect(Runtime->RegisterMesh(MeshGuid, DecodedMesh) && Runtime->HasMesh(MeshGuid),
			"T7: the decoded mesh registered");
		Expect(!Runtime->HasMesh(WBGuid(0x999u)),
			"T7: HasMesh refuses an unknown guid");

		FSkeletalMeshAsset NoSkeleton = DecodedMesh;
		NoSkeleton.SkeletonGuid       = FAssetGuid{};
		Expect(!Runtime->RegisterMesh(WBGuid(0x106u), NoSkeleton),
			"T7: a mesh with no skeleton identity is refused");

		FSkeletalMeshAsset Orphan = DecodedMesh;
		Orphan.SkeletonGuid       = WBGuid(0x998u);
		Expect(!Runtime->RegisterMesh(WBGuid(0x107u), Orphan),
			"T7: a mesh whose skeleton is not registered is refused");

		const FSkeletalInstanceHandle WithMesh = Runtime->CreateInstance(12u, HandGuid, MeshGuid);
		Expect(WithMesh.IsValid(),
			"T7: an instance with the registered (skeleton, mesh) pair was created");
		Expect(!Runtime->CreateInstance(13u, HandGuid, WBGuid(0x999u)).IsValid(),
			"T7: CreateInstance refuses a mesh guid that is not registered");
	}
	std::printf("[WaveB1] T7 asset bridge done\n");

	// ── T8: lifecycle, generations and the Shutdown / Startup round trip ────────────────────
	{
		const FSkeletalInstanceHandle Doomed = Runtime->CreateInstance(14u, HandGuid, FAssetGuid{});
		Expect(Doomed.IsValid(), "T8: the doomed instance was created");
		Runtime->DestroyInstance(Doomed);

		FSkeletalInstanceView DeadView{};
		Expect(!Runtime->GetInstanceView(Doomed, DeadView),
			"T8: HARD: the destroyed handle is rejected by GetInstanceView");
		Expect(!Runtime->TickInstance(Doomed, 0.016f),
			"T8: the destroyed handle is rejected by TickInstance");
		FMat4 DeadMatrix{};
		bool  bDeadStale = false;
		Expect(!Runtime->TryGetSocketTransform(Doomed, "HandSocket", ESkeletalSpaceType::World,
				   DeadMatrix, bDeadStale)
				&& bDeadStale,
			"T8: the destroyed handle is rejected by the socket query (and reports stale)");
		Runtime->DestroyInstance(Doomed);
		Expect(!Runtime->GetInstanceView(Doomed, DeadView),
			"T8: destroying twice is a harmless no-op, not a resurrection");

		const FSkeletalInstanceHandle Recycled = Runtime->CreateInstance(15u, HandGuid, FAssetGuid{});
		Expect(Recycled.IsValid()
				&& (Recycled.Index != Doomed.Index || Recycled.Generation != Doomed.Generation),
			"T8: HARD: a recycled slot carries a NEW generation, so the old handle can never "
			"address it");

		const FSkeletalRuntimeStats BeforeShutdown = Runtime->GetStats();
		Expect(BeforeShutdown.Ticks > 0u && BeforeShutdown.SocketQueries > 0u
				&& BeforeShutdown.Instances > 0u,
			"T8: the counters really moved (the stats are live, not a constant)");

		Runtime->Shutdown();
		Expect(!Runtime->IsStarted(), "T8: Shutdown reports the runtime as stopped");
		const FSkeletalRuntimeStats Cleared = Runtime->GetStats();
		Expect(Cleared.Skeletons == 0u && Cleared.Meshes == 0u && Cleared.Sequences == 0u
				&& Cleared.Instances == 0u && Cleared.Ticks == 0u && Cleared.SocketQueries == 0u,
			"T8: HARD: Shutdown released every table and zeroed every counter");
		Expect(!Runtime->HasSkeleton(HandGuid) && !Runtime->GetInstanceView(Recycled, DeadView),
			"T8: the released tables really are empty (no skeleton, no instance survives)");
		const Maho::FAnimationStats AnimationAfterShutdown = Anim->GetStats();
		Expect(AnimationAfterShutdown.NumSkeletons == 0u && AnimationAfterShutdown.NumSequences == 0u,
			"T8: HARD: every skeleton / sequence this runtime registered into IAnimationService was "
			"withdrawn (0 leaks across the bridge)");
		Expect(!Runtime->RegisterSkeleton(HandGuid, HandSkeleton),
			"T8: a stopped runtime refuses registrations");

		Expect(Runtime->Startup() && Runtime->IsStarted(),
			"T8: Startup brought the runtime back");
		Expect(Runtime->GetStats().Skeletons == 0u && Runtime->GetStats().Ticks == 0u,
			"T8: the restarted runtime starts from a clean table");
		Expect(Runtime->RegisterSkeleton(HandGuid, HandSkeleton) && Runtime->HasSkeleton(HandGuid),
			"T8: the restarted runtime is fully usable (the asset bridge re-registers)");
		Expect(Runtime->CreateInstance(16u, HandGuid, FAssetGuid{}).IsValid(),
			"T8: the restarted runtime creates instances again");
	}
	std::printf("[WaveB1] T8 lifecycle done\n");

	// ── plugin teardown ───────────────────────────────────────────────────────────────────────
	Expect(Modules.Uninstall("SkeletalRuntime"), "WaveB1: SkeletalRuntime.dll uninstalls");
	Expect(Modules.Uninstall("Animation"), "WaveB1: Animation.dll uninstalls");
	Expect(Modules.InstalledCount() == 0u,
		"WaveB1: the module manager is empty (no dangling module)");
	Expect(Maho::GetSkeletalRuntime() == nullptr && Maho::GetAnimationService() == nullptr,
		"WaveB1: both anonymous services are withdrawn on unload (zero dangling pointers)");

	std::printf("[WaveB1] skeletal runtime done\n");
}

} // namespace MahoSandboxWaveB1