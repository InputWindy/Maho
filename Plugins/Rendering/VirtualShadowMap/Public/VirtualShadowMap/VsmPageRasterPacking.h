/// @file
/// @brief The **only** definition of the `PagesToRaster` word — the M4-B -> M4-C packing ABI: one page
///        identity `(VsmId, Mip, PageX, PageY)` in one `uint32`, plus the GLSL of the same ABI generated from
///        the constants below.
///
/// What the word is for: `FVsmGpuPageAllocator` (M4-B, `Private/VsmGpuPageAllocator.h`) emits one word per
/// physical page that must be rastered this frame, and `FVsmGpuPageWorkItems` (M4-C,
/// `Private/VsmGpuPageWorkItems.h`) reads it back to rebuild the page's VIRTUAL address and the projection
/// record it belongs to. The producer and the consumer are separate translation units, so this layout is an
/// ABI and not an implementation detail of either side.
///
/// Why this file exists (the G2 gap it closes): M4-B and M4-C were written independently and each froze the
/// layout locally — `KVsmRaster*` in `VsmGpuPageAllocator.h`, `KVsmPageToRaster*` in
/// `VsmGpuPageWorkItems.h`. The two were bit-identical and each was `static_assert`-pinned, so neither could
/// drift SILENTLY; but every future change of a width (a longer mip chain, one more bit of page address, a
/// field that has to give a bit back) had to be applied twice, in two naming schemes, or the writer and the
/// reader would disagree. Both spellings are gone; this header is the single source, and the C++ codec and
/// the GLSL prelude (`KVsmPageRasterPackingGlsl`) are generated from the numbers of section 1 rather than
/// retyped beside them.
///
/// Field widths — each derived from the mechanism's OWN limit, never from a tuning value:
///
///   | field | bits | why exactly this width |
///   |-------|------|------------------------|
///   | PageX | 7    | `KVsmLevel0DimPagesXY = 128` (`VsmTypes.h:67-68`): a page address is an index into the level-0 page grid, and every coarser level is a SUBSET of that grid (`VsmTypes.h:252-256`), so 7 bits address the page at ANY mip |
///   | PageY | 7    | the same bound — the page grid is square |
///   | Mip   | 3    | `KVsmMaxMipLevels = 8` (`VsmTypes.h:76-81`): levels 0..7 |
///   | VsmId | 15   | the bits that remain: 0..32 767 virtual shadow maps, against the service's own bound `KVsmMaxVsmCountDefault = 41` (`VsmTypes.h:296-306`); `FVsmGpuPageAllocator::Initialize` REJECTS a page table that implies more |
///
/// `7 + 7 + 3 + 15 == 32`: the word has no spare bit, so a decoded word is always a COMPLETE page identity —
/// no field can have come out of padding. Section 3 turns those sentences into build errors: the four widths
/// and shifts are pinned to the frozen values, the widths are pinned to sum to 32, and every field is pinned
/// to hold the mechanism's limit (PageX/Y <= 127, Mip <= 7, VsmId <= 32 767).
///
/// Industrial origin of "one page identity in one word": UE 5.6 packs its page info exactly this way —
/// `struct FPageInfo { uint ViewId; bool bStaticPage; }` through `PackPageInfo` / `UnpackPageInfo` into
/// `ViewId[0:15] | bStaticPage << 16`
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:330-350`), the same word
/// rides inside `FVSMVisibleInstanceCmd::PackedPageInfo`
/// (`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:116-121`), and both sides re-extract the fields with
/// the same mask/shift pairs this header uses. UE's own "pages to raster" list
/// (`OutPhysicalPagesToInitialize`, `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:781-821`,
/// sized at `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2486`) carries
/// a PHYSICAL page index instead, because its consumer can re-derive the virtual address from the page
/// metadata on the GPU; M4-C builds the page clip from the VIRTUAL address before it consults the page table
/// at all, which is why the identity — not the physical slot — is what gets packed here. Same mechanism, one
/// field arrangement of our own.
///
/// @note Header-only and dependency-free apart from `VsmTypes.h` / `<cstdint>` / `<bit>` / `<string>`: no RHI
///       type, no Vulkan type, no device. Both GPU stages' private headers and any future unit test can
///       include it directly.
#pragma once

#include <VirtualShadowMap/VsmTypes.h>

#include <bit>
#include <cstdint>
#include <string>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The bit fields — the ONLY definition of the `PagesToRaster` layout
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bits of `PageX` inside the word (`7`): the smallest field that holds `0 .. KVsmLevel0DimPagesXY-1`.
///
/// `std::bit_width(128 - 1) == 7`, i.e. `log2(KVsmLevel0DimPagesXY)` (`VsmTypes.h:67-71`). Derived instead of
/// typed, so a future wider page grid widens the field rather than truncating the address; the
/// `static_assert`s of section 3 pin the result back to the frozen `7`.
inline constexpr std::uint32_t KVsmRasterPageXBits =
	static_cast<std::uint32_t>(std::bit_width(KVsmLevel0DimPagesXY - 1u));

/// @brief Shift of `PageX` inside the word (`0`): the field starts at the least significant bit.
inline constexpr std::uint32_t KVsmRasterPageXShift = 0u;

/// @brief Mask of `PageX` inside the word (`0x7F`).
inline constexpr std::uint32_t KVsmRasterPageXMask = (1u << KVsmRasterPageXBits) - 1u;

/// @brief Bits of `PageY` inside the word (`7`): the page grid is square, so it equals `PageX`'s width
///        (`VsmTypes.h:252-256` keeps both axes at `128 >> Mip`).
inline constexpr std::uint32_t KVsmRasterPageYBits = KVsmRasterPageXBits;

/// @brief Shift of `PageY` inside the word (`7`): immediately above `PageX`, no gap.
inline constexpr std::uint32_t KVsmRasterPageYShift = KVsmRasterPageXShift + KVsmRasterPageXBits;

/// @brief Mask of `PageY` inside the word (`0x7F`).
inline constexpr std::uint32_t KVsmRasterPageYMask = (1u << KVsmRasterPageYBits) - 1u;

/// @brief Bits of `Mip` inside the word (`3`): the smallest field that holds `0 .. KVsmMaxMipLevels-1`.
///
/// `std::bit_width(8 - 1) == 3`, i.e. `log2(KVsmMaxMipLevels)` (`VsmTypes.h:76-81`). Derived rather than
/// typed, so a future 16-level chain widens the field; section 3 pins the result to the frozen `3`.
inline constexpr std::uint32_t KVsmRasterMipBits =
	static_cast<std::uint32_t>(std::bit_width(KVsmMaxMipLevels - 1u));

/// @brief Shift of `Mip` inside the word (`14`): immediately above `PageY`.
inline constexpr std::uint32_t KVsmRasterMipShift = KVsmRasterPageYShift + KVsmRasterPageYBits;

/// @brief Mask of `Mip` inside the word (`0x7`).
inline constexpr std::uint32_t KVsmRasterMipMask = (1u << KVsmRasterMipBits) - 1u;

/// @brief Shift of `VsmId` inside the word (`17`): immediately above `Mip`.
inline constexpr std::uint32_t KVsmRasterVsmIdShift = KVsmRasterMipShift + KVsmRasterMipBits;

/// @brief Bits left for `VsmId` (`15`) once the page address and the mip have taken their fields.
inline constexpr std::uint32_t KVsmRasterVsmIdBits = 32u - KVsmRasterVsmIdShift;

/// @brief Mask of `VsmId` inside the word (`0x7FFF`).
inline constexpr std::uint32_t KVsmRasterVsmIdMask = (1u << KVsmRasterVsmIdBits) - 1u;

/// @brief Total bits the word encodes — must be exactly `32` (no padding, no undefined bit).
inline constexpr std::uint32_t KVsmRasterTotalBits =
	KVsmRasterPageXBits + KVsmRasterPageYBits + KVsmRasterMipBits + KVsmRasterVsmIdBits;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The codec — one encoder and one decoder, used by the host and (as generated GLSL) by every kernel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One page to raster, decoded: exactly the four fields the page clip and the projection lookup need.
struct FVsmPageToRaster
{
	/// @brief Virtual shadow map the page belongs to (`0 .. KVsmRasterVsmIdMask`); also the index of its
	///        record in the projection SSBO (`FVsmGpuPageWorkItemDesc::ProjectionBuffer`).
	std::uint32_t VsmId = 0;

	/// @brief Mip level of the page (`0 .. KVsmMaxMipLevels-1`): the page GRID is `128 >> Mip` per edge.
	std::uint32_t Mip = 0;

	/// @brief Virtual page address along x at `Mip` (`0 .. (128 >> Mip) - 1`).
	std::uint32_t PageX = 0;

	/// @brief Virtual page address along y at `Mip` (`0 .. (128 >> Mip) - 1`).
	std::uint32_t PageY = 0;

	[[nodiscard]] constexpr bool operator==(const FVsmPageToRaster&) const noexcept = default;
};

/// @brief Packs one page identity into its `PagesToRaster` word.
///
/// The parameter order is `(VsmId, Mip, PageX, PageY)` — the identity's order, not the bit order; the bit
/// order is the one written down in section 1, and no caller may spell it a second time.
///
/// A field value wider than its field is SATURATED, never wrapped. That rule is carried over verbatim from
/// M4-C's frozen encoder, and it is a correctness rule rather than a guard against careless callers: a
/// wrapped `PageX` would silently name ANOTHER page, so the build pass would emit that page's clip matrix and
/// the raster would write a plausible but wrong shadow — the one failure mode this mechanism may never
/// produce. Saturation makes an out-of-range value show up as "the last page of the axis" instead. The GLSL
/// twin in `KVsmPageRasterPackingGlsl` spells the identical rule as `min(...)`, so both halves of the ABI
/// agree on out-of-range input as well as on valid input. Values that reach either encoder from this
/// mechanism are inside their fields by construction: `PageX/PageY < 128 >> Mip <= 128`,
/// `Mip <= KVsmMaxMipLevels-1`, and `VsmId < VsmCount`, which `FVsmGpuPageAllocator::Initialize` refuses to
/// let exceed `KVsmRasterVsmIdMask`.
[[nodiscard]] constexpr std::uint32_t VsmEncodePageToRaster(std::uint32_t VsmId, std::uint32_t Mip,
	std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	const std::uint32_t ClampedPageX = (PageX <= KVsmRasterPageXMask) ? PageX : KVsmRasterPageXMask;
	const std::uint32_t ClampedPageY = (PageY <= KVsmRasterPageYMask) ? PageY : KVsmRasterPageYMask;
	const std::uint32_t ClampedMip = (Mip <= KVsmRasterMipMask) ? Mip : KVsmRasterMipMask;
	const std::uint32_t ClampedVsmId = (VsmId <= KVsmRasterVsmIdMask) ? VsmId : KVsmRasterVsmIdMask;
	return (ClampedPageX << KVsmRasterPageXShift) | (ClampedPageY << KVsmRasterPageYShift)
		| (ClampedMip << KVsmRasterMipShift) | (ClampedVsmId << KVsmRasterVsmIdShift);
}

/// @brief Decodes a `PagesToRaster` word — the exact inverse of `VsmEncodePageToRaster`.
[[nodiscard]] constexpr FVsmPageToRaster VsmDecodePageToRaster(std::uint32_t Packed) noexcept
{
	FVsmPageToRaster Page;
	Page.VsmId = (Packed >> KVsmRasterVsmIdShift) & KVsmRasterVsmIdMask;
	Page.Mip = (Packed >> KVsmRasterMipShift) & KVsmRasterMipMask;
	Page.PageX = (Packed >> KVsmRasterPageXShift) & KVsmRasterPageXMask;
	Page.PageY = (Packed >> KVsmRasterPageYShift) & KVsmRasterPageYMask;
	return Page;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The build-time proofs of section 1 — the ABI cannot change without one of these failing
// ══════════════════════════════════════════════════════════════════════════════════════════════════

static_assert(KVsmRasterPageXBits == 7u && KVsmRasterPageYBits == 7u && KVsmRasterMipBits == 3u
		&& KVsmRasterVsmIdBits == 15u,
	"PagesToRaster is frozen at PageX[0:6], PageY[7:13], Mip[14:16], VsmId[17:31] — the packing PATTERN "
	"is UE's page-info word (Engine/Shaders/Private/VirtualShadowMaps/"
	"VirtualShadowMapPageAccessCommon.ush:330-350), the field split is this mechanism's");
static_assert(KVsmRasterPageXShift == 0u && KVsmRasterPageYShift == 7u && KVsmRasterMipShift == 14u
		&& KVsmRasterVsmIdShift == 17u,
	"the four fields are adjacent and in declaration order: PageX at bit 0, PageY at 7, Mip at 14, "
	"VsmId at 17");
static_assert(KVsmRasterTotalBits == 32u,
	"the word must encode exactly 32 bits: 7 + 7 + 3 + 15, no padding and no undefined bit");
static_assert(KVsmRasterVsmIdShift + KVsmRasterVsmIdBits == 32u,
	"the VsmId field must end exactly at bit 31");
static_assert((1u << KVsmRasterPageXBits) == KVsmLevel0DimPagesXY,
	"a page address must fit the level-0 page grid exactly (KVsmLevel0DimPagesXY = 128 pages per axis = "
	"7 bits, VsmTypes.h:67-71)");
static_assert((1u << KVsmRasterMipBits) == KVsmMaxMipLevels,
	"the mip field must hold every level of the chain (KVsmMaxMipLevels = 8 levels = 3 bits, "
	"VsmTypes.h:76-81)");
static_assert(KVsmLevel0DimPagesXY - 1u <= KVsmRasterPageXMask,
	"PageX must be able to name page 127 of the level-0 grid");
static_assert(KVsmLevel0DimPagesXY - 1u <= KVsmRasterPageYMask,
	"PageY must be able to name page 127 of the level-0 grid");
static_assert(KVsmMaxMipLevels - 1u <= KVsmRasterMipMask,
	"the Mip field must be able to name level 7 of the chain");
static_assert(KVsmMaxVsmCountDefault <= KVsmRasterVsmIdMask,
	"the VsmId field must be able to name every virtual shadow map the service's own bound allows "
	"(KVsmMaxVsmCountDefault = 41, VsmTypes.h:296-306)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The GLSL half of the ABI — generated from section 1, never typed beside it
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `PagesToRaster` ABI as GLSL 450: the eight masks/shifts, the decoded struct and both codecs.
///
/// Generated from section 1's constants with `std::to_string`, so a kernel cannot read a bit that
/// `VsmEncodePageToRaster` does not write. Both GPU stages that touch the word concatenate THIS text — the
/// allocator's `VsmEmitPageToRaster` (`VsmGpuPageAllocatorShaders.h`) and the work-item build kernel
/// (`VsmGpuPageWorkItemsShaders.h`) — so the GLSL side is single-sourced as well, not merely the numbers.
///
/// It contains no `#version` line and no `main`: it is a prelude, exactly like `KVsmCoreGlsl`
/// (`VsmShaders.h:51-125`), and it depends on no other fragment (every value it uses is emitted here).
#include "Shaders/KVsmPageRasterPackingBodyGlsl.glsl.h"

/// The eight masks/shifts come FIRST because they are `std::to_string` of section 1's constants and therefore
/// cannot be a static shader file; the decoded struct and both codecs are the pure `.glsl` above. Plan §1.4:
/// the concatenation is C++, each segment is its own file, and the assembled bytes are unchanged.
inline const std::string KVsmPageRasterPackingGlsl =
	std::string("// ── PagesToRaster: the M4-B -> M4-C page identity word "
		"(Public/VirtualShadowMap/VsmPageRasterPacking.h section 1) ──\n")
	+ "const uint VSM_RASTER_PAGE_X_MASK   = " + std::to_string(KVsmRasterPageXMask) + "u;\n"
	+ "const uint VSM_RASTER_PAGE_X_SHIFT  = " + std::to_string(KVsmRasterPageXShift) + "u;\n"
	+ "const uint VSM_RASTER_PAGE_Y_MASK   = " + std::to_string(KVsmRasterPageYMask) + "u;\n"
	+ "const uint VSM_RASTER_PAGE_Y_SHIFT  = " + std::to_string(KVsmRasterPageYShift) + "u;\n"
	+ "const uint VSM_RASTER_MIP_MASK      = " + std::to_string(KVsmRasterMipMask) + "u;\n"
	+ "const uint VSM_RASTER_MIP_SHIFT     = " + std::to_string(KVsmRasterMipShift) + "u;\n"
	+ "const uint VSM_RASTER_VSM_ID_MASK   = " + std::to_string(KVsmRasterVsmIdMask) + "u;\n"
	+ "const uint VSM_RASTER_VSM_ID_SHIFT  = " + std::to_string(KVsmRasterVsmIdShift) + "u;\n"
	+ KVsmPageRasterPackingBodyGlsl;

/// @brief The round trip the codec promises, pinned at compile time: `decode(encode(p)) == p` for every page
///        the mechanism can produce — the corner cases, the mip-0 grid's last page, and the coarsest level.
static_assert(VsmDecodePageToRaster(VsmEncodePageToRaster(0u, 0u, 0u, 0u))
		== FVsmPageToRaster{ 0u, 0u, 0u, 0u },
	"the codec must round-trip the identity (VsmId, Mip, PageX, PageY) = (0, 0, 0, 0)");
static_assert(VsmDecodePageToRaster(VsmEncodePageToRaster(KVsmMaxVsmCountDefault - 1u,
			KVsmMaxMipLevels - 1u, KVsmLevel0DimPagesXY - 1u, KVsmLevel0DimPagesXY - 1u))
		== FVsmPageToRaster{ KVsmMaxVsmCountDefault - 1u, KVsmMaxMipLevels - 1u,
			KVsmLevel0DimPagesXY - 1u, KVsmLevel0DimPagesXY - 1u },
	"the codec must round-trip the extreme page every field can hold (last VSM, mip 7, page 127)");
static_assert(VsmDecodePageToRaster(VsmEncodePageToRaster(KVsmRasterVsmIdMask, KVsmRasterMipMask,
			KVsmRasterPageXMask, KVsmRasterPageYMask))
		== FVsmPageToRaster{ KVsmRasterVsmIdMask, KVsmRasterMipMask, KVsmRasterPageXMask,
			KVsmRasterPageYMask },
	"the codec must round-trip the all-ones word: every field saturated to its own mask");
static_assert(VsmEncodePageToRaster(KVsmRasterVsmIdMask + 1u, KVsmRasterMipMask + 1u,
			KVsmRasterPageXMask + 1u, KVsmRasterPageYMask + 1u)
		== VsmEncodePageToRaster(KVsmRasterVsmIdMask, KVsmRasterMipMask, KVsmRasterPageXMask,
			KVsmRasterPageYMask),
	"an out-of-range field saturates to its mask instead of wrapping into a neighbouring field");

} // namespace Maho