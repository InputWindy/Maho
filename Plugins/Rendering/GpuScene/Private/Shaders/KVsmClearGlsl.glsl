#version 450
// UE VirtualShadowMapPhysicalPageManagement.usf:782-821,869-892.
// Only physical pages whose mapping was rebuilt this frame are cleared.
// Cached pages are never touched.
void main() {
    uint page=vfWorkIndex();
    if (vMeta[52u]==0u || page>=vMeta[2u]) return;
    if ((vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*page]&VS_PM_DIRTY)==0u) return;
    for (uint i=gl_LocalInvocationID.x;i<VS_AREA;i+=gl_WorkGroupSize.x)
        vDepth[page*VS_AREA+i]=0u;
}
