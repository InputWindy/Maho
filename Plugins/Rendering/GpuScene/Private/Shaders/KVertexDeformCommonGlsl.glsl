#version 450
// Shared 4-bone linear blend skinning and SpeedTree-derived foliage wind.
// Ports UE 5.6 GpuSkinCommon.ush:224-241, GpuSkinCacheComputeShader.usf:240-249,
// RecomputeTangentsPerVertexPass.usf:144-149, SpeedTreeCommon.ush:143-164,
// 263-435, 661-728 and MaterialTemplate.ush:4003-4010. No block or resource
// is referenced here so position, normal and tangent consumers can share it.

float vdCubicSmooth(float x) {
    x=clamp(x,0.0,1.0);
    return x*x*(3.0-2.0*x);
}
float vdTriangleWave(float x) {
    return abs(fract(x+0.5)*2.0-1.0);
}
// UE TrigApproximate: a smooth triangle wave in [-1,1].
float vdTrigApproximate(float x) {
    return (vdCubicSmooth(vdTriangleWave(x))-0.5)*2.0;
}
// Multi-phase oscillator. The primary phase is the fast fine motion; the
// product of two slower phases is the broad sway. Turbulence blends between
// them and adds a leaf-level term. Continuous in time and per-vertex phase.
float vdOscillate(float time,float phase,float frequency,float turbulence) {
    float t=time*frequency;
    float fine=vdTrigApproximate(t+phase);
    float broad=vdTrigApproximate(t*0.689+phase*2.0+0.37)*
        vdTrigApproximate(0.5*t+phase*1.37+0.61);
    float tw=clamp(turbulence,0.0,1.0);
    float osc=mix(fine,broad,tw);
    return osc+0.25*fine*vdTrigApproximate(t+phase+(1.0-tw));
}
// UE SpeedTreeCommon.ush:353-360. HeightScale is 1/H, so 0.25/H is
// 0.25*HeightScale and the final scale by H is a divide by HeightScale.
float vdHeightAdjust(float height,float heightScale,float exponent) {
    float h=max(heightScale,1.0e-6);
    float base=max(height-0.25*h,0.0)/h;
    if (!(base>0.0)) return 0.0;
    return pow(base,max(exponent,1.0e-3));
}
vec3 vdSafeNormalize(vec3 v,vec3 fallback) {
    float l=length(v);
    return l>1.0e-8?v/l:fallback;
}
// One vertex's wind displacement. Weight zero is a strict no-op so a base
// pivot never leaves its authored position. The instance origin is folded by
// 1/1024 before it reaches the trigonometric phase (MaterialTemplate.ush:2856).
vec3 vdWindOffset(vec3 position,float weight,float phase,vec3 anchor,vec3 origin,
                  vec3 direction,float strength,float time,float gust,float frequency,
                  float turbulence,float heightScale,float exponent,float maxExtent,
                  out bool clamped) {
    clamped=false;
    if (!(weight>0.0) || !(strength>0.0) || !(heightScale>0.0)) return vec3(0.0);
    vec3 dir=vdSafeNormalize(direction,vec3(1.0,0.0,0.0));
    vec3 rel=position-anchor;
    float adjust=vdHeightAdjust(rel.y,heightScale,exponent);
    if (!(adjust>0.0)) return vec3(0.0);
    vec3 folded=origin*(1.0/1024.0);
    float instancePhase=folded.x+folded.y*1.6180339887+folded.z*2.4142135624;
    float p=instancePhase+phase;
    float osc=vdOscillate(time,p,frequency,turbulence);
    float gustValue=1.0+gust*vdTrigApproximate(time*0.25+p*0.5);
    float sway=strength*gustValue*adjust*clamp(weight,0.0,1.0)*osc;
    vec3 offset=dir*sway;
    // Leaf flutter perpendicular to the wind axis.
    vec3 side=cross(dir,vec3(0.0,1.0,0.0));
    if (length(side)<1.0e-4) side=cross(dir,vec3(1.0,0.0,0.0));
    side=vdSafeNormalize(side,vec3(0.0,0.0,1.0));
    float flutter=vdOscillate(time*1.7+0.13,p*1.37+0.5,frequency*2.0,turbulence);
    offset+=side*(sway*clamp(turbulence,0.0,1.0)*0.35*flutter);
    float extent=length(offset);
    if (maxExtent>0.0 && extent>maxExtent) {
        offset*=maxExtent/extent;
        clamped=true;
    }
    if (any(isnan(offset)) || any(isinf(offset))) return vec3(0.0);
    return offset;
}
// Row-major 3x4 binary linear blend: world = dot(row, vec4(p,1)).
vec3 vdApplySkin(vec4 r0,vec4 r1,vec4 r2,vec3 p) {
    vec4 q=vec4(p,1.0);
    return vec3(dot(r0,q),dot(r1,q),dot(r2,q));
}
vec3 vdRotateSkin(vec4 r0,vec4 r1,vec4 r2,vec3 v) {
    return vec3(dot(r0.xyz,v),dot(r1.xyz,v),dot(r2.xyz,v));
}
// Gram-Schmidt after the blend (GpuSkinCacheComputeShader.usf:240-249,
// RecomputeTangentsPerVertexPass.usf:144-149). The wind displacement tilts
// the normal, then the tangent is projected back onto the new normal.
void vdBasis(vec3 skinNormal,vec4 skinTangent,vec3 windOffset,float weight,vec3 position,
             vec3 anchor,float heightScale,float exponent,float perturbScale,
             out vec3 normal,out vec4 tangent) {
    vec3 n=vdSafeNormalize(skinNormal,vec3(0.0,1.0,0.0));
    vec3 t=skinTangent.xyz-n*dot(skinTangent.xyz,n);
    if (length(t)<1.0e-6) {
        vec3 axis=abs(n.y)<0.9?vec3(0.0,1.0,0.0):vec3(1.0,0.0,0.0);
        t=cross(n,axis);
    }
    t=vdSafeNormalize(t,vdSafeNormalize(cross(n,vec3(0.0,0.0,1.0)),vec3(1.0,0.0,0.0)));
    float adjust=vdHeightAdjust((position-anchor).y,heightScale,exponent);
    float f=clamp(perturbScale,0.0,0.5)*clamp(weight,0.0,1.0)*adjust;
    vec3 bend=windOffset*f;
    float bendLength=length(bend);
    if (bendLength>0.5) bend*=0.5/bendLength;
    n=vdSafeNormalize(n+bend,vec3(0.0,1.0,0.0));
    t=t-n*dot(t,n);
    if (length(t)<1.0e-6) {
        vec3 axis=abs(n.y)<0.9?vec3(0.0,1.0,0.0):vec3(1.0,0.0,0.0);
        t=cross(n,axis);
    }
    tangent=vec4(vdSafeNormalize(t,vec3(1.0,0.0,0.0)),skinTangent.w);
    normal=n;
}
