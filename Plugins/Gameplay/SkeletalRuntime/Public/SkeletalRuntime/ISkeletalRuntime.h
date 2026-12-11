/// @file
/// @brief Maho skeletal runtime: the pure-CPU bridge between the skeletal ASSET layer
///        (`FSkeletonAsset` / `FSkeletalMeshAsset` / `FAnimSequenceAsset`) and the ANIMATION service,
///        plus the per-instance double-buffered pose / palette evaluation and the socket world
///        transform query.
///
/// What this layer is (and what it deliberately is not):
///   - It OWNS the instance lifecycle: local pose, component-space transforms and skinning matrices,
///     two copies each (readable / editable), exactly the gate UE calls `FlipEditableSpaceBases` +
///     `bHasValidBoneTransform` (`SkinnedMeshComponent.cpp:4732-4773`, see
///     `docs/ue_distill/SKELETAL_CHARACTER_SOCKETS_UE56_DISTILL.md` §4.2).
///   - It OWNS the asset bridge: a `.mskel` / `.mskm` / `.manim` asset is deep-copied, validated and
///     registered into `IAnimationService` (which owns the sampling and the pose algebra). Nothing
///     here re-implements sampling.
///   - It knows NOTHING about an ECS entity, a component, a renderer, an RHI device or a world. The
///     caller passes an opaque `EntityKey` (for its own bookkeeping) and a `ComponentToWorld` matrix;
///     both are stored, neither is interpreted.
///
/// Why the socket query returns `bOutStale`:
///   UE's `GetSocketTransform` has no failure channel at all -- it degrades to the component
///   transform when the name is unknown (`SkinnedMeshComponent.cpp:3368`) and it silently reads the
///   PREVIOUS frame's pose when called before the skeleton flip (`:3374`, §4.2). This interface
///   refuses the first (an unknown socket is `false`) and makes the second observable (`bOutStale`).
///
/// Threading: every call is synchronously complete; there is no hidden thread and no task queue, and
/// two identical call sequences produce identical bytes.
#pragma once

#include <Asset/AssetContainer.h>
// The CROSS-DLL GPU-skinning ABI (`FGpuSkinSourceVertex` / `FGpuSkinnedVertex` / `PackGpuSkinBoneIndices`
// and the pure `MakeGpuSkinSourceVertex` converter). It is `Animation`'s own value header -- POD records
// and pure functions, no RHI type and no shader text -- and `Animation.Interfaces` is already this
// plugin's first INTERFACE dep, so naming it here adds an include path and NOT one symbol: the GPU
// skinning MECHANISM (`Render/GpuSkinning.h`) still belongs to the consumer, and this runtime keeps its
// `MahoCore + CRT + KERNEL32` import table.
#include <Animation/GpuSkinningTypes.h>
#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <StandardAssets/SkeletalAssets.h>

#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

/// @brief Generational instance handle: `{Index, Generation}`, the same shape as every other Maho
///        handle. `{0, 0}` is the invalid value; a destroyed instance's generation is bumped, so a
///        stale handle is rejected instead of addressing a recycled slot.
struct FSkeletalInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
};

/// @brief Where a socket transform is expressed.
///
/// The three cases mirror the only two UE transform spaces that are meaningful for an attachment
/// point (`SkinnedMeshComponent.cpp:3378-3427`):
///   World      = `ComponentToWorld * CST[bone] * SocketLocal`
///   Component  = `CST[bone] * SocketLocal`
///   ParentBone = `SocketLocal` alone (UE's `RTS_ParentBoneSpace`)
///
/// NOTE on operand order: the plan and UE write the same product as
/// `SocketLocal * CST[bone] * ComponentToWorld`. That is UE's ROW-VECTOR `FTransform` notation, in
/// which the RIGHT operand is the parent (`FTransform::Multiply`, `TransformNonVectorized.h:1341-1343`).
/// `FMat4` is COLUMN-vector (`M * v`), so the identical composition is written with the socket on the
/// right and the component on the left; writing it in the UE order would rotate the socket offset by
/// nothing and glue the attachment to the component origin.
enum class ESkeletalSpaceType : std::uint8_t
{
	World      = 0, ///< ComponentToWorld * CST[bone] * socket local
	Component  = 1, ///< CST[bone] * socket local
	ParentBone = 2, ///< socket local alone (UE RTS_ParentBoneSpace, `SkinnedMeshComponent.cpp:3378-3382`)
};

/// @brief Read-only snapshot of one instance's current (readable) buffers.
///
/// The spans point INTO the instance slot and stay valid until the next successful tick / destroy of
/// that instance, so a consumer copies what it needs instead of holding them across a frame.
struct FSkeletalInstanceView
{
	std::span<const FMat4> ComponentSpace{};   ///< per-bone CST, size == bone count
	std::span<const FMat4> SkinningMatrices{}; ///< CST * InverseBind
	std::uint32_t BoneMatrixRevision = 0;
	std::uint64_t FrameNumber        = 0;
	bool          bPoseValid         = false;
	/// @brief The CLIP time (seconds) the readable pose was evaluated at: the runtime's own, already
	///        folded clock -- inside `[0, LengthSeconds)` while looping, clamped at `LengthSeconds`
	///        otherwise -- i.e. exactly the `Time` the NEXT tick starts its half-open
	///        `[PrevTime, Time)` window from.
	///
	/// Why this is a field of the VIEW and not something a caller maintains: "where in the clip is this
	/// pose" has exactly ONE authoritative answer, the one the sampler used. A consumer-side accumulator
	/// (`+= dt * PlayRate`) is a DIFFERENT clock: it does not fold at the clip length, it cannot see a
	/// seek, and it freezes at whatever value it had when a tick failed -- so an archive, a renderer and
	/// a debug overlay that each kept their own copy would all disagree with the clip that is playing.
	///
	/// Appended at the END (never inserted) so a positional aggregate initialization written against the
	/// earlier layout keeps its meaning, and defaulted so `FSkeletalInstanceView{}` stays a valid
	/// "no clip, no pose" view.
	float TimeSeconds = 0.0f;

	/// @brief The palette of the pose BEFORE `SkinningMatrices`, i.e. the other half of the double buffer
	///        -- what a GPU skinner needs to write a REAL previous-frame position (a motion vector) instead
	///        of a zero one.
	///
	/// WHY the runtime answers this and the consumer does not keep it: the previous palette has exactly ONE
	/// authoritative copy, and it is the half the tick just wrote and then swapped away from
	/// (`Skinning[ReadIndex ^ 1]`, `SkeletalRuntimeModule.cpp`'s documented evaluation order). A renderer
	/// that cached its own copy would have to decide *when* to shift it -- and a frame the instance was not
	/// drawn, a paused world or a failed tick would all shift it differently from the sampler, which is
	/// exactly the class of bug a stale motion vector produces (TAA ghosts the character backwards).
	///
	/// EMPTY until the instance has completed at least TWO ticks. `FGpuSkinningContext::UploadBones`
	/// documents that empty span as its "reuse current" path: the shader then writes
	/// `PrevPosition == CurrPosition`, a zero motion vector, instead of the first frame's position
	/// pretending to be a real velocity.
	///
	/// @note APPENDED at the very end for the same reason `TimeSeconds` was: a positional aggregate
	///       initialisation written against the earlier layout keeps its meaning.
	std::span<const FMat4> PreviousSkinningMatrices{};
};

/// @brief Aggregate counters (asset registries, live instances, work done).
struct FSkeletalRuntimeStats
{
	std::uint64_t Skeletons     = 0;
	std::uint64_t Meshes        = 0;
	std::uint64_t Sequences     = 0;
	std::uint64_t Instances     = 0;
	std::uint64_t Ticks         = 0;
	std::uint64_t SocketQueries = 0;
};

/// @brief The skeletal runtime service (implemented by the anonymous `SkeletalRuntime.dll`).
///
/// Every registration DEEP-COPIES what it keeps: the caller owns its bytes and may free them as soon
/// as the call returns. Registrations are validated by the asset layer's own `IsValid` overloads
/// (skeleton / `IsValid(skeleton)` for a mesh or a sequence) and refused -- never repaired -- when
/// the validation fails.
class ISkeletalRuntime
{
public:
	virtual ~ISkeletalRuntime() = default;
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	// ── assets (the caller owns the bytes; the runtime deep-copies what it keeps) ──
	virtual bool RegisterSkeleton(const FAssetGuid& Guid, const FSkeletonAsset& Asset) = 0;
	virtual bool RegisterMesh(const FAssetGuid& Guid, const FSkeletalMeshAsset& Asset) = 0;
	virtual bool RegisterSequence(const FAssetGuid& Guid, const FAnimSequenceAsset& Asset) = 0;
	[[nodiscard]] virtual bool HasSkeleton(const FAssetGuid& Guid) const noexcept = 0;
	[[nodiscard]] virtual bool HasMesh(const FAssetGuid& Guid) const noexcept = 0;
	[[nodiscard]] virtual bool HasSequence(const FAssetGuid& Guid) const noexcept = 0;

	// ── instances ──
	virtual FSkeletalInstanceHandle CreateInstance(std::uint64_t EntityKey,
		const FAssetGuid& SkeletonGuid, const FAssetGuid& MeshGuid) = 0;
	virtual void DestroyInstance(FSkeletalInstanceHandle Instance) = 0;
	virtual bool SetSequence(FSkeletalInstanceHandle Instance, const FAssetGuid& SequenceGuid,
		bool bLooping, float StartTimeSeconds = 0.0f) = 0;
	virtual bool SetPlayRate(FSkeletalInstanceHandle Instance, float PlayRate) = 0;
	/// @brief ComponentToWorld used by `ESkeletalSpaceType::World`. Identity by default.
	virtual bool SetComponentToWorld(FSkeletalInstanceHandle Instance, const FMat4& ComponentToWorld) = 0;

	/// @brief Advances every live instance in CREATION order by `DeltaSeconds`.
	///        One instance per call to `TickInstance` keeps the same order; no hidden thread.
	virtual bool Tick(float DeltaSeconds) = 0;
	virtual bool TickInstance(FSkeletalInstanceHandle Instance, float DeltaSeconds) = 0;

	/// @brief Socket query. `bOutStale == true` when the pose has not been finalized yet
	///        (before the first tick, or after a failed tick) -- callers must not treat the
	///        returned matrix as this frame's value.
	///
	/// @return `false` when the instance or the socket name is unknown, in which case
	///         `OutTransform` is left untouched. There is NO fallback: not to a same-named bone, not
	///         to the component transform (see the file header).
	virtual bool TryGetSocketTransform(FSkeletalInstanceHandle Instance, std::string_view SocketName,
		ESkeletalSpaceType Space, FMat4& OutTransform, bool& bOutStale) const = 0;

	[[nodiscard]] virtual bool GetInstanceView(FSkeletalInstanceHandle Instance,
		FSkeletalInstanceView& OutView) const = 0;
	[[nodiscard]] virtual FSkeletalRuntimeStats GetStats() const noexcept = 0;

	/// @brief Changes ONLY the looping flag of an instance.
	///
	/// `Time`, `PrevTime`, `SequenceId` and the readable pose are all left EXACTLY as they were: the next
	/// tick samples the same clock with a different end-of-clip rule (fold back vs hold the last frame),
	/// so the clip continues from where it was instead of restarting at its first key.
	///
	/// Why this call exists: `SetSequence` is the only carrier of the flag in the B1 surface, so toggling
	/// looping used to mean re-issuing the clip at `StartTimeSeconds == 0` -- which seeks the clock back
	/// to the beginning and (correctly, because the readable half then belongs to another window) reports
	/// the pose stale for a frame. A flag is not a seek.
	///
	/// The sampler's looping is `Instance.bLooping && Clip.bLooping`, so `true` never turns a
	/// non-looping clip into a looping one; `false` always makes the clip hold at its last frame.
	///
	/// @return `false` when the handle is unknown (a destroyed / stale instance), in which case the flag
	///         is left untouched -- there is nothing to loop.
	///
	/// @note Appended at the END of the vtable (after `GetStats`) so every existing slot keeps its index.
	virtual bool SetLooping(FSkeletalInstanceHandle Instance, bool bLooping) = 0;

	/// @brief CPU linear-blend skinning of the readable pose into caller buffers (the CPU producer of a
	///        dynamic skinned mesh). `bOutStale == true` when the pose has never been finalized.
	///
	/// This is the PRODUCER half of `IGPUDrivenService::UpdateMeshVertices`: a caller evaluates the pose
	/// into its own buffers and hands them straight to the dynamic mesh window, so a skinned mesh reaches
	/// the renderer as "a mesh whose vertex window changed", with no new render-side contract. The producer
	/// is replaceable by design (UE's `bUseCPUSkinning` is the same split): a compute pass writing the same
	/// pool window later would leave this call as the reference implementation, not as a path to tear out.
	///
	/// The mesh asset's per-section LOCAL bone indices are resolved to GLOBAL ones ONCE at `RegisterMesh`,
	/// so this call is a straight `Animation::SkinMeshCpu` over a flat vertex array -- there is no second
	/// linear-blend implementation here, and no per-call index remapping.
	///
	/// `OutPositions` / `OutNormals` are written in MESH space (the same space `FSkeletalMeshAsset`'s
	/// vertices live in); applying a component-to-world transform is the caller's business, exactly like
	/// `FSkeletalInstanceView::SkinningMatrices` is the GPU producer's input.
	///
	/// @param Instance      The instance to skin. Its mesh must have been named at `CreateInstance`.
	/// @param OutPositions  Skinned positions; must hold at least the mesh's vertex count.
	/// @param OutNormals    Skinned unit normals, the same count.
	/// @param bOutStale     `true` whenever the returned bytes are NOT this frame's pose. Set on EVERY
	///                      early return, so a caller that ignores the result still cannot mistake the
	///                      contents for a valid pose.
	/// @return `false` for an unknown / destroyed instance, an instance with no mesh, a mesh that is not
	///         registered, a pose that has never been finalized, or a buffer shorter than the vertex
	///         count. A `false` return NEVER writes to either output span: the length check runs before
	///         the skinning pass, so a short buffer is refused instead of partially filled.
	/// @note Appended at the END of the vtable (after `SetLooping`) so every existing slot keeps its index.
	virtual bool EvaluateSkinnedVertices(FSkeletalInstanceHandle Instance,
		std::span<FVec3> OutPositions, std::span<FVec3> OutNormals, bool& bOutStale) const = 0;

	/// @brief The STATIC draw data of one skinned mesh: the bytes a renderer needs to turn this instance
	///        into a dynamic mesh window, and nothing else.
	///
	/// ## Why the runtime answers this and not the world
	///
	/// `FRenderPrimitive::SkinnedInstanceIndex/Generation` tells the renderer WHICH instance to draw, but
	/// a quantized vertex window still needs the three things only the ASSET knows: its UV stream, its
	/// index buffer and its bind-pose AABB. Those bytes are AUTHOR DATA, and the runtime is the component
	/// that owns them (`RegisterMesh` deep-copied the asset and validated it); the renderer must not read
	/// a `.mskm` file, and -- just as important -- it must not pick geometry out of a scene snapshot it
	/// does not own either. So the consumer ASKS the owner.
	///
	/// This is the split UE 5.6 makes: `FSkeletalMeshRenderData` (index buffer + vertex UVs + bounds) is
	/// built once from the asset and handed to the render thread, which then only ever sees "a mesh object
	/// plus a per-frame vertex buffer" (`SkeletalMeshRenderData.h`, `GPUSkinVertexFactory.cpp:353-424`).
	/// The producer here is whoever registered the mesh; the consumer is the renderer, and the call is the
	/// ONE edge between them.
	///
	/// ## Not duplicated per frame
	///
	/// The spans are VIEWS into the runtime's own asset copy, not copies: a steady-state character costs
	/// one call on the frame it first needs the topology, and the renderer keeps only its own window.
	struct FSkeletalMeshDrawData
	{
		std::span<const FVec2>         UV0{};      // one per vertex (the asset UV0)
		std::span<const std::uint32_t> Indices{};  // the asset index buffer
		FVec3                          BoundsMin{};
		FVec3                          BoundsMax{}; // bind-pose AABB (NOT grown)

		/// @brief The BIND-POSE vertices in the exact form the GPU skinning kernel consumes
		///        (`Animation::FGpuSkinSourceVertex`, 80 B: position / normal / tangent / four packed
		///        global bone indices / four weights).
		///
		/// WHY this is part of the DRAW data and not a second query: the GPU skinning mechanism
		/// (`Render/GpuSkinning.h`) is a STATIC source stream plus a per-frame bone palette. The source
		/// stream is AUTHOR DATA -- it is built once from the asset's vertices and this runtime's own
		/// section `BoneMap` (the ONE place the section-local -> global bone mapping exists), and it never
		/// changes again. A consumer that had to rebuild it would re-derive that mapping, i.e. become a
		/// second authority on it; handing the bytes over keeps the mapping owned by the layer that owns
		/// the asset.
		///
		/// One entry per vertex, in the same order as `UV0` / `Indices`. A mesh whose skeleton exceeds the
		/// packed 8-bit bone index (`KGpuSkinMaxBones`) is REFUSED at registration, so this span is never a
		/// silently truncated palette.
		std::span<const FGpuSkinSourceVertex> GpuSourceVertices{};

		/// @brief The bind-pose tangent basis per vertex (`xyz` = unit tangent, `w` = handedness `+/-1`),
		///        exactly the `Tangent` stream the GPU-driven vertex pool carries.
		///
		/// It travels SEPARATELY from `GpuSourceVertices` (which already embeds the same `FVec4`) because
		/// the two consumers want different shapes: the compute skinner reads it interleaved (80 B stride),
		/// while the renderer's pool registration and the static draw stream want it as its own SoA
		/// `FVec4` array. Deriving one from the other at the call site would be a second copy of a layout
		/// fact, so both are published from the ONE stream built at `RegisterMesh`.
		std::span<const FVec4> BindTangents{};
	};
	// The STATIC draw data of the mesh bound to this instance. The spans stay valid while the
	// instance (and its mesh registration) lives; they are views into the runtime asset copy.
	virtual bool GetMeshDrawData(FSkeletalInstanceHandle Instance, FSkeletalMeshDrawData& Out) const = 0;
};

/// @brief Anonymous cross-DLL lookup. Returns `nullptr` when the plugin is not installed.
[[nodiscard]] inline ISkeletalRuntime* GetSkeletalRuntime() noexcept
{
	return GetService<ISkeletalRuntime>();
}

} // namespace Maho