#version 450
// UE 5.6 NaniteAttributeDecode.ush:648-721,742-786,793-837, adapted for
// non-uniform TRS per docs/ue_distill/RenderSurfaceResolve.md. Provenance
// and the availability of a usable direction are independent properties.
const uint VF_MISSING=0u;
const uint VF_AUTHORED=1u;
const uint VF_GENERATED=2u;
const uint VF_AUXILIARY=3u;
const uint VF_DERIVATIVES=4u;

const uint VF_NORMAL=1u;
const uint VF_TANGENT=2u;
const uint VF_UV=4u;
const uint VF_ALPHA=8u;
const uint VF_AUX0=16u;

struct VfVertex {
    uint words[31];
    VfPosition position;
    vec3 normal;
    vec4 tangent;
    vec4 aux[4];
    vec2 uv;
    uvec3 sourceType;
    uint validMask;
};

uint vfSource(uint flags,uint streams,uint bit) {
    return (streams&bit)==0u?VF_MISSING:((flags&bit)!=0u?VF_AUTHORED:VF_GENERATED);
}

bool vfUnit(vec3 v,out vec3 direction) {
    direction=vec3(0);
    // Scale before squaring, including for reciprocal nonuniform scales.
    float span=max(max(abs(v.x),abs(v.y)),abs(v.z));
    if (!vfFinite(v) || span==0.0) return false;
    vec3 u=v/span;
    if (!vfFinite(u) || dot(u,u)==0.0) return false;
    direction=normalize(u);
    return true;
}

bool vfDirection(GsInstance i,vec3 v,bool normal,out vec3 axis) {
    vec3 mapped;
    for (uint row=0u;row<3u;++row) {
        vec4 basis=normal?gsNormalRow(i,row):gsRow(i,row);
        mapped[row]=dot(basis.xyz,v);
    }
    return vfUnit(mapped,axis);
}

float vfSign(GsInstance i,float signValue) {
    return (i.flags&GS_MIRRORED)==0u?signValue:-signValue;
}

vec4 vfRaw4(uint words[31],uint k) {
    return uintBitsToFloat(uvec4(words[k],words[k+1u],words[k+2u],words[k+3u]));
}

bool vfAxisTangent(GsInstance i,vec4 source,vec3 normal,out vec4 tangent) {
    tangent=vec4(0);
    vec3 axis,projected;
    if (abs(source.w)!=1.0 || !vfDirection(i,source.xyz,false,axis)) return false;
    // Double cross is the projection onto the normal's orthogonal plane.
    if (!vfUnit(cross(cross(normal,axis),normal),projected)) return false;
    tangent=vec4(projected,vfSign(i,source.w));
    return true;
}

// Generic auxiliary transforms follow StandardAssets.h. A tangent4 stream
// follows the linear basis even when it is not the material's tangent.
bool vfAux(GsInstance i,uint transformType,vec4 source,out vec4 value) {
    if (transformType==0u) {
        value=source;
        return true;
    }
    vec3 axis;
    if (!vfDirection(i,source.xyz,transformType==1u,axis)) {
        value=vec4(0);
        return false;
    }
    value=vec4(axis,transformType==2u?vfSign(i,source.w):source.w);
    return true;
}

uint vfVertex(VfCluster c,VfFace t,GsRaster raster,uint vertex,out VfVertex v) {
    uint field;
    if (!geoVertex(c.mesh,vertex,v.words,field) || v.words[0]!=t.words[0]) return 18u;
    if (!vfTransform(c,uvec3(v.words[3],v.words[4],v.words[5]),v.position)) return 16u;
    uint d=t.descriptorIndex;
    uint flags=gDirectory[d+3u],streams=gDirectory[d+6u];
    v.sourceType=uvec3(vfSource(flags,streams,VF_NORMAL),vfSource(flags,streams,VF_TANGENT),
                       vfSource(flags,streams,VF_UV));
    v.validMask=0u;
    v.normal=vec3(0);
    v.tangent=vec4(0);
    if (v.sourceType.x!=VF_MISSING &&
        vfDirection(c.scene,uintBitsToFloat(uvec3(v.words[6],v.words[7],v.words[8])),true,v.normal))
        v.validMask|=VF_NORMAL;
    for (uint a=0u;a<4u;++a) {
        uint layoutIndex=d+7u+3u*a;
        v.aux[a]=vec4(0);
        if (gDirectory[layoutIndex]!=0u &&
            vfAux(c.scene,gDirectory[layoutIndex+2u],vfRaw4(v.words,15u+4u*a),v.aux[a]))
            v.validMask|=VF_AUX0<<a;
    }

    // An omitted slot field is not a binding to arbitrary auxiliary data
    // in slot zero. Explicit 255 delegates reconstruction to the surface.
    uint offset=9u;
    if (raster.tangentSlotAuthored) {
        if (raster.tangentSlot==255u) v.sourceType.y=VF_DERIVATIVES;
        else {
            if (raster.tangentSlot>=4u || gDirectory[d+7u+3u*raster.tangentSlot]!=4u) return 18u;
            offset=15u+4u*raster.tangentSlot;
            v.sourceType.y=VF_AUXILIARY;
        }
    }
    if ((v.validMask&VF_NORMAL)!=0u && v.sourceType.y!=VF_MISSING && v.sourceType.y!=VF_DERIVATIVES &&
        vfAxisTangent(c.scene,vfRaw4(v.words,offset),v.normal,v.tangent)) v.validMask|=VF_TANGENT;
    if (vfUv(t,raster,uvec2(v.words[13],v.words[14]),v.uv)) {
        if (any(isinf(v.uv)) || any(isnan(v.uv))) return 18u;
        v.validMask|=VF_UV;
    }
    return 0u;
}
