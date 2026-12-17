#version 450
// Diagnostic enumeration of the finest available cut. Visibility passes
// traverse only visible nodes using these same addresses and streaming flags.
void main() {
    uint r = gWork.Resource, i = gl_GlobalInvocationID.x;
    if (!gcValid(gwResource(r))) return;
    uint d = gcDir(r);
    if (i >= gDirectory[d+23u]) return;
    uint part = gcParts(d)+4u*i, g = gDirectory[part];
    bool exposed = g == ~0u || gState[gcExpanded(r,g)] != 0u;
    GeometryPage page;
    if (!exposed) {
        if (gState[gcAddress(r,gDirectory[part+3u])] != ~0u) gwFault(7u);
        return;
    }
    if (!gcPartLoaded(r,part,page)) { gwFault(8u); return; }
    uint range = gDirectory[part+2u], start = range&65535u, n = range>>16;
    if (!geoRange(start,n,page.count)) { gwFault(9u); return; }
    for (uint j=0u; j<n; ++j) {
        uint c = gPool[page.base+4u+4u*(start+j)];
        if (c >= gDirectory[d+21u]) { gwFault(10u); return; }
        if (gState[gcLeaf(r,c)] == 0u) continue;
        uint task = atomicAdd(gStream[6],1u);
        if (task >= gWork.SampleLimit) { atomicAdd(gStream[11],1u); gwFault(11u); continue; }
        uint a = gWork.SampleBase+task*51u;
        gStream[a] = r;
        gStream[a+1u] = c;
        gStream[a+2u] = page.slot;
    }
}
