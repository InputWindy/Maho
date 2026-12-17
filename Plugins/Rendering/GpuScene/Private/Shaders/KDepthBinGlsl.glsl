#version 450
// NaniteClusterCulling.usf:627-658 and NaniteRasterBinning.usf:390-455.
// One group per task, two faces per lane at most. Both program bins keep
// original task/face identity independent of allocation and pass order.
layout(local_size_x=64) in;

void main() {
    uint n=vfWorkIndex();
    uint tasks=drTarget[10];
    if (n>=tasks) return;
    if (!drBinRange() || tasks>vfWork.Capacity || tasks>vfQueue[1]) {
        drFault(28u,uvec2(n,tasks),vfWork.Capacity);
        return;
    }
    uint index=n;
    if (vfWork.Phase==DR_MAIN) {
        if (drTarget[25]>tasks || n>=tasks-drTarget[25]) return;
        index=drTarget[drList(0u)+n];
    } else if (vfWork.Phase==DR_POST) {
        if (drTarget[27]>drTarget[26] || n>=drTarget[26]-drTarget[27]) return;
        index=drTarget[drList(2u)+n];
    }
    if (index>=tasks) { drFault(27u,uvec2(index,n),tasks); return; }
    VfTask task=vfTask(index);
    uint lane=gl_LocalInvocationID.x;
    if (task.faces==0u || task.faces>128u) { drFault(27u,uvec2(index,task.faces),lane); return; }
    if (lane>=task.faces) return;
    VfCluster c;
    uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
    if (error!=0u) { drFault(error,uvec2(index,lane),0u); return; }
    uint header=drBinHeader();
    for (uint face=lane;face<task.faces;face+=gl_WorkGroupSize.x) {
        uvec2 triangle=uvec2(index,face);
        VfFace t;
        error=vfTriangle(c,face,t);
        if (error!=0u) { drFault(error,triangle,0u); return; }
        DrScreen screen;
        uint reason;
        if (!drRoute(c,t,screen,reason)) { drFault(16u,triangle,~0u); return; }

        // The two task sets are disjoint by construction (Classify), with
        // at most 128 faces each, so the two growing ends cannot intersect.
        bool software=reason==0u;
        if (!software) drCount(header+1u+reason,1u,triangle);
        uint slot=drCount(header+uint(software),1u,triangle);
        uint prior=drPreviousFaces(software);
        if (prior>=drFaceCapacity() || slot>=drFaceCapacity()-prior) {
            drFault(28u,triangle,slot);
            return;
        }
        drTarget[drFaceAddress(software,slot)]=(reason<<29u)|(index<<7u)|face;
    }
}
