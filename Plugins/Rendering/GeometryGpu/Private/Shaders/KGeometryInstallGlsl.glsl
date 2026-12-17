#version 450
// GPU counterpart of NaniteStreamingManager.cpp:1774-1865 and
// NaniteStreaming.usf:16-54. GPAG has independent parent-flag and slot arrays.
void main() {
    uint r,g,bits;
    if (!gwPop(true,r,g,bits)) return;
    atomicAdd(gStream[1],1u);
    uint d = gcDir(r), row = gcGroups(d)+g*4u;
    uint first = gDirectory[row], parents = gDirectory[row+1u];
    uint start = gcParts(d)+4u*gDirectory[row+2u], n = gDirectory[row+3u];
    bool expose = true;
    for (uint i=0u; i<parents && expose; ++i) {
        uint ancestor = gDirectory[gcClusters(d)+(first+i)*20u+4u];
        expose = ancestor == ~0u || gState[gcExpanded(r,ancestor)] != 0u;
    }
    for (uint i=0u; i<n && expose; ++i)
        expose = gState[gcReady(r,gDirectory[start+4u*i+1u])] != 0u;
    uint index = gcExpanded(r,g);
    if (expose == (gState[index] != 0u)) return;
    gState[index] = expose ? 1u : 0u;
    for (uint i=0u; i<parents; ++i) gState[gcLeaf(r,first+i)] = expose ? 0u : 1u;
    for (uint i=0u; i<n; ++i) gwPatch(r,start+4u*i,expose);
    uint rec = gcGroup(r,g);
    for (uint i=0u; i<gLinks[rec+2u]; ++i) gwPushGroup(r,gLinks[gLinks[rec+1u]+i],1u);
}
