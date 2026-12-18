#version 450
// UE MergePhysicalPixel / FMergeStaticPhysicalPagesIndirectCS
// (VirtualShadowMapPhysicalPageManagement.usf:740-747,782-930). Every dirty
// dynamic page merges the persistent static slice into the dynamic slice with
// one max per texel. The static slice keeps only static caster depth so later
// dynamic-only frames can reuse it; the dynamic slice becomes the final depth
// sampled by Vsm.Project.
const uint VS_MERGE_ADDRESS_ERROR=1u<<15u;

void main() {
    const uint page=vfWorkIndex();
    if (vMeta[57u]==0u || page>=vMeta[2u]) return;
    const uint flags=vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*page];
    if ((flags&VS_PM_DIRTY_DYNAMIC)==0u) return;
    const uint capacity=vMeta[2u];
    if (uint(vDepth.length())<2u*capacity*VS_AREA) { vsFault(VS_MERGE_ADDRESS_ERROR); return; }
    const uint dynamicBase=page*VS_AREA;
    const uint staticBase=(capacity+page)*VS_AREA;
    for (uint i=gl_LocalInvocationID.x;i<VS_AREA;i+=gl_WorkGroupSize.x)
        vDepth[dynamicBase+i]=max(vDepth[dynamicBase+i],vDepth[staticBase+i]);
    if (gl_LocalInvocationID.x==0u) vsCount(60u,1u);
}
