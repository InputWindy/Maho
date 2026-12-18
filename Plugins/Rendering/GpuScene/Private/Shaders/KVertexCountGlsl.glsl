#version 450
// UE 5.6 NaniteCullRaster.cpp:6407-6519: the main-view production pass has
// no vertex pre-expansion. Count the sealed task faces without touching
// positions, attributes, bounds or texture demand.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// VertexBuild (slot 0) is the sealed task queue. VertexArgs (slot 1) is the
// same raw uint header; here it aliases the product counter words.
#define vfResults vfArgs
layout(local_size_x=64) in;

shared uint vfCountClusters[64];
shared uint vfCountFaces[64];
shared uint vfCountBad;

void vfCountFault(uint code,uint task,uint face,uint corner) {
    if (atomicCompSwap(vfResults[0],0u,code)==0u) {
        vfResults[8]=task;
        vfResults[9]=face;
        vfResults[10]=corner;
    }
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    uint n=vfWorkIndex()*gl_WorkGroupSize.x+lane;
    uint valid=vfQueue[1];
    // Vertex.Args publishes a nonzero valid count only for a complete and
    // fault-free queue. Overflow and producer faults leave valid zero so the
    // reader can name the producer error instead of a consumer mismatch.
    if (valid==0u) return;
    if (vfQueue[3]!=0u || vfQueue[2]!=0u || vfQueue[5]!=VF_VERSION ||
        vfQueue[6]!=vfWork.View || vfQueue[7]!=vfWork.Capacity ||
        uvec2(vfQueue[8],vfQueue[9])!=vfDisplay() ||
        uvec2(vfQueue[10],vfQueue[11])!=vfInstallation() ||
        uvec2(vfQueue[12],vfQueue[13])!=vfMapping() ||
        valid>vfWork.Capacity ||
        vfWork.Capacity>(uint(vfQueue.length())-VF_HEADER)/VF_TASK) {
        vfCountFault(10u,vfWorkIndex(),~0u,~0u);
        return;
    }
    if (lane==0u) vfCountBad=0u;
    barrier();
    uint faces=0u;
    if (n<valid) {
        faces=vfQueue[VF_HEADER+n*VF_TASK+14u];
        if (faces<1u || faces>128u) {
            vfCountFault(10u,n,faces,~0u);
            atomicOr(vfCountBad,1u);
            faces=0u;
        }
    }
    vfCountClusters[lane]=faces!=0u?1u:0u;
    vfCountFaces[lane]=faces;
    barrier();
    if (vfCountBad!=0u) return;
    for (uint step=gl_WorkGroupSize.x/2u;step!=0u;step>>=1u) {
        if (lane<step) {
            vfCountClusters[lane]+=vfCountClusters[lane+step];
            vfCountFaces[lane]+=vfCountFaces[lane+step];
        }
        barrier();
    }
    if (lane!=0u || vfCountClusters[0]==0u) return;
    atomicAdd(vfResults[1],vfCountClusters[0]);
    atomicAdd(vfResults[3],vfCountClusters[0]);
    atomicAdd(vfResults[2],vfCountFaces[0]);
    atomicAdd(vfResults[4],vfCountFaces[0]);
}
