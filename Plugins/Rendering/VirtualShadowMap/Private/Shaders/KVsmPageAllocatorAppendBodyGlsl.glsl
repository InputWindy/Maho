
void main()
{
  const uint ThreadId = gl_GlobalInvocationID.x;
  const bool bEmptyToAvailable = (U.VsmAllocMode.x != 0u);
  // Only two variants exist: EMPTY -> AVAILABLE and AVAILABLE -> REQUESTED (`:671-672`).
  const uint InputList = bEmptyToAvailable ? VSM_PAGE_LIST_EMPTY : VSM_PAGE_LIST_AVAILABLE;
  const uint OutputList = bEmptyToAvailable ? VSM_PAGE_LIST_AVAILABLE : VSM_PAGE_LIST_REQUESTED;

  const int MaxPages = int(U.VsmAllocInfo.x);
  const int InputCount = VsmGetPageListCount(InputList);
  const int OutputCount = VsmGetPageListCount(OutputList);
  const int CopyCount = max(0, min(InputCount, MaxPages - OutputCount));

  if (U.VsmAllocMode.y != 0u)
  {
    // The counts pass (after the copy pass): one thread moves both counters.
    if (ThreadId == 0u)
    {
      VsmSetPageListCount(OutputList, OutputCount + CopyCount);
      VsmSetPageListCount(InputList, 0);
    }
    return;
  }

  // The copy pass: order-preserving, which is what makes the AVAILABLE tail the most recently
  // invalidated pages.
  if (int(ThreadId) < CopyCount)
  {
    VsmSetPageListItem(OutputList, OutputCount + int(ThreadId),
      VsmGetPageListItem(InputList, int(ThreadId)));
  }
}
