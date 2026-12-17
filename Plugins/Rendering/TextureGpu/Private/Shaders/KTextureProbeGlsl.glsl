#version 450
void vtWriteLevel(uint a,VtLevel l) {
    vtFeedback[a]=l.requested;
    vtFeedback[a+1u]=l.page;
    vtFeedback[a+2u]=l.mip;
    vtFeedback[a+3u]=l.slot;
    vtFeedback[a+4u]=l.generation.x;
    vtFeedback[a+5u]=l.generation.y;
    vtFeedback[a+6u]=l.location.x;
    vtFeedback[a+7u]=l.location.y;
    for (uint k=0u;k<4u;++k) {
        vtFeedback[a+8u+k]=l.taps[k];
        vtFeedback[a+12u+k]=floatBitsToUint(l.rgba[k]);
    }
}
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=vtWork.Probes) return;
    uint a=vtWork.Changes*6u+i*14u;
    VtSample result;
    if (!vtReadBatch(a,uvec2(vtWork.SnapshotLo,vtWork.SnapshotHi),result)) return;
    uint outAt=vtWork.SampleOffset+40u*i;
    for (uint k=0u;k<4u;++k) vtFeedback[outAt+k]=floatBitsToUint(result.rgba[k]);
    vtFeedback[outAt+4u]=floatBitsToUint(result.lod);
    vtFeedback[outAt+5u]=uint(result.rgba.a>=uintBitsToFloat(vtInput[a+7u]));
    vtFeedback[outAt+6u]=result.count;
    vtFeedback[outAt+7u]=result.levels;
    vtWriteLevel(outAt+8u,result.fine);
    if (result.levels==2u) vtWriteLevel(outAt+24u,result.coarse);
    else for (uint k=24u;k<40u;++k) vtFeedback[outAt+k]=0u;
    atomicAdd(vtFeedback[2],1u);
}
