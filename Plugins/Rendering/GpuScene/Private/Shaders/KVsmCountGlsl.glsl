#version 450
// Count requested pages that are not already served by a cached mapping.
// The old admission split (ancestor class first, then exact class) is kept
// but now counts only pages that need a new physical allocation.
void main() {
    const uint i=vsThread();
    if (i>=VS_LEVELS*VS_PAGES) return;
    if (vMeta[6u]==0u && vMeta[35u]==0u) return;
    const uint entry=atomicOr(vMeta[VS_TABLE+i],0u);
    if ((entry&VS_REQUEST)==0u && !(vsOverload() && (entry&VS_ANCESTOR)!=0u)) return;
    if ((entry&VS_WRITE)!=0u) return;
    const uint level=i/VS_PAGES;
    if (vsOverload()) {
        if ((entry&VS_ANCESTOR)!=0u) {
            atomicAdd(vPageMeta[VS_PM_COUNT_BASE+2u*level],1u);
            vsCount(54u,1u);
        }
        else {
            atomicAdd(vPageMeta[VS_PM_COUNT_BASE+2u*level+1u],1u);
            vsCount(55u,1u);
        }
    }
    else {
        // Primary requests fit: coarse ancestors are not candidates.
        atomicAdd(vPageMeta[VS_PM_COUNT_BASE+2u*level+1u],1u);
        vsCount(55u,1u);
    }
    vsCount(46u,1u);
}
