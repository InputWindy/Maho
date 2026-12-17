#version 450
// NaniteStreamOut.usf:644-689. Validate the original page and cluster
// identities again when consuming the GPU task. No address is a task ID.
layout(local_size_x=64) in;
void main() {
    uint task = gl_WorkGroupID.x;
    uint lane = gl_LocalInvocationID.x;
    if (uint(gStream.length()) < gsHeader) return;
    if (task >= gsCapacity() || task >= gStream[1]) {
        if (lane == 0u) gsError(2u,task,~0u,~0u,~0u);
        return;
    }
    uint first = gsHeader + task*gsStride;
    uint id = gStream[first], page = gStream[first+1u];
    GeometryResource r = GeometryResource(gStream[first+3u],
        uvec2(gStream[first+4u],gStream[first+5u]),uvec2(gStream[first+6u],gStream[first+7u]));
    GeometryCluster c;
    if (!geoCluster(r,id,c) || c.page != page || c.index != gStream[first+2u]) {
        if (lane == 0u) gsError(3u,task,page,id,~0u);
        return;
    }
    uint header = first + 8u;
    if (lane == 0u) {
        gStream[header] = id;
        gStream[header+1u] = c.page;
        gStream[header+2u] = c.index;
        gStream[header+3u] = c.slot;
        gStream[header+4u] = c.vertices;
        gStream[header+5u] = c.faces;
        atomicAdd(gStream[3],1u);
    }
    uint field;
    uint dst = header + 8u;
    uint nv = 0u, nf = 0u;
    for (uint i=lane; i<c.vertices; i+=gl_WorkGroupSize.x) {
        uint words[31];
        uvec3 position;
        if (!geoVertex(c,i,words,field)) {
            gsError(4u,task,page,id,field);
            continue;
        }
        if (!geoPosition(c,i,position) || position != uvec3(words[3],words[4],words[5])) {
            gsError(5u,task,page,id,3u);
            continue;
        }
        for (uint k=0u; k<31u; ++k) gStream[dst+i*31u+k] = words[k];
        ++nv;
    }
    dst += c.vertices*31u;
    for (uint i=lane; i<c.faces; i+=gl_WorkGroupSize.x) {
        uint words[6];
        uvec3 corners[3];
        if (!geoTrianglePositions(c,i,words,corners,field)) {
            gsError(6u,task,page,id,field);
            continue;
        }
        for (uint k=0u; k<6u; ++k) gStream[dst+i*6u+k] = words[k];
        for (uint j=0u; j<9u; ++j)
            gStream[dst+c.faces*6u+i*9u+j] = corners[j/3u][j%3u];
        ++nf;
    }
    if (nv != 0u) atomicAdd(gStream[header+6u],nv);
    if (nf != 0u) atomicAdd(gStream[header+7u],nf);
}
