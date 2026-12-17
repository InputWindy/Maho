#version 450
// UE 5.6 NaniteClusterCulling.usf:663-710,739-784,853-876.
// One group per candidate part. Only this pass reads the installed page.
// An unexpanded finer group always leaves the whole coarse set exposed.
bool vcExpanded(uint groups,uint g) { return vQueue[groups+g]!=0u; }

void main() {
    uint n=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (n>=vQueue[8]) return;
    uint a=vcPartAt(n);
    uint instanceIndex=vQueue[a],partId=vQueue[a+1u];
    GsInstance i;
    uint d,nodes;
    if (!vcReadInstance(instanceIndex,i,d,nodes) || partId>=gDirectory[d+23u]) {
        vfScanError(36u,n);
        return;
    }
    uint r=i.geometry,part=gcParts(d)+4u*partId;
    uint group=gDirectory[part],groups=nodes+gDirectory[d+24u];
    if (group!=~0u && !vcExpanded(groups,group)) {
        if (gState[gcExpanded(r,group)]==0u && gState[gcAddress(r,gDirectory[part+3u])]!=~0u)
            vfScanError(4u,partId);
        return;
    }
    GeometryPage page;
    if (!gcPartLoaded(r,part,page)) { vfScanError(5u,partId); return; }
    uint pageId=gDirectory[part+1u];
    uint range=gDirectory[part+2u],start=range&65535u,count=range>>16;
    if (!geoRange(start,count,page.count)) { vfScanError(6u,partId); return; }
    if (lane==0u) atomicAdd(vQueue[14],1u);
    VcTransform t=vcTransform(i);
    for (uint k=start+lane;k<start+count;k+=gl_WorkGroupSize.x) {
        uint c=gPool[page.base+4u+4u*k];
        if (c>=gDirectory[d+21u]) { vfScanError(7u,c); return; }
        uint row=gcClusters(d)+20u*c;
        if (gDirectory[row]!=pageId || gDirectory[row+1u]!=k ||
            gDirectory[row+4u]!=group) { vfScanError(7u,c); return; }
        uint finer=gDirectory[row+3u];
        bool leaf=finer==~0u || gState[gcExpanded(r,finer)]==0u;
        if (gState[gcLeaf(r,c)]!=uint(leaf)) { vfScanError(7u,c); return; }
        if (!leaf && vcExpanded(groups,finer)) continue;
        atomicAdd(vQueue[15],1u);
        uint clip;
        if (!vcBox(t,vcVector(row+8u),vcVector(row+12u),clip)) {
            atomicAdd(vQueue[16],1u);
            continue;
        }
        if ((clip&VC_NEAR)!=0u) atomicAdd(vQueue[17],1u);
        if ((clip&VC_FAR)!=0u) atomicAdd(vQueue[18],1u);
        if ((clip&VC_EYE)!=0u) atomicAdd(vQueue[19],1u);
        if (atomicOr(vQueue[nodes],1u)==0u) atomicAdd(vQueue[20],1u);
        // ViewArgs admits at most P parts. Two words per part plus the
        // header in a 128 MiB workspace imply P < 2^24. Each checked
        // range lies in one page of at most 128 clusters, so even the
        // attempted count (including capacity overflow) stays below 2^31.
        uint ordinal=atomicAdd(vfQueue[0],1u);
        vfEnqueue(ordinal,i,c,pageId,page,row);
    }
}
