#version 450
bool vcFinite(vec3 p) { return !any(isnan(p)) && !any(isinf(p)); }

const uint VC_NEAR=1u;
const uint VC_FAR=2u;
const uint VC_EYE=4u;

// Bound roundoff with absolute dot products, including cancellation at
// each clip plane. The longest path has a translation subtraction, two
// 3-term dots, an add, projection and plane subtraction. 16 binary32
// unit roundoffs cover that path and rounding in the bound itself.
// Uncertain comparisons can only retain work. Never divide a corner by w.
bool vcBox(VcTransform t,vec3 lo,vec3 hi,out uint clip) {
    clip=VC_NEAR|VC_FAR|VC_EYE;
    mat3 view=vcView();
    vec2 scale=vec2(vfWork.ScaleX,vfWork.ScaleY);
    vec3 bound=vcEnvelope(view,t,lo,hi);
    if (!vcFinite(bound)) return true;
    const float gamma=16.0/16777216.0;
    float normalMin=uintBitsToFloat(0x00800000u);
    vec2 jitterNdc=vfWork.PackedJitterNdc!=0u?unpackHalf2x16(vfWork.PackedJitterNdc):vec2(0.0);
    vec2 sideError=gamma*(bound.xy*scale+bound.zz)+16.0*normalMin;
    // The geometric projection adds p.z*jitterNdc after the view transform.
    // Its magnitude bound is bound.z*abs(jitterNdc). The half2x16 encoding
    // may round that NDC by 2^-11 relative and 2^-24 absolute, so the margin
    // also covers the representation difference from the full-precision
    // snorm pair used by the raster shaders.
    if (vfWork.PackedJitterNdc!=0u)
        sideError+=gamma*bound.z*abs(jitterNdc)+bound.z*(abs(jitterNdc)*(1.0/1024.0)+1.0/16777216.0);
    float depthError=gamma*bound.z+16.0*normalMin;
    vec4 side=vec4(-uintBitsToFloat(0x7f7fffffu));
    float minW=uintBitsToFloat(0x7f7fffffu),maxW=-minW;
    for (uint k=0u;k<8u;++k) {
        vec3 point=mix(lo,hi,notEqual(uvec3(k)&uvec3(1u,2u,4u),uvec3(0u)));
        vec3 p=view*(t.axes*point+t.translation);
        vec2 xy=p.xy*scale;
        if (vfWork.PackedJitterNdc!=0u) xy=fma(vec2(p.z),jitterNdc,xy);
        if (!vcFinite(vec3(xy,p.z))) return true;
        side=max(side,p.zzzz+vec4(xy,-xy));
        minW=min(minW,p.z);
        maxW=max(maxW,p.z);
    }
    // z >= 0 and w-z >= 0 are equivalent to d <= far and d >= near.
    // Use d to avoid loss of significance at a large far/near ratio.
    if (any(lessThan(side,-sideError.xyxy)) ||
        maxW+depthError<vfWork.NearZ || minW-depthError>vfWork.FarZ) return false;
    clip=(minW-depthError<=vfWork.NearZ?VC_NEAR:0u) |
         (maxW+depthError>=vfWork.FarZ?VC_FAR:0u) |
         (minW<=depthError?VC_EYE:0u);
    return true;
}

uint vcTree(uint d) { return gcParts(d)+4u*gDirectory[d+23u]; }

// Test the bits before any arithmetic that could flush a small operand.
// A binary32 endpoint at exponent -102 has spacing 2^-125. Even after
// halving, the least nonzero difference stays normal (2^-126). Below
// this range the caster builder keeps the leaf without a slab rejection.
bool vcTiny(vec3 p,uint minBits) {
    uvec3 mag=floatBitsToUint(p)&uvec3(0x7fffffffu);
    return any(lessThan(mag-uvec3(1u),uvec3(minBits-1u)));
}

// The authenticated, nonempty GPAG root combines geometry from all
// levels. Neither the pinned prefix nor a single part bounds an instance.
// geoResource has already checked the sections, clusters and total range.
bool vcRoot(uint resourceId,uint d,out vec3 lo,out vec3 hi,out bool tiny) {
    uint end=d+gTable[11u+8u*resourceId];
    if (gDirectory[d+22u]>(end-gcGroups(d))/4u ||
        gDirectory[d+23u]>(end-gcParts(d))/4u ||
        gDirectory[d+24u]==0u || gDirectory[d+24u]>(end-vcTree(d))/64u) return false;
    lo=vec3(0.0);
    hi=vec3(0.0);
    tiny=false;
    for (uint k=0u;k<4u;++k) {
        uint s=vcTree(d)+k*16u;
        if (gDirectory[s+12u]==~0u && gDirectory[s+13u]==~0u) return k!=0u;
        vec3 a=vcVector(s),b=vcVector(s+4u);
        if (!vcFinite(a) || !vcFinite(b) || any(greaterThan(a,b))) return false;
        tiny=tiny || vcTiny(a,25u<<23u) || vcTiny(b,25u<<23u);
        lo=k==0u?a:min(lo,a);
        hi=k==0u?b:max(hi,b);
    }
    return true;
}

// Graph-bound queues keep the slot's generation separately from the
// GPAG generation. The instance pass reserved disjoint arena ranges.
bool vcReadInstance(uint n,out GsInstance i,out uint d,out uint base) {
    if (n>=vQueue[1] || n>=vfWork.InstanceLimit) return false;
    uint a=vcInstanceAt(n);
    if (!gsResolve(vQueue[a],uvec2(vQueue[a+1u],vQueue[a+2u]),i) ||
        (i.flags&GS_VISIBLE)==0u ||
        !gcValid(GeometryResource(i.geometry,i.geometryGeneration,vfInstallation()))) return false;
    d=gcDir(i.geometry);
    uint first=vQueue[a+3u];
    uint nodes=gDirectory[d+24u],words=vQueue[3];
    if (nodes==0u || words>vcCapacity() || !geoRange(first,nodes,words) ||
        !geoRange(first+nodes,gDirectory[d+22u],words)) return false;
    base=vcArena()+first;
    return true;
}
