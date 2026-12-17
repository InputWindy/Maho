#version 450
// NaniteRasterizer.ush:28-179. A single lane traverses one small face.
// Every covered sample enters the same mask and depth logic as hardware.
layout(local_size_x=64) in;

void main() {
    uint n=vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    uint header=drBinHeader();
    if (n>=drTarget[header+1u]) return;
    uint key=drTarget[drFaceAddress(true,n)];
    uvec2 triangle=drTriangleKey(key);
    drCount(header+6u,1u,triangle);
    VfCluster c;
    VfFace t;
    uint error=drOpen(triangle,c,t);
    if (error!=0u) { drFault(error,triangle,0u); return; }
    DrScreen screen;
    uint reason;
    if (!drRoute(c,t,screen,reason) || reason!=0u || (key>>29u)!=0u) {
        drFault(30u,triangle,reason);
        return;
    }

    DrEdges e=drSetup(screen.point[0],screen.point[1],screen.point[2]);
    if (e.area==0) { drCount(header+7u,1u,triangle); return; }
    bool front=e.area<0; // CCW on a positive-height Vulkan viewport

    // Half-open bound at pixel centres. The software domain is entirely
    // inside the six clip planes, so valid centres also lie in the viewport.
    ivec2 lo=(screen.lo+DR_HALF-1)/DR_SUBPIXEL;
    ivec2 end=(screen.hi+DR_HALF-1)/DR_SUBPIXEL;
    if (any(greaterThanEqual(lo,end))) return;
    ivec2 origin=lo*DR_SUBPIXEL+DR_HALF;
    ivec3 start=drWeights(e,screen.point,origin);
    ivec3 dx=-ivec3(e.e0.y,e.e1.y,e.e2.y)*DR_SUBPIXEL;
    ivec3 dy=ivec3(e.e0.x,e.e1.x,e.e2.x)*DR_SUBPIXEL;
    vec3 z=drCornerZ(screen);
    for (int y=lo.y;y<end.y;++y) {
        ivec3 edge=start+(y-lo.y)*dy;
        for (int x=lo.x;x<end.x;++x) {
            ivec3 weights=edge+(x-lo.x)*dx;
            if (all(greaterThanEqual(weights,e.threshold))) {
                ivec2 p=ivec2(x,y)*DR_SUBPIXEL+DR_HALF;
                drCover(triangle,t.binding,front,vec2(x,y)+0.5,drInterpolate(screen.point,z,p,weights));
            }
        }
    }
}
