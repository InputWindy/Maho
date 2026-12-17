#version 450
// UE 5.6.1 NaniteRasterizer.usf:207-216,254-260,
// NaniteRasterizationCommon.ush:54-60. Maho already flips Y in the
// projection. The grid requires an 8-bit, positive, zero-origin viewport
// and size <= 32768. Fixed coordinates fit in 24 significant bits.
const uint DR_CLIP=1u;
const uint DR_SPAN=2u;
const uint DR_SNAP=3u;
const uint DR_POLICY=4u;

struct DrScreen {
    vec4 clip[3];
    ivec2 point[3];
    uint trusted;
    ivec2 lo;
    ivec2 hi;
};

// Both binning and execution operate on the same vertex factory, original
// face and mirrored order. A non-finite position fails the entire frame,
// even when another corner already requires hardware clipping.
bool drRoute(VfCluster c,VfFace t,out DrScreen screen,out uint reason) {
    uvec3 order=vfOrder(c.scene,false);
    vec2 extent=vec2(vfWork.Width,vfWork.Height)*float(DR_SUBPIXEL);
    vec2 scale=extent*0.5;
    // Budget reciprocal/multiply, viewport scale and translate, possible
    // FTZ, and both rounding sequences in full-extent units. A half-step
    // anywhere inside this interval is unsafe even when ties round to even.
    // At 4096 pixels on either axis this excludes the entire viewport.
    const float u=1.0/16777216.0;
    const float gamma8=(8.0*u)/(1.0-8.0*u);
    vec2 error=extent*gamma8;
    reason=0u;
    screen.trusted=0u;
    for (uint i=0u;i<3u;++i) {
        vec4 h;
        if (!drClip(c,t.words[2u+order[i]],h)) return false;
        screen.clip[i]=h;
        float w=h.w;
        // 2^-102 .. 2^126 keeps 1/w normal. Flushing an input smaller
        // than 2^-126 perturbs x/w or y/w by at most 2^-24 in this domain.
        // Preserve independent endpoints when the third corner needs
        // clipping. Never divide or convert the unsafe corner to fixed.
        if (w<uintBitsToFloat(0x0c800000u) || w>uintBitsToFloat(0x7e800000u) ||
            any(greaterThan(abs(h.xy),vec2(w))) || h.z<0.0 || h.z>w) {
            reason=DR_CLIP;
            screen.point[i]=ivec2(0);
            continue;
        }
        precise vec2 ndc=h.xy/w;
        precise vec2 subpixel=ndc*scale+scale;
        screen.point[i]=ivec2(roundEven(subpixel));
        if (all(greaterThan(abs(fract(subpixel)-0.5),error))) screen.trusted|=1u<<i;
    }
    if (reason!=0u) return true;
    screen.lo=min(screen.point[0],min(screen.point[1],screen.point[2]));
    screen.hi=max(screen.point[0],max(screen.point[1],screen.point[2]));
    ivec2 span=screen.hi-screen.lo;
    // NaniteRasterizer.ush:60-81 bounds traversal to 64x64. Check the
    // complete footprint before allocating: no software triangle is cut.
    // NaniteCullRaster.cpp:165-170 supplies the separate 32 pixel policy.
    if (any(greaterThan(span,ivec2(DR_MAX_SPAN)))) reason=DR_SPAN;
    else if (screen.trusted!=DR_ALL_CORNERS) reason=DR_SNAP;
    else if (vfWork.Count==1u && any(greaterThan(span,ivec2(32*DR_SUBPIXEL)))) reason=DR_POLICY;
    return true;
}

vec3 drCornerZ(DrScreen screen) {
    vec3 z=vec3(0.0);
    for (uint i=0u;i<3u;++i)
        if ((screen.trusted&(1u<<i))!=0u) z[i]=drDeviceZ(screen.clip[i].zw);
    return z;
}
