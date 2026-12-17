#version 450
// UE 5.6 NaniteRasterizationCommon.ush:312-358, NaniteRasterizer.usf:
// 2796-2852. Single-sample coverage precedes all depth competition.
// Only passing samples may compete with their complete visibility word.
// Software executes the same path, with additional per-pass counters.
// drCount returns the shared counter so witness allocation spans both paths.
uint drEvent(uint offset,uint softwareOffset,uint n,uvec2 triangle) {
#ifdef DR_SOFTWARE
    drCount(drBinHeader()+softwareOffset,n,triangle);
#endif
    return drCount(offset,n,triangle);
}

struct DrMask {
    uint section;
    uint flags;
    vec2 uv;
    vec2 dx;
    vec2 dy;
    float alpha;
    float lod;
    uint resourceIndex;
    uvec3 fine;
    uvec3 coarse;
};

uint drMask(uvec2 triangle,GsRaster raster,vec2 center,out DrMask m) {
    VfCluster c;
    VfFace face;
    uint error=drOpen(triangle,c,face);
    if (error!=0u) return error;
    GsTexture ref;
    bool albedo=gsTexture(face.binding,GS_ALBEDO,ref);
    m=DrMask(face.words[0],0u,vec2(0),vec2(0),vec2(0),0.0,0.0,ref.resourceIndex,uvec3(0),uvec3(0));
    // Derive the same unwrapped UV and analytic screen gradient before
    // addressing. No interpolation across unrelated winners or UV seams.
    bool hasUv=false;
    vec2 a[3];
    for (uint i=0u;i<3u;++i)
        if (!vfMaskVertex(c,face,raster,face.words[2u+i],a[i],hasUv)) return 18u;
    if (hasUv) {
        vec3 local[3];
        for (uint i=0u;i<3u;++i) {
            uvec3 bits;
            if (!geoPosition(c.mesh,face.words[2u+i],bits)) return 16u;
            local[i]=uintBitsToFloat(bits);
        }
        SurfaceWeights w;
        if (!surfaceGradient(c.scene,local,center,w)) return 20u;
        surfaceUv(w,a,m.uv,m.dx,m.dy);
        if (!vfFinite(vec3(m.uv,m.dx.x)) || !vfFinite(vec3(m.dx.y,m.dy))) return 21u;
    }
    bool sampled=hasUv && albedo;
    float colorAlpha=0.0;
    if (sampled) {
#ifdef VF_WITH_TEXTURES
        VtSample tex;
        if (!vtSample(ref.resourceIndex,ref.generation,vfMapping(),ref.layer,
                      m.uv,true,m.dx,m.dy,0.0,1u,vfWork.Phase!=DR_REFERENCE,tex)) return 19u;
        colorAlpha=tex.rgba.a;
        m.lod=tex.lod;
        m.fine=uvec3(tex.fine.requested,tex.fine.page,tex.fine.mip);
        if (tex.levels==2u) m.coarse=uvec3(tex.coarse.requested,tex.coarse.page,tex.coarse.mip);
        drEvent(23u,14u,1u,triangle);
        drEvent(24u,15u,tex.count*tex.levels,triangle);
#else
        return 19u;
#endif
    }
    bool available;
    bool pass=vfCoverage(raster,albedo,sampled,colorAlpha,m.alpha,available);
    m.flags=(hasUv?4u:0u)|(albedo?8u:0u)|(sampled?16u:0u)|(pass?32u:0u)|
            (((c.scene.flags&GS_MIRRORED)!=0u)?64u:0u);
    return 0u;
}

void drWitness(uint n,uint pixels,uvec2 p,uvec2 triangle,uint flags,uint z,uint material,float cutoff,DrMask m) {
    uint a=drAfterTables(pixels,vfWork.Capacity)+2u*pixels+DR_SAMPLE*n;
    // The sample counter can wrap only on a failed frame. Even then
    // no two invocations may store to the same witness. At least one of
    // front and two-sided is true here, so cleared flags mean unclaimed.
    if (atomicCompSwap(drTarget[a+4u],0u,flags|m.flags)!=0u) return;
    drTarget[a]=p.x;
    drTarget[a+1u]=p.y;
    drTarget[a+2u]=triangle.x;
    drTarget[a+3u]=triangle.y;
    drTarget[a+5u]=z;
    drTarget[a+6u]=m.section;
    drTarget[a+7u]=material;
    for (uint j=0u;j<2u;++j) {
        drTarget[a+8u+j]=floatBitsToUint(m.uv[j]);
        drTarget[a+10u+j]=floatBitsToUint(m.dx[j]);
        drTarget[a+12u+j]=floatBitsToUint(m.dy[j]);
    }
    drTarget[a+14u]=floatBitsToUint(m.alpha);
    drTarget[a+15u]=floatBitsToUint(cutoff);
    drTarget[a+16u]=floatBitsToUint(m.lod);
    drTarget[a+17u]=m.resourceIndex;
    for (uint j=0u;j<3u;++j) {
        drTarget[a+18u+j]=m.fine[j];
        drTarget[a+21u+j]=m.coarse[j];
    }
}

void drCover(uvec2 triangle,GsSection section,bool front,vec2 center,float deviceZ) {
    uvec2 size=uvec2(vfWork.Width,vfWork.Height);
    if (!(deviceZ>=0.0 && deviceZ<=1.0) || any(greaterThanEqual(uvec2(center),size))) {
        drFault(22u,triangle,~0u);
        return;
    }
    uvec2 p=uvec2(center);
    uint pixels=size.x*size.y;
    uint pixel=p.y*size.x+p.x;
    uint rejected=drAfterTables(pixels,vfWork.Capacity)+pixel;
    // Canonicalize signed zero. Only diagnostic rejection planes retain
    // the old bits+1 encoding, since those planes have no identity.
    uint z=floatBitsToUint(deviceZ)&0x7fffffffu;
    GsRaster raster=gsRaster(section);
    drEvent(17u,8u,1u,triangle);
    if (!front && !raster.twoSided) {
        drEvent(18u,12u,1u,triangle);
        if (vfWork.Inspect!=0u) atomicMax(drTarget[rejected],z+1u);
        return;
    }
    if (raster.blendModeType>VF_MASKED) {
        // Translucent surfaces cannot be solid occluders.
        drEvent(19u,13u,1u,triangle);
        return;
    }
    if (raster.blendModeType==VF_MASKED) {
        DrMask m;
        uint error=drMask(triangle,raster,center,m);
        if (error!=0u) { drFault(error,triangle,~0u); return; }
        uint n=drEvent(20u,10u,1u,triangle);
        if (n<vfWork.Samples)
            drWitness(n,pixels,p,triangle,(front?1u:0u)|(raster.twoSided?2u:0u),z,section.material,raster.alphaCutoff,m);
        if ((m.flags&32u)==0u) {
            drEvent(21u,11u,1u,triangle);
            if (vfWork.Inspect!=0u) atomicMax(drTarget[rejected+pixels],z+1u);
            return;
        }
    }
    uint rank=drTarget[drTaskTable(pixels,vfWork.Capacity)+triangle.x];
    if (rank>=drTarget[10] || drTarget[drRankTable(pixels)+rank]!=triangle.x || triangle.y>=128u) {
        drFault(34u,triangle,rank);
        return;
    }
    drEvent(22u,9u,1u,triangle);
    // UE 5.6.1 NaniteWritePixel.ush:79-95. No depth-only early rejection:
    // equal-Z candidates must compare their complete logical identity.
    uint id=drPayload(rank,triangle.y,front);
    atomicMax(drWinners[DR_HEADER/2u+pixel],(uint64_t(z)<<32u)|uint64_t(id));
}
