#version 450
// Same queue and fault latch for installed and camera-selected GPAG cuts.
// UE 5.6 NaniteClusterCulling.usf:630-658.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
void vfScanError(uint code,uint detail) {
    if (atomicCompSwap(vfQueue[3],0u,code)==0u) {
        vfQueue[14]=vfWorkIndex();
        vfQueue[15]=detail; // part for 4..6, cluster for 7
    }
}
void vfScanError(uint code) { vfScanError(code,~0u); }

void vfEnqueue(uint n,GsInstance i,uint cluster,uint pageId,GeometryPage page,uint record) {
    if (n>=vfWork.Capacity) return;
    uint q=VF_HEADER+n*VF_TASK;
    vfQueue[q]=i.slot;
    vfQueue[q+1u]=i.generation.x;
    vfQueue[q+2u]=i.generation.y;
    vfQueue[q+3u]=i.instance;
    vfQueue[q+4u]=i.bindingSet;
    vfQueue[q+5u]=i.geometry;
    vfQueue[q+6u]=i.geometryGeneration.x;
    vfQueue[q+7u]=i.geometryGeneration.y;
    vfQueue[q+8u]=cluster;
    vfQueue[q+9u]=pageId;
    vfQueue[q+10u]=page.slot;
    vfQueue[q+11u]=page.generation.x;
    vfQueue[q+12u]=page.generation.y;
    vfQueue[q+13u]=gDirectory[record+2u];
    vfQueue[q+14u]=gDirectory[record+6u];
    vfQueue[q+15u]=i.flags;
}
