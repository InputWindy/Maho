#version 450
// Shared access for culling, virtual geometry, coverage and reconstruction.
// GPUScene.cpp:1197-1215 and SceneData.ush:957-990,1225-1250. A snapshot
// identifies one accepted display, independent of simulation revisions.
const uint GS_VERSION = 1u;
const uint GS_VISIBLE = 2u;
const uint GS_SHADOW = 4u;
const uint GS_MIRRORED = 8u;
const uint GS_HISTORY = 16u;
const uint GS_DYNAMIC = 32u;
const uint GS_TEXTURE_ROLES = 8u;
const uint GS_ALBEDO = 0u;
const uint GS_NORMAL = 1u;
const uint GS_ORM = 2u;
const uint GS_EMISSIVE = 3u;
const uint GS_ROUGHNESS = 4u;
const uint GS_METALLIC = 5u;
const uint GS_OCCLUSION = 6u;
const uint GS_RAMP = 7u;

struct GsInstance {
    uint slot;
    uvec2 generation;
    uint flags;
    uint instance;
    uint bindingSet;
    uvec2 updated;
    uint geometry;
    uvec2 geometryGeneration;
    uint sections;
    uint slots;
    uint sectionBindings;
};

struct GsSection {
    uint material;
    uint bindingAddress;
    uint materialAddress;
};

struct GsRaster {
    uint blendModeType;
    bool twoSided;
    bool modulate;
    bool tangentSlotAuthored;
    float alphaCutoff;
    float opacityLevel;
    vec4 baseColor;
    vec2 uvTiling;
    vec4 uvSubRect;
    uint vertexTintSlot;
    uint tangentSlot;
    uint outlineNormalSlot;
};

struct GsTexture {
    uint resourceIndex;
    uint layer;
    uvec2 generation;
};

uvec2 gsPair(uint i) { return uvec2(gsTable[i],gsTable[i+1u]); }
uvec4 gsQuad(uint i) { return uvec4(gsPair(i),gsPair(i+2u)); }
uvec4 gsIdentity(uint slot) {
    if (slot>=gsTable[1]) return uvec4(0u);
    return gsQuad(gsColumn(slot,0u));
}
bool gsLive(uvec4 identity) { return (identity.z&1u)!=0u; }

// The catalog is built once with checked offsets. Read the hot column first.
// Keep slot and generation together when generating indirect work lists.
bool gsInstance(uint slot,uvec4 identity,out GsInstance o) {
    if (gsTable[0]!=GS_VERSION || slot>=gsTable[1] || !gsLive(identity) ||
        identity.xy==uvec2(0u) || identity.w>=gsTable[3]) return false;
    uvec4 meta=gsQuad(gsColumn(slot,2u));
    if (meta.x>=gsTable[9]) return false;
    uvec4 bindings=gsQuad(gsTable[10]+meta.x*4u);
    if (bindings.x>=gsTable[5]) return false;
    uvec4 mesh=gsQuad(gsTable[6]+bindings.x*4u);
    o=GsInstance(slot,identity.xy,identity.z,identity.w,meta.x,meta.zw,
                 bindings.x,mesh.xy,mesh.z,mesh.w,bindings.y);
    return mesh.xy!=uvec2(0u);
}

bool gsResolve(uint slot,uvec2 generation,out GsInstance o) {
    if (slot>=gsTable[1]) return false;
    uvec4 identity=gsIdentity(slot);
    return identity.xy==generation && gsInstance(slot,identity,o);
}

bool gsHistory(GsInstance i,uvec2 snapshot) {
    return (i.flags&GS_VISIBLE)!=0u && (i.updated!=snapshot || (i.flags&GS_HISTORY)!=0u);
}

vec4 gsRow(GsInstance i,uint row) { return uintBitsToFloat(gsQuad(gsColumn(i.slot,3u+row))); }
vec4 gsPreviousRow(GsInstance i,uvec2 snapshot,uint row) {
    // Last changed before this display: no second upload to clear velocity.
    return gsRow(i,(i.updated==snapshot && gsHistory(i,snapshot) ? 3u : 0u)+row);
}
vec4 gsNormalRow(GsInstance i,uint row) { return gsRow(i,6u+row); }

// GPAG section and original material slot are distinct. Multiple sections
// can resolve to a single binding, and sparse slot numbers cost no holes.
bool gsSection(GsInstance i,uint section,uint originalSlot,out GsSection o) {
    if (section>=i.sections || gsTable[i.slots+section]!=originalSlot) return false;
    uint b=gsTable[i.sectionBindings+section];
    if (b>gsTable[2]-6u) return false;
    if (gsTable[b]!=originalSlot || gsTable[b+1u]>=gsTable[7]) return false;
    uint m=gsTable[b+1u];
    o=GsSection(m,b,gsTable[8]+m*52u);
    return true;
}

GsRaster gsRaster(GsSection s) {
    uint m=s.materialAddress;
    uint f=gsTable[m+1u];
    return GsRaster(gsTable[m],(f&1u)!=0u,(f&2u)!=0u,(f&4u)!=0u,
        uintBitsToFloat(gsTable[m+2u]),uintBitsToFloat(gsTable[m+3u]),
        uintBitsToFloat(gsQuad(m+4u)),uintBitsToFloat(gsPair(m+8u)),
        uintBitsToFloat(gsQuad(m+12u)),gsTable[m+10u],gsTable[m+11u],gsTable[m+16u]);
}

bool gsTexture(GsSection s,uint role,out GsTexture o) {
    if (role>=GS_TEXTURE_ROLES) return false;
    uvec4 r=gsQuad(s.materialAddress+20u+role*4u);
    o=GsTexture(r.x,r.y,r.zw);
    return r.x!=~0u;
}

// Appended after every existing accessor so the legacy 52-word material row
// and its readers stay byte-identical. The compact PBR row is located by
// header word 11 (MaterialPbrOffset); zero means the table was not published.
struct GsMaterialPbr {
    float roughness;
    float metallic;
    float specular;
    uint shadingModelType;
    vec3 emissive;
    float emissiveIntensity;
    float clearCoat;
    float clearCoatRoughness;
    vec3 subsurfaceColor;
    float subsurfaceOpacity;
};

GsMaterialPbr gsMaterialPbr(uint materialIndex) {
    GsMaterialPbr o;
    o.roughness=0.6;
    o.metallic=0.0;
    o.specular=0.5;
    o.shadingModelType=0u;
    o.emissive=vec3(0.0);
    o.emissiveIntensity=1.0;
    o.clearCoat=0.0;
    o.clearCoatRoughness=0.1;
    o.subsurfaceColor=vec3(0.5);
    o.subsurfaceOpacity=1.0;
    if (gsTable[11]==0u || materialIndex>=gsTable[7]) return o;
    const uint a=gsTable[11]+materialIndex*16u;
    o.roughness=uintBitsToFloat(gsTable[a+0u]);
    o.metallic=uintBitsToFloat(gsTable[a+1u]);
    o.specular=uintBitsToFloat(gsTable[a+2u]);
    o.shadingModelType=gsTable[a+3u];
    o.emissive=uintBitsToFloat(uvec3(gsTable[a+4u],gsTable[a+5u],gsTable[a+6u]));
    o.emissiveIntensity=uintBitsToFloat(gsTable[a+7u]);
    o.clearCoat=uintBitsToFloat(gsTable[a+8u]);
    o.clearCoatRoughness=uintBitsToFloat(gsTable[a+9u]);
    o.subsurfaceColor=uintBitsToFloat(uvec3(gsTable[a+10u],gsTable[a+11u],gsTable[a+12u]));
    o.subsurfaceOpacity=uintBitsToFloat(gsTable[a+13u]);
    return o;
}
