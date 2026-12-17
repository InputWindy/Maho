#version 450
// UE 5.6.1 RayTracingLightingCommon.ush:346-426 and NaniteRayTrace.ush:
// 100-129,131-196. See RenderShadowRays.md for coordinate and side rules.
layout(local_size_x=64) in;

void shFault(uint bits) { atomicOr(shBuffer[15],bits); }

uint shCount(uint address,uint n) {
    uint old=atomicAdd(shBuffer[address],n);
    if (n>~old) shFault(128u);
    return old;
}

vec3 shVector(uint a) {
    return uintBitsToFloat(uvec3(shBuffer[a],shBuffer[a+1u],shBuffer[a+2u]));
}

struct ShRay {
    uint pixel;
    uint slot;
    bool local;
    SurfacePair origin;
    vec3 direction;
    uvec3 order;
    vec2 shear;
    uvec3 receiver;
};

float shMax(vec3 v) { return max(max(v.x,v.y),v.z); }

// RayTracingCommon.ush:423-432 and PathTracingCore.ush:1954-1968.
// Recover the geometric plane from receiver position differentials.
// The two screen axes have different scales on a grazing triangle.
bool shGenerate(uint pixel,uint slot,out ShRay ray) {
    if (slot>=lgWork.HighWater) return false;
    uint a=shPixel(pixel),lamp=shLight(slot);
    uint type=shBuffer[lamp+1u];
    if (type>3u || (shBuffer[lamp]&11u)!=11u || shBuffer[lamp+11u]!=slot ||
        (shBuffer[a+11u]&33u)!=33u) return false;
    vec3 point=shVector(a),dx=shVector(a+3u),dy=shVector(a+6u);
    float x=shMax(abs(dx)),y=shMax(abs(dy));
    if (!(x>0.0 && y>0.0) || !vfFinite(point)) return false;
    vec3 u=dx/x,v=dy/y;
    precise vec3 n=u.yzx*v.zxy-u.zxy*v.yzx;
    float span=shMax(abs(n));
    if (!(span>0.0)) return false;
    n=normalize(n/span);
    ray.pixel=pixel;
    ray.slot=slot;
    ray.local=type!=0u;
    ray.receiver=uvec3(shBuffer[a+9u]>>7u,shBuffer[a+10u],shBuffer[a+9u]&127u);
    vec3 target=shVector(lamp+8u);
    vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
    SurfacePair center=surfacePair(target,-eye);
    SurfacePair initial=SurfacePair(point,vec3(0.0));
    vec3 light=ray.local?surfaceSubtract(center,initial).hi:target;
    float scale=shMax(abs(point));
    float radius=scale>0.0?scale*length(point/scale):0.0;
    float offset=max(0.00390625/100.0,uintBitsToFloat(floatBitsToUint(radius)+16u)-radius);
    if (dot(n,light)<0.0) n=-n;
    // Never step across a nearby emitter. The receiver face is also
    // excluded by identity, independently of the choice of side.
    float distanceScale=shMax(abs(light));
    if (!(distanceScale>0.0) || !vfFinite(light)) return false;
    if (ray.local && distanceScale*length(light/distanceScale)<=offset) offset=0.0;
    ray.origin=surfacePair(point,n*offset);
    ray.direction=ray.local?surfaceSubtract(center,ray.origin).hi:light;
    vec3 d=abs(ray.direction);
    if (!vfFinite(d) || !(shMax(d)>0.0) || !vfFinite(ray.origin.hi) || !vfFinite(ray.origin.lo)) return false;
    uint k=d.y>d.x?1u:0u;
    if (d.z>d[k]) k=2u;
    uint i=(k+1u)%3u,j=(k+2u)%3u;
    ray.order=ray.direction[k]<0.0?uvec3(j,i,k):uvec3(i,j,k);
    ray.shear=vec2(ray.direction[ray.order.x],ray.direction[ray.order.y])/ray.direction[k];
    return true;
}

// NaniteRayTrace.ush:111-129. All primitive positions are relative to
// the ray origin. Apply the affine interval map before the slab test.
// Sixteen binary32 unit roundoffs cover the row dot, translation,
// endpoint subtraction/division and rounding of the outward bound.
bool shBox(ShRay ray,VcTransform t,uint address) {
    vec3 lo=vcVector(address),hi=vcVector(address+4u);
    vec3 halfSize=vcAbs(t.axes)*(hi*0.5-lo*0.5);
    vec3 center=t.axes*(lo*0.5+hi*0.5)+t.translation;
    vec3 span=vcAbs(t.axes)*max(abs(lo),abs(hi))+abs(t.translation);
    halfSize+=(16.0/16777216.0)*span+16.0*uintBitsToFloat(0x00800000u);
    if (!vfFinite(halfSize) || !vfFinite(center)) return true;
    float enter=0.0,leave=ray.local?1.0:uintBitsToFloat(0x7f7fffffu);
    for (uint axis=0u;axis<3u;++axis) {
        float d=ray.direction[axis];
        if (d==0.0) {
            if (abs(center[axis])>halfSize[axis]) return false;
        } else {
            float a=(center[axis]-halfSize[axis])/d;
            float b=(center[axis]+halfSize[axis])/d;
            enter=max(enter,min(a,b));
            leave=min(leave,max(a,b));
        }
    }
    return enter<=leave;
}

vec2 shProject(ShRay ray,vec3 p) {
    precise vec2 projected=vec2(p[ray.order.x],p[ray.order.y])-ray.shear*p[ray.order.z];
    return projected;
}

float shEdge(vec2 a,vec2 b) {
    // Reversed shared edges must return the exact opposite value.
    precise float edge=a.x*b.y-a.y*b.x;
    return edge;
}

struct ShHit {
    float t;
    vec2 bc;
    vec2 edgeB;
    vec2 edgeC;
    float determinantBC;
    bool front;
};

// Woop, Benthin and Wald 2013. UE Shaders/Shared/ThirdParty/
// RayTriangleIntersection.h:38-99. The edge weights retain original
// GPAG corner order. A local ray uses lamp minus origin, with t in (0,1).
bool shIntersect(ShRay ray,vec3 p[3],bool mirrored,out ShHit hit) {
    vec2 a=shProject(ray,p[0]),b=shProject(ray,p[1]),c=shProject(ray,p[2]);
    vec3 w=vec3(shEdge(c,b),shEdge(a,c),shEdge(b,a));
    if (!vfFinite(w)) { shFault(16u); return false; }
    if (any(lessThan(w,vec3(0.0))) && any(greaterThan(w,vec3(0.0)))) return false;
    precise float det=(w.x+w.y)+w.z;
    if (det==0.0) return false;
    uint k=ray.order.z;
    vec3 z=vec3(p[0][k],p[1][k],p[2][k]);
    precise float depth=dot(w,z);
    precise float end=det*ray.direction[k];
    if (isinf(det) || isinf(end) || isinf(depth) || isnan(depth)) { shFault(16u); return false; }
    if (end>0.0?depth<=0.0:depth>=0.0) return false;
    if (ray.local) {
        // Strict open endpoint in the caster plane. Comparing two
        // independently rounded barycentric depths can include a light
        // lying exactly on the plane, even for an axis-aligned wall.
        precise vec3 u=p[1]-p[0],v=p[2]-p[0];
        precise vec3 n=u.yzx*v.zxy-u.zxy*v.yzx;
        precise float side=dot(n,ray.direction-p[0]);
        if (isinf(side) || isnan(side)) { shFault(16u); return false; }
        if (det<0.0?side<=0.0:side>=0.0) return false;
    }
    hit.t=depth/end;
    hit.bc=w.yz/det;
    if (!vfFinite(vec3(hit.t,hit.bc))) { shFault(16u); return false; }
    hit.edgeB=b-a;
    hit.edgeC=c-a;
    hit.determinantBC=-det;
    // CxB + AxC + BxA is negative for a face pointing toward the
    // light. The projection axis was permuted to preserve this sign.
    hit.front=(det<0.0)!=mirrored;
    return true;
}
