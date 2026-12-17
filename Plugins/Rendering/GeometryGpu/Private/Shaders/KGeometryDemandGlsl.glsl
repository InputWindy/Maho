#version 450
// Seeds remain separate even when two views request the same refinement.
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= gWork.Demands) return;
    uint s = gWork.Changes*8u+4u*i;
    uint r = gSeeds[s], g = gSeeds[s+1u];
    GeometryResource ref = GeometryResource(r,uvec2(gSeeds[s+2u],gSeeds[s+3u]),gwSnapshot());
    uint d,maps;
    if (!geoResource(ref,d,maps) || g >= gDirectory[d+22u]) { gwFault(4u); return; }
    uint mask = 1u<<i;
    gwPushGroup(r,g,mask);
    for (uint j=0u; j<gDirectory[d+19u]; ++j) gwFeedback(r,j,mask);
}
