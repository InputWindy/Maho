#version 450
//@MAHO_UBO_BLOCK@
// Deformed per-pixel screen velocity. For a winning instance present in the
// deformed vertex store, the winning visibility triangle is decoded and its
// current and previous LOCAL positions are interpolated with exact
// perspective-correct barycentrics at the unjittered sample. Each local
// position is transformed by the instance's current / previous row and
// projected with the previous view-projection. The rigid, non-deformed path
// reproduces KMotionVectorGlsl.glsl exactly. UE 5.6 VelocityCommon.ush:9-21,
// NaniteVertexDeformation.ush:456-519.
layout(local_size_x=64) in;
layout(binding=20,rg16f) uniform image2D mvVelocityOut;

// Screen-space barycentrics: p = lambda.x*a + lambda.y*b + lambda.z*c.
bool vdScreenBarycentric(vec2 p,vec2 a,vec2 b,vec2 c,out vec3 lambda) {
    lambda=vec3(0.0);
    float area=(b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
    if (abs(area)<1.0e-20) return false;
    lambda.x=((b.x-p.x)*(c.y-p.y)-(b.y-p.y)*(c.x-p.x))/area;
    lambda.y=((c.x-p.x)*(a.y-p.y)-(c.y-p.y)*(a.x-p.x))/area;
    lambda.z=1.0-lambda.x-lambda.y;
    return !any(isnan(lambda)) && !any(isinf(lambda));
}

// Exact rigid reprojection of the covered pixel (same derivation as
// KMotionVectorGlsl.glsl): reconstruct the current world point from depth and
// map it back through the current / previous instance rows.
vec3 vdRigidPreviousWorld(GsInstance inst,uvec2 now,vec2 unjittered,float depth) {
    vec4 CurrHom=mvParams.CurrInvViewProj*vec4(unjittered*2.0-1.0,depth,1.0);
    float CurrW=(abs(CurrHom.w)<1.0e-8)?1.0:CurrHom.w;
    vec3 CurrWorld=CurrHom.xyz/CurrW;
    vec3 PrevWorld=CurrWorld;
    bool bHasInstanceHistory=(inst.updated==now) && gsHistory(inst,now);
    if (bHasInstanceHistory) {
        vec4 r0=gsRow(inst,0u);
        vec4 r1=gsRow(inst,1u);
        vec4 r2=gsRow(inst,2u);
        vec3 Translation=vec3(r0.w,r1.w,r2.w);
        mat3 A=transpose(mat3(r0.xyz,r1.xyz,r2.xyz));
        float Det=determinant(A);
        if (abs(Det)>1.0e-12) {
            vec3 Local=inverse(A)*(CurrWorld-Translation);
            vec4 p0=gsPreviousRow(inst,now,0u);
            vec4 p1=gsPreviousRow(inst,now,1u);
            vec4 p2=gsPreviousRow(inst,now,2u);
            PrevWorld=vec3(dot(p0,vec4(Local,1.0)),dot(p1,vec4(Local,1.0)),dot(p2,vec4(Local,1.0)));
        }
    }
    return PrevWorld;
}

void main() {
    ivec2 Size=imageSize(mvVelocityOut);
    uint width=uint(mvParams.ExtentAndJitter.x);
    uint height=uint(mvParams.ExtentAndJitter.y);
    uint pixel=gl_GlobalInvocationID.x;
    if (width==0u || height==0u || uint(Size.x)!=width || uint(Size.y)!=height) return;
    if (pixel>=width*height) return;
    ivec2 coord=ivec2(pixel%width,pixel/width);
    vec2 SizeF=vec2(width,height);
    vec2 Uv=(vec2(coord)+0.5)/SizeF;
    vec2 Jitter=mvParams.ExtentAndJitter.zw/SizeF;
    vec2 Unjittered=Uv-Jitter;

    if (mvParams.Meta.z!=0u) {
        imageStore(mvVelocityOut,coord,vec4(0.0));
        return;
    }

    uvec2 now=uvec2(mvParams.Meta.x,mvParams.Meta.y);
    uint word=DR_HEADER+2u*pixel;
    uvec2 words=uvec2(drSource[word],drSource[word+1u]);
    float depth=uintBitsToFloat(words.y);
    vec2 VelocityUv=vec2(0.0);

    if (words.x!=0u && depth>0.0) {
        DrVisibility hit=drDecode(words);
        uvec2 triangle=uvec2(0u);
        if (drResolve(hit,triangle)) {
            VfTask task=vfTask(triangle.x);
            GsInstance inst;
            if (gsResolve(task.slot,task.generation,inst)) {
                bool deformed=false;
                uint base,count;
                float pad;
                if (vdLookup(inst.slot,base,count,pad)) {
                    GeometryCluster mesh;
                    GeometryResource ref=GeometryResource(inst.geometry,inst.geometryGeneration,
                        uvec2(vfQueue[10u],vfQueue[11u]));
                    uint faceWords[6];
                    uint field;
                    if (geoCluster(ref,task.cluster,mesh) &&
                        geoTriangle(mesh,triangle.y,faceWords,field)) {
                        vec3 currLocal[3];
                        vec3 prevLocal[3];
                        bool complete=true;
                        for (uint k=0u;k<3u;++k) {
                            vec3 normal;
                            vec4 tangent;
                            if (!vdFetchDeformedLocalFull(mesh,inst.slot,faceWords[2u+k],
                                    currLocal[k],prevLocal[k],normal,tangent)) {
                                complete=false;
                                break;
                            }
                        }
                        if (complete) {
                            vec4 cr0=gsRow(inst,0u);
                            vec4 cr1=gsRow(inst,1u);
                            vec4 cr2=gsRow(inst,2u);
                            vec4 pr0=gsPreviousRow(inst,now,0u);
                            vec4 pr1=gsPreviousRow(inst,now,1u);
                            vec4 pr2=gsPreviousRow(inst,now,2u);
                            vec4 clip[3];
                            vec2 ndc[3];
                            bool projected=true;
                            for (uint k=0u;k<3u;++k) {
                                vec3 world=vec3(dot(cr0,vec4(currLocal[k],1.0)),
                                    dot(cr1,vec4(currLocal[k],1.0)),dot(cr2,vec4(currLocal[k],1.0)));
                                clip[k]=mvParams.CurrViewProj*vec4(world,1.0);
                                if (abs(clip[k].w)<1.0e-8) { projected=false; break; }
                                ndc[k]=clip[k].xy/clip[k].w;
                            }
                            if (projected) {
                                vec3 lambda;
                                if (vdScreenBarycentric(Unjittered*2.0-1.0,ndc[0],ndc[1],ndc[2],lambda)) {
                                    vec3 invW=vec3(1.0/clip[0].w,1.0/clip[1].w,1.0/clip[2].w);
                                    vec3 bw=lambda*invW;
                                    float denom=bw.x+bw.y+bw.z;
                                    if (abs(denom)>1.0e-12) {
                                        bw/=denom;
                                        vec3 currLocalPos=bw.x*currLocal[0]+bw.y*currLocal[1]+bw.z*currLocal[2];
                                        vec3 currWorld=vec3(dot(cr0,vec4(currLocalPos,1.0)),
                                            dot(cr1,vec4(currLocalPos,1.0)),dot(cr2,vec4(currLocalPos,1.0)));
                                        vec4 currClip=mvParams.CurrViewProj*vec4(currWorld,1.0);
                                        if (abs(currClip.w)>1.0e-8 && !any(isnan(currClip)) && !any(isinf(currClip))) {
                                            vec3 prevLocalPos=bw.x*prevLocal[0]+bw.y*prevLocal[1]+bw.z*prevLocal[2];
                                            vec3 prevWorld=vec3(dot(pr0,vec4(prevLocalPos,1.0)),
                                                dot(pr1,vec4(prevLocalPos,1.0)),dot(pr2,vec4(prevLocalPos,1.0)));
                                            vec4 prevClip=mvParams.PrevViewProj*vec4(prevWorld,1.0);
                                            if (abs(prevClip.w)>1.0e-8) {
                                                vec2 prevUv=(prevClip.xy/prevClip.w)*0.5+0.5;
                                                VelocityUv=prevUv-Unjittered;
                                                deformed=true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!deformed) {
                    vec3 prevWorld=vdRigidPreviousWorld(inst,now,Unjittered,depth);
                    vec4 prevClip=mvParams.PrevViewProj*vec4(prevWorld,1.0);
                    if (abs(prevClip.w)>1.0e-8) {
                        vec2 prevUv=(prevClip.xy/prevClip.w)*0.5+0.5;
                        VelocityUv=prevUv-Unjittered;
                    }
                }
            }
        }
    } else {
        vec4 FarPoint=mvParams.CurrInvViewProj*vec4(Unjittered*2.0-1.0,0.0,1.0);
        vec4 PrevClip=mvParams.PrevViewProj*FarPoint;
        vec2 PrevUv=Unjittered;
        if (abs(PrevClip.w)>1.0e-8) PrevUv=(PrevClip.xy/PrevClip.w)*0.5+0.5;
        VelocityUv=PrevUv-Unjittered;
    }

    if (any(isnan(VelocityUv)) || any(isinf(VelocityUv))) VelocityUv=vec2(0.0);
    imageStore(mvVelocityOut,coord,vec4(VelocityUv,0.0,0.0));
}
