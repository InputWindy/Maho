#version 450
// One group per scene slot. This producer selects the entire installed
// cut. A view-specific traversal can emit the same task for a coarser cut.
// UE 5.6 NaniteInstanceCulling.usf:289-341, NaniteClusterCulling.usf:630-658.

// The Cartesian product of instances and clusters can exceed a uint even
// when each input fits in its own SSBO. Never let an overflow alias item 0.
uint vfReserve() {
    uint count=atomicAdd(vfQueue[0],0u);
    while (count!=~0u) {
        uint old=atomicCompSwap(vfQueue[0],count,count+1u);
        if (old==count) return count;
        count=old;
    }
    vfScanError(8u);
    return ~0u;
}

void main() {
    uint slot=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (uint(vfQueue.length())<VF_HEADER) return;
    if (vfWork.Capacity>(uint(vfQueue.length())-VF_HEADER)/VF_TASK ||
        gsTable[0]!=GS_VERSION || vfWork.Count>gsTable[1] || gState[0]!=1u ||
        uvec2(gTable[1],gTable[2])!=vfInstallation()) {
        vfScanError(1u);
        return;
    }
    if (slot>=vfWork.Count) return;
    uvec4 id=gsIdentity(slot);
    if (!gsLive(id) || (id.z&GS_VISIBLE)==0u) return;
    if (lane==0u) atomicAdd(vfQueue[4],1u);
    GsInstance i;
    if (!gsInstance(slot,id,i)) { vfScanError(2u); return; }
    uint r=i.geometry;
    GeometryResource ref=GeometryResource(r,i.geometryGeneration,vfInstallation());
    if (!gcValid(ref)) { vfScanError(3u); return; }
    uint d=gcDir(r);
    if (i.sections!=gDirectory[d+17u]) { vfScanError(9u); return; }
    // These offsets and tree slots come from the immutable GPAG index
    // checked at registration. Page data and patch state are dynamic.
    for (uint a=lane;a<gDirectory[d+23u];a+=gl_WorkGroupSize.x) {
        uint part=gcParts(d)+a*4u;
        uint group=gDirectory[part];
        if (group!=~0u && gState[gcExpanded(r,group)]==0u) {
            if (gState[gcAddress(r,gDirectory[part+3u])]!=~0u) vfScanError(4u,a);
            continue;
        }
        GeometryPage page;
        if (!gcPartLoaded(r,part,page)) { vfScanError(5u,a); return; }
        uint pageId=gDirectory[part+1u];
        uint range=gDirectory[part+2u],start=range&65535u,count=range>>16;
        if (!geoRange(start,count,page.count)) { vfScanError(6u,a); return; }
        for (uint k=start;k<start+count;++k) {
            uint c=gPool[page.base+4u+4u*k];
            if (c>=gDirectory[d+21u]) { vfScanError(7u,c); return; }
            uint record=gcClusters(d)+20u*c;
            if (gDirectory[record]!=pageId || gDirectory[record+1u]!=k ||
                gDirectory[record+4u]!=group) { vfScanError(7u,c); return; }
            uint finer=gDirectory[record+3u];
            bool leaf=finer==~0u || gState[gcExpanded(r,finer)]==0u;
            if (gState[gcLeaf(r,c)]!=uint(leaf)) { vfScanError(7u,c); return; }
            if (leaf) vfEnqueue(vfReserve(),i,c,pageId,page,record);
        }
    }
}
