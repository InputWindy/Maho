#version 450
// VirtualShadowMapPhysicalPageManagement.usf:782-821,869-892.
// In the uncached path all physical pages [0, allocated) are dirty.
void main() {
    uint page=vfWorkIndex();
    if (page>=vMeta[7] || page>=vMeta[2]) return;
    for (uint i=gl_LocalInvocationID.x;i<VS_AREA;i+=gl_WorkGroupSize.x)
        vDepth[page*VS_AREA+i]=0u;
}
