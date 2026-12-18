#version 450
// UE VirtualShadowMapPhysicalPageManagement.usf:417-483 adapted to cached
// pages. Cached mappings are reused; only uncached requests consume new
// physical pages. Admission prefers parent requests, then exact-only
// requests, coarsest level first, exactly as the uncached V1 budget did.
shared uint vsPrior[64];
shared uint vsHere[64];

uint vsCapacityForNew() { return vMeta[2u]-vMeta[47u]; }
void vsDec(uint address) {
    const uint old=atomicAdd(vMeta[address],0xffffffffu);
    if (old==0u) vsFault(0x80000000u);
}
uint vsTotal(uint level,bool parent) {
    return vPageMeta[VS_PM_COUNT_BASE+2u*level+(parent?0u:1u)];
}
bool vsMatches(uint entry,bool parent) {
    if ((entry&VS_WRITE)!=0u) return false;
    if (parent) return (entry&VS_ANCESTOR)!=0u;
    return (entry&VS_REQUEST)!=0u && (entry&VS_ANCESTOR)==0u;
}
bool vsAdmit(uint index,uint entry,bool parent) {
    const uint level=index/VS_PAGES;
    const uint capacity=vsCapacityForNew();
    uint prior=parent?0u:vMeta[54u];
    for (uint l=level+1u;l<VS_LEVELS;++l) prior+=vsTotal(l,parent);
    const bool candidate=vsMatches(entry,parent);
    if (prior>=capacity) return false;
    if (prior+vsTotal(level,parent)<=capacity) return candidate;
    // This branch is uniform over the entire 64-address workgroup.
    const uint lane=gl_LocalInvocationID.x;
    const uint begin=level*VS_PAGES,end=index-lane;
    uint ahead=0u;
    for (uint i=begin+lane;i<end;i+=gl_WorkGroupSize.x)
        ahead+=uint(vsMatches(atomicOr(vMeta[VS_TABLE+i],0u),parent));
    vsPrior[lane]=ahead;
    vsHere[lane]=uint(candidate);
    barrier();
    for (uint k=0u;k<gl_WorkGroupSize.x;++k)
        prior+=vsPrior[k]+(k<lane?vsHere[k]:0u);
    barrier();
    return candidate && prior<capacity;
}

void main() {
    const uint i=vsThread();
    if (i>=VS_LEVELS*VS_PAGES) return;
    if (vMeta[46u]==0u) return;
    const uint entry=atomicOr(vMeta[VS_TABLE+i],0u);
    bool selected;
    if (vsOverload()) {
        const bool parent=vsAdmit(i,entry,true);
        const bool exact=vsAdmit(i,entry,false);
        selected=parent || exact;
    }
    else selected=(entry&VS_REQUEST)!=0u;
    if (!selected || (entry&VS_WRITE)!=0u) return;
    if (!vsOverload() && (entry&VS_REQUEST)==0u) return;
    const uint cursor=atomicAdd(vPageMeta[VS_PM_LIST_CURSOR],1u);
    if (cursor>=vPageMeta[VS_PM_LIST_COUNT]) { vsFault(16u); return; }
    const uint listBase=vsPmListBase(vMeta[2u]);
    const uint victim=vPageMeta[listBase+2u*cursor+1u];
    const uint base=VS_PM_HEADER+VS_PM_PAGE_WORDS*victim;
    const uint oldFlags=vPageMeta[base];
    if ((oldFlags&VS_PM_VALID)!=0u) {
        const uint oldLevel=vPageMeta[base+1u];
        const uint oldPage=vPageMeta[base+2u];
        atomicExchange(vMeta[vsAddress(oldLevel,uvec2(oldPage&0xffu,oldPage>>8u))],0u);
        // Replacing a retained cached page keeps the mapped count stable
        // and removes it from the retained count.
        vsDec(49u);
        vsCount(48u,1u);
    }
    else vsCount(7u,1u);
    const uint level=i/VS_PAGES;
    const uvec2 page=uvec2(i%VS_DIM,(i/VS_DIM)%VS_DIM);
    vPageMeta[base]=VS_PM_VALID|VS_PM_DIRTY_DYNAMIC|VS_PM_DIRTY_STATIC;
    vPageMeta[base+1u]=level;
    vPageMeta[base+2u]=page.x|(page.y<<8u);
    vPageMeta[base+3u]=vMeta[50u];
    // A new physical page has no static or dynamic content in either slice.
    atomicOr(vMeta[VS_TABLE+i],VS_RESIDENT|VS_DIRTY_DYNAMIC|VS_DIRTY_STATIC|victim);
    vsCount(52u,1u);
    vsCount(53u,1u);
    vsCount(57u,1u);
    const uint a=vsLevel(level);
    atomicOr(vMeta[5u],1u<<level);
    atomicMin(vMeta[a+3u],page.x);
    atomicMin(vMeta[a+4u],page.y);
    atomicMax(vMeta[a+5u],page.x);
    atomicMax(vMeta[a+6u],page.y);
}
