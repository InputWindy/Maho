#version 450
void main() {
    uint task = gl_GlobalInvocationID.x;
    if (task >= min(gStream[6],gWork.SampleLimit)) return;
    uint a = gWork.SampleBase+task*51u;
    GeometryResource ref = gwResource(gStream[a]);
    GeometryCluster c;
    if (!gcValid(ref) || !geoCluster(ref,gStream[a+1u],c) || c.slot != gStream[a+2u]) {
        gwFault(12u); return;
    }
    uint face[6], vertex[31], field;
    uvec3 xyz[3];
    if (!geoTrianglePositions(c,0u,face,xyz,field) || !geoVertex(c,face[2],vertex,field)) {
        gwFault(13u); return;
    }
    gStream[a+3u] = c.vertices;
    gStream[a+4u] = c.faces;
    for (uint i=0u; i<6u; ++i) gStream[a+5u+i] = face[i];
    for (uint i=0u; i<9u; ++i) gStream[a+11u+i] = xyz[i/3u][i%3u];
    for (uint i=0u; i<31u; ++i) gStream[a+20u+i] = vertex[i];
    atomicAdd(gStream[7],1u);
}
