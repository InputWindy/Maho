
void main()
{
  const uint EntryIndex = gl_GlobalInvocationID.x;
  if (EntryIndex >= U.VsmAllocInfo.y)
  {
    return;
  }

  const uint RequestFlags = VsmRequestFlags[EntryIndex];
  if (RequestFlags == 0u)
  {
    return;
  }
  if ((VsmPageTableOut[EntryIndex] & VSM_PT_FLAG_ANY_MIP_VALID) != 0u)
  {
    // Already mapped this frame by the cross-frame pass: `AllocateNewPageMappings`'s own
    // "See if we already hooked this up to a mapped page" test (`:421-425`), evaluated against the page
    // table (a non-zero entry IS the mapping) instead of UE's separate page-flags table.
    return;
  }

  uint VsmId = 0u;
  uint Mip = 0u;
  uvec2 PageAddress = uvec2(0u);
  VsmDecodePageTableIndex(EntryIndex, VsmId, Mip, PageAddress);

  const int PhysicalPageIndex = VsmPopPageList(VSM_PAGE_LIST_AVAILABLE);
  if (PhysicalPageIndex < 0)
  {
    return;
  }

  const uint PhysIndex = uint(PhysicalPageIndex);
  const uvec2 PhysAddress = VsmPhysicalPageAddressOf(PhysIndex);
  VsmPushPageList(VSM_PAGE_LIST_REQUESTED, PhysicalPageIndex);

  // Unmap the previous occupant BEFORE writing the new mapping (`:439-449`). It provably cannot be
  // `EntryIndex`: a page whose metadata is non-zero had its entry written by the cross-frame pass this
  // frame, and this thread returned early for such an entry above.
  //
  // @note With no page-age tolerance (O11 not implemented) this branch is DORMANT: a page can only reach
  //       `AVAILABLE` by being invalidated, and invalidation zeroes its metadata first, so `Flags` is
  //       always 0 here. It is written now because it is the only correct general form: the moment O11
  //       keeps a cached-but-unrequested page alive, such a page IS in `AVAILABLE` with non-zero metadata
  //       (it survives `PackAvailablePages` instead of `EMPTY`), and a page handed out of that state must
  //       first lose its old virtual address. Omitting it would make O11 a data-corruption bug rather than
  //       a predicate change.
  VsmPhysicalPageMeta PrevMeta = VsmLoadPageMeta(PhysIndex);
  if (PrevMeta.Flags != 0u)
  {
    const uint PrevEntryIndex = VsmPageTableIndexOf(PrevMeta.VsmId, PrevMeta.Mip, PrevMeta.PageAddress);
    if (PrevEntryIndex < U.VsmAllocInfo.y)
    {
      VsmPageTableOut[PrevEntryIndex] = 0u;
    }
  }

  const uint Flags = VSM_PAGE_FLAG_ALLOCATED | VSM_PAGE_FLAG_DYNAMIC_UNCACHED
    | VSM_PAGE_FLAG_STATIC_UNCACHED | (RequestFlags & VSM_PAGE_FLAG_DETAIL_GEOMETRY);

  // Always valid for rendering: a freshly allocated page has no content yet, which is precisely why it
  // must be rastered this frame.
  VsmPageTableOut[EntryIndex] = VsmEncodePhysicalPage(PhysAddress, true);

  VsmPhysicalPageMeta Meta;
  Meta.Flags = Flags;
  Meta.LastFrame = U.VsmAllocInfo.z;
  Meta.VsmId = VsmId;
  Meta.Mip = Mip;
  Meta.PageAddress = PageAddress;
  VsmStorePageMeta(PhysIndex, Meta);

  VsmEmitPageToRaster(VsmId, Mip, PageAddress);
}
