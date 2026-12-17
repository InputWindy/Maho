#version 450
// GPAG v1 local fetch shared by rasterization and surface consumers.
// See docs/ue_distill/GeometryGpuFetch.md and GeometryLossless.md.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

struct GeometryResource {
    uint id;
    uvec2 generation;
    uvec2 snapshot;
};
struct GeometryPage {
    uint base;
    uint slot;
    uvec2 generation;
    uint bytes;
    uint count;
};
struct GeometryCluster {
    uint directory;
    uint base;
    uint page;
    uint index;
    uint slot;
    uint vertices;
    uint faces;
    uint endBit;
};

bool geoRange(uint start, uint count, uint size) {
    return start <= size && count <= size - start;
}

// Table offsets are in words. Validate the whole resource before deriving
// any subordinate offsets. Generation zero and slot ~0u are reserved.
bool geoResource(GeometryResource r, out uint dir, out uint maps) {
    uint n = gTable.length(), d = gDirectory.length();
    if (n < 8u || gTable[0] != 1u || uvec2(gTable[1],gTable[2]) != r.snapshot ||
        r.snapshot == uvec2(0) || r.generation == uvec2(0) ||
        gTable[3] > (n - 8u)/8u || r.id >= gTable[3]) return false;
    uint entry = 8u + r.id * 8u;
    if (uvec2(gTable[entry],gTable[entry+1u]) != r.generation) return false;
    dir = gTable[entry+2u];
    uint words = gTable[entry+3u];
    maps = gTable[entry+4u];
    if (words < 28u || !geoRange(dir,words,d) || maps > n) return false;
    uint pages = gDirectory[dir+25u], sections = gDirectory[dir+17u];
    uint rows = (words - 28u) / 20u;
    return pages == gTable[entry+5u] && pages <= (n - maps)/6u &&
        gDirectory[dir+26u] == 65536u && gDirectory[dir+27u] == 128u &&
        sections <= rows && gDirectory[dir+21u] <= rows - sections;
}

// Page addressing has two independent identities. An address from a stale
// map must never dereference the next owner's slot, even within one frame.
bool geoResolvePage(GeometryResource r, uint dir, uint maps, uint page, out GeometryPage p) {
    if (page >= gDirectory[dir+25u]) return false;
    uint m = maps + page * 6u;
    p.slot = gTable[m];
    p.generation = uvec2(gTable[m+1u],gTable[m+2u]);
    p.bytes = gTable[m+3u];
    p.count = gTable[m+4u];
    if (gTable[m+5u] != 1u || p.generation == uvec2(0) ||
        p.bytes > 65536u || (p.bytes & 15u) != 0u ||
        p.count == 0u || p.count > 128u || p.bytes < (p.count + 1u) * 16u) return false;
    uint n = gTable.length(), owners = gTable[4];
    if (owners > n || gTable[5] > (n - owners)/8u || p.slot >= gTable[5] ||
        p.slot >= uint(gPool.length()) / 16384u) return false;
    uint owner = owners + p.slot*8u;
    if (gTable[owner] != r.id || uvec2(gTable[owner+1u],gTable[owner+2u]) != r.generation ||
        gTable[owner+3u] != page || uvec2(gTable[owner+4u],gTable[owner+5u]) != p.generation)
        return false;
    p.base = p.slot * 16384u;
    return gPool[p.base] == 0x31475047u && gPool[p.base+1u] == page &&
        gPool[p.base+2u] == p.count && gPool[p.base+3u] == p.bytes;
}

// NaniteDataDecode.ush:463-529,587-646, GPAG record/stride equivalents.
// The mapping and owner data must stay immutable for the entire dispatch.
bool geoCluster(GeometryResource r, uint id, out GeometryCluster c) {
    uint maps;
    if (!geoResource(r,c.directory,maps) || id >= gDirectory[c.directory+21u]) return false;
    uint record = c.directory + 28u + 20u * (gDirectory[c.directory+17u] + id);
    c.page = gDirectory[record];
    c.index = gDirectory[record+1u];
    GeometryPage p;
    if (!geoResolvePage(r,c.directory,maps,c.page,p) || c.index >= p.count) return false;
    c.slot = p.slot;
    uint e = p.base + 4u + c.index*4u;
    uint start = gPool[e+1u], bytes = gPool[e+2u];
    if (gPool[e] != id || gPool[e+3u] != 0u || ((start | bytes) & 15u) != 0u ||
        bytes != gDirectory[record+7u] || bytes < 320u || start < 16u*(p.count+1u) ||
        !geoRange(start,bytes,p.bytes)) return false;
    c.base = p.base + start/4u;
    c.vertices = gPool[c.base+1u];
    c.faces = gPool[c.base+2u];
    uint bits = gPool[c.base+3u];
    if (gPool[c.base] != 0x31434c47u ||
        c.vertices == 0u || c.vertices > 256u || c.vertices != gDirectory[record+5u] ||
        c.faces == 0u || c.faces > 128u || c.faces != gDirectory[record+6u] ||
        bits > (31u*c.vertices + 6u*c.faces)*32u) return false;
    c.endBit = 312u*8u + bits;
    uint guard = (c.endBit+31u)/32u;
    if ((guard/4u + 1u)*16u != bytes || gPool[c.base+guard] != 0u) return false;
    return true;
}

// UE 5.6 BitStreamReaderImplementation.ush:25-74 and BitPacking.ush:135-157.
// Keep original finite float bits, including subnormal values and signed zero.
bool geoWord(GeometryCluster c, uint column, uint row, out uint value) {
    if (column >= 37u) return false;
    uint count = column < 31u ? c.vertices : c.faces;
    if (row >= count) return false;
    uint desc = c.base + 4u + column*2u;
    uint key = gPool[desc], field = gPool[desc+1u];
    uint width = field >> 24, bit = field & 0xffffffu;
    if (width > 32u || bit < 312u*8u || !geoRange(bit,width*count,c.endBit)) return false;
    if (width != 0u) {
        bit += width*row;
        uint shift = bit & 31u, addr = c.base + bit/32u;
        uint delta = gPool[addr] >> shift;
        if (width + shift > 32u) delta |= gPool[addr+1u] << (32u-shift);
        if (width < 32u) delta &= (1u << width)-1u;
        if (delta > ~key) return false;
        key += delta;
    }
    if (column >= 3u && column < 31u) {
        value = (key >> 31) != 0u ? (key ^ 0x80000000u) : ~key;
        return (value & 0x7f800000u) != 0x7f800000u;
    }
    value = key;
    return true;
}

// Raw attributes preserve the stream layout and tangent parity. Callers use
// the section's source flags, mask and auxiliary descriptors at +3,+6,+7.
bool geoSection(GeometryCluster c, uint section, out uint descriptor) {
    if (section >= gDirectory[c.directory+17u]) return false;
    descriptor = c.directory + 28u + section*20u;
    return true;
}

bool geoPosition(GeometryCluster c, uint vertex, out uvec3 position) {
    for (uint i=0u; i<3u; ++i)
        if (!geoWord(c,3u+i,vertex,position[i])) return false;
    return true;
}

bool geoVertex(GeometryCluster c, uint vertex, out uint words[31], out uint field) {
    for (field=0u; field<31u; ++field)
        if (!geoWord(c,field,vertex,words[field])) return false;
    uint section;
    field = 0u;
    if (!geoSection(c,words[0],section)) return false;
    field = 2u;
    return words[2] < gDirectory[c.directory+18u];
}

// As in NaniteVertexFetch.ush:8-119 the triangle and local vertex share
// one index space. Winding correction is an instance/view operation.
bool geoTriangle(GeometryCluster c, uint face, out uint words[6], out uint field) {
    for (field=31u; field<37u; ++field)
        if (!geoWord(c,field,face,words[field-31u])) return false;
    uint section;
    field = 31u;
    if (!geoSection(c,words[0],section)) return false;
    for (field=33u; field<36u; ++field) {
        uint vertexSection;
        if (!geoWord(c,0u,words[field-31u],vertexSection) || vertexSection != words[0]) return false;
    }
    field = 36u;
    return words[5] <= 1u;
}

bool geoTrianglePositions(GeometryCluster c, uint face, out uint words[6],
                          out uvec3 corners[3], out uint field) {
    if (!geoTriangle(c,face,words,field)) return false;
    for (uint k=0u; k<3u; ++k) {
        field = 33u+k;
        if (!geoPosition(c,words[k+2u],corners[k])) return false;
    }
    return true;
}
