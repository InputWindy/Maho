
// ── The per-dispatch parameters (push constant, 32 B = two uvec4 rows) ────────────────────────────
//
// GENERATED: `Shaders/Blocks/VsmPageAllocPush.block` (`push_constant`, std430, 32 B). For a push constant
// the generated `KVsmPageAllocPushBlockBytes` IS the `VkPushConstantRange::size` all five allocator
// pipelines are created with -- one number, not a `sizeof` that happens to agree.
//@MAHO_UBO_BLOCK@

// ── Set 0 storage buffers: slots 0..6 of IRHI.h's storage-buffer group (bindings 12..18) ──────────
//
// GENERATED, in this order: `VsmPageListsBuffer` (12), `VsmPageMetaBuffer` (13), `VsmPageTableOutBuffer`
// (14), `VsmPageTablePrevBuffer` (15), `VsmRequestFlagsBuffer` (16), `VsmPagesToRasterBuffer` (17) and
// `VsmRasterCountBuffer` (18). ONE declaration each, and `VsmGpuPageAllocatorShaders.h` splices all seven
// into the shared prelude -- so the five kernels cannot declare different slots for the same buffer.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// ══ The four page lists (`VirtualShadowMapPhysicalPageManagement.usf:45-105`) ═════════════════════
//
// List `i` starts at `i * (MaxPhysicalPages + 1)` and its LAST element is the counter, so the counter of
// list `i` sits immediately above its last item and the first item of list `i + 1` sits immediately below
// the counter of list `i + 1` -- which is exactly why a push MUST refuse to write past `MaxPhysicalPages`
// (`:76-86`: "We have to guard against overflow as it will overwrite the counter and potentially into
// other lists").

int VsmPageListStart(uint PageList)
{
  return int(PageList * (U.VsmAllocInfo.x + 1u));
}

int VsmGetPageListItem(uint PageList, int Index)
{
  return VsmPageLists[VsmPageListStart(PageList) + Index];
}

void VsmSetPageListItem(uint PageList, int Index, int Value)
{
  VsmPageLists[VsmPageListStart(PageList) + Index] = Value;
}

int VsmGetPageListCount(uint PageList)
{
  return VsmPageLists[VsmPageListStart(PageList) + int(U.VsmAllocInfo.x)];
}

void VsmSetPageListCount(uint PageList, int NewCount)
{
  VsmPageLists[VsmPageListStart(PageList) + int(U.VsmAllocInfo.x)] = NewCount;
}

/// @brief Appends one physical page to a list and returns `false` when the list was already full.
///
/// UE's `WaveInterlockedAddScalar_` is a wave-scalarised spelling of the same atomic add (all lanes add the
/// same delta, so one scalar atomic serves the wave). GLSL 450 has no such operation and needs none: the
/// semantics are "the counter increases by one per pushed ITEM and the returned value is that item's
/// exclusive slot", which is what `atomicAdd(..., 1)` returns. The overflow guard is not optional.
bool VsmPushPageList(uint PageList, int PhysicalPageIndex)
{
  const int ListStart = VsmPageListStart(PageList);
  const int Offset = atomicAdd(VsmPageLists[ListStart + int(U.VsmAllocInfo.x)], 1);
  if (Offset < int(U.VsmAllocInfo.x))
  {
    VsmPageLists[ListStart + Offset] = PhysicalPageIndex;
    return true;
  }
  return false;
}

/// @brief Pops the LAST element of a list: LIFO, so "the page invalidated most recently" is handed out
///        first (`:36-37`: invalidated pages are appended to the end and allocations come from the end).
/// @return The physical page index, or `VSM_INDEX_NONE` when the list is empty.
int VsmPopPageList(uint PageList)
{
  const int ListStart = VsmPageListStart(PageList);
  int Offset = atomicAdd(VsmPageLists[ListStart + int(U.VsmAllocInfo.x)], -1);
  // The value *after* the decrement is the slot that was popped (`:102-104`).
  --Offset;
  return (Offset < 0) ? VSM_INDEX_NONE : VsmPageLists[ListStart + Offset];
}

// ══ The physical page metadata (`VirtualShadowMapPageAccessCommon.ush:59-67`) ═════════════════════
//
// One record is SIX uints = 24 B, in field order: Flags@0, LastFrame@4, VsmId@8, Mip@12,
// PageAddress.x@16, PageAddress.y@20. Transporting it as a flat uint array (instead of a GLSL struct)
// makes the 24-byte stride arithmetic here rather than a consequence of std430's alignment rules.

struct VsmPhysicalPageMeta
{
  uint  Flags;
  uint  LastFrame;
  uint  VsmId;
  uint  Mip;
  uvec2 PageAddress;
};

VsmPhysicalPageMeta VsmLoadPageMeta(uint PhysicalPageIndex)
{
  const uint Base = PhysicalPageIndex * VSM_PAGE_META_WORDS;
  VsmPhysicalPageMeta Meta;
  Meta.Flags = VsmPageMeta[Base + 0u];
  Meta.LastFrame = VsmPageMeta[Base + 1u];
  Meta.VsmId = VsmPageMeta[Base + 2u];
  Meta.Mip = VsmPageMeta[Base + 3u];
  Meta.PageAddress = uvec2(VsmPageMeta[Base + 4u], VsmPageMeta[Base + 5u]);
  return Meta;
}

void VsmStorePageMeta(uint PhysicalPageIndex, VsmPhysicalPageMeta Meta)
{
  const uint Base = PhysicalPageIndex * VSM_PAGE_META_WORDS;
  VsmPageMeta[Base + 0u] = Meta.Flags;
  VsmPageMeta[Base + 1u] = Meta.LastFrame;
  VsmPageMeta[Base + 2u] = Meta.VsmId;
  VsmPageMeta[Base + 3u] = Meta.Mip;
  VsmPageMeta[Base + 4u] = Meta.PageAddress.x;
  VsmPageMeta[Base + 5u] = Meta.PageAddress.y;
}

// ══ The physical pool grid and the virtual page table (`VirtualShadowMapPageAccessCommon.ush:181-254`,
//    `VsmTypes.h:265-286`) ═══════════════════════════════════════════════════════════════════════════
//
// The pool grid is Maho's, not UE's: UE forces `PhysicalPagesX` to a power of two so the linear <-> 2D
// conversion is a shift (`:206-218`, `PhysicalPageRowShift / RowMask`); Maho's pool is a square
// `ceil(sqrt(pages))` grid (`VsmMath.h`'s `FVsmPhysicalPagePool::Initialize` assigns
// `PageX = Index % Dim`, `PageY = Index / Dim`), so the same conversion is a modulo/divide by `Info.w`.
// Both are the SAME mechanism; only the row width differs, and the row width is a uniform either way.

uvec2 VsmPhysicalPageAddressOf(uint PhysicalPageIndex)
{
  // `Info.w` is the pool grid's page edge and is >= 1 by an Initialize invariant, so no divide guard.
  const uint Dim = U.VsmAllocInfo.w;
  return uvec2(PhysicalPageIndex % Dim, PhysicalPageIndex / Dim);
}

uint VsmPhysicalPageIndexOf(uvec2 PhysicalPageAddress)
{
  return (PhysicalPageAddress.y * U.VsmAllocInfo.w) + PhysicalPageAddress.x;
}

/// @brief The flat page-table index of one virtual page (`VsmCalcPageTableIndex`, `VsmTypes.h:279-286`;
///        the GPU twin of UE's `CalcPageOffset` + `CalcPageTableLevelOffset`, `...PageAccessCommon.ush:124-199`).
uint VsmPageTableIndexOf(uint VsmId, uint Mip, uvec2 PageAddress)
{
  const uint ClampedMip = min(Mip, VSM_MAX_MIP_LEVELS - 1u);
  const uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> ClampedMip, 1u);
  const uvec2 Clamped = min(PageAddress, uvec2(PageDim - 1u));
  return (VsmId * VSM_PAGE_TABLE_ENTRIES_PER_VSM) + VsmLevelPageTableOffset(ClampedMip)
    + (Clamped.y * PageDim) + Clamped.x;
}

/// @brief The inverse: the virtual page a flat page-table entry belongs to.
///
/// `VsmGetLevelPageTableOffset` (`VsmTypes.h:265-274`) accumulates the level sizes in mip order, so the walk
/// below accumulates them the same way and stops at the level that contains `Local`; the entry order inside
/// a level is `PageY * PageDim + PageX` (`VsmCalcPageTableIndex`), so the inverse is one div/mod pair.
void VsmDecodePageTableIndex(uint EntryIndex, out uint VsmId, out uint Mip, out uvec2 PageAddress)
{
  VsmId = EntryIndex / VSM_PAGE_TABLE_ENTRIES_PER_VSM;
  const uint Local = EntryIndex - (VsmId * VSM_PAGE_TABLE_ENTRIES_PER_VSM);

  uint LevelStart = 0u;
  Mip = 0u;
  for (uint Level = 0u; Level < VSM_MAX_MIP_LEVELS; ++Level)
  {
    const uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> Level, 1u);
    const uint LevelEntries = PageDim * PageDim;
    if (Local < (LevelStart + LevelEntries))
    {
      Mip = Level;
      break;
    }
    LevelStart += LevelEntries;
  }

  const uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> Mip, 1u);
  const uint InLevel = Local - LevelStart;
  PageAddress = uvec2(InLevel % PageDim, InLevel / PageDim);
}

/// @brief `ShadowEncodePageTable(PhysicalAddress, bValidForRendering)`
///        (`...PageAccessCommon.ush:242-248`), which is `VsmEncodePageTableEntry`'s
///        "valid for rendering" form (`VsmTypes.h:515-544`) with the cache bit `bAllocated` set.
///
/// The bit fields are the `VSM_PT_*` constants of `KVsmCoreGlsl` -- the same text the sampler and the CPU
/// encoder use -- so no field can move without one of the three disagreeing at compile time.
/// @note Bit 27 (`VSM_PT_FLAG_ALLOCATED`) is Maho's cache-state bit, not UE's: the CPU half sets it for
///       every page it maps, so a page the GPU maps carries it too. The two fields a sampler tests
///       (`[30]` valid-for-rendering and `[31]` any-mip-valid) are exactly UE's.
uint VsmEncodePhysicalPage(uvec2 PhysicalPageAddress, bool bValidForRendering)
{
  uint Packed = VSM_PT_FLAG_ANY_MIP_VALID | VSM_PT_FLAG_ALLOCATED
    | ((PhysicalPageAddress.y & VSM_PT_PHYS_MASK) << VSM_PT_PHYS_Y_SHIFT)
    | (PhysicalPageAddress.x & VSM_PT_PHYS_MASK);
  if (bValidForRendering)
  {
    Packed |= VSM_PT_FLAG_VALID_FOR_RENDER;
  }
  return Packed;
}

/// @brief Appends one page to `PagesToRaster`, the 1D list M4-C's work-item pass consumes.
///
/// A physical page is emitted at most once per frame (a page is either retained by the cross-frame pass or
/// newly allocated by the last pass, never both), so the list can never exceed `MaxPhysicalPages` entries;
/// the guard is the same "do not write past your list" discipline UE applies to `PushPhysicalPageList`, and
/// it is what keeps a bad frame from scribbling outside the buffer instead of merely dropping an entry.
///
/// The word itself is packed by `VsmEncodePageToRaster` — the generated twin of the host's encoder in
/// `VsmPageRasterPacking.h` — never by a mask/shift expression written here, so the writer and the reader
/// (M4-C's `VsmDecodePageToRaster`) cannot disagree about a bit.
void VsmEmitPageToRaster(uint VsmId, uint Mip, uvec2 PageAddress)
{
  const uint Slot = atomicAdd(VsmRasterCount[0], 1u);
  if (Slot < U.VsmAllocInfo.x)
  {
    VsmPagesToRaster[Slot] = VsmEncodePageToRaster(VsmId, Mip, PageAddress.x, PageAddress.y);
  }
}

// ══ The single-group exclusive prefix sum (`ThreadGroupPrefixSum.ush:30-68`, int/uint overload) ═════
//
// A faithful port of UE's double-buffered Hillis-Steele scan: `Step` doubles from 1 to group/2, each thread
// either copies its own value (index < Step) or adds the value `Step` lanes below it, and the buffers swap.
// The group sum is the last lane's inclusive result; the EXCLUSIVE prefix is the lane below the caller's.
//
// Two rules that must not change: every invocation of the group must reach every `barrier()` (the loop bound
// is uniform, the `if` is not, and the barrier is OUTSIDE the `if`), and the workspace must be re-read only
// after the trailing barrier -- that is what makes the next iteration's first store safe.

shared uint VsmPrefixSumWorkspace[2][VSM_PAGE_PACK_GROUP_SIZE];

uint VsmThreadGroupPrefixSum(uint Value, uint GroupThreadIndex, out uint GroupSum)
{
  uint Curr = 0u;
  VsmPrefixSumWorkspace[Curr][GroupThreadIndex] = Value;
  barrier();
  for (uint Step = 1u; Step <= (VSM_PAGE_PACK_GROUP_SIZE / 2u); Step *= 2u)
  {
    const uint Next = 1u - Curr;
    if (GroupThreadIndex < Step)
    {
      VsmPrefixSumWorkspace[Next][GroupThreadIndex] = VsmPrefixSumWorkspace[Curr][GroupThreadIndex];
    }
    else
    {
      VsmPrefixSumWorkspace[Next][GroupThreadIndex] = VsmPrefixSumWorkspace[Curr][GroupThreadIndex]
        + VsmPrefixSumWorkspace[Curr][GroupThreadIndex - Step];
    }
    Curr = Next;
    barrier();
  }
  GroupSum = VsmPrefixSumWorkspace[Curr][VSM_PAGE_PACK_GROUP_SIZE - 1u];
  return (GroupThreadIndex == 0u) ? 0u : VsmPrefixSumWorkspace[Curr][GroupThreadIndex - 1u];
}
