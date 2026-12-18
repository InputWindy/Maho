#version 450
// Resolve every referenced corner. The production results are attribute
// availability per cluster and texture demand. Witness writes are optional.
shared uint vfCommon;
shared uint vfAny;
shared uint vfRoles;
shared uint vfFaces;
shared uint vfSamples;
shared uint vfMasked;
shared uint vfRejected;

void vfWriteFace(uint a,uint face,VfFace t,GsRaster raster) {
    vfResults[a]=face;
    for (uint j=0u;j<6u;++j) vfResults[a+1u+j]=t.words[j];
    vfResults[a+7u]=t.originalSlot;
    vfResults[a+8u]=t.binding.material;
    vfStore(a+9u,gsQuad(t.binding.bindingAddress+2u));
    vfResults[a+13u]=gDirectory[t.descriptorIndex+3u];
    vfResults[a+14u]=gDirectory[t.descriptorIndex+6u];
    for (uint j=0u;j<12u;++j) vfResults[a+15u+j]=gDirectory[t.descriptorIndex+7u+j];
    vfStore(a+27u,uvec3(raster.blendModeType,
        (raster.twoSided?1u:0u)|(raster.modulate?2u:0u)|(raster.tangentSlotAuthored?4u:0u),
        floatBitsToUint(raster.alphaCutoff)));
    vfStore(a+30u,floatBitsToUint(raster.baseColor));
    vfStore(a+34u,uvec4(floatBitsToUint(raster.uvTiling),raster.vertexTintSlot,raster.tangentSlot));
    vfResults[a+38u]=raster.outlineNormalSlot;
    // Raster order at 39..41 is the position-only path's permutation.
    for (uint role=0u;role<GS_TEXTURE_ROLES;++role) {
        GsTexture ref;
        gsTexture(t.binding,role,ref);
        vfStore(a+42u+role*4u,uvec4(ref.resourceIndex,ref.layer,ref.generation));
    }
}

bool vfWriteVertex(uint a,VfVertex v,float alpha,bool pass) {
    uvec3 world=floatBitsToUint(v.position.world),previous=floatBitsToUint(v.position.previous);
    for (uint k=0u;k<3u;++k)
        if (vfResults[a+31u+k]!=world[k] || vfResults[a+34u+k]!=previous[k] ||
            vfResults[a+74u+k]!=v.position.bits[k]) return false;
    for (uint k=0u;k<31u;++k) vfResults[a+k]=v.words[k];
    vfStore(a+37u,world);
    vfStore(a+40u,previous);
    vfStore(a+43u,floatBitsToUint(v.normal));
    vfStore(a+46u,floatBitsToUint(v.tangent));
    for (uint k=0u;k<4u;++k) vfStore(a+50u+4u*k,floatBitsToUint(v.aux[k]));
    vfStore(a+66u,uvec4(floatBitsToUint(v.uv),floatBitsToUint(alpha),uint(pass)));
    vfStore(a+70u,uvec4(v.sourceType,v.validMask));
    return true;
}

uint vfProcessFace(VfCluster c,uint product,uint face,out uint corner) {
    corner=~0u;
    VfFace t;
    uint error=vfTriangle(c,face,t);
    if (error!=0u) return error;
    GsRaster raster=gsRaster(t.binding);
    uint header;
    bool inspect=vfWitness(product,c.mesh.faces,face,header);
    if (inspect) vfWriteFace(header,face,t,raster);
    uint availableInAll=~0u,combined=0u,roles=0u,samples=0u,rejected=0u;
    for (corner=0u;corner<3u;++corner) {
        VfVertex v;
        error=vfVertex(c,t,raster,t.words[2u+corner],v);
        if (error!=0u) return error;
        uint a=inspect?header+VF_FACE_HEADER+corner*VF_CORNER:0u;
        vec2 uv=v.uv;
        bool hasUv=(v.validMask&VF_UV)!=0u;
        if (raster.blendModeType==VF_MASKED) {
            // Exercise the same lightweight UV path used before coverage.
            // Match the full attributes and issue only one sample per role.
            if (!vfMaskVertex(c,t,raster,t.words[2u+corner],uv,hasUv) ||
                hasUv!=((v.validMask&VF_UV)!=0u) || floatBitsToUint(uv)!=floatBitsToUint(v.uv)) return 21u;
        }
        bool hasAlbedo=false,readAlbedo=false;
        float albedoAlpha=0.0;
        for (uint role=0u;role<GS_TEXTURE_ROLES;++role) {
            GsTexture ref;
            if (!gsTexture(t.binding,role,ref)) continue;
            if (role==GS_ALBEDO) hasAlbedo=true;
#ifdef VF_WITH_TEXTURES
            if (!hasUv) continue;
            // Explicit level zero for vertex-driven prefetch. Raster and
            // resolve use the same sampler with continuous UV gradients.
            VtSample tex;
            if (!vtSample(ref.resourceIndex,ref.generation,vfMapping(),ref.layer,
                          uv,false,vec2(0),vec2(0),0.0,1u,(vfWork.Inspect&2u)==0u,tex)) return 19u;
            roles|=1u<<role;
            ++samples;
            if (role==GS_ALBEDO) {
                readAlbedo=true;
                albedoAlpha=tex.rgba.a;
            }
            if (inspect) {
                uint b=a+80u+10u*role;
                vfStore(b,uvec4(tex.fine.requested,tex.fine.page,tex.fine.mip,tex.fine.slot));
                vfResults[b+4u]=tex.fine.generation.x;
                vfResults[b+5u]=tex.fine.generation.y;
                vfStore(b+6u,floatBitsToUint(tex.rgba));
            }
#else
            return 19u;
#endif
        }
        float alpha;
        bool available;
        bool pass=vfCoverage(raster,hasAlbedo,readAlbedo,albedoAlpha,alpha,available);
        if (available) v.validMask|=VF_ALPHA;
        if (!pass) ++rejected;
        availableInAll&=v.validMask;
        combined|=v.validMask;
        if (inspect && !vfWriteVertex(a,v,alpha,pass)) return 20u;
    }
    atomicAnd(vfCommon,availableInAll);
    atomicOr(vfAny,combined);
    atomicOr(vfRoles,roles);
    atomicAdd(vfSamples,samples);
    if (raster.blendModeType==VF_MASKED) atomicAdd(vfMasked,3u);
    atomicAdd(vfRejected,rejected);
    atomicAdd(vfFaces,1u);
    return 0u;
}

void main() {
    uint product;
    VfCluster c;
    if (!vfBegin(vfWorkIndex(),product,c)) return;
    uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        vfCommon=~0u;
        vfAny=0u;
        vfRoles=0u;
        vfFaces=0u;
        vfSamples=0u;
        vfMasked=0u;
        vfRejected=0u;
    }
    barrier();
    for (uint face=lane;face<c.mesh.faces;face+=gl_WorkGroupSize.x) {
        uint corner;
        uint error=vfProcessFace(c,product,face,corner);
        if (error!=0u) vfFault(error,face,corner);
    }
    barrier();
    if (lane!=0u || vfFaces!=c.mesh.faces) return;
    vfStore(product+13u,uvec3(vfCommon,vfAny,vfRoles));
    atomicAdd(vfResults[3],1u);
    atomicAdd(vfResults[4],vfFaces);
    atomicAdd(vfResults[5],vfSamples);
    atomicAdd(vfResults[6],vfMasked);
    atomicAdd(vfResults[7],vfRejected);
}
