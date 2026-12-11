/// @file
/// @brief The **painter** page-table update expander (Wave 3 / task W3-3, VT-03 深化 / VT-R06 / VT-R18).
///
/// What this header is for, in one paragraph: a residency change on ONE virtual page used to force
/// `RebuildPageTable` to walk the WHOLE chain (`Mip x Y x X`, plus an ancestor walk per texel -- about
/// 167 481 inner iterations for a `16 384^2` texture) and then re-upload it. This file ports the two
/// pieces of UE 5.6 that remove that cost from the critical path:
///
///   * `TexturePageMap.cpp:8-20` -- the **Morton sort key** `vAddress | (vLevel << 24)`, which makes
///     "every mapped page under this ancestor, at this mip" a contiguous, binary-searchable range;
///   * `TexturePageMap.cpp:373-435` (`LowerBound` / `UpperBound` / `EqualRange`) and `:462-534`
///     (`ExpandPageTableUpdatePainters`) plus `:545-660` (`ExpandPageTableUpdateMasked`) -- the
///     **painter algorithm**: an update is one square at its own level, re-projected at every finer mip,
///     with the mapped pages under it painted back ON TOP. The masked variant emits a DISJOINT list,
///     which is what lets the same list be applied by a GPU compute kernel (no two invocations ever
///     write the same page-table texel) as well as by the CPU shadow.
///
/// Why "mapped" is a small set here (and therefore why this cannot regress): in Maho a page is "mapped"
/// exactly when it is RESIDENT, and residency is capped by the physical pool (`PhysicalTilesX *
/// PhysicalTilesY` tiles, at most `32 * 32 == 1024`). The sorted key array is rebuilt once per frame from
/// that bounded set, so every expansion is `O(1024 log 1024 + #mapped_descendants)` -- INDEPENDENT of how
/// many pages the virtual texture has. That is the whole point of VT-03: the cost follows the *change*,
/// never the *texture*.
///
/// Red lines honoured here: no RHI, no Vulkan, no third-party header, no recursion (an explicit stack, so
/// a hostile geometry can never blow the call stack), no `Kind` naming, every loop bounded by an explicit
/// constant with a counted fallback instead of an unbounded walk.
#pragma once

#include <VirtualTexture/IVirtualTexture.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace Maho::VirtualTexture
{

// ── Geometry limits of the Morton address space ──────────────────────────────────────────────────
//
// `TexturePageMap.h:16-29` packs `vAddress:24 | vLogSize:8`. Maho keeps the SAME 24-bit address budget
// (`FMath::MortonCode2` of a 12-bit axis is 24 bits) because it must address a `16 384^2` virtual texture
// (`128 x 128` pages) with room to spare, and because a 32-bit key keeps `LowerBound`/`EqualRange` a pure
// integer binary search instead of a 64-bit compare loop.

/// @brief Bits of ONE axis of the Morton address space (`12` -> `4096` pages per axis).
inline constexpr std::uint32_t KVTPageMapAxisBits = 12;

/// @brief Largest page count the Morton key can address on each axis (`4096`).
inline constexpr std::uint32_t KVTPageMapMaxAxis = 1u << KVTPageMapAxisBits;

/// @brief Bits of the morton address (`2 * KVTPageMapAxisBits` == 24, the `vAddress:24` field).
inline constexpr std::uint32_t KVTPageMapAddressBits = 2u * KVTPageMapAxisBits;

/// @brief Bits of the level field (`8`, the `vLogSize:8`/`vLevel:8` field of the sort key).
inline constexpr std::uint32_t KVTPageMapLevelBits = 8;

/// @brief Shift of the level inside the sort key (`EncodeSortKey`: `Key = vAddress | vLevel << 24`).
inline constexpr std::uint32_t KVTPageMapLevelShift = KVTPageMapAddressBits;

/// @brief Mask of the morton address inside the sort key (`0x00FFFFFF`).
inline constexpr std::uint32_t KVTPageMapAddressMask = (1u << KVTPageMapAddressBits) - 1u;

/// @brief Deepest mip chain this expander accepts (mirrors the `vLevel:8` field, capped to something sane).
inline constexpr std::uint32_t KVTPageMapMaxLevels = 16;

/// @brief Upper bound on the rectangles ONE expansion may emit (a hostile geometry is counted, not run).
///
/// A conforming power-of-two page grid never needs more than `4^level` rectangles for a coarse update, and
/// the deepest legal Maho chain is 8 mips, so 4096 is two orders of magnitude of headroom; a texture that
/// needs more (a non-square grid whose clamped tail mips must be emitted per texel) is reported through
/// `DidOverflow()` and the caller falls back to ONE whole-chain upload -- counted, never silent.
inline constexpr std::uint32_t KVTPageMapMaxRectsPerExpand = 4096;

// ── Morton helpers (`FMath::MortonCode2` / `FMath::ReverseMortonCode2`) ──────────────────────────

/// @brief Interleaves the low bits of two coordinates (`FMath::MortonCode2`, the 2D 24-bit form).
[[nodiscard]] constexpr std::uint32_t VTPageMapMortonCode2(std::uint32_t X, std::uint32_t Y) noexcept
{
	// `FMath::MortonCode2` is "spread the low 16 bits of each axis into the even/odd bits"; the 24-bit
	// budget of the sort key is what caps an axis at 12 bits, which the `static_assert` below proves.
	std::uint32_t Code = 0u;
	for (std::uint32_t Bit = 0u; Bit < KVTPageMapAxisBits; ++Bit)
	{
		Code |= ((X >> Bit) & 1u) << (2u * Bit);
		Code |= ((Y >> Bit) & 1u) << (2u * Bit + 1u);
	}
	return Code;
}

/// @brief Reverses the interleave of `VTPageMapMortonCode2` for ONE axis (`FMath::ReverseMortonCode2`).
[[nodiscard]] constexpr std::uint32_t VTPageMapReverseMortonCode2(std::uint32_t Code) noexcept
{
	// `TexturePageMap.cpp` uses `FMath::ReverseMortonCode2`; `PageTableUpdate.usf:11-19` carries the same
	// constant sequence, which is the one reproduced here (mask, xor-shift, mask, ...) so the CPU and GPU
	// halves of the ABI agree bit for bit.
	Code &= 0x55555555u;
	Code = (Code ^ (Code >> 1u)) & 0x33333333u;
	Code = (Code ^ (Code >> 2u)) & 0x0F0F0F0Fu;
	Code = (Code ^ (Code >> 4u)) & 0x00FF00FFu;
	Code = (Code ^ (Code >> 8u)) & 0x0000FFFFu;
	return Code;
}

static_assert(VTPageMapMortonCode2(KVTPageMapMaxAxis - 1u, KVTPageMapMaxAxis - 1u)
		== KVTPageMapAddressMask,
	"the Morton key must tile all 24 address bits at the top of both axes (vAddress:24 of the sort key)");
static_assert(VTPageMapReverseMortonCode2(KVTPageMapAddressMask) == KVTPageMapMaxAxis - 1u,
	"the reverse interleave must recover the top of the axis from the all-ones morton address");
static_assert(KVTPageMapLevelShift == 24u && KVTPageMapLevelBits == 8u,
	"`EncodeSortKey` puts vLevel in bits 24..31 of the same word as the 24-bit address");

/// @brief `FTexturePageMap::EncodeSortKey` -- `Key = vAddress | (vLevel << 24)`.
[[nodiscard]] constexpr std::uint32_t VTEncodePageSortKey(std::uint32_t Level,
	std::uint32_t Address) noexcept
{
	return (Address & KVTPageMapAddressMask)
		| ((Level & ((1u << KVTPageMapLevelBits) - 1u)) << KVTPageMapLevelShift);
}

/// @brief `FTexturePageMap::DecodeSortKey` -- the level of a sort key.
[[nodiscard]] constexpr std::uint32_t VTDecodePageSortKeyLevel(std::uint32_t Key) noexcept
{
	return (Key >> KVTPageMapLevelShift) & ((1u << KVTPageMapLevelBits) - 1u);
}

/// @brief `FTexturePageMap::DecodeSortKey` -- the morton address of a sort key.
[[nodiscard]] constexpr std::uint32_t VTDecodePageSortKeyAddress(std::uint32_t Key) noexcept
{
	return Key & KVTPageMapAddressMask;
}

/// @brief One page whose residency changed this frame (`{mip, x, y}`, the unit of a painter update).
struct FVTPageUpdate
{
	std::uint32_t MipLevel = 0;
	std::uint32_t PageX    = 0;
	std::uint32_t PageY    = 0;
};

static_assert(sizeof(FVTPageUpdate) == 12u, "a page update is three words and stays a POD");

/// @brief ONE painter rectangle: "write `Entry0 | Entry1` into this aligned square of this page-table mip".
///
/// This is the ported `FPageTableUpdate` (`TexturePageMap.h`), with the two differences the Maho ABI
/// forces and which are improvements rather than omissions:
///
///   1. the update carries the ALREADY-PACKED page-table words instead of UE's `pTileLocation + vLevel`,
///      because Maho publishes TWO page-table layouts (`R32_UInt` `X:12|Y:12|Mip:7|Valid:1` for a
///      single-layer pool and the 15-bit UE packing inside `R32G32_UInt` for a multi-layer one). Packing
///      happens ONCE, on the CPU, in `WritePageEntry` -- so the GPU kernel and the CPU shadow are provably
///      writing the same bytes instead of two independent encoders.
///   2. `PageX / PageY / ExtentLog2` are expressed in the DESTINATION mip's page units, so the square is
///      `[PageX, PageX + 2^ExtentLog2) x [PageY, ...)`. `ExtentLog2 == 0` is the common case (one texel).
///
/// The value of `Entry0 / Entry1` is the NEAREST RESIDENT ANCESTOR of the updated page. That is uniform for
/// every texel of every rectangle this struct comes from (all pages under one ancestor share its ancestor
/// chain), which is what makes a rectangle a single `fill` on the CPU and a single `imageStore` sequence on
/// the GPU.
struct FVTPageTableUpdateRect
{
	/// @brief Destination page-table mip level.
	std::uint32_t MipLevel = 0;

	/// @brief Left edge in that mip's page coordinates.
	std::uint32_t PageX = 0;

	/// @brief Top edge in that mip's page coordinates.
	std::uint32_t PageY = 0;

	/// @brief `log2` of the square's edge in that mip's pages (`0` == one texel).
	std::uint32_t ExtentLog2 = 0;

	/// @brief The page-table words to write (`TableWords == 1` uses `Entry0` only).
	std::uint32_t Entry0 = 0;
	std::uint32_t Entry1 = 0;

	/// @brief Edge of the square in destination pages (`1 << ExtentLog2`).
	[[nodiscard]] constexpr std::uint32_t GetExtent() const noexcept { return 1u << ExtentLog2; }

	/// @brief Exclusive right edge.
	[[nodiscard]] constexpr std::uint32_t GetMaxX() const noexcept { return PageX + GetExtent(); }

	/// @brief Exclusive bottom edge.
	[[nodiscard]] constexpr std::uint32_t GetMaxY() const noexcept { return PageY + GetExtent(); }
};

static_assert(sizeof(FVTPageTableUpdateRect) == 24u,
	"a painter rectangle is six words: it is memcpy'd into the CpuToGpu update list verbatim");
static_assert(std::is_trivially_copyable_v<FVTPageTableUpdateRect>,
	"a painter rectangle crosses into the update-list buffer as raw bytes");

/// @brief The GPU update-list record: EXACTLY the `uint4` element UE's `PageTableUpdate.usf:42` reads,
///        with Maho's field split.
///
/// `x = PageX | PageY << 13 | ExtentLog2 << 26`, `y = Entry0`, `z = Entry1`, `w = 0` (reserved, kept so the
/// stride is 16 bytes and a future field costs no ABI break). 13 bits per axis covers the `4096` pages an
/// axis can hold; 4 bits of extent covers any mip chain Maho can build.
struct FVTPageTableGpuUpdate
{
	std::uint32_t Packed = 0;
	std::uint32_t Entry0 = 0;
	std::uint32_t Entry1 = 0;
	std::uint32_t Reserved = 0;
};

inline constexpr std::uint32_t KVTPageMapGpuPageXShift = 0u;
inline constexpr std::uint32_t KVTPageMapGpuPageYShift = 13u;
inline constexpr std::uint32_t KVTPageMapGpuExtentShift = 26u;
inline constexpr std::uint32_t KVTPageMapGpuPageMask = 0x1FFFu;   // 13 bits
inline constexpr std::uint32_t KVTPageMapGpuExtentMask = 0xFu;    // 4 bits

static_assert(2u * 13u + 4u <= 32u,
	"PageX(13) + PageY(13) + ExtentLog2(4) must tile one 32-bit word");
static_assert((1u << 13u) >= KVTPageMapMaxAxis,
	"the GPU packing's 13-bit axis must address every page the Morton space can hold");
static_assert(sizeof(FVTPageTableGpuUpdate) == 16u,
	"the GPU update record is a `uint4` -- the stride `PageTableUpdate.usf` reads");

/// @brief Packs one painter rectangle into its GPU update-list record.
[[nodiscard]] constexpr FVTPageTableGpuUpdate VTPackPageTableGpuUpdate(
	const FVTPageTableUpdateRect& Rect) noexcept
{
	FVTPageTableGpuUpdate Out;
	Out.Packed = ((Rect.PageX & KVTPageMapGpuPageMask) << KVTPageMapGpuPageXShift)
		| ((Rect.PageY & KVTPageMapGpuPageMask) << KVTPageMapGpuPageYShift)
		| ((Rect.ExtentLog2 & KVTPageMapGpuExtentMask) << KVTPageMapGpuExtentShift);
	Out.Entry0   = Rect.Entry0;
	Out.Entry1   = Rect.Entry1;
	Out.Reserved = 0u;
	return Out;
}

// ── Shifted-tree updates (`ExpandPageTableUpdatePainters` / `...Masked`) ─────────────────────────

/// @brief The CPU half of the painter algorithm: expand ONE changed page into the DISJOINT list of
///        page-table rectangles that reproduce "nearest resident ancestor" for its whole subtree.
///
/// Usage (exactly the order the module uses, and the order UE's `FVirtualTextureSystem` uses):
/// @code
///   Map.Reset(PageCountX, PageCountY, MipCount);
///   Map.BeginBuild();
///   for (each resident page) Map.AddMapped(mip, x, y);   // <= the pool's tile count, never the VT size
///   Map.EndBuild();
///   Map.Expand({ mip, x, y }, Entry0, Entry1, Rects);    // Rects now covers the subtree, disjointly
/// @endcode
///
/// Threading: an instance is owned by ONE frame-thread record (`FVirtualTextureRecord`) and is never shared;
/// nothing here is atomic on purpose, because the cross-thread boundary in this plugin is the request
/// enqueue (`FVTRegistrySnapshot`), not the page map.
class FVirtualTexturePageMap
{
public:
	/// @brief (Re)initialises the map for one registration's page grid.
	///
	/// The per-mip page sizes come from `VirtualTextureCodec::GetMipPageCounts`, i.e. the SAME ceil-halving
	/// chain the codec and the page-table texture use, so "which mip is conforming" is decided against the
	/// real grid rather than against an assumed power of two.
	void Reset(std::uint32_t InPageCountX, std::uint32_t InPageCountY, std::uint32_t InMipCount)
	{
		PageCountX = (std::max)(1u, (std::min)(InPageCountX, KVTPageMapMaxAxis));
		PageCountY = (std::max)(1u, (std::min)(InPageCountY, KVTPageMapMaxAxis));
		MipCount   = (std::max)(1u, (std::min)(InMipCount, KVTPageMapMaxLevels));

		MipWidth.assign(MipCount, 1u);
		MipHeight.assign(MipCount, 1u);
		MipConforming.assign(MipCount, 0u);
		for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
		{
			std::uint32_t Width  = 0;
			std::uint32_t Height = 0;
			VirtualTextureCodec::GetMipPageCounts(PageCountX, PageCountY, Mip, Width, Height);
			MipWidth[Mip]  = (std::max)(1u, Width);
			MipHeight[Mip] = (std::max)(1u, Height);
			// A "conforming" mip is one where the ceil-halved grid is exactly `PageCount >> mip`: only then
			// is a power-of-two square guaranteed to stay inside the grid, which is what lets the quadtree
			// subtraction below run without per-texel clamping.
			MipConforming[Mip] = ((MipWidth[Mip] == (std::max)(1u, PageCountX >> Mip))
				&& (MipHeight[Mip] == (std::max)(1u, PageCountY >> Mip))) ? 1u : 0u;
		}

		Keys.clear();
		Keys.reserve(1024u);
		Stack.clear();
		bOverflow = false;
	}

	/// @brief Starts a new "these are the mapped pages" build (clears the key array).
	void BeginBuild()
	{
		Keys.clear();
		bBuilt = false;
	}

	/// @brief Adds one MAPPED page (i.e. one resident page) to the sorted key set.
	void AddMapped(std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY)
	{
		if (MipLevel >= MipCount)
		{
			return;
		}
		const std::uint32_t Address = MakeAddress(MipLevel, PageX, PageY);
		if (Address == KInvalidAddress)
		{
			return;
		}
		Keys.push_back(VTEncodePageSortKey(MipLevel, Address));
	}

	/// @brief Sorts the key set (`BuildSortedKeys`, `TexturePageMap.cpp:373-435`'s precondition).
	void EndBuild()
	{
		std::sort(Keys.begin(), Keys.end());
		Keys.erase(std::unique(Keys.begin(), Keys.end()), Keys.end());
		bBuilt = true;
	}

	/// @brief `true` when `EndBuild` ran and the key array is searchable.
	[[nodiscard]] bool IsBuilt() const noexcept { return bBuilt; }

	/// @brief How many mapped pages the last `EndBuild` covered (an observable for the cost model).
	[[nodiscard]] std::size_t GetMappedCount() const noexcept { return Keys.size(); }

	/// @brief `true` when the last `Expand` hit `KVTPageMapMaxRectsPerExpand` (the caller must fall back).
	[[nodiscard]] bool DidOverflow() const noexcept { return bOverflow; }

	/// @brief Appends the DISJOINT painter rectangles of one changed page to `Out`.
	///
	/// `Entry0 / Entry1` are the packed page-table words of the changed page's nearest resident ancestor
	/// (computed ONCE by the caller through `WritePageEntry`); every rectangle of the expansion carries them,
	/// which is exactly `FPageTableUpdate::pTileLocation` in UE.
	///
	/// The emitted list is coarse-to-fine (`MipLevel` descending) and, WITHIN a mip, non-overlapping: two
	/// rectangles never share a texel. That property is what makes the list safe to apply from a GPU compute
	/// kernel, where there is no primitive-order guarantee for overlapping writes -- the reason UE needs its
	/// `ExpandPageTableUpdateMasked` sibling and the reason this port uses the masked expansion only.
	///
	/// @return How many rectangles were appended (`0` when the update was already fully represented by the
	///         mapped descendants, e.g. a re-dirty of a page whose whole subtree is resident and unchanged).
	std::size_t Expand(const FVTPageUpdate& Update, std::uint32_t Entry0, std::uint32_t Entry1,
		std::vector<FVTPageTableUpdateRect>& Out)
	{
		if (!bBuilt || Update.MipLevel >= MipCount)
		{
			return 0u;
		}
		const std::size_t StartCount = Out.size();

		// The update's OWN square: one texel at its own level. `Output[vLogSize].Add(Update)`.
		if (Update.PageX < MipWidth[Update.MipLevel] && Update.PageY < MipHeight[Update.MipLevel])
		{
			if (!PushRect(Out, Update.MipLevel, Update.PageX, Update.PageY, 0u, Entry0, Entry1))
			{
				return 0u;
			}
		}

		const std::uint32_t UpdateAddress = MakeAddress(Update.MipLevel, Update.PageX, Update.PageY);
		if (UpdateAddress == KInvalidAddress)
		{
			return Out.size() - StartCount;
		}

		// `SearchRange` is the running upper bound of the search window: keys are sorted by LEVEL first
		// (level lives in bits 24..31), so every finer level sits BEFORE every coarser one and the window
		// can only shrink as `Mip` decreases (`TexturePageMap.cpp:498`).
		std::size_t SearchRange = Keys.size();
		const std::uint32_t AncestorMask = (2u * Update.MipLevel >= 32u)
			? 0u
			: (~0u << (2u * Update.MipLevel));

		for (std::uint32_t Mip = Update.MipLevel; Mip > 0u;)
		{
			--Mip;
			const std::uint32_t SearchKey =
				VTEncodePageSortKey(Mip, UpdateAddress & AncestorMask);
			std::size_t DescendantMin = 0u;
			std::size_t DescendantMax = 0u;
			if (!EqualRange(0u, SearchRange, SearchKey, AncestorMask, DescendantMin, DescendantMax))
			{
				continue; // no mapped descendant at this mip: the square stays whole
			}
			SearchRange = DescendantMin;

			const std::uint32_t ExtentLog2 = Update.MipLevel - Mip;
			const std::uint32_t BaseX = Update.PageX << ExtentLog2;
			const std::uint32_t BaseY = Update.PageY << ExtentLog2;
			if (BaseX >= MipWidth[Mip] || BaseY >= MipHeight[Mip])
			{
				continue;
			}

			if (!MipConforming[Mip] || (BaseX + (1u << ExtentLog2)) > MipWidth[Mip]
				|| (BaseY + (1u << ExtentLog2)) > MipHeight[Mip])
			{
				// A clamped tail mip (a `16 384 x 4 096` texture, or any non-power-of-two grid): emit one
				// texel at a time and skip the mapped ones. The clipped region is always on a COARSE mip, so
				// this is bounded by that mip's page count -- and `PushRect` still enforces the hard cap.
				if (!EmitClamped(Out, Mip, BaseX, BaseY, ExtentLog2, DescendantMin, DescendantMax, Entry0,
						Entry1))
				{
					return 0u;
				}
				continue;
			}

			// The conforming path: subtract the mapped descendants from the coarse square, emitting the
			// complementary aligned quadtree cells (`ExpandPageTableUpdateMasked`'s ping-pong loop, rewritten
			// as one explicit stack so a hostile geometry can never recurse).
			//
			// The subtraction runs in MORTON address space, exactly like UE's loop: the key array is sorted by
			// morton address, a morton block of `2^L x 2^L` pages is the CONTIGUOUS address range
			// `[Base, Base + 4^L)`, and therefore "this pending quad is entirely before that descendant" is a
			// single integer comparison rather than a two-axis test that could disagree with the sort order.
			Stack.clear();
			Stack.push_back(FQuad{ VTPageMapMortonCode2(BaseX, BaseY), ExtentLog2 });
			for (std::size_t Index = DescendantMin; Index < DescendantMax; ++Index)
			{
				const std::uint32_t DescendantAddress = VTDecodePageSortKeyAddress(Keys[Index]);
				const std::uint32_t DescendantX = VTPageMapReverseMortonCode2(DescendantAddress) >> Mip;
				const std::uint32_t DescendantY = VTPageMapReverseMortonCode2(DescendantAddress >> 1u) >> Mip;
				if (!SubtractOne(Out, Mip, VTPageMapMortonCode2(DescendantX, DescendantY), Entry0, Entry1))
				{
					return 0u;
				}
			}
			FlushStack(Out, Mip, Entry0, Entry1);
			if (bOverflow)
			{
				return 0u;
			}
		}

		return Out.size() - StartCount;
	}

	/// @brief Self-audit: sorted + unique keys, every key in bounds, every mip table consistent.
	///
	/// Called by the module once per frame in debug builds and by the acceptance test after every frame; a
	/// `false` answer means the expander's invariants broke and the caller must fall back to a whole-chain
	/// rebuild rather than trust a partial rectangle list.
	[[nodiscard]] bool IsConsistent() const noexcept
	{
		if (MipCount == 0u || MipWidth.size() != MipCount || MipHeight.size() != MipCount
			|| MipConforming.size() != MipCount)
		{
			return false;
		}
		for (std::size_t Index = 0; Index < Keys.size(); ++Index)
		{
			if (Index > 0u && Keys[Index] <= Keys[Index - 1u])
			{
				return false; // not strictly increasing: the sort/unique precondition broke
			}
			const std::uint32_t Level   = VTDecodePageSortKeyLevel(Keys[Index]);
			const std::uint32_t Address = VTDecodePageSortKeyAddress(Keys[Index]);
			if (Level >= MipCount)
			{
				return false;
			}
			const std::uint32_t X = VTPageMapReverseMortonCode2(Address) >> Level;
			const std::uint32_t Y = VTPageMapReverseMortonCode2(Address >> 1u) >> Level;
			if (X >= MipWidth[Level] || Y >= MipHeight[Level])
			{
				return false;
			}
		}
		return true;
	}

	/// @brief The page grid the map was reset with (published for diagnostics / the module's logs).
	[[nodiscard]] std::uint32_t GetPageCountX() const noexcept { return PageCountX; }
	[[nodiscard]] std::uint32_t GetPageCountY() const noexcept { return PageCountY; }
	[[nodiscard]] std::uint32_t GetMipCount() const noexcept { return MipCount; }

private:
	/// @brief `0xFFFFFFFF` == "the address could not be formed" (mirrors `FTexturePageMap`'s `~0u`).
	static constexpr std::uint32_t KInvalidAddress = 0xFFFFFFFFu;

	/// @brief One aligned square during the quadtree subtraction (`FPageTableUpdate` in UE's masked loop).
	///
	/// Identified by its MORTON base address in the destination mip's page units, because a `2^L x 2^L`
	/// aligned block is the CONTIGUOUS morton range `[Base, Base + 4^L)` -- the property that turns the whole
	/// subtraction into integer comparisons that agree with the sort order of `Keys`.
	struct FQuad
	{
		std::uint32_t MortonBase = 0;
		std::uint32_t ExtentLog2 = 0;

		/// @brief Addresses covered (`4^ExtentLog2`).
		[[nodiscard]] constexpr std::uint32_t Span() const noexcept
		{
			return 1u << (2u * ExtentLog2);
		}

		/// @brief Exclusive end address.
		[[nodiscard]] constexpr std::uint32_t End() const noexcept { return MortonBase + Span(); }

		[[nodiscard]] std::uint32_t PageX() const noexcept
		{
			return VTPageMapReverseMortonCode2(MortonBase);
		}

		[[nodiscard]] std::uint32_t PageY() const noexcept
		{
			return VTPageMapReverseMortonCode2(MortonBase >> 1u);
		}
	};

	/// @brief Morton address of a page, in LEVEL-0 page units (`vPageX << vLevel`, `VT-R18`).
	///
	/// Expressing every level in level-0 units is what makes "all descendants of this ancestor" a single
	/// masked comparison: the top `2 * vLevel` morton bits ARE the ancestor's address.
	[[nodiscard]] std::uint32_t MakeAddress(std::uint32_t MipLevel, std::uint32_t PageX,
		std::uint32_t PageY) const noexcept
	{
		// Guard BEFORE the shift: `PageX << MipLevel` on an out-of-range page would wrap into a valid-looking
		// address of a DIFFERENT subtree, which is exactly the class of silent aliasing this expander must
		// never produce. `MipLevel >= KVTPageMapAxisBits` leaves no room for a level-0 coordinate at all.
		if (MipLevel >= KVTPageMapAxisBits
			|| PageX >= (KVTPageMapMaxAxis >> MipLevel)
			|| PageY >= (KVTPageMapMaxAxis >> MipLevel))
		{
			return KInvalidAddress;
		}
		return VTPageMapMortonCode2(PageX << MipLevel, PageY << MipLevel);
	}

	/// @brief `FTexturePageMap::LowerBound` -- first index in `[Min,Max)` whose masked key is `>= SearchKey`.
	[[nodiscard]] std::size_t LowerBound(std::size_t Min, std::size_t Max, std::uint32_t SearchKey,
		std::uint32_t Mask) const noexcept
	{
		while (Min != Max)
		{
			const std::size_t Mid = Min + (Max - Min) / 2u;
			const std::uint32_t Key = Keys[Mid] & Mask;
			if (SearchKey <= Key)
			{
				Max = Mid;
			}
			else
			{
				Min = Mid + 1u;
			}
		}
		return Min;
	}

	/// @brief `FTexturePageMap::UpperBound` -- first index in `[Min,Max)` whose masked key is `> SearchKey`.
	[[nodiscard]] std::size_t UpperBound(std::size_t Min, std::size_t Max, std::uint32_t SearchKey,
		std::uint32_t Mask) const noexcept
	{
		while (Min != Max)
		{
			const std::size_t Mid = Min + (Max - Min) / 2u;
			const std::uint32_t Key = Keys[Mid] & Mask;
			if (SearchKey < Key)
			{
				Max = Mid;
			}
			else
			{
				Min = Mid + 1u;
			}
		}
		return Min;
	}

	/// @brief `FTexturePageMap::EqualRange` -- the half-open index range of one masked key.
	///
	/// `TexturePageMap.cpp:400-435` splits the straddling case into a lower and an upper bound so the whole
	/// range comes back from one `O(log N)` probe pair; that is reproduced verbatim (including the "range
	/// straddles `Mid`" early-out) because it is what keeps an expansion at `O(log N + matches)`.
	///
	/// @return `false` when no key matches (the caller then keeps the square whole).
	[[nodiscard]] bool EqualRange(std::size_t Min, std::size_t Max, std::uint32_t SearchKey,
		std::uint32_t Mask, std::size_t& OutMin, std::size_t& OutMax) const noexcept
	{
		while (Min != Max)
		{
			const std::size_t Mid = Min + (Max - Min) / 2u;
			const std::uint32_t Key = Keys[Mid] & Mask;
			if (SearchKey < Key)
			{
				Max = Mid;
			}
			else if (SearchKey > Key)
			{
				Min = Mid + 1u;
			}
			else
			{
				OutMin = LowerBound(Min, Mid, SearchKey, Mask);
				OutMax = UpperBound(Mid + 1u, Max, SearchKey, Mask);
				return true;
			}
		}
		return false;
	}

	/// @brief Appends one rectangle, enforcing `KVTPageMapMaxRectsPerExpand`.
	[[nodiscard]] bool PushRect(std::vector<FVTPageTableUpdateRect>& Out, std::uint32_t Mip,
		std::uint32_t PageX, std::uint32_t PageY, std::uint32_t ExtentLog2, std::uint32_t Entry0,
		std::uint32_t Entry1)
	{
		if (Out.size() >= static_cast<std::size_t>(KVTPageMapMaxRectsPerExpand))
		{
			bOverflow = true;
			return false;
		}
		FVTPageTableUpdateRect Rect;
		Rect.MipLevel   = Mip;
		Rect.PageX      = PageX;
		Rect.PageY      = PageY;
		Rect.ExtentLog2 = ExtentLog2;
		Rect.Entry0     = Entry0;
		Rect.Entry1     = Entry1;
		Out.push_back(Rect);
		return true;
	}

	/// @brief Emits every still-pending quad of the subtraction stack (they are entirely unmapped).
	void FlushStack(std::vector<FVTPageTableUpdateRect>& Out, std::uint32_t Mip, std::uint32_t Entry0,
		std::uint32_t Entry1)
	{
		while (!Stack.empty())
		{
			const FQuad Quad = Stack.back();
			Stack.pop_back();
			if (!PushRect(Out, Mip, Quad.PageX(), Quad.PageY(), Quad.ExtentLog2, Entry0, Entry1))
			{
				return;
			}
		}
	}

	/// @brief Subtracts ONE mapped texel from the pending quads, splitting a containing quad as needed.
	///
	/// The stack always holds a partition of the not-yet-emitted part of the square, ordered by morton
	/// address with the smallest pending quad on TOP. That is what makes the subtraction a single linear merge
	/// over the descendant range rather than a per-texel probe: once a pending quad lies entirely before the
	/// descendant it is emitted immediately, and once the descendant lies outside every pending quad the scan
	/// moves to the next descendant.
	/// @return `false` when the rectangle cap was hit (the caller aborts the expansion).
	[[nodiscard]] bool SubtractOne(std::vector<FVTPageTableUpdateRect>& Out, std::uint32_t Mip,
		std::uint32_t DescendantMorton, std::uint32_t Entry0, std::uint32_t Entry1)
	{
		while (!Stack.empty())
		{
			const FQuad Quad = Stack.back();

			// 1) The quad ends before the descendant: nothing inside it is mapped, emit it whole.
			if (Quad.End() <= DescendantMorton)
			{
				Stack.pop_back();
				if (!PushRect(Out, Mip, Quad.PageX(), Quad.PageY(), Quad.ExtentLog2, Entry0, Entry1))
				{
					return false;
				}
				continue;
			}
			// 2) The descendant is before this quad: every remaining pending quad is further up the address
			//    space, so the descendant is outside the un-emitted region entirely.
			if (DescendantMorton + 1u <= Quad.MortonBase)
			{
				return true;
			}
			// 3) The quad CONTAINS the descendant's texel (the two ranges overlap by construction above).
			if (Quad.ExtentLog2 == 0u)
			{
				// Exactly the descendant's texel: it keeps its own value, so the coarse paint is dropped.
				Stack.pop_back();
				return true;
			}
			// Split into the four children and retry. Pushed in REVERSE sibling order so the top of the stack
			// is the child with the smallest address (sibling 0 == (X, Y), 1 == (X + Half, Y), ...); a child's
			// morton address is `Parent + Sibling * 4^ChildLog2`.
			Stack.pop_back();
			const std::uint32_t ChildLog2   = Quad.ExtentLog2 - 1u;
			const std::uint32_t ChildSpan   = 1u << (2u * ChildLog2);
			for (std::uint32_t Sibling = 4u; Sibling > 0u; --Sibling)
			{
				Stack.push_back(FQuad{ Quad.MortonBase + (Sibling - 1u) * ChildSpan, ChildLog2 });
			}
		}
		return true;
	}

	/// @brief Emits a clamped (non-conforming) mip one texel at a time, skipping the mapped descendants.
	///
	/// Used only when a destination mip's ceil-halved grid is not `PageCount >> mip` (a `16 384 x 4 096`
	/// texture, or any non-power-of-two page grid), because there the quadtree squares would poke out of the
	/// page table. The clipped region always sits on a COARSE mip (a deep `ExtentLog2` needs a deep update
	/// level, and the deepest levels are the small ones), so this stays bounded by that mip's page count.
	[[nodiscard]] bool EmitClamped(std::vector<FVTPageTableUpdateRect>& Out, std::uint32_t Mip,
		std::uint32_t BaseX, std::uint32_t BaseY, std::uint32_t ExtentLog2, std::size_t DescendantMin,
		std::size_t DescendantMax, std::uint32_t Entry0, std::uint32_t Entry1)
	{
		const std::uint32_t Extent = (1u << ExtentLog2);
		const std::uint32_t MaxX = (std::min)(BaseX + Extent, MipWidth[Mip]);
		const std::uint32_t MaxY = (std::min)(BaseY + Extent, MipHeight[Mip]);
		for (std::uint32_t Y = BaseY; Y < MaxY; ++Y)
		{
			for (std::uint32_t X = BaseX; X < MaxX; ++X)
			{
				if (IsMappedAt(Mip, X, Y, DescendantMin, DescendantMax))
				{
					continue; // a mapped page keeps its own entry: the coarse paint must not overwrite it
				}
				if (!PushRect(Out, Mip, X, Y, 0u, Entry0, Entry1))
				{
					return false;
				}
			}
		}
		return true;
	}

	/// @brief Is the page `(Mip, X, Y)` in the mapped range `[DescendantMin, DescendantMax)`?
	///
	/// A binary search over the (level-sorted, morton-sorted) key array: shifting both axes by `Mip` preserves
	/// morton order (the low `2 * Mip` address bits are simply dropped), so the level-`Mip` slice of the array
	/// stays ordered by the destination mip's morton code and a plain probe answers in `O(log N)`.
	[[nodiscard]] bool IsMappedAt(std::uint32_t Mip, std::uint32_t X, std::uint32_t Y,
		std::size_t Min, std::size_t Max) const noexcept
	{
		const std::uint32_t Target = VTPageMapMortonCode2(X, Y);
		while (Min < Max)
		{
			const std::size_t Mid = Min + (Max - Min) / 2u;
			const std::uint32_t Address = VTDecodePageSortKeyAddress(Keys[Mid]);
			const std::uint32_t ProbeX  = VTPageMapReverseMortonCode2(Address) >> Mip;
			const std::uint32_t ProbeY  = VTPageMapReverseMortonCode2(Address >> 1u) >> Mip;
			const std::uint32_t Probe   = VTPageMapMortonCode2(ProbeX, ProbeY);
			if (Probe < Target)
			{
				Min = Mid + 1u;
			}
			else if (Probe > Target)
			{
				Max = Mid;
			}
			else
			{
				return true;
			}
		}
		return false;
	}

	std::uint32_t              PageCountX = 1;
	std::uint32_t              PageCountY = 1;
	std::uint32_t              MipCount   = 1;
	std::vector<std::uint32_t> MipWidth;
	std::vector<std::uint32_t> MipHeight;
	std::vector<std::uint8_t>  MipConforming;
	std::vector<std::uint32_t> Keys;
	std::vector<FQuad>         Stack;
	bool                       bBuilt    = false;
	bool                       bOverflow = false;
};

} // namespace Maho::VirtualTexture
