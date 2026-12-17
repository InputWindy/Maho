#version 450
// Page dependency depth increases strictly along every reverse edge.
void main() {
    uint r,p,bits;
    if (!gwPop(false,r,p,bits)) return;
    atomicAdd(gStream[0],1u);
    uint d = gcDir(r), rec = gcPage(r,p), ready = gcReady(r,p);
    bool available = gTable[gcMaps(r)+6u*p+5u] == 1u;
    GeometryPage mapped;
    if (available && !geoResolvePage(gwResource(r),d,gcMaps(r),p,mapped)) {
        gwFault(2u);
        available = false;
    }
    for (uint i=0u; i<gLinks[rec+2u] && available; ++i)
        available = gState[gcReady(r,gLinks[gLinks[rec+1u]+i])] != 0u;
    if (available == (gState[ready] != 0u)) return;
    gState[ready] = available ? 1u : 0u;
    if (p < gDirectory[d+19u]) {
        if (!available) gwFault(3u);
        else atomicAdd(gState[2],1u);
    }
    for (uint i=0u; i<gLinks[rec+4u]; ++i)
        gwPushPage(r,gLinks[gLinks[rec+3u]+i]);
    for (uint i=0u; i<gLinks[rec+6u]; ++i) {
        uint part = gcParts(d)+4u*gLinks[gLinks[rec+5u]+i];
        uint g = gDirectory[part];
        if (g == ~0u) gwPatch(r,part,available);
        else gwPushGroup(r,g,1u);
    }
}
