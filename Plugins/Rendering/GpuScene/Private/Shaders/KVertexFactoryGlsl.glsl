#version 450
// UE 5.6 NaniteVertexFactory.ush:64-82,834-863 and NaniteVertexFetch.ush:8-119.
// The same vertex factory is used from position, mask and attribute paths.
// These helpers have no dependency on a particular task queue or output ABI.
struct VfCluster {
    GsInstance scene;
    GeometryCluster mesh;
    uvec2 display;
    uint record;
};

uint vfOpen(VfTask task,uvec2 display,uvec2 installation,out VfCluster c) {
    GsInstance i;
    if (!gsResolve(task.slot,task.generation,i) || (i.flags&GS_VISIBLE)==0u ||
        i.instance!=task.instance || i.bindingSet!=task.bindingSet || i.flags!=task.flags ||
        i.geometry!=task.geometry || i.geometryGeneration!=task.geometryGeneration ||
        i.updated.y>display.y || (i.updated.y==display.y && i.updated.x>display.x)) return 11u;
    GeometryResource ref=GeometryResource(i.geometry,i.geometryGeneration,installation);
    GeometryCluster mesh;
    if (!geoCluster(ref,task.cluster,mesh) || mesh.faces!=task.faces ||
        i.sections!=gDirectory[mesh.directory+17u]) return 12u;
    // geoCluster has checked both sides of the ownership relation. Check
    // that this is the same physical incarnation selected by the producer.
    uint mapping=gTable[12u+8u*i.geometry]+mesh.page*6u;
    uint record=mesh.directory+28u+20u*(i.sections+task.cluster);
    if (mesh.slot!=task.physical || mesh.page!=task.page ||
        uvec2(gTable[mapping+1u],gTable[mapping+2u])!=task.physicalGeneration ||
        gDirectory[record+2u]!=task.level) return 13u;
    c=VfCluster(i,mesh,display,record);
    return 0u;
}

// UE NaniteRasterizer.usf:153-171. GPAG source winding was already fixed
// by the importer. The permutation maps submitted corners to original ones.
uvec3 vfOrder(GsInstance i,bool reverseView) {
    bool reverse=((i.flags&GS_MIRRORED)!=0u)!=reverseView;
    return reverse?uvec3(0,2,1):uvec3(0,1,2);
}

struct VfFace {
    uint words[6];
    uint descriptorIndex;
    uint originalSlot;
    GsSection binding;
};

uint vfTriangle(VfCluster c,uint face,out VfFace t) {
    uint field;
    if (!geoTriangle(c.mesh,face,t.words,field) ||
        !geoSection(c.mesh,t.words[0],t.descriptorIndex)) return 15u;
    t.originalSlot=gDirectory[t.descriptorIndex+2u];
    if (!gsSection(c.scene,t.words[0],t.originalSlot,t.binding)) return 17u;
    return 0u;
}

struct VfPosition {
    uvec3 bits;
    vec3 world;
    vec3 previous;
};

bool vfFinite(vec3 v) { return !any(isnan(v)) && !any(isinf(v)); }

// Use identical operations in every compiled variant. No second basis
// transform for pre-transformed GPAG sections or history-invalid rows.
bool vfTransform(VfCluster c,uvec3 bits,out VfPosition p) {
    vec4 point=vec4(uintBitsToFloat(bits),1.0);
    precise vec3 world,previous;
    for (uint k=0u;k<3u;++k) {
        world[k]=dot(gsRow(c.scene,k),point);
        previous[k]=dot(gsPreviousRow(c.scene,c.display,k),point);
    }
    p=VfPosition(bits,world,previous);
    return vfFinite(world) && vfFinite(previous);
}

bool vfPosition(VfCluster c,uint vertex,out VfPosition p) {
    uvec3 bits;
    return geoPosition(c.mesh,vertex,bits) && vfTransform(c,bits,p);
}

// UE NaniteAttributeDecode.ush:310-350,421-471. Mask-only raster does
// not need to unpack normals, tangents, or the four auxiliary slots.
bool vfUv(VfFace t,GsRaster raster,uvec2 bits,out vec2 uv) {
    // Importers can fill an absent UV channel with zeros. Never interpret
    // those generated values as a valid address into an authored texture.
    if ((gDirectory[t.descriptorIndex+3u]&4u)==0u) {
        uv=vec2(0);
        return false;
    }
    uv=uintBitsToFloat(bits)*raster.uvTiling;
    return true;
}

bool vfMaskVertex(VfCluster c,VfFace t,GsRaster raster,uint vertex,out vec2 uv,out bool hasUv) {
    uvec2 bits;
    if (!geoWord(c.mesh,13u,vertex,bits.x) || !geoWord(c.mesh,14u,vertex,bits.y)) return false;
    hasUv=vfUv(t,raster,bits,uv);
    return !any(isnan(uv)) && !any(isinf(uv));
}

const uint VF_MASKED=1u; // EMaterialBlendModeType::Masked
bool vfCoverage(GsRaster raster,bool hasAlbedo,bool sampled,float albedoAlpha,
                out float alpha,out bool available) {
    available=!hasAlbedo || sampled;
    alpha=available?raster.baseColor.a*(hasAlbedo?albedoAlpha:1.0):0.0;
    return raster.blendModeType!=VF_MASKED || (available && alpha>=raster.alphaCutoff);
}
