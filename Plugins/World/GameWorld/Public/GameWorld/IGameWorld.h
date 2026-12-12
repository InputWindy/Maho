/// @file
/// @brief The PROJECT-SPECIALIZED world of `DefaultGame` (`GameWorld.dll`): the managed active
///        `IECSRegistry`, the project's frame-level system dispatch (`EGameWorldSystemPhase` /
///        `IGameWorldSystem`), prefab instantiation (`SpawnPrefab`), `.mscene` scene serialization and
///        play mode.
///
/// Why this is a PROJECT plugin and not engine mechanism (M4 Step 4.3): `Plugins/World/ECS` is a pure,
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
#include <GameWorld/EntityEditContract.h>
#include <GameWorld/WorldDocumentTypes.h>
#include <Math/IMath.h>
#include <StandardAssets/StandardAssets.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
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

/// @brief M-F1: ONE entity handed to `IGameWorld::SaveWorldEntitiesToDirectory` (pure input value).
///
/// The ECS handle is the only thing the caller owns -- the layer / display name are project choices, so
/// two agents saving into one world directory can route their entities to different `Layers/*.mlayer`
/// documents without knowing anything about the writer's internals.
/// @note An empty `LayerName` means the writer's default layer (`"Default"`).
struct FWorldEntitySaveEntry
{
	FEntity     Entity{};
	std::string LayerName;   ///< 空串表示默认层 "Default"
	std::string DisplayName; ///< 可选可读名（空串时写出 `Entity_<guid8>` 一类的确定性名字）
};

/// @brief M-F1: what one `SaveWorldEntitiesToDirectory` call actually did (deterministic diagnostics).
///
/// `WrittenRelativePaths` is the whole OBSERVABLE of an incremental save: it lists exactly the files
/// this call touched -- and nothing else, because the writer never deletes or rewrites a document the
/// caller did not hand it (that is what makes two agents writing two regions conflict-free).
struct FWorldRegionSaveResult
{
	std::uint32_t            SavedEntityCount = 0;
	std::uint32_t            SavedRegionCount = 0;
	std::uint32_t            SavedLayerCount  = 0;
	std::vector<std::string> WrittenRelativePaths; ///< 相对 WorldDir 的正斜杠路径，按字典序排序
};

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

	// ── Wave A: `.mworld` / OFPA / LWC large-world streaming (APPEND-ONLY) ───────────────────
	//
	// The five methods below are the ONLY ABI change Wave A makes to this interface, and they are
	// appended **after** every pre-existing virtual so the vtable slot order of `GetRegistry()`,
	// `SpawnPrefab()`, `SaveSceneToString()`, `EnterPlayMode()` and the rest is byte-identical to the
	// pre-Wave-A build. A `.mscene` save / load, a prefab spawn and play mode therefore behave exactly
	// as before, whether or not `WorldPartition.dll` is installed.

	/// @brief Loads a converted Wave A project directory into `OutPackage`.
	///
	/// What it reads (each one OPTIONAL; a missing document is skipped, never fatal):
	///   - `world_scene_manifest.json` (the converter's runtime index, preferred);
	///   - `*.mworld` (grids / data layers / LWC tile size / world bounds);
	///   - `Regions/**/Entities/*.mentity`, `Regions/**/Clusters/*.mcluster`, `Layers/*.mlayer`;
	///   - `WorldFX/*.mworldfx.json` and `benchmark_cameras.json`.
	///
	/// Every set is sorted by path before parsing, so two loads of the same directory produce an
	/// element-for-element identical package (Windows' enumeration order is NOT stable).
	///
	/// When `IWorldPartitionService` is installed (`Maho::GetWorldPartitionService()`), every instance is
	/// bucketed into its spatial cell and registered with the service immediately -- but **no entity is
	/// created here**: instantiation is the streaming pump's job, so a 100k-instance world costs no ECS
	/// memory until the player walks into it.
	///
	/// @param ProjectDir  Directory to scan (UTF-8 or the process's narrow encoding; both accepted).
	/// @param OutPackage  Replaced with the parsed package.
	/// @param OutError    Optional sink for a human-readable reason on failure.
	/// @return `false` when the directory is unusable, a required document is malformed, or no Wave A
	///         content exists at all.
	virtual bool LoadWorldPackageFromDirectory(std::string_view ProjectDir,
		FLoadedWorldPackage& OutPackage, std::string* OutError = nullptr) = 0;

	/// @brief Mounts `Package` for streaming: resets the partition, registers grids / data layers /
	///        cells and installs this world as the activation sink.
	///
	/// @param FocusX / FocusY / FocusZ  Initial streaming focus (metres, D1 absolute).
	/// @return `false` when `WorldPartition.dll` is not installed, the package has no grid, or the
	///         active container is gone (a CLI process without a registry can still load a package).
	/// @note The package is **copied**: the caller's `FLoadedWorldPackage` is not mutated, so a second
	///       mount of the same document is legal. Entity handles are always queryable through
	///       `FindEntityByGuid`.
	virtual bool MountWorldPartitionStreaming(const FLoadedWorldPackage& Package, double FocusX,
		double FocusY, double FocusZ) = 0;

	/// @brief Advances streaming by ONE frame around `(FocusX, FocusY, FocusZ)`.
	///
	/// The order is: world-origin rebase -> one streaming source -> `UpdateStreaming` (deterministic
	/// distance + grid-priority ordering, hysteresis unload at `LoadingRange * 1.25`) -> per-class budget
	/// gates -> `NotifyCellLoaded` for the cells whose content became ready -> activate / spawn / destroy
	/// entities.
	///
	/// A cell therefore needs **two** pumps before it is visible (load, then activate), which is exactly
	/// what makes the per-frame budget observable.
	///
	/// @param MaxCellsPerFrame  Budget for loads, activations and unloads alike (0 = no work).
	/// @return The number of cells this frame actually advanced (0 when nothing was due).
	virtual std::size_t PumpWorldStreaming(double FocusX, double FocusY, double FocusZ,
		std::uint32_t MaxCellsPerFrame) = 0;

	/// @brief Looks an entity up by its stable 128-bit identity.
	/// @return `false` when the GUID was never instantiated (outside every streaming radius).
	[[nodiscard]] virtual bool FindEntityByGuid(const FEntityGuid& Guid,
		FEntity& OutEntity) const noexcept = 0;

	/// @brief Reverse lookup: the stable identity behind an ECS handle.
	[[nodiscard]] virtual bool FindGuidByEntity(FEntity Entity,
		FEntityGuid& OutGuid) const noexcept = 0;

	// ── Wave 2C / W2C.2: HLOD proxy + LevelInstance cluster diagnostics (APPEND-ONLY) ─────────
	//
	// Appended **after** every pre-existing virtual (including the five Wave A streaming entries and
	// `FindGuidByEntity`), so the vtable slot order seen by an already-compiled consumer is
	// byte-identical: `LoadWorldPackageFromDirectory` / `MountWorldPartitionStreaming` /
	// `PumpWorldStreaming` / `.mscene` / prefab spawn all keep their old slots.
	//
	// Why ONE method instead of a configure API: the HLOD layers and the LevelInstance cluster tables
	// travel INSIDE the mounted `FLoadedWorldPackage` (`HlodLayers` / `LevelInstances`), which is the
	// same document-shaped contract as every other Wave A field. There is therefore nothing to push
	// after a mount -- `MountWorldPartitionStreaming` registers the layers, lets the partition service
	// synthesise the proxy cells, and the bridge batches the clusters per cell. What a caller needs is
	// an OBSERVABLE: how many proxies are on screen, how far the 500-instance LevelInstance compressed.

	/// @brief Diagnostics of the mounted world's HLOD proxies and LevelInstance cluster batches.
	///
	/// Returns a zeroed snapshot when no world is mounted (`Streaming` == `nullptr`), so a caller never
	/// has to guard. `HlodProxyActivatedCount` / `HlodFailoverCount` come from the partition service's
	/// own counters (they are the decision layer's truth, not a bridge-side guess), while
	/// `ClusterEntityCount` / `BatchRegisterCount` / `BatchUnregisterCount` are the bridge's.
	[[nodiscard]] virtual FWorldStreamingClusterStats GetStreamingClusterStats() const noexcept = 0;

	// ── M-F1: OFPA partition incremental writer + package instantiation (APPEND-ONLY) ────────
	//
	// W2C.2 added `GetStreamingClusterStats()`; M-F1 appends these TWO entries **after** it, so every
	// pre-existing slot of the vtable -- `.mscene`, prefab spawn, play mode, the five Wave A streaming
	// entries and the cluster diagnostics -- keeps its exact index for an already-compiled consumer.
	//
	// Why the pair belongs together: `SaveWorldEntitiesToDirectory` writes the ECS world back out as
	// `main.mworld` + `Regions/<rx>_<rz>/Entities/<guid32hex>.mentity` + `Layers/<layer>.mlayer`, and
	// `SpawnWorldPackage` reads a `LoadWorldPackageFromDirectory` package back INTO the ECS world with
	// its `FEntityGuid` bindings intact. One half without the other cannot be verified, which is why the
	// round trip lives inside this one plugin.

	/// @brief 按 OFPA 分区规范将指定实体集合（为空且 bSaveAllWhenEmpty=true 时保存当前世界全部实体）
	///        增量写回 `WorldDir`（`main.mworld` + `Regions/<rx>_<rz>/Entities/<guid32>.mentity` +
	///        `Layers/<layer>.mlayer`）。
	///
	/// The write rules (all of them are load-bearing for the "two agents, one world directory" story):
	///   - `rx = floor(Position.X / CellSizeMetres)`, `rz = floor(Position.Z / CellSizeMetres)`; a
	///     `CellSizeMetres <= 0` (or non-finite) falls back to the `64.0` m default;
	///   - the entity GUID comes from `FindGuidByEntity` first; an entity that has none gets a
	///     DETERMINISTIC non-zero `FEntityGuid` (never a random one) registered in the world's own
	///     `CEntityGuidRegistry`, so a second save of the same entity rewrites the SAME
	///     `<guid32hex>.mentity` file instead of spawning a twin;
	///   - rotation is written in DEGREES (the `.mentity` disk convention), which is exactly the inverse
	///     of `WorldDocumentLoader.cpp`'s `KDegToRadians`;
	///   - only the `.mentity` files of THIS call are overwritten: no other region, entity or layer file
	///     is deleted, moved or rewritten (an incremental save of one dirty entity touches one file);
	///   - `main.mworld` is written only when it does not exist yet (it carries the default grid set at
	///     `CellSizeMetres`); an existing document is preserved byte for byte;
	///   - `Layers/<layer>.mlayer` is MERGED: the entity GUIDs already in the file are parsed, unioned
	///     with this call's GUIDs, de-duplicated and sorted, so two agents writing the same layer never
	///     overwrite each other's membership.
	///
	/// @param WorldDir         World root directory (UTF-8 or the process's narrow encoding; both work).
	/// @param Entries          Entities to write; empty + `bSaveAllWhenEmpty` means "every live entity".
	/// @param CellSizeMetres   Grid cell edge in metres (`<= 0` → 64).
	/// @param bSaveAllWhenEmpty Whether an empty `Entries` means "the whole world" or "save nothing".
	/// @param OutResult        Replaced with the deterministic per-call report.
	/// @param OutError         Optional sink for a human-readable reason on failure.
	/// @return `false` when the world is unavailable, the directory cannot be created, or a file write
	///         fails (a partially written world is possible and is reported by the return value).
	/// @note Call at a FRAME BOUNDARY: the `bSaveAllWhenEmpty` sweep walks raw chunks.
	virtual bool SaveWorldEntitiesToDirectory(std::string_view WorldDir,
		std::span<const FWorldEntitySaveEntry> Entries, double CellSizeMetres, bool bSaveAllWhenEmpty,
		FWorldRegionSaveResult& OutResult, std::string* OutError = nullptr) = 0;

	/// @brief 将 `LoadWorldPackageFromDirectory` 解析出的 `FLoadedWorldPackage` 实例化进当前活动世界，
	///        保留每个实体的 `FEntityGuid` 映射，返回实际创建的实体数。
	///
	/// This is the "read the world back" half of the OFPA round trip: every `FWorldEntityRecord` of
	/// `Package.Entities` becomes one entity carrying `FTransformComponent` (position / Euler rotation /
	/// scale, straight from the document's radians) and -- when the record actually names a mesh or a
	/// material slot -- an `FMeshRenderComponent` whose `MeshAssetGuid` / `MaterialSlotGuids` are the
	/// PERSISTENT identities, with `MeshId` / `BaseColor` re-resolved through `Asset` + `RenderKit` when
	/// those two optional services are installed. A transform-only record therefore comes back with a
	/// transform only: it never grows a default cube it never had.
	///
	/// The record's `EntityGuid` is registered in the world's `CEntityGuidRegistry`, so `FindEntityByGuid`
	/// resolves it immediately after the spawn and a subsequent `SaveWorldEntitiesToDirectory` writes the
	/// SAME `<guid32hex>.mentity` file name.
	///
	/// @param Package     The decoded package (its `Manifest.Instances` are NOT spawned -- streaming owns
	///                    those; this call instantiates exactly `Package.Entities`).
	/// @param bClearFirst `true` (the default) empties the active container and the GUID table first.
	/// @return The number of entities actually created (0 when there is no active container).
	/// @note Frame boundary only (structural changes).
	virtual std::size_t SpawnWorldPackage(const FLoadedWorldPackage& Package, bool bClearFirst = true) = 0;

	// ── T08: the persistent identity and edit revision of a LOGICAL INSTANCE (APPEND-ONLY) ────
	//
	// Three entries are appended **after** `SpawnWorldPackage`, i.e. after every pre-existing virtual
	// (the Wave A streaming five, `FindGuidByEntity`, the cluster diagnostics, the OFPA writer/reader),
	// so the vtable slot of every already-compiled consumer is byte-identical: `.mscene` save / load,
	// prefab spawn, play mode and streaming keep their old indices.
	//
	// WHY the world owns the revision and not the transport: the project/derived-data boundary ruling
	// places "the persistent alias assignment, the current revision and zero-or-more runtime parts" on
	// the LOGICAL INSTANCE, which the project owns. `MahoAgentBus` is a `TYPE Editor` plugin that a
	// Runtime build does not even compile, so a revision table living only there could not be the project
	// object's state -- and two tables would be two truths. The bus therefore delegates every read /
	// commit here (see `GameWorld/EntityEditContract.h` for the pure OCC rule all three share).

	/// @brief Registers the persistent identity of `Entity` and seeds its edit revision.
	///
	/// This is the ONE call that turns a runtime ECS row into a *project object*: after it returns
	/// `true`, `FindGuidByEntity` / `FindEntityByGuid` resolve the row, `GetEntityEditRevision` answers
	/// `KInitialEntityEditRevision` (1) and an OCC write with that expectation is admitted.
	///
	/// A refused registration is a CONFLICT, never an overwrite: when `Guid` already belongs to a
	/// DIFFERENT live entity, the world answers `false` and leaves both the identity table and the
	/// existing object untouched. (A GUID whose owner has been destroyed may be re-registered -- that is
	/// how a re-import after `Clear()` re-binds the same logical instance to a fresh handle.) An invalid
	/// GUID or a dead `Entity` is refused as well: there is nothing to identify.
	///
	/// @param Entity The runtime part to bind (`FEntity{}` / a destroyed handle is refused).
	/// @param Guid   The 128-bit persistent identity, derived by the caller's own deterministic rule
	///               (`Maho::ProjectImport::DeriveInstanceSlotGuid` for an imported instance part).
	/// @return `true` only when the binding is now live and the revision is 1.
	[[nodiscard]] virtual bool RegisterEntityIdentity(FEntity Entity, const FEntityGuid& Guid) = 0;

	/// @brief The live edit revision of `Entity`'s logical instance.
	///
	/// @param OutRevision Receives the revision; untouched when the answer is `false`.
	/// @return `false` when the handle is dead or owns no persistent identity. **Never** reports 0 as a
	///         success: an entity that was registered answers at least `1`, which is what stops a client
	///         from having to "force" its first write to discover that the object exists.
	[[nodiscard]] virtual bool GetEntityEditRevision(FEntity Entity,
		std::uint64_t& OutRevision) const noexcept = 0;

	/// @brief Advances an identified entity's revision by exactly one and reports the new value.
	///
	/// The caller has already admitted the write (`AdmitEntityEdit`), so this is the COMMIT half: it is
	/// the only place the revision moves, which is what makes the number a client receives the number the
	/// world holds.
	///
	/// @param OutNewRevision Receives the post-write revision (always `>= 2`); untouched on failure.
	/// @return `false` when the handle is dead or owns no persistent identity (nothing was advanced).
	[[nodiscard]] virtual bool CommitEntityEditRevision(FEntity Entity,
		std::uint64_t& OutNewRevision) = 0;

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