#version 450
// UE 5.6.1 NaniteVertexFactory.ush:607-699,834-863,915-960.
// One invocation per compacted covered pixel. Reconstructs only what the
// texture consumer needs: camera-relative position, unflipped world normal,
// sampling UV and its analytic derivatives, flags, material address and the
// role presence mask. Inspection keeps the complete 128-word witness.
// Production decodes only the columns it consumes: position (3..5), normal
// (6..8), UV0 (13..14) and the tangent stream (9..12 or the raster-selected
// auxiliary slot). Aux0..Aux3, the unused vertex columns and vfTransform's
// world/previous projections are never built here; the 31-column VfVertex
// witness stays exclusive to inspection.
//@MAHO_UBO_BLOCK@
struct SrSurface {
    vec3 relative;
    vec3 normal;
    vec3 positionDx;
    vec3 positionDy;
    vec2 uv;
    vec2 uvDx;
    vec2 uvDy;
    uint flags;
    uint materialAddress;
    uint roleMask;
    uint status;
};

// One production vertex: the same arithmetic as VfVertex's consumed fields,
// without the 31-word witness array (3 x 31 words = 372 B of local state).
struct SrProductionVertex {
    vec3 local;
    vec3 normal;
    vec3 tangent;
    vec2 rawUv;
    vec2 uv;
    uint valid;
};

uint srProductionVertex(VfCluster c,VfFace face,GsRaster raster,uint flags,uint tangentOffset,
                        uvec3 sourceType,uint vertex,out SrProductionVertex v) {
    v.local=vec3(0);
    v.normal=vec3(0);
    v.tangent=vec3(0);
    v.rawUv=vec2(0);
    v.uv=vec2(0);
    v.valid=0u;
    uvec3 bits;
    if (!geoPosition(c.mesh,vertex,bits)) return 18u;
    v.local=uintBitsToFloat(bits);
    if (sourceType.x!=VF_MISSING) {
        uint x,y,z;
        if (!geoWord(c.mesh,6u,vertex,x) || !geoWord(c.mesh,7u,vertex,y) ||
            !geoWord(c.mesh,8u,vertex,z)) return 18u;
        vec3 normal;
        if (vfDirection(c.scene,uintBitsToFloat(uvec3(x,y,z)),true,normal)) {
            v.normal=normal;
            v.valid|=VF_NORMAL;
        }
    }
    // vfAxisTangent only needs the tangent stream when a usable normal
    // exists. VF_DERIVATIVES and VF_MISSING never read it.
    if ((v.valid&VF_NORMAL)!=0u && sourceType.y!=VF_MISSING && sourceType.y!=VF_DERIVATIVES) {
        uint x,y,z,w;
        if (!geoWord(c.mesh,tangentOffset,vertex,x) ||
            !geoWord(c.mesh,tangentOffset+1u,vertex,y) ||
            !geoWord(c.mesh,tangentOffset+2u,vertex,z) ||
            !geoWord(c.mesh,tangentOffset+3u,vertex,w)) return 18u;
        vec4 tangent;
        if (vfAxisTangent(c.scene,uintBitsToFloat(uvec4(x,y,z,w)),v.normal,tangent)) {
            v.tangent=tangent.xyz;
            v.valid|=VF_TANGENT;
        }
    }
    // vfUv rejects generated UVs and applies the section's tiling to the
    // authored bits. The NaN/Inf check matches vfVertex's error 18.
    if ((flags&4u)!=0u) {
        uint x,y;
        if (!geoWord(c.mesh,13u,vertex,x) || !geoWord(c.mesh,14u,vertex,y)) return 18u;
        vec2 uv;
        if (vfUv(face,raster,uvec2(x,y),uv)) {
            if (any(isnan(uv)) || any(isinf(uv))) return 18u;
            v.uv=uv;
            v.rawUv=uintBitsToFloat(uvec2(x,y));
            v.valid|=VF_UV;
        }
    }
    return 0u;
}

SrSurface srSurfaceGeometry(uint pixel,DrVisibility hit,VfCluster c,VfFace face,GsRaster raster) {
    SrSurface o;
    o.relative=vec3(0.0);
    o.normal=vec3(0.0);
    o.positionDx=vec3(0.0);
    o.positionDy=vec3(0.0);
    o.uv=vec2(0.0);
    o.uvDx=vec2(0.0);
    o.uvDy=vec2(0.0);
    o.flags=0u;
    o.materialAddress=0u;
    o.roleMask=0u;
    o.status=0u;

    // Section metadata is invariant across the face's three corners. An
    // explicit 255 delegates tangent reconstruction to the surface; any other
    // missing/ill-typed slot is the same error 18 vfVertex reports.
    const uint descriptor=face.descriptorIndex;
    const uint flags=gDirectory[descriptor+3u];
    const uint streams=gDirectory[descriptor+6u];
    uvec3 sourceType=uvec3(vfSource(flags,streams,VF_NORMAL),vfSource(flags,streams,VF_TANGENT),
                           vfSource(flags,streams,VF_UV));
    uint tangentOffset=9u;
    if (raster.tangentSlotAuthored) {
        if (raster.tangentSlot==255u) sourceType.y=VF_DERIVATIVES;
        else {
            if (raster.tangentSlot>=4u || gDirectory[descriptor+7u+3u*raster.tangentSlot]!=4u) {
                o.status=18u;
                return o;
            }
            tangentOffset=15u+4u*raster.tangentSlot;
            sourceType.y=VF_AUXILIARY;
        }
    }

    SrProductionVertex v0,v1,v2;
    uint error=srProductionVertex(c,face,raster,flags,tangentOffset,sourceType,face.words[2u],v0);
    if (error!=0u) { o.status=error; return o; }
    error=srProductionVertex(c,face,raster,flags,tangentOffset,sourceType,face.words[3u],v1);
    if (error!=0u) { o.status=error; return o; }
    error=srProductionVertex(c,face,raster,flags,tangentOffset,sourceType,face.words[4u],v2);
    if (error!=0u) { o.status=error; return o; }
    vec3 local[3]=vec3[3](v0.local,v1.local,v2.local);
    vec2 raw[3]=vec2[3]((v0.valid&VF_UV)!=0u?v0.rawUv:vec2(0),
                        (v1.valid&VF_UV)!=0u?v1.rawUv:vec2(0),
                        (v2.valid&VF_UV)!=0u?v2.rawUv:vec2(0));
    vec2 uv[3]=vec2[3](v0.uv,v1.uv,v2.uv);
    uint valid=(v0.valid&v1.valid&v2.valid)&(VF_NORMAL|VF_TANGENT|VF_UV);

    uvec2 p=uvec2(pixel%drWidth(),pixel/drWidth());
    SurfaceWeights w;
    if (!surfaceGradient(c.scene,local,vec2(p)+0.5,w)) {
        o.status=20u;
        return o;
    }
    // Interpolate in local space. Translation must not enter the
    // derivatives, including when a large world origin hides local edges.
    VcTransform t=vcTransform(c.scene);
    vec3 point=srInterpolate(local[0],local[1],local[2],w.b);
    vec3 model=t.axes*point;
    vec3 relative=model+t.translation;
    vec3 e1=local[1]-local[0],e2=local[2]-local[0];
    vec3 positionDx=t.axes*(e1*w.dx.y+e2*w.dx.z);
    vec3 positionDy=t.axes*(e1*w.dy.y+e2*w.dy.z);
    if (!vfFinite(relative) || !vfFinite(positionDx) || !vfFinite(positionDy)) {
        o.status=21u;
        return o;
    }

    vec3 normal=vec3(0.0);
    vec4 tangent=vec4(0.0);
    if ((valid&VF_NORMAL)==0u ||
        !vfUnit(srInterpolate(v0.normal,v1.normal,v2.normal,w.b),normal)) {
        valid&=~(VF_NORMAL|VF_TANGENT);
    } else {
        if (sourceType.y==VF_DERIVATIVES) {
            if ((valid&VF_UV)!=0u && srDerivedTangent(c.scene,local,raw,normal,tangent)) valid|=VF_TANGENT;
        } else if ((valid&VF_TANGENT)!=0u) {
            vec3 axis=srInterpolate(v0.tangent,v1.tangent,v2.tangent,w.b);
            vec3 projected;
            if (!vfUnit(cross(cross(normal,axis),normal),projected)) valid&=~VF_TANGENT;
        }
    }

    vec2 rawValue=vec2(0.0),rawDx=vec2(0.0),rawDy=vec2(0.0);
    vec2 uvValue=vec2(0.0),uvDx=vec2(0.0),uvDy=vec2(0.0);
    if ((valid&VF_UV)!=0u) {
        surfaceUv(w,raw,rawValue,rawDx,rawDy);
        surfaceUv(w,uv,uvValue,uvDx,uvDy);
        if (!vfFinite(vec3(rawValue,rawDx.x)) || !vfFinite(vec3(rawDx.y,rawDy)) ||
            !vfFinite(vec3(uvValue,uvDx.x)) || !vfFinite(vec3(uvDx.y,uvDy))) {
            o.status=21u;
            return o;
        }
    }

    o.relative=relative;
    o.normal=normal;
    o.positionDx=positionDx;
    o.positionDy=positionDy;
    o.uv=uvValue;
    o.uvDx=uvDx;
    o.uvDy=uvDy;
    o.flags=srFlags(hit.front,c.scene,raster,valid);
    o.materialAddress=face.binding.materialAddress;
    uint mask=0u;
    for (uint role=0u;role<GS_TEXTURE_ROLES;++role)
        if (gsTable[o.materialAddress+20u+role*4u]!=~0u) mask|=1u<<role;
    o.roleMask=mask;
    return o;
}

void main() {
    const uint index=srLinearInvocation();
    const uint count=srHeader[0];
    if (index>=count) return;
    const uint pixel=srRecords[index].Header.x;
    uint status=0u;
    uvec2 words=uvec2(0u);
    uvec2 triangle=uvec2(0u);
    uint faceIndex=0u;
    SrSurface surface;
    surface.flags=0u;
    surface.materialAddress=0u;
    surface.roleMask=0u;
    surface.status=0u;

    if (!srPublication()) {
        status=1u;
    } else if (pixel>=drWidth()*drHeight()) {
        status=5u;
    } else {
        words=srWinner(pixel);
        if (words==uvec2(0u)) {
            status=5u;
        } else {
            DrVisibility hit=drDecode(words);
            faceIndex=hit.face;
            if (words.y>floatBitsToUint(1.0) || !drResolve(hit,triangle)) {
                status=2u;
            } else {
                VfCluster c;
                VfFace face;
                status=drOpen(triangle,c,face);
                if (status==0u) {
                    GsRaster raster=gsRaster(face.binding);
                    if (raster.blendModeType>VF_MASKED || (!hit.front && !raster.twoSided)) {
                        status=3u;
                    } else {
                        surface=srSurfaceGeometry(pixel,hit,c,face,raster);
                        status=surface.status;
                    }
                }
            }
        }
    }

#ifdef SR_SHADOW
    const uint dest=pixel*2u;
    if (pixel>=uint(srDifferentials4.length())/2u) {
        status=22u;
    } else if (status!=0u) {
        srDifferentials4[dest]=uvec4(0u);
        srDifferentials4[dest+1u]=uvec4(0u);
    } else {
        const uint taskBase=VF_HEADER+VF_TASK*triangle.x;
        const uint slot=vfQueue[taskBase];
        const uint cluster=vfQueue[taskBase+8u];
        if (slot>(~0u>>7u) || faceIndex>=128u) status=23u;
        srDifferentials4[dest]=uvec4(floatBitsToUint(surface.positionDx.x),
            floatBitsToUint(surface.positionDx.y),floatBitsToUint(surface.positionDx.z),
            floatBitsToUint(surface.positionDy.x));
        srDifferentials4[dest+1u]=uvec4(floatBitsToUint(surface.positionDy.y),
            floatBitsToUint(surface.positionDy.z),(slot<<7u)|faceIndex,cluster);
    }
#endif

    // The record status is the final status after the optional shadow-caster
    // checks. Shade never reads the attribute rows of a failed record; clear
    // them so a slot can never expose the previous frame's values.
    if (status==0u) {
        srRecords[index].Header=uvec4(pixel,surface.flags,surface.materialAddress,surface.roleMask);
        srRecords[index].Position=uvec4(floatBitsToUint(surface.relative),
            floatBitsToUint(surface.normal.x));
        srRecords[index].NormalUv=uvec4(floatBitsToUint(surface.normal.y),
            floatBitsToUint(surface.normal.z),floatBitsToUint(surface.uv.x),
            floatBitsToUint(surface.uv.y));
        srRecords[index].UvDerivatives=uvec4(floatBitsToUint(surface.uvDx.x),
            floatBitsToUint(surface.uvDx.y),floatBitsToUint(surface.uvDy.x),
            floatBitsToUint(surface.uvDy.y));
    } else {
        srRecords[index].Header=uvec4(pixel,0u,0u,status<<16u);
        srRecords[index].Position=uvec4(0u);
        srRecords[index].NormalUv=uvec4(0u);
        srRecords[index].UvDerivatives=uvec4(0u);
    }
}
