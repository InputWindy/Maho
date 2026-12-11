
void main()
{
  const uint PhysicalPageIndex = gl_GlobalInvocationID.x;
  if (PhysicalPageIndex >= U.VsmAllocInfo.x)
  {
    return;
  }

  VsmPhysicalPageMeta Meta = VsmLoadPageMeta(PhysicalPageIndex);
  uint NextFlags = 0u;
  bool bRemovedFromLru = false;

  // `VsmCount = PageTableEntries / KVsmPageTableEntriesPerVsm`, the exact division `Initialize` validated.
  // The bound is load-bearing: a metadata record whose `VsmId` fell outside the table (a host that reused a
  // metadata buffer, a hand-written record) would make `VsmId * ENTRIES_PER_VSM` wrap and name a DIFFERENT
  // virtual page's entry; rejecting it here keeps a corrupt record a dropped page instead of a wrong shadow.
  const uint VsmCount = U.VsmAllocInfo.y / VSM_PAGE_TABLE_ENTRIES_PER_VSM;

  if (Meta.Flags != 0u && Meta.VsmId < VsmCount)
  {
    const uint EntryIndex = VsmPageTableIndexOf(Meta.VsmId, Meta.Mip, Meta.PageAddress);
    if (EntryIndex < U.VsmAllocInfo.y)
    {
      const uint PrevEntry = VsmPageTablePrev[EntryIndex];
      const uvec2 PrevAddress = uvec2(PrevEntry & VSM_PT_PHYS_MASK,
        (PrevEntry >> VSM_PT_PHYS_Y_SHIFT) & VSM_PT_PHYS_MASK);
      const bool bMappingCorroborated = ((PrevEntry & VSM_PT_FLAG_ANY_MIP_VALID) != 0u)
        && (VsmPhysicalPageIndexOf(PrevAddress) == PhysicalPageIndex);
      // `RequestFlags != 0` is UE's test verbatim (`:274`), not a single-bit test: a page is requested iff
      // page marking wrote ANY flag there.
      const uint RequestFlags = VsmRequestFlags[EntryIndex];

      if (bMappingCorroborated && (RequestFlags != 0u))
      {
        // A requested page is always re-rendered: there is no static cache in this stage, so both uncached
        // bits are set and the request's own detail-geometry bit is carried through -- the same recipe
        // `AllocateNewPageMappings` uses (`:452`) and UE's `NextPageFlags` reduces to (`:308-332, 371`).
        NextFlags = VSM_PAGE_FLAG_ALLOCATED | VSM_PAGE_FLAG_DYNAMIC_UNCACHED
          | VSM_PAGE_FLAG_STATIC_UNCACHED | (RequestFlags & VSM_PAGE_FLAG_DETAIL_GEOMETRY);
        Meta.Flags = NextFlags;
        Meta.LastFrame = U.VsmAllocInfo.z;
        VsmPageTableOut[EntryIndex] = VsmEncodePhysicalPage(PrevAddress, true);
        VsmPushPageList(VSM_PAGE_LIST_REQUESTED, int(PhysicalPageIndex));
        bRemovedFromLru = true;
        VsmEmitPageToRaster(Meta.VsmId, Meta.Mip, Meta.PageAddress);
      }
    }
  }

  if (NextFlags == 0u)
  {
    // "Only need to zero out flags for it to be considered invalid" (`:215-219`): the mapping fields stay
    // for diagnostics, and the page joins the free list for this frame's allocations.
    Meta.Flags = 0u;
    VsmPushPageList(VSM_PAGE_LIST_EMPTY, int(PhysicalPageIndex));
    bRemovedFromLru = true;
  }

  VsmStorePageMeta(PhysicalPageIndex, Meta);
  // Write the LRU list while maintaining order, marking whatever left it as INDEX_NONE (`:413-414`).
  VsmSetPageListItem(VSM_PAGE_LIST_LRU, int(PhysicalPageIndex),
    bRemovedFromLru ? VSM_INDEX_NONE : int(PhysicalPageIndex));
}
