#version 450
// Only the parent clusters' consuming groups are ancestors. A co-packed
// part does not add its entire lineage. Propagation runs from fine to coarse.
void main() {
    uint r,g,bits;
    if (!gwPop(true,r,g,bits)) return;
    atomicAdd(gStream[2],1u);
    uint d = gcDir(r), row = gcGroups(d)+g*4u;
    for (uint i=0u; i<gDirectory[row+1u]; ++i) {
        uint ancestor = gDirectory[gcClusters(d)+(gDirectory[row]+i)*20u+4u];
        if (ancestor != ~0u) gwPushGroup(r,ancestor,bits);
    }
    for (uint i=0u; i<gDirectory[row+3u]; ++i)
        gwFeedback(r,gDirectory[gcParts(d)+(gDirectory[row+2u]+i)*4u+1u],bits);
}
