#version 450
// Local Point/Spot virtual shadow map shared constants and math.
// UE 5.6.1 VirtualShadowMapDefinitions.h:10-25,
// VirtualShadowMapProjectionCommon.ush:33-55,121-145,266-297,324-333,
// VirtualShadowMapPageAccessCommon.ush:69-97,221-265 and
// VirtualShadowMapPageMarking.usf:87-142,673-744.
// The directional clipmap contract (KVsmCommon) is intentionally not reused:
// local pages use a 4-level mip tree with parent page >> 1.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
const uint VL_HEADER=64u;
const uint VL_MAX_LIGHTS=16u;
const uint VL_MAX_FACES=64u;
const uint VL_PAGE=128u;
const uint VL_PAGE_WORDS=VL_PAGE*VL_PAGE;
const uint VL_MIPS=4u;
const uint VL_FACE_PAGES=85u;
const uint VL_LIGHT_WORDS=16u;
const uint VL_FACE_WORDS=24u;
const uint VL_LIGHT_BASE=VL_HEADER;
const uint VL_FACE_BASE=VL_LIGHT_BASE+VL_MAX_LIGHTS*VL_LIGHT_WORDS;
const uint VL_TABLE_BASE=VL_FACE_BASE+VL_MAX_FACES*VL_FACE_WORDS;
const uint VL_TABLE_END=VL_TABLE_BASE+VL_MAX_FACES*VL_FACE_PAGES;
const uint VL_TASKS=5u;
const uint VL_PM_HEADER=256u;
const uint VL_PM_WORDS=4u;
const uint VL_PM_VALID=1u;
const uint VL_PM_DIRTY_DYNAMIC=2u;
const uint VL_PM_DIRTY_STATIC=8u;
const uint VL_PM_LIGHTS=0u;
const uint VL_PM_LIGHT_WORDS=12u;
const uint VL_PM_LIGHT_COUNT=192u;
const uint VL_PM_FACE_COUNT=193u;
const uint VL_VALID=0x80000000u;
const uint VL_WRITE=0x40000000u;
const uint VL_RESIDENT=VL_VALID|VL_WRITE;
const uint VL_INDEX=(1u<<20u)-1u;
const uint VL_REQUEST=1u<<29u;
const uint VL_ANCESTOR=1u<<28u;
const uint VL_DIRTY_DYNAMIC=1u<<26u;
const uint VL_DIRTY_STATIC=1u<<27u;
const uint VL_DIRTY_ANY=VL_DIRTY_DYNAMIC|VL_DIRTY_STATIC;
const uint VL_HDR_REQUEST=6u;
const uint VL_HDR_MAPPED=7u;
const uint VL_HDR_STATIC_DIRTY=8u;
const uint VL_HDR_DYNAMIC_DIRTY=9u;
const uint VL_HDR_OVERFLOW=11u;
const uint VL_HDR_TASKS=12u;
const uint VL_HDR_ANCESTORS=13u;
const uint VL_HDR_NORMAL_BIAS=37u;
const uint VL_HDR_FILTER=38u;
const uint VL_HDR_CACHE_FLAGS=45u;
const uint VL_HDR_NEW_REQUESTS=46u;
const uint VL_HDR_HITS=47u;
const uint VL_HDR_NEW_PAGES=52u;
const uint VL_HDR_STATIC_DIRTY_ALT=53u;
const uint VL_HDR_DYNAMIC_DIRTY_ALT=57u;
const uint VL_HDR_STATIC_HIT_ALT=58u;
const uint VL_HDR_MERGED=60u;
const uint VL_FAULT_INPUT=1u;
const uint VL_FAULT_LIGHT=2u;
const uint VL_FAULT_PROJECT=4u;
const uint VL_FAULT_RECEIVER=8u;
const uint VL_FAULT_TASKS=16u;
const uint VL_FAULT_DEPTH=32u;

uint vlThread() { return vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x; }
void vlFault(uint bits) { atomicOr(vlMeta[1],bits); }
uint vlCount(uint address,uint delta) {
    uint old=atomicAdd(vlMeta[address],delta);
    if (delta>~old) vlFault(0x80000000u);
    return old;
}
uint vlHeader(uint index) { return vlMeta[index]; }
vec3 vlVector(uint address) {
    return uintBitsToFloat(uvec3(vlMeta[address],vlMeta[address+1u],vlMeta[address+2u]));
}
bool vlFinite(vec3 p) { return !any(isnan(p)) && !any(isinf(p)); }
float vlLengthSafe(vec3 p) {
    float size=max(max(abs(p.x),abs(p.y)),abs(p.z));
    return size>0.0?size*length(p/size):0.0;
}
uint vlLightBase(uint light) { return VL_LIGHT_BASE+light*VL_LIGHT_WORDS; }
uint vlFaceBase(uint face) { return VL_FACE_BASE+face*VL_FACE_WORDS; }
uint vlMipPages(uint mip) { return mip==0u?64u:mip==1u?16u:mip==2u?4u:1u; }
uint vlMipOffset(uint mip) { return mip==0u?0u:mip==1u?64u:mip==2u?80u:84u; }
uint vlMipDim(uint mip) { return 8u>>mip; }
uint vlMipRes(uint mip) { return (8u>>mip)*VL_PAGE; }
uint vlAddress(uint face,uint mip,uvec2 page) {
    return VL_TABLE_BASE+face*VL_FACE_PAGES+vlMipOffset(mip)+page.y*vlMipDim(mip)+page.x;
}
uint vlPmBase(uint page) { return VL_PM_HEADER+VL_PM_WORDS*page; }

// UE VirtualShadowMapProjectionCommon.ush:324-333. +X/-X/+Y/-Y/+Z/-Z.
uint vlCubeFace(vec3 dir) {
    vec3 a=abs(dir);
    if (a.x>=a.y && a.x>=a.z) return dir.x>=0.0?0u:1u;
    if (a.y>=a.z) return dir.y>=0.0?2u:3u;
    return dir.z>=0.0?4u:5u;
}

struct VlFace {
    vec3 U;
    vec3 V;
    vec3 W;
    vec3 LightPos;
    float TanHalf;
    float NearZ;
    float FarZ;
    float CosOuter;
    uint Light;
    uint Type;
};

bool vlLoadFace(uint face,out VlFace f) {
    if (face>=vlMeta[5]) return false;
    uint a=vlFaceBase(face);
    f.U=vlVector(a+4u);
    f.V=vlVector(a+7u);
    f.W=vlVector(a+10u);
    f.TanHalf=uintBitsToFloat(vlMeta[a+13u]);
    f.NearZ=uintBitsToFloat(vlMeta[a+14u]);
    f.FarZ=uintBitsToFloat(vlMeta[a+15u]);
    f.LightPos=vlVector(a+16u);
    f.Light=vlMeta[a];
    f.Type=vlMeta[a+2u];
    f.CosOuter=uintBitsToFloat(vlMeta[a+20u]);
    return f.TanHalf>0.0 && f.NearZ>0.0 && f.FarZ>f.NearZ &&
        vlFinite(f.U) && vlFinite(f.V) && vlFinite(f.W) && vlFinite(f.LightPos);
}

// Perspective projection of a light-relative point into one face mip.
// Returns depth z along W and the virtual texel coordinate at that mip.
bool vlProject(const VlFace f,vec3 rel,uint mip,out float z,out vec2 uv) {
    z=dot(rel,f.W);
    uv=vec2(0.0);
    if (!(z>0.0) || isinf(z) || isnan(z)) return false;
    precise float inv=0.5/(z*f.TanHalf);
    precise vec2 n=vec2(dot(rel,f.U),dot(rel,f.V))*inv;
    uv=(n+0.5)*float(vlMipRes(mip));
    return !any(isnan(uv)) && !any(isinf(uv));
}

// UE VirtualShadowMapProjectionCommon.ush:33-55 / PageMarking.usf:55-63
// screen-space footprint converted into this local mip's virtual texels.
uint vlMipFor(vec3 receiver,vec3 rel,float z,float tanHalf) {
    float distanceToCamera=vlLengthSafe(receiver);
    float scaleX=abs(lgWork.ScaleX);
    float width=float(lgWork.Width);
    if (!(scaleX>0.0) || !(width>0.0) || !(tanHalf>0.0) || !(z>0.0) ||
        isinf(distanceToCamera) || isnan(distanceToCamera)) return 0u;
    float pixelWorld=distanceToCamera/(width*scaleX);
    float texelWorld=2.0*tanHalf*z/float(vlMipRes(0u));
    if (!(texelWorld>0.0)) return 0u;
    float footprint=pixelWorld/texelWorld;
    if (!(footprint>1.0e-6) || isnan(footprint) || isinf(footprint)) return 0u;
    return uint(clamp(floor(log2(footprint)),0.0,float(VL_MIPS-1u)));
}

// UE VirtualShadowMapProjectionCommon.ush:139-145, converted from centimetres.
// NormalBias is scaled by light distance and the shadow cot half-FOV.
float vlNormalBiasMetres(float distanceToLight,float tanHalf) {
    float normalBias=uintBitsToFloat(vlMeta[VL_HDR_NORMAL_BIAS]);
    if (!(normalBias>0.0) || isinf(normalBias) || isnan(normalBias)) return 0.0;
    float lengthMetres=max(0.0002,(normalBias/1000.0)*distanceToLight*tanHalf);
    return (isnan(lengthMetres) || isinf(lengthMetres))?0.0:lengthMetres;
}

vec3 vlApplyNormalBias(vec3 point,vec3 normal,vec3 lightToPoint,float tanHalf) {
    float distance=vlLengthSafe(lightToPoint);
    float bias=vlNormalBiasMetres(distance,tanHalf);
    if (!(bias>0.0) || !vlFinite(normal)) return point;
    vec3 biased=point+normal*bias;
    return vlFinite(biased)?biased:point;
}

// UE VirtualShadowMapProjectionCommon.ush:266-297. Plane slope in face space,
// evaluated at the actual sampled texel centre. A grazing plane is clamped to
// a small fraction of the light distance instead of producing an unbounded bias.
float vlSlopeBias(const VlFace f,vec3 normal,uint tapMip,vec2 deltaTexel,float z) {
    float res=float(vlMipRes(tapMip));
    if (!(res>0.0) || !(f.TanHalf>0.0) || !(z>0.0) || !vlFinite(normal)) return 0.0;
    float nu=dot(normal,f.U),nv=dot(normal,f.V),nw=dot(normal,f.W);
    float nwSafe=abs(nw)<1.0e-4?(nw>=0.0?1.0e-4:-1.0e-4):nw;
    float metresPerTexel=2.0*z*f.TanHalf/res;
    float dz=-(nu*deltaTexel.x+nv*deltaTexel.y)*metresPerTexel/nwSafe;
    float bias=2.0*max(0.0,-dz);
    float cap=0.05*max(z,f.NearZ);
    return clamp(bias,0.0,cap);
}

// FloatFlip not needed: the local key is already monotonic inverse depth.
uint vlDepthKey(float nearZ,float z) {
    if (!(z>0.0) || !(nearZ>0.0) || isinf(z) || isnan(z)) return 0u;
    float inverse=nearZ/z;
    if (!(inverse>0.0) || isinf(inverse) || isnan(inverse)) return 0u;
    return floatBitsToUint(min(inverse,1.0));
}
float vlDecodeDepth(float nearZ,uint key) {
    if (key==0u) return 0.0;
    float inverse=uintBitsToFloat(key);
    if (!(inverse>0.0) || isinf(inverse) || isnan(inverse)) return 0.0;
    return nearZ/inverse;
}
// Existing hard-shadow start-distance roundoff budget (KVsmProject vsRoundoff).
float vlRoundoff(vec3 p) {
    float magnitude=max(max(abs(p.x),abs(p.y)),abs(p.z));
    float radius=magnitude>0.0?magnitude*length(p/magnitude):0.0;
    uint bits=floatBitsToUint(radius);
    if (bits>0x7f7fffffu-16u) return 0.0002;
    return max(0.00390625/100.0,uintBitsToFloat(bits+16u)-radius);
}

void vlMarkRequest(uint face,uint mip,uvec2 page,uint flag) {
    uint address=vlAddress(face,mip,page);
    uint old=atomicOr(vlMeta[address],flag);
    if ((old&flag)!=0u) return;
    if (flag==VL_REQUEST) {
        vlCount(VL_HDR_REQUEST,1u);
        if ((old&VL_WRITE)!=0u) {
            vlCount(VL_HDR_HITS,1u);
            vlCount(VL_HDR_STATIC_HIT_ALT,1u);
        }
    } else vlCount(VL_HDR_ANCESTORS,1u);
}

void vlRequestPage(uint face,uint mip,uvec2 page) {
    vlMarkRequest(face,mip,page,VL_REQUEST);
    uvec2 parent=page;
    for (uint level=mip+1u;level<VL_MIPS;++level) {
        parent>>=1u;
        vlMarkRequest(face,level,parent,VL_ANCESTOR);
    }
}

#ifdef VSL_RECEIVER
vec3 vlShadowVector(uint address) {
    return uintBitsToFloat(uvec3(shBuffer[address],shBuffer[address+1u],shBuffer[address+2u]));
}
bool vlReceiverBase(uint pixel,out vec3 point,out vec3 normal) {
    uint a=shPixel(pixel);
    if ((shBuffer[a+11u]&33u)!=33u) return false;
    point=vlShadowVector(a);
    normal=vlShadowVector(a+12u);
    if (!vlFinite(point) || !vlFinite(normal)) return false;
    float lengthSafe=vlLengthSafe(normal);
    if (!(lengthSafe>0.0) || isinf(lengthSafe)) return false;
    normal/=lengthSafe;
    return true;
}
#endif
