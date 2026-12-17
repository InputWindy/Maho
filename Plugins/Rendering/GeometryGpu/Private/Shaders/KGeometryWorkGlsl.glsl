#version 450
// Per-layer sparse worklists, following NaniteHierarchyTraversal.ush:93-113,
// 365-403. Capacity is the exact registration-time count of vertices at this
// topological depth. No work group spins waiting for another work group.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
uvec2 gwSnapshot() { return uvec2(gWork.SnapshotLo,gWork.SnapshotHi); }
GeometryResource gwResource(uint r) { return GeometryResource(r,gcGeneration(r),gwSnapshot()); }

void gwFault(uint code) {
    atomicOr(gState[1],1u);
    if (atomicAdd(gStream[4],1u) == 0u) gStream[5] = code;
}
void gwPush(uint q, uint mark, uint r, uint id, uint bits) {
    if (atomicOr(gState[mark],bits) != 0u) return;
    uint i = atomicAdd(gState[q],1u);
    if (i >= gState[q+2u]) {
        atomicAdd(gStream[11],1u);
        gwFault(1u);
        return;
    }
    gState[q+3u+i*2u] = r;
    gState[q+4u+i*2u] = id;
}
void gwPushGroup(uint r, uint g, uint bits) {
    gwPush(gLinks[gcGroup(r,g)],gcLink(r,7u)+g,r,g,bits);
}
void gwPushPage(uint r, uint p) {
    gwPush(gLinks[gcPage(r,p)],gcLink(r,6u)+p,r,p,1u);
}
void gwFeedback(uint r, uint p, uint bits) {
    gwPush(gWork.Tasks,gcLink(r,6u)+p,r,p,bits);
}
bool gwPop(bool group, out uint r, out uint id, out uint bits) {
    uint q = gWork.Queue, i = gl_GlobalInvocationID.x;
    if (i >= gState[q+1u]) return false;
    r = gState[q+3u+i*2u];
    id = gState[q+4u+i*2u];
    uint mark = gcLink(r,group ? 7u : 6u)+id;
    bits = gState[mark];
    gState[mark] = 0u;
    return true;
}
void gwPatch(uint r, uint part, bool expose) {
    uint a = gcAddress(r,gDirectory[part+3u]);
    uint m = gcMaps(r)+6u*gDirectory[part+1u];
    gState[a] = expose ? gTable[m] : ~0u;
    gState[a+1u] = expose ? gTable[m+1u] : 0u;
    gState[a+2u] = expose ? gTable[m+2u] : 0u;
    gState[a+3u] = expose ? (gDirectory[part+2u]&65535u) : ~0u;
}
