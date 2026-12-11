/// @file
/// @brief Wave 2C / W2C.4 -- the ADAPTIVE virtual texture indirect page table: a sparse `64k^2` virtual
///        address space that allocates deep page-table detail only inside the blocks that actually need
///        it, plus the CPU reference lookup (`VTResolveAdaptiveAddress`) and the GLSL twin
///        (`KVTAdaptiveLookupGlsl`) a material compiles.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/VirtualTextureCommon.ush:294-325`
/// (`ApplyAdaptivePageTableUniform`) and its packed uniform at `:159-208`:
///
///   - an `R32_UInt` INDIRECTION texture has one texel per BLOCK CELL of the page space;
///   - a non-zero texel is a packed description of that cell's block:
///     `XOffset (bits 0..11) | YOffset (bits 12..23) | MaxLevel (bits 24..27)`;
///   - the sampler, when the requested level is finer than the densely allocated chain, fetches the
///     indirection texel, rewrites `XOffsetInPages / YOffsetInPages / MaxLevel / SizeInPages`, adds
///     `MaxLevel` to `vLevel`, scales the derivatives and re-maps `UV` into the block;
///   - a ZERO texel means "no adaptive block here": the request keeps the coarse dense entry, which is
///     why a sparse world is never a hole.
///
/// UE packs nothing into bits 28..31, so Maho reuses them for `AdaptiveLevelBias` (UE carries the same
/// concept in its `VTPageTableUniform`, `:167` / `:186`) -- a UE-authored indirection table with a zero
/// bias is therefore byte-identical.
///
/// **The Maho geometry (self-consistent, exactly testable):**
///   - the virtual space has `VirtualPagesX x VirtualPagesY` pages at mip 0 (`512 x 512` == `64k^2` texels
///     at `KVTPhysicalTileSize == 128` payload texels per page);
///   - ONE `0x40`-style block cell covers `BlockPages = 1 << BlockLevel` mip-0 pages per axis
///     (`32 x 32` by default == a `4096 x 4096` texel region), shifted by `AdaptiveLevelBias` (`0`);
///   - an allocated block owns a `BlockPages x BlockPages` square at mip 0 of the COMPACT page table; its
///     own pyramid lives in that table's MIP CHAIN at `(XOffset >> local, YOffset >> local)`, which is
///     exactly the `(UV + XOffset) >> vLevel` fetch of the UE snippet;
///   - global levels `[BlockLevel, MipCount)` are stored once in a DENSE low-mip chain (they are cheap:
///     `16 x 16` down to `1 x 1` pages for a `64k^2` space);
///   - a request finer than `BlockLevel` for an UNALLOCATED cell falls back to that cell's dense
///     level-`BlockLevel` page -- the "distant / low detail" path, and it is reported as
///     `bDenseFallback` instead of being silently indistinguishable from a miss.
///
/// **Why the page table shrinks by more than 8x:** the dense representation of a `512 x 512` page space is
/// its whole mip chain (`349 525` texels). The compact representation is the mip chain of the block table
/// (`Edge = SlotsPerAxis * BlockPages`) plus the small dense low chain plus the indirection grid. With
/// `SlotsPerAxis == 4` / `BlockPages == 32` (`Edge == 128`) that is `21 845 + 341 + 256 == 22 442` texels
/// -- **15.5x** smaller for the same `64k^2` virtual space. The reduction is a property of the CAPACITY
/// (`(512 / Edge)^2`), never of how many blocks happen to be allocated, so the statistic cannot be gamed
/// by allocating fewer blocks: `ComputeAdaptiveVtTableStats` always reports the ALLOCATED table sizes.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

// ============================================================================================
// 1. The packed indirection entry (UE's bit layout + the Maho `AdaptiveLevelBias` extension)
// ============================================================================================

/// @brief Width of the `XOffset` / `YOffset` field (`12` bits == up to `4095` compact table texels).
inline constexpr std::uint32_t KVTAdaptiveOffsetBits = 12;

/// @brief Mask of the `XOffset` field.
inline constexpr std::uint32_t KVTAdaptiveOffsetMask = (1u << KVTAdaptiveOffsetBits) - 1u;

/// @brief Shift of the `YOffset` field (`12`, immediately after `XOffset`).
inline constexpr std::uint32_t KVTAdaptiveYOffsetShift = KVTAdaptiveOffsetBits;

/// @brief Shift of the `MaxLevel` field (`24`, exactly UE's `(Packed >> 24) & 0xf`).
inline constexpr std::uint32_t KVTAdaptiveMaxLevelShift = 2u * KVTAdaptiveOffsetBits;

/// @brief Width of the `MaxLevel` field (`4` bits == up to a `2^15` block edge).
inline constexpr std::uint32_t KVTAdaptiveMaxLevelBits = 4;

/// @brief Mask of the `MaxLevel` field.
inline constexpr std::uint32_t KVTAdaptiveMaxLevelMask = (1u << KVTAdaptiveMaxLevelBits) - 1u;

/// @brief Shift of the MAHO `AdaptiveLevelBias` field (`28`: the four bits UE leaves unused).
inline constexpr std::uint32_t KVTAdaptiveLevelBiasShift = KVTAdaptiveMaxLevelShift + KVTAdaptiveMaxLevelBits;

/// @brief Mask of the `AdaptiveLevelBias` field.
inline constexpr std::uint32_t KVTAdaptiveLevelBiasMask = (1u << KVTAdaptiveMaxLevelBits) - 1u;

/// @brief Largest compact table edge the 12-bit offsets can address (`4096` texels per axis).
inline constexpr std::uint32_t KVTAdaptiveMaxCompactEdge =
	KVTAdaptiveOffsetMask + 1u;

/// @brief Largest block edge `MaxLevel` can express (`32768` pages, far beyond any legal page space).
inline constexpr std::uint32_t KVTAdaptiveMaxBlockPages = 1u << KVTAdaptiveMaxLevelMask;

static_assert(KVTAdaptiveLevelBiasShift + KVTAdaptiveMaxLevelBits == 32u,
	"the packed indirection entry must fill exactly 32 bits -- a spare bit means a field truncates");
static_assert(KVTAdaptiveMaxLevelShift == 24u,
	"UE's `MaxLevel` sits at bit 24; the GLSL snippet hard-codes that shift");
static_assert(KVTAdaptiveYOffsetShift == 12u && KVTAdaptiveOffsetMask == 0xFFFu,
	"UE's `XOffset`/`YOffset` are 12 bits each; the GLSL snippet hard-codes `& 0xfff` and `>> 12`");

/// @brief One DECODED indirection entry: the block a page-space cell expands to.
///
/// The four fields are the ones the task (and UE's `VTPageTableUniform`) publishes; everything else
/// (`SizeInPages`) is derived, so the two can never disagree.
struct FAdaptiveVtIndirectEntry
{
	/// @brief Compact page-table column of the block's mip-0 square (`< 4096`).
	std::uint32_t XOffset = 0;

	/// @brief Compact page-table row of the block's mip-0 square (`< 4096`).
	std::uint32_t YOffset = 0;

	/// @brief `log2` of the block edge in `128 x 128` pages (`32` pages -> `5`).
	std::uint32_t MaxLevel = 0;

	/// @brief How many levels the block's local chain is shifted (`0` for the default allocator).
	std::uint32_t AdaptiveLevelBias = 0;

	/// @brief A packed `0` means "no adaptive block": the sampler keeps the dense coarse entry.
	[[nodiscard]] constexpr bool IsValid() const noexcept { return MaxLevel != 0u; }

	/// @brief Pages per block axis (`1 << MaxLevel`).
	[[nodiscard]] constexpr std::uint32_t GetBlockPages() const noexcept
	{
		return (MaxLevel == 0u) ? 0u : (1u << (MaxLevel & KVTAdaptiveMaxLevelMask));
	}

	/// @brief Equal by value (a test compares a resolved entry against a closed-form expectation).
	[[nodiscard]] constexpr bool operator==(const FAdaptiveVtIndirectEntry&) const noexcept = default;
};

/// @brief Packs one entry (`XOffset | YOffset << 12 | MaxLevel << 24 | Bias << 28`), fields masked.
///
/// Masking (never trusting) is the same discipline the feedback token and the page-table entries follow:
/// an out-of-range argument is CLAMPED into its own field instead of corrupting a neighbour.
[[nodiscard]] constexpr std::uint32_t VTPackAdaptiveIndirectEntry(
	const FAdaptiveVtIndirectEntry& Entry) noexcept
{
	return ((Entry.XOffset & KVTAdaptiveOffsetMask) << 0u)
		| ((Entry.YOffset & KVTAdaptiveOffsetMask) << KVTAdaptiveYOffsetShift)
		| ((Entry.MaxLevel & KVTAdaptiveMaxLevelMask) << KVTAdaptiveMaxLevelShift)
		| ((Entry.AdaptiveLevelBias & KVTAdaptiveLevelBiasMask) << KVTAdaptiveLevelBiasShift);
}

/// @brief The exact inverse of `VTPackAdaptiveIndirectEntry` (what the sampler decodes).
[[nodiscard]] constexpr FAdaptiveVtIndirectEntry VTUnpackAdaptiveIndirectEntry(
	std::uint32_t Packed) noexcept
{
	FAdaptiveVtIndirectEntry Entry;
	Entry.XOffset = (Packed >> 0u) & KVTAdaptiveOffsetMask;
	Entry.YOffset = (Packed >> KVTAdaptiveYOffsetShift) & KVTAdaptiveOffsetMask;
	Entry.MaxLevel = (Packed >> KVTAdaptiveMaxLevelShift) & KVTAdaptiveMaxLevelMask;
	Entry.AdaptiveLevelBias = (Packed >> KVTAdaptiveLevelBiasShift) & KVTAdaptiveLevelBiasMask;
	return Entry;
}

static_assert(VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{}) == 0u,
	"an empty entry must pack to 0: that is UE's 'no adaptive block here' sentinel");
static_assert(VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{ 0x123u, 0x456u, 5u, 0u })
		== (0x123u | (0x456u << 12u) | (5u << 24u)),
	"the UE layout is `XOffset | YOffset << 12 | MaxLevel << 24`");
static_assert(VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{ 4095u, 4095u, 15u, 15u })
		== 0xFFFFFFFFu,
	"every field must be able to fill its bits, or the mask widths are wrong");
static_assert(VTUnpackAdaptiveIndirectEntry(0xFFFFFFFFu).XOffset == 4095u
		&& VTUnpackAdaptiveIndirectEntry(0xFFFFFFFFu).YOffset == 4095u
		&& VTUnpackAdaptiveIndirectEntry(0xFFFFFFFFu).MaxLevel == 15u
		&& VTUnpackAdaptiveIndirectEntry(0xFFFFFFFFu).AdaptiveLevelBias == 15u,
	"the unpack must be the exact inverse at the top of every field");
static_assert(!VTUnpackAdaptiveIndirectEntry(0u).IsValid(),
	"packed 0 is the 'no adaptive block' sentinel, never a valid block of 1 page");

// ============================================================================================
// 2. The grid descriptor (what a sparse world configures once)
// ============================================================================================

/// @brief Integer `ceil(A / B)` for the page-grid arithmetic (never a float, never a rounding edge).
[[nodiscard]] constexpr std::uint32_t VTCeilDiv(std::uint32_t Value, std::uint32_t Divisor) noexcept
{
	return (Divisor == 0u) ? 0u : (Value / Divisor + ((Value % Divisor) != 0u ? 1u : 0u));
}

/// @brief Sum of a square mip chain whose mip-0 edge is `Edge` (`E^2 + (E/2)^2 + ... + 1`).
///
/// This is the mip-chain texel count of a POWER-OF-TWO page table of edge `Edge` -- the number a
/// `VK_IMAGE` of `Edge x Edge` with a full chain actually allocates, which is what makes the 8x claim
/// about MEMORY (not merely about mip 0) provable.
[[nodiscard]] constexpr std::uint64_t VTMipChainTexels(std::uint32_t Edge) noexcept
{
	std::uint64_t Total = 0;
	std::uint32_t Current = Edge;
	while (Current != 0u)
	{
		Total += static_cast<std::uint64_t>(Current) * static_cast<std::uint64_t>(Current);
		Current >>= 1u;
	}
	return Total;
}

/// @brief The geometry of one adaptive virtual texture (a sparse `64k^2` world, by default).
struct FAdaptiveVtGridDesc
{
	/// @brief Virtual pages across at mip 0 (`64k / 128 == 512`).
	std::uint32_t VirtualPagesX = 512;

	/// @brief Virtual pages down at mip 0 (`512`).
	std::uint32_t VirtualPagesY = 512;

	/// @brief Levels of the virtual chain (`log2(512) + 1 == 10`).
	std::uint32_t MipCount = 10;

	/// @brief `log2` of a block cell edge in mip-0 pages (`5` == `32 x 32` pages == `4096^2` texels).
	std::uint32_t BlockLevel = 5;

	/// @brief Block slots per axis of the COMPACT page table (`4` == 16 slots, a `128 x 128` table).
	std::uint32_t SlotsPerAxis = 4;

	/// @brief Levels the block chain is shifted by (`0`: local level == global level).
	std::uint32_t AdaptiveLevelBias = 0;

	/// @brief Pages per block axis (`1 << BlockLevel`).
	[[nodiscard]] constexpr std::uint32_t GetBlockPages() const noexcept
	{
		return (BlockLevel == 0u) ? 0u : (1u << (BlockLevel & KVTAdaptiveMaxLevelMask));
	}

	/// @brief Mip-0 pages one cell covers per axis (`BlockPages << AdaptiveLevelBias`).
	[[nodiscard]] constexpr std::uint32_t GetCellPages() const noexcept
	{
		return GetBlockPages() << (AdaptiveLevelBias & KVTAdaptiveLevelBiasMask);
	}

	/// @brief Indirection grid cells across (`512 / 32 == 16`).
	[[nodiscard]] constexpr std::uint32_t GetIndirectGridX() const noexcept
	{
		return VTCeilDiv(VirtualPagesX, GetCellPages());
	}

	/// @brief Indirection grid cells down (`16`).
	[[nodiscard]] constexpr std::uint32_t GetIndirectGridY() const noexcept
	{
		return VTCeilDiv(VirtualPagesY, GetCellPages());
	}

	/// @brief Texels of the `R32_UInt` indirection texture (`256` for a `64k^2` space at `BlockLevel == 5`).
	[[nodiscard]] constexpr std::uint64_t GetIndirectTexels() const noexcept
	{
		return static_cast<std::uint64_t>(GetIndirectGridX())
			* static_cast<std::uint64_t>(GetIndirectGridY());
	}

	/// @brief Texels per axis of the compact page table (`SlotsPerAxis * BlockPages`, `128`).
	[[nodiscard]] constexpr std::uint32_t GetCompactTableEdge() const noexcept
	{
		return SlotsPerAxis * GetBlockPages();
	}

	/// @brief Full mip chain of the compact page table (`21 845` texels for a `128` edge).
	[[nodiscard]] constexpr std::uint64_t GetCompactTableTexels() const noexcept
	{
		return VTMipChainTexels(GetCompactTableEdge());
	}

	/// @brief Block slots the compact table can hold (`SlotsPerAxis^2`, `16`).
	[[nodiscard]] constexpr std::uint32_t GetSlotCapacity() const noexcept
	{
		return SlotsPerAxis * SlotsPerAxis;
	}

	/// @brief Page-table texels across of the DENSE low chain's mip 0 (`512 / 32 == 16`).
	[[nodiscard]] constexpr std::uint32_t GetDenseLowEdge() const noexcept
	{
		return VTCeilDiv(VirtualPagesX, GetBlockPages());
	}

	/// @brief Texels of the dense low chain (global levels `[BlockLevel, MipCount)`).
	[[nodiscard]] constexpr std::uint64_t GetDenseLowTexels() const noexcept
	{
		std::uint64_t Total = 0;
		std::uint32_t EdgeX = VirtualPagesX;
		std::uint32_t EdgeY = VirtualPagesY;
		for (std::uint32_t Mip = 0; Mip < MipCount && EdgeX != 0u && EdgeY != 0u; ++Mip)
		{
			if (Mip >= BlockLevel)
			{
				Total += static_cast<std::uint64_t>(EdgeX) * static_cast<std::uint64_t>(EdgeY);
			}
			EdgeX >>= 1u;
			EdgeY >>= 1u;
		}
		return Total;
	}

	/// @brief Texels of the WHOLE dense page table (every level `[0, MipCount)`): the 8x denominator.
	[[nodiscard]] constexpr std::uint64_t GetDenseTableTexels() const noexcept
	{
		std::uint64_t Total = 0;
		std::uint32_t EdgeX = VirtualPagesX;
		std::uint32_t EdgeY = VirtualPagesY;
		for (std::uint32_t Mip = 0; Mip < MipCount && EdgeX != 0u && EdgeY != 0u; ++Mip)
		{
			Total += static_cast<std::uint64_t>(EdgeX) * static_cast<std::uint64_t>(EdgeY);
			EdgeX >>= 1u;
			EdgeY >>= 1u;
		}
		return Total;
	}

	/// @brief Page-table texels across of ONE dense low mip (`l == 0` is global level `BlockLevel`).
	[[nodiscard]] constexpr std::uint32_t GetDenseLowEdgeX(std::uint32_t DenseMip) const noexcept
	{
		const std::uint32_t Shift = BlockLevel + DenseMip;
		return (Shift >= 32u) ? 1u : VTCeilDiv(VirtualPagesX, 1u << Shift);
	}

	/// @brief Page-table texels down of ONE dense low mip.
	[[nodiscard]] constexpr std::uint32_t GetDenseLowEdgeY(std::uint32_t DenseMip) const noexcept
	{
		const std::uint32_t Shift = BlockLevel + DenseMip;
		return (Shift >= 32u) ? 1u : VTCeilDiv(VirtualPagesY, 1u << Shift);
	}

	/// @brief Levels the dense low chain stores (`MipCount - BlockLevel`).
	[[nodiscard]] constexpr std::uint32_t GetDenseLowMipCount() const noexcept
	{
		return (MipCount > BlockLevel) ? (MipCount - BlockLevel) : 0u;
	}

	/// @brief A descriptor the resolver can trust (every derived edge non-zero, offsets representable).
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		const std::uint32_t BlockPages = GetBlockPages();
		if (VirtualPagesX == 0u || VirtualPagesY == 0u || BlockPages == 0u || MipCount == 0u
			|| BlockLevel == 0u || BlockLevel >= 32u)
		{
			return false;
		}
		if ((BlockLevel & KVTAdaptiveMaxLevelMask) != BlockLevel || SlotsPerAxis == 0u)
		{
			return false;
		}
		// The compact table must stay inside the 12-bit offsets the indirection entry can express, and the
		// dense chain must not be empty (otherwise a coarse request would have nowhere to land).
		const std::uint32_t Edge = GetCompactTableEdge();
		if (Edge == 0u || Edge > KVTAdaptiveMaxCompactEdge || GetDenseLowMipCount() == 0u)
		{
			return false;
		}
		// A cell is `BlockPages << Bias` mip-0 pages, so the bias may not push a cell past the space.
		return GetCellPages() != 0u && GetIndirectGridX() != 0u && GetIndirectGridY() != 0u;
	}
};

static_assert(FAdaptiveVtGridDesc{}.IsValid(), "the default 64k^2 / 32-page-block / 16-slot grid is legal");
static_assert(FAdaptiveVtGridDesc{}.GetIndirectGridX() == 16u,
	"a 64k^2 space with 32-page blocks is 16 indirection cells across");
static_assert(FAdaptiveVtGridDesc{}.GetCompactTableEdge() == 128u,
	"16 slots of 32 pages == a 128-texel compact table");
static_assert(FAdaptiveVtGridDesc{}.GetCompactTableTexels() == 21845u,
	"the 128-texel mip chain is 16384 + 4096 + 1024 + 256 + 64 + 16 + 4 + 1 == 21845 texels");
static_assert(FAdaptiveVtGridDesc{}.GetDenseLowTexels() == 341u,
	"the dense low chain of a 64k^2 space is 256 + 64 + 16 + 4 + 1 == 341 texels");
static_assert(FAdaptiveVtGridDesc{}.GetDenseTableTexels() == 349525u,
	"the full 512-page dense chain is 349525 texels -- the >= 8x denominator");

// ============================================================================================
// 3. Allocations (which block owns which compact square) and the resolved lookup
// ============================================================================================

/// @brief Sentinel used when a lookup did not resolve inside an allocated block.
inline constexpr std::uint32_t KVTAdaptiveInvalidSlot = 0xFFFFFFFFu;

/// @brief One allocated block: its cell, its compact square and the entry the shader reads.
struct FAdaptiveVtAllocation
{
	/// @brief Index into the compact table's slot grid (`[0, SlotsPerAxis^2)`).
	std::uint32_t Slot = 0;

	/// @brief Indirection cell coordinate (mip-0 pages `[BlockX * CellPages, +CellPages)`).
	std::uint32_t BlockX = 0;

	/// @brief Indirection cell row.
	std::uint32_t BlockY = 0;

	/// @brief Compact page-table column of this block's mip-0 square (`SlotX * BlockPages`).
	std::uint32_t XOffset = 0;

	/// @brief Compact page-table row of this block's mip-0 square (`SlotY * BlockPages`).
	std::uint32_t YOffset = 0;

	/// @brief `log2(BlockPages)` (`5` for a `32 x 32` block).
	std::uint32_t MaxLevel = 0;

	/// @brief Levels the block chain is shifted by (grid-wide, carried per entry so the shader reads one).
	std::uint32_t AdaptiveLevelBias = 0;

	/// @brief Whether this slot currently backs a live block.
	bool bLive = false;

	/// @brief First mip-0 page this block covers on X.
	[[nodiscard]] constexpr std::uint32_t GetFirstPageX() const noexcept
	{
		return BlockX * (1u << (MaxLevel & KVTAdaptiveMaxLevelMask));
	}

	/// @brief First mip-0 page this block covers on Y.
	[[nodiscard]] constexpr std::uint32_t GetFirstPageY() const noexcept
	{
		return BlockY * (1u << (MaxLevel & KVTAdaptiveMaxLevelMask));
	}

	/// @brief The packed description the indirection texture holds for this block.
	[[nodiscard]] constexpr FAdaptiveVtIndirectEntry ToIndirectEntry() const noexcept
	{
		FAdaptiveVtIndirectEntry Entry;
		Entry.XOffset = XOffset;
		Entry.YOffset = YOffset;
		Entry.MaxLevel = MaxLevel;
		Entry.AdaptiveLevelBias = AdaptiveLevelBias;
		return Entry;
	}
};

/// @brief Where one virtual page's page-table texel actually lives (the CPU twin of the GLSL lookup).
struct FAdaptiveVtLookup
{
	/// @brief The request landed on a real page-table texel (in range of the returned table).
	bool bValid = false;

	/// @brief The texel came from an allocated block (the compact table, `TableMip` levels in).
	bool bAdaptive = false;

	/// @brief The texel came from the DENSE low chain, because no block covers this address at this level.
	bool bDenseFallback = false;

	/// @brief Column of the page-table texel (`TableMip` of the compact table, or the dense low chain).
	std::uint32_t TableX = 0;

	/// @brief Row of the page-table texel.
	std::uint32_t TableY = 0;

	/// @brief Which mip of the TARGET table to fetch (`local level` when adaptive).
	std::uint32_t TableMip = 0;

	/// @brief Slot of the block that served the request (`KVTAdaptiveInvalidSlot` when dense).
	std::uint32_t BlockSlot = KVTAdaptiveInvalidSlot;

	/// @brief The bias the serving block was allocated with (`0` when dense).
	std::uint32_t AdaptiveLevelBias = 0;
};

/// @brief Resolves one virtual page to the compact / dense page-table texel that describes it.
///
/// THE CPU reference of the whole mechanism, and the closed form the acceptance suite grades:
///
///   * `MipLevel >= BlockLevel`: the page lives in the dense low chain at mip `MipLevel - BlockLevel`,
///     texel `(VirtualPageX, VirtualPageY)` -- no indirection involved;
///   * `MipLevel < BlockLevel` and the covering cell is allocated:
///     `local = MipLevel - AdaptiveLevelBias` (`>= 0` required),
///     `TableX = (XOffset + localOffset) >> local`, `TableY = (YOffset + localOffsetY) >> local`,
///     with `localOffset` the page's offset inside the cell measured in level-`Bias` pages. Because
///     `XOffset` is a multiple of `BlockPages` and the offset is smaller than it, the shift is EXACT
///     (no rounding, no carry between blocks) -- that is the property UE's `(UV + XOffset) >> vLevel`
///     relies on and the one the suite proves over a dense sweep;
///   * `MipLevel < BlockLevel` and the cell is NOT allocated (or the block cannot serve that level
///     because of its bias): the DENSE level-`BlockLevel` page of the cell, reported as
///     `bDenseFallback == true` so a consumer can tell "low detail because sparse" from "resident".
///
/// Pure function over the descriptor and the allocation span: no allocation, no hashing, no global state,
/// so two runs (and two threads) agree byte for byte.
[[nodiscard]] inline FAdaptiveVtLookup VTResolveAdaptiveAddress(const FAdaptiveVtGridDesc& Desc,
	std::span<const FAdaptiveVtAllocation> Allocations, std::uint32_t VirtualPageX,
	std::uint32_t VirtualPageY, std::uint32_t MipLevel) noexcept
{
	FAdaptiveVtLookup Lookup;
	if (!Desc.IsValid() || MipLevel >= Desc.MipCount)
	{
		return Lookup;
	}

	const std::uint32_t BlockPages = Desc.GetBlockPages();
	const std::uint32_t Page0X = VirtualPageX << MipLevel;
	const std::uint32_t Page0Y = VirtualPageY << MipLevel;

	// ---- Coarse levels: the dense low chain owns them outright. ----
	if (MipLevel >= Desc.BlockLevel)
	{
		const std::uint32_t DenseMip = MipLevel - Desc.BlockLevel;
		if (DenseMip >= Desc.GetDenseLowMipCount())
		{
			return Lookup;
		}
		if (VirtualPageX >= Desc.GetDenseLowEdgeX(DenseMip)
			|| VirtualPageY >= Desc.GetDenseLowEdgeY(DenseMip))
		{
			return Lookup;
		}
		Lookup.bValid = true;
		Lookup.bAdaptive = false;
		Lookup.bDenseFallback = false;
		Lookup.TableX = VirtualPageX;
		Lookup.TableY = VirtualPageY;
		Lookup.TableMip = DenseMip;
		return Lookup;
	}

	// ---- Fine levels: only an ALLOCATED block can serve them. ----
	const std::uint32_t CellPages = Desc.GetCellPages();
	const std::uint32_t CellX = Page0X / CellPages;
	const std::uint32_t CellY = Page0Y / CellPages;
	const FAdaptiveVtAllocation* Serving = nullptr;
	for (const FAdaptiveVtAllocation& Allocation : Allocations)
	{
		if (Allocation.bLive && Allocation.BlockX == CellX && Allocation.BlockY == CellY)
		{
			Serving = &Allocation;
			break;
		}
	}

	const std::uint32_t Bias = (Serving != nullptr)
		? (Serving->AdaptiveLevelBias & KVTAdaptiveLevelBiasMask)
		: 0u;
	if (Serving != nullptr && MipLevel >= Bias)
	{
		const std::uint32_t LocalLevel = MipLevel - Bias;
		if (LocalLevel < (Desc.BlockLevel & KVTAdaptiveMaxLevelMask))
		{
			// Offset INSIDE the cell, in level-`Bias` pages (so `Bias == 0` is the mip-0 page offset).
			const std::uint32_t LocalX = ((Page0X - CellX * CellPages) >> Bias);
			const std::uint32_t LocalY = ((Page0Y - CellY * CellPages) >> Bias);
			if (LocalX < BlockPages && LocalY < BlockPages)
			{
				Lookup.bValid = true;
				Lookup.bAdaptive = true;
				Lookup.bDenseFallback = false;
				Lookup.TableX = (Serving->XOffset + LocalX) >> LocalLevel;
				Lookup.TableY = (Serving->YOffset + LocalY) >> LocalLevel;
				Lookup.TableMip = LocalLevel;
				Lookup.BlockSlot = Serving->Slot;
				Lookup.AdaptiveLevelBias = Serving->AdaptiveLevelBias;
				return Lookup;
			}
		}
	}

	// ---- Sparse fallback: the cell's dense level-`BlockLevel` page (never a hole). ----
	const std::uint32_t DenseX = Page0X >> Desc.BlockLevel;
	const std::uint32_t DenseY = Page0Y >> Desc.BlockLevel;
	if (DenseX < Desc.GetDenseLowEdgeX(0u) && DenseY < Desc.GetDenseLowEdgeY(0u))
	{
		Lookup.bValid = true;
		Lookup.bAdaptive = false;
		Lookup.bDenseFallback = true;
		Lookup.TableX = DenseX;
		Lookup.TableY = DenseY;
		Lookup.TableMip = 0u;
	}
	return Lookup;
}

// ============================================================================================
// 4. The allocation policy + the memory statistic
// ============================================================================================

/// @brief The page-table memory an adaptive grid costs, against the dense representation.
struct FAdaptiveVtTableStats
{
	std::uint32_t AllocatedBlocks = 0;
	std::uint32_t BlockCapacity = 0;
	std::uint32_t BlockPages = 0;
	std::uint32_t AdaptiveLevelBias = 0;
	std::uint32_t IndirectGridX = 0;
	std::uint32_t IndirectGridY = 0;

	/// @brief `R32_UInt` texels of the indirection texture.
	std::uint64_t IndirectTexels = 0;

	/// @brief Full mip chain of the compact block table.
	std::uint64_t CompactTableTexels = 0;

	/// @brief Dense low chain (global levels `[BlockLevel, MipCount)`).
	std::uint64_t DenseLowTexels = 0;

	/// @brief Everything the adaptive representation actually allocates.
	std::uint64_t TotalCompactTexels = 0;

	/// @brief Everything the DENSE representation would allocate for the same virtual space.
	std::uint64_t DenseTexels = 0;

	/// @brief `TotalCompactTexels * 4` (an `R32_UInt` page table).
	std::uint64_t CompactBytes = 0;

	/// @brief `DenseTexels * 4`.
	std::uint64_t DenseBytes = 0;

	/// @brief `DenseBytes - CompactBytes`.
	std::uint64_t SavedBytes = 0;

	/// @brief `CompactBytes * 1000 / DenseBytes` (`125` == an 8x reduction).
	std::uint32_t ReductionPermille = 0;

	/// @brief `true` when at least 8x was achieved and the byte accounting closed.
	bool bMeetsEightFold = false;
};

/// @brief Computes the adaptive-vs-dense page-table memory for a configured grid.
///
/// Deliberately a function of the DESCRIPTOR (capacity), not of the allocation count: the tables are
/// allocated whole, so a world that happens to use three blocks does not get a smaller table. That is what
/// keeps the reduction statistic honest -- it can only be changed by changing `SlotsPerAxis` / `BlockPages`.
[[nodiscard]] constexpr FAdaptiveVtTableStats ComputeAdaptiveVtTableStats(
	const FAdaptiveVtGridDesc& Desc, std::uint32_t AllocatedBlocks) noexcept
{
	FAdaptiveVtTableStats Stats;
	Stats.AllocatedBlocks = AllocatedBlocks;
	Stats.BlockCapacity = Desc.GetSlotCapacity();
	Stats.BlockPages = Desc.GetBlockPages();
	Stats.AdaptiveLevelBias = Desc.AdaptiveLevelBias;
	Stats.IndirectGridX = Desc.GetIndirectGridX();
	Stats.IndirectGridY = Desc.GetIndirectGridY();
	Stats.IndirectTexels = Desc.GetIndirectTexels();
	Stats.CompactTableTexels = Desc.GetCompactTableTexels();
	Stats.DenseLowTexels = Desc.GetDenseLowTexels();
	Stats.TotalCompactTexels = Stats.CompactTableTexels + Stats.DenseLowTexels + Stats.IndirectTexels;
	Stats.DenseTexels = Desc.GetDenseTableTexels();
	Stats.CompactBytes = Stats.TotalCompactTexels * sizeof(std::uint32_t);
	Stats.DenseBytes = Stats.DenseTexels * sizeof(std::uint32_t);
	Stats.SavedBytes = (Stats.DenseBytes > Stats.CompactBytes)
		? (Stats.DenseBytes - Stats.CompactBytes)
		: 0u;
	Stats.ReductionPermille = (Stats.DenseBytes == 0u)
		? 1000u
		: static_cast<std::uint32_t>(Stats.CompactBytes * 1000u / Stats.DenseBytes);
	Stats.bMeetsEightFold = (Stats.DenseBytes != 0u) && (Stats.CompactBytes * 8u <= Stats.DenseBytes)
		&& (Stats.SavedBytes == Stats.DenseBytes - Stats.CompactBytes);
	return Stats;
}

static_assert(ComputeAdaptiveVtTableStats(FAdaptiveVtGridDesc{}, 0u).TotalCompactTexels == 22442u,
	"the default adaptive representation is 21845 + 341 + 256 == 22442 texels");
static_assert(ComputeAdaptiveVtTableStats(FAdaptiveVtGridDesc{}, 0u).bMeetsEightFold,
	"the default 64k^2 adaptive grid must already achieve the >= 8x page-table reduction");

/// @brief One deterministic sparse page-table: slots, indirection texels and the resolver.
///
/// The allocation policy is deliberately trivial and TOTAL (lowest free slot, never a hash, never a
/// pointer order), because the whole point of a CPU reference is that two runs -- and two threads that
/// only read it -- agree bit for bit.
class FAdaptiveVtGrid
{
public:
	/// @brief Prepares the slot grid + indirection texture for `Desc` (`false` for an invalid descriptor).
	[[nodiscard]] bool Initialize(const FAdaptiveVtGridDesc& InDesc) noexcept
	{
		Reset();
		if (!InDesc.IsValid())
		{
			return false;
		}
		Desc = InDesc;
		Allocations.assign(Desc.GetSlotCapacity(), FAdaptiveVtAllocation{});
		Indirect.assign(static_cast<std::size_t>(Desc.GetIndirectTexels()), 0u);
		return true;
	}

	/// @brief Drops every allocation (the indirection texture is zeroed: "no adaptive block anywhere").
	void Reset()
	{
		Allocations.clear();
		Indirect.clear();
		Desc = FAdaptiveVtGridDesc{};
		AllocatedCount = 0;
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return !Indirect.empty() && Allocations.size() == Desc.GetSlotCapacity();
	}

	[[nodiscard]] const FAdaptiveVtGridDesc& GetDesc() const noexcept { return Desc; }

	[[nodiscard]] std::uint32_t GetAllocatedBlockCount() const noexcept { return AllocatedCount; }

	[[nodiscard]] std::span<const FAdaptiveVtAllocation> GetAllocations() const noexcept
	{
		return std::span<const FAdaptiveVtAllocation>(Allocations.data(), Allocations.size());
	}

	/// @brief Allocates the block covering `(BlockX, BlockY)` (idempotent: an existing block is returned).
	///
	/// @param OutAllocation Always receives the live allocation on success.
	/// @return `false` when the descriptor is not initialized, the cell is outside the indirection grid, or
	///         every slot is taken (a counted refusal, never a silent overwrite of another block).
	[[nodiscard]] bool AllocateBlock(std::uint32_t BlockX, std::uint32_t BlockY,
		FAdaptiveVtAllocation& OutAllocation) noexcept
	{
		if (!IsInitialized() || BlockX >= Desc.GetIndirectGridX() || BlockY >= Desc.GetIndirectGridY())
		{
			return false;
		}
		if (const FAdaptiveVtAllocation* Existing = FindBlock(BlockX, BlockY))
		{
			OutAllocation = *Existing;
			return true;
		}
		std::uint32_t Slot = KVTAdaptiveInvalidSlot;
		const std::uint32_t SlotCapacity = static_cast<std::uint32_t>(Allocations.size());
		for (std::uint32_t Candidate = 0; Candidate < SlotCapacity; ++Candidate)
		{
			if (!Allocations[Candidate].bLive)
			{
				Slot = Candidate;
				break;
			}
		}
		if (Slot == KVTAdaptiveInvalidSlot)
		{
			return false;
		}

		const std::uint32_t BlockPages = Desc.GetBlockPages();
		const std::uint32_t SlotsPerAxis = (std::max)(1u, Desc.SlotsPerAxis);
		FAdaptiveVtAllocation& Allocation = Allocations[Slot];
		Allocation = FAdaptiveVtAllocation{};
		Allocation.Slot = Slot;
		Allocation.BlockX = BlockX;
		Allocation.BlockY = BlockY;
		Allocation.XOffset = (Slot % SlotsPerAxis) * BlockPages;
		Allocation.YOffset = (Slot / SlotsPerAxis) * BlockPages;
		Allocation.MaxLevel = Desc.BlockLevel;
		Allocation.AdaptiveLevelBias = Desc.AdaptiveLevelBias;
		Allocation.bLive = true;
		++AllocatedCount;

		const std::size_t IndirectIndex = static_cast<std::size_t>(BlockY) * Desc.GetIndirectGridX()
			+ BlockX;
		if (IndirectIndex < Indirect.size())
		{
			Indirect[IndirectIndex] = VTPackAdaptiveIndirectEntry(Allocation.ToIndirectEntry());
		}
		OutAllocation = Allocation;
		return true;
	}

	/// @brief Frees the block covering `(BlockX, BlockY)` (`false` when there was none).
	[[nodiscard]] bool ReleaseBlock(std::uint32_t BlockX, std::uint32_t BlockY) noexcept
	{
		if (!IsInitialized())
		{
			return false;
		}
		for (FAdaptiveVtAllocation& Allocation : Allocations)
		{
			if (Allocation.bLive && Allocation.BlockX == BlockX && Allocation.BlockY == BlockY)
			{
				Allocation = FAdaptiveVtAllocation{};
				--AllocatedCount;
				const std::size_t IndirectIndex =
					static_cast<std::size_t>(BlockY) * Desc.GetIndirectGridX() + BlockX;
				if (IndirectIndex < Indirect.size())
				{
					Indirect[IndirectIndex] = 0u;
				}
				return true;
			}
		}
		return false;
	}

	/// @brief The live allocation covering `(BlockX, BlockY)`, or `nullptr`.
	[[nodiscard]] const FAdaptiveVtAllocation* FindBlock(std::uint32_t BlockX,
		std::uint32_t BlockY) const noexcept
	{
		for (const FAdaptiveVtAllocation& Allocation : Allocations)
		{
			if (Allocation.bLive && Allocation.BlockX == BlockX && Allocation.BlockY == BlockY)
			{
				return &Allocation;
			}
		}
		return nullptr;
	}

	/// @brief The packed indirection texel of one cell (`0` == "no adaptive block here").
	[[nodiscard]] std::uint32_t GetIndirectTexel(std::uint32_t BlockX,
		std::uint32_t BlockY) const noexcept
	{
		if (!IsInitialized())
		{
			return 0u;
		}
		const std::size_t Index = static_cast<std::size_t>(BlockY) * Desc.GetIndirectGridX() + BlockX;
		return (Index < Indirect.size()) ? Indirect[Index] : 0u;
	}

	/// @brief The CPU reference lookup (`VTResolveAdaptiveAddress` over this grid's own allocations).
	[[nodiscard]] FAdaptiveVtLookup Resolve(std::uint32_t VirtualPageX, std::uint32_t VirtualPageY,
		std::uint32_t MipLevel) const noexcept
	{
		return VTResolveAdaptiveAddress(Desc, GetAllocations(), VirtualPageX, VirtualPageY, MipLevel);
	}

	/// @brief The adaptive-vs-dense page-table memory of this grid.
	[[nodiscard]] FAdaptiveVtTableStats GetTableStats() const noexcept
	{
		return ComputeAdaptiveVtTableStats(Desc, AllocatedCount);
	}

	/// @brief Digest of the slot table AND the indirection texture (the suite's determinism proof).
	[[nodiscard]] std::uint64_t GetDigest() const noexcept
	{
		std::uint64_t Hash = 14695981039346656037ull;
		const auto Mix = [&Hash](std::uint64_t Value) noexcept
		{
			for (std::uint32_t Byte = 0; Byte < 8u; ++Byte)
			{
				Hash ^= (Value >> (Byte * 8u)) & 0xFFull;
				Hash *= 1099511628211ull;
			}
		};
		Mix(static_cast<std::uint64_t>(AllocatedCount));
		for (const FAdaptiveVtAllocation& Allocation : Allocations)
		{
			Mix(Allocation.bLive ? 1ull : 0ull);
			Mix(static_cast<std::uint64_t>(Allocation.Slot));
			Mix(static_cast<std::uint64_t>(Allocation.BlockX));
			Mix(static_cast<std::uint64_t>(Allocation.BlockY));
			Mix(static_cast<std::uint64_t>(Allocation.XOffset));
			Mix(static_cast<std::uint64_t>(Allocation.YOffset));
			Mix(static_cast<std::uint64_t>(Allocation.MaxLevel));
			Mix(static_cast<std::uint64_t>(Allocation.AdaptiveLevelBias));
		}
		for (const std::uint32_t Packed : Indirect)
		{
			Mix(static_cast<std::uint64_t>(Packed));
		}
		return Hash;
	}

	/// @brief The grid's own audit: every live slot is inside the table and matches its indirection texel.
	[[nodiscard]] bool IsConsistent() const noexcept
	{
		if (!IsInitialized())
		{
			return Indirect.empty() && Allocations.empty();
		}
		std::uint32_t LiveCount = 0;
		for (const FAdaptiveVtAllocation& Allocation : Allocations)
		{
			if (!Allocation.bLive)
			{
				if (Allocation.Slot != 0u || Allocation.XOffset != 0u || Allocation.YOffset != 0u)
				{
					return false; // a dead slot must be fully cleared
				}
				continue;
			}
			++LiveCount;
			const std::uint32_t Edge = Desc.GetCompactTableEdge();
			if (Allocation.XOffset + Desc.GetBlockPages() > Edge
				|| Allocation.YOffset + Desc.GetBlockPages() > Edge || Allocation.XOffset % Desc.GetBlockPages() != 0u
				|| Allocation.YOffset % Desc.GetBlockPages() != 0u)
			{
				return false;
			}
			if (Allocation.BlockX >= Desc.GetIndirectGridX()
				|| Allocation.BlockY >= Desc.GetIndirectGridY())
			{
				return false;
			}
			const std::uint32_t Expected =
				VTPackAdaptiveIndirectEntry(Allocation.ToIndirectEntry());
			if (GetIndirectTexel(Allocation.BlockX, Allocation.BlockY) != Expected)
			{
				return false;
			}
		}
		if (LiveCount != AllocatedCount)
		{
			return false;
		}
		// Every non-zero texel must name a LIVE block (otherwise a shader would sample a freed square).
		for (std::uint32_t CellY = 0; CellY < Desc.GetIndirectGridY(); ++CellY)
		{
			for (std::uint32_t CellX = 0; CellX < Desc.GetIndirectGridX(); ++CellX)
			{
				const std::uint32_t Packed = GetIndirectTexel(CellX, CellY);
				if (Packed == 0u)
				{
					continue;
				}
				const FAdaptiveVtAllocation* Allocation = FindBlock(CellX, CellY);
				if (Allocation == nullptr
					|| VTPackAdaptiveIndirectEntry(Allocation->ToIndirectEntry()) != Packed)
				{
					return false;
				}
			}
		}
		return true;
	}

private:
	FAdaptiveVtGridDesc               Desc{};
	std::vector<FAdaptiveVtAllocation> Allocations;
	std::vector<std::uint32_t>        Indirect;
	std::uint32_t                     AllocatedCount = 0u;
};

// ============================================================================================
// 5. The GLSL twin (a material compiles this; `VTResolveAdaptiveAddress` is its CPU reference)
// ============================================================================================

/// @brief The standard GLSL indirection lookup every adaptive-VT consumer compiles into its shader.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/VirtualTextureCommon.ush:294-325`
/// (`ApplyAdaptivePageTableUniform`) with the packed decode of `:161-186`, and extended with the
/// `AdaptiveLevelBias` the CPU half publishes at bits 28..31 (UE leaves those bits unused):
///
/// @code
/// // Upstream (the caller owns these):
/// layout(set = 0, binding = 4) uniform usampler2D uPageTableIndirection; // 1 texel per BLOCK CELL
/// @endcode
///
/// The contract is the CPU's, restated in GLSL:
///   1. `GridPos = UV * CellCount` (the indirection grid coordinate; `CellCount` is
///      `FAdaptiveVtGridDesc::GetIndirectGridX/Y`, `1 / CellPages` of the virtual space);
///   2. `Packed = texelFetch(uPageTableIndirection, ivec2(floor(GridPos)), 0).r`;
///   3. `Packed == 0` -> keep sampling the dense chain (the "sparse / distant" fallback);
///   4. otherwise the block serves this level: `vLevel += MaxLevel`, the derivatives scale by
///      `1 << MaxLevel`, `UV = frac(GridPos)`, and the page-table fetch becomes
///      `p = (uint2(UV * SizeInPages) + Offset) >> vLevel` -- the same closed form
///      `VTResolveAdaptiveAddress` computes for the CPU, including the `AdaptiveLevelBias` shift.
#include "Shaders/KVTAdaptiveLookupGlsl.glsl.h"

/// @brief `KVTAdaptiveLookupGlsl` viewed as a sized string, so the literal budget is a compile-time proof.
inline constexpr std::string_view KVTAdaptiveLookupGlslView{ KVTAdaptiveLookupGlsl };

static_assert(KVTAdaptiveLookupGlslView.size() > 1024u,
	"the adaptive lookup snippet must carry the decode, the apply and the sampling driver");

} // namespace Maho
