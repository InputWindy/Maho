/// @file
/// @brief Maho skeletal WORLD bridge: the one place where ECS entities meet `ISkeletalRuntime`.
///
/// Why this is a separate service and not a method on `ISkeletalRuntime`:
///   - `ISkeletalRuntime` (Wave B1) is deliberately entity-blind: it owns instances, poses and sockets,
///     and it knows no `FEntity`, no component and no registry. That is what lets an asset previewer,
///     a cook or a test drive it with a bare `EntityKey` and no world at all.
///   - This bridge is the ECS-SIDE half: it owns the entity <-> instance binding, the two-phase
///     hierarchy resolution (rigid first, socket second), and the write-back into
///     `FWorldTransformComponent` / `FSkeletalMeshComponent`.
///   - Keeping them apart is also what keeps `SkeletalRuntime.dll`'s import table empty of `ECS.dll`:
///     `IECSRegistry` is a pure virtual value ABI reached through this header, so the bridge calls the
///     registry the CALLER owns and never links the container implementation.
///
/// The one-frame order is a CONTRACT (see `Tick`); everything else here is bookkeeping.
///
/// Threading: one `Tick` is synchronous from start to finish; there is no hidden thread, no task queue
/// and no GPU readback. `Tick` mutates the registry (it adds / updates `FWorldTransformComponent`), so
/// it must run at a frame boundary, exactly like every other ECS structural operation.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>

#include <cstdint>

namespace Maho
{

/// @brief Everything the bridge did, and everything it refused to do.
///
/// Every counter is CUMULATIVE from `Startup()` (the same convention `FSkeletalRuntimeStats` uses), so
/// a test can assert a delta without a reset API. The three `Rejected*` counters are the contract that
/// a malformed hierarchy is neither silently repaired nor allowed to crash the frame:
///   - `RejectedCycles`          one per cycle found in the attachment graph (the entities in it, and
///                               every entity downstream of it, keep their OWN authored world root);
///   - `RejectedMissingParents`  one per attach whose parent is gone, whose generation is stale, or
///                               which names generation 0 (a component that names no parent at all);
///   - `RejectedSocketParents`   one per socket attach whose PARENT cannot offer that socket (no
///                               `FSkeletalMeshComponent`, no live instance, no such socket) or whose
///                               own entity carries a `FSkeletalMeshComponent` (the P0 rule that keeps a
///                               bone-driven entity from waiting on its own pose).
/// `StaleSocketReads` is not a rejection: the attach was valid, the pose simply is not this frame's yet,
/// so the entity keeps the world it resolved last time (its authored root if it never resolved).
struct FSkeletalWorldStats
{
	std::uint64_t InstancesCreated = 0;
	std::uint64_t InstancesDestroyed = 0;
	std::uint64_t Syncs = 0;
	std::uint64_t Ticks = 0;
	std::uint64_t NonSocketAttachments = 0;
	std::uint64_t SocketAttachments = 0;
	std::uint64_t RejectedCycles = 0;
	std::uint64_t RejectedMissingParents = 0;
	std::uint64_t RejectedSocketParents = 0;
	std::uint64_t StaleSocketReads = 0;
	/// @brief One per character-capsule step that really ran (§12.2 Phase 0).
	///
	/// It counts ENTITY-STEPS, not frames: a world with three characters adds three per frame. It exists
	/// because "the bridge moved the character" is otherwise only observable through the position it
	/// wrote, and a test that wants to prove the bridge (rather than some other system) did the moving
	/// needs the counter as well as the value.
	std::uint64_t CharacterSteps = 0;
	/// @brief One per character capsule whose step was SKIPPED because no `IPhysicsService` is installed.
	///
	/// A frame with no physics cannot move a capsule, and silently leaving the character where it was
	/// would look exactly like "the wish velocity was ignored". The skip is counted (and reported once)
	/// so the missing plugin is a visible defect instead of a mystery.
	std::uint64_t SkippedCharacterSteps = 0;
};

/// @brief The ECS-side skeletal system (implemented by the anonymous `SkeletalRuntime.dll`).
///
/// It resolves the hierarchy in a FIXED order every frame; see `Tick` for why the order cannot change.
class ISkeletalWorldBridge
{
public:
	virtual ~ISkeletalWorldBridge() = default;
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	/// @brief One frame of the skeletal world: step characters -> sync instances -> resolve rigid
	///        attachments -> push the world + advance the pose -> resolve socket attachments -> write back.
	///
	/// The order is a contract, and each step needs the one before it:
	///   0. `StepCharacters`         advance every capsule that carries
	///                               `FCharacterControllerComponent` (plan §12.2) and write the resulting
	///                               FEET position into the root's `FTransformComponent`. It is the FIRST
	///                               phase because step 2 composes worlds from authored transforms: a
	///                               character that moved this frame must move its mesh and its weapon in
	///                               the SAME frame, or every attachment would be one frame behind its
	///                               own root. It is a pure physics-value step (`StepCharacterMovement` in,
	///                               new state out) and it is skipped -- counted, never fatal -- when no
	///                               `IPhysicsService` is installed.
	///   1. `SyncInstances`          create / destroy / re-target the instances so step 3 has something
	///                               to tick and step 4 has a live pose to read. Sorted by
	///                               `FEntity::Index` so two runs over the same world are identical.
	///   2. `ResolveRigidAttachments` `ComponentToWorld` for step 3 is a WORLD matrix, so every rigid
	///                               chain must be resolved BEFORE the pose advances; a socket parent
	///                               cannot be resolved yet, so those chains wait (they are resolved
	///                               right after step 4, still in parent-before-child order).
	///   3. `PushWorldAndTick`       hand each instance its world, then advance the pose ONCE for the
	///                               whole frame.
	///   4. `ResolveSocketAttachments` a socket transform is only meaningful after the pose advanced
	///                               (`SkinnedMeshComponent.cpp:4732-4773`), which is why this phase
	///                               cannot move earlier.
	///   5. `WriteBack`              publish `FWorldTransformComponent` / `BoneMatrixRevision` /
	///                               `TimeSeconds` so a renderer never re-derives the hierarchy.
	///
	/// @return `false` only when the bridge could not run a frame at all (not started, non-finite
	///         `DeltaSeconds`, no started `ISkeletalRuntime`). A REFUSED attach is a counted outcome, not a
	///         frame failure: one broken attachment must not stop the rest of the world.
	///
	/// @note ONE registry at a time. The binding table is the bridge's, not the registry's, so a host that
	///       owns several containers (an editor world plus a PIE world) must tick the ACTIVE one -- exactly
	///       the model `SceneMirror` follows. Entities that are absent from the registry passed here are
	///       "gone" from the bridge's point of view, and their instances are released (counted in
	///       `InstancesDestroyed`), which is the same rule that releases a destroyed entity's instance.
	virtual bool Tick(IECSRegistry& Registry, float DeltaSeconds) = 0;

	[[nodiscard]] virtual FSkeletalWorldStats GetStats() const noexcept = 0;

	/// @brief The runtime instance this entity currently owns (`false` when it has none / was refused).
	///
	/// Read-only and entity-keyed on purpose: `SceneMirror` must turn an ECS entity into the
	/// `(Index, Generation)` pair `FRenderPrimitive` carries, and the binding table is this bridge's --
	/// neither the ECS (pose-blind) nor the renderer (entity-blind) may own a second copy of it.
	///
	/// The answer is the pair the bridge would tick THIS FRAME: an entity whose `FSkeletalMeshComponent`
	/// names an unregistered asset (or whose create was refused) has no binding and therefore answers
	/// `false`, which is the renderer's documented "skip this primitive" input -- never a bind-pose draw.
	///
	/// @param OutInstance Untouched when the answer is `false`.
	/// @note Appended at the END of the vtable so every existing slot keeps its index.
	virtual bool FindInstance(FEntity Entity, FSkeletalInstanceHandle& OutInstance) const = 0;
};

/// @brief Anonymous cross-DLL lookup. Returns `nullptr` when the plugin is not installed.
[[nodiscard]] inline ISkeletalWorldBridge* GetSkeletalWorldBridge() noexcept
{
	return GetService<ISkeletalWorldBridge>();
}

} // namespace Maho