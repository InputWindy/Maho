#version 450
// UE MergePhysicalPixel / FMergeStaticPhysicalPagesIndirectCS
// (VirtualShadowMapPhysicalPageManagement.usf:740-747,782-930).
// Local key is positive inverse depth, so max selects the closest occluder.
void main() {
    uint page=vfWorkIndex();
    uint capacity=vlMeta[2];
    if (page>=capacity) return;
    if (uint(vlDepth.length())<2u*capacity*VL_PAGE_WORDS) { vlFault(VL_FAULT_DEPTH); return; }
    uint flags=vlPageMeta[vlPmBase(page)];
    if ((flags&VL_PM_DIRTY_DYNAMIC)==0u) return;
    uint dynamicBase=page*VL_PAGE_WORDS;
    uint staticBase=(capacity+page)*VL_PAGE_WORDS;
    for (uint i=gl_LocalInvocationID.x;i<VL_PAGE_WORDS;i+=gl_WorkGroupSize.x)
        vlDepth[dynamicBase+i]=max(vlDepth[dynamicBase+i],vlDepth[staticBase+i]);
    if (gl_LocalInvocationID.x==0u) vlCount(VL_HDR_MERGED,1u);
}
