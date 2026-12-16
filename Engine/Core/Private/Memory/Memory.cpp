#include <Core/Memory/Memory.h>

#include <Core/Base/Fatal.h>

#if defined(_WIN32)
#	include <malloc.h>
#else
#	include <cstdlib>
#endif

#include <atomic>
#include <cstring>

namespace Maho
{

namespace
{

constexpr std::size_t   KTagCount         = static_cast<std::size_t>(EMemoryTag::Count);
constexpr std::uint64_t KAllocHeaderMagic = 0x4D61686F4D656D31ULL; // "MahoMem1"

/// @brief Fixed-size bookkeeping prefix that sits IMMEDIATELY in front of every user pointer.
///
/// `Owner` is what makes a live backend swap safe: a block remembers the `IMalloc` that produced it,
/// so `Free` / `Realloc` always return it there, no matter which backend is installed later.
/// `BlockSize` is the whole block the backend handed back (header + alignment padding + request),
/// which is what `GetTotalAllocSize` reports without having to reconstruct the layout.
struct alignas(16) FAllocHeader
{
	std::uint64_t Magic         = 0;       // KAllocHeaderMagic while live, 0 once released
	void*         RawBlock      = nullptr; // exactly what Owner->Malloc returned
	IMalloc*      Owner         = nullptr; // backend that must receive RawBlock back
	std::size_t   RequestedSize = 0;       // bytes the caller asked for (never 0)
	std::size_t   BlockSize     = 0;       // whole backend block, header + padding + request
	std::uint32_t Alignment     = 0;       // normalised power-of-two alignment (<= 1 MiB, see below)
	EMemoryTag    Tag           = EMemoryTag::Untagged;
};

static_assert(sizeof(FAllocHeader) % alignof(std::max_align_t) == 0,
	"The allocation header must be a whole number of max-align units so a max-aligned user pointer "
	"leaves the header itself correctly aligned");
static_assert(alignof(FAllocHeader) >= 8, "The allocation header must stay 8-byte addressable");

// ── Statistics storage ──────────────────────────────────────────────────────────────────────────
//
// Plain namespace-scope `std::uint64_t` arrays: static zero-initialisation is guaranteed before ANY
// dynamic initialiser in ANY module runs, and there is no constructor to get wrong. Concurrency comes
// from `std::atomic_ref`, which needs no initialisation and no lock. This is why `FMemory::Malloc` is
// safe from another DLL's static initialiser and why it can never recurse into `operator new`.
std::uint64_t GTagCurrent[KTagCount];
std::uint64_t GTagPeak[KTagCount];
std::uint64_t GTagAllocCount[KTagCount];
std::uint64_t GTagFreeCount[KTagCount];
std::uint64_t GTotalCurrent;
std::uint64_t GTotalPeak;
std::uint64_t GTotalAllocCount;
std::uint64_t GTotalFreeCount;

// Backend pointer: `nullptr` means "the built-in OS backend", which keeps this object free of any
// dynamic initialisation (a `static IMalloc*` initialised from a function call would not be).
std::atomic<IMalloc*> GAllocator{ nullptr };

// Tag for the CALLING thread. Constant-initialised, one instance per thread, no allocation.
thread_local EMemoryTag GCurrentTag = EMemoryTag::Untagged;

using FByteRef = std::atomic_ref<std::uint64_t>;

[[nodiscard]] constexpr std::size_t TagIndex(EMemoryTag Tag) noexcept
{
	const std::size_t Raw = static_cast<std::size_t>(Tag);
	return (Raw < KTagCount) ? Raw : 0;
}

/// @brief Raises `Alignment` to at least `FMemory::KDefaultAlignment` and to a power of two.
[[nodiscard]] std::size_t NormalizeAlignment(std::size_t Alignment) noexcept
{
	constexpr std::size_t KMaxAlignment = std::size_t(1) << 20;
	std::size_t           Result        = FMemory::KDefaultAlignment;
	while (Result < Alignment && Result < KMaxAlignment)
	{
		Result <<= 1;
	}
	return Result;
}

/// @brief The built-in backend: the OS aligned allocator, and nothing else.
///
/// It deliberately never calls `new`/`malloc`'s C++ wrapper: every `operator new` in the process
/// forwards into `FMemory`, so a single allocation here would be infinite recursion.
class FSystemMalloc final : public IMalloc
{
public:
	[[nodiscard]] void* Malloc(std::size_t Size, std::size_t Alignment) noexcept override
	{
		if (Size == 0)
		{
			Size = 1;
		}
		if (Alignment < FMemory::KDefaultAlignment)
		{
			Alignment = FMemory::KDefaultAlignment;
		}
#if defined(_WIN32)
		return _aligned_malloc(Size, Alignment);
#else
		void* Block = nullptr;
		if (posix_memalign(&Block, Alignment, Size) != 0)
		{
			return nullptr;
		}
		return Block;
#endif
	}

	void Free(void* Ptr) noexcept override
	{
#if defined(_WIN32)
		_aligned_free(Ptr);
#else
		std::free(Ptr);
#endif
	}

	[[nodiscard]] const char* GetName() const noexcept override { return "System"; }
};

/// @brief Constructed on FIRST USE, so a `Malloc` from another module's static initialiser never
///        touches an uninitialised vtable. Function-local statics use no heap and no `operator new`.
[[nodiscard]] IMalloc* DefaultAllocator() noexcept
{
	static FSystemMalloc Instance;
	return &Instance;
}

[[nodiscard]] IMalloc* CurrentAllocator() noexcept
{
	IMalloc* Installed = GAllocator.load(std::memory_order_acquire);
	return (Installed != nullptr) ? Installed : DefaultAllocator();
}

/// @brief Recovers the header in front of a user pointer (no validation).
[[nodiscard]] FAllocHeader* HeaderOf(const void* Ptr) noexcept
{
	return reinterpret_cast<FAllocHeader*>(
		const_cast<std::uint8_t*>(static_cast<const std::uint8_t*>(Ptr)) - sizeof(FAllocHeader));
}

/// @brief Header for a pointer this allocator recognises, or `nullptr` (never dereferences garbage).
[[nodiscard]] FAllocHeader* ValidHeaderOf(const void* Ptr) noexcept
{
	if (Ptr == nullptr)
	{
		return nullptr;
	}
	FAllocHeader* Header = HeaderOf(Ptr);
	return (Header->Magic == KAllocHeaderMagic) ? Header : nullptr;
}

#if MAHO_WITH_STATS

void RecordAllocation(EMemoryTag Tag, std::uint64_t Bytes) noexcept
{
	const std::size_t Index = TagIndex(Tag);

	{
		FByteRef Current(GTagCurrent[Index]);
		const std::uint64_t Now = Current.fetch_add(Bytes, std::memory_order_relaxed) + Bytes;
		FByteRef           Peak(GTagPeak[Index]);
		std::uint64_t      Seen = Peak.load(std::memory_order_relaxed);
		while (Now > Seen && !Peak.compare_exchange_weak(Seen, Now, std::memory_order_relaxed))
		{
		}
	}

	FByteRef(GTagAllocCount[Index]).fetch_add(1, std::memory_order_relaxed);

	{
		FByteRef Current(GTotalCurrent);
		const std::uint64_t Now = Current.fetch_add(Bytes, std::memory_order_relaxed) + Bytes;
		FByteRef           Peak(GTotalPeak);
		std::uint64_t      Seen = Peak.load(std::memory_order_relaxed);
		while (Now > Seen && !Peak.compare_exchange_weak(Seen, Now, std::memory_order_relaxed))
		{
		}
	}

	FByteRef(GTotalAllocCount).fetch_add(1, std::memory_order_relaxed);
}

void RecordRelease(EMemoryTag Tag, std::uint64_t Bytes) noexcept
{
	const std::size_t Index = TagIndex(Tag);
	FByteRef(GTagCurrent[Index]).fetch_sub(Bytes, std::memory_order_relaxed);
	FByteRef(GTagFreeCount[Index]).fetch_add(1, std::memory_order_relaxed);
	FByteRef(GTotalCurrent).fetch_sub(Bytes, std::memory_order_relaxed);
	FByteRef(GTotalFreeCount).fetch_add(1, std::memory_order_relaxed);
}

#endif // MAHO_WITH_STATS

} // namespace

void* FMemory::Malloc(std::size_t Size, std::size_t Alignment) noexcept
{
	const std::size_t Normalized = NormalizeAlignment(Alignment);
	const std::size_t Requested  = (Size == 0) ? 1 : Size;

	// Slack of one full alignment unit guarantees `RawBlock + sizeof(header)` can always be rounded
	// up to the requested power-of-two boundary without running past the end of the block.
	const std::size_t BlockSize = Requested + Normalized + sizeof(FAllocHeader);

	IMalloc* Owner = CurrentAllocator();
	void*    Raw   = Owner->Malloc(BlockSize, Normalized);
	if (Raw == nullptr)
	{
		return nullptr;
	}

	const auto RawAddress = reinterpret_cast<std::uintptr_t>(Raw);
	const auto UserAddress =
		(RawAddress + sizeof(FAllocHeader) + (Normalized - 1)) & ~static_cast<std::uintptr_t>(Normalized - 1);

	FAllocHeader* Header = reinterpret_cast<FAllocHeader*>(UserAddress - sizeof(FAllocHeader));
	Header->Magic         = KAllocHeaderMagic;
	Header->RawBlock      = Raw;
	Header->Owner         = Owner;
	Header->RequestedSize = Requested;
	Header->BlockSize     = BlockSize;
	Header->Alignment     = static_cast<std::uint32_t>(Normalized);
	Header->Tag           = GetCurrentTag();

#if MAHO_WITH_STATS
	RecordAllocation(Header->Tag, static_cast<std::uint64_t>(Requested));
#endif

	return reinterpret_cast<void*>(UserAddress);
}

void FMemory::Free(void* Ptr) noexcept
{
	if (Ptr == nullptr)
	{
		return;
	}

	FAllocHeader* Header = HeaderOf(Ptr);
	if (Header->Magic != KAllocHeaderMagic)
	{
		// A double free, a pointer from another allocator, or heap corruption. Refuse to release:
		// handing a bogus RawBlock to a backend is what actually destroys the process.
		ReportError("FMemory::Free: block has no valid allocation header (double free or foreign pointer)");
		return;
	}

	const EMemoryTag  Tag       = Header->Tag;
	IMalloc*          Owner     = Header->Owner;
	void*             Raw       = Header->RawBlock;
	const std::size_t Requested = Header->RequestedSize;

	// Written before the backend releases the block so a double free cannot see a live magic.
	Header->Magic         = 0;
	Header->Owner         = nullptr;
	Header->RequestedSize = 0;

#if MAHO_WITH_STATS
	RecordRelease(Tag, static_cast<std::uint64_t>(Requested));
#else
	// Shipping compiles the accounting out (zero-overhead hot path), which must not turn these into
	// "initialised but unreferenced" warnings -- the values are part of the release, just not counted.
	(void)Tag;
	(void)Requested;
#endif

	Owner->Free(Raw);
}

void* FMemory::Realloc(void* Ptr, std::size_t NewSize, std::size_t Alignment) noexcept
{
	if (Ptr == nullptr)
	{
		return Malloc(NewSize, Alignment);
	}
	if (NewSize == 0)
	{
		Free(Ptr);
		return nullptr;
	}

	FAllocHeader* Header = ValidHeaderOf(Ptr);
	if (Header == nullptr)
	{
		ReportError("FMemory::Realloc: block has no valid allocation header (foreign pointer)");
		return nullptr;
	}

	const std::size_t OldSize       = Header->RequestedSize;
	const std::size_t UseAlignment  = (Alignment == 0) ? Header->Alignment : Alignment;
	const EMemoryTag  PreservedTag  = Header->Tag;

	// Preserve the ORIGINAL tag: moving bytes between tags would make both tags' live byte counts
	// permanently wrong, and the caller never asked for a re-tag.
	void* NewPtr = nullptr;
	{
		FScopedMemoryTag Scope(PreservedTag);
		NewPtr = Malloc(NewSize, UseAlignment);
	}
	if (NewPtr == nullptr)
	{
		// The contract of `Realloc` is that the original block survives a failure.
		return nullptr;
	}

	std::memcpy(NewPtr, Ptr, (OldSize < NewSize) ? OldSize : NewSize);
	Free(Ptr);
	return NewPtr;
}

std::size_t FMemory::GetAllocSize(const void* Ptr) noexcept
{
	const FAllocHeader* Header = ValidHeaderOf(Ptr);
	return (Header != nullptr) ? Header->RequestedSize : 0;
}

std::size_t FMemory::GetTotalAllocSize(const void* Ptr) noexcept
{
	const FAllocHeader* Header = ValidHeaderOf(Ptr);
	return (Header != nullptr) ? (Header->BlockSize - sizeof(FAllocHeader)) : 0;
}

EMemoryTag FMemory::GetCurrentTag() noexcept
{
	return GCurrentTag;
}

EMemoryTag FMemory::SetCurrentTag(EMemoryTag Tag) noexcept
{
	const EMemoryTag Previous = GCurrentTag;
	GCurrentTag               = Tag;
	return Previous;
}

FMemorySnapshot FMemory::CaptureSnapshot() noexcept
{
	FMemorySnapshot Snapshot;
#if MAHO_WITH_STATS
	for (std::size_t Index = 0; Index < KTagCount; ++Index)
	{
		FMemoryTagStats& Stats = Snapshot.Tags[Index];
		Stats.CurrentBytes     = FByteRef(GTagCurrent[Index]).load(std::memory_order_relaxed);
		Stats.PeakBytes        = FByteRef(GTagPeak[Index]).load(std::memory_order_relaxed);
		Stats.AllocCount       = FByteRef(GTagAllocCount[Index]).load(std::memory_order_relaxed);
		Stats.FreeCount        = FByteRef(GTagFreeCount[Index]).load(std::memory_order_relaxed);
	}
	Snapshot.TotalCurrentBytes = FByteRef(GTotalCurrent).load(std::memory_order_relaxed);
	Snapshot.TotalPeakBytes    = FByteRef(GTotalPeak).load(std::memory_order_relaxed);
	Snapshot.TotalAllocCount   = FByteRef(GTotalAllocCount).load(std::memory_order_relaxed);
	Snapshot.TotalFreeCount    = FByteRef(GTotalFreeCount).load(std::memory_order_relaxed);
#endif
	return Snapshot;
}

const char* FMemory::GetTagName(EMemoryTag Tag) noexcept
{
	static constexpr const char* KNames[KTagCount] = {
		"Untagged",
		"Core",
		"Runtime",
		"ECS",
		"Asset",
		"Render",
		"RHI",
		"UI",
		"Script",
		"VFS",
		"Reflect",
		"Archive",
		"Editor",
		"FrameArena",
		"Pool",
	};
	const std::size_t Index = static_cast<std::size_t>(Tag);
	return (Index < KTagCount) ? KNames[Index] : "Invalid";
}

IMalloc* FMemory::SetAllocator(IMalloc* NewAllocator) noexcept
{
	IMalloc* Previous = CurrentAllocator();
	GAllocator.store(NewAllocator, std::memory_order_release);
	return Previous;
}

IMalloc* FMemory::GetAllocator() noexcept
{
	return CurrentAllocator();
}

} // namespace Maho