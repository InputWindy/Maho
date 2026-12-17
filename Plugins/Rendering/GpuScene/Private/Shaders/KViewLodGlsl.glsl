#version 450
// UE 5.6 Shaders/Private/Nanite/NaniteClusterCulling.usf:240-316,
// NaniteShared.cpp:81-88. PixelScale is abs(P11)*height/2.
// TRS has orthogonal columns, including mirrored and nonuniform instances.
// Bound both the radius and the error by the largest stretch. UE's minimum
// stretch is a quality choice that could underestimate the displacement.
float vcLength(vec3 v) {
    vec3 m=abs(v);
    float top=max(m.x,max(m.y,m.z));
    return top==0.0?0.0:top*length(v/top);
}

float vcStretch(VcTransform t) {
    return max(vcLength(t.axes[0]),max(vcLength(t.axes[1]),vcLength(t.axes[2])));
}

// Minimum projected edge scale only. Divide all lengths by the same
// positive factor before squaring and restore it in the final depth.
// The near-plane circle also covers the eye-inside and eye-center cases.
float vcMinScale(vec3 point,float radius) {
    float zNear=vfWork.NearZ;
    if (!vcFinite(point) || isinf(radius) || isnan(radius) || point.z+radius<=zNear) return 0.0;
    vec3 m=abs(point);
    float factor=max(max(m.x,m.y),max(m.z,max(radius,zNear)));
    vec3 p=point/factor;
    float z=p.z,r=radius/factor,n=zNear/factor;
    float x=length(p.xy);
    float d2=dot(p,p),t2=d2-r*r;
    float t=sqrt(max(0.0,t2));
    float ty=t2>0.0?(t*z-r*x)/d2:0.0;
    if (t2<=0.0 || ty*t<n) {
        float h=n-z;
        float tx=x+sqrt(max(0.0,r*r-h*h));
        float len=length(vec2(tx,n));
        if (!(len>0.0)) return 0.0;
        ty=n/len;
    }
    return max(point.z-radius,zNear)*ty;
}

// Positive finite float bits sort monotonically with unsigned atomicMax.
// Highest priority denotes explicit finest detail or an uncertain scale.
// Zero means no request and has no feedback entry.
const uint VC_HIGHEST=0x7f7fffffu;
uint vcPriority(VcTransform t,float stretch,uint parent) {
    if (vfWork.PixelError==0.0 || !(stretch>0.0) || isinf(stretch)) return VC_HIGHEST;
    vec3 center=vcView()*(t.axes*vcVector(parent+16u)+t.translation);
    float radius=stretch*uintBitsToFloat(gDirectory[parent+19u]);
    float projected=vcMinScale(center,radius);
    if (!(projected>0.0) || isinf(projected)) return VC_HIGHEST;
    float error=uintBitsToFloat(gDirectory[parent+15u]);
    if (error==0.0) return 0u;
    float threshold=stretch*error*vfWork.PixelScale;
    float scale=projected*vfWork.PixelError;
    if (!(scale>0.0) || !(threshold>0.0) || isinf(threshold) || isinf(scale)) return VC_HIGHEST;
    // At equality the coarse and fine alternatives must be complementary.
    if (threshold<scale) return 0u;
    float ratio=threshold/scale;
    return isinf(ratio) || isnan(ratio)?VC_HIGHEST:floatBitsToUint(ratio);
}
