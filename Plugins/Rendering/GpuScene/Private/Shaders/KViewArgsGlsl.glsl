#version 450
// UE 5.6 NaniteClusterCulling.usf:1029-1071,906-950. The two argument
// phases see all stores from the preceding pass. Faults suppress the
// complete subsequent dispatch including the final vertex consumers.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=1) in;

void vcOverflow(uint count,uint limit,uint code) {
    uint n=vQueue[count];
    uint excess=n-min(n,limit);
    vQueue[count+1u]=excess;
    if (excess!=0u && vfQueue[3]==0u) {
        vfQueue[3]=code;
        vfQueue[14]=n;
        vfQueue[15]=limit;
    }
}

void main() {
    bool first=(vfWork.Phase&1u)==0u;
    if (first) {
        vQueue[27]=1u;
        vQueue[28]=vfWork.View;
        vQueue[29]=vfWork.InstanceLimit;
        vQueue[30]=vfWork.PartLimit;
        vQueue[31]=vfWork.DemandLimit;
        vcOverflow(1u,vfWork.InstanceLimit,30u);
        vcOverflow(3u,vcCapacity(),31u);
    } else {
        vcOverflow(8u,vfWork.PartLimit,32u);
        vcOverflow(10u,vfWork.DemandLimit,33u);
    }
    uint attempts=first?vQueue[1]:vQueue[8];
    uvec3 size=vfDispatchSize(vfQueue[3]==0u?attempts:0u);
    uint dst=first?21u:24u;
    for (uint k=0u;k<3u;++k) {
        vfArgs[k]=size[k];
        vQueue[dst+k]=size[k];
    }
}
