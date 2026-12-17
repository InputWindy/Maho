#version 450
// gState[0] is the publication bit in KGeometryCutGlsl.gcValid.
// This stage needs the installed root and section table only, no links.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
const uint GS_HEADER = 16u;
const uint GS_ROW = 64u;
const uint GS_SECTION = 144u;

void gsFault(uint code) { atomicCompSwap(gsResults[0],0u,code); }
void gsStore(uint p,uvec4 v) {
    gsResults[p]=v.x; gsResults[p+1u]=v.y; gsResults[p+2u]=v.z; gsResults[p+3u]=v.w;
}

void main() {
    uint slot=gl_GlobalInvocationID.x;
    uvec2 now=uvec2(gsWork.SceneLo,gsWork.SceneHi);
    if (slot==0u) {
        gsStore(4u,uvec4(gsTable[0],gsTable[1],gsWork.Count,gsWork.SectionLimit));
        gsStore(8u,uvec4(now,gsWork.GeometryLo,gsWork.GeometryHi));
        gsResults[12]=gsWork.TextureLo;
        gsResults[13]=gsWork.TextureHi;
        if (gState[0]!=1u) gsFault(1u);
    }
    if (slot>=gsWork.Count || gState[0]!=1u) return;
    uvec4 id=gsIdentity(slot);
    if (!gsLive(id)) return;
    GsInstance inst;
    if (!gsInstance(slot,id,inst)) { gsFault(2u); return; }
    GeometryResource ref=GeometryResource(inst.geometry,inst.geometryGeneration,
        uvec2(gsWork.GeometryLo,gsWork.GeometryHi));
    uint dir,maps;
    GeometryPage root;
    if (!geoResource(ref,dir,maps) || gDirectory[dir+17u]!=inst.sections ||
        !geoResolvePage(ref,dir,maps,0u,root)) { gsFault(3u); return; }

    uint p=GS_HEADER+slot*GS_ROW;
    uvec4 entity=gsQuad(gsColumn(slot,1u));
    gsStore(p,uvec4(1u,inst.flags,slot,inst.instance));
    gsStore(p+4u,uvec4(entity.zw,inst.bindingSet,inst.geometry));
    gsStore(p+8u,uvec4(inst.generation,entity.xy));
    gsStore(p+12u,uvec4(inst.updated,inst.geometryGeneration));
    gsStore(p+16u,gsQuad(gsTable[4]+4u*inst.instance));
    gsStore(p+20u,uvec4(root.slot,root.generation,inst.sections));
    for (uint row=0u;row<3u;++row) {
        gsStore(p+24u+row*4u,floatBitsToUint(gsRow(inst,row)));
        gsStore(p+36u+row*4u,floatBitsToUint(gsPreviousRow(inst,now,row)));
        gsStore(p+48u+row*4u,floatBitsToUint(gsNormalRow(inst,row)));
    }
    gsResults[p+60u]=gsHistory(inst,now)?1u:0u;
    atomicAdd(gsResults[1],1u);

    uint first=atomicAdd(gsResults[2],inst.sections);
    for (uint section=0u;section<inst.sections;++section) {
        uint n=first+section;
        if (n>=gsWork.SectionLimit) { atomicAdd(gsResults[3],1u); continue; }
        uint d=dir+28u+20u*section;
        uint originalSlot=gDirectory[d+2u];
        GsSection s;
        if (!gsSection(inst,section,originalSlot,s)) { gsFault(4u); return; }
        uint q=GS_HEADER+gsWork.Count*GS_ROW+n*GS_SECTION;
        gsStore(q,uvec4(slot,section,originalSlot,s.material));
        gsResults[q+4u]=gDirectory[d+3u];
        gsResults[q+5u]=gDirectory[d+6u];
        gsStore(q+6u,gsQuad(s.bindingAddress+2u));
        GsRaster raster=gsRaster(s);
        gsStore(q+10u,uvec4(raster.blendModeType,
            (raster.twoSided?1u:0u)|(raster.modulate?2u:0u)|(raster.tangentSlotAuthored?4u:0u),
            floatBitsToUint(raster.alphaCutoff),floatBitsToUint(raster.opacityLevel)));
        gsStore(q+14u,floatBitsToUint(raster.baseColor));
        gsStore(q+18u,uvec4(floatBitsToUint(raster.uvTiling),raster.vertexTintSlot,raster.tangentSlot));
        gsStore(q+22u,floatBitsToUint(raster.uvSubRect));
        gsResults[q+26u]=raster.outlineNormalSlot;
        for (uint role=0u;role<GS_TEXTURE_ROLES;++role) {
            GsTexture t;
            uint k=q+30u+role*14u;
            bool found=gsTexture(s,role,t);
            gsStore(k,uvec4(t.resourceIndex,t.layer,t.generation));
            if (!found) continue;
#ifdef GS_WITH_TEXTURES
            VtSample tex;
            if (!vtSample(t.resourceIndex,t.generation,uvec2(gsWork.TextureLo,gsWork.TextureHi),
                          t.layer,vec2(0.5),false,vec2(0),vec2(0),0.0,1u,tex)) {
                gsFault(5u); return;
            }
            gsStore(k+4u,uvec4(tex.fine.requested,tex.fine.page,tex.fine.mip,tex.fine.slot));
            gsResults[k+8u]=tex.fine.generation.x;
            gsResults[k+9u]=tex.fine.generation.y;
            gsStore(k+10u,floatBitsToUint(tex.rgba));
#else
            gsFault(6u); return;
#endif
        }
    }
}
