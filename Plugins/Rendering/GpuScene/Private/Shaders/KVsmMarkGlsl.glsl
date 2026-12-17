#version 450
// VirtualShadowMapPageMarking.usf:87-157,610-654. All claimants
// set the same bit. The first writer accounts for this unique request.
void vsMark(uint level,uvec2 page,uint flag) {
    uint old=atomicOr(vMeta[vsAddress(level,page)],flag);
    if ((old&flag)!=0u) return;
    bool primary=flag==VS_REQUEST;
    vsCount(primary?6u:35u,1u);
    uint base=vsLevel(level);
    vsCount(base+(primary?9u:10u),1u);
    if (old!=0u) vsCount(base+11u,1u);
}

void vsRequest(uint level,uvec2 page) {
    vsMark(level,page,VS_REQUEST);
    // Precompute an immediate coarser option. In the ordinary case
    // (all primary requests fit) this creates no extra raster work.
    if (level+1u<VS_LEVELS) vsMark(level+1u,vsParent(level,page),VS_ANCESTOR);
}

void main() {
    uint pixel=vsThread(),light=vMeta[4];
    if (pixel>=lgWork.Width*lgWork.Height || light==0u) return;
    uint slot=light-1u,base=shRequest(pixel);
    if ((shBuffer[base+(slot>>5u)]&(1u<<(slot&31u)))==0u) return;
    uint level;
    vec3 projected;
    if (!vsReceiver(pixel,level,projected)) { vsFault(8u); return; }
    vec2 address=projected.xy/float(VS_PAGE);
    uvec2 page=uvec2(address);
    vsRequest(level,page);
    // Array.cpp:118-124. Dilation is measured in page fractions.
    uint lane=gl_LocalInvocationID.x;
    vec2 border=0.05*vec2((lane&1u)!=0u?1.0:-1.0,(lane&2u)!=0u?1.0:-1.0);
    for (int signIndex=-1;signIndex<=1;signIndex+=2) {
        uvec2 other=uvec2(clamp(address+float(signIndex)*border,vec2(0.0),vec2(VS_DIM-1u)));
        if (other!=page) vsRequest(level,other);
    }
}
