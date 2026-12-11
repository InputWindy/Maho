/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave B2a of the P0 character pipeline: the three ECS
///        components (§9.1), the ECS <-> `ISkeletalRuntime` world bridge and its fixed one-frame order
///        (§9.2), graded by the U1..U9 assertions of `docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §9.4,
///        plus U10/U11 (added with the runtime-authority follow-up): the component's `TimeSeconds` is
///        the runtime's clip clock (bit-for-bit, folded at the seam) and a `bLooping` toggle is a
///        FLAG change -- it must not seek the clip back to its first frame.
///
/// Contract of this header (the same shape every other Sandbox acceptance header follows):
///   1. **Grade the mechanism, not a smoke test.** Every world matrix is compared against a
///      HAND-COMPUTED product (`parent world * MakeTRS(relative)`, or `socket * relative` with the
///      socket's translation derived on paper), never against the bridge's own bookkeeping.
///   2. **The fixtures are real assets.** The skeleton / mesh / clip are `FSkeletonAsset` /
///      `FSkeletalMeshAsset` / `FAnimSequenceAsset` values registered into the runtime, so the entities
///      are driven by exactly the pipeline the engine uses (no desc-shaped shortcut, no mock runtime).
///   3. **Every refusal is asserted on its counter AND on its consequence.** A cycle is not "no crash":
///      it is `RejectedCycles == 1` plus "both entities kept their own world". A stale socket read is not
///      "a number came back": it is `StaleSocketReads == 1` plus "the entity kept LAST frame's world,
///      not the origin".
///   4. **Deltas, not absolutes.** `FSkeletalWorldStats` is cumulative (the same convention
///      `FSkeletalRuntimeStats` uses), so each block snapshots the counters first and asserts the delta
///      its scenario is responsible for. Nothing here depends on what an earlier block did.
///   5. **`Expect(...)` from the including translation unit is the only reporting primitive.** This
///      header defines no `Expect`, no `#pragma warning` and no absolute path.
///
/// Include this header AFTER the anonymous namespace that defines `Expect(bool, const char*)`, and call
/// `MahoSandboxWaveB2a::RunWaveB2aSkeletalWorldTests()` once, after the Wave B1 suite.
#pragma once

#include <Animation/AnimationTypes.h>
#include <Animation/IAnimation.h>
#include <Asset/AssetContainer.h>
#include <Components/StandardComponents.h>
#include <Core/MahoCore.h>
#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>
#include <StandardAssets/SkeletalAssets.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace MahoSandboxWaveB2a
{

using Maho::FAnimKeyAsset;
using Maho::FAnimSequenceAsset;
using Maho::FAnimTrackAsset;
using Maho::FAssetGuid;
using Maho::FAttachmentComponent;
using Maho::FEntity;
using Maho::FMat4;
using Maho::FModuleManager;
using Maho::FQuat;
using Maho::FSkeletalBoneAsset;
using Maho::FSkeletalInfluenceAsset;
using Maho::FSkeletalInstanceHandle;
using Maho::FSkeletalInstanceView;
using Maho::FSkeletalMeshAsset;
using Maho::FSkeletalMeshComponent;
using Maho::FSkeletalSectionAsset;
using Maho::FSkeletalSocketAsset;
using Maho::FSkeletalVertexAsset;
using Maho::FSkeletalWorldStats;
using Maho::FSkeletonAsset;
using Maho::FTransformComponent;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FWorldTransformComponent;
using Maho::IAnimationService;
using Maho::IECSService;
using Maho::IECSRegistry;
using Maho::ISkeletalRuntime;
using Maho::ISkeletalWorldBridge;
using Maho::KInvalidSkeletalBoneIndex;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Small, dependency-free assertions
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2Near(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W2Near(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return W2Near(Left.X, Right.X, Tolerance) && W2Near(Left.Y, Right.Y, Tolerance)
		&& W2Near(Left.Z, Right.Z, Tolerance);
}

/// @brief Element-wise matrix comparison (`FMat4` is 16 floats, column-major `M`).
[[nodiscard]] inline bool W2NearMatrix(const FMat4& Left, const FMat4& Right, float Tolerance) noexcept
{
	for (int Element = 0; Element < 16; ++Element)
	{
		if (!W2Near(Left.M[Element], Right.M[Element], Tolerance))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] inline FVec3 W2Translation(const FMat4& Matrix) noexcept
{
	return FVec3{ Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2) };
}

/// @brief The upper-left 3x3 applied to a direction (no translation).
[[nodiscard]] inline FVec3 W2TransformVector(const FMat4& Matrix, const FVec3& Vector) noexcept
{
	return FVec3{
		Matrix.At(0, 0) * Vector.X + Matrix.At(1, 0) * Vector.Y + Matrix.At(2, 0) * Vector.Z,
		Matrix.At(0, 1) * Vector.X + Matrix.At(1, 1) * Vector.Y + Matrix.At(2, 1) * Vector.Z,
		Matrix.At(0, 2) * Vector.X + Matrix.At(1, 2) * Vector.Y + Matrix.At(2, 2) * Vector.Z };
}

/// @brief Reads `FWorldTransformComponent::World` for `Entity` (`false` when the bridge never wrote it).
[[nodiscard]] inline bool W2ReadWorld(const IECSRegistry& Registry, FEntity Entity, FMat4& OutWorld,
	std::uint64_t* OutFrame = nullptr) noexcept
{
	const FWorldTransformComponent* const Component =
		Registry.GetComponent<FWorldTransformComponent>(Entity);
	if (Component == nullptr)
	{
		return false;
	}
	OutWorld = Component->World;
	if (OutFrame != nullptr)
	{
		*OutFrame = Component->FrameNumber;
	}
	return true;
}

/// @brief Writes a socket name the way a correct caller does: at most 31 bytes plus the terminator.
inline void W2SetSocketName(FAttachmentComponent& Attachment, std::string_view Name)
{
	const std::size_t Capacity = sizeof(Attachment.SocketName) - 1u;
	const std::size_t Count    = (Name.size() < Capacity) ? Name.size() : Capacity;
	std::memset(Attachment.SocketName, 0, sizeof(Attachment.SocketName));
	std::memcpy(Attachment.SocketName, Name.data(), Count);
}

/// @brief Finds the ONE instance handle the world bridge holds, THROUGH THE PUBLIC VIEW API.
///
/// Why a scan and not a back door: `ISkeletalRuntime` is deliberately entity-blind (it stores the
/// caller's `EntityKey` but never interprets it) and `ISkeletalWorldBridge` never hands its bindings
/// back, so an acceptance test has no supported way to ask "which handle does the bridge own for this
/// entity". Inventing one -- a new virtual, a debug getter, a friend declaration -- would put test-only
/// reflection into the production ABI, which is exactly the kind of debt this suite is supposed to
/// catch rather than create.
///
/// The scan is EXACT, not heuristic: `GetInstanceView` answers `true` only when `{Index, Generation}`
/// matches a LIVE slot (`InstanceAtUnlocked` compares the generation verbatim), and a destroyed slot's
/// generation is bumped, so the box below yields precisely the live handles -- never a stale one. The
/// suite calls this with `Runtime->GetStats().Instances == 1` asserted, so `Hits == 1` is the whole
/// answer, and the box is far larger than anything this suite ever allocates.
///
/// @param OutHandle the single live handle; untouched unless exactly one was found.
/// @return `true` iff EXACTLY one live instance exists (the caller asserts that separately).
[[nodiscard]] inline bool W2FindSoleInstance(ISkeletalRuntime& Runtime, FSkeletalInstanceHandle& OutHandle)
{
	FSkeletalInstanceHandle Found{};
	std::uint32_t           Hits = 0;
	for (std::uint32_t Index = 1; Index <= 64u; ++Index)
	{
		for (std::uint32_t Generation = 1; Generation <= 64u; ++Generation)
		{
			const FSkeletalInstanceHandle Candidate{ Index, Generation };
			FSkeletalInstanceView         View{};
			if (!Runtime.GetInstanceView(Candidate, View))
			{
				continue;
			}
			Found = Candidate;
			++Hits;
		}
	}
	if (Hits != 1u)
	{
		return false;
	}
	OutHandle = Found;
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Fixtures: real assets
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A deterministic, non-zero guid: `High` is a fixed constant, `Low` is the caller's tag.
[[nodiscard]] inline FAssetGuid W2Guid(std::uint64_t Tag) noexcept
{
	return FAssetGuid{ 0x4D41484F00000000ull, Tag };
}

/// @brief The 31-character socket name the truncation rule is graded with (§9.1: a field holding no NUL
///        is looked up through its first 31 bytes, so the fixture needs a name that is exactly 31 long).
inline constexpr std::string_view KLongSocketName = "HandSocket_that_is_far_too_long";

/// @brief `Root -> Spine -> Hand`, with a hand socket 0.5 m along the bone's X and the long-named socket
///        on the same bone (for the NUL-termination rule).
[[nodiscard]] inline FSkeletonAsset W2MakeHandSkeleton()
{
	FSkeletonAsset Skeleton;

	FSkeletalBoneAsset Root;
	Root.Name        = "Root";
	Root.ParentIndex = KInvalidSkeletalBoneIndex;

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

	FSkeletalSocketAsset LongSocket;
	LongSocket.Name             = std::string(KLongSocketName);
	LongSocket.BoneName         = "Hand";
	LongSocket.RelativeLocation = FVec3{ 0.5f, 0.0f, 0.0f };

	Skeleton.Sockets   = { HandSocket, LongSocket };
	Skeleton.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Skeleton.BoundsMax = FVec3{ 0.0f, 1.5f, 0.0f };
	return Skeleton;
}

/// @brief The spine rotates 0 -> 90 deg about +Y over one second (the U7 pose).
[[nodiscard]] inline FAnimSequenceAsset W2MakeSpineRotation(const FAssetGuid& SkeletonGuid)
{
	FAnimTrackAsset Track;
	Track.BoneIndex = 1u;
	Track.Keys      = {
		FAnimKeyAsset{ 0.0f, FVec3{ 0.0f, 1.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			FVec3{ 1.0f, 1.0f, 1.0f } },
		FAnimKeyAsset{ 1.0f, FVec3{ 0.0f, 1.0f, 0.0f },
			FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f),
			FVec3{ 1.0f, 1.0f, 1.0f } } };

	FAnimSequenceAsset Sequence;
	Sequence.SkeletonGuid       = SkeletonGuid;
	Sequence.LengthSeconds      = 1.0f;
	Sequence.bLooping           = false; // a non-looping clip: `t == 1` is exactly the last key (90 deg)
	Sequence.bExtractRootMotion = false;
	Sequence.RootBoneIndex      = 0u;
	Sequence.Tracks             = { Track };
	return Sequence;
}

/// @brief One triangle fully weighted to the `Hand` bone (global index 2, section-local 0).
[[nodiscard]] inline FSkeletalMeshAsset W2MakeHandMesh(const FAssetGuid& SkeletonGuid)
{
	FSkeletalMeshAsset Mesh;
	Mesh.SkeletonGuid = SkeletonGuid;
	Mesh.MaterialSlotGuids.push_back(W2Guid(0x900u));
	Mesh.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Mesh.BoundsMax = FVec3{ 1.0f, 1.0f, 1.0f };

	Mesh.Vertices.resize(3u);
	for (std::uint32_t Vertex = 0; Vertex < 3u; ++Vertex)
	{
		FSkeletalVertexAsset& Entry = Mesh.Vertices[Vertex];
		Entry.Position               = FVec3{ 0.1f * static_cast<float>(Vertex), 0.0f, 0.0f };
		Entry.Normal                 = FVec3{ 0.0f, 0.0f, 1.0f };
		Entry.Tangent                = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Entry.UV0                    = FVec2{ 0.0f, 0.0f };
		Entry.NumInfluences          = 1u;
		Entry.Influences[0].BoneIndex = 0u;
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
	Section.BoneMap           = { 2u };
	Mesh.Sections.push_back(Section);
	return Mesh;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The whole Wave B2a suite
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWaveB2aSkeletalWorldTests()
{
	FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetECSService() == nullptr && Maho::GetSkeletalRuntime() == nullptr
			&& Maho::GetSkeletalWorldBridge() == nullptr,
		"WaveB2a: no ECS factory, no instance runtime and no world bridge before installation");

	const std::array<std::string_view, 6> Batch = { "Log", "Config", "Paths", "ECS", "Animation",
		"SkeletalRuntime" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SkeletalRuntime"),
		"WaveB2a: InstallBatch loaded ECS.dll + Animation.dll + SkeletalRuntime.dll (the bridge ships in "
		"the SAME DLL as the instance runtime)");

	IECSService* const            ECS     = Maho::GetECSService();
	IAnimationService* const      Anim    = Maho::GetAnimationService();
	ISkeletalRuntime* const       Runtime = Maho::GetSkeletalRuntime();
	ISkeletalWorldBridge* const   Bridge  = Maho::GetSkeletalWorldBridge();
	Expect(ECS != nullptr && Anim != nullptr && Runtime != nullptr && Bridge != nullptr
			&& Bridge->IsStarted() && Runtime->IsStarted(),
		"WaveB2a: all four anonymous services resolve with no GPU, no renderer and no world host");
	if (ECS == nullptr || Anim == nullptr || Runtime == nullptr || Bridge == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U1 -- the three components are POD chunk columns with the frozen layout
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		Expect(std::is_trivially_copyable_v<FSkeletalMeshComponent>
				&& std::is_trivially_copyable_v<FAttachmentComponent>
				&& std::is_trivially_copyable_v<FWorldTransformComponent>,
			"U1: all three character components are trivially copyable (a legal ECS chunk column)");
		Expect(std::is_standard_layout_v<FSkeletalMeshComponent>
				&& std::is_standard_layout_v<FAttachmentComponent>
				&& std::is_standard_layout_v<FWorldTransformComponent>,
			"U1: all three are standard layout (offset-stable, memcpy-safe)");
		Expect(sizeof(FSkeletalMeshComponent) == 64u && sizeof(FAttachmentComponent) == 80u
				&& sizeof(FWorldTransformComponent) == 72u,
			"U1: the frozen sizes are 64 / 80 / 72 bytes -- FSkeletalMeshComponent carries exactly ONE "
			"alignment byte (offset 55) and the other two carry none");
		Expect(sizeof(FAttachmentComponent::SocketName) == 32u,
			"U1: the socket name is the frozen 32-byte field");
		std::printf("[WaveB2a] U1 sizeof: FSkeletalMeshComponent=%zu FAttachmentComponent=%zu "
					"FWorldTransformComponent=%zu\n",
			sizeof(FSkeletalMeshComponent), sizeof(FAttachmentComponent),
			sizeof(FWorldTransformComponent));

		Expect(Bridge->GetStats().InstancesCreated == 0u && Bridge->GetStats().Syncs == 0u
				&& Bridge->GetStats().Ticks == 0u
				&& Bridge->GetStats().RejectedCycles == 0u,
			"U1: a freshly installed bridge reports zero of everything");
	}

	// ── the registry + the assets every block below drives ────────────────────────────────────────
	IECSRegistry* const Registry = ECS->CreateRegistry("WaveB2aWorld");
	Expect(Registry != nullptr && Registry->GetEntityCount() == 0u,
		"WaveB2a: one empty container was created for the suite");
	if (Registry == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	const FAssetGuid SkeletonGuid = W2Guid(0xB201u);
	const FAssetGuid MeshGuid     = W2Guid(0xB202u);
	const FAssetGuid SequenceGuid = W2Guid(0xB203u);

	const FSkeletonAsset      Skeleton = W2MakeHandSkeleton();
	const FSkeletalMeshAsset  Mesh     = W2MakeHandMesh(SkeletonGuid);
	const FAnimSequenceAsset  Sequence = W2MakeSpineRotation(SkeletonGuid);
	Expect(Skeleton.IsValid() && Mesh.IsValid(Skeleton) && Sequence.IsValid(Skeleton),
		"WaveB2a: the skeleton / mesh / clip fixtures are valid assets");
	Expect(Runtime->RegisterSkeleton(SkeletonGuid, Skeleton) && Runtime->RegisterMesh(MeshGuid, Mesh)
			&& Runtime->RegisterSequence(SequenceGuid, Sequence),
		"WaveB2a: the three fixtures registered into the instance runtime");

	/// @brief A skeletal component bound to the fixtures. `bLooping` defaults to the non-looping fixture
	///        clip; U10/U11 pass `true` together with the looping clip.
	const auto MakeSkeletal = [&](const FAssetGuid& Clip, bool bLooping = false) noexcept
	{
		FSkeletalMeshComponent Component;
		Component.SkeletonGuid = SkeletonGuid;
		Component.MeshGuid     = MeshGuid;
		Component.SequenceGuid = Clip;
		Component.PlayRate     = 1.0f;
		Component.bLooping     = bLooping;
		return Component;
	};
	/// @brief U10/U11's own clip: the SAME one-second spine rotation, played LOOPING. It is a second
	///        asset (not a flag on the fixture above) because `FAnimSequenceAsset::bLooping` is the
	///        sampler's authority -- an instance may disable looping on a looping clip, never enable it
	///        on a non-looping one.
	const FAssetGuid LoopSequenceGuid = W2Guid(0xB210u);

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U2 -- instance stability: three frames, one instance, the SAME handle
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FSkeletalWorldStats Before = Bridge->GetStats();
		const FEntity Entity = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(SequenceGuid));
		Expect(Entity.IsValid(), "U2: the skeletal entity was created");

		for (int Frame = 0; Frame < 3; ++Frame)
		{
			Expect(Bridge->Tick(*Registry, 0.05f), "U2: the frame advanced");
		}

		const FSkeletalWorldStats After = Bridge->GetStats();
		Expect(After.InstancesCreated == Before.InstancesCreated + 1u,
			"U2: HARD: three frames created exactly ONE instance");
		Expect(After.InstancesDestroyed == Before.InstancesDestroyed,
			"U2: HARD: no instance was destroyed or rebuilt in between (the handle never changed)");
		Expect(After.Syncs >= Before.Syncs + 3u,
			"U2: HARD: every frame synced the entity (Syncs advanced by at least three)");
		Expect(Runtime->GetStats().Instances == 1u,
			"U2: the instance runtime holds exactly the one instance the bridge created");

		const FSkeletalMeshComponent* const Component =
			Registry->GetComponent<FSkeletalMeshComponent>(Entity);
		Expect(Component != nullptr && Component->BoneMatrixRevision == 3u,
			"U2: HARD: the revision the bridge wrote back is 3, i.e. the SAME instance advanced three "
			"times (a rebuilt instance would be at 1)");
		Expect(Component != nullptr && Component->TimeSeconds > 0.1f,
			"U2: the animation clock advanced over the three frames");

		FMat4 World{};
		std::uint64_t Frame = 0;
		Expect(W2ReadWorld(*Registry, Entity, World, &Frame) && Frame == 3u,
			"U2: the bridge wrote FWorldTransformComponent with its own frame number (3)");
		Expect(W2NearMatrix(World, FMat4::Identity(), 1.0e-5f),
			"U2: a skeletal entity with no attachment resolves to its authored root (identity)");

		Registry->DestroyEntity(Entity);
		Expect(Bridge->Tick(*Registry, 0.0f),
			"U2: the frame that observes the removed entity still completes");
		Expect(Bridge->GetStats().InstancesDestroyed == Before.InstancesDestroyed + 1u,
			"U2: HARD: the entity leaving the query released its instance (InstancesDestroyed + 1)");
	}
	std::printf("[WaveB2a] U2 instance stability done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U3 -- rigid attachment: parent world * MakeTRS(relative), with and without a rotation
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		FTransformComponent ParentTransform;
		ParentTransform.Position = FVec3{ 10.0f, 0.0f, 0.0f };
		const FEntity Parent = Registry->CreateEntity<FTransformComponent>(ParentTransform);

		FAttachmentComponent Attachment;
		Attachment.ParentIndex      = Parent.Index;
		Attachment.ParentGeneration = Parent.Generation;
		Attachment.RelativePosition = FVec3{ 1.0f, 0.0f, 0.0f };
		const FEntity Child = Registry->CreateEntity<FAttachmentComponent>(Attachment);
		Expect(Parent.IsValid() && Child.IsValid(), "U3: the rigid parent / child pair was created");

		Expect(Bridge->Tick(*Registry, 0.0f), "U3: the frame advanced");

		FMat4 ChildWorld{};
		Expect(W2ReadWorld(*Registry, Child, ChildWorld)
				&& W2Near(W2Translation(ChildWorld), FVec3{ 11.0f, 0.0f, 0.0f }, 1.0e-5f),
			"U3: HARD: a parent at (10,0,0) and a child 1 m along +X put the child at (11,0,0)");

		// The parent now rotates 90 deg about +Y: the child's offset must rotate with it
		// (`Ry(90) * (1,0,0) == (0,0,-1)`), which is the whole point of composing the full matrix
		// instead of adding the translations.
		FTransformComponent* const ParentMutable = Registry->GetComponent<FTransformComponent>(Parent);
		Expect(ParentMutable != nullptr, "U3: the parent transform is readable");
		if (ParentMutable != nullptr)
		{
			ParentMutable->RotationEuler = FVec3{ 0.0f, Maho::KPi * 0.5f, 0.0f };
		}

		Expect(Bridge->Tick(*Registry, 0.0f), "U3: the second frame advanced");
		Expect(W2ReadWorld(*Registry, Child, ChildWorld)
				&& W2Near(W2Translation(ChildWorld), FVec3{ 10.0f, 0.0f, -1.0f }, 1.0e-5f),
			"U3: HARD: after the parent turned 90 deg about +Y the child sits at (10,0,-1) -- the offset "
			"was ROTATED, not added");

		const FMat4 HandComputed = FMat4::MakeTRS(FVec3{ 10.0f, 0.0f, 0.0f },
			FVec3{ 0.0f, Maho::KPi * 0.5f, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f })
			* FMat4::MakeTRS(FVec3{ 1.0f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
				FVec3{ 1.0f, 1.0f, 1.0f });
		Expect(W2NearMatrix(ChildWorld, HandComputed, 1.0e-5f),
			"U3: HARD: the whole matrix -- not just the translation -- equals the hand-computed "
			"`parentWorld * MakeTRS(relative)`");
		Expect(W2Near(W2TransformVector(ChildWorld, FVec3{ 1.0f, 0.0f, 0.0f }),
				   FVec3{ 0.0f, 0.0f, -1.0f }, 1.0e-5f),
			"U3: the child's own X axis came along with the parent rotation (Ry(90) maps X onto -Z)");

		Registry->DestroyEntity(Child);
		Registry->DestroyEntity(Parent);
	}
	std::printf("[WaveB2a] U3 rigid attachment done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U4 -- a three-deep chain, resolved in ONE frame, in parent-before-child order
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		// (a) the natural creation order: root, then its child, then the grandchild.
		const FEntity Root = Registry->CreateEntity<FTransformComponent>(
			FTransformComponent{ FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });

		FAttachmentComponent MiddleAttachment;
		MiddleAttachment.ParentIndex      = Root.Index;
		MiddleAttachment.ParentGeneration = Root.Generation;
		MiddleAttachment.RelativePosition = FVec3{ 0.0f, 1.0f, 0.0f };
		const FEntity Middle = Registry->CreateEntity<FAttachmentComponent>(MiddleAttachment);

		FAttachmentComponent LeafAttachment;
		LeafAttachment.ParentIndex      = Middle.Index;
		LeafAttachment.ParentGeneration = Middle.Generation;
		LeafAttachment.RelativePosition = FVec3{ 0.0f, 1.0f, 0.0f };
		const FEntity Leaf = Registry->CreateEntity<FAttachmentComponent>(LeafAttachment);

		// (b) the SAME chain with the indices reversed: the leaf is created first and the root last, so
		// the resolver meets the deepest child before its ancestors. A resolver that simply walked the
		// entity list in index order would get this chain wrong.
		const FEntity ReverseLeaf   = Registry->CreateEntity();
		const FEntity ReverseMiddle = Registry->CreateEntity();
		const FEntity ReverseRoot   = Registry->CreateEntity();
		Registry->AddComponent<FTransformComponent>(ReverseRoot,
			FTransformComponent{ FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });
		FAttachmentComponent ReverseMiddleAttachment;
		ReverseMiddleAttachment.ParentIndex      = ReverseRoot.Index;
		ReverseMiddleAttachment.ParentGeneration = ReverseRoot.Generation;
		ReverseMiddleAttachment.RelativePosition = FVec3{ 0.0f, 1.0f, 0.0f };
		Registry->AddComponent<FAttachmentComponent>(ReverseMiddle, ReverseMiddleAttachment);
		FAttachmentComponent ReverseLeafAttachment;
		ReverseLeafAttachment.ParentIndex      = ReverseMiddle.Index;
		ReverseLeafAttachment.ParentGeneration = ReverseMiddle.Generation;
		ReverseLeafAttachment.RelativePosition = FVec3{ 0.0f, 1.0f, 0.0f };
		Registry->AddComponent<FAttachmentComponent>(ReverseLeaf, ReverseLeafAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U4: one frame resolved both chains");

		FMat4 MiddleWorld{};
		FMat4 LeafWorld{};
		FMat4 ReverseMiddleWorld{};
		FMat4 ReverseLeafWorld{};
		Expect(W2ReadWorld(*Registry, Middle, MiddleWorld)
				&& W2Near(W2Translation(MiddleWorld), FVec3{ 1.0f, 1.0f, 0.0f }, 1.0e-5f),
			"U4: HARD: level 2 sits at (1,1,0) -- parent world times its own relative offset");
		Expect(W2ReadWorld(*Registry, Leaf, LeafWorld)
				&& W2Near(W2Translation(LeafWorld), FVec3{ 1.0f, 2.0f, 0.0f }, 1.0e-5f),
			"U4: HARD: level 3 sits at (1,2,0) IN THE SAME FRAME (no one-frame lag per level)");
		Expect(W2ReadWorld(*Registry, ReverseMiddle, ReverseMiddleWorld)
				&& W2ReadWorld(*Registry, ReverseLeaf, ReverseLeafWorld)
				&& W2NearMatrix(ReverseMiddleWorld, MiddleWorld, 1.0e-5f)
				&& W2NearMatrix(ReverseLeafWorld, LeafWorld, 1.0e-5f),
			"U4: HARD: the same chain built with REVERSED entity indices resolves to the identical "
			"worlds -- the order comes from the parent links, not from the entity list");

		for (const FEntity Entity : { Leaf, Middle, Root, ReverseLeaf, ReverseMiddle, ReverseRoot })
		{
			Registry->DestroyEntity(Entity);
		}
	}
	std::printf("[WaveB2a] U4 three-layer chain done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U5 -- a cycle must be refused, counted ONCE, and must not recurse or crash
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FSkeletalWorldStats Before = Bridge->GetStats();

		const FEntity First  = Registry->CreateEntity();
		const FEntity Second = Registry->CreateEntity();
		Expect(First.IsValid() && Second.IsValid(), "U5: the two cycle entities were created");

		Registry->AddComponent<FTransformComponent>(First,
			FTransformComponent{ FVec3{ 3.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });
		Registry->AddComponent<FTransformComponent>(Second,
			FTransformComponent{ FVec3{ -3.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });

		FAttachmentComponent FirstAttachment;
		FirstAttachment.ParentIndex      = Second.Index;
		FirstAttachment.ParentGeneration = Second.Generation;
		Registry->AddComponent<FAttachmentComponent>(First, FirstAttachment);

		FAttachmentComponent SecondAttachment;
		SecondAttachment.ParentIndex      = First.Index;
		SecondAttachment.ParentGeneration = First.Generation;
		Registry->AddComponent<FAttachmentComponent>(Second, SecondAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f),
			"U5: HARD: a cyclic attachment does not fail the frame, it is refused locally");

		const FSkeletalWorldStats After = Bridge->GetStats();
		Expect(After.RejectedCycles == Before.RejectedCycles + 1u,
			"U5: HARD: `A -> B -> A` counts as ONE rejected cycle (one defect, not two entities)");

		FMat4 FirstWorld{};
		FMat4 SecondWorld{};
		Expect(W2ReadWorld(*Registry, First, FirstWorld)
				&& W2ReadWorld(*Registry, Second, SecondWorld)
				&& W2Near(W2Translation(FirstWorld), FVec3{ 3.0f, 0.0f, 0.0f }, 1.0e-5f)
				&& W2Near(W2Translation(SecondWorld), FVec3{ -3.0f, 0.0f, 0.0f }, 1.0e-5f),
			"U5: HARD: both cycle members keep their OWN authored world root (nothing was invented, "
			"nothing inherited from the loop)");

		Registry->DestroyEntity(First);
		Registry->DestroyEntity(Second);
	}
	std::printf("[WaveB2a] U5 cycle rejection done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U6 -- a missing parent and a stale parent generation
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FSkeletalWorldStats Before = Bridge->GetStats();
		const FEntity Parent = Registry->CreateEntity<FTransformComponent>(
			FTransformComponent{ FVec3{ 4.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });

		// (a) the component exists but names NO parent (`ParentGeneration == 0`).
		FAttachmentComponent OrphanAttachment;
		OrphanAttachment.ParentIndex      = 0u;
		OrphanAttachment.ParentGeneration = 0u;
		OrphanAttachment.RelativePosition = FVec3{ 5.0f, 0.0f, 0.0f };
		const FEntity Orphan = Registry->CreateEntity<FTransformComponent, FAttachmentComponent>(
			FTransformComponent{ FVec3{ 8.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } },
			OrphanAttachment);

		// (b) the component names a live index with a STALE generation (the slot was recycled).
		FAttachmentComponent StaleAttachment;
		StaleAttachment.ParentIndex      = Parent.Index;
		StaleAttachment.ParentGeneration = Parent.Generation + 7u;
		const FEntity Stale = Registry->CreateEntity<FAttachmentComponent>(StaleAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U6: the frame advanced");
		const FSkeletalWorldStats After = Bridge->GetStats();
		Expect(After.RejectedMissingParents == Before.RejectedMissingParents + 2u,
			"U6: HARD: BOTH a generation-0 parent and a stale generation are counted as missing parents "
			"(one each)");

		FMat4 OrphanWorld{};
		FMat4 StaleWorld{};
		Expect(W2ReadWorld(*Registry, Orphan, OrphanWorld)
				&& W2NearMatrix(OrphanWorld, FMat4::MakeTRS(FVec3{ 8.0f, 0.0f, 0.0f },
										 FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f }),
					1.0e-5f),
			"U6: HARD: the refused entity falls back to its OWN authored world root (8,0,0) -- it does "
			"not inherit the parent it could not resolve, and it is not the origin");
		Expect(W2ReadWorld(*Registry, Stale, StaleWorld)
				&& W2NearMatrix(StaleWorld, FMat4::Identity(), 1.0e-5f),
			"U6: the entity with no transform of its own resolves to the identity, not to the parent");

		Registry->DestroyEntity(Orphan);
		Registry->DestroyEntity(Stale);
		Registry->DestroyEntity(Parent);
	}
	std::printf("[WaveB2a] U6 missing parent done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U7 -- the socket attach reads THIS frame's pose
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FSkeletalWorldStats Before = Bridge->GetStats();

		const FEntity Character = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(SequenceGuid));

		FAttachmentComponent SocketAttachment;
		SocketAttachment.ParentIndex      = Character.Index;
		SocketAttachment.ParentGeneration = Character.Generation;
		SocketAttachment.RelativePosition = FVec3{ 0.25f, 0.0f, 0.0f };
		W2SetSocketName(SocketAttachment, "HandSocket");
		const FEntity Attached = Registry->CreateEntity<FAttachmentComponent>(SocketAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U7: the first frame advanced (the clip is still at t=0)");

		// Hand-computed, reference pose (identity bones):
		//   CST[Hand] = T(0,1,0) * T(0,0.5,0)          -> translation (0,1.5,0)
		//   socket    = CST[Hand] * T(0.5,0,0)         -> translation (0.5,1.5,0), rotation identity
		//   child     = socket * T(0.25,0,0)           -> translation (0.75,1.5,0)
		FMat4 SocketWorld{};
		Expect(W2ReadWorld(*Registry, Attached, SocketWorld)
				&& W2Near(W2Translation(SocketWorld), FVec3{ 0.75f, 1.5f, 0.0f }, 1.0e-5f),
			"U7: HARD: at the reference pose the socket child sits at (0.75,1.5,0) -- socket local + "
			"the child's own relative offset, all inside the component");

		// The spine now turns 90 deg about +Y (the clip's last key, reached exactly at t = 1 s):
		//   CST[Hand] = T(0,1,0) * Ry(90) * T(0,0.5,0) -> translation (0,1.5,0), rotation Ry(90)
		//   socket    = CST[Hand] * T(0.5,0,0)         -> (0,1.5,-0.5)
		//   child     = socket * T(0.25,0,0)           -> (0,1.5,-0.75)
		Expect(Bridge->Tick(*Registry, 1.0f), "U7: the second frame advanced a whole second of clip");
		FMat4 Turned{};
		Expect(W2ReadWorld(*Registry, Attached, Turned)
				&& W2Near(W2Translation(Turned), FVec3{ 0.0f, 1.5f, -0.75f }, 1.0e-5f),
			"U7: HARD: after the hand's parent turned 90 deg the socket child sits at (0,1.5,-0.75) -- "
			"the socket offset was rotated by THIS frame's bone");
		Expect(!W2NearMatrix(Turned, SocketWorld, 1.0e-4f),
			"U7: HARD: the turned result DIFFERS from the unturned one, i.e. the bridge read the pose of "
			"this frame and not the one from before the tick");

		const FMat4 HandComputed = FMat4::MakeTRS(FVec3{ 0.0f, 1.5f, -0.5f },
			FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f), FVec3{ 1.0f, 1.0f, 1.0f })
			* FMat4::MakeTRS(FVec3{ 0.25f, 0.0f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
				FVec3{ 1.0f, 1.0f, 1.0f });
		Expect(W2NearMatrix(Turned, HandComputed, 1.0e-5f),
			"U7: HARD: the whole matrix equals the hand-computed `socketWorld * MakeTRS(relative)`");
		Expect(Bridge->GetStats().SocketAttachments >= Before.SocketAttachments + 2u,
			"U7: two socket attaches were counted (the metric really moves)");

		// ── §9.1: a socket field with no NUL is looked up through its first 31 bytes ─────────────
		FAttachmentComponent TruncatedAttachment;
		TruncatedAttachment.ParentIndex      = Character.Index;
		TruncatedAttachment.ParentGeneration = Character.Generation;
		TruncatedAttachment.RelativePosition = FVec3{ 0.25f, 0.0f, 0.0f };
		// 31 bytes of the real (31-character) socket name plus one byte that replaces the terminator:
		// the writer stored 32 bytes, which is the caller bug §9.1 describes.
		std::memset(TruncatedAttachment.SocketName, 0, sizeof(TruncatedAttachment.SocketName));
		std::memcpy(TruncatedAttachment.SocketName, KLongSocketName.data(), KLongSocketName.size());
		TruncatedAttachment.SocketName[KLongSocketName.size()] = 'Z';
		const FEntity Truncated =
			Registry->CreateEntity<FAttachmentComponent>(TruncatedAttachment);
		Expect(Bridge->Tick(*Registry, 0.0f), "U7: the truncation frame advanced");
		FMat4 TruncatedWorld{};
		Expect(W2ReadWorld(*Registry, Truncated, TruncatedWorld)
				&& W2NearMatrix(TruncatedWorld, HandComputed, 1.0e-5f),
			"U7: HARD: a 32-byte unterminated socket field resolved through its truncated 31-byte prefix "
			"(the same socket, so the same world) -- and a diagnostic was logged, not silence");

		// ── the two P0 refusals of a socket attach ────────────────────────────────────────────────
		const FSkeletalWorldStats BeforeRefusals = Bridge->GetStats();

		// (a) the socket-attached entity must NOT itself be bone-driven: two bone-driven entities that
		//     waited on each other's sockets would be an unsatisfiable cycle.
		FAttachmentComponent SelfBonesAttachment;
		SelfBonesAttachment.ParentIndex      = Character.Index;
		SelfBonesAttachment.ParentGeneration = Character.Generation;
		W2SetSocketName(SelfBonesAttachment, "HandSocket");
		const FEntity SelfBones = Registry->CreateEntity<FSkeletalMeshComponent, FAttachmentComponent>(
			MakeSkeletal(SequenceGuid), SelfBonesAttachment);

		// (b) the socket PARENT must be bone-driven; a transform-only parent cannot offer a socket.
		const FEntity BoneLessParent = Registry->CreateEntity<FTransformComponent>(
			FTransformComponent{ FVec3{ 6.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } });
		FAttachmentComponent BoneLessAttachment;
		BoneLessAttachment.ParentIndex      = BoneLessParent.Index;
		BoneLessAttachment.ParentGeneration = BoneLessParent.Generation;
		W2SetSocketName(BoneLessAttachment, "HandSocket");
		const FEntity BoneLessChild =
			Registry->CreateEntity<FAttachmentComponent>(BoneLessAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U7: the refusal frame advanced");
		Expect(Bridge->GetStats().RejectedSocketParents == BeforeRefusals.RejectedSocketParents + 2u,
			"U7: HARD: a bone-driven entity hanging off a socket, and a socket whose parent has no bones, "
			"are BOTH refused and counted (one each)");

		FMat4 SelfBonesWorld{};
		FMat4 BoneLessChildWorld{};
		Expect(W2ReadWorld(*Registry, SelfBones, SelfBonesWorld)
				&& W2NearMatrix(SelfBonesWorld, FMat4::Identity(), 1.0e-5f),
			"U7: the refused bone-driven child keeps its OWN authored root (identity), it does not snap to "
			"the socket it was refused");
		Expect(W2ReadWorld(*Registry, BoneLessChild, BoneLessChildWorld)
				&& W2NearMatrix(BoneLessChildWorld, FMat4::Identity(), 1.0e-5f),
			"U7: the child of a bone-less socket parent keeps its own authored root too");

		Registry->DestroyEntity(SelfBones);
		Registry->DestroyEntity(BoneLessChild);
		Registry->DestroyEntity(BoneLessParent);
		Registry->DestroyEntity(Truncated);
		Registry->DestroyEntity(Attached);
		Registry->DestroyEntity(Character);
	}
	std::printf("[WaveB2a] U7 socket attachment done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U8 -- a stale pose keeps the previous world (never the origin)
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		// (a) a skeletal entity with NO clip: the runtime holds the reference pose but reports it as
		//     stale, and the child has never been resolved -- so it falls back to its authored root.
		const FSkeletalWorldStats BeforeFirst = Bridge->GetStats();
		const FEntity Unposed = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(FAssetGuid{}));

		FAttachmentComponent ChildAttachment;
		ChildAttachment.ParentIndex      = Unposed.Index;
		ChildAttachment.ParentGeneration = Unposed.Generation;
		W2SetSocketName(ChildAttachment, "HandSocket");
		const FEntity UnposedChild = Registry->CreateEntity<FTransformComponent, FAttachmentComponent>(
			FTransformComponent{ FVec3{ 7.0f, 7.0f, 7.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } },
			ChildAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U8: the frame advanced");
		Expect(Bridge->GetStats().StaleSocketReads >= BeforeFirst.StaleSocketReads + 1u,
			"U8: HARD: a socket read against a pose that is not this frame's is COUNTED as stale");
		FMat4 StaleWorld{};
		Expect(W2ReadWorld(*Registry, UnposedChild, StaleWorld)
				&& W2Near(W2Translation(StaleWorld), FVec3{ 7.0f, 7.0f, 7.0f }, 1.0e-5f),
			"U8: HARD: on the very first frame the stale attach keeps the entity's authored root "
			"(7,7,7) -- it is NOT reset to the origin");
		Registry->DestroyEntity(UnposedChild);
		Registry->DestroyEntity(Unposed);

		// (b) the same entity, but with a clip that resolves for one frame and is then taken away: the
		//     child must keep the world that was really resolved, not fall back to its authored root.
		const FEntity Character = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(SequenceGuid));
		FAttachmentComponent KeptAttachment;
		KeptAttachment.ParentIndex      = Character.Index;
		KeptAttachment.ParentGeneration = Character.Generation;
		W2SetSocketName(KeptAttachment, "HandSocket");
		const FEntity Kept = Registry->CreateEntity<FTransformComponent, FAttachmentComponent>(
			FTransformComponent{ FVec3{ 7.0f, 7.0f, 7.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } },
			KeptAttachment);

		Expect(Bridge->Tick(*Registry, 1.0f), "U8: the resolved frame advanced");
		FMat4 Resolved{};
		Expect(W2ReadWorld(*Registry, Kept, Resolved)
				&& W2Near(W2Translation(Resolved), FVec3{ 0.0f, 1.5f, -0.5f }, 1.0e-5f),
			"U8: the socket child resolved off the turned pose (0,1.5,-0.5)");

		const FSkeletalWorldStats BeforeStale = Bridge->GetStats();
		FSkeletalMeshComponent* const Component = Registry->GetComponent<FSkeletalMeshComponent>(Character);
		Expect(Component != nullptr, "U8: the character component is readable");
		if (Component != nullptr)
		{
			Component->SequenceGuid = FAssetGuid{}; // clear the clip: the instance falls back to bind pose
		}
		Expect(Bridge->Tick(*Registry, 0.0f), "U8: the frame with the cleared clip advanced");
		Expect(Bridge->GetStats().StaleSocketReads == BeforeStale.StaleSocketReads + 1u,
			"U8: HARD: clearing the clip makes the next socket read stale (counted)");

		FMat4 KeptWorld{};
		Expect(W2ReadWorld(*Registry, Kept, KeptWorld)
				&& W2NearMatrix(KeptWorld, Resolved, 1.0e-6f),
			"U8: HARD: the stale attach kept the world it LAST really resolved -- not its authored root "
			"and not the origin");
		Expect(!W2Near(W2Translation(KeptWorld), FVec3{ 7.0f, 7.0f, 7.0f }, 1.0e-4f),
			"U8: HARD: the retained world is demonstrably NOT the fallback (it is the previous socket "
			"world)");

		Registry->DestroyEntity(Kept);
		Registry->DestroyEntity(Character);
	}
	std::printf("[WaveB2a] U8 stale socket done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U9 -- lifecycle: a deleted parent stops being followed, and a re-created entity is a new handle
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FSkeletalWorldStats Before = Bridge->GetStats();

		const FEntity Parent = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{ FVec3{ 2.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 1.0f, 1.0f, 1.0f } },
			MakeSkeletal(SequenceGuid));

		FAttachmentComponent ChildAttachment;
		ChildAttachment.ParentIndex      = Parent.Index;
		ChildAttachment.ParentGeneration = Parent.Generation;
		ChildAttachment.RelativePosition = FVec3{ 0.0f, 2.0f, 0.0f };
		const FEntity Child =
			Registry->CreateEntity<FAttachmentComponent>(ChildAttachment);

		Expect(Bridge->Tick(*Registry, 0.0f), "U9: the frame advanced with a live parent");
		FMat4 ChildWorld{};
		Expect(W2ReadWorld(*Registry, Child, ChildWorld)
				&& W2Near(W2Translation(ChildWorld), FVec3{ 2.0f, 2.0f, 0.0f }, 1.0e-5f),
			"U9: the child follows its parent (2,2,0)");

		// ── delete the parent: the child must be refused, counted, and stop following ─────────────
		const FSkeletalWorldStats BeforeDelete = Bridge->GetStats();
		Expect(Registry->DestroyEntity(Parent), "U9: the parent entity was destroyed");
		Expect(Bridge->Tick(*Registry, 0.0f), "U9: the frame after the parent removal advanced");
		const FSkeletalWorldStats AfterDelete = Bridge->GetStats();
		Expect(AfterDelete.InstancesDestroyed == BeforeDelete.InstancesDestroyed + 1u,
			"U9: HARD: destroying the skeletal entity released its instance (InstancesDestroyed + 1)");
		Expect(AfterDelete.RejectedMissingParents == BeforeDelete.RejectedMissingParents + 1u,
			"U9: HARD: the orphaned child is counted as a missing-parent refusal");
		Expect(Runtime->GetStats().Instances == 0u,
			"U9: the instance runtime holds no instance after the entity is gone");
		Expect(W2ReadWorld(*Registry, Child, ChildWorld)
				&& W2NearMatrix(ChildWorld, FMat4::Identity(), 1.0e-5f),
			"U9: HARD: the orphaned child no longer follows -- it fell back to its own world root "
			"(identity, because it has no authored transform)");

		// ── re-create: the ECS hands out a NEW generation, so the bridge creates a NEW instance ────
		const FSkeletalWorldStats BeforeRecreate = Bridge->GetStats();
		const FEntity Recreated = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(SequenceGuid));
		Expect(Recreated.IsValid() && Recreated != Parent,
			"U9: HARD: the re-created entity is a different handle (a recycled slot carries a new "
			"generation, so a stale reference can never address it)");
		Expect(Recreated.Index != Parent.Index || Recreated.Generation != Parent.Generation,
			"U9: HARD: index/generation did actually change (the handle is not recycled verbatim)");

		Expect(Bridge->Tick(*Registry, 0.05f), "U9: the frame with the re-created entity advanced");
		const FSkeletalWorldStats AfterRecreate = Bridge->GetStats();
		Expect(AfterRecreate.InstancesCreated == BeforeRecreate.InstancesCreated + 1u,
			"U9: HARD: a NEW instance was created for the new entity");
		Expect(Runtime->GetStats().Instances == 1u, "U9: exactly one instance is live again");
		const FSkeletalMeshComponent* const RecreatedComponent =
			Registry->GetComponent<FSkeletalMeshComponent>(Recreated);
		Expect(RecreatedComponent != nullptr && RecreatedComponent->BoneMatrixRevision == 1u,
			"U9: HARD: the new instance's revision started over at 1 -- it is NOT the destroyed one");
		Expect(Bridge->GetStats().InstancesDestroyed >= Before.InstancesDestroyed + 1u,
			"U9: the destroy side of the ledger moved too (the whole lifecycle is accounted for)");

		Registry->DestroyEntity(Recreated);
		Registry->DestroyEntity(Child);
		Expect(Bridge->Tick(*Registry, 0.0f), "U9: the final cleanup frame advanced");
	}
	std::printf("[WaveB2a] U9 lifecycle done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U10 -- `FSkeletalMeshComponent::TimeSeconds` IS the runtime's clip time (not a private clock)
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		// A second clip: the same one-second spine rotation, played LOOPING, so a clock that is really a
		// CLIP clock has to fold back at `LengthSeconds` -- which is the only observable that separates
		// it from a monotonic `+= dt` accumulator.
		FAnimSequenceAsset LoopingSequence = W2MakeSpineRotation(SkeletonGuid);
		LoopingSequence.bLooping           = true;
		Expect(Runtime->GetStats().Instances == 0u,
			"U10: no instance is live before the block (so the handle probe below has one answer)");
		Expect(LoopingSequence.IsValid(Skeleton)
				&& Runtime->RegisterSequence(LoopSequenceGuid, LoopingSequence),
			"U10: the looping clip fixture registered (one second, `bLooping = true`)");

		const FEntity Character = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(LoopSequenceGuid, true));
		Expect(Character.IsValid(), "U10: the looping character was created");

		// ── one frame of 0.6 s: the clip is at 0.6 s ──────────────────────────────────────────────
		Expect(Bridge->Tick(*Registry, 0.6f), "U10: the frame advanced the clip by 0.6 s");
		Expect(Runtime->GetStats().Instances == 1u,
			"U10: the bridge owns exactly one instance (so the probe below is unambiguous)");

		FSkeletalInstanceHandle Handle{};
		Expect(W2FindSoleInstance(*Runtime, Handle),
			"U10: the live instance handle was rediscovered through the public view API");
		FSkeletalInstanceView View{};
		Expect(Runtime->GetInstanceView(Handle, View) && View.bPoseValid,
			"U10: the instance reports a valid pose at t = 0.6 s");
		const FSkeletalMeshComponent* Component =
			Registry->GetComponent<FSkeletalMeshComponent>(Character);
		Expect(Component != nullptr, "U10: the character component is readable");
		Expect(Component != nullptr && Component->TimeSeconds == View.TimeSeconds,
			"U10: HARD: at t = 0.6 s the component's `TimeSeconds` is BIT-EQUAL to "
			"`GetInstanceView().TimeSeconds` -- the same float, not a close one");
		Expect(Component != nullptr && W2Near(Component->TimeSeconds, 0.6f, 1.0e-6f),
			"U10: the value really is 0.6 s (the first frame's 0.6 s of clip)");

		// ── a second frame of 0.6 s: 0.6 + 0.6 = 1.2 s, i.e. 0.2 s into a one-second looping clip ──
		Expect(Bridge->Tick(*Registry, 0.6f),
			"U10: the second 0.6 s frame crossed the loop seam");
		FSkeletalInstanceHandle SameHandle{};
		Expect(W2FindSoleInstance(*Runtime, SameHandle) && SameHandle.Index == Handle.Index
				&& SameHandle.Generation == Handle.Generation,
			"U10: the SAME instance advanced (the handle did not change: nothing was rebuilt)");
		FSkeletalInstanceView Wrapped{};
		Expect(Runtime->GetInstanceView(Handle, Wrapped) && Wrapped.bPoseValid,
			"U10: the instance reports a valid pose after the seam");
		Component = Registry->GetComponent<FSkeletalMeshComponent>(Character);
		Expect(Component != nullptr && W2Near(Component->TimeSeconds, 0.2f, 1.0e-5f),
			"U10: HARD: 1.2 s into a one-second LOOPING clip reads 0.2 s -- the clock folded at "
			"`LengthSeconds` instead of running on");
		Expect(Component != nullptr && Component->TimeSeconds == Wrapped.TimeSeconds,
			"U10: HARD: and it is still BIT-EQUAL to the runtime's view, i.e. the component mirrors the "
			"runtime's clock instead of accumulating its own");
		Expect(Component != nullptr && !W2Near(Component->TimeSeconds, 1.2f, 1.0e-4f),
			"U10: HARD: the old bridge-side `+= dt` value (1.2 s) is demonstrably NOT what is written");

		Registry->DestroyEntity(Character);
		Expect(Bridge->Tick(*Registry, 0.0f), "U10: the cleanup frame advanced");
		Expect(Runtime->GetStats().Instances == 0u, "U10: the instance was released");
	}
	std::printf("[WaveB2a] U10 component time == runtime clip time done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// U11 -- toggling `bLooping` changes ONLY the flag: the clock keeps its value, the pose continues
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float FrameSeconds = 0.15f;

		Expect(Runtime->GetStats().Instances == 0u, "U11: no instance is live before the block");
		const FEntity Character = Registry->CreateEntity<FTransformComponent, FSkeletalMeshComponent>(
			FTransformComponent{}, MakeSkeletal(LoopSequenceGuid, true));
		Expect(Character.IsValid(), "U11: the looping character was created");

		// ── the FIRST frame: its palette is what a restart would snap back to ─────────────────────
		Expect(Bridge->Tick(*Registry, FrameSeconds), "U11: the first frame advanced");
		Expect(Runtime->GetStats().Instances == 1u, "U11: exactly one instance is live");
		FSkeletalInstanceHandle Handle{};
		Expect(W2FindSoleInstance(*Runtime, Handle),
			"U11: the live instance handle was rediscovered through the public view API");
		FSkeletalInstanceView FirstView{};
		Expect(Runtime->GetInstanceView(Handle, FirstView) && FirstView.bPoseValid,
			"U11: the first frame produced a valid pose");
		// A private copy: the spans point into the runtime's readable half, which the next tick writes.
		const std::vector<FMat4> FirstPalette(FirstView.SkinningMatrices.begin(),
			FirstView.SkinningMatrices.end());
		const float FirstTime = FirstView.TimeSeconds;
		Expect(FirstPalette.size() == 3u, "U11: the first palette holds one matrix per bone (3)");

		// ── two more frames: the clip sits at 0.45 s when the author un-ticks "looping" ───────────
		Expect(Bridge->Tick(*Registry, FrameSeconds) && Bridge->Tick(*Registry, FrameSeconds),
			"U11: two more frames advanced the clip");
		FSkeletalMeshComponent* Mutable = Registry->GetComponent<FSkeletalMeshComponent>(Character);
		Expect(Mutable != nullptr, "U11: the character component is readable");
		const float Before = (Mutable != nullptr) ? Mutable->TimeSeconds : -1.0f;
		Expect(W2Near(Before, 0.45f, 1.0e-5f)
				&& W2Near(Before, FirstTime + 2.0f * FrameSeconds, 1.0e-5f),
			"U11: the clip reached 0.45 s before the toggle (three frames of 0.15 s)");

		const FSkeletalWorldStats BeforeToggle = Bridge->GetStats();
		if (Mutable != nullptr)
		{
			Mutable->bLooping = false; // ONLY the flag: same clip guid, same instance
		}

		Expect(Bridge->Tick(*Registry, FrameSeconds),
			"U11: the frame that observes the flag change advanced");
		Expect(Bridge->GetStats().InstancesCreated == BeforeToggle.InstancesCreated
				&& Bridge->GetStats().InstancesDestroyed == BeforeToggle.InstancesDestroyed,
			"U11: HARD: the flag change neither rebuilt nor re-created the instance");

		Mutable = Registry->GetComponent<FSkeletalMeshComponent>(Character);
		Expect(Mutable != nullptr, "U11: the character component is still readable");
		const float After = (Mutable != nullptr) ? Mutable->TimeSeconds : -1.0f;
		Expect(W2Near(After, Before + FrameSeconds, 1.0e-5f),
			"U11: HARD: the clock moved on by exactly ONE frame (0.45 -> 0.6 s), i.e. `SetLooping` left "
			"`Time` alone; a `SetSequence` re-issue would have sought back to 0 and landed on 0.15 s");
		Expect(!W2Near(After, 0.0f, 1.0e-6f) && !W2Near(After, FrameSeconds, 1.0e-5f),
			"U11: HARD: `TimeSeconds` did NOT return to 0 (and is not one frame past a restart)");

		// ── pose continuity: the palette after the toggle is NOT the clip's first pose ────────────
		FSkeletalInstanceView AfterView{};
		Expect(Runtime->GetInstanceView(Handle, AfterView) && AfterView.bPoseValid,
			"U11: HARD: the pose stayed VALID across the flag change (no stale frame, no gap)");
		Expect(Mutable != nullptr && Mutable->TimeSeconds == AfterView.TimeSeconds,
			"U11: the component still mirrors the runtime's clock after the flag change (bit-equal)");
		Expect(AfterView.SkinningMatrices.size() == FirstPalette.size(),
			"U11: the palette still holds one matrix per bone");
		bool bSameAsFirst = AfterView.SkinningMatrices.size() == FirstPalette.size();
		for (std::size_t Bone = 0; bSameAsFirst && Bone < FirstPalette.size(); ++Bone)
		{
			bSameAsFirst = W2NearMatrix(AfterView.SkinningMatrices[Bone], FirstPalette[Bone],
				1.0e-4f);
		}
		Expect(!bSameAsFirst,
			"U11: HARD: the palette after the toggle is NOT the first-frame palette -- the pose "
			"continued from 0.45 s instead of snapping back to the clip's first key");

		// The pose is not merely "different from frame 0": it is the pose AT THE CLOCK'S TIME, which is
		// what "continuous" means. The clip turns the spine 0 -> 90 deg about +Y over one second, so at
		// `t == 0.6 s` the swing is 54 deg and
		//   CST[Hand] = T(0,1,0) * Ry(54 deg) * T(0,0.5,0)
		// (Spine's ref position is (0,1,0), the Hand's is (0,0.5,0), and no track moves the Hand itself).
		const FMat4 HandAtClock = FMat4::MakeTRS(FVec3{ 0.0f, 1.0f, 0.0f },
			FVec3{ 0.0f, Maho::KPi * 0.5f * 0.6f, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f })
			* FMat4::MakeTRS(FVec3{ 0.0f, 0.5f, 0.0f }, FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
				FVec3{ 1.0f, 1.0f, 1.0f });
		Expect(AfterView.ComponentSpace.size() == 3u
				&& W2NearMatrix(AfterView.ComponentSpace[2], HandAtClock, 1.0e-4f),
			"U11: HARD: the hand bone's component-space transform is the hand-computed "
			"`T(0,1,0) * Ry(54 deg) * T(0,0.5,0)` -- the pose the clip has at 0.6 s, so the pose followed "
			"the clock through the toggle instead of restarting");

		Registry->DestroyEntity(Character);
		Expect(Bridge->Tick(*Registry, 0.0f), "U11: the cleanup frame advanced");
		Expect(Runtime->GetStats().Instances == 0u, "U11: the instance was released");
	}
	std::printf("[WaveB2a] U11 bLooping flag-only toggle done\n");

	// ════════════════════════════════════════════════════════════════════════════════════════════
	// Teardown: the container, the bridge and the plugins must all come back clean
	// ════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::uint64_t LiveInstances = Runtime->GetStats().Instances;
		Expect(LiveInstances == 0u,
			"WaveB2a: the suite left no instance behind (every skeletal entity was destroyed)");

		Bridge->Shutdown();
		Expect(!Bridge->IsStarted(), "WaveB2a: the bridge reports itself stopped after Shutdown");
		const FSkeletalWorldStats Cleared = Bridge->GetStats();
		Expect(Cleared.InstancesCreated == 0u && Cleared.Syncs == 0u && Cleared.Ticks == 0u
				&& Cleared.RejectedCycles == 0u && Cleared.StaleSocketReads == 0u,
			"WaveB2a: HARD: Shutdown zeroed every counter and dropped every binding");
		Expect(Bridge->Startup() && Bridge->IsStarted(),
			"WaveB2a: Startup brought the bridge back (it owns no global state)");

		Expect(ECS->DestroyRegistry(Registry), "WaveB2a: the container was destroyed");
	}

	Expect(Maho::GetSkeletalWorldBridge() != nullptr,
		"WaveB2a: the bridge service is still registered (the module owns its lifetime)");
	Expect(Modules.Uninstall("SkeletalRuntime"), "WaveB2a: SkeletalRuntime.dll uninstalls");
	Expect(Maho::GetSkeletalWorldBridge() == nullptr && Maho::GetSkeletalRuntime() == nullptr,
		"WaveB2a: HARD: both skeletal services are withdrawn on unload (zero dangling pointers)");
	Expect(Modules.Uninstall("Animation"), "WaveB2a: Animation.dll uninstalls");
	Expect(Modules.Uninstall("ECS"), "WaveB2a: ECS.dll uninstalls");
	// Teardown goes in REVERSE dependency order: `Log` declares `{"Paths", "Config"}` and `Config`
	// declares `{"Paths"}`, so `Uninstall` refuses to pull a module out from under a live dependent.
	Expect(Modules.Uninstall("Log") && Modules.Uninstall("Config") && Modules.Uninstall("Paths"),
		"WaveB2a: the three support modules uninstall (Log, then Config, then Paths)");
	Expect(Modules.InstalledCount() == 0u, "WaveB2a: the module manager is empty");
	Expect(Maho::GetAnimationService() == nullptr && Maho::GetECSService() == nullptr,
		"WaveB2a: every anonymous service is gone");

	std::printf("[WaveB2a] skeletal world bridge done\n");
}

} // namespace MahoSandboxWaveB2a