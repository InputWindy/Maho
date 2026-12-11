/// @file
/// @brief Wave 1 / W1-2 (shared base B3): `FStreamingRequestGpu`, the quantized priority protocol, the
///        64-bit 6-dimension request sort key, the zero-allocation dedupe list, the GPU feedback
///        compaction GLSL and the 4-deep non-blocking readback ring.
///
/// WHAT PROBLEM THIS SOLVES
///   Four subsystems (`VirtualTexture`, `NanoMesh`/`GPUDriven`, `VoxelSDF`, `SurfaceCache`) each produce
///   "I need page X of resource Y this frame" from a shader that runs once per PIXEL or per PROBE. On a
///   1080p view with 6 probes per pixel that is ~12 million requests per frame for a few thousand distinct
///   pages. A naive per-request CPU drain is bandwidth suicide, and a naive `atomicAdd` ring overflows.
///   UE 5.6 solves it with three separate mechanisms that this header unifies into ONE reusable contract:
///     1. a fixed 3-dword request record with a priority that fits in the top 32 bits
///        (`NaniteStreaming.ush:9-48`);
///     2. a GPU-side MurmurMix + open-addressing hash table that compacts the per-pixel flood into a
///        unique request array (`GPUFeedbackCompaction.usf:69-180`);
///     3. a 4-deep multi-buffered non-blocking readback manager
///        (`NaniteStreamingManager.cpp:1015-1127`).
///   On the CPU side the same idea is the zero-allocation open-addressing page list
///   (`UniquePageList.h:26-84`) and the 64-bit tile priority key (`VirtualTextureShared.h:55-123`).
///
/// WHY "parent closure at Priority + 1" matters:
///   A page cannot be made resident unless its PARENT mip chain is resident (a virtual texture sampling mip
///   3 through a missing mip 2 reads garbage). So every request automatically promotes its parent to
///   `Priority + 1`. The quantizer therefore reserves the TOP 32 priority values (`0xFFFFFFE0 ..
///   0xFFFFFFFF`) so a parent promotion can never carry into the category bits that select the request
///   kind. `KStreamingMaxPriorityBeforeParents` is that ceiling.
///
/// @note PURE MECHANISM and CPU-COMPLETE: every container here (`TUniquePageList`, the sort key, the
///       quantizer, the readback ring's bookkeeping) works with NO device at all. Only the ring's
///       `Initialize` / `QueueReadback` / `LockLatest` name `IRHI`, and they are header-only wrappers, so
///       this header adds no import entry to the PE table of any consumer.
/// @note Naming discipline: classification enums / fields are `...Type`, never `Kind`.
#pragma once

#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <span>
#include <type_traits>
#include <vector>

#if defined(__has_include)
#	if __has_include(<Diag/IDiag.h>)
#		include <Diag/IDiag.h>
#		define MAHO_STREAMINGCORE_HAS_DIAG 1
#	endif
#endif

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The unified 3-dword request protocol (ported from UE 5.6 NaniteStreaming.ush:9-48)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many of the 32 resource-id bits the request KIND occupies (`2` -> 4 categories).
///
/// Ported from UE 5.6 `NaniteStreaming.ush:31`: `RuntimeResourceID_Magic = RuntimeResourceID <<
/// NANITE_STREAMING_REQUEST_MAGIC_BITS`, i.e. the category lives in the TOP bits of word 0 so the rest of
/// the word is a plain resource id the producer can also read as a number.
inline constexpr std::uint32_t KStreamingRequestCategoryBits = 2u;

/// @brief Number of request categories (`4`): VT page / NanoMesh page / SDF brick / surface-cache card.
inline constexpr std::uint32_t KStreamingRequestCategoryCount = 1u << KStreamingRequestCategoryBits;

/// @brief Bit 30 of word 0 selects the category (`Category << 30`).
inline constexpr std::uint32_t KStreamingRequestCategoryShift = 32u - KStreamingRequestCategoryBits;

/// @brief Bits `[0 .. 29]` of word 0: the resource id (`2^30 - 1` is the largest legal id).
inline constexpr std::uint32_t KStreamingResourceIdMask = (1u << KStreamingRequestCategoryShift) - 1u;

/// @brief Bits of word 1 that hold `NumPages` (`12` -> up to 4095 pages per request).
inline constexpr std::uint32_t KStreamingNumPagesBits = 12u;

/// @brief The largest number of contiguous pages one request may cover (`4095`).
inline constexpr std::uint32_t KStreamingMaxPagesPerRequest = (1u << KStreamingNumPagesBits) - 1u;

/// @brief Bits `[0 .. 11]` of word 1: the page count.
inline constexpr std::uint32_t KStreamingNumPagesMask = KStreamingMaxPagesPerRequest;

/// @brief Bits `[12 .. 31]` of word 1: the first page index (`2^20 - 1`).
inline constexpr std::uint32_t KStreamingPageStartShift = KStreamingNumPagesBits;

/// @brief The largest first-page index a request may name (`1 048 575`).
inline constexpr std::uint32_t KStreamingMaxPageStart = (1u << (32u - KStreamingNumPagesBits)) - 1u;

/// @brief The quantizer's floor (`1`): `0` is reserved as "empty" by the GPU hash table.
inline constexpr std::uint32_t KStreamingMinPriority = 1u;

/// @brief The quantizer's ceiling (`0xFFFFFFE0`): the top 32 values are reserved for parent promotion.
///
/// Ported from UE 5.6 `NaniteStreaming.ush:33`: `clamp(..., MinPriority, NANITE_MAX_PRIORITY_BEFORE_PARENTS)`
/// where `NANITE_MAX_PRIORITY_BEFORE_PARENTS == 0xFFFFFFE0` (`NaniteDefinitions.h`). `+31` (the largest
/// parent bump) therefore cannot overflow into a different category -- see
/// `static_assert` below, which is the compile-time proof of that claim.
inline constexpr std::uint32_t KStreamingMaxPriorityBeforeParents = 0xFFFFFFE0u;

/// @brief How many priority values the parent closure may consume (`32`).
inline constexpr std::uint32_t KStreamingReservedParentPrioritySlots =
	std::numeric_limits<std::uint32_t>::max() - KStreamingMaxPriorityBeforeParents + 1u;

/// @brief The compile-time proof that a parent bump can never leave the priority word.
static_assert(KStreamingMaxPriorityBeforeParents + (KStreamingReservedParentPrioritySlots - 1u)
		== std::numeric_limits<std::uint32_t>::max(),
	"the reserved top slots must be exactly the headroom above the quantizer ceiling");
static_assert(KStreamingReservedParentPrioritySlots == 32u,
	"UE 5.6 reserves 32 priority values for the parent closure (+1 .. +31)");

/// @brief The ONE streaming request record (16 B, `std430`-friendly, trivially copyable).
///
/// Word 0 (`ResourceId_Category`) = `(Category << 30) | ResourceId`  -- ported from
///   `NaniteStreaming.ush:44` (`Request.RuntimeResourceID_Magic = RuntimeResourceID` in the non-sanity
///   build, i.e. the plain id; the category is folded into the top bits of the SAME word).
/// Word 1 (`PageStart_NumPages`) = `(PageStart << 12) | NumPages` -- ported from
///   `NaniteStreaming.ush:45` (`(StartPageIndex << NANITE_MAX_GROUP_PARTS_BITS) | NumPages`).
/// Word 2 (`QuantizedPriority`) -- ported from `NaniteStreaming.ush:46` + `:33`.
/// Word 3 is a PAD so the record is 16 B: every GPU-side array of these strides on a `vec4`, which keeps
///   the compaction kernel's indexing a shift instead of a multiply and keeps the CPU -> GPU upload
///   free of per-element copies.
struct alignas(16) FStreamingRequestGpu
{
	std::uint32_t ResourceId_Category  = 0;
	std::uint32_t PageStart_NumPages   = 0;
	std::uint32_t QuantizedPriority    = KStreamingMinPriority;
	std::uint32_t Reserved             = 0;

	/// @brief The request category (`0 .. 3`).
	[[nodiscard]] constexpr std::uint32_t GetCategory() const noexcept
	{
		return (ResourceId_Category >> KStreamingRequestCategoryShift) & (KStreamingRequestCategoryCount - 1u);
	}

	/// @brief The resource id the request addresses (page tables are per resource).
	[[nodiscard]] constexpr std::uint32_t GetResourceId() const noexcept
	{
		return ResourceId_Category & KStreamingResourceIdMask;
	}

	/// @brief The first page index of the range.
	[[nodiscard]] constexpr std::uint32_t GetPageStart() const noexcept
	{
		return (PageStart_NumPages >> KStreamingPageStartShift) & KStreamingMaxPageStart;
	}

	/// @brief How many contiguous pages the request covers (`>= 1` for a legal request).
	[[nodiscard]] constexpr std::uint32_t GetNumPages() const noexcept
	{
		return PageStart_NumPages & KStreamingNumPagesMask;
	}

	/// @brief `(ResourceId, PageStart)`, the tie-break pair of the 6-dimension sort key.
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return GetNumPages() != 0u && GetPageStart() <= KStreamingMaxPageStart;
	}
};

static_assert(std::is_trivially_copyable_v<FStreamingRequestGpu>,
	"a streaming request crosses the CPU <-> GPU boundary as raw bytes");
static_assert(alignof(FStreamingRequestGpu) == 16,
	"the request must start on a vec4 boundary for the compaction kernel's 4-word stride");
static_assert(sizeof(FStreamingRequestGpu) == 16,
	"the request is exactly one vec4 (3 protocol words + 1 pad) -- a 12 B stride would break the shift");
static_assert(offsetof(FStreamingRequestGpu, ResourceId_Category) == 0, "ABI: word 0 is the id + category");
static_assert(offsetof(FStreamingRequestGpu, PageStart_NumPages) == 4, "ABI: word 1 is the page range");
static_assert(offsetof(FStreamingRequestGpu, QuantizedPriority) == 8, "ABI: word 2 is the priority");

/// @brief Packs the protocol words of a request (the ONLY place the bit fields are written).
[[nodiscard]] constexpr FStreamingRequestGpu MakeStreamingRequest(std::uint32_t Category,
	std::uint32_t ResourceId, std::uint32_t PageStart, std::uint32_t NumPages,
	std::uint32_t QuantizedPriority) noexcept
{
	FStreamingRequestGpu Request;
	Request.ResourceId_Category =
		((Category & (KStreamingRequestCategoryCount - 1u)) << KStreamingRequestCategoryShift)
		| (ResourceId & KStreamingResourceIdMask);
	Request.PageStart_NumPages = ((PageStart & KStreamingMaxPageStart) << KStreamingPageStartShift)
		| (NumPages & KStreamingNumPagesMask);
	Request.QuantizedPriority = QuantizedPriority;
	return Request;
}

// ── The quantizer (CPU twin of the GLSL function below) ────────────────────────────────────────────

/// @brief `floatBitsToUint(Priority) >> 2`, with the negative / NaN guard the GLSL form spells
///        `max(fPriority, 0.0f)` (a NaN compares false against `0.0f`, so it maps to `0` here on both
///        sides instead of being an unspecified-order `max`).
[[nodiscard]] constexpr std::uint32_t StreamingPriorityBits(float Priority) noexcept
{
	// `!(Priority > 0.0f)` is true for NaN, for 0 and for negatives: one test, three cases, no UB.
	const float Sanitized = (Priority > 0.0f) ? Priority : 0.0f;
	return std::bit_cast<std::uint32_t>(Sanitized) >> 2;
}

/// @brief Quantizes a float priority into the frozen 32-bit request priority word.
///
/// Ported VERBATIM from UE 5.6 `NaniteStreaming.ush:33`:
///   `clamp((PriorityCategory << 30) | (asuint(Priority) >> 2), 1u, 0xFFFFFFE0u)`
/// The `clamp` is what keeps `Priority + 1` (parent closure) inside the reserved top 32 slots.
[[nodiscard]] constexpr std::uint32_t QuantizeStreamingPriority(std::uint32_t Category,
	float Priority) noexcept
{
	const std::uint32_t Combined =
		((Category & (KStreamingRequestCategoryCount - 1u)) << KStreamingRequestCategoryShift)
		| StreamingPriorityBits(Priority);
	return (std::clamp)(Combined, KStreamingMinPriority, KStreamingMaxPriorityBeforeParents);
}

/// @brief True when `Priority + Bump` still fits the priority word without touching the category bits.
[[nodiscard]] constexpr bool IsStreamingPriorityPromotable(std::uint32_t Priority,
	std::uint32_t Bump = 1u) noexcept
{
	return Priority <= KStreamingMaxPriorityBeforeParents && Bump <= KStreamingReservedParentPrioritySlots
		&& Priority <= std::numeric_limits<std::uint32_t>::max() - Bump;
}

/// @brief The parent-closure priority of `Priority`: `+1`, saturated at the reserved ceiling.
[[nodiscard]] constexpr std::uint32_t PromoteStreamingPriority(std::uint32_t Priority,
	std::uint32_t Bump = 1u) noexcept
{
	const std::uint64_t Sum = static_cast<std::uint64_t>(Priority) + static_cast<std::uint64_t>(Bump);
	return (Sum > KStreamingMaxPriorityBeforeParents) ? KStreamingMaxPriorityBeforeParents
													: static_cast<std::uint32_t>(Sum);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The 64-bit 6-dimension request priority sort key (ported from VirtualTextureShared.h:55-123)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bit layout of the packed key (highest bit = most important).
///
/// Ported from UE 5.6 `VirtualTextureShared.h:100-122` (`FVTRequestPriority`), whose union packs
/// `Locked : 1; Streaming : 1; ProducerPriority : 3; InvalidatePriority : 1; PagePriority : 32;` in
/// ascending address order -- which is why the last-named member is the most significant bit. The comment
/// there is explicit about it: "The order of these members is important : it defines the sort order".
///
/// | bit   | field                                                |
/// |-------|------------------------------------------------------|
/// | 63    | `bLocked`  (a manually pinned page outranks everything) |
/// | 62    | `bStreaming` (a streaming page outranks a resident-request one) |
/// | 61..59| `ProducerPriority` (3 bits, 0..7)                     |
/// | 58    | `bInvalidate` (a dirty page is re-baked before it is loaded) |
/// | 57..0 | `PagePriority = HitCount * (1 + MipLevel)` (58 bits) |
inline constexpr std::uint32_t KStreamingSortKeyLockedBit    = 63u;
inline constexpr std::uint32_t KStreamingSortKeyStreamingBit = 62u;
inline constexpr std::uint32_t KStreamingSortKeyProducerShift = 59u;
inline constexpr std::uint32_t KStreamingSortKeyProducerBits  = 3u;
inline constexpr std::uint32_t KStreamingSortKeyProducerMax   = 7u;
inline constexpr std::uint32_t KStreamingSortKeyInvalidateBit = 58u;
inline constexpr std::uint32_t KStreamingSortKeyPagePriorityBits = 58u;

/// @brief The `PagePriority` field mask (`2^58 - 1`).
inline constexpr std::uint64_t KStreamingSortKeyPagePriorityMask =
	(std::uint64_t{ 1 } << KStreamingSortKeyPagePriorityBits) - 1u;

/// @brief The inputs of the key (one dimension per field, all clamped, none implicit).
struct FStreamingSortKeyInput
{
	bool          bLocked          = false;
	bool          bStreaming       = false;
	std::uint32_t ProducerPriority = 0; ///< `0 .. 7` (UE's `EVTProducerPriority`)
	bool          bInvalidate      = false;
	std::uint32_t HitCount         = 1;
	std::uint32_t MipLevel         = 0;
	std::uint32_t ResourceId       = 0; ///< NOT packed: the deterministic tie-break below
	std::uint32_t PageIndex        = 0; ///< NOT packed: the deterministic tie-break below
};

/// @brief `PagePriority = HitCount * (1 + MipLevel)`, saturated to the 58-bit field.
///
/// Ported from UE 5.6 `VirtualTextureShared.h:104` ("Page priority depends on the number of requests and
/// the mip level (higher mips come first)"): the `1 +` means a level-0 page requested once still scores 1,
/// so it can never tie with an empty slot.
[[nodiscard]] constexpr std::uint64_t ComputeStreamingPagePriority(std::uint32_t HitCount,
	std::uint32_t MipLevel) noexcept
{
	const std::uint64_t Product = static_cast<std::uint64_t>(HitCount)
		* (static_cast<std::uint64_t>(MipLevel) + 1u);
	return (Product > KStreamingSortKeyPagePriorityMask) ? KStreamingSortKeyPagePriorityMask : Product;
}

/// @brief Packs the 6-dimension key: `Locked > Streaming > Producer > Invalidate > PagePriority`.
[[nodiscard]] constexpr std::uint64_t PackStreamingSortKey(const FStreamingSortKeyInput& In) noexcept
{
	std::uint64_t Key = 0;
	if (In.bLocked)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyLockedBit);
	}
	if (In.bStreaming)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyStreamingBit);
	}
	const std::uint64_t Producer = static_cast<std::uint64_t>((std::min)(In.ProducerPriority,
		KStreamingSortKeyProducerMax));
	Key |= (Producer << KStreamingSortKeyProducerShift);
	if (In.bInvalidate)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyInvalidateBit);
	}
	Key |= ComputeStreamingPagePriority(In.HitCount, In.MipLevel) & KStreamingSortKeyPagePriorityMask;
	return Key;
}

/// @brief A packed key plus its identity, so the ordering is TOTAL (never depends on insertion order).
struct FStreamingSortKey
{
	std::uint64_t Packed     = 0;
	std::uint32_t ResourceId = 0;
	std::uint32_t PageIndex  = 0;
};

static_assert(std::is_trivially_copyable_v<FStreamingSortKey> && sizeof(FStreamingSortKey) == 16,
	"a sort key is a plain 16 B value: it is stored in arrays and compared on a hot path");

/// @brief Builds the full key (packed priority + identity tie-break).
[[nodiscard]] constexpr FStreamingSortKey MakeStreamingSortKey(const FStreamingSortKeyInput& In) noexcept
{
	FStreamingSortKey Key;
	Key.Packed     = PackStreamingSortKey(In);
	Key.ResourceId = In.ResourceId;
	Key.PageIndex  = In.PageIndex;
	return Key;
}

/// @brief `true` when `Lhs` must be PROCESSED BEFORE `Rhs`.
///
/// Descending packed priority (the biggest priority wins), then ASCENDING `(ResourceId, PageIndex)`.
/// The tie-break is not cosmetic: two requests with the same priority are extremely common (the same page
/// requested twice at the same mip), and without a total order `std::sort` on two different machines (or
/// two runs) can emit them in either order -- which makes a "byte-identical determinism" regression
/// impossible to satisfy.
[[nodiscard]] constexpr bool IsStreamingSortKeyBefore(const FStreamingSortKey& Lhs,
	const FStreamingSortKey& Rhs) noexcept
{
	if (Lhs.Packed != Rhs.Packed)
	{
		return Lhs.Packed > Rhs.Packed;
	}
	if (Lhs.ResourceId != Rhs.ResourceId)
	{
		return Lhs.ResourceId < Rhs.ResourceId;
	}
	return Lhs.PageIndex < Rhs.PageIndex;
}

/// @brief `std::sort` comparator form of `IsStreamingSortKeyBefore`.
struct FStreamingSortKeyLess
{
	[[nodiscard]] constexpr bool operator()(const FStreamingSortKey& Lhs,
		const FStreamingSortKey& Rhs) const noexcept
	{
		return IsStreamingSortKeyBefore(Lhs, Rhs);
	}
};

/// @brief Extracts the 5 priority dimensions back out of a packed key (diagnostics / assertions).
[[nodiscard]] constexpr FStreamingSortKeyInput UnpackStreamingSortKey(std::uint64_t Packed) noexcept
{
	FStreamingSortKeyInput Out;
	Out.bLocked    = (Packed >> KStreamingSortKeyLockedBit) != 0u;
	Out.bStreaming = ((Packed >> KStreamingSortKeyStreamingBit) & 1u) != 0u;
	Out.ProducerPriority = static_cast<std::uint32_t>(
		(Packed >> KStreamingSortKeyProducerShift) & KStreamingSortKeyProducerMax);
	Out.bInvalidate = ((Packed >> KStreamingSortKeyInvalidateBit) & 1u) != 0u;
	Out.HitCount    = 1;
	Out.MipLevel    = 0;
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Murmur hashing (CPU twin of Hash.ush / MurmurFinalize32)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Murmur3 32-bit finalizer, ported from UE 5.6 `Hash.ush:17-25` (`MurmurMix`) and
///        `UnrealMathUtility.h` (`MurmurFinalize32`, the spelling `UniquePageList.h:53` uses).
[[nodiscard]] constexpr std::uint32_t MurmurMix32(std::uint32_t Hash) noexcept
{
	Hash ^= Hash >> 16;
	Hash *= 0x85ebca6bu;
	Hash ^= Hash >> 13;
	Hash *= 0xc2b2ae35u;
	Hash ^= Hash >> 16;
	return Hash;
}

/// @brief Murmur accumulate step, ported from UE 5.6 `Hash.ush:5-15` (`MurmurAdd`).
[[nodiscard]] constexpr std::uint32_t MurmurAdd32(std::uint32_t Hash, std::uint32_t Element) noexcept
{
	Element *= 0xcc9e2d51u;
	Element = (Element << 15) | (Element >> (32u - 15u));
	Element *= 0x1b873593u;
	Hash ^= Element;
	Hash = (Hash << 13) | (Hash >> (32u - 13u));
	Hash = Hash * 5u + 0xe6546b64u;
	return Hash;
}

/// @brief The GPU feedback key of one request: `MurmurAdd(MurmurMix(RidCategory), PageStart_NumPages)`.
///
/// Ported from UE 5.6 `GPUFeedbackCompaction.usf:76-83` (`GetHashKey(uint2)` =
/// `MurmurAdd(MurmurMix(PackedFeedback.x), PackedFeedback.y)`); our feedback record is the same two-word
/// shape, so the same two-input key is used. The priority is deliberately NOT hashed: two requests for the
/// same page at different priorities are the same page and must dedupe.
///
/// The low bit is forced to `1` so that `0` unambiguously means "EMPTY BUCKET" in the GPU hash table: the
/// whole lock-free claim protocol is a compare-and-swap against `0`, and a real request whose hash happened
/// to be `0` would otherwise be indistinguishable from an unclaimed bucket (and would be dropped by the emit
/// pass). The cost is half the key space, which is irrelevant for at most `2^20` live requests; the benefit
/// is that "no request is ever silently lost" is a structural property rather than a probability.
[[nodiscard]] constexpr std::uint32_t StreamingFeedbackHashKey(std::uint32_t ResourceId_Category,
	std::uint32_t PageStart_NumPages) noexcept
{
	return MurmurAdd32(MurmurMix32(ResourceId_Category), PageStart_NumPages) | 1u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The zero-allocation open-addressing unique page list (ported from UniquePageList.h:26-84)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Sentinel stored in a hash slot that has never been claimed (`0xFFFF`, UE's `0xffff`).
inline constexpr std::uint16_t KUniquePageEmptySlot = 0xFFFFu;

/// @brief Sentinel returned where a page index is not present (`0xFFFFFFFF`).
inline constexpr std::uint32_t KUniquePageInvalid = 0xFFFFFFFFu;

/// @brief A fixed-capacity, zero-heap-allocation dedupe table for page requests.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/VT/UniquePageList.h:26-84`:
///   - `MurmurFinalize32(Page) & (HashSize - 1)` for the home bucket,
///   - LINEAR probing (the next bucket is `+1`, not `+stride`), which is what makes the GPU twin's
///     `(Key + Step) & mask` walk identical,
///   - a `uint16` hash->index table plus parallel `Pages[]` / `Counts[]` arrays,
///   - the arrays are inline members (a `TUniquePageList` is one allocation-free object).
///
/// WHAT THIS ADDS over UE's version (the Wave 1 requirements):
///   - `MaxPriority` per entry (UE keeps only a count), because the 6-dimension sort needs the strongest
///     priority that ever hit the page, not just how often it was hit;
///   - `AddWithParentClosure(...)`, which inserts the parent page at `Priority + 1` (the reserved top 32
///     slots in `QuantizeStreamingPriority` are exactly the room this needs);
///   - an EXPLICIT overflow result: `Add` returns `false` and bumps `OverflowCount` instead of silently
///     dropping the page (UE's `Add` just breaks out of the loop);
///   - an optional internal mutex (`AddThreadSafe`), so the concurrent producer path is legal without
///     every caller re-inventing a lock.
///
/// @tparam MaxPages Unique pages the list can hold (must be `<= HashSize` and `< 0xFFFF`).
/// @tparam HashSize Buckets in the open-addressing table; MUST be a power of two.
template <std::uint32_t MaxPages = 8192u, std::uint32_t HashSize = 16384u>
class TUniquePageList
{
public:
	static_assert(HashSize > 0u, "the hash table needs at least one bucket");
	static_assert((HashSize & (HashSize - 1u)) == 0u, "HashSize must be a power of two (mask, not modulo)");
	static_assert(MaxPages > 0u && MaxPages <= HashSize,
		"a load factor above 1.0 makes the open-addressing probe unable to terminate");
	static_assert(MaxPages < static_cast<std::uint32_t>(KUniquePageEmptySlot),
		"the hash table stores uint16 indices, so MaxPages must stay below the empty sentinel");

	/// @brief One deduped page.
	struct FEntry
	{
		std::uint32_t Page        = KUniquePageInvalid;
		std::uint32_t HitCount    = 0;
		std::uint32_t MaxPriority = 0;
		std::uint32_t bFromParent = 0;
	};

	/// @brief A freshly constructed list starts EMPTY: the `0xFFFF` buckets are the "never claimed" marker,
	///        so they must not be left as the zero-initialised `0` (which would mean "entry 0").
	TUniquePageList() noexcept { Reset(); }

	/// @brief Clears every bucket and entry (the per-frame reset).
	void Reset() noexcept
	{
		for (std::uint16_t& Slot : HashIndices)
		{
			Slot = KUniquePageEmptySlot;
		}
		NumPages       = 0;
		MaxCollisions  = 0;
		OverflowCount  = 0;
		DuplicateHits  = 0;
		ParentPromotions = 0;
	}

	/// @brief Adds one hit of `Page` with `Priority`; `false` (and `OverflowCount++`) when full.
	///
	/// A page already present ACCUMULATES its hit count and keeps the STRONGER priority (the maximum), which
	/// is what UE does with `Counts[PageIndex] = min(PrevCount + Count, 0xffff)` plus our extra max.
	[[nodiscard]] bool Add(std::uint32_t Page, std::uint32_t Priority, std::uint32_t Count = 1u) noexcept
	{
		return AddCore(Page, Priority, Count, false);
	}

	/// @brief Adds `Page` and automatically promotes its PARENT to `Priority + 1`.
	///
	/// A page cannot be sampled unless its parent mip is resident, so the closure is not optional: a
	/// producer that forgets it produces holes. `ParentPage == KUniquePageInvalid` means "the page is a
	/// root, there is no parent" and only `Page` is inserted.
	[[nodiscard]] bool AddWithParentClosure(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t ParentPage, std::uint32_t Count = 1u) noexcept
	{
		const bool bPageAdded = AddCore(Page, Priority, Count, false);
		if (ParentPage == KUniquePageInvalid || ParentPage == Page)
		{
			return bPageAdded;
		}
		const std::uint32_t ParentPriority = PromoteStreamingPriority(Priority);
		const bool bParentAdded = AddCore(ParentPage, ParentPriority, 1u, true);
		return bPageAdded && bParentAdded;
	}

	/// @brief `Add` under an internal mutex (the multi-producer path).
	[[nodiscard]] bool AddThreadSafe(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t Count = 1u) noexcept
	{
		const std::lock_guard<std::mutex> Lock(Mutex);
		return AddCore(Page, Priority, Count, false);
	}

	/// @brief `AddWithParentClosure` under an internal mutex.
	[[nodiscard]] bool AddWithParentClosureThreadSafe(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t ParentPage, std::uint32_t Count = 1u) noexcept
	{
		const std::lock_guard<std::mutex> Lock(Mutex);
		const bool bPageAdded = AddCore(Page, Priority, Count, false);
		if (ParentPage == KUniquePageInvalid || ParentPage == Page)
		{
			return bPageAdded;
		}
		const bool bParentAdded = AddCore(ParentPage, PromoteStreamingPriority(Priority), 1u, true);
		return bPageAdded && bParentAdded;
	}

	// ── Observation ──────────────────────────────────────────────────────────────────────

	[[nodiscard]] std::uint32_t GetNumPages() const noexcept { return NumPages; }
	[[nodiscard]] std::uint32_t GetMaxCollisions() const noexcept { return MaxCollisions; }
	[[nodiscard]] std::uint32_t GetOverflowCount() const noexcept { return OverflowCount; }
	[[nodiscard]] std::uint32_t GetDuplicateHits() const noexcept { return DuplicateHits; }
	[[nodiscard]] std::uint32_t GetParentPromotions() const noexcept { return ParentPromotions; }
	[[nodiscard]] constexpr std::uint32_t GetMaxPages() const noexcept { return MaxPages; }
	[[nodiscard]] constexpr std::uint32_t GetHashSize() const noexcept { return HashSize; }

	[[nodiscard]] const FEntry* GetEntries() const noexcept { return Entries.data(); }

	/// @brief Looks a page up (`nullptr` when it is not in the list).
	[[nodiscard]] const FEntry* Find(std::uint32_t Page) const noexcept
	{
		std::uint32_t Index = 0;
		return FindCore(Page, Index) ? &Entries[Index] : nullptr;
	}

	/// @brief Total hits across every entry (the "did we lose a request?" oracle).
	[[nodiscard]] std::uint64_t GetTotalHits() const noexcept
	{
		std::uint64_t Total = 0;
		for (std::uint32_t Index = 0; Index < NumPages; ++Index)
		{
			Total += Entries[Index].HitCount;
		}
		return Total;
	}

	/// @brief Sorts the entries into the deterministic processing order (strongest priority first).
	///
	/// A pointer sort into a caller-owned span keeps the container itself allocation-free; the caller decides
	/// whether it wants to pay for the order.
	[[nodiscard]] std::size_t BuildSortedOrder(std::span<std::uint32_t> OutOrder) const
	{
		const std::size_t Count = (std::min)(static_cast<std::size_t>(NumPages), OutOrder.size());
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			OutOrder[Index] = static_cast<std::uint32_t>(Index);
		}
		std::sort(OutOrder.begin(), OutOrder.begin() + static_cast<std::ptrdiff_t>(Count),
			[this](std::uint32_t Lhs, std::uint32_t Rhs) noexcept
			{
				const FEntry& Left  = Entries[Lhs];
				const FEntry& Right = Entries[Rhs];
				if (Left.MaxPriority != Right.MaxPriority)
				{
					return Left.MaxPriority > Right.MaxPriority;
				}
				return Left.Page < Right.Page;
			});
		return Count;
	}

private:
	[[nodiscard]] bool AddCore(std::uint32_t Page, std::uint32_t Priority, std::uint32_t Count,
		bool bFromParent) noexcept
	{
		std::uint32_t HashIndex = MurmurMix32(Page) & (HashSize - 1u);
		std::uint32_t Collisions = 0;
		while (true)
		{
			const std::uint32_t Slot = HashIndices[HashIndex];
			if (Slot == KUniquePageEmptySlot)
			{
				if (NumPages >= MaxPages)
				{
					// NEVER a silent drop: the caller gets `false`, the counter moves, and the page stays
					// out of the list so no consumer can mistake a truncated list for a complete one.
					++OverflowCount;
					return false;
				}
				HashIndices[HashIndex] = static_cast<std::uint16_t>(NumPages);
				FEntry& Entry       = Entries[NumPages];
				Entry.Page          = Page;
				Entry.HitCount      = Count;
				Entry.MaxPriority   = Priority;
				Entry.bFromParent   = bFromParent ? 1u : 0u;
				++NumPages;
				if (bFromParent)
				{
					++ParentPromotions;
				}
				MaxCollisions = (std::max)(MaxCollisions, Collisions);
				return true;
			}

			FEntry& Entry = Entries[Slot];
			if (Entry.Page == Page)
			{
				const std::uint64_t Sum = static_cast<std::uint64_t>(Entry.HitCount) + Count;
				Entry.HitCount = (Sum > 0xFFFFFFFFu) ? 0xFFFFFFFFu : static_cast<std::uint32_t>(Sum);
				Entry.MaxPriority = (std::max)(Entry.MaxPriority, Priority);
				if (bFromParent)
				{
					++ParentPromotions;
				}
				++DuplicateHits;
				MaxCollisions = (std::max)(MaxCollisions, Collisions);
				return true;
			}

			HashIndex = (HashIndex + 1u) & (HashSize - 1u);
			++Collisions;
			if (Collisions >= HashSize)
			{
				// Unreachable for a load factor <= 1.0, kept as the terminating guard rather than an
				// infinite loop if a future change ever breaks the power-of-two invariant.
				++OverflowCount;
				return false;
			}
		}
	}

	[[nodiscard]] bool FindCore(std::uint32_t Page, std::uint32_t& OutIndex) const noexcept
	{
		std::uint32_t HashIndex = MurmurMix32(Page) & (HashSize - 1u);
		for (std::uint32_t Step = 0; Step < HashSize; ++Step)
		{
			const std::uint32_t Slot = HashIndices[HashIndex];
			if (Slot == KUniquePageEmptySlot)
			{
				return false;
			}
			if (Entries[Slot].Page == Page)
			{
				OutIndex = Slot;
				return true;
			}
			HashIndex = (HashIndex + 1u) & (HashSize - 1u);
		}
		return false;
	}

	std::array<std::uint16_t, HashSize> HashIndices{};
	std::array<FEntry, MaxPages>        Entries{};
	std::uint32_t                       NumPages         = 0;
	std::uint32_t                       MaxCollisions    = 0;
	std::uint32_t                       OverflowCount    = 0;
	std::uint32_t                       DuplicateHits    = 0;
	std::uint32_t                       ParentPromotions = 0;
	mutable std::mutex                  Mutex;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU feedback compaction GLSL (ported from GPUFeedbackCompaction.usf:69-180)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Three kernels, run back to back in ONE command list with a BufferBarrier between them (the same shape UE
// uses: `BuildFeedbackHashTableCS` -> a compaction pass -> a copy):
//   1. `KStreamingFeedbackProduceGlsl`   -- the FEEDER: N simulated pixels -> N requests. This is the demo
//      producer; a real subsystem replaces it with its own cull / probe pass writing the same layout.
//   2. `KStreamingFeedbackCompactionGlsl`-- MurmurMix + open addressing + `atomicCompSwap`, i.e. the UE
//      hash table build (`GPUFeedbackCompaction.usf:69-206`), plus the atomic hit count.
//   3. `KStreamingFeedbackFinalizeGlsl`  -- the emit pass: one bucket per thread, compact unique array.

/// @brief The shared priority/protocol GLSL prelude (the exact CPU formula, in GLSL).
#include "Shaders/KStreamingPriorityGlsl.glsl.h"

/// @brief The FEEDER kernel: `ThreadCount` simulated pixels -> `ThreadCount` request records.
///
/// Every pixel of a 16x16 tile writes the SAME request (the same page, the same priority), which is exactly
/// the duplicate flood a real VT / Nanite feedback pass produces. The tile grid is a push constant so the
/// CPU twin (`SimulateStreamingFeedbackRequest`) computes the identical expected set.
#include "Shaders/KStreamingFeedbackProduceGlsl.glsl.h"

/// @brief The COMPACTION kernel: MurmurMix + open addressing + `atomicCompSwap` (UE's hash table build).
///
/// Bucket layout (4 words each, `[key, sourceIndex, hitCount, reserved]`):
///   - word 0 `key`     -- `0` means EMPTY (that is why the quantizer never emits `0`); the claim is the
///     `atomicCompSwap(word, 0, Key)` that UE spells `InterlockedCompareExchange(..., 0, Key, PrevKey)`
///     (`GPUFeedbackCompaction.usf:158-175`);
///   - word 1 `srcIndex`-- written ONCE by the unique CAS winner, so no race and no torn read;
///   - word 2 `hits`    -- `atomicAdd` per accepted request (UE's `InterlockedAdd(Counts[bucket], 1)`);
///   - word 3           -- reserved (keeps the stride a shift).
/// A bucket occupied by a DIFFERENT key is not a duplicate: the probe walks on, exactly like UE's
/// `continue` branch. A thread that cannot find a bucket within `MaxProbeSteps` increments the overflow
/// counter instead of being silently dropped.
#include "Shaders/KStreamingFeedbackCompactionGlsl.glsl.h"

/// @brief The FINALIZE kernel: one bucket per thread -> a compact unique request array.
///
/// Output layout (`uOut`):
///   `[0]` = unique request count, `[1]` = slot-overflow count, `[2]` = total accepted hits,
///   `[3 ..]` = 5 words per unique request: `{ ResourceId_Category, PageStart_NumPages,
///   QuantizedPriority, HitCount, HashKey }`.
///
/// The compact array's ORDER is the GPU's completion order (the slot comes from an `atomicAdd`), which is
/// deliberately not promised: the consumer sorts with `PackStreamingSortKey`, the same order a CPU-only
/// producer would have produced. Determinism therefore lives in the sort key, not in the atomics.
#include "Shaders/KStreamingFeedbackFinalizeGlsl.glsl.h"

// ── The CPU twin of the feeder kernel (one source of truth per formula) ────────────────────────────

// ── The push constants of this plugin: each declared ONCE, in a `.block` ──────────────────────────
//
// Every `struct` below has a `.block` twin under `Public/StreamingCore/Shaders/Blocks/`, and the
// generated header included directly above it is the CPU half of that ONE declaration:
//
//   K<Prefix>BlockBytes                     the block's std430 size -- EXACTLY the
//                                           `VkPushConstantRange::size` the pipeline declares and the
//                                           size the dispatch pushes, never recomputed at either site
//   K<Prefix>Offset_<Field> / Span_<Field>  the per-field byte offsets the GLSL block declares
//   K<Prefix>BlockGlsl                      the GLSL declaration the kernel splices at its marker
//
// so `offsetof` (the compiler's own answer for the C++ struct) is compared against the very numbers the
// shader is compiled with. A reordered field, a widened type or a fifth word therefore becomes a BUILD
// failure in every translation unit that includes this header -- the alternatives were a lane reading a
// field the CPU never wrote (silent) or a push whose size the device truncated (silent).
//
// The blocks are 16 B of four `uint`s in std430 today; that is a fact the generator states
// (`K<Prefix>BlockBytes`), not a number this header is allowed to repeat.

// The feeder kernel's push constant (`uProduce` in `KStreamingFeedbackProduceGlsl`), declared once in
// `Public/StreamingCore/Shaders/Blocks/StreamingProducePush.block`.
#include "StreamingProducePush.generated.h"

/// @brief The feeder kernel's push constants (the CPU mirror of `StreamingProducePush` / `uProduce`).
///
/// Declared once in `Public/StreamingCore/Shaders/Blocks/StreamingProducePush.block`; the include above is
/// that declaration's generated CPU half, and the asserts below pin every field and the size against it.
struct alignas(16) FFeedbackProducePushConstants
{
	std::uint32_t ThreadCount    = 0;
	std::uint32_t SimulatedWidth = 0;
	std::uint32_t TileShift      = 0;
	std::uint32_t CategoryCount  = 0;
};

// The hash kernel's push constant (`uCompact` in `KStreamingFeedbackCompactionGlsl`), declared once in
// `Public/StreamingCore/Shaders/Blocks/StreamingCompactionPush.block`.
#include "StreamingCompactionPush.generated.h"

/// @brief The hash kernel's push constants (the CPU mirror of `StreamingCompactionPush` / `uCompact`).
///
/// Declared once in `Public/StreamingCore/Shaders/Blocks/StreamingCompactionPush.block`; the include above
/// is that declaration's generated CPU half, and the asserts below pin every field and the size against it.
struct alignas(16) FFeedbackCompactionPushConstants
{
	std::uint32_t ThreadCount    = 0;
	std::uint32_t BucketCount    = 0;
	std::uint32_t BucketMask     = 0;
	std::uint32_t MaxProbeSteps  = 0;
};

// The emit kernel's push constant (`uFinal` in `KStreamingFeedbackFinalizeGlsl`), declared once in
// `Public/StreamingCore/Shaders/Blocks/StreamingFinalizePush.block`.
#include "StreamingFinalizePush.generated.h"

/// @brief The emit kernel's push constants (the CPU mirror of `StreamingFinalizePush` / `uFinal`).
///
/// Declared once in `Public/StreamingCore/Shaders/Blocks/StreamingFinalizePush.block`; the include above is
/// that declaration's generated CPU half, and the asserts below pin every field and the size against it.
struct alignas(16) FFeedbackFinalizePushConstants
{
	std::uint32_t BucketCount  = 0;
	std::uint32_t MaxRequests  = 0;
	std::uint32_t Reserved0    = 0;
	std::uint32_t Reserved1    = 0;
};

static_assert(std::is_trivially_copyable_v<FFeedbackProducePushConstants>,
	"a push-constant block crosses the CPU -> GPU boundary as raw bytes");
static_assert(std::is_trivially_copyable_v<FFeedbackCompactionPushConstants>,
	"a push-constant block crosses the CPU -> GPU boundary as raw bytes");
static_assert(std::is_trivially_copyable_v<FFeedbackFinalizePushConstants>,
	"a push-constant block crosses the CPU -> GPU boundary as raw bytes");

// The push RANGE of each kernel is the generated block size. Both call sites read it from here
// (`CreateKernel(..., K<Prefix>BlockBytes, ...)` and `PushComputeConstants(..., K<Prefix>BlockBytes,
// ...)`), so "the range the pipeline declares" and "the bytes the dispatch pushes" cannot drift apart.
static_assert(sizeof(FFeedbackProducePushConstants) == KStreamingProducePushBlockBytes,
	"FFeedbackProducePushConstants must be exactly the generated std430 block of "
	"`Shaders/Blocks/StreamingProducePush.block` (16 B, four words)");
static_assert(sizeof(FFeedbackCompactionPushConstants) == KStreamingCompactionPushBlockBytes,
	"FFeedbackCompactionPushConstants must be exactly the generated std430 block of "
	"`Shaders/Blocks/StreamingCompactionPush.block` (16 B, four words)");
static_assert(sizeof(FFeedbackFinalizePushConstants) == KStreamingFinalizePushBlockBytes,
	"FFeedbackFinalizePushConstants must be exactly the generated std430 block of "
	"`Shaders/Blocks/StreamingFinalizePush.block` (16 B, four words)");

// Every field is pinned: the compiler's `offsetof` against the offset the generated GLSL declares with
// `layout(offset = N)`.
static_assert(offsetof(FFeedbackProducePushConstants, ThreadCount)
		== KStreamingProducePushOffset_ThreadCount,
	"ABI: `ThreadCount` is the first word the feeder kernel reads (`uProduce.ThreadCount`)");
static_assert(offsetof(FFeedbackProducePushConstants, SimulatedWidth)
		== KStreamingProducePushOffset_SimulatedWidth,
	"ABI: `SimulatedWidth` is the word the feeder divides the linear id by");
static_assert(offsetof(FFeedbackProducePushConstants, TileShift)
		== KStreamingProducePushOffset_TileShift,
	"ABI: `TileShift` is the word the feeder shifts the pixel coordinates by");
static_assert(offsetof(FFeedbackProducePushConstants, CategoryCount)
		== KStreamingProducePushOffset_CategoryCount,
	"ABI: `CategoryCount` is the word the feeder rotates the request category through");

static_assert(offsetof(FFeedbackCompactionPushConstants, ThreadCount)
		== KStreamingCompactionPushOffset_ThreadCount,
	"ABI: `ThreadCount` is the word the hash kernel early-outs on");
static_assert(offsetof(FFeedbackCompactionPushConstants, BucketCount)
		== KStreamingCompactionPushOffset_BucketCount,
	"ABI: `BucketCount` is the word that sizes the table the kernel probes");
static_assert(offsetof(FFeedbackCompactionPushConstants, BucketMask)
		== KStreamingCompactionPushOffset_BucketMask,
	"ABI: `BucketMask` is the word masked into the home bucket (`& uCompact.BucketMask`)");
static_assert(offsetof(FFeedbackCompactionPushConstants, MaxProbeSteps)
		== KStreamingCompactionPushOffset_MaxProbeSteps,
	"ABI: `MaxProbeSteps` is the word that bounds the linear probe");

static_assert(offsetof(FFeedbackFinalizePushConstants, BucketCount)
		== KStreamingFinalizePushOffset_BucketCount,
	"ABI: `BucketCount` is the word the emit kernel bounds its thread id with");
static_assert(offsetof(FFeedbackFinalizePushConstants, MaxRequests)
		== KStreamingFinalizePushOffset_MaxRequests,
	"ABI: `MaxRequests` is the word that bounds the compact output slot");
static_assert(offsetof(FFeedbackFinalizePushConstants, Reserved0)
		== KStreamingFinalizePushOffset_Reserved0,
	"ABI: `Reserved0` keeps the emit push at 16 B (std430 packs the four words 4 B apart)");
static_assert(offsetof(FFeedbackFinalizePushConstants, Reserved1)
		== KStreamingFinalizePushOffset_Reserved1,
	"ABI: `Reserved1` keeps the emit push at 16 B (std430 packs the four words 4 B apart)");

/// @brief The simulated pixel -> request mapping, shared by the feeder kernel and the CPU oracle.
struct FStreamingFeedbackSimulation
{
	std::uint32_t ThreadCount    = 1000000u; ///< simulated pixels (1000 x 1000)
	std::uint32_t SimulatedWidth = 1000u;    ///< pixels per row
	std::uint32_t TileShift      = 4u;       ///< log2(tile edge) -> 16 x 16 pixel tiles
	std::uint32_t CategoryCount  = 4u;       ///< categories the feeder rotates through

	/// @brief Tiles per row (the unique-page count is its square).
	[[nodiscard]] constexpr std::uint32_t GetTilesPerRow() const noexcept
	{
		return (SimulatedWidth + (1u << TileShift) - 1u) >> TileShift;
	}

	/// @brief Distinct pages the burst addresses.
	[[nodiscard]] constexpr std::uint32_t GetUniqueRequestCount() const noexcept
	{
		return GetTilesPerRow() * GetTilesPerRow();
	}

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return ThreadCount > 0u && SimulatedWidth > 0u && TileShift < 16u && CategoryCount > 0u
			&& CategoryCount <= KStreamingRequestCategoryCount;
	}
};

/// @brief CPU twin of the feeder kernel's request for `ThreadId` (bit-for-bit identical).
[[nodiscard]] constexpr FStreamingRequestGpu SimulateStreamingFeedbackRequest(
	const FStreamingFeedbackSimulation& Simulation, std::uint32_t ThreadId) noexcept
{
	const std::uint32_t PixelX = (Simulation.SimulatedWidth != 0u)
		? (ThreadId % Simulation.SimulatedWidth) : 0u;
	const std::uint32_t PixelY = (Simulation.SimulatedWidth != 0u)
		? (ThreadId / Simulation.SimulatedWidth) : 0u;
	const std::uint32_t TilesPerRow = Simulation.GetTilesPerRow();
	const std::uint32_t TileX = PixelX >> Simulation.TileShift;
	const std::uint32_t TileY = PixelY >> Simulation.TileShift;
	const std::uint32_t PageIndex = TileY * TilesPerRow + TileX;

	const std::uint32_t CategoryCount = (Simulation.CategoryCount != 0u) ? Simulation.CategoryCount : 1u;
	const std::uint32_t Category      = PageIndex % CategoryCount;
	const float         Priority      = static_cast<float>((PageIndex % 8u) + 1u) * 0.25f;

	FStreamingRequestGpu Request = MakeStreamingRequest(Category, PageIndex, PageIndex, 1u,
		QuantizeStreamingPriority(Category, Priority));
	Request.Reserved = ThreadId;
	return Request;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The 4-deep non-blocking readback ring (ported from NaniteStreamingManager.cpp:1015-1127)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many readback slots the ring owns (`4`, UE's `FReadbackManager` default).
inline constexpr std::uint32_t KStreamingReadbackSlotCount = 4u;

/// @brief "No slot available" (`0xFFFFFFFF`), returned by `FStreamingReadbackRing::BeginRound`.
inline constexpr std::uint32_t KStreamingReadbackInvalidSlot = 0xFFFFFFFFu;

/// @brief Largest byte size one ring slot may be asked to carry (`1 MiB` by default).
inline constexpr std::uint32_t KStreamingReadbackDefaultSlotBytes = 1u << 20;

/// @brief One ring slot: a persistent `GpuToCpu` buffer plus the epoch its copy was submitted for.
struct FStreamingReadbackSlot
{
	FRHIBufferHandle Buffer{};
	std::uint32_t    ByteSize    = 0;
	std::uint64_t    SubmitEpoch = 0;
	bool             bPending    = false;
	/// @brief Honest layout tracking for the copy destination (the caller's list owns every barrier).
	ERHIBufferState  CurrentState = ERHIBufferState::Undefined;
};

/// @brief The ring's observable counters (all plain `uint64`, so they cross a DLL boundary freely).
struct FStreamingReadbackStats
{
	std::uint64_t Queued           = 0;
	std::uint64_t Drained          = 0;
	/// @brief Locks REFUSED because the submit epoch was not complete yet (never a spin-wait).
	std::uint64_t DeferredDrains   = 0;
	/// @brief Requests refused because all four slots were still in flight.
	std::uint64_t RingFull         = 0;
	/// @brief Requests refused for a malformed size / a missing handle.
	std::uint64_t QueueRefused     = 0;
	/// @brief Drains this ring performed through a BLOCKING path (`0` by construction).
	std::uint64_t BlockingReadbacks = 0;
	/// @brief A mapped read that the RHI refused (a stale handle, never a size mismatch we did not check).
	std::uint64_t ReadbackFailures  = 0;
	/// @brief How many frames the most recent successful drain waited (`0` = same frame).
	std::int64_t  LastLatencyFrames = -1;
};

/// @brief 4-deep multi-buffered, epoch-gated, never-blocking GPU -> CPU readback ring.
///
/// Ported from UE 5.6 `NaniteStreamingManager.cpp:1015-1127` (`FReadbackManager`): four persistent
/// `GpuToCpu` buffers, `QueueReadback` on the producer side, `LockLatest` on the consumer side, and the
/// "find the LATEST buffer that is ready" drain loop -- except that Wave 0 replaced UE's
/// `IsReady()` polling with an explicit monotonic epoch (`IRHI::IsFrameEpochComplete`), so:
///   - `LockLatest` NEVER spins and never waits: an incomplete epoch is REFUSED, counted in
///     `DeferredDrains` and reported through `FMahoDiag`, and the caller simply tries again next frame;
///   - the blocking path (`IRHI::ReadbackBuffer` through a transient staging buffer) is never taken,
///     because every slot is persistently mapped -- `BlockingReadbacks` stays `0`.
///
/// Ownership: the ring creates its four buffers in `Initialize` and releases them through an
/// `FRHIDeferredDestroyQueue` (Wave 0), so a buffer whose copy is still in flight is never freed early.
class FStreamingReadbackRing
{
public:
	FStreamingReadbackRing()                                        = default;
	FStreamingReadbackRing(const FStreamingReadbackRing&)            = delete;
	FStreamingReadbackRing& operator=(const FStreamingReadbackRing&) = delete;

	/// @brief Creates the four `GpuToCpu` buffers (`false` on the first allocation failure).
	[[nodiscard]] bool Initialize(IRHI& RHI, std::uint32_t InSlotBytes = KStreamingReadbackDefaultSlotBytes)
	{
		if (bInitialized)
		{
			return true;
		}
		// A previous `Release` may have left handles waiting for their epoch gate: drain whatever is ready
		// now so a re-initialization never strands a retired buffer.
		(void)DeferredDestroy.Flush(RHI);
		SlotBytes = (InSlotBytes > 0u) ? InSlotBytes : KStreamingReadbackDefaultSlotBytes;
		for (FStreamingReadbackSlot& Slot : Slots)
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = SlotBytes;
			Desc.Usage     = ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
			Desc.DebugName = "StreamingCore.ReadbackRing";
			Slot.Buffer    = RHI.CreateBuffer(Desc);
			if (!Slot.Buffer.IsValid())
			{
				Release(RHI);
				return false;
			}
			Slot.ByteSize     = SlotBytes;
			Slot.SubmitEpoch  = 0;
			Slot.bPending     = false;
			Slot.CurrentState = ERHIBufferState::Undefined;
		}
		NextDrainSlot = 0;
		NextWriteSlot = 0;
		bInitialized  = true;
		return true;
	}

	/// @brief Retires every slot buffer through the deferred-destroy queue (never frees one in flight).
	void Release(IRHI& RHI)
	{
		for (FStreamingReadbackSlot& Slot : Slots)
		{
			if (Slot.Buffer.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(Slot.Buffer, Slot.SubmitEpoch, RHI);
				Slot.Buffer = FRHIBufferHandle{};
			}
			Slot.bPending    = false;
			Slot.SubmitEpoch = 0;
			Slot.CurrentState = ERHIBufferState::Undefined;
		}
		bInitialized = false;
		(void)DeferredDestroy.Flush(RHI);
	}

	/// @brief Releases every remaining slot AFTER the caller returned from `IRHI::WaitIdle()`.
	[[nodiscard]] std::size_t ReleaseAllAfterWaitIdle(IRHI& RHI)
	{
		for (FStreamingReadbackSlot& Slot : Slots)
		{
			if (Slot.Buffer.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(Slot.Buffer, 0, RHI);
				Slot.Buffer = FRHIBufferHandle{};
			}
			Slot.bPending = false;
		}
		bInitialized = false;
		return DeferredDestroy.FlushAllAfterWaitIdle(RHI);
	}

	/// @brief Records `SrcGpuBuffer[0 .. ByteSize)` into the next free slot for `SubmitEpoch`.
	///
	/// @param SubmitEpoch The epoch `IRHI::GetCurrentFrameEpoch()` returned when this work was submitted --
	///        the gate `LockLatest` later tests. `0` means "the caller has no epoch", in which case the slot
	///        is treated as immediately complete (used only by a non-device unit test).
	/// @return `false` when the ring is full (`RingFull++`) or the request is malformed (counted).
	[[nodiscard]] bool QueueReadback(IRHICommandList& List, FRHIBufferHandle SrcGpuBuffer,
		std::uint64_t ByteSize, std::uint64_t SubmitEpoch)
	{
		const std::uint32_t Slot = BeginRound();
		if (Slot == KStreamingReadbackInvalidSlot)
		{
			++Stats.RingFull;
			++Stats.QueueRefused;
			return false;
		}
		if (!QueueReadbackInto(List, Slot, SrcGpuBuffer, ByteSize, 0u, SubmitEpoch))
		{
			CancelRound(Slot);
			return false;
		}
		++Stats.Queued;
		return true;
	}

	/// @brief Reserves one slot for a MULTI-SOURCE round (e.g. the bounds table *and* the meta table).
	///
	/// The per-slot byte size is the HIGH WATER MARK of every copy queued into it, so a round may fill a
	/// slot at several offsets and `LockLatest` still returns one contiguous image of the whole round.
	/// @return The slot index, or `KStreamingReadbackInvalidSlot` when every slot is still in flight.
	[[nodiscard]] std::uint32_t BeginRound()
	{
		if (!bInitialized)
		{
			return KStreamingReadbackInvalidSlot;
		}
		std::uint32_t Index = 0;
		if (!AcquireFreeSlot(Index))
		{
			return KStreamingReadbackInvalidSlot;
		}
		FStreamingReadbackSlot& Slot = Slots[Index];
		Slot.bPending    = true;
		Slot.ByteSize    = 0;
		Slot.SubmitEpoch = 0;
		return Index;
	}

	/// @brief Abandons a round that could not be queued (the slot returns to the free pool).
	void CancelRound(std::uint32_t SlotIndex) noexcept
	{
		if (SlotIndex >= KStreamingReadbackSlotCount)
		{
			return;
		}
		Slots[SlotIndex].bPending = false;
		Slots[SlotIndex].ByteSize = 0;
	}

	/// @brief Queues one copy into an already-reserved slot, at `DstOffset`.
	[[nodiscard]] bool QueueReadbackInto(IRHICommandList& List, std::uint32_t SlotIndex,
		FRHIBufferHandle SrcGpuBuffer, std::uint64_t ByteSize, std::uint64_t DstOffset,
		std::uint64_t SubmitEpoch)
	{
		if (!bInitialized || SlotIndex >= KStreamingReadbackSlotCount || !SrcGpuBuffer.IsValid()
			|| ByteSize == 0u || DstOffset + ByteSize > SlotBytes)
		{
			++Stats.QueueRefused;
			return false;
		}
		FStreamingReadbackSlot& Slot = Slots[SlotIndex];
		if (!Slot.bPending || !Slot.Buffer.IsValid())
		{
			++Stats.QueueRefused;
			return false;
		}

		// The source was written by a dispatch, so it is presented as `StorageReadWrite`; the copy consumes
		// it as `TransferSrc` and the slot's own buffer becomes `TransferDst`. Both barriers are explicit
		// because the RHI's command list never inserts one on its own (a missing barrier is a validation
		// error on tile-based hardware, and silently stale bytes on the rest).
		List.BufferBarrier(SrcGpuBuffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferSrc);
		List.BufferBarrier(Slot.Buffer, Slot.CurrentState, ERHIBufferState::TransferDst);
		List.CopyBuffer(SrcGpuBuffer, Slot.Buffer, ByteSize, 0, DstOffset);
		List.BufferBarrier(SrcGpuBuffer, ERHIBufferState::TransferSrc, ERHIBufferState::StorageReadWrite);

		Slot.CurrentState = ERHIBufferState::TransferDst;
		Slot.SubmitEpoch  = SubmitEpoch;
		const std::uint64_t HighWater = DstOffset + ByteSize;
		Slot.ByteSize = (HighWater > Slot.ByteSize) ? static_cast<std::uint32_t>(HighWater) : Slot.ByteSize;
		return true;
	}

	/// @brief Returns the OLDEST pending slot whose epoch is complete; never blocks, never spins.
	///
	/// @param OutData  Resized to the slot's byte size and filled from the persistently mapped buffer.
	/// @param OutEpoch The `SubmitEpoch` the drained slot was queued with.
	/// @return `false` when nothing is ready -- which is a NORMAL result, not an error: `DeferredDrains`
	///         records it and the caller retries next frame. `OutData` is left untouched.
	[[nodiscard]] bool LockLatest(IRHI& RHI, std::vector<std::byte>& OutData, std::uint64_t& OutEpoch)
	{
		OutEpoch = 0;
		if (!bInitialized)
		{
			return false;
		}
		for (std::uint32_t Probe = 0; Probe < KStreamingReadbackSlotCount; ++Probe)
		{
			const std::uint32_t Index = (NextDrainSlot + Probe) % KStreamingReadbackSlotCount;
			FStreamingReadbackSlot& Slot = Slots[Index];
			if (!Slot.bPending || Slot.ByteSize == 0u)
			{
				continue;
			}
			if (!RHI.IsFrameEpochComplete(Slot.SubmitEpoch))
			{
				// The gate: refuse, count, and let the caller try again. NO `WaitIdle`, NO spin.
				++Stats.DeferredDrains;
				CountDeferredDrain();
				return false;
			}

			OutData.resize(Slot.ByteSize);
			if (!RHI.ReadbackBuffer(Slot.Buffer, std::span<std::byte>(OutData.data(), OutData.size()), 0))
			{
				++Stats.ReadbackFailures;
				return false;
			}
			OutEpoch = Slot.SubmitEpoch;
			Slot.bPending = false;
			Slot.ByteSize = 0;
			NextDrainSlot = (Index + 1u) % KStreamingReadbackSlotCount;
			++Stats.Drained;
			return true;
		}
		++Stats.DeferredDrains;
		CountDeferredDrain();
		return false;
	}

	// ── Observation ──────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }
	[[nodiscard]] std::uint32_t GetSlotBytes() const noexcept { return SlotBytes; }
	[[nodiscard]] const FStreamingReadbackStats& GetStats() const noexcept { return Stats; }
	[[nodiscard]] const FStreamingReadbackSlot& GetSlot(std::uint32_t Index) const noexcept
	{
		return Slots[(Index < KStreamingReadbackSlotCount) ? Index : 0u];
	}

	[[nodiscard]] std::uint32_t GetPendingCount() const noexcept
	{
		std::uint32_t Pending = 0;
		for (const FStreamingReadbackSlot& Slot : Slots)
		{
			Pending += Slot.bPending ? 1u : 0u;
		}
		return Pending;
	}

	[[nodiscard]] std::size_t GetDeferredQueueDepth() const noexcept
	{
		return DeferredDestroy.GetPendingCount();
	}

	/// @brief Drains the internally owned deferred-destroy queue (call once per frame).
	[[nodiscard]] std::size_t FlushDeferred(IRHI& RHI) { return DeferredDestroy.Flush(RHI); }

	void ResetStats() noexcept { Stats = FStreamingReadbackStats{}; }

private:
	[[nodiscard]] bool AcquireFreeSlot(std::uint32_t& OutIndex) noexcept
	{
		for (std::uint32_t Probe = 0; Probe < KStreamingReadbackSlotCount; ++Probe)
		{
			const std::uint32_t Index = (NextWriteSlot + Probe) % KStreamingReadbackSlotCount;
			if (!Slots[Index].bPending && Slots[Index].Buffer.IsValid())
			{
				OutIndex      = Index;
				NextWriteSlot = (Index + 1u) % KStreamingReadbackSlotCount;
				return true;
			}
		}
		return false;
	}

	static void CountDeferredDrain() noexcept
	{
#if defined(MAHO_STREAMINGCORE_HAS_DIAG)
		// W0-1's contract: a readback correctly REFUSED for an incomplete epoch is a `DeferredDrains`, and
		// the counter is the observable a regression asserts against ("no stall, no dirty read").
		MahoDiagAdd("StreamingCore", EDiagCounterType::DeferredDrains, 1u);
#endif
	}

	std::array<FStreamingReadbackSlot, KStreamingReadbackSlotCount> Slots{};
	FRHIDeferredDestroyQueue                                       DeferredDestroy;
	FStreamingReadbackStats                                        Stats;
	std::uint32_t                                                  SlotBytes     = KStreamingReadbackDefaultSlotBytes;
	std::uint32_t                                                  NextWriteSlot = 0;
	std::uint32_t                                                  NextDrainSlot = 0;
	bool                                                           bInitialized  = false;
};

} // namespace Maho
