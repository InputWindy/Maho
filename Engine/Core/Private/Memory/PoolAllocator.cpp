#include <Core/Memory/PoolAllocator.h>

#include <Core/Base/Fatal.h>

#include <algorithm>
#include <cstdint>

namespace Maho
{

namespace
{

[[nodiscard]] constexpr std::size_t MaxOf(std::size_t Left, std::size_t Right) noexcept
{
	return (Left > Right) ? Left : Right;
}

[[nodiscard]] constexpr std::size_t AlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
	return (Value + (Alignment - 1)) & ~(Alignment - 1);
}

/// @brief Rounds a requested alignment up to a power of two of at least 16.
[[nodiscard]] std::size_t NormalizeAlignment(std::size_t Alignment) noexcept
{
	constexpr std::size_t KMaxAlignment = std::size_t(1) << 20;
	std::size_t           PowerOfTwo    = 16;
	while (PowerOfTwo < Alignment && PowerOfTwo < KMaxAlignment)
	{
		PowerOfTwo <<= 1;
	}
	return PowerOfTwo;
}

} // namespace

FPoolAllocator::FPoolAllocator(std::size_t InBlockSize, std::size_t InBlockAlignment,
	std::size_t InBlocksPerChunk) noexcept
{
	BlockAlignment = NormalizeAlignment(InBlockAlignment);
	BlocksPerChunk = (InBlocksPerChunk == 0) ? KDefaultBlocksPerChunk : InBlocksPerChunk;

	// A free block must be able to hold the intrusive link, and every block must be a whole number of
	// alignment units apart so the Nth block of a chunk is itself `BlockAlignment`-aligned.
	BlockSize = AlignUp(MaxOf(InBlockSize, sizeof(FFreeBlock)), BlockAlignment);
	Stride    = BlockSize;
}

FPoolAllocator::~FPoolAllocator()
{
	ReleaseAll();
}

bool FPoolAllocator::AppendChunk() noexcept
{
	// One `FMemory` block per chunk: the chunk header, then a payload aligned to `BlockAlignment`.
	const std::size_t PayloadBytes = BlocksPerChunk * Stride;
	const std::size_t Slack        = BlockAlignment; // enough to align the payload past the header

	// A chunk is pool infrastructure and outlives the frame that happened to map it, so it is charged to
	// `EMemoryTag::Pool` rather than to whatever tag the caller's scope happened to set.
	void* Raw = nullptr;
	{
		const FScopedMemoryTag Scope(EMemoryTag::Pool);
		Raw = FMemory::Malloc(sizeof(FChunk) + Slack + PayloadBytes, BlockAlignment);
	}
	if (Raw == nullptr)
	{
		ReportError("FPoolAllocator: could not map a chunk");
		return false;
	}

	auto* Header = ::new (Raw) FChunk();
	const auto Unaligned =
		reinterpret_cast<std::uintptr_t>(static_cast<std::uint8_t*>(Raw) + sizeof(FChunk));
	const auto AlignedAddress =
		(Unaligned + (BlockAlignment - 1)) & ~static_cast<std::uintptr_t>(BlockAlignment - 1);

	Header->Next       = nullptr;
	Header->Data       = reinterpret_cast<std::uint8_t*>(AlignedAddress);
	Header->BlockCount = BlocksPerChunk;

	if (Chunks == nullptr)
	{
		Chunks = Header;
	}
	else
	{
		// Append: chunk order is also bump order, which keeps `Owns` and `Reset` trivially correct.
		FChunk* Tail = Chunks;
		while (Tail->Next != nullptr)
		{
			Tail = Tail->Next;
		}
		Tail->Next = Header;
	}

	Current         = Header;
	NextBlockIndex  = 0;
	Capacity       += BlocksPerChunk;
	++ChunkCount;
	return true;
}

void* FPoolAllocator::Allocate() noexcept
{
	if (FreeList != nullptr)
	{
		FFreeBlock* Block = FreeList;
		FreeList          = Block->Next;
		Block->Next       = nullptr;

		++ActiveCount;
		PeakActiveCount = MaxOf(PeakActiveCount, ActiveCount);
		return Block;
	}

	if (Current == nullptr || NextBlockIndex >= Current->BlockCount)
	{
		if (!AppendChunk())
		{
			return nullptr;
		}
	}

	void* Block = Current->Data + (NextBlockIndex * Stride);
	++NextBlockIndex;

	++ActiveCount;
	PeakActiveCount = MaxOf(PeakActiveCount, ActiveCount);
	return Block;
}

void FPoolAllocator::Free(void* Ptr) noexcept
{
	if (Ptr == nullptr)
	{
		return;
	}

#if MAHO_DO_CHECK
	if (!Owns(Ptr))
	{
		ReportError("FPoolAllocator::Free: pointer is not a block of this pool (double free or foreign)");
		return;
	}
#endif

	auto* Block  = static_cast<FFreeBlock*>(Ptr);
	Block->Next  = FreeList;
	FreeList     = Block;

	if (ActiveCount > 0)
	{
		--ActiveCount;
	}
}

bool FPoolAllocator::Owns(const void* Ptr) const noexcept
{
	if (Ptr == nullptr)
	{
		return false;
	}

	const auto Address = reinterpret_cast<std::uintptr_t>(Ptr);
	for (const FChunk* Chunk = Chunks; Chunk != nullptr; Chunk = Chunk->Next)
	{
		const auto Begin = reinterpret_cast<std::uintptr_t>(Chunk->Data);
		const auto End   = Begin + (Chunk->BlockCount * Stride);
		if (Address >= Begin && Address < End && ((Address - Begin) % Stride) == 0)
		{
			return true;
		}
	}
	return false;
}

void FPoolAllocator::Reset() noexcept
{
	// Rebuild the free list from every chunk without unmapping anything: the next frame reuses the
	// exact same memory, so a create/destroy-everything workload maps chunks once, ever.
	FreeList = nullptr;
	for (FChunk* Chunk = Chunks; Chunk != nullptr; Chunk = Chunk->Next)
	{
		for (std::size_t Index = 0; Index < Chunk->BlockCount; ++Index)
		{
			auto* Block = reinterpret_cast<FFreeBlock*>(Chunk->Data + (Index * Stride));
			Block->Next = FreeList;
			FreeList    = Block;
		}
	}

	Current        = Chunks;
	NextBlockIndex = (Chunks != nullptr) ? Chunks->BlockCount : 0;
	ActiveCount    = 0;
}

void FPoolAllocator::ReleaseAll() noexcept
{
	FChunk* Chunk = Chunks;
	while (Chunk != nullptr)
	{
		FChunk* const Next = Chunk->Next;
		FMemory::Free(Chunk);
		Chunk = Next;
	}

	FreeList        = nullptr;
	Chunks          = nullptr;
	Current         = nullptr;
	NextBlockIndex  = 0;
	ActiveCount     = 0;
	PeakActiveCount = 0;
	Capacity        = 0;
	ChunkCount      = 0;
}

} // namespace Maho