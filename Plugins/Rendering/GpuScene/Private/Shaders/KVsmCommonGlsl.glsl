#version 450
// UE 5.6.1 VirtualShadowMapDefinitions.h:10-19 and
// VirtualShadowMapPageAccessCommon.ush:223-265. Only directional mip 0.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
const uint VS_LEVELS=32u;
const uint VS_PAGE=128u;
const uint VS_DIM=128u;
const uint VS_TEXELS=VS_DIM*VS_PAGE;
const uint VS_PAGES=VS_DIM*VS_DIM;
const uint VS_AREA=VS_PAGE*VS_PAGE;
const uint VS_TABLE=64u+VS_LEVELS*16u;
const uint VS_TASKS=VS_TABLE+VS_LEVELS*VS_PAGES;
const uint VS_VALID=0x80000000u;
const uint VS_WRITE=0x40000000u;
const uint VS_RESIDENT=VS_VALID|VS_WRITE;
const uint VS_INDEX=(1u<<20u)-1u;
const uint VS_REQUEST=1u<<29u;
const uint VS_ANCESTOR=1u<<28u;
// Page flag bits: bit26 dynamic layer needs clear/raster/merge, bit27 static
// layer needs clear/raster (UE VSM_FLAG_DYNAMIC_UNCACHED /
// VSM_FLAG_STATIC_UNCACHED). Static dirty always implies dynamic dirty.
const uint VS_DIRTY_DYNAMIC=1u<<26u;
const uint VS_DIRTY_STATIC=1u<<27u;
const uint VS_DIRTY_ANY=VS_DIRTY_DYNAMIC|VS_DIRTY_STATIC;
// Persistent physical page metadata lives after the transient meta regions.
const uint VS_PM_HEADER=256u;

uint vsThread() { return vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x; }
uint vsLevel(uint level) { return 64u+level*16u; }
uint vsTask(uint index) { return VS_TASKS+5u*index; }
uint vsAddress(uint level,uvec2 page) { return VS_TABLE+VS_PAGES*level+VS_DIM*page.y+page.x; }
void vsFault(uint bits) { atomicOr(vMeta[1],bits); }
uint vsCount(uint address,uint delta) {
    uint old=atomicAdd(vMeta[address],delta);
    if (delta>~old) vsFault(0x80000000u);
    return old;
}

vec3 vsAxis(uint axis) {
    uint p=24u+3u*axis;
    return uintBitsToFloat(uvec3(vMeta[p],vMeta[p+1u],vMeta[p+2u]));
}
float vsScale(uint level) { return uintBitsToFloat(vMeta[vsLevel(level)]); }
vec2 vsOrigin(uint level) {
    uint p=vsLevel(level);
    return uintBitsToFloat(uvec2(vMeta[p+1u],vMeta[p+2u]));
}
uvec4 vsRect(uint level) {
    uint p=vsLevel(level);
    return uvec4(vMeta[p+3u],vMeta[p+4u],vMeta[p+5u],vMeta[p+6u]);
}

// One hop of CalcClipmapOffsetLevelPage (ProjectionCommon.ush:180-189).
// Snapped child and parent grids differ by at most one child radius.
uvec2 vsParent(uint level,uvec2 page) {
    uint p=vsLevel(level);
    return (page>>1u)+uvec2(vMeta[p+7u],vMeta[p+8u]);
}
uint vsPage(uint level,uvec2 page) {
    uint entry=vMeta[vsAddress(level,page)];
    return (entry&VS_RESIDENT)==VS_RESIDENT?(entry&VS_INDEX)+1u:0u;
}
// Only pages rebuilt this frame may receive clear, cull or raster work.
bool vsDirtyDynamicMapping(uint entry) {
    return (entry&(VS_RESIDENT|VS_DIRTY_DYNAMIC))==(VS_RESIDENT|VS_DIRTY_DYNAMIC);
}
bool vsDirtyStaticMapping(uint entry) {
    return (entry&(VS_RESIDENT|VS_DIRTY_STATIC))==(VS_RESIDENT|VS_DIRTY_STATIC);
}
uint vsDirtyDynamicPage(uint level,uvec2 page) {
    uint entry=vMeta[vsAddress(level,page)];
    return vsDirtyDynamicMapping(entry)?(entry&VS_INDEX)+1u:0u;
}
uint vsDirtyStaticPage(uint level,uvec2 page) {
    uint entry=vMeta[vsAddress(level,page)];
    return vsDirtyStaticMapping(entry)?(entry&VS_INDEX)+1u:0u;
}
// V1 admission: coarse ancestor requests are only used when the primary
// request set does not fit the physical pool.
bool vsOverload() { return vMeta[6u]>vMeta[2u]; }

// Vsm.Meta[56] carries float bits of depthDeltaW = currentEyeW - cacheOriginW.
// Raster adds it to the stored light-axis depth and Project subtracts it after
// decoding, so cached texels stay anchored to the persistent cacheOriginW.
const uint VS_DEPTH_DELTA=56u;
float vsDepthDeltaW() { return uintBitsToFloat(vMeta[VS_DEPTH_DELTA]); }

// Orthographic reverse depth in metres, positive toward the emitter.
// FloatFlip (Radix Sort Revisited, Michael Herf): map finite binary32
// monotonically onto unsigned keys. Zero is reserved for an empty texel.
uint vsDepth(float z) {
    uint bits=floatBitsToUint(z==0.0?0.0:z);
    return bits^((bits>>31u)!=0u?0xffffffffu:0x80000000u);
}
float vsDecode(uint key) {
    return uintBitsToFloat(key^((key>>31u)!=0u?0x80000000u:0xffffffffu));
}
vec3 vsProject(uint level,vec3 point) {
    precise vec3 p=vec3(dot(point,vsAxis(0u)),dot(point,vsAxis(1u)),dot(point,vsAxis(2u)));
    precise vec2 xy=p.xy*vsScale(level)+vsOrigin(level);
    return vec3(xy,p.z);
}

#ifdef VSM_RECEIVER
vec3 vsVector(uint address) {
    return uintBitsToFloat(uvec3(shBuffer[address],shBuffer[address+1u],shBuffer[address+2u]));
}
bool vsFinite(vec3 p) { return !any(isnan(p)) && !any(isinf(p)); }
float vsLengthSafe(vec3 p) {
    float size=max(max(abs(p.x),abs(p.y)),abs(p.z));
    return size>0.0?size*length(p/size):0.0;
}

// VirtualShadowMapProjectionCommon.ush:139-145, converted from centimetres.
// A zero normal bias keeps the exact geometric receiver for A/B comparison.
vec3 vsNormalBiasMetres(vec3 point,vec3 normal) {
    float normalBias=uintBitsToFloat(vMeta[37]);
    if (!(normalBias>0.0) || !vsFinite(normal)) return point;
    float size=max(max(abs(normal.x),abs(normal.y)),abs(normal.z));
    float magnitude=size>0.0?size*length(normal/size):0.0;
    if (!(magnitude>0.0) || isinf(magnitude)) return point;
    vec3 unitNormal=normal/magnitude;
    float distanceToEye=vsLengthSafe(point);
    float cotHalfFovX=abs(lgWork.ScaleX);
    if (!(cotHalfFovX>0.0) || !(distanceToEye>=0.0) || isinf(distanceToEye)) return point;
    float lengthMetres=max(0.0002,(normalBias/1000.0)*distanceToEye/cotHalfFovX);
    vec3 biased=point+unitNormal*lengthMetres;
    return vsFinite(biased)?biased:point;
}

// Shared exactly between Mark and Project. Nearer samples use level 0.
// Never alias an out-of-range coordinate to an unrelated virtual page.
bool vsReceiverPoint(uint pixel,out vec3 point) {
    uint a=shPixel(pixel);
    vec3 base=vsVector(a);
    if ((shBuffer[a+11u]&33u)!=33u || !vsFinite(base)) return false;
    point=vsNormalBiasMetres(base,vsVector(a+12u));
    return vsFinite(point);
}
bool vsReceiverLevel(vec3 point,out uint level,out vec3 projected) {
    float distanceToEye=vsLengthSafe(point);
    if (isinf(distanceToEye)) return false;
    int first=int(vMeta[33]);
    int absolute=distanceToEye>0.0?int(floor(log2(distanceToEye)+uintBitsToFloat(vMeta[34]))):first;
    level=uint(max(absolute-first,0));
    if (level>=VS_LEVELS) return false;
    projected=vsProject(level,point);
    return vsFinite(projected) && all(greaterThanEqual(projected.xy,vec2(0.0))) &&
           all(lessThan(projected.xy,vec2(VS_TEXELS)));
}
bool vsReceiver(uint pixel,out uint level,out vec3 projected) {
    vec3 point;
    return vsReceiverPoint(pixel,point) && vsReceiverLevel(point,level,projected);
}
#endif
