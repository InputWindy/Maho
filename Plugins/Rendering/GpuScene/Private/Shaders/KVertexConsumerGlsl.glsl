#version 450
// The selected tasks are bound read-only at 16. The two products share 17.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint VF_PRODUCT=16u;
const uint VF_FACE_HEADER=80u;
const uint VF_CORNER=160u;
const uint VF_FACE=VF_FACE_HEADER+3u*VF_CORNER;

void vfFault(uint code,uint face,uint corner) {
    if (atomicCompSwap(vfResults[0],0u,code)==0u) {
        vfResults[8]=vfWorkIndex();
        vfResults[9]=face;
        vfResults[10]=corner;
    }
}
void vfFault(uint code) { vfFault(code,~0u,~0u); }
void vfStore(uint a,uvec3 v) {
    vfResults[a]=v.x;
    vfResults[a+1u]=v.y;
    vfResults[a+2u]=v.z;
}
void vfStore(uint a,uvec4 v) {
    vfStore(a,v.xyz);
    vfResults[a+3u]=v.w;
}
// The only caller passes the workgroup-uniform vfWorkIndex(). The tail
// of the final dispatch row can extend beyond the valid count.
bool vfBegin(uint n,out uint product,out VfCluster c) {
    if (n>=vfQueue[1]) return false;
    if (vfQueue[3]!=0u || vfQueue[2]!=0u || vfQueue[5]!=VF_VERSION ||
        vfQueue[6]!=vfWork.View || vfQueue[7]!=vfWork.Capacity ||
        vfPair(8u)!=vfDisplay() || vfPair(10u)!=vfInstallation() || vfPair(12u)!=vfMapping() ||
        n>=vfWork.Capacity || n>=(uint(vfQueue.length())-VF_HEADER)/VF_TASK) {
        vfFault(10u);
        return false;
    }
    uint stride=VF_PRODUCT+((vfWork.Inspect&1u)!=0u?3u*VF_FACE:0u);
    if (n>=(uint(vfResults.length())-VF_HEADER)/stride) { vfFault(14u); return false; }
    product=VF_HEADER+n*stride;
    VfTask task=vfTask(n);
    uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
    if (error!=0u) vfFault(error);
    return error==0u;
}

// At most three unique faces. For two faces, middle and last coincide.
bool vfWitness(uint product,uint count,uint face,out uint position) {
    if ((vfWork.Inspect&1u)==0u) return false;
    uint index=face==0u?0u:(face==count/2u?1u:(face==count-1u?2u:3u));
    position=product+VF_PRODUCT+index*VF_FACE;
    return index<3u;
}
