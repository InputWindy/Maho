/// @file
/// @brief Anonymous `SkeletalRuntime.dll`: the skeletal ASSET bridge into `IAnimationService`, the
///        per-instance double-buffered pose / component-space / palette evaluation, and the socket
///        world-transform query.
///
/// Structure (why it is shaped this way):
///   - **Two registries, one owner each.** This module owns the ASSETS (`FSkeletonAsset` /
///     `FSkeletalMeshAsset` / `FAnimSequenceAsset`, deep-copied, validated by the asset layer's own
///     `IsValid` overloads); the animation service owns the SAMPLING (`SampleSequenceById`) and the
///     pose algebra. Nothing here re-implements a sampler, and nothing here knows an ECS entity.
///   - **Double buffering is the frame gate.** An instance owns `ComponentSpace[2]` and
///     `Skinning[2]`. A tick writes the EDITABLE half and swaps `ReadIndex` only after the whole
///     evaluation succeeded, so a reader either sees the previous complete pose or the new complete
///     pose -- never a half-written one. That is UE's `FlipEditableSpaceBases` +
///     `bHasValidBoneTransform` (`SkinnedMeshComponent.cpp:4732-4773`;
///     `docs/ue_distill/SKELETAL_CHARACTER_SOCKETS_UE56_DISTILL.md` §4.2), and it is why
///     `TryGetSocketTransform` can report staleness instead of silently returning last frame's data.
///   - **The evaluation order is a contract**: sample `[PrevTime, Time)` -> compose component space
///     into the editable half -> multiply by the inverse bind -> swap -> `++FrameNumber` ->
///     `bPoseValid = true`. Any failure leaves `bPoseValid = false`, swaps NOTHING and returns
///     `false`; there is no partially updated instance.
///   - **A refusal is not a fallback.** An unknown socket, a clip from another skeleton, a
///     non-topological bone order and a stale bone-count all answer `false`. UE's three-level silent
///     degradation (socket -> same-named bone -> component transform,
///     `SkinnedMeshComponent.cpp:3368`) is deliberately not reproduced.
///   - **One authoritative matrix path.** `BuildSkinningMatrices` (Animation) IS "compose the full
///     TRS chain, then multiply by the inverse bind" -- so a parent's scale reaches its children and
///     skinning, sockets and any future render submission agree by construction. This file never
///     hand-rolls a second composition.
#include <Animation/IAnimation.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>
#include <StandardAssets/SkeletalAssets.h>

#include "SkeletalWorldBridgeInternal.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using Maho::FAnimSequenceDesc;
using Maho::FAnimSequenceHandle;
using Maho::FAnimSequenceAsset;
using Maho::FAnimTrackAsset;
using Maho::FAssetGuid;
using Maho::FBoneTransform;
using Maho::FMat4;
using Maho::FQuat;
using Maho::FSkeletalInstanceHandle;
using Maho::FSkeletalInstanceView;
using Maho::FSkeletalMeshAsset;
using Maho::FSkeletalRuntimeStats;
using Maho::FSkeletalSectionAsset;
using Maho::FSkeletalVertexAsset;
using Maho::FSkeletalSocketDesc;
using Maho::FSkeletalSocketTransform;
using Maho::FSkeletonAsset;
using Maho::FSkeletonDesc;
using Maho::FSkeletonHandle;
using Maho::FVec3;
using Maho::IAnimationService;
using Maho::KInvalidBoneIndex;
using Maho::KInvalidSequenceId;
using Maho::KMaxBonesPerSkeleton;
using Maho::KInvalidSkeletalBoneIndex;
using Maho::WrapTimeSeconds;

/// @brief One registered skeleton asset plus the ids its registration produced.
struct FStoredSkeleton
{
	FAssetGuid     Guid{};
	FSkeletonAsset Asset{};
	/// @brief The id this module handed to `IAnimationService::RegisterSkeleton` (stable per guid).
	std::uint32_t  SkeletonId = 0;
	FSkeletonHandle Handle{};
};

/// @brief One registered mesh asset (bytes are owned here; the caller may free its copy).
struct FStoredMesh
{
	FAssetGuid        Guid{};
	FSkeletalMeshAsset Asset{};

	/// @brief The FLATTENED vertex array `EvaluateSkinnedVertices` skins (Wave B2b-1).
	///
	/// Built ONCE here, at registration: every section's vertices copied in section order and every
	/// influence's SECTION-LOCAL bone index resolved through that section's `BoneMap` into a GLOBAL
	/// skeleton index. Doing it at registration is what makes the per-frame call a straight
	/// `Animation::SkinMeshCpu` over a flat array -- no per-call remapping, no section walk, and no second
	/// place where the local->global mapping could disagree with the asset.
	///
	/// `Tangent` / `UV0` are deliberately not carried: `FSkinVertex` has no such fields (skinning does not
	/// need them) and this array is a SKINNING input, never a mesh submission.
	std::vector<Maho::FSkinVertex> SkinVertices;

	/// @brief The contiguous UV0 stream `GetMeshDrawData` hands out (Wave B2b-2).
	///
	/// `FSkeletalVertexAsset` is an AoS record (position / normal / tangent / UV0 / influences), so a
	/// `std::span<const FVec2>` over the asset's vertices CANNOT exist: the UVs are strided. This array is
	/// flattened ONCE at registration -- next to the skinning array, for the same reason -- so the render
	/// side asks the runtime for bytes instead of re-walking (and re-copying) someone else's asset.
	std::vector<Maho::FVec2> DrawUV0;

	/// @brief The GPU skinning SOURCE stream (`Animation::FGpuSkinSourceVertex`, 80 B per vertex).
	///
	/// Built at the SAME registration as `SkinVertices`, from the same flat array and the same
	/// section-local -> global bone mapping: `SkinVertices` is the CPU skinner's input (the
	/// `EvaluateSkinnedVertices` reference implementation the tests grade) and this is the GPU kernel's,
	/// so the two can never disagree about a single influence. It is `GpuOnly`-uploaded ONCE by the
	/// consumer and never touched per frame -- a steady-state character costs zero uploads for it.
	///
	/// A mesh whose skeleton needs more than `KGpuSkinMaxBones` (256) bones is REFUSED at registration
	/// (not truncated): the packed 8-bit index cannot name it, and a truncated influence set is a
	/// silently deformed character.
	std::vector<Maho::FGpuSkinSourceVertex> GpuSkinSourceVertices;

	/// @brief The bind-pose tangent stream, parallel to `GpuSkinSourceVertices` (SoA for the pool).
	std::vector<Maho::FVec4> BindTangents;
};

/// @brief Flattens every section's vertices into ONE `Animation::FSkinVertex` array with GLOBAL bone
///        indices (Wave B2b-1's `RegisterMesh` half).
///
/// The sections are the authority on the local->global mapping: `FSkeletalSectionAsset::BoneMap[Local]`
/// is the skeleton bone a vertex's local influence index refers to (`SkeletalMeshTools.cpp:552-560`).
/// A local index outside its own section's `BoneMap` is a corrupt asset -- the asset layer's `IsValid`
/// rejects it today, and this function refuses it independently rather than reading past the map, so the
/// bridge can never be the thing that turns a bad asset into a plausible-looking pose.
///
/// On failure `OutVertices` is left EMPTY: the caller stores nothing, so a refused registration cannot
/// leave a half-built array behind.
[[nodiscard]] bool FlattenSkinVertices(const FSkeletalMeshAsset& Asset,
	std::vector<Maho::FSkinVertex>& OutVertices)
{
	OutVertices.clear();

	// The flat array is indexed by the asset's GLOBAL vertex index (the sections partition it by
	// contract), so it is sized from the asset -- never from a section sum that could silently differ.
	std::vector<Maho::FSkinVertex> Flattened(Asset.Vertices.size());
	std::vector<bool>              bWritten(Asset.Vertices.size(), false);

	for (const FSkeletalSectionAsset& Section : Asset.Sections)
	{
		const std::size_t SectionEnd =
			static_cast<std::size_t>(Section.FirstVertex) + static_cast<std::size_t>(Section.NumVertices);
		if (SectionEnd > Asset.Vertices.size())
		{
			return false; // a section that reaches outside the vertex array
		}
		for (std::size_t Local = 0; Local < Section.NumVertices; ++Local)
		{
			const std::size_t Global = static_cast<std::size_t>(Section.FirstVertex) + Local;
			const FSkeletalVertexAsset& Source = Asset.Vertices[Global];
			Maho::FSkinVertex& Target = Flattened[Global];

			Target.Position = Source.Position;
			Target.Normal   = Source.Normal;
			Target.NumInfluences = Source.NumInfluences;
			if (Target.NumInfluences > Maho::KMaxSkinBoneInfluences)
			{
				return false; // more influences than the frozen ABI slot count
			}
			for (std::uint32_t Influence = 0; Influence < Target.NumInfluences; ++Influence)
			{
				const std::uint32_t LocalBone = Source.Influences[Influence].BoneIndex;
				if (static_cast<std::size_t>(LocalBone) >= Section.BoneMap.size())
				{
					return false; // a LOCAL index that is not in this section's BoneMap
				}
				Target.Influences[Influence].BoneIndex = Section.BoneMap[LocalBone];
				Target.Influences[Influence].Weight    = Source.Influences[Influence].Weight;
			}
			bWritten[Global] = true;
		}
	}

	// Every vertex must belong to exactly one section. A gap would leave a skinning input at the default
	// (position 0, no influence) and draw that vertex at the origin forever, so it is refused here.
	for (const bool bCovered : bWritten)
	{
		if (!bCovered)
		{
			return false;
		}
	}

	OutVertices = std::move(Flattened);
	return true;
}

/// @brief Builds the GPU skinning SOURCE stream of one mesh: the flat skin array in the exact 80 B record
///        the compute kernel reads (`Animation::FGpuSkinSourceVertex`).
///
/// Why it is built HERE and from the ALREADY flattened array: `FlattenSkinVertices` is the one place that
/// resolves a section-local influence index through that section's `BoneMap` into a GLOBAL skeleton index.
/// The GPU layout stores those same global indices, packed as `4 x uint8`, so converting from the flat
/// array is a pure re-pack of values this runtime already validated -- never a second local->global walk
/// that could disagree with the CPU skinner's.
///
/// The ONE extra validation is the packed-index bound: an influence whose global bone index is `>= 256`
/// cannot be expressed by the GPU ABI, and this function REFUSES the mesh instead of clamping it (a
/// clamped influence set is a silently deformed character). `IsGpuSkinSourceVertexRepresentable` is the
/// asset layer's own predicate, so the bound is not re-spelled here.
///
/// @param SkinVertices  The flat array `FlattenSkinVertices` produced (indexed by GLOBAL vertex index).
/// @param OutSourceVertices / OutBindTangents  Cleared on entry; left EMPTY on failure.
[[nodiscard]] bool BuildGpuSkinSourceStream(const FSkeletalMeshAsset& Asset,
	const std::vector<Maho::FSkinVertex>& SkinVertices,
	std::vector<Maho::FGpuSkinSourceVertex>& OutSourceVertices, std::vector<Maho::FVec4>& OutBindTangents)
{
	OutSourceVertices.clear();
	OutBindTangents.clear();
	// The flat skin array and the asset's vertex array address the SAME global indices (that is the
	// contract `FlattenSkinVertices` establishes), so a size disagreement is a corrupt asset, not a mesh
	// with a different vertex count.
	if (SkinVertices.empty() || SkinVertices.size() != Asset.Vertices.size())
	{
		return false;
	}

	std::vector<Maho::FGpuSkinSourceVertex> SourceVertices(SkinVertices.size());
	std::vector<Maho::FVec4> BindTangents(SkinVertices.size(),
		Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });

	for (std::size_t Index = 0; Index < SkinVertices.size(); ++Index)
	{
		if (!Maho::IsGpuSkinSourceVertexRepresentable(SkinVertices[Index]))
		{
			return false; // a weighted influence names a bone the packed 8-bit index cannot address
		}
		// The tangent is the ASSET's own basis (`FSkeletalVertexAsset::Tangent`, `xyz` + handedness `w`):
		// `FSkinVertex` carries no tangent because the CPU golden never skins one, so it is supplied here
		// from the record the mesh was authored with.
		BindTangents[Index]   = Asset.Vertices[Index].Tangent;
		SourceVertices[Index] = Maho::MakeGpuSkinSourceVertex(SkinVertices[Index], BindTangents[Index]);
	}

	OutSourceVertices = std::move(SourceVertices);
	OutBindTangents   = std::move(BindTangents);
	return true;
}

/// @brief One registered sequence asset plus the id its animation-service registration produced.
struct FStoredSequence
{
	FAssetGuid        Guid{};
	FAnimSequenceAsset Asset{};
	/// @brief The id this module handed to `IAnimationService::RegisterSequence`. A tick resolves it
	///        through `FindSequence` every time (a re-registration keeps the id but replaces the
	///        description, so a cached HANDLE could go stale -- an id cannot).
	std::uint32_t SequenceId = 0;
};

/// @brief One live instance. Every buffer is sized from the skeleton at creation and never resized
///        behind its owner's back.
///
/// `EntityKey` and `MeshGuid` are the caller's inputs, recorded verbatim: B1 interprets neither (it
/// knows no ECS and no renderer), and Wave B2 resolves the entity binding and the mesh cache through
/// them instead of asking the caller to repeat them every frame.
struct FInstanceSlot
{
	std::uint32_t Generation = 1;
	bool          bUsed      = false;

	std::uint64_t EntityKey    = 0;
	FAssetGuid    SkeletonGuid{};
	FAssetGuid    MeshGuid{};
	FSkeletonHandle Skeleton{};
	std::uint32_t BoneCount    = 0;

	/// @brief The local pose the sampler writes (parent-relative TRS).
	std::vector<FBoneTransform> LocalPose;
	/// @brief `ComponentSpace[0]` / `[1]`: readable / editable component-space transforms.
	std::vector<FMat4>          ComponentSpace[2];
	/// @brief `Skinning[0]` / `[1]`: readable / editable `CST * InverseBind`.
	std::vector<FMat4>          Skinning[2];
	std::uint32_t               ReadIndex          = 0;
	std::uint32_t               BoneMatrixRevision = 0;
	std::uint64_t               FrameNumber        = 0;
	bool                        bPoseValid         = false;

	std::uint32_t SequenceId = KInvalidSequenceId;
	bool          bLooping   = true;
	/// @brief The clip time the NEXT window starts at (the half-open window is `[Time, Time + dt)`).
	float         Time       = 0.0f;
	/// @brief Start of the window the last SUCCESSFUL tick evaluated -- the same value
	///        `FAnimSampleOutput::PrevTimeSeconds` reports, recorded here so a diagnostic can tell
	///        which window produced the readable pose without keeping the sample output alive.
	float         PrevTime   = 0.0f;
	float         PlayRate   = 1.0f;

	FMat4 ComponentToWorld = FMat4::Identity();
};

/// @brief `Generation + 1`, skipping 0 (0 is the invalid-handle sentinel), wrapping to 1.
[[nodiscard]] std::uint32_t NextGeneration(std::uint32_t Current) noexcept
{
	return (Current >= 0xFFFFFFFFu) ? 1u : (Current + 1u);
}

/// @brief `true` when every parent index is strictly smaller than its child.
///
/// The animation layer evaluates a flat local pose in ONE forward pass
/// (`ComposeComponentSpaceMatrices`, `AnimationTypes.h`), which is exactly UE's guarantee that a
/// `FReferenceSkeleton` lists a parent before its children. `FSkeletonAsset::IsValid` does not
/// enforce it (the Wave A builder walks parent chains explicitly), so the BRIDGE does: a skeleton
/// that cannot be evaluated in one pass is refused here, loudly, instead of being silently
/// mis-posed frame after frame.
[[nodiscard]] bool IsTopologicalBoneOrder(const FSkeletonAsset& Skeleton) noexcept
{
	for (std::size_t Bone = 0; Bone < Skeleton.Bones.size(); ++Bone)
	{
		const std::uint32_t Parent = Skeleton.Bones[Bone].ParentIndex;
		if (Parent != KInvalidSkeletalBoneIndex && Parent >= Bone)
		{
			return false;
		}
	}
	return true;
}

/// @brief The anonymous `SkeletalRuntime` module: `IModule` + `ISkeletalRuntime`.
class FSkeletalRuntimeModule final
	: public Maho::IModule
	, public Maho::ISkeletalRuntime
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ISkeletalRuntime lifecycle ────────────────────────────────────────────────────────────
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override;

	// ── assets ────────────────────────────────────────────────────────────────────────────────
	bool RegisterSkeleton(const FAssetGuid& Guid, const FSkeletonAsset& Asset) override;
	bool RegisterMesh(const FAssetGuid& Guid, const FSkeletalMeshAsset& Asset) override;
	bool RegisterSequence(const FAssetGuid& Guid, const FAnimSequenceAsset& Asset) override;
	[[nodiscard]] bool HasSkeleton(const FAssetGuid& Guid) const noexcept override;
	[[nodiscard]] bool HasMesh(const FAssetGuid& Guid) const noexcept override;
	[[nodiscard]] bool HasSequence(const FAssetGuid& Guid) const noexcept override;

	// ── instances ─────────────────────────────────────────────────────────────────────────────
	FSkeletalInstanceHandle CreateInstance(std::uint64_t EntityKey, const FAssetGuid& SkeletonGuid,
		const FAssetGuid& MeshGuid) override;
	void DestroyInstance(FSkeletalInstanceHandle Instance) override;
	bool SetSequence(FSkeletalInstanceHandle Instance, const FAssetGuid& SequenceGuid,
		bool bLooping, float StartTimeSeconds) override;
	bool SetPlayRate(FSkeletalInstanceHandle Instance, float PlayRate) override;
	bool SetComponentToWorld(FSkeletalInstanceHandle Instance,
		const FMat4& ComponentToWorld) override;

	// ── evaluation ────────────────────────────────────────────────────────────────────────────
	bool Tick(float DeltaSeconds) override;
	bool TickInstance(FSkeletalInstanceHandle Instance, float DeltaSeconds) override;

	// ── sockets / views / diagnostics ─────────────────────────────────────────────────────────
	bool TryGetSocketTransform(FSkeletalInstanceHandle Instance, std::string_view SocketName,
		Maho::ESkeletalSpaceType Space, FMat4& OutTransform, bool& bOutStale) const override;
	[[nodiscard]] bool GetInstanceView(FSkeletalInstanceHandle Instance,
		FSkeletalInstanceView& OutView) const override;
	[[nodiscard]] FSkeletalRuntimeStats GetStats() const noexcept override;

	// ── looping (appended at the END of the vtable; see `ISkeletalRuntime::SetLooping`) ─────────
	bool SetLooping(FSkeletalInstanceHandle Instance, bool bLooping) override;

	// ── the CPU producer of a DYNAMIC skinned mesh (appended AFTER `SetLooping`; see the interface) ────
	bool EvaluateSkinnedVertices(FSkeletalInstanceHandle Instance, std::span<FVec3> OutPositions,
		std::span<FVec3> OutNormals, bool& bOutStale) const override;

	// ── the STATIC draw data of that mesh (appended AFTER `EvaluateSkinnedVertices`) ──────────────────
	bool GetMeshDrawData(FSkeletalInstanceHandle Instance,
		Maho::ISkeletalRuntime::FSkeletalMeshDrawData& Out) const override;

private:
	// ── helpers (all assume the lock is held) ──────────────────────────────────────────────────
	[[nodiscard]] FStoredSkeleton* SkeletonByGuidUnlocked(const FAssetGuid& Guid) noexcept;
	[[nodiscard]] const FStoredSkeleton* SkeletonByGuidUnlocked(const FAssetGuid& Guid) const noexcept;
	[[nodiscard]] const FStoredMesh* MeshByGuidUnlocked(const FAssetGuid& Guid) const noexcept;
	[[nodiscard]] const FStoredSequence* SequenceByGuidUnlocked(const FAssetGuid& Guid) const noexcept;

	[[nodiscard]] FInstanceSlot* InstanceAtUnlocked(FSkeletalInstanceHandle Instance) noexcept;
	[[nodiscard]] const FInstanceSlot* InstanceAtUnlocked(
		FSkeletalInstanceHandle Instance) const noexcept;

	/// @brief Drops every asset registration this module made in the animation service and clears
	///        every table. Called by `Shutdown` (and never by a tick).
	void ClearUnlocked();

	/// @brief `true` when the editable half of `Slot` can be evaluated for `NumBones` bones.
	[[nodiscard]] static bool HasEvaluableBuffers(const FInstanceSlot& Slot,
		std::uint32_t NumBones) noexcept;

	mutable std::shared_mutex Mutex;
	bool                        bStarted = false;

	/// @brief The ECS-side half (Wave B2a). It lives in THIS DLL and in THIS module's lifetime because it
	///        is the only consumer of the instance handles: creating it next to the instance tables is what
	///        makes "one DLL, one authority over instance identity" true. `nullptr` when the service
	///        registry refused it, in which case the module refuses to start at all.
	Maho::ISkeletalWorldBridge* WorldBridge = nullptr;

	std::vector<FStoredSkeleton> Skeletons;
	std::vector<FStoredMesh>     Meshes;
	std::vector<FStoredSequence> Sequences;

	std::vector<FInstanceSlot> Instances;
	std::vector<std::uint32_t> FreeInstanceSlots;
	/// @brief Live slot indices in CREATION order (a recycled index must not reorder a tick).
	std::vector<std::uint32_t> CreationOrder;

	std::uint32_t NextSkeletonId = 1;
	std::uint32_t NextSequenceId = 1;

	mutable FSkeletalRuntimeStats Stats{};
};

// ── helpers ─────────────────────────────────────────────────────────────────────────────────────

FStoredSkeleton* FSkeletalRuntimeModule::SkeletonByGuidUnlocked(const FAssetGuid& Guid) noexcept
{
	for (FStoredSkeleton& Stored : Skeletons)
	{
		if (Stored.Guid == Guid)
		{
			return &Stored;
		}
	}
	return nullptr;
}

const FStoredSkeleton* FSkeletalRuntimeModule::SkeletonByGuidUnlocked(
	const FAssetGuid& Guid) const noexcept
{
	return const_cast<FSkeletalRuntimeModule*>(this)->SkeletonByGuidUnlocked(Guid);
}

const FStoredMesh* FSkeletalRuntimeModule::MeshByGuidUnlocked(const FAssetGuid& Guid) const noexcept
{
	for (const FStoredMesh& Stored : Meshes)
	{
		if (Stored.Guid == Guid)
		{
			return &Stored;
		}
	}
	return nullptr;
}

const FStoredSequence* FSkeletalRuntimeModule::SequenceByGuidUnlocked(
	const FAssetGuid& Guid) const noexcept
{
	for (const FStoredSequence& Stored : Sequences)
	{
		if (Stored.Guid == Guid)
		{
			return &Stored;
		}
	}
	return nullptr;
}

FInstanceSlot* FSkeletalRuntimeModule::InstanceAtUnlocked(FSkeletalInstanceHandle Instance) noexcept
{
	if (!Instance.IsValid() || Instance.Index > Instances.size())
	{
		return nullptr;
	}
	FInstanceSlot& Slot = Instances[Instance.Index - 1u];
	if (!Slot.bUsed || Slot.Generation != Instance.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

const FInstanceSlot* FSkeletalRuntimeModule::InstanceAtUnlocked(
	FSkeletalInstanceHandle Instance) const noexcept
{
	return const_cast<FSkeletalRuntimeModule*>(this)->InstanceAtUnlocked(Instance);
}

bool FSkeletalRuntimeModule::HasEvaluableBuffers(const FInstanceSlot& Slot,
	std::uint32_t NumBones) noexcept
{
	return NumBones != 0u && Slot.BoneCount == NumBones
		&& Slot.LocalPose.size() == NumBones
		&& Slot.ComponentSpace[0].size() == NumBones && Slot.ComponentSpace[1].size() == NumBones
		&& Slot.Skinning[0].size() == NumBones && Slot.Skinning[1].size() == NumBones;
}

void FSkeletalRuntimeModule::ClearUnlocked()
{
	// The animation service outlives this module, so every registration this module made is withdrawn
	// here: a later `Startup` must not inherit (or leak) skeleton / sequence slots.
	if (IAnimationService* Anim = Maho::GetAnimationService())
	{
		for (const FStoredSequence& Stored : Sequences)
		{
			if (Stored.SequenceId != KInvalidSequenceId)
			{
				(void)Anim->UnregisterSequence(Stored.SequenceId);
			}
		}
		for (const FStoredSkeleton& Stored : Skeletons)
		{
			if (Stored.SkeletonId != 0u)
			{
				(void)Anim->UnregisterSkeleton(Stored.SkeletonId);
			}
		}
	}

	Skeletons.clear();
	Meshes.clear();
	Sequences.clear();
	Instances.clear();
	FreeInstanceSlots.clear();
	CreationOrder.clear();
	NextSkeletonId = 1;
	NextSequenceId = 1;
	Stats          = FSkeletalRuntimeStats{};
}

// ── IModule ─────────────────────────────────────────────────────────────────────────────────────

bool FSkeletalRuntimeModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetSkeletalRuntime() != nullptr)
	{
		MAHO_LOG_ERROR("SkeletalRuntime",
			"an ISkeletalRuntime is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::ISkeletalRuntime>(this))
	{
		MAHO_LOG_ERROR("SkeletalRuntime",
			"the ISkeletalRuntime slot was rejected by the service registry");
		return false;
	}
	Startup();

	// ── the ECS-side half (Wave B2a) ─────────────────────────────────────────────────────────────
	// A separate service object, not more virtuals on `ISkeletalRuntime`: the runtime stays entity-blind
	// (B1's whole point), while the bridge needs `IECSRegistry`. Both live in this DLL, so the bridge can
	// only ever address instance handles this module created.
	WorldBridge = Maho::CreateSkeletalWorldBridgeInternal();
	if (WorldBridge == nullptr
		|| !Context.Services.Register<Maho::ISkeletalWorldBridge>(WorldBridge)
		|| !WorldBridge->Startup())
	{
		MAHO_LOG_ERROR("SkeletalRuntime",
			"the ISkeletalWorldBridge slot was rejected: refusing to install a runtime whose instances no "
			"world could drive");
		if (WorldBridge != nullptr)
		{
			(void)Context.Services.Unregister<Maho::ISkeletalWorldBridge>(WorldBridge);
			delete WorldBridge;
			WorldBridge = nullptr;
		}
		(void)Context.Services.Unregister<Maho::ISkeletalRuntime>(this);
		Shutdown();
		return false;
	}

	MAHO_LOG_INFO("SkeletalRuntime",
		"skeletal instance runtime installed (asset bridge + pose/palette double buffer + sockets), plus "
		"the ECS world bridge (hierarchy + socket attach + write-back)");
	return true;
}

void FSkeletalRuntimeModule::Shutdown(Maho::FModuleContext& Context)
{
	// The bridge goes first and while `ISkeletalRuntime` is STILL registered: its `Shutdown` releases every
	// instance it created through that service, so unregistering the runtime first would turn the release
	// into a no-op and leak the instances until the process ends.
	if (WorldBridge != nullptr)
	{
		(void)Context.Services.Unregister<Maho::ISkeletalWorldBridge>(WorldBridge);
		WorldBridge->Shutdown();
		delete WorldBridge;
		WorldBridge = nullptr;
	}

	(void)Context.Services.Unregister<Maho::ISkeletalRuntime>(this);
	Shutdown();
	MAHO_LOG_INFO("SkeletalRuntime", "skeletal runtime shut down (instances and assets released)");
}

// ── lifecycle ───────────────────────────────────────────────────────────────────────────────────

bool FSkeletalRuntimeModule::Startup()
{
	const std::unique_lock Lock(Mutex);
	if (bStarted)
	{
		return true;
	}
	ClearUnlocked();
	bStarted = true;
	return true;
}

void FSkeletalRuntimeModule::Shutdown()
{
	const std::unique_lock Lock(Mutex);
	ClearUnlocked();
	bStarted = false;
}

bool FSkeletalRuntimeModule::IsStarted() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return bStarted;
}

// ── asset bridge ────────────────────────────────────────────────────────────────────────────────

bool FSkeletalRuntimeModule::RegisterSkeleton(const FAssetGuid& Guid, const FSkeletonAsset& Asset)
{
	if (!Guid.IsValid() || !Asset.IsValid())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}
	IAnimationService* Anim = Maho::GetAnimationService();
	if (Anim == nullptr)
	{
		MAHO_LOG_ERROR("SkeletalRuntime",
			"RegisterSkeleton refused: no IAnimationService is installed");
		return false;
	}
	if (!IsTopologicalBoneOrder(Asset))
	{
		MAHO_LOG_ERROR("SkeletalRuntime",
			"RegisterSkeleton refused '%llu:%llu': the bone order is not topological (a parent must "
			"come before its children, which is what the animation layer's one-pass pose evaluation "
			"requires)",
			static_cast<unsigned long long>(Guid.High), static_cast<unsigned long long>(Guid.Low));
		return false;
	}

	// ── bridge the asset into the SoA description the animation layer consumes ────────────────
	// Views into `Asset` are legal here only for the duration of the call: `RegisterSkeleton`
	// deep-copies every span (the description is documented as borrowed).
	const std::size_t BoneCount = Asset.Bones.size();
	std::vector<FVec3>         Positions(BoneCount);
	std::vector<FQuat>         Rotations(BoneCount);
	std::vector<FVec3>         Scales(BoneCount);
	std::vector<std::uint32_t> Parents(BoneCount);
	std::vector<std::string_view> BoneNames(BoneCount);
	std::vector<FSkeletalSocketDesc> Sockets(Asset.Sockets.size());

	for (std::size_t Bone = 0; Bone < BoneCount; ++Bone)
	{
		const Maho::FSkeletalBoneAsset& Entry = Asset.Bones[Bone];
		Positions[Bone] = Entry.RefPosition;
		Rotations[Bone] = Entry.RefRotation.Normalized();
		Scales[Bone]    = Entry.RefScale;
		Parents[Bone]   = (Entry.ParentIndex == KInvalidSkeletalBoneIndex)
			? KInvalidBoneIndex
			: Entry.ParentIndex;
		BoneNames[Bone] = Entry.Name;
	}

	// The inverse-bind table is passed through VERBATIM, including the empty case: an empty table is
	// `FSkeletonDesc`'s documented "the palette IS the component-space transform" mode, and deriving a
	// bind-pose-relative table here would silently change what a caller's palette means. Real assets
	// always carry the table anyway -- `BuildSkeletonAsset` derives it from the ref pose
	// (`SkeletalMesh.cpp:2852-2877`), which is where the distill report's "generator" item lives.
	const std::span<const FMat4> InverseBinds = Asset.InverseBindMatrices;

	for (std::size_t Socket = 0; Socket < Asset.Sockets.size(); ++Socket)
	{
		const Maho::FSkeletalSocketAsset& Source = Asset.Sockets[Socket];
		FSkeletalSocketDesc& Target = Sockets[Socket];
		Target.Name                  = Source.Name;
		Target.BoneName              = Source.BoneName;
		Target.RelativeLocation      = Source.RelativeLocation;
		Target.RelativeRotation      = Source.RelativeRotation.Normalized();
		Target.RelativeScale         = Source.RelativeScale;
		Target.bForceAlwaysAnimated  = Source.bForceAlwaysAnimated;
	}

	FSkeletonDesc Desc;
	Desc.RefPosePositions    = Positions;
	Desc.RefPoseRotations    = Rotations;
	Desc.RefPoseScales       = Scales;
	Desc.ParentIndices       = Parents;
	Desc.InverseBindMatrices = InverseBinds;
	Desc.BoneNames           = BoneNames;
	Desc.Sockets             = Sockets;

	// A re-registration of the same guid keeps its animation-service id, so a handle a caller already
	// holds keeps resolving (the service replaces a slot in place and keeps its generation).
	FStoredSkeleton* Existing = SkeletonByGuidUnlocked(Guid);
	const std::uint32_t SkeletonId =
		(Existing != nullptr) ? Existing->SkeletonId : NextSkeletonId;

	const FSkeletonHandle Handle = Anim->RegisterSkeleton(SkeletonId, Desc);
	if (!Handle.IsValid())
	{
		return false;
	}

	FStoredSkeleton Stored;
	Stored.Guid       = Guid;
	Stored.Asset      = Asset;
	Stored.SkeletonId = SkeletonId;
	Stored.Handle     = Handle;

	if (Existing != nullptr)
	{
		*Existing = std::move(Stored);
	}
	else
	{
		++NextSkeletonId;
		Skeletons.push_back(std::move(Stored));
	}
	Stats.Skeletons = Skeletons.size();
	return true;
}

bool FSkeletalRuntimeModule::RegisterMesh(const FAssetGuid& Guid, const FSkeletalMeshAsset& Asset)
{
	if (!Guid.IsValid() || !Asset.IsValid())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}
	// A mesh without its skeleton cannot be validated: every `BoneMap` entry must be a real bone.
	// The contract is therefore "register the skeleton first", and the failure is explicit.
	const FStoredSkeleton* Skeleton = SkeletonByGuidUnlocked(Asset.SkeletonGuid);
	if (Skeleton == nullptr || !Asset.IsValid(Skeleton->Asset))
	{
		return false;
	}

	// The bridge's OWN half of the registration: flatten every section's vertices into one skinning array
	// with GLOBAL bone indices. It runs BEFORE anything is stored, so a refused flatten (a local index
	// outside its section's BoneMap) leaves the registry exactly as it was -- there is no half-registered
	// mesh whose asset validates but whose skinning array does not.
	std::vector<Maho::FSkinVertex> SkinVertices;
	if (!FlattenSkinVertices(Asset, SkinVertices) || SkinVertices.empty())
	{
		return false;
	}

	// The RENDER-side view of the same asset: the UV stream as ONE contiguous array (see
	// `FStoredMesh::DrawUV0`). Built here, from the same validated asset, so the spans `GetMeshDrawData`
	// publishes can never describe a different vertex count than the skinning input it is drawn with.
	std::vector<Maho::FVec2> DrawUV0(Asset.Vertices.size());
	for (std::size_t Index = 0; Index < Asset.Vertices.size(); ++Index)
	{
		DrawUV0[Index] = Asset.Vertices[Index].UV0;
	}

	// The GPU skinning SOURCE stream (Wave B2b / W4): the SAME flat vertex array, re-packed into the 80 B
	// record the compute kernel reads. Built here -- validation included -- so a mesh whose skeleton the
	// packed 8-bit bone index cannot express is REFUSED at registration instead of being skinned wrong
	// every frame of its life.
	std::vector<Maho::FGpuSkinSourceVertex> GpuSkinSourceVertices;
	std::vector<Maho::FVec4>                BindTangents;
	if (!BuildGpuSkinSourceStream(Asset, SkinVertices, GpuSkinSourceVertices, BindTangents))
	{
		return false;
	}

	for (FStoredMesh& Stored : Meshes)
	{
		if (Stored.Guid == Guid)
		{
			Stored.Asset                  = Asset;
			Stored.SkinVertices           = std::move(SkinVertices);
			Stored.DrawUV0                = std::move(DrawUV0);
			Stored.GpuSkinSourceVertices  = std::move(GpuSkinSourceVertices);
			Stored.BindTangents           = std::move(BindTangents);
			return true;
		}
	}

	FStoredMesh Stored;
	Stored.Guid                  = Guid;
	Stored.Asset                 = Asset;
	Stored.SkinVertices          = std::move(SkinVertices);
	Stored.DrawUV0               = std::move(DrawUV0);
	Stored.GpuSkinSourceVertices = std::move(GpuSkinSourceVertices);
	Stored.BindTangents          = std::move(BindTangents);
	Meshes.push_back(std::move(Stored));
	Stats.Meshes = Meshes.size();
	return true;
}

bool FSkeletalRuntimeModule::RegisterSequence(const FAssetGuid& Guid,
	const FAnimSequenceAsset& Asset)
{
	if (!Guid.IsValid() || !Asset.IsValid())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}
	const FStoredSkeleton* Skeleton = SkeletonByGuidUnlocked(Asset.SkeletonGuid);
	if (Skeleton == nullptr || !Asset.IsValid(Skeleton->Asset))
	{
		return false;
	}
	IAnimationService* Anim = Maho::GetAnimationService();
	if (Anim == nullptr)
	{
		return false;
	}

	// Flatten every key into ONE contiguous array and let the per-track spans point into it. The exact
	// capacity is reserved first, so no `reserve` invalidates a span that was already taken.
	std::size_t TotalKeys = 0;
	for (const FAnimTrackAsset& Track : Asset.Tracks)
	{
		TotalKeys += Track.Keys.size();
	}
	std::vector<Maho::FBoneKeyframe> Keys;
	Keys.reserve(TotalKeys);
	std::vector<Maho::FBoneTrackDesc> Tracks;
	Tracks.reserve(Asset.Tracks.size());
	for (const FAnimTrackAsset& Track : Asset.Tracks)
	{
		const std::size_t Begin = Keys.size();
		for (const Maho::FAnimKeyAsset& Key : Track.Keys)
		{
			Keys.push_back(Maho::FBoneKeyframe{ Key.Time, Key.Position, Key.Rotation.Normalized(),
				Key.Scale });
		}
		Tracks.push_back(Maho::FBoneTrackDesc{ Track.BoneIndex,
			std::span<const Maho::FBoneKeyframe>(Keys.data() + Begin, Track.Keys.size()) });
	}

	// Notify names are copied into the owned pool, and the views are taken AFTER it is final.
	std::vector<std::string> NotifyNames;
	NotifyNames.reserve(Asset.Notifies.size());
	for (const Maho::FAnimNotifyAsset& Notify : Asset.Notifies)
	{
		NotifyNames.push_back(Notify.Name);
	}
	std::vector<Maho::FAnimNotifyEvent> Notifies;
	Notifies.reserve(Asset.Notifies.size());
	for (std::size_t Index = 0; Index < Asset.Notifies.size(); ++Index)
	{
		Notifies.push_back(Maho::FAnimNotifyEvent{ Asset.Notifies[Index].Time,
			Asset.Notifies[Index].Duration, NotifyNames[Index], Asset.Notifies[Index].TagId });
	}

	FStoredSequence* Existing = nullptr;
	for (FStoredSequence& Stored : Sequences)
	{
		if (Stored.Guid == Guid)
		{
			Existing = &Stored;
			break;
		}
	}
	const std::uint32_t SequenceId = (Existing != nullptr) ? Existing->SequenceId : NextSequenceId;

	FAnimSequenceDesc Desc;
	Desc.SequenceId         = SequenceId;
	Desc.Skeleton           = Skeleton->Handle;
	Desc.LengthSeconds      = Asset.LengthSeconds;
	Desc.bLooping           = Asset.bLooping;
	Desc.bExtractRootMotion = Asset.bExtractRootMotion;
	Desc.RootBoneIndex      = Asset.RootBoneIndex;
	Desc.BoneTracks         = Tracks;
	Desc.Notifies           = Notifies;

	const FAnimSequenceHandle Handle = Anim->RegisterSequence(Desc);
	if (!Handle.IsValid())
	{
		return false;
	}

	FStoredSequence Stored;
	Stored.Guid       = Guid;
	Stored.Asset      = Asset;
	Stored.SequenceId = SequenceId;

	if (Existing != nullptr)
	{
		*Existing = std::move(Stored);
	}
	else
	{
		++NextSequenceId;
		Sequences.push_back(std::move(Stored));
	}
	Stats.Sequences = Sequences.size();
	return true;
}

bool FSkeletalRuntimeModule::HasSkeleton(const FAssetGuid& Guid) const noexcept
{
	const std::shared_lock Lock(Mutex);
	return SkeletonByGuidUnlocked(Guid) != nullptr;
}

bool FSkeletalRuntimeModule::HasMesh(const FAssetGuid& Guid) const noexcept
{
	const std::shared_lock Lock(Mutex);
	return MeshByGuidUnlocked(Guid) != nullptr;
}

bool FSkeletalRuntimeModule::HasSequence(const FAssetGuid& Guid) const noexcept
{
	const std::shared_lock Lock(Mutex);
	return SequenceByGuidUnlocked(Guid) != nullptr;
}

// ── instances ───────────────────────────────────────────────────────────────────────────────────

FSkeletalInstanceHandle FSkeletalRuntimeModule::CreateInstance(std::uint64_t EntityKey,
	const FAssetGuid& SkeletonGuid, const FAssetGuid& MeshGuid)
{
	const std::unique_lock Lock(Mutex);
	if (!bStarted || !SkeletonGuid.IsValid())
	{
		return FSkeletalInstanceHandle{};
	}
	const FStoredSkeleton* Skeleton = SkeletonByGuidUnlocked(SkeletonGuid);
	if (Skeleton == nullptr)
	{
		return FSkeletalInstanceHandle{};
	}
	// A mesh is OPTIONAL (`MeshGuid == {0, 0}` means "pose evaluation only"), but a MESH THAT WAS
	// NAMED must exist and must belong to the same skeleton -- a mismatched pair is a caller bug and
	// is refused, not repaired by ignoring the mesh.
	if (MeshGuid.IsValid())
	{
		const FStoredMesh* Mesh = MeshByGuidUnlocked(MeshGuid);
		if (Mesh == nullptr || !(Mesh->Asset.SkeletonGuid == SkeletonGuid))
		{
			return FSkeletalInstanceHandle{};
		}
	}
	IAnimationService* Anim = Maho::GetAnimationService();
	if (Anim == nullptr)
	{
		return FSkeletalInstanceHandle{};
	}

	const std::uint32_t BoneCount = Anim->GetBoneCount(Skeleton->Handle);
	if (!(BoneCount > 0u) || BoneCount > KMaxBonesPerSkeleton
		|| BoneCount != Skeleton->Asset.Bones.size())
	{
		return FSkeletalInstanceHandle{};
	}

	FInstanceSlot Worker;
	Worker.BoneCount = BoneCount;
	Worker.LocalPose.resize(BoneCount);
	Worker.ComponentSpace[0].assign(BoneCount, FMat4::Identity());
	Worker.ComponentSpace[1].assign(BoneCount, FMat4::Identity());
	Worker.Skinning[0].assign(BoneCount, FMat4::Identity());
	Worker.Skinning[1].assign(BoneCount, FMat4::Identity());

	// The pose starts from the reference pose -- "an acquired pose is the bind pose" is the same rule
	// `AcquirePose` follows in the animation service, so a stale read before the first tick is the ref
	// pose rather than a zero matrix (bPoseValid is still false and says so).
	if (!Anim->GetRefPose(Skeleton->Handle, Worker.LocalPose))
	{
		return FSkeletalInstanceHandle{};
	}
	const FSkeletonDesc* const Desc = Anim->GetSkeletonDesc(Skeleton->Handle);
	if (Desc == nullptr
		|| !Maho::BuildSkinningMatrices(*Desc, Worker.LocalPose, Worker.Skinning[0],
			Worker.ComponentSpace[0]))
	{
		return FSkeletalInstanceHandle{};
	}

	Worker.EntityKey      = EntityKey;
	Worker.SkeletonGuid   = SkeletonGuid;
	Worker.MeshGuid       = MeshGuid;
	Worker.Skeleton       = Skeleton->Handle;
	Worker.ReadIndex      = 0;
	Worker.FrameNumber    = 0;
	Worker.bPoseValid     = false;
	Worker.SequenceId     = KInvalidSequenceId;
	Worker.bLooping       = true;
	Worker.Time           = 0.0f;
	Worker.PrevTime       = 0.0f;
	Worker.PlayRate       = 1.0f;
	Worker.ComponentToWorld = FMat4::Identity();

	std::uint32_t SlotIndex = 0;
	if (!FreeInstanceSlots.empty())
	{
		SlotIndex = FreeInstanceSlots.back();
		FreeInstanceSlots.pop_back();
	}
	else
	{
		Instances.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Instances.size() - 1u);
	}

	FInstanceSlot& Slot = Instances[SlotIndex];
	Worker.Generation   = NextGeneration(Slot.Generation);
	Slot                = std::move(Worker);
	Slot.bUsed          = true;

	CreationOrder.push_back(SlotIndex);
	Stats.Instances = CreationOrder.size();

	return FSkeletalInstanceHandle{ SlotIndex + 1u, Slot.Generation };
}

void FSkeletalRuntimeModule::DestroyInstance(FSkeletalInstanceHandle Instance)
{
	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return;
	}

	// The generation bump is what makes the old handle permanently invalid: a later `CreateInstance`
	// that reuses this slot must never be reachable through the destroyed handle.
	const std::uint32_t SlotIndex = Instance.Index - 1u;
	Slot->bUsed                   = false;
	Slot->bPoseValid              = false;
	Slot->Generation              = NextGeneration(Slot->Generation);
	Slot->LocalPose.clear();
	Slot->ComponentSpace[0].clear();
	Slot->ComponentSpace[1].clear();
	Slot->Skinning[0].clear();
	Slot->Skinning[1].clear();

	for (std::size_t Order = 0; Order < CreationOrder.size(); ++Order)
	{
		if (CreationOrder[Order] == SlotIndex)
		{
			CreationOrder.erase(CreationOrder.begin() + static_cast<std::ptrdiff_t>(Order));
			break;
		}
	}
	FreeInstanceSlots.push_back(SlotIndex);
	Stats.Instances = CreationOrder.size();
}

bool FSkeletalRuntimeModule::SetSequence(FSkeletalInstanceHandle Instance,
	const FAssetGuid& SequenceGuid, bool bLooping, float StartTimeSeconds)
{
	if (!std::isfinite(StartTimeSeconds))
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	const FStoredSequence* Sequence = SequenceByGuidUnlocked(SequenceGuid);
	if (Sequence == nullptr)
	{
		return false;
	}
	// A clip baked against another skeleton addresses different bones; playing it would produce a
	// silently wrong pose, so the pair is refused instead.
	if (!(Sequence->Asset.SkeletonGuid == Slot->SkeletonGuid))
	{
		return false;
	}

	Slot->SequenceId = Sequence->SequenceId;
	Slot->bLooping   = bLooping;
	Slot->Time       = (Sequence->Asset.LengthSeconds > 0.0f)
		? WrapTimeSeconds(StartTimeSeconds, Sequence->Asset.LengthSeconds)
		: 0.0f;
	Slot->PrevTime = Slot->Time;
	// The readable half still holds the PREVIOUS clip's pose: mark it stale until the next tick.
	Slot->bPoseValid = false;
	return true;
}

bool FSkeletalRuntimeModule::SetPlayRate(FSkeletalInstanceHandle Instance, float PlayRate)
{
	if (!std::isfinite(PlayRate))
	{
		return false;
	}
	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->PlayRate = PlayRate;
	return true;
}

bool FSkeletalRuntimeModule::SetComponentToWorld(FSkeletalInstanceHandle Instance,
	const FMat4& ComponentToWorld)
{
	for (const float Element : ComponentToWorld.M)
	{
		if (!std::isfinite(Element))
		{
			return false;
		}
	}
	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	// ComponentToWorld only feeds `ESkeletalSpaceType::World`; it never participates in the CST or in
	// the palette (a component transform is a consumer-side offset, not a bone).
	Slot->ComponentToWorld = ComponentToWorld;
	return true;
}

// ── evaluation ──────────────────────────────────────────────────────────────────────────────────

bool FSkeletalRuntimeModule::Tick(float DeltaSeconds)
{
	if (!std::isfinite(DeltaSeconds))
	{
		return false;
	}

	// Snapshot the creation order under the lock, then tick each instance through its own lock: a
	// tick must not hold one lock across an arbitrary number of instances, and the order is the
	// CREATE order, never the (recycled) slot order.
	std::vector<FSkeletalInstanceHandle> Order;
	{
		const std::shared_lock Lock(Mutex);
		if (!bStarted)
		{
			return false;
		}
		Order.reserve(CreationOrder.size());
		for (const std::uint32_t SlotIndex : CreationOrder)
		{
			if (SlotIndex >= Instances.size() || !Instances[SlotIndex].bUsed)
			{
				continue;
			}
			Order.push_back(FSkeletalInstanceHandle{ SlotIndex + 1u,
				Instances[SlotIndex].Generation });
		}
	}

	bool bAllAdvanced = true;
	for (const FSkeletalInstanceHandle Instance : Order)
	{
		bAllAdvanced = TickInstance(Instance, DeltaSeconds) && bAllAdvanced;
	}
	return bAllAdvanced;
}

bool FSkeletalRuntimeModule::TickInstance(FSkeletalInstanceHandle Instance, float DeltaSeconds)
{
	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr || !bStarted)
	{
		return false;
	}
	if (!std::isfinite(DeltaSeconds))
	{
		// A non-finite clock is a FAILED evaluation like any other: the readable pose is no longer
		// this frame's value, so the gate closes instead of leaving a silently stale pose "valid".
		Slot->bPoseValid = false;
		return false;
	}

	// ── 1) resolve the clip (a missing sequence is a FAILED tick, not a ref-pose tick) ────────
	IAnimationService* Anim = Maho::GetAnimationService();
	if (Anim == nullptr || Slot->SequenceId == KInvalidSequenceId)
	{
		Slot->bPoseValid = false;
		return false;
	}
	const FAnimSequenceHandle SequenceHandle = Anim->FindSequence(Slot->SequenceId);
	const FAnimSequenceDesc* const Sequence  = Anim->GetSequenceDesc(SequenceHandle);
	if (!SequenceHandle.IsValid() || Sequence == nullptr)
	{
		Slot->bPoseValid = false;
		return false;
	}
	const FSkeletonDesc* const Skeleton = Anim->GetSkeletonDesc(Slot->Skeleton);
	if (Skeleton == nullptr || !HasEvaluableBuffers(*Slot, Skeleton->GetNumBones()))
	{
		Slot->bPoseValid = false;
		return false;
	}

	// ── 2) advance the clock and sample the HALF-OPEN window `[PrevTime, Time)` ──────────────
	// The asset's own looping flag is the authority for the sampler, so an instance may DISABLE
	// looping but never enable it on a non-looping clip (that would wrap the clock while the sampler
	// clamps at the last key -- two different notions of "the end").
	const float Length = Sequence->LengthSeconds;
	const bool  bLoop  = Slot->bLooping && Sequence->bLooping;

	const float PrevTime = Slot->Time;
	float       CurrTime = Slot->Time + (DeltaSeconds * Slot->PlayRate);
	if (!std::isfinite(CurrTime))
	{
		Slot->bPoseValid = false;
		return false;
	}
	if (Length > 0.0f)
	{
		if (bLoop)
		{
			// A window that crosses the seam is folded back by `LengthSeconds` -- the same wrap
			// semantics `TickMontage` and `ExtractRootMotionDelta` use, so `[0.9, 1.1)` ==
			// `[0.9, 1.0) + [0.0, 0.1)` and the sampled pose is the pose at 0.1 s.
			CurrTime = WrapTimeSeconds(CurrTime, Length);
		}
		else
		{
			// A non-looping clip HOLDS at its last frame; wrapping it would replay the clip from the
			// start on the frame the clock passes the end.
			CurrTime = (std::min)((std::max)(CurrTime, 0.0f), Length);
		}
	}

	Maho::FAnimSampleOutput Sample{};
	if (!Anim->SampleSequenceById(Slot->SequenceId, PrevTime, CurrTime, Slot->LocalPose, Sample))
	{
		Slot->bPoseValid = false;
		return false;
	}

	// ── 3) editable = ComposeCST -> x InverseBind (one authoritative implementation) ───────────
	// `BuildSkinningMatrices` literally runs `ComposeComponentSpaceMatrices` over the FULL TRS chain
	// and then multiplies by the inverse bind, in that order; calling it (instead of duplicating the
	// two loops here) is what guarantees skinning, sockets and any future render submission agree.
	const std::uint32_t Editable = Slot->ReadIndex ^ 1u;
	if (!Maho::BuildSkinningMatrices(*Skeleton, Slot->LocalPose, Slot->Skinning[Editable],
			Slot->ComponentSpace[Editable]))
	{
		Slot->bPoseValid = false;
		return false;
	}

	// ── 4) swap -> FrameNumber++ -> bPoseValid = true (nothing above may have half-written) ───
	Slot->ReadIndex = Editable;
	++Slot->FrameNumber;
	++Slot->BoneMatrixRevision;
	Slot->bPoseValid = true;
	Slot->PrevTime   = PrevTime;
	Slot->Time       = CurrTime;
	++Stats.Ticks;
	return true;
}

// ── sockets / views / diagnostics ──────────────────────────────────────────────────────────────

bool FSkeletalRuntimeModule::TryGetSocketTransform(FSkeletalInstanceHandle Instance,
	std::string_view SocketName, Maho::ESkeletalSpaceType Space, FMat4& OutTransform,
	bool& bOutStale) const
{
	// The safe default, kept on EVERY early return: a caller that ignores the return value must still
	// see "this is not this frame's value".
	bOutStale = true;

	const std::shared_lock Lock(Mutex);
	const FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	++Stats.SocketQueries;

	IAnimationService* Anim = Maho::GetAnimationService();
	if (Anim == nullptr)
	{
		return false;
	}

	FSkeletalSocketTransform Socket{};
	if (!Anim->TryFindSocket(Slot->Skeleton, SocketName, Socket))
	{
		return false; // unknown socket: NO bone-name fallback, NO component-transform fallback
	}
	const std::vector<FMat4>& ComponentSpace = Slot->ComponentSpace[Slot->ReadIndex];
	if (Socket.BoneIndex >= ComponentSpace.size())
	{
		return false;
	}

	// `ComponentToWorld * CST[bone] * SocketLocal`.
	//
	// The execution plan (and UE) write this composition as `SocketLocal * CST * ComponentToWorld`,
	// which is the same product in UE's ROW-VECTOR `FTransform`/`FMatrix` convention: UE's
	// `FTransform::Multiply` puts the RIGHT operand in the parent position
	// (`T(AxB) = Q(B)*S(B)*T(A)*-Q(B) + T(B)`, `TransformNonVectorized.h:1341-1343`), so the rightmost
	// factor is the outermost transform. `FMat4` is COLUMN-vector (`M * v`), so the factors are
	// written in the opposite order: the socket's `T * R * S` is applied to the point first, then the
	// bone's component-space transform, then the component-to-world transform. Getting this backwards
	// would leave the socket's offset un-rotated by its bone (a weapon that does not follow the hand)
	// and would rotate `ComponentToWorld`'s translation by the bone -- both pinned by T2's
	// hand-computed numbers.
	const FMat4 SocketLocal = FMat4::MakeTRS(Socket.RelativeLocation, Socket.RelativeRotation,
		Socket.RelativeScale);

	switch (Space)
	{
	case Maho::ESkeletalSpaceType::ParentBone:
		OutTransform = SocketLocal;
		break;
	case Maho::ESkeletalSpaceType::Component:
		OutTransform = ComponentSpace[Socket.BoneIndex] * SocketLocal;
		break;
	case Maho::ESkeletalSpaceType::World:
		OutTransform = Slot->ComponentToWorld
			* (ComponentSpace[Socket.BoneIndex] * SocketLocal);
		break;
	default:
		return false; // an out-of-range enum value is a caller bug, not a space to guess
	}

	bOutStale = !Slot->bPoseValid;
	return true;
}

bool FSkeletalRuntimeModule::GetInstanceView(FSkeletalInstanceHandle Instance,
	FSkeletalInstanceView& OutView) const
{
	const std::shared_lock Lock(Mutex);
	const FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}

	// The spans point into the READABLE half, so a consumer holding them across a tick keeps reading
	// one complete pose (the tick writes the other half and then swaps the index).
	OutView.ComponentSpace    = Slot->ComponentSpace[Slot->ReadIndex];
	OutView.SkinningMatrices  = Slot->Skinning[Slot->ReadIndex];
	OutView.BoneMatrixRevision = Slot->BoneMatrixRevision;
	OutView.FrameNumber        = Slot->FrameNumber;
	OutView.bPoseValid         = Slot->bPoseValid;
	// The clip time is the runtime's own clock -- the one the sampler was given -- so a consumer never
	// has to keep a second, divergent notion of "where in the clip are we" (see the field's doc).
	OutView.TimeSeconds        = Slot->Time;
	// APPENDED for the GPU skinner (Wave B2b / W4): the OTHER half of the palette double buffer, so a
	// compute pass can write a REAL previous-frame position. Before the second tick there IS no previous
	// frame, and an empty span is the mechanism's documented "reuse current" path (a zero motion vector)
	// -- reporting the current palette as "previous" would fake a velocity out of nothing.
	OutView.PreviousSkinningMatrices = (Slot->FrameNumber >= 2u)
		? std::span<const FMat4>(Slot->Skinning[Slot->ReadIndex ^ 1u])
		: std::span<const FMat4>{};
	return true;
}

FSkeletalRuntimeStats FSkeletalRuntimeModule::GetStats() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return Stats;
}

bool FSkeletalRuntimeModule::SetLooping(FSkeletalInstanceHandle Instance, bool bLooping)
{
	const std::unique_lock Lock(Mutex);
	FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	// A FLAG, and nothing else: `Time` / `PrevTime` / `SequenceId` and both pose halves are deliberately
	// untouched, so the next tick samples the very same clock with a different end-of-clip rule. That is
	// the whole point of the call -- re-issuing `SetSequence` to change it would seek back to the first
	// key and turn "stop looping" into "restart the clip". The pose stays VALID for the same reason: the
	// readable half still describes this instance's clip, only the fold rule at the end changed.
	Slot->bLooping = bLooping;
	return true;
}

// ── the CPU producer of a DYNAMIC skinned mesh ────────────────────────────────────────────────

bool FSkeletalRuntimeModule::EvaluateSkinnedVertices(FSkeletalInstanceHandle Instance,
	std::span<FVec3> OutPositions, std::span<FVec3> OutNormals, bool& bOutStale) const
{
	// The safe default on EVERY early return: a caller that ignores the return value must still see "the
	// bytes in your buffer are not this frame's pose". This mirrors `TryGetSocketTransform`.
	bOutStale = true;

	const std::shared_lock Lock(Mutex);
	const FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false; // destroyed / stale handle: nothing to skin
	}
	if (!Slot->MeshGuid.IsValid())
	{
		return false; // pose-only instance (created from a skeleton alone): no vertex array exists
	}
	const FStoredMesh* Mesh = MeshByGuidUnlocked(Slot->MeshGuid);
	if (Mesh == nullptr)
	{
		return false; // the mesh this instance named is no longer registered
	}

	// Before the first successful tick the readable half is the REF POSE, not this frame's pose. Skinning
	// it would hand back a perfectly plausible bind-pose mesh and hide a missing or failed tick -- the
	// reason this call refuses instead of returning the ref pose.
	if (!Slot->bPoseValid)
	{
		return false;
	}

	const std::vector<Maho::FSkinVertex>& Vertices = Mesh->SkinVertices;
	// Length validation BEFORE the pass: `SkinMeshCpu` writes the vertices it can and reports `false`, so
	// validating here is what makes "a too-short buffer is refused, never partially filled" true.
	if (OutPositions.size() < Vertices.size() || OutNormals.size() < Vertices.size())
	{
		return false;
	}
	const std::vector<FMat4>& BoneMatrices = Slot->Skinning[Slot->ReadIndex];
	if (BoneMatrices.size() < static_cast<std::size_t>(Slot->BoneCount)
		|| static_cast<std::size_t>(Slot->BoneCount) == 0u)
	{
		return false; // the readable half is not sized for this instance: no pose to skin
	}

	// The ONE linear-blend implementation, `Animation::SkinMeshCpu`. An EMPTY `PrevBoneMatrices` with an
	// EMPTY `OutPrevPositions` is its documented "no previous frame" path (motion vectors belong to a
	// renderer, not to this producer), so nothing is duplicated here -- and the GPU skinner's golden
	// reference stays the very same function.
	const bool bSkinned = Maho::SkinMeshCpu(
		std::span<const Maho::FSkinVertex>(Vertices.data(), Vertices.size()),
		std::span<const FMat4>(BoneMatrices.data(), static_cast<std::size_t>(Slot->BoneCount)),
		std::span<const FMat4>(), OutPositions, std::span<FVec3>(), OutNormals);
	if (!bSkinned)
	{
		return false; // a bone index beyond the palette: the pass says so, and the pose stays stale
	}

	bOutStale = false;
	return true;
}

bool FSkeletalRuntimeModule::GetMeshDrawData(FSkeletalInstanceHandle Instance,
	Maho::ISkeletalRuntime::FSkeletalMeshDrawData& Out) const
{
	// The OUT value is cleared FIRST: a refusal must not leave a caller reading the previous instance's
	// spans, which is exactly how a recycled handle would draw a dead character's index buffer.
	Out = Maho::ISkeletalRuntime::FSkeletalMeshDrawData{};

	const std::shared_lock Lock(Mutex);
	const FInstanceSlot* Slot = InstanceAtUnlocked(Instance);
	if (Slot == nullptr || !Slot->MeshGuid.IsValid())
	{
		return false; // unknown / destroyed instance, or a pose-only instance with no mesh
	}
	const FStoredMesh* Mesh = MeshByGuidUnlocked(Slot->MeshGuid);
	if (Mesh == nullptr || Mesh->DrawUV0.empty() || Mesh->Asset.Indices.empty()
		|| Mesh->GpuSkinSourceVertices.empty() || Mesh->BindTangents.empty())
	{
		return false; // the mesh was never registered (or was registered without drawable data)
	}

	// Views into THIS registration's copies. Both arrays are sized from the same asset in `RegisterMesh`,
	// so `UV0.size()` IS the vertex count the index buffer and the skinning array agree on.
	Out.UV0       = Mesh->DrawUV0;
	Out.Indices   = Mesh->Asset.Indices;
	Out.BoundsMin = Mesh->Asset.BoundsMin;
	Out.BoundsMax = Mesh->Asset.BoundsMax;
	// APPENDED (Wave B2b / W4): the GPU skinning mechanism's STATIC half -- the bind-pose source stream the
	// compute kernel skins and the SoA tangent basis the pool carries. Both are the runtime's own copies,
	// built once at registration, so a consumer uploads them ONCE and never re-derives the section-local
	// -> global bone mapping this layer owns.
	Out.GpuSourceVertices = Mesh->GpuSkinSourceVertices;
	Out.BindTangents      = Mesh->BindTangents;
	return true;
}

} // namespace

// The animation service is a REAL runtime dependency (this module is the bridge INTO it) and the
// dependence is anonymous at the link level: it is declared here so `InstallBatch` starts `Animation`
// first, and resolved per call through `Maho::GetAnimationService()` -- never through
// `Animation.lib` (`dumpbin /DEPENDENTS SkeletalRuntime.dll` stays MahoCore + CRT + KERNEL32).
static constexpr const char* KSkeletalRuntimeDependencies[] = { "Animation", nullptr };

MAHO_IMPLEMENT_MODULE(FSkeletalRuntimeModule, "SkeletalRuntime", KSkeletalRuntimeDependencies)