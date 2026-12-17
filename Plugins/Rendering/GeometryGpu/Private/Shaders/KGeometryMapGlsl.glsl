#version 450
// Unique writes to distinct owners and mappings. An unmap cannot share
// a submission with a reuse. The previous snapshot is no longer addressable.
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i == 0u) {
        gTable[1] = gWork.SnapshotLo;
        gTable[2] = gWork.SnapshotHi;
        gState[0] = 0u;
    }
    if (i >= gWork.Changes) return;
    uint s = 8u*i, r = gSeeds[s], p = gSeeds[s+1u], slot = gSeeds[s+2u];
    uint m = gcMaps(r)+6u*p, o = gTable[4]+8u*slot;
    bool upload = gSeeds[s+5u] != 0u;
    uvec2 gen = gcGeneration(r);
    gTable[m] = upload ? slot : ~0u;
    gTable[m+1u] = upload ? gSeeds[s+3u] : 0u;
    gTable[m+2u] = upload ? gSeeds[s+4u] : 0u;
    gTable[m+3u] = gSeeds[s+5u];
    gTable[m+4u] = gSeeds[s+6u];
    gTable[m+5u] = upload ? 1u : 0u;
    gTable[o] = upload ? r : ~0u;
    gTable[o+1u] = upload ? gen.x : 0u;
    gTable[o+2u] = upload ? gen.y : 0u;
    gTable[o+3u] = upload ? p : ~0u;
    gTable[o+4u] = upload ? gSeeds[s+3u] : 0u;
    gTable[o+5u] = upload ? gSeeds[s+4u] : 0u;
    gwPushPage(r,p);
}
