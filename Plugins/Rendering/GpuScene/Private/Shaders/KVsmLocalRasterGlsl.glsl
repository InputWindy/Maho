#version 450
// UE 5.6.1 NaniteRasterizer.ush:31-129, NaniteRasterizationCommon.ush:
// 54-94,331-358,583-605,614-659, NaniteWritePixel.ush:79-95 and
// VirtualShadowMap local face projection. Triangles are clipped against the
// local near plane before perspective projection so near-plane crossings
// never invert or leak light. Depth is the monotonic key Near/z.
int64_t vlEdge(ivec2 a,ivec2 b) {
    return int64_t(a.x)*int64_t(b.y)-int64_t(a.y)*int64_t(b.x);
}
struct VlVertex {
    vec3 p;
    vec2 uv;
    bool hasUv;
};
int vlClipNear(VlVertex source[3],out VlVertex result[4],float nearZ,vec3 W) {
    int count=0;
    for (int i=0;i<3;++i) {
        int j=(i+1)%3;
        float zi=dot(source[i].p,W)-nearZ;
        float zj=dot(source[j].p,W)-nearZ;
        bool insideI=zi>0.0;
        bool insideJ=zj>0.0;
        if (insideI) {
            result[count]=source[i];
            ++count;
        }
        if (insideI!=insideJ) {
            float t=zi/(zi-zj);
            VlVertex v;
            v.p=mix(source[i].p,source[j].p,t);
            v.uv=mix(source[i].uv,source[j].uv,t);
            v.hasUv=source[i].hasUv && source[j].hasUv;
            result[count]=v;
            ++count;
        }
    }
    return count;
}
struct VlMask {
    vec2 origin;
    vec2 ab;
    vec2 ac;
    vec2 dx;
    vec2 dy;
    GsTexture ref;
    bool albedo;
    bool sampled;
};
struct VlCounts {
    uint writes;
    uint masks;
    uint rejected;
    uint samples;
    uint requests;
};
bool vlMaskSetup(GsSection binding,GsRaster raster,vec2 uv0,vec2 uv1,vec2 uv2,
                 bool hasUv,int64_t area,out VlMask mask) {
    mask.albedo=gsTexture(binding,GS_ALBEDO,mask.ref);
    mask.origin=uv0;
    mask.ab=uv1-uv0;
    mask.ac=uv2-uv0;
    mask.sampled=mask.albedo && hasUv;
    precise float s=float(DR_SUBPIXEL)/float(area);
    precise vec2 dx=mask.ab*(s*float(mask.ac.y))-mask.ac*(s*float(mask.ab.y));
    precise vec2 dy=mask.ac*(s*float(mask.ab.x))-mask.ab*(s*float(mask.ac.x));
    mask.dx=dx;
    mask.dy=dy;
    return !any(isnan(dx)) && !any(isinf(dx)) && !any(isnan(dy)) && !any(isinf(dy));
}
bool vlCovered(GsRaster raster,VlMask mask,i64vec3 w,int64_t area,inout VlCounts count) {
    ++count.masks;
    float colorAlpha=0.0;
    if (mask.sampled) {
#ifdef VF_WITH_TEXTURES
        vec2 bc=vec2(w.yz)/float(abs(area));
        precise vec2 uv=mask.origin+(mask.ab*bc.x+mask.ac*bc.y);
        VtSample tex;
        if (!vtSample(mask.ref.resourceIndex,mask.ref.generation,vfMapping(),mask.ref.layer,
                      uv,true,mask.dx,mask.dy,0.0,1u,true,tex)) {
            vlFault(VL_FAULT_DEPTH);
            return false;
        }
        colorAlpha=tex.rgba.a;
        ++count.samples;
        count.requests+=tex.count*tex.levels;
#else
        vlFault(VL_FAULT_DEPTH);
        return false;
#endif
    }
    float alpha;
    bool available;
    bool pass=vfCoverage(raster,mask.albedo,mask.sampled,colorAlpha,alpha,available);
    if (!pass) ++count.rejected;
    return pass;
}
float vlInterpolate(ivec2 point[3],vec3 z,ivec2 p,i64vec3 w) {
    if (w.x==0) return drSegmentZ(point[1],point[2],z.y,z.z,p);
    if (w.y==0) return drSegmentZ(point[2],point[0],z.z,z.x,p);
    if (w.z==0) return drSegmentZ(point[0],point[1],z.x,z.y,p);
    vec3 weights=vec3(w);
    precise float yz=drBlend(z.y,z.z,weights.y,weights.z);
    precise float wyz=weights.y+weights.z;
    return drBlend(z.x,yz,weights.x,wyz);
}
void vlRasterTriangle(uint faceIndex,uint mip,bool dynamic,const VlFace f,VlVertex tri[3],
                      GsRaster raster,GsSection binding,bool useMask,inout VlCounts count) {
    ivec2 point[3];
    vec3 inverseDepth;
    float resolution=float(vlMipRes(mip));
    for (uint k=0u;k<3u;++k) {
        float z=dot(tri[k].p,f.W);
        if (!(z>0.0) || isinf(z) || isnan(z)) return;
        precise float inv=f.NearZ/z;
        if (!(inv>0.0) || isinf(inv) || isnan(inv)) return;
        inv=min(inv,1.0);
        precise vec2 n=vec2(dot(tri[k].p,f.U),dot(tri[k].p,f.V))*(0.5/(z*f.TanHalf));
        vec2 uv=(n+0.5)*resolution;
        vec2 fixedPoint=roundEven(uv*float(DR_SUBPIXEL));
        if (any(isnan(fixedPoint)) || any(isinf(fixedPoint)) ||
            any(greaterThanEqual(abs(fixedPoint),vec2(1073741824.0)))) {
            vlFault(VL_FAULT_PROJECT);
            return;
        }
        point[k]=ivec2(fixedPoint);
        inverseDepth[k]=inv;
    }
    ivec2 ab=point[1]-point[0],ac=point[2]-point[0];
    int64_t area=vlEdge(ab,ac);
    if (area==0) return;
    ivec2 low=ivec2(0,0);
    ivec2 end=ivec2(int(resolution));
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
    VlMask mask;
    if (useMask && !vlMaskSetup(binding,raster,tri[0].uv,tri[1].uv,tri[2].uv,
        tri[0].hasUv && tri[1].hasUv && tri[2].hasUv,area,mask)) {
        vlFault(VL_FAULT_DEPTH);
        return;
    }
    uint capacity=vlMeta[2];
    const int pageSize=int(VL_PAGE);
    for (int py=low.y/pageSize;py<=(end.y-1)/pageSize;++py) {
        for (int px=low.x/pageSize;px<=(end.x-1)/pageSize;++px) {
            uint entry=vlMeta[vlAddress(faceIndex,mip,uvec2(uint(px),uint(py)))];
            bool dirty=dynamic?(entry&VL_DIRTY_DYNAMIC)!=0u:(entry&VL_DIRTY_STATIC)!=0u;
            if (!dirty || (entry&VL_WRITE)==0u) continue;
            uint page=entry&VL_INDEX;
            if (page>=capacity) { vlFault(VL_FAULT_DEPTH); return; }
            ivec2 base=ivec2(px,py)*pageSize;
            ivec2 first=max(low,base),last=min(end,base+pageSize);
            ivec2 origin=first*DR_SUBPIXEL+DR_HALF;
            i64vec3 row=i64vec3(vlEdge(e0,origin-point[1]),vlEdge(e1,origin-point[2]),
                vlEdge(e2,origin-point[0]));
            for (int y=first.y;y<last.y;++y,row+=dy) {
                i64vec3 w=row;
                for (int x=first.x;x<last.x;++x,w+=dx) {
                    if (any(lessThan(w,threshold))) continue;
                    if (useMask && !vlCovered(raster,mask,w,area,count)) continue;
                    float inv=vlInterpolate(point,inverseDepth,
                        ivec2(x,y)*DR_SUBPIXEL+DR_HALF,w);
                    if (!(inv>0.0) || isnan(inv) || isinf(inv)) {
                        vlFault(VL_FAULT_DEPTH);
                        return;
                    }
                    inv=min(inv,1.0);
                    uint key=floatBitsToUint(inv);
                    if (key==0u) continue;
                    uint targetPage=dynamic?page:capacity+page;
                    uint target=targetPage*VL_PAGE_WORDS+uint(y-base.y)*VL_PAGE+uint(x-base.x);
                    atomicMax(vlDepth[target],key);
                    ++count.writes;
                }
            }
        }
    }
}
void main() {
    uint task=vfWorkIndex();
    uint lane=gl_LocalInvocationID.x;
    uint tasks=vlMeta[VL_HDR_TASKS];
    if (task>=tasks) return;
    uint a=VL_TABLE_END+VL_TASKS*task;
    uint slot=vlMeta[a];
    uvec2 generation=uvec2(vlMeta[a+1u],vlMeta[a+2u]);
    uint faceIndex=vlMeta[a+3u];
    uint mask=vlMeta[a+4u];
    if (faceIndex>=vlMeta[5] || mask==0u || (mask&~((1u<<VL_MIPS)-1u))!=0u) {
        vlFault(VL_FAULT_TASKS);
        return;
    }
    GsInstance instance;
    if (!gsResolve(slot,generation,instance) ||
        (instance.flags&(GS_VISIBLE|GS_SHADOW))!=(GS_VISIBLE|GS_SHADOW)) {
        vlFault(VL_FAULT_TASKS);
        return;
    }
    VlFace f;
    if (!vlLoadFace(faceIndex,f)) { vlFault(VL_FAULT_PROJECT); return; }
    GeometryResource ref=GeometryResource(instance.geometry,instance.geometryGeneration,vfInstallation());
    uint d,maps;
    if (!geoResource(ref,d,maps)) { vlFault(VL_FAULT_TASKS); return; }
    uint clusters=gDirectory[d+21u];
    VcTransform t=vcTransform(instance);
    const bool dynamic=(instance.flags&GS_DYNAMIC)!=0u;
    for (uint cluster=lane;cluster<clusters;cluster+=gl_WorkGroupSize.x) {
        GeometryCluster mesh;
        if (!geoCluster(ref,cluster,mesh)) { vlFault(VL_FAULT_TASKS); return; }
        VfCluster c=VfCluster(instance,mesh,vfDisplay(),gcClusters(mesh.directory)+20u*cluster);
        for (uint j=0u;j<mesh.faces;++j) {
            VfFace face;
            if (vfTriangle(c,j,face)!=0u) { vlFault(VL_FAULT_TASKS); return; }
            GsRaster raster=gsRaster(face.binding);
            if (raster.blendModeType>VF_MASKED) continue;
            const bool masked=raster.blendModeType==VF_MASKED;
            VlVertex vertices[3];
            for (uint k=0u;k<3u;++k) {
                uvec3 bits;
                if (!geoPosition(mesh,face.words[2u+k],bits)) { vlFault(VL_FAULT_TASKS); return; }
                vertices[k].p=t.axes*uintBitsToFloat(bits)+t.translation-f.LightPos;
                vertices[k].uv=vec2(0.0);
                vertices[k].hasUv=false;
                if (masked && !vfMaskVertex(c,face,raster,face.words[2u+k],
                    vertices[k].uv,vertices[k].hasUv)) {
                    vlFault(VL_FAULT_DEPTH);
                    return;
                }
            }
            VlVertex clipped[4];
            int count=vlClipNear(vertices,clipped,f.NearZ,f.W);
            if (count<3) continue;
            VlCounts counts=VlCounts(0u,0u,0u,0u,0u);
            uint levels=mask;
            while (levels!=0u) {
                uint mip=uint(findLSB(levels));
                levels&=levels-1u;
                for (int k=1;k<count-1;++k) {
                    VlVertex tri[3];
                    tri[0]=clipped[0];
                    tri[1]=clipped[k];
                    tri[2]=clipped[k+1];
                    vlRasterTriangle(faceIndex,mip,dynamic,f,tri,raster,face.binding,masked,counts);
                }
            }
            if (counts.writes!=0u) vlCount(16u,counts.writes);
            if (counts.rejected!=0u) vlCount(17u,counts.rejected);
        }
    }
}
