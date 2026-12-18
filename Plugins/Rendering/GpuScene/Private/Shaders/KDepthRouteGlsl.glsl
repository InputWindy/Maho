#version 450
// UE 5.6.1 NaniteRasterizer.usf:207-216,254-260, NaniteCullRaster.cpp:165-170,
// NaniteClusterCulling.usf:288-338. Route a complete cluster from the
// directory bounds and its maximum edge length. No vertex is decoded.
const uint DR_CLIP=1u;
const uint DR_SPAN=2u;
const uint DR_POLICY=4u;

// Same maximum column length as vcStretch (KViewLodGlsl.glsl:7-15). The
// depth push block has no NearZ/PixelError fields, so the cluster route
// keeps the two helpers local instead of pulling in the whole view LOD unit.
float drAxisLength(vec3 v) {
    vec3 m=abs(v);
    float top=max(m.x,max(m.y,m.z));
    return top==0.0?0.0:top*length(v/top);
}

float drStretch(VcTransform t) {
    return max(drAxisLength(t.axes[0]),max(drAxisLength(t.axes[1]),drAxisLength(t.axes[2])));
}

// The six clip planes are linear in the local position, so the convex AABB
// is inside the frustum exactly when its eight projected corners are. The
// directory bounds are rounded outward by the builder and every vertex of
// the cluster lies inside them; the projected bounding box of those corners
// therefore bounds every vertex in the 8-bit subpixel grid.
//
// With a valid clip w and L = MaxEdgeLength * stretch, an edge's projected
// pixel span is at most (|Scale| + 1) * L * (0.5 * extent) / minW per axis,
// because the normalised device x coordinate of either endpoint is bounded
// by one. Taking the smaller of the cluster span and that edge bound is
// therefore a strict upper bound for every triangle of the cluster, which
// keeps DR_MAX_SPAN overflow impossible in the software rasterizer.
uint drClusterReason(VfCluster c) {
    VcTransform t=vcTransform(c.scene);
    vec3 lower=vcVector(c.record+8u);
    vec3 upper=vcVector(c.record+12u);
    vec2 scale=vec2(vfWork.Width,vfWork.Height)*float(DR_SUBPIXEL)*0.5;
    const float minimumW=uintBitsToFloat(0x0c800000u);
    const float maximumW=uintBitsToFloat(0x7e800000u);
    ivec2 clusterLo=ivec2(0x7fffffff);
    ivec2 clusterHi=ivec2(-0x7fffffff);
    float minW=maximumW;
    for (uint i=0u;i<8u;++i) {
        vec3 point=mix(lower,upper,notEqual(uvec3(i)&uvec3(1u,2u,4u),uvec3(0u)));
        DrProjection projection;
        vec4 h=drProject(t,point,projection);
        float w=h.w;
        if (any(isnan(h)) || any(isinf(h)) || w<minimumW || w>maximumW ||
            any(greaterThan(abs(h.xy),vec2(w))) || h.z<0.0 || h.z>w)
            return DR_CLIP;
        minW=min(minW,w);
        precise vec2 ndc=h.xy/w;
        precise vec2 subpixel=ndc*scale+scale;
        ivec2 corner=ivec2(roundEven(subpixel));
        clusterLo=min(clusterLo,corner);
        clusterHi=max(clusterHi,corner);
    }
    ivec2 span=clusterHi-clusterLo;
    bool over64=any(greaterThan(span,ivec2(64*DR_SUBPIXEL)));
    bool over32=any(greaterThan(span,ivec2(32*DR_SUBPIXEL)));
    float maxEdge=uintBitsToFloat(gDirectory[c.record+11u]);
    if (maxEdge>0.0) {
        float length=maxEdge*drStretch(t);
        float edgeX=(abs(vfWork.ScaleX)+1.0)*length*(0.5*float(vfWork.Width))/minW;
        float edgeY=(abs(vfWork.ScaleY)+1.0)*length*(0.5*float(vfWork.Height))/minW;
        // Integer cluster span compared against exact subpixel thresholds,
        // combined with the strict projected-edge upper bound per axis.
        // A non-finite or rounded-up bound fails the <= test and stays on
        // the conservative hardware side.
        over64=(span.x>64*DR_SUBPIXEL && !(edgeX<=64.0)) ||
               (span.y>64*DR_SUBPIXEL && !(edgeY<=64.0));
        over32=(span.x>32*DR_SUBPIXEL && !(edgeX<=32.0)) ||
               (span.y>32*DR_SUBPIXEL && !(edgeY<=32.0));
    }
    if (over64) return DR_SPAN;
    if (vfWork.Count==1u && over32) return DR_POLICY;
    return 0u;
}
