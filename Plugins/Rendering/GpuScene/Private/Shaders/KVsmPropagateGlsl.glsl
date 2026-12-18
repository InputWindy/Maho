#version 450
// VirtualShadowMapPageManagement.usf:289-334. Only real, writable
// mappings may serve as sources. The WRITE bit and physical slot of
// each real mapping are invariant while the temporary marks are removed.
void main() {
    uint i=vsThread();
    if (i>=VS_LEVELS*VS_PAGES) return;
    uint address=VS_TABLE+i,entry=atomicOr(vMeta[address],0u);
    if (entry==0u) return;
    uint mapped=0u;
    if ((entry&VS_WRITE)!=0u) mapped=VS_RESIDENT|(entry&VS_DIRTY_ANY)|(entry&VS_INDEX);
    else if ((entry&VS_REQUEST)!=0u) {
        uint level=i/VS_PAGES;
        uvec2 page=uvec2(i%VS_DIM,(i/VS_DIM)%VS_DIM);
        for (uint l=level+1u;l<VS_LEVELS;++l) {
            page=vsParent(l-1u,page);
            uint source=atomicOr(vMeta[vsAddress(l,page)],0u);
            if ((source&VS_WRITE)==0u) continue;
            mapped=VS_VALID|((l-level)<<20u)|(source&VS_INDEX);
            break;
        }
    }
    atomicExchange(vMeta[address],mapped);
}
