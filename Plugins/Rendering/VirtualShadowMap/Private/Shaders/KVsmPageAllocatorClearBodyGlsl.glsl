
void main()
{
  const uint Index = gl_GlobalInvocationID.x;
  if (Index < U.VsmAllocInfo.y)
  {
    VsmPageTableOut[Index] = 0u;
  }

  // Thread 0 owns the frame's bookkeeping, exactly like `InitPageRectBounds`'s `Index.x == 0` block.
  if (Index == 0u)
  {
    // The LRU list starts "full": it is the whole pool before the cross-frame pass punches holes in it.
    VsmSetPageListCount(VSM_PAGE_LIST_LRU, int(U.VsmAllocInfo.x));
    // These start empty and are appended to as pages leave the LRU list.
    VsmSetPageListCount(VSM_PAGE_LIST_AVAILABLE, 0);
    VsmSetPageListCount(VSM_PAGE_LIST_EMPTY, 0);
    VsmSetPageListCount(VSM_PAGE_LIST_REQUESTED, 0);
    // The raster list's cursor. It is cleared HERE rather than through `FillBuffer` so every buffer this
    // allocator touches needs the same single usage bit (`Storage`), with no `TransferDst` requirement.
    VsmRasterCount[0] = 0u;
  }
}
