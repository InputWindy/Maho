#version 450
// One workgroup consumes one active cluster. Reduce the positions actually
// referenced by its faces, including degenerate faces and seam duplicates.
shared vec3 vfMin[64];
shared vec3 vfMax[64];
shared uint vfCounts[64];

void main() {
    uint product;
    VfCluster c;
    if (!vfBegin(vfWorkIndex(),product,c)) return;
    uint lane=gl_LocalInvocationID.x;
    vec3 lower=vec3(uintBitsToFloat(0x7f7fffffu));
    vec3 upper=-lower;
    uint count=0u;
    for (uint face=lane;face<c.mesh.faces;face+=gl_WorkGroupSize.x) {
        VfFace t;
        uint error=vfTriangle(c,face,t);
        if (error!=0u) { vfFault(error,face,~0u); continue; }
        uint header;
        bool inspect=vfWitness(product,c.mesh.faces,face,header);
        uvec3 order=vfOrder(c.scene,false);
        if (inspect) vfStore(header+39u,order);
        for (uint k=0u;k<3u;++k) {
            uint corner=order[k];
            VfPosition p;
            if (!vfPosition(c,t.words[2u+corner],p)) {
                vfFault(16u,face,corner);
                error=16u;
                break;
            }
            lower=min(lower,p.world);
            upper=max(upper,p.world);
            if (inspect) {
                uint a=header+VF_FACE_HEADER+corner*VF_CORNER;
                vfStore(a+31u,floatBitsToUint(p.world));
                vfStore(a+34u,floatBitsToUint(p.previous));
                vfStore(a+74u,p.bits);
            }
        }
        if (error==0u) ++count;
    }

    vfMin[lane]=lower;
    vfMax[lane]=upper;
    vfCounts[lane]=count;
    barrier();
    for (uint stepSize=gl_WorkGroupSize.x/2u;stepSize!=0u;stepSize>>=1u) {
        if (lane<stepSize) {
            vfMin[lane]=min(vfMin[lane],vfMin[lane+stepSize]);
            vfMax[lane]=max(vfMax[lane],vfMax[lane+stepSize]);
            vfCounts[lane]+=vfCounts[lane+stepSize];
        }
        barrier();
    }
    if (lane!=0u || vfCounts[0]!=c.mesh.faces) return;
    vfStore(product,floatBitsToUint(vfMin[0]));
    vfStore(product+3u,floatBitsToUint(vfMax[0]));
    vfResults[product+6u]=uint(gsHistory(c.scene,c.display));
    uvec4 entity=gsQuad(gsColumn(c.scene.slot,1u));
    vfResults[product+7u]=entity.z;
    vfResults[product+8u]=entity.w;
    vfStore(product+9u,gsQuad(gsTable[4]+4u*c.scene.instance));
    atomicAdd(vfResults[1],1u);
    atomicAdd(vfResults[2],vfCounts[0]);
}
