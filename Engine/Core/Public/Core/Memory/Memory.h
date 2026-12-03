/// @file
/// @brief Deterministic process-wide memory foundation: `FMemory` + pluggable `IMalloc` backend +
///        thread-local `FScopedMemoryTag` accounting.
///
/// Design invariants (each one exists because breaking it is a silent heap corruption, not a build
/// error):
///   - **Every allocation carries its own header** (`FAllocHeader`) immediately in front of the
///     aligned user pointer. `FMemory::Free(Ptr)` therefore needs no size, no alignment and no tag
///     from the caller: it re-reads the header, validates the magic, subtracts the bytes from the tag
///     recorded AT ALLOCATION TIME and hands `RawBlock` back to the `IMalloc* Owner` that produced it.
///     A pointer allocated before `FMemory::SetAllocator(...)` is therefore always returned to the
///     backend that owns it, even if the backend was swapped in the meantime.
///   - **Zero heap allocation and zero dynamic initialisation in the allocator itself.** The tag
///     statistics are namespace-scope plain `std::uint64_t` arrays (static zero-initialisation,
///     addressed through `std::atomic_ref`), the current tag is a constant-initialised `thread_local`,
///     and the default OS backend lives in a function-local `static` that is constructed on first use.
///     `FMemory::Malloc` can therefore be called from another module's static initialiser, before this
///     module's own dynamic initialisation has run, without touching an uninitialised vtable.
///   - **No recursion.** The backend only ever calls `_aligned_malloc` / `_aligned_free` (or the POSIX
///     equivalent); it never calls `new`, so the global `operator new` override that forwards here can
///     never re-enter itself.
///   - **`Shipping` has a zero-overhead hot path**: the accounting branches compile out with
///     `MAHO_WITH_STATS` (= 0 in Shipping), while `Malloc` / `Free` / `GetAllocSize` keep working
///     exactly as before (the header is layout, not statistics). `Debug` / `Release` keep exact
///     relaxed-atomic bookkeeping per tag.
#pragma once

#include <Core/Base/Export.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Maho
{

/// @brief Logical ownership category of an allocation, for statistics only (never for behaviour).
///
/// Values are a stable ABI-visible ordering: append only, never insert or reorder.
enum class EMemoryTag : std::uint8_t
{
	Untagged = 0,
	Core,
	Runtime,
	ECS,
	Asset,
	Render,
	RHI,
	UI,
	Script,
	VFS,
	Reflect,
	Archive,
	Editor,
	FrameArena,
	Pool,
	Count
};

/// @brief Per-tag live/peak/count statistics. `CurrentBytes` is exact at every instruction boundary
///        in `Debug` / `Release`; every field stays zero in `Shipping`.
struct FMemoryTagStats
{
	std::uint64_t CurrentBytes = 0;
	std::uint64_t PeakBytes    = 0;
	std::uint64_t AllocCount   = 0;
	std::uint64_t FreeCount    = 0;
};

/// @brief Point-in-time copy of every tag's statistics plus process totals.
struct FMemorySnapshot
{
	std::array<FMemoryTagStats, static_cast<std::size_t>(EMemoryTag::Count)> Tags{};
	std::uint64_t TotalCurrentBytes = 0;
	std::uint64_t TotalPeakBytes    = 0;
	std::uint64_t TotalAllocCount   = 0;
	std::uint64_t TotalFreeCount    = 0;
};

/// @brief Raw-byte backend interface. Implementations must never call `FMemory` (that would recurse
///        through `operator new`), must return `Alignment`-aligned blocks, and must tolerate
///        `Alignment` being any power of two `>= 16`.
class IMalloc
{
public:
	virtual ~IMalloc() = default;

	/// @param Size      Requested whole bytes (never 0; the caller normalises 0 to 1).
	/// @param Alignment Power-of-two alignment in bytes, at least 16.
	/// @return An aligned block, or `nullptr` on failure. Must not throw.
	[[nodiscard]] virtual void* Malloc(std::size_t Size, std::size_t Alignment) noexcept = 0;

	/// @brief Releases a block previously returned by THIS instance's `Malloc`. `nullptr` is a no-op.
	virtual void Free(void* Ptr) noexcept = 0;

	/// @brief Stable diagnostic name, e.g. `"System"`. Must outlive the instance.
	[[nodiscard]] virtual const char* GetName() const noexcept = 0;
};

/// @brief The single process-wide allocation entry point (`MahoCore.dll` owns the only copy).
class MAHO_CORE_API FMemory
{
public:
	/// @brief Alignment used when a caller does not ask for one (matches `__STDCPP_DEFAULT_NEW_ALIGNMENT__`).
	static constexpr std::size_t KDefaultAlignment = 16;

	/// @brief Allocates `Size` bytes aligned to `Alignment`, recorded under the calling thread's tag.
	/// @param Size      Byte count; `0` allocates one byte so the result is always non-null on success.
	/// @param Alignment Power-of-two alignment; values below `KDefaultAlignment` are raised to it.
	/// @return The aligned user pointer, or `nullptr` on failure (never throws).
	[[nodiscard]] static void* Malloc(std::size_t Size, std::size_t Alignment = KDefaultAlignment) noexcept;

	/// @brief Resizes an existing allocation, preserving the first `min(GetAllocSize(Ptr), NewSize)`
	///        bytes and the ORIGINAL tag (so per-tag bytes stay consistent).
	/// @param Ptr       A pointer previously returned by `FMemory` (`nullptr` behaves like `Malloc`).
	/// @param NewSize   New byte count; `0` releases `Ptr` and returns `nullptr`.
	/// @param Alignment Alignment for the new block; pass 0 to reuse the original block's alignment.
	/// @return The new user pointer, or `nullptr` on failure (the original stays valid, untouched).
	[[nodiscard]] static void* Realloc(void* Ptr, std::size_t NewSize,
		std::size_t Alignment = KDefaultAlignment) noexcept;

	/// @brief Releases an allocation. Reads the header in front of `Ptr`, so no size/alignment/tag is
	///        needed and the block is returned to the `IMalloc` that produced it.
	/// @param Ptr A pointer returned by `FMemory` (`nullptr` is a no-op; a foreign pointer is reported).
	static void Free(void* Ptr) noexcept;

	/// @brief Byte count originally requested for `Ptr`.
	/// @return The requested size, or `0` for `nullptr` / a pointer this allocator does not recognise.
	[[nodiscard]] static std::size_t GetAllocSize(const void* Ptr) noexcept;

	/// @brief Total bytes handed to the user behind `Ptr`, including alignment padding
	///        (`GetAllocSize` + padding), i.e. what this allocation cost inside its arena/page.
	/// @return The padded byte count, or `0` for `nullptr` / an unrecognised pointer.
	[[nodiscard]] static std::size_t GetTotalAllocSize(const void* Ptr) noexcept;

	/// @brief Tag currently pushed on the CALLING thread (`Untagged` when no scope is active).
	[[nodiscard]] static EMemoryTag GetCurrentTag() noexcept;

	/// @brief Replaces the calling thread's tag.
	/// @return The tag that was current before the call (what `FScopedMemoryTag` restores).
	static EMemoryTag SetCurrentTag(EMemoryTag Tag) noexcept;

	/// @brief Consistent-enough copy of every tag's statistics. Zero-filled in `Shipping`.
	[[nodiscard]] static FMemorySnapshot CaptureSnapshot() noexcept;

	/// @brief Stable human-readable name of a tag (`"Asset"`, `"FrameArena"`, ...); never null.
	[[nodiscard]] static const char* GetTagName(EMemoryTag Tag) noexcept;

	/// @brief Swaps the backend used for NEW allocations.
	///
	/// Pointers allocated before the swap keep their own `Owner` pointer inside their header, so they
	/// are still released by the backend that produced them -- a swap is safe at any time, even with
	/// live allocations, as long as the old backend is not destroyed while they exist.
	/// @param NewAllocator Backend to install; `nullptr` restores the built-in OS backend.
	/// @return The backend that was installed before the call (never null).
	static IMalloc* SetAllocator(IMalloc* NewAllocator) noexcept;

	/// @brief Backend that NEW allocations currently route to; never null.
	[[nodiscard]] static IMalloc* GetAllocator() noexcept;
};

/// @brief RAII scope that tags every allocation made on this thread while it is alive.
///
/// Nesting is fully supported: the destructor restores whatever tag was current before the
/// constructor ran, so an inner scope never leaks its tag outward.
class FScopedMemoryTag
{
public:
	explicit FScopedMemoryTag(EMemoryTag Tag) noexcept : Previous(FMemory::SetCurrentTag(Tag)) {}
	~FScopedMemoryTag() noexcept { (void)FMemory::SetCurrentTag(Previous); }

	FScopedMemoryTag(const FScopedMemoryTag&)            = delete;
	FScopedMemoryTag& operator=(const FScopedMemoryTag&) = delete;
	FScopedMemoryTag(FScopedMemoryTag&&)                 = delete;
	FScopedMemoryTag& operator=(FScopedMemoryTag&&)      = delete;

	[[nodiscard]] EMemoryTag GetPreviousTag() const noexcept { return Previous; }

private:
	EMemoryTag Previous;
};

} // namespace Maho

/// @brief Tags the enclosing scope on the CALLING thread, e.g.
///        `MAHO_MEMORY_SCOPE(::Maho::EMemoryTag::Asset);`.
#define MAHO_MEMORY_DETAIL_CONCAT_IMPL(Left, Right) Left##Right
#define MAHO_MEMORY_DETAIL_CONCAT(Left, Right)      MAHO_MEMORY_DETAIL_CONCAT_IMPL(Left, Right)
#define MAHO_MEMORY_SCOPE(Tag)                                                                   \
	::Maho::FScopedMemoryTag MAHO_MEMORY_DETAIL_CONCAT(MahoMemoryTagScope_, __LINE__) { (Tag) }