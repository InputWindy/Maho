#include <Core/Memory/FrameArena.h>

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

} // namespace

FFrameArena::FFrameArena(std::size_t InPageSize) noexcept
{
	PageSize = (InPageSize == 0) ? KDefaultPageSize : MaxOf(InPageSize, KMinAlignment);
}

FFrameArena::~FFrameArena()
{
	ReleaseAll();
}

bool FFrameArena::AppendPage(std::size_t MinPayload) noexcept
{
	// Every page is one `FMemory` block: header, then the bump-allocated payload. A payload is always
	// at least `PageSize` so ordinary frames never spill, and always at least `MinPayload` so a single
	// oversized request gets a page of its own instead of failing.
	const std::size_t Capacity = MaxOf(PageSize, MinPayload);

	// Pages are accounted under `EMemoryTag::FrameArena` regardless of what the CALLER's scope says: a
	// page is arena infrastructure (it outlives the frame that happened to map it), so it must never be
	// charged to, say, `Asset` just because an asset loader needed scratch first.
	void* Raw = nullptr;
	{
		const FScopedMemoryTag Scope(EMemoryTag::FrameArena);
		Raw = FMemory::Malloc(KPageHeaderSize + Capacity);
	}
	if (Raw == nullptr)
	{
		ReportError("FFrameArena: could not map a page");
		return false;
	}

	FPage* Page    = ::new (Raw) FPage();
	Page->Next     = nullptr;
	Page->Capacity = Capacity;

	if (Head == nullptr)
	{
		Head = Page;
	}
	else
	{
		Tail->Next = Page;
	}
	Tail = Page;
	++PageCount;
	TotalCapacity += Capacity;
	return true;
}

void* FFrameArena::Allocate(std::size_t Size, std::size_t Alignment) noexcept
{
	if (Size == 0)
	{
		Size = 1;
	}

	if (Alignment < KMinAlignment)
	{
		Alignment = KMinAlignment;
	}
	// Padding can reach ANY boundary, but the masking trick that finds it needs a power of two.
	{
		constexpr std::size_t KMaxAlignment = std::size_t(1) << 20;
		std::size_t           PowerOfTwo    = KMinAlignment;
		while (PowerOfTwo < Alignment && PowerOfTwo < KMaxAlignment)
		{
			PowerOfTwo <<= 1;
		}
		Alignment = PowerOfTwo;
	}

	if (Current == nullptr)
	{
		if (!AppendPage(Size + Alignment))
		{
			return nullptr;
		}
		Current = Head;
		Offset  = 0;
	}

	for (;;)
	{
		std::uint8_t* const Base = DataOf(Current);
		const auto          Address = reinterpret_cast<std::uintptr_t>(Base + Offset);
		const auto          Aligned = (Address + (Alignment - 1)) & ~static_cast<std::uintptr_t>(Alignment - 1);
		const std::size_t   Padding = static_cast<std::size_t>(Aligned - Address);

		if (Offset + Padding + Size <= Current->Capacity)
		{
			Offset += Padding + Size;
			BytesUsed += Padding + Size;
			++AllocationCount;
			return reinterpret_cast<void*>(Aligned);
		}

		if (Current->Next != nullptr)
		{
			Current = Current->Next;
			Offset  = 0;
			continue;
		}

		// The tail page cannot serve this request: map a page at least as large as the request so the
		// next frame reuses it instead of mapping again.
		if (!AppendPage(Size + Alignment))
		{
			return nullptr;
		}
		Current = Tail;
		Offset  = 0;
	}
}

void FFrameArena::Reset() noexcept
{
	// The true O(1) rewind: pages keep their payload and their order, so the next frame walks exactly
	// the same page sequence and performs no system allocation.
	Current         = Head;
	Offset          = 0;
	BytesUsed       = 0;
	AllocationCount = 0;
}

void FFrameArena::ReleaseAll() noexcept
{
	FPage* Page = Head;
	while (Page != nullptr)
	{
		FPage* const Next = Page->Next;
		FMemory::Free(Page);
		Page = Next;
	}

	Head            = nullptr;
	Tail            = nullptr;
	Current         = nullptr;
	Offset          = 0;
	TotalCapacity   = 0;
	BytesUsed       = 0;
	AllocationCount = 0;
	PageCount       = 0;
}

} // namespace Maho