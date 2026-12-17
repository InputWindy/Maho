#version 450
// TEX8 exact table words. Header, resource and layer records, mip tile
// offsets, per-slot owner and per-page mapping. Zero slot code means absent.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
uint vtResource(uint r) { return 16u+12u*r; }
uint vtOwner(uint s) { return vtTable[2]+6u*s; }
uint vtIndex(uint r,uint p) { return vtTable[vtResource(r)+10u]+p-1u; }
uint vtEntry(uint index) { return vtTable[3]+index*3u; }
uvec2 vtPair(uint i) { return uvec2(vtTable[i],vtTable[i+1u]); }
void vtFault(uint code) { atomicCompSwap(vtFeedback[1],0u,code); }

// Each texture generation belongs to one immutable registration. The
// reverse mapping proves that a stale page cannot read a reassigned slot.
bool vtOwned(uint r,uint p,uint s,uvec2 gen) {
    if (s>=vtTable[4] || gen==uvec2(0u)) return false;
    uint o=vtOwner(s);
    return vtTable[o]==r && vtPair(o+1u)==vtPair(vtResource(r)) &&
        vtTable[o+3u]==p && vtPair(o+4u)==gen;
}
