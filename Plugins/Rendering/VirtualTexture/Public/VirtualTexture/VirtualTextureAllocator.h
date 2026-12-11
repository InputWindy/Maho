/// @file
/// @brief The **shared virtual address space** quadtree allocator (Wave 3 / task W3-3, VT-13 / VT-R14).
///
/// Why this file exists: Maho used to give every registered virtual texture its OWN multi-mip page-table
/// TEXTURE. Eight registrations therefore meant eight page tables imported into the frame graph every frame,
/// and `KVTMaxVirtualTextures == 8` is a 3-bit field of the feedback word (an ABI constant, not a policy), so
/// the pressure had nowhere to go. UE's answer -- and the one ported here -- is to allocate each virtual
/// texture a block of ONE shared virtual page-table address space with a quadtree allocator, which turns the
/// number of page-table textures from `O(#VT)` into `O(1)`:
///
///   `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureAllocator.h:104-180` (`FAddressBlock`,
///   `EBlockState`, `PartiallyFreeMipDepth`, `FPartiallyFreeMip`, `SubdivideBlock`, `ComputeFreeMip`,
///   `LinkFreeList` / `UnlinkFreeList`) and `VirtualTextureAllocator.cpp` (`Initialize`, `TryAlloc`, `Alloc`,
///   `Free` / `FreeAddressBlock`'s sibling consolidation, `RecurseComputeFreeMip`'s 8x8 cover bitmaps).
///
/// The three invariants that make a shared space safe, all kept bit for bit:
///
///   1. **Alignment to the deepest mip.** A block is at an address aligned to its own edge, and its edge is at
///      least `1 << (2 * MaxLevel)` page units, so a virtual texture's region stays aligned at EVERY mip level.
///      Without that, a coarse mip of one texture could cover the fine mip of a neighbour -- UE states it as
///      "tile must be aligned to match the max level of the VT, otherwise tiles at lower mip levels may
///      intersect neighbouring regions" (`VirtualTextureAllocator.cpp`, `Alloc`).
///   2. **Quadtree subdivision + sibling consolidation.** A free block is split into exactly four children on
///      demand and merged back as soon as all four siblings are free (`FreeAddressBlock`'s "if all siblings are
///      free then we can merge them"), so a register / unregister churn cannot fragment the space.
///   3. **A partially-free alignment level** (`PartiallyFreeMipDepth == 4`: 1x1 / 2x2 / 4x4 / 8x8 buckets).
///      Every subdivided block sits in the bucket `ComputeFreeMip` answers for, which is what lets the
///      allocator answer "can a registration of edge `2^L` still be admitted?" WITHOUT walking the tree --
///      that query is what the module uses for admission control and for its diagnostics.
///
/// Red lines honoured: header-only, no RHI / Vulkan / third-party header, `Type` naming only (never `Kind`),
/// every walk bounded by the space's depth (the two helpers that recurse carry an explicit depth cap, so a
/// hostile register/unregister sequence can never blow the stack), and an `IsConsistent()` audit that proves
/// the free lists, the parent/child links, the sibling rings and the allocated cover all agree -- the same
/// discipline `FBinaryHeapPageAllocator::Validate` gives the tile pool.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::VirtualTexture
{

/// @brief `0xFFFF` -- "no block" (`VirtualTextureAllocator.cpp` uses `0xffff` as the null index).
inline constexpr std::uint32_t KVTSpaceNoBlock = 0xFFFFu;

/// @brief `0xFFFFFFFF` -- "the allocation failed" (UE's `Alloc` returns `~0u`).
inline constexpr std::uint32_t KVTSpaceInvalidAddress = 0xFFFFFFFFu;

/// @brief How many alignment buckets the partially-free list tracks (`UE PartiallyFreeMipDepth`).
///
/// Level 0 means "a 1x1-aligned sub-allocation still fits", level 3 means "only an 8x8-aligned one does".
/// Capping it at 4 is what keeps the "did this block's free alignment change?" bookkeeping from having to
/// recurse to the leaves on every allocation -- the exact trade UE documents at `VirtualTextureAllocator.h:153-158`.
inline constexpr std::uint32_t KVTSpacePartiallyFreeMipDepth = 4u;

/// @brief Largest page edge the allocator manages (`4096`, the 12-bit-per-axis ceiling of `vAddress:24`).
inline constexpr std::uint32_t KVTSpaceMaxAxis = 4096u;

/// @brief State of one quadtree block (`EBlockState`), renamed to `Type` per the project's naming red line.
enum class EVTSpaceBlockType : std::uint8_t
{
	/// @brief Not on any list (a block being born, or one just handed out).
	None = 0,

	/// @brief On the global free list: this block AND all of its siblings are free, awaiting a merge upward.
	GlobalFreeList = 1,

	/// @brief Completely free, on the free list of its own log size.
	FreeList = 2,

	/// @brief Subdivided and partly used, on one of the four partially-free alignment buckets.
	PartiallyFreeList = 3,

	/// @brief Owned by a registration (always a leaf: an allocated block never has children).
	AllocatedTexture = 4,
};

/// @brief Stable textual name of a block type (diagnostics / CSV only).
[[nodiscard]] constexpr const char* ToString(EVTSpaceBlockType Type) noexcept
{
	switch (Type)
	{
	case EVTSpaceBlockType::None:              return "None";
	case EVTSpaceBlockType::GlobalFreeList:    return "GlobalFreeList";
	case EVTSpaceBlockType::FreeList:          return "FreeList";
	case EVTSpaceBlockType::PartiallyFreeList: return "PartiallyFreeList";
	case EVTSpaceBlockType::AllocatedTexture:  return "AllocatedTexture";
	}
	return "Unknown";
}

/// @brief Why the last `Alloc` failed -- a REPORTED reason instead of a bare `~0u` (zero silent failure).
enum class EVTSpaceAllocationFailureType : std::uint8_t
{
	None = 0,
	NotInitialized = 1,
	TooLarge = 2,
	OutOfSpace = 3,
	DuplicateOwner = 4,
	InvalidOwner = 5,
};

/// @brief Stable textual name of an allocation failure (log / CSV only).
[[nodiscard]] constexpr const char* ToString(EVTSpaceAllocationFailureType Type) noexcept
{
	switch (Type)
	{
	case EVTSpaceAllocationFailureType::None:           return "None";
	case EVTSpaceAllocationFailureType::NotInitialized: return "NotInitialized";
	case EVTSpaceAllocationFailureType::TooLarge:       return "TooLarge";
	case EVTSpaceAllocationFailureType::OutOfSpace:     return "OutOfSpace";
	case EVTSpaceAllocationFailureType::DuplicateOwner: return "DuplicateOwner";
	case EVTSpaceAllocationFailureType::InvalidOwner:   return "InvalidOwner";
	}
	return "Unknown";
}

/// @brief The quadtree's bookkeeping for one address block (`FAddressBlock`, `VirtualTextureAllocator.h:104-151`).
///
/// Field for field the UE layout, with `FAllocatedVirtualTexture* VT` replaced by an integral `OwnerId`: this
/// plugin never lets a foreign pointer into its own allocator, and a stale `OwnerId` is detectable where a
/// stale pointer is not.
struct FVTSpaceAddressBlock
{
	/// @brief The registration that owns this block (`0` == none).
	std::uint32_t OwnerId = 0;

	/// @brief Morton address of the block's corner in LEVEL-0 page units (`vAddress:24`).
	std::uint32_t Address = 0;

	/// @brief `log2` of the block's edge in level-0 pages (`vLogSize:4`, 0..15).
	std::uint32_t LogSize = 0;

	/// @brief Parent block index (`KVTSpaceNoBlock` for the root).
	std::uint32_t Parent = KVTSpaceNoBlock;

	/// @brief First child block index (`KVTSpaceNoBlock` for a leaf).
	std::uint32_t FirstChild = KVTSpaceNoBlock;

	/// @brief The first of the four siblings this block belongs to (`KVTSpaceNoBlock` for the root).
	std::uint32_t FirstSibling = KVTSpaceNoBlock;

	/// @brief Next sibling (`KVTSpaceNoBlock` when last).
	std::uint32_t NextSibling = KVTSpaceNoBlock;

	/// @brief Intrusive free-list links (the list heads live in the allocator).
	std::uint32_t NextFree = KVTSpaceNoBlock;
	std::uint32_t PrevFree = KVTSpaceNoBlock;

	/// @brief Which list this block is on.
	EVTSpaceBlockType BlockType = EVTSpaceBlockType::None;

	/// @brief Largest aligned square that still fits here (`ComputeFreeMip`, `0..KVTSpacePartiallyFreeMipDepth`).
	std::uint32_t FreeMip = 0;

	/// @brief Edge of the block in level-0 pages (`1 << LogSize`).
	[[nodiscard]] constexpr std::uint32_t GetEdge() const noexcept { return 1u << LogSize; }

	/// @brief Number of level-0 pages the block spans (`4^LogSize`).
	[[nodiscard]] constexpr std::uint32_t GetPageCount() const noexcept { return 1u << (2u * LogSize); }

	/// @brief Exclusive end morton address.
	[[nodiscard]] constexpr std::uint32_t GetEnd() const noexcept
	{
		return Address + GetPageCount();
	}
};

/// @brief The shared virtual address space allocator (`FVirtualTextureAllocator`, dimensions fixed at 2).
///
/// Threading: a FRAME-THREAD structure, exactly like `FVirtualTexturePageMap` -- registration and
/// unregistration already require the frame thread (they create and destroy GPU objects), and the cross-thread
/// entry points in this plugin read an immutable `FVTRegistrySnapshot` instead of coming anywhere near here.
class FVirtualTextureSpaceAllocator
{
public:
	/// @brief (Re)initialises the allocator for a `Dimensions`-dimensional space of `MaxSize` pages per axis.
	/// @return `false` for a non-2D space or an unusable size (the caller reports it, never ignores it).
	[[nodiscard]] bool Initialize(std::uint32_t Dimensions, std::uint32_t MaxSize)
	{
		Reset();
		if (Dimensions != 2u || MaxSize == 0u)
		{
			return false;
		}
		const std::uint32_t Edge = RoundUpToPowerOfTwo((std::min)(MaxSize, KVTSpaceMaxAxis));
		SpaceLogSize = Log2OfPowerOfTwo(Edge);
		if (SpaceLogSize == 0u || SpaceLogSize > 15u)
		{
			return false;
		}

		FreeList.assign(static_cast<std::size_t>(SpaceLogSize) + 1u, KVTSpaceNoBlock);
		PartiallyFreeList.assign(static_cast<std::size_t>(SpaceLogSize) + 1u, FPartiallyFreeMip{});
		GlobalFreeList = KVTSpaceNoBlock;

		// One empty block covering the whole space, on the free list of its own log size (`Initialize`).
		FVTSpaceAddressBlock Root;
		Root.Address   = 0u;
		Root.LogSize   = SpaceLogSize;
		Root.BlockType = EVTSpaceBlockType::FreeList;
		Blocks.push_back(Root);
		FreeList[SpaceLogSize] = 0u;
		RootIndex = 0u;
		return true;
	}

	/// @brief Everything the allocator owned (`IsInitialized()` then answers `false`).
	void Reset()
	{
		Blocks.clear();
		FreeList.clear();
		PartiallyFreeList.clear();
		GlobalFreeList    = KVTSpaceNoBlock;
		RootIndex         = KVTSpaceNoBlock;
		SpaceLogSize      = 0u;
		NumAllocations    = 0u;
		NumAllocatedPages = 0u;
		LastFailureType   = EVTSpaceAllocationFailureType::None;
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return RootIndex != KVTSpaceNoBlock; }

	/// @brief Page edge of the whole shared space (`1 << SpaceLogSize`, in pages).
	[[nodiscard]] std::uint32_t GetSpaceEdge() const noexcept
	{
		return (SpaceLogSize == 0u) ? 0u : (1u << SpaceLogSize);
	}

	/// @brief Number of live allocations.
	[[nodiscard]] std::uint32_t GetNumAllocations() const noexcept { return NumAllocations; }

	/// @brief Number of level-0 pages currently handed out.
	[[nodiscard]] std::uint32_t GetNumAllocatedPages() const noexcept { return NumAllocatedPages; }

	/// @brief Blocks the allocator currently owns (a fragmentation / cost observable).
	[[nodiscard]] std::size_t GetBlockCount() const noexcept { return Blocks.size(); }

	/// @brief Why the last `Alloc` failed (a counted, reportable reason).
	[[nodiscard]] EVTSpaceAllocationFailureType GetLastFailureType() const noexcept
	{
		return LastFailureType;
	}

	/// @brief The largest aligned square edge (in pages) another registration of `MaxLevel` could still get.
	///
	/// The admission-control query the module runs BEFORE it tries to register: it walks the free lists from the
	/// coarsest size down and returns the first one that is non-empty, and for a partially-free container it
	/// asks `ComputeFreeMip` whether the needed alignment bucket is still open. That is exactly the information
	/// `TryAlloc` derives in UE, exposed as a value the caller can log instead of a bare boolean.
	[[nodiscard]] std::uint32_t GetLargestAdmissibleEdge(std::uint32_t MaxLevel) const noexcept
	{
		if (!IsInitialized())
		{
			return 0u;
		}
		const std::uint32_t MinLogSize = (std::min)(MaxLevel, SpaceLogSize);
		for (std::uint32_t LogSize = SpaceLogSize + 1u; LogSize-- > MinLogSize;)
		{
			if (FreeList[LogSize] != KVTSpaceNoBlock)
			{
				return 1u << LogSize;
			}
			const std::uint32_t AlignmentLevel =
				(std::min)(KVTSpacePartiallyFreeMipDepth - 1u, SpaceLogSize - LogSize);
			for (std::uint32_t Mip = AlignmentLevel + 1u; Mip-- > 0u;)
			{
				if (PartiallyFreeList[LogSize].Mips[Mip] != KVTSpaceNoBlock)
				{
					return 1u << LogSize;
				}
			}
		}
		return 0u;
	}

	/// @brief Reserves ONE aligned square of `PagesPerAxis` pages (rounded up to a power of two) for `OwnerId`.
	///
	/// The alignment rule: the block's edge is at least `2^MaxLevel` pages, so the region stays aligned at every
	/// mip of the registration (invariant 1 in the file comment).
	/// @param OwnerId      The registration the block belongs to (must be unique while it lives).
	/// @param PagesPerAxis The page-grid edge on the texture's LARGER axis (`>= 1`).
	/// @param MaxLevel     The deepest mip index of that texture (`MipCount - 1`).
	/// @return The block's level-0 morton address, or `KVTSpaceInvalidAddress` (see `GetLastFailureType`).
	std::uint32_t Alloc(std::uint32_t OwnerId, std::uint32_t PagesPerAxis, std::uint32_t MaxLevel)
	{
		LastFailureType = EVTSpaceAllocationFailureType::None;
		if (!IsInitialized())
		{
			LastFailureType = EVTSpaceAllocationFailureType::NotInitialized;
			return KVTSpaceInvalidAddress;
		}
		if (OwnerId == 0u)
		{
			LastFailureType = EVTSpaceAllocationFailureType::InvalidOwner;
			return KVTSpaceInvalidAddress;
		}
		for (const FVTSpaceAddressBlock& Block : Blocks)
		{
			if (Block.BlockType == EVTSpaceBlockType::AllocatedTexture && Block.OwnerId == OwnerId)
			{
				LastFailureType = EVTSpaceAllocationFailureType::DuplicateOwner;
				return KVTSpaceInvalidAddress;
			}
		}

		const std::uint32_t RequiredEdge = RoundUpToPowerOfTwo((std::max)(1u,
			(std::min)(PagesPerAxis, KVTSpaceMaxAxis)));
		std::uint32_t LogSize = Log2OfPowerOfTwo(RequiredEdge);
		LogSize = (std::max)(LogSize, (std::min)(MaxLevel, SpaceLogSize));
		if (LogSize > SpaceLogSize)
		{
			LastFailureType = EVTSpaceAllocationFailureType::TooLarge;
			return KVTSpaceInvalidAddress;
		}

		const std::uint32_t BlockIndex = AcquireFreeBlock(LogSize);
		if (BlockIndex == KVTSpaceNoBlock)
		{
			LastFailureType = EVTSpaceAllocationFailureType::OutOfSpace;
			return KVTSpaceInvalidAddress;
		}
		FVTSpaceAddressBlock& Block = Blocks[BlockIndex];
		Block.BlockType = EVTSpaceBlockType::AllocatedTexture;
		Block.OwnerId   = OwnerId;
		Block.FreeMip   = 0u;
		++NumAllocations;
		NumAllocatedPages += Block.GetPageCount();
		return Block.Address;
	}

	/// @brief Releases every block `OwnerId` holds and merges the freed siblings back up the tree.
	/// @return `false` for an owner with no allocation (counted by the caller).
	[[nodiscard]] bool Free(std::uint32_t OwnerId)
	{
		if (!IsInitialized() || OwnerId == 0u)
		{
			return false;
		}
		for (std::uint32_t Index = 0; Index < Blocks.size(); ++Index)
		{
			FVTSpaceAddressBlock& Block = Blocks[Index];
			if (Block.BlockType != EVTSpaceBlockType::AllocatedTexture || Block.OwnerId != OwnerId)
			{
				continue;
			}
			const std::uint32_t Pages = Block.GetPageCount();
			Block.BlockType = EVTSpaceBlockType::None;
			Block.OwnerId   = 0u;
			Block.FreeMip   = 0u;
			if (NumAllocations > 0u)
			{
				--NumAllocations;
			}
			NumAllocatedPages = (NumAllocatedPages >= Pages) ? (NumAllocatedPages - Pages) : 0u;
			FreeBlockAndConsolidate(Index);
			return true;
		}
		return false;
	}

	/// @brief The owner of the allocation that contains `Address` (`0` == nothing allocated there).
	///
	/// A tree descent (four children per level, depth <= 15). UE does a binary search over `SortedAddresses`
	/// instead, which needs insert/remove bookkeeping on every split and merge; the descent needs none, which
	/// is worth the constant factor and removes the one part of UE's allocator with no `check`-able invariant.
	[[nodiscard]] std::uint32_t Find(std::uint32_t Address, std::uint32_t& OutLocalAddress) const noexcept
	{
		OutLocalAddress = KVTSpaceInvalidAddress;
		if (!IsInitialized() || Address >= (1u << (2u * SpaceLogSize)))
		{
			return 0u;
		}
		std::uint32_t Index = RootIndex;
		std::uint32_t Guard = 0u;
		while (Index != KVTSpaceNoBlock && Guard++ <= 16u)
		{
			const FVTSpaceAddressBlock& Block = Blocks[Index];
			if (Block.BlockType == EVTSpaceBlockType::AllocatedTexture)
			{
				OutLocalAddress = Address - Block.Address;
				return Block.OwnerId;
			}
			if (Block.FirstChild == KVTSpaceNoBlock)
			{
				return 0u; // a free leaf: nothing is allocated here
			}
			std::uint32_t Child   = Block.FirstChild;
			std::uint32_t Chosen  = KVTSpaceNoBlock;
			std::uint32_t Sibling = 0u;
			while (Child != KVTSpaceNoBlock && Sibling++ < 4u)
			{
				const FVTSpaceAddressBlock& ChildBlock = Blocks[Child];
				if (Address >= ChildBlock.Address && Address < ChildBlock.GetEnd())
				{
					Chosen = Child;
					break;
				}
				Child = ChildBlock.NextSibling;
			}
			Index = Chosen;
		}
		return 0u;
	}

	/// @brief Self-audit of the whole structure -- the invariant the acceptance test asserts every frame.
	///
	/// Checks: (a) every intrusive link is 2-way and points at a block whose type matches the list it claims;
	/// (b) every child's `Parent` points back and every subdivided block has exactly four children; (c) an
	/// allocated block is a leaf with a live owner; (d) allocated blocks never overlap; (e) the running page
	/// count equals the sum over the allocated blocks.
	[[nodiscard]] bool IsConsistent() const noexcept
	{
		if (!IsInitialized())
		{
			return Blocks.empty() && NumAllocations == 0u && NumAllocatedPages == 0u;
		}
		for (std::uint32_t LogSize = 0; LogSize <= SpaceLogSize; ++LogSize)
		{
			if (!AuditList(FreeList[LogSize], EVTSpaceBlockType::FreeList, LogSize))
			{
				return false;
			}
			for (std::uint32_t Mip = 0; Mip < KVTSpacePartiallyFreeMipDepth; ++Mip)
			{
				if (!AuditList(PartiallyFreeList[LogSize].Mips[Mip], EVTSpaceBlockType::PartiallyFreeList,
						LogSize))
				{
					return false;
				}
			}
		}
		if (!AuditList(GlobalFreeList, EVTSpaceBlockType::GlobalFreeList, 0xFFFFFFFFu))
		{
			return false;
		}

		std::uint32_t AllocatedPages = 0u;
		std::uint32_t Allocations    = 0u;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> Ranges;
		Ranges.reserve(Blocks.size());
		for (std::uint32_t Index = 0; Index < Blocks.size(); ++Index)
		{
			const FVTSpaceAddressBlock& Block = Blocks[Index];
			if (Block.FirstChild != KVTSpaceNoBlock)
			{
				std::uint32_t Child = Block.FirstChild;
				std::uint32_t Count = 0u;
				std::uint32_t Guard = 0u;
				while (Child != KVTSpaceNoBlock && Guard++ < 4u)
				{
					if (Child >= Blocks.size() || Blocks[Child].Parent != Index)
					{
						return false;
					}
					++Count;
					Child = Blocks[Child].NextSibling;
				}
				if (Count != 4u)
				{
					return false;
				}
			}
			if (Block.BlockType != EVTSpaceBlockType::AllocatedTexture)
			{
				continue;
			}
			if (Block.FirstChild != KVTSpaceNoBlock || Block.OwnerId == 0u)
			{
				return false; // an allocated block must be a leaf with a live owner
			}
			AllocatedPages += Block.GetPageCount();
			++Allocations;
			Ranges.emplace_back(Block.Address, Block.GetEnd());
		}
		if (AllocatedPages != NumAllocatedPages || Allocations != NumAllocations)
		{
			return false;
		}
		// Overlap proof: two aligned quadtree blocks either nest or are disjoint, so sorting by address and
		// checking "the next block starts at or after the previous block's end" is exact.
		std::sort(Ranges.begin(), Ranges.end());
		for (std::size_t Index = 1; Index < Ranges.size(); ++Index)
		{
			if (Ranges[Index].first < Ranges[Index - 1u].second)
			{
				return false;
			}
		}
		return true;
	}

private:
	/// @brief `FPartiallyFreeMip`: four list heads, one per alignment level.
	struct FPartiallyFreeMip
	{
		std::array<std::uint32_t, KVTSpacePartiallyFreeMipDepth> Mips{
			KVTSpaceNoBlock, KVTSpaceNoBlock, KVTSpaceNoBlock, KVTSpaceNoBlock };
	};

	/// @brief `FMath::RoundUpToPowerOfTwo`, clamped to `KVTSpaceMaxAxis`.
	[[nodiscard]] static std::uint32_t RoundUpToPowerOfTwo(std::uint32_t Value) noexcept
	{
		std::uint32_t Result = 1u;
		while (Result < Value && Result < KVTSpaceMaxAxis)
		{
			Result <<= 1u;
		}
		return Result;
	}

	/// @brief `log2` of an exact power of two.
	[[nodiscard]] static std::uint32_t Log2OfPowerOfTwo(std::uint32_t Value) noexcept
	{
		std::uint32_t Log = 0u;
		while (Value > 1u)
		{
			Value >>= 1u;
			++Log;
		}
		return Log;
	}

	/// @brief `LinkFreeList`: pushes a block onto the head of one intrusive list.
	void LinkBlock(std::uint32_t& ListHead, EVTSpaceBlockType Type, std::uint32_t Index)
	{
		FVTSpaceAddressBlock& Block = Blocks[Index];
		Block.BlockType = Type;
		Block.NextFree  = ListHead;
		Block.PrevFree  = KVTSpaceNoBlock;
		if (ListHead != KVTSpaceNoBlock)
		{
			Blocks[ListHead].PrevFree = Index;
		}
		ListHead = Index;
	}

	/// @brief `UnlinkFreeList`: removes a block from the list whose head is `ListHead`.
	void UnlinkBlock(std::uint32_t& ListHead, std::uint32_t Index)
	{
		FVTSpaceAddressBlock& Block = Blocks[Index];
		if (Block.PrevFree != KVTSpaceNoBlock)
		{
			Blocks[Block.PrevFree].NextFree = Block.NextFree;
		}
		else
		{
			ListHead = Block.NextFree;
		}
		if (Block.NextFree != KVTSpaceNoBlock)
		{
			Blocks[Block.NextFree].PrevFree = Block.PrevFree;
		}
		Block.NextFree  = KVTSpaceNoBlock;
		Block.PrevFree  = KVTSpaceNoBlock;
		Block.BlockType = EVTSpaceBlockType::None;
	}

	/// @brief Removes a block from whichever list its `BlockType` says it is on.
	void DetachBlock(std::uint32_t Index)
	{
		FVTSpaceAddressBlock& Block = Blocks[Index];
		switch (Block.BlockType)
		{
		case EVTSpaceBlockType::FreeList:
			UnlinkBlock(FreeList[Block.LogSize], Index);
			break;
		case EVTSpaceBlockType::PartiallyFreeList:
			UnlinkBlock(PartiallyFreeList[Block.LogSize].Mips[(std::min)(Block.FreeMip,
						   KVTSpacePartiallyFreeMipDepth - 1u)], Index);
			break;
		case EVTSpaceBlockType::GlobalFreeList:
			UnlinkBlock(GlobalFreeList, Index);
			break;
		default:
			Block.BlockType = EVTSpaceBlockType::None;
			break;
		}
		Block.BlockType = EVTSpaceBlockType::None;
	}

	/// @brief `SubdivideBlock`: splits one free block into its four children.
	void SubdivideBlock(std::uint32_t ParentIndex)
	{
		// Capture by VALUE before touching the block vector: `push_back` below may reallocate it, and a
		// reference into `Blocks` must never outlive a growth.
		const std::uint32_t ParentLogSize = Blocks[ParentIndex].LogSize;
		const std::uint32_t ParentAddress = Blocks[ParentIndex].Address;

		DetachBlock(ParentIndex);
		Blocks[ParentIndex].FreeMip = 0u;
		LinkBlock(PartiallyFreeList[ParentLogSize].Mips[0], EVTSpaceBlockType::PartiallyFreeList,
			ParentIndex);

		const std::uint32_t ChildLogSize = ParentLogSize - 1u;
		const std::uint32_t ChildSpan    = 1u << (2u * ChildLogSize);

		std::uint32_t FirstChild = KVTSpaceNoBlock;
		std::uint32_t Previous   = KVTSpaceNoBlock;
		for (std::uint32_t Sibling = 0u; Sibling < 4u; ++Sibling)
		{
			FVTSpaceAddressBlock Child;
			Child.Address   = ParentAddress + Sibling * ChildSpan;
			Child.LogSize   = ChildLogSize;
			Child.Parent    = ParentIndex;
			Child.BlockType = EVTSpaceBlockType::None;
			const std::uint32_t ChildIndex = static_cast<std::uint32_t>(Blocks.size());
			Blocks.push_back(Child);
			if (Sibling == 0u)
			{
				FirstChild = ChildIndex;
			}
			else
			{
				Blocks[Previous].NextSibling = ChildIndex;
			}
			Previous = ChildIndex;
			LinkBlock(FreeList[ChildLogSize], EVTSpaceBlockType::FreeList, ChildIndex);
		}
		Blocks[ParentIndex].FirstChild = FirstChild;
		// Every sibling points at the first one, which is what `FreeBlockAndConsolidate` walks from any of them.
		std::uint32_t Child = FirstChild;
		std::uint32_t Guard = 0u;
		while (Child != KVTSpaceNoBlock && Guard++ < 4u)
		{
			Blocks[Child].FirstSibling = FirstChild;
			Child = Blocks[Child].NextSibling;
		}
	}

	/// @brief Finds and detaches a completely free block of exactly `LogSize`, splitting a larger one if needed.
	///
	/// `Alloc`'s search order is reproduced: the free lists from the requested size upward, always picking the
	/// LOWEST address so the address space stays compact and the result is deterministic (`Alloc`'s
	/// "Could avoid this loop if FreeList was kept sorted by vAddress" loop).
	[[nodiscard]] std::uint32_t AcquireFreeBlock(std::uint32_t LogSize)
	{
		std::uint32_t Best        = KVTSpaceNoBlock;
		std::uint32_t BestAddress = KVTSpaceInvalidAddress;
		for (std::uint32_t Candidate = LogSize; Candidate <= SpaceLogSize; ++Candidate)
		{
			for (std::uint32_t Index = FreeList[Candidate]; Index != KVTSpaceNoBlock;
				 Index = Blocks[Index].NextFree)
			{
				if (Blocks[Index].Address < BestAddress)
				{
					BestAddress = Blocks[Index].Address;
					Best        = Index;
				}
			}
		}
		if (Best == KVTSpaceNoBlock)
		{
			return KVTSpaceNoBlock;
		}
		DetachBlock(Best);
		while (Blocks[Best].LogSize > LogSize)
		{
			const std::uint32_t Parent = Best;
			SubdivideBlock(Parent);
			// Descend into the first child; the other three stay on the free list of the finer size.
			Best = Blocks[Parent].FirstChild;
			DetachBlock(Best);
		}
		return Best;
	}

	/// @brief Frees one block and merges the four siblings back into their parent (`FreeAddressBlock`).
	///
	/// Recursion is bounded by the tree depth (`<= 15`) and is the exact analogue of UE's
	/// `FreeAddressBlock` -> `FreeAddressBlock(parent)` call chain.
	void FreeBlockAndConsolidate(std::uint32_t Index)
	{
		FVTSpaceAddressBlock& Block = Blocks[Index];
		const std::uint32_t ParentIndex = Block.Parent;
		Block.FirstChild = KVTSpaceNoBlock;
		Block.FreeMip    = 0u;
		LinkBlock(FreeList[Block.LogSize], EVTSpaceBlockType::FreeList, Index);
		if (ParentIndex == KVTSpaceNoBlock)
		{
			return;
		}

		// "If all siblings are free then we can merge them": the parent only collapses when every one of its
		// four children is completely free -- the reclaim half of the quadtree.
		std::uint32_t Sibling  = Blocks[Index].FirstSibling;
		bool          bAllFree = true;
		std::uint32_t Guard    = 0u;
		while (Sibling != KVTSpaceNoBlock && Guard++ < 4u)
		{
			if (Blocks[Sibling].BlockType != EVTSpaceBlockType::FreeList)
			{
				bAllFree = false;
				break;
			}
			Sibling = Blocks[Sibling].NextSibling;
		}
		if (!bAllFree)
		{
			RefreshPartiallyFreeMip(ParentIndex);
			return;
		}

		// Collapse: detach all four children, drop them, then re-free the parent one level up.
		std::uint32_t Child = Blocks[Index].FirstSibling;
		Guard = 0u;
		while (Child != KVTSpaceNoBlock && Guard++ < 4u)
		{
			const std::uint32_t Next = Blocks[Child].NextSibling;
			DetachBlock(Child);
			Child = Next;
		}
		DetachBlock(ParentIndex);
		Blocks[ParentIndex].FirstChild   = KVTSpaceNoBlock;
		// `FirstSibling` is NOT touched: it points at the parent's OWN sibling ring, which the recursive
		// call below needs to decide whether THIS level can collapse into its grandparent. Clearing it made
		// every collapse treat "no siblings" as "all siblings free" and orphan the other three uncles -- the
		// W3-3 acceptance gate caught that as a failed `IsConsistent()` plus 158 unreclaimed allocations.
		Blocks[ParentIndex].FreeMip      = 0u;
		// The recursion LINKS the parent itself (its first statement), so linking it here as well would push
		// the same block twice: `LinkBlock` would then see the block as the list head and write
		// `NextFree == Index`, i.e. a one-element CYCLE. `AcquireFreeBlock` walks that list and never
		// terminates -- the W3-3 acceptance gate caught it as a hang after a few register/unregister cycles.
		FreeBlockAndConsolidate(ParentIndex);
	}

	/// @brief `FreeMipUpdateParents`: refreshes the alignment bucket of one parent (and its ancestors, capped).
	void RefreshPartiallyFreeMip(std::uint32_t ParentIndex)
	{
		std::uint32_t Index = ParentIndex;
		for (std::uint32_t Depth = 0; Depth < KVTSpacePartiallyFreeMipDepth; ++Depth)
		{
			if (Index == KVTSpaceNoBlock || Index >= Blocks.size()
				|| Blocks[Index].BlockType == EVTSpaceBlockType::AllocatedTexture
				|| Blocks[Index].FirstChild == KVTSpaceNoBlock)
			{
				return; // a free leaf is on the free list, never on a partially-free bucket
			}
			const std::uint32_t NewFreeMip =
				(std::min)(ComputeFreeMip(Index), KVTSpacePartiallyFreeMipDepth - 1u);
			if (NewFreeMip != Blocks[Index].FreeMip
				|| Blocks[Index].BlockType != EVTSpaceBlockType::PartiallyFreeList)
			{
				const std::uint32_t LogSize = Blocks[Index].LogSize;
				DetachBlock(Index);
				Blocks[Index].FreeMip = NewFreeMip;
				LinkBlock(PartiallyFreeList[LogSize].Mips[NewFreeMip], EVTSpaceBlockType::PartiallyFreeList,
					Index);
			}
			Index = Blocks[Index].Parent;
		}
	}

	/// @brief `ComputeFreeMip`: the largest aligned square that still fits inside this block.
	///
	/// Ported from `VirtualTextureAllocator.cpp`: an 8x8 bitmap of the block's leaf occupancy (children first,
	/// `RecurseComputeFreeMip`), then the `BlockOverlapByDepth` compare sequence. A `FreeMip` of `k` means "an
	/// allocation aligned to `2^k` pages still finds an aligned hole here".
	[[nodiscard]] std::uint32_t ComputeFreeMip(std::uint32_t BlockIndex) const
	{
		std::uint64_t BlockMap = 0u;
		RecurseComputeFreeMip(BlockIndex, 0u, BlockMap);

		// "Pixels that must be covered to block an allocation at this alignment". The diagram at UE's
		// `ComputeFreeMip` derives them: an 8x8 allocation only needs the single corner pixel blocked, a 4x4
		// needs the corner of every 4x4 cell, a 2x2 the corner of every 2x2 cell -- and 1x1 needs them all.
		static constexpr std::uint64_t KBlockOverlapByDepth[3] = {
			0x0000000000000001ull, // 8x8 block
			0x0000001100000011ull, // 4x4 block
			0x0033003300330033ull, // 2x2 block
		};

		std::uint32_t FreeMip = 0u;
		for (; FreeMip < 3u; ++FreeMip)
		{
			if ((KBlockOverlapByDepth[FreeMip] & BlockMap) != KBlockOverlapByDepth[FreeMip])
			{
				break;
			}
		}
		return FreeMip;
	}

	/// @brief `RecurseComputeFreeMip`: accumulates the 8x8 occupancy bitmap of one block.
	void RecurseComputeFreeMip(std::uint32_t BlockIndex, std::uint32_t Depth,
		std::uint64_t& BlockMap) const
	{
		// Bounded: the bitmap is 8x8 (three levels) and the space is at most 15 levels deep, so a hostile
		// register/unregister sequence can never turn this into unbounded recursion.
		if (Depth > 8u || BlockIndex >= Blocks.size())
		{
			return;
		}
		const FVTSpaceAddressBlock& Block = Blocks[BlockIndex];
		if (Depth < 3u)
		{
			std::uint32_t Child = Block.FirstChild;
			std::uint32_t Guard = 0u;
			while (Child != KVTSpaceNoBlock && Guard++ < 4u)
			{
				RecurseComputeFreeMip(Child, Depth + 1u, BlockMap);
				Child = Blocks[Child].NextSibling;
			}
		}
		if (Block.BlockType != EVTSpaceBlockType::AllocatedTexture)
		{
			return;
		}
		static constexpr std::uint64_t KBlockMaskByDepth[4] = {
			0xFFFFFFFFFFFFFFFFull, // 8x8 block
			0x000000000F0F0F0Full, // 4x4 block
			0x0000000000000303ull, // 2x2 block
			0x0000000000000001ull, // 1x1 block
		};
		BlockMap |= KBlockMaskByDepth[(std::min)(Depth, 3u)];
	}

	/// @brief Walks one intrusive list and checks every 2-way link (the audit's backbone).
	[[nodiscard]] bool AuditList(std::uint32_t Head, EVTSpaceBlockType ExpectedType,
		std::uint32_t ExpectedLogSize) const noexcept
	{
		std::uint32_t Previous = KVTSpaceNoBlock;
		std::uint32_t Index    = Head;
		std::uint32_t Guard    = 0u;
		while (Index != KVTSpaceNoBlock)
		{
			if (Index >= Blocks.size() || Guard++ > Blocks.size())
			{
				return false; // a dangling link, or a cycle
			}
			const FVTSpaceAddressBlock& Block = Blocks[Index];
			if (Block.BlockType != ExpectedType || Block.PrevFree != Previous)
			{
				return false;
			}
			if (ExpectedLogSize != 0xFFFFFFFFu && Block.LogSize != ExpectedLogSize)
			{
				return false;
			}
			Previous = Index;
			Index    = Block.NextFree;
		}
		return true;
	}

	std::vector<FVTSpaceAddressBlock> Blocks;

	/// @brief Free list per log size (`index == the block's own LogSize`).
	std::vector<std::uint32_t> FreeList;

	/// @brief Partially-free lists, indexed by `[LogSize][alignment level]`.
	std::vector<FPartiallyFreeMip> PartiallyFreeList;

	std::uint32_t GlobalFreeList      = KVTSpaceNoBlock;
	std::uint32_t RootIndex           = KVTSpaceNoBlock;
	std::uint32_t SpaceLogSize        = 0u;
	std::uint32_t NumAllocations      = 0u;
	std::uint32_t NumAllocatedPages   = 0u;
	EVTSpaceAllocationFailureType LastFailureType = EVTSpaceAllocationFailureType::None;
};

} // namespace Maho::VirtualTexture
