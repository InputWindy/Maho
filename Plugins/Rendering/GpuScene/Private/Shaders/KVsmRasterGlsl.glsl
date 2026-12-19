#version 450
// UE 5.6.1 NaniteRasterizer.ush:31-129, NaniteRasterizationCommon.ush:
// 54-94,331-358,583-605,614-659 and NaniteWritePixel.ush:79-95.
// Depth-only orthographic rasterization. Never rebase vertices on a
// physical page. Empty windows in the virtual rectangle are skipped.
const uint VS_TASK_ERROR=1u<<11u;
const uint VS_FETCH_ERROR=1u<<12u;
const uint VS_RANGE_ERROR=1u<<13u;
const uint VS_TEXTURE_ERROR=1u<<14u;
const uint VS_ADDRESS_ERROR=1u<<15u;

int64_t vsEdge(ivec2 a,ivec2 b) {
    return int64_t(a.x)*int64_t(b.y)-int64_t(a.y)*int64_t(b.x);
}

struct VsMask {
    vec2 origin;
    vec2 ab;
    vec2 ac;
    vec2 dx;
    vec2 dy;
    GsTexture ref;
    bool albedo;
    bool sampled;
};

// Orthographic w is constant. Use the unbiased fixed-grid determinant
// and the two original UV edges, scaled to one light-space texel.
bool vsMaskSetup(VfCluster c,VfFace face,GsRaster raster,ivec2 ab,ivec2 ac,
                 int64_t area,out VsMask mask) {
    mask.albedo=gsTexture(face.binding,GS_ALBEDO,mask.ref);
    vec2 uv[3];
    bool hasUv=false;
    for (uint k=0u;k<3u;++k)
        if (!vfMaskVertex(c,face,raster,face.words[k+2u],uv[k],hasUv)) return false;
    mask.sampled=mask.albedo && hasUv;
    mask.origin=uv[0];
    mask.ab=uv[1]-uv[0];
    mask.ac=uv[2]-uv[0];
    precise float s=float(DR_SUBPIXEL)/float(area);
    precise vec2 dx=mask.ab*(s*float(ac.y))-mask.ac*(s*float(ab.y));
    precise vec2 dy=mask.ac*(s*float(ab.x))-mask.ab*(s*float(ac.x));
    mask.dx=dx;
    mask.dy=dy;
    return vfFinite(vec3(dx,dy.x)) && vfFinite(vec3(dy,0.0));
}

struct VsCounts {
    uint writes;
    uint masks;
    uint rejected;
    uint samples;
    uint requests;
};

bool vsCovered(GsRaster raster,VsMask mask,i64vec3 w,int64_t area,inout VsCounts count) {
    ++count.masks;
    float colorAlpha=0.0;
    if (mask.sampled) {
#ifdef VF_WITH_TEXTURES
        vec2 bc=vec2(w.yz)/float(abs(area));
        precise vec2 uv=mask.origin+(mask.ab*bc.x+mask.ac*bc.y);
        VtSample tex;
        if (!vtSample(mask.ref.resourceIndex,mask.ref.generation,vfMapping(),mask.ref.layer,
                      uv,true,mask.dx,mask.dy,0.0,1u,true,tex)) {
            vsFault(VS_TEXTURE_ERROR);
            return false;
        }
        colorAlpha=tex.rgba.a;
        ++count.samples;
        count.requests+=tex.count*tex.levels;
#else
        vsFault(VS_TEXTURE_ERROR);
        return false;
#endif
    }
    float alpha;
    bool available;
    bool pass=vfCoverage(raster,mask.albedo,mask.sampled,colorAlpha,alpha,available);
    if (!pass) ++count.rejected;
    return pass;
}

// Same unbiased plane and shared-edge convention as drInterpolate.
// Only convert the 64-bit determinants to float after the inside test.
float vsInterpolate(ivec2 point[3],vec3 z,ivec2 p,i64vec3 w) {
    if (w.x==0) return drSegmentZ(point[1],point[2],z.y,z.z,p);
    if (w.y==0) return drSegmentZ(point[2],point[0],z.z,z.x,p);
    if (w.z==0) return drSegmentZ(point[0],point[1],z.x,z.y,p);
    vec3 weights=vec3(w);
    precise float yz=drBlend(z.y,z.z,weights.y,weights.z);
    precise float wyz=weights.y+weights.z;
    return drBlend(z.x,yz,weights.x,wyz);
}

void vsDraw(VfCluster c,VfFace face,GsRaster raster,vec3 relative[3],uint level,bool dynamic) {
    const float depthDelta=vsDepthDeltaW();
    vec3 q[3];
    for (uint k=0u;k<3u;++k) {
        q[k]=vsProject(level,relative[k]);
        if (!vfFinite(q[k])) { vsFault(VS_RANGE_ERROR); return; }
    }
    uvec4 pages=vsRect(level);
    ivec2 low=ivec2(pages.xy)*128,end=ivec2(pages.zw+1u)*128;
    if (any(lessThanEqual(max(q[0].xy,max(q[1].xy,q[2].xy)),vec2(low))) ||
        any(greaterThanEqual(min(q[0].xy,min(q[1].xy,q[2].xy)),vec2(end)))) return;

    ivec2 point[3];
    vec3 z;
    for (uint k=0u;k<3u;++k) {
        // Signed coordinate differences are strictly below 2^31. Two
        // products and their difference then fit in signed 64 bits.
        vec2 fixedPoint=roundEven(q[k].xy*float(DR_SUBPIXEL));
        if (any(greaterThanEqual(abs(fixedPoint),vec2(1073741824.0)))) {
            vsFault(VS_RANGE_ERROR);
            return;
        }
        point[k]=ivec2(fixedPoint);
        z[k]=q[k].z;
    }
    ivec2 ab=point[1]-point[0],ac=point[2]-point[0];
    int64_t area=vsEdge(ab,ac);
    if (area==0) return;
    // U cross V points towards the light. Preserve original GPAG order
    // for all corner attributes and compensate mirrored winding once.
    bool front=(area>0)!=((c.scene.flags&GS_MIRRORED)!=0u);
    if (!front && !raster.twoSided) return;
    ivec2 a=min(point[0],min(point[1],point[2]));
    ivec2 b=max(point[0],max(point[1],point[2]));
    low=max(low,(max(a,ivec2(0))+DR_HALF-1)/DR_SUBPIXEL);
    end=min(end,(max(b,ivec2(0))+DR_HALF-1)/DR_SUBPIXEL);
    if (any(greaterThanEqual(low,end))) return;
    int signXY=area>0?1:-1;
    ivec2 e0=(point[2]-point[1])*signXY,e1=-ac*signXY,e2=ab*signXY;
    i64vec3 threshold=i64vec3(drThreshold(e0),drThreshold(e1),drThreshold(e2));
    i64vec3 dx=-i64vec3(e0.y,e1.y,e2.y)*DR_SUBPIXEL;
    i64vec3 dy=i64vec3(e0.x,e1.x,e2.x)*DR_SUBPIXEL;
    VsMask mask;
    if (raster.blendModeType==VF_MASKED && !vsMaskSetup(c,face,raster,ab,ac,area,mask)) {
        vsFault(VS_TEXTURE_ERROR);
        return;
    }
    // One triangle touches at most 16384^2 texels at this level and
    // each vtSample requests at most two layers with anisotropy one.
    VsCounts count=VsCounts(0u,0u,0u,0u,0u);
    for (int py=low.y/128;py<=(end.y-1)/128;++py)
        for (int px=low.x/128;px<=(end.x-1)/128;++px) {
            // Static instances write only the static slice (slice 1), dynamic
            // instances only the dynamic slice (slice 0); each class is
            // restricted to the pages whose own layer is dirty.
            uint page=dynamic?vsDirtyDynamicPage(level,uvec2(px,py)):vsDirtyStaticPage(level,uvec2(px,py));
            if (page==0u) continue;
            if (page>vMeta[2] || page>uint(vDepth.length())/(2u*VS_AREA)) { vsFault(VS_ADDRESS_ERROR); return; }
            ivec2 base=ivec2(px,py)*128;
            ivec2 first=max(low,base),last=min(end,base+128);
            ivec2 origin=first*DR_SUBPIXEL+DR_HALF;
            i64vec3 row=i64vec3(vsEdge(e0,origin-point[1]),vsEdge(e1,origin-point[2]),vsEdge(e2,origin-point[0]));
            for (int y=first.y;y<last.y;++y,row+=dy) {
                i64vec3 w=row;
                for (int x=first.x;x<last.x;++x,w+=dx) {
                    if (any(lessThan(w,threshold))) continue;
                    if (raster.blendModeType==VF_MASKED && !vsCovered(raster,mask,w,area,count)) continue;
                    float depth=vsInterpolate(point,z,ivec2(x,y)*DR_SUBPIXEL+DR_HALF,w);
                    if (isnan(depth) || isinf(depth)) { vsFault(VS_RANGE_ERROR); return; }
                    // Physical texels hold depth relative to cacheOriginW.
                    const float cachedDepth=depth+depthDelta;
                    if (isnan(cachedDepth) || isinf(cachedDepth)) { vsFault(VS_RANGE_ERROR); return; }
                    const uint pageBase=dynamic?(page-1u):(vMeta[2u]+page-1u);
                    uint target=pageBase*16384u+uint(y-base.y)*128u+uint(x-base.x);
                    atomicMax(vDepth[target],vsDepth(cachedDepth));
                    ++count.writes;
                }
            }
        }
    if (count.writes!=0u) vsCount(11u,count.writes);
    if (count.masks!=0u) {
        vsCount(12u,count.masks);
        vsCount(13u,count.rejected);
        vsCount(14u,count.samples);
        vsCount(15u,count.requests);
    }
}

void main() {
    uint n=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (n>=vMeta[9]) return;
    if (n>=vMeta[3]) { vsFault(VS_TASK_ERROR); return; }
    uint a=vsTask(n),id=vMeta[a+3u],mask=vMeta[a+4u];
    GsInstance i;
    if (!gsResolve(vMeta[a],uvec2(vMeta[a+1u],vMeta[a+2u]),i) ||
        (i.flags&(GS_VISIBLE|GS_SHADOW))!=(GS_VISIBLE|GS_SHADOW) ||
        mask==0u || (mask&~vMeta[5])!=0u) { vsFault(VS_TASK_ERROR); return; }
    GeometryResource ref=GeometryResource(i.geometry,i.geometryGeneration,vfInstallation());
    GeometryCluster mesh;
    if (!geoCluster(ref,id,mesh)) { vsFault(VS_FETCH_ERROR); return; }
    VfCluster c=VfCluster(i,mesh,vfDisplay(),gcClusters(mesh.directory)+20u*id);
    if (lane==0u) vsCount(10u,mesh.faces);
    VcTransform t=vcTransform(i);
#ifdef VD_DEFORM
    uint vdBase,vdCount;
    float vdPad=0.0;
    const bool vdActive=vdLookup(i.slot,vdBase,vdCount,vdPad);
#endif
    for (uint j=lane;j<mesh.faces;j+=gl_WorkGroupSize.x) {
        VfFace face;
        if (vfTriangle(c,j,face)!=0u) { vsFault(VS_FETCH_ERROR); return; }
        GsRaster raster=gsRaster(face.binding);
        if (raster.blendModeType>VF_MASKED) continue;
        vec3 relative[3];
        for (uint k=0u;k<3u;++k) {
#ifdef VD_DEFORM
            vec3 local;
            if (!vdActive || !vdFetchDeformedLocal(mesh,i.slot,face.words[2u+k],local)) {
                uvec3 bits;
                if (!geoPosition(mesh,face.words[2u+k],bits)) { vsFault(VS_FETCH_ERROR); return; }
                local=uintBitsToFloat(bits);
            }
            precise vec3 position=t.axes*local+t.translation;
#else
            uvec3 bits;
            if (!geoPosition(mesh,face.words[2u+k],bits)) { vsFault(VS_FETCH_ERROR); return; }
            precise vec3 position=t.axes*uintBitsToFloat(bits)+t.translation;
#endif
            relative[k]=position;
        }
        uint levels=mask;
#ifdef VD_DEFORM
        const bool dynamic=(c.scene.flags&GS_DYNAMIC)!=0u || vdActive;
#else
        const bool dynamic=(c.scene.flags&GS_DYNAMIC)!=0u;
#endif
        while (levels!=0u) {
            uint level=uint(findLSB(levels));
            levels&=levels-1u;
            vsDraw(c,face,raster,relative,level,dynamic);
        }
    }
}
