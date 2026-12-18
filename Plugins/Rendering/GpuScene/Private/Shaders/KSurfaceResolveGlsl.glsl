#version 450
// UE 5.6.1 NaniteVertexFactory.ush:607-699,834-863,915-960.
// One invocation per pixel, GPAG original corner order throughout.
//@MAHO_UBO_BLOCK@
void srStore(uint a,uvec4 v) {
    for (uint i=0u;i<4u;++i) srScratch[a+i]=v[i];
}
void srStore(uint a,vec3 v) {
    for (uint i=0u;i<3u;++i) srScratch[a+i]=floatBitsToUint(v[i]);
}

bool srStoreUv(uint a,SurfaceWeights w,vec2 values[3]) {
    vec2 uv,dx,dy;
    surfaceUv(w,values,uv,dx,dy);
    if (!vfFinite(vec3(uv,dx.x)) || !vfFinite(vec3(dx.y,dy))) return false;
    srStore(a,vec3(uv,dx.x));
    srStore(a+3u,vec3(dx.y,dy));
    return true;
}

vec3 srInterpolate(vec3 a,vec3 b,vec3 c,vec3 weights) {
    precise vec3 value=a+((b-a)*weights.y+(c-a)*weights.z);
    return value;
}

// NaniteAttributeDecode.ush:787-815. The original UV0 and local edges
// define the cotangent frame, even when the sampled UV has been tiled.
// A zero Jacobian cannot supply a handed frame. Do not invent an axis.
bool srDerivedTangent(GsInstance instance,vec3 points[3],vec2 uv[3],vec3 normal,out vec4 tangent) {
    tangent=vec4(0.0);
    vec2 a=uv[1]-uv[0],b=uv[2]-uv[0];
    precise float determinantUv=a.x*b.y-a.y*b.x;
    if (determinantUv==0.0 || isinf(determinantUv) || isnan(determinantUv)) return false;
    // Pull the interpolated world co-normal back to local space.
    vec3 n;
    if (!vfUnit(transpose(vcTransform(instance).axes)*normal,n)) return false;
    vec3 p=cross(n,points[2]-points[0]),q=cross(points[1]-points[0],n);
    vec3 u,v;
    if (!vfUnit(p*a.x+q*b.x,u) || !vfUnit(p*a.y+q*b.y,v)) return false;
    float signValue=sign(dot(v,cross(n,u)));
    return vfAxisTangent(instance,vec4(u,signValue),normal,tangent);
}

// StandardAssets.h:121-145. Interpolation and instance transform are
// independent. vfVertex has applied the declared transform exactly once.
bool srAux(vec4 a,vec4 b,vec4 c,vec4 selected,vec3 weights,uint interpolation,out vec4 result) {
    if (interpolation==3u) result=selected;
    else {
        vec4 v=a+((b-a)*weights.y+(c-a)*weights.z);
        if (interpolation!=0u) {
            vec3 unit;
            if (!vfUnit(v.xyz,unit)) return false;
            v.xyz=unit;
            if (interpolation==2u) v.w=selected.w;
        }
        result=v;
    }
    return true;
}

uint srGeometry(uint a,uint pixel,DrVisibility hit,VfCluster c,VfFace face,GsRaster raster,out uint flags) {
    VfVertex v[3];
    vec3 local[3];
    vec2 raw[3],uv[3];
    uint valid=~0u;
    for (uint i=0u;i<3u;++i) {
        uint error=vfVertex(c,face,raster,face.words[2u+i],v[i]);
        if (error!=0u) return error;
        local[i]=uintBitsToFloat(v[i].position.bits);
        valid&=v[i].validMask;
        raw[i]=(v[i].validMask&VF_UV)!=0u?uintBitsToFloat(uvec2(v[i].words[13],v[i].words[14])):vec2(0);
        uv[i]=v[i].uv;
    }
    uvec2 p=uvec2(pixel%drWidth(),pixel/drWidth());
    SurfaceWeights w;
    if (!surfaceGradient(c.scene,local,vec2(p)+0.5,w)) return 20u;
    uint dominant=w.b.y>w.b.x?1u:0u;
    if (w.b.z>w.b[dominant]) dominant=2u;
    srScratch[a+35u]=srBytes(vfOrder(c.scene,false),dominant);
    srStore(a+65u,w.b);
    srStore(a+68u,w.dx);
    srStore(a+71u,w.dy);

    // Interpolate first in local space. Translation must not enter the
    // derivatives, including when a large world origin hides local edges.
    VcTransform t=vcTransform(c.scene);
    vec3 point=srInterpolate(local[0],local[1],local[2],w.b);
    vec3 model=t.axes*point;
    vec3 world=model+vec3(gsRow(c.scene,0u).w,gsRow(c.scene,1u).w,gsRow(c.scene,2u).w);
    vec3 relative=model+t.translation;
    vec3 e1=local[1]-local[0],e2=local[2]-local[0];
    vec3 dx=t.axes*(e1*w.dx.y+e2*w.dx.z);
    vec3 dy=t.axes*(e1*w.dy.y+e2*w.dy.z);
    vec3 receiver=drReceiver(p,uvec2(drWidth(),drHeight()),hit.depth,
                             vfWork.DepthA,vfWork.DepthB,vec2(vfWork.ScaleX,vfWork.ScaleY),transpose(vcView()),
                             unpackSnorm2x16(vfWork.PackedJitter));
    if (!vfFinite(world) || !vfFinite(relative) || !vfFinite(dx) || !vfFinite(dy) || !vfFinite(receiver)) return 21u;
    srStore(a+74u,world);
    srStore(a+77u,relative);
    srStore(a+80u,dx);
    srStore(a+83u,dy);
    srStore(a+86u,receiver);

    vec3 normal=vec3(0.0);
    vec4 tangent=vec4(0.0);
    vec3 bitangent=vec3(0.0);
    if ((valid&VF_NORMAL)==0u ||
        !vfUnit(srInterpolate(v[0].normal,v[1].normal,v[2].normal,w.b),normal)) {
        valid&=~(VF_NORMAL|VF_TANGENT);
    } else {
        if (v[0].sourceType.y==VF_DERIVATIVES) {
            if ((valid&VF_UV)!=0u && srDerivedTangent(c.scene,local,raw,normal,tangent)) valid|=VF_TANGENT;
        } else if ((valid&VF_TANGENT)!=0u) {
            vec3 axis=srInterpolate(v[0].tangent.xyz,v[1].tangent.xyz,v[2].tangent.xyz,w.b);
            vec3 projected;
            if (vfUnit(cross(cross(normal,axis),normal),projected))
                tangent=vec4(projected,v[dominant].tangent.w);
            else valid&=~VF_TANGENT;
        }
        if ((valid&VF_TANGENT)!=0u) bitangent=cross(normal,tangent.xyz)*tangent.w;
    }
    srStore(a+89u,normal);
    srStore(a+92u,floatBitsToUint(tangent));
    srStore(a+96u,bitangent);
    for (uint j=0u;j<4u;++j) {
        uint k=face.descriptorIndex+7u+3u*j;
        uint interpolation=gDirectory[k+1u];
        srScratch[a+44u+j]=srBytes(uvec3(gDirectory[k],interpolation,gDirectory[k+2u]),0u);
        vec4 value=vec4(0);
        uint flag=VF_AUX0<<j;
        if ((valid&flag)!=0u && !srAux(v[0].aux[j],v[1].aux[j],v[2].aux[j],v[dominant].aux[j],
                                     w.b,interpolation,value)) {
            value=vec4(0);
            valid&=~flag;
        }
        if (any(isnan(value)) || any(isinf(value))) return 21u;
        srStore(a+99u+4u*j,floatBitsToUint(value));
    }
    if (!srStoreUv(a+115u,w,raw) || !srStoreUv(a+121u,w,uv)) return 21u;
    srScratch[a+127u]=srBytes(v[0].sourceType,valid);
    flags=srFlags(hit.front,c.scene,raster,valid);
    return 0u;
}

uint srResolve(uint a,uint pixel) {
    if (!srPublication()) return SR_ERROR|1u;
    uvec2 words=srWinner(pixel);
    if (words==uvec2(0u)) return 0u;
    DrVisibility hit=drDecode(words);
    uvec2 triangle;
    if (words.y>floatBitsToUint(1.0) || !drResolve(hit,triangle)) return SR_ERROR|2u;
    VfCluster c;
    VfFace face;
    uint error=drOpen(triangle,c,face);
    if (error!=0u) return SR_ERROR|error;
    GsRaster raster=gsRaster(face.binding);
    if (raster.blendModeType>VF_MASKED || (!hit.front && !raster.twoSided)) return SR_ERROR|3u;
    uint flags;
    error=srGeometry(a,pixel,hit,c,face,raster,flags);
    if (error!=0u) return SR_ERROR|error;
    srStore(a+1u,uvec4(pixel,words,triangle.x));
    for (uint i=0u;i<VF_TASK;++i) srScratch[a+5u+i]=vfQueue[VF_HEADER+VF_TASK*triangle.x+i];
    srStore(a+21u,gsQuad(gsTable[4]+4u*c.scene.instance));
    srStore(a+25u,gsQuad(gsColumn(c.scene.slot,1u)));
    for (uint i=0u;i<6u;++i) srScratch[a+29u+i]=face.words[i];
    srScratch[a+36u]=face.originalSlot;
    srScratch[a+37u]=face.binding.material;
    srStore(a+38u,gsQuad(face.binding.bindingAddress+2u));
    srScratch[a+42u]=gDirectory[face.descriptorIndex+3u];
    srScratch[a+43u]=gDirectory[face.descriptorIndex+6u];
    for (uint i=0u;i<17u;++i) srScratch[a+48u+i]=gsTable[face.binding.materialAddress+i];
    return flags;
}

void main() {
    uint index=gl_GlobalInvocationID.x;
    if (index>=vfWork.Count) return;
    uint a=SR_ROW*index;
    // Empty and failed rows only expose the status word. The consumer
    // must not observe stale attributes from an earlier batch.
    uint pixel=vfWork.Phase+index;
    uint status=srResolve(a,pixel);
#ifdef SR_SHADOW
    if (pixel>=uint(srDifferentials.length())/8u) {
        status=SR_ERROR|22u;
    } else {
        uint dest=pixel*8u;
        if ((status&SR_ERROR)==0u && status!=0u) {
            uint slot=srScratch[a+5u],face=drDecode(srWinner(pixel)).face;
            if (slot>(~0u>>7u) || face>=128u) status=SR_ERROR|23u;
            for (uint k=0u;k<6u;++k) srDifferentials[dest+k]=srScratch[a+80u+k];
            srDifferentials[dest+6u]=(slot<<7u)|face;
            srDifferentials[dest+7u]=srScratch[a+13u];
        } else {
            for (uint k=0u;k<8u;++k) srDifferentials[dest+k]=0u;
        }
    }
#endif
    srScratch[a]=status;
}
