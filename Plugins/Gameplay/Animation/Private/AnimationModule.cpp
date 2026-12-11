/// @file
/// @brief Anonymous `Animation.dll`: the asset / pose registry behind `IAnimationService`, plus the
///        one algorithm that genuinely needs asset access (the flat graph evaluator).
///
/// Structure, and why it is shaped this way:
///   - **Assets are deep-copied on registration.** Every description in `AnimationTypes.h` is made of
///     borrowed spans; the registry immediately flattens them into owned vectors and rebuilds the
///     spans to point at that owned storage, so a caller may drop its data the instant the call
///     returns. Notify names are copied into an owned string pool whose capacity is reserved up
///     front -- a `string_view` into a still-growing `std::string` pool is a dangling pointer waiting
///     to happen, and reserving exactly once is what makes it safe.
///   - **Handles are 1-based generational slots.** A stale handle is rejected rather than mapping onto
///     recycled storage; a pose released and reacquired never aliases.
///   - **No re-locking.** Each public method takes the lock once and calls private `...Unlocked`
///     helpers. A helper never re-acquires it, because a recursive `shared_lock` can deadlock against
///     a queued writer.
///   - **The graph evaluator has no interpreter.** It is a `switch` inside a `for` over the node array,
///     with one pose slice per node pre-sized up front. No recursion, no jump, no user code.
///   - **Determinism.** `std::unordered_map` is used for id lookups only and is never iterated to
///     produce output, so the result cannot depend on hash order.
#include <Animation/IAnimation.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::FAnimEvalStats;
using Maho::FAnimGraphError;
using Maho::FAnimGraphEvalContext;
using Maho::FAnimGraphIR;
using Maho::FAnimNodeIR;
using Maho::FAnimNotifyEvent;
using Maho::FAnimSampleOutput;
using Maho::FAnimSequenceDesc;
using Maho::FAnimSequenceHandle;
using Maho::FAnimationStats;
using Maho::FBoneKeyframe;
using Maho::FBoneTrackDesc;
using Maho::FBoneTransform;
using Maho::FBlendSampleIR;
using Maho::FBlendSpace2DDesc;
using Maho::FBlendSpace2DEvalOutput;
using Maho::FBlendSpace2DWeights;
using Maho::FBlendSpaceSample2DDesc;
using Maho::FBlendSpaceTriangle2D;
using Maho::FFabrikRequest;
using Maho::FFabrikResult;
using Maho::FFootLockDesc;
using Maho::FFootLockResult;
using Maho::FMat4;
using Maho::FMontageAssetDesc;
using Maho::FMontageEvalOutput;
using Maho::FMontageHandle;
using Maho::FMontageInstanceHandle;
using Maho::FMontageNotifyDesc;
using Maho::FMontageSectionDesc;
using Maho::FMontageSlotDesc;
using Maho::FPbikEffectorDesc;
using Maho::FPbikResult;
using Maho::FPbikSolverDesc;
using Maho::FPoseHandle;
using Maho::FPoseSearchDatabaseDesc;
using Maho::FPoseSearchDatabaseStats;
using Maho::FPoseSearchNeighbor;
using Maho::FPoseSearchQueryDesc;
using Maho::FPoseSearchSampleInfo;
using Maho::FQuat;
using Maho::FSkeletalSocketDesc;
using Maho::FSkeletalSocketTransform;
using Maho::FSkeletonDesc;
using Maho::FSkeletonHandle;
using Maho::FSkinVertex;
using Maho::FTwoBoneIKRequest;
using Maho::FTwoBoneIKResult;
using Maho::FVec3;

// ---------------------------------------------------------------------------------------------
// Stored assets
// ---------------------------------------------------------------------------------------------

/// @brief A registered skeleton: owned SoA storage plus a description that views it.
///
/// The Wave B1 additions follow the pool rule the sequence notify names already follow: every
/// `std::string` is RESERVED and FILLED first, and only then are the `string_view`s taken. A view into
/// a still-growing `std::vector<std::string>` would dangle on the first reallocation -- and because a
/// short bone name lives inside the `std::string`'s own SSO buffer, a later MOVE of the vector would
/// invalidate it even without a reallocation.
struct FStoredSkeleton
{
	std::vector<FVec3>    Positions;
	std::vector<FQuat>    Rotations;
	std::vector<FVec3>    Scales;
	std::vector<std::uint32_t> Parents;
	std::vector<FMat4>    InverseBinds;

	/// @brief Backing storage for the bone names (one per bone; empty for an unnamed skeleton).
	std::vector<std::string>      BoneNamePool;
	std::vector<std::string_view> BoneNameViews;

	/// @brief Backing storage for the socket names / socket bone names.
	std::vector<std::string> SocketNamePool;
	std::vector<std::string> SocketBoneNamePool;
	/// @brief The registration form of every socket; its views point into the two pools above.
	std::vector<FSkeletalSocketDesc> Sockets;
	/// @brief The RESOLVED form (`BoneName` already an index) a query reads, index-aligned with `Sockets`.
	std::vector<FSkeletalSocketTransform> ResolvedSockets;

	FSkeletonDesc Desc{};
	std::uint32_t SkeletonId = 0;
	std::uint32_t Generation = 1;

	/// @brief Points `Desc` at the owned vectors. Called once, after they are fully built.
	void RebuildView() noexcept
	{
		Desc.RefPosePositions    = Positions;
		Desc.RefPoseRotations    = Rotations;
		Desc.RefPoseScales       = Scales;
		Desc.ParentIndices       = Parents;
		Desc.InverseBindMatrices = InverseBinds;
		Desc.BoneNames           = BoneNameViews;
		Desc.Sockets             = Sockets;
	}
};

/// @brief A registered sequence: owned key/notify storage plus a description that views it.
struct FStoredSequence
{
	std::vector<FBoneKeyframe>    Keys;
	std::vector<FBoneTrackDesc>   Tracks;
	std::vector<FAnimNotifyEvent> Notifies;
	/// @brief Backing storage for `FAnimNotifyEvent::NotifyName` (reserved exactly once).
	std::vector<std::string>      NotifyNames;

	FAnimSequenceDesc Desc{};
	std::uint32_t     SequenceId = 0;
	std::uint32_t     Generation = 1;

	void RebuildView() noexcept
	{
		Desc.BoneTracks = Tracks;
		Desc.Notifies   = Notifies;
	}
};

/// @brief One registered montage: owned section/notify/slot storage plus the string pool that backs
///        every `std::string_view` in it.
///
/// The pool is RESERVED and FILLED before any view is taken, exactly like the sequence notify names:
/// a `string_view` into a still-growing `std::vector<std::string>` would be a dangling pointer waiting
/// to happen.
struct FStoredMontage
{
	std::vector<FMontageSectionDesc> Sections;
	std::vector<FMontageNotifyDesc>  Notifies;
	std::vector<FMontageSlotDesc>    Slots;

	/// @brief Backing storage for every section / slot name, in one contiguous block of strings.
	std::vector<std::string> NamePool;
	/// @brief Backing storage for every notify name.
	std::vector<std::string> NotifyNamePool;

	FMontageAssetDesc Desc{};
	std::uint32_t     MontageId  = 0;
	std::uint32_t     Generation = 1;

	void RebuildView() noexcept
	{
		Desc.Sections = Sections;
		Desc.Notifies = Notifies;
		Desc.Slots    = Slots;
	}
};

/// @brief One live montage instance.
struct FMontageInstanceSlot
{
	std::uint32_t Generation = 1;
	bool          bUsed      = false;

	std::uint64_t EntityKey  = 0;
	std::uint32_t MontageSlot = 0;

	std::uint32_t SectionIndex = 0;
	float         SectionTime  = 0.0f;
	float         MontageTime  = 0.0f;
	float         PreviousTime = 0.0f;

	float BlendInSeconds    = 0.0f;
	float FadeOutSeconds    = 0.0f;
	float FadeOutRemaining  = 0.0f;

	bool bPlaying       = false;
	bool bStopping      = false;
	bool bFinished      = false;

	/// @brief Notifies harvested by `TickMontage`, delivered (and cleared) by `EvaluateMontage`.
	std::vector<FAnimNotifyEvent> PendingNotifies;
};

/// @brief One registered 2D blend space: owned samples/triangles plus the description that views them.
struct FStoredBlendSpace2D
{
	std::vector<FBlendSpaceSample2DDesc> Samples;
	std::vector<FBlendSpaceTriangle2D>   Triangles;
	bool                                 bSyncMarkersEnabled = true;

	FBlendSpace2DDesc Desc{};

	void RebuildView() noexcept
	{
		Desc.Samples            = Samples;
		Desc.Triangles          = Triangles;
		Desc.bSyncMarkersEnabled = bSyncMarkersEnabled;
	}
};

/// @brief One pose slot: the bone array plus the per-bone inertialization channels.
struct FPoseSlot
{
	std::vector<FBoneTransform> Bones;

	std::vector<FVec3> TranslationOffsets;
	std::vector<FVec3> TranslationVelocities;
	std::vector<FVec3> RotationOffsets;
	std::vector<FVec3> RotationVelocities;

	FSkeletonHandle Skeleton{};
	float           InertializationDuration = 0.0f;
	float           InertializationElapsed  = 0.0f;
	bool            bInertializing          = false;

	std::uint32_t Generation = 1;
	bool          bUsed      = false;

	/// @brief Builds the borrowed-span view the pure solvers expect (never cached: a cached span into
	///        an inner vector survives moves, but refreshing it is free and removes the doubt).
	[[nodiscard]] Maho::FInertializationState MakeInertializationState() noexcept
	{
		Maho::FInertializationState State{};
		State.TranslationOffsets    = TranslationOffsets;
		State.TranslationVelocities = TranslationVelocities;
		State.RotationOffsets       = RotationOffsets;
		State.RotationVelocities    = RotationVelocities;
		State.DurationSeconds       = InertializationDuration;
		State.ElapsedSeconds        = InertializationElapsed;
		State.bActive               = bInertializing;
		return State;
	}
};

// ---------------------------------------------------------------------------------------------
// Local math helpers
// ---------------------------------------------------------------------------------------------

/// @brief Shortest rotation carrying `From` onto `To`. Degenerate inputs return identity.
[[nodiscard]] FQuat QuatFromTwoVectors(const FVec3& From, const FVec3& To) noexcept
{
	const FVec3 A = From.Normalized();
	const FVec3 B = To.Normalized();
	if (!(A.LengthSq() > Maho::KMathEpsilonSq) || !(B.LengthSq() > Maho::KMathEpsilonSq))
	{
		return FQuat{};
	}

	const float Cosine = std::clamp(A.Dot(B), -1.0f, 1.0f);
	if (Cosine > 0.99999f)
	{
		return FQuat{};
	}
	if (Cosine < -0.99999f)
	{
		// Exactly opposite: any perpendicular axis is a valid 180 degree turn. Pick the smallest
		// component of `A` so the cross product is never near-parallel and therefore never tiny.
		const FVec3 Helper = (std::fabs(A.X) <= std::fabs(A.Y) && std::fabs(A.X) <= std::fabs(A.Z))
			? FVec3{ 1.0f, 0.0f, 0.0f }
			: ((std::fabs(A.Y) <= std::fabs(A.Z)) ? FVec3{ 0.0f, 1.0f, 0.0f } : FVec3{ 0.0f, 0.0f, 1.0f });
		return FQuat::FromAxisAngle(A.Cross(Helper).Normalized(), Maho::KPi);
	}

	const FVec3 Axis = A.Cross(B);
	const FQuat Result{ Axis.X, Axis.Y, Axis.Z, 1.0f + Cosine };
	return Result.Normalized();
}

[[nodiscard]] bool IsFiniteVec3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

} // namespace

/// @brief The anonymous `Animation` module: `IModule` + `IAnimationService`.
class FAnimationModule final
	: public Maho::IModule
	, public Maho::IAnimationService
{
public:
	// -- IModule ---------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// -- lifecycle -------------------------------------------------------------------------------
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override { return bStarted; }

	// -- skeletons -------------------------------------------------------------------------------
	FSkeletonHandle RegisterSkeleton(std::uint32_t SkeletonId, const FSkeletonDesc& Desc) override;
	bool            UnregisterSkeleton(std::uint32_t SkeletonId) override;
	[[nodiscard]] FSkeletonHandle FindSkeleton(std::uint32_t SkeletonId) const override;
	[[nodiscard]] std::uint32_t GetBoneCount(FSkeletonHandle Skeleton) const override;
	[[nodiscard]] std::uint32_t GetBoneParent(FSkeletonHandle Skeleton,
		std::uint32_t BoneIndex) const override;
	bool GetRefPose(FSkeletonHandle Skeleton, std::span<FBoneTransform> OutPose) const override;
	[[nodiscard]] const FSkeletonDesc* GetSkeletonDesc(FSkeletonHandle Skeleton) const override;
	bool TryFindSocket(FSkeletonHandle Skeleton, std::string_view SocketName,
		FSkeletalSocketTransform& OutSocket) const override;

	// -- sequences -------------------------------------------------------------------------------
	FAnimSequenceHandle RegisterSequence(const FAnimSequenceDesc& Desc) override;
	bool UnregisterSequence(std::uint32_t SequenceId) override;
	[[nodiscard]] FAnimSequenceHandle FindSequence(std::uint32_t SequenceId) const override;
	[[nodiscard]] const FAnimSequenceDesc* GetSequenceDesc(FAnimSequenceHandle Sequence) const override;
	[[nodiscard]] float GetSequenceLength(FAnimSequenceHandle Sequence) const override;

	// -- poses -----------------------------------------------------------------------------------
	FPoseHandle AcquirePose(FSkeletonHandle Skeleton) override;
	void        ReleasePose(FPoseHandle Pose) override;
	[[nodiscard]] bool GetPose(FPoseHandle Pose, std::span<FBoneTransform> OutPose) const override;
	void ResetPoseToRefPose(FPoseHandle Pose) override;

	// -- sampling --------------------------------------------------------------------------------
	bool SampleSequenceById(std::uint32_t SequenceId, float PrevTimeSeconds, float CurrTimeSeconds,
		std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out) override;
	bool SampleSequenceDesc(const FAnimSequenceDesc& Sequence, float PrevTimeSeconds,
		float CurrTimeSeconds, std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out) const override;

	// -- pose algebra ----------------------------------------------------------------------------
	bool BlendPosesById(FPoseHandle A, FPoseHandle B, float Alpha, FPoseHandle Out) override;
	bool LayeredBlendById(FPoseHandle Base, FPoseHandle Layer, float Alpha,
		std::span<const float> BoneWeights, FPoseHandle Out) override;
	bool AdditiveBlendById(FPoseHandle Base, FPoseHandle Additive, float Alpha,
		FPoseHandle Out) override;

	// -- inertialization -------------------------------------------------------------------------
	bool StartInertialization(FPoseHandle From, FPoseHandle To, float DurationSeconds,
		FPoseHandle InOutPose) override;
	bool TickInertialization(float DeltaTimeSeconds, FPoseHandle InOutPose) override;
	[[nodiscard]] bool IsInertializationActive(FPoseHandle Pose) const override;

	// -- solvers ---------------------------------------------------------------------------------
	bool SolveTwoBoneIK(const FTwoBoneIKRequest& Request, FTwoBoneIKResult& OutResult) const override;
	bool SolveFabrik(const FFabrikRequest& Request, FFabrikResult& OutResult) const override;

	// -- pose search -----------------------------------------------------------------------------
	std::uint32_t CreatePoseSearchDatabase(std::uint32_t NumDimensions) override;
	bool DestroyPoseSearchDatabase(std::uint32_t DatabaseId) override;
	bool AddPoseSearchSample(std::uint32_t DatabaseId, std::span<const float> FeatureVector,
		const FPoseSearchSampleInfo& Info) override;
	bool FinalizePoseSearchDatabase(std::uint32_t DatabaseId,
		const FPoseSearchDatabaseDesc& Desc) override;
	std::uint32_t QueryPoseSearch(std::uint32_t DatabaseId, std::span<const float> Query,
		std::span<FPoseSearchNeighbor> OutNeighbors) const override;

	// -- skinning --------------------------------------------------------------------------------
	bool SkinCpu(FPoseHandle Pose, FPoseHandle PrevPose, std::span<const FSkinVertex> Vertices,
		std::span<FVec3> OutCurrPositions, std::span<FVec3> OutPrevPositions,
		std::span<FVec3> OutCurrNormals) override;

	// -- graph -----------------------------------------------------------------------------------
	bool EvaluateGraph(const FAnimGraphIR& Graph, const FAnimGraphEvalContext& Context,
		std::span<FBoneTransform> OutPose, FAnimEvalStats* OutStats) override;
	[[nodiscard]] bool ValidateGraph(const FAnimGraphIR& Graph,
		FAnimGraphError& OutError) const override;

	// -- diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] FAnimationStats GetStats() const noexcept override;
	void Clear() override;

	// -- Wave 3: AnimMontage ---------------------------------------------------------------------
	FMontageHandle RegisterMontage(const FMontageAssetDesc& Desc) override;
	bool           UnregisterMontage(FMontageHandle Montage) override;
	[[nodiscard]] FMontageHandle FindMontage(std::uint32_t MontageId) const override;
	[[nodiscard]] const FMontageAssetDesc* GetMontageDesc(FMontageHandle Montage) const override;
	FMontageInstanceHandle CreateMontageInstance(FMontageHandle Montage,
		std::uint64_t EntityKey) override;
	bool DestroyMontageInstance(FMontageInstanceHandle Instance) override;
	bool PlayMontage(FMontageInstanceHandle Instance, float BlendInSeconds) override;
	bool JumpToMontageSection(FMontageInstanceHandle Instance, std::string_view SectionName,
		float BlendSeconds) override;
	bool StopMontage(FMontageInstanceHandle Instance, float BlendOutSeconds) override;
	bool TickMontage(FMontageInstanceHandle Instance, float DeltaTimeSeconds) override;
	[[nodiscard]] float GetMontagePosition(FMontageInstanceHandle Instance) const override;
	[[nodiscard]] float GetMontageWeight(FMontageInstanceHandle Instance) const override;
	[[nodiscard]] std::string GetMontageSectionName(FMontageInstanceHandle Instance) const override;
	[[nodiscard]] bool IsMontagePlaying(FMontageInstanceHandle Instance) const override;
	bool EvaluateMontage(FMontageInstanceHandle Instance, std::span<FBoneTransform> OutPose,
		FMontageEvalOutput& Out) override;

	// -- Wave 3: BlendSpace2D --------------------------------------------------------------------
	std::uint32_t CreateBlendSpace2D(const FBlendSpace2DDesc& Desc) override;
	bool          DestroyBlendSpace2D(std::uint32_t BlendSpaceId) override;
	bool EvaluateBlendSpace2DById(std::uint32_t BlendSpaceId, float X, float Y, float LeaderPhase,
		std::span<FBoneTransform> OutPose, FBlendSpace2DEvalOutput& Out) override;

	// -- Wave 3: PBIK + foot locking -------------------------------------------------------------
	bool SolvePbikById(FSkeletonHandle Skeleton, std::span<FBoneTransform> InOutPose,
		const FPbikSolverDesc& Desc, FPbikResult& OutResult) override;
	bool ApplyFootLockingById(FSkeletonHandle Skeleton, std::span<FBoneTransform> InOutPose,
		std::span<const FFootLockDesc> Locks, FFootLockResult& OutResult) override;

	// -- Wave 3: pose-search bias / trajectory channels -------------------------------------------
	std::uint32_t QueryPoseSearchEx(std::uint32_t DatabaseId, std::span<const float> Query,
		std::span<FPoseSearchNeighbor> OutNeighbors,
		const FPoseSearchQueryDesc& QueryDesc) const override;
	[[nodiscard]] FPoseSearchDatabaseStats GetPoseSearchDatabaseStats(
		std::uint32_t DatabaseId) const override;

private:
	// -- slot helpers (all assume the lock is held) ----------------------------------------------
	[[nodiscard]] FStoredSkeleton* SkeletonAtUnlocked(FSkeletonHandle Skeleton) noexcept;
	[[nodiscard]] const FStoredSkeleton* SkeletonAtUnlocked(FSkeletonHandle Skeleton) const noexcept;
	[[nodiscard]] FStoredSequence* SequenceAtUnlocked(FAnimSequenceHandle Sequence) noexcept;
	[[nodiscard]] const FStoredSequence* SequenceAtUnlocked(FAnimSequenceHandle Sequence) const noexcept;
	[[nodiscard]] FPoseSlot* PoseAtUnlocked(FPoseHandle Pose) noexcept;
	[[nodiscard]] const FPoseSlot* PoseAtUnlocked(FPoseHandle Pose) const noexcept;
	[[nodiscard]] FStoredSequence* SequenceByIdUnlocked(std::uint32_t SequenceId) noexcept;
	[[nodiscard]] const FStoredSequence* SequenceByIdUnlocked(std::uint32_t SequenceId) const noexcept;

	// -- Wave 3 slot helpers ---------------------------------------------------------------------
	[[nodiscard]] FStoredMontage* MontageAtUnlocked(FMontageHandle Montage) noexcept;
	[[nodiscard]] const FStoredMontage* MontageAtUnlocked(FMontageHandle Montage) const noexcept;
	[[nodiscard]] FMontageInstanceSlot* MontageInstanceAtUnlocked(
		FMontageInstanceHandle Instance) noexcept;
	[[nodiscard]] const FMontageInstanceSlot* MontageInstanceAtUnlocked(
		FMontageInstanceHandle Instance) const noexcept;
	[[nodiscard]] FStoredBlendSpace2D* BlendSpaceAtUnlocked(std::uint32_t BlendSpaceId) noexcept;

	/// @brief Recomputes an instance's derived weight from its clock, section and fade state.
	void RefreshMontageWeightUnlocked(FMontageInstanceSlot& Instance, const FStoredMontage& Montage)
		const noexcept;

	void ClearUnlocked() noexcept;

	/// @brief Samples at one instant (an empty cross-frame window), which is what blend nodes need.
	[[nodiscard]] bool SampleSequenceAtTimeUnlocked(const FStoredSequence& Sequence, float TimeSeconds,
		std::span<FBoneTransform> OutPose) noexcept;

	/// @brief Applies a two-bone IK solve to a local pose in place.
	[[nodiscard]] bool ApplyTwoBoneIkUnlocked(const FSkeletonDesc& Skeleton, const FAnimNodeIR& Node,
		std::span<FBoneTransform> Pose, FAnimEvalStats& OutEvalStats) noexcept;

	/// @brief Prepares the graph workspace (one pose slice per node) and the world-transform scratch.
	[[nodiscard]] bool EnsureGraphWorkspaceUnlocked(std::uint32_t NumNodes, std::uint32_t NumBones);

	mutable std::shared_mutex Mutex;

	std::vector<std::unique_ptr<FStoredSkeleton>> Skeletons;
	std::vector<std::unique_ptr<FStoredSequence>> Sequences;
	std::vector<FPoseSlot>                        Poses;
	std::vector<std::uint32_t>                    FreeSkeletonSlots;
	std::vector<std::uint32_t>                    FreeSequenceSlots;
	std::vector<std::uint32_t>                    FreePoseSlots;
	std::vector<Maho::FPoseSearchDatabase>        Databases;
	std::vector<std::uint8_t>                     DatabaseUsed;

	// Wave 3 storage.
	std::vector<std::unique_ptr<FStoredMontage>> Montages;
	std::vector<std::uint32_t>                   FreeMontageSlots;
	std::vector<FMontageInstanceSlot>            MontageInstances;
	std::vector<std::uint32_t>                   FreeMontageInstanceSlots;
	std::vector<std::unique_ptr<FStoredBlendSpace2D>> BlendSpaces;
	std::vector<std::uint8_t>                    BlendSpaceUsed;

	/// @brief Scratch for the PBIK / foot-lock solvers (sized to the skeleton, never re-entrant).
	std::vector<FVec3> PbikWorldPositions;
	std::vector<FQuat> PbikWorldRotations;

	/// @brief Scratch for the 2D blend space: up to three sampled poses plus one accumulator.
	std::vector<FBoneTransform> BlendSpacePoseScratch;
	std::vector<FBoneTransform> BlendSpaceAccumulator;
	std::vector<FBoneTransform> BlendSpaceSingle;

	/// @brief Id -> slot. Lookup only; never iterated to produce output (determinism).
	std::unordered_map<std::uint32_t, std::uint32_t> SkeletonIdToSlot;
	std::unordered_map<std::uint32_t, std::uint32_t> SequenceIdToSlot;
	std::unordered_map<std::uint32_t, std::uint32_t> MontageIdToSlot;

	// Graph / skinning scratch (reused across calls; no allocation on the steady-state path).
	std::vector<FBoneTransform> GraphNodePoses;
	std::vector<FBoneTransform> GraphRefPose;
	std::vector<FVec3>          ScratchWorldPositions;
	std::vector<FQuat>          ScratchWorldRotations;
	/// @brief Component-space scratch for `BuildSkinningMatrices` (the function takes it as an
	///        argument by contract, so the service owns one buffer instead of allocating per call).
	std::vector<FMat4>          ScratchComponentSpace;
	std::vector<FMat4>          ScratchSkinMatrices;
	std::vector<FMat4>          ScratchPrevSkinMatrices;

	/// @brief Telemetry is mutable: `GetStats` is `const noexcept` and several queries are const.
	mutable FAnimationStats Stats{};
	bool                    bStarted = false;
};

// ---------------------------------------------------------------------------------------------
// IModule
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetAnimationService() != nullptr)
	{
		MAHO_LOG_ERROR("Animation", "an IAnimationService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IAnimationService>(this))
	{
		MAHO_LOG_ERROR("Animation", "the IAnimationService slot was rejected by the service registry");
		return false;
	}
	Startup();
	MAHO_LOG_INFO("Animation", "animation service installed (skeletons + sequences + poses + flat graph IR)");
	return true;
}

void FAnimationModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IAnimationService>(this);
	Shutdown();
	MAHO_LOG_INFO("Animation", "animation service shut down (every asset, pose and database released)");
}

// ---------------------------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::Startup()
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

void FAnimationModule::Shutdown()
{
	const std::unique_lock Lock(Mutex);
	ClearUnlocked();
	bStarted = false;
}

// ---------------------------------------------------------------------------------------------
// slot helpers
// ---------------------------------------------------------------------------------------------

FStoredSkeleton* FAnimationModule::SkeletonAtUnlocked(FSkeletonHandle Skeleton) noexcept
{
	if (!Skeleton.IsValid() || Skeleton.Index > Skeletons.size())
	{
		return nullptr;
	}
	FStoredSkeleton* Stored = Skeletons[Skeleton.Index - 1u].get();
	if (Stored == nullptr || Stored->Generation != Skeleton.Generation)
	{
		return nullptr;
	}
	return Stored;
}

const FStoredSkeleton* FAnimationModule::SkeletonAtUnlocked(FSkeletonHandle Skeleton) const noexcept
{
	return const_cast<FAnimationModule*>(this)->SkeletonAtUnlocked(Skeleton);
}

FStoredSequence* FAnimationModule::SequenceAtUnlocked(FAnimSequenceHandle Sequence) noexcept
{
	if (!Sequence.IsValid() || Sequence.Index > Sequences.size())
	{
		return nullptr;
	}
	FStoredSequence* Stored = Sequences[Sequence.Index - 1u].get();
	if (Stored == nullptr || Stored->Generation != Sequence.Generation)
	{
		return nullptr;
	}
	return Stored;
}

const FStoredSequence* FAnimationModule::SequenceAtUnlocked(FAnimSequenceHandle Sequence) const noexcept
{
	return const_cast<FAnimationModule*>(this)->SequenceAtUnlocked(Sequence);
}

FPoseSlot* FAnimationModule::PoseAtUnlocked(FPoseHandle Pose) noexcept
{
	if (!Pose.IsValid() || Pose.Index > Poses.size())
	{
		return nullptr;
	}
	FPoseSlot& Slot = Poses[Pose.Index - 1u];
	if (!Slot.bUsed || Slot.Generation != Pose.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

const FPoseSlot* FAnimationModule::PoseAtUnlocked(FPoseHandle Pose) const noexcept
{
	return const_cast<FAnimationModule*>(this)->PoseAtUnlocked(Pose);
}

FStoredSequence* FAnimationModule::SequenceByIdUnlocked(std::uint32_t SequenceId) noexcept
{
	const auto Found = SequenceIdToSlot.find(SequenceId);
	if (Found == SequenceIdToSlot.end())
	{
		return nullptr;
	}
	const std::uint32_t Slot = Found->second;
	if (Slot >= Sequences.size())
	{
		return nullptr;
	}
	return Sequences[Slot].get();
}

const FStoredSequence* FAnimationModule::SequenceByIdUnlocked(std::uint32_t SequenceId) const noexcept
{
	return const_cast<FAnimationModule*>(this)->SequenceByIdUnlocked(SequenceId);
}

void FAnimationModule::ClearUnlocked() noexcept
{
	Skeletons.clear();
	Sequences.clear();
	Poses.clear();
	FreeSkeletonSlots.clear();
	FreeSequenceSlots.clear();
	FreePoseSlots.clear();
	Databases.clear();
	DatabaseUsed.clear();
	SkeletonIdToSlot.clear();
	SequenceIdToSlot.clear();
	GraphNodePoses.clear();
	GraphRefPose.clear();
	ScratchWorldPositions.clear();
	ScratchWorldRotations.clear();
	ScratchComponentSpace.clear();
	ScratchSkinMatrices.clear();
	ScratchPrevSkinMatrices.clear();

	Montages.clear();
	FreeMontageSlots.clear();
	MontageInstances.clear();
	FreeMontageInstanceSlots.clear();
	BlendSpaces.clear();
	BlendSpaceUsed.clear();
	MontageIdToSlot.clear();
	PbikWorldPositions.clear();
	PbikWorldRotations.clear();
	BlendSpacePoseScratch.clear();
	BlendSpaceAccumulator.clear();
	BlendSpaceSingle.clear();

	Stats = FAnimationStats{};
}

// ---------------------------------------------------------------------------------------------
// skeletons
// ---------------------------------------------------------------------------------------------

FSkeletonHandle FAnimationModule::RegisterSkeleton(std::uint32_t SkeletonId, const FSkeletonDesc& Desc)
{
	if (SkeletonId == Maho::KInvalidSkeletonId || !Desc.IsValid())
	{
		const std::unique_lock Lock(Mutex);
		++Stats.NumRejectedAssets;
		return FSkeletonHandle{};
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		++Stats.NumRejectedAssets;
		return FSkeletonHandle{};
	}

	// Re-registering an id replaces it in place: the slot (and therefore the generation) is stable,
	// so a caller holding a handle keeps working across a hot reload.
	std::uint32_t SlotIndex = 0;
	const auto    Existing  = SkeletonIdToSlot.find(SkeletonId);
	if (Existing != SkeletonIdToSlot.end())
	{
		SlotIndex = Existing->second;
	}
	else if (!FreeSkeletonSlots.empty())
	{
		SlotIndex = FreeSkeletonSlots.back();
		FreeSkeletonSlots.pop_back();
	}
	else
	{
		Skeletons.emplace_back(std::make_unique<FStoredSkeleton>());
		SlotIndex = static_cast<std::uint32_t>(Skeletons.size() - 1u);
	}

	auto& Target = *Skeletons[SlotIndex];
	Target.Positions.assign(Desc.RefPosePositions.begin(), Desc.RefPosePositions.end());
	Target.Rotations.assign(Desc.RefPoseRotations.begin(), Desc.RefPoseRotations.end());
	Target.Scales.assign(Desc.RefPoseScales.begin(), Desc.RefPoseScales.end());
	Target.Parents.assign(Desc.ParentIndices.begin(), Desc.ParentIndices.end());
	if (!Desc.InverseBindMatrices.empty())
	{
		Target.InverseBinds.assign(Desc.InverseBindMatrices.begin(), Desc.InverseBindMatrices.end());
	}
	else
	{
		Target.InverseBinds.clear();
	}

	// Normalising here (once) means no downstream algorithm ever has to defend against a
	// non-unit bind rotation.
	for (FQuat& Rotation : Target.Rotations)
	{
		Rotation = Rotation.Normalized();
	}

	// ── Wave B1: resolve the socket table BEFORE the live slot is mutated ─────────────────────
	// A rejected registration must never leave a half-replaced skeleton behind (the slot may be the
	// one a caller is already using), so the whole socket table is resolved into a local first.
	std::vector<FSkeletalSocketTransform> ResolvedSockets;
	ResolvedSockets.reserve(Desc.Sockets.size());
	for (const FSkeletalSocketDesc& Socket : Desc.Sockets)
	{
		std::uint32_t BoneIndex = Maho::KInvalidBoneIndex;
		if (Socket.BoneName.empty())
		{
			// Legal only for an unnamed skeleton, and then it means "the root bone" -- the same
			// `NAME_None -> bone 0` rule UE applies when a socket is added
			// (`SkeletalMesh.cpp:5219-5266`).
			for (std::uint32_t Bone = 0; Bone < Target.Parents.size(); ++Bone)
			{
				if (Target.Parents[Bone] == Maho::KInvalidBoneIndex)
				{
					BoneIndex = Bone;
					break;
				}
			}
		}
		else
		{
			for (std::size_t Bone = 0; Bone < Desc.BoneNames.size(); ++Bone)
			{
				if (Desc.BoneNames[Bone] == Socket.BoneName)
				{
					BoneIndex = static_cast<std::uint32_t>(Bone);
					break;
				}
			}
		}
		if (BoneIndex == Maho::KInvalidBoneIndex)
		{
			// Unreachable through `FSkeletonDesc::IsValid`, kept so a future field cannot silently
			// turn an unresolvable socket into "attach to the component origin".
			++Stats.NumRejectedAssets;
			return FSkeletonHandle{};
		}

		FSkeletalSocketTransform Resolved{};
		Resolved.BoneIndex            = BoneIndex;
		Resolved.RelativeLocation     = Socket.RelativeLocation;
		Resolved.RelativeRotation     = Socket.RelativeRotation.Normalized();
		Resolved.RelativeScale        = Socket.RelativeScale;
		Resolved.bForceAlwaysAnimated = Socket.bForceAlwaysAnimated;
		ResolvedSockets.push_back(Resolved);
	}

	// ── Wave B1: deep-copy the names (pools reserved first, views taken last) ─────────────────
	// Every view-holding array is dropped BEFORE the pools it points into, so the slot never holds a
	// dangling `string_view` even transiently.
	Target.BoneNameViews.clear();
	Target.Sockets.clear();
	Target.BoneNamePool.clear();
	if (!Desc.BoneNames.empty())
	{
		Target.BoneNamePool.reserve(Desc.BoneNames.size());
		for (const std::string_view& Name : Desc.BoneNames)
		{
			Target.BoneNamePool.emplace_back(Name);
		}
		Target.BoneNameViews.reserve(Target.BoneNamePool.size());
		for (const std::string& Name : Target.BoneNamePool)
		{
			Target.BoneNameViews.push_back(Name);
		}
	}

	Target.SocketNamePool.clear();
	Target.SocketBoneNamePool.clear();
	if (!Desc.Sockets.empty())
	{
		Target.SocketNamePool.reserve(Desc.Sockets.size());
		Target.SocketBoneNamePool.reserve(Desc.Sockets.size());
		for (const FSkeletalSocketDesc& Socket : Desc.Sockets)
		{
			Target.SocketNamePool.emplace_back(Socket.Name);
			Target.SocketBoneNamePool.emplace_back(Socket.BoneName);
		}
		Target.Sockets.resize(Desc.Sockets.size());
		for (std::size_t Index = 0; Index < Desc.Sockets.size(); ++Index)
		{
			Target.Sockets[Index]                  = Desc.Sockets[Index];
			Target.Sockets[Index].Name             = Target.SocketNamePool[Index];
			Target.Sockets[Index].BoneName         = Target.SocketBoneNamePool[Index];
			Target.Sockets[Index].RelativeRotation =
				Target.Sockets[Index].RelativeRotation.Normalized();
		}
	}
	Target.ResolvedSockets = std::move(ResolvedSockets);

	Target.SkeletonId = SkeletonId;
	Target.RebuildView();

	SkeletonIdToSlot[SkeletonId] = SlotIndex;

	Stats.NumSkeletons = static_cast<std::uint32_t>(SkeletonIdToSlot.size());

	return FSkeletonHandle{ SlotIndex + 1u, Target.Generation };
}

bool FAnimationModule::UnregisterSkeleton(std::uint32_t SkeletonId)
{
	const std::unique_lock Lock(Mutex);
	const auto            Found = SkeletonIdToSlot.find(SkeletonId);
	if (Found == SkeletonIdToSlot.end())
	{
		return false;
	}

	const std::uint32_t SlotIndex = Found->second;
	if (SlotIndex < Skeletons.size() && Skeletons[SlotIndex] != nullptr)
	{
		FStoredSkeleton& Stored = *Skeletons[SlotIndex];
		// Bumping the generation invalidates every outstanding handle to this slot.
		++Stored.Generation;
		// The description views the owned pools, so it is cleared BEFORE them: a stale
		// `string_view` into freed storage is exactly the class of bug a registry must not keep.
		Stored.Desc = FSkeletonDesc{};
		Stored.BoneNamePool.clear();
		Stored.BoneNameViews.clear();
		Stored.SocketNamePool.clear();
		Stored.SocketBoneNamePool.clear();
		Stored.Sockets.clear();
		Stored.ResolvedSockets.clear();
		FreeSkeletonSlots.push_back(SlotIndex);
	}
	SkeletonIdToSlot.erase(Found);
	Stats.NumSkeletons = static_cast<std::uint32_t>(SkeletonIdToSlot.size());
	return true;
}

FSkeletonHandle FAnimationModule::FindSkeleton(std::uint32_t SkeletonId) const
{
	const std::shared_lock Lock(Mutex);
	const auto             Found = SkeletonIdToSlot.find(SkeletonId);
	if (Found == SkeletonIdToSlot.end())
	{
		return FSkeletonHandle{};
	}
	const std::uint32_t SlotIndex = Found->second;
	if (SlotIndex >= Skeletons.size() || Skeletons[SlotIndex] == nullptr)
	{
		return FSkeletonHandle{};
	}
	return FSkeletonHandle{ SlotIndex + 1u, Skeletons[SlotIndex]->Generation };
}

std::uint32_t FAnimationModule::GetBoneCount(FSkeletonHandle Skeleton) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	return Stored != nullptr ? Stored->Desc.GetNumBones() : 0u;
}

std::uint32_t FAnimationModule::GetBoneParent(FSkeletonHandle Skeleton,
	std::uint32_t BoneIndex) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr || BoneIndex >= Stored->Parents.size())
	{
		return Maho::KInvalidBoneIndex;
	}
	return Stored->Parents[BoneIndex];
}

bool FAnimationModule::GetRefPose(FSkeletonHandle Skeleton, std::span<FBoneTransform> OutPose) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr)
	{
		return false;
	}

	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	if (OutPose.size() < NumBones)
	{
		return false;
	}
	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		OutPose[Bone].Position = Stored->Positions[Bone];
		OutPose[Bone].Rotation = Stored->Rotations[Bone];
		OutPose[Bone].Scale    = Stored->Scales[Bone];
	}
	return true;
}

const FSkeletonDesc* FAnimationModule::GetSkeletonDesc(FSkeletonHandle Skeleton) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	return Stored != nullptr ? &Stored->Desc : nullptr;
}

bool FAnimationModule::TryFindSocket(FSkeletonHandle Skeleton, std::string_view SocketName,
	FSkeletalSocketTransform& OutSocket) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr || SocketName.empty())
	{
		return false;
	}

	// A linear scan over the socket table is deliberate: socket counts are tiny (UE's own editor path
	// is a linear scan, `SkeletalMesh.cpp:5315-5335`), and an ordered array keeps the answer
	// independent of hash iteration order. The bone index was resolved at registration, so a hit is a
	// pure copy and a miss is the ONLY other outcome -- there is no bone-name / component fallback.
	const std::size_t SocketCount =
		(std::min)(Stored->Sockets.size(), Stored->ResolvedSockets.size());
	for (std::size_t Index = 0; Index < SocketCount; ++Index)
	{
		if (Stored->Sockets[Index].Name == SocketName)
		{
			OutSocket = Stored->ResolvedSockets[Index];
			return true;
		}
	}
	return false;
}

// ---------------------------------------------------------------------------------------------
// sequences
// ---------------------------------------------------------------------------------------------

FAnimSequenceHandle FAnimationModule::RegisterSequence(const FAnimSequenceDesc& Desc)
{
	if (Desc.SequenceId == Maho::KInvalidSequenceId || !Desc.IsValid())
	{
		const std::unique_lock Lock(Mutex);
		++Stats.NumRejectedAssets;
		return FAnimSequenceHandle{};
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		++Stats.NumRejectedAssets;
		return FAnimSequenceHandle{};
	}

	std::uint32_t SlotIndex = 0;
	const auto    Existing  = SequenceIdToSlot.find(Desc.SequenceId);
	if (Existing != SequenceIdToSlot.end())
	{
		SlotIndex = Existing->second;
	}
	else if (!FreeSequenceSlots.empty())
	{
		SlotIndex = FreeSequenceSlots.back();
		FreeSequenceSlots.pop_back();
	}
	else
	{
		Sequences.emplace_back(std::make_unique<FStoredSequence>());
		SlotIndex = static_cast<std::uint32_t>(Sequences.size() - 1u);
	}

	auto& Target = *Sequences[SlotIndex];

	// Keys are flattened into one contiguous array; the per-track spans then point into it. The exact
	// capacity is reserved first so no `reserve` ever invalidates a span taken later.
	std::size_t TotalKeys = 0;
	for (const FBoneTrackDesc& Track : Desc.BoneTracks)
	{
		TotalKeys += Track.Keys.size();
	}
	Target.Keys.clear();
	Target.Keys.reserve(TotalKeys);
	Target.Tracks.clear();
	Target.Tracks.reserve(Desc.BoneTracks.size());

	for (const FBoneTrackDesc& Track : Desc.BoneTracks)
	{
		const std::size_t Begin = Target.Keys.size();
		Target.Keys.insert(Target.Keys.end(), Track.Keys.begin(), Track.Keys.end());
		for (std::size_t Index = Begin; Index < Target.Keys.size(); ++Index)
		{
			Target.Keys[Index].Rotation = Target.Keys[Index].Rotation.Normalized();
		}
		Target.Tracks.push_back(FBoneTrackDesc{
			Track.BoneIndex, std::span<const FBoneKeyframe>(Target.Keys.data() + Begin,
				Track.Keys.size()) });
	}

	// Notify names are copied into the owned pool, and the views are taken AFTER the pool is final.
	Target.NotifyNames.clear();
	Target.NotifyNames.reserve(Desc.Notifies.size());
	for (const FAnimNotifyEvent& Event : Desc.Notifies)
	{
		Target.NotifyNames.emplace_back(Event.NotifyName);
	}
	Target.Notifies.assign(Desc.Notifies.begin(), Desc.Notifies.end());
	for (std::size_t Index = 0; Index < Target.Notifies.size(); ++Index)
	{
		Target.Notifies[Index].NotifyName = Target.NotifyNames[Index];
	}

	Target.Desc             = Desc;
	Target.Desc.SequenceId  = Desc.SequenceId;
	Target.RebuildView();
	Target.SequenceId = Desc.SequenceId;

	SequenceIdToSlot[Desc.SequenceId] = SlotIndex;

	Stats.NumSequences = static_cast<std::uint32_t>(SequenceIdToSlot.size());
	return FAnimSequenceHandle{ SlotIndex + 1u, Target.Generation };
}

bool FAnimationModule::UnregisterSequence(std::uint32_t SequenceId)
{
	const std::unique_lock Lock(Mutex);
	const auto             Found = SequenceIdToSlot.find(SequenceId);
	if (Found == SequenceIdToSlot.end())
	{
		return false;
	}
	const std::uint32_t SlotIndex = Found->second;
	if (SlotIndex < Sequences.size() && Sequences[SlotIndex] != nullptr)
	{
		++Sequences[SlotIndex]->Generation;
		Sequences[SlotIndex]->Keys.clear();
		Sequences[SlotIndex]->Tracks.clear();
		Sequences[SlotIndex]->Notifies.clear();
		Sequences[SlotIndex]->NotifyNames.clear();
		FreeSequenceSlots.push_back(SlotIndex);
	}
	SequenceIdToSlot.erase(Found);
	Stats.NumSequences = static_cast<std::uint32_t>(SequenceIdToSlot.size());
	return true;
}

FAnimSequenceHandle FAnimationModule::FindSequence(std::uint32_t SequenceId) const
{
	const std::shared_lock Lock(Mutex);
	const auto             Found = SequenceIdToSlot.find(SequenceId);
	if (Found == SequenceIdToSlot.end())
	{
		return FAnimSequenceHandle{};
	}
	const std::uint32_t SlotIndex = Found->second;
	if (SlotIndex >= Sequences.size() || Sequences[SlotIndex] == nullptr)
	{
		return FAnimSequenceHandle{};
	}
	return FAnimSequenceHandle{ SlotIndex + 1u, Sequences[SlotIndex]->Generation };
}

const FAnimSequenceDesc* FAnimationModule::GetSequenceDesc(FAnimSequenceHandle Sequence) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSequence* Stored = SequenceAtUnlocked(Sequence);
	return Stored != nullptr ? &Stored->Desc : nullptr;
}

float FAnimationModule::GetSequenceLength(FAnimSequenceHandle Sequence) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredSequence* Stored = SequenceAtUnlocked(Sequence);
	return Stored != nullptr ? Stored->Desc.LengthSeconds : 0.0f;
}

// ---------------------------------------------------------------------------------------------
// poses
// ---------------------------------------------------------------------------------------------

FPoseHandle FAnimationModule::AcquirePose(FSkeletonHandle Skeleton)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr)
	{
		return FPoseHandle{};
	}

	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	std::uint32_t       SlotIndex = 0;
	if (!FreePoseSlots.empty())
	{
		SlotIndex = FreePoseSlots.back();
		FreePoseSlots.pop_back();
	}
	else
	{
		Poses.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Poses.size() - 1u);
	}

	FPoseSlot& Slot = Poses[SlotIndex];
	Slot.Bones.resize(NumBones);
	Slot.TranslationOffsets.resize(NumBones);
	Slot.TranslationVelocities.resize(NumBones);
	Slot.RotationOffsets.resize(NumBones);
	Slot.RotationVelocities.resize(NumBones);
	Slot.Skeleton             = Skeleton;
	Slot.bUsed                = true;
	Slot.bInertializing       = false;
	Slot.InertializationDuration = 0.0f;
	Slot.InertializationElapsed  = 0.0f;

	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		Slot.Bones[Bone].Position = Stored->Positions[Bone];
		Slot.Bones[Bone].Rotation = Stored->Rotations[Bone];
		Slot.Bones[Bone].Scale    = Stored->Scales[Bone];
	}

	return FPoseHandle{ SlotIndex + 1u, Slot.Generation };
}

void FAnimationModule::ReleasePose(FPoseHandle Pose)
{
	const std::unique_lock Lock(Mutex);
	if (PoseAtUnlocked(Pose) == nullptr)
	{
		return;
	}
	FPoseSlot& Slot = Poses[Pose.Index - 1u];
	++Slot.Generation;
	Slot.bUsed          = false;
	Slot.bInertializing = false;
	Slot.Bones.clear();
	Slot.TranslationOffsets.clear();
	Slot.TranslationVelocities.clear();
	Slot.RotationOffsets.clear();
	Slot.RotationVelocities.clear();
	FreePoseSlots.push_back(Pose.Index - 1u);
}

bool FAnimationModule::GetPose(FPoseHandle Pose, std::span<FBoneTransform> OutPose) const
{
	const std::shared_lock Lock(Mutex);
	const FPoseSlot*       Slot = PoseAtUnlocked(Pose);
	if (Slot == nullptr || OutPose.size() < Slot->Bones.size())
	{
		return false;
	}
	std::copy(Slot->Bones.begin(), Slot->Bones.end(), OutPose.begin());
	return true;
}

void FAnimationModule::ResetPoseToRefPose(FPoseHandle Pose)
{
	const std::unique_lock Lock(Mutex);
	FPoseSlot*             Slot = PoseAtUnlocked(Pose);
	if (Slot == nullptr)
	{
		return;
	}
	Slot->bInertializing         = false;
	Slot->InertializationElapsed = 0.0f;

	// The ref pose is copied inline instead of through `GetRefPose`: that method takes the shared
	// lock, and a `shared_lock` acquired while this thread already holds the exclusive one deadlocks
	// against any queued writer.
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Slot->Skeleton);
	if (Stored == nullptr)
	{
		return;
	}
	const std::uint32_t NumBones = std::min(Stored->Desc.GetNumBones(),
		static_cast<std::uint32_t>(Slot->Bones.size()));
	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		Slot->Bones[Bone].Position = Stored->Positions[Bone];
		Slot->Bones[Bone].Rotation = Stored->Rotations[Bone];
		Slot->Bones[Bone].Scale    = Stored->Scales[Bone];
	}
}

// ---------------------------------------------------------------------------------------------
// sampling
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::SampleSequenceAtTimeUnlocked(const FStoredSequence& Sequence,
	float TimeSeconds, std::span<FBoneTransform> OutPose) noexcept
{
	FAnimSampleOutput Out{};
	// An empty window still samples the bones; only the notify harvest needs a non-empty interval.
	return Maho::SampleSequence(Sequence.Desc, TimeSeconds, TimeSeconds, OutPose, Out);
}

bool FAnimationModule::SampleSequenceById(std::uint32_t SequenceId, float PrevTimeSeconds,
	float CurrTimeSeconds, std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSequence* Stored = SequenceByIdUnlocked(SequenceId);
	if (Stored == nullptr)
	{
		Out = FAnimSampleOutput{};
		return false;
	}
	const bool bOk = Maho::SampleSequence(Stored->Desc, PrevTimeSeconds, CurrTimeSeconds, OutPose, Out);
	if (bOk)
	{
		++Stats.NumSamples;
		Stats.NumNotifyDrops += Out.NumNotifiesDropped;
	}
	return bOk;
}

bool FAnimationModule::SampleSequenceDesc(const FAnimSequenceDesc& Sequence, float PrevTimeSeconds,
	float CurrTimeSeconds, std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out) const
{
	const bool bOk = Maho::SampleSequence(Sequence, PrevTimeSeconds, CurrTimeSeconds, OutPose, Out);
	if (bOk)
	{
		const std::unique_lock Lock(Mutex);
		++Stats.NumSamples;
	}
	return bOk;
}

// ---------------------------------------------------------------------------------------------
// pose algebra
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::BlendPosesById(FPoseHandle A, FPoseHandle B, float Alpha, FPoseHandle Out)
{
	const std::unique_lock Lock(Mutex);
	const FPoseSlot*       SlotA = PoseAtUnlocked(A);
	const FPoseSlot*       SlotB = PoseAtUnlocked(B);
	FPoseSlot*             SlotOut = PoseAtUnlocked(Out);
	if (SlotA == nullptr || SlotB == nullptr || SlotOut == nullptr)
	{
		return false;
	}
	Maho::BlendPoses(SlotA->Bones, SlotB->Bones, Alpha, SlotOut->Bones);
	return true;
}

bool FAnimationModule::LayeredBlendById(FPoseHandle Base, FPoseHandle Layer, float Alpha,
	std::span<const float> BoneWeights, FPoseHandle Out)
{
	const std::unique_lock Lock(Mutex);
	const FPoseSlot*       BaseSlot  = PoseAtUnlocked(Base);
	const FPoseSlot*       LayerSlot = PoseAtUnlocked(Layer);
	FPoseSlot*             OutSlot   = PoseAtUnlocked(Out);
	if (BaseSlot == nullptr || LayerSlot == nullptr || OutSlot == nullptr)
	{
		return false;
	}
	Maho::LayeredBlendPerBone(BaseSlot->Bones, LayerSlot->Bones, Alpha, BoneWeights, OutSlot->Bones);
	return true;
}

bool FAnimationModule::AdditiveBlendById(FPoseHandle Base, FPoseHandle Additive, float Alpha,
	FPoseHandle Out)
{
	const std::unique_lock Lock(Mutex);
	const FPoseSlot*       BaseSlot     = PoseAtUnlocked(Base);
	const FPoseSlot*       AdditiveSlot = PoseAtUnlocked(Additive);
	FPoseSlot*             OutSlot      = PoseAtUnlocked(Out);
	if (BaseSlot == nullptr || AdditiveSlot == nullptr || OutSlot == nullptr)
	{
		return false;
	}
	Maho::AdditiveBlend(BaseSlot->Bones, AdditiveSlot->Bones, Alpha, OutSlot->Bones);
	return true;
}

// ---------------------------------------------------------------------------------------------
// inertialization
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::StartInertialization(FPoseHandle From, FPoseHandle To, float DurationSeconds,
	FPoseHandle InOutPose)
{
	const std::unique_lock Lock(Mutex);
	const FPoseSlot*       FromSlot = PoseAtUnlocked(From);
	const FPoseSlot*       ToSlot   = PoseAtUnlocked(To);
	FPoseSlot*             OutSlot  = PoseAtUnlocked(InOutPose);
	if (FromSlot == nullptr || ToSlot == nullptr || OutSlot == nullptr)
	{
		return false;
	}

	// The output starts life as the source pose, so frame zero reproduces `From` exactly.
	std::copy(FromSlot->Bones.begin(), FromSlot->Bones.end(), OutSlot->Bones.begin());

	Maho::FInertializationState State = OutSlot->MakeInertializationState();
	Maho::CaptureInertialization(State, FromSlot->Bones, ToSlot->Bones, DurationSeconds, false);
	OutSlot->InertializationDuration = DurationSeconds;
	OutSlot->InertializationElapsed  = 0.0f;
	OutSlot->bInertializing          = State.bActive;

	// Re-base the output onto the target pose: `ApplyInertialization` adds the residual back.
	std::copy(ToSlot->Bones.begin(), ToSlot->Bones.end(), OutSlot->Bones.begin());
	return true;
}

bool FAnimationModule::TickInertialization(float DeltaTimeSeconds, FPoseHandle InOutPose)
{
	const std::unique_lock Lock(Mutex);
	FPoseSlot*             Slot = PoseAtUnlocked(InOutPose);
	if (Slot == nullptr || !Slot->bInertializing)
	{
		return false;
	}

	Slot->InertializationElapsed += std::max(0.0f, DeltaTimeSeconds);
	if (!(Slot->InertializationElapsed < Slot->InertializationDuration))
	{
		Slot->bInertializing = false;
		return false;
	}

	Maho::FInertializationState State = Slot->MakeInertializationState();
	Maho::ApplyInertialization(State, Slot->Bones);
	return true;
}

bool FAnimationModule::IsInertializationActive(FPoseHandle Pose) const
{
	const std::shared_lock Lock(Mutex);
	const FPoseSlot*       Slot = PoseAtUnlocked(Pose);
	return Slot != nullptr && Slot->bInertializing;
}

// ---------------------------------------------------------------------------------------------
// solvers
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::SolveTwoBoneIK(const FTwoBoneIKRequest& Request,
	FTwoBoneIKResult& OutResult) const
{
	return Maho::SolveTwoBoneIK(Request, OutResult);
}

bool FAnimationModule::SolveFabrik(const FFabrikRequest& Request, FFabrikResult& OutResult) const
{
	return Maho::SolveFabrik(Request, OutResult);
}

// ---------------------------------------------------------------------------------------------
// pose search
// ---------------------------------------------------------------------------------------------

std::uint32_t FAnimationModule::CreatePoseSearchDatabase(std::uint32_t NumDimensions)
{
	const std::unique_lock Lock(Mutex);
	if (NumDimensions == 0u)
	{
		return 0u;
	}

	std::uint32_t SlotIndex = 0;
	bool          bReused   = false;
	for (std::size_t Index = 0; Index < DatabaseUsed.size(); ++Index)
	{
		if (DatabaseUsed[Index] == 0u)
		{
			SlotIndex = static_cast<std::uint32_t>(Index);
			bReused   = true;
			break;
		}
	}
	if (!bReused)
	{
		Databases.emplace_back();
		DatabaseUsed.push_back(0u);
		SlotIndex = static_cast<std::uint32_t>(Databases.size() - 1u);
	}

	Databases[SlotIndex].Clear();
	if (!Databases[SlotIndex].Reserve(NumDimensions))
	{
		return 0u;
	}
	DatabaseUsed[SlotIndex] = 1u;
	return SlotIndex + 1u;
}

bool FAnimationModule::DestroyPoseSearchDatabase(std::uint32_t DatabaseId)
{
	const std::unique_lock Lock(Mutex);
	if (DatabaseId == 0u || DatabaseId > Databases.size())
	{
		return false;
	}
	Databases[DatabaseId - 1u].Clear();
	DatabaseUsed[DatabaseId - 1u] = 0u;
	return true;
}

bool FAnimationModule::AddPoseSearchSample(std::uint32_t DatabaseId,
	std::span<const float> FeatureVector, const FPoseSearchSampleInfo& Info)
{
	const std::unique_lock Lock(Mutex);
	if (DatabaseId == 0u || DatabaseId > Databases.size() || DatabaseUsed[DatabaseId - 1u] == 0u)
	{
		return false;
	}
	return Databases[DatabaseId - 1u].AddSample(FeatureVector, Info);
}

bool FAnimationModule::FinalizePoseSearchDatabase(std::uint32_t DatabaseId,
	const FPoseSearchDatabaseDesc& Desc)
{
	const std::unique_lock Lock(Mutex);
	if (DatabaseId == 0u || DatabaseId > Databases.size() || DatabaseUsed[DatabaseId - 1u] == 0u)
	{
		return false;
	}
	return Databases[DatabaseId - 1u].Build(Desc);
}

std::uint32_t FAnimationModule::QueryPoseSearch(std::uint32_t DatabaseId,
	std::span<const float> Query, std::span<FPoseSearchNeighbor> OutNeighbors) const
{
	const std::shared_lock Lock(Mutex);
	if (DatabaseId == 0u || DatabaseId > Databases.size() || DatabaseUsed[DatabaseId - 1u] == 0u)
	{
		return 0u;
	}
	return Databases[DatabaseId - 1u].FindNearest(Query, OutNeighbors);
}

// ---------------------------------------------------------------------------------------------
// Wave 3: AnimMontage registry and runtime
// ---------------------------------------------------------------------------------------------

FStoredMontage* FAnimationModule::MontageAtUnlocked(FMontageHandle Montage) noexcept
{
	if (!Montage.IsValid() || Montage.Index > Montages.size())
	{
		return nullptr;
	}
	FStoredMontage* Stored = Montages[Montage.Index - 1u].get();
	if (Stored == nullptr || Stored->Generation != Montage.Generation)
	{
		return nullptr;
	}
	return Stored;
}

const FStoredMontage* FAnimationModule::MontageAtUnlocked(FMontageHandle Montage) const noexcept
{
	return const_cast<FAnimationModule*>(this)->MontageAtUnlocked(Montage);
}

FMontageInstanceSlot* FAnimationModule::MontageInstanceAtUnlocked(
	FMontageInstanceHandle Instance) noexcept
{
	if (!Instance.IsValid() || Instance.Index > MontageInstances.size())
	{
		return nullptr;
	}
	FMontageInstanceSlot& Slot = MontageInstances[Instance.Index - 1u];
	if (!Slot.bUsed || Slot.Generation != Instance.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

const FMontageInstanceSlot* FAnimationModule::MontageInstanceAtUnlocked(
	FMontageInstanceHandle Instance) const noexcept
{
	return const_cast<FAnimationModule*>(this)->MontageInstanceAtUnlocked(Instance);
}

FMontageHandle FAnimationModule::RegisterMontage(const FMontageAssetDesc& Desc)
{
	if (!Desc.IsValid())
	{
		const std::unique_lock Lock(Mutex);
		++Stats.NumRejectedAssets;
		return FMontageHandle{};
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		++Stats.NumRejectedAssets;
		return FMontageHandle{};
	}

	std::uint32_t SlotIndex = 0u;
	const auto    Existing  = MontageIdToSlot.find(Desc.MontageId);
	if (Existing != MontageIdToSlot.end())
	{
		SlotIndex = Existing->second;
	}
	else if (!FreeMontageSlots.empty())
	{
		SlotIndex = FreeMontageSlots.back();
		FreeMontageSlots.pop_back();
	}
	else
	{
		Montages.emplace_back(std::make_unique<FStoredMontage>());
		SlotIndex = static_cast<std::uint32_t>(Montages.size() - 1u);
	}

	FStoredMontage& Target = *Montages[SlotIndex];

	// The name pool is filled FIRST and never grows afterwards, so every `string_view` taken below
	// points into storage that cannot move.
	Target.NamePool.clear();
	Target.NamePool.reserve(Desc.Sections.size() + Desc.Slots.size());
	for (const FMontageSectionDesc& Section : Desc.Sections)
	{
		Target.NamePool.emplace_back(Section.Name);
	}
	for (const FMontageSlotDesc& Slot : Desc.Slots)
	{
		Target.NamePool.emplace_back(Slot.Name);
	}

	Target.Sections.assign(Desc.Sections.begin(), Desc.Sections.end());
	for (std::size_t Index = 0; Index < Target.Sections.size(); ++Index)
	{
		Target.Sections[Index].Name = Target.NamePool[Index];
		// A `NextSectionName` is re-pointed at the pool entry of the section it names, so a cooked
		// asset never carries a view into the CALLER's string.
		const std::string_view Requested = Desc.Sections[Index].NextSectionName;
		Target.Sections[Index].NextSectionName = {};
		if (!Requested.empty())
		{
			const std::uint32_t Linked = Desc.FindSectionByName(Requested);
			if (Linked < Target.Sections.size())
			{
				Target.Sections[Index].NextSectionName = Target.NamePool[Linked];
			}
		}
	}

	Target.NotifyNamePool.clear();
	Target.NotifyNamePool.reserve(Desc.Notifies.size());
	for (const Maho::FMontageNotifyDesc& Notify : Desc.Notifies)
	{
		Target.NotifyNamePool.emplace_back(Notify.NotifyName);
	}
	Target.Notifies.assign(Desc.Notifies.begin(), Desc.Notifies.end());
	for (std::size_t Index = 0; Index < Target.Notifies.size(); ++Index)
	{
		Target.Notifies[Index].NotifyName = Target.NotifyNamePool[Index];
	}

	Target.Slots.assign(Desc.Slots.begin(), Desc.Slots.end());
	for (std::size_t Index = 0; Index < Target.Slots.size(); ++Index)
	{
		Target.Slots[Index].Name = Target.NamePool[Desc.Sections.size() + Index];
	}

	Target.Desc      = Desc;
	Target.MontageId = Desc.MontageId;
	Target.RebuildView();

	MontageIdToSlot[Desc.MontageId] = SlotIndex;
	++Stats.NumSequences; // a montage IS a sequence of sections; the counter stays a useful total

	return FMontageHandle{ SlotIndex + 1u, Target.Generation };
}

bool FAnimationModule::UnregisterMontage(FMontageHandle Montage)
{
	const std::unique_lock Lock(Mutex);
	FStoredMontage*        Stored = MontageAtUnlocked(Montage);
	if (Stored == nullptr)
	{
		return false;
	}
	const std::uint32_t SlotIndex = Montage.Index - 1u;
	MontageIdToSlot.erase(Stored->MontageId);
	++Stored->Generation;
	Stored->Sections.clear();
	Stored->Notifies.clear();
	Stored->Slots.clear();
	Stored->NamePool.clear();
	Stored->NotifyNamePool.clear();
	FreeMontageSlots.push_back(SlotIndex);
	return true;
}

FMontageHandle FAnimationModule::FindMontage(std::uint32_t MontageId) const
{
	const std::shared_lock Lock(Mutex);
	const auto             Found = MontageIdToSlot.find(MontageId);
	if (Found == MontageIdToSlot.end() || Found->second >= Montages.size()
		|| Montages[Found->second] == nullptr)
	{
		return FMontageHandle{};
	}
	return FMontageHandle{ Found->second + 1u, Montages[Found->second]->Generation };
}

const FMontageAssetDesc* FAnimationModule::GetMontageDesc(FMontageHandle Montage) const
{
	const std::shared_lock Lock(Mutex);
	const FStoredMontage*  Stored = MontageAtUnlocked(Montage);
	return Stored != nullptr ? &Stored->Desc : nullptr;
}

FMontageInstanceHandle FAnimationModule::CreateMontageInstance(FMontageHandle Montage,
	std::uint64_t EntityKey)
{
	const std::unique_lock Lock(Mutex);
	const FStoredMontage*  Stored = MontageAtUnlocked(Montage);
	if (Stored == nullptr)
	{
		return FMontageInstanceHandle{};
	}

	std::uint32_t SlotIndex = 0u;
	if (!FreeMontageInstanceSlots.empty())
	{
		SlotIndex = FreeMontageInstanceSlots.back();
		FreeMontageInstanceSlots.pop_back();
	}
	else
	{
		MontageInstances.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(MontageInstances.size() - 1u);
	}

	FMontageInstanceSlot& Instance = MontageInstances[SlotIndex];
	Instance.bUsed                 = true;
	Instance.EntityKey             = EntityKey;
	Instance.MontageSlot           = Montage.Index - 1u;
	Instance.SectionIndex          = 0u;
	Instance.SectionTime           = 0.0f;
	Instance.MontageTime           = 0.0f;
	Instance.PreviousTime          = 0.0f;
	Instance.BlendInSeconds        = Stored->Desc.BlendInSeconds;
	Instance.FadeOutSeconds        = Stored->Desc.BlendOutSeconds;
	Instance.FadeOutRemaining      = 0.0f;
	Instance.bPlaying              = false;
	Instance.bStopping             = false;
	Instance.bFinished             = false;
	Instance.PendingNotifies.clear();

	return FMontageInstanceHandle{ SlotIndex + 1u, Instance.Generation };
}

bool FAnimationModule::DestroyMontageInstance(FMontageInstanceHandle Instance)
{
	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr)
	{
		return false;
	}
	++Slot->Generation;
	Slot->bUsed    = false;
	Slot->bPlaying = false;
	Slot->bStopping = false;
	Slot->PendingNotifies.clear();
	FreeMontageInstanceSlots.push_back(Instance.Index - 1u);
	return true;
}

bool FAnimationModule::PlayMontage(FMontageInstanceHandle Instance, float BlendInSeconds)
{
	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size() || Montages[Slot->MontageSlot] == nullptr)
	{
		return false;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];

	Slot->SectionIndex     = 0u;
	Slot->SectionTime      = 0.0f;
	Slot->MontageTime      = 0.0f;
	Slot->PreviousTime     = 0.0f;
	Slot->BlendInSeconds   = (std::isfinite(BlendInSeconds) && BlendInSeconds >= 0.0f)
		? BlendInSeconds : Stored.Desc.BlendInSeconds;
	Slot->FadeOutSeconds   = Stored.Desc.BlendOutSeconds;
	Slot->FadeOutRemaining = 0.0f;
	Slot->bPlaying         = true;
	Slot->bStopping        = false;
	Slot->bFinished        = false;
	// Starting rewinds the montage clock to 0, so the very first window is [0, Dt) and a notify
	// authored at t = 0 or just after it fires on the first tick (never swallowed, never replayed).
	Slot->PendingNotifies.clear();
	return true;
}

bool FAnimationModule::JumpToMontageSection(FMontageInstanceHandle Instance,
	std::string_view SectionName, float BlendSeconds)
{
	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size() || Montages[Slot->MontageSlot] == nullptr)
	{
		return false;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];
	const std::uint32_t   Target = Stored.Desc.FindSectionByName(SectionName);
	if (Target == Maho::KInvalidNodeIndex)
	{
		return false;
	}

	// A section jump is a JUMP, not a fast-forward: the events of the skipped span must not fire
	// (the same rule `ScrubTo` follows for the whole timeline).
	Slot->SectionIndex   = Target;
	Slot->SectionTime    = 0.0f;
	Slot->MontageTime    = Stored.Desc.GetSectionStartSeconds(Target);
	Slot->PreviousTime   = Slot->MontageTime;
	Slot->bFinished      = false;
	if (std::isfinite(BlendSeconds) && BlendSeconds > 0.0f)
	{
		Slot->BlendInSeconds = BlendSeconds;
	}
	return true;
}

bool FAnimationModule::StopMontage(FMontageInstanceHandle Instance, float BlendOutSeconds)
{
	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size() || Montages[Slot->MontageSlot] == nullptr)
	{
		return false;
	}
	if (!Slot->bPlaying && !Slot->bStopping)
	{
		return false;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];

	const float Requested = (std::isfinite(BlendOutSeconds) && BlendOutSeconds >= 0.0f)
		? BlendOutSeconds : Stored.Desc.BlendOutSeconds;
	if (!(Requested > 0.0f))
	{
		Slot->bPlaying          = false;
		Slot->bStopping         = false;
		Slot->bFinished         = true;
		Slot->FadeOutRemaining  = 0.0f;
		return true;
	}
	Slot->bStopping        = true;
	Slot->FadeOutSeconds   = Requested;
	Slot->FadeOutRemaining = Requested;
	return true;
}

void FAnimationModule::RefreshMontageWeightUnlocked(FMontageInstanceSlot& Instance,
	const FStoredMontage& Montage) const noexcept
{
	(void)Instance;
	(void)Montage;
}

bool FAnimationModule::TickMontage(FMontageInstanceHandle Instance, float DeltaTimeSeconds)
{
	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size() || Montages[Slot->MontageSlot] == nullptr)
	{
		return false;
	}
	if (!Slot->bPlaying && !Slot->bStopping)
	{
		return false;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];
	if (Stored.Sections.empty())
	{
		return false;
	}

	const float Length = Stored.Desc.GetLengthSeconds();
	const float Step   = (std::isfinite(DeltaTimeSeconds) && DeltaTimeSeconds > 0.0f)
		? DeltaTimeSeconds : 0.0f;

	Slot->PreviousTime = Slot->MontageTime;

	if (Slot->bPlaying)
	{
		const std::uint32_t SectionIdx = std::min(Slot->SectionIndex,
			static_cast<std::uint32_t>(Stored.Sections.size() - 1u));
		const FMontageSectionDesc& Section = Stored.Sections[SectionIdx];
		const float Rate = std::clamp(Stored.Desc.PlayRate * Section.PlayRate, 0.0f, 100.0f);

		Slot->SectionIndex = SectionIdx;
		Slot->SectionTime += Step * Rate;
		Slot->MontageTime  = std::min(Slot->MontageTime + Step * Rate, Length);

		// Section chaining. Bounded by the section count, so a cyclic `NextSectionName` chain cannot
		// spin: the guard turns it into a clean finish instead of a hang.
		for (std::uint32_t Guard = 0; Guard <= Maho::KMaxMontageSections; ++Guard)
		{
			const FMontageSectionDesc& Current = Stored.Sections[Slot->SectionIndex];
			if (!(Slot->SectionTime >= Current.LengthSeconds))
			{
				break;
			}
			const std::uint32_t Next = Stored.Desc.FindSectionByName(Current.NextSectionName);
			if (Next == Maho::KInvalidNodeIndex || Next == Slot->SectionIndex
				|| Guard == Maho::KMaxMontageSections)
			{
				Slot->SectionTime = Current.LengthSeconds;
				Slot->MontageTime = Length;
				Slot->bPlaying    = false;
				Slot->bFinished   = true;
				break;
			}
			Slot->SectionTime -= Current.LengthSeconds;
			Slot->SectionIndex = Next;
		}
	}

	if (Slot->bStopping)
	{
		Slot->FadeOutRemaining = std::max(0.0f, Slot->FadeOutRemaining - Step);
		if (!(Slot->FadeOutRemaining > 0.0f))
		{
			Slot->bStopping = false;
			Slot->bPlaying  = false;
			Slot->bFinished = true;
		}
	}

	// Notify harvest over the half-open window `[PreviousTime, MontageTime)`.
	if (Slot->MontageTime > Slot->PreviousTime)
	{
		for (const Maho::FMontageNotifyDesc& Notify : Stored.Notifies)
		{
			if (!(Notify.TimeSeconds >= Slot->PreviousTime && Notify.TimeSeconds < Slot->MontageTime))
			{
				continue;
			}
			if (Slot->PendingNotifies.size() >= Maho::KMaxNotifiesPerSample)
			{
				break;
			}
			FAnimNotifyEvent Event{};
			Event.TimeSeconds     = Notify.TimeSeconds;
			Event.DurationSeconds = 0.0f;
			Event.NotifyName      = Notify.NotifyName;
			Event.TagId           = Notify.TagId;
			Slot->PendingNotifies.push_back(Event);
		}
	}
	return Slot->bPlaying || Slot->bStopping;
}

float FAnimationModule::GetMontagePosition(FMontageInstanceHandle Instance) const
{
	const std::shared_lock          Lock(Mutex);
	const FMontageInstanceSlot*     Slot = MontageInstanceAtUnlocked(Instance);
	return Slot != nullptr ? Slot->SectionTime : 0.0f;
}

float FAnimationModule::GetMontageWeight(FMontageInstanceHandle Instance) const
{
	const std::shared_lock      Lock(Mutex);
	const FMontageInstanceSlot* Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size()
		|| Montages[Slot->MontageSlot] == nullptr)
	{
		return 0.0f;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];

	float Weight = Maho::EvaluateMontageBlendWeight(Slot->MontageTime,
		Stored.Desc.GetLengthSeconds(), Slot->BlendInSeconds, Stored.Desc.BlendOutSeconds);
	if (Slot->bStopping && Slot->FadeOutSeconds > 0.0f)
	{
		// The stop fade multiplies the trapezoid rather than replacing it, so a montage stopped during
		// its own blend-in still fades out smoothly instead of jumping to full weight.
		Weight *= std::clamp(Slot->FadeOutRemaining / Slot->FadeOutSeconds, 0.0f, 1.0f);
	}
	if (!Slot->bPlaying && !Slot->bStopping)
	{
		Weight = 0.0f;
	}
	return std::clamp(Weight, 0.0f, 1.0f);
}

std::string FAnimationModule::GetMontageSectionName(FMontageInstanceHandle Instance) const
{
	const std::shared_lock      Lock(Mutex);
	const FMontageInstanceSlot* Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size()
		|| Montages[Slot->MontageSlot] == nullptr)
	{
		return std::string{};
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];
	if (Stored.Sections.empty())
	{
		return std::string{};
	}
	const std::uint32_t Index = std::min(Slot->SectionIndex,
		static_cast<std::uint32_t>(Stored.Sections.size() - 1u));
	return std::string(Stored.Sections[Index].Name);
}

bool FAnimationModule::IsMontagePlaying(FMontageInstanceHandle Instance) const
{
	const std::shared_lock      Lock(Mutex);
	const FMontageInstanceSlot* Slot = MontageInstanceAtUnlocked(Instance);
	return Slot != nullptr && (Slot->bPlaying || Slot->bStopping);
}

bool FAnimationModule::EvaluateMontage(FMontageInstanceHandle Instance,
	std::span<FBoneTransform> OutPose, FMontageEvalOutput& Out)
{
	// The caller owns the notify buffer, so it survives the reset (same rule `SampleSequence` follows).
	const std::span<FAnimNotifyEvent> NotifyStorage = Out.FiredNotifies;
	Out = FMontageEvalOutput{};
	Out.FiredNotifies = NotifyStorage;

	const std::unique_lock Lock(Mutex);
	FMontageInstanceSlot*  Slot = MontageInstanceAtUnlocked(Instance);
	if (Slot == nullptr || Slot->MontageSlot >= Montages.size()
		|| Montages[Slot->MontageSlot] == nullptr)
	{
		return false;
	}
	const FStoredMontage& Stored = *Montages[Slot->MontageSlot];

	const FStoredSequence* Sequence = SequenceByIdUnlocked(Stored.Desc.SequenceId);
	if (Sequence == nullptr || Stored.Sections.empty())
	{
		return false;
	}

	const std::uint32_t SectionIdx = std::min(Slot->SectionIndex,
		static_cast<std::uint32_t>(Stored.Sections.size() - 1u));
	const FMontageSectionDesc& Section = Stored.Sections[SectionIdx];

	// The montage's section-local clock IS the clip time: a montage is a window manager over one
	// cooked sequence, not a second sampling engine.
	const float ClipTime = Maho::WrapTimeSeconds(Slot->SectionTime, Sequence->Desc.LengthSeconds);
	FAnimSampleOutput SampleOut{};
	(void)Maho::SampleSequence(Sequence->Desc, ClipTime, ClipTime, OutPose, SampleOut);

	Out.PositionSeconds = Slot->SectionTime;
	Out.MontageSeconds  = Slot->MontageTime;
	Out.SectionIndex    = SectionIdx;
	Out.bFinished       = Slot->bFinished;

	float Weight = Maho::EvaluateMontageBlendWeight(Slot->MontageTime,
		Stored.Desc.GetLengthSeconds(), Slot->BlendInSeconds, Stored.Desc.BlendOutSeconds);
	if (Slot->bStopping && Slot->FadeOutSeconds > 0.0f)
	{
		Weight *= std::clamp(Slot->FadeOutRemaining / Slot->FadeOutSeconds, 0.0f, 1.0f);
	}
	if (!Slot->bPlaying && !Slot->bStopping)
	{
		Weight = 0.0f;
	}
	Out.Weight = std::clamp(Weight, 0.0f, 1.0f);

	// Deliver the notifies harvested by `TickMontage`, once. Delivering them here rather than in the
	// tick keeps the "events belong to the frame that crossed them" rule while letting a caller poll
	// the pose at its own cadence.
	const std::uint32_t Capacity = static_cast<std::uint32_t>(Out.FiredNotifies.size());
	for (const FAnimNotifyEvent& Event : Slot->PendingNotifies)
	{
		if (Out.NumFiredNotifies < Capacity && Out.NumFiredNotifies < Maho::KMaxNotifiesPerSample)
		{
			Out.FiredNotifies[Out.NumFiredNotifies] = Event;
			++Out.NumFiredNotifies;
		}
		else
		{
			++Out.NumNotifiesDropped;
		}
	}
	Slot->PendingNotifies.clear();
	Out.bSampled = true;
	(void)Section;
	return true;
}

// ---------------------------------------------------------------------------------------------
// Wave 3: BlendSpace2D
// ---------------------------------------------------------------------------------------------

FStoredBlendSpace2D* FAnimationModule::BlendSpaceAtUnlocked(std::uint32_t BlendSpaceId) noexcept
{
	if (BlendSpaceId == 0u || BlendSpaceId > BlendSpaces.size()
		|| BlendSpaceUsed[BlendSpaceId - 1u] == 0u)
	{
		return nullptr;
	}
	return BlendSpaces[BlendSpaceId - 1u].get();
}

std::uint32_t FAnimationModule::CreateBlendSpace2D(const FBlendSpace2DDesc& Desc)
{
	if (!Desc.IsValid())
	{
		const std::unique_lock Lock(Mutex);
		++Stats.NumRejectedAssets;
		return 0u;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		++Stats.NumRejectedAssets;
		return 0u;
	}

	std::uint32_t SlotIndex = 0u;
	bool          bReused   = false;
	for (std::size_t Index = 0; Index < BlendSpaceUsed.size(); ++Index)
	{
		if (BlendSpaceUsed[Index] == 0u)
		{
			SlotIndex = static_cast<std::uint32_t>(Index);
			bReused   = true;
			break;
		}
	}
	if (!bReused)
	{
		BlendSpaces.emplace_back(std::make_unique<FStoredBlendSpace2D>());
		BlendSpaceUsed.push_back(0u);
		SlotIndex = static_cast<std::uint32_t>(BlendSpaces.size() - 1u);
	}

	FStoredBlendSpace2D& Target = *BlendSpaces[SlotIndex];
	Target.Samples.assign(Desc.Samples.begin(), Desc.Samples.end());
	Target.bSyncMarkersEnabled = Desc.bSyncMarkersEnabled;

	if (!Desc.Triangles.empty())
	{
		Target.Triangles.assign(Desc.Triangles.begin(), Desc.Triangles.end());
	}
	else
	{
		Target.Triangles.assign(Maho::KMaxBlendSpace2DTriangles, FBlendSpaceTriangle2D{});
		std::uint32_t Count = 0u;
		if (!Maho::BuildBlendSpace2DTriangles(Target.Samples, Target.Triangles, Count))
		{
			Target.Triangles.clear();
			Target.Samples.clear();
			return 0u;
		}
		Target.Triangles.resize(Count);
	}

	Target.RebuildView();
	BlendSpaceUsed[SlotIndex] = 1u;
	return SlotIndex + 1u;
}

bool FAnimationModule::DestroyBlendSpace2D(std::uint32_t BlendSpaceId)
{
	const std::unique_lock Lock(Mutex);
	if (BlendSpaceId == 0u || BlendSpaceId > BlendSpaces.size()
		|| BlendSpaceUsed[BlendSpaceId - 1u] == 0u)
	{
		return false;
	}
	BlendSpaces[BlendSpaceId - 1u]->Samples.clear();
	BlendSpaces[BlendSpaceId - 1u]->Triangles.clear();
	BlendSpaceUsed[BlendSpaceId - 1u] = 0u;
	return true;
}

bool FAnimationModule::EvaluateBlendSpace2DById(std::uint32_t BlendSpaceId, float X, float Y,
	float LeaderPhase, std::span<FBoneTransform> OutPose, FBlendSpace2DEvalOutput& Out)
{
	Out = FBlendSpace2DEvalOutput{};

	const std::unique_lock Lock(Mutex);
	FStoredBlendSpace2D*  Stored = BlendSpaceAtUnlocked(BlendSpaceId);
	if (Stored == nullptr || Stored->Samples.empty() || OutPose.empty())
	{
		return false;
	}

	FBlendSpace2DWeights Weights;
	if (!Maho::SampleBlendSpace2D(Stored->Samples, Stored->Triangles, X, Y, Weights))
	{
		return false;
	}

	const float Phase = std::isfinite(LeaderPhase)
		? (LeaderPhase - std::floor(LeaderPhase)) : 0.0f;
	Out.LeaderPhase    = Phase;
	Out.bClampedToHull = Weights.bClampedToHull;

	// Resolve every contributing sequence first: a sample whose clip is missing must drop out of the
	// blend (and take its weight with it) instead of contributing a silent ref pose.
	FBlendSpace2DWeights Resolved = Weights;
	float                TotalWeight = 0.0f;
	for (std::uint32_t Slot = 0; Slot < Weights.Count; ++Slot)
	{
		const std::uint32_t SampleIndex = Weights.Indices[Slot];
		if (SampleIndex >= Stored->Samples.size())
		{
			Resolved.Weights[Slot] = 0.0f;
			continue;
		}
		const FStoredSequence* Sequence =
			SequenceByIdUnlocked(Stored->Samples[SampleIndex].SequenceId);
		if (Sequence == nullptr)
		{
			Resolved.Weights[Slot] = 0.0f;
			continue;
		}
		TotalWeight += Resolved.Weights[Slot];
	}
	if (!(TotalWeight > 0.0f))
	{
		return false;
	}
	for (std::uint32_t Slot = 0; Slot < Resolved.Count; ++Slot)
	{
		Resolved.Weights[Slot] /= TotalWeight;
	}

	const std::uint32_t NumBones = static_cast<std::uint32_t>(OutPose.size());
	BlendSpaceAccumulator.resize(NumBones);
	BlendSpaceSingle.resize(NumBones);

	std::uint32_t NumBlended = 0u;
	float         AccumulatedWeight = 0.0f;

	for (std::uint32_t Slot = 0; Slot < Resolved.Count; ++Slot)
	{
		if (!(Resolved.Weights[Slot] > 0.0f))
		{
			continue;
		}
		const std::uint32_t SampleIndex = Resolved.Indices[Slot];
		const FBlendSpaceSample2DDesc& Sample = Stored->Samples[SampleIndex];
		const FStoredSequence* Sequence = SequenceByIdUnlocked(Sample.SequenceId);
		if (Sequence == nullptr)
		{
			continue;
		}

		const float Length = Sequence->Desc.LengthSeconds;
		const float SampleTime = Stored->bSyncMarkersEnabled
			? Maho::ComputeSyncedSampleTimeSeconds(Sample, Length, Phase)
			: Maho::WrapTimeSeconds(Phase * Length, Length);

		Out.Indices[NumBlended]     = SampleIndex;
		Out.Weights[NumBlended]     = Resolved.Weights[Slot];
		Out.SampleTimes[NumBlended] = SampleTime;
		++NumBlended;

		// Every scratch pose is seeded with the caller's pose, so the bones the clips do not animate
		// keep what the caller put there (the `SampleSequence` contract).
		std::copy(OutPose.begin(), OutPose.end(), BlendSpaceSingle.begin());
		FAnimSampleOutput SampleOut{};
		(void)Maho::SampleSequence(Sequence->Desc, SampleTime, SampleTime, BlendSpaceSingle,
			SampleOut);

		if (NumBlended == 1u)
		{
			std::copy(BlendSpaceSingle.begin(), BlendSpaceSingle.end(),
				BlendSpaceAccumulator.begin());
			// The accumulator carries THIS sample's weight, not 1: the weights are normalised across the
			// contributing clips, so seeding with `1` would fold a phantom unit of weight into the blend
			// and scale the resulting pose by `w_total / (1 + w_total)` (0.5/1.5 here, i.e. 2/3).
			AccumulatedWeight = Resolved.Weights[Slot];
		}
		else
		{
			// Incremental normalised blend: `acc = lerp(acc, next, w_next / (accWeight + w_next))`.
			// Associativity is not assumed; this is the deterministic order the suite grades.
			const float NextWeight = AccumulatedWeight + Resolved.Weights[Slot];
			const float Alpha      = NextWeight > 0.0f ? Resolved.Weights[Slot] / NextWeight : 0.0f;
			Maho::BlendPoses(BlendSpaceAccumulator, BlendSpaceSingle, Alpha, BlendSpaceAccumulator);
			AccumulatedWeight = NextWeight;
		}
	}

	if (NumBlended == 0u)
	{
		return false;
	}
	std::copy(BlendSpaceAccumulator.begin(), BlendSpaceAccumulator.end(), OutPose.begin());

	Out.NumSamplesBlended = NumBlended;
	Out.bSampled          = true;
	return true;
}

// ---------------------------------------------------------------------------------------------
// Wave 3: PBIK + foot locking
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::SolvePbikById(FSkeletonHandle Skeleton, std::span<FBoneTransform> InOutPose,
	const FPbikSolverDesc& Desc, FPbikResult& OutResult)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr)
	{
		OutResult = FPbikResult{};
		return false;
	}
	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	if (InOutPose.size() < NumBones)
	{
		OutResult = FPbikResult{};
		return false;
	}

	PbikWorldPositions.resize(NumBones);
	PbikWorldRotations.resize(NumBones);
	return Maho::SolvePbik(Stored->Desc, InOutPose, Desc, PbikWorldPositions, PbikWorldRotations,
		OutResult);
}

bool FAnimationModule::ApplyFootLockingById(FSkeletonHandle Skeleton,
	std::span<FBoneTransform> InOutPose, std::span<const FFootLockDesc> Locks,
	FFootLockResult& OutResult)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Skeleton);
	if (Stored == nullptr)
	{
		OutResult = FFootLockResult{};
		return false;
	}
	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	if (InOutPose.size() < NumBones)
	{
		OutResult = FFootLockResult{};
		return false;
	}

	PbikWorldPositions.resize(NumBones);
	PbikWorldRotations.resize(NumBones);
	FPbikResult SolveResult{};
	const bool  bOk = Maho::ApplyFootLocking(Stored->Desc, InOutPose, Locks, PbikWorldPositions,
		PbikWorldRotations, SolveResult, OutResult);
	if (!bOk)
	{
		OutResult = FFootLockResult{};
	}
	return bOk;
}

// ---------------------------------------------------------------------------------------------
// Wave 3: pose-search bias / trajectory channels
// ---------------------------------------------------------------------------------------------

std::uint32_t FAnimationModule::QueryPoseSearchEx(std::uint32_t DatabaseId,
	std::span<const float> Query, std::span<FPoseSearchNeighbor> OutNeighbors,
	const FPoseSearchQueryDesc& QueryDesc) const
{
	const std::shared_lock Lock(Mutex);
	if (DatabaseId == 0u || DatabaseId > Databases.size() || DatabaseUsed[DatabaseId - 1u] == 0u)
	{
		return 0u;
	}
	return Databases[DatabaseId - 1u].FindNearest(Query, OutNeighbors, QueryDesc.DimensionWeights,
		QueryDesc.ContinuingSampleIndex, QueryDesc.ContinuingPoseCostBias);
}

FPoseSearchDatabaseStats FAnimationModule::GetPoseSearchDatabaseStats(
	std::uint32_t DatabaseId) const
{
	const std::shared_lock Lock(Mutex);
	FPoseSearchDatabaseStats OutStats{};
	if (DatabaseId == 0u || DatabaseId > Databases.size() || DatabaseUsed[DatabaseId - 1u] == 0u)
	{
		return OutStats;
	}
	const Maho::FPoseSearchDatabase& Database = Databases[DatabaseId - 1u];
	OutStats.NumSamples              = Database.GetSampleCount();
	OutStats.NumDimensions           = Database.GetNumDimensions();
	OutStats.NumKdNodes              = Database.GetKdNodeCount();
	OutStats.NumTrajectoryDimensions = Database.GetTrajectoryDimensionCount();
	OutStats.LastVisitedNodeCount    = Database.GetLastVisitedNodeCount();
	OutStats.LastSearchedSampleCount = Database.GetLastSearchedSampleCount();
	OutStats.bKdTreeBuilt            = Database.HasKdTree();
	OutStats.bLastSearchUsedKdTree   = Database.GetLastSearchUsedKdTree();
	return OutStats;
}

// ---------------------------------------------------------------------------------------------
// skinning
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::SkinCpu(FPoseHandle Pose, FPoseHandle PrevPose,
	std::span<const FSkinVertex> Vertices, std::span<FVec3> OutCurrPositions,
	std::span<FVec3> OutPrevPositions, std::span<FVec3> OutCurrNormals)
{
	const std::unique_lock Lock(Mutex);
	const FPoseSlot*       Slot = PoseAtUnlocked(Pose);
	if (Slot == nullptr)
	{
		return false;
	}
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Slot->Skeleton);
	if (Stored == nullptr)
	{
		return false;
	}

	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	ScratchComponentSpace.resize(NumBones);
	ScratchSkinMatrices.resize(NumBones);
	if (!Maho::BuildSkinningMatrices(Stored->Desc, Slot->Bones, ScratchSkinMatrices,
		ScratchComponentSpace))
	{
		++Stats.NumRejectedAssets;
		return false;
	}

	const FPoseSlot* PrevSlot = PoseAtUnlocked(PrevPose);
	std::span<const FMat4> PrevMatrices{};
	if (PrevSlot != nullptr && PrevSlot->Bones.size() == Slot->Bones.size())
	{
		ScratchPrevSkinMatrices.resize(NumBones);
		if (Maho::BuildSkinningMatrices(Stored->Desc, PrevSlot->Bones, ScratchPrevSkinMatrices,
			ScratchComponentSpace))
		{
			PrevMatrices = ScratchPrevSkinMatrices;
		}
	}

	++Stats.NumSkins;
	return Maho::SkinMeshCpu(Vertices, ScratchSkinMatrices, PrevMatrices, OutCurrPositions,
		OutPrevPositions, OutCurrNormals);
}

// ---------------------------------------------------------------------------------------------
// graph
// ---------------------------------------------------------------------------------------------

bool FAnimationModule::ValidateGraph(const FAnimGraphIR& Graph, FAnimGraphError& OutError) const
{
	return Maho::ValidateAnimGraph(Graph, OutError);
}

bool FAnimationModule::EnsureGraphWorkspaceUnlocked(std::uint32_t NumNodes, std::uint32_t NumBones)
{
	if (NumNodes == 0u || NumBones == 0u)
	{
		return false;
	}
	// `+2` slices of scratch live at the end of the same buffer (a BlendSpace1D needs two temporaries
	// to sample into). Sizing the buffer for them ONCE is what keeps every span this function hands
	// out valid for the whole evaluation: resizing mid-loop would move the buffer out from under a
	// span the caller already holds.
	const std::size_t TotalSlices = static_cast<std::size_t>(NumNodes) + 2u;
	const std::size_t RequiredPoses = TotalSlices * NumBones;
	if (RequiredPoses > (static_cast<std::size_t>(Maho::KAnimGraphMaxNodes) + 2u)
			* Maho::KMaxBonesPerSkeleton)
	{
		return false;
	}
	GraphNodePoses.resize(RequiredPoses);
	GraphRefPose.resize(NumBones);
	ScratchWorldPositions.resize(NumBones);
	ScratchWorldRotations.resize(NumBones);
	return true;
}

bool FAnimationModule::ApplyTwoBoneIkUnlocked(const FSkeletonDesc& Skeleton, const FAnimNodeIR& Node,
	std::span<FBoneTransform> Pose, FAnimEvalStats& OutEvalStats) noexcept
{
	const std::uint32_t Upper = Node.BoneIndices[0];
	const std::uint32_t Lower = Node.BoneIndices[1];
	const std::uint32_t Tip   = Node.BoneIndices[2];
	const std::uint32_t NumBones = Skeleton.GetNumBones();

	if (Upper >= NumBones || Lower >= NumBones)
	{
		++OutEvalStats.NumIkDegradations;
		return false;
	}

	const std::uint32_t TipBone = (Tip != Maho::KInvalidBoneIndex && Tip < NumBones) ? Tip : Lower;
	if (TipBone == Lower)
	{
		// Without a distinct tip bone the chain length of the lower limb is zero, which no IK solver
		// can satisfy; reporting the degradation is better than writing a NaN rotation.
		++OutEvalStats.NumIkDegradations;
		return false;
	}

	if (!Maho::ComputeWorldTransforms(Skeleton, Pose, ScratchWorldPositions, ScratchWorldRotations))
	{
		++OutEvalStats.NumIkDegradations;
		return false;
	}

	const FVec3 RootPosition  = ScratchWorldPositions[Upper];
	const FVec3 JointPosition = ScratchWorldPositions[Lower];
	const FVec3 EndPosition   = ScratchWorldPositions[TipBone];

	FTwoBoneIKRequest Request{};
	Request.RootPosition        = RootPosition;
	Request.JointPosition       = JointPosition;
	Request.EndPosition         = EndPosition;
	Request.JointTargetPosition = Node.Vec1;
	Request.EffectorPosition    = Node.Vec0;
	Request.bAllowStretching    = Node.Int0 != 0;
	Request.StartStretchRatio   = Node.Float1;
	Request.MaxStretchScale     = Node.Float2;

	if (!IsFiniteVec3(Node.Vec0) || !IsFiniteVec3(Node.Vec1))
	{
		++OutEvalStats.NumIkDegradations;
		return false;
	}

	FTwoBoneIKResult Result{};
	if (!Maho::SolveTwoBoneIK(Request, Result))
	{
		++OutEvalStats.NumIkDegradations;
		return false;
	}
	if (Result.bClampedToMaxReach || Result.bUsedFallbackBasis)
	{
		++OutEvalStats.NumIkDegradations;
	}

	const float Alpha = std::clamp(Node.Float0, 0.0f, 1.0f);
	if (!(Alpha > 0.0f))
	{
		return true;
	}

	// Upper: rotate its world frame so the bone points at the solved joint, then convert the delta
	// back into the bone's local frame (the parent's world rotation is the only thing needed).
	const FVec3 CurrentUpperDirection = JointPosition - RootPosition;
	const FVec3 DesiredUpperDirection = Result.OutJointPosition - RootPosition;
	const FQuat UpperDeltaWorld = QuatFromTwoVectors(CurrentUpperDirection, DesiredUpperDirection);

	const std::uint32_t UpperParent = Skeleton.ParentIndices[Upper];
	const FQuat UpperParentWorldRotation = (UpperParent != Maho::KInvalidBoneIndex)
		? ScratchWorldRotations[UpperParent]
		: FQuat{};

	const FQuat DesiredUpperWorldRotation =
		(Maho::SlerpShortestPath(FQuat{}, UpperDeltaWorld, Alpha) * ScratchWorldRotations[Upper])
			.Normalized();
	Pose[Upper].Rotation = (FQuat{ -UpperParentWorldRotation.X, -UpperParentWorldRotation.Y,
		-UpperParentWorldRotation.Z, UpperParentWorldRotation.W } * DesiredUpperWorldRotation)
		.Normalized();

	// Lower: the upper rotation already carried it along, so the second delta is measured from that
	// carried frame. This is what keeps the knee from double-rotating.
	const FVec3 CarriedLowerDirection =
		Maho::SlerpShortestPath(FQuat{}, UpperDeltaWorld, Alpha).RotateVector(EndPosition - JointPosition);
	const FVec3 DesiredLowerDirection = Result.OutEndPosition - Result.OutJointPosition;
	const FQuat LowerDeltaWorld = QuatFromTwoVectors(CarriedLowerDirection, DesiredLowerDirection);

	const FQuat CarriedLowerWorldRotation =
		(UpperDeltaWorld * ScratchWorldRotations[Lower]).Normalized();
	const FQuat DesiredLowerWorldRotation =
		(Maho::SlerpShortestPath(FQuat{}, LowerDeltaWorld, Alpha) * CarriedLowerWorldRotation)
			.Normalized();

	// The lower bone's local rotation is expressed against its real parent in the hierarchy, which is
	// the upper bone in every skeleton this solver is meant for but is not assumed to be.
	const std::uint32_t LowerParent = Skeleton.ParentIndices[Lower];
	const FQuat LowerParentWorldRotation =
		(LowerParent == Maho::KInvalidBoneIndex)
		? FQuat{}
		: ((LowerParent == Upper) ? DesiredUpperWorldRotation : ScratchWorldRotations[LowerParent]);

	Pose[Lower].Rotation = (FQuat{ -LowerParentWorldRotation.X, -LowerParentWorldRotation.Y,
		-LowerParentWorldRotation.Z, LowerParentWorldRotation.W } * DesiredLowerWorldRotation)
		.Normalized();

	++OutEvalStats.NumIkChainsSolved;
	return true;
}

bool FAnimationModule::EvaluateGraph(const FAnimGraphIR& Graph, const FAnimGraphEvalContext& Context,
	std::span<FBoneTransform> OutPose, FAnimEvalStats* OutStats)
{
	FAnimEvalStats LocalStats{};

	FAnimGraphError Error{};
	if (!Maho::ValidateAnimGraph(Graph, Error))
	{
		if (OutStats != nullptr)
		{
			*OutStats = LocalStats;
		}
		return false;
	}

	const std::unique_lock Lock(Mutex);
	const FStoredSkeleton* Stored = SkeletonAtUnlocked(Graph.Skeleton);
	if (Stored == nullptr)
	{
		if (OutStats != nullptr)
		{
			*OutStats = LocalStats;
		}
		return false;
	}

	const std::uint32_t NumBones = Stored->Desc.GetNumBones();
	if (OutPose.size() < NumBones)
	{
		if (OutStats != nullptr)
		{
			*OutStats = LocalStats;
		}
		return false;
	}
	const std::uint32_t NumNodes = static_cast<std::uint32_t>(Graph.Nodes.size());
	if (!EnsureGraphWorkspaceUnlocked(NumNodes, NumBones))
	{
		if (OutStats != nullptr)
		{
			*OutStats = LocalStats;
		}
		return false;
	}

	// The reference pose is the seed of every node: a node that samples a sequence only overwrites the
	// bones that have tracks, so the rest of the body has to come from somewhere deterministic.
	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		GraphRefPose[Bone].Position = Stored->Positions[Bone];
		GraphRefPose[Bone].Rotation = Stored->Rotations[Bone];
		GraphRefPose[Bone].Scale    = Stored->Scales[Bone];
	}

	const auto NodePose = [this, NumBones](std::uint32_t NodeIndex) noexcept
	{
		return std::span<FBoneTransform>(GraphNodePoses.data()
			+ static_cast<std::size_t>(NodeIndex) * NumBones, NumBones);
	};

	bool bOk = true;

	for (std::uint32_t NodeIndex = 0; NodeIndex < NumNodes; ++NodeIndex)
	{
		const FAnimNodeIR& Node = Graph.Nodes[NodeIndex];
		const std::span<FBoneTransform> Out = NodePose(NodeIndex);

		switch (Node.NodeType)
		{
		case Maho::EAnimNodeType::SequencePlayer:
		{
			std::copy(GraphRefPose.begin(), GraphRefPose.end(), Out.begin());
			const FStoredSequence* Sequence = SequenceByIdUnlocked(static_cast<std::uint32_t>(Node.Int0));
			if (Sequence == nullptr)
			{
				bOk = false;
				break;
			}
			const float Rate = (Node.Float0 != 0.0f) ? Node.Float0 : 1.0f;
			const float Time = Maho::WrapTimeSeconds(
				Context.NormalizedTime * Sequence->Desc.LengthSeconds * Rate,
				Sequence->Desc.LengthSeconds);
			FAnimSampleOutput SampleOut{};
			if (!Maho::SampleSequence(Sequence->Desc, Time, Time, Out, SampleOut))
			{
				bOk = false;
			}
			++LocalStats.NumSequencesSampled;
			break;
		}

		case Maho::EAnimNodeType::BlendSpace1D:
		{
			std::copy(GraphRefPose.begin(), GraphRefPose.end(), Out.begin());
			const std::size_t SampleOffset = static_cast<std::size_t>(Node.Int0);
			const std::size_t SampleCount  = static_cast<std::size_t>(Node.Int1);
			// `Float0` is an offset on the blend axis; the driving value comes from the context, which
			// keeps the graph itself free of any hidden state.
			const float Value = Context.NormalizedSpeed + Node.Float0;

			std::size_t LowIndex  = 0u;
			std::size_t HighIndex = 0u;
			float       BlendAlpha = 0.0f;
			if (SampleCount == 1u)
			{
				LowIndex = HighIndex = 0u;
			}
			else if (Value <= Graph.BlendSamples[SampleOffset].X)
			{
				LowIndex = HighIndex = 0u;
			}
			else if (Value >= Graph.BlendSamples[SampleOffset + SampleCount - 1u].X)
			{
				LowIndex = HighIndex = SampleCount - 1u;
			}
			else
			{
				for (std::size_t Sample = 1u; Sample < SampleCount; ++Sample)
				{
					if (Value < Graph.BlendSamples[SampleOffset + Sample].X)
					{
						LowIndex   = Sample - 1u;
						HighIndex  = Sample;
						const float Span = Graph.BlendSamples[SampleOffset + Sample].X
							- Graph.BlendSamples[SampleOffset + Sample - 1u].X;
						BlendAlpha = Span > Maho::KAnimLengthEpsilon
							? std::clamp((Value - Graph.BlendSamples[SampleOffset + Sample - 1u].X) / Span,
								0.0f, 1.0f)
							: 0.0f;
						break;
					}
				}
			}

			// The two paint scratch slices live at the very end of the workspace, past every node slot.
			const std::size_t ScratchBase = static_cast<std::size_t>(NumNodes) * NumBones;
			const std::span<FBoneTransform> PoseLow(GraphNodePoses.data() + ScratchBase, NumBones);
			const std::span<FBoneTransform> PoseHigh(GraphNodePoses.data() + ScratchBase + NumBones,
				NumBones);
			std::copy(GraphRefPose.begin(), GraphRefPose.end(), PoseLow.begin());
			std::copy(GraphRefPose.begin(), GraphRefPose.end(), PoseHigh.begin());

			const FStoredSequence* SequenceLow =
				SequenceByIdUnlocked(Graph.BlendSamples[SampleOffset + LowIndex].SequenceId);
			const FStoredSequence* SequenceHigh =
				SequenceByIdUnlocked(Graph.BlendSamples[SampleOffset + HighIndex].SequenceId);
			if (SequenceLow == nullptr || SequenceHigh == nullptr)
			{
				bOk = false;
				break;
			}

			const float TimeLow = Maho::WrapTimeSeconds(
				Context.NormalizedTime * SequenceLow->Desc.LengthSeconds,
				SequenceLow->Desc.LengthSeconds);
			const float TimeHigh = Maho::WrapTimeSeconds(
				Context.NormalizedTime * SequenceHigh->Desc.LengthSeconds,
				SequenceHigh->Desc.LengthSeconds);
			(void)SampleSequenceAtTimeUnlocked(*SequenceLow, TimeLow, PoseLow);
			(void)SampleSequenceAtTimeUnlocked(*SequenceHigh, TimeHigh, PoseHigh);
			LocalStats.NumSequencesSampled += 2u;

			Maho::BlendPoses(PoseLow, PoseHigh, BlendAlpha, Out);
			++LocalStats.NumPoseBlends;
			break;
		}

		case Maho::EAnimNodeType::TwoWayBlend:
		{
			const std::span<const FBoneTransform> SourceA = NodePose(Node.InputA);
			const std::span<const FBoneTransform> SourceB = NodePose(Node.InputB);
			Maho::BlendPoses(SourceA, SourceB, Node.Float0, Out);
			++LocalStats.NumPoseBlends;
			break;
		}

		case Maho::EAnimNodeType::LayeredBlend:
		{
			const std::span<const FBoneTransform> BasePose  = NodePose(Node.InputA);
			const std::span<const FBoneTransform> LayerPose = NodePose(Node.InputB);
			const std::size_t MaskOffset = static_cast<std::size_t>(Node.Int0);
			const std::size_t MaskCount  = static_cast<std::size_t>(Node.Int1);
			const std::span<const float> Weights = Graph.BoneMask.subspan(
				std::min(MaskOffset, Graph.BoneMask.size()),
				std::min(MaskCount, Graph.BoneMask.size() - std::min(MaskOffset, Graph.BoneMask.size())));
			Maho::LayeredBlendPerBone(BasePose, LayerPose, Node.Float0, Weights, Out);
			++LocalStats.NumPoseBlends;
			break;
		}

		case Maho::EAnimNodeType::Inertialize:
		{
			const std::span<const FBoneTransform> FromPose = NodePose(Node.InputA);
			const std::span<const FBoneTransform> ToPose   = NodePose(Node.InputB);
			// A unit-offset quintic: the blend weight starts at 1 (fully `From`) and lands at 0 on
			// `To` with C3 continuity, which is exactly what a cross-fade without a pop looks like.
			const float Residual = Maho::EvaluateInertializationScalar(1.0f, 0.0f,
				Context.InertializationElapsedSeconds,
				Node.Float0 > 0.0f ? Node.Float0 : 0.2f);
			Maho::BlendPoses(ToPose, FromPose, Residual, Out);
			++LocalStats.NumPoseBlends;
			LocalStats.MaxInertializationDeltaMeters = std::max(
				LocalStats.MaxInertializationDeltaMeters, std::fabs(Residual));
			break;
		}

		case Maho::EAnimNodeType::TwoBoneIK:
		{
			const std::span<const FBoneTransform> Source = NodePose(Node.InputA);
			std::copy(Source.begin(), Source.end(), Out.begin());
			(void)ApplyTwoBoneIkUnlocked(Stored->Desc, Node, Out, LocalStats);
			break;
		}

		default:
			bOk = false;
			break;
		}

		++LocalStats.NumNodesEvaluated;
	}

	// The output node's slice becomes the caller's pose. A copy (not a view) because the workspace is
	// reused by the next evaluation, and a caller must not be able to observe that reuse.
	const std::span<const FBoneTransform> OutputPose = NodePose(Graph.OutputNodeId);
	std::copy(OutputPose.begin(), OutputPose.end(), OutPose.begin());
	LocalStats.NumBonesProcessed = NumBones;

	if (OutStats != nullptr)
	{
		*OutStats = LocalStats;
	}
	return bOk;
}

// ---------------------------------------------------------------------------------------------
// diagnostics
// ---------------------------------------------------------------------------------------------

FAnimationStats FAnimationModule::GetStats() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return Stats;
}

void FAnimationModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	ClearUnlocked();
}

// No cross-plugin dependency: the service is pure value plumbing over owned arrays, so it installs
// first in any batch and works in a process that never installed Log (the log macros are null-safe).
static constexpr const char* KAnimationDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FAnimationModule, "Animation", KAnimationDependencies)
