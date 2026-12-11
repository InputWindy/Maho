
void main()
{
  const uint GroupIndex = gl_LocalInvocationIndex;
  const int MaxPages = int(U.VsmAllocInfo.x);
  int TotalCount = 0;

  // Must be a uniform loop: every lane reaches every barrier (`:626-627`).
  for (int GroupStart = 0; GroupStart < MaxPages; GroupStart += int(VSM_PAGE_PACK_GROUP_SIZE))
  {
    const int ListIndex = GroupStart + int(GroupIndex);
    const int PhysicalPageIndex = (ListIndex < MaxPages)
      ? VsmGetPageListItem(VSM_PAGE_LIST_LRU, ListIndex)
      : VSM_INDEX_NONE;
    const bool bListItemValid = (PhysicalPageIndex != VSM_INDEX_NONE);
    const uint SumValue = bListItemValid ? 1u : 0u;

    // NOTE: cannot be under any divergent branching (`:638`).
    uint GroupCount = 0u;
    const uint Offset = VsmThreadGroupPrefixSum(SumValue, GroupIndex, GroupCount);

    if (bListItemValid)
    {
      VsmSetPageListItem(VSM_PAGE_LIST_AVAILABLE, TotalCount + int(Offset), PhysicalPageIndex);
    }
    TotalCount += int(GroupCount);

    // Redundant with the trailing barrier inside the prefix sum, and kept for the same reason UE keeps it:
    // the next iteration overwrites the workspace the previous one's stores read (`:648-650`).
    barrier();
  }

  if (GroupIndex == 0u)
  {
    VsmSetPageListCount(VSM_PAGE_LIST_AVAILABLE, TotalCount);
  }
}
