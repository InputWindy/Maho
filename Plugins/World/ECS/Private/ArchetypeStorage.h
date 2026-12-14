/// @file
/// @brief `ECS.dll`'s private archetype engine: 16 KB / 64 B-aligned SoA chunks, swap-and-pop entity
///        migration, cached archetype transition edges and a cached query -> archetype matcher.
///
/// @note This header is PRIVATE to `ECS.dll`. Nothing outside the DLL sees an archetype, a chunk or a
///       column offset: the public contract is the value ABI in `ECS/IECS.h`.
#pragma once

#include "ChangeJournal.h"

#include <ECS/IECS.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho
{
namespace Detail
{

/// @brief Sentinel for "this entity currently belongs to no archetype".
inline constexpr std::uint32_t KNoArchetype = 0xFFFFFFFFu;

/// @brief The fixed header at the base of every 16 KB chunk (counts + per-column write stamps).
/// @note `LastWriteFrames[I]` is the `I`-th column's stamp, which is what `WithChanged<T>` filters on.
struct FChunkHeader
{
	std::uint32_t Count     = 0;
	std::uint32_t Capacity  = 0;
	const void*   Owner     = nullptr; // `const FArchetype*`
	std::array<std::uint64_t, KMaxArchetypeComponents> LastWriteFrames{};
};

/// @brief One 16 KB, 64 B-aligned chunk: header, dense entity array, then the SoA component columns.
struct alignas(KChunkAlignment) FChunk
{
	std::byte Storage[KChunkBytes];

	[[nodiscard]] FChunkHeader* Header() noexcept
	{
		return reinterpret_cast<FChunkHeader*>(Storage);
	}

	[[nodiscard]] const FChunkHeader* Header() const noexcept
	{
		return reinterpret_cast<const FChunkHeader*>(Storage);
	}
};

static_assert(sizeof(FChunk) == KChunkBytes, "A chunk is exactly one 16 KB cache-friendly block");
static_assert(alignof(FChunk) == KChunkAlignment, "A chunk is 64 B (one cache line) aligned");

/// @brief One archetype: a sorted unique component signature plus its fixed column layout and chunks.
/// @note Held by `std::unique_ptr`, so its address is stable for the lifetime of the storage (chunk
///       headers keep a raw `Owner` back-pointer into it).
struct FArchetype
{
	explicit FArchetype(std::span<const void* const> Signature)
		: Types(Signature.begin(), Signature.end()) {}

	// Keep the fields used for collection together. Cold layout metadata and
	// migration edges need not be read when traversing matching archetypes.
	std::uint32_t Id = 0;
	std::uint32_t OccupiedCount = 0;

	/// @brief Rows per chunk (validated to fit in `KChunkBytes`), and the entity array's offset.
	std::uint32_t Capacity       = 0;
	std::uint32_t EntitiesOffset = 0;

	std::vector<std::unique_ptr<FChunk>> Chunks;

	/// @brief Owns the immutable signature borrowed by the storage's archetype index.
	const std::vector<const void*> Types;

	/// @brief Per-type column byte size (`0` for a zero-byte tag).
	std::vector<std::uint32_t> Sizes;

	/// @brief Per-type byte offset of the column base inside a chunk (`0` for tags).
	std::vector<std::uint32_t> ColumnOffsets;

	/// One occupancy bit per chunk. Keep the first word inline so small archetypes
	/// need no allocation. Higher words are added only when allocating chunks.
	std::uint64_t FirstOccupied = 0;
	std::vector<std::uint64_t> MoreOccupied;

	[[nodiscard]] std::uint64_t& OccupiedWord(std::uint32_t ChunkIndex) noexcept
	{
		const auto Word = ChunkIndex / 64;
		return Word == 0 ? FirstOccupied : MoreOccupied[Word - 1];
	}

	/// Each non-full chunk appears exactly once. Min-heap order preserves the old first-fit
	/// placement. Capacity covers all chunks, so removing rows never grows this index.
	std::vector<std::uint32_t> NonFullChunks;

	/// @brief Cached archetype-transition edges: `(this, add/remove TypeId) -> target archetype`.
	std::unordered_map<const void*, std::uint32_t> AddEdges;
	std::unordered_map<const void*, std::uint32_t> RemoveEdges;
};

/// @brief Registered component metadata + its address-stable 1-byte memory-access ledger token.
///
/// @note `bLayoutRegistered` distinguishes the two ways a record can come into existence:
///   - `true`  — `RegisterComponent` saw the real size / alignment (the layout is authoritative, so a
///               later registration with a different layout is a genuine conflict and must fail);
///   - `false` — `GetOrCreateLedgerToken` only needed the IDENTITY (a ledger token does not depend on
///               the layout), so the record is a placeholder whose `Size` / `Alignment` / `Name` are
///               still unset. The first `RegisterComponent` of that type FILLS them in.
///
/// Without the flag the placeholder's `Size == 0` looked like "this component is a zero-byte tag", so
/// registering any non-empty component after a lead-in query token reported a bogus size conflict.
struct FComponentRecord
{
	std::uint32_t    Size      = 0;
	std::uint32_t    Alignment = 1;
	bool             bLayoutRegistered = false;
	std::string_view Name;
	std::unique_ptr<std::uint8_t> LedgerToken;
};

/// @brief Where a live entity currently lives (generation-stamped, so a stale handle is inert).
struct FEntityLocation
{
	std::uint32_t Generation  = 1;
	std::uint32_t ArchetypeId = KNoArchetype;
	std::uint32_t ChunkIndex  = 0;
	std::uint32_t RowIndex    = 0;
	bool          bAlive      = false;
};

/// @brief The storage engine behind `IECSRegistry` (owned by the anonymous `ECS.dll` module).
class FArchetypeStorage
{
public:
	FArchetypeStorage();
	~FArchetypeStorage();

	FArchetypeStorage(const FArchetypeStorage&) = delete;
	FArchetypeStorage& operator=(const FArchetypeStorage&) = delete;

	// ── Component registry ────────────────────────────────────────────────────────────────────

	/// @brief Registers a component. Idempotent for a matching layout; a conflicting layout fails.
	bool RegisterComponent(const FComponentTypeDesc& Desc);

	/// @brief Returns the component's address-stable 1-byte ledger token (registering on demand).
	[[nodiscard]] std::uint8_t* GetOrCreateLedgerToken(const void* TypeId);

	[[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept { return Components.size(); }
	[[nodiscard]] std::size_t GetArchetypeCount() const noexcept { return Archetypes.size(); }
	[[nodiscard]] std::size_t GetChunkCount() const noexcept;

	// ── Entities ──────────────────────────────────────────────────────────────────────────────

	[[nodiscard]] FEntity CreateEntity(std::span<const FComponentTypeDesc> Types,
		std::span<const void* const> InitialData);

	bool DestroyEntity(FEntity Entity);
	[[nodiscard]] bool IsAlive(FEntity Entity) const noexcept;
	[[nodiscard]] bool LocateEntity(FEntity Entity, FChangeLocation& OutLocation) const noexcept;
	[[nodiscard]] std::size_t GetEntityCount() const noexcept { return AliveCount; }
	void Clear();

	[[nodiscard]] bool ConfigureChanges(std::size_t Capacity);
	[[nodiscard]] bool PrepareChanges(std::size_t Writes, std::size_t Destructions)
	{
		if (Destructions > AliveCount || (Journal && !Journal->Fits(Writes, Destructions)))
		{
			return false;
		}
		// Single removals must retain amortized vector growth. Locations
		// already bounds the number of indices this registry can return.
		const auto Needed = FreeIndices.size() + Destructions;
		const auto Capacity = FreeIndices.capacity();
		if (Needed > Capacity)
		{
			const auto Growth = (std::min)(Capacity / 2, Locations.size() - Capacity);
			FreeIndices.reserve((std::max)(Needed, Capacity + Growth));
		}
		return true;
	}
	[[nodiscard]] bool PublishChanges() noexcept { return !Journal || Journal->Publish(); }
	[[nodiscard]] FChangeWindow ReadChanges(FChangeCursor After) const noexcept
	{
		return Journal ? Journal->Read(After) : FChangeWindow{};
	}
	[[nodiscard]] std::span<const FEntity> ResolveChangedChunk(FChangeCursor Upper,
		FChangeLocation Location) const noexcept;

	bool AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data);
	bool RemoveComponent(FEntity Entity, const void* TypeId);
	[[nodiscard]] bool HasComponent(FEntity Entity, const void* TypeId) const noexcept;
	[[nodiscard]] void* GetComponent(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept;
	[[nodiscard]] const void* GetComponentConst(FEntity Entity, const void* TypeId) const noexcept;

	// ── Queries ───────────────────────────────────────────────────────────────────────────────

	void QueryChunks(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks);
	[[nodiscard]] bool QuerySelectedChunk(const FEntityQueryDesc& Desc,
		std::span<const FChangeLocation> Rows, FEntityChunkView& OutChunk) noexcept;

	// ── Write version (the `WithChanged<T>` clock) ────────────────────────────────────────────

	void SetWriteVersion(std::uint64_t Version) noexcept { WriteVersion = (Version == 0) ? 1 : Version; }
	[[nodiscard]] std::uint64_t GetWriteVersion() const noexcept { return WriteVersion; }

	/// @brief Static column resolver handed out through `FEntityChunkView::GetColumnDataFn`.
	[[nodiscard]] static void* ResolveColumn(const void* ChunkHandle, const void* TypeId) noexcept;

private:
	/// @brief Cache key of the structural filters (canonical: sorted, de-duplicated).
	struct FQueryKey
	{
		std::vector<const void*> WithAll;
		std::vector<const void*> WithNone;
		std::vector<const void*> WithAny;

		[[nodiscard]] bool operator==(const FQueryKey&) const noexcept = default;
	};

	struct FQueryKeyHash
	{
		[[nodiscard]] std::size_t operator()(const FQueryKey& Key) const noexcept;
	};

	/// @brief Hasher of a canonical component signature (an archetype's sorted type list).
	struct FSignatureHash
	{
		[[nodiscard]] std::size_t operator()(std::span<const void* const> Signature) const noexcept;
	};

	struct FSignatureEqual
	{
		[[nodiscard]] bool operator()(std::span<const void* const> A, std::span<const void* const> B) const noexcept;
	};

	struct FQueryCacheEntry
	{
		std::vector<std::uint32_t> ArchetypeIds;
		std::size_t                CheckedArchetypes = 0;
	};

	// ── Layout ───────────────────────────────────────────────────────────────────────────────

	/// @brief Set maximum capacity and offsets once for a new archetype. Zero capacity rejects the layout.
	void ComputeLayout(FArchetype& Archetype) const;

	// ── Archetypes / chunks ──────────────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t FindOrCreateArchetype(std::span<const void* const> SortedTypes);
	[[nodiscard]] std::uint32_t FindOrAllocateChunk(FArchetype& Archetype);
	static void CommitRow(FArchetype& Archetype, FChunkHeader& Header) noexcept;

	[[nodiscard]] static FEntity* ChunkEntities(const FArchetype& Archetype, FChunk& Chunk) noexcept;

	[[nodiscard]] static std::size_t FindTypeIndex(const FArchetype& Archetype,
		const void* TypeId) noexcept;

	// ── Entity bookkeeping ──────────────────────────────────────────────────────────────────

	[[nodiscard]] FEntity AllocateSlot(std::uint32_t Generation);

	/// @brief Swap-and-pop `Row` out of `Chunk`, keeping the moved entity's location table in sync.
	void RemoveRow(FArchetype& Archetype, std::uint32_t ChunkIndex, std::uint32_t Row);

	/// @brief Moves an entity from its current archetype into `TargetArchetypeId`, copying the shared
	///        columns and writing `NewTypeId`'s payload (`NewTypeId` may be null for a pure removal).
	bool MigrateEntity(FEntity Entity, std::uint32_t TargetArchetypeId, const void* NewTypeId,
		const void* NewData, const void* RemovedTypeId = nullptr);

	[[nodiscard]] bool IsAliveIndex(std::uint32_t Index, std::uint32_t Generation) const noexcept;

	// ── Query helpers ───────────────────────────────────────────────────────────────────────

	[[nodiscard]] const std::vector<std::uint32_t>& GetCachedMatches(const FEntityQueryDesc& Desc);
	void CollectMultiple(const FEntityQueryDesc& Desc, FArchetype& Archetype,
		std::vector<FEntityChunkView>& OutChunks);
	[[nodiscard]] static std::size_t FindQueryColumn(const FArchetype& Archetype, const void* TypeId) noexcept;
	template <bool bBound>
	[[nodiscard]] bool CollectChunk(const FEntityQueryDesc& Desc, FArchetype& Archetype,
		std::uint32_t ChunkIndex, std::span<const FChangeLocation> Rows,
		FEntityChunkView& OutChunk, const std::uint8_t* Columns) noexcept;
	[[nodiscard]] static bool ArchetypeMatches(const FArchetype& Archetype,
		std::span<const void* const> WithAll, std::span<const void* const> WithNone,
		std::span<const void* const> WithAny) noexcept;
	static void Canonicalize(std::span<const void* const> Types, std::vector<const void*>& Result);

	// ── State ───────────────────────────────────────────────────────────────────────────────

	std::unordered_map<const void*, FComponentRecord> Components;
	std::vector<std::unique_ptr<FArchetype>>          Archetypes;
	// Destroyed before Archetypes. Clear() discards chunks but retains both signatures and index.
	std::unordered_map<std::span<const void* const>, std::uint32_t, FSignatureHash, FSignatureEqual> ArchetypeIndex;
	std::unordered_map<FQueryKey, FQueryCacheEntry, FQueryKeyHash>             QueryCache;
	FQueryKey LookupKey; // scratch for the registry's single collection owner
	std::vector<std::uint8_t> OverflowColumns; // long raw queries may repeat declarations

	std::unique_ptr<FChangeJournal> Journal;
	std::vector<FEntityLocation> Locations;
	std::vector<std::uint32_t>   FreeIndices;
	std::size_t                  AliveCount   = 0;
	std::uint64_t                WriteVersion = 1;
};

} // namespace Detail
} // namespace Maho
