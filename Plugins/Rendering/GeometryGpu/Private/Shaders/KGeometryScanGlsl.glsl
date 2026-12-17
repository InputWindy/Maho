#version 450
// One group per logical page in the submitted inspection window.
// NaniteStreamOut.usf:60-151 and NaniteClusterCulling.usf:630-658.
layout(local_size_x=64) in;
void main() {
    uint group = gl_WorkGroupID.x;
    if (uint(gStream.length()) < gsHeader || group >= gScan.PageCount) return;
    uint lane = gl_LocalInvocationID.x;
    uint page = gScan.FirstPage + group;
    GeometryResource r = GeometryResource(gScan.Resource,uvec2(gScan.GenerationLo,gScan.GenerationHi),
        uvec2(gScan.SnapshotLo,gScan.SnapshotHi));
    uint dir, maps;
    GeometryPage p;
    if (page < gScan.FirstPage || !geoResource(r,dir,maps) || !geoResolvePage(r,dir,maps,page,p)) {
        if (lane == 0u) gsError(1u,~0u,page,~0u,~0u);
        return;
    }
    for (uint j=lane; j<p.count; j+=gl_WorkGroupSize.x) {
        uint id = gPool[p.base+4u+j*4u];
        uint index = atomicAdd(gStream[0],1u);
        if (index >= gsCapacity()) continue;
        uint base = gsHeader + gsStride*index;
        gStream[base] = id;
        gStream[base+1u] = page;
        gStream[base+2u] = j;
        gStream[base+3u] = r.id;
        gStream[base+4u] = r.generation.x;
        gStream[base+5u] = r.generation.y;
        gStream[base+6u] = r.snapshot.x;
        gStream[base+7u] = r.snapshot.y;
    }
}
