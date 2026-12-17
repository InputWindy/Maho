#version 450
// UE 5.6 NaniteClusterCulling.usf:906-950. Only sealed A13 queues and
// completed A12 fetches may reach this indexed indirect command.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

void main() {
    // One complete triangle list of linear corner indices. One draw
    // instance consumes one task, independent of indirect draw features.
    uint corner=gl_GlobalInvocationID.x;
    if (corner>=uint(drIndices.length())) return;
    drIndices[corner]=corner;
    if (corner!=0u) return;
    uint n=vfQueue[1];
    bool valid=vfQueue[0]==n && vfQueue[2]==0u && vfQueue[3]==0u &&
        vfQueue[5]==VF_VERSION && vfQueue[6]==vfWork.View && vfQueue[7]==vfWork.Capacity &&
        uvec2(vfQueue[8],vfQueue[9])==vfDisplay() &&
        uvec2(vfQueue[10],vfQueue[11])==vfInstallation() &&
        uvec2(vfQueue[12],vfQueue[13])==vfMapping() &&
        n<=vfWork.Capacity && n<=(uint(vfQueue.length())-VF_HEADER)/VF_TASK &&
        vfProducts[0]==0u && vfProducts[1]==n && vfProducts[3]==n &&
        vfProducts[2]==vfProducts[4] && vfProducts[2]>=n && vfProducts[2]<=128u*n;
    drArgs[0]=uint(drIndices.length());
    drArgs[1]=valid?n:0u;
    drArgs[2]=0u;
    drArgs[3]=0u;
    drArgs[4]=0u;
    // Temporal draws use two independently compacted index lists. Leave
    // the original full command intact for same-graph reference draws.
    if (vfWork.Phase==1u) {
        for (uint base=5u;base<=10u;base+=5u) {
            drArgs[base]=uint(drIndices.length());
            for (uint i=1u;i<5u;++i) drArgs[base+i]=0u;
        }
    }
    drTarget[0]=DR_VERSION;
    drTarget[1]=vfWork.View;
    drTarget[2]=vfWork.Width;
    drTarget[3]=vfWork.Height;
    drTarget[4]=vfWork.SceneLo;
    drTarget[5]=vfWork.SceneHi;
    drTarget[6]=vfWork.GeometryLo;
    drTarget[7]=vfWork.GeometryHi;
    drTarget[8]=vfWork.TextureLo;
    drTarget[9]=vfWork.TextureHi;
    drTarget[10]=valid?n:0u;
    drTarget[11]=valid?vfProducts[2]:0u;
    drTarget[12]=vfWork.Samples;
    drTarget[13]=valid?0u:1u;
}
