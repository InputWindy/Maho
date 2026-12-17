#version 450
layout(location=0) flat in uvec2 drTriangle;
layout(location=1) flat in uvec3 drBinding;
layout(location=2) flat in ivec2 drPoints[3];
layout(location=5) flat in vec3 drDepths;
layout(location=6) flat in uint drDomain;

// Fixed hardware faces retain native depth off trusted original edges.
// An unsafe third corner does not change the value on a shared segment.
// Test bounds before any products, even for faces spanning the viewport.
float drHardwareZ(ivec2 p) {
    for (int i=0;i<3;++i) {
        if ((drDomain&(1u<<i))==0u) continue;
        ivec2 a=drPoints[i];
        if (p==a) return drDepths[i];
        int j=(i+1)%3;
        if ((drDomain&(1u<<j))==0u) continue;
        ivec2 b=drPoints[j];
        if (a==b || any(greaterThan(abs(b-a),ivec2(DR_MAX_SPAN))) ||
            any(lessThan(p,min(a,b))) || any(greaterThan(p,max(a,b)))) continue;
        if (drEdge(b-a,p-a)==0) return drSegmentZ(a,b,drDepths[i],drDepths[j],p);
    }
    return gl_FragCoord.z;
}

// A covered sample on a switchable face must agree with the software
// grid. Report contradictions as frame faults, never a coverage discard.
bool drPlaneZ(ivec2 p,out float z) {
    ivec2 a=drPoints[0],b=drPoints[1],c=drPoints[2];
    ivec2 lo=min(a,min(b,c)),hi=max(a,max(b,c));
    if (any(greaterThan(hi-lo,ivec2(DR_MAX_SPAN))) ||
        any(lessThan(p,lo)) || any(greaterThan(p,hi))) return false;
    DrEdges e=drSetup(a,b,c);
    if (e.area==0 || (e.area<0)!=gl_FrontFacing) return false;
    ivec3 weights=drWeights(e,drPoints,p);
    if (any(lessThan(weights,e.threshold))) return false;
    z=drInterpolate(drPoints,drDepths,p,weights);
    return true;
}

void main() {
    if (gl_HelperInvocation) return;
    float z=gl_FragCoord.z;
    if (drDomain!=0u) {
        ivec2 p=ivec2(gl_FragCoord.xy)*DR_SUBPIXEL+DR_HALF;
        if ((drDomain&DR_PLANE)!=0u) {
            if (!drPlaneZ(p,z)) {
                drFault(35u,drTriangle,uint(gl_FragCoord.y)*vfWork.Width+uint(gl_FragCoord.x));
                return;
            }
        } else z=drHardwareZ(p);
    }
    drCover(drTriangle,GsSection(drBinding.x,drBinding.y,drBinding.z),gl_FrontFacing,
            gl_FragCoord.xy,z);
}
