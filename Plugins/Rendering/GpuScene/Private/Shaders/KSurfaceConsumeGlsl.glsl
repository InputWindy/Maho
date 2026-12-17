#version 450
// UE BasePassPixelShader.usf:847,874-891,2378-2381 and
// VirtualTextureCommon.ush:520-558. Consume one batch before it is
// reused. Every valid role lookup updates the same TEX8 feedback.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared uint srCounts[32];

uvec4 srQuad(uint a) {
    return uvec4(srInput[a],srInput[a+1u],srInput[a+2u],srInput[a+3u]);
}

vec2 srCoord(uint a) {
    return uintBitsToFloat(uvec2(srInput[a],srInput[a+1u]));
}

void srStore(uint a,uvec4 words) {
    for (uint i=0u;i<4u;++i) srReport[a+i]=words[i];
}

uint srHash(uint h,uint word) {
    return (h^word)*16777619u;
}

uint srHash4(uint h,uvec4 words) {
    for (uint i=0u;i<4u;++i) h=srHash(h,words[i]);
    return h;
}

struct SrLevel {
    uvec3 pages;
    uint slot;
    uvec2 generation;
};

uint srLevel(inout uint signature,bool inspect,uint dest,SrLevel level) {
    for (uint i=0u;i<3u;++i) signature=srHash(signature,level.pages[i]);
    if (inspect) {
        srStore(dest,uvec4(level.pages,level.slot));
        srReport[dest+4u]=level.generation.x;
        srReport[dest+5u]=level.generation.y;
    }
    return uint(level.pages.x!=level.pages.y);
}

#ifdef VF_WITH_TEXTURES
SrLevel srLevelData(VtLevel level) {
    return SrLevel(uvec3(level.requested,level.page,level.mip),level.slot,level.generation);
}
#endif

// Absent references remain distinct from references with unavailable UVs.
// A ramp lookup here validates residency, not a lighting model.
bool srTextures(uint a,GsSection section,bool inspect,uint dest,inout uint flags,inout uint signature) {
    vec2 uv=srCoord(a+121u),dx=srCoord(a+123u),dy=srCoord(a+125u);
    uint requests=0u,misses=0u;
    for (uint role=0u;role<GS_TEXTURE_ROLES;++role) {
        uint d=dest+SR_ROW+24u*role;
        GsTexture ref;
        bool found=gsTexture(section,role,ref);
        uvec4 bindingWords=uvec4(ref.resourceIndex,ref.layer,ref.generation);
        SrLevel fine=SrLevel(uvec3(0u),0u,uvec2(0u)),coarse=fine;
        uvec4 rgba=uvec4(0u);
        uint lod=0u,levels=0u;
        if (found) {
#ifdef VF_WITH_TEXTURES
            if ((flags&16u)!=0u) {
                VtSample tex;
                if (!vtSample(ref.resourceIndex,ref.generation,vfMapping(),ref.layer,
                              uv,true,dx,dy,0.0,1u,tex)) return false;
                flags|=1u<<(8u+role);
                atomicAdd(srCounts[24u+role],1u);
                lod=floatBitsToUint(tex.lod);
                levels=tex.levels;
                rgba=floatBitsToUint(tex.rgba);
                fine=srLevelData(tex.fine);
                if (levels==2u) coarse=srLevelData(tex.coarse);
                requests+=levels;
            } else if (role==GS_ALBEDO && (flags&4u)!=0u) return false;
#else
            return false;
#endif
        }
        if (inspect) {
            srStore(d,bindingWords);
            srReport[d+4u]=lod;
            srReport[d+5u]=levels;
            srStore(d+6u,rgba);
        }
        signature=srHash4(signature,bindingWords);
        signature=srHash4(srHash(srHash(signature,lod),levels),rgba);
        misses+=srLevel(signature,inspect,d+10u,fine);
        misses+=srLevel(signature,inspect,d+16u,coarse);
    }
    atomicAdd(srCounts[21],uint(bitCount(flags>>8u)));
    atomicAdd(srCounts[22],requests);
    atomicAdd(srCounts[23],misses);
    return true;
}

bool srVerify(uint a,uint flags,uint pixel,uvec2 words,out GsSection section) {
    if (words==uvec2(0u) || words.y>floatBitsToUint(1.0) || srInput[a+1u]!=pixel ||
        srInput[a+2u]!=words.x || srInput[a+3u]!=words.y) return false;
    DrVisibility hit=drDecode(words);
    uvec2 triangle;
    if (!drResolve(hit,triangle) || srInput[a+4u]!=triangle.x) return false;
    for (uint i=0u;i<VF_TASK;++i)
        if (srInput[a+5u+i]!=vfQueue[VF_HEADER+VF_TASK*triangle.x+i]) return false;
    VfTask task=vfTask(triangle.x);
    GsInstance instance;
    if (!gsResolve(task.slot,task.generation,instance) || (instance.flags&GS_VISIBLE)==0u ||
        instance.flags!=task.flags || instance.instance!=task.instance || instance.bindingSet!=task.bindingSet ||
        instance.geometry!=task.geometry || instance.geometryGeneration!=task.geometryGeneration ||
        gsQuad(gsTable[4]+4u*instance.instance)!=srQuad(a+21u) ||
        gsQuad(gsColumn(task.slot,1u))!=srQuad(a+25u)) return false;
    if (!gsSection(instance,srInput[a+29u],srInput[a+36u],section) ||
        section.material!=srInput[a+37u] || gsQuad(section.bindingAddress+2u)!=srQuad(a+38u)) return false;
    for (uint j=0u;j<17u;++j)
        if (srInput[a+48u+j]!=gsTable[section.materialAddress+j]) return false;
    GsRaster raster=gsRaster(section);
    uint valid=srInput[a+127u]>>24u;
    return flags==srFlags(hit.front,instance,raster,valid) && raster.blendModeType<=1u &&
           (hit.front || raster.twoSided) && (valid&3u)!=2u &&
           ((valid&4u)==0u || (srInput[a+42u]&4u)!=0u);
}

uint srConsume(uint index,uint pixel) {
    uint a=index*SR_ROW;
    uint flags=srInput[a];
    if ((flags&SR_ERROR)!=0u) return flags&~SR_ERROR;
    if (!srPublication()) return 1u;
    uvec2 words=srWinner(pixel);
    uint outBase=pixel*SR_PIXEL;
    if (flags==0u) {
        if (words!=uvec2(0u)) return 4u;
        atomicAdd(srCounts[14],1u);
        for (uint j=0u;j<SR_PIXEL;++j) srPixels[outBase+j]=0u;
        return 0u;
    }

    GsSection section;
    if (!srVerify(a,flags,pixel,words,section)) return 5u;
    uint sampleIndex=pixel-vfWork.HistoryLo;
    bool inspect=pixel>=vfWork.HistoryLo && sampleIndex<vfWork.Samples;
    uint dest=inspect?SR_HEADER+SR_SAMPLE*sampleIndex:0u;
    // Word-wise FNV-1a covers logical identity, attributes and inputs.
    // Do not hash scheduling, physical slots, transient entities or pixel
    // index. The witness retains all of them for exact reconstruction.
    uint signature=2166136261u;
    for (uint i=0u;i<SR_ROW;++i) {
        uint word=srInput[a+i];
        if (inspect) srReport[dest+i]=word;
        if (i!=1u && (i<4u || i>7u) && (i<15u || i>17u) && (i<25u || i>28u))
            signature=srHash(signature,word);
    }
    if (!srTextures(a,section,inspect,dest,flags,signature)) return 19u;
    // The next lighting pass receives triangle position and the unflipped
    // world normal. Keep the facing sign independent from UV handedness.
    for (uint i=0u;i<3u;++i) {
        srPixels[outBase+i]=srInput[a+77u+i];
        srPixels[outBase+3u+i]=srInput[a+89u+i];
    }
    srPixels[outBase+6u]=flags;
    srPixels[outBase+7u]=signature;
    atomicAdd(srCounts[13],1u);
    atomicAdd(srCounts[15],(flags>>2u)&1u);
    atomicAdd(srCounts[16],1u-((flags>>1u)&1u));
    atomicAdd(srCounts[17],(flags>>3u)&1u);
    atomicAdd(srCounts[18],(flags>>4u)&1u);
    atomicAdd(srCounts[19],(flags>>5u)&1u);
    atomicAdd(srCounts[20],(flags>>6u)&1u);
    return 0u;
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane<SR_HEADER) srCounts[lane]=0u;
    barrier();
    uint index=gl_GlobalInvocationID.x;
    if (index<vfWork.Count) {
        uint pixel=vfWork.Phase+index;
        if (pixel==0u) {
            srStore(0u,uvec4(SR_VERSION,vfWork.View,vfWork.Width,vfWork.Height));
            srStore(4u,uvec4(vfDisplay(),vfInstallation()));
            srReport[8]=vfWork.TextureLo;
            srReport[9]=vfWork.TextureHi;
            srReport[11]=vfWork.HistoryLo;
            srReport[12]=vfWork.Samples;
        }
        uint error=srConsume(index,pixel);
        if (error!=0u) atomicCompSwap(srReport[10],0u,error);
    }
    barrier();
    // The per-view pixel limit bounds even 8 roles x 2 levels per pixel.
    if (lane>=13u && lane<SR_HEADER && srCounts[lane]!=0u) atomicAdd(srReport[lane],srCounts[lane]);
}
