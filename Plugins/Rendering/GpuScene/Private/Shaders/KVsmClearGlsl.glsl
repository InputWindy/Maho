#version 450
// UE VirtualShadowMapPhysicalPageManagement.usf:782-821,869-892.
// Only physical pages whose mapping was rebuilt this frame are cleared.
// Cached pages are never touched. Slice 1 is the persistent static cache and
// is cleared only when the static layer is invalidated; slice 0 holds the
// dynamic/merged depth and is cleared for every dirty dynamic page.
void main() {
    uint page=vfWorkIndex();
    if (vMeta[57u]==0u || page>=vMeta[2u]) return;
    const uint flags=vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*page];
    const bool dirtyDynamic=(flags&VS_PM_DIRTY_DYNAMIC)!=0u;
    const bool dirtyStatic=(flags&VS_PM_DIRTY_STATIC)!=0u;
    if (!dirtyDynamic && !dirtyStatic) return;
    const uint capacity=vMeta[2u];
    if (dirtyDynamic)
        for (uint i=gl_LocalInvocationID.x;i<VS_AREA;i+=gl_WorkGroupSize.x)
            vDepth[page*VS_AREA+i]=0u;
    if (dirtyStatic)
        for (uint i=gl_LocalInvocationID.x;i<VS_AREA;i+=gl_WorkGroupSize.x)
            vDepth[(capacity+page)*VS_AREA+i]=0u;
}
