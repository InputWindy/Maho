/// @file
/// @brief Fixed-block object pool (`FPoolAllocator`) plus its typed wrapper (`TPoolAllocator<T>`).
///
/// A pool serves ONE block size. Growth happens in chunks (`BlocksPerChunk` blocks per chunk), every
/// chunk is a single `FMemory` block, and a released block is pushed onto an intrusive free list --
/// so `Allocate` / `Free` are O(1) with no fragmentation and no per-object system call, and the steady
/// state (create/destroy the same working set every frame) never maps another chunk.
///
/// In `Debug` / `Release` (`MAHO_DO_CHECK`) `Free` validates that the pointer really is a block of
/// THIS pool and is exactly block-aligned; a foreign or misaligned pointer is reported instead of
/// corrupting the free list. In `Shipping` that walk is compiled out: `Free` stays a single push.
///
/// Thread affinity: a pool is NOT thread safe. One pool belongs to one owner; give each thread its own
/// pool (or external-synchronise) rather than sharing one.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Memory/Memory.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

namespace Maho
{

class MAHO_CORE_API FPoolAllocator
{
public:
	/// @brief Default blocks per chunk: big enough to amortise the chunk mapping, small enough that a
	///        mostly-idle pool is not wasteful.
	static constexpr std::size_t KDefaultBlocksPerChunk = 256;

	/// @param BlockSize       Bytes per block; raised to hold the intrusive free-list link.
	/// @param BlockAlignment  Alignment of every block (power of two; values below 16 are raised).
	/// @param BlocksPerChunk  Blocks mapped per chunk (0 falls back to `KDefaultBlocksPerChunk`).
	explicit FPoolAllocator(std::size_t BlockSize, std::size_t BlockAlignment = 16,
		std::size_t BlocksPerChunk = KDefaultBlocksPerChunk) noexcept;
	~FPoolAllocator();

	FPoolAllocator(const FPoolAllocator&)            = delete;
	FPoolAllocator& operator=(const FPoolAllocator&) = delete;
	FPoolAllocator(FPoolAllocator&&)                 = delete;
	FPoolAllocator& operator=(FPoolAllocator&&)      = delete;

	/// @brief Pops a free block, or extends the pool by one chunk when the free list is empty.
	/// @return A block of exactly `GetBlockSize()` bytes, or `nullptr` if `FMemory` refused a chunk.
	[[nodiscard]] void* Allocate() noexcept;

	/// @brief Returns a block to the free list. `nullptr` is a no-op; a pointer this pool never issued
	///        is reported (Debug/Release) instead of being linked into the free list.
	void Free(void* Ptr) noexcept;

	/// @brief True when `Ptr` is exactly one of this pool's block addresses.
	[[nodiscard]] bool Owns(const void* Ptr) const noexcept;

	/// @brief Bytes per block (the value every `Allocate` hands out, already alignment-padded).
	[[nodiscard]] std::size_t GetBlockSize() const noexcept { return BlockSize; }

	/// @brief Blocks currently checked out.
	[[nodiscard]] std::size_t GetActiveCount() const noexcept { return ActiveCount; }

	/// @brief Blocks currently mapped (chunks x blocks per chunk).
	[[nodiscard]] std::size_t GetCapacity() const noexcept { return Capacity; }

	/// @brief Chunks currently mapped; constant across frames in the steady state.
	[[nodiscard]] std::size_t GetChunkCount() const noexcept { return ChunkCount; }

	/// @brief Highest `GetActiveCount()` ever observed (useful for sizing the pool once).
	[[nodiscard]] std::size_t GetPeakActiveCount() const noexcept { return PeakActiveCount; }

	/// @brief Returns every block to the free list while KEEPING every chunk mapped, so the next frame
	///        reuses them with zero system allocation. Invalidates every pointer the pool issued.
	void Reset() noexcept;

	/// @brief Unmaps every chunk back to `FMemory` and forgets all statistics.
	void ReleaseAll() noexcept;

private:
	/// @brief Intrusive free-list node stored INSIDE a free block.
	struct FFreeBlock
	{
		FFreeBlock* Next = nullptr;
	};

	/// @brief One mapped chunk: header, then `BlockCount` blocks of `Stride` bytes.
	struct FChunk
	{
		FChunk*      Next       = nullptr;
		std::uint8_t* Data      = nullptr;
		std::size_t  BlockCount = 0;
	};

	/// @brief Maps a chunk able to hold exactly `BlocksPerChunk` blocks; `false` if `FMemory` refused.
	bool AppendChunk() noexcept;

	FFreeBlock* FreeList      = nullptr;
	FChunk*     Chunks        = nullptr;
	FChunk*     Current       = nullptr;
	std::size_t NextBlockIndex = 0;
	std::size_t BlockSize     = 0;
	std::size_t BlockAlignment = 16;
	std::size_t Stride        = 0;
	std::size_t BlocksPerChunk = KDefaultBlocksPerChunk;
	std::size_t ActiveCount   = 0;
	std::size_t PeakActiveCount = 0;
	std::size_t Capacity      = 0;
	std::size_t ChunkCount    = 0;
};

/// @brief Strongly typed pool: `Create` placement-constructs, `Destroy` runs the destructor and
///        returns the block in O(1).
///
/// @warning The pool owns raw storage, not lifetime policy: every object taken with `Create` must be
///          given back with `Destroy` (or the pool must be released wholesale after the objects'
///          destructors have run).
template <typename T>
class TPoolAllocator
{
public:
	explicit TPoolAllocator(std::size_t BlocksPerChunk = FPoolAllocator::KDefaultBlocksPerChunk) noexcept
		: Pool(sizeof(T), alignof(T), BlocksPerChunk)
	{
	}

	TPoolAllocator(const TPoolAllocator&)            = delete;
	TPoolAllocator& operator=(const TPoolAllocator&) = delete;

	/// @brief Placement-constructs a `T` inside a pooled block.
	/// @return The object, or `nullptr` when the pool could not map another chunk (the constructor is
	///         then never run, so no half-built object can escape).
	template <typename... TArgs>
	[[nodiscard]] T* Create(TArgs&&... Args)
	{
		void* Storage = Pool.Allocate();
		if (Storage == nullptr)
		{
			return nullptr;
		}
		return ::new (Storage) T(std::forward<TArgs>(Args)...);
	}

	/// @brief Runs `~T()` and returns the block to the pool. `nullptr` is a no-op.
	void Destroy(T* Object) noexcept
	{
		if (Object == nullptr)
		{
			return;
		}
		Object->~T();
		Pool.Free(Object);
	}

	[[nodiscard]] FPoolAllocator& GetPool() noexcept { return Pool; }
	[[nodiscard]] const FPoolAllocator& GetPool() const noexcept { return Pool; }

private:
	FPoolAllocator Pool;
};

} // namespace Maho