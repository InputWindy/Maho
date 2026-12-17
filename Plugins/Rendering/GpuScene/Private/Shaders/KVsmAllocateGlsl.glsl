#version 450
// VirtualShadowMapPhysicalPageManagement.usf:417-483, no cached pages.
// In overload prefer parent requests, then exact-only requests, coarsest
// level first within each class. Only the one partially admitted level
// needs an address prefix scan. The selected set is independent of GPU
// scheduling. Physical slot numbering may vary.
shared uint vsPrior[64];
shared uint vsHere[64];

bool vsMatches(uint entry,bool parent) {
    if (parent) return (entry&VS_ANCESTOR)!=0u;
    return (entry&(VS_REQUEST|VS_ANCESTOR))==VS_REQUEST;
}
uint vsTotal(uint level,bool parent) {
    uint a=vsLevel(level);
    return parent?vMeta[a+10u]:vMeta[a+9u]-vMeta[a+11u];
}

bool vsAdmit(uint index,uint entry,bool parent) {
    uint level=index/VS_PAGES;
    uint prior=parent?0u:vMeta[35];
    for (uint l=level+1u;l<VS_LEVELS;++l) prior+=vsTotal(l,parent);
    bool candidate=vsMatches(entry,parent);
    if (prior>=vMeta[2]) return false;
    if (prior+vsTotal(level,parent)<=vMeta[2]) return candidate;

    // This branch is uniform over the entire 64-address workgroup.
    // Allocation never clears a request bit. Atomic reads are required
    // because other groups may already be setting their mapping bits.
    uint lane=gl_LocalInvocationID.x;
    uint begin=level*VS_PAGES,end=index-lane;
    uint ahead=0u;
    for (uint i=begin+lane;i<end;i+=gl_WorkGroupSize.x)
        ahead+=uint(vsMatches(atomicOr(vMeta[VS_TABLE+i],0u),parent));
    vsPrior[lane]=ahead;
    vsHere[lane]=uint(candidate);
    barrier();
    for (uint k=0u;k<gl_WorkGroupSize.x;++k)
        prior+=vsPrior[k]+(k<lane?vsHere[k]:0u);
    barrier();
    return candidate && prior<vMeta[2];
}

void main() {
    uint i=vsThread();
    if (i>=VS_LEVELS*VS_PAGES) return;
    uint entry=atomicOr(vMeta[VS_TABLE+i],0u);
    bool selected=(entry&VS_REQUEST)!=0u;
    if (vMeta[6]>vMeta[2]) {
        bool parent=vsAdmit(i,entry,true);
        bool exact=vsAdmit(i,entry,false);
        selected=parent || exact;
    }
    if (!selected) return;
    uint physical=vsCount(7u,1u);
    if (physical>=vMeta[2]) { vsFault(16u); return; }
    atomicOr(vMeta[VS_TABLE+i],VS_RESIDENT|physical);
    uint level=i/VS_PAGES;
    uint a=vsLevel(level);
    uvec2 page=uvec2(i%VS_DIM,(i/VS_DIM)%VS_DIM);
    atomicOr(vMeta[5],1u<<level);
    atomicMin(vMeta[a+3u],page.x);
    atomicMin(vMeta[a+4u],page.y);
    atomicMax(vMeta[a+5u],page.x);
    atomicMax(vMeta[a+6u],page.y);
}
