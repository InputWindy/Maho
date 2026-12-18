#version 450
// Shared by classification, seal and both raster backends. Inspection
// planes and lists start after the visibility plane and its two maps.
const uint DR_SAMPLE=24u;

// The original task indices survive both draws, including mask records.
// The deferred list lives between the main and post draw lists.
const uint DR_MAIN=1u;
const uint DR_POST=2u;
const uint DR_REFERENCE=3u;
uint drList(uint list) {
    uint pixels=vfWork.Width*vfWork.Height;
    return drAfterTables(pixels,vfWork.Capacity)+(vfWork.Inspect!=0u?2u*pixels:0u)+
           DR_SAMPLE*vfWork.Samples+list*vfWork.Capacity;
}

uint drCount(uint offset,uint n,uvec2 triangle) {
    uint prev=atomicAdd(drTarget[offset],n);
    if (prev>~n) drFault(23u,triangle,~0u);
    return prev;
}

// UE 5.6.1 NaniteClusterCulling.usf:627-658,899-952. The binned modes
// add two pass headers of 18 words and 128 face keys per task. Only
// temporal production targets have three task lists and optionally
// sixteen witness words/task.
uint drBins() {
    bool temporal=vfWork.Phase==DR_MAIN || vfWork.Phase==DR_POST;
    return drList(temporal?(vfWork.Inspect!=0u?19u:3u):0u);
}

uint drBinHeader() { return drBins()+(vfWork.Phase==DR_POST?18u:0u); }
uint drFaceCapacity() { return 128u*vfWork.Capacity; }

bool drBinRange() {
    uint size=uint(drTarget.length());
    uint begin=drBins()+36u;
    return vfWork.Capacity<=(1u<<22u) && begin<=size && drFaceCapacity()<=size-begin;
}

// Hardware face keys grow from the start of the face region, software
// cluster task indices grow from its end. The second pass appends after
// the corresponding first pass without changing its keys.
uint drPreviousHwFaces() {
    return vfWork.Phase==DR_POST?drTarget[drBins()]:0u;
}
uint drPreviousSwClusters() {
    return vfWork.Phase==DR_POST?drTarget[drBins()+16u]:0u;
}

uint drHwFaceAddress(uint slot) {
    return drBins()+36u+drPreviousHwFaces()+slot;
}

// Software clusters occupy one word each. Slot zero is the last word of
// the face region, so the list grows toward the hardware keys.
uint drClusterAddress(uint slot) {
    return drBins()+36u+drFaceCapacity()-1u-(drPreviousSwClusters()+slot);
}

uvec2 drTriangleKey(uint key) {
    return uvec2((key>>7u)&0x3fffffu,key&127u);
}
