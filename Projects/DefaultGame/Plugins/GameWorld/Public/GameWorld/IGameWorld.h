/// @file
/// @brief The PROJECT-SPECIALIZED world of `DefaultGame` (`GameWorld.dll`): the managed active
///        `IECSRegistry`, the project's frame-level system dispatch (`EGameWorldSystemPhase` /
///        `IGameWorldSystem`), prefab instantiation (`SpawnPrefab`), `.mscene` scene serialization and
///        play mode.
///
/// Why this is a PROJECT plugin and not engine mechanism (M4 Step 4.3): `Plugins/ECS` is a pure,
/// multi-instance DATA container -- it knows nothing about a "world", a system, a phase or a frame.
/// Everything that decides WHICH container the game is currently looking at, HOW its systems are
/// ordered, WHAT a `.masset` prefab turns into and WHAT a `.mscene` file contains, is a project
/// decision and therefore lives here:
///   - **Many containers, one active.** `IECSService` may hand out any number of independent
///     registries (edit state, PIE, an asset preview, a test). `IGameWorld` owns the DEFAULT one
///     (`"DefaultGameWorld"`, created when the module starts) and points every convenient accessor at
///     the ACTIVE one, so an editor can switch worlds with a single call (`SetActiveRegistry`) and the
///     whole downstream (`SceneMirror`, panels, gameplay) follows without knowing it happened.
///   - **Two project phases.** `Simulation` (physics / motion / AI / gameplay) always runs before
///     `PostSimulation` (transform aggregation / render-snapshot publication), so a publisher that
///     registered FIRST still observes the transforms written THIS frame.
///   - **Prefabs become entities.** `SpawnPrefab` walks `FPrefabAsset::Nodes`, composes the parent
///     chain into world transforms and creates one entity per node in the ACTIVE registry, resolving
///     the GPU mesh / material / texture handles asynchronously through `Asset` + `RenderKit` when
///     those two are installed (a CLI process has neither and still gets the entities).
///     `SpawnPrefabByGuid` is the streaming entry point: it reuses the assets a
///     `RequestLoadAsync` package already made resident instead of importing anything itself.
///   - **Scenes are files, not memories.** `SaveSceneToString` / `LoadSceneFromString` (and the
///     `...File` pair) serialize `FSceneDocument` through `IArchiveService`'s JSON codec, so a `.mscene`
///     is a readable, diff-able, agent-authorable document describing every entity and the exact subset
///     of the four standard components it owns.
///   - **Play mode leaves no trace.** `EnterPlayMode` clones the active container into an isolated
///     `"PlayWorld"` registry and switches to it; `ExitPlayMode` destroys that clone and switches back,
///     so whatever gameplay did (positions, spawned entities, destroyed entities) never reaches the
///     edit state.
///
/// Build red line: consumers link only the header-only `GameWorld.Interfaces` target, so no plugin
/// ever imports `GameWorld.lib` (verified with `dumpbin /DEPENDENTS`).
#pragma once

#include <Asset/IAsset.h>
#include <Components/StandardComponents.h>
#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/TaskSystem.h>
#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <StandardAssets/StandardAssets.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Project-level execution phases: a publisher always runs after every simulation writer.
enum class EGameWorldSystemPhase : std::uint8_t
{
	Simulation     = 0, ///< physics / motion / AI / gameplay logic (the default)
	PostSimulation = 1, ///< transform aggregation / render-snapshot publication (e.g. `SceneMirror`)
};

/// @brief Which standard components ONE `.mscene` entity record carries (`FSceneEntityRecord::ComponentMask`).
///
/// A bitmask instead of "always four components" is what makes the file honest about a transform-only
/// entity: a prefab node with no resolvable mesh must NOT come back from disk with a default cube
/// attached to it. The four bits are the whole vocabulary of the format.
enum class ESceneComponentMask : std::uint32_t
{
	None      = 0,
	Transform = 1u << 0,
	Velocity  = 1u << 1,
	Mesh      = 1u << 2,
	Camera    = 1u << 3,

	/// @brief Every standard component (the mask a fully populated entity carries).
	All       = Transform | Velocity | Mesh | Camera,
};

[[nodiscard]] constexpr ESceneComponentMask operator|(ESceneComponentMask Lhs,
	ESceneComponentMask Rhs) noexcept
{
	return static_cast<ESceneComponentMask>(static_cast<std::uint32_t>(Lhs)
		| static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasSceneComponent(ESceneComponentMask Value,
	ESceneComponentMask Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief ONE entity of a `.mscene` document: the components it owns plus the mask that says so.
///
/// The four payloads are always PRESENT as bytes (a reflected struct is a fixed layout), and
/// `ComponentMask` decides which of them are live. That keeps the JSON flat and diff-able while still
/// round-tripping "this entity has exactly a transform" without inventing a null component.
/// @note `FMeshRenderComponent::AlbedoTexture` is `bTransient` in the reflection table, so the device
///       handle never reaches the file -- `AlbedoAssetGuid` / `MeshAssetGuid` are what persist.
struct FSceneEntityRecord
{
	/// @brief `ESceneComponentMask` bits: which of the four payloads this entity actually owns.
	std::uint32_t        ComponentMask = 0;
	FTransformComponent Transform{};
	FVelocityComponent   Velocity{};
	FMeshRenderComponent Mesh{};
	FCameraComponent     Camera{};
};

/// @brief The whole `.mscene` document: a versioned, human/AI readable scene.
///
/// The format is `.masset`'s cousin: a JSON object produced by `IArchiveService` from this reflected
/// type (`"$type": "FSceneDocument"` + `"$version"`), so a tool can read it, an agent can diff it and a
/// hand edit is a legal input. Schema evolution is the archive's own rule: an unknown field is skipped,
/// an absent field keeps its C++ default.
struct FSceneDocument
{
	/// @brief Bumped whenever the record shape changes (the archive writes it as `"$version"`).
	std::uint32_t SchemaVersion = 1;

	/// @brief Optional document name (a file stem, a level name); never used for identity.
	std::string Name;

	/// @brief Every entity of the scene, in chunk sweep order.
	std::vector<FSceneEntityRecord> Entities;
};

class IGameWorld;

/// @brief Extension point for project systems (gameplay, mirror publishing, ...) driven by the world.
class IGameWorldSystem
{
public:
	virtual ~IGameWorldSystem() = default;

	/// @brief Stable unique name (diagnostics / tracing / duplicate-registration detection).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Execution phase; the default keeps every system in the simulation phase.
	[[nodiscard]] virtual EGameWorldSystemPhase GetPhase() const noexcept
	{
		return EGameWorldSystemPhase::Simulation;
	}

	/// @brief Contributes this frame's tasks to the HOST's single flat `FTaskSystem`.
	/// @note Declare every touched component through the registry's ledger token and
	///       `Builder.Read` / `Builder.Write`: the host's `FMemoryAccessLedger` then derives the exact
	///       ordering against every other system (no locks, no manual dependency macros).
	virtual void RegisterTasks(FTaskSystem& Tasks, IGameWorld& World, const FFrameAdvance& Adv,
		double Dt) = 0;
};

/// @brief The project world service (implemented by the anonymous `GameWorld.dll` plugin).
class IGameWorld
{
public:
	virtual ~IGameWorld() = default;

	// ── Registry ownership / active-world switching ────────────────────────────────────────────

	/// @brief The container every convenience accessor forwards to (`nullptr` only while shutting down).
	[[nodiscard]] virtual IECSRegistry* GetRegistry() noexcept = 0;

	/// @brief Read-only view of the active container.
	[[nodiscard]] virtual const IECSRegistry* GetRegistry() const noexcept = 0;

	/// @brief The container the module created at startup (`"DefaultGameWorld"`).
	[[nodiscard]] virtual IECSRegistry* GetDefaultRegistry() noexcept = 0;

	/// @brief Points every accessor at `Registry`; `nullptr` switches back to the default container.
	/// @return `false` only when the world is shut down (a null `Registry` is always accepted).
	/// @note This is the ONE call an editor needs to swap `EditorWorld` -> `PIEWorld` -> back.
	virtual bool SetActiveRegistry(IECSRegistry* Registry) = 0;

	// ── System registry + per-frame dispatch ──────────────────────────────────────────────────

	/// @brief Registers a project system (duplicates and `nullptr` are rejected).
	virtual bool RegisterSystem(IGameWorldSystem* System) = 0;

	/// @brief Removes a project system (`false` when it was not registered).
	virtual bool UnregisterSystem(IGameWorldSystem* System) = 0;

	[[nodiscard]] virtual std::size_t GetSystemCount() const noexcept = 0;

	/// @brief Drives one frame: `BeginFrame` on the active container, then every system in
	///        `Simulation` -> `PostSimulation` order (registration order inside a phase).
	virtual void BuildFrame(FTaskSystem& Tasks, const FFrameAdvance& Adv, double Dt) = 0;

	// ── Project-level prefab instantiation ────────────────────────────────────────────────────

	/// @brief Instantiates an imported `PF_*.masset` hierarchy into the ACTIVE container.
	///
	/// One entity per node (a pure transform node included), with the parent chain
	/// (`FPrefabNode::ParentIndex`) composed into a WORLD transform: the parent's scale is applied to
	/// the child's local offset, that offset is rotated by the parent's rotation, and the result is
	/// added to the parent's world position; `WorldOrigin` offsets every root node. Rotation composes
	/// additively in Euler space (the engine's convention) and scale composes Hadamard-wise.
	///
	/// A node with a valid `MeshGuid` additionally gets an `FMeshRenderComponent` when its mesh can be
	/// resolved: with `Asset` installed the guid is loaded by identity and, with `RenderKit` also
	/// installed, the GPU mesh / albedo texture / material base colour are resolved through its
	/// mirrors. In a pure CLI process neither exists, so the entity is created with its transform only
	/// -- the caller never has to guard for "is there a renderer".
	/// @param Prefab      The decoded prefab (local transforms + parent indices).
	/// @param WorldOrigin Offset added to every root node (the placement of the instance).
	/// @param OutEntities Optional sink: cleared, then filled with the created entities in node order.
	/// @return `false` for an empty prefab or an unavailable active container.
	virtual bool SpawnPrefab(const FPrefabAsset& Prefab,
		const FVec3& WorldOrigin = FVec3{ 0.0f, 0.0f, 0.0f },
		std::vector<FEntity>* OutEntities = nullptr) = 0;

	/// @brief Instantiates the prefab that the asset hub has ALREADY streamed in, addressed by its guid.
	///
	/// This is the "I asked for a prefab, I got a world" call: the whole prefab -> mesh -> material ->
	/// texture closure was pulled by ONE `IAssetService::RequestLoadAsync({ PrefabGuid })`, so the world
	/// does not import anything here -- it resolves the root guid against the resident slot table
	/// (`ResolveGuidHandle`, O(1)) and composes the hierarchy exactly like `SpawnPrefab` does.
	///
	/// Nothing is queued when the prefab is not resident: the answer is `false`, because a project that
	/// wanted a streaming package would have opened the request first. (`SpawnPrefab` keeps working for a
	/// caller that already holds a decoded `FPrefabAsset`, e.g. a hand-authored one.)
	/// @param PrefabGuid  The `.masset` identity of the prefab to instantiate.
	/// @param WorldOrigin Offset added to every root node (the placement of the instance).
	/// @param OutEntities Optional sink: cleared, then filled with the created entities in node order.
	/// @return `false` when the hub is absent, the prefab is not resident, or its payload was released.
	virtual bool SpawnPrefabByGuid(FAssetGuid PrefabGuid,
		const FVec3& WorldOrigin = FVec3{ 0.0f, 0.0f, 0.0f },
		std::vector<FEntity>* OutEntities = nullptr) = 0;

	// ── `.mscene` scene serialization (Archive/JSON over the 4 standard components) ────────────

	/// @brief Serializes the ACTIVE container into a `.mscene` JSON document.
	///
	/// Every live entity becomes one `FSceneEntityRecord` carrying the subset of the four standard
	/// components it owns (`FSceneTransform` / `Velocity` / `Mesh` / `Camera`), and the document is written
	/// by `IArchiveService` (`EArchiveFormatType::Json`), so the result is a readable, diff-able, agent
	/// consumable text file -- not a binary blob.
	///
	/// @param OutJson Replaced with the UTF-8 JSON document on success (cleared on failure).
	/// @return `false` when `Archive.dll` is not installed or the active container is gone.
	/// @note Call at a FRAME BOUNDARY: the sweep reads raw chunks, and a structural change from another
	///       task would invalidate them mid-walk (the ECS contract states exactly this).
	/// @note `FMeshRenderComponent::AlbedoTexture` is `bTransient`, so no device handle is ever written;
	///       `MeshAssetGuid` / `AlbedoAssetGuid` are the identities that survive the round trip.
	virtual bool SaveSceneToString(std::string& OutJson) const = 0;

	/// @brief Replaces (or appends to) the ACTIVE container from a `.mscene` JSON document.
	///
	/// @param Json        The document (a `FSceneDocument` produced by `SaveSceneToString`, a hand edit or
	///                    an agent-authored file).
	/// @param bClearFirst `true` (the default) empties the container first, so a load is a REPLACE; `false`
	///                    merges the document's entities into whatever is already there.
	/// @return `false` when `Archive.dll` is absent, the document does not parse, or an entity could not be
	///         created (a partially applied load is possible and is reported by the return value).
	/// @note When `Asset` AND `RenderKit` are installed, a record whose `MeshAssetGuid` / `AlbedoAssetGuid`
	///       is valid gets its GPU `MeshId` / `AlbedoTexture` re-resolved here, so a loaded scene renders
	///       exactly like the one that was saved.
	virtual bool LoadSceneFromString(std::string_view Json, bool bClearFirst = true) = 0;

	/// @brief Writes `SaveSceneToString`'s document to `VirtualOrPhysicalPath`.
	///
	/// The path rule is the asset layer's own: a leading `'/'` is a VFS path (`IVirtualFileSystem::
	/// WriteFile`), anything else is a physical path whose parent directory is created on demand.
	/// @return `false` when the serialization, the VFS write or the file write fails.
	virtual bool SaveSceneFile(std::string_view VirtualOrPhysicalPath) const = 0;

	/// @brief Reads a `.mscene` document from `VirtualOrPhysicalPath` and applies it (`LoadSceneFromString`).
	/// @return `false` when the file cannot be read or the document cannot be applied.
	virtual bool LoadSceneFile(std::string_view VirtualOrPhysicalPath, bool bClearFirst = true) = 0;

	// ── Play mode: an isolated `"PlayWorld"` clone of the edit state ──────────────────────────

	/// @brief Clones the ACTIVE container into a NEW `"PlayWorld"` registry and switches to it.
	///
	/// This is the editor's "Play" button expressed with the ECS's own multi-instance capability: the
	/// edit-state container is never touched, so whatever gameplay does to entity positions (or to the
	/// entity set itself) cannot leak back into the scene the user is editing. The per-entity component
	/// PAYLOAD is cloned; entity handles are NOT preserved (the play world allocates its own), because a
	/// handle from one registry is meaningless in another by design.
	///
	/// @return `false` when the ECS factory / active container is gone, or when play mode is already on
	///         (an idempotent second call answers `true`).
	/// @note Frame boundary only (structural changes).
	virtual bool EnterPlayMode() = 0;

	/// @brief Destroys `"PlayWorld"`, restores the container play mode was entered from, and reports the
	///        edit state is intact (it always is -- it was never touched).
	/// @return `false` when play mode is not on, or the registry could not be destroyed.
	/// @note Frame boundary only (structural changes).
	virtual bool ExitPlayMode() = 0;

	/// @brief Whether `EnterPlayMode` is currently in effect (`"PlayWorld"` is the active container).
	[[nodiscard]] virtual bool IsInPlayMode() const noexcept = 0;

	// ── Thin inline forwarding (all of it lands on `GetRegistry()`) ───────────────────────────

	template <CComponent T>
	bool RegisterComponent()
	{
		return GetRegistry()->RegisterComponent<T>();
	}

	template <CComponent T>
	[[nodiscard]] std::uint8_t* GetComponentLedgerToken()
	{
		return GetRegistry()->GetComponentLedgerToken<T>();
	}

	[[nodiscard]] FEntity CreateEntity()
	{
		return GetRegistry()->CreateEntity();
	}

	template <CComponent... Ts>
	[[nodiscard]] FEntity CreateEntity(const Ts&... Values)
	{
		return GetRegistry()->CreateEntity<Ts...>(Values...);
	}

	bool DestroyEntity(FEntity Entity)
	{
		return GetRegistry()->DestroyEntity(Entity);
	}

	[[nodiscard]] bool IsAlive(FEntity Entity) const noexcept
	{
		return GetRegistry()->IsAlive(Entity);
	}

	[[nodiscard]] std::size_t GetEntityCount() const noexcept
	{
		return GetRegistry()->GetEntityCount();
	}

	[[nodiscard]] std::size_t GetArchetypeCount() const noexcept
	{
		return GetRegistry()->GetArchetypeCount();
	}

	[[nodiscard]] std::size_t GetChunkCount() const noexcept
	{
		return GetRegistry()->GetChunkCount();
	}

	[[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept
	{
		return GetRegistry()->GetRegisteredComponentCount();
	}

	void Clear()
	{
		GetRegistry()->Clear();
	}

	template <CComponent T>
	bool AddComponent(FEntity Entity, const T& Value)
	{
		return GetRegistry()->AddComponent<T>(Entity, Value);
	}

	template <CComponent T>
	bool AddTag(FEntity Entity)
	{
		return GetRegistry()->AddTag<T>(Entity);
	}

	template <CComponent T>
	bool RemoveComponent(FEntity Entity)
	{
		return GetRegistry()->RemoveComponent<T>(Entity);
	}

	template <CComponent T>
	[[nodiscard]] bool HasComponent(FEntity Entity) const noexcept
	{
		return GetRegistry()->HasComponent<T>(Entity);
	}

	template <CComponent T>
	[[nodiscard]] T* GetComponent(FEntity Entity) noexcept
	{
		return GetRegistry()->GetComponent<T>(Entity);
	}

	template <CComponent T>
	[[nodiscard]] const T* GetComponent(FEntity Entity) const noexcept
	{
		return GetRegistry()->GetComponent<T>(Entity);
	}

	[[nodiscard]] FEntityQueryBuilder Query()
	{
		return GetRegistry()->Query();
	}

	void Playback(FEntityCommandBuffer& Buffer)
	{
		GetRegistry()->Playback(Buffer);
	}

	[[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept
	{
		return GetRegistry()->GetCurrentFrame();
	}

	[[nodiscard]] std::uint64_t GetWriteVersion() const noexcept
	{
		return GetRegistry()->GetWriteVersion();
	}
};

/// @brief Anonymous cross-DLL lookup of the project world (`nullptr` when `GameWorld` is absent).
[[nodiscard]] inline IGameWorld* GetGameWorld() noexcept
{
	return GetService<IGameWorld>();
}

} // namespace Maho