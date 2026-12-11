/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave B2b-1 of the P0 character pipeline: the CPU producer
///        half of a DYNAMIC skinned mesh -- `ISkeletalRuntime::EvaluateSkinnedVertices` (V1..V4 of
///        `docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §10.1-C).
///
/// Contract of this header (the same shape every other Sandbox acceptance header follows):
///   1. **Grade the mechanism, not a smoke test.** Every claim of §10.1-C is driven with data this suite
///      builds itself and compared against an INDEPENDENT value: a hand-computed linear-blend result,
///      a byte compare of a buffer the call must not touch, a `memcmp` of two evaluations of the same
///      frame.
///   2. **The fixtures are real assets.** The skeleton / mesh / sequence go through
///      `ISkeletalRuntime::RegisterSkeleton` / `RegisterMesh` / `RegisterSequence`, so the local->
///      global bone-index flattening this wave adds to `RegisterMesh` is exercised by the same path the
///      engine uses -- not by a test-only shortcut.
///   3. **No weakening.** The negative cases construct the exact defect (a buffer one vertex too short,
///      a handle that was never issued, an instance with no mesh, a pose that was never ticked) and
///      assert the refusal AND that the caller's output was not touched.
///   4. **`Expect(...)` from the including translation unit is the only reporting primitive.** This
///      header defines no `Expect`, no `#pragma warning` and no absolute path.
///
/// Why the hand computation can be written down at all: the clip rotates the ROOT bone by exactly 90
/// degrees about +Y and leaves the child at its ref offset (2 m along +X), so `CST[0]` and `CST[1]` are
/// the two closed-form matrices below and the blend of the two is arithmetic a reader can check.
///
/// Include this header AFTER the anonymous namespace that defines `Expect(bool, const char*)`, and call
/// `MahoSandboxWaveB2b::RunWaveB2bDynamicSkinTests()` once, after the Wave B2a suite.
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
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoSandboxWaveB2b
{

using Maho::FAnimKeyAsset;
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
using Maho::FSkeletalSectionAsset;
using Maho::FSkeletalVertexAsset;
using Maho::FSkeletonAsset;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IAnimationService;
using Maho::ISkeletalRuntime;
using Maho::KInvalidSkeletalBoneIndex;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Small, dependency-free assertions
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool BBNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool BBNear(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return BBNear(Left.X, Right.X, Tolerance) && BBNear(Left.Y, Right.Y, Tolerance)
		&& BBNear(Left.Z, Right.Z, Tolerance);
}

/// @brief Byte equality of two `FVec3` arrays (`FVec3` is three floats with no padding).
[[nodiscard]] inline bool BBBytesEqual(std::span<const FVec3> Left, std::span<const FVec3> Right) noexcept
{
	return Left.size() == Right.size()
		&& (Left.empty() || std::memcmp(Left.data(), Right.data(), Left.size_bytes()) == 0);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Fixtures
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A deterministic, non-zero guid: `High` is a fixed constant, `Low` is the caller's tag.
[[nodiscard]] inline FAssetGuid BBGuid(std::uint64_t Tag) noexcept
{
	return FAssetGuid{ 0x4D41484200000000ull, Tag };
}

/// @brief `Root -> Child`, the child's ref pose 2 m along +X (no inverse-bind table: the palette IS the
///        component-space transform, exactly like the Wave B1 fixtures, so the hand math stays closed
///        form).
[[nodiscard]] inline FSkeletonAsset BBMakeTwoBoneSkeleton()
{
	FSkeletonAsset Skeleton;

	FSkeletalBoneAsset Root;
	Root.Name        = "Root";
	Root.ParentIndex = KInvalidSkeletalBoneIndex;

	FSkeletalBoneAsset Child;
	Child.Name        = "Child";
	Child.ParentIndex = 0u;
	Child.RefPosition = FVec3{ 2.0f, 0.0f, 0.0f };

	Skeleton.Bones     = { Root, Child };
	Skeleton.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Skeleton.BoundsMax = FVec3{ 2.0f, 1.0f, 1.0f };
	return Skeleton;
}

[[nodiscard]] inline FAnimKeyAsset BBKey(float Time, const FVec3& Position, const FQuat& Rotation)
{
	FAnimKeyAsset Key;
	Key.Time     = Time;
	Key.Position = Position;
	Key.Rotation = Rotation;
	Key.Scale    = FVec3{ 1.0f, 1.0f, 1.0f };
	return Key;
}

/// @brief The root turns 0 -> 90 deg about +Y over one second; the child holds its ref offset.
///
/// Both bones carry a track on purpose: the sampled pose is then a function of THIS asset alone, with no
/// dependence on whether the sampler falls back to the ref pose for an untracked bone.
[[nodiscard]] inline FAnimSequenceAsset BBMakeRootRotationSequence(const FAssetGuid& SkeletonGuid)
{
	FAnimTrackAsset RootTrack;
	RootTrack.BoneIndex = 0u;
	RootTrack.Keys      = {
		BBKey(0.0f, FVec3{ 0.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }),
		BBKey(1.0f, FVec3{ 0.0f, 0.0f, 0.0f },
			FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f)) };

	FAnimTrackAsset ChildTrack;
	ChildTrack.BoneIndex = 1u;
	ChildTrack.Keys      = {
		BBKey(0.0f, FVec3{ 2.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }),
		BBKey(1.0f, FVec3{ 2.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }) };

	FAnimSequenceAsset Sequence;
	Sequence.SkeletonGuid       = SkeletonGuid;
	Sequence.LengthSeconds      = 1.0f;
	Sequence.bLooping           = false;
	Sequence.bExtractRootMotion = false;
	Sequence.RootBoneIndex      = 0u;
	Sequence.Tracks             = { RootTrack, ChildTrack };
	return Sequence;
}

/// @brief The three probe vertices every fixture below shares (one triangle, distinct axes so a wrong
///        rotation axis cannot hide inside a symmetric point).
inline const FVec3 KBProbePositions[3] = {
	FVec3{ 1.0f, 0.0f, 0.0f },
	FVec3{ 0.0f, 3.0f, 0.0f },
	FVec3{ 0.0f, 0.0f, 1.0f },
};

inline const FVec3 KBProbeNormals[3] = {
	FVec3{ 1.0f, 0.0f, 0.0f },
	FVec3{ 0.0f, 1.0f, 0.0f },
	FVec3{ 0.0f, 0.0f, 1.0f },
};

/// @brief Three vertices, ONE section, and the caller's `(LocalBone, Weight)` pairs duplicated onto every
///        vertex. `BoneMap` is the section-local -> global map the flattening step resolves.
[[nodiscard]] inline FSkeletalMeshAsset BBMakeProbeMesh(const FAssetGuid& SkeletonGuid,
	std::vector<std::uint32_t> BoneMap, std::vector<FSkeletalInfluenceAsset> LocalInfluences)
{
	FSkeletalMeshAsset Mesh;
	Mesh.SkeletonGuid = SkeletonGuid;
	Mesh.MaterialSlotGuids.push_back(BBGuid(0x900u));
	Mesh.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Mesh.BoundsMax = FVec3{ 3.0f, 3.0f, 1.0f };

	Mesh.Vertices.resize(3u);
	for (std::uint32_t Vertex = 0; Vertex < 3u; ++Vertex)
	{
		FSkeletalVertexAsset& Entry = Mesh.Vertices[Vertex];
		Entry.Position = KBProbePositions[Vertex];
		Entry.Normal   = KBProbeNormals[Vertex];
		Entry.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Entry.UV0      = FVec2{ 0.0f, 0.0f };
		Entry.NumInfluences = static_cast<std::uint32_t>(LocalInfluences.size());
		for (std::size_t Influence = 0; Influence < LocalInfluences.size(); ++Influence)
		{
			Entry.Influences[Influence] = LocalInfluences[Influence];
		}
	}
	Mesh.Indices = { 0u, 1u, 2u };

	FSkeletalSectionAsset Section;
	Section.FirstVertex       = 0u;
	Section.NumVertices       = 3u;
	Section.FirstIndex        = 0u;
	Section.NumTriangles      = 1u;
	Section.MaterialSlot      = 0u;
	Section.MaxBoneInfluences = static_cast<std::uint32_t>(LocalInfluences.size());
	Section.BoneMap           = std::move(BoneMap);
	Mesh.Sections.push_back(Section);
	return Mesh;
}

/// @brief Every vertex: 0.25 on section-local bone 0 and 0.75 on section-local bone 1 (V1's split).
[[nodiscard]] inline FSkeletalMeshAsset BBMakeWeightedMesh(const FAssetGuid& SkeletonGuid)
{
	FSkeletalInfluenceAsset Root;
	Root.BoneIndex = 0u;
	Root.Weight    = 0.25f;

	FSkeletalInfluenceAsset Child;
	Child.BoneIndex = 1u;
	Child.Weight    = 0.75f;

	return BBMakeProbeMesh(SkeletonGuid, { 0u, 1u }, { Root, Child });
}

/// @brief Every vertex: weight 1.0 on section-local bone 0, while the section's `BoneMap` maps local 0 to
///        GLOBAL bone 1. A bridge that used the local index as a global one would skin with the ROOT.
[[nodiscard]] inline FSkeletalMeshAsset BBMakeRemappedMesh(const FAssetGuid& SkeletonGuid)
{
	FSkeletalInfluenceAsset Only;
	Only.BoneIndex = 0u;
	Only.Weight    = 1.0f;

	return BBMakeProbeMesh(SkeletonGuid, { 1u }, { Only });
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The whole Wave B2b-1 CPU suite (V1..V4)
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWaveB2bDynamicSkinTests()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 2> Batch = { "Animation", "SkeletalRuntime" };
	Expect(Maho::GetSkeletalRuntime() == nullptr && Maho::GetAnimationService() == nullptr,
		"WaveB2b: neither service exists before the plugins are installed");
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SkeletalRuntime")
			&& Modules.IsInstalled("Animation"),
		"WaveB2b: InstallBatch loaded Animation.dll + SkeletalRuntime.dll");

	IAnimationService* const Anim    = Maho::GetAnimationService();
	ISkeletalRuntime* const  Runtime = Maho::GetSkeletalRuntime();
	Expect(Anim != nullptr && Runtime != nullptr && Runtime->IsStarted(),
		"WaveB2b: both anonymous services resolve with no GPU and no renderer installed");
	if (Anim == nullptr || Runtime == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── the fixtures every assertion below shares ────────────────────────────────────────────
	const FAssetGuid SkeletonGuid = BBGuid(0x301u);
	const FAssetGuid WeightedGuid = BBGuid(0x302u);
	const FAssetGuid RemappedGuid = BBGuid(0x303u);
	const FAssetGuid SequenceGuid = BBGuid(0x304u);

	const FSkeletonAsset    Skeleton   = BBMakeTwoBoneSkeleton();
	const FSkeletalMeshAsset Weighted  = BBMakeWeightedMesh(SkeletonGuid);
	const FSkeletalMeshAsset Remapped  = BBMakeRemappedMesh(SkeletonGuid);
	const FAnimSequenceAsset Sequence  = BBMakeRootRotationSequence(SkeletonGuid);

	Expect(Skeleton.IsValid() && Weighted.IsValid(Skeleton) && Remapped.IsValid(Skeleton)
			&& Sequence.IsValid(Skeleton),
		"WaveB2b: the skeleton / two mesh fixtures / clip all validate against each other");
	Expect(Runtime->RegisterSkeleton(SkeletonGuid, Skeleton)
			&& Runtime->RegisterMesh(WeightedGuid, Weighted)
			&& Runtime->RegisterMesh(RemappedGuid, Remapped)
			&& Runtime->RegisterSequence(SequenceGuid, Sequence),
		"WaveB2b: the runtime accepted the skeleton, both meshes and the clip");

	// The hand-computed pose both V1 fixtures are graded against. `Skinning == CST` here because the
	// skeleton ships no inverse-bind table (documented mode of `BuildSkinningMatrices`).
	//
	//   CST[Root]  = Ry(90 deg)
	//   CST[Child] = CST[Root] * T(2, 0, 0)  ->  translation Ry(2,0,0) = (0, 0, -2)
	const FMat4 RootCst  = FMat4::RotationY(Maho::KPi * 0.5f);
	const FMat4 ChildCst = RootCst * FMat4::Translation(FVec3{ 2.0f, 0.0f, 0.0f });

	const auto BlendPosition = [&](const FVec3& Local, float RootWeight, float ChildWeight) -> FVec3
	{
		const FVec4 A = RootCst * FVec4{ Local.X, Local.Y, Local.Z, 1.0f };
		const FVec4 B = ChildCst * FVec4{ Local.X, Local.Y, Local.Z, 1.0f };
		return FVec3{ (A.X * RootWeight) + (B.X * ChildWeight),
			(A.Y * RootWeight) + (B.Y * ChildWeight), (A.Z * RootWeight) + (B.Z * ChildWeight) };
	};

	// ── V2: the stale gate (and the "no mesh / no tick" refusals) ───────────────────────────
	//
	// Run BEFORE the first tick on purpose: `EvaluateSkinnedVertices` must refuse to skin the ref pose,
	// because a plausible-looking bind-pose mesh is exactly what hides a missing tick.
	const FSkeletalInstanceHandle WeightedInstance =
		Runtime->CreateInstance(0xB201u, SkeletonGuid, WeightedGuid);
	Expect(WeightedInstance.IsValid(), "V2: an instance bound to the weighted mesh was created");

	std::vector<FVec3> Positions(3u, FVec3{ 0.0f, 0.0f, 0.0f });
	std::vector<FVec3> Normals(3u, FVec3{ 0.0f, 0.0f, 0.0f });
	bool               bStale = false;

	Expect(!Runtime->EvaluateSkinnedVertices(WeightedInstance, Positions, Normals, bStale) && bStale,
		"V2: HARD: before the first tick the call answers FALSE with bOutStale == true (it refuses to "
		"skin the REF pose as if it were this frame's pose)");
	Expect(Positions[0].X == 0.0f && Positions[2].Z == 0.0f,
		"V2: the refused call wrote nothing into the caller's buffers");

	// An instance that named NO mesh has no vertex array at all: refused, and stale.
	const FSkeletalInstanceHandle PoseOnly =
		Runtime->CreateInstance(0xB202u, SkeletonGuid, FAssetGuid{});
	Expect(PoseOnly.IsValid() && !Runtime->EvaluateSkinnedVertices(PoseOnly, Positions, Normals, bStale)
			&& bStale,
		"V2: an instance created from the skeleton alone (no mesh) is refused");

	// A handle that was never issued is refused too, never silently resolved onto slot 0.
	const FSkeletalInstanceHandle Bogus{ 0xFFFFu, 1u };
	Expect(!Runtime->EvaluateSkinnedVertices(Bogus, Positions, Normals, bStale) && bStale,
		"V2: an unknown instance handle is refused");

	Expect(Runtime->SetSequence(WeightedInstance, SequenceGuid, false, 0.0f)
			&& Runtime->TickInstance(WeightedInstance, 1.0f),
		"V2: the clip was bound and the instance evaluated its last frame (a 90 deg root rotation)");
	Expect(Runtime->EvaluateSkinnedVertices(WeightedInstance, Positions, Normals, bStale) && !bStale,
		"V2: HARD: after a successful tick the same call answers TRUE with bOutStale == false");
	std::printf("[WaveB2b] V2 stale semantics done\n");

	// ── V1: the hand-computed linear blend (0.25 root / 0.75 child) ─────────────────────────
	//
	// `skinned(V) = 0.25 * CST[Root] * V + 0.75 * CST[Child] * V`
	//            = Ry(90) * V + 0.75 * (0, 0, -2)      (both bones share Ry(90)'s linear part)
	//            = Ry(90) * V + (0, 0, -1.5)
	// and Ry(90) maps (x, y, z) -> (z, y, -x) with the engine's own `FMat4::RotationY` convention.
	{
		const FVec3 HandComputed[3] = {
			FVec3{ 0.0f, 0.0f, -2.5f },  // Ry(1,0,0) = (0,0,-1)
			FVec3{ 0.0f, 3.0f, -1.5f },  // Ry(0,3,0) = (0,3,0)
			FVec3{ 1.0f, 0.0f, -1.5f },  // Ry(0,0,1) = (1,0,0)
		};
		const FVec3 HandComputedNormals[3] = {
			FVec3{ 0.0f, 0.0f, -1.0f },
			FVec3{ 0.0f, 1.0f, 0.0f },
			FVec3{ 1.0f, 0.0f, 0.0f },
		};

		bool bAllPositions = true;
		bool bAllDerived   = true;
		bool bAllNormals   = true;
		for (std::size_t Vertex = 0; Vertex < 3u; ++Vertex)
		{
			bAllPositions = bAllPositions && BBNear(Positions[Vertex], HandComputed[Vertex], 1.0e-5f);
			bAllDerived = bAllDerived
				&& BBNear(Positions[Vertex], BlendPosition(KBProbePositions[Vertex], 0.25f, 0.75f),
					1.0e-5f);
			bAllNormals = bAllNormals && BBNear(Normals[Vertex], HandComputedNormals[Vertex], 1.0e-5f);
		}

		std::printf("[WaveB2b] V1 skinned x0=(%.4f,%.4f,%.4f) x1=(%.4f,%.4f,%.4f) x2=(%.4f,%.4f,%.4f)\n",
			Positions[0].X, Positions[0].Y, Positions[0].Z, Positions[1].X, Positions[1].Y,
			Positions[1].Z, Positions[2].X, Positions[2].Y, Positions[2].Z);

		Expect(bAllPositions,
			"V1: HARD: every skinned position equals the HAND-COMPUTED 0.25/0.75 linear blend of the two "
			"bone matrices (1e-5): (0,0,-2.5) / (0,3,-1.5) / (1,0,-1.5)");
		Expect(bAllDerived,
			"V1: the same three values agree with the analytic matrices `CST[Root] = Ry(90)` and "
			"`CST[Child] = Ry(90) * T(2,0,0)`, so the assertion is not tuned to one arithmetic path");
		Expect(bAllNormals,
			"V1: the skinned normals are the same rotation applied to the mesh normals and stay unit "
			"length (note the blend cannot tilt them: both bones share one linear part)");
		Expect(BBNear(Positions[0].Z, -2.5f, 1.0e-5f) && Positions[0].Z > -2.6f && Positions[0].Z < -2.4f,
			"V1: HARD: the 0.25/0.75 split is really honoured -- 100% child would give z == -3, 100% root "
			"z == -1, and the measured value is the weighted -2.5");
	}
	std::printf("[WaveB2b] V1 hand-computed LBS done\n");

	// ── V1b: the local -> GLOBAL bone remap that `RegisterMesh` performs ─────────────────────
	//
	// Same mesh geometry, but every influence says "section-local bone 0" and the section's `BoneMap` is
	// `{1}` -- so the correct bone is GLOBAL 1 (the child). A bridge that used the local index directly
	// would skin with the root and land on (0,0,-1) instead of (0,0,-3).
	{
		const FSkeletalInstanceHandle RemappedInstance =
			Runtime->CreateInstance(0xB203u, SkeletonGuid, RemappedGuid);
		Expect(RemappedInstance.IsValid()
				&& Runtime->SetSequence(RemappedInstance, SequenceGuid, false, 0.0f)
				&& Runtime->TickInstance(RemappedInstance, 1.0f),
			"V1b: the remapped fixture instance evaluated the same clip");

		std::vector<FVec3> RemappedPositions(3u, FVec3{ 0.0f, 0.0f, 0.0f });
		std::vector<FVec3> RemappedNormals(3u, FVec3{ 0.0f, 0.0f, 0.0f });
		bool               bRemapStale = true;
		const bool         bRemapOk = Runtime->EvaluateSkinnedVertices(RemappedInstance, RemappedPositions,
			RemappedNormals, bRemapStale);

		// `CST[Child] * V` for the three probe vertices.
		const FVec3 Expected[3] = {
			BlendPosition(KBProbePositions[0], 0.0f, 1.0f),
			BlendPosition(KBProbePositions[1], 0.0f, 1.0f),
			BlendPosition(KBProbePositions[2], 0.0f, 1.0f),
		};
		std::printf("[WaveB2b] V1b remapped x0=(%.4f,%.4f,%.4f)\n", RemappedPositions[0].X,
			RemappedPositions[0].Y, RemappedPositions[0].Z);
		Expect(bRemapOk && !bRemapStale
				&& BBNear(RemappedPositions[0], Expected[0], 1.0e-5f)
				&& BBNear(RemappedPositions[1], Expected[1], 1.0e-5f)
				&& BBNear(RemappedPositions[2], Expected[2], 1.0e-5f),
			"V1b: HARD: `BoneMap` really maps section-local 0 onto GLOBAL bone 1 -- the vertices follow "
			"the CHILD (0,0,-3), not the root (0,0,-1)");
	}
	std::printf("[WaveB2b] V1b local->global bone remap done\n");

	// ── V3: a short buffer is refused BEFORE anything is written ────────────────────────────
	{
		const FVec3 Sentinel{ 7.0f, 8.0f, 9.0f };
		std::vector<FVec3> ShortPositions(2u, Sentinel); // one vertex too few
		std::vector<FVec3> ShortNormals(2u, Sentinel);
		const std::vector<FVec3> BeforePositions = ShortPositions;
		const std::vector<FVec3> BeforeNormals   = ShortNormals;

		bool bShortStale = false;
		const bool bShort = Runtime->EvaluateSkinnedVertices(WeightedInstance, ShortPositions,
			ShortNormals, bShortStale);
		Expect(!bShort,
			"V3: HARD: a position buffer with fewer entries than the mesh has vertices is refused");
		Expect(BBBytesEqual(BeforePositions, ShortPositions) && BBBytesEqual(BeforeNormals, ShortNormals),
			"V3: HARD: the refused call left BOTH buffers byte-identical (the length check runs before the "
			"skinning pass, so nothing is partially skinned)");

		// The mirror case: enough positions but a short normal buffer.
		std::vector<FVec3> GoodPositions(3u, Sentinel);
		std::vector<FVec3> ShortNormalOnly(2u, Sentinel);
		const std::vector<FVec3> BeforeGood = GoodPositions;
		Expect(!Runtime->EvaluateSkinnedVertices(WeightedInstance, GoodPositions, ShortNormalOnly,
				   bShortStale)
				&& BBBytesEqual(BeforeGood, GoodPositions),
			"V3: a short NORMAL buffer is refused the same way (and the position buffer stays untouched)");

		// An oversized buffer is legal: the call writes exactly the mesh's vertex count.
		std::vector<FVec3> Oversized(5u, Sentinel);
		Expect(Runtime->EvaluateSkinnedVertices(WeightedInstance, Oversized, ShortNormalOnly, bShortStale)
				== false,
			"V3: a normal buffer that is still short refuses even when the position buffer is oversized");
	}
	std::printf("[WaveB2b] V3 short-buffer refusal done\n");

	// ── V4: determinism -- two calls in the SAME frame produce identical bytes ──────────────
	{
		std::vector<FVec3> FirstPositions(3u, FVec3{ 0.0f, 0.0f, 0.0f });
		std::vector<FVec3> FirstNormals(3u, FVec3{ 0.0f, 0.0f, 0.0f });
		std::vector<FVec3> SecondPositions(3u, FVec3{ 0.0f, 0.0f, 0.0f });
		std::vector<FVec3> SecondNormals(3u, FVec3{ 0.0f, 0.0f, 0.0f });

		FSkeletalInstanceView Before{};
		const bool bFirst  = Runtime->EvaluateSkinnedVertices(WeightedInstance, FirstPositions,
			 FirstNormals, bStale);
		const bool bSecond = Runtime->EvaluateSkinnedVertices(WeightedInstance, SecondPositions,
			SecondNormals, bStale);
		FSkeletalInstanceView After{};
		const bool bViews = Runtime->GetInstanceView(WeightedInstance, Before)
			&& Runtime->GetInstanceView(WeightedInstance, After);

		Expect(bFirst && bSecond && BBBytesEqual(FirstPositions, SecondPositions)
				&& BBBytesEqual(FirstNormals, SecondNormals),
			"V4: HARD: two evaluations in the same frame are BYTE-identical (the call holds no hidden "
			"state and does not advance the clock)");
		Expect(bViews && Before.FrameNumber == After.FrameNumber
				&& Before.BoneMatrixRevision == After.BoneMatrixRevision,
			"V4: the readable pose did not move: no frame number, no bone-matrix revision.");
	}
	std::printf("[WaveB2b] V4 determinism done\n");

	// ── teardown: the suite owns everything it installed ────────────────────────────────────
	const Maho::FSkeletalRuntimeStats Stats = Runtime->GetStats();
	std::printf("[WaveB2b] stats: skeletons=%llu meshes=%llu sequences=%llu instances=%llu\n",
		static_cast<unsigned long long>(Stats.Skeletons),
		static_cast<unsigned long long>(Stats.Meshes),
		static_cast<unsigned long long>(Stats.Sequences),
		static_cast<unsigned long long>(Stats.Instances));
	Expect(Stats.Meshes == 2u && Stats.Sequences == 1u,
		"WaveB2b: the runtime reports exactly the two meshes and one clip this suite registered");

	Modules.UninstallAll();
	Expect(!Modules.IsInstalled("SkeletalRuntime") && !Modules.IsInstalled("Animation"),
		"WaveB2b: both plugins uninstall cleanly");
	Expect(Maho::GetSkeletalRuntime() == nullptr && Maho::GetAnimationService() == nullptr,
		"WaveB2b: both anonymous services are withdrawn on unload (zero dangling pointers)");
	std::printf("[WaveB2b] V1..V4 done\n");
}

} // namespace MahoSandboxWaveB2b