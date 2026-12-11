/// @file
/// @brief Anonymous `VirtualTexture.dll`: the unified **SVT + RVT** virtual-texture engine.
///
/// Structure (why it is shaped this way):
///   - **One physical pool, one page table per texture.** `Initialize` allocates a FIXED atlas of
///     `PhysicalTilesX * PhysicalTilesY` tiles of `136 x 136` RGBA8 (per layer) plus one multi-mip
///     `R32_UInt` page table per registered virtual texture. Nothing about a virtual texture's SIZE costs
///     VRAM: a 16 384^2 texture with 21 845 pages still only owns one small page-table chain.
///   - **The CPU shadow is the truth, but it is now updated INCREMENTALLY.** Every residency change marks
///     the affected page *and its covered descendants* dirty (a page that is not resident carries its
///     NEAREST RESIDENT ANCESTOR's tile); `RebuildDirtyPageTables` rewrites exactly those entries and the
///     upload plan carries only the per-mip dirty rectangles. That precomputed fallback is what makes a
///     shader's `texelFetch` always valid --no branch, no black hole, not even before the first page
///     arrives (the root page is queued at registration).
///   - **Zero blocking, on both device tiers.** Tiles travel `CpuToGpu` staging -> `CopyBufferToTexture`;
///     the feedback ring travels the persistently mapped path in both directions (`UploadBuffer` to
///     clear it, `ReadbackBuffer` to drain it). NO `WaitIdle`, NO staging buffer, and therefore NO bump of
///     `IRHI::GetBlockingUploadCount()` / `GetBlockingReadbackCount()` anywhere in the steady state.
///   - **Zero disk IO inside an RDG execute callback.** `SetupPassesForFrame` is a frame PREPARATION
///     phase: every `.mvtex` read a frame needs happens HERE (sync fallback) or on the host
///     `FTaskSystem` (concurrent prefetch of the NEXT frame's candidates). The execute lambda only
///     memcpys bytes that are already in hand into the mapped staging buffer and records
///     `CopyBufferToTexture`. That is the VT-02 P0 fix: the previous code called `Vfs->ReadFileRange`
///     from inside the recorded pass, i.e. a 73 984-byte synchronous read per page on a recording worker.
///   - **Layout ownership is the frame graph's.** The plugin never writes a `TransitionTexture` of its
///     own: `VirtualTexture.Update` declares the atlas and the page tables as `TransferDst`,
///     `VirtualTexture.Bake` declares the atlas as `StorageWrite`, and the final
///     `VirtualTexture.Publish` declares them `ShaderRead` with a WRITE claim --which both leaves them in
///     the state the next frame's import assumes and orders every foreign consumer pass after them.
///   - **Independent module.** Nothing here includes, links or names `NanoMesh` / `GPUDriven`: the only
///     neighbours it sees are the engine's mechanisms (`RHI` / `Render` / `VFS` / `Log` / `Diag`), all
///     resolved through the service registry, so `dumpbin /DEPENDENTS VirtualTexture.dll` is
///     `MahoCore.dll + CRT + KERNEL32.dll`.
///
/// Wave 0 hardening (task W0-5) in one place:
///   - **VT-01** 4096-word feedback ring, GPU-side overflow derived from the ring's own count, the UE 5.6
///     1/256 low-discrepancy decimation in the sampling snippet, `FeedbackOverflow` telemetry.
///   - **VT-02** `FVTUploadQueue`: reads leave the RDG execute body; the host `FTaskSystem` prefetches the
///     next frame's pages while this one records; no private thread pool anywhere.
///   - **VT-03** incremental page-table rebuild + per-mip dirty-rectangle upload (`DirtyPages`,
///     `DirtyRects`), `DirtyCount` telemetry, full rebuild only as a bounded, counted fallback.
///   - **VT-04** `VtSlotIndex (3) + Generation (5, skips 0)` instead of an 8-bit truncation of a 32-bit id,
///     `StaleFeedback` telemetry, `static_assert` on every field width.
///   - **VT-05** cross-frame, priority-ordered, hash-deduplicated `FVTPendingQueue` (a port of UE 5.6
///     `UniquePageList`), so a budget truncation DEFERS a request instead of erasing it; an epoch gate
///     (`IRHI::IsFrameEpochComplete`) refuses to read a ring whose producer is still in flight; every GPU
///     handle is retired through `FRHIDeferredDestroyQueue`.
///
/// Wave 2 hardening (task W2-4) in one place:
///   - **VT-06 / VT-07** the pool's eviction POLICY is no longer here: it is
///     `StreamingCore/PageAllocator.h` (`FBinaryHeapPageAllocator`) --an O(log N) binary heap keyed by
///     `(LastUsedFrame << 4) | MipLevel`, a 15-frame hysteresis band, `LockPage` / `UnlockPage`, pinned
///     roots that are never evicted --and the CLOSED LOOP is `FResidencyRegulator`, whose `GlobalMipBias`
///     is published in `FVirtualTextureStats` so every sampler can coarsen its request instead of letting
///     the pool thrash. `PhysicalSlots` is now only the OWNERSHIP map (which page owns which tile).
///   - **VT-09** up to `KVTMaxLayers == 4` atlas layers, each with its OWN payload: an RVT bakes every layer
///     through `IVirtualTextureBakeProvider::OnBakeVirtualPageLayer` with an engine-computed
///     `FVTPageBakeTransform` (`UVRange / UVBorder / DestRect`, ported from UE
///     `RuntimeVirtualTextureProducer.cpp:185-203`), and an SVT reads one `.mvtex` tile per layer. The old
///     "copy the albedo bytes into every layer" path is gone by construction.
///   - **VT-07 page tables** `LayerCount == 1` keeps the FROZEN `R32_UInt` layout (`X:12 | Y:12 | Mip:7 |
///     Valid:1`); a multi-layer pool widens to `R32G32_UInt` carrying 15-bit UE entries,
///     `vLevel | pPageX << 4 | pPageY << 9 | Valid << 14`, two layers per word.
///   - **VT-11** `.mvtex v2` (128-byte header + 48-byte records + block-compressed payloads: BC1 8:1,
///     BC5 / YCoCg-BC3 4:1) decodes to `R8G8B8A8_UNorm` on load, because this engine's `ERHIFormat` has no
///     block-compressed format --so the archive gets 4-8x smaller and the device gets a format it can
///     sample. A v1 archive still streams byte-for-byte as before.
///
/// Wave 2C hardening (task W2C.4, closing M28 and M30) in one place:
///   - **M28 / the COMPRESSED PHYSICAL POOL.** A layer no longer has exactly one residency cost. Each layer
///     declares a PHYSICAL format (`FVirtualTextureConfig::LayerPhysicalFormat`,
///     `EVirtualTexturePhysicalFormatType`), the archive's own cook is adopted when the layer was not
///     declared, and the whole residency chain follows it: a BC1 page costs `9 248 B` instead of `73 984 B`
///     (8x), a BC5 / YCoCg-BC3 page `18 496 B` (4x). Three mechanisms carry that through:
///       * `MakeAtlasDesc(Layer)` asks the ONE mapping function (`ResolvePhysicalPoolRhiFormat`) which
///         `ERHIFormat` the atlas layer must be, so the image format is a single decision. W2C.3's
///         `BC1_UNorm` / `BC5_UNorm` enumerators and its `bTextureCompressionBC` capability are detected by
///         that function's SFINAE, so a layer DECLARED as `Bc1` / `Bc5` becomes a real block-compressed
///         atlas on a capable device with no edit anywhere; a pool left at the default `Rgba8` (every
///         existing host) keeps the byte-identical `R8G8B8A8_UNorm` atlas it always had;
///       * the per-frame page budget now counts BYTES, not just payloads: the staging cursor advances by
///         the payload's own size (`9 248` / `18 496` / `73 984`), so a compressed pool spends 4x-8x less
///         host-visible staging for the same page budget;
///       * `RefreshStats` prices every RESIDENT page in its record's physical format and publishes
///         `CompressedPoolBytes` / `CompressedPoolBytesSaved` / `CompressedResidentPages`, and every
///         compressed payload passes a block-level CPU validation before a byte of it is staged
///         (`CompressedPayloadsAdmitted` / `CompressedPayloadRejects`).
///   - **M30 / the ADAPTIVE indirect page table.** `VirtualTextureAdaptive.h` is the CPU reference
///     (`FAdaptiveVtGridDesc` / `FAdaptiveVtAllocation` / `FAdaptiveVtIndirectEntry`,
///     `VTResolveAdaptiveAddress`, `ComputeAdaptiveVtTableStats`) and the shader half
///     (`KVTAdaptiveLookupGlsl`) of UE 5.6's `ApplyAdaptivePageTableUniform`
///     (`VirtualTextureCommon.ush:294-325`): a `64k^2` sparse page space resolves through a 16-cell
///     indirection grid to per-block compact page tables and a `>= 8x` smaller page table. It is a
///     header-only mechanism on purpose -- it changes no existing page-table layout, so a registration keeps
///     the frozen `R32_UInt` / `R32G32_UInt` contract and adopts the adaptive space when it asks for one.
#include <VirtualTexture/IVirtualTexture.h>
#include <VirtualTexture/VirtualTextureCodec.h>

#include <VirtualTexture/VirtualTextureAllocator.h>
#include <VirtualTexture/VirtualTexturePageMap.h>

#include <Core/Module/Module.h>
#include <Core/Task/TaskSystem.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <StreamingCore/PageAllocator.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::VirtualTexture
{

namespace
{

/// @brief The subsystem name used for every `IDiagService` row this module writes.
constexpr const char* KDiagSubsystem = "VirtualTexture";

/// @brief `0xFFFFFFFF` sentinel for "no index / no slot".
constexpr std::uint32_t KInvalidIndex = 0xFFFFFFFFu;

/// @brief How many ring slots the per-frame staging / feedback buffers may cover.
constexpr std::size_t KMaxRingSlots = 16;

/// @brief Hard ceiling on the per-frame page budget (the config is clamped into `[1, this]`).
///
/// Raised to `32` by Wave 3 (VT-12) so the SEPARATED SVT channel can carry UE's
/// `r.VT.MaxUploadsPerFrame.Streaming == 32` without being silently truncated. The staging region is sized
/// from this constant, so the raise is accounted for rather than hoped for; the old combined limit of 16 is
/// still reachable through `FVirtualTextureConfig::MaxPagesUploadedPerFrame`.
constexpr std::size_t KMaxPageUploadsPerFrame = 32;

/// @brief Hard ceiling on the per-frame TILE payload copies (one per layer of an admitted page).
///
/// Since W2-4 the budget counts payloads, not pages: a 4-layer page is four staged `136 x 136 x 4` blocks,
/// so the staging region below is sized by this rather than by `KMaxPageUploadsPerFrame * KVTMaxLayers`
/// (which would be four times the host-visible memory for a budget the frame cannot spend anyway).
constexpr std::size_t KMaxTileCopiesPerFrame = KMaxPageUploadsPerFrame;

/// @brief Bytes of the `CpuToGpu` staging region reserved for TILE payloads in ONE slot.
constexpr std::size_t KTileStageBase = KMaxTileCopiesPerFrame * KVTTileBytes;

/// @brief Bytes reserved per registered texture for its SINGLE-WORD (legacy `R32_UInt`) page-table chain.
///
/// The worst legal virtual texture is `KMaxVirtualEdge^2` == `128 x 128` pages, whose fully mipped chain
/// is 21 845 entries == 87 380 bytes. Reserving the maximum keeps the staging layout a pure arithmetic
/// function of the texture's registration index (no allocator, no per-frame bookkeeping), at the cost of
/// well under a megabyte of host-visible memory per ring slot.
constexpr std::size_t KTableStageBytesSingleWord = 87380;

/// @brief The same reservation for a MULTI-LAYER page table (`R32G32_UInt`, two words per texel).
constexpr std::size_t KTableStageBytesMultiWord = KTableStageBytesSingleWord * KVTMultiLayerPageTableWords;

/// @brief Maximum number of entries in one worst-case page-table chain (21 845 for 16384^2).
constexpr std::size_t KMaxPageTableEntries = KTableStageBytesSingleWord / sizeof(std::uint32_t);

// The per-texture reservation is EXACTLY the worst legal chain: 128 x 128 pages, fully mipped, is 21 845
// entries. A bigger `KMaxVirtualEdge` or a narrower page would break this build rather than silently
// overrunning a staging region at run time.
static_assert(KMaxPageTableEntries == 21845u,
	"the page-table staging reservation must equal the 16384^2 fully-mipped page count");
static_assert(KTableStageBytesMultiWord == KTableStageBytesSingleWord * KVTMultiLayerPageTableWords,
	"a multi-layer chain reservation is the single-word one times the page table's words per texel");

/// @brief Words of one feedback ring (`count + KVTMaxFeedbackRequests` entries).
constexpr std::size_t KFeedbackWords = static_cast<std::size_t>(KVTMaxFeedbackRequests) + 1u;

/// @brief Bytes of one feedback ring.
constexpr std::size_t KFeedbackBytes = KFeedbackWords * sizeof(std::uint32_t);

// -- VT-05: the cross-frame pending queue (ported from UE 5.6 `UniquePageList.h:26-84`) -------------

/// @brief Open-addressing hash table extent for pending-page de-duplication (`16 * 1024`).
constexpr std::size_t KVTUniquePageHashSize = 16u * 1024u;

/// @brief How many distinct pages the pending queue may hold at once (`8 * 1024`).
///
/// The ONLY cap that can still lose a request, and it is counted (`LostPages`) when it is hit. 8192 is
/// UE's `FUniquePageList::MaxUniquePages`, i.e. two full 16 384 x 16 384 mip-0 levels of requests.
constexpr std::size_t KVTMaxUniquePendingPages = 8u * 1024u;

/// @brief `0xFFFF` == "empty hash slot" (`FUniquePageList::Initialize` memsets to `0xff`).
constexpr std::uint32_t KVTEmptyHashSlot = KInvalidIndex;

// -- VT-03 deepening: incremental page-table rebuild -----------------------------------------------------

/// @brief Past this many painter rectangles a rebuild falls back to the whole chain (counted, never hidden).
constexpr std::size_t KVTMaxIncrementalPageUpdates = 4096;

/// @brief How many painter rectangles ONE frame may hand to the GPU update list (the raster SSBO's size).
///
/// 2048 rectangles x 16 B == 32 KiB per ring slot. A frame that legitimately needs more (a registration's
/// first root page paints its whole subtree) keeps using the CPU rectangle copy for the overflow, so the cap
/// can never loses an update -- it only decides which of the two byte-identical writers applies it.
constexpr std::size_t KVTMaxRasterUpdatesPerFrame = 2048;

/// @brief Alignment the engine requires for a storage-buffer bind offset (`minStorageBufferOffsetAlignment`).
///
/// `Vulkan` guarantees 256 at most, so rounding to it is always legal and keeps one update buffer per slot
/// usable by every page table of the frame.
constexpr std::size_t KVTRasterBufferAlignment = 256;

// -- VT-02: asynchronous tile IO -------------------------------------------------------------------

/// @brief How many distinct tile payloads may be resident in the read cache at once (~4.7 MB).
constexpr std::size_t KVTMaxQueuedTileReads = 64;

/// @brief How many pages the prefetch stage submits per frame (the budget the next frame will consume).
constexpr std::size_t KVTMaxAsyncReadsPerFrame = 8;

/// @brief How many tile reads may be in flight on the host task system at once.
constexpr std::size_t KVTMaxAsyncReadsInFlight = 32;

/// @brief How many frames an un-consumed read result is kept before it is dropped.
constexpr std::uint64_t KVTReadRetentionFrames = 3;

// -- VT-05 / VT-16: the feedback drain epoch gate --------------------------------------------------

/// @brief Consecutive deferred drains after which the gate is forced open (a wedged-epoch safety net).
constexpr std::uint32_t KVTMaxConsecutiveDeferredDrains = 8;

/// @brief The 16 x 16 = 1/256 decimation tile edge the sampling snippet is told to use.
constexpr std::uint32_t KVTFeedbackTileSize = 16u;

// -- Throttled diagnostic event ids (so a repeatable condition logs once, not every frame) ---------

constexpr std::uint32_t KVTEvtFeedbackOverflow = 1;
constexpr std::uint32_t KVTEvtStaleFeedback    = 2;
constexpr std::uint32_t KVTEvtLostPages        = 3;
constexpr std::uint32_t KVTEvtDeferredDrain    = 4;
constexpr std::uint32_t KVTEvtReadFailure      = 5;

/// @brief Wave 2 / VT-07: the residency regulator has pinned the mip bias at its ceiling.
constexpr std::uint32_t KVTEvtMipBiasSaturated = 6;

/// @brief Wave 3 / VT-13: the shared page-table address space failed its own consistency audit.
constexpr std::uint32_t KVTEvtSharedSpaceCorrupt = 7;

/// @brief Wave 3 / VT-10: an RVT provider answered `Saturated` (the bake is scheduled too early).
constexpr std::uint32_t KVTEvtRvtSaturated = 8;

/// @brief How often a repeating diagnostic condition may emit one warning (frames).
constexpr std::uint64_t KVTEvtThrottleFrames = 120u;

// -- Bit-layout helpers ----------------------------------------------------------------------------
//
// The SHIFTS are derived from the widths the public header publishes, and the resulting masks are
// `static_assert`ed against the literals `KVirtualTextureSampleGlsl` hard-codes (GLSL cannot see a C++
// constant), so a width change can never silently disagree with the shader half of the ABI.
constexpr std::uint32_t KVTFeedbackPageXShift      = 0u;
constexpr std::uint32_t KVTFeedbackPageYShift      = KVTFeedbackPageXShift + KVTFeedbackPageXBits;
constexpr std::uint32_t KVTFeedbackMipShift        = KVTFeedbackPageYShift + KVTFeedbackPageYBits;
constexpr std::uint32_t KVTFeedbackSlotShift       = KVTFeedbackMipShift + KVTFeedbackMipBits;
constexpr std::uint32_t KVTFeedbackGenerationShift = KVTFeedbackSlotShift + KVTFeedbackSlotBits;

/// @brief `(1 << Bits) - 1`, i.e. the mask of a `Bits`-wide field.
[[nodiscard]] constexpr std::uint32_t KVTFieldMask(std::uint32_t Bits) noexcept
{
	return (1u << Bits) - 1u;
}

static_assert(KVTFeedbackGenerationShift + KVTFeedbackGenerationBits == 32u,
	"the feedback word's fields must tile the whole 32-bit word");
// The GLSL snippet packs with these literals; if a width ever changes, THIS is the assertion that fires.
static_assert(KVTFieldMask(KVTFeedbackPageXBits) == 0x3FFu,
	"the PageX mask must match the literal `KVirtualTextureSampleGlsl` packs with");
static_assert(KVTFieldMask(KVTFeedbackPageYBits) == 0x3FFu,
	"the PageY mask must match the literal `KVirtualTextureSampleGlsl` packs with");
static_assert(KVTFieldMask(KVTFeedbackMipBits) == 0xFu,
	"the MipLevel mask must match the literal `KVirtualTextureSampleGlsl` packs with");
static_assert(KVTFieldMask(KVTFeedbackSlotBits) == 0x7u,
	"the VtSlotIndex mask must match the literal `KVirtualTextureSampleGlsl` packs with");
static_assert(KVTFieldMask(KVTFeedbackGenerationBits) == 0x1Fu,
	"the Generation mask must match the literal `KVirtualTextureSampleGlsl` packs with");
static_assert(1u << KVTFeedbackGenerationShift == 0x08000000u,
	"the generation field must sit in bits 27..31 of the feedback word");

/// @brief Packs one page-table entry exactly as the GLSL snippet decodes it.
[[nodiscard]] constexpr std::uint32_t PackPageEntry(std::uint32_t PhysTileX, std::uint32_t PhysTileY,
	std::uint32_t ResidentMip) noexcept
{
	return (PhysTileX & 0xFFFu) | ((PhysTileY & 0xFFFu) << 12u) | ((ResidentMip & 0x7Fu) << 24u)
		| (1u << 31u);
}

/// @brief The packed `VtSlotIndex | Generation << 3` token of one feedback word (`bits 24..31`).
[[nodiscard]] constexpr std::uint32_t RequestFeedbackToken(std::uint32_t Word) noexcept
{
	return (Word >> KVTFeedbackSlotShift) & KVTFieldMask(KVTFeedbackSlotBits + KVTFeedbackGenerationBits);
}

/// @brief The registration slot of one feedback word (`bits 24..26`, VT-04).
[[nodiscard]] constexpr std::uint32_t RequestSlotIndex(std::uint32_t Word) noexcept
{
	return VTFeedbackTokenSlot(RequestFeedbackToken(Word));
}

/// @brief The generation of one feedback word (`bits 27..31`, VT-04; `0` == unversioned).
[[nodiscard]] constexpr std::uint32_t RequestGeneration(std::uint32_t Word) noexcept
{
	return VTFeedbackTokenGeneration(RequestFeedbackToken(Word));
}

/// @brief The mip level of one feedback request word (`bits 20..23`).
[[nodiscard]] constexpr std::uint32_t RequestMip(std::uint32_t Word) noexcept
{
	return (Word >> KVTFeedbackMipShift) & KVTFieldMask(KVTFeedbackMipBits);
}

/// @brief The page Y of one feedback request word (`bits 10..19`).
[[nodiscard]] constexpr std::uint32_t RequestPageY(std::uint32_t Word) noexcept
{
	return (Word >> KVTFeedbackPageYShift) & KVTFieldMask(KVTFeedbackPageYBits);
}

/// @brief The page X of one feedback request word (`bits 0..9`).
[[nodiscard]] constexpr std::uint32_t RequestPageX(std::uint32_t Word) noexcept
{
	return (Word >> KVTFeedbackPageXShift) & KVTFieldMask(KVTFeedbackPageXBits);
}

/// @brief The 8-bit token a shader must pass for `Slot` at `Generation` (`(Gen << 3) | Slot`).
///
/// Delegates to the public `VTPackFeedbackToken` (VT-04): the token layout is an ABI detail the header
/// publishes, so the packing rule must live in exactly one place -- the place the acceptance test can walk.
[[nodiscard]] constexpr std::uint32_t PackFeedbackToken(std::uint32_t Slot,
	std::uint32_t Generation) noexcept
{
	return VTPackFeedbackToken(Slot, Generation);
}

/// @brief The 64-bit key of one (registration slot, page) streaming read.
[[nodiscard]] constexpr std::uint64_t MakeStreamKey(std::uint32_t VtIndex,
	std::uint32_t PageIndex) noexcept
{
	return (static_cast<std::uint64_t>(VtIndex) << 32u) | static_cast<std::uint64_t>(PageIndex);
}

/// @brief `MurmurFinalize32` (UE 5.6 `FMath::MurmurFinalize32`), the hash of the pending-page table.
[[nodiscard]] constexpr std::uint32_t MurmurFinalize32(std::uint32_t Hash) noexcept
{
	Hash ^= Hash >> 16u;
	Hash *= 0x85EBCA6Bu;
	Hash ^= Hash >> 13u;
	Hash *= 0xC2B2AE35u;
	Hash ^= Hash >> 16u;
	return Hash;
}

/// @brief How many mips a `Pages` x `Pages` page grid has (ceil-halving, exactly `ComputeMipCount`).
[[nodiscard]] constexpr std::uint32_t MaxMipCountFor(std::uint32_t Pages) noexcept
{
	std::uint32_t Count = 1;
	while (Pages > 1u)
	{
		Pages = (Pages + 1u) / 2u;
		++Count;
	}
	return Count;
}

/// @brief The largest virtual page count per axis the codec allows (`KMaxVirtualEdge / KVTPageSize`).
constexpr std::uint32_t KMaxVirtualPagesPerAxis = VirtualTextureCodec::KMaxVirtualEdge / KVTPageSize;

// The bit budgets are PROVEN here, where both the codec limits and the request layout are visible: a
// future geometry change (a bigger `KMaxVirtualEdge`, a smaller page, more registration slots) breaks the
// build instead of silently truncating every feedback word (VT-04).
static_assert(KMaxVirtualPagesPerAxis <= KVTFeedbackMaxPagesPerAxis,
	"a virtual page coordinate must fit the 10-bit PageX/PageY feedback fields");
static_assert(VirtualTextureCodec::KMaxVirtualEdge % KVTPageSize == 0u,
	"the codec's maximum virtual edge must be a whole number of pages");
static_assert(MaxMipCountFor(KMaxVirtualPagesPerAxis) <= KVTFeedbackMaxMipLevels,
	"the deepest legal page-table mip chain must fit the 4-bit MipLevel feedback field");
static_assert(MaxMipCountFor(KMaxVirtualPagesPerAxis) <= 0x7Fu,
	"`PackPageEntry` stores the resident mip in 7 bits");
static_assert(KVTMaxPhysicalTilesPerAxis * KVTPhysicalTileSize <= 0xFFFFu,
	"the physical atlas extent must stay inside the 12-bit tile-coordinate page-table entry");
static_assert(KVTMaxUniquePendingPages < 0xFFFFu,
	"the pending-page hash stores a `uint32` index, so the unique page count must stay well below 4G");
static_assert(KVTUniquePageHashSize > KVTMaxUniquePendingPages,
	"the open-addressing table must never be full: a full table means an infinite probe loop");

// -- One resident physical tile of the pool -------------------------------------------------------

/// @brief The OWNERSHIP half of one physical tile (the LRU policy lives in the page allocator).
///
/// Since W2-4 (VT-07) the eviction order, the 15-frame hysteresis, the lock state and the pinned-root state
/// all live in `Maho::FBinaryHeapPageAllocator`; this struct only remembers WHICH virtual page currently
/// occupies a physical slot, which is what the page-table rebuild and the eviction bookkeeping need. Keeping
/// the two concerns apart is what makes "the allocator chose a victim" and "the evicted page must fall back
/// to its ancestor" two independent, testable steps.
struct FPhysicalSlot
{
	bool          bOccupied = false;
	std::uint32_t VtId      = 0;
	std::uint32_t PageIndex = 0;
	std::uint32_t MipLevel  = 0;
	bool          bRoot     = false;
};

/// @brief One virtual page's residency state (the CPU side of the page table).
struct FVirtualPage
{
	bool          bResident = false;
	bool          bRoot     = false;
	bool          bLocked   = false;
	std::uint32_t Slot      = 0;
	std::uint64_t LastUsedFrame = 0;
};

/// @brief Everything the pool knows about ONE registered virtual texture.
struct FVirtualTextureRecord
{
	bool          bLive      = false;
	std::uint32_t VtId       = 0;
	EVirtualTextureSourceType SourceType = EVirtualTextureSourceType::StreamingFile;

	std::uint32_t VirtualWidth  = 0;
	std::uint32_t VirtualHeight = 0;
	std::uint32_t PageCountX    = 0;
	std::uint32_t PageCountY    = 0;
	std::uint32_t MipCount      = 0;
	std::uint32_t TotalPages    = 0;

	/// @brief Per-mip base index into `Pages` / `TableShadow` (`MipOffset[m]`).
	std::vector<std::uint32_t> MipOffset;
	std::vector<std::uint32_t> MipWidth;
	std::vector<std::uint32_t> MipHeight;
	std::vector<FVirtualPage>  Pages;

	/// @brief The packed page-table words, in the exact order the chain is uploaded in.
	///
	/// `TotalPages * TableWords` words: `TableWords == 1` is the legacy `R32_UInt` layout (one texel per
	/// page), `TableWords == 2` the multi-layer `R32G32_UInt` one (two 15-bit UE entries per word).
	std::vector<std::uint32_t> TableShadow;

	/// @brief How many 32-bit words ONE page-table texel occupies (`1` or `2`, from the pool's layer count).
	std::uint32_t TableWords = 1;

	/// @brief `TileIndexByPage[layer * TotalPages + pageIndex]` -> index into `Tiles` (`KInvalidIndex` when
	///        the archive does not carry that page of that layer).
	std::vector<std::uint32_t> TileIndexByPage;

	/// @brief How many layers this registration actually produces (`1..KVTMaxLayers`).
	///
	/// `min(archive / provider layers, pool layers)`: a single-layer v1 archive into a 4-layer pool produces
	/// ONE layer (the pool must not fabricate the other three), and a 4-layer archive into a 1-layer pool
	/// produces one as well (the other three cannot be sampled).
	std::uint32_t ArchiveLayerCount = 0;

	/// @brief The per-layer encoding, as declared by the archive (v2) or `Rgba8` (v1 / RVT).
	std::array<EVirtualTextureCompressionType, KVTMaxLayers> LayerCompression{};

	/// @brief W2C.4: the PHYSICAL format each layer's resident pages are charged at.
	///
	/// `FVirtualTextureConfig::ResolveLayerPhysicalFormat(Layer, LayerCompression[Layer])`, resolved once at
	/// registration so the loader, the upload path and the residency statistics read ONE number per layer. A
	/// layer cooked `Bc1` in a pool that keeps compressed pages resolves to `Bc1` and therefore costs
	/// `9 248 B` per resident page instead of `73 984 B` -- the point of W2C.4.
	std::array<EVirtualTexturePhysicalFormatType, KVTMaxLayers> LayerPhysicalFormat{};

	/// @brief Bytes the archive occupies on disk (`0` for an RVT).
	std::uint64_t ArchiveBytesOnDisk = 0;

	/// @brief What every tile of that archive would occupy uncompressed (`TileCount * 73 984`).
	std::uint64_t ArchiveBytesUncompressed = 0;

	FRHITextureHandle PageTable{};
	bool              bPageTableInitialized = false;
	bool              bTableDirty           = false; ///< residency changed -> entries must be rebuilt
	bool              bTableNeedsUpload     = false; ///< shadow is newer than the GPU copy
	bool              bTableFullRebuild     = false; ///< rebuild the whole chain (registration / bail-out)

	/// @brief `true` when the last rebuild wrote the WHOLE chain, so the upload must carry every mip.
	bool              bWholeChainUpload     = false;

	/// @brief The registration's block inside the SHARED page-table address space (VT-13), in mip-0 pages.
	///
	/// `(0, 0)` in the default one-texture-per-registration mode. In shared mode every rectangle and every
	/// GPU update carries `(OriginX >> mip, OriginY >> mip)`, which the allocator's alignment rule makes an
	/// exact integer shift.
	std::uint32_t PageTableOriginX = 0;
	std::uint32_t PageTableOriginY = 0;

	/// @brief The shared space's owner id for this registration (`0` when the mode is off).
	std::uint32_t SpaceOwnerId = 0;

	/// @brief The painter expander for THIS registration's page grid (VT-03 deepening, `VirtualTexturePageMap.h`).
	///
	/// Its sorted key array is rebuilt once per frame from the RESIDENT pages only -- and residency is capped
	/// by the physical pool (at most `32 * 32`), never by the virtual texture's page count. That is the
	/// structural reason an incremental update costs `O(pool)` and not `O(TotalPages x MipCount)`.
	FVirtualTexturePageMap PageMap;

	/// @brief Pages whose entry must be re-derived this frame (`{mip, x, y}`), deduplicated by the expander.
	std::vector<FVTPageUpdate> PendingUpdates;

	/// @brief The DISJOINT painter rectangles the last rebuild expanded, in coarse-to-fine order.
	///
	/// Kept until the passes are recorded (the GPU update list and the CPU copy plan are both built from it),
	/// then cleared at the start of the next rebuild.
	std::vector<FVTPageTableUpdateRect> PainterRects;

	IVirtualTextureBakeProvider* BakeProvider = nullptr;
	std::string                  VirtualFilePath;
	std::string                  DebugName;
	std::vector<VirtualTextureCodec::FVirtualTextureTile> Tiles;
};

/// @brief A request QUEUED by the CPU (registration / `RequestPage` / `MarkRegionDirty`).
struct FQueuedRequest
{
	std::uint32_t VtIndex      = 0;
	std::uint32_t PageIndex    = 0;
	bool          bBake        = false;
	bool          bHighPriority = false; ///< registration root pages and `MarkRegionDirty` pages
};

/// @brief One `.mvtex` tile payload read off the frame thread (VT-02).
///
/// `bDone` / `bOk` are written by a `FTaskSystem` worker and read by the frame thread, so they are
/// atomics: the payload itself is only touched after both were observed, which is exactly the
/// happens-before the release/acquire pair below establishes.
struct FVTTileRead
{
	std::vector<std::byte> Bytes;
	std::atomic<bool>      bDone{ false };
	std::atomic<bool>      bOk{ false };
};

using FVTTileReadPtr = std::shared_ptr<FVTTileRead>;

/// @brief One page the pool decided to bring in THIS frame, with the slot it landed in.
struct FResolvedPage
{
	std::uint32_t  VtIndex   = 0;
	std::uint32_t  PageIndex = 0;
	std::uint32_t  Slot      = 0;
	bool           bBake     = false;

	/// @brief How many layer payloads this page carries (`>= 1`).
	std::uint32_t LayerCount = 0;

	/// @brief One `.mvtex` payload PER LAYER, already in memory (`nullptr` for an RVT page).
	///
	/// Carrying them here is what makes the RDG execute body a pure `memcpy` + `CopyBufferToTexture`: the
	/// read happened in `Setup` (or on a worker thread a frame earlier), never inside the recorded pass.
	std::array<FVTTileReadPtr, KVTMaxLayers> LayerPayloads{};
};

/// @brief One SVT tile copy, fully resolved (`payload -> decode / block copy -> staging -> atlas[layer]`).
///
/// The payload is ALREADY IN MEMORY when this record is created and `Bytes` is already in the ATLAS
/// LAYER'S format: a BC1 / BC5 / YCoCg payload is expanded to `136 x 136 RGBA8` when the layer's atlas is
/// `R8G8B8A8_UNorm` (the default declaration, or a device without `textureCompressionBC`), or copied as its
/// own `9 248` / `18 496` block bytes when the atlas really is block compressed (a declared `Bc1` / `Bc5`
/// layer on a capable device). The RDG execute body only memcpys `PayloadBytes` into the mapped staging
/// region and records the copy, so a tile upload can never block on the disk OR on a codec
/// (VT-02 / VT-11 / W2C.4).
struct FTileUpload
{
	std::uint32_t          StagingOffset = 0;
	std::uint32_t          DstX          = 0;
	std::uint32_t          DstY          = 0;

	/// @brief Which atlas layer this tile feeds (`0..KVTMaxLayers-1`).
	std::uint32_t          LayerIndex    = 0;

	/// @brief W2C.4: how many bytes of `Bytes` must be staged and copied.
	///
	/// `73 984` for an RGBA8 atlas layer, `9 248` (BC1) or `18 496` (BC5 / YCoCg-BC3) for a compressed one.
	/// This is what makes the per-frame staging footprint -- and therefore the page budget -- follow the
	/// physical format instead of always reserving the uncompressed page.
	std::uint32_t          PayloadBytes  = 0;

	/// @brief W2C.4: the physical format those bytes ARE (the ATLAS layer's format).
	EVirtualTexturePhysicalFormatType PhysicalFormat = EVirtualTexturePhysicalFormatType::Rgba8;

	/// @brief W2C.4: the bytes to stage, already in `PhysicalFormat` (`PayloadBytes` of them are valid).
	std::vector<std::byte> Bytes;
};

/// @brief One RVT page bake, fully resolved (which page of which layers into which tile).
struct FRvtBake
{
	IVirtualTextureBakeProvider* Provider = nullptr;

	/// @brief The engine-computed footprint + destination rect (`VTComputePageBakeTransform`), so a provider
	///        can never disagree with the pool about `UVRange` or the 4 px border.
	FVTPageBakeTransform Transform{};
};

/// @brief One DIRTY RECTANGLE of one page table mip, and where its first entry sits inside `Bytes`.
struct FTableMipUpload
{
	std::uint32_t Width      = 0;
	std::uint32_t Height     = 0;
	std::uint32_t MipLevel   = 0;
	std::uint32_t DstX       = 0;
	std::uint32_t DstY       = 0;
	std::uint32_t ByteOffset = 0;
};

/// @brief One page table's dirty slices, ready to be memcpy'd into staging and copied mip by mip.
struct FTableUploadPlan
{
	FRDGTextureHandle            Graph         = {};
	std::uint64_t                StagingOffset = 0;
	std::vector<std::byte>       Bytes;
	std::vector<FTableMipUpload> Mips;
};

/// @brief One page table's GPU update list: `uvec4` records + the per-mip dispatch windows (VT-03 deepening).
///
/// The list is built by SORTING the frame's painter rectangles by mip, so every mip occupies one contiguous
/// `[FirstUpdate, FirstUpdate + NumUpdates)` window inside the shared `CpuToGpu` buffer -- exactly the
/// `FirstUpdate / NumUpdates` pair `PageTableUpdate.usf:6-7` is driven by.
struct FTableRasterPlan
{
	FRDGTextureHandle Graph         = {};
	std::uint64_t     StagingOffset = 0;
	std::uint32_t     UpdateCount   = 0;

	/// @brief Per-mip window inside the update list (`FirstUpdate` + `NumUpdates`); `NumUpdates == 0` skips.
	std::array<std::uint32_t, KVTPageMapMaxLevels> FirstUpdate{};
	std::array<std::uint32_t, KVTPageMapMaxLevels> NumUpdates{};
};

// -- VT-12: the immutable registration snapshot the cross-thread entry points read ---------------
//
// `RequestPage` / `MarkRegionDirty` / `GetFeedbackToken` are documented as callable from ANY thread, while
// `RegisterVirtualTexture` / `UnregisterVirtualTexture` are frame-thread calls that move whole `std::vector`
// members of `FVirtualTextureRecord` around. Reading `Textures[]` from a worker while that happened was a
// real data race (VT-13): `MipWidth[Mip]` could be sized by the OLD record and indexed with the NEW one.
//
// The fix is the textbook one UE approaches from the other side: the writers build a NEW, SMALL, immutable
// snapshot of everything a request needs to resolve itself (geometry + id + generation + token), publish it
// with a release store, and never mutate it again. Readers take a `shared_ptr` copy with an acquire load and
// work exclusively on that -- so a `std::shared_ptr` refcount is the only thing the two sides share, and it is
// atomic. No lock, no tearing, no lifetime question: the old snapshot simply dies when its last reader drops
// its copy, which is the "RCU grace period" without a deferral queue.
//
// The snapshot deliberately carries NO `Pages`, NO `Tiles`, NO `TableShadow`: it is a few hundred BYTES per
// registration (four small arrays), so rebuilding it on every register/unregister is free and a reader never
// has to touch anything the frame thread can write.

/// @brief What one registration looks like to a cross-thread reader (immutable once published).
struct FVTRegistryEntry
{
	/// @brief Live registration id (`KInvalidVirtualTextureId` == the slot is free).
	std::uint32_t VtId = KInvalidVirtualTextureId;

	bool          bLive      = false;
	EVirtualTextureSourceType SourceType = EVirtualTextureSourceType::StreamingFile;

	std::uint32_t PageCountX = 0;
	std::uint32_t PageCountY = 0;
	std::uint32_t MipCount   = 0;
	std::uint32_t TotalPages = 0;

	/// @brief The 5-bit generation of this slot (VT-04), i.e. the token's high half.
	std::uint32_t Generation = 0;

	/// @brief Per-mip geometry: page counts of every level (the smallest a page index needs).
	std::array<std::uint32_t, KVTPageMapMaxLevels> MipWidth{};
	std::array<std::uint32_t, KVTPageMapMaxLevels> MipHeight{};
	std::array<std::uint32_t, KVTPageMapMaxLevels> MipOffset{};

	/// @brief `Record.DebugName` is deliberately NOT copied: a `std::string` in the snapshot would make it an
	/// owning type, and the reading paths never log.
};

/// @brief The whole registration table, as one immutable RCU object.
struct FVTRegistrySnapshot
{
	std::array<FVTRegistryEntry, KVTMaxVirtualTextures> Entries{};

	/// @brief Resolves `MipLevel/PageX/PageY` of one entry to its `PageIndex` (`KInvalidIndex` when outside).
	[[nodiscard]] std::uint32_t PageIndexOf(const FVTRegistryEntry& Entry, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY) const noexcept
	{
		if (MipLevel >= Entry.MipCount || PageX >= Entry.MipWidth[MipLevel]
			|| PageY >= Entry.MipHeight[MipLevel])
		{
			return KInvalidIndex;
		}
		return Entry.MipOffset[MipLevel] + PageY * Entry.MipWidth[MipLevel] + PageX;
	}

	/// @brief The slot whose `VtId` matches, or `KInvalidIndex`.
	[[nodiscard]] std::uint32_t Find(uint32_t VtId) const noexcept
	{
		if (VtId == KInvalidVirtualTextureId)
		{
			return KInvalidIndex;
		}
		for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
		{
			if (Entries[Index].bLive && Entries[Index].VtId == VtId)
			{
				return Index;
			}
		}
		return KInvalidIndex;
	}
};

/// @brief One page request that survives frames (VT-05).
struct FVTPendingRequest
{
	std::uint32_t VtIndex   = 0;
	std::uint32_t PageIndex = 0;
	bool          bBake     = false;
	bool          bDirty    = false;
};

/// @brief Cross-frame, de-duplicated, PRIORITY-ordered pending-page queue (Wave 0 / VT-05).
///
/// The old `PendingPages` vector was cleared at the top of every `DrainFeedback`, so a request that did not
/// fit the per-frame budget was simply gone -- while the comment promised "the rest stays requested and
/// arrives next frame". This queue fixes that by construction:
///   - it SURVIVES frames; a page leaves only when it becomes resident (or its texture is unregistered);
///   - `MarkRegionDirty` / registration root pages live in a HIGH-PRIORITY tier that is always served
///     first, so a brush edit can never be starved by GPU feedback;
///   - de-duplication uses the open-addressing table of UE 5.6 `UniquePageList.h:26-84`
///     (`HashSize = 16 * 1024`, `MaxUniquePages = 8 * 1024`, `MurmurFinalize32(page) & (Size - 1)`, linear
///     probe, `0xFFFF` == empty), which replaces the O(N^2) linear scan that turned one 21 845-page
///     `MarkRegionDirty` into ~480 million comparisons;
///   - the only remaining loss point is the hard cap, and that is counted (`LostPages`).
class FVTPendingQueue
{
public:
	FVTPendingQueue()
	{
		HashSlot.fill(KVTEmptyHashSlot);
	}

	void Reset()
	{
		Entries.clear();
		DirtyOrder.clear();
		StreamOrder.clear();
		DirtyHead    = 0;
		StreamHead   = 0;
		AliveCount   = 0;
		HashSlot.fill(KVTEmptyHashSlot);
	}

	/// @brief Compacts consumed entries and rebuilds the hash table (once per frame, `O(pending)`).
	///
	/// Rebuilding instead of supporting removal keeps the insert path exactly the UE shape: fixed capacity,
	/// no rehash, no per-add allocation.
	void BeginFrame()
	{
		std::vector<FEntry> Survivors;
		Survivors.reserve(AliveCount);
		for (const FEntry& Entry : Entries)
		{
			if (Entry.bAlive)
			{
				Survivors.push_back(Entry);
			}
		}
		Entries.swap(Survivors);

		DirtyOrder.clear();
		StreamOrder.clear();
		DirtyOrder.reserve(Entries.size());
		StreamOrder.reserve(Entries.size());
		for (std::uint32_t Index = 0; Index < Entries.size(); ++Index)
		{
			(Entries[Index].bDirty ? DirtyOrder : StreamOrder).push_back(Index);
		}
		DirtyHead  = 0;
		StreamHead = 0;

		HashSlot.fill(KVTEmptyHashSlot);
		for (std::uint32_t Index = 0; Index < Entries.size(); ++Index)
		{
			InsertIntoHash(Index);
		}
	}

	/// @brief Queues one page (`false` when the hard cap is reached: the caller counts `LostPages`).
	[[nodiscard]] bool Add(std::uint32_t VtIndex, std::uint32_t PageIndex, bool bBake, bool bDirty)
	{
		const std::uint32_t Key = (VtIndex << 24u) | (PageIndex & 0xFFFFFFu);
		std::uint32_t HashIndex = MurmurFinalize32(Key) & (KVTUniquePageHashSize - 1u);

		for (;;)
		{
			const std::uint32_t Slot = HashSlot[HashIndex];
			if (Slot == KVTEmptyHashSlot)
			{
				return Allocate(HashIndex, Key, VtIndex, PageIndex, bBake, bDirty);
			}
			const FEntry& Existing = Entries[Slot];
			if (Existing.bAlive && Existing.Key == Key)
			{
				// Already queued: a bake request upgrades a plain stream-in (an edited RVT page must be
				// RE-PRODUCED, not merely fetched) and a dirty request promotes the entry to the
				// high-priority tier. Never the other way around.
				FEntry& Mutable = Entries[Slot];
				Mutable.bBake   = Mutable.bBake || bBake;
				if (bDirty && !Mutable.bDirty)
				{
					Mutable.bDirty = true;
					DirtyOrder.push_back(Slot);
				}
				return true;
			}
			if (!Existing.bAlive)
			{
				// A recycled hash slot whose entry was consumed: report it as EMPTY and reuse the slot.
				return Allocate(HashIndex, Key, VtIndex, PageIndex, bBake, bDirty);
			}
			HashIndex = (HashIndex + 1u) & (KVTUniquePageHashSize - 1u);
		}
	}

	/// @brief Pops up to `Budget` requests, HIGH PRIORITY first (`VT-05`).
	std::size_t PopBatch(std::size_t Budget, std::vector<FVTPendingRequest>& Out)
	{
		const std::size_t Start = Out.size();
		while (Out.size() - Start < Budget && PopOne(DirtyOrder, DirtyHead, Out))
		{
		}
		while (Out.size() - Start < Budget && PopOne(StreamOrder, StreamHead, Out))
		{
		}
		return Out.size() - Start;
	}

	/// @brief Copies up to `MaxCount` still-queued requests, in the order the next frame will pop them.
	///
	/// One pass over both tiers, so the prefetch stage costs `O(pending)` per frame rather than
	/// `O(prefetch * pending)` (the queue can hold thousands of pages after a large `MarkRegionDirty`).
	std::size_t CollectAlive(std::size_t MaxCount, std::vector<FVTPendingRequest>& Out) const
	{
		const std::size_t Start = Out.size();
		CollectFrom(DirtyOrder, DirtyHead, MaxCount, Start, Out);
		CollectFrom(StreamOrder, StreamHead, MaxCount, Start, Out);
		return Out.size() - Start;
	}

	[[nodiscard]] std::size_t GetPendingCount() const noexcept { return AliveCount; }

	/// @brief Forgets every request of one registration slot (it was unregistered: slot reuse otherwise
	///        aliases a different texture's pages).
	void DropVt(std::uint32_t VtIndex)
	{
		for (FEntry& Entry : Entries)
		{
			if (Entry.bAlive && Entry.VtIndex == VtIndex)
			{
				Entry.bAlive = false;
				if (AliveCount > 0)
				{
					--AliveCount;
				}
			}
		}
	}

private:
	struct FEntry
	{
		std::uint32_t Key       = 0;
		std::uint32_t VtIndex   = 0;
		std::uint32_t PageIndex = 0;
		bool          bBake     = false;
		bool          bDirty    = false;
		bool          bAlive    = false;
	};

	[[nodiscard]] bool Allocate(std::uint32_t HashIndex, std::uint32_t Key, std::uint32_t VtIndex,
		std::uint32_t PageIndex, bool bBake, bool bDirty)
	{
		if (AliveCount >= KVTMaxUniquePendingPages)
		{
			return false; // the hard cap: the caller counts LostPages, so this is never silent
		}
		const std::uint32_t Slot = static_cast<std::uint32_t>(Entries.size());
		Entries.push_back(FEntry{ Key, VtIndex, PageIndex, bBake, bDirty, true });
		HashSlot[HashIndex] = Slot;
		++AliveCount;
		(bDirty ? DirtyOrder : StreamOrder).push_back(Slot);
		return true;
	}

	[[nodiscard]] bool PopOne(std::vector<std::uint32_t>& Order, std::size_t& Head,
		std::vector<FVTPendingRequest>& Out)
	{
		while (Head < Order.size())
		{
			const std::uint32_t Slot = Order[Head];
			++Head;
			FEntry& Entry = Entries[Slot];
			if (!Entry.bAlive)
			{
				continue; // promoted to the other tier, already popped, or dropped with its texture
			}
			Entry.bAlive = false;
			if (AliveCount > 0)
			{
				--AliveCount;
			}
			Out.push_back(
				FVTPendingRequest{ Entry.VtIndex, Entry.PageIndex, Entry.bBake, Entry.bDirty });
			return true;
		}
		return false;
	}

	/// @brief Appends the alive entries of ONE tier, from its head, up to the shared `MaxCount` budget.
	void CollectFrom(const std::vector<std::uint32_t>& Order, std::size_t Head, std::size_t MaxCount,
		std::size_t Start, std::vector<FVTPendingRequest>& Out) const
	{
		for (std::size_t Index = Head; Index < Order.size(); ++Index)
		{
			if (Out.size() - Start >= MaxCount)
			{
				return;
			}
			const FEntry& Entry = Entries[Order[Index]];
			if (!Entry.bAlive)
			{
				continue;
			}
			Out.push_back(FVTPendingRequest{ Entry.VtIndex, Entry.PageIndex, Entry.bBake, Entry.bDirty });
		}
	}

	void InsertIntoHash(std::uint32_t EntryIndex)
	{
		const std::uint32_t Key = Entries[EntryIndex].Key;
		std::uint32_t HashIndex = MurmurFinalize32(Key) & (KVTUniquePageHashSize - 1u);
		while (HashSlot[HashIndex] != KVTEmptyHashSlot)
		{
			HashIndex = (HashIndex + 1u) & (KVTUniquePageHashSize - 1u);
		}
		HashSlot[HashIndex] = EntryIndex;
	}

	std::vector<FEntry>         Entries;
	std::vector<std::uint32_t>  DirtyOrder;
	std::vector<std::uint32_t>  StreamOrder;
	std::size_t                 DirtyHead  = 0;
	std::size_t                 StreamHead = 0;
	std::size_t                 AliveCount = 0;

	/// @brief Every hash slot starts EMPTY (`0xFFFF`-equivalent), never pointing at entry `0`.
	std::array<std::uint32_t, KVTUniquePageHashSize> HashSlot;
};

/// @brief Reads one `.mvtex` tile payload, zero-padding a short read (a corrupt tile must never be a hole).
///
/// Called from the frame thread (Setup-phase fallback) or from a `FTaskSystem` worker (async prefetch);
/// `IVirtualFileSystem::ReadFileRange` is documented thread-safe, which is what makes the second case legal.
/// The size is the payload's DECLARED size (`Tile.ByteSize`), which is `73 984` for a v1 archive and
/// `9 248` / `18 496` for a compressed v2 one --that is why this is a parameter and not `KVTTileBytes`.
[[nodiscard]] bool ReadTilePayload(std::string_view Path, std::uint64_t Offset, std::uint64_t Bytes,
	std::vector<std::byte>& Out)
{
	Out.clear();
	IVirtualFileSystem* const Vfs = GetVFS();
	if (Vfs == nullptr || Bytes == 0u)
	{
		return false;
	}
	if (!Vfs->ReadFileRange(Path, Offset, static_cast<std::size_t>(Bytes), Out))
	{
		Out.clear();
		return false;
	}
	if (Out.size() < static_cast<std::size_t>(Bytes))
	{
		Out.resize(static_cast<std::size_t>(Bytes), std::byte{ 0 });
	}
	else if (Out.size() > static_cast<std::size_t>(Bytes))
	{
		Out.resize(static_cast<std::size_t>(Bytes));
	}
	return true;
}

/// @brief The asynchronous `.mvtex` read cache / submitter (Wave 0 / VT-02).
///
/// Contract it exists to enforce: **`VFS->ReadFileRange` is never called from inside an RDG execute
/// lambda.** A frame PREPARATION stage does all of it --
///   - this frame's pages: `ReadNow` (a bounded, budget-sized read in `Setup`, before any pass is recorded);
///   - next frame's pages: `SubmitAsync` hands the read to the HOST's single `FTaskSystem` (never a private
///     thread pool), so the disk transfer overlaps this frame's recording and arrives warm.
/// A read result is consumed only when its `bDone`/`bOk` atomics say it completed, so a slow disk degrades
/// to "the page arrives a frame later" and never to "a torn payload".
class FVTUploadQueue
{
public:
	void Reset()
	{
		Reads.clear();
		Order.clear();
		Orphans.clear();
		InFlight = 0;
	}

	void SetTaskSystem(FTaskSystem* InTasks) noexcept { Tasks = InTasks; }
	[[nodiscard]] FTaskSystem* GetTaskSystem() const noexcept { return Tasks; }

	/// @brief Reaps completed reads (so the in-flight gauge is exact) and ages out un-consumed results.
	void BeginFrame(std::uint64_t FrameCounter)
	{
		for (const std::uint64_t Key : Order)
		{
			const auto It = Reads.find(Key);
			if (It == Reads.end())
			{
				continue;
			}
			FReadRequest& Request = It->second;
			if (Request.bSubmitted && Request.Read && Request.Read->bDone.load(std::memory_order_acquire))
			{
				Request.bSubmitted = false;
				if (InFlight > 0)
				{
					--InFlight;
				}
				++CompletedCount;
			}
		}
		ReapOrphans();

		std::vector<std::uint64_t> Keep;
		Keep.reserve(Order.size());
		for (const std::uint64_t Key : Order)
		{
			const auto It = Reads.find(Key);
			if (It == Reads.end())
			{
				continue;
			}
			const bool bFresh = RequestIsFresh(It->second, FrameCounter);
			if (It->second.bSubmitted || bFresh)
			{
				Keep.push_back(Key);
			}
			else
			{
				Reads.erase(It);
			}
		}
		Order.swap(Keep);
		if (Order.size() > KVTMaxQueuedTileReads)
		{
			TrimToCap();
		}
	}

	/// @brief Registers (or refreshes) the read of one page's payload.
	void Request(std::uint64_t Key, std::string_view Path, std::uint64_t Offset, std::uint64_t Bytes,
		std::uint64_t FrameCounter)
	{
		const auto It = Reads.find(Key);
		if (It != Reads.end())
		{
			FReadRequest& Request = It->second;
			Request.LastTouchedFrame = FrameCounter;
			if (std::string_view(Request.Path) == Path && Request.Offset == Offset)
			{
				return; // already queued / in flight for exactly this range
			}
			// A different range for the same (slot, page) means the slot was re-registered: the old read
			// result is for the wrong texture and must not be consumed.
			if (Request.bSubmitted && Request.Read)
			{
				Orphans.push_back(Request.Read);
			}
			Reads.erase(It);
		}
		if (Reads.size() >= KVTMaxQueuedTileReads)
		{
			return; // the cache is full: the page simply stays a candidate for a later frame
		}
		FReadRequest Fresh;
		Fresh.Path             = std::string(Path);
		Fresh.Offset           = Offset;
		Fresh.Bytes            = Bytes;
		Fresh.LastTouchedFrame = FrameCounter;
		Reads.emplace(Key, std::move(Fresh));
		Order.push_back(Key);
	}

	/// @brief Submits up to `MaxSubmissions` queued reads to the host task system (VT-02).
	///
	/// A no-op without a task system: the fallback is the synchronous `ReadNow` path in `Setup`, which is
	/// still a frame-preparation read and never an RDG-execute read.
	void SubmitAsync(std::size_t MaxSubmissions)
	{
		if (Tasks == nullptr)
		{
			return;
		}
		std::size_t Submitted = 0;
		for (const std::uint64_t Key : Order)
		{
			if (Submitted >= MaxSubmissions || InFlight >= KVTMaxAsyncReadsInFlight)
			{
				break;
			}
			const auto It = Reads.find(Key);
			if (It == Reads.end() || It->second.bSubmitted)
			{
				continue;
			}
			FReadRequest& Request = It->second;
			Request.Read          = std::make_shared<FVTTileRead>();
			Request.bSubmitted    = true;
			++InFlight;
			FVTTileReadPtr Read   = Request.Read;
			std::string    Path   = Request.Path;
			const std::uint64_t Offset = Request.Offset;
			const std::uint64_t Bytes  = Request.Bytes;

			// Mode 2 dynamic task: the setup half declares NO memory claims (the destination buffer is
			// private to this read), the execute half runs on a worker and does the blocking VFS read.
			(void)Tasks->AddTask("VirtualTexture.ReadTile",
				[Path = std::move(Path), Offset, Bytes, Read](FTaskBuilder&)
				{
					return [Path, Offset, Bytes, Read]()
					{
						const bool bOk = ReadTilePayload(Path, Offset, Bytes, Read->Bytes);
						Read->bOk.store(bOk, std::memory_order_release);
						Read->bDone.store(true, std::memory_order_release);
					};
				});
			++Submitted;
		}
	}

	/// @brief Consumes a COMPLETED read (`nullptr` while it is still in flight, or on a real read failure).
	[[nodiscard]] FVTTileReadPtr TakeReady(std::uint64_t Key)
	{
		const auto It = Reads.find(Key);
		if (It == Reads.end())
		{
			return nullptr;
		}
		FReadRequest&         Request = It->second;
		const FVTTileReadPtr  Read    = Request.Read;
		const bool            bDone   = (Read != nullptr) && Read->bDone.load(std::memory_order_acquire);
		if (!bDone)
		{
			return nullptr;
		}
		if (!Read->bOk.load(std::memory_order_acquire))
		{
			// A genuine read failure: forget it so a later frame retries instead of pinning a bad entry.
			if (Request.bSubmitted && InFlight > 0)
			{
				--InFlight;
			}
			Reads.erase(It);
			return nullptr;
		}
		// Counted EXACTLY ONCE: a read reaped by `BeginFrame` was already counted there, so only a
		// still-in-flight one moves the gauge here.
		if (Request.bSubmitted)
		{
			if (InFlight > 0)
			{
				--InFlight;
			}
			++CompletedCount;
		}
		Reads.erase(It);
		return Read;
	}

	/// @brief The synchronous fallback: one bounded read on the CALLING (frame) thread.
	///
	/// It is deliberately NOT counted into `GetCompletedCount()`: that gauge exists so a regression can
	/// prove the ASYNCHRONOUS path really ran (`AsyncReadsCompleted > 0` with a task system attached).
	[[nodiscard]] FVTTileReadPtr ReadNow(std::string_view Path, std::uint64_t Offset,
		std::uint64_t Bytes)
	{
		FVTTileReadPtr Read = std::make_shared<FVTTileRead>();
		const bool     bOk  = ReadTilePayload(Path, Offset, Bytes, Read->Bytes);
		Read->bOk.store(bOk, std::memory_order_release);
		Read->bDone.store(true, std::memory_order_release);
		if (!bOk)
		{
			return nullptr;
		}
		return Read;
	}

	[[nodiscard]] std::size_t   GetInFlightCount() const noexcept { return InFlight; }
	[[nodiscard]] std::uint64_t GetCompletedCount() const noexcept { return CompletedCount; }
	[[nodiscard]] std::size_t   GetQueuedCount() const noexcept { return Reads.size(); }

	/// @brief Forgets every queued read of one registration slot (it was unregistered).
	void DropVt(std::uint32_t VtIndex)
	{
		std::vector<std::uint64_t> Keep;
		Keep.reserve(Order.size());
		for (const std::uint64_t Key : Order)
		{
			const auto It = Reads.find(Key);
			if (It == Reads.end())
			{
				continue;
			}
			if (static_cast<std::uint32_t>(Key >> 32u) == VtIndex)
			{
				if (It->second.bSubmitted && It->second.Read)
				{
					Orphans.push_back(It->second.Read);
				}
				Reads.erase(It);
				continue;
			}
			Keep.push_back(Key);
		}
		Order.swap(Keep);
	}

private:
	struct FReadRequest
	{
		std::string    Path;
		std::uint64_t  Offset           = 0;
		std::uint64_t  Bytes            = 0;
		std::uint64_t  LastTouchedFrame = 0;
		bool           bSubmitted       = false;
		FVTTileReadPtr Read;
	};

	[[nodiscard]] static bool RequestIsFresh(const FReadRequest& Request,
		std::uint64_t FrameCounter) noexcept
	{
		return (FrameCounter >= Request.LastTouchedFrame)
			&& ((FrameCounter - Request.LastTouchedFrame) <= KVTReadRetentionFrames);
	}

	void ReapOrphans()
	{
		// Only a COMPLETED orphan is reaped: dropping an unfinished one would leave `InFlight`
		// permanently over-counted, and after `KVTMaxAsyncReadsInFlight` such leaks the prefetch would
		// silently stop submitting.
		for (auto It = Orphans.begin(); It != Orphans.end();)
		{
			if (*It && (*It)->bDone.load(std::memory_order_acquire))
			{
				if (InFlight > 0)
				{
					--InFlight;
				}
				++CompletedCount;
				It = Orphans.erase(It);
			}
			else
			{
				++It;
			}
		}
	}

	void TrimToCap()
	{
		// Deterministic: the OLDEST insertion is dropped first (never a hash-order dependency).
		std::vector<std::uint64_t> Keep;
		Keep.reserve(KVTMaxQueuedTileReads);
		const std::size_t Drop = Order.size() - KVTMaxQueuedTileReads;
		for (std::size_t Index = 0; Index < Order.size(); ++Index)
		{
			if (Index < Drop)
			{
				Reads.erase(Order[Index]);
				continue;
			}
			Keep.push_back(Order[Index]);
		}
		Order.swap(Keep);
	}

	std::unordered_map<std::uint64_t, FReadRequest> Reads;
	std::vector<std::uint64_t>                      Order;
	std::vector<FVTTileReadPtr>                     Orphans;
	FTaskSystem*                                    Tasks    = nullptr;
	std::size_t                                     InFlight = 0;
	std::uint64_t                                   CompletedCount = 0;
};

/// @brief Per-frame telemetry deltas, folded into `FVirtualTextureStats` + `FMahoDiag` once per frame.
struct FFrameTelemetry
{
	std::uint64_t FeedbackOverflow = 0;
	std::uint64_t StaleFeedback    = 0;
	std::uint64_t LostPages        = 0;
	std::uint64_t DeferredDrains   = 0;
	std::uint64_t DirtyUpdates     = 0;
	std::uint64_t FullRebuilds     = 0;
	std::uint64_t EvictedPages     = 0;
	// VT-03 deepening: the painter-decoupling observables.
	std::uint64_t PainterRects       = 0;
	std::uint64_t PainterTexels      = 0;
	std::uint64_t FullRebuildTexels  = 0;
	// VT-03 deepening: the GPU writer's per-frame counters.
	std::uint64_t RasterPasses       = 0;
	std::uint64_t RasterDispatches   = 0;
	// VT-03: how many tables the GPU writer REFUSED this frame (the CPU rectangle copy took over).
	std::uint64_t RasterFallbacks    = 0;
	// VT-13: how many page tables the frame graph imported this frame.
	std::uint64_t PageTableImports   = 0;
};

} // namespace

class FVirtualTextureModule;

/// @brief `VirtualTexture.Update` / `.Bake` / `.Publish` live at `ERenderFeatureStage::Setup`.
///
/// The stage is load-bearing, not cosmetic: `Setup` runs before every `Scene3D` feature, so a texture
/// uploaded this frame is already resident (and its page table already rewritten) when the material that
/// samples it is recorded. A consumer never has to know that streaming exists.
class FVirtualTextureFeature final : public IRenderFeature
{
public:
	explicit FVirtualTextureFeature(FVirtualTextureModule& InOwner);

	[[nodiscard]] std::string_view GetName() const noexcept override { return "VirtualTexture.Update"; }
	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		return ERenderFeatureStage::Setup;
	}

	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FVirtualTextureModule& Owner;
};

/// @brief `VirtualTexture.SceneBake`: the RVT bake + the `Publish` barriers, AFTER every `Scene3D` pass.
///
/// Wave 3 / W3-3 (VT-10). Registered ONLY when `FVirtualTextureConfig::bScenePostRvtBake` is set, so the
/// historical single-feature shape -- `Update`, `Bake` and `Publish` all at `Setup`, which is what every
/// pre-W3-3 regression measures -- is untouched by default.
///
/// Why `PostProcess` and not a new stage: the renderer's stage enum is `Setup -> Scene3D -> PostProcess -> UI`
/// (`IRender.h:287-293`), so `PostProcess` is the FIRST stage guaranteed to run after every scene pass. That is
/// exactly UE's `EUpdatePhase::End` / `EndUpdate` position (`VirtualTextureSystem.h:225-232`, `:3114+`), where
/// an RVT producer may read this frame's GPU Scene, and it needs no change to `Render`'s stage contract.
class FVirtualTextureBakeFeature final : public IRenderFeature
{
public:
	explicit FVirtualTextureBakeFeature(FVirtualTextureModule& InOwner);

	[[nodiscard]] std::string_view GetName() const noexcept override { return "VirtualTexture.SceneBake"; }

	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		// Runs after every `Scene3D` pass: this frame's scene data IS ready, which is the whole point.
		return ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FVirtualTextureModule& Owner;
};

/// @brief The anonymous `VirtualTexture` module: `IModule` lifecycle plus the whole service.
class FVirtualTextureModule final
	: public Maho::IModule
	, public Maho::IVirtualTextureService
{
public:
	FVirtualTextureModule();
	~FVirtualTextureModule() override;

	FVirtualTextureModule(const FVirtualTextureModule&)            = delete;
	FVirtualTextureModule& operator=(const FVirtualTextureModule&) = delete;

	// -- IModule ---------------------------------------------------------------------------
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// -- IVirtualTextureService ------------------------------------------------------------
	bool Initialize(const FVirtualTextureConfig& InConfig) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	FVirtualTextureId RegisterVirtualTexture(const FVirtualTextureDesc& Desc) override;
	bool              UnregisterVirtualTexture(FVirtualTextureId Vt) override;

	void RequestPage(FVirtualTextureId Vt, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t MipLevel) override;
	void MarkRegionDirty(FVirtualTextureId Vt, std::uint32_t MinPageX, std::uint32_t MinPageY,
		std::uint32_t MaxPageX, std::uint32_t MaxPageY, std::uint32_t MipLevel) override;

	[[nodiscard]] FRHITextureHandle     GetPhysicalAtlasTexture(std::uint32_t Layer) const noexcept override;
	[[nodiscard]] FRHITextureHandle     GetPageTableTexture(FVirtualTextureId Vt) const noexcept override;
	[[nodiscard]] FRHIBufferHandle      GetFeedbackBuffer(std::size_t Slot) const noexcept override;
	[[nodiscard]] FVirtualTextureStats  GetStats() const noexcept override;
	[[nodiscard]] FVirtualTextureConfig GetConfig() const noexcept override;
	[[nodiscard]] std::uint32_t         GetFeedbackToken(FVirtualTextureId Vt) const noexcept override;
	void                                SetTaskSystem(FTaskSystem* Tasks) noexcept override;
	bool                                SetPageLocked(FVirtualTextureId Vt, std::uint32_t PageX,
		std::uint32_t PageY, std::uint32_t MipLevel, bool bLocked) override;
	bool GetPageTableRegionOffset(FVirtualTextureId Vt, std::uint32_t& OutOffsetX,
		std::uint32_t& OutOffsetY) const noexcept override;

	// ── M7 Phase 1: the UV-rect -> (page, mip) invalidation bridge (appended at the END) ───────
	std::uint32_t MarkUvRectDirty(FVirtualTextureId Vt, float MinU, float MinV, float MaxU,
		float MaxV) override;

	// ── Wave 2C / W2C.4 addition (appended at the END: no vtable slot is moved) ──────────
	/// @brief The PHYSICAL format of one atlas layer (see `GetLayerPhysicalFormat` in the interface).
	[[nodiscard]] EVirtualTexturePhysicalFormatType GetLayerPhysicalFormat(
		std::uint32_t Layer) const noexcept override;

	// -- The frame pump (called by the feature) --------------------------------------------
	/// @brief The frame pump entry point (called by the `Setup` feature).
	void SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv);
	/// @brief The post-scene entry point (called by the `VirtualTexture.SceneBake` feature, VT-10).
	void SetupScenePostPasses(IRDGBuilder& RDG);
	void ReleaseGpuResources(IRHI& InRHI);

private:
	// -- GPU lifetime ----------------------------------------------------------------------
	[[nodiscard]] bool            EnsureGpuResources();
	/// @brief W2C.4: the atlas of ONE layer, in that layer's resolved PHYSICAL format.
	[[nodiscard]] FRHITextureDesc MakeAtlasDesc(std::uint32_t Layer) const noexcept;
	[[nodiscard]] FRHITextureDesc MakePageTableDesc(const FVirtualTextureRecord& Record) const noexcept;

	// -- Registration helpers --------------------------------------------------------------
	[[nodiscard]] bool LoadTileDirectory(FVirtualTextureRecord& Record, const FVirtualTextureDesc& Desc);
	void               BuildMipLayout(FVirtualTextureRecord& Record) const;
	[[nodiscard]] std::uint32_t PageIndexOf(const FVirtualTextureRecord& Record, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY) const noexcept;
	void DecodePageIndex(const FVirtualTextureRecord& Record, std::uint32_t PageIndex,
		std::uint32_t& OutMipLevel, std::uint32_t& OutPageX, std::uint32_t& OutPageY) const noexcept;
	[[nodiscard]] std::uint32_t FindVtIndex(FVirtualTextureId Vt) const noexcept;

	// -- Streaming pump --------------------------------------------------------------------
	void                        DrainFeedback(std::size_t Slot);
	[[nodiscard]] bool          DrainFeedbackRing(std::size_t Slot);
	void                        DrainCpuRequests();
	void                        ResolvePendingPages();
	void                        PrefetchStreamingPages();
	[[nodiscard]] std::uint32_t AcquireSlot(bool bRoot, std::uint32_t MipLevel);
	void                        RecycleSlot(std::uint32_t SlotIndex);
	void                        ReleasePagesOf(std::uint32_t VtIndex);
	void                        RebuildDirtyPageTables();
	void                        RebuildDirtyPageTable(FVirtualTextureRecord& Record);
	void                        RebuildFullPageTable(FVirtualTextureRecord& Record);
	void                        WritePageEntry(const FVirtualTextureRecord& Record, std::uint32_t Mip,
		std::uint32_t PageX, std::uint32_t PageY, std::uint32_t* OutWords) const noexcept;
	void                        MarkPageTableDirty(FVirtualTextureRecord& Record, std::uint32_t PageIndex);
	void                        UpdateResidency();
	void                        RefreshStats();
	void                        PublishTelemetry();

	// -- VT-03 deepening: the painter algorithm + the GPU page-table raster ---------------------
	/// @brief Fans ONE residency change out into the disjoint painter rectangles of its whole subtree.
	void ExpandPainterRects(FVirtualTextureRecord& Record);
	/// @brief Rasterizes the painter rectangles into the CPU shadow (the truth every GPU path mirrors).
	void RasterizePainterRectsIntoShadow(FVirtualTextureRecord& Record);
	/// @brief Builds ONE page table's GPU update list (sorted by mip) into the staging buffer.
	[[nodiscard]] bool BuildRasterPlan(FVirtualTextureRecord& Record, std::size_t Slot,
		FTableRasterPlan& OutPlan);
	/// @brief Records `VirtualTexture.PageTableRaster`: ONE pass, one dispatch per dirty mip per table.
	void RecordPageTableRasterPass(IRDGBuilder& RDG, std::size_t Slot,
		std::vector<FTableRasterPlan>& Plans);
	/// @brief Compiles the `KVTPageTableRasterGlsl` kernel; `false` disables the GPU writer for this session.
	[[nodiscard]] bool InitializePageTableRaster();
	void ReleasePageTableRaster();

	// -- VT-13: the shared page-table address space ----------------------------------------
	/// @brief Reserves this registration's block in the shared space; `false` refuses the registration.
	[[nodiscard]] bool ReserveAddressSpaceBlock(FVirtualTextureRecord& Record);
	void               ReleaseAddressSpaceBlock(FVirtualTextureRecord& Record);
	[[nodiscard]] FRHITextureDesc MakeSharedPageTableDesc() const noexcept;

	// -- VT-13: the RCU snapshot -----------------------------------------------------------
	/// @brief Publishes a NEW immutable snapshot of every live registration (release store).
	void PublishRegistrySnapshot();
	/// @brief The snapshot a cross-thread reader works on (acquire load; never null).
	[[nodiscard]] std::shared_ptr<const FVTRegistrySnapshot> LoadRegistrySnapshot() const noexcept;

	// -- Recording -------------------------------------------------------------------------
	/// @brief Records this frame's passes. `bScenePost` selects the post-scene feature's half (VT-10).
	void RecordPasses(IRDGBuilder& RDG, std::size_t Slot, bool bScenePost);
	/// @brief `VirtualTexture.Publish`: the barriers/claims both halves end with (they leave every pooled
	///        texture in `ShaderRead` and order every foreign consumer after it).
	void RecordPublishPass(IRDGBuilder& RDG,
		const std::array<FRDGTextureHandle, KVTMaxLayers>& AtlasGraphs,
		const std::array<FRDGTextureHandle, KVTMaxVirtualTextures>& TableGraphs,
		const std::array<bool, KVTMaxVirtualTextures>& TableLive, std::uint32_t LayerCount,
		bool bAnyTable);

	// -- State -----------------------------------------------------------------------------
	IRenderService* Render = nullptr;
	IRHI*           RHI    = nullptr;

	FVirtualTextureConfig Config{};

	/// @brief `true` between `Initialize` and `Shutdown` -- the cross-thread gate VT-13 has to make atomic.
	///
	/// A plain `bool` here was a data race in itself: `RequestPage` / `MarkRegionDirty` run on worker threads
	/// and read this flag while the frame thread flips it in `Initialize` / `Shutdown`. The whole point of the
	/// RCU snapshot is that those entry points touch NOTHING the frame thread mutates, so the gate has to be
	/// atomic too -- otherwise TSan would still (correctly) report exactly that pair.
	std::atomic<bool> bInitialized{ false };

	/// @brief The three SEPARATED per-page budgets actually in force (VT-12, resolved once at Initialize).
	FVirtualTextureConfig::FPageBudget PageBudget{};

	std::array<FRHITextureHandle, KVTMaxLayers> AtlasTextures{};

	/// @brief W2C.4: the PHYSICAL format each atlas layer is ALLOCATED with (fixed at `Initialize`).
	///
	/// Resolved once through `FVirtualTextureConfig::ResolveLayerAtlasFormat`, i.e. through the single
	/// `ResolvePhysicalPoolRhiFormat` seam, so the descriptor, the upload path and the statistics can never
	/// disagree. It is `Rgba8` for every layer on a build whose `ERHIFormat` has no block-compressed
	/// enumerator (this one), which is why the historical behaviour is bit-identical.
	std::array<EVirtualTexturePhysicalFormatType, KVTMaxLayers> AtlasPhysicalFormats{};

	/// @brief W2C.4: how many of those layers really are hardware block-compressed images (`0` today).
	///
	/// Published as `FVirtualTextureStats::HardwareCompressedLayers`: the honest counterpart of the
	/// compressed RESIDENCY BUDGET, which is what actually changed in W2C.4.
	std::uint32_t HardwareCompressedLayerCount = 0;

	std::array<FRHIBufferHandle, KMaxRingSlots> StagingBuffers{};
	std::array<FRHIBufferHandle, KMaxRingSlots> FeedbackBuffers{};

	/// @brief The `CpuToGpu` update lists the GPU page-table raster reads (one region per slot, VT-03).
	std::array<FRHIBufferHandle, KMaxRingSlots> RasterUpdateBuffers{};

	std::size_t                                 SlotCount = 0;

	/// @brief Bytes of ONE ring slot's staging buffer (`tiles region + one chain per registration slot`).
	///
	/// Computed at `Initialize` because the per-texture chain reservation depends on the page table's width
	/// (`KTableStageBytesSingleWord` for a legacy `R32_UInt` pool, twice that for a multi-layer one).
	std::size_t StagingBytes = 0;

	/// @brief Bytes reserved per registration slot for one page-table chain.
	std::size_t TableStageBytes = 0;

	std::array<FVirtualTextureRecord, KVTMaxVirtualTextures> Textures{};

	/// @brief The LRU / hysteresis / lock / pinned-root POLICY (Wave 2 / VT-07).
	///
	/// One instance for the whole pool: `Allocate` is O(log N) over a binary heap keyed by
	/// `(LastUsedFrame << 4) | MipLevel`, refuses a victim inside the 15-frame band, never hands out a pinned
	/// root and never hands out a locked page. `PhysicalSlots` above is only the OWNERSHIP map.
	FBinaryHeapPageAllocator Allocator;

	/// @brief The closed-loop residency regulator that turns "the pool is over-subscribed" into a mip bias.
	FResidencyRegulator Regulator;

	/// @brief The ownership map, one entry per physical page (`size == Allocator.GetPageCount()`).
	std::vector<FPhysicalSlot> PhysicalSlots;

	/// @brief The per-slot 5-bit generation counter (`1..31`, skips `0`): VT-04.
	std::array<std::uint32_t, KVTMaxVirtualTextures> SlotGenerations{};

	std::uint32_t NextVtId     = 1;
	std::uint64_t FrameCounter = 0;

	/// @brief Pages the pool decided on THIS frame (frame-thread only, cleared every frame).
	std::vector<FResolvedPage> ResolvedPages;

	/// @brief CPU-issued requests, drained once per frame (guarded: `RequestPage` is thread-safe).
	std::mutex                  RequestLock;
	std::vector<FQueuedRequest> CpuRequests;

	/// @brief Cross-frame pending pages (VT-05) and the asynchronous tile-read cache (VT-02).
	FVTPendingQueue Queue;
	FVTUploadQueue  UploadQueue;

	/// @brief Every GPU handle this plugin retires goes through this epoch-gated queue (W0-1 / VT-05).
	FRHIDeferredDestroyQueue DeferredDestroy;

	/// @brief The RHI epoch each ring slot's feedback words will be written in (the drain gate, VT-16).
	std::array<std::uint64_t, KMaxRingSlots> FeedbackSlotEpoch{};
	std::array<std::uint32_t, KMaxRingSlots> FeedbackDeferrals{};

	FFrameTelemetry FrameTelemetry{};

	bool bAtlasInitialized = false;

	// -- VT-03 deepening: the GPU page-table raster ---------------------------------------------
	/// @brief The compiled `KVTPageTableRasterGlsl` kernel (`Invalid` == the CPU rectangle copy is in charge).
	FRHIComputePipelineHandle RasterPipeline{};

	/// @brief `true` when the GPU writer really owns the page tables this session (decided ONCE in Initialize).
	///
	/// Deciding it once -- instead of per frame -- is what makes the fallback provable: either the kernel
	/// exists and every incremental frame uses it, or it never ran and every frame used the CPU path (counted
	/// in `PageTableRasterFallbacks`). A per-frame flip-flop would make "the page table is correct" depend on
	/// which writer happened to run.
	bool bRasterActive = false;

	/// @brief Bytes of ONE slot's raster update-list buffer (`KVTMaxRasterUpdatesPerFrame` records).
	std::size_t RasterBufferBytes = 0;

	// -- VT-13: the shared page-table address space + the RCU registry snapshot ------------
	/// @brief The quadtree planner that hands each registration a block of ONE shared address space.
	FVirtualTextureSpaceAllocator SpaceAllocator;

	/// @brief The ONE consolidated page table in shared mode (`Invalid` == one page table per registration).
	FRHITextureHandle SharedPageTable{};

	/// @brief Page edge of the shared space (`0` when the mode is off).
	std::uint32_t SharedSpaceEdge = 0;

	/// @brief Mip levels of the consolidated page table (`0` when the mode is off).
	std::uint32_t SharedSpaceMips = 0;

	/// @brief The immutable snapshot every cross-thread entry point reads (VT-13's RCU object).
	///
	/// `std::atomic<std::shared_ptr<const T>>` is the C++20 primitive that makes this a two-line RCU: the
	/// writers `store` a freshly built snapshot (release), the readers `load` a copy (acquire). No lock, no
	/// generation counter to forget to check, and the old snapshot's lifetime is the `shared_ptr`'s problem.
	mutable std::atomic<std::shared_ptr<const FVTRegistrySnapshot>> Registry;

	// -- VT-10: the post-scene RVT bake feature --------------------------------------------
	/// @brief The second `IRenderFeature` (`VirtualTexture.SceneBake`) when `bScenePostRvtBake` is set.
	FVirtualTextureBakeFeature BakeFeature;

	/// @brief `true` once `BakeFeature` was registered with the renderer.
	bool bBakeFeatureRegistered = false;

	/// @brief The bakes the `Setup` half resolved and the post-scene half must still record this frame.
	std::vector<FRvtBake> ScenePostBakes;

	/// @brief The registered page tables whose `Publish` barrier the post-scene half must emit.

	/// @brief `true` when the `Setup` half ran this frame and left work for the post-scene half.
	bool bScenePostPending = false;

	/// @brief The ring slot the frame is recording into (`Setup` stores it; both halves use it).
	std::size_t ScenePostSlot = 0;

	FVirtualTextureStats   Stats{};
	FVirtualTextureFeature Feature;
};

// ========================
// The feature adapters
// ========================
FVirtualTextureFeature::FVirtualTextureFeature(FVirtualTextureModule& InOwner)
	: Owner(InOwner)
{
}

bool FVirtualTextureFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	// The module owns every GPU object and creates them in `Initialize` (the caller decides the pool
	// configuration), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)RHI;
	return true;
}

void FVirtualTextureFeature::ReleaseResources(IRHI& RHI)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in
	// which the atlas / page tables / ring buffers can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(RHI);
}

void FVirtualTextureFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.SetupPassesForFrame(RDG, Adv);
}

// -- The post-scene RVT feature (VT-10) ----------------------------------------------------------

FVirtualTextureBakeFeature::FVirtualTextureBakeFeature(FVirtualTextureModule& InOwner)
	: Owner(InOwner)
{
}

bool FVirtualTextureBakeFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	// The module owns every GPU object (see `FVirtualTextureFeature::InitializeResources`).
	(void)Render;
	(void)RHI;
	return true;
}

void FVirtualTextureBakeFeature::ReleaseResources(IRHI& RHI)
{
	// The module's `ReleaseResources` is idempotent and the `Setup` feature already calls it; a second call
	// from this feature must therefore be harmless (it is: every handle is retired through the deferred queue).
	(void)RHI;
}

void FVirtualTextureBakeFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	(void)Adv;
	Owner.SetupScenePostPasses(RDG);
}

// ========================
// Lifetime
// ========================
FVirtualTextureModule::FVirtualTextureModule()
	: Feature(*this)
	, BakeFeature(*this)
{
	PhysicalSlots.reserve(16u * 16u);
	ResolvedPages.reserve(KMaxPageUploadsPerFrame);
	// The very first reader may run before the first registration: a snapshot of "nothing is registered"
	// is a legitimate, immutable object, so the readers never have to null-check.
	Registry.store(std::make_shared<const FVTRegistrySnapshot>(), std::memory_order_release);
}

FVirtualTextureModule::~FVirtualTextureModule() = default;

bool FVirtualTextureModule::Startup(FModuleContext& Context)
{
	IRenderService* const RenderService = GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IRenderService is absent (Render must be installed first)");
		return false;
	}
	IRHI* const Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IRHI is absent (RHI must be installed first)");
		return false;
	}

	Render = RenderService;
	RHI    = Rhi;

	if (!Context.Services.Register<IVirtualTextureService>(static_cast<IVirtualTextureService*>(this)))
	{
		MAHO_LOG_ERROR("VirtualTexture", "the IVirtualTextureService slot was already taken");
		return false;
	}
	if (!RenderService->RegisterFeature(&Feature))
	{
		MAHO_LOG_ERROR("VirtualTexture", "RegisterFeature('{}') was rejected", Feature.GetName());
		(void)Context.Services.Unregister<IVirtualTextureService>(
			static_cast<IVirtualTextureService*>(this));
		return false;
	}

	MAHO_LOG_INFO("VirtualTexture",
		"installed: SVT (.mvtex streaming) + RVT (runtime bake) behind one page table (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FVirtualTextureModule::Shutdown(FModuleContext& Context)
{
	if (IRenderService* const RenderService = GetRenderService())
	{
		// VT-10: the post-scene feature was registered at `Initialize`, so it must be un-registered here even
		// if the host never called the service's `Shutdown` -- a dangling feature would be dispatched into a
		// module whose DLL is about to unload.
		if (bBakeFeatureRegistered)
		{
			(void)RenderService->UnregisterFeature(&BakeFeature);
			bBakeFeatureRegistered = false;
		}
		(void)RenderService->UnregisterFeature(&Feature);
	}
	(void)Context.Services.Unregister<IVirtualTextureService>(static_cast<IVirtualTextureService*>(this));

	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MAHO_LOG_INFO("VirtualTexture", "shut down");
}

bool FVirtualTextureModule::Initialize(const FVirtualTextureConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("VirtualTexture", "Initialize before the module was installed");
		return false;
	}

	// Clamp: the atlas must stay inside the page-table entry's 12-bit tile coordinate, and the per-frame
	// budget must fit the staging region the pool reserves for tiles.
	Config.PhysicalTilesX = (std::max)(1u, (std::min)(InConfig.PhysicalTilesX, KVTMaxPhysicalTilesPerAxis));
	Config.PhysicalTilesY = (std::max)(1u, (std::min)(InConfig.PhysicalTilesY, KVTMaxPhysicalTilesPerAxis));
	Config.MaxPagesUploadedPerFrame = (std::max)(1u,
		(std::min)(InConfig.MaxPagesUploadedPerFrame, static_cast<std::uint32_t>(KMaxPageUploadsPerFrame)));
	Config.LayerCount = (std::max)(1u, (std::min)(InConfig.LayerCount, KVTMaxLayers));
	// VT-07: the hysteresis band. Above 8 frames it must still fit the allocator's 32-bit key arithmetic
	// (a frame counter is 64-bit and the key shifts it by 4 bits), so the ceiling is generous but explicit.
	Config.PageFreeThreshold = (std::min)(InConfig.PageFreeThreshold, 65535u);
	Config.LayerCompression  = InConfig.LayerCompression;

	// W2C.4: the COMPRESSED PHYSICAL POOL. `LayerPhysicalFormat` is a per-layer DECLARATION (which format
	// that layer's resident pages should cost), so it is validated like every other config field: an unknown
	// value is clamped back to `Rgba8` with a log line instead of silently becoming "compression did not
	// happen". `ResolveLayerAtlasFormat` then answers the second question -- which `ERHIFormat` the ATLAS is
	// really allocated with -- through the single `ResolvePhysicalPoolRhiFormat` seam (W2C.3 owns the BC
	// enumerators; until they exist every layer answers `Rgba8` and the behaviour is bit-identical).
	Config.LayerPhysicalFormat = InConfig.LayerPhysicalFormat;
	Config.bRetainCompressedPhysicalPages = InConfig.bRetainCompressedPhysicalPages;
	HardwareCompressedLayerCount = 0u;
	for (std::uint32_t Layer = 0; Layer < KVTMaxLayers; ++Layer)
	{
		if (!IsPhysicalFormatValid(static_cast<std::uint32_t>(Config.LayerPhysicalFormat[Layer])))
		{
			MAHO_LOG_WARN("VirtualTexture",
				"layer {} requested an unknown physical format {}; falling back to Rgba8", Layer,
				static_cast<std::uint32_t>(Config.LayerPhysicalFormat[Layer]));
			Config.LayerPhysicalFormat[Layer] = EVirtualTexturePhysicalFormatType::Rgba8;
		}
		if (!Config.bRetainCompressedPhysicalPages)
		{
			Config.LayerPhysicalFormat[Layer] = EVirtualTexturePhysicalFormatType::Rgba8;
		}
		AtlasPhysicalFormats[Layer] = Config.ResolveLayerAtlasFormat(Layer, RHI->GetCapabilities());
		if (AtlasPhysicalFormats[Layer] != EVirtualTexturePhysicalFormatType::Rgba8)
		{
			++HardwareCompressedLayerCount;
		}
	}

	// VT-12: the three SEPARATED budgets. Every field is clamped to the staging region's ceiling so a bad
	// value can never make the pool stage more tiles than the buffer holds, and the derivation from the
	// legacy combined field is resolved ONCE here (`FVirtualTextureConfig::ResolvePageBudgets`).
	Config.MaxSvtPagesPerFrame = (std::min)(InConfig.MaxSvtPagesPerFrame,
		static_cast<std::uint32_t>(KMaxPageUploadsPerFrame));
	Config.MaxRvtBakePagesPerFrame = (std::min)(InConfig.MaxRvtBakePagesPerFrame,
		static_cast<std::uint32_t>(KMaxPageUploadsPerFrame));
	Config.MaxRvtRepaintPagesPerFrame = (std::min)(InConfig.MaxRvtRepaintPagesPerFrame,
		static_cast<std::uint32_t>(KMaxPageUploadsPerFrame));
	PageBudget = Config.ResolvePageBudgets();
	PageBudget.SvtPages        = (std::max)(1u, PageBudget.SvtPages);
	PageBudget.RvtBakePages    = (std::max)(1u, PageBudget.RvtBakePages);
	PageBudget.RvtRepaintPages = (std::max)(1u, PageBudget.RvtRepaintPages);

	// VT-10 / VT-03: the two scheduling/raster switches, normalised into the config the callers can read back.
	Config.bScenePostRvtBake      = InConfig.bScenePostRvtBake;
	Config.bEnablePageTableRaster = InConfig.bEnablePageTableRaster;
	Config.bSharedPageTableAddressSpace = InConfig.bSharedPageTableAddressSpace;
	Config.SharedPageTablePagesPerAxis  = InConfig.SharedPageTablePagesPerAxis;
	for (std::uint32_t Layer = 0; Layer < KVTMaxLayers; ++Layer)
	{
		if (static_cast<std::uint32_t>(Config.LayerCompression[Layer])
			> static_cast<std::uint32_t>(EVirtualTextureCompressionType::YCoCgBc3))
		{
			// An unknown encoding is a configuration error, not a hint: fall back to uncompressed and say so
			// (a silent default would make a 4x disk saving quietly disappear).
			MAHO_LOG_WARN("VirtualTexture",
				"layer {} requested an unknown compression type {}; falling back to Rgba8", Layer,
				static_cast<std::uint32_t>(Config.LayerCompression[Layer]));
			Config.LayerCompression[Layer] = EVirtualTextureCompressionType::Rgba8;
		}
	}

	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight());
	SlotCount = (std::min)(FramesInFlight, KMaxRingSlots);

	// The staging layout is a pure function of the page-table width, so it is computed once here rather
	// than re-derived from the config in every upload path.
	TableStageBytes = (Config.LayerCount > 1u) ? KTableStageBytesMultiWord : KTableStageBytesSingleWord;
	StagingBytes    = KTileStageBase + static_cast<std::size_t>(KVTMaxVirtualTextures) * TableStageBytes;
	RasterBufferBytes = static_cast<std::size_t>(KVTMaxRasterUpdatesPerFrame)
		* sizeof(FVTPageTableGpuUpdate);

	// VT-13: the shared page-table address space. Sized from the largest legal virtual page grid unless the
	// caller asked for something else, and only when the mode is actually on.
	SharedSpaceEdge = 0u;
	SharedSpaceMips = 0u;
	if (Config.bSharedPageTableAddressSpace)
	{
		const std::uint32_t RequestedEdge = (Config.SharedPageTablePagesPerAxis != 0u)
			? Config.SharedPageTablePagesPerAxis
			: KMaxVirtualPagesPerAxis;
		SharedSpaceEdge = (std::max)(1u, (std::min)(RequestedEdge, KVTPageMapMaxAxis));
		if (!SpaceAllocator.Initialize(2u, SharedSpaceEdge))
		{
			MAHO_LOG_ERROR("VirtualTexture",
				"the shared page-table address space ({} pages/axis) could not be initialized; falling back to "
				"one page table per registration",
				SharedSpaceEdge);
			Config.bSharedPageTableAddressSpace = false;
			SharedSpaceEdge = 0u;
		}
		else
		{
			SharedSpaceEdge = SpaceAllocator.GetSpaceEdge();
			SharedSpaceMips = MaxMipCountFor(SharedSpaceEdge);
		}
	}

	const std::size_t Capacity = static_cast<std::size_t>(Config.PhysicalTilesX) * Config.PhysicalTilesY;
	PhysicalSlots.assign(Capacity, FPhysicalSlot{});

	// VT-07: the pool's policy owner. `Initialize` puts every page into the eviction heap with key 0
	// ("never used"), so a cold pool grants allocations immediately instead of waiting 15 frames for its
	// own hysteresis band to expire.
	Allocator.Initialize(static_cast<std::uint32_t>(Capacity), Config.PageFreeThreshold);
	Regulator.Reset();
	for (FVirtualTextureRecord& Record : Textures)
	{
		Record = FVirtualTextureRecord{};
	}
	SlotGenerations.fill(0);
	FeedbackSlotEpoch.fill(0);
	FeedbackDeferrals.fill(0);
	Queue.Reset();
	UploadQueue.Reset();
	ScenePostBakes.clear();
	bScenePostPending = false;
	NextVtId          = 1;
	FrameCounter      = 0;
	bAtlasInitialized = false;
	FrameTelemetry    = FFrameTelemetry{};
	Stats             = FVirtualTextureStats{};
	Stats.PhysicalCapacityPages = static_cast<std::uint32_t>(PhysicalSlots.size());
	{
		const std::lock_guard<std::mutex> Guard(RequestLock);
		CpuRequests.clear();
	}
	Registry.store(std::make_shared<const FVTRegistrySnapshot>(), std::memory_order_release);

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	// VT-03 deepening: the GPU page-table writer. A compile failure is NOT fatal -- it disables the GPU writer for
	// this session and leaves the CPU rectangle copy in charge, counted (`PageTableRasterFallbacks`), which is
	// the graceful degradation every optional mechanism in this plugin owes its host.
	if (Config.bEnablePageTableRaster)
	{
		bRasterActive = InitializePageTableRaster();
		if (!bRasterActive)
		{
			MAHO_LOG_WARN("VirtualTexture",
				"the page-table raster kernel is unavailable; the CPU rectangle copy writes every page table "
				"(counted, never a silent degradation)");
		}
	}

	// VT-10: the post-scene RVT feature, registered only on request so the default single-feature path (and
	// every regression that measures it) is untouched.
	if (Config.bScenePostRvtBake && !bBakeFeatureRegistered && Render != nullptr)
	{
		if (Render->RegisterFeature(&BakeFeature))
		{
			bBakeFeatureRegistered = true;
		}
		else
		{
			MAHO_LOG_WARN("VirtualTexture",
				"the renderer refused the '{}' feature; the RVT bake stays in Setup (a provider that needs this "
				"frame's scene data will answer Saturated and the page will wait)",
				BakeFeature.GetName());
		}
	}

	bInitialized = true;
	// W2C.4: publish the pool's OWN observables (the real atlas allocation per layer's physical format,
	// `HardwareCompressedLayers`, the compressed-vs-RGBA8 budget) at bring-up time. They are pool
	// properties, not per-frame telemetry, so a tool / cook / acceptance probe that asks `GetStats()`
	// immediately after `Initialize` must not read zeros until the first frame happens to run. The frame
	// pump calls this again at its end; the `FrameTelemetry` addends are all zero here, so nothing is
	// counted twice.
	RefreshStats();
	MAHO_LOG_INFO("VirtualTexture",
		"initialized: pool={}x{} tiles ({} pages, {}x{} px), layers={} ({}), "
		"budgets svt/rvtBake/rvtRepaint={}/{}/{} pages/frame{}, feedbackRing={} words/slot, asyncIO={}, "
		"hysteresis={} frames, staging={} B + raster {} B x {} slots, scenePost={}, raster={}, "
		"sharedSpacePages={} (mips={})",
		Config.PhysicalTilesX, Config.PhysicalTilesY, Stats.PhysicalCapacityPages,
		Config.PhysicalTilesX * KVTPhysicalTileSize, Config.PhysicalTilesY * KVTPhysicalTileSize,
		Config.LayerCount, (Config.LayerCount > 1u) ? "multi-layer page table" : "legacy R32_UInt",
		PageBudget.SvtPages, PageBudget.RvtBakePages, PageBudget.RvtRepaintPages,
		(PageBudget.bCombinedLegacyLimit ? " (legacy combined limit)" : ""), KVTMaxFeedbackRequests,
		(UploadQueue.GetTaskSystem() != nullptr) ? "task-system" : "setup-phase fallback",
		Config.PageFreeThreshold, static_cast<unsigned long long>(StagingBytes),
		static_cast<unsigned long long>(RasterBufferBytes), SlotCount,
		(bBakeFeatureRegistered ? "post-process" : "setup"),
		(bRasterActive ? "gpu" : "cpu-copy"), SharedSpaceEdge, SharedSpaceMips);

	// W2C.4: the physical pool one line, so "the residency is compressed" (or is not) is never a guess.
	// The BUDGET the pool charges per resident page and the IMAGE FORMAT of the atlas are both reported:
	// they differ exactly while the RHI cannot bind a block-compressed `ERHIFormat` (the W2C.3 seam).
	{
		const FVTPhysicalPoolBudget Budget = Config.ComputePoolBudget(Stats.PhysicalCapacityPages);
		MAHO_LOG_INFO("VirtualTexture",
			"physical pool: layers {}/{}/{}/{} (budget formats), atlas formats {}/{}/{}/{}, "
			"hardware-compressed layers={}, resident-page budget {} B vs {} B RGBA8 ({} permille, saved {} B)",
			ToString(Config.LayerPhysicalFormat[0]), ToString(Config.LayerPhysicalFormat[1]),
			ToString(Config.LayerPhysicalFormat[2]), ToString(Config.LayerPhysicalFormat[3]),
			ToString(AtlasPhysicalFormats[0]), ToString(AtlasPhysicalFormats[1]),
			ToString(AtlasPhysicalFormats[2]), ToString(AtlasPhysicalFormats[3]),
			HardwareCompressedLayerCount,
			static_cast<unsigned long long>(Budget.PhysicalBytes),
			static_cast<unsigned long long>(Budget.RgbaBaselineBytes), Budget.CompressionPermille,
			static_cast<unsigned long long>(Budget.SavedBytes));
	}
	return true;
}

void FVirtualTextureModule::Shutdown()
{
	if (bBakeFeatureRegistered && Render != nullptr)
	{
		(void)Render->UnregisterFeature(&BakeFeature);
		bBakeFeatureRegistered = false;
	}
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FVirtualTextureModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FVirtualTextureModule::SetTaskSystem(FTaskSystem* Tasks) noexcept
{
	UploadQueue.SetTaskSystem(Tasks);
	MAHO_LOG_INFO("VirtualTexture", "asynchronous tile IO {}",
		(Tasks != nullptr) ? "attached to the host FTaskSystem" : "detached (Setup-phase reads)");
}

// ========================
// GPU resources
// ========================
FRHITextureDesc FVirtualTextureModule::MakeAtlasDesc(std::uint32_t Layer) const noexcept
{
	const std::uint32_t AtlasLayer = (std::min)(Layer, KVTMaxLayers - 1u);
	const EVirtualTexturePhysicalFormatType PhysicalFormat = AtlasPhysicalFormats[AtlasLayer];

	FRHITextureDesc Desc{};
	Desc.Width     = Config.PhysicalTilesX * KVTPhysicalTileSize;
	Desc.Height    = Config.PhysicalTilesY * KVTPhysicalTileSize;
	Desc.MipLevels = 1;
	// W2C.4: the ONE place a layer's physical format becomes an `ERHIFormat`. `ResolvePhysicalPoolRhiFormat`
	// answers the layer's block format when this build declares it (W2C.3's `BC1_UNorm` / `BC5_UNorm`) AND
	// the device reports `bTextureCompressionBC`, and `R8G8B8A8_UNorm` otherwise -- which is why a pool left
	// at the default `Rgba8` keeps a byte-identical atlas, while a layer declared `Bc1` on a capable device
	// becomes a `9 248`-bytes-per-page image.
	//
	// A block-compressed atlas is created with a TEXEL extent exactly like the RGBA8 one: `136` is a
	// multiple of the `4 x 4` block edge (`136 / 4 == 34`), so no axis needs padding and the tile grid stays
	// `PhysicalTilesX * PhysicalTilesY` square.
	if (RHI == nullptr)
	{
		// No device (a headless probe, or a descriptor queried during teardown): nothing block compressed can
		// exist, and the historical format is the only answer that can be right.
		Desc.Format = ERHIFormat::R8G8B8A8_UNorm;
	}
	else
	{
		Desc.Format = ResolvePhysicalPoolRhiFormat(PhysicalFormat, RHI->GetCapabilities());
	}
	// `Storage` is what an RVT bake provider needs (`BindStorageTexture`), `TransferDst` what an SVT
	// tile copy needs, `Sampled` what every consumer needs. One texture, three mechanisms.
	// W2-4: `TransferSrc` is the fourth, and it is what makes the pool's CONTENT observable -- a
	// regression reads a layer's atlas back (`IRHI::ReadbackTexture`) to prove the bake really wrote
	// the page a provider produced, per layer, instead of trusting the counters.
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| ERHITextureUsage::TransferSrc;
	// W2C.3 x W2C.4 hand-off: a BLOCK-COMPRESSED image is a sampled + transfer format only. Vulkan
	// guarantees no `STORAGE_IMAGE` support for a BC format, and `IRHI::CreateTexture` refuses
	// `Storage` on one (it is a hard error, not a soft fallback) -- so the storage bit is requested
	// ONLY for the RGBA8 layers that can actually carry it. That is sound here because an RVT bake
	// provider is already refused on a compressed atlas layer (`RegisterRvtTexture`), i.e. nothing
	// ever asks a BC atlas for a storage view.
	if (Desc.Format == ERHIFormat::R8G8B8A8_UNorm)
	{
		Desc.Usage = Desc.Usage | ERHITextureUsage::Storage;
	}
	Desc.DebugName = "VirtualTexture.Atlas";
	return Desc;
}

FRHITextureDesc FVirtualTextureModule::MakePageTableDesc(const FVirtualTextureRecord& Record) const
	noexcept
{
	FRHITextureDesc Desc{};
	Desc.Width     = Record.PageCountX;
	Desc.Height    = Record.PageCountY;
	Desc.MipLevels = Record.MipCount;
	// VT-07 / VT-09: a single-layer pool keeps the FROZEN `R32_UInt` layout every existing consumer and
	// regression samples; a multi-layer pool widens to `R32G32_UInt` (the widest uint format the RHI
	// declares) so two 15-bit UE-style entries fit per 32-bit component -- four layers in one texture.
	Desc.Format    = (Config.LayerCount > 1u) ? ERHIFormat::R32G32_UInt : ERHIFormat::R32_UInt;
	// VT-03 deepening: `Storage` is what the `VirtualTexture.PageTableRaster` compute kernel writes through
	// (`BindStorageTextureMip`). It is added ONLY when the GPU writer is enabled, so a pool that opted out
	// creates byte-identical textures to the pre-W3-3 build.
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	if (Config.bEnablePageTableRaster)
	{
		Desc.Usage = Desc.Usage | ERHITextureUsage::Storage;
	}
	Desc.DebugName = (Config.LayerCount > 1u) ? "VirtualTexture.PageTable.Layered"
											  : "VirtualTexture.PageTable";
	return Desc;
}

FRHITextureDesc FVirtualTextureModule::MakeSharedPageTableDesc() const noexcept
{
	// VT-13: the ONE consolidated page table every registration shares. Its extent is the whole address space
	// and its mip count is the chain of that space, so a registration's region stays aligned at every level
	// (`SpaceAllocator`'s alignment rule) and `(OriginX >> mip, OriginY >> mip)` is always its origin.
	FRHITextureDesc Desc{};
	Desc.Width     = SharedSpaceEdge;
	Desc.Height    = SharedSpaceEdge;
	Desc.MipLevels = (SharedSpaceMips == 0u) ? 1u : SharedSpaceMips;
	Desc.Format    = (Config.LayerCount > 1u) ? ERHIFormat::R32G32_UInt : ERHIFormat::R32_UInt;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	if (Config.bEnablePageTableRaster)
	{
		Desc.Usage = Desc.Usage | ERHITextureUsage::Storage;
	}
	Desc.DebugName = "VirtualTexture.PageTable.Shared";
	return Desc;
}

bool FVirtualTextureModule::EnsureGpuResources()
{
	if (RHI == nullptr || SlotCount == 0)
	{
		return false;
	}

	for (std::uint32_t Layer = 0; Layer < Config.LayerCount && Layer < KVTMaxLayers; ++Layer)
	{
		if (AtlasTextures[Layer].IsValid())
		{
			continue;
		}
		AtlasTextures[Layer] = RHI->CreateTexture(MakeAtlasDesc(Layer));
		if (!AtlasTextures[Layer].IsValid())
		{
			MAHO_LOG_ERROR("VirtualTexture", "physical atlas creation failed (layer={})", Layer);
			return false;
		}
	}

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		if (!StagingBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = StagingBytes;
			Desc.Usage     = ERHIBufferUsage::TransferSrc;
			// PERSISTENTLY MAPPED: writing a tile into staging is a `memcpy` + flush, never a staged
			// upload, so a streaming frame never increments `GetBlockingUploadCount()`.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VirtualTexture.TileStaging";
			StagingBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!StagingBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("VirtualTexture", "tile staging buffer creation failed (slot={})", Slot);
				return false;
			}
		}
		if (!FeedbackBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = KFeedbackBytes;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			// The feedback ring is the ONE buffer the CPU and the GPU both write. `CpuToGpu` is the correct
			// memory usage for exactly that reason: it is persistently mapped AND it takes the
			// `UploadBuffer` fast path (memcpy + flush), while `GpuToCpu` would force `UploadBuffer`
			// through a staging copy + fence wait --a BLOCKING upload in every single frame, which is
			// precisely what the streaming contract forbids. `ReadbackBuffer` is a mapped invalidate +
			// memcpy for BOTH usages, so the drain side is equally stall-free.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VirtualTexture.Feedback";
			FeedbackBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!FeedbackBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("VirtualTexture", "feedback ring creation failed (slot={})", Slot);
				return false;
			}
		}
		// VT-03 deepening: the page-table update list the raster kernel reads (`set 0 binding 12`).
		if (Config.bEnablePageTableRaster && !RasterUpdateBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = RasterBufferBytes;
			Desc.Usage     = ERHIBufferUsage::Storage;
			// Persistently mapped for the same reason as the staging buffer: filling the update list is a
			// `memcpy` + flush, so the GPU writer adds no blocking upload to the frame.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VirtualTexture.PageTableUpdates";
			RasterUpdateBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!RasterUpdateBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("VirtualTexture", "page-table update list creation failed (slot={})", Slot);
				return false;
			}
		}
	}

	// VT-13: the ONE consolidated page table, created up front because the shared space's extent is fixed at
	// `Initialize` and every registration writes into it.
	if (SharedSpaceEdge != 0u && !SharedPageTable.IsValid())
	{
		SharedPageTable = RHI->CreateTexture(MakeSharedPageTableDesc());
		if (!SharedPageTable.IsValid())
		{
			MAHO_LOG_ERROR("VirtualTexture",
				"the shared {}x{} page table could not be created; falling back to one page table per "
				"registration",
				SharedSpaceEdge, SharedSpaceEdge);
			SharedSpaceEdge = 0u;
			SharedSpaceMips = 0u;
			Config.bSharedPageTableAddressSpace = false;
		}
	}

	// The rings start zeroed, so the very first drain reads a legitimate "0 requests".
	const std::vector<std::byte> Zero(KFeedbackBytes, std::byte{ 0 });
	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		(void)RHI->UploadBuffer(FeedbackBuffers[Slot],
			std::span<const std::byte>(Zero.data(), Zero.size()));
	}
	return true;
}

void FVirtualTextureModule::ReleaseGpuResources(IRHI& InRHI)
{
	// Every handle is retired through the epoch-gated queue instead of being destroyed on the spot: the
	// atlas / page table a frame in flight is still sampling must not be freed before that submission has
	// provably completed (Wave 0 / VT-05, `FRHIDeferredDestroyQueue`).
	const std::uint64_t Epoch = InRHI.GetCurrentFrameEpoch();

	for (FVirtualTextureRecord& Record : Textures)
	{
		// In shared-address-space mode every registration names the SAME handle: retiring it once, below, is
		// what keeps a single image from being enqueued eight times.
		if (Record.PageTable.IsValid() && Record.PageTable != SharedPageTable)
		{
			DeferredDestroy.EnqueueTexture(Record.PageTable, Epoch, InRHI);
		}
		Record = FVirtualTextureRecord{};
	}
	if (SharedPageTable.IsValid())
	{
		DeferredDestroy.EnqueueTexture(SharedPageTable, Epoch, InRHI);
		SharedPageTable = {};
	}
	ReleasePageTableRaster();
	SpaceAllocator.Reset();
	SharedSpaceEdge = 0u;
	SharedSpaceMips = 0u;
	Registry.store(std::make_shared<const FVTRegistrySnapshot>(), std::memory_order_release);
	ScenePostBakes.clear();
	bScenePostPending = false;
	for (FRHITextureHandle& Atlas : AtlasTextures)
	{
		if (Atlas.IsValid())
		{
			DeferredDestroy.EnqueueTexture(Atlas, Epoch, InRHI);
		}
		Atlas = {};
	}
	// W2C.4: the resolved atlas formats belong to the atlases that were just retired. They are re-resolved
	// by the next `Initialize`, so clearing them here keeps `GetLayerPhysicalFormat` from reporting a format
	// no image backs.
	for (EVirtualTexturePhysicalFormatType& Format : AtlasPhysicalFormats)
	{
		Format = EVirtualTexturePhysicalFormatType::Rgba8;
	}
	HardwareCompressedLayerCount = 0u;
	for (FRHIBufferHandle& Buffer : StagingBuffers)
	{
		if (Buffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(Buffer, Epoch, InRHI);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : FeedbackBuffers)
	{
		if (Buffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(Buffer, Epoch, InRHI);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : RasterUpdateBuffers)
	{
		if (Buffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(Buffer, Epoch, InRHI);
		}
		Buffer = {};
	}

	(void)DeferredDestroy.Flush(InRHI);
	if (!DeferredDestroy.IsEmpty())
	{
		// The remaining handles are still gated. This is the SHUTDOWN path (the renderer calls
		// `ReleaseResources` before the device goes away), so a single device-wide wait is the correct
		// trade: releasing them now is what makes "0 leaked GPU handles" provable, and the wait is nowhere
		// near a steady-state frame.
		InRHI.WaitIdle();
		(void)DeferredDestroy.FlushAllAfterWaitIdle(InRHI);
	}

	PhysicalSlots.clear();
	Allocator = FBinaryHeapPageAllocator{};
	Regulator.Reset();
	ResolvedPages.clear();
	Queue.Reset();
	UploadQueue.Reset();
	SlotGenerations.fill(0);
	FeedbackSlotEpoch.fill(0);
	FeedbackDeferrals.fill(0);
	{
		const std::lock_guard<std::mutex> Guard(RequestLock);
		CpuRequests.clear();
	}
	Stats             = FVirtualTextureStats{};
	FrameTelemetry    = FFrameTelemetry{};
	bAtlasInitialized = false;
}

// ========================
// The GPU page-table raster (VT-03 deepening) + the RCU registry snapshot (VT-13)
// ========================
bool FVirtualTextureModule::InitializePageTableRaster()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}

	// The variant is chosen ONCE from the pool's page-table width -- `KVT_TABLE_WORDS 1` compiles the legacy
	// `R32_UInt` `imageStore` and `2` the `R32G32_UInt` one. This is the exact analogue of UE instantiating
	// `TPageTableUpdatePS<PF_R32_UINT>` vs `<PF_R32G32_UINT>` from the same `.usf`.
	//
	// The kernel's two parameter blocks are GENERATED: `KVTPageTableRasterGlsl` keeps one
	// `//@MAHO_UBO_BLOCK@` marker where its hand-written `layout(set = 0, binding = 12, std430) readonly
	// buffer VTUpdateList { uvec4 uUpdates[]; };` used to sit, and one where `layout(push_constant)
	// uniform VTPageTableRasterPush { ... } uRasterPush;` used to sit. `SpliceVTPageTableRasterBlocks`
	// (IVirtualTexture.h) puts the generated declarations back at those two positions, in that order.
	// The variant `#define` above is independent of the splice: both markers sit below it and neither
	// generated declaration reads a macro (the SSBO binding is a literal in the `.block`, and a push
	// constant has no binding at all).
	const std::uint32_t TableWords = (Config.LayerCount > 1u) ? KVTMultiLayerPageTableWords : 1u;
	const std::string   Source     = std::string("#version 450\n#define KVT_TABLE_WORDS ")
		+ std::to_string(TableWords) + "\n" + SpliceVTPageTableRasterBlocks(KVTPageTableRasterGlsl);

	std::vector<std::uint32_t> Spirv;
	// The one stage this pass owns is acquired from the anonymous `IShaderProgramLibrary`: the variant
	// `#define` above is part of the GLSL text, so the content key (and therefore the `/Saved/ShaderDDC`
	// entry) is derived from the SAME spliced bytes the previous call compiled, one cache hit away.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	const bool bStageAcquired = ShaderLib != nullptr
		&& ShaderLib->AcquireGlslStage(Source, EShaderStageType::Compute,
			"VirtualTexture.PageTableRaster", Spirv);
	if (!bStageAcquired || Spirv.empty())
	{
		MAHO_LOG_WARN("VirtualTexture",
			"`KVTPageTableRasterGlsl` failed to compile (tableWords={}); the CPU rectangle copy keeps "
			"writing the page tables",
			TableWords);
		return false;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv = Spirv;
	// `FirstUpdate / NumUpdates / OriginX / OriginY`: the words the kernel's GENERATED push block reads.
	// The size is the block's own `KVTRasterPushBlockBytes` (the `VkPushConstantRange::size` the generator
	// computed from the `.block`), never a hand-counted `4 * sizeof(std::uint32_t)` that a fifth word
	// would silently leave one word short.
	Desc.PushConstantBytes         = KVTRasterPushBlockBytes;
	// Set 0 `binding 12` = the update list, whose slot is DERIVED from the generated binding
	// (`KVTUpdateListBinding - KStorageBufferBindingBase == 0`). One storage buffer, so its slot + 1 is
	// the only correct count -- moving the declaration in the `.block` would move this too.
	Desc.StorageBufferBindingCount = KVTPageTableRasterUpdateListSlot + 1u;
	Desc.StorageImageBindingCount  = 1u; // set 0 binding 20 = the page table mip being written
	Desc.DebugName                 = "VirtualTexture.PageTableRaster";
	RasterPipeline                 = Render->GetOrCreateComputePipeline(Desc);
	if (!RasterPipeline.IsValid())
	{
		MAHO_LOG_WARN("VirtualTexture",
			"the page-table raster pipeline could not be created; the CPU rectangle copy keeps writing the "
			"page tables");
		return false;
	}
	return true;
}

void FVirtualTextureModule::ReleasePageTableRaster()
{
	// The pipeline is owned by the renderer's compute-PSO cache (`GetOrCreateComputePipeline`), which is what
	// makes it shareable across plugins and survivable across a `Shutdown`/`Initialize` cycle: dropping our
	// handle is the whole release.
	RasterPipeline = FRHIComputePipelineHandle{};
	bRasterActive  = false;
}

void FVirtualTextureModule::PublishRegistrySnapshot()
{
	auto Snapshot = std::make_shared<FVTRegistrySnapshot>();
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		const FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive)
		{
			continue;
		}
		FVTRegistryEntry& Entry = Snapshot->Entries[Index];
		Entry.VtId       = Record.VtId;
		Entry.bLive      = true;
		Entry.SourceType = Record.SourceType;
		Entry.PageCountX = Record.PageCountX;
		Entry.PageCountY = Record.PageCountY;
		Entry.MipCount   = Record.MipCount;
		Entry.TotalPages = Record.TotalPages;
		Entry.Generation = SlotGenerations[Index];
		for (std::uint32_t Mip = 0; Mip < Record.MipCount && Mip < KVTPageMapMaxLevels; ++Mip)
		{
			Entry.MipWidth[Mip]  = Record.MipWidth[Mip];
			Entry.MipHeight[Mip] = Record.MipHeight[Mip];
			Entry.MipOffset[Mip] = Record.MipOffset[Mip];
		}
	}
	// RELEASE: everything above happens-before any reader that acquires this pointer.
	Registry.store(std::move(Snapshot), std::memory_order_release);
}

std::shared_ptr<const FVTRegistrySnapshot> FVirtualTextureModule::LoadRegistrySnapshot() const noexcept
{
	std::shared_ptr<const FVTRegistrySnapshot> Snapshot = Registry.load(std::memory_order_acquire);
	if (!Snapshot)
	{
		// Only reachable in the window between the member's construction and the constructor's first store;
		// a static empty snapshot keeps every reader on a valid object without a null branch at each site.
		static const std::shared_ptr<const FVTRegistrySnapshot> KEmptySnapshot =
			std::make_shared<const FVTRegistrySnapshot>();
		return KEmptySnapshot;
	}
	return Snapshot;
}

// ========================
// Registration
// ========================
void FVirtualTextureModule::BuildMipLayout(FVirtualTextureRecord& Record) const
{
	Record.MipOffset.assign(Record.MipCount, 0u);
	Record.MipWidth.assign(Record.MipCount, 0u);
	Record.MipHeight.assign(Record.MipCount, 0u);

	std::uint32_t Total = 0;
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		VirtualTextureCodec::GetMipPageCounts(Record.PageCountX, Record.PageCountY, Mip, Width, Height);
		Record.MipOffset[Mip] = Total;
		Record.MipWidth[Mip]  = Width;
		Record.MipHeight[Mip] = Height;
		Total += Width * Height;
	}
	Record.TotalPages = Total;
}

std::uint32_t FVirtualTextureModule::PageIndexOf(const FVirtualTextureRecord& Record,
	std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY) const noexcept
{
	if (MipLevel >= Record.MipCount || PageX >= Record.MipWidth[MipLevel]
		|| PageY >= Record.MipHeight[MipLevel])
	{
		return KInvalidIndex;
	}
	return Record.MipOffset[MipLevel] + PageY * Record.MipWidth[MipLevel] + PageX;
}

void FVirtualTextureModule::DecodePageIndex(const FVirtualTextureRecord& Record,
	std::uint32_t PageIndex, std::uint32_t& OutMipLevel, std::uint32_t& OutPageX,
	std::uint32_t& OutPageY) const noexcept
{
	OutMipLevel = 0;
	OutPageX    = 0;
	OutPageY    = 0;
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const std::uint32_t Count = Record.MipWidth[Mip] * Record.MipHeight[Mip];
		if (PageIndex >= Record.MipOffset[Mip] && PageIndex < Record.MipOffset[Mip] + Count)
		{
			const std::uint32_t Local = PageIndex - Record.MipOffset[Mip];
			OutMipLevel = Mip;
			OutPageX    = Local % Record.MipWidth[Mip];
			OutPageY    = Local / Record.MipWidth[Mip];
			return;
		}
	}
}

std::uint32_t FVirtualTextureModule::FindVtIndex(FVirtualTextureId Vt) const noexcept
{
	if (!Vt.IsValid())
	{
		return KInvalidIndex;
	}
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		if (Textures[Index].bLive && Textures[Index].VtId == Vt.Id)
		{
			return Index;
		}
	}
	return KInvalidIndex;
}

bool FVirtualTextureModule::LoadTileDirectory(FVirtualTextureRecord& Record,
	const FVirtualTextureDesc& Desc)
{
	IVirtualFileSystem* const Vfs = GetVFS();
	if (Vfs == nullptr)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an SVT needs the VFS service, and none is installed",
			Desc.DebugName);
		return false;
	}
	if (Desc.VirtualFilePath.empty())
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an SVT needs a VirtualFilePath", Desc.DebugName);
		return false;
	}

	// Read 1: the fixed 64-byte prefix. It is enough for a v1 archive, and enough to learn that a v2 one
	// needs its 128-byte header (the version word lives at offset 4 in BOTH, which is the whole trick that
	// keeps a single two-read open working across versions).
	std::vector<std::byte> HeaderBytes;
	if (!Vfs->ReadFileRange(Desc.VirtualFilePath, 0u, VirtualTextureCodec::KHeaderBytes, HeaderBytes)
		|| HeaderBytes.size() < VirtualTextureCodec::KHeaderBytes)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': '{}' is not a readable archive", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}
	const std::uint32_t Version = VirtualTextureCodec::ReadU32(HeaderBytes.data(), 4u);
	if (Version != VirtualTextureCodec::KVersionLegacy && Version != VirtualTextureCodec::KVersion)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': '{}' is `.mvtex` version {}, which this build does not "
			"implement (1 = legacy RGBA8, 2 = multi-layer block-compressed)", Desc.DebugName,
			Desc.VirtualFilePath, Version);
		return false;
	}
	if (Version == VirtualTextureCodec::KVersion)
	{
		// A v2 header must be read WHOLE: its layer table lives in bytes 64..127, and judging it from a
		// 64-byte window would be exactly the silent reinterpretation the codec refuses.
		std::vector<std::byte> LayeredHeader;
		if (!Vfs->ReadFileRange(Desc.VirtualFilePath, 0u, VirtualTextureCodec::KHeaderBytesV2, LayeredHeader)
			|| LayeredHeader.size() < VirtualTextureCodec::KHeaderBytesV2)
		{
			MAHO_LOG_WARN("VirtualTexture", "'{}': the v2 header of '{}' is truncated", Desc.DebugName,
				Desc.VirtualFilePath);
			return false;
		}
		HeaderBytes = std::move(LayeredHeader);
	}

	// The archive's REAL size is what the directory's byte ranges must fit inside, so a truncated file is
	// refused instead of trusted. Every built-in VFS backend reports it; when nothing does, `0` means
	// "unknown" and the codec falls back to structural validation of the bytes it was handed.
	std::uint64_t ArchiveBytes = 0;
	FVFSFileInfo  Info{};
	if (Vfs->GetFileInfo(Desc.VirtualFilePath, Info))
	{
		ArchiveBytes = Info.SizeBytes;
	}

	VirtualTextureCodec::FVirtualTextureFileHeader Probe;
	if (!VirtualTextureCodec::DecodeVirtualTextureHeader(HeaderBytes, Probe, ArchiveBytes))
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': '{}' has an invalid `.mvtex` header", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}

	// Read 2: the whole directory (header + records), never the payload.
	const std::uint32_t HeaderSize = VirtualTextureCodec::GetHeaderBytes(Probe.Version);
	const std::uint32_t RecordSize = VirtualTextureCodec::GetTileRecordBytes(Probe.Version);
	const std::size_t   DirectoryBytes = static_cast<std::size_t>(HeaderSize)
		+ static_cast<std::size_t>(Probe.TileCount) * RecordSize;
	std::vector<std::byte> Directory;
	if (!Vfs->ReadFileRange(Desc.VirtualFilePath, 0u, DirectoryBytes, Directory)
		|| Directory.size() < DirectoryBytes)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': the tile directory of '{}' is truncated", Desc.DebugName,
			Desc.VirtualFilePath);
		return false;
	}

	VirtualTextureCodec::FVirtualTextureFileHeader Header;
	if (!VirtualTextureCodec::DecodeVirtualTextureHeader(Directory, Header, ArchiveBytes))
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': the tile directory of '{}' failed validation",
			Desc.DebugName, Desc.VirtualFilePath);
		return false;
	}

	// The archive must describe EXACTLY the mip chain the descriptor implies, or a page the pool asks for
	// would simply not exist and the texture would silently keep its coarse fallback forever.
	if (Header.VirtualWidth != Record.VirtualWidth || Header.VirtualHeight != Record.VirtualHeight
		|| Header.MipCount != Record.MipCount)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': the archive is {}x{} with {} mips, the descriptor says {}x{} with {}", Desc.DebugName,
			Header.VirtualWidth, Header.VirtualHeight, Header.MipCount, Record.VirtualWidth,
			Record.VirtualHeight, Record.MipCount);
		return false;
	}

	// VT-09: the pool materialises at most `Config.LayerCount` atlases, so extra archive layers cannot be
	// sampled and fewer archive layers cannot be invented (the pool must NOT replicate layer 0 into them --
	// that was the bug). A mismatch is a warning, never a silent lie about what is resident.
	Record.ArchiveLayerCount = (std::min)(Header.LayerCount, Config.LayerCount);
	if (Header.LayerCount != Config.LayerCount)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': the archive carries {} layer(s) while the pool has {}; using {} layer(s) "
			"(no layer is ever filled with another layer's bytes)",
			Desc.DebugName, Header.LayerCount, Config.LayerCount, Record.ArchiveLayerCount);
	}
	for (std::uint32_t Layer = 0; Layer < KVTMaxLayers; ++Layer)
	{
		Record.LayerCompression[Layer] = (Layer < Record.ArchiveLayerCount)
			? Header.LayerCompression[Layer]
			: EVirtualTextureCompressionType::Rgba8;
		if (Layer < Record.ArchiveLayerCount
			&& Config.LayerCompression[Layer] != Record.LayerCompression[Layer])
		{
			// The ARCHIVE is authoritative about how its own bytes are stored; the config only declares what
			// the caller EXPECTED to cook. A mismatch is a cook/run disagreement worth one warning line, and
			// silently trusting either side would either mis-decode the payload or hide the disagreement.
			MAHO_LOG_WARN("VirtualTexture",
				"'{}': layer {} was cooked {} but the pool was configured for {}; the archive wins",
				Desc.DebugName, Layer, ToString(Record.LayerCompression[Layer]),
				ToString(Config.LayerCompression[Layer]));
		}
		// W2C.4: the PHYSICAL format of this layer's resident pages. Resolved ONCE, here, so the loader, the
		// upload path (which picks the staged byte count) and `RefreshStats` (which prices a resident page)
		// all read the same number. An adopted `Bc1` layer costs 9 248 B per page from this point on; a
		// layer whose pool opted out (`bRetainCompressedPhysicalPages == false`) or whose archive is
		// uncompressed stays `Rgba8` at 73 984 B.
		Record.LayerPhysicalFormat[Layer] = Config.ResolveLayerPhysicalFormat(Layer,
			Record.LayerCompression[Layer]);
		if (Layer < Record.ArchiveLayerCount
			&& Config.LayerPhysicalFormat[Layer] != EVirtualTexturePhysicalFormatType::Rgba8
			&& Record.LayerPhysicalFormat[Layer] != Config.LayerPhysicalFormat[Layer])
		{
			// A pool that DECLARED a format and cooked something else cannot be honoured by copying bytes:
			// converting is a re-cook. Say so once instead of leaving a hole in the accounting.
			MAHO_LOG_WARN("VirtualTexture",
				"'{}': layer {} was declared {} but cooked {}; the layer resides as {} (a conversion is a "
				"re-cook, never a streaming decision)",
				Desc.DebugName, Layer, ToString(Config.LayerPhysicalFormat[Layer]),
				ToString(Record.LayerCompression[Layer]), ToString(Record.LayerPhysicalFormat[Layer]));
		}
	}

	Record.Tiles = std::move(Header.Tiles);
	// Layer major: `[layer * TotalPages + pageIndex]`, so `[pageIndex]` keeps meaning "layer 0" for every
	// single-layer consumer and every pre-existing code path.
	Record.TileIndexByPage.assign(
		static_cast<std::size_t>(Record.TotalPages) * Record.ArchiveLayerCount, KInvalidIndex);
	for (std::uint32_t TileIndex = 0; TileIndex < Record.Tiles.size(); ++TileIndex)
	{
		const VirtualTextureCodec::FVirtualTextureTile& Tile = Record.Tiles[TileIndex];
		if (Tile.LayerIndex >= Record.ArchiveLayerCount)
		{
			continue;
		}
		const std::uint32_t PageIndex = PageIndexOf(Record, Tile.Mip, Tile.PageX, Tile.PageY);
		if (PageIndex != KInvalidIndex)
		{
			Record.TileIndexByPage[static_cast<std::size_t>(Tile.LayerIndex) * Record.TotalPages
				+ PageIndex] = TileIndex;
		}
	}

	// The disk-budget observables (V11): the stored size against the uncompressed equivalent of the SAME
	// records, so the ratio is exactly what `.mvtex v2` bought, not an estimate. A VFS that cannot report a
	// file size falls back to the archive's OWN arithmetic (header + directory + payload), which is exact
	// for a structurally valid archive.
	Record.ArchiveBytesOnDisk = (ArchiveBytes != 0u)
		? ArchiveBytes
		: (static_cast<std::uint64_t>(HeaderSize)
			+ static_cast<std::uint64_t>(Header.TileCount) * RecordSize + Header.PayloadBytes);
	Record.ArchiveBytesUncompressed = static_cast<std::uint64_t>(Header.TileCount)
		* VirtualTextureCodec::KRgbaTileBytes;

	MAHO_LOG_INFO("VirtualTexture",
		"'{}': `.mvtex` v{}: {} layer(s), {} records, stored {} B vs {} B uncompressed ({} permille, "
		"layers={}/{}/{}/{})",
		Desc.DebugName, Header.Version, Header.LayerCount, Header.TileCount,
		static_cast<unsigned long long>(Record.ArchiveBytesOnDisk),
		static_cast<unsigned long long>(Record.ArchiveBytesUncompressed),
		(Record.ArchiveBytesOnDisk != 0u && Record.ArchiveBytesUncompressed != 0u)
			? static_cast<std::uint32_t>(Record.ArchiveBytesOnDisk * 1000ull
				/ Record.ArchiveBytesUncompressed)
			: 1000u,
		ToString(Header.LayerCompression[0]),
		ToString(Header.LayerCompression[(Header.LayerCount > 1u) ? 1u : 0u]),
		ToString(Header.LayerCompression[(Header.LayerCount > 2u) ? 2u : 0u]),
		ToString(Header.LayerCompression[(Header.LayerCount > 3u) ? 3u : 0u]));
	return true;
}

FVirtualTextureId FVirtualTextureModule::RegisterVirtualTexture(const FVirtualTextureDesc& Desc)
{
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("VirtualTexture", "RegisterVirtualTexture before Initialize");
		return FVirtualTextureId{};
	}
	if (Desc.VirtualWidth == 0u || Desc.VirtualHeight == 0u
		|| (Desc.VirtualWidth % KVTPageSize) != 0u || (Desc.VirtualHeight % KVTPageSize) != 0u
		|| Desc.VirtualWidth > VirtualTextureCodec::KMaxVirtualEdge
		|| Desc.VirtualHeight > VirtualTextureCodec::KMaxVirtualEdge)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': a virtual texture must be a non-zero multiple of {} texels up to {}", Desc.DebugName,
			KVTPageSize, VirtualTextureCodec::KMaxVirtualEdge);
		return FVirtualTextureId{};
	}
	if (Desc.SourceType == EVirtualTextureSourceType::RuntimeBake && Desc.BakeProvider == nullptr)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': an RVT needs a bake provider", Desc.DebugName);
		return FVirtualTextureId{};
	}

	std::uint32_t Index = KInvalidIndex;
	for (std::uint32_t Candidate = 0; Candidate < KVTMaxVirtualTextures; ++Candidate)
	{
		if (!Textures[Candidate].bLive)
		{
			Index = Candidate;
			break;
		}
	}
	if (Index == KInvalidIndex)
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': all {} virtual-texture slots are in use", Desc.DebugName,
			KVTMaxVirtualTextures);
		return FVirtualTextureId{};
	}

	FVirtualTextureRecord Record{};
	Record.VirtualWidth  = Desc.VirtualWidth;
	Record.VirtualHeight = Desc.VirtualHeight;
	Record.PageCountX    = Desc.VirtualWidth / KVTPageSize;
	Record.PageCountY    = Desc.VirtualHeight / KVTPageSize;
	Record.MipCount      = VirtualTextureCodec::ComputeMipCount(Record.PageCountX, Record.PageCountY);
	Record.SourceType    = Desc.SourceType;
	Record.BakeProvider  = (Desc.SourceType == EVirtualTextureSourceType::RuntimeBake)
		? Desc.BakeProvider
		: nullptr;
	Record.VirtualFilePath = Desc.VirtualFilePath;
	Record.DebugName       = Desc.DebugName;
	BuildMipLayout(Record);

	// The request layout is finite: refuse a texture whose page grid or mip chain a feedback word could
	// not address, instead of truncating it into a request for the WRONG page (VT-04).
	if (Record.PageCountX > KVTFeedbackMaxPagesPerAxis || Record.PageCountY > KVTFeedbackMaxPagesPerAxis
		|| Record.MipCount > KVTFeedbackMaxMipLevels || Record.MipCount == 0u)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': {}x{} pages / {} mips exceeds the {}x{} page / {} mip feedback address space",
			Desc.DebugName, Record.PageCountX, Record.PageCountY, Record.MipCount,
			KVTFeedbackMaxPagesPerAxis, KVTFeedbackMaxPagesPerAxis, KVTFeedbackMaxMipLevels);
		return FVirtualTextureId{};
	}

	Record.Pages.assign(Record.TotalPages, FVirtualPage{});
	// VT-07: a multi-layer pool publishes a `R32G32_UInt` page table (two 15-bit UE entries per word), a
	// single-layer pool the frozen `R32_UInt` one. The shadow is sized up front so the incremental rebuild
	// never has to reallocate.
	Record.TableWords   = (Config.LayerCount > 1u) ? KVTMultiLayerPageTableWords : 1u;
	Record.TableShadow.assign(static_cast<std::size_t>(Record.TotalPages) * Record.TableWords, 0u);
	// VT-03 deepening: the painter expander for this registration's grid. It rebuilds its sorted key array from the
	// RESIDENT pages once per frame, so its cost is bounded by the pool's tile count, never by `TotalPages`.
	Record.PageMap.Reset(Record.PageCountX, Record.PageCountY, Record.MipCount);
	Record.PendingUpdates.clear();
	Record.PainterRects.clear();
	// Every page of the coarsest mip is a ROOT page: permanently resident, never evicted. That is the
	// invariant that makes "a virtual texture is never a hole" true by construction.
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const bool bRoot = (Mip + 1u == Record.MipCount);
		for (std::uint32_t Y = 0; Y < Record.MipHeight[Mip]; ++Y)
		{
			for (std::uint32_t X = 0; X < Record.MipWidth[Mip]; ++X)
			{
				Record.Pages[Record.MipOffset[Mip] + Y * Record.MipWidth[Mip] + X].bRoot = bRoot;
			}
		}
	}

	if (Desc.SourceType == EVirtualTextureSourceType::StreamingFile)
	{
		if (!LoadTileDirectory(Record, Desc))
		{
			return FVirtualTextureId{};
		}
	}
	else
	{
		// An RVT produces its layers itself: the provider owns every layer the pool has, and there is no
		// archive to disagree with. Its layers are RGBA8 by definition (the provider writes into the RGBA8
		// atlas), so a `LayerCompression` in the config applies to SVT archives only -- reporting a
		// compressed layer here would inflate the disk-budget observables with data that never existed.
		//
		// W2C.4: an RVT writes through a STORAGE image, and a block-compressed image is not a storage format
		// on any Vulkan device (`VK_FORMAT_BC1_RGBA_UNORM_BLOCK` has no mandatory `STORAGE_IMAGE` support). A
		// pool whose atlas layer is compressed therefore cannot host a runtime bake, so the registration is
		// refused HERE with the reason instead of failing inside a bake dispatch.
		for (std::uint32_t Layer = 0; Layer < Config.LayerCount && Layer < KVTMaxLayers; ++Layer)
		{
			if (AtlasPhysicalFormats[Layer] != EVirtualTexturePhysicalFormatType::Rgba8)
			{
				MAHO_LOG_ERROR("VirtualTexture",
					"'{}': an RVT cannot be baked into layer {}, whose atlas is {} (a block-compressed image "
					"is not a storage-image format); declare that layer Rgba8 or register an SVT instead",
					Desc.DebugName, Layer, ToString(AtlasPhysicalFormats[Layer]));
				return FVirtualTextureId{};
			}
		}
		Record.ArchiveLayerCount = Config.LayerCount;
		for (std::uint32_t Layer = 0; Layer < KVTMaxLayers; ++Layer)
		{
			Record.LayerCompression[Layer] = EVirtualTextureCompressionType::Rgba8;
			// W2C.4: an RVT bakes into an RGBA8 surface, so its physical format is `Rgba8` too -- there are
			// no cooked blocks to keep. Declaring a compressed format here would price a resident page at a
			// size the provider never produces.
			Record.LayerPhysicalFormat[Layer] = EVirtualTexturePhysicalFormatType::Rgba8;
		}
		Record.TileIndexByPage.assign(
			static_cast<std::size_t>(Record.TotalPages) * Record.ArchiveLayerCount, KInvalidIndex);
	}

	// VT-13: reserve this registration's block inside the shared page-table address space BEFORE any GPU
	// object is created, so a refusal costs nothing but a log line and a counted diagnostic.
	if (!ReserveAddressSpaceBlock(Record))
	{
		return FVirtualTextureId{};
	}

	if (SharedSpaceEdge != 0u)
	{
		// Shared mode: every registration names the SAME consolidated page table, and its own pages live at
		// `(OriginX >> mip, OriginY >> mip)`. `GetPageTableRegionOffset` publishes the origin for consumers.
		Record.PageTable = SharedPageTable;
	}
	else
	{
		Record.PageTable = RHI->CreateTexture(MakePageTableDesc(Record));
	}
	if (!Record.PageTable.IsValid())
	{
		MAHO_LOG_ERROR("VirtualTexture", "'{}': the {} page table could not be created", Desc.DebugName,
			(Record.TableWords > 1u) ? "R32G32_UInt multi-layer" : "R32_UInt");
		ReleaseAddressSpaceBlock(Record);
		return FVirtualTextureId{};
	}

	// VT-04: bump this SLOT's generation, skipping `0` (the "unversioned" escape hatch). A feedback word
	// produced by the PREVIOUS occupant of this slot now names a generation that no longer exists, so it
	// is discarded as `StaleFeedback` instead of being applied to a different texture.
	std::uint32_t Generation = (SlotGenerations[Index] + 1u) & (KVTFeedbackMaxGenerations - 1u);
	if (Generation == KVTFeedbackGenerationWildcard)
	{
		Generation = 1u;
	}
	SlotGenerations[Index] = Generation;

	Record.VtId                  = NextVtId++;
	Record.bLive                 = true;
	Record.bTableDirty           = true;
	Record.bTableNeedsUpload     = true;
	Record.bTableFullRebuild     = true;
	Record.bPageTableInitialized = false;

	const std::uint32_t VtId = Record.VtId;
	const std::uint32_t RootPageCount = Record.MipWidth[Record.MipCount - 1u]
		* Record.MipHeight[Record.MipCount - 1u];
	(void)RootPageCount; // diagnostics only: the log below compiles out in a Shipping build
	const bool bBake = (Record.SourceType == EVirtualTextureSourceType::RuntimeBake);
	Textures[Index]  = std::move(Record);

	// VT-13: publish the NEW immutable registration table. Every cross-thread reader
	// (`RequestPage` / `MarkRegionDirty` / `GetFeedbackToken`) resolves itself against THIS object, so it can
	// never observe a half-moved `FVirtualTextureRecord` again.
	PublishRegistrySnapshot();

	// Queue the ROOT pages (the whole coarsest mip) for the very first Update pass. They are deliberately
	// NOT uploaded here: a registration happens at a frame boundary, where the plugin owns no command
	// list, and a blocking one-shot upload would be exactly the `BlockingUploadCounter` bump this pool
	// exists to avoid. `Setup` runs before every consumer, so the root tile is resident before the first
	// sample of this texture -- and it is queued HIGH PRIORITY so no feedback backlog can starve it.
	{
		const FVirtualTextureRecord& Live = Textures[Index];
		const std::lock_guard<std::mutex> Guard(RequestLock);
		for (std::uint32_t Y = 0; Y < Live.MipHeight[Live.MipCount - 1u]; ++Y)
		{
			for (std::uint32_t X = 0; X < Live.MipWidth[Live.MipCount - 1u]; ++X)
			{
				CpuRequests.push_back(FQueuedRequest{ Index,
					PageIndexOf(Live, Live.MipCount - 1u, X, Y), bBake, true });
			}
		}
	}

	MAHO_LOG_INFO("VirtualTexture",
		"registered '{}': {}x{} texels, {}x{} pages, {} mips, {} pages total, {} tiles, rootPages={}, "
		"source={}, slot={}, generation={}, feedbackToken={}",
		Desc.DebugName, Textures[Index].VirtualWidth, Textures[Index].VirtualHeight,
		Textures[Index].PageCountX, Textures[Index].PageCountY, Textures[Index].MipCount,
		Textures[Index].TotalPages, Textures[Index].Tiles.size(), RootPageCount,
		ToString(Textures[Index].SourceType), Index, Generation,
		PackFeedbackToken(Index, Generation));

	return FVirtualTextureId{ VtId };
}

bool FVirtualTextureModule::UnregisterVirtualTexture(FVirtualTextureId Vt)
{
	const std::uint32_t Index = FindVtIndex(Vt);
	if (Index == KInvalidIndex)
	{
		return false;
	}
	FVirtualTextureRecord& Record = Textures[Index];

	// VT-07: return every physical page this registration held to the ALLOCATOR (not merely to the
	// ownership map). A root page is un-pinned first: `Free` on a pinned page keeps it out of the eviction
	// heap by design, and leaving it there would strand a page the pool can never hand out again.
	ReleasePagesOf(Index);
	if (Record.PageTable.IsValid() && RHI != nullptr && Record.PageTable != SharedPageTable)
	{
		// A frame in flight may still be sampling this page table: retire it through the epoch gate
		// instead of freeing an image the GPU is reading (Wave 0 / VT-05). A SHARED page table belongs to the
		// pool, not to the registration, so it is left alone here.
		DeferredDestroy.EnqueueTexture(Record.PageTable, RHI->GetCurrentFrameEpoch(), *RHI);
	}
	// VT-13: hand the block back to the quadtree so a later registration can reuse it (sibling consolidation
	// is what keeps a register/unregister churn from fragmenting the space).
	ReleaseAddressSpaceBlock(Record);
	// Every queued request / cached read of this slot names pages of a texture that no longer exists, and
	// the slot is about to be reused: drop them rather than resolving them against the next occupant.
	Queue.DropVt(Index);
	UploadQueue.DropVt(Index);

	MAHO_LOG_INFO("VirtualTexture", "unregistered '{}' ({} pages released, generation={})",
		Record.DebugName, Record.TotalPages, SlotGenerations[Index]);
	Record = FVirtualTextureRecord{};
	PublishRegistrySnapshot();
	RefreshStats();
	return true;
}

bool FVirtualTextureModule::ReserveAddressSpaceBlock(FVirtualTextureRecord& Record)
{
	if (SharedSpaceEdge == 0u)
	{
		return true; // one page table per registration: nothing to reserve
	}
	if (!SpaceAllocator.IsInitialized())
	{
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': the shared page-table address space is not initialized; the reference to one page table "
			"per registration is in force",
			Record.DebugName);
		return true;
	}
	if (!SpaceAllocator.IsConsistent())
	{
		// A corrupt quadtree must never be consulted again: latch the audit failure, say so, and let this
		// registration fall back to a private page table rather than hand out an overlapping block.
		Stats.bSharedAddressSpaceConsistent = false;
		MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtSharedSpaceCorrupt, KVTEvtThrottleFrames,
			"VirtualTexture: the shared page-table address space failed its consistency audit; no further "
			"shared block is handed out");
		return true;
	}

	const std::uint32_t Edge = (std::max)(Record.PageCountX, Record.PageCountY);
	const std::uint32_t OwnerId = NextVtId; // the id this registration is about to take
	const std::uint32_t Address =
		SpaceAllocator.Alloc(OwnerId, Edge, (Record.MipCount == 0u) ? 0u : (Record.MipCount - 1u));
	if (Address == KVTSpaceInvalidAddress)
	{
		// Refuse with a reason (never silent): the space is the one resource a registration needs, and a
		// degraded `O(#VT)` page-table count is strictly better than a texture that cannot be sampled.
		MAHO_LOG_WARN("VirtualTexture",
			"'{}': no room in the shared page-table address space ({} pages/axis, {} allocations live, "
			"largest admissible edge {}); this registration keeps a private page table",
			Record.DebugName, SpaceAllocator.GetSpaceEdge(), SpaceAllocator.GetNumAllocations(),
			SpaceAllocator.GetLargestAdmissibleEdge((Record.MipCount == 0u) ? 0u : (Record.MipCount - 1u)));
		return true;
	}

	Record.PageTableOriginX = VTPageMapReverseMortonCode2(Address);
	Record.PageTableOriginY = VTPageMapReverseMortonCode2(Address >> 1u);
	Record.SpaceOwnerId     = OwnerId;
	return true;
}

void FVirtualTextureModule::ReleaseAddressSpaceBlock(FVirtualTextureRecord& Record)
{
	if (Record.SpaceOwnerId == 0u || !SpaceAllocator.IsInitialized())
	{
		return;
	}
	if (!SpaceAllocator.Free(Record.SpaceOwnerId))
	{
		MAHO_LOG_WARN("VirtualTexture", "'{}': the shared address-space block was not found on release",
			Record.DebugName);
	}
	Record.SpaceOwnerId     = 0u;
	Record.PageTableOriginX = 0u;
	Record.PageTableOriginY = 0u;
}

// ========================
// CPU-issued requests
// ========================
void FVirtualTextureModule::RequestPage(FVirtualTextureId Vt, std::uint32_t PageX,
	std::uint32_t PageY, std::uint32_t MipLevel)
{
	if (!Vt.IsValid() || !bInitialized)
	{
		return;
	}
	// VT-13: the WHOLE resolution happens against the immutable snapshot. Nothing below touches `Textures[]`,
	// so the frame thread is free to register / unregister while this runs on a worker -- there is no shared
	// mutable state left to tear. `bInitialized` is the only flag read, and it is atomic for that reason.
	// (a request before `Initialize` or after `Shutdown` resolves against an empty snapshot instead).
	const std::shared_ptr<const FVTRegistrySnapshot> Snapshot = LoadRegistrySnapshot();
	const std::uint32_t Index = Snapshot->Find(Vt.Id);
	if (Index == KInvalidIndex)
	{
		return;
	}
	const std::uint32_t PageIndex =
		Snapshot->PageIndexOf(Snapshot->Entries[Index], MipLevel, PageX, PageY);
	if (PageIndex == KInvalidIndex)
	{
		return;
	}
	const std::lock_guard<std::mutex> Guard(RequestLock);
	CpuRequests.push_back(FQueuedRequest{ Index, PageIndex, false, false });
}

void FVirtualTextureModule::MarkRegionDirty(FVirtualTextureId Vt, std::uint32_t MinPageX,
	std::uint32_t MinPageY, std::uint32_t MaxPageX, std::uint32_t MaxPageY, std::uint32_t MipLevel)
{
	if (!Vt.IsValid() || !bInitialized)
	{
		return;
	}
	// Same RCU discipline as `RequestPage` (VT-13): the geometry comes from the snapshot, the queue push is
	// the ONLY shared mutation, and it is a POD under `RequestLock`.
	const std::shared_ptr<const FVTRegistrySnapshot> Snapshot = LoadRegistrySnapshot();
	const std::uint32_t Index = Snapshot->Find(Vt.Id);
	if (Index == KInvalidIndex)
	{
		return;
	}
	const FVTRegistryEntry& Entry = Snapshot->Entries[Index];
	if (Entry.SourceType != EVirtualTextureSourceType::RuntimeBake)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"MarkRegionDirty on a StreamingFile texture is ignored (nothing to re-bake)");
		return;
	}
	if (MipLevel >= Entry.MipCount || Entry.MipWidth[MipLevel] == 0u || Entry.MipHeight[MipLevel] == 0u)
	{
		return;
	}
	const std::uint32_t MaxX = (std::min)(MaxPageX, Entry.MipWidth[MipLevel] - 1u);
	const std::uint32_t MaxY = (std::min)(MaxPageY, Entry.MipHeight[MipLevel] - 1u);
	const std::uint32_t MinX = (std::min)(MinPageX, MaxX);
	const std::uint32_t MinY = (std::min)(MinPageY, MaxY);
	const std::uint32_t Offset = Entry.MipOffset[MipLevel];
	const std::uint32_t Width  = Entry.MipWidth[MipLevel];

	const std::lock_guard<std::mutex> Guard(RequestLock);
	for (std::uint32_t Y = MinY; Y <= MaxY; ++Y)
	{
		for (std::uint32_t X = MinX; X <= MaxX; ++X)
		{
			// High priority: a dirty page is a visible edit, so it must never be starved by a GPU
			// feedback backlog (VT-05). It also survives frames until it is actually re-baked.
			CpuRequests.push_back(FQueuedRequest{ Index, Offset + Y * Width + X, true, true });
		}
	}
}

std::uint32_t FVirtualTextureModule::MarkUvRectDirty(FVirtualTextureId Vt, float MinU, float MinV,
	float MaxU, float MaxV)
{
	// M7 Phase 1: the space-fragmented editor's entry point. A terrain / splat edit is authored as a
	// NORMALISED WORLD UV rectangle, and marking only mip 0 would leave every coarser mip -- i.e. exactly
	// what a camera 2 km away samples -- showing the pre-edit landscape. This walks the whole mip chain.
	if (!Vt.IsValid() || !bInitialized)
	{
		return 0u;
	}

	// Same RCU discipline as `MarkRegionDirty` (VT-13): the geometry comes from the immutable snapshot, the
	// queue push is the only shared mutation, and it happens under `RequestLock` as a POD.
	const std::shared_ptr<const FVTRegistrySnapshot> Snapshot = LoadRegistrySnapshot();
	const std::uint32_t Index = Snapshot->Find(Vt.Id);
	if (Index == KInvalidIndex)
	{
		return 0u;
	}
	const FVTRegistryEntry& Entry = Snapshot->Entries[Index];
	if (Entry.SourceType != EVirtualTextureSourceType::RuntimeBake)
	{
		MAHO_LOG_WARN("VirtualTexture",
			"MarkUvRectDirty on a StreamingFile texture is ignored (nothing to re-bake)");
		return 0u;
	}

	const auto Clamp01 = [](float Value) noexcept
	{
		return (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
	};
	const float U0 = Clamp01(MinU);
	const float V0 = Clamp01(MinV);
	const float U1 = Clamp01(MaxU);
	const float V1 = Clamp01(MaxV);
	// NaN-safe ordering: every comparison against a NaN is false, so this rejects it too.
	if (!(U1 >= U0) || !(V1 >= V0))
	{
		return 0u;
	}

	std::uint32_t Enqueued = 0u;
	{
		const std::lock_guard<std::mutex> Guard(RequestLock);
		for (std::uint32_t Mip = 0; Mip < Entry.MipCount; ++Mip)
		{
			const std::uint32_t Width  = Entry.MipWidth[Mip];
			const std::uint32_t Height = Entry.MipHeight[Mip];
			if (Width == 0u || Height == 0u)
			{
				continue;
			}
			// The LOWER edge floors as-is (a rect that starts exactly on a page boundary must start AT that
			// page), while the UPPER edge is pulled back by a sub-texel epsilon: `floor(1.0 * Width)` is one
			// index past the last column, and a right edge that lands exactly on a boundary must not dirty
			// the whole next column of pages. `MaxPage >= MinPage` is then forced, so a sub-page rectangle
			// (or `U0 == U1`) always dirties exactly the one page it is in.
			const auto ToPage = [](float Edge, std::uint32_t Size, bool bUpper) noexcept
			{
				float Scaled = Edge * static_cast<float>(Size);
				if (bUpper)
				{
					Scaled -= 1.0e-4f;
				}
				const float Clamped = (Scaled < 0.0f) ? 0.0f : Scaled;
				const std::uint32_t Page = static_cast<std::uint32_t>(std::floor(Clamped));
				return (std::min)(Page, Size - 1u);
			};
			const std::uint32_t MinPageX = ToPage(U0, Width, false);
			const std::uint32_t MaxPageX = (std::max)(ToPage(U1, Width, true), MinPageX);
			const std::uint32_t MinPageY = ToPage(V0, Height, false);
			const std::uint32_t MaxPageY = (std::max)(ToPage(V1, Height, true), MinPageY);
			const std::uint32_t Offset   = Entry.MipOffset[Mip];

			for (std::uint32_t PageY = MinPageY; PageY <= MaxPageY; ++PageY)
			{
				for (std::uint32_t PageX = MinPageX; PageX <= MaxPageX; ++PageX)
				{
					// `bBake = true, bHighPriority = true`: an edited region is a VISIBLE edit, so it must
					// never be starved by a GPU feedback backlog, and it survives frames until re-baked.
					CpuRequests.push_back(FQueuedRequest{ Index, Offset + PageY * Width + PageX, true, true });
					++Enqueued;
				}
			}
		}
	}
	return Enqueued;
}

// ========================
// The streaming pump
// ========================
void FVirtualTextureModule::DrainFeedback(std::size_t Slot)
{
	const bool bSlotUsable = (RHI != nullptr && Slot < SlotCount);
	if (bSlotUsable)
	{
		// VT-16 / VT-05: refuse to read a ring whose producer is not provably finished. Reading it anyway
		// would hand the decoder either "0 requests" or a half-written word, and neither is recoverable.
		const std::uint64_t WrittenEpoch = FeedbackSlotEpoch[Slot];
		// `WrittenEpoch` is "the epoch the frame that fills this ring WILL get". A value the device has not
		// even reached means that frame was never submitted, so nothing was written into the ring: there is
		// nothing to wait for (and `Epoch == 0` is `IsFrameEpochComplete`'s own trivial case).
		const bool bComplete = (WrittenEpoch == 0)
			|| (WrittenEpoch > RHI->GetCurrentFrameEpoch())
			|| RHI->IsFrameEpochComplete(WrittenEpoch);
		bool       bDrain    = bComplete;
		if (!bComplete)
		{
			++FrameTelemetry.DeferredDrains;
			++FeedbackDeferrals[Slot];
			MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtDeferredDrain, KVTEvtThrottleFrames,
				"VirtualTexture: a feedback ring's producer frame is still in flight; the drain is "
				"deferred (never a WaitIdle, never a dirty read)");
			if (FeedbackDeferrals[Slot] >= KVTMaxConsecutiveDeferredDrains)
			{
				// A wedged epoch (a submit that never landed) must not wedge streaming forever: the ring
				// is at least K frames old, so draining it is the lesser evil -- and it stays counted.
				bDrain = true;
				MAHO_LOG_WARN("VirtualTexture",
					"feedback ring slot {} forced open after {} deferred drains (epoch bookkeeping is "
					"not advancing)",
					Slot, FeedbackDeferrals[Slot]);
			}
		}
		if (bDrain)
		{
			(void)DrainFeedbackRing(Slot);
			FeedbackDeferrals[Slot] = 0;
		}
	}

	DrainCpuRequests();
}

bool FVirtualTextureModule::DrainFeedbackRing(std::size_t Slot)
{
	// -- 1) GPU feedback: a PERSISTENTLY MAPPED read (invalidate + memcpy). No staging buffer, no fence,
	//       no `WaitIdle`, and therefore no `BlockingReadbackCounter` movement.
	std::vector<std::byte> Words(KFeedbackBytes, std::byte{ 0 });
	if (!FeedbackBuffers[Slot].IsValid() || !RHI->ReadbackBuffer(FeedbackBuffers[Slot], Words))
	{
		return false;
	}

	std::uint32_t Count = 0;
	std::memcpy(&Count, Words.data(), sizeof(Count));

	// VT-01: the sampling snippet keeps counting past `RequestCapacity` and only skips the WRITE, so the
	// ring's own word 0 reports the exact number of requests the hardware had to drop. That is the
	// overflow counter -- derived, not a second binding, so the buffer layout stays ABI-compatible.
	if (Count > KVTMaxFeedbackRequests)
	{
		const std::uint64_t Dropped = static_cast<std::uint64_t>(Count) - KVTMaxFeedbackRequests;
		FrameTelemetry.FeedbackOverflow += Dropped;
		MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtFeedbackOverflow, KVTEvtThrottleFrames,
			"VirtualTexture: the feedback ring overflowed; requests this frame were dropped (raise the "
			"feedback capacity or decimate the sampling site 1/256)");
		Count = KVTMaxFeedbackRequests;
	}

	std::uint32_t VtIndexBySlot[KVTMaxVirtualTextures] = {};
	for (std::uint32_t Candidate = 0; Candidate < KVTMaxVirtualTextures; ++Candidate)
	{
		VtIndexBySlot[Candidate] = Textures[Candidate].bLive ? Candidate : KInvalidIndex;
	}

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		std::uint32_t Word = 0;
		std::memcpy(&Word,
			Words.data() + (1u + static_cast<std::size_t>(Index)) * sizeof(std::uint32_t),
			sizeof(Word));

		const std::uint32_t Token      = RequestFeedbackToken(Word);
		const std::uint32_t Generation = RequestGeneration(Word);
		std::uint32_t       VtIndex    = KInvalidIndex;

		if (Generation == KVTFeedbackGenerationWildcard)
		{
			// A LEGACY word: the high 8 bits are a raw 8-bit `VtId`, exactly what the pre-Wave-0 layout
			// carried, so an existing consumer (and the plugin's own older regressions) keep working.
			// VT-04 note: `VtId` is monotonic, so the 256th registration truncates to `0` (read as
			// "empty") and the 257th collides with an unrelated live texture -- which is why no consumer
			// should pack the id any more and `GetFeedbackToken` is the supported path.
			if (Token != 0u)
			{
				for (std::uint32_t Candidate = 0; Candidate < KVTMaxVirtualTextures; ++Candidate)
				{
					const FVirtualTextureRecord& Record = Textures[Candidate];
					if (Record.bLive && (Record.VtId & 0xFFu) == Token)
					{
						VtIndex = Candidate;
						break;
					}
				}
			}
		}
		else
		{
			const std::uint32_t SlotIndex = RequestSlotIndex(Word);
			if (SlotIndex < KVTMaxVirtualTextures && VtIndexBySlot[SlotIndex] != KInvalidIndex
				&& SlotGenerations[SlotIndex] == Generation)
			{
				VtIndex = SlotIndex;
			}
		}

		if (VtIndex == KInvalidIndex)
		{
			// Either a texture that has been unregistered since the shader ran, or a generation that no
			// longer exists (the slot was re-registered). Never silent: this is the VT-04 observable.
			++FrameTelemetry.StaleFeedback;
			continue;
		}

		const FVirtualTextureRecord& Record = Textures[VtIndex];
		const std::uint32_t PageIndex =
			PageIndexOf(Record, RequestMip(Word), RequestPageX(Word), RequestPageY(Word));
		if (PageIndex == KInvalidIndex || PageIndex >= Record.Pages.size())
		{
			continue;
		}

		++Stats.FeedbackRequests;
		FVirtualPage& Sampled = Textures[VtIndex].Pages[PageIndex];
		Sampled.LastUsedFrame = FrameCounter;
		if (Sampled.bResident && Sampled.Slot < PhysicalSlots.size())
		{
			// VT-07: only a HIT refreshes the LRU key. Touching a page the shader merely asked for (and did
			// not get) would keep every requested page permanently young, and the 15-frame hysteresis band
			// would freeze the pool: no victim would ever be old enough to evict.
			Allocator.Touch(Sampled.Slot, FrameCounter, RequestMip(Word));
		}
		if (!Queue.Add(VtIndex, PageIndex, false, false))
		{
			++FrameTelemetry.LostPages;
			MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtLostPages, KVTEvtThrottleFrames,
				"VirtualTexture: the pending-page queue is full; a feedback request was dropped");
		}
	}

	// -- 2) Clear the ring IMMEDIATELY after reading it, on the CPU, through the same persistently mapped
	//       path: a plain memcpy + flush with zero staging and zero device interaction. This is what makes
	//       the ring reusable on the MOBILE (Vulkan 1.1) track too, where `FillBuffer` is a documented
	//       no-op --a command-stream clear would silently never happen there.
	const std::vector<std::byte> Zero(KFeedbackBytes, std::byte{ 0 });
	(void)RHI->UploadBuffer(FeedbackBuffers[Slot], std::span<const std::byte>(Zero.data(), Zero.size()));
	return true;
}

void FVirtualTextureModule::DrainCpuRequests()
{
	std::vector<FQueuedRequest> Requests;
	{
		const std::lock_guard<std::mutex> Guard(RequestLock);
		Requests.swap(CpuRequests);
	}
	if (Requests.empty())
	{
		return;
	}
	for (const FQueuedRequest& Request : Requests)
	{
		if (Request.VtIndex >= KVTMaxVirtualTextures || !Textures[Request.VtIndex].bLive)
		{
			continue;
		}
		if (!Queue.Add(Request.VtIndex, Request.PageIndex, Request.bBake, Request.bHighPriority))
		{
			++FrameTelemetry.LostPages;
			MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtLostPages, KVTEvtThrottleFrames,
				"VirtualTexture: the pending-page queue is full; a CPU request was dropped");
		}
	}
}

void FVirtualTextureModule::ResolvePendingPages()
{
	ResolvedPages.clear();
	Stats.RvtRepaintPages = 0u;
	Stats.SvtPagesAdmitted = 0u;

	// VT-12: the three SEPARATED budgets. The pop window is their SUM (a page is popped, classified, then
	// charged to its own channel), so the queue is never scanned more than once per frame and a starved
	// channel can never consume another channel's headroom.
	const std::size_t PopBudget = static_cast<std::size_t>(PageBudget.SvtPages)
		+ static_cast<std::size_t>(PageBudget.RvtBakePages)
		+ static_cast<std::size_t>(PageBudget.RvtRepaintPages);

	std::vector<FVTPendingRequest> Batch;
	Batch.reserve(PopBudget);
	(void)Queue.PopBatch(PopBudget, Batch);

	// VT-11: the SVT budget counts TILE PAYLOADS. A 3-layer SVT page consumes three staged blocks, so
	// admitting pages without accounting for their layers would overflow the staging region the pool sized
	// for `KMaxTileCopiesPerFrame` blocks. An RVT page consumes none (it is rendered, not staged).
	std::size_t TileCopies    = 0;
	std::size_t SvtPages      = 0;
	std::size_t RvtBakePages  = 0;
	std::size_t RvtRepaintPages = 0;

	for (const FVTPendingRequest& Pending : Batch)
	{
		if (Pending.VtIndex >= KVTMaxVirtualTextures)
		{
			continue;
		}
		FVirtualTextureRecord& Record = Textures[Pending.VtIndex];
		if (!Record.bLive || Pending.PageIndex >= Record.Pages.size())
		{
			continue;
		}
		FVirtualPage& Page = Record.Pages[Pending.PageIndex];
		Page.LastUsedFrame = FrameCounter;

		// An RVT page is PRODUCED, never fetched: every one of them is a bake, whatever queued it (a
		// dirty-region edit, the registration's root page, or an ordinary GPU feedback request).
		const bool bRvt = (Record.SourceType == EVirtualTextureSourceType::RuntimeBake);
		const std::uint32_t LayerCount = (std::max)(1u,
			(bRvt ? Config.LayerCount : Record.ArchiveLayerCount));

		// -- VT-10: ASK THE PRODUCER FIRST. A page whose provider cannot work right now must not consume a
		//    slot, a page-table entry or a byte of budget -- it goes back on the persistent queue and is
		//    retried next frame. This is `RuntimeVirtualTextureProducer.cpp:273-289`'s `Saturated` answer,
		//    moved one step EARLIER (before the allocation instead of before the render), so a saturated
		//    frame is completely free instead of merely churn-free.
		if (bRvt && Record.BakeProvider != nullptr)
		{
			std::uint32_t PageMipForStatus    = 0;
			std::uint32_t PageLocalXForStatus = 0;
			std::uint32_t PageLocalYForStatus = 0;
			DecodePageIndex(Record, Pending.PageIndex, PageMipForStatus, PageLocalXForStatus,
				PageLocalYForStatus);
			const EVTBakeProviderStatusType Status = Record.BakeProvider->GetStatus(PageLocalXForStatus,
				PageLocalYForStatus, PageMipForStatus);
			if (Status == EVTBakeProviderStatusType::Invalid)
			{
				// The provider will never produce this page: retire it and COUNT it, because retrying it
				// forever would be a silent budget sink (the same reasoning as a lost page, different cause).
				++Stats.RvtInvalidPages;
				MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtRvtSaturated, KVTEvtThrottleFrames,
					"VirtualTexture: an RVT provider reported a page Invalid; the request was retired");
				continue;
			}
			if (Status == EVTBakeProviderStatusType::Pending || Status == EVTBakeProviderStatusType::Saturated)
			{
				if (Status == EVTBakeProviderStatusType::Saturated)
				{
					++Stats.RvtSaturatedPages;
					MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtRvtSaturated, KVTEvtThrottleFrames,
						"VirtualTexture: an RVT provider is Saturated (it needs data this frame cannot "
						"provide yet); the page is deferred, never dropped -- set "
						"bScenePostRvtBake to bake after the scene instead of before it");
				}
				else
				{
					++Stats.RvtPendingPages;
				}
				if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
				{
					++FrameTelemetry.LostPages;
				}
				continue;
			}
		}

		// -- The channel the page is charged to (VT-12). A resident RVT page is a REPAINT (cheapest, always
		//    served first so a visible edit is never starved); an un-resident RVT page is a BATCH BAKE; an
		//    SVT page is a STREAM-IN. Each has its own ceiling and its own default.
		const bool bRepaint = bRvt && Page.bResident && Pending.bBake;
		if (bRepaint && RvtRepaintPages >= PageBudget.RvtRepaintPages)
		{
			if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
			{
				++FrameTelemetry.LostPages;
			}
			continue;
		}
		if (bRvt && !Page.bResident && RvtBakePages >= PageBudget.RvtBakePages)
		{
			if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
			{
				++FrameTelemetry.LostPages;
			}
			continue;
		}
		if (!bRvt && SvtPages >= PageBudget.SvtPages)
		{
			if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
			{
				++FrameTelemetry.LostPages;
			}
			continue;
		}

		if (Page.bResident)
		{
			if (!Pending.bBake)
			{
				continue; // already there: an SVT hit costs nothing, and an RVT hit was already baked
			}
			Stats.RvtBakedPages += 1u;
			++RvtRepaintPages;
			Stats.RvtRepaintPages += 1u;
			// A resident RVT page is re-baked IN PLACE: same slot, new contents, page table untouched.
			FResolvedPage Resolved;
			Resolved.VtIndex    = Pending.VtIndex;
			Resolved.PageIndex  = Pending.PageIndex;
			Resolved.Slot       = Page.Slot;
			Resolved.bBake      = true;
			Resolved.LayerCount = LayerCount;
			ResolvedPages.push_back(std::move(Resolved));
			continue;
		}

		if (!bRvt)
		{
			if (TileCopies + LayerCount > KMaxTileCopiesPerFrame)
			{
				// The staging region cannot hold this page's layer blocks this frame: put it back on the
				// queue rather than dropping it (VT-05 -- a budget truncation defers, never loses).
				if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
				{
					++FrameTelemetry.LostPages;
				}
				continue;
			}
		}

		// -- An SVT page's payload must be IN HAND before the page becomes resident. Otherwise the page
		//    table would name a tile no copy has filled yet, i.e. the exact "hole" this pool exists to
		//    prevent. The read itself NEVER happens in an RDG execute callback (VT-02): it is either a
		//    completed asynchronous read from a previous frame, or a bounded read right here in Setup.
		//    ONE payload per LAYER (VT-09): every layer is its own tile record with its own encoding and its
		//    own byte range, which is what makes layer 1..3 carry THEIR texels instead of a copy of layer 0.
		FResolvedPage Resolved;
		Resolved.VtIndex    = Pending.VtIndex;
		Resolved.PageIndex  = Pending.PageIndex;
		Resolved.bBake      = bRvt;
		Resolved.LayerCount = LayerCount;

		if (!bRvt)
		{
			bool bReadFailed = false;
			for (std::uint32_t Layer = 0; Layer < LayerCount && !bReadFailed; ++Layer)
			{
				const std::size_t Index = static_cast<std::size_t>(Layer) * Record.TotalPages
					+ Pending.PageIndex;
				if (Index >= Record.TileIndexByPage.size()
					|| Record.TileIndexByPage[Index] == KInvalidIndex
					|| Record.TileIndexByPage[Index] >= Record.Tiles.size())
				{
					// The archive does not carry this page of this layer: keep the coarse fallback in
					// charge and count it.
					++FrameTelemetry.LostPages;
					bReadFailed = true;
					break;
				}
				const VirtualTextureCodec::FVirtualTextureTile& Tile =
					Record.Tiles[Record.TileIndexByPage[Index]];
				const std::uint64_t Key = MakeStreamKey(Pending.VtIndex, Pending.PageIndex);

				FVTTileReadPtr Payload = (Layer == 0u) ? UploadQueue.TakeReady(Key) : FVTTileReadPtr{};
				if (!Payload)
				{
					Payload = UploadQueue.ReadNow(Record.VirtualFilePath, Tile.FileOffset, Tile.ByteSize);
				}
				if (!Payload)
				{
					++FrameTelemetry.LostPages;
					MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtReadFailure, KVTEvtThrottleFrames,
						"VirtualTexture: a .mvtex tile could not be read; the page keeps its coarse "
						"ancestor until a later frame retries");
					bReadFailed = true;
					break;
				}
				Resolved.LayerPayloads[Layer] = std::move(Payload);
			}
			if (bReadFailed)
			{
				continue;
			}
		}

		// The page's virtual coordinates are needed BEFORE the allocation (the LRU key carries the mip, so a
		// same-frame tie evicts the finer page first) and again for the bake transform.
		std::uint32_t PageMip    = 0;
		std::uint32_t PageLocalX = 0;
		std::uint32_t PageLocalY = 0;
		DecodePageIndex(Record, Pending.PageIndex, PageMip, PageLocalX, PageLocalY);

		const std::uint32_t SlotIndex = AcquireSlot(Page.bRoot, PageMip);
		if (SlotIndex == KInvalidIndex)
		{
			// No room this frame (every non-root tile is busy, or every candidate is inside the hysteresis
			// band): the page goes BACK on the queue so a later frame retries it. The previous
			// implementation dropped it here, which is exactly VT-05.
			if (!Queue.Add(Pending.VtIndex, Pending.PageIndex, Pending.bBake, Pending.bDirty))
			{
				++FrameTelemetry.LostPages;
			}
			continue;
		}

		Page.bResident = true;
		Page.Slot      = SlotIndex;

		FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
		Slot.bOccupied      = true;
		Slot.VtId           = Record.VtId;
		Slot.PageIndex      = Pending.PageIndex;
		Slot.MipLevel       = PageMip;
		Slot.bRoot          = Page.bRoot;

		// VT-07: a root page is PINNED -- never evicted, never in the heap. That is the structural reason a
		// virtual texture is never a hole, and it is now enforced by the allocator rather than by an `if`
		// inside a linear victim scan.
		if (Page.bRoot)
		{
			(void)Allocator.SetPinnedRoot(SlotIndex, true);
		}
		// VT-07: the LRU key is `(LastUsedFrame << 4) | MipLevel`, so a same-frame tie evicts the FINER mip
		// first and the ancestors survive.
		Allocator.Touch(SlotIndex, FrameCounter, PageMip);

		// VT-03 deepening: this page's entry, and every descendant that was falling back THROUGH it, must change.
		// The expander turns that into the disjoint painter rectangle list at rebuild time.
		MarkPageTableDirty(Record, Pending.PageIndex);

		if (!bRvt)
		{
			TileCopies += LayerCount;
			++SvtPages;
			Stats.SvtPagesAdmitted += 1u;
		}
		else if (!bRepaint)
		{
			++RvtBakePages;
		}
		Stats.StreamedInPages += 1u;
		if (bRvt)
		{
			Stats.RvtBakedPages += 1u;
		}
		Resolved.Slot = SlotIndex;
		ResolvedPages.push_back(std::move(Resolved));
	}
}

void FVirtualTextureModule::PrefetchStreamingPages()
{
	if (UploadQueue.GetTaskSystem() == nullptr)
	{
		return; // no task system: the Setup-phase fallback read above is the whole story
	}
	// The pages at the HEAD of the queue are exactly what the NEXT frame's budget will consume (the
	// current frame's slice has already been popped), so warming them now hides the disk latency behind
	// this frame's recording -- and never inside it.
	std::vector<FVTPendingRequest> Next;
	Next.reserve(KVTMaxAsyncReadsPerFrame);
	(void)Queue.CollectAlive(KVTMaxAsyncReadsPerFrame, Next);
	for (const FVTPendingRequest& Request : Next)
	{
		if (Request.VtIndex >= KVTMaxVirtualTextures)
		{
			continue;
		}
		const FVirtualTextureRecord& Record = Textures[Request.VtIndex];
		if (!Record.bLive || Record.SourceType != EVirtualTextureSourceType::StreamingFile)
		{
			continue;
		}
		if (Request.PageIndex >= Record.TileIndexByPage.size()
			|| Record.TileIndexByPage[Request.PageIndex] == KInvalidIndex
			|| Record.TileIndexByPage[Request.PageIndex] >= Record.Tiles.size())
		{
			continue;
		}
		const VirtualTextureCodec::FVirtualTextureTile& Tile =
			Record.Tiles[Record.TileIndexByPage[Request.PageIndex]];
		UploadQueue.Request(MakeStreamKey(Request.VtIndex, Request.PageIndex),
			Record.VirtualFilePath, Tile.FileOffset, Tile.ByteSize, FrameCounter);
	}
	UploadQueue.SubmitAsync(KVTMaxAsyncReadsPerFrame);
}

void FVirtualTextureModule::ReleasePagesOf(std::uint32_t VtIndex)
{
	if (VtIndex >= KVTMaxVirtualTextures)
	{
		return;
	}
	const std::uint32_t VtId = Textures[VtIndex].VtId;
	for (std::uint32_t SlotIndex = 0; SlotIndex < PhysicalSlots.size(); ++SlotIndex)
	{
		FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
		if (!Slot.bOccupied || Slot.VtId != VtId)
		{
			continue;
		}
		// Order matters: un-pin, then unlock, then free. `Free` on a pinned page deliberately keeps it out of
		// the heap, so freeing before un-pinning would strand the page for the rest of the process.
		if (Slot.bRoot)
		{
			(void)Allocator.SetPinnedRoot(SlotIndex, false);
		}
		if (Allocator.GetPageRecord(SlotIndex).bLocked)
		{
			(void)Allocator.UnlockPage(SlotIndex, FrameCounter);
		}
		(void)Allocator.Free(SlotIndex);
		Slot = FPhysicalSlot{};
	}
}

std::uint32_t FVirtualTextureModule::AcquireSlot(bool bRoot, std::uint32_t MipLevel)
{
	(void)bRoot;
	if (!Allocator.IsInitialized() || PhysicalSlots.empty())
	{
		return KInvalidIndex;
	}

	// VT-07: the ALLOCATOR picks the victim -- `O(log N)` on a binary heap keyed by
	// `(LastUsedFrame << 4) | MipLevel`, with a 15-frame hysteresis band, locked pages excluded and the
	// pinned roots kept out of the heap entirely. `KPageAllocatorInvalidPage` means "every remaining page is
	// either too fresh or pinned", which the caller turns into "the page arrives a frame later", never into
	// a silent drop.
	const std::uint32_t Slot = Allocator.Allocate(MipLevel, FrameCounter, 0u);
	if (Slot == KPageAllocatorInvalidPage || Slot >= PhysicalSlots.size())
	{
		return KInvalidIndex;
	}

	// The allocator may hand back a slot that still belongs to a live page: that IS the eviction. The
	// bookkeeping half (the old owner's residency flag and its page-table subtree) happens HERE, before the
	// slot is re-stamped, so the page table can never name a tile whose contents are about to be replaced.
	if (PhysicalSlots[Slot].bOccupied)
	{
		RecycleSlot(Slot);
		++FrameTelemetry.EvictedPages;
		Stats.EvictedPages += 1u;
	}
	return Slot;
}

void FVirtualTextureModule::RecycleSlot(std::uint32_t SlotIndex)
{
	if (SlotIndex >= PhysicalSlots.size())
	{
		return;
	}
	FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
	if (!Slot.bOccupied)
	{
		return;
	}
	const std::uint32_t EvictedVtId = Slot.VtId;
	const std::uint32_t EvictedPage = Slot.PageIndex;
	const bool          bWasRoot    = Slot.bRoot;
	Slot = FPhysicalSlot{};

	const std::uint32_t VtIndex = FindVtIndex(FVirtualTextureId{ EvictedVtId });
	if (VtIndex == KInvalidIndex)
	{
		return;
	}
	FVirtualTextureRecord& Record = Textures[VtIndex];
	if (bWasRoot || EvictedPage >= Record.Pages.size())
	{
		return; // a root page is never evicted, so this can only be a stale bookkeeping entry
	}
	Record.Pages[EvictedPage].bResident = false;
	Record.Pages[EvictedPage].bLocked   = false;
	Record.Pages[EvictedPage].Slot      = 0u;
	// The page table must now name the evicted page's nearest resident ANCESTOR, and every descendant
	// that was falling back through it must be re-derived: both are exactly the VT-03 dirty set.
	MarkPageTableDirty(Record, EvictedPage);
}

// ========================
// Incremental page-table maintenance (VT-03)
// ========================
void FVirtualTextureModule::WritePageEntry(const FVirtualTextureRecord& Record, std::uint32_t Mip,
	std::uint32_t PageX, std::uint32_t PageY, std::uint32_t* OutWords) const noexcept
{
	const std::uint32_t TilesX = (std::max)(1u, Config.PhysicalTilesX);
	std::uint32_t       Slot   = KInvalidIndex;
	std::uint32_t       Level  = 0u;
	// Coarsest-first walk of the ancestor chain: the first RESIDENT level wins, and the deepest level
	// (the root mip, which is never evicted) is the guaranteed backstop.
	for (std::uint32_t Candidate = Mip; Candidate < Record.MipCount; ++Candidate)
	{
		const std::uint32_t Shift     = Candidate - Mip;
		const std::uint32_t CoverageX = Record.MipWidth[Candidate];
		const std::uint32_t CoverageY = Record.MipHeight[Candidate];
		const std::uint32_t AncestorX = (std::min)(PageX >> Shift, CoverageX - 1u);
		const std::uint32_t AncestorY = (std::min)(PageY >> Shift, CoverageY - 1u);
		const std::uint32_t AncestorPage =
			Record.MipOffset[Candidate] + AncestorY * CoverageX + AncestorX;
		if (AncestorPage >= Record.Pages.size() || !Record.Pages[AncestorPage].bResident)
		{
			continue;
		}
		Slot  = Record.Pages[AncestorPage].Slot;
		Level = Candidate;
		break;
	}

	if (Slot == KInvalidIndex)
	{
		// Unreachable by construction (the root mip is pinned), but a zeroed entry means "no valid data",
		// which the sampler already handles as a neutral sample rather than a hole.
		for (std::uint32_t Word = 0; Word < Record.TableWords; ++Word)
		{
			OutWords[Word] = 0u;
		}
		return;
	}

	const std::uint32_t TileX = Slot % TilesX;
	const std::uint32_t TileY = Slot / TilesX;
	if (Record.TableWords == 1u)
	{
		// The FROZEN legacy layout, unchanged: every existing consumer samples exactly these bits.
		OutWords[0] = PackPageEntry(TileX, TileY, Level);
		return;
	}

	// VT-07: the UE-style 15-bit entry, two layers per 32-bit word. Residency is per PAGE (one physical
	// slot hosts every layer of the page), so the four layer entries are identical -- which is what lets a
	// single texel serve all four layers without a second texture.
	const std::uint32_t Entry = VTPackUEPageEntry(Level, TileX, TileY, true);
	for (std::uint32_t Word = 0; Word < Record.TableWords; ++Word)
	{
		OutWords[Word] = Entry | (Entry << 15u);
	}
}

void FVirtualTextureModule::MarkPageTableDirty(FVirtualTextureRecord& Record, std::uint32_t PageIndex)
{
	if (PageIndex >= Record.Pages.size())
	{
		return;
	}
	std::uint32_t Mip = 0;
	std::uint32_t X   = 0;
	std::uint32_t Y   = 0;
	DecodePageIndex(Record, PageIndex, Mip, X, Y);

	// VT-03 deepening: the residency change is recorded as ONE page update. The expensive part -- working out
	// which page-table rectangles that page's whole SUBTREE now resolves to -- is deferred to
	// `ExpandPainterRects`, which runs once per frame AFTER every residency change of the frame and uses the
	// sorted key array of the mapped (== resident) pages. That is the structural decoupling from the virtual
	// texture's page count: `O(1)` here, `O(pool size log pool size + descendants)` there.
	Record.bTableDirty = true;
	for (const FVTPageUpdate& Update : Record.PendingUpdates)
	{
		if (Update.MipLevel == Mip && Update.PageX == X && Update.PageY == Y)
		{
			return; // already queued this frame (a page cannot legitimately change twice)
		}
	}
	if (Record.PendingUpdates.size() < KVTMaxIncrementalPageUpdates)
	{
		Record.PendingUpdates.push_back(FVTPageUpdate{ Mip, X, Y });
		return;
	}
	// More distinct changed pages in one frame than the incremental path is worth: fall back to the whole
	// chain. Counted (`FullTableRebuilds`), so the worst case is an observable rather than a hidden cost.
	Record.bTableFullRebuild = true;
}

void FVirtualTextureModule::ExpandPainterRects(FVirtualTextureRecord& Record)
{
	Record.PainterRects.clear();
	if (Record.PendingUpdates.empty())
	{
		return;
	}

	// -- 1) Rebuild the "these pages are mapped" key set from the RESIDENT pages of this registration.
	//
	// The pool's ownership map is the only place a residency can be enumerated from, and it is bounded by the
	// physical tile count -- never by `TotalPages`. That is why this loop can run every frame.
	Record.PageMap.BeginBuild();
	for (std::uint32_t SlotIndex = 0; SlotIndex < PhysicalSlots.size(); ++SlotIndex)
	{
		const FPhysicalSlot& Slot = PhysicalSlots[SlotIndex];
		if (!Slot.bOccupied || Slot.VtId != Record.VtId || Slot.PageIndex >= Record.Pages.size())
		{
			continue;
		}
		std::uint32_t Mip = 0;
		std::uint32_t X   = 0;
		std::uint32_t Y   = 0;
		DecodePageIndex(Record, Slot.PageIndex, Mip, X, Y);
		Record.PageMap.AddMapped(Mip, X, Y);
	}
	Record.PageMap.EndBuild();

	// -- 2) Expand every changed page into its disjoint painter rectangles.
	for (const FVTPageUpdate& Update : Record.PendingUpdates)
	{
		if (Update.MipLevel >= Record.MipCount || Update.PageX >= Record.MipWidth[Update.MipLevel]
			|| Update.PageY >= Record.MipHeight[Update.MipLevel])
		{
			continue;
		}
		// The entry is the changed page's NEAREST RESIDENT ANCESTOR, which is uniform for every texel of the
		// subtree (all of them share the ancestor chain) -- so it is packed ONCE and carried by every
		// rectangle, exactly like UE's `FPageTableUpdate::pTileLocation`.
		std::uint32_t Words[KVTMultiLayerPageTableWords] = { 0u, 0u };
		WritePageEntry(Record, Update.MipLevel, Update.PageX, Update.PageY, Words);
		(void)Record.PageMap.Expand(Update, Words[0], Words[1], Record.PainterRects);
	}
	Record.PendingUpdates.clear();

	if (Record.PageMap.DidOverflow() || Record.PainterRects.size() > KVTMaxIncrementalPageUpdates)
	{
		// A subtree this deep/wide is cheaper to rebuild whole: mark the chain, count it, and let
		// `RebuildDirtyPageTable` take the full path (which also emits a whole-chain upload plan).
		Record.bTableFullRebuild = true;
		Record.PainterRects.clear();
	}
}

void FVirtualTextureModule::RasterizePainterRectsIntoShadow(FVirtualTextureRecord& Record)
{
	for (const FVTPageTableUpdateRect& Rect : Record.PainterRects)
	{
		if (Rect.MipLevel >= Record.MipCount)
		{
			continue;
		}
		const std::uint32_t Width  = Record.MipWidth[Rect.MipLevel];
		const std::uint32_t Height = Record.MipHeight[Rect.MipLevel];
		const std::uint32_t Extent = Rect.GetExtent();
		const std::uint32_t MaxX   = (std::min)(Rect.GetMaxX(), Width);
		const std::uint32_t MaxY   = (std::min)(Rect.GetMaxY(), Height);
		if (Rect.PageX >= MaxX || Rect.PageY >= MaxY || Extent == 0u)
		{
			continue;
		}
		const std::uint32_t RunLength = (MaxX - Rect.PageX) * Record.TableWords;
		for (std::uint32_t Y = Rect.PageY; Y < MaxY; ++Y)
		{
			// Every texel of a painter rectangle carries the SAME entry (uniform ancestor), so the shadow
			// write is one `fill` per row instead of a per-texel `WritePageEntry` walk. This is the CPU half
			// of what the GPU kernel's inner loop does -- and both are fed by the same rectangle.
			const std::size_t Base = static_cast<std::size_t>(Record.MipOffset[Rect.MipLevel]
				+ Y * Width + Rect.PageX) * Record.TableWords;
			if (Record.TableWords == 1u)
			{
				std::fill_n(Record.TableShadow.begin() + static_cast<std::ptrdiff_t>(Base),
					static_cast<std::ptrdiff_t>(RunLength), Rect.Entry0);
			}
			else
			{
				for (std::uint32_t Index = 0; Index < (MaxX - Rect.PageX); ++Index)
				{
					Record.TableShadow[Base + static_cast<std::size_t>(Index) * 2u + 0u] = Rect.Entry0;
					Record.TableShadow[Base + static_cast<std::size_t>(Index) * 2u + 1u] = Rect.Entry1;
				}
			}
		}
		FrameTelemetry.DirtyUpdates += static_cast<std::uint64_t>(MaxX - Rect.PageX) * (MaxY - Rect.PageY);
	}
}

void FVirtualTextureModule::RebuildFullPageTable(FVirtualTextureRecord& Record)
{
	for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
	{
		const std::uint32_t Width  = Record.MipWidth[Mip];
		const std::uint32_t Height = Record.MipHeight[Mip];
		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				const std::size_t Base = static_cast<std::size_t>(Record.MipOffset[Mip]
					+ Y * Width + X) * Record.TableWords;
				WritePageEntry(Record, Mip, X, Y, Record.TableShadow.data() + Base);
			}
		}
	}
	// The whole-chain path describes itself as ONE full-level copy per mip, which the upload plan builds
	// directly from the shadow: no rectangle list is needed, and none is produced.
	Record.PainterRects.clear();
	Record.bWholeChainUpload = true;
}

void FVirtualTextureModule::RebuildDirtyPageTable(FVirtualTextureRecord& Record)
{
	const std::size_t ExpectedWords =
		static_cast<std::size_t>(Record.TotalPages) * (std::max)(1u, Record.TableWords);
	if (Record.TableShadow.size() != ExpectedWords)
	{
		Record.TableShadow.assign(ExpectedWords, 0u);
		Record.bTableFullRebuild = true;
	}

	const bool bFull = Record.bTableFullRebuild || !Record.bPageTableInitialized;

	if (bFull)
	{
		RebuildFullPageTable(Record);
		if (Record.bTableFullRebuild && Record.bPageTableInitialized)
		{
			// A genuine bail-out of the incremental path (too many distinct changed pages, or an expander
			// overflow): counted, so a regression can prove it stays at `0` while only fine pages stream in.
			++FrameTelemetry.FullRebuilds;
		}
	}
	else
	{
		// VT-03 deepening: fan the frame's residency changes out into disjoint painter rectangles, then rasterize
		// exactly those texels. Cost: `O(resident + descendants)`, INDEPENDENT of `TotalPages`.
		ExpandPainterRects(Record);
		if (Record.bTableFullRebuild)
		{
			// The expansion refused (too many rectangles): the whole chain is cheaper. Counted.
			RebuildFullPageTable(Record);
			++FrameTelemetry.FullRebuilds;
		}
		else
		{
			RasterizePainterRectsIntoShadow(Record);
		}
	}

	// The decoupling observables (VT-03): rectangles vs the texels a whole-chain rebuild would have written.
	FrameTelemetry.PainterRects += static_cast<std::uint64_t>(Record.PainterRects.size());
	std::uint64_t PainterTexels = 0u;
	for (const FVTPageTableUpdateRect& Rect : Record.PainterRects)
	{
		PainterTexels += static_cast<std::uint64_t>(Rect.GetExtent()) * Rect.GetExtent();
	}
	FrameTelemetry.PainterTexels += PainterTexels;
	FrameTelemetry.FullRebuildTexels += Record.TotalPages;

	Record.bTableDirty        = false;
	Record.bTableNeedsUpload  = true;
	Record.bTableFullRebuild  = false;
}

void FVirtualTextureModule::RebuildDirtyPageTables()
{
	for (FVirtualTextureRecord& Record : Textures)
	{
		if (Record.bLive && Record.bTableDirty)
		{
			RebuildDirtyPageTable(Record);
		}
	}
}

void FVirtualTextureModule::UpdateResidency()
{
	// VT-07: the ONE closed-loop call of the frame. The allocator publishes the visible / locked fractions,
	// the regulator turns them into a mip bias, and every consumer reads it back through
	// `GetStats().GlobalMipBias` -- which is what makes an over-subscribed pool degrade in resolution
	// instead of thrashing (evict -> immediately needed -> evict) for the rest of the session.
	const FResidencyLoopSample Sample = UpdateResidencyLoop(Allocator, Regulator, FrameCounter);
	Stats.GlobalMipBias       = Sample.MipBias;
	Stats.VisiblePages        = Sample.VisiblePages;
	Stats.LockedPages         = Sample.LockedPages;
	Stats.PageFreeThreshold   = Allocator.GetPageFreeThreshold();
	Stats.MipBiasLockedResets = Regulator.GetLockedResetFrameCount();
}

void FVirtualTextureModule::RefreshStats()
{
	Stats.ResidentPages         = Allocator.GetLivePageCount();
	Stats.PhysicalCapacityPages = Allocator.GetPageCount();
	Stats.PageFreeThreshold     = Allocator.GetPageFreeThreshold();
	Stats.DeferredPages         = Queue.GetPendingCount();
	Stats.AsyncReadsPending     = UploadQueue.GetInFlightCount();
	Stats.AsyncReadsCompleted   = UploadQueue.GetCompletedCount();

	// W2C.4: `PhysicalAtlasBytes` is the REAL atlas allocation, so it follows the format each layer was
	// created with -- `73 984` bytes per page for an RGBA8 layer, `9 248` (BC1) / `18 496` (BC5) for a layer
	// whose declared format the device can really sample. Nothing is hidden behind a constant: the default
	// config declares `Rgba8`, so the number is exactly what it always was, and
	// `HardwareCompressedLayers` says how many layers are genuinely compressed images.
	Stats.PhysicalAtlasBytes = 0;
	for (std::uint32_t Layer = 0; Layer < (std::min)(Config.LayerCount, KVTMaxLayers); ++Layer)
	{
		Stats.PhysicalAtlasBytes += static_cast<std::uint64_t>(Stats.PhysicalCapacityPages)
			* static_cast<std::uint64_t>(GetPhysicalFormatTileBytes(AtlasPhysicalFormats[Layer]));
	}
	Stats.HardwareCompressedLayers = HardwareCompressedLayerCount;

	std::uint64_t ArchiveOnDisk         = 0;
	std::uint64_t ArchiveUncompressed   = 0;
	std::uint32_t CompressedLayers      = 0;
	std::uint32_t CompressedPhysicalLayers = 0;
	for (const FVirtualTextureRecord& Record : Textures)
	{
		if (!Record.bLive)
		{
			continue;
		}
		ArchiveOnDisk       += Record.ArchiveBytesOnDisk;
		ArchiveUncompressed += Record.ArchiveBytesUncompressed;
		for (std::uint32_t Layer = 0; Layer < Record.ArchiveLayerCount; ++Layer)
		{
			if (VirtualTextureCodec::IsBlockCompressed(Record.LayerCompression[Layer]))
			{
				++CompressedLayers;
			}
		}
	}
	for (std::uint32_t Layer = 0; Layer < (std::min)(Config.LayerCount, KVTMaxLayers); ++Layer)
	{
		if (Config.LayerPhysicalFormat[Layer] != EVirtualTexturePhysicalFormatType::Rgba8)
		{
			++CompressedPhysicalLayers;
		}
	}
	Stats.ArchiveBytesOnDisk       = ArchiveOnDisk;
	Stats.ArchiveBytesUncompressed = ArchiveUncompressed;
	Stats.CompressedLayers         = CompressedLayers;
	Stats.CompressedPhysicalLayers = CompressedPhysicalLayers;

	// ---- W2C.4: the RESIDENT-PAGE byte budget, priced in each page's own physical format. ----
	//
	// One pass over the ownership map (`PhysicalSlots`), which is exactly the set of resident pages: a slot
	// names its texture and page, and the texture's per-layer physical format says what ONE page costs. That
	// is the whole 4x / 8x claim, measured from live state instead of assumed:
	//   * BC1 layer  -> 9 248 B / page instead of 73 984 B  (8x)
	//   * BC5 / YCoCg-BC3 layer -> 18 496 B / page         (4x)
	std::uint64_t PoolBytes      = 0;
	std::uint64_t PoolBaseline   = 0;
	std::uint32_t CompressedPages = 0;
	for (const FPhysicalSlot& Slot : PhysicalSlots)
	{
		if (!Slot.bOccupied)
		{
			continue;
		}
		const std::uint32_t VtIndex = FindVtIndex(FVirtualTextureId{ Slot.VtId });
		if (VtIndex >= KVTMaxVirtualTextures)
		{
			continue;
		}
		const FVirtualTextureRecord& Record = Textures[VtIndex];
		const std::uint32_t Layers = (std::max)(1u, (std::min)(Record.ArchiveLayerCount, KVTMaxLayers));
		bool bAnyCompressed = false;
		for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
		{
			const EVirtualTexturePhysicalFormatType Type = Record.LayerPhysicalFormat[Layer];
			PoolBytes += static_cast<std::uint64_t>(GetPhysicalFormatTileBytes(Type));
			PoolBaseline += static_cast<std::uint64_t>(VirtualTextureCodec::KRgbaTileBytes);
			bAnyCompressed = bAnyCompressed || (Type != EVirtualTexturePhysicalFormatType::Rgba8);
		}
		if (bAnyCompressed)
		{
			++CompressedPages;
		}
	}
	Stats.CompressedPoolBytes      = PoolBytes;
	Stats.CompressedPoolBytesSaved = (PoolBaseline > PoolBytes) ? (PoolBaseline - PoolBytes) : 0u;
	Stats.CompressedResidentPages  = CompressedPages;
	Stats.CompressedPoolPermille   = (PoolBaseline == 0u)
		? 1000u
		: static_cast<std::uint32_t>(PoolBytes * 1000u / PoolBaseline);
}

void FVirtualTextureModule::PublishTelemetry()
{
	Stats.FeedbackOverflow  += FrameTelemetry.FeedbackOverflow;
	Stats.StaleFeedback     += FrameTelemetry.StaleFeedback;
	Stats.LostPages         += FrameTelemetry.LostPages;
	Stats.DeferredDrains    += FrameTelemetry.DeferredDrains;
	Stats.FullTableRebuilds += FrameTelemetry.FullRebuilds;
	Stats.DirtyPageUpdates   = FrameTelemetry.DirtyUpdates;
	// VT-03 deepening: the decoupling observables. `PainterTexels * 50 < FullRebuildTexels` is the W3-3 gate for a
	// frame that changed a handful of pages of a large texture.
	Stats.PainterRects      = FrameTelemetry.PainterRects;
	Stats.PainterTexels     = FrameTelemetry.PainterTexels;
	Stats.FullRebuildTexels = FrameTelemetry.FullRebuildTexels;
	// VT-03 deepening / VT-13: the GPU writer's and the importer's per-frame counters.
	Stats.PageTableRasterPasses     += FrameTelemetry.RasterPasses;
	Stats.PageTableRasterDispatches += FrameTelemetry.RasterDispatches;
	Stats.PageTableImports           = FrameTelemetry.PageTableImports;
	Stats.SharedAddressSpacePages    = (SharedSpaceEdge != 0u)
		? SpaceAllocator.GetNumAllocatedPages()
		: 0u;
	Stats.SharedAddressSpaceAllocations = SpaceAllocator.GetNumAllocations();

	if (FrameTelemetry.FeedbackOverflow != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow, FrameTelemetry.FeedbackOverflow);
	}
	if (FrameTelemetry.StaleFeedback != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::StaleFeedback, FrameTelemetry.StaleFeedback);
		MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtStaleFeedback, KVTEvtThrottleFrames,
			"VirtualTexture: feedback words named a slot generation that no longer exists and were "
			"discarded (a long register/unregister session is expected; a constant stream is not)");
	}
	if (FrameTelemetry.LostPages != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::LostPages, FrameTelemetry.LostPages);
	}
	if (FrameTelemetry.DeferredDrains != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::DeferredDrains, FrameTelemetry.DeferredDrains);
	}
	if (FrameTelemetry.DirtyUpdates != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::DirtyCount, FrameTelemetry.DirtyUpdates);
	}
	if (FrameTelemetry.EvictedPages != 0u)
	{
		MahoDiagAdd(KDiagSubsystem, EDiagCounterType::EvictedPages, FrameTelemetry.EvictedPages);
	}
	if (Stats.PhysicalCapacityPages != 0u)
	{
		// A gauge in per-mille (an integer ratio, so the CSV stays deterministic across platforms).
		MahoDiagSet(KDiagSubsystem, EDiagCounterType::Occupancy,
			static_cast<std::uint64_t>(Stats.ResidentPages) * 1000u
				/ static_cast<std::uint64_t>(Stats.PhysicalCapacityPages));
	}

	// VT-07: a bias pinned at its ceiling means EVERY sampler is running at 1/16 resolution. That is the
	// correct behaviour of the closed loop (the working set genuinely does not fit), but a session stuck
	// there deserves a line in the log rather than looking like "the texture is just blurry".
	if (Stats.GlobalMipBias >= 3.5f)
	{
		MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtMipBiasSaturated, KVTEvtThrottleFrames,
			"VirtualTexture: the residency regulator has pinned GlobalMipBias at its ceiling "
			"(the working set does not fit the pool: raise the budget or lower the virtual resolution)");
	}
}

// ========================
// The frame pump
// ========================
void FVirtualTextureModule::SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	++FrameCounter;
	FrameTelemetry = FFrameTelemetry{};
	bScenePostPending = false;
	if (!bInitialized || RHI == nullptr || SlotCount == 0)
	{
		return;
	}
	const std::size_t Slot = (std::min)(static_cast<std::size_t>(Adv.Slot), SlotCount - 1u);
	ScenePostSlot = Slot;

	// Handles retired last frame (an unregistered page table, a resized atlas) are released here, once
	// their epoch gate is open -- never an immediate `DestroyTexture` of something still in flight.
	(void)DeferredDestroy.Flush(*RHI);

	Stats.FeedbackJitterOffset = VTComputeFeedbackJitterOffset(FrameCounter, KVTFeedbackTileSize);

	bool bAnyLive = false;
	for (const FVirtualTextureRecord& Record : Textures)
	{
		bAnyLive = bAnyLive || Record.bLive;
	}
	if (!bAnyLive)
	{
		RefreshStats();
		return;
	}

	// Everything below happens BEFORE a single pass is recorded, so a page that arrives this frame is
	// already resident (and already in the page table) when this frame's consumer pass is recorded.
	Queue.BeginFrame();
	UploadQueue.BeginFrame(FrameCounter);

	// 1) Requests (GPU feedback + CPU hints) -> the cross-frame, priority-ordered pending queue.
	DrainFeedback(Slot);
	// 2) The three separated budgets -> residency. All `.mvtex` IO for THIS frame happens inside this call,
	//    i.e. in `Setup`, never inside the recorded pass (VT-02 / VT-12).
	ResolvePendingPages();
	// 3) Warm the NEXT frame's pages on the host task system while this frame records.
	PrefetchStreamingPages();
	// 4) Page tables: the painter rectangles of exactly the pages that changed (VT-03 deepening).
	RebuildDirtyPageTables();

	// 5) VT-07: the closed loop. Runs AFTER residency and BEFORE the passes are recorded, so the bias this
	//    frame's `GetStats()` publishes is exactly what a consumer sampling this frame should apply.
	UpdateResidency();

	// 6) The passes. In the DEFAULT single-feature mode this records `Update`, `Bake` and `Publish`; with
	//    `bScenePostRvtBake` it records only `Update` here and hands the RVT bake + `Publish` to the
	//    `VirtualTexture.SceneBake` feature, which the renderer schedules AFTER every `Scene3D` pass (VT-10).
	RecordPasses(RDG, Slot, false);

	// VT-13: the shared-space audit runs once per frame in a debug build, where a corruption is still
	// attributable. A failure latches into the stats and refuses every further shared allocation.
#if !defined(NDEBUG)
	if (SharedSpaceEdge != 0u && !SpaceAllocator.IsConsistent())
	{
		Stats.bSharedAddressSpaceConsistent = false;
		MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtSharedSpaceCorrupt, KVTEvtThrottleFrames,
			"VirtualTexture: the shared page-table address space failed its per-frame consistency audit");
	}
#endif

	// The feedback words written by THIS frame's consumer passes belong to the submission this frame is
	// about to make, so the gate that guards the drain of this slot `SlotCount` frames from now is the
	// NEXT epoch -- not the one the last submitted frame already carried.
	FeedbackSlotEpoch[Slot] = RHI->GetCurrentFrameEpoch() + 1u;

	PublishTelemetry();
	RefreshStats();
}

void FVirtualTextureModule::SetupScenePostPasses(IRDGBuilder& RDG)
{
	// The post-scene half. It runs at `ERenderFeatureStage::PostProcess`, i.e. AFTER the whole scene has been
	// recorded, which is the ONLY position in which an RVT provider may legitimately read this frame's
	// GBuffer / height / GPU-Scene data (VT-10 / UE's `EUpdatePhase::End`).
	if (!bInitialized || RHI == nullptr || !bScenePostPending)
	{
		return;
	}
	bScenePostPending = false;

	// The bakes the `Setup` half admitted are recorded through the very same path, with `bScenePost == true`
	// selecting the bake + publish subset. The page tables were already updated in `Setup`, which is what keeps
	// this frame's SAMPLING valid while the RVT content production moves later.
	RecordPasses(RDG, ScenePostSlot, true);
}

void FVirtualTextureModule::RecordPasses(IRDGBuilder& RDG, std::size_t Slot, bool bScenePost)
{
	const std::uint32_t   LayerCount = (std::min)(Config.LayerCount, KVTMaxLayers);

	std::array<FRDGTextureHandle, KVTMaxLayers> AtlasGraphs{};
	for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
	{
		if (!AtlasTextures[Layer].IsValid())
		{
			continue;
		}
		AtlasGraphs[Layer] = RDG.ImportExternalTexture("VirtualTexture.Atlas", AtlasTextures[Layer],
			MakeAtlasDesc(Layer),
			bAtlasInitialized ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);
	}

	// -- The page tables, imported FRESH every frame ----------------------------------------------
	//
	// VT-13: in shared-address-space mode ONE consolidated page table serves every registration, so it is
	// imported ONCE and the per-registration array points at the same graph handle. That is the whole point
	// of the quadtree: the number of page-table imports (and therefore of RDG external-texture slots) stops
	// scaling with the number of virtual textures.
	bool bAnyTableInitialized = false;
	for (const FVirtualTextureRecord& Record : Textures)
	{
		if (Record.bLive && Record.bPageTableInitialized)
		{
			bAnyTableInitialized = true;
			break;
		}
	}

	std::array<FRDGTextureHandle, KVTMaxVirtualTextures> TableGraphs{};
	std::array<bool, KVTMaxVirtualTextures>              TableLive{};
	bool                                                 bAnyTable = false;
	FRDGTextureHandle                                    SharedTableGraph{};
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		const FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || !Record.PageTable.IsValid())
		{
			continue;
		}
		if (SharedSpaceEdge != 0u)
		{
			if (!SharedTableGraph.IsValid())
			{
				SharedTableGraph = RDG.ImportExternalTexture("VirtualTexture.PageTable.Shared",
					Record.PageTable, MakeSharedPageTableDesc(),
					bAnyTableInitialized ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);
				if (SharedTableGraph.IsValid())
				{
					++FrameTelemetry.PageTableImports;
				}
			}
			TableGraphs[Index] = SharedTableGraph;
		}
		else
		{
			TableGraphs[Index] = RDG.ImportExternalTexture("VirtualTexture.PageTable", Record.PageTable,
				MakePageTableDesc(Record),
				Record.bPageTableInitialized ? ERHITextureState::ShaderRead
											 : ERHITextureState::Undefined);
			if (TableGraphs[Index].IsValid())
			{
				++FrameTelemetry.PageTableImports;
			}
		}
		TableLive[Index] = TableGraphs[Index].IsValid();
		bAnyTable        = bAnyTable || TableLive[Index];
	}

	// -- The post-scene half: bake + publish from what `Setup` already resolved --------------------
	if (bScenePost)
	{
		std::vector<FRvtBake> Bakes = std::move(ScenePostBakes);
		ScenePostBakes.clear();

		if (!Bakes.empty())
		{
			(void)RDG.AddPass("VirtualTexture.Bake",
				[LayerCount, AtlasGraphs, Bakes = std::move(Bakes)](IRDGPassBuilder& Pass) mutable
					-> FRDGExecuteFn
				{
					for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
					{
						if (AtlasGraphs[Layer].IsValid())
						{
							// VT-09: every layer this page owns is a StorageWrite target of the SAME pass, so a
							// provider can bake all four atlases in one dispatch batch -- and the RDG still
							// emits exactly one barrier per layer.
							Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::StorageWrite);
						}
					}
					return [LayerCount, AtlasGraphs, Bakes = std::move(Bakes)](
							   const FRDGPassContext& Context)
					{
						std::array<FRHITextureHandle, KVTMaxLayers> Atlases{};
						bool bAnyAtlas = false;
						for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
						{
							Atlases[Layer] = Context.GetRHITexture(AtlasGraphs[Layer]);
							bAnyAtlas     = bAnyAtlas || Atlases[Layer].IsValid();
						}
						if (!bAnyAtlas)
						{
							return;
						}
						for (const FRvtBake& Bake : Bakes)
						{
							if (Bake.Provider == nullptr)
							{
								continue;
							}
							const std::uint32_t Layers = (std::max)(1u,
								(std::min)(Bake.Transform.LayerCount, LayerCount));
							for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
							{
								if (!Atlases[Layer].IsValid())
								{
									continue;
								}
								// One call per layer with the ENGINE-computed `UVRange / UVBorder / DestRect`
								// (UE `RuntimeVirtualTextureProducer.cpp:185-203`): a legacy provider is
								// forwarded to `OnBakeVirtualPage` for layer 0 by the default implementation,
								// so an existing baker needs no change at all.
								Bake.Provider->OnBakeVirtualPageLayer(Context.CommandList, Atlases[Layer],
									Layer, Bake.Transform);
							}
						}
					};
				});
		}

		// `Publish` is the LAST thing either half records: it leaves every pooled texture in `ShaderRead` and
		// orders every foreign consumer after it through its WRITE claims.
		RecordPublishPass(RDG, AtlasGraphs, TableGraphs, TableLive, LayerCount, bAnyTable);
		return;
	}

	// -- The `Setup` half: tile copies, page-table updates, and (in single-feature mode) the bake --
	std::vector<FTileUpload>      TileUploads;
	std::vector<FRvtBake>         Bakes;
	std::vector<FTableUploadPlan> TablePlans;
	std::vector<FTableRasterPlan> RasterPlans;

	// W2C.4: the staging cursor advances by the ACTUAL payload size of each upload (73 984 for an RGBA8
	// atlas layer, 9 248 / 18 496 for a compressed one) instead of by a fixed `KVTTileBytes` stride. That is
	// what makes the per-frame page budget compression aware: the same 32-payload budget a frame is allowed
	// to spend needs 4x-8x less host-visible staging once the layers are block compressed.
	std::uint32_t TileUploadIndex  = 0;
	std::uint32_t TileStageCursor  = 0;
	for (const FResolvedPage& Resolved : ResolvedPages)
	{
		if (Resolved.VtIndex >= KVTMaxVirtualTextures || Resolved.Slot >= PhysicalSlots.size())
		{
			continue;
		}
		FVirtualTextureRecord& Record = Textures[Resolved.VtIndex];
		if (!Record.bLive)
		{
			continue;
		}

		const std::uint32_t DstX = (Resolved.Slot % (std::max)(1u, Config.PhysicalTilesX))
			* KVTPhysicalTileSize;
		const std::uint32_t DstY = (Resolved.Slot / (std::max)(1u, Config.PhysicalTilesX))
			* KVTPhysicalTileSize;

		std::uint32_t PageX    = 0;
		std::uint32_t PageY    = 0;
		std::uint32_t MipLevel = 0;
		DecodePageIndex(Record, Resolved.PageIndex, MipLevel, PageX, PageY);

		if (Record.SourceType == EVirtualTextureSourceType::RuntimeBake)
		{
			if (Record.BakeProvider == nullptr)
			{
				continue;
			}
			// VT-09 / VT-R16: the engine computes `UVRange / UVBorder / DestRect` ONCE, from the page
			// address and the pool geometry, and hands the SAME transform to every layer. A provider no
			// longer re-derives (and potentially mis-derives) the border.
			FRvtBake Bake{};
			Bake.Provider  = Record.BakeProvider;
			Bake.Transform = VTComputePageBakeTransform(PageX, PageY, MipLevel, Record.PageCountX,
				Record.PageCountY, Config.PhysicalTilesX, Resolved.Slot, LayerCount,
				KVTPhysicalTileSize, KVTPageBorder);
			Bakes.push_back(Bake);
			continue;
		}

		// One staged payload per layer, materialised in the ATLAS LAYER's own physical format (W2C.4):
		//   * a block-compressed atlas whose format MATCHES the archive's cook -> the cooked blocks are
		//     staged AS THEY ARE (`9 248` / `18 496` bytes), with no decode and no inflation to `73 984`;
		//   * a compressed atlas fed by an uncompressed cook -> one CPU encode into the atlas format (a
		//     cook/run disagreement is recovered, never turned into a hole);
		//   * an `R8G8B8A8_UNorm` atlas (the default declaration, or a device without
		//     `textureCompressionBC`) -> decoded here, in `Setup`, so the execute body stays a pure memcpy
		//     (VT-02 / VT-11).
		// The staged byte count travels per upload (`PayloadBytes`), so the execute body needs no format
		// knowledge at all.
		const std::uint32_t Layers = (std::max)(1u, (std::min)(Resolved.LayerCount, KVTMaxLayers));
		for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
		{
			if (TileUploadIndex >= KMaxTileCopiesPerFrame)
			{
				break;
			}
			const FVTTileReadPtr& Payload = Resolved.LayerPayloads[Layer];
			if (!Payload)
			{
				continue; // nothing to copy: the page never became resident without its payload
			}

			const EVirtualTextureCompressionType Compression = Record.LayerCompression[Layer];
			const EVirtualTexturePhysicalFormatType AtlasFormat = AtlasPhysicalFormats[
				(std::min)(Layer, KVTMaxLayers - 1u)];
			const EVirtualTexturePhysicalFormatType PayloadFormat = ToPhysicalFormatType(Compression);

			// W2C.4: the CPU BLOCK-LEVEL VALIDATION every compressed payload goes through before a byte of
			// it is staged. A block-compressed page whose size disagrees with its format must never reach a
			// sampler (that is the class of "blocks read as RGBA8" corruption), so it is refused and counted
			// rather than uploaded.
			if (Compression != EVirtualTextureCompressionType::Rgba8)
			{
				if (!ValidatePhysicalFormatPayload(PayloadFormat,
						std::span<const std::byte>(Payload->Bytes.data(), Payload->Bytes.size())))
				{
					++Stats.CompressedPayloadRejects;
					++FrameTelemetry.LostPages;
					MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtReadFailure, KVTEvtThrottleFrames,
						"VirtualTexture: a block-compressed payload failed the block-level validation; the "
						"page keeps its coarse ancestor");
					continue;
				}
				++Stats.CompressedPayloadsAdmitted;
			}

			FTileUpload Upload{};
			Upload.StagingOffset = TileStageCursor;
			Upload.DstX          = DstX;
			Upload.DstY          = DstY;
			Upload.LayerIndex    = Layer;
			Upload.PhysicalFormat = AtlasFormat;

			const auto SourceBytes = std::span<const std::uint8_t>(
				reinterpret_cast<const std::uint8_t*>(Payload->Bytes.data()), Payload->Bytes.size());

			if (AtlasFormat != EVirtualTexturePhysicalFormatType::Rgba8
				&& AtlasFormat == PayloadFormat)
			{
				// RAW block copy: the atlas IS the block-compressed image the cook produced.
				Upload.Bytes.assign(Payload->Bytes.begin(), Payload->Bytes.end());
				Upload.PayloadBytes = GetPhysicalFormatTileBytes(AtlasFormat);
			}
			else if (AtlasFormat != EVirtualTexturePhysicalFormatType::Rgba8)
			{
				// Compressed atlas, uncompressed cook: encode ONE page, on the CPU, into the atlas format.
				Upload.Bytes.assign(static_cast<std::size_t>(GetPhysicalFormatTileBytes(AtlasFormat)),
					std::byte{ 0 });
				Upload.PayloadBytes = GetPhysicalFormatTileBytes(AtlasFormat);
				const auto EncodedBytes = std::span<std::uint8_t>(
					reinterpret_cast<std::uint8_t*>(Upload.Bytes.data()), Upload.Bytes.size());
				if (!VirtualTextureCodec::EncodeTilePayload(ToCompressionType(AtlasFormat), SourceBytes,
						EncodedBytes))
				{
					++FrameTelemetry.LostPages;
					MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtReadFailure, KVTEvtThrottleFrames,
						"VirtualTexture: an uncompressed tile could not be encoded into the atlas layer's "
						"physical format; the page keeps its coarse ancestor");
					continue;
				}
				Stats.BlockEncodedTiles += 1u;
			}
			else
			{
				Upload.Bytes.assign(static_cast<std::size_t>(KVTTileBytes), std::byte{ 0 });
				Upload.PayloadBytes = KVTTileBytes;
				const auto DestinationBytes = std::span<std::uint8_t>(
					reinterpret_cast<std::uint8_t*>(Upload.Bytes.data()), Upload.Bytes.size());
				if (Compression == EVirtualTextureCompressionType::Rgba8)
				{
					// A v1 (or uncompressed v2) payload IS the bordered tile: the identity copy.
					(void)VirtualTextureCodec::DecodeTilePayload(Compression, SourceBytes, DestinationBytes);
				}
				else if (!VirtualTextureCodec::DecodeTilePayload(Compression, SourceBytes, DestinationBytes))
				{
					// A compressed payload whose size disagrees with its declared encoding: skip the copy
					// and COUNT it, rather than uploading block bytes as if they were RGBA8 (corruption).
					++FrameTelemetry.LostPages;
					MahoDiagWarnThrottled(KDiagSubsystem, KVTEvtReadFailure, KVTEvtThrottleFrames,
						"VirtualTexture: a block-compressed tile failed to decode; the page keeps its "
						"coarse ancestor");
					continue;
				}
				else
				{
					Stats.BlockDecodedTiles += 1u;
				}
			}

			if (TileStageCursor + Upload.PayloadBytes > KTileStageBase)
			{
				// The staging region's ceiling is `KMaxTileCopiesPerFrame * KVTTileBytes`, so this can only
				// trip if the copy count and the byte cursor disagree; refuse rather than overrun.
				++FrameTelemetry.LostPages;
				continue;
			}
			TileStageCursor += Upload.PayloadBytes;

			TileUploads.push_back(std::move(Upload));
			++TileUploadIndex;
		}
	}

	// -- The page tables: ONE plan per texture, built from the painter rectangles (VT-03 deepening) -----
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		FVirtualTextureRecord& Record = Textures[Index];
		if (!Record.bLive || !TableLive[Index])
		{
			continue;
		}
		if (!Record.bTableNeedsUpload && Record.bPageTableInitialized)
		{
			continue;
		}

		// The GPU writer owns the INCREMENTAL case; the CPU rectangle copy owns the WHOLE-CHAIN case (a
		// registration's first upload) and the fallback. Splitting them that way is what keeps "frame one is
		// never a hole" independent of a compute pipeline existing.
		const bool bWholeChain = (!Record.bPageTableInitialized || Record.bWholeChainUpload
			|| Record.PainterRects.empty());
		if (!bWholeChain && bRasterActive)
		{
			FTableRasterPlan RasterPlan;
			if (BuildRasterPlan(Record, Slot, RasterPlan))
			{
				RasterPlan.Graph = TableGraphs[Index];
				RasterPlans.push_back(std::move(RasterPlan));
				Record.bTableNeedsUpload = false;
				continue;
			}
			// The update list did not fit: count it and fall through to the CPU rectangle copy, which is a
			// byte-identical substitute (both write the same words from the same shadow).
			++FrameTelemetry.RasterFallbacks;
			++Stats.PageTableRasterFallbacks;
		}

		FTableUploadPlan Plan;
		Plan.Graph         = TableGraphs[Index];
		Plan.StagingOffset = KTileStageBase + static_cast<std::uint64_t>(Index) * TableStageBytes;

		if (bWholeChain)
		{
			// The whole chain, one full-level copy per mip. `Mips` carries the full extents, so the execute
			// body below needs no special case.
			Plan.Mips.reserve(Record.MipCount);
			for (std::uint32_t Mip = 0; Mip < Record.MipCount; ++Mip)
			{
				const std::uint32_t MipWidth  = Record.MipWidth[Mip];
				const std::uint32_t MipHeight = Record.MipHeight[Mip];
				if (MipWidth == 0u || MipHeight == 0u)
				{
					continue;
				}
				const std::uint32_t RowBytes = MipWidth * static_cast<std::uint32_t>(sizeof(std::uint32_t))
					* Record.TableWords;
				const std::uint32_t ByteOffset = static_cast<std::uint32_t>(Plan.Bytes.size());
				Plan.Bytes.resize(Plan.Bytes.size() + static_cast<std::size_t>(RowBytes) * MipHeight);
				for (std::uint32_t Row = 0; Row < MipHeight; ++Row)
				{
					const std::uint32_t SourceIndex = Record.MipOffset[Mip] + Row * MipWidth;
					std::memcpy(Plan.Bytes.data() + ByteOffset + static_cast<std::size_t>(Row) * RowBytes,
						Record.TableShadow.data()
							+ static_cast<std::size_t>(SourceIndex) * Record.TableWords,
						RowBytes);
				}
				FTableMipUpload MipUpload{};
				MipUpload.Width      = MipWidth;
				MipUpload.Height     = MipHeight;
				MipUpload.MipLevel   = Mip;
				MipUpload.DstX       = 0u;
				MipUpload.DstY       = 0u;
				MipUpload.ByteOffset = ByteOffset;
				Plan.Mips.push_back(MipUpload);
			}
		}
		else
		{
			// ONLY the painter rectangles: one copy per rectangle, each carrying exactly the texels that
			// changed. For the steady state (a handful of mip-0 pages arriving) that is a handful of 4-byte
			// copies instead of a whole chain.
			Plan.Mips.reserve(Record.PainterRects.size());
			for (const FVTPageTableUpdateRect& Rect : Record.PainterRects)
			{
				if (Rect.MipLevel >= Record.MipCount)
				{
					continue;
				}
				const std::uint32_t MipWidth  = Record.MipWidth[Rect.MipLevel];
				const std::uint32_t MipHeight = Record.MipHeight[Rect.MipLevel];
				const std::uint32_t MaxX = (std::min)(Rect.GetMaxX(), MipWidth);
				const std::uint32_t MaxY = (std::min)(Rect.GetMaxY(), MipHeight);
				if (Rect.PageX >= MaxX || Rect.PageY >= MaxY)
				{
					continue;
				}
				const std::uint32_t ExtX = MaxX - Rect.PageX;
				const std::uint32_t ExtY = MaxY - Rect.PageY;
				const std::uint32_t RowBytes = ExtX * static_cast<std::uint32_t>(sizeof(std::uint32_t))
					* Record.TableWords;
				const std::uint32_t ByteOffset = static_cast<std::uint32_t>(Plan.Bytes.size());
				Plan.Bytes.resize(Plan.Bytes.size() + static_cast<std::size_t>(RowBytes) * ExtY);
				for (std::uint32_t Row = 0; Row < ExtY; ++Row)
				{
					const std::uint32_t SourceIndex = Record.MipOffset[Rect.MipLevel]
						+ (Rect.PageY + Row) * MipWidth + Rect.PageX;
					std::memcpy(Plan.Bytes.data() + ByteOffset + static_cast<std::size_t>(Row) * RowBytes,
						Record.TableShadow.data()
							+ static_cast<std::size_t>(SourceIndex) * Record.TableWords,
						RowBytes);
				}
				FTableMipUpload MipUpload{};
				MipUpload.Width      = ExtX;
				MipUpload.Height     = ExtY;
				MipUpload.MipLevel   = Rect.MipLevel;
				MipUpload.DstX       = Rect.PageX;
				MipUpload.DstY       = Rect.PageY;
				MipUpload.ByteOffset = ByteOffset;
				Plan.Mips.push_back(MipUpload);
			}
		}

		Record.bWholeChainUpload = false;
		Record.bTableNeedsUpload = false;
		if (!Plan.Mips.empty())
		{
			TablePlans.push_back(std::move(Plan));
		}
	}
	// The rectangles are consumed by the plans above; the next rebuild starts from a clean slate.
	for (FVirtualTextureRecord& Record : Textures)
	{
		Record.PainterRects.clear();
	}

	const bool bHasCopies = !TileUploads.empty() || !TablePlans.empty();
	const bool bHasBakes  = !Bakes.empty();
	const bool bHasRaster = bRasterActive && !RasterPlans.empty();

	// -- Pass 1: `VirtualTexture.Update` --SVT tile copies + page-table dirty slices -------------
	if (bHasCopies)
	{
		const FRHIBufferHandle Staging = StagingBuffers[Slot];
		IRHI* const            Rhi     = RHI;

		// VT-13: in shared-address-space mode every plan names the SAME page table, so the barrier list is
		// deduplicated here -- declaring one graph twice inside one pass would be a redundant barrier at best
		// and a ledger ambiguity at worst.
		std::vector<FRDGTextureHandle> TableTargets;
		TableTargets.reserve(TablePlans.size());
		for (const FTableUploadPlan& Plan : TablePlans)
		{
			if (!Plan.Graph.IsValid())
			{
				continue;
			}
			bool bAlreadyDeclared = false;
			for (const FRDGTextureHandle Declared : TableTargets)
			{
				if (Declared == Plan.Graph)
				{
					bAlreadyDeclared = true;
					break;
				}
			}
			if (!bAlreadyDeclared)
			{
				TableTargets.push_back(Plan.Graph);
			}
		}

		(void)RDG.AddPass("VirtualTexture.Update",
			[LayerCount, AtlasGraphs, TableTargets = std::move(TableTargets),
				TablePlans = std::move(TablePlans), TileUploads = std::move(TileUploads), Staging,
				Rhi](IRDGPassBuilder& Pass) mutable -> FRDGExecuteFn
			{
				for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
				{
					if (AtlasGraphs[Layer].IsValid())
					{
						Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::TransferDst);
					}
				}
				for (const FRDGTextureHandle Table : TableTargets)
				{
					// ONE barrier per page table, not one per rectangle: the whole dirty set is uploaded in
					// the same pass and the per-pass barrier budget is a hard 24.
					Pass.WriteTexture(Table, ERHITextureState::TransferDst);
				}

				return [LayerCount, AtlasGraphs, TablePlans = std::move(TablePlans),
						   TileUploads = std::move(TileUploads), Staging, Rhi](
						   const FRDGPassContext& Context)
				{
					if (Rhi == nullptr || !Staging.IsValid())
					{
						return;
					}
					IRHICommandList& List = Context.CommandList;

					// 1) The `.mvtex` bytes: ALREADY IN MEMORY and ALREADY in the atlas layer's physical
					//    format (decoded to RGBA8 for an RGBA8 atlas, raw blocks for a compressed one), so
					//    this is a `memcpy` into the persistently mapped staging region. There is no VFS call
					//    and no codec in this lambda at all -- the VT-02 / VT-11 / W2C.4 contract.
					for (const FTileUpload& Upload : TileUploads)
					{
						if (Upload.PayloadBytes == 0u || Upload.Bytes.size() < Upload.PayloadBytes)
						{
							continue;
						}
						(void)Rhi->UploadBuffer(Staging,
							std::span<const std::byte>(Upload.Bytes.data(), Upload.PayloadBytes),
							Upload.StagingOffset);
					}

					// 2) One `vkCmdCopyBufferToImage` per (tile, layer): frame-recorded, zero WaitIdle,
					//    zero `BlockingUploadCounter`. Each layer reads its OWN staged block, which is what
					//    makes the albedo / normal / ORM / height atlases genuinely different images.
					//
					//    W2C.4: the extent stays in TEXELS `(136 x 136)` for BOTH cases -- a page is
					//    `34 x 34` WHOLE `4 x 4` blocks, so a block-compressed atlas takes the same copy
					//    rectangle and lets the RHI derive the block row pitch from its own format (which is
					//    the W2C.3 half: `BC1_UNorm` / `BC5_UNorm`). Nothing here branches on the format.
					for (const FTileUpload& Upload : TileUploads)
					{
						if (Upload.PayloadBytes == 0u || Upload.Bytes.size() < Upload.PayloadBytes
							|| Upload.LayerIndex >= LayerCount)
						{
							continue;
						}
						const FRHITextureHandle Atlas = Context.GetRHITexture(AtlasGraphs[Upload.LayerIndex]);
						if (!Atlas.IsValid())
						{
							continue;
						}
						FRHITextureCopyRegion Region{};
						Region.MipLevel  = 0;
						Region.DstOffset = FRHIOffset3D{ static_cast<std::int32_t>(Upload.DstX),
							static_cast<std::int32_t>(Upload.DstY), 0 };
						Region.Extent    = FRHIExtent3D{ KVTPhysicalTileSize, KVTPhysicalTileSize, 1 };
						List.CopyBufferToTexture(Staging, Atlas, Region, Upload.StagingOffset);
					}

					// 3) The page tables: only the painter rectangles (or the whole chain on frame one).
					for (const FTableUploadPlan& Plan : TablePlans)
					{
						const FRHITextureHandle Table = Context.GetRHITexture(Plan.Graph);
						if (!Table.IsValid() || Plan.Bytes.empty())
						{
							continue;
						}
						if (!Rhi->UploadBuffer(Staging,
								std::span<const std::byte>(Plan.Bytes.data(), Plan.Bytes.size()),
								Plan.StagingOffset))
						{
							continue;
						}
						for (const FTableMipUpload& MipUpload : Plan.Mips)
						{
							FRHITextureCopyRegion Region{};
							Region.MipLevel  = MipUpload.MipLevel;
							Region.DstOffset = FRHIOffset3D{ static_cast<std::int32_t>(MipUpload.DstX),
								static_cast<std::int32_t>(MipUpload.DstY), 0 };
							Region.Extent    = FRHIExtent3D{ MipUpload.Width, MipUpload.Height, 1 };
							List.CopyBufferToTexture(Staging, Table, Region,
								Plan.StagingOffset + MipUpload.ByteOffset);
						}
					}
				};
			});
	}

	// -- Pass 2: `VirtualTexture.PageTableRaster` --ONE pass, one dispatch per dirty mip (VT-03 deepening) -
	if (bHasRaster)
	{
		RecordPageTableRasterPass(RDG, Slot, RasterPlans);
	}

	// -- Pass 3: `VirtualTexture.Bake` --RVT pages produced by a provider, ONE CALL PER LAYER ----
	//
	// VT-10: with the post-scene feature registered the bake is NOT recorded here. It is stashed and recorded
	// by `VirtualTexture.SceneBake`, which the renderer schedules after every `Scene3D` pass -- so a provider
	// that reads this frame's GBuffer sees THIS frame instead of the previous one.
	if (bBakeFeatureRegistered)
	{
		ScenePostBakes = std::move(Bakes);
		for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
		{
			if (TableLive[Index])
			{
				}
		}
		bScenePostPending = true;
	}
	else if (bHasBakes)
	{
		(void)RDG.AddPass("VirtualTexture.Bake",
			[LayerCount, AtlasGraphs, Bakes = std::move(Bakes)](IRDGPassBuilder& Pass) mutable
				-> FRDGExecuteFn
			{
				for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
				{
					if (AtlasGraphs[Layer].IsValid())
					{
						Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::StorageWrite);
					}
				}
				return [LayerCount, AtlasGraphs, Bakes = std::move(Bakes)](const FRDGPassContext& Context)
				{
					std::array<FRHITextureHandle, KVTMaxLayers> Atlases{};
					bool bAnyAtlas = false;
					for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
					{
						Atlases[Layer] = Context.GetRHITexture(AtlasGraphs[Layer]);
						bAnyAtlas     = bAnyAtlas || Atlases[Layer].IsValid();
					}
					if (!bAnyAtlas)
					{
						return;
					}
					for (const FRvtBake& Bake : Bakes)
					{
						if (Bake.Provider == nullptr)
						{
							continue;
						}
						const std::uint32_t Layers =
							(std::max)(1u, (std::min)(Bake.Transform.LayerCount, LayerCount));
						for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
						{
							if (!Atlases[Layer].IsValid())
							{
								continue;
							}
							Bake.Provider->OnBakeVirtualPageLayer(Context.CommandList, Atlases[Layer],
								Layer, Bake.Transform);
						}
					}
				};
			});
	}

	// -- Pass 4: `VirtualTexture.Publish` --leave every pooled texture in `ShaderRead` -----------
	//
	// This runs in BOTH modes, and that is load-bearing: `Setup` leaves the atlas in `TransferDst` and the
	// page tables in `TransferDst`/`StorageWrite`, so without this claim the `Scene3D` materials that sample
	// them would read a layout that is invalid. In deferred mode the post-scene half records a SECOND
	// `Publish` after its bake, which is what restores `ShaderRead` for the NEXT frame's import (exactly the
	// Begin/End asymmetry UE uses: page tables live in Begin, RVT content production in End).
	RecordPublishPass(RDG, AtlasGraphs, TableGraphs, TableLive, LayerCount, bAnyTable);
}

bool FVirtualTextureModule::BuildRasterPlan(FVirtualTextureRecord& Record, std::size_t Slot,
	FTableRasterPlan& OutPlan)
{
	if (!RasterPipeline.IsValid() || Slot >= RasterUpdateBuffers.size()
		|| !RasterUpdateBuffers[Slot].IsValid())
	{
		return false;
	}
	// The per-table slice of the slot's update buffer: `KVTMaxRasterUpdatesPerFrame` records shared evenly,
	// each slice rounded UP to the 256-byte storage-buffer bind alignment.
	constexpr std::size_t KUpdatesPerTable =
		KVTMaxRasterUpdatesPerFrame / static_cast<std::size_t>(KVTMaxVirtualTextures);
	const std::size_t SliceBytes = ((KUpdatesPerTable * sizeof(FVTPageTableGpuUpdate))
		+ KVTRasterBufferAlignment - 1u) & ~(KVTRasterBufferAlignment - 1u);

	// `Textures` is a `std::array`, so pointer arithmetic on `data()` is the O(1) slot lookup. It is spelled
	// this way (rather than `std::distance(Textures.begin(), &Record)`) because the two iterator types are
	// not required to match for a `const&` parameter, and a mismatch is a hard error rather than a fallback.
	const std::size_t TableIndex = static_cast<std::size_t>(&Record - Textures.data());
	OutPlan.StagingOffset = static_cast<std::uint64_t>(TableIndex) * SliceBytes;

	// Sort by mip so each mip is ONE contiguous `[FirstUpdate, FirstUpdate + NumUpdates)` window -- exactly
	// the pair `PageTableUpdate.usf` is driven by. `stable_sort` keeps the coarse-to-fine order the expander
	// produced WITHIN a mip, which is what makes the CPU and GPU results byte-identical.
	std::vector<FVTPageTableUpdateRect> Sorted = Record.PainterRects;
	std::stable_sort(Sorted.begin(), Sorted.end(),
		[](const FVTPageTableUpdateRect& Lhs, const FVTPageTableUpdateRect& Rhs)
		{ return Lhs.MipLevel < Rhs.MipLevel; });

	std::vector<FVTPageTableGpuUpdate> Updates;
	Updates.reserve(Sorted.size());
	for (const FVTPageTableUpdateRect& Rect : Sorted)
	{
		if (Rect.MipLevel >= KVTPageMapMaxLevels)
		{
			return false;
		}
		Updates.push_back(VTPackPageTableGpuUpdate(Rect));
	}
	if (Updates.empty() || Updates.size() > KUpdatesPerTable)
	{
		return false;
	}

	// Fill the per-mip windows.
	OutPlan.FirstUpdate.fill(0u);
	OutPlan.NumUpdates.fill(0u);
	std::size_t Cursor = 0;
	for (std::uint32_t Mip = 0; Mip < KVTPageMapMaxLevels; ++Mip)
	{
		const std::size_t Start = Cursor;
		while (Cursor < Sorted.size() && Sorted[Cursor].MipLevel == Mip)
		{
			++Cursor;
		}
		if (Cursor > Start)
		{
			OutPlan.FirstUpdate[Mip] = static_cast<std::uint32_t>(Start);
			OutPlan.NumUpdates[Mip]  = static_cast<std::uint32_t>(Cursor - Start);
		}
	}
	OutPlan.UpdateCount = static_cast<std::uint32_t>(Updates.size());
	OutPlan.Graph       = FRDGTextureHandle{};

	// A persistently mapped memcpy: the update list is on the device before the pass is even recorded, and
	// nothing in it blocks (`CpuToGpu`), which is what keeps `GetBlockingUploadCount()` flat.
	return RHI->UploadBuffer(RasterUpdateBuffers[Slot],
		std::span<const std::byte>(reinterpret_cast<const std::byte*>(Updates.data()),
			Updates.size() * sizeof(FVTPageTableGpuUpdate)),
		OutPlan.StagingOffset);
}

void FVirtualTextureModule::RecordPageTableRasterPass(IRDGBuilder& RDG, std::size_t Slot,
	std::vector<FTableRasterPlan>& Plans)
{
	if (!bRasterActive || !RasterPipeline.IsValid() || Plans.empty()
		|| Slot >= RasterUpdateBuffers.size())
	{
		return;
	}
	const FRHIBufferHandle Updates = RasterUpdateBuffers[Slot];
	const FRHIComputePipelineHandle Pipeline = RasterPipeline;

	// The counters are computed BEFORE the plans are moved into the pass (a moved-from vector is empty).
	std::uint32_t Dispatches = 0u;
	std::vector<FRDGTextureHandle> Targets;
	Targets.reserve(Plans.size());
	for (const FTableRasterPlan& Plan : Plans)
	{
		for (std::uint32_t Mip = 0; Mip < KVTPageMapMaxLevels; ++Mip)
		{
			if (Plan.NumUpdates[Mip] != 0u)
			{
				++Dispatches;
			}
		}
		if (!Plan.Graph.IsValid())
		{
			continue;
		}
		bool bAlreadyDeclared = false;
		for (const FRDGTextureHandle Declared : Targets)
		{
			if (Declared == Plan.Graph)
			{
				bAlreadyDeclared = true;
				break;
			}
		}
		if (!bAlreadyDeclared)
		{
			Targets.push_back(Plan.Graph);
		}
	}
	++FrameTelemetry.RasterPasses;
	FrameTelemetry.RasterDispatches += Dispatches;

	(void)RDG.AddPass("VirtualTexture.PageTableRaster",
		[Plans = std::move(Plans), Targets = std::move(Targets), Updates,
			Pipeline](IRDGPassBuilder& Pass) mutable -> FRDGExecuteFn
		{
			for (const FRDGTextureHandle Table : Targets)
			{
				// ONE writer declaration per page table, whatever the number of mips inside: this pass is the
				// single "this table is being rewritten" claim the ledger needs, and the count is deduplicated
				// because shared-address-space mode names the same table for several registrations.
				Pass.WriteTexture(Table, ERHITextureState::StorageWrite);
			}
			return [Plans = std::move(Plans), Updates, Pipeline](const FRDGPassContext& Context)
			{
				if (!Pipeline.IsValid() || !Updates.IsValid())
				{
					return;
				}
				IRHICommandList& List = Context.CommandList;
				List.BindComputePipeline(Pipeline);
				for (const FTableRasterPlan& Plan : Plans)
				{
					const FRHITextureHandle Table = Context.GetRHITexture(Plan.Graph);
					if (!Table.IsValid() || Plan.UpdateCount == 0u)
					{
						continue;
					}
					for (std::uint32_t Mip = 0; Mip < KVTPageMapMaxLevels; ++Mip)
					{
						const std::uint32_t Count = Plan.NumUpdates[Mip];
						if (Count == 0u)
						{
							continue;
						}
						// Bindings: `set 0 binding 12` = the update list (slot
						// `KVTPageTableRasterUpdateListSlot`, derived from the generated `VTUpdateList` block),
						// `set 0 binding 20` = THIS mip of the page table (a storage image descriptor can never
						// span mips, which is why the per-mip dispatch exists -- UE's `DrawIndexedPrimitive`
						// loop has the same shape).
						List.BindStorageBuffer(KVTPageTableRasterUpdateListSlot, Updates,
							Plan.StagingOffset
								+ static_cast<std::uint64_t>(Plan.FirstUpdate[Mip])
									* sizeof(FVTPageTableGpuUpdate),
							static_cast<std::uint64_t>(Count) * sizeof(FVTPageTableGpuUpdate));
						List.BindStorageTextureMip(0, Table, Mip);
						// The payload IS the mirrored push block (`FVTPageTableRasterPushConstants`,
						// `offsetof`-pinned against the generated `.block`): a field added there reaches this
						// line as a compile error instead of the kernel reading a word nobody wrote.
						FVTPageTableRasterPushConstants Push{};
						Push.FirstUpdate = Plan.FirstUpdate[Mip];
						Push.NumUpdates  = Count;
						List.PushComputeConstants(Pipeline, 0u, KVTRasterPushBlockBytes, &Push);
						List.Dispatch((Count + 63u) / 64u, 1u, 1u);
					}
				}
			};
		});
}

void FVirtualTextureModule::RecordPublishPass(IRDGBuilder& RDG,
	const std::array<FRDGTextureHandle, KVTMaxLayers>& AtlasGraphs,
	const std::array<FRDGTextureHandle, KVTMaxVirtualTextures>& TableGraphs,
	const std::array<bool, KVTMaxVirtualTextures>& TableLive, std::uint32_t LayerCount, bool bAnyTable)
{
	// This pass records NO commands; it exists for its barriers and, more importantly, for its WRITE claims:
	// the ledger orders every foreign consumer pass (a material sampling the atlas, a debug view of the page
	// table) AFTER it, so a consumer can never sample an image that is still in `TRANSFER_DST_OPTIMAL`, and
	// the next frame's `ImportExternalTexture(..., ShaderRead)` is always telling the truth.
	if (!bAnyTable && !AtlasGraphs[0].IsValid())
	{
		return;
	}
	// VT-13: the shared-address-space mode names ONE table for several registrations, so the barrier list is
	// deduplicated before it reaches the pass.
	std::vector<FRDGTextureHandle> TableTargets;
	TableTargets.reserve(KVTMaxVirtualTextures);
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		if (!TableLive[Index] || !TableGraphs[Index].IsValid())
		{
			continue;
		}
		bool bAlreadyDeclared = false;
		for (const FRDGTextureHandle Declared : TableTargets)
		{
			if (Declared == TableGraphs[Index])
			{
				bAlreadyDeclared = true;
				break;
			}
		}
		if (!bAlreadyDeclared)
		{
			TableTargets.push_back(TableGraphs[Index]);
		}
	}

	(void)RDG.AddPass("VirtualTexture.Publish",
		[AtlasGraphs, TableTargets = std::move(TableTargets),
			LayerCount](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
			{
				if (AtlasGraphs[Layer].IsValid())
				{
					Pass.WriteTexture(AtlasGraphs[Layer], ERHITextureState::ShaderRead);
				}
			}
			for (const FRDGTextureHandle Table : TableTargets)
			{
				Pass.WriteTexture(Table, ERHITextureState::ShaderRead);
			}
			return [](const FRDGPassContext&) {};
		});

	// The NEXT frame's import may now assume `ShaderRead` for every texture this frame published.
	bAtlasInitialized = true;
	for (std::uint32_t Index = 0; Index < KVTMaxVirtualTextures; ++Index)
	{
		if (TableLive[Index])
		{
			Textures[Index].bPageTableInitialized = true;
		}
	}
}

// ========================
// Accessors
// ========================
FRHITextureHandle FVirtualTextureModule::GetPhysicalAtlasTexture(std::uint32_t Layer) const noexcept
{
	return (Layer < KVTMaxLayers) ? AtlasTextures[Layer] : FRHITextureHandle{};
}

EVirtualTexturePhysicalFormatType FVirtualTextureModule::GetLayerPhysicalFormat(
	std::uint32_t Layer) const noexcept
{
	// W2C.4: what the ATLAS IMAGE really is (not what the budget declares), because a consumer picks its
	// sampler and its decoder from this answer. `AtlasPhysicalFormats` was resolved once at `Initialize`
	// through `ResolvePhysicalPoolRhiFormat`, so it already carries the "can this build+device bind the
	// block-compressed format" answer: `Rgba8` unless the layer DECLARED a compressed format AND the device
	// reports `bTextureCompressionBC`.
	return (Layer < KVTMaxLayers) ? AtlasPhysicalFormats[Layer]
								  : EVirtualTexturePhysicalFormatType::Rgba8;
}

FRHITextureHandle FVirtualTextureModule::GetPageTableTexture(FVirtualTextureId Vt) const noexcept
{
	for (const FVirtualTextureRecord& Record : Textures)
	{
		if (Record.bLive && Record.VtId == Vt.Id)
		{
			return Record.PageTable;
		}
	}
	return FRHITextureHandle{};
}

FRHIBufferHandle FVirtualTextureModule::GetFeedbackBuffer(std::size_t Slot) const noexcept
{
	return (Slot < FeedbackBuffers.size()) ? FeedbackBuffers[Slot] : FRHIBufferHandle{};
}

FVirtualTextureStats FVirtualTextureModule::GetStats() const noexcept
{
	return Stats;
}

FVirtualTextureConfig FVirtualTextureModule::GetConfig() const noexcept
{
	return Config;
}

std::uint32_t FVirtualTextureModule::GetFeedbackToken(FVirtualTextureId Vt) const noexcept
{
	// VT-13: this is `noexcept` AND callable from any thread (a consumer packs its token once and caches it),
	// so it reads the snapshot like the other two cross-thread entry points instead of walking `Textures[]`.
	const std::shared_ptr<const FVTRegistrySnapshot> Snapshot = LoadRegistrySnapshot();
	const std::uint32_t Index = Snapshot->Find(Vt.Id);
	if (Index == KInvalidIndex)
	{
		return 0u;
	}
	return PackFeedbackToken(Index, Snapshot->Entries[Index].Generation);
}

bool FVirtualTextureModule::GetPageTableRegionOffset(FVirtualTextureId Vt, std::uint32_t& OutOffsetX,
	std::uint32_t& OutOffsetY) const noexcept
{
	OutOffsetX = 0u;
	OutOffsetY = 0u;
	if (!Vt.IsValid())
	{
		return false;
	}
	const std::uint32_t Index = FindVtIndex(Vt);
	if (Index == KInvalidIndex || SharedSpaceEdge == 0u)
	{
		return false;
	}
	OutOffsetX = Textures[Index].PageTableOriginX;
	OutOffsetY = Textures[Index].PageTableOriginY;
	return true;
}

bool FVirtualTextureModule::SetPageLocked(FVirtualTextureId Vt, std::uint32_t PageX,
	std::uint32_t PageY, std::uint32_t MipLevel, bool bLocked)
{
	if (!bInitialized || !Vt.IsValid())
	{
		return false;
	}
	const std::uint32_t Index = FindVtIndex(Vt);
	if (Index == KInvalidIndex)
	{
		return false;
	}
	FVirtualTextureRecord& Record = Textures[Index];
	const std::uint32_t PageIndex  = PageIndexOf(Record, MipLevel, PageX, PageY);
	if (PageIndex == KInvalidIndex || PageIndex >= Record.Pages.size())
	{
		++FrameTelemetry.LostPages;
		return false;
	}
	FVirtualPage& Page = Record.Pages[PageIndex];
	if (!Page.bResident || Page.Slot >= PhysicalSlots.size())
	{
		// There is nothing to pin yet. Counted rather than silent: a consumer that pins a page before it
		// arrives must find out, or a UI surface keeps flickering for no visible reason.
		++FrameTelemetry.LostPages;
		return false;
	}
	if (Page.bRoot || Page.bLocked == bLocked)
	{
		// A root page is already pinned by construction, and a redundant unlock is not an error.
		return false;
	}
	const bool bOk = bLocked ? Allocator.LockPage(Page.Slot)
							 : Allocator.UnlockPage(Page.Slot, FrameCounter);
	if (!bOk)
	{
		++FrameTelemetry.LostPages;
		return false;
	}
	Page.bLocked = bLocked;
	return true;
}

} // namespace Maho::VirtualTexture

/// The two plugins this DLL cannot come up without. Both are resolved through `GetService<T>()`, never
/// through a `.lib`, so this list is a START ORDER requirement and not a link dependency.
static constexpr const char* KVirtualTextureDependencies[] = { "Render", "RHI", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::VirtualTexture::FVirtualTextureModule, "VirtualTexture",
	KVirtualTextureDependencies)
