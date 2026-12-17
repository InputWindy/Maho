#version 450
// UE 5.6 NaniteInstanceCulling.usf:289-341,361-438,461-501.
// One invocation per high-water slot. Ignore released and hidden rows.
// Saturate only the diagnostic count on uint overflow. Even the first
// excess word cancels all consumers in ViewArgs.
uint vcReserve(uint words) {
    uint n=atomicAdd(vQueue[3],0u);
    while (n!=~0u) {
        uint next=words>~n?~0u:n+words;
        uint was=atomicCompSwap(vQueue[3],n,next);
        if (was==n) break;
        n=was;
    }
    return n;
}

void main() {
    uint slot=vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    if (uint(vfQueue.length())<VF_HEADER) return;
    if (!vcDirectoryFits()) { vfScanError(1u); return; }
    if (vcShadows()) {
        // Fill every slot, even holes, hidden instances, and empty scenes.
        // Tree publishes the lookup only when the caster cut is complete.
        if (slot==0u) vQueue[vcSlotMap()+vfWork.Count]=vfWork.Count;
        if (slot<vfWork.Count) vQueue[vcSlotMap()+slot]=0u;
    }
    if (vfWork.Capacity>(uint(vfQueue.length())-VF_HEADER)/VF_TASK ||
        gsTable[0]!=GS_VERSION ||
        vfWork.Count>gsTable[1] || gState[0]!=1u ||
        uvec2(gTable[1],gTable[2])!=vfInstallation()) {
        vfScanError(1u);
        return;
    }
    if (slot>=vfWork.Count) return;
    uvec4 id=gsIdentity(slot);
    if (!gsLive(id) || (id.z&GS_VISIBLE)==0u) return;
    atomicAdd(vfQueue[4],1u);
    atomicAdd(vQueue[0],1u);

    GsInstance i;
    if (!gsInstance(slot,id,i)) { vfScanError(2u,slot); return; }
    if (!gcValid(GeometryResource(i.geometry,i.geometryGeneration,vfInstallation()))) {
        vfScanError(3u,slot);
        return;
    }
    uint d=gcDir(i.geometry);
    if (i.sections!=gDirectory[d+17u]) { vfScanError(9u,slot); return; }

    vec3 lo,hi;
    bool tiny;
    if (!vcRoot(i.geometry,d,lo,hi,tiny)) { vfScanError(3u,slot); return; }
    uint clip;
    // ShadowSetup.cpp:4853-4884,4949-4971. Do not cull casters by the
    // main frustum. A camera-only candidate still uses the original test.
    if (!(vcShadows() && (i.flags&GS_SHADOW)!=0u) && !vcBox(vcTransform(i),lo,hi,clip)) return;
    uint n=atomicAdd(vQueue[1],1u);
    uint words=gDirectory[d+24u]+gDirectory[d+22u];
    uint first=vcReserve(words);
    if (n>=vfWork.InstanceLimit || !geoRange(first,words,vcCapacity())) return;
    uint a=vcInstanceAt(n);
    vQueue[a]=i.slot;
    vQueue[a+1u]=i.generation.x;
    vQueue[a+2u]=i.generation.y;
    vQueue[a+3u]=first;
}
