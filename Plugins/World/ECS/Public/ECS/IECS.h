/// @file
/// @brief The generic, multi-instance Unity-DOTS-style ECS data-container contract of `ECS.dll`:
///        `FEntity` (generational handle), the `CComponent` concept, the cross-DLL value ABI
///        (`FComponentTypeDesc` / `FEntityChunkView` / `FEntityQueryDesc`), the pure data container
///        `IECSRegistry` and the multi-instance factory `IECSService`.
///
/// Design red lines (M4 Step 4.3):
///   - `ECS.dll` is 100% generic MECHANISM: it knows NO business component, no vector math, no scene
///     mirror, no OS surface, no device API and no renderer type, and it owns NO notion of a
///     "world", of a scheduled extension point, of a system phase or of a frame build. A component
///     is any trivially copyable POD identified process-wide by `Maho::TypeToken<T>()`; a zero-byte
///     empty struct is a valid TAG component.
///   - A registry is a PURE DATA CONTAINER. `IECSService::CreateRegistry` makes as many INDEPENDENT
///     containers as a process needs (editor state, PIE, an asset preview, a test) and each one owns
///     its own components, archetypes, chunks, entity slots, write clock and command-buffer playback;
///     the factory owns their lifetime, `DestroyRegistry` frees every chunk they hold.
///   - Storage is Archetype + 16 KB 64 B-aligned SoA chunks, so a query hands a caller a raw column
///     pointer and the inner loop is one contiguous sweep with zero lookups.
///   - Every pure virtual below is a plain value ABI (no template virtual): the templates in this
///     header are all inline sugar that resolves to one of those calls, so nothing here links a DLL.
///
/// @warning Structural changes (`CreateEntity*` / `DestroyEntity` / `Add*` / `Remove*` / `Clear` /
///          `Playback`) are FRAME-BOUNDARY operations: they may only run while every previously
///          submitted task is quiescent (e.g. right after `FTaskSystem::Wait()`).
#pragma once

#include <Core/Base/TypeToken.h>
#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/Access.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Bytes per chunk: one 16 KB cache-friendly block of columns.
/// @note 外部格式/预算: a chunk's byte CAPACITY (allocator budget), not the size of any structure.
inline constexpr std::size_t KChunkBytes = 16384;

/// @brief Chunk base alignment (one cache line, so every column start is cache-line friendly).
inline constexpr std::size_t KChunkAlignment = 64;

/// @brief Upper bound on components per archetype (bounds the per-chunk `LastWriteFrame` table).
inline constexpr std::size_t KMaxArchetypeComponents = 32;

/// @brief Generational entity handle: `Index` addresses the slot, `Generation` invalidates stale copies.
struct FEntity
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; // 0 == invalid handle

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
};

/// @brief The null entity (all zeroes: `Index` 0, `Generation` 0 == invalid).
inline constexpr FEntity KInvalidEntity{};

/// @brief Anything a registry may store as a component column.
/// @note Zero-byte empty structs ARE components (tag components); they simply own no column bytes.
template <typename T>
concept CComponent = std::is_trivially_copyable_v<T>
	&& !std::is_reference_v<T>
	&& !std::is_const_v<T>
	&& !std::is_volatile_v<T>
	&& !std::is_same_v<T, FEntity>;

/// @brief Cross-DLL component identity + layout (a pure value, memcpy-safe).
struct FComponentTypeDesc
{
	const void*      TypeId    = nullptr; ///< `Maho::TypeToken<T>()` (process-unique, never dangles)
	std::uint32_t    Size      = 0;       ///< 0 for empty tag structs
	std::uint32_t    Alignment = 1;       ///< 1 for empty tag structs
	std::string_view Name;                ///< `Maho::TypeSpelling<T>()` (diagnostics only)
};

/// @brief Builds the descriptor of component `T` (`Size == 0` / `Alignment == 1` for a tag).
template <CComponent T>
[[nodiscard]] constexpr FComponentTypeDesc MakeComponentDesc() noexcept
{
	constexpr bool bIsTag = std::is_empty_v<T>;
	return FComponentTypeDesc{
		TypeToken<T>(),
		bIsTag ? 0u : static_cast<std::uint32_t>(sizeof(T)),
		bIsTag ? 1u : static_cast<std::uint32_t>(alignof(T)),
		TypeSpelling<T>()
	};
}

namespace Detail
{
class FArchetypeStorage;
}

/// @brief Metadata passed to a typed chunk callback. Only the accompanying spans grant column access.
struct FEntityChunkInfo
{
	std::span<const FEntity> Entities;
	std::uint32_t ArchetypeId;

	[[nodiscard]] std::size_t Count() const noexcept { return Entities.size(); }
};

/// @brief Read-only collection result. Borrowed until the next structural change.
/// Writable columns are bound only by the typed query that declares their access.
struct FEntityChunkView
{
private:
	friend class Detail::FArchetypeStorage;
	friend class FEntityQueryBuilder;
	const void* ChunkHandle = nullptr; ///< opaque storage handle (the chunk itself)

public:
	const FEntity* Entities = nullptr; ///< dense entity array of this chunk, `EntityCount` long
	std::uint32_t EntityCount = 0;
	std::uint32_t ArchetypeId = 0;

private:
	/// @brief Resolves the base address of a component column (`nullptr` when the chunk has none).
	/// @note The returned pointer is row-indexed: `Column[Row]` is the component of `Entities[Row]`.
	void* (*GetColumnDataFn)(const void* ChunkHandle, const void* TypeId) noexcept = nullptr;

public:
	[[nodiscard]] std::size_t Count() const noexcept { return EntityCount; }

	[[nodiscard]] std::span<const FEntity> GetEntities() const noexcept
	{
		return std::span<const FEntity>(Entities, EntityCount);
	}

	/// @brief Read-only view of a component column of this chunk (tag components are rejected).
	template <CComponent T>
	[[nodiscard]] TReadSpan<T> ReadColumn() const noexcept
	{
		static_assert(!std::is_empty_v<T>,
			"Tag components have no column data; test them with HasComponent<T>() instead");
		const auto* Ptr = (GetColumnDataFn != nullptr)
			? static_cast<const T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
			: nullptr;
		return TReadSpan<T>(std::span<const T>(Ptr, (Ptr != nullptr) ? EntityCount : 0u));
	}

private:
	/// @brief Bind only after this query declared T as written during collection.
	template <CComponent T>
	[[nodiscard]] TWriteSpan<T> WriteColumn() const noexcept
	{
		static_assert(!std::is_empty_v<T>,
			"Tag components have no column data; test them with HasComponent<T>() instead");
		auto* Ptr = (GetColumnDataFn != nullptr)
			? static_cast<T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
			: nullptr;
		return TWriteSpan<T>(std::span<T>(Ptr, (Ptr != nullptr) ? EntityCount : 0u));
	}
};

/// @brief `WithChanged<T>` filter: a chunk matches only when its `T` column was written after `SinceFrame`.
struct FChangeFilterDesc
{
	const void*   TypeId     = nullptr;
	std::uint64_t SinceFrame = 0;
};

/// @brief A resolved query: every span points at caller-owned storage that outlives the call.
struct FEntityQueryDesc
{
	std::span<const void* const>       WithAll;        ///< the archetype must own every one of them
	std::span<const void* const>       WithNone;       ///< the archetype must own none of them
	std::span<const void* const>       WithAny;        ///< empty == "no constraint", else at least one
	std::span<const FChangeFilterDesc> ChangedFilters; ///< per-chunk `LastWriteFrame > SinceFrame`
	std::span<const void* const>       WriteTypes;     ///< stamped with `GetWriteVersion()` on every hit
};

class IECSRegistry;
struct FChangeLocation;
struct FChangeCursor;
struct FChangeWindow;

// Defined in the two sibling headers included at the bottom of this file; only pointers / references
// to them appear in declarations here, so a forward declaration is enough.
class FEntityQueryBuilder;
class FEntityCommandBuffer;

/// @brief ONE independent archetype data container (a pure data structure, owned by `IECSService`).
///
/// It exposes no scheduling: who drives it, in which order, and how many containers a process keeps
/// (editor state / PIE / asset preview / a test) is entirely the caller's business.
class IECSRegistry
{
public:
	virtual ~IECSRegistry() = default;

	/// @brief Stable container name (diagnostics only; uniqueness is not required).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	// ── Component registry + ledger tokens ─────────────────────────────────────────────────────

	/// @brief Registers a component type. Idempotent for the same `TypeId`; a layout conflict fails.
	virtual bool RegisterComponentRaw(const FComponentTypeDesc& Desc) = 0;

	/// @brief Address-stable 1-byte ledger token of a component: feed it to `FTaskBuilder::Read/Write`.
	/// @note Registering on demand makes the lead-in (a query before any entity exists) safe.
	[[nodiscard]] virtual std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) = 0;

	[[nodiscard]] virtual std::size_t GetRegisteredComponentCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetArchetypeCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetChunkCount() const noexcept = 0;

	// ── Entity + component structural operations (frame boundary only) ─────────────────────────

	/// @brief Creates an entity directly in the target archetype, writing every initial value at once
	///        (zero intermediate migration). An empty `Types` span creates a bare entity.
	/// @param InitialData one entry per `Types`; `nullptr` for tags; may be empty (defaults).
	virtual FEntity CreateEntityRaw(std::span<const FComponentTypeDesc> Types,
		std::span<const void* const> InitialData) = 0;

	/// @brief Destroys a live entity (swap-and-pop out of its chunk) and bumps its slot generation.
	virtual bool DestroyEntity(FEntity Entity) = 0;

	[[nodiscard]] virtual bool IsAlive(FEntity Entity) const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetEntityCount() const noexcept = 0;

	/// @brief Destroys every entity and chunk; registered components and tokens are kept.
	virtual void Clear() = 0;

	/// @brief Adds a component (archetype migration) or overwrites it in place. Tags accept `nullptr`.
	virtual bool AddComponentRaw(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data) = 0;

	/// @brief Removes a component (archetype migration). Returns `false` when it was not present.
	virtual bool RemoveComponentRaw(FEntity Entity, const void* TypeId) = 0;

	[[nodiscard]] virtual bool HasComponentRaw(FEntity Entity, const void* TypeId) const noexcept = 0;

	/// @brief Mutable access requires `bMarkWritten == true`. False returns null. Readers must use
	///        GetComponentConstRaw. The flag is retained for the existing virtual interface.
	[[nodiscard]] virtual void* GetComponentRaw(FEntity Entity, const void* TypeId,
		bool bMarkWritten) noexcept = 0;

	[[nodiscard]] virtual const void* GetComponentConstRaw(FEntity Entity,
		const void* TypeId) const noexcept = 0;

	// ── Query execution + change tracking ──────────────────────────────────────────────────────

	/// @brief Collects every matching chunk; also stamps `Desc.WriteTypes` with `GetWriteVersion()`.
	virtual void QueryChunksRaw(const FEntityQueryDesc& Desc,
		std::vector<FEntityChunkView>& OutChunks) = 0;

	/// @brief The frame number the owner last declared (`BeginFrame`), 0 before the first one.
	[[nodiscard]] virtual std::uint64_t GetCurrentFrame() const noexcept = 0;

	/// @brief The stamp written into `LastWriteFrame` by every mutation this frame (always >= 1).
	[[nodiscard]] virtual std::uint64_t GetWriteVersion() const noexcept = 0;

	/// @brief Declares the logical frame this container is now serving.
	///
	/// A pure data clock: it advances `GetCurrentFrame()` and makes `GetWriteVersion()` reflect that
	/// frame, which is what `WithChanged<T>` compares against. It schedules nothing and knows no phase.
	/// @param FrameNumber the caller's monotonic frame number (`0` is clamped to `1`).
	virtual void BeginFrame(std::uint64_t FrameNumber) = 0;

	// ── Entity command buffer playback ─────────────────────────────────────────────────────────

	/// @brief Deterministically replays every recorded command (slot 0..N-1, in recording order).
	virtual void Playback(FEntityCommandBuffer& Buffer) = 0;

	/// Optional reconstruction log. Capacity zero disables tracking and releases its storage.
	/// A successful reconfiguration starts a new session. Borrow no spans across a writer,
	/// reconfiguration, registry destruction or plugin unload. Discard cursors on unload.
	/// One owner records all writes and query declarations. Jobs only write declared columns.
	[[nodiscard]] virtual bool ConfigureChanges(std::size_t Capacity) = 0;

	/// Call only after all writers finish and any structural commands are applied.
	/// Independent of BeginFrame. Disabled and unchanged logs are successful no-ops.
	[[nodiscard]] virtual bool PublishChanges() noexcept = 0;

	/// Read only in a quiescent phase. Start with {}. Rebuild from live state when requested,
	/// then advance each consumer's own cursor to Upper only after its work succeeds.
	[[nodiscard]] virtual FChangeWindow ReadChanges(FChangeCursor After) const noexcept = 0;

	/// Current occupants of a dirtied chunk. Process all structural records as well,
	/// since a writer's original occupants may have moved or left before publication.
	[[nodiscard]] virtual std::span<const FEntity> ResolveChangedChunk(FChangeCursor Upper,
		FChangeLocation Location) const noexcept = 0;

	/// Locate a live identity without acquiring write access. A location expires
	/// at the next structural operation. On failure OutLocation is invalidated.
	[[nodiscard]] virtual bool LocateEntity(FEntity Entity, FChangeLocation& OutLocation) const noexcept = 0;

	// ── Typed convenience wrappers (all inline: zero cross-DLL link) ───────────────────────────

	/// @brief Registers component `T` (idempotent).
	template <CComponent T>
	bool RegisterComponent()
	{
		return RegisterComponentRaw(MakeComponentDesc<T>());
	}

	/// @brief Also creates the component's ledger token, so a query can declare it before any entity.
	template <CComponent T>
	[[nodiscard]] std::uint8_t* GetComponentLedgerToken()
	{
		return GetOrCreateComponentLedgerTokenRaw(TypeToken<T>());
	}

	/// @brief Creates a bare entity (no components).
	[[nodiscard]] FEntity CreateEntity()
	{
		return CreateEntityRaw(std::span<const FComponentTypeDesc>{}, std::span<const void* const>{});
	}

	/// @brief Creates an entity with every component in ONE archetype write (tags allowed inline).
	template <CComponent... Ts>
	[[nodiscard]] FEntity CreateEntity(const Ts&... Values)
	{
		const std::array<FComponentTypeDesc, sizeof...(Ts)> Descs{ MakeComponentDesc<Ts>()... };
		const std::array<const void*, sizeof...(Ts)> Data{ MakeInitialDataPointer(Values)... };
		return CreateEntityRaw(std::span<const FComponentTypeDesc>(Descs.data(), Descs.size()),
			std::span<const void* const>(Data.data(), Data.size()));
	}

	/// @brief Adds or overwrites component `T`.
	template <CComponent T>
	bool AddComponent(FEntity Entity, const T& Value)
	{
		return AddComponentRaw(Entity, MakeComponentDesc<T>(), static_cast<const void*>(&Value));
	}

	/// @brief Adds a zero-byte tag component `T`.
	template <CComponent T>
	bool AddTag(FEntity Entity)
	{
		static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
		return AddComponentRaw(Entity, MakeComponentDesc<T>(), nullptr);
	}

	template <CComponent T>
	bool RemoveComponent(FEntity Entity)
	{
		return RemoveComponentRaw(Entity, TypeToken<T>());
	}

	template <CComponent T>
	[[nodiscard]] bool HasComponent(FEntity Entity) const noexcept
	{
		return HasComponentRaw(Entity, TypeToken<T>());
	}

	/// @brief Writable component access; marks the column written (so `WithChanged<T>` sees it).
	template <CComponent T>
	[[nodiscard]] T* GetComponent(FEntity Entity) noexcept
	{
		static_assert(!std::is_empty_v<T>, "Tag components have no data; use HasComponent<T>()");
		return static_cast<T*>(GetComponentRaw(Entity, TypeToken<T>(), true));
	}

	/// @brief Read-only component access (never stamps the column).
	template <CComponent T>
	[[nodiscard]] const T* GetComponent(FEntity Entity) const noexcept
	{
		static_assert(!std::is_empty_v<T>, "Tag components have no data; use HasComponent<T>()");
		return static_cast<const T*>(GetComponentConstRaw(Entity, TypeToken<T>()));
	}

	/// @brief Starts a fluent query (`.WithAll/.WithNone/.WithAny/.WithChanged`, then a terminal).
	[[nodiscard]] FEntityQueryBuilder Query();

private:
	friend class FEntityQueryBuilder;

	/// Sorted unique rows in one chunk, resolved by the plan during this stable phase.
	/// Partial writes retain per-entity publication even though WithChanged uses a column stamp.
	[[nodiscard]] virtual bool QuerySelectedChunkRaw(const FEntityQueryDesc& Desc,
		std::span<const FChangeLocation> Rows, FEntityChunkView& OutChunk) noexcept = 0;

public:
	/// Exclusive barrier. Reserve free slots and check the optional journal before
	/// acquiring any mutable columns. Each destruction may also relocate one row.
	/// No other writer may intervene before the bounded batch is published.
	[[nodiscard]] virtual bool PrepareChanges(std::size_t WriteIntents, std::size_t Destructions) = 0;

private:

	template <CComponent T>
	[[nodiscard]] static const void* MakeInitialDataPointer(const T& Value) noexcept
	{
		return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
	}
};

/// @brief The multi-instance factory behind `GetECSService()` (implemented by `ECS.dll`).
///
/// Every container it creates is fully independent: own components, archetypes, chunks, entity
/// slots, write clock and playback. Nothing is shared but the factory pointer itself, which is what
/// lets an editor hold an edit-state container, a PIE container and an asset-preview container in
/// ONE process without any of them observing another.
class IECSService
{
public:
	virtual ~IECSService() = default;

	/// @brief Creates an independent registry container (parallel containers in one process).
	/// @param Name Optional diagnostics name (`"EditorWorld"`, `"PIEWorld"`, `"Preview"`, ...).
	/// @return The new container, owned by this service; `nullptr` only if the service is shutting down.
	[[nodiscard]] virtual IECSRegistry* CreateRegistry(std::string_view Name = {}) = 0;

	/// @brief Destroys a container created by `CreateRegistry` and frees every chunk it owns.
	/// @return `false` for a null or foreign pointer (never destroys a container it does not own).
	virtual bool DestroyRegistry(IECSRegistry* Registry) = 0;

	/// @brief Number of live containers.
	[[nodiscard]] virtual std::size_t GetRegistryCount() const noexcept = 0;

	/// @brief Is `Entity` live in ANY container this service owns?
	///
	/// WHY THIS IS ON THE SERVICE AND NOT ON `IECSRegistry`. A handle is `{Index, Generation}` and a
	/// container allocates `Index` from ITS OWN free list, so `{0, 1}` can name a live entity in two
	/// containers at once. A WORLD-WIDE table keyed by a handle -- the persistent-identity table
	/// `IGameWorld` owns (`RegisterEntityGuid` / `FindGuidByEntity`) -- then cannot ask one container
	/// "is this mine?": a handle whose owner lives in ANOTHER container would be judged dead, and a
	/// LIVE identity would be silently re-bound to a second part. `IECSRegistry` cannot answer across
	/// its siblings; the service that owns them all can.
	///
	/// @note A generation is issued at most once across registries in one loaded ECS module.
	///       On exhaustion creation fails. Handles must not outlive the module or be persisted.
	/// @note `O(containers)`, allocation-free, `noexcept`: callable from a `const noexcept` lookup on a
	///       per-entity code path.
	[[nodiscard]] virtual bool IsEntityAlive(FEntity Entity) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the ECS factory (`nullptr` when `ECS` is not installed).
[[nodiscard]] inline IECSService* GetECSService() noexcept
{
	return GetService<IECSService>();
}

} // namespace Maho

// The fluent query builder and the entity command buffer are defined in their own headers; both need
// the ABI above, and IECSRegistry::Query() (defined at the bottom of EntityQuery.h) needs the complete
// builder, so they are included HERE, after the class definition.
#include <ECS/EntityPublication.h>
#include <ECS/EntityCommandBuffer.h>
#include <ECS/EntityQuery.h>
