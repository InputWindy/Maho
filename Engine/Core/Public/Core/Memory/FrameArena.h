/// @file
/// @brief Frame-linear allocator (`FFrameArena`) plus its standard C++20 allocator adapter
///        (`TFrameAllocator<T>`).
///
/// `FFrameArena` serves per-frame scratch memory: allocation is a single aligned pointer bump inside
/// the current page, and `Reset()` is a true O(1) rewind (three pointer/integer writes) that keeps
/// every page it has ever mapped. The steady state therefore performs ZERO system allocations per
/// frame, which is the whole point: a frame that allocates the same scratch shape every frame pays
/// only for the first one.
///
/// Pages come from `FMemory` (never from `new`), so an arena can be used before/while other modules
/// are still initialising. A request larger than one page simply maps a page big enough for it -- that
/// page is reused by every later frame as well, so an oversized allocation does not become a per-frame
/// allocation either.
///
/// Thread affinity: an arena is NOT thread safe. One arena belongs to one owner (one frame driver,
/// one worker), exactly like a stack. Give each thread its own arena instead of sharing one.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Memory/Memory.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace Maho
{

class MAHO_CORE_API FFrameArena
{
public:
	/// @brief Default page size (256 KiB): large enough that ordinary per-frame scratch never spills,
	///        small enough that an idle arena is not a memory hog.
	static constexpr std::size_t KDefaultPageSize = 256u * 1024u;

	/// @brief Alignment every allocation is raised to when the caller asks for less.
	static constexpr std::size_t KMinAlignment = 16;

	/// @param PageSize Bytes per mapped page (clamped up to `KMinAlignment`); never 0.
	explicit FFrameArena(std::size_t PageSize = KDefaultPageSize) noexcept;
	~FFrameArena();

	FFrameArena(const FFrameArena&)            = delete;
	FFrameArena& operator=(const FFrameArena&) = delete;
	FFrameArena(FFrameArena&&)                 = delete;
	FFrameArena& operator=(FFrameArena&&)      = delete;

	/// @brief Bumps the cursor to the next `Alignment`-aligned address inside the current page.
	/// @param Size      Bytes to reserve; `0` reserves one byte.
	/// @param Alignment Power-of-two alignment (values below `KMinAlignment` are raised to it).
	/// @return A pointer owned by this arena, or `nullptr` if the OS refused a new page.
	[[nodiscard]] void* Allocate(std::size_t Size, std::size_t Alignment = KMinAlignment) noexcept;

	/// @brief Constructs a `T` inside arena memory. The arena never runs destructors (`Reset` is a
	///        rewind), so only use this for trivially destructible types or types the caller destroys.
	/// @return The constructed object, or `nullptr` if no page could be mapped.
	template <typename T, typename... TArgs>
	[[nodiscard]] T* New(TArgs&&... Args) noexcept(std::is_nothrow_constructible_v<T, TArgs...>)
	{
		void* Storage = Allocate(sizeof(T), alignof(T));
		if (Storage == nullptr)
		{
			return nullptr;
		}
		return ::new (Storage) T(static_cast<TArgs&&>(Args)...);
	}

	/// @brief O(1) rewind: every page is kept and reused, the cursor returns to the first page.
	///        All pointers handed out since the previous `Reset()` become invalid at this point.
	void Reset() noexcept;

	/// @brief Releases every page back to `FMemory` and forgets all statistics.
	void ReleaseAll() noexcept;

	/// @brief Bytes handed out since the last `Reset()` (including alignment padding).
	[[nodiscard]] std::size_t GetBytesUsed() const noexcept { return BytesUsed; }

	/// @brief Bytes currently mapped (sum of every page's payload capacity).
	[[nodiscard]] std::size_t GetBytesCapacity() const noexcept { return TotalCapacity; }

	/// @brief Number of mapped pages; constant across frames in the steady state.
	[[nodiscard]] std::size_t GetPageCount() const noexcept { return PageCount; }

	/// @brief Successful `Allocate` calls since the last `Reset()`.
	[[nodiscard]] std::size_t GetAllocationCount() const noexcept { return AllocationCount; }

	/// @brief Configured page size in bytes.
	[[nodiscard]] std::size_t GetPageSize() const noexcept { return PageSize; }

private:
	/// @brief Linked page. `Data` (the payload) starts immediately after this header.
	struct FPage
	{
		FPage*      Next     = nullptr;
		std::size_t Capacity = 0;
	};

	static constexpr std::size_t KPageHeaderSize = sizeof(FPage);
	static_assert(KPageHeaderSize % KMinAlignment == 0,
		"A page's payload must start on an alignment boundary: it is bump-allocated directly");

	/// @brief Appends a page able to hold at least `MinPayload` bytes; `false` if `FMemory` refused.
	bool AppendPage(std::size_t MinPayload) noexcept;

	[[nodiscard]] static std::uint8_t* DataOf(FPage* Page) noexcept
	{
		return reinterpret_cast<std::uint8_t*>(Page) + KPageHeaderSize;
	}

	FPage*      Head           = nullptr;
	FPage*      Tail           = nullptr;
	FPage*      Current        = nullptr;
	std::size_t Offset         = 0;
	std::size_t PageSize       = KDefaultPageSize;
	std::size_t TotalCapacity  = 0;
	std::size_t BytesUsed      = 0;
	std::size_t AllocationCount = 0;
	std::size_t PageCount      = 0;
};

/// @brief Standard C++20 allocator that carves its blocks out of an `FFrameArena`.
///
/// `deallocate` is intentionally a no-op: the arena reclaims everything at once on `Reset()`. That is
/// what makes `std::vector<T, TFrameAllocator<T>>` free of both per-element cost and per-frame OS
/// traffic. The allocator stores only a pointer, so it is trivially copyable and cheap to rebind.
///
/// @warning The container must not outlive the `Reset()` that reclaims its storage, and any container
///          still holding an old pointer must be destroyed (not merely reassigned) before `Reset()`.
template <typename T>
class TFrameAllocator
{
public:
	using value_type                             = T;
	using size_type                              = std::size_t;
	using difference_type                        = std::ptrdiff_t;
	using propagate_on_container_move_assignment = std::true_type;
	using propagate_on_container_copy_assignment = std::false_type;
	using propagate_on_container_swap            = std::true_type;
	using is_always_equal                        = std::false_type;

	/// @brief Arena-less allocator; `allocate` throws `std::bad_alloc`. Required by allocator traits,
	///        never useful directly (an arena-backed allocator is the only correct state).
	TFrameAllocator() noexcept = default;

	explicit TFrameAllocator(FFrameArena& InArena) noexcept : Arena(&InArena) {}

	template <typename U>
	TFrameAllocator(const TFrameAllocator<U>& Other) noexcept : Arena(Other.GetArena()) {} // NOLINT(google-explicit-constructor)

	/// @param Count Number of `T` objects to reserve consecutively.
	/// @return `Count` consecutive `T`-aligned slots inside the arena.
	/// @throws std::bad_alloc if the arena is unset or could not map a page.
	[[nodiscard]] T* allocate(std::size_t Count)
	{
		if (Arena == nullptr)
		{
			throw std::bad_alloc();
		}
		const std::size_t Bytes = (Count == 0) ? 1 : sizeof(T) * Count;
		void*             Storage = Arena->Allocate(Bytes, alignof(T));
		if (Storage == nullptr)
		{
			throw std::bad_alloc();
		}
		return static_cast<T*>(Storage);
	}

	void deallocate(T*, std::size_t) noexcept {}

	[[nodiscard]] FFrameArena* GetArena() const noexcept { return Arena; }

private:
	template <typename U>
	friend class TFrameAllocator;

	FFrameArena* Arena = nullptr;
};

template <typename T, typename U>
[[nodiscard]] bool operator==(const TFrameAllocator<T>& Left, const TFrameAllocator<U>& Right) noexcept
{
	return Left.GetArena() == Right.GetArena();
}

template <typename T, typename U>
[[nodiscard]] bool operator!=(const TFrameAllocator<T>& Left, const TFrameAllocator<U>& Right) noexcept
{
	return !(Left == Right);
}

} // namespace Maho