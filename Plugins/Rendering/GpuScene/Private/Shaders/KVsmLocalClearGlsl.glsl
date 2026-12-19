#version 450
// UE 5.6.1 VirtualShadowMapPhysicalPageManagement.usf:782-821,869-892.
// Slice 0 is the dynamic/final depth, slice 1 the persistent static cache.
// A cache-hit page is not dirty and is never cleared; a new page is dirty in
// both slices and starts as empty (0) texels.
void main() {
    uint page=vfWorkIndex();
    uint capacity=vlMeta[2];
    if (page>=capacity) return;
    if (uint(vlDepth.length())<2u*capacity*VL_PAGE_WORDS) { vlFault(VL_FAULT_DEPTH); return; }
    uint flags=vlPageMeta[vlPmBase(page)];
    if ((flags&VL_PM_DIRTY_DYNAMIC)!=0u) {
        uint base=page*VL_PAGE_WORDS;
        for (uint i=gl_LocalInvocationID.x;i<VL_PAGE_WORDS;i+=gl_WorkGroupSize.x)
            vlDepth[base+i]=0u;
    }
    if ((flags&VL_PM_DIRTY_STATIC)!=0u) {
        uint base=(capacity+page)*VL_PAGE_WORDS;
        for (uint i=gl_LocalInvocationID.x;i<VL_PAGE_WORDS;i+=gl_WorkGroupSize.x)
            vlDepth[base+i]=0u;
    }
}
