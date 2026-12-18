#version 450
// UE PackAvailablePages / AppendPhysicalPageLists (VirtualShadowMapPhysical
// PageManagement.usf:618-735). One workgroup packs the eviction candidates
// and bitonic sorts them by LastRequestedFrame; invalid pages have age zero
// and are therefore considered before live cached pages.
void main() {
    const uint lane=gl_LocalInvocationID.x;
    const uint capacity=vMeta[2u];
    if (vMeta[46u]==0u) {
        if (lane==0u) vPageMeta[VS_PM_LIST_CURSOR]=0u;
        if (lane==1u) vPageMeta[VS_PM_LIST_COUNT]=0u;
        return;
    }
    const uint listBase=vsPmListBase(capacity);
    const uint size=vsPmListSize(capacity);
    for (uint p=lane;p<capacity;p+=gl_WorkGroupSize.x) {
        const uint flags=vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*p];
        uint age=0u;
        if ((flags&VS_PM_VALID)!=0u) {
            if ((flags&VS_PM_PINNED)!=0u) continue;
            age=vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*p+3u];
        }
        const uint at=atomicAdd(vPageMeta[VS_PM_LIST_COUNT],1u);
        vPageMeta[listBase+2u*at]=age;
        vPageMeta[listBase+2u*at+1u]=p;
    }
    barrier();
    const uint count=vPageMeta[VS_PM_LIST_COUNT];
    for (uint i=count+lane;i<size;i+=gl_WorkGroupSize.x) {
        vPageMeta[listBase+2u*i]=0xffffffffu;
        vPageMeta[listBase+2u*i+1u]=0xffffffffu;
    }
    memoryBarrierBuffer();
    barrier();
    for (uint k=2u;k<=size;k<<=1u) {
        for (uint j=k>>1u;j>0u;j>>=1u) {
            for (uint i=lane;i<size;i+=gl_WorkGroupSize.x) {
                const uint other=i^j;
                if (other<=i) continue;
                const uint a0=vPageMeta[listBase+2u*i],a1=vPageMeta[listBase+2u*i+1u];
                const uint b0=vPageMeta[listBase+2u*other],b1=vPageMeta[listBase+2u*other+1u];
                const bool greater=a0>b0 || (a0==b0 && a1>b1);
                const bool ascending=(i&k)==0u;
                if (greater==ascending) {
                    vPageMeta[listBase+2u*i]=b0;
                    vPageMeta[listBase+2u*i+1u]=b1;
                    vPageMeta[listBase+2u*other]=a0;
                    vPageMeta[listBase+2u*other+1u]=a1;
                }
            }
            memoryBarrierBuffer();
            barrier();
        }
    }
    if (lane==0u) vPageMeta[VS_PM_LIST_CURSOR]=0u;
}
