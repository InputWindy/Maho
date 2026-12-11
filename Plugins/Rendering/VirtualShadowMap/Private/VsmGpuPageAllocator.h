/// @file
/// @brief M4-B — the GPU four-list physical-page allocator: the page table is rebuilt ON THE GPU, in one
///        frame, from this frame's page-request flags, and the frame's "pages to raster" comes out as a
///        1D list the page-work-item pass (M4-C) consumes without a readback.
///
/// Why this class exists at all: the CPU half (`FVsmPhysicalPagePool` in `VsmMath.h`) allocates pages from
/// whatever the CPU's marking reference produced, which is one frame behind the GPU. The moment page
/// MARKING becomes a GPU kernel (M4-A) the allocation has to move to the GPU too, or the page table lags the
/// request flags by a frame — and a lagging page table is exactly the shape "a page was marked but never
/// mapped", i.e. the hard-edged square of missing shadow. So marking and allocation are one chain, and this
/// class is its second link.
///
/// The mechanism is UE 5.6's `FVirtualShadowMapArray::BuildPageAllocations`
/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1804-2575`) reduced
/// to the five passes this stage owns, with the source line of every formula quoted next to it:
///
/// | # | pass | UE kernel | UE C++ site |
/// |---|------|-----------|-------------|
/// | 1 | clear the page table + reset the four list counters | `ClearPageTableCS` (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:574-579`), counters at `:134-143` | `:2328-2337` |
/// | 2 | cross-frame match: a page still requested this frame is REUSED | `UpdatePhysicalPages` (`:226-415`) | `:2339-2392` |
/// | 3 | prefix-sum compaction of the LRU holes into AVAILABLE | `PackAvailablePages` (`:616-658`) | `:2394-2412` |
/// | 4 | `EMPTY -> AVAILABLE`, then `AVAILABLE -> REQUESTED` (two passes each) | `AppendPhysicalPageLists` (`:667-735`) | `:2412`, `:2567` |
/// | 5 | the un-mapped request pages pop a free page and become mapped | `AllocateNewPageMappings` (`:417-477`) | `:2414-2433` |
///
/// The frozen value contract, each clause load-bearing:
///
///   1. **Four page lists, `int32[4 * (MaxPhysicalPages + 1)]`.** List `i` occupies
///      `[i*(N+1), i*(N+1)+N]` and its LAST element is the counter
///      (`...PhysicalPageManagement.usf:29-43, 45-69`). Both `push` and `pop` are LIFO stack operations on
///      one counter, and `push` MUST guard `Offset < MaxPhysicalPages` or an overflow writes over the
///      counter and then into the neighbouring list — which is how a pool silently loses pages forever
///      (`:71-87`).
///
///   2. **One 24-byte metadata record per physical page** — `Flags, LastFrame, VSMId, Mip, PageAddr.xy`
///      (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:59-67`, byte layout
///      `[推导]` from the field order). It is the ONLY cross-frame state: it is what lets pass 2 ask "the
///      page at slot `i` claims to be virtual page `(VsmId, Mip, PageXY)` — is that page requested again?".
///
///   3. **The page table keeps its existing 32-bit encoding.** `[0:9] x`, `[10:19] y`, `[20:25] LODOffset`,
///      `[30] valid-for-rendering`, `[31] any-mip-valid` (`...PageAccessCommon.ush:221-254`), which is
///      exactly `VsmEncodePageTableEntry` in `VsmTypes.h` — the GPU twin is
///      `VsmEncodePhysicalPage` in `VsmGpuPageAllocatorShaders.h`, built from the SAME GLSL constants
///      (`VSM_PT_*` in `VsmShaders.h`), so a bit-field drift is impossible without breaking one of the two.
///
///   4. **No page-age tolerance.** UE keeps a page alive for `MaxPageAgeSinceLastRequest` frames
///      (`:276-282`), which is O11/optional in the M4 plan and not part of this stage. Consequence, and the
///      reason it is a simplification of the POLICY and not of the MECHANISM: every physical page is either
///      requested this frame (pushed to `REQUESTED`) or invalidated (pushed to `EMPTY`), so the LRU list
///      carries no non-hole survivors and `PackAvailablePages` compacts zero entries. Turning O11 on later
///      changes ONE thing — what pass 2 writes into LRU slot `k` — and leaves passes 3/4 byte-identical,
///      because the pack/append kernels are already the general form.
///
///   5. **`PagesToRaster` is the M4-C contract.** One packed `uint` per page that must be rastered this
///      frame, `(VsmId, Mip, PageX, PageY)` in the bit fields of `VsmPageRasterPacking.h` (the header both
///      stages share, included below), plus `RasterCount` (one `uint`, the atomic cursor). A page that is
///      mapped and uncached has to be RE-rastered every frame it is requested (UE's `SelectPagesToInitializeCS`
///      rejects only `fullyCached` pages, `...PhysicalPageManagement.usf:781-821`), so both the retained path
///      (pass 2) and the new-allocation path (pass 5) emit into it, each page exactly once.
///
/// Resource ownership: `Initialize` creates a PERSISTENT buffer set sized from `Config` (page table, previous
/// page table, page lists, page metadata, raster list, raster counter) plus the five compute pipelines.
/// `Record` uses `Desc`'s handle for each role when it is valid and the owned buffer otherwise, so a host may
/// own every buffer (and keep its own cross-frame state) or own none. `PageTable` and `PageTablePrev` are
/// supplied as a PAIR or not at all: they must be two different buffers (`PageTable` is cleared at the head of
/// the frame, and clearing the previous table would destroy the witness the cross-frame pass corroborates the
/// retained mappings against), and a host that owns one must own the other. On the owned pair the allocator
/// mirrors this frame's table into the previous one itself, before the clear, so the reuse path works with no
/// host bookkeeping at all; a host-supplied pair is the host's to mirror, because the RHI offers no way to
/// check that a foreign buffer carries `TransferSrc` / `TransferDst`.
///
/// `RequestFlags` is the CALLER's alone: this stage never writes or clears it. It is M4-A's output for the
/// CURRENT frame, and a request list that was not re-produced leaves pages alive that nothing asked for — the
/// failure reads as a pool that fills with garbage pages, not as a missing-shadow artefact, so the ownership
/// is stated here rather than assumed.
///
/// First-frame state: `PageMeta` must be ALL ZERO before the first `Record` — a page whose metadata is zero
/// is "free", and every field of a zero record is the "no page here" value. `PageTablePrev` must be all zero
/// too ("nothing was mapped", which is the truth before the first allocation): `Initialize` uploads that zero
/// state into the buffers it owns and the owned pair is mirrored automatically from then on, so a host that
/// supplies its own pair only has to zero it once and mirror it before every later `Record`.
///
/// @note This header names NO Vulkan / Win32 type: `FRHIBufferHandle` / `IRHI` / `IRHICommandList` are the
///       header-only `RHI.Interfaces` value types, and `IRenderService` is a forward declaration (the `.cpp`
///       includes `Render/IRender.h`). `VirtualShadowMap.dll` therefore still imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll`.
#pragma once

#include <RHI/IRHI.h>
#include <VirtualShadowMap/VsmPageRasterPacking.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <cstdint>

namespace Maho
{

/// @brief The four page lists (`...PhysicalPageManagement.usf:34-43`).
///
/// List `i` starts at `i * (MaxPhysicalPages + 1)`; element `MaxPhysicalPages` of each list is its counter.
inline constexpr std::uint32_t KVsmPageListLru       = 0u; ///< available pages, in LRU order (input to pack)
inline constexpr std::uint32_t KVsmPageListAvailable = 1u; ///< compacted available list; allocations pop the tail
inline constexpr std::uint32_t KVsmPageListEmpty     = 2u; ///< pages invalidated this frame, awaiting re-append
inline constexpr std::uint32_t KVsmPageListRequested = 3u; ///< pages used this frame; NOT allocatable
inline constexpr std::uint32_t KVsmPageListCount     = 4u; ///< number of lists (`PHYSICAL_PAGE_LIST_COUNT`)

/// @brief `uint32` words of one physical-page metadata record (`24 B / 4`).
///
/// `FPhysicalPageMetaData` (`...PageAccessCommon.ush:59-67`) is one `uint` per field plus a `uint2`
/// page address: `Flags@0`, `LastRequestedSceneFrameNumber@4`, `VirtualShadowMapId@8`, `MipLevel@12`,
/// `PageAddress.x@16`, `PageAddress.y@20`. Maho transports it as a flat `uint` array rather than a GLSL
/// struct so its 24-byte stride is a property of the arithmetic here instead of of `std430` alignment rules.
inline constexpr std::uint32_t KVsmPhysicalPageMetaWords = 6u;

// ── The `PagesToRaster` entry: `(VsmId, Mip, PageX, PageY)` in one `uint` ──────────────────────
//
// The M4-C contract, and it is NOT declared here: the layout, `VsmEncodePageToRaster` /
// `VsmDecodePageToRaster` and their GLSL twin live in the ONE header that owns them,
// `Public/VirtualShadowMap/VsmPageRasterPacking.h`, which this file includes. M4-B writes the word and
// M4-C reads it, so a second local spelling would be a second truth about the same bits — the G2 gap this
// header used to be one half of. The allocator therefore uses the shared constants
// (`KVsmRasterVsmIdMask` in the config check below) and the shared encoder, and its GLSL prelude
// (`VsmGpuPageAllocatorShaders.h`) concatenates the generated fragment instead of restating `VSM_RASTER_*`.

static_assert(KVsmPhysicalPageMetaWords * 4u == 24u,
	"one physical-page metadata record is 24 B (FPhysicalPageMetaData, PageAccessCommon.ush:59-67)");
static_assert(KVsmPageListCount == 4u, "the allocator is specified as LRU / AVAILABLE / EMPTY / REQUESTED");

class IRenderService;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frozen contract (M4 execution plan §1.2 — declared verbatim, not to be renamed or reordered)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The allocator's fixed sizes, resolved once at `Initialize`.
struct FVsmGpuPageAllocatorConfig
{
	/// @brief Pages in the physical pool (UE's `r.Shadow.Virtual.MaxPhysicalPages` default).
	///
	/// It MUST equal the pool's real page count: a physical page index becomes a pool address by the pool
	/// grid's own arithmetic (`PhysX = Index % PoolDimPages`, `PhysY = Index / PoolDimPages`,
	/// `VsmMath.h`'s `FVsmPhysicalPagePool::Initialize`), so a larger value here would encode addresses
	/// outside the pool and a smaller one would leave the last pages unusable.
	std::uint32_t MaxPhysicalPages = 2048;  // UE r.Shadow.Virtual.MaxPhysicalPages 默认

	/// @brief Entries in the page table (`VsmCount * KVsmPageTableEntriesPerVsm`).
	///
	/// It must be an exact multiple of `KVsmPageTableEntriesPerVsm` (21 845): the flat index of a page is
	/// `VsmIndex * KVsmPageTableEntriesPerVsm + VsmGetLevelPageTableOffset(Mip) + PageY * PageDim + PageX`
	/// (`VsmTypes.h:279-286`), and an entry that does not fall on that lattice cannot be attributed to a
	/// virtual shadow map at all. `Initialize` refuses a ragged value instead of rounding it.
	std::uint32_t PageTableEntries = 0;
};

/// @brief One frame's buffers. Every handle may be left invalid to use the buffer `Initialize` created.
struct FVsmGpuPageAllocatorDesc
{
	FRHIBufferHandle RequestFlags{};   // 输入（M4-A 产出）
	FRHIBufferHandle PageTable{};      // 输出（就地重建，UE: 每帧清 0 再写）
	FRHIBufferHandle PageTablePrev{};  // 输入：上一帧页表（跨帧缓存匹配）
	FRHIBufferHandle PageLists{};      // 4 * (MaxPhysicalPages + 1) int32
	FRHIBufferHandle PageMeta{};       // MaxPhysicalPages * 24 B
	FRHIBufferHandle PagesToRaster{};  // 输出：(VSMId, Mip, PageX, PageY) 打包 uint
	FRHIBufferHandle RasterCount{};    // 输出：1 * uint
	std::uint32_t    FrameIndex = 0;
};

/// @brief The GPU page allocator: five compute passes, one frame, four lists.
class FVsmGpuPageAllocator
{
public:
	/// @brief Creates the five compute pipelines and the persistent buffer set, all sized from `Config`.
	///
	/// A second call while initialized is refused (it would leak the first set).
	/// @return `false` on a rejected config, a failed GLSL -> SPIR-V compile, a failed pipeline creation or a
	///         failed buffer creation — in which case everything created so far has already been released.
	bool Initialize(IRHI& Rhi, IRenderService& Render, const FVsmGpuPageAllocatorConfig& Config);

	/// @brief Destroys every pipeline and buffer this object created. Idempotent; safe on a partial init.
	void Release(IRHI& Rhi);

	/// @brief Records the frame's allocation into `List` (non-blocking: no `WaitIdle`, no readback).
	///
	/// The dispatch order is UE's (`BuildPageAllocations`'s stages 9, 10, 11, 12 and 14) and is a hard
	/// ordering constraint, not a preference: the page table is cleared before anything writes it, the
	/// LRU holes are packed before `EMPTY` is appended, and the new mappings are popped after that append —
	/// allocating before the pack would hand out a page the pack is about to re-list.
	///
	/// @return `false` when the allocator is not initialized, when `RequestFlags` is invalid, or when the
	///         resolved `PageTable` / `PageTablePrev` are the same buffer (the clear would destroy the
	///         cross-frame witness). A pool that runs dry is NOT a failure: it is the legal "some requested
	///         pages got no physical backing this frame" state UE reports through its own feedback channel
	///         (`...PhysicalPageManagement.usf:1261-1274`), and the pages that did get one are still
	///         correct and still listed in `PagesToRaster`.
	bool Record(IRHI& Rhi, IRHICommandList& List, const FVsmGpuPageAllocatorDesc& Desc);

	/// @brief `true` when `Initialize` completed and no `Release` has run since.
	///
	/// @note Why the ACCESSOR and not a module-side `bool bPageAllocatorReady`: the other two stage classes
	///       of this same serial chain already publish exactly this query — `FVsmGpuPageMarker.h:217` and
	///       `FVsmGpuPageWorkItems.h:343` — and `FVirtualShadowMapModule::RecordGpuPageMarking`
	///       (`VirtualShadowMapModule.cpp:2725`) and `.../RecordGpuPageWorkItems` (`:2887`) already branch on
	///       it. The allocator was the ONE stage whose public face forgot it, so a module-side shadow flag
	///       would be a SECOND truth about a state this object already owns: the two can only disagree
	///       (e.g. a failed `Initialize` after a successful one leaves the flag stale), and the disagreement
	///       surfaces as "recorded into a dead chain" rather than as a compile error. Completing the
	///       contract here keeps all three stages queryable the same way and cannot drift. It adds no
	///       behaviour: `bInitialized` is already the gate `Record` itself uses (`VsmGpuPageAllocator.cpp:326`).
	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return bInitialized;
	}

private:
	FVsmGpuPageAllocatorConfig Config{};

	/// @brief `ceil(sqrt(MaxPhysicalPages))` — the pool grid's page edge (`VsmMath.h`'s `ComputeDim`).
	std::uint32_t PoolDimPages = 0u;

	/// @brief `PageTableEntries / KVsmPageTableEntriesPerVsm` (the virtual shadow maps the table covers).
	std::uint32_t VsmCount = 0u;

	FRHIComputePipelineHandle ClearPageTablePipeline{};
	FRHIComputePipelineHandle UpdatePhysicalPagesPipeline{};
	FRHIComputePipelineHandle PackAvailablePagesPipeline{};
	FRHIComputePipelineHandle AppendPhysicalPageListsPipeline{};
	FRHIComputePipelineHandle AllocateNewPageMappingsPipeline{};

	FRHIBufferHandle PageTableBuffer{};
	FRHIBufferHandle PageTablePrevBuffer{};
	FRHIBufferHandle PageListsBuffer{};
	FRHIBufferHandle PageMetaBuffer{};
	FRHIBufferHandle PagesToRasterBuffer{};
	FRHIBufferHandle RasterCountBuffer{};

	bool bInitialized = false;
};

} // namespace Maho