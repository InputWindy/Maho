/// @file
/// @brief Implementation of the generic archetype engine: exact 16 KB chunk layout, swap-and-pop
///        migration, cached archetype transition edges and cached query matching.
///
/// Every byte offset is validated against `KChunkBytes` by `ComputeLayout`, and the capacity is found
/// by shrinking a conservative row budget until the exact layout fits, so a chunk can never
/// overrun its 16 KB block (no `memcpy` in this file writes past `Storage + KChunkBytes`).

#include "ArchetypeStorage.h"
#include "EntityGeneration.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <utility>

namespace Maho
{
namespace Detail
{
namespace
{

/// @brief One generation domain across all registries for the life of this loaded ECS module.
///
/// WHY A PROCESS-WIDE STAMP AND NOT A PER-SLOT COUNTER (this is a correctness requirement, not a taste).
/// A handle is `{Index, Generation}` and each container allocates `Index` from its OWN free list, so two
/// containers both hand out `{0, 1}` for their first entity. Everything handle-keyed in the engine then
/// has an ambiguous key:
///
///   - `GameWorld`'s persistent-identity table (`CEntityGuidRegistry`) is WORLD-WIDE by contract ("one
///     live identity, one live part"), so it must refuse `Guid` for a second live part -- but with two
///     containers producing identical bits it cannot even tell that the second part IS a second part;
///   - the streaming bridge's despawn bookkeeping and every "is this the row I spawned" receipt have the
///     same shape.
///
/// A monotonic stamp makes a handle name at most one entity for its whole lifetime. It is still a
/// STALENESS stamp (a released handle never comes back, so a recycled slot can never answer for a dead
/// object); what changes is only that two LIVE rows can no longer share a handle.
///
/// The counter is relaxed-atomic because two containers may be created from different threads; the
/// ORDER of stamps carries no meaning, only their uniqueness.
constinit FEntityGenerationSource EntityGenerations;

[[nodiscard]] constexpr std::size_t AlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
	return (Alignment <= 1u) ? Value : ((Value + Alignment - 1u) / Alignment) * Alignment;
}

/// @brief Column starts are at least 16 B aligned. Adjacent columns can share a cache line.
constexpr std::size_t KColumnGranularity = 16;

} // namespace

// ── Hashing ──────────────────────────────────────────────────────────────────────────────────

namespace
{

[[nodiscard]] std::size_t HashCombine(std::size_t Seed, std::size_t Value) noexcept
{
	return Seed ^ (Value + 0x9E3779B97F4A7C15ull + (Seed << 6) + (Seed >> 2));
}

[[nodiscard]] std::size_t HashTypes(std::span<const void* const> Types, std::size_t Seed) noexcept
{
	for (const void* TypeId : Types)
	{
		Seed = HashCombine(Seed, reinterpret_cast<std::size_t>(TypeId));
	}
	return Seed;
}

} // namespace

std::size_t FArchetypeStorage::FSignatureHash::operator()(
	std::span<const void* const> Signature) const noexcept
{
	return HashTypes(Signature, 0xCBF29CE484222325ull);
}

bool FArchetypeStorage::FSignatureEqual::operator()(
	std::span<const void* const> A, std::span<const void* const> B) const noexcept
{
	return std::ranges::equal(A, B);
}

std::size_t FArchetypeStorage::FQueryKeyHash::operator()(const FQueryKey& Key) const noexcept
{
	std::size_t Seed = HashTypes(Key.WithAll, 0xCBF29CE484222325ull);
	Seed = HashTypes(Key.WithNone, HashCombine(Seed, 0xA5A5A5A5u));
	Seed = HashTypes(Key.WithAny, HashCombine(Seed, 0x5A5A5A5Au));
	return Seed;
}

// ── Lifetime ─────────────────────────────────────────────────────────────────────────────────

FArchetypeStorage::FArchetypeStorage() = default;

FArchetypeStorage::~FArchetypeStorage() = default;

bool FArchetypeStorage::ConfigureChanges(std::size_t Capacity)
{
	if (Capacity == 0)
	{
		Journal.reset();
		return true;
	}
	if (Capacity > std::vector<FEntityChange>().max_size())
	{
		return false;
	}
	const auto Session = FChangeJournal::NewSession();
	if (Session == 0)
	{
		return false;
	}
	try
	{
		Journal = std::make_unique<FChangeJournal>(Capacity, Session);
	}
	catch (const std::bad_alloc&)
	{
		return false;
	}
	return true;
}

std::span<const FEntity> FArchetypeStorage::ResolveChangedChunk(FChangeCursor Upper,
	FChangeLocation Location) const noexcept
{
	if (!Journal || !Journal->IsCurrent(Upper) || Location.ArchetypeId >= Archetypes.size())
	{
		return {};
	}
	const FArchetype& Archetype = *Archetypes[Location.ArchetypeId];
	if (Location.ChunkIndex >= Archetype.Chunks.size())
	{
		return {};
	}
	FChunk& Chunk = *Archetype.Chunks[Location.ChunkIndex];
	return { ChunkEntities(Archetype, Chunk), Chunk.Header()->Count };
}

std::size_t FArchetypeStorage::GetChunkCount() const noexcept
{
	std::size_t Total = 0;
	for (const std::unique_ptr<FArchetype>& Archetype : Archetypes)
	{
		Total += Archetype->Chunks.size();
	}
	return Total;
}

// ── Component registry ───────────────────────────────────────────────────────────────────────

bool FArchetypeStorage::RegisterComponent(const FComponentTypeDesc& Desc)
{
	if (Desc.TypeId == nullptr)
	{
		ReportError("ECS: RegisterComponent with a null TypeId");
		return false;
	}

	const std::uint32_t Alignment = (Desc.Size == 0) ? 1u : ((Desc.Alignment == 0) ? 1u : Desc.Alignment);
	if (Alignment > KChunkAlignment || (Alignment & (Alignment - 1u)) != 0)
	{
		ReportError("ECS: component alignment must be a power of two no larger than 64 bytes");
		return false;
	}

	const auto Existing = Components.find(Desc.TypeId);
	if (Existing != Components.end())
	{
		FComponentRecord& Record = Existing->second;

		// The record may be an on-demand token PLACEHOLDER (`GetOrCreateLedgerToken` only needed the
		// identity): its layout was never stated, so this registration is the authoritative one and the
		// real size / alignment / name are filled in instead of being reported as a conflict.
		if (!Record.bLayoutRegistered)
		{
			Record.Size              = Desc.Size;
			Record.Alignment         = Alignment;
			Record.Name              = Desc.Name;
			Record.bLayoutRegistered = true;
			return true;
		}

		if (Record.Size != Desc.Size || Record.Alignment != Alignment)
		{
			ReportError("ECS: component re-registered with a conflicting size/alignment");
			return false;
		}
		return true;
	}

	FComponentRecord Record;
	Record.Size              = Desc.Size;
	Record.Alignment         = Alignment;
	Record.Name              = Desc.Name;
	Record.bLayoutRegistered = true;
	Record.LedgerToken       = std::make_unique<std::uint8_t>(std::uint8_t{ 0 });
	Components.emplace(Desc.TypeId, std::move(Record));
	return true;
}

std::uint8_t* FArchetypeStorage::GetOrCreateLedgerToken(const void* TypeId)
{
	if (TypeId == nullptr)
	{
		return nullptr;
	}

	const auto Existing = Components.find(TypeId);
	if (Existing != Components.end())
	{
		return Existing->second.LedgerToken.get();
	}

	// On-demand registration only needs the identity: a token does not depend on the layout, so this is
	// an explicit PLACEHOLDER record (`bLayoutRegistered == false`) whose Size / Alignment / Name are
	// filled in by the first real `RegisterComponent` of this type.
	FComponentRecord Record;
	Record.bLayoutRegistered = false;
	Record.LedgerToken       = std::make_unique<std::uint8_t>(std::uint8_t{ 0 });
	const auto Inserted = Components.emplace(TypeId, std::move(Record));
	return Inserted.first->second.LedgerToken.get();
}

// ── Chunk layout ────────────────────────────────────────────────────────────────────────────

bool FArchetypeStorage::ComputeLayout(std::uint32_t Capacity, const std::vector<std::uint32_t>& Sizes,
	const std::vector<std::uint32_t>& Alignments, std::vector<std::uint32_t>& OutColumnOffsets,
	std::uint32_t& OutEntitiesOffset, std::size_t& OutTotalBytes)
{
	OutColumnOffsets.assign(Sizes.size(), 0u);

	std::size_t Offset = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
	OutEntitiesOffset  = static_cast<std::uint32_t>(Offset);
	Offset += static_cast<std::size_t>(Capacity) * sizeof(FEntity);

	for (std::size_t Index = 0; Index < Sizes.size(); ++Index)
	{
		if (Sizes[Index] == 0)
		{
			OutColumnOffsets[Index] = 0;
			continue;
		}

		const std::size_t Alignment =
			(std::max)(KColumnGranularity, static_cast<std::size_t>(Alignments[Index]));
		Offset = AlignUp(Offset, Alignment);
		if (Offset > KChunkBytes)
		{
			OutTotalBytes = Offset;
			return false;
		}
		OutColumnOffsets[Index] = static_cast<std::uint32_t>(Offset);
		Offset += static_cast<std::size_t>(Capacity) * Sizes[Index];
		if (Offset > KChunkBytes)
		{
			OutTotalBytes = Offset;
			return false;
		}
	}

	OutTotalBytes = Offset;
	return Offset <= KChunkBytes;
}

std::uint32_t FArchetypeStorage::ComputeCapacity(const std::vector<std::uint32_t>& Sizes,
	const std::vector<std::uint32_t>& Alignments)
{
	// Preserve the established chunk boundaries. Charging alignment per row is
	// conservative for narrow columns, which only need padding at each column start.
	std::size_t PerRow = sizeof(FEntity);
	for (const std::uint32_t Size : Sizes)
	{
		if (Size != 0)
		{
			PerRow += AlignUp(Size, KColumnGranularity);
		}
	}
	if (PerRow == 0)
	{
		PerRow = 1;
	}

	const std::size_t Available = KChunkBytes - sizeof(FChunkHeader);
	std::uint32_t Capacity = static_cast<std::uint32_t>(Available / PerRow);
	if (Capacity < 1)
	{
		Capacity = 1;
	}

	// Check the actual column offsets, including alignments larger than the granularity.
	std::vector<std::uint32_t> Offsets;
	std::uint32_t EntitiesOffset = 0;
	std::size_t   TotalBytes     = 0;
	while (Capacity > 0
		&& !ComputeLayout(Capacity, Sizes, Alignments, Offsets, EntitiesOffset, TotalBytes))
	{
		--Capacity;
	}
	return Capacity;
}

// ── Archetypes / chunks ─────────────────────────────────────────────────────────────────────

std::uint32_t FArchetypeStorage::FindOrCreateArchetype(std::span<const void* const> SortedTypes)
{
	const auto Existing = ArchetypeIndex.find(SortedTypes);
	if (Existing != ArchetypeIndex.end())
	{
		return Existing->second;
	}

	auto Archetype = std::make_unique<FArchetype>(SortedTypes);
	Archetype->Id    = static_cast<std::uint32_t>(Archetypes.size());
	Archetype->Sizes.reserve(SortedTypes.size());
	Archetype->Alignments.reserve(SortedTypes.size());

	for (const void* TypeId : SortedTypes)
	{
		const auto Component = Components.find(TypeId);
		if (Component == Components.end())
		{
			// Unreachable through the public API (every caller registers first); keep it total anyway.
			Archetype->Sizes.push_back(0);
			Archetype->Alignments.push_back(1);
			continue;
		}
		Archetype->Sizes.push_back(Component->second.Size);
		Archetype->Alignments.push_back(Component->second.Alignment);
	}

	Archetype->Capacity = ComputeCapacity(Archetype->Sizes, Archetype->Alignments);
	std::vector<std::uint32_t> Offsets;
	std::uint32_t              EntitiesOffset = 0;
	std::size_t                TotalBytes     = 0;
	(void)ComputeLayout(Archetype->Capacity, Archetype->Sizes, Archetype->Alignments, Offsets,
		EntitiesOffset, TotalBytes);
	Archetype->ColumnOffsets  = std::move(Offsets);
	Archetype->EntitiesOffset = EntitiesOffset;

	const std::uint32_t Id = Archetype->Id;
	Archetypes.push_back(std::move(Archetype));
	// Never store SortedTypes: a caller may have supplied a stack or migration scratch view.
	ArchetypeIndex.emplace(Archetypes.back()->Types, Id);
	return Id;
}

std::uint32_t FArchetypeStorage::FindOrAllocateChunk(FArchetype& Archetype)
{
	auto& Available = Archetype.NonFullChunks;
	if (!Available.empty())
	{
		return Available.front();
	}

	// Grow only when allocating chunks, even if all existing chunks become available later.
	const auto Index = static_cast<std::uint32_t>(Archetype.Chunks.size());
	if (Index == Available.capacity())
	{
		Available.reserve(Index == 0 ? 1 : Available.capacity() * 2);
	}

	auto Chunk = std::make_unique<FChunk>();
	std::memset(Chunk->Storage, 0, KChunkBytes);
	FChunkHeader& Header = *Chunk->Header();
	Header.Count    = 0;
	Header.Capacity = Archetype.Capacity;
	Header.Owner    = &Archetype;

	// Reserve the bit before publishing the chunk. A failed push leaves at most
	// one trailing zero word that can be reused when allocation is retried.
	if (Index / 64 > Archetype.MoreOccupied.size())
	{
		Archetype.MoreOccupied.push_back(0);
	}
	Archetype.Chunks.push_back(std::move(Chunk));
	Available.push_back(Index); // Sole member, already a heap.
	return Index;
}

void FArchetypeStorage::CommitRow(FArchetype& Archetype, FChunkHeader& Header) noexcept
{
	// Both creation and migration append to the minimum available chunk.
	if (Header.Count == 0)
	{
		const auto Index = Archetype.NonFullChunks.front();
		Archetype.OccupiedWord(Index) |= std::uint64_t{ 1 } << (Index % 64);
		++Archetype.OccupiedCount;
	}
	if (++Header.Count == Header.Capacity)
	{
		auto& Available = Archetype.NonFullChunks;
		std::pop_heap(Available.begin(), Available.end(), std::greater<>{});
		Available.pop_back();
	}
}

FEntity* FArchetypeStorage::ChunkEntities(const FArchetype& Archetype, FChunk& Chunk) noexcept
{
	return reinterpret_cast<FEntity*>(Chunk.Storage + Archetype.EntitiesOffset);
}

std::size_t FArchetypeStorage::FindTypeIndex(const FArchetype& Archetype, const void* TypeId) noexcept
{
	const auto It = std::lower_bound(Archetype.Types.begin(), Archetype.Types.end(), TypeId);
	if (It == Archetype.Types.end() || *It != TypeId)
	{
		return Archetype.Types.size();
	}
	return static_cast<std::size_t>(std::distance(Archetype.Types.begin(), It));
}

// ── Entity bookkeeping ──────────────────────────────────────────────────────────────────────

bool FArchetypeStorage::IsAliveIndex(std::uint32_t Index, std::uint32_t Generation) const noexcept
{
	if (Generation == 0 || Index >= Locations.size())
	{
		return false;
	}
	const FEntityLocation& Location = Locations[Index];
	return Location.bAlive && Location.Generation == Generation;
}

FEntity FArchetypeStorage::AllocateSlot(std::uint32_t Generation)
{
	std::uint32_t Index = 0;
	if (!FreeIndices.empty())
	{
		Index = FreeIndices.back();
		FreeIndices.pop_back();
	}
	else
	{
		Index = static_cast<std::uint32_t>(Locations.size());
		Locations.push_back(FEntityLocation{});
	}

	FEntityLocation& Location = Locations[Index];
	Location.bAlive = true;
	Location.Generation = Generation;
	return FEntity{ Index, Location.Generation };
}

void FArchetypeStorage::RemoveRow(FArchetype& Archetype, std::uint32_t ChunkIndex, std::uint32_t Row)
{
	FChunk& Chunk = *Archetype.Chunks[ChunkIndex];
	FChunkHeader& Header = *Chunk.Header();
	if (Header.Count == 0 || Row >= Header.Count)
	{
		return;
	}

	const std::uint32_t Last = Header.Count - 1u;
	if (Row != Last)
	{
		FEntity* Entities = ChunkEntities(Archetype, Chunk);
		Entities[Row] = Entities[Last];

		for (std::size_t Column = 0; Column < Archetype.Types.size(); ++Column)
		{
			const std::uint32_t Size = Archetype.Sizes[Column];
			if (Size == 0)
			{
				continue;
			}
			std::byte* Base = Chunk.Storage + Archetype.ColumnOffsets[Column];
			std::memcpy(Base + static_cast<std::size_t>(Row) * Size,
				Base + static_cast<std::size_t>(Last) * Size, Size);
		}

		// The entity we just moved into `Row` must learn its new row, or its handle dangles.
		const FEntity Moved = Entities[Row];
		if (Moved.Index < Locations.size() && Locations[Moved.Index].bAlive
			&& Locations[Moved.Index].Generation == Moved.Generation)
		{
			Locations[Moved.Index].RowIndex = Row;
		}
	}

	if (Header.Count == Header.Capacity)
	{
		auto& Available = Archetype.NonFullChunks;
		Available.push_back(ChunkIndex);
		std::push_heap(Available.begin(), Available.end(), std::greater<>{});
	}
	Header.Count = Last;
	if (Last == 0)
	{
		Archetype.OccupiedWord(ChunkIndex) &= ~(std::uint64_t{ 1 } << (ChunkIndex % 64));
		--Archetype.OccupiedCount;
	}
}

// ── Creation / destruction ──────────────────────────────────────────────────────────────────

FEntity FArchetypeStorage::CreateEntity(std::span<const FComponentTypeDesc> Types,
	std::span<const void* const> InitialData)
{
	std::array<const void*, KMaxArchetypeComponents> Sorted;
	auto End = Sorted.begin();
	bool bOverflow = false;

	for (const FComponentTypeDesc& Desc : Types)
	{
		if (!RegisterComponent(Desc))
		{
			return KInvalidEntity;
		}
		// The limit is on distinct types, not on raw descriptors. Only overlength
		// inputs need early duplicate elimination. Payload writes retain input order.
		if (Types.size() > Sorted.size())
		{
			if (bOverflow || std::find(Sorted.begin(), End, Desc.TypeId) != End)
			{
				continue;
			}
			if (End == Sorted.end())
			{
				bOverflow = true;
				continue;
			}
		}
		*End++ = Desc.TypeId;
	}

	if (bOverflow)
	{
		ReportError("ECS: CreateEntity exceeds KMaxArchetypeComponents components");
		return KInvalidEntity;
	}

	std::sort(Sorted.begin(), End);
	End = std::unique(Sorted.begin(), End);
	const std::uint32_t ArchetypeId = FindOrCreateArchetype({ Sorted.begin(), End });
	FArchetype&         Archetype  = *Archetypes[ArchetypeId];
	if (Archetype.Capacity == 0)
	{
		ReportError("ECS: the component set is too large to hold even one row in a 16 KB chunk");
		return KInvalidEntity;
	}

	// Reserve only after validating the signature. Refusal cannot consume a slot, allocate a
	// chunk, stamp a column or leave a partially published row, even when another registry races.
	const std::uint32_t Generation = EntityGenerations.TryAcquire();
	if (Generation == 0)
	{
		ReportError("ECS: entity generation domain exhausted");
		return KInvalidEntity;
	}

	const std::uint32_t ChunkIndex = FindOrAllocateChunk(Archetype);
	FChunk&             Chunk      = *Archetype.Chunks[ChunkIndex];
	FChunkHeader&       Header     = *Chunk.Header();
	if (Header.Count >= Header.Capacity)
	{
		ReportError("ECS: chunk allocation produced a full chunk");
		return KInvalidEntity;
	}

	const std::uint32_t Row    = Header.Count;
	const FEntity       Entity = AllocateSlot(Generation);

	ChunkEntities(Archetype, Chunk)[Row] = Entity;

	for (std::size_t Index = 0; Index < Types.size(); ++Index)
	{
		const std::size_t Column = FindTypeIndex(Archetype, Types[Index].TypeId);
		if (Column >= Archetype.Types.size())
		{
			continue;
		}

		const std::uint32_t Size = Archetype.Sizes[Column];
		if (Size != 0)
		{
			std::byte* Destination =
				Chunk.Storage + Archetype.ColumnOffsets[Column] + static_cast<std::size_t>(Row) * Size;
			const void* Source =
				(Index < InitialData.size()) ? InitialData[Index] : nullptr;
			if (Source != nullptr)
			{
				std::memcpy(Destination, Source, Size);
			}
			else
			{
				std::memset(Destination, 0, Size);
			}
		}
		Header.LastWriteFrames[Column] = WriteVersion;
	}

	CommitRow(Archetype, Header);

	FEntityLocation& Location = Locations[Entity.Index];
	Location.ArchetypeId = ArchetypeId;
	Location.ChunkIndex  = ChunkIndex;
	Location.RowIndex    = Row;
	++AliveCount;
	if (Journal)
	{
		Journal->Append(EEntityChangeType::Created, Entity, nullptr, {}, { ArchetypeId, ChunkIndex, Row });
	}

	return Entity;
}

bool FArchetypeStorage::DestroyEntity(FEntity Entity)
{
	if (!IsAlive(Entity))
	{
		return false;
	}

	FEntityLocation& Location  = Locations[Entity.Index];
	FArchetype&      Archetype = *Archetypes[Location.ArchetypeId];
	// Grow the free list before mutating the chunk. RemoveRow uses pre-reserved
	// space for the non-full index. The old location is valid until we clear it.
	FreeIndices.push_back(Entity.Index);
	RemoveRow(Archetype, Location.ChunkIndex, Location.RowIndex);
	if (Journal)
	{
		const FChangeLocation Before{ Location.ArchetypeId, Location.ChunkIndex, Location.RowIndex };
		FChunk& Chunk = *Archetype.Chunks[Location.ChunkIndex];
		const auto Last = Chunk.Header()->Count;
		const auto Moved = Location.RowIndex < Last ? ChunkEntities(Archetype, Chunk)[Location.RowIndex] : FEntity{};
		Journal->Leave(EEntityChangeType::Destroyed, Entity, nullptr, Before, {}, Moved, Last);
	}
	Location.bAlive     = false;
	Location.ArchetypeId = KNoArchetype;
	Location.ChunkIndex  = 0;
	Location.RowIndex    = 0;
	Location.Generation = 0; // Reuse always takes a fresh generation from the shared domain.
	if (AliveCount > 0)
	{
		--AliveCount;
	}
	return true;
}

bool FArchetypeStorage::IsAlive(FEntity Entity) const noexcept
{
	return IsAliveIndex(Entity.Index, Entity.Generation);
}

bool FArchetypeStorage::LocateEntity(FEntity Entity, FChangeLocation& OutLocation) const noexcept
{
	if (!IsAlive(Entity))
	{
		OutLocation = {};
		return false;
	}
	const auto& Location = Locations[Entity.Index];
	OutLocation = { Location.ArchetypeId, Location.ChunkIndex, Location.RowIndex };
	return true;
}

void FArchetypeStorage::Clear()
{
	for (std::unique_ptr<FArchetype>& Archetype : Archetypes)
	{
		Archetype->Chunks.clear();
		Archetype->NonFullChunks.clear();
		Archetype->OccupiedCount = 0;
		Archetype->FirstOccupied = 0;
		Archetype->MoreOccupied.clear();
	}

	for (FEntityLocation& Location : Locations)
	{
		Location.bAlive = false;
		Location.Generation = 0;
		Location.ArchetypeId = KNoArchetype;
		Location.ChunkIndex  = 0;
		Location.RowIndex    = 0;
	}

	FreeIndices.clear();
	FreeIndices.reserve(Locations.size());
	for (std::uint32_t Index = 0; Index < Locations.size(); ++Index)
	{
		FreeIndices.push_back(Index);
	}
	AliveCount = 0;
	if (Journal)
	{
		Journal->Invalidate();
	}
}

// ── Component access ───────────────────────────────────────────────────────────────────────

bool FArchetypeStorage::AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data)
{
	if (!IsAlive(Entity))
	{
		return false;
	}
	if (!RegisterComponent(Desc))
	{
		return false;
	}

	FEntityLocation& Location  = Locations[Entity.Index];
	FArchetype&      Archetype = *Archetypes[Location.ArchetypeId];

	const std::size_t Column = FindTypeIndex(Archetype, Desc.TypeId);
	if (Column < Archetype.Types.size())
	{
		// Already owned: overwrite in place (zero migration) and stamp the column as written.
		const std::uint32_t Size = Archetype.Sizes[Column];
		FChunk&             Chunk = *Archetype.Chunks[Location.ChunkIndex];
		if (Size != 0)
		{
			std::byte* Destination = Chunk.Storage + Archetype.ColumnOffsets[Column]
				+ static_cast<std::size_t>(Location.RowIndex) * Size;
			if (Data != nullptr)
			{
				std::memcpy(Destination, Data, Size);
			}
			else
			{
				std::memset(Destination, 0, Size);
			}
		}
		Chunk.Header()->LastWriteFrames[Column] = WriteVersion;
		if (Journal)
		{
			Journal->Append(EEntityChangeType::WriteIntent, Entity, Desc.TypeId, {},
				{ Location.ArchetypeId, Location.ChunkIndex, Location.RowIndex });
		}
		return true;
	}

	std::uint32_t TargetArchetypeId = 0;
	const auto    Edge = Archetype.AddEdges.find(Desc.TypeId);
	if (Edge != Archetype.AddEdges.end())
	{
		TargetArchetypeId = Edge->second;
	}
	else
	{
		std::vector<const void*> TargetTypes = Archetype.Types;
		TargetTypes.push_back(Desc.TypeId);
		std::sort(TargetTypes.begin(), TargetTypes.end());
		if (TargetTypes.size() > KMaxArchetypeComponents)
		{
			ReportError("ECS: AddComponent exceeds KMaxArchetypeComponents components");
			return false;
		}
		TargetArchetypeId = FindOrCreateArchetype(TargetTypes);
		Archetype.AddEdges.emplace(Desc.TypeId, TargetArchetypeId);
	}

	return MigrateEntity(Entity, TargetArchetypeId, Desc.TypeId, Data);
}

bool FArchetypeStorage::RemoveComponent(FEntity Entity, const void* TypeId)
{
	if (!IsAlive(Entity) || TypeId == nullptr)
	{
		return false;
	}

	FEntityLocation& Location  = Locations[Entity.Index];
	FArchetype&      Archetype = *Archetypes[Location.ArchetypeId];

	const std::size_t Column = FindTypeIndex(Archetype, TypeId);
	if (Column >= Archetype.Types.size())
	{
		return false;
	}

	std::uint32_t TargetArchetypeId = 0;
	const auto    Edge = Archetype.RemoveEdges.find(TypeId);
	if (Edge != Archetype.RemoveEdges.end())
	{
		TargetArchetypeId = Edge->second;
	}
	else
	{
		std::vector<const void*> TargetTypes = Archetype.Types;
		TargetTypes.erase(std::remove(TargetTypes.begin(), TargetTypes.end(), TypeId),
			TargetTypes.end());
		TargetArchetypeId = FindOrCreateArchetype(TargetTypes);
		Archetype.RemoveEdges.emplace(TypeId, TargetArchetypeId);
	}

	return MigrateEntity(Entity, TargetArchetypeId, nullptr, nullptr, TypeId);
}

bool FArchetypeStorage::MigrateEntity(FEntity Entity, std::uint32_t TargetArchetypeId,
	const void* NewTypeId, const void* NewData, const void* RemovedTypeId)
{
	FEntityLocation& Location = Locations[Entity.Index];
	if (Location.ArchetypeId == KNoArchetype || TargetArchetypeId == Location.ArchetypeId)
	{
		return false;
	}

	FArchetype& Source = *Archetypes[Location.ArchetypeId];
	FArchetype& Target = *Archetypes[TargetArchetypeId];
	if (Target.Capacity == 0)
	{
		ReportError("ECS: the target archetype cannot hold even one row in a 16 KB chunk");
		return false;
	}

	const std::uint32_t TargetChunkIndex = FindOrAllocateChunk(Target);
	FChunk&             TargetChunk      = *Target.Chunks[TargetChunkIndex];
	FChunkHeader&       TargetHeader     = *TargetChunk.Header();
	if (TargetHeader.Count >= TargetHeader.Capacity)
	{
		ReportError("ECS: migration target chunk is full");
		return false;
	}

	FChunk&       SourceChunk = *Source.Chunks[Location.ChunkIndex];
	const std::uint32_t TargetRow = TargetHeader.Count;
	const std::uint32_t SourceRow = Location.RowIndex;

	// 1) Copy every column the two archetypes SHARE (raw SoA row memcpy, no per-component switch).
	for (std::size_t TargetColumn = 0; TargetColumn < Target.Types.size(); ++TargetColumn)
	{
		const std::uint32_t Size = Target.Sizes[TargetColumn];
		if (Size == 0)
		{
			continue;
		}
		const std::size_t SourceColumn = FindTypeIndex(Source, Target.Types[TargetColumn]);
		if (SourceColumn >= Source.Types.size())
		{
			continue;
		}
		std::memcpy(TargetChunk.Storage + Target.ColumnOffsets[TargetColumn]
				+ static_cast<std::size_t>(TargetRow) * Size,
			SourceChunk.Storage + Source.ColumnOffsets[SourceColumn]
				+ static_cast<std::size_t>(SourceRow) * Source.Sizes[SourceColumn],
			Size);
	}

	// 2) Write the newly added component's payload (a pure removal passes `NewTypeId == nullptr`).
	if (NewTypeId != nullptr)
	{
		const std::size_t TargetColumn = FindTypeIndex(Target, NewTypeId);
		if (TargetColumn < Target.Types.size() && Target.Sizes[TargetColumn] != 0)
		{
			std::byte* Destination = TargetChunk.Storage + Target.ColumnOffsets[TargetColumn]
				+ static_cast<std::size_t>(TargetRow) * Target.Sizes[TargetColumn];
			if (NewData != nullptr)
			{
				std::memcpy(Destination, NewData, Target.Sizes[TargetColumn]);
			}
			else
			{
				std::memset(Destination, 0, Target.Sizes[TargetColumn]);
			}
		}
	}

	// 3) A migration is a structural write: stamp every target column for this frame.
	for (std::size_t TargetColumn = 0; TargetColumn < Target.Types.size(); ++TargetColumn)
	{
		TargetHeader.LastWriteFrames[TargetColumn] = WriteVersion;
	}

	ChunkEntities(Target, TargetChunk)[TargetRow] = Entity;
	CommitRow(Target, TargetHeader);

	// 4) Vacate the source row (swap-and-pop keeps every other entity's location intact).
	const FChangeLocation Before{ Location.ArchetypeId, Location.ChunkIndex, SourceRow };
	RemoveRow(Source, Location.ChunkIndex, SourceRow);

	Location.ArchetypeId = TargetArchetypeId;
	Location.ChunkIndex  = TargetChunkIndex;
	Location.RowIndex    = TargetRow;
	if (Journal)
	{
		const auto Last = SourceChunk.Header()->Count;
		const auto Moved = SourceRow < Last ? ChunkEntities(Source, SourceChunk)[SourceRow] : FEntity{};
		Journal->Leave(NewTypeId ? EEntityChangeType::Added : EEntityChangeType::Removed,
			Entity, NewTypeId ? NewTypeId : RemovedTypeId, Before, { TargetArchetypeId, TargetChunkIndex, TargetRow },
			Moved, Last);
	}
	return true;
}

bool FArchetypeStorage::HasComponent(FEntity Entity, const void* TypeId) const noexcept
{
	if (!IsAlive(Entity) || TypeId == nullptr)
	{
		return false;
	}

	const FEntityLocation& Location = Locations[Entity.Index];
	if (Location.ArchetypeId == KNoArchetype)
	{
		return false;
	}

	const FArchetype& Archetype = *Archetypes[Location.ArchetypeId];
	return FindTypeIndex(Archetype, TypeId) < Archetype.Types.size();
}

void* FArchetypeStorage::GetComponent(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept
{
	if (!bMarkWritten || !IsAlive(Entity) || TypeId == nullptr)
	{
		return nullptr;
	}

	FEntityLocation& Location  = Locations[Entity.Index];
	if (Location.ArchetypeId == KNoArchetype)
	{
		return nullptr;
	}

	FArchetype&       Archetype = *Archetypes[Location.ArchetypeId];
	const std::size_t Column    = FindTypeIndex(Archetype, TypeId);
	if (Column >= Archetype.Types.size())
	{
		return nullptr;
	}

	FChunk& Chunk = *Archetype.Chunks[Location.ChunkIndex];
	if (Archetype.Sizes[Column] == 0)
	{
		return nullptr;
	}
	Chunk.Header()->LastWriteFrames[Column] = WriteVersion;
	if (Journal)
	{
		Journal->Append(EEntityChangeType::WriteIntent, Entity, TypeId, {},
			{ Location.ArchetypeId, Location.ChunkIndex, Location.RowIndex });
	}

	return Chunk.Storage + Archetype.ColumnOffsets[Column]
		+ static_cast<std::size_t>(Location.RowIndex) * Archetype.Sizes[Column];
}

const void* FArchetypeStorage::GetComponentConst(FEntity Entity, const void* TypeId) const noexcept
{
	if (!IsAlive(Entity) || TypeId == nullptr)
	{
		return nullptr;
	}

	const FEntityLocation& Location = Locations[Entity.Index];
	if (Location.ArchetypeId == KNoArchetype)
	{
		return nullptr;
	}

	const FArchetype& Archetype = *Archetypes[Location.ArchetypeId];
	const std::size_t Column    = FindTypeIndex(Archetype, TypeId);
	if (Column >= Archetype.Types.size() || Archetype.Sizes[Column] == 0)
	{
		return nullptr;
	}

	const FChunk& Chunk = *Archetype.Chunks[Location.ChunkIndex];
	return Chunk.Storage + Archetype.ColumnOffsets[Column]
		+ static_cast<std::size_t>(Location.RowIndex) * Archetype.Sizes[Column];
}

// ── Queries ─────────────────────────────────────────────────────────────────────────────────

void FArchetypeStorage::Canonicalize(std::span<const void* const> Types, std::vector<const void*>& Result)
{
	Result.assign(Types.begin(), Types.end());
	std::sort(Result.begin(), Result.end());
	Result.erase(std::unique(Result.begin(), Result.end()), Result.end());
}

bool FArchetypeStorage::ArchetypeMatches(const FArchetype& Archetype,
	std::span<const void* const> WithAll, std::span<const void* const> WithNone,
	std::span<const void* const> WithAny) noexcept
{
	for (const void* TypeId : WithAll)
	{
		if (!std::binary_search(Archetype.Types.begin(), Archetype.Types.end(), TypeId))
		{
			return false;
		}
	}

	for (const void* TypeId : WithNone)
	{
		if (std::binary_search(Archetype.Types.begin(), Archetype.Types.end(), TypeId))
		{
			return false;
		}
	}

	if (!WithAny.empty())
	{
		bool bAnyHit = false;
		for (const void* TypeId : WithAny)
		{
			if (std::binary_search(Archetype.Types.begin(), Archetype.Types.end(), TypeId))
			{
				bAnyHit = true;
				break;
			}
		}
		if (!bAnyHit)
		{
			return false;
		}
	}

	return true;
}

const std::vector<std::uint32_t>& FArchetypeStorage::GetCachedMatches(const FEntityQueryDesc& Desc)
{
	// Reuse key storage on hits. Only the immutable structural filters belong in
	// this cache. Changed thresholds are always tested against live chunks.
	Canonicalize(Desc.WithAll, LookupKey.WithAll);
	Canonicalize(Desc.WithNone, LookupKey.WithNone);
	Canonicalize(Desc.WithAny, LookupKey.WithAny);
	auto Inserted = QueryCache.try_emplace(LookupKey);
	FQueryCacheEntry& Entry = Inserted.first->second;

	// Incremental: only archetypes created since the last lookup can be new matches.
	for (std::size_t Index = Entry.CheckedArchetypes; Index < Archetypes.size(); ++Index)
	{
		if (ArchetypeMatches(*Archetypes[Index], Desc.WithAll, Desc.WithNone, Desc.WithAny))
		{
			Entry.ArchetypeIds.push_back(static_cast<std::uint32_t>(Index));
		}
	}
	Entry.CheckedArchetypes = Archetypes.size();
	return Entry.ArchetypeIds;
}

void FArchetypeStorage::QueryChunks(const FEntityQueryDesc& Desc,
	std::vector<FEntityChunkView>& OutChunks)
{
	OutChunks.clear();
	for (const std::uint32_t ArchetypeId : GetCachedMatches(Desc))
	{
		FArchetype& Archetype = *Archetypes[ArchetypeId];
		if (Archetype.OccupiedCount == 0)
		{
			continue;
		}
		if (Archetype.Chunks.size() == 1)
		{
			FEntityChunkView View{};
			if (CollectChunk<false>(Desc, Archetype, 0, {}, View, nullptr))
			{
				OutChunks.push_back(View);
			}
			continue;
		}

		CollectMultiple(Desc, Archetype, OutChunks);
	}
}

void FArchetypeStorage::CollectMultiple(const FEntityQueryDesc& Desc, FArchetype& Archetype,
	std::vector<FEntityChunkView>& OutChunks)
{
	// The structural cache is shared by queries with different stamps and
	// write sets. Bind in caller order for this archetype and this call only.
	// Both lists can repeat types, even beyond the unique component bound.
	static_assert(KMaxArchetypeComponents <= UINT8_MAX);
	std::array<std::uint8_t, 2 * KMaxArchetypeComponents> LocalColumns;
	auto* Columns = LocalColumns.data();
	const auto Count = Desc.ChangedFilters.size() + Desc.WriteTypes.size();
	if (Count > LocalColumns.size())
	{
		if (OverflowColumns.size() < Count)
		{
			OverflowColumns.resize(Count);
		}
		Columns = OverflowColumns.data();
	}
	std::size_t Next = 0;
	for (const auto& Filter : Desc.ChangedFilters)
	{
		const auto Column = FindTypeIndex(Archetype, Filter.TypeId);
		if (Column == Archetype.Types.size())
		{
			break;
		}
		Columns[Next++] = static_cast<std::uint8_t>(Column);
	}
	if (Next != Desc.ChangedFilters.size())
	{
		return;
	}
	for (const void* Type : Desc.WriteTypes)
	{
		// The type count serves as the sentinel for an absent write.
		Columns[Next++] = static_cast<std::uint8_t>(FindTypeIndex(Archetype, Type));
	}

	const auto Visit = [&](std::uint32_t ChunkIndex)
	{
		FEntityChunkView View{};
		if (CollectChunk<true>(Desc, Archetype, ChunkIndex, {}, View, Columns))
		{
			OutChunks.push_back(View);
		}
	};
	if (Archetype.OccupiedCount == Archetype.Chunks.size())
	{
		for (std::uint32_t I = 0; I < Archetype.OccupiedCount; ++I)
		{
			Visit(I);
		}
		return;
	}

	// Enumerate set bits in ascending index order as in EntityGrouping.h.
	std::uint32_t Base = 0;
	const auto VisitWord = [&](std::uint64_t Word)
	{
		while (Word)
		{
			Visit(Base + static_cast<std::uint32_t>(std::countr_zero(Word)));
			Word &= Word - 1;
		}
		Base += 64;
	};
	VisitWord(Archetype.FirstOccupied);
	for (const auto Word : Archetype.MoreOccupied)
	{
		VisitWord(Word);
	}
}

bool FArchetypeStorage::QuerySelectedChunk(const FEntityQueryDesc& Desc,
	std::span<const FChangeLocation> Rows, FEntityChunkView& OutChunk) noexcept
{
	if (Rows.empty())
	{
		return false;
	}
	const auto First = Rows.front();
	FArchetype& Archetype = *Archetypes[First.ArchetypeId];
	return ArchetypeMatches(Archetype, Desc.WithAll, Desc.WithNone, Desc.WithAny)
		&& CollectChunk<false>(Desc, Archetype, First.ChunkIndex, Rows, OutChunk, nullptr);
}

std::size_t FArchetypeStorage::FindQueryColumn(const FArchetype& Archetype, const void* TypeId) noexcept
{
	// A short signature occupies at most a cache line's worth of pointers
	// on x64. Compare for equality without dependent binary-search steps.
	constexpr std::size_t KShortSignatureBytes = 64;
	const auto Count = Archetype.Types.size();
	if (Count <= KShortSignatureBytes / sizeof(const void*))
	{
		for (std::size_t I = 0; I < Count; ++I)
		{
			if (Archetype.Types[I] == TypeId)
			{
				return I;
			}
		}
		return Count;
	}
	return FindTypeIndex(Archetype, TypeId);
}

template <bool bBound>
bool FArchetypeStorage::CollectChunk(const FEntityQueryDesc& Desc, FArchetype& Archetype,
	std::uint32_t ChunkIndex, std::span<const FChangeLocation> Rows,
	FEntityChunkView& OutChunk, const std::uint8_t* Columns) noexcept
{
	FChunk& Chunk = *Archetype.Chunks[ChunkIndex];
	FChunkHeader& Header = *Chunk.Header();
	if (Header.Count == 0)
	{
		return false;
	}

	for (const FChangeFilterDesc& Filter : Desc.ChangedFilters)
	{
		const std::size_t Column = bBound ? *Columns++ : FindQueryColumn(Archetype, Filter.TypeId);
		if (Column >= Archetype.Types.size() || Header.LastWriteFrames[Column] <= Filter.SinceFrame)
		{
			return false;
		}
	}

	OutChunk.ChunkHandle     = &Chunk;
	OutChunk.Entities        = ChunkEntities(Archetype, Chunk);
	OutChunk.EntityCount     = Header.Count;
	OutChunk.ArchetypeId     = Archetype.Id;
	OutChunk.GetColumnDataFn = &FArchetypeStorage::ResolveColumn;

	// Empty here denotes a full query. Selected queries always supply at
	// least one row, sorted and unique, so equality proves full coverage.
	const bool bFull = Rows.empty() || Rows.size() == Header.Count;
	for (const void* WriteType : Desc.WriteTypes)
	{
		const std::size_t Column = bBound ? *Columns++ : FindQueryColumn(Archetype, WriteType);
		if (Column >= Archetype.Types.size())
		{
			continue;
		}
		Header.LastWriteFrames[Column] = WriteVersion;
		if (!Journal)
		{
			continue;
		}
		if (bFull)
		{
			Journal->Append(EEntityChangeType::ColumnIntent, {}, WriteType, {}, { Archetype.Id, ChunkIndex, 0 });
		}
		else
		{
			for (const auto Row : Rows)
			{
				Journal->Append(EEntityChangeType::WriteIntent, OutChunk.Entities[Row.RowIndex], WriteType, {}, Row);
			}
		}
	}
	return true;
}

void* FArchetypeStorage::ResolveColumn(const void* ChunkHandle, const void* TypeId) noexcept
{
	if (ChunkHandle == nullptr || TypeId == nullptr)
	{
		return nullptr;
	}

	const FChunk* Chunk = static_cast<const FChunk*>(ChunkHandle);
	const auto*   Archetype = static_cast<const FArchetype*>(Chunk->Header()->Owner);
	if (Archetype == nullptr)
	{
		return nullptr;
	}

	const std::size_t Column = FindQueryColumn(*Archetype, TypeId);
	// ComputeLayout reserves offset zero for tags. A data column always
	// follows the chunk header and the entity array.
	const auto Offset = Column < Archetype->Types.size() ? Archetype->ColumnOffsets[Column] : 0u;
	return Offset ? const_cast<std::byte*>(Chunk->Storage + Offset) : nullptr;
}

} // namespace Detail
} // namespace Maho
