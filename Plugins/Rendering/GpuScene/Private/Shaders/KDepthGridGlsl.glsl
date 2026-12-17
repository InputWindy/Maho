#version 450
// UE 5.6.1 NaniteRasterizer.ush:28-129, NaniteRasterizationCommon.ush:
// 311-315. See docs/ue_distill/RenderRasterDepthAgreement.md for the
// separation of coverage, affine depth and perspective attributes.
const uint DR_GRID_BITS=8u;
const int DR_SUBPIXEL=1<<DR_GRID_BITS;
const int DR_HALF=DR_SUBPIXEL/2;
const int DR_MAX_SPAN=64*DR_SUBPIXEL;
// Bits 0..2 indicate independently trusted projected corners. A complete
// bounded triangle also admits a plane, even on a policy hardware draw.
const uint DR_ALL_CORNERS=7u;
const uint DR_PLANE=8u;

int drEdge(ivec2 d,ivec2 p) {
    return d.x*p.y-d.y*p.x;
}

int drThreshold(ivec2 d) {
    return d.y<0 || (d.y==0 && d.x>0)?0:1;
}

struct DrEdges {
    int area;
    ivec2 e0;
    ivec2 e1;
    ivec2 e2;
    ivec3 threshold;
};

// Positive-height viewport. Keep the top-left fill bias out of weights.
// Call only after bounding each axis by DR_MAX_SPAN. With the sample in
// the box, each determinant fits in signed 32 bits (at most 2^29).
DrEdges drSetup(ivec2 a,ivec2 b,ivec2 c) {
    int area=drEdge(b-a,c-a);
    int winding=area<0?-1:1;
    ivec2 e0=(c-b)*winding,e1=(a-c)*winding,e2=(b-a)*winding;
    return DrEdges(area,e0,e1,e2,ivec3(drThreshold(e0),drThreshold(e1),drThreshold(e2)));
}

ivec3 drWeights(DrEdges e,ivec2 point[3],ivec2 p) {
    return ivec3(drEdge(e.e0,p-point[1]),drEdge(e.e1,p-point[2]),drEdge(e.e2,p-point[0]));
}

float drDeviceZ(vec2 zw) {
    // Near z=w evaluate the complement so division error cannot push
    // the result beyond one. The far endpoint remains exactly zero.
    precise float halfW=0.5*zw.y;
    if (zw.x<=halfW) {
        precise float z=zw.x/zw.y;
        return z;
    }
    precise float gap=zw.y-zw.x;
    precise float complement=gap/zw.y;
    precise float z=1.0-complement;
    return z;
}

// Use the larger weight's endpoint as origin: the multiplier is at most
// one half, and a constant depth is reproduced exactly.
float drBlend(float a,float b,float wa,float wb) {
    bool first=wa>=wb;
    float origin=first?a:b;
    precise float total=wa+wb;
    precise float t=(first?wb:wa)/total;
    precise float delta=(first?b:a)-origin;
    precise float offset=delta*t;
    precise float z=origin+offset;
    return z;
}

// The centre lies on a nonzero segment. Cancel the opposite corner's
// area factor before conversion to float. Sorting the endpoints fixes the
// evaluation order even at the midpoint of a reversed shared edge.
float drSegmentZ(ivec2 a,ivec2 b,float za,float zb,ivec2 p) {
    if (p==a) return za;
    if (p==b) return zb;
    ivec2 span=abs(b-a);
    int axis=span.x>=span.y?0:1;
    if (a[axis]<b[axis])
        return drBlend(za,zb,float(b[axis]-p[axis]),float(p[axis]-a[axis]));
    return drBlend(zb,za,float(a[axis]-p[axis]),float(p[axis]-b[axis]));
}

float drInterpolate(ivec2 point[3],vec3 z,ivec2 p,ivec3 weights) {
    if (weights.x==0) return drSegmentZ(point[1],point[2],z.y,z.z,p);
    if (weights.y==0) return drSegmentZ(point[2],point[0],z.z,z.x,p);
    if (weights.z==0) return drSegmentZ(point[0],point[1],z.x,z.y,p);
    vec3 w=vec3(weights);
    precise float yz=drBlend(z.y,z.z,w.y,w.z);
    precise float wyz=w.y+w.z;
    return drBlend(z.x,yz,w.x,wyz);
}
