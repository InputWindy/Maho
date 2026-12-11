/// @file
/// @brief Anonymous `SkeletalWorldBridge`: the ECS-side half of Maho's P0 character pipeline.
///
/// What this file is responsible for (and what it deliberately is NOT):
///   - It is the ONLY place where an `FEntity` and a `FSkeletalInstanceHandle` are married: instances are
///     created when an entity first carries a usable `FSkeletalMeshComponent`, re-targeted when the asset
///     pair or the clip changes, and destroyed when the entity stops being one (or disappears from the
///     query). The `ISkeletalRuntime` stays entity-blind; the ECS stays pose-blind.
///   - It resolves the attachment hierarchy in TWO passes with the pose advance in between, because a
///     rigid attach needs a WORLD matrix (`ComponentToWorld`) while a socket attach needs the pose of
///     THIS frame. UE gets the same behaviour from component-update recursion (`UpdateComponentToWorld`
///     walks parents); this bridge gets it from an explicit fixed order, which is what makes the frame
///     reproducible and makes the socket phase provably later than the pose advance.
///   - It writes exactly three things back into the ECS: `FTransformComponent::Position` (a character
///     capsule's feet, Phase 0), `FWorldTransformComponent` (per resolved entity) and
///     `BoneMatrixRevision` / `TimeSeconds` (per skeletal entity). It never stores a palette in the
///     ECS -- the palette stays in the runtime, and the render side reads it through
///     `ISkeletalRuntime::GetInstanceView` with the revision as its cache key (§9.6).
///
/// The ordering contract (a comment that must survive every future edit):
///   0. StepCharacters           (capsule roots, `FEntity::Index` order, physics values in / out)
///   1. SyncInstances            (entities sorted by `FEntity::Index`, so two runs are identical)
///   2. ResolveRigidAttachments  (non-socket attaches, parent before child, cycles / missing parents
///                                refused and counted; chains that hang off a SOCKET are deferred)
///   3. PushWorldAndTick         (`SetComponentToWorld` for every instance, then ONE `Tick(dt)`)
///   4. ResolveSocketAttachments (reads THIS frame's socket; a stale pose keeps the previous world)
///                                + the deferred rigid chains, now that the socket worlds exist
///   5. WriteBack                (`FWorldTransformComponent` / revision / time)
/// Swapping 2 and 4 would feed the pose a stale world; moving 3 before 2 would tick the pose with last
/// frame's matrices; moving 4 before 3 would read the previous pose and put a one-frame lag on every
/// weapon in the project. Phase 0 must stay FIRST for the same reason one level up: it is what makes the
/// root's authored transform THIS frame's, so the mesh child and every weapon hang off the position the
/// character really has now instead of the one it had when the frame started. None of the steps is
/// optional.
///
/// Refusals: every rejection has a counter in `FSkeletalWorldStats`, and NONE of them throws, recurses
/// or crashes -- a broken attachment is a counted, localised defect, never a frame failure and never a
/// silent repair. The one thing that is deliberately NOT counted is a non-finite authored TRS: the bridge
/// is a resolver, not an authoring validator, and the runtime already refuses a non-finite
/// `ComponentToWorld`, so a bad value cannot poison a palette (it stays visible in the world component).
#include <Components/StandardComponents.h>
#include <ECS/EntityQuery.h>
#include <Log/ILog.h>
#include <Physics/IPhysics.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>

#include "SkeletalWorldBridgeInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using Maho::ESkeletalSpaceType;
using Maho::FAssetGuid;
using Maho::FAttachmentComponent;
using Maho::FCharacterControllerComponent;
using Maho::FCharacterMoveInput;
using Maho::FCharacterMovementConfig;
using Maho::FEntity;
using Maho::FEntityChunkView;
using Maho::FMat4;
using Maho::FSkeletalInstanceHandle;
using Maho::FSkeletalInstanceView;
using Maho::FSkeletalMeshComponent;
using Maho::FSkeletalWorldStats;
using Maho::FTransformComponent;
using Maho::FWorldTransformComponent;
using Maho::IECSRegistry;
using Maho::IPhysicsService;
using Maho::ISkeletalRuntime;
using Maho::ISkeletalWorldBridge;

/// @brief "no parent node" sentinel (`FAttachmentNode::ParentNode`).
inline constexpr std::uint32_t KNoAttachmentNode = 0xFFFFFFFFu;

/// @brief The fixed size of `FAttachmentComponent::SocketName` (the frozen 32-byte field).
inline constexpr std::size_t KSocketNameBytes = 32u;

/// @brief `(Generation << 32) | Index`: a stable key for one entity SLOT VERSION.
///
/// It is the `EntityKey` handed to `ISkeletalRuntime::CreateInstance` and the key the warn-once table is
/// built from, so a recycled slot (same index, new generation) can never be mistaken for the entity that
/// used to live there -- the same generational rule the ECS itself uses.
[[nodiscard]] constexpr std::uint64_t EntityKeyOf(FEntity Entity) noexcept
{
	return (static_cast<std::uint64_t>(Entity.Generation) << 32u)
		| static_cast<std::uint64_t>(Entity.Index);
}

/// @brief The inverse of `EntityKeyOf` (used to ask the registry whether a warned entity still exists).
[[nodiscard]] constexpr FEntity EntityOfKey(std::uint64_t Key) noexcept
{
	return FEntity{ static_cast<std::uint32_t>(Key & 0xFFFFFFFFu),
		static_cast<std::uint32_t>(Key >> 32u) };
}

/// @brief The parent-relative TRS of an attachment.
///
/// The rotation is NORMALISED for the same reason `RegisterSkeleton` normalises every reference-pose
/// rotation: `FMat4::MakeTRS(quaternion)` assumes a unit quaternion, and an authoring pipeline that stores
/// a slightly-scaled one would otherwise scale the whole subtree. A zero quaternion becomes the identity
/// (the documented `FQuat::Normalized` behaviour) instead of a degenerate matrix.
[[nodiscard]] FMat4 MakeRelative(const FAttachmentComponent& Attachment) noexcept
{
	return FMat4::MakeTRS(Attachment.RelativePosition, Attachment.RelativeRotation.Normalized(),
		Attachment.RelativeScale);
}

/// @brief `true` when the 32-byte socket field holds no NUL at all (the writer stored >= 32 bytes).
[[nodiscard]] bool IsUnterminatedSocketName(const char (&Field)[KSocketNameBytes]) noexcept
{
	for (std::size_t Index = 0; Index < KSocketNameBytes; ++Index)
	{
		if (Field[Index] == '\0')
		{
			return false;
		}
	}
	return true;
}

/// @brief Reads the socket field, honouring the ">= 32 bytes is a caller bug" rule of §9.1.
/// @param bOutUnterminated `true` when the field has no terminator; the returned view is then the
///        truncated 31-byte prefix, which is exactly what the resolver looks up.
[[nodiscard]] std::string_view ReadSocketName(const char (&Field)[KSocketNameBytes],
	bool& bOutUnterminated) noexcept
{
	bOutUnterminated = IsUnterminatedSocketName(Field);
	if (bOutUnterminated)
	{
		return std::string_view(Field, KSocketNameBytes - 1u);
	}
	std::size_t Length = 0;
	while (Length < KSocketNameBytes && Field[Length] != '\0')
	{
		++Length;
	}
	return std::string_view(Field, Length);
}

/// @brief FNV-1a over the raw 32 bytes: the warn-once key of an unterminated socket field.
[[nodiscard]] std::uint32_t NameHash(const char (&Field)[KSocketNameBytes]) noexcept
{
	std::uint32_t Hash = 2166136261u;
	for (std::size_t Index = 0; Index < KSocketNameBytes; ++Index)
	{
		Hash ^= static_cast<std::uint32_t>(static_cast<unsigned char>(Field[Index]));
		Hash *= 16777619u;
	}
	return Hash;
}

/// @brief One entity that carries `FSkeletalMeshComponent`, captured before anything is mutated.
struct FSkeletalRow
{
	FEntity               Entity{};
	FSkeletalMeshComponent Component{};
};

/// @brief One entity <-> instance binding owned by this bridge.
///
/// The "applied" fields record what the RUNTIME was last told, not what the component says: the component
/// is authoring data that may be edited every frame, and re-issuing an unchanged `SetSequence` would
/// restart the clip (a looping-only change therefore has its own flag-only call, `SetLooping`).
///
/// There is deliberately NO clock in here: the animation time is the runtime's (`Slot->Time`, published
/// through `FSkeletalInstanceView::TimeSeconds`), and a second accumulator on this side would immediately
/// disagree with the clip it claims to describe -- it cannot fold at the clip length and it cannot see a
/// seek.
struct FEntityBinding
{
	FEntity                 Entity{};
	FSkeletalInstanceHandle Instance{};
	FAssetGuid              SkeletonGuid{};
	FAssetGuid              MeshGuid{};
	FAssetGuid              SequenceGuid{};
	/// @brief The effective play rate last applied (`0` while paused).
	float                   PlayRate    = 1.0f;
	/// @brief The looping flag last applied through `SetSequence` / `SetLooping`.
	bool                    bLooping    = true;
};

/// @brief The world this bridge resolved for an entity on a PREVIOUS frame.
///
/// Only the socket phase reads it: a stale pose means "the value you are looking at is not this frame's",
/// and the honest answer is the transform that was last really resolved -- never the origin, and never a
/// freshly fabricated identity matrix.
struct FLastWorld
{
	FEntity Entity{};
	FMat4   World = FMat4::Identity();
};

/// @brief The state of one attachment entity inside a single `Tick`.
enum class ENodeStateType : std::uint8_t
{
	Unresolved = 0, ///< not attempted yet
	OnPath     = 1, ///< on the current walk stack (cycle detection)
	Resolved   = 2, ///< `World` is this frame's resolved world
	Refused    = 3, ///< rejected: `World` is the entity's own authored world root
	Deferred   = 4, ///< its chain passes through a socket attach, i.e. it waits for phase 4
};

/// @brief One attachment entity inside a single `Tick` (a scratch value, rebuilt every frame).
struct FAttachmentNode
{
	FEntity              Entity{};
	FAttachmentComponent Attachment{};
	/// @brief `true` when `SocketName` is non-empty: the socket phase owns this node.
	bool          bSocket = false;
	/// @brief Index of the parent node when the parent ALSO carries an attachment; else `KNoAttachmentNode`.
	std::uint32_t ParentNode = KNoAttachmentNode;
	/// @brief The parent entity (only meaningful when the node's `State != Refused`).
	FEntity       ParentEntity{};
	/// @brief Parent world when the parent is a live entity WITHOUT an attachment component.
	FMat4         ParentWorld = FMat4::Identity();
	/// @brief The entity's own authored world root (also the answer when the attach is refused).
	FMat4         OwnWorld = FMat4::Identity();
	/// @brief This frame's resolved world (valid when `State == Resolved`).
	FMat4         World = FMat4::Identity();
	ENodeStateType State = ENodeStateType::Unresolved;
};

/// @brief One "this defect was already reported" record.
struct FWarnKey
{
	std::uint64_t EntityKey = 0;
	std::uint32_t Reason    = 0;
	std::uint32_t Detail    = 0;

	[[nodiscard]] bool operator==(const FWarnKey& Rhs) const noexcept
	{
		return EntityKey == Rhs.EntityKey && Reason == Rhs.Reason && Detail == Rhs.Detail;
	}
};

/// @brief Why an entity was skipped or rebuilt (the `Reason` half of a warn-once key).
enum class ESkipReason : std::uint32_t
{
	UnboundSkeleton        = 1, ///< `SkeletonGuid == {}`
	UnregisteredSkeleton   = 2,
	UnregisteredMesh       = 3,
	InstanceCreateRefused  = 4,
	SequenceRefused        = 5,
	PlayRateRefused        = 6,
	InstanceVanished       = 7, ///< the runtime dropped the slot behind our back (e.g. runtime Shutdown)
	UnterminatedSocketName = 8,
	LoopingRefused         = 9, ///< `SetLooping` refused: the instance is gone
};

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Collection (read-only; no chunk pointer survives past these two functions)
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Collects every entity that carries `FSkeletalMeshComponent`, sorted by `FEntity::Index`.
void CollectSkeletalRows(IECSRegistry& Registry, std::vector<FSkeletalRow>& OutRows)
{
	OutRows.clear();
	std::vector<FEntityChunkView> Chunks;
	Registry.Query().WithAll<FSkeletalMeshComponent>().CollectChunks(Chunks);

	std::size_t Total = 0;
	for (const FEntityChunkView& Chunk : Chunks)
	{
		Total += Chunk.EntityCount;
	}
	OutRows.reserve(Total);

	for (const FEntityChunkView& Chunk : Chunks)
	{
		const Maho::TReadSpan<FSkeletalMeshComponent> Column =
			Chunk.ReadColumn<FSkeletalMeshComponent>();
		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			OutRows.push_back(FSkeletalRow{ Chunk.Entities[Row], Column[Row] });
		}
	}

	// Determinism: the entity index is the ONE ordering every consumer in the engine already agrees on
	// (`SceneMirror` writes `EntityIndex` into each primitive, the ECS recycles slots by index), so a
	// frame's work order never depends on chunk packing or on archetype creation order.
	std::sort(OutRows.begin(), OutRows.end(), [](const FSkeletalRow& Left, const FSkeletalRow& Right)
		{ return Left.Entity.Index < Right.Entity.Index; });
}

/// @brief The world root an entity's own authored data describes (`Identity` without a transform).
[[nodiscard]] FMat4 AuthoredWorld(const IECSRegistry& Registry, FEntity Entity) noexcept
{
	const FTransformComponent* const Transform = Registry.GetComponent<FTransformComponent>(Entity);
	if (Transform == nullptr)
	{
		// No authored transform at all: the entity IS the origin. This is the same value a transform-less
		// node has in every scene graph, and it is what makes an entity usable as a pure attachment root
		// (a bone-socket driver that has no transform of its own).
		return FMat4::Identity();
	}
	return FMat4::MakeTRS(Transform->Position, Transform->RotationEuler, Transform->Scale);
}

/// @brief Collects every entity that carries `FCharacterControllerComponent`, sorted by `FEntity::Index`.
///
/// Same determinism rule as `CollectSkeletalRows`: the step order is the entity index, never chunk
/// packing, so a world with several characters resolves them in one reproducible sequence. Only the
/// ENTITIES are captured here -- the component is re-resolved per entity inside the phase, because the
/// step writes back into it and a chunk span must not be held across a write.
void CollectCharacterEntities(IECSRegistry& Registry, std::vector<FEntity>& OutEntities)
{
	OutEntities.clear();
	std::vector<FEntityChunkView> Chunks;
	Registry.Query().WithAll<FCharacterControllerComponent>().CollectChunks(Chunks);

	std::size_t Total = 0;
	for (const FEntityChunkView& Chunk : Chunks)
	{
		Total += Chunk.EntityCount;
	}
	OutEntities.reserve(Total);

	for (const FEntityChunkView& Chunk : Chunks)
	{
		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			OutEntities.push_back(Chunk.Entities[Row]);
		}
	}
	std::sort(OutEntities.begin(), OutEntities.end(), [](const FEntity& Left, const FEntity& Right)
		{
			// Index ascending, with the generation as a total-order tie-break: one live registry cannot
			// hold two entities with the same index, so the tie-break is unreachable in practice and
			// only exists to keep `std::sort`'s result well defined.
			return (Left.Index != Right.Index) ? (Left.Index < Right.Index)
											   : (Left.Generation < Right.Generation);
		});
}

/// @brief Collects every entity that carries `FAttachmentComponent`, sorted by `FEntity::Index`, with
///        every parent link classified (`ParentNode` / `ParentWorld` / refused).
void CollectAttachmentNodes(IECSRegistry& Registry, std::vector<FAttachmentNode>& OutNodes,
	FSkeletalWorldStats& Stats)
{
	OutNodes.clear();
	std::vector<FEntityChunkView> Chunks;
	Registry.Query().WithAll<FAttachmentComponent>().CollectChunks(Chunks);

	std::size_t Total = 0;
	for (const FEntityChunkView& Chunk : Chunks)
	{
		Total += Chunk.EntityCount;
	}
	OutNodes.reserve(Total);

	for (const FEntityChunkView& Chunk : Chunks)
	{
		const Maho::TReadSpan<FAttachmentComponent> Column =
			Chunk.ReadColumn<FAttachmentComponent>();
		for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
		{
			FAttachmentNode Node;
			Node.Entity     = Chunk.Entities[Row];
			Node.Attachment = Column[Row];
			// `bSocket` is decided by the LENGTH of the name, not by a separate flag: an empty name means
			// "attach to the parent entity", any name means "attach to that bone socket". The
			// NUL-termination diagnostic belongs to the socket phase, which owns the actual lookup.
			bool bIgnored = false;
			Node.bSocket  = !ReadSocketName(Node.Attachment.SocketName, bIgnored).empty();
			OutNodes.push_back(Node);
		}
	}

	std::sort(OutNodes.begin(), OutNodes.end(),
		[](const FAttachmentNode& Left, const FAttachmentNode& Right)
		{ return Left.Entity.Index < Right.Entity.Index; });

	// ── classify every parent link ────────────────────────────────────────────────────────────────
	// A parent lookup is a binary search over the (already sorted) node table, so a chain of N
	// attachments costs O(N log N) and never a recursion. Nothing is inserted into `OutNodes` after this
	// sort, so every `ParentNode` index stays valid for the rest of the frame.
	for (FAttachmentNode& Node : OutNodes)
	{
		Node.OwnWorld = AuthoredWorld(Registry, Node.Entity);
		Node.World    = Node.OwnWorld;

		const FEntity Parent{ Node.Attachment.ParentIndex, Node.Attachment.ParentGeneration };
		const bool bParentNamed = Node.Attachment.ParentGeneration != 0u;
		if (!bParentNamed || !Registry.IsAlive(Parent))
		{
			// Either "generation 0 == no parent" (§9.1: the entity is a world root, counted) or a parent
			// that is dead / recycled. Both are refusals of the SAME family: there is no transform to
			// inherit, so the entity keeps its own world root and the counter says why.
			Node.State = ENodeStateType::Refused;
			++Stats.RejectedMissingParents;
			continue;
		}

		Node.ParentEntity = Parent;
		const auto ParentIt = std::lower_bound(OutNodes.begin(), OutNodes.end(), Parent.Index,
			[](const FAttachmentNode& Candidate, std::uint32_t Index)
			{ return Candidate.Entity.Index < Index; });
		if (ParentIt != OutNodes.end() && ParentIt->Entity == Parent)
		{
			Node.ParentNode = static_cast<std::uint32_t>(
				std::distance(OutNodes.begin(), ParentIt));
		}
		else
		{
			// The parent is alive but has no attachment component: its world is its own authored root,
			// resolved once here instead of being looked up again for every child.
			Node.ParentWorld = AuthoredWorld(Registry, Parent);
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Rigid-chain resolution (iterative: no recursion, whatever the depth)
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Resolves ONE rigid chain, parent before child, using an explicit stack.
///
/// The walk exploits the invariant that an attachment has at most ONE parent, which turns the graph into
/// a functional graph: walking up the parent links either reaches a node whose world is already known
/// (a resolved parent, a non-attachment parent, or the world root), reaches a socket attach that has not
/// been resolved yet (deferred), or re-enters the current path (a cycle).
///
/// @param bClimbThroughDeferred `false` during phase 2 (a chain that touches a socket waits for phase 4);
///        `true` during phase 4b (every socket node is resolved by then, so a `Deferred` marker on the
///        way up is just "not visited by this walk yet").
void ResolveRigidChain(std::vector<FAttachmentNode>& Nodes, std::size_t Start,
	bool bClimbThroughDeferred, std::vector<std::size_t>& Stack, FSkeletalWorldStats& Stats)
{
	Stack.clear();
	std::size_t Current = Start;
	FMat4       Base    = FMat4::Identity();
	bool        bBaseRefused  = false;
	bool        bBaseDeferred = false;

	for (;;)
	{
		const ENodeStateType State = Nodes[Current].State;
		if (State == ENodeStateType::OnPath)
		{
			// `Current` sits on the current path, so the path from it to the top of the stack is exactly
			// one cycle. Every node BELOW it on the stack merely REACHES the cycle and is refused for the
			// same reason -- which is why this is ONE counter increment and not one per entity: `A -> B ->
			// A` is one defect, and `RejectedCycles == 1` is the honest report (§9.4 U5).
			++Stats.RejectedCycles;
			for (const std::size_t Index : Stack)
			{
				Nodes[Index].State = ENodeStateType::Refused;
				Nodes[Index].World = Nodes[Index].OwnWorld;
			}
			return;
		}
		if (State == ENodeStateType::Resolved)
		{
			Base = Nodes[Current].World;
			break;
		}
		if (State == ENodeStateType::Refused)
		{
			bBaseRefused = true;
			break;
		}
		if (State == ENodeStateType::Deferred && !bClimbThroughDeferred)
		{
			bBaseDeferred = true;
			break;
		}

		Stack.push_back(Current);
		Nodes[Current].State = ENodeStateType::OnPath;

		if (Nodes[Current].ParentNode == KNoAttachmentNode)
		{
			Base = Nodes[Current].ParentWorld;
			break;
		}

		const std::uint32_t Parent = Nodes[Current].ParentNode;
		if (Nodes[Parent].bSocket && Nodes[Parent].State != ENodeStateType::Resolved
			&& Nodes[Parent].State != ENodeStateType::Refused)
		{
			// The parent's world IS a bone socket, i.e. it only exists once the pose advanced (phase 3).
			bBaseDeferred = true;
			break;
		}
		Current = Parent;
	}

	if (bBaseDeferred)
	{
		for (const std::size_t Index : Stack)
		{
			Nodes[Index].State = ENodeStateType::Deferred;
		}
		return;
	}

	if (bBaseRefused)
	{
		for (const std::size_t Index : Stack)
		{
			Nodes[Index].State = ENodeStateType::Refused;
			Nodes[Index].World = Nodes[Index].OwnWorld;
		}
		return;
	}

	// `Base` is the world of whatever sits just below the TOP of the stack, and the top of the stack is
	// the highest ancestor -- so popping from the back IS the parent-before-child order.
	for (auto It = Stack.rbegin(); It != Stack.rend(); ++It)
	{
		FAttachmentNode& Node = Nodes[*It];
		Node.World            = Base * MakeRelative(Node.Attachment);
		Node.State            = ENodeStateType::Resolved;
		Base                  = Node.World;
		++Stats.NonSocketAttachments;
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The bridge
// ════════════════════════════════════════════════════════════════════════════════════════════════

class FSkeletalWorldBridgeService final : public ISkeletalWorldBridge
{
public:
	// ── ISkeletalWorldBridge ──────────────────────────────────────────────────────────────────────
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override;
	bool Tick(IECSRegistry& Registry, float DeltaSeconds) override;
	[[nodiscard]] FSkeletalWorldStats GetStats() const noexcept override;
	bool FindInstance(FEntity Entity, FSkeletalInstanceHandle& OutInstance) const override;

private:
	// ── phase 0: the capsule characters (§12.2) ──────────────────────────────────────────────────
	/// @brief Advances every entity that carries `FCharacterControllerComponent`, writing the resulting
	///        FEET position back into its `FTransformComponent` (one phase, `FEntity::Index` order).
	void StepCharacters(IECSRegistry& Registry, float DeltaSeconds);

	// ── bindings ──────────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] std::size_t FindBinding(FEntity Entity) const noexcept;
	void                      EraseBinding(ISkeletalRuntime& Runtime, std::size_t Index);
	void                      SortBindings();

	/// @brief Phase 1: create / destroy / re-target instances. Fills `OutWanted` with the indices into
	///        `Skeletals` that ended up with a live instance.
	void SyncInstances(ISkeletalRuntime& Runtime, const std::vector<FSkeletalRow>& Skeletals,
		std::vector<std::size_t>& OutWanted);

	/// @brief Creates an instance for `Row` and appends a binding; `false` when the runtime refused.
	bool CreateBinding(ISkeletalRuntime& Runtime, const FSkeletalRow& Row);

	// ── helpers ───────────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool MarkWarned(std::uint64_t EntityKey, ESkipReason Reason,
		std::uint32_t Detail = 0u);
	void               PruneWarnings(const IECSRegistry& Registry);
	[[nodiscard]] const FMat4* FindLastWorld(FEntity Entity) const noexcept;
	void               WriteWorld(IECSRegistry& Registry, FEntity Entity, const FMat4& World) const;

	mutable std::mutex          Mutex;
	bool                        bStarted    = false;
	/// @brief The "no `IPhysicsService` this frame" diagnostic was already printed (warn-once).
	bool                        bMissingPhysicsWarned = false;
	std::uint64_t               FrameNumber = 0;
	FSkeletalWorldStats         Stats{};
	std::vector<FEntityBinding> Bindings;   ///< sorted by (entity index, entity generation)
	std::vector<FLastWorld>     LastWorlds; ///< sorted by entity index
	std::vector<FWarnKey>       Warned;     ///< bounded by the number of malformed entities
};

// ── lifecycle ───────────────────────────────────────────────────────────────────────────────────

bool FSkeletalWorldBridgeService::Startup()
{
	const std::unique_lock Lock(Mutex);
	if (bStarted)
	{
		return true;
	}
	Bindings.clear();
	LastWorlds.clear();
	Warned.clear();
	Stats       = FSkeletalWorldStats{};
	FrameNumber = 0;
	bMissingPhysicsWarned = false;
	bStarted    = true;
	return true;
}

void FSkeletalWorldBridgeService::Shutdown()
{
	const std::unique_lock Lock(Mutex);
	// Release every instance this bridge created: the runtime is a process-wide service that outlives this
	// bridge, so leaving the instances behind would be a leak no later `Startup` could even find.
	if (ISkeletalRuntime* const Runtime = Maho::GetSkeletalRuntime())
	{
		for (const FEntityBinding& Binding : Bindings)
		{
			Runtime->DestroyInstance(Binding.Instance);
		}
	}
	Bindings.clear();
	LastWorlds.clear();
	Warned.clear();
	Stats       = FSkeletalWorldStats{};
	FrameNumber = 0;
	bMissingPhysicsWarned = false;
	bStarted    = false;
}

bool FSkeletalWorldBridgeService::IsStarted() const noexcept
{
	const std::unique_lock Lock(Mutex);
	return bStarted;
}

FSkeletalWorldStats FSkeletalWorldBridgeService::GetStats() const noexcept
{
	const std::unique_lock Lock(Mutex);
	return Stats;
}

bool FSkeletalWorldBridgeService::FindInstance(FEntity Entity,
	FSkeletalInstanceHandle& OutInstance) const
{
	// The SAME lock and the SAME binding table the frame writes through: a consumer that resolves an
	// entity in the middle of a renderer gather either sees the binding the last completed `Tick` left
	// behind, or sees none -- never a half-updated record.
	const std::unique_lock Lock(Mutex);

	// `FindBinding` is a binary search over the (index, generation) sorted table, so a scene with
	// thousands of characters does not turn this into a linear scan per primitive per frame.
	const std::size_t Index = FindBinding(Entity);
	if (Index >= Bindings.size())
	{
		return false;
	}
	// A binding always carries a valid handle (it is erased the moment its instance is released), but the
	// check keeps "false means there is nothing to draw" true even if that invariant ever changes.
	if (!Bindings[Index].Instance.IsValid())
	{
		return false;
	}
	OutInstance = Bindings[Index].Instance;
	return true;
}

// ── bindings ────────────────────────────────────────────────────────────────────────────────────

std::size_t FSkeletalWorldBridgeService::FindBinding(FEntity Entity) const noexcept
{
	// `Bindings` is sorted by (index, generation), i.e. the same total order the ECS uses.
	const auto It = std::lower_bound(Bindings.begin(), Bindings.end(), Entity,
		[](const FEntityBinding& Candidate, const FEntity& Key)
		{
			return (Candidate.Entity.Index != Key.Index) ? (Candidate.Entity.Index < Key.Index)
														 : (Candidate.Entity.Generation < Key.Generation);
		});
	if (It != Bindings.end() && It->Entity == Entity)
	{
		return static_cast<std::size_t>(std::distance(Bindings.begin(), It));
	}
	return Bindings.size();
}

void FSkeletalWorldBridgeService::SortBindings()
{
	std::sort(Bindings.begin(), Bindings.end(),
		[](const FEntityBinding& Left, const FEntityBinding& Right)
		{
			return (Left.Entity.Index != Right.Entity.Index)
				? (Left.Entity.Index < Right.Entity.Index)
				: (Left.Entity.Generation < Right.Entity.Generation);
		});
}

void FSkeletalWorldBridgeService::EraseBinding(ISkeletalRuntime& Runtime, std::size_t Index)
{
	Runtime.DestroyInstance(Bindings[Index].Instance);
	++Stats.InstancesDestroyed;
	Bindings.erase(Bindings.begin() + static_cast<std::ptrdiff_t>(Index));
}

bool FSkeletalWorldBridgeService::MarkWarned(std::uint64_t EntityKey, ESkipReason Reason,
	std::uint32_t Detail)
{
	const FWarnKey Key{ EntityKey, static_cast<std::uint32_t>(Reason), Detail };
	for (const FWarnKey& Existing : Warned)
	{
		if (Existing == Key)
		{
			return false;
		}
	}
	Warned.push_back(Key);
	return true;
}

void FSkeletalWorldBridgeService::PruneWarnings(const IECSRegistry& Registry)
{
	// A warn-once table that never forgets is a leak with a diagnostics flavour: an editor session that
	// spawns and destroys malformed prefabs would grow it without bound. The entity key is generational,
	// so "the entity this warned about is gone" is exactly `!IsAlive`.
	for (std::size_t Index = 0; Index < Warned.size();)
	{
		if (Registry.IsAlive(EntityOfKey(Warned[Index].EntityKey)))
		{
			++Index;
		}
		else
		{
			Warned.erase(Warned.begin() + static_cast<std::ptrdiff_t>(Index));
		}
	}
}

const FMat4* FSkeletalWorldBridgeService::FindLastWorld(FEntity Entity) const noexcept
{
	const auto It = std::lower_bound(LastWorlds.begin(), LastWorlds.end(), Entity.Index,
		[](const FLastWorld& Candidate, std::uint32_t Index)
		{ return Candidate.Entity.Index < Index; });
	if (It != LastWorlds.end() && It->Entity == Entity)
	{
		return &It->World;
	}
	return nullptr;
}

void FSkeletalWorldBridgeService::WriteWorld(IECSRegistry& Registry, FEntity Entity,
	const FMat4& World) const
{
	FWorldTransformComponent* const Existing = Registry.GetComponent<FWorldTransformComponent>(Entity);
	if (Existing != nullptr)
	{
		Existing->World       = World;
		Existing->FrameNumber = FrameNumber;
		return;
	}
	const FWorldTransformComponent Fresh{ World, FrameNumber };
	// A refused `AddComponent` (an entity destroyed between the query and this line) is not an error this
	// bridge can act on: the entity is gone, and next frame it will not be in the query either.
	(void)Registry.AddComponent<FWorldTransformComponent>(Entity, Fresh);
}

bool FSkeletalWorldBridgeService::CreateBinding(ISkeletalRuntime& Runtime, const FSkeletalRow& Row)
{
	const FSkeletalInstanceHandle Instance = Runtime.CreateInstance(EntityKeyOf(Row.Entity),
		Row.Component.SkeletonGuid, Row.Component.MeshGuid);
	if (!Instance.IsValid())
	{
		if (MarkWarned(EntityKeyOf(Row.Entity), ESkipReason::InstanceCreateRefused))
		{
			MAHO_LOG_WARN("SkeletalWorld",
				"entity {}:{}: CreateInstance refused the (skeleton, mesh) pair: no instance is created "
				"this frame",
				Row.Entity.Index, Row.Entity.Generation);
		}
		return false;
	}

	FEntityBinding Fresh;
	Fresh.Entity       = Row.Entity;
	Fresh.Instance     = Instance;
	Fresh.SkeletonGuid = Row.Component.SkeletonGuid;
	Fresh.MeshGuid     = Row.Component.MeshGuid;
	Bindings.push_back(Fresh);
	SortBindings();
	++Stats.InstancesCreated;
	return true;
}

// ── phase 0: the capsule characters (§12.2) ─────────────────────────────────────────────────────

void FSkeletalWorldBridgeService::StepCharacters(IECSRegistry& Registry, float DeltaSeconds)
{
	std::vector<FEntity> Characters;
	CollectCharacterEntities(Registry, Characters);
	if (Characters.empty())
	{
		return;
	}

	// Anonymous resolution, ONCE per frame (never linked): a process without `Physics.dll` has no
	// capsule solver at all, and there is no honest stand-in for one inside this plugin -- a bridge-side
	// integration would be a second, divergent movement model (and the very thing §12.1 forbids by
	// requiring `IPhysics.h`'s types). So the phase is SKIPPED and counted; the characters keep the
	// position they have, and the diagnostic says exactly why.
	IPhysicsService* const Physics = Maho::GetPhysicsService();
	if (Physics == nullptr)
	{
		if (!bMissingPhysicsWarned)
		{
			bMissingPhysicsWarned = true;
			MAHO_LOG_WARN("SkeletalWorld",
				"{} character(s) carry FCharacterControllerComponent but no IPhysicsService is "
				"installed: every capsule step is SKIPPED this run (install Physics.dll to move a "
				"character)",
				Characters.size());
		}
		Stats.SkippedCharacterSteps += static_cast<std::uint64_t>(Characters.size());
		return;
	}

	for (const FEntity Entity : Characters)
	{
		// Re-resolved per entity (never a held span): the step writes back into the component, and a
		// chunk pointer must not be trusted across a write.
		FCharacterControllerComponent* const Controller =
			Registry.GetComponent<FCharacterControllerComponent>(Entity);
		if (Controller == nullptr)
		{
			continue; // destroyed between the query and this line
		}

		// ── 1) intent: the wish velocity, and the jump EDGE consumed exactly once ─────────────────
		FCharacterMoveInput Input;
		Input.WishHorizontalVelocity = Controller->DesiredVelocity;
		Input.Dt                      = DeltaSeconds;
		if (Controller->bJumpRequested)
		{
			Input.bJumpPressed = true;
			// The flag is an EDGE, not a held state: it is cleared HERE, before the step, so a single
			// request can never become two jumps (the physics service also refuses a mid-air press, but
			// a flag this bridge leaves set would silently re-arm on the landing frame).
			Controller->bJumpRequested = false;
		}

		// ── 2) the ONE jump speed ─────────────────────────────────────────────────────────────────
		// §12.1 freezes `JumpSpeed` on the component, so it is the authority; the config copy carries it
		// into the physics call, which keeps exactly one place an ECS author tunes (the alternative --
		// reading `Config.JumpSpeed` here -- would be a second value for the same number, and nothing
		// would say which one the picture obeyed).
		FCharacterMovementConfig StepConfig = Controller->Config;
		StepConfig.JumpSpeed                = Controller->JumpSpeed;

		// ── 3) the step itself (a pure value in / value out call) ─────────────────────────────────
		Controller->State     = Physics->StepCharacterMovement(Controller->State, Input, StepConfig);
		Controller->bOnGround = Controller->State.bOnGround ? 1u : 0u;

		// ── 4) write-back: the capsule's FEET position, and ONLY the position ──────────────────────
		// `FCharacterMovementState::FeetPosition` is feet-space by contract (`IPhysics.h`), which is
		// exactly what `FTransformComponent::Position` means for a character root. The rotation is left
		// untouched: the yaw a caller / input layer wrote is the character's facing, and the physics
		// solver deliberately has no opinion about it.
		if (FTransformComponent* const Transform = Registry.GetComponent<FTransformComponent>(Entity);
			Transform != nullptr)
		{
			Transform->Position = Controller->State.FeetPosition;
		}
		++Stats.CharacterSteps;
	}
}

// ── phase 1 ─────────────────────────────────────────────────────────────────────────────────────

void FSkeletalWorldBridgeService::SyncInstances(ISkeletalRuntime& Runtime,
	const std::vector<FSkeletalRow>& Skeletals, std::vector<std::size_t>& OutWanted)
{
	OutWanted.clear();

	// A "wanted" entity is one that can actually be posed: a valid skeleton guid that IS registered, and a
	// mesh guid that is either empty or registered. Everything else is skipped WITH a diagnostic -- an
	// entity that names an asset nobody loaded is an authoring/loading defect, and silently creating a
	// bind-pose instance for it would hide the defect behind a character that never animates.
	for (std::size_t Slot = 0; Slot < Skeletals.size(); ++Slot)
	{
		const FEntity&                Entity    = Skeletals[Slot].Entity;
		const FSkeletalMeshComponent& Component = Skeletals[Slot].Component;
		const std::uint64_t           Key       = EntityKeyOf(Entity);

		if (!Component.SkeletonGuid.IsValid())
		{
			if (MarkWarned(Key, ESkipReason::UnboundSkeleton))
			{
				MAHO_LOG_WARN("SkeletalWorld",
					"entity {}:{} carries FSkeletalMeshComponent with an unset SkeletonGuid: no instance "
					"is created (bind the skeleton asset, or drop the component)",
					Entity.Index, Entity.Generation);
			}
			continue;
		}
		if (!Runtime.HasSkeleton(Component.SkeletonGuid))
		{
			if (MarkWarned(Key, ESkipReason::UnregisteredSkeleton))
			{
				MAHO_LOG_WARN("SkeletalWorld",
					"entity {}:{} names a skeleton that is not registered in ISkeletalRuntime: no instance "
					"is created (register the asset first)",
					Entity.Index, Entity.Generation);
			}
			continue;
		}
		if (Component.MeshGuid.IsValid() && !Runtime.HasMesh(Component.MeshGuid))
		{
			if (MarkWarned(Key, ESkipReason::UnregisteredMesh))
			{
				MAHO_LOG_WARN("SkeletalWorld",
					"entity {}:{} names a mesh that is not registered in ISkeletalRuntime: no instance is "
					"created",
					Entity.Index, Entity.Generation);
			}
			continue;
		}

		// ── an existing binding must still be alive and still describe THIS entity's assets ───────
		std::size_t BindingIndex = FindBinding(Entity);
		if (BindingIndex < Bindings.size())
		{
			FSkeletalInstanceView Probe{};
			if (!Runtime.GetInstanceView(Bindings[BindingIndex].Instance, Probe))
			{
				// The runtime dropped the slot behind our back (its own `Shutdown`, or a host that called
				// `DestroyInstance`). Nothing to release and nothing to count as OUR destroy: forget it and
				// re-create below, with a diagnostic so the ownership break stays visible.
				if (MarkWarned(Key, ESkipReason::InstanceVanished))
				{
					MAHO_LOG_WARN("SkeletalWorld",
						"entity {}:{} lost the instance this bridge created (the runtime no longer knows "
						"the handle): re-creating it",
						Entity.Index, Entity.Generation);
				}
				Bindings.erase(Bindings.begin() + static_cast<std::ptrdiff_t>(BindingIndex));
				BindingIndex = Bindings.size();
			}
		}

		// A different skeleton or mesh is a different instance: the bone count, the buffers and the
		// palette meaning all change, so it is destroyed and re-created (never "patched in place").
		if (BindingIndex < Bindings.size()
			&& (!(Bindings[BindingIndex].SkeletonGuid == Component.SkeletonGuid)
				|| !(Bindings[BindingIndex].MeshGuid == Component.MeshGuid)))
		{
			EraseBinding(Runtime, BindingIndex);
			BindingIndex = Bindings.size();
		}

		if (BindingIndex >= Bindings.size())
		{
			if (!CreateBinding(Runtime, Skeletals[Slot]))
			{
				continue;
			}
			BindingIndex = FindBinding(Entity);
			if (BindingIndex >= Bindings.size())
			{
				continue;
			}
		}

		// ── clip changes ──────────────────────────────────────────────────────────────────────────
		// `{}` means "stop at the bind pose". There is no `ClearSequence` in the B1 contract, so the only
		// honest way to honour it is to drop and re-create the instance: its readable pose is then the
		// creation-time reference pose again, and `bPoseValid == false` -- which is exactly what the socket
		// phase reports as stale.
		//
		// ONLY a changed `SequenceGuid` re-issues `SetSequence`. A changed `bLooping` is a FLAG change and
		// goes through `SetLooping` below, which leaves the clip AND its clock alone: re-issuing the clip
		// for a flag would seek back to 0 and pop the character back to its first frame.
		if (!(Bindings[BindingIndex].SequenceGuid == Component.SequenceGuid))
		{
			if (Component.SequenceGuid.IsValid())
			{
				if (Runtime.SetSequence(Bindings[BindingIndex].Instance, Component.SequenceGuid,
						Component.bLooping, 0.0f))
				{
					Bindings[BindingIndex].SequenceGuid = Component.SequenceGuid;
					Bindings[BindingIndex].bLooping     = Component.bLooping;
				}
				else if (MarkWarned(Key, ESkipReason::SequenceRefused))
				{
					MAHO_LOG_WARN("SkeletalWorld",
						"entity {}:{}: SetSequence refused the clip (wrong skeleton, or the asset is not "
						"registered): the instance keeps its previous clip",
						Entity.Index, Entity.Generation);
				}
			}
			else
			{
				EraseBinding(Runtime, BindingIndex);
				if (!CreateBinding(Runtime, Skeletals[Slot]))
				{
					continue;
				}
				BindingIndex = FindBinding(Entity);
				if (BindingIndex >= Bindings.size())
				{
					continue;
				}
			}
		}
		else if (Component.bLooping != Bindings[BindingIndex].bLooping)
		{
			// Flag only: same clip, same `Time`, same pose. The clock keeps running from where it was,
			// which is what a `bLooping` edit in the inspector is supposed to mean.
			if (Runtime.SetLooping(Bindings[BindingIndex].Instance, Component.bLooping))
			{
				Bindings[BindingIndex].bLooping = Component.bLooping;
			}
			else if (MarkWarned(Key, ESkipReason::LoopingRefused))
			{
				MAHO_LOG_WARN("SkeletalWorld",
					"entity {}:{}: SetLooping refused (the runtime no longer knows the instance): keeping "
					"the previous looping flag",
					Entity.Index, Entity.Generation);
			}
		}

		// ── play rate ─────────────────────────────────────────────────────────────────────────────
		// `bPaused` is expressed as an effective rate of 0 rather than as "do not tick": a paused character
		// must still hold a VALID pose, otherwise every socket on it would report stale and every
		// attachment would freeze at whatever world it happened to have.
		const float EffectivePlayRate = Component.bPaused ? 0.0f : Component.PlayRate;
		if (!(EffectivePlayRate == Bindings[BindingIndex].PlayRate))
		{
			if (Runtime.SetPlayRate(Bindings[BindingIndex].Instance, EffectivePlayRate))
			{
				Bindings[BindingIndex].PlayRate = EffectivePlayRate;
			}
			else if (MarkWarned(Key, ESkipReason::PlayRateRefused))
			{
				MAHO_LOG_WARN("SkeletalWorld",
					"entity {}:{}: SetPlayRate refused the effective rate {} (non-finite): keeping {}",
					Entity.Index, Entity.Generation, static_cast<double>(EffectivePlayRate),
					static_cast<double>(Bindings[BindingIndex].PlayRate));
			}
		}

		++Stats.Syncs;
		OutWanted.push_back(Slot);
	}

	// ── destroy the bindings whose entity is gone (or is no longer usable) ────────────────────────
	if (!Bindings.empty())
	{
		std::vector<std::uint64_t> WantedKeys;
		WantedKeys.reserve(OutWanted.size());
		for (const std::size_t Slot : OutWanted)
		{
			WantedKeys.push_back(EntityKeyOf(Skeletals[Slot].Entity));
		}
		std::sort(WantedKeys.begin(), WantedKeys.end());

		for (std::size_t Index = 0; Index < Bindings.size();)
		{
			// Membership in `OutWanted` -- not merely "the entity still exists": an entity may survive
			// while its component became unusable (an unregistered guid), and that case is exactly the one
			// that must release its instance.
			if (std::binary_search(WantedKeys.begin(), WantedKeys.end(),
					EntityKeyOf(Bindings[Index].Entity)))
			{
				++Index;
				continue;
			}
			EraseBinding(Runtime, Index);
		}
	}
}

// ── the frame ───────────────────────────────────────────────────────────────────────────────────

bool FSkeletalWorldBridgeService::Tick(IECSRegistry& Registry, float DeltaSeconds)
{
	if (!std::isfinite(DeltaSeconds))
	{
		// A non-finite clock cannot advance a clip; the frame is refused instead of writing NaN times.
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}
	ISkeletalRuntime* const Runtime = Maho::GetSkeletalRuntime();
	if (Runtime == nullptr || !Runtime->IsStarted())
	{
		// Without a STARTED instance runtime there is no pose to advance and no socket to read. That is a
		// real frame failure (the plugin set is incomplete, or the runtime was shut down under us), not a
		// refused attachment.
		return false;
	}

	// The frame counter advances HERE, after every "this frame cannot run" early return above, so it only
	// ever counts frames that really complete -- and everything written below (the world component's
	// `FrameNumber` included) carries the frame it belongs to.
	FrameNumber = FrameNumber + 1u;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 0 -- StepCharacters (§12.2)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// It runs BEFORE the capture below because the capture reads authored transforms: the mesh child's
	// rigid attachment and every socket-driven prop are composed from the ROOT's `FTransformComponent`,
	// so a character that moved this frame must move everything hanging off it in the SAME frame. Any
	// later position would put the whole character one frame behind its own capsule.
	StepCharacters(Registry, DeltaSeconds);

	// ── capture (nothing below may hold a chunk pointer across a mutation) ────────────────────────
	std::vector<FSkeletalRow>    Skeletals;
	std::vector<FAttachmentNode> Nodes;
	CollectSkeletalRows(Registry, Skeletals);
	CollectAttachmentNodes(Registry, Nodes, Stats);

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 1 -- SyncInstances
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<std::size_t> Wanted;
	SyncInstances(*Runtime, Skeletals, Wanted);

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 2 -- ResolveRigidAttachments (non-socket only; a chain behind a socket is DEFERRED)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<std::size_t> WalkStack;
	for (std::size_t Index = 0; Index < Nodes.size(); ++Index)
	{
		if (Nodes[Index].bSocket || Nodes[Index].State != ENodeStateType::Unresolved)
		{
			continue;
		}
		ResolveRigidChain(Nodes, Index, false, WalkStack, Stats);
	}

	// ── the world every skeletal entity is ticked with ────────────────────────────────────────────
	// A skeletal entity is either a rigid attachment child (resolved above) or a world root; a skeletal
	// entity that is a SOCKET attach is refused by the P0 rule in phase 4, and its authored root is the
	// value it keeps -- which is also the only value available before the pose exists.
	std::vector<FMat4> WantedWorlds;
	WantedWorlds.reserve(Wanted.size());
	for (const std::size_t Slot : Wanted)
	{
		const FEntity Entity = Skeletals[Slot].Entity;
		const auto It = std::lower_bound(Nodes.begin(), Nodes.end(), Entity.Index,
			[](const FAttachmentNode& Candidate, std::uint32_t Index)
			{ return Candidate.Entity.Index < Index; });
		if (It == Nodes.end() || !(It->Entity == Entity))
		{
			WantedWorlds.push_back(AuthoredWorld(Registry, Entity));
		}
		else if (It->State == ENodeStateType::Resolved)
		{
			WantedWorlds.push_back(It->World);
		}
		else
		{
			WantedWorlds.push_back(It->OwnWorld);
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 3 -- PushWorld + Tick(dt)  (ONE tick for the whole frame, after every world is in place)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	for (std::size_t Index = 0; Index < Wanted.size(); ++Index)
	{
		const std::size_t BindingIndex = FindBinding(Skeletals[Wanted[Index]].Entity);
		if (BindingIndex >= Bindings.size())
		{
			continue;
		}
		// A refused `SetComponentToWorld` (non-finite matrix) leaves the previous world in place: the
		// runtime keeps the instance consistent, and the socket phase reports the POSE, not the world.
		(void)Runtime->SetComponentToWorld(Bindings[BindingIndex].Instance, WantedWorlds[Index]);
	}
	// The batch entry point walks EVERY live instance in creation order -- including instances this bridge
	// does not own (a previewer, another subsystem). Their failure is not this bridge's failure, so the
	// aggregate answer is recorded as work done, not propagated as a frame error.
	(void)Runtime->Tick(DeltaSeconds);
	++Stats.Ticks;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 4 -- ResolveSocketAttachments (this frame's pose now exists)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	for (FAttachmentNode& Node : Nodes)
	{
		if (!Node.bSocket || Node.State != ENodeStateType::Unresolved)
		{
			continue; // an already-refused socket attach (missing parent) keeps its authored root
		}

		// ── P0 rule 1: the socket attach must NOT itself be bone-driven ───────────────────────────
		// Two bone-driven entities that hang off each other's sockets would each need the other's pose,
		// i.e. an unsatisfiable cycle that no ordering can break. Refusing it is a documented P0
		// limitation, counted so a character rig that needs it finds out immediately.
		if (Registry.HasComponent<FSkeletalMeshComponent>(Node.Entity))
		{
			Node.State = ENodeStateType::Refused;
			Node.World = Node.OwnWorld;
			++Stats.RejectedSocketParents;
			continue;
		}

		// ── P0 rule 2: the parent must actually offer that socket ─────────────────────────────────
		if (!Registry.HasComponent<FSkeletalMeshComponent>(Node.ParentEntity))
		{
			Node.State = ENodeStateType::Refused;
			Node.World = Node.OwnWorld;
			++Stats.RejectedSocketParents;
			continue;
		}
		const std::size_t ParentBinding = FindBinding(Node.ParentEntity);
		if (ParentBinding >= Bindings.size())
		{
			// The parent carries a skeletal component but has no live instance (an unregistered asset, a
			// refused create, or the bind-pose wait): nothing can resolve the socket.
			Node.State = ENodeStateType::Refused;
			Node.World = Node.OwnWorld;
			++Stats.RejectedSocketParents;
			continue;
		}

		bool                   bUnterminated = false;
		const std::string_view SocketName    = ReadSocketName(Node.Attachment.SocketName,
			bUnterminated);
		if (bUnterminated
			&& MarkWarned(EntityKeyOf(Node.Entity), ESkipReason::UnterminatedSocketName,
				NameHash(Node.Attachment.SocketName)))
		{
			// §9.1: a writer that stores >= 32 bytes is a caller bug. The lookup below uses the first 31
			// bytes; this line is the "it must not be silent" half of that rule.
			MAHO_LOG_WARN("SkeletalWorld",
				"entity {}:{}: FAttachmentComponent::SocketName is not NUL-terminated (>= 32 bytes); "
				"resolving the truncated 31-byte prefix '{}'",
				Node.Entity.Index, Node.Entity.Generation, SocketName);
		}

		FMat4 SocketWorld = FMat4::Identity();
		bool  bStale      = true;
		if (!Runtime->TryGetSocketTransform(Bindings[ParentBinding].Instance, SocketName,
				ESkeletalSpaceType::World, SocketWorld, bStale))
		{
			// The parent's skeleton has no such socket (or its instance is gone). NO fallback to a
			// same-named bone and NO fallback to the parent's transform (the B1 contract).
			Node.State = ENodeStateType::Refused;
			Node.World = Node.OwnWorld;
			++Stats.RejectedSocketParents;
			continue;
		}

		if (bStale)
		{
			// The pose is not this frame's (no clip bound yet, a failed tick, or the frame a clip was
			// re-issued). Reading it would put an unpredictable lag on the attachment, so the entity keeps
			// the world it last really resolved. On the very first frame there is no such value, and the
			// entity's own authored root is used -- never a fabricated identity matrix.
			const FMat4* const Previous = FindLastWorld(Node.Entity);
			Node.World = (Previous != nullptr) ? *Previous : Node.OwnWorld;
			Node.State = ENodeStateType::Resolved;
			++Stats.StaleSocketReads;
			continue;
		}

		Node.World = SocketWorld * MakeRelative(Node.Attachment);
		Node.State = ENodeStateType::Resolved;
		++Stats.SocketAttachments;
	}

	// ── phase 4b: the rigid chains that were waiting for a socket world ──────────────────────────
	for (std::size_t Index = 0; Index < Nodes.size(); ++Index)
	{
		if (Nodes[Index].bSocket || Nodes[Index].State != ENodeStateType::Deferred)
		{
			continue;
		}
		ResolveRigidChain(Nodes, Index, true, WalkStack, Stats);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// PHASE 5 -- WriteBack
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<FLastWorld> Resolved;
	Resolved.reserve(Nodes.size() + Wanted.size());
	for (const FAttachmentNode& Node : Nodes)
	{
		if (Node.State == ENodeStateType::Resolved || Node.State == ENodeStateType::Refused)
		{
			Resolved.push_back(FLastWorld{ Node.Entity, Node.World });
		}
	}
	for (std::size_t Index = 0; Index < Wanted.size(); ++Index)
	{
		Resolved.push_back(FLastWorld{ Skeletals[Wanted[Index]].Entity, WantedWorlds[Index] });
	}
	std::sort(Resolved.begin(), Resolved.end(), [](const FLastWorld& Left, const FLastWorld& Right)
		{ return Left.Entity.Index < Right.Entity.Index; });
	Resolved.erase(std::unique(Resolved.begin(), Resolved.end(),
		[](const FLastWorld& Left, const FLastWorld& Right)
		{ return Left.Entity.Index == Right.Entity.Index; }), Resolved.end());

	// The world component is written FIRST and in one sweep: `AddComponent` migrates an entity between
	// archetypes (a structural change), so no component pointer may be held across it -- which is why the
	// per-entity skeletal writes below re-resolve their pointer instead of caching it.
	for (const FLastWorld& Entry : Resolved)
	{
		WriteWorld(Registry, Entry.Entity, Entry.World);
	}

	// The world this frame resolved becomes the "previous world" of the next one. Replacing the table
	// wholesale keeps `LastWorlds` bounded by the live attachment count and drops dead entities.
	LastWorlds = std::move(Resolved);

	// Per-entity post-tick values: the palette revision and the animation clock.
	for (const std::size_t Slot : Wanted)
	{
		const FEntity     Entity       = Skeletals[Slot].Entity;
		const std::size_t BindingIndex = FindBinding(Entity);
		if (BindingIndex >= Bindings.size())
		{
			continue;
		}
		FSkeletalInstanceView View{};
		if (!Runtime->GetInstanceView(Bindings[BindingIndex].Instance, View))
		{
			continue;
		}

		FSkeletalMeshComponent* const Component = Registry.GetComponent<FSkeletalMeshComponent>(Entity);
		if (Component == nullptr)
		{
			continue;
		}
		Component->BoneMatrixRevision = View.BoneMatrixRevision;
		// The clock is the RUNTIME's, copied verbatim: `View.TimeSeconds` is the clip time the readable
		// pose was really evaluated at (folded into `[0, LengthSeconds)` while looping, clamped at the
		// end otherwise). It advances by `dt * PlayRate` exactly when the pose really advanced (a paused
		// instance has rate 0, so its clock freezes with its pose), it folds at the clip seam because
		// the sampler folded, and it moves with a seek -- none of which a local `+= dt` accumulator could
		// do. Copying it (instead of re-deriving it) is what keeps "the animation time" one number.
		Component->TimeSeconds        = View.TimeSeconds;
	}

	PruneWarnings(Registry);
	return true;
}

} // namespace

// ── the private factory ──────────────────────────────────────────────────────────────────────────

namespace Maho
{

ISkeletalWorldBridge* CreateSkeletalWorldBridgeInternal()
{
	return new FSkeletalWorldBridgeService();
}

} // namespace Maho