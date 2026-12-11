/// @file
/// @brief Maho animation service: the pure interface every consumer reaches anonymously through
///        `GetAnimationService()`.
///
/// What the service owns and what it does not:
///   - It owns the **asset registry**: skeletons, cooked sequences and their cooked notify tables.
///   - It owns the **pose storage**: a caller asks for a bone-count-sized pose buffer by handle and
///     gets an exactly-once, generation-checked slot, so a stale handle can never scribble on a live
///     pose.
///   - It owns **nothing else**. Every algorithm lives in `AnimationTypes.h` as a pure function; the
///     service is the bookkeeping around them plus the one thing that genuinely needs asset access,
///     the graph evaluator.
///
/// Guarantees a consumer may rely on:
///   - Every call is synchronously complete when it returns; there is no hidden task queue and no
///     private thread.
///   - The whole surface works with no RHI, no window and no GPU present (the CPU path IS the path).
///   - Two identical call sequences produce identical bytes; no output depends on hash iteration order.
///   - Every classification enum and field ends in `Type`.
///
/// **Wave 3 additions** (all appended to the interface):
///   - `FMontageAssetDesc` + the montage virtuals give a full montage runtime: multiple sections with
///     `NextSectionName` links, a slot/priority, blend-in and blend-out windows, and notifies harvested
///     over a half-open window so each one fires exactly once;
///   - `FBlendSpace2DDesc` + `EvaluateBlendSpace2DById` sample a Delaunay-triangulated 2D blend space
///     with barycentric weights (and a nearest-sample clamp outside the hull), aligned on each
///     sample's sync marker instead of on absolute time, which is what removes foot sliding;
///   - `QueryPoseSearchEx` adds the continuing-pose cost bias and per-query dimension weights to the
///     motion-matching query; the underlying `FPoseSearchDatabase` now answers through an exact
///     KD-tree (identical neighbours, a fraction of the samples visited);
///   - `SolvePbikById` and `ApplyFootLockingById` expose the Position-Based full-body IK solver:
///     multi-effector (pelvis / hands / feet), iterative distance + angle constraints, and foot
///     locking that keeps a planted foot on the ground while the pelvis moves.
#pragma once

#include <Animation/AnimationTypes.h>
#include <Animation/AnimationWave3.h>
#include <Animation/AnimGraphIR.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <span>
#include <string>

namespace Maho
{

/// @brief The animation service (implemented by the anonymous `Animation.dll`).
class IAnimationService
{
public:
	virtual ~IAnimationService() = default;

	// -- Lifecycle -------------------------------------------------------------------------------
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	// -- Skeleton registry -----------------------------------------------------------------------
	/// @brief Registers (or replaces) a skeleton under `SkeletonId` and returns its handle.
	///        The description is validated by `FSkeletonDesc::IsValid` and deep-copied.
	virtual FSkeletonHandle RegisterSkeleton(std::uint32_t SkeletonId, const FSkeletonDesc& Desc) = 0;
	virtual bool UnregisterSkeleton(std::uint32_t SkeletonId) = 0;
	[[nodiscard]] virtual FSkeletonHandle FindSkeleton(std::uint32_t SkeletonId) const = 0;
	[[nodiscard]] virtual std::uint32_t GetBoneCount(FSkeletonHandle Skeleton) const = 0;
	[[nodiscard]] virtual std::uint32_t GetBoneParent(FSkeletonHandle Skeleton,
		std::uint32_t BoneIndex) const = 0;
	/// @brief Copies the reference pose into `OutPose` (identity of the asset, useful as a seed).
	virtual bool GetRefPose(FSkeletonHandle Skeleton, std::span<FBoneTransform> OutPose) const = 0;
	/// @brief The stored description, for callers that need the inverse-bind matrices.
	[[nodiscard]] virtual const FSkeletonDesc* GetSkeletonDesc(FSkeletonHandle Skeleton) const = 0;

	// -- Sequence registry -----------------------------------------------------------------------
	/// @brief Registers (or replaces) a cooked sequence under its own `SequenceId`.
	virtual FAnimSequenceHandle RegisterSequence(const FAnimSequenceDesc& Desc) = 0;
	virtual bool UnregisterSequence(std::uint32_t SequenceId) = 0;
	[[nodiscard]] virtual FAnimSequenceHandle FindSequence(std::uint32_t SequenceId) const = 0;
	[[nodiscard]] virtual const FAnimSequenceDesc* GetSequenceDesc(
		FAnimSequenceHandle Sequence) const = 0;
	[[nodiscard]] virtual float GetSequenceLength(FAnimSequenceHandle Sequence) const = 0;

	// -- Pose slots ------------------------------------------------------------------------------
	/// @brief Acquires a pose buffer sized for `Skeleton` (ref-pose initialised, which removes the
	///        "half-initialised pose" class of bug entirely).
	virtual FPoseHandle AcquirePose(FSkeletonHandle Skeleton) = 0;
	virtual void ReleasePose(FPoseHandle Pose) = 0;
	[[nodiscard]] virtual bool GetPose(FPoseHandle Pose, std::span<FBoneTransform> OutPose) const = 0;
	virtual void ResetPoseToRefPose(FPoseHandle Pose) = 0;

	// -- Sampling --------------------------------------------------------------------------------
	/// @brief Samples a registered sequence over the half-open window `[Prev, Curr)`.
	virtual bool SampleSequenceById(std::uint32_t SequenceId, float PrevTimeSeconds,
		float CurrTimeSeconds, std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out) = 0;
	/// @brief Samples directly from a description (the path a unit test uses, no registry needed).
	virtual bool SampleSequenceDesc(const FAnimSequenceDesc& Sequence, float PrevTimeSeconds,
		float CurrTimeSeconds, std::span<FBoneTransform> OutPose, FAnimSampleOutput& Out) const = 0;

	// -- Pose algebra ----------------------------------------------------------------------------
	/// @brief `A * (1 - alpha) + B * alpha`, hemisphere corrected.
	virtual bool BlendPosesById(FPoseHandle A, FPoseHandle B, float Alpha, FPoseHandle Out) = 0;
	/// @brief Masked layered blend; an empty `BoneWeights` means "every bone".
	virtual bool LayeredBlendById(FPoseHandle Base, FPoseHandle Layer, float Alpha,
		std::span<const float> BoneWeights, FPoseHandle Out) = 0;
	/// @brief Additive application of a delta pose.
	virtual bool AdditiveBlendById(FPoseHandle Base, FPoseHandle Additive, float Alpha,
		FPoseHandle Out) = 0;

	// -- Inertialization -------------------------------------------------------------------------
	/// @brief Starts a quintic transition from `From` to `To`; the state lives in `PoseState`.
	///
	/// The per-bone buffers are allocated inside the slot the first time it is used, so a caller never
	/// has to size them and a `ReleasePose` frees them with the pose.
	virtual bool StartInertialization(FPoseHandle From, FPoseHandle To, float DurationSeconds,
		FPoseHandle InOutPose) = 0;
	/// @brief Advances the running transition (if any) and applies its residual to `InOutPose`.
	virtual bool TickInertialization(float DeltaTimeSeconds, FPoseHandle InOutPose) = 0;
	[[nodiscard]] virtual bool IsInertializationActive(FPoseHandle Pose) const = 0;

	// -- Single-point solvers (mirror the pure functions, for callers that already have a service) --
	virtual bool SolveTwoBoneIK(const FTwoBoneIKRequest& Request, FTwoBoneIKResult& OutResult) const = 0;
	virtual bool SolveFabrik(const FFabrikRequest& Request, FFabrikResult& OutResult) const = 0;

	// -- Pose search / motion matching -----------------------------------------------------------
	/// @brief Creates an empty database with a fixed feature width. Returns an index into the pool.
	virtual std::uint32_t CreatePoseSearchDatabase(std::uint32_t NumDimensions) = 0;
	virtual bool DestroyPoseSearchDatabase(std::uint32_t DatabaseId) = 0;
	virtual bool AddPoseSearchSample(std::uint32_t DatabaseId, std::span<const float> FeatureVector,
		const FPoseSearchSampleInfo& Info) = 0;
	/// @brief Freezes the database (normalisation + validation). Required before any query.
	virtual bool FinalizePoseSearchDatabase(std::uint32_t DatabaseId,
		const FPoseSearchDatabaseDesc& Desc) = 0;
	virtual std::uint32_t QueryPoseSearch(std::uint32_t DatabaseId, std::span<const float> Query,
		std::span<FPoseSearchNeighbor> OutNeighbors) const = 0;

	// -- CPU skinning -----------------------------------------------------------------------------
	/// @brief Builds the skinning matrices of `Pose` and runs `SkinMeshCpu` in one call.
	///
	/// `PrevPose` may be invalid, which is the legal "no previous frame" path: the previous positions
	/// are then written as the current ones (a zero motion vector, never a stale one).
	virtual bool SkinCpu(FPoseHandle Pose, FPoseHandle PrevPose,
		std::span<const FSkinVertex> Vertices, std::span<FVec3> OutCurrPositions,
		std::span<FVec3> OutPrevPositions, std::span<FVec3> OutCurrNormals) = 0;

	// -- Declarative graph -----------------------------------------------------------------------
	/// @brief Validates and evaluates a flat graph in one call. The graph is borrowed, never stored.
	virtual bool EvaluateGraph(const FAnimGraphIR& Graph, const FAnimGraphEvalContext& Context,
		std::span<FBoneTransform> OutPose, FAnimEvalStats* OutStats) = 0;
	/// @brief Structural validation only (what a cook step calls before shipping an asset).
	[[nodiscard]] virtual bool ValidateGraph(const FAnimGraphIR& Graph,
		FAnimGraphError& OutError) const = 0;

	// -- Diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] virtual FAnimationStats GetStats() const noexcept = 0;
	/// @brief Drops every asset, pose and database. The instance stays usable.
	virtual void Clear() = 0;

	// =============================================================================================
	// Wave 3 additions. Appended AFTER every pre-existing slot, so the frozen vtable prefix keeps a
	// consumer compiled against the Wave 0/1/2 header working against this module unchanged.
	// =============================================================================================

	// -- AnimMontage -----------------------------------------------------------------------------
	/// @brief Registers (or replaces) a montage and returns its handle.
	///        The description is validated by `FMontageAssetDesc::IsValid` and deep-copied (section
	///        names and notify names are copied into an owned pool, so a caller may drop its data).
	virtual FMontageHandle RegisterMontage(const FMontageAssetDesc& Desc) = 0;
	virtual bool UnregisterMontage(FMontageHandle Montage) = 0;
	[[nodiscard]] virtual FMontageHandle FindMontage(std::uint32_t MontageId) const = 0;
	[[nodiscard]] virtual const FMontageAssetDesc* GetMontageDesc(FMontageHandle Montage) const = 0;

	/// @brief Creates one playing instance of a registered montage for one entity key.
	virtual FMontageInstanceHandle CreateMontageInstance(FMontageHandle Montage,
		std::uint64_t EntityKey) = 0;
	virtual bool DestroyMontageInstance(FMontageInstanceHandle Instance) = 0;

	/// @brief Starts (or restarts) the montage from its first section.
	/// @param BlendInSeconds `0` uses the asset's own blend-in window.
	virtual bool PlayMontage(FMontageInstanceHandle Instance, float BlendInSeconds) = 0;

	/// @brief Jumps to the named section, resetting the section-local clock.
	/// @return `false` for an unknown instance or an unknown section name.
	virtual bool JumpToMontageSection(FMontageInstanceHandle Instance, std::string_view SectionName,
		float BlendSeconds) = 0;

	/// @brief Stops the montage, fading out over `BlendOutSeconds`.
	virtual bool StopMontage(FMontageInstanceHandle Instance, float BlendOutSeconds) = 0;

	/// @brief Advances the montage clock, chains through section links and harvests notifies.
	/// @return Whether the instance is still active (playing or fading out).
	virtual bool TickMontage(FMontageInstanceHandle Instance, float DeltaTimeSeconds) = 0;

	/// @brief Position inside the CURRENT section, in seconds.
	[[nodiscard]] virtual float GetMontagePosition(FMontageInstanceHandle Instance) const = 0;
	/// @brief The blend weight of the montage right now, `[0, 1]`.
	[[nodiscard]] virtual float GetMontageWeight(FMontageInstanceHandle Instance) const = 0;
	/// @brief The current section's name (empty when the instance is unknown).
	[[nodiscard]] virtual std::string GetMontageSectionName(FMontageInstanceHandle Instance) const = 0;
	[[nodiscard]] virtual bool IsMontagePlaying(FMontageInstanceHandle Instance) const = 0;

	/// @brief Samples the montage's backed sequence into `OutPose` and reports the fired notifies.
	///
	/// Unwritten bones keep whatever the caller seeded (usually the ref pose), which is the same
	/// contract `SampleSequence` follows: the montage only owns the bones its clip animates.
	virtual bool EvaluateMontage(FMontageInstanceHandle Instance, std::span<FBoneTransform> OutPose,
		FMontageEvalOutput& Out) = 0;

	// -- BlendSpace2D ----------------------------------------------------------------------------
	/// @brief Registers a 2D blend space (triangulation built now, samples deep-copied).
	/// @return A non-zero id, or `0` when the description is refused.
	virtual std::uint32_t CreateBlendSpace2D(const FBlendSpace2DDesc& Desc) = 0;
	virtual bool DestroyBlendSpace2D(std::uint32_t BlendSpaceId) = 0;

	/// @brief Samples the blend space at `(X, Y)` and blends the contributing sequences into `OutPose`.
	///
	/// `LeaderPhase` (see `ComputeSyncedSampleTimeSeconds`) is the sync-marker phase every
	/// contribution is aligned to; pass `0` to disable sync and sample at the plain clip time.
	virtual bool EvaluateBlendSpace2DById(std::uint32_t BlendSpaceId, float X, float Y,
		float LeaderPhase, std::span<FBoneTransform> OutPose, FBlendSpace2DEvalOutput& Out) = 0;

	// -- PBIK + foot locking ---------------------------------------------------------------------
	/// @brief Runs the Position-Based full-body IK solver on a local pose (`InOutPose` is mutated).
	///
	/// The scratch buffers are owned by the service and sized to the skeleton, so the call allocates
	/// nothing on the steady-state path.
	virtual bool SolvePbikById(FSkeletonHandle Skeleton, std::span<FBoneTransform> InOutPose,
		const FPbikSolverDesc& Desc, FPbikResult& OutResult) = 0;

	/// @brief Plants every locked foot at its world position, via one single-effector PBIK per foot.
	virtual bool ApplyFootLockingById(FSkeletonHandle Skeleton, std::span<FBoneTransform> InOutPose,
		std::span<const FFootLockDesc> Locks, FFootLockResult& OutResult) = 0;

	// -- Pose search: biased / trajectory-aware queries -------------------------------------------
	/// @brief `QueryPoseSearch` with a continuing-pose bias and per-query dimension weights.
	///
	/// `QueryDesc.ContinuingSampleIndex` is the pose that is currently playing: every OTHER sample
	/// pays `ContinuingPoseCostBias`, which is motion matching's "only change when it is worth it".
	virtual std::uint32_t QueryPoseSearchEx(std::uint32_t DatabaseId, std::span<const float> Query,
		std::span<FPoseSearchNeighbor> OutNeighbors, const FPoseSearchQueryDesc& QueryDesc) const = 0;

	/// @brief Build telemetry of one pose-search database (KD-tree node count, trajectory channels).
	[[nodiscard]] virtual FPoseSearchDatabaseStats GetPoseSearchDatabaseStats(
		std::uint32_t DatabaseId) const = 0;

	// =============================================================================================
	// Wave B1 addition. Appended AFTER every pre-existing slot (including the Wave 3 block above), so
	// the vtable prefix a consumer compiled against the Wave 0/1/2/3 header keeps working unchanged.
	// =============================================================================================

	// -- Sockets ---------------------------------------------------------------------------------
	/// @brief Resolves a named socket to its bone index + bone-local TRS.
	///
	/// The returned transform is the socket's LOCAL transform (`FTransform(RelativeRotation,
	/// RelativeLocation, RelativeScale)`, `SkeletalMesh.cpp:7114-7117`); the caller composes
	/// `CST[BoneIndex] * SocketLocal` and, for world space, `* ComponentToWorld`
	/// (`SkinnedMeshComponent.cpp:3384-3387`). The bone is on the LEFT because `FMat4` is
	/// column-vector: UE's row-vector `SocketLocal * BoneTransform` is the same product with the bone
	/// as the parent (`FTransform::Multiply`, `TransformNonVectorized.h:1341-1343`). Nothing here knows
	/// about a component, an entity or a world, which is why this stays a pure registry query.
	///
	/// @return `false` when the socket does not exist -- and in that case `OutSocket` is left
	///         untouched and NO fallback is substituted. UE's `GetSocketTransform` silently degrades
	///         socket -> same-named bone -> the component transform (`SkinnedMeshComponent.cpp:3368`,
	///         `:3390-3408`); that degradation is exactly what turns a typo into a weapon glued to the
	///         character's origin with no error anywhere, so Maho refuses it instead
	///         (execution plan §5 item 6).
	virtual bool TryFindSocket(FSkeletonHandle Skeleton, std::string_view SocketName,
		FSkeletalSocketTransform& OutSocket) const = 0;
};

/// @brief Anonymous cross-DLL lookup. Returns `nullptr` when the plugin is not installed, so every
///        caller must null-check before using it.
[[nodiscard]] inline IAnimationService* GetAnimationService() noexcept
{
	return GetService<IAnimationService>();
}

} // namespace Maho
