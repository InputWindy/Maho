#version 450
// Plane-aware bilateral spatial filter for AO and the bent normal.
// UE 5.6.1 PostProcessAmbientOcclusion.usf:1471-1576 with the thread group
// and hard-coded downsample defects removed: every neighbour is a real
// full-resolution sample and the polygon plane is fitted from the same
// Reverse-Z depth publication.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared uint occCounts[2];

float occDepthBitsAt(uvec2 q) {
    uint idx=q.y*occWork.Width+q.x;
    return uintBitsToFloat(occDepth[32u+2u*idx+1u]);
}

float occLinearAt(ivec2 p,float fallback) {
    ivec2 lo=ivec2(0);
    ivec2 hi=ivec2(int(occWork.Width)-1,int(occWork.Height)-1);
    ivec2 q=clamp(p,lo,hi);
    float bits=occDepthBitsAt(uvec2(q));
    return bits==0.0?fallback:occLinearDepth(bits);
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    uint pixel=occGroup()*gl_WorkGroupSize.x+lane;
    uint pixels=occSize();
    if (lane<2u) occCounts[lane]=0u;
    uint ready=0u;
    if (lane==0u) {
        bool ok=occDepthReady() && occDenoiseSurface.length()>=8u*pixels &&
            occDenoiseIn.length()>=4u*pixels && occAoOut.length()>=4u*pixels;
        if (ok && !occIdentityBase()) {
            ok=false;
            if (occGroup()==0u && occReport.length()>=13u) atomicOr(occReport[12],OC_FAULT_REPORT);
        }
        ready=ok?1u:0u;
        if (!ok && occGroup()==0u && occReport.length()>=13u) atomicOr(occReport[12],OC_FAULT_INPUT);
    }
    if (lane==0u) occReady=ready;
    barrier();
    if (occReady==0u) {
        if (pixel<pixels && occAoOut.length()>=4u*pixels) {
            for (uint j=0u;j<3u;++j) occAoOut[4u*pixel+j]=0u;
            occAoOut[4u*pixel+3u]=floatBitsToUint(1.0);
        }
        return;
    }

    if (pixel<pixels) {
        uint a=8u*pixel;
        uint flags=occDenoiseSurface[a+6u];
        bool covered=(flags&1u)!=0u;
        bool normalValid=(flags&32u)!=0u;
        uvec2 px=uvec2(pixel%occWork.Width,pixel/occWork.Width);
        float depthBits=occDepthBitsAt(px);
        vec3 worldNormal=vec3(0.0);
        bool valid=covered && normalValid && depthBits!=0.0;

        if (normalValid) {
            worldNormal=uintBitsToFloat(uvec3(occDenoiseSurface[a+3u],occDenoiseSurface[a+4u],
                                             occDenoiseSurface[a+5u]));
            if ((flags&2u)==0u) worldNormal=-worldNormal;
            float nlen=length(worldNormal);
            if (!(nlen>0.0) || !occFinite(worldNormal) || isinf(nlen) || isnan(nlen)) {
                normalValid=false;
                valid=false;
            } else worldNormal=worldNormal/nlen;
        }
        if (valid) {
            vec3 viewPos=occViewLocal(px,depthBits);
            if (!occFinite(viewPos) || !(viewPos.z>0.0)) valid=false;
        }

        float finalAO=1.0;
        vec3 bentWorld=vec3(0.0);
        if (valid) {
            float centerZ=occLinearDepth(depthBits);
            int radius=int(occWork.FilterRadius);
            ivec2 c=ivec2(int(pixel%occWork.Width),int(pixel/occWork.Width));

            float zL=occLinearAt(c+ivec2(-1,0),centerZ);
            float zLL=occLinearAt(c+ivec2(-2,0),centerZ);
            float zR=occLinearAt(c+ivec2(1,0),centerZ);
            float zRR=occLinearAt(c+ivec2(2,0),centerZ);
            float zU=occLinearAt(c+ivec2(0,-1),centerZ);
            float zUU=occLinearAt(c+ivec2(0,-2),centerZ);
            float zD=occLinearAt(c+ivec2(0,1),centerZ);
            float zDD=occLinearAt(c+ivec2(0,2),centerZ);
            float cL=abs((zL+(zL-zLL))-centerZ);
            float cR=abs((zR+(zR-zRR))-centerZ);
            float cU=abs((zU+(zU-zUU))-centerZ);
            float cD=abs((zD+(zD-zDD))-centerZ);
            float zdx=(cL<cR)?(zL-zLL):(zRR-zR);
            float zdy=(cU<cD)?(zU-zUU):(zDD-zD);

            float rawAO=uintBitsToFloat(occDenoiseIn[4u*pixel+3u]);
            vec3 centerBent=uintBitsToFloat(uvec3(occDenoiseIn[4u*pixel],
                occDenoiseIn[4u*pixel+1u],occDenoiseIn[4u*pixel+2u]));
            if (!occFinite(rawAO) || rawAO<0.0 || rawAO>1.0) {
                rawAO=1.0;
                atomicOr(occReport[12],OC_FAULT_NUMERIC);
            }
            if (!occFinite(centerBent)) {
                centerBent=vec3(0.0);
                atomicOr(occReport[12],OC_FAULT_NUMERIC);
            }
            float centerBentLen=length(centerBent);
            if (centerBentLen>1e-6 && !isinf(centerBentLen) && !isnan(centerBentLen))
                centerBent=centerBent/centerBentLen;
            else centerBent=worldNormal;

            float sumAO=0.0;
            vec3 sumBent=vec3(0.0);
            float sumWeight=0.0;
            for (int dy=-radius;dy<=radius;++dy) {
                for (int dx=-radius;dx<=radius;++dx) {
                    ivec2 np=c+ivec2(dx,dy);
                    if (np.x<0 || np.y<0 || np.x>=int(occWork.Width) || np.y>=int(occWork.Height)) continue;
                    uvec2 nq=uvec2(np);
                    uint na=8u*(nq.y*occWork.Width+nq.x);
                    uint nf=occDenoiseSurface[na+6u];
                    if ((nf&1u)==0u || (nf&32u)==0u) continue;
                    float ndbits=occDepthBitsAt(nq);
                    if (ndbits==0.0) continue;
                    vec3 nwn=uintBitsToFloat(uvec3(occDenoiseSurface[na+3u],
                        occDenoiseSurface[na+4u],occDenoiseSurface[na+5u]));
                    if ((nf&2u)==0u) nwn=-nwn;
                    float nlen=length(nwn);
                    if (!(nlen>0.0) || !occFinite(nwn) || isinf(nlen) || isnan(nlen)) continue;
                    nwn=nwn/nlen;
                    float nz=occLinearDepth(ndbits);
                    float nao=uintBitsToFloat(occDenoiseIn[4u*(nq.y*occWork.Width+nq.x)+3u]);
                    vec3 nbn=uintBitsToFloat(uvec3(occDenoiseIn[4u*(nq.y*occWork.Width+nq.x)],
                        occDenoiseIn[4u*(nq.y*occWork.Width+nq.x)+1u],
                        occDenoiseIn[4u*(nq.y*occWork.Width+nq.x)+2u]));
                    if (!occFinite(nao) || nao<0.0 || nao>1.0 || !occFinite(nbn)) continue;

                    float planeZ=centerZ+zdx*float(dx)+zdy*float(dy);
                    float rel=abs(nz-planeZ)/max(centerZ,1e-3);
                    float depthWeight=1.0-clamp(rel*20.0,0.0,1.0);
                    float normalWeight=pow(clamp(dot(worldNormal,nwn),0.0,1.0),8.0);
                    float weight=depthWeight*normalWeight;
                    if (weight<=0.0) continue;
                    sumAO+=nao*weight;
                    sumBent+=nbn*weight;
                    sumWeight+=weight;
                }
            }
            float ao=rawAO;
            vec3 bent=centerBent;
            if (sumWeight>0.0) {
                ao=sumAO/sumWeight;
                bent=sumBent/sumWeight;
            }
            float bentLen=length(bent);
            if (!occFinite(bent) || !(bentLen>1e-6) || isinf(bentLen) || isnan(bentLen))
                bent=worldNormal;
            else bent=bent/bentLen;

            float fade=clamp(occLinearDepth(depthBits)*occWork.InvFadeRadius+occWork.FadeBias,
                             0.0,1.0);
            float faded=mix(ao,1.0,fade);
            finalAO=clamp(1.0-(1.0-pow(clamp(faded,0.0,1.0),occWork.Power))*occWork.Intensity,
                          0.0,1.0);
            if (!occFinite(finalAO)) finalAO=1.0;
            bentWorld=bent;
            atomicAdd(occCounts[0],1u);
            if (finalAO<1.0) atomicAdd(occCounts[1],1u);
        }

        uint o=4u*pixel;
        occAoOut[o]=floatBitsToUint(bentWorld.x);
        occAoOut[o+1u]=floatBitsToUint(bentWorld.y);
        occAoOut[o+2u]=floatBitsToUint(bentWorld.z);
        occAoOut[o+3u]=floatBitsToUint(finalAO);
    }

    barrier();
    if (lane<2u && occCounts[lane]!=0u)
        atomicAdd(occReport[15u+lane],occCounts[lane]);
}
