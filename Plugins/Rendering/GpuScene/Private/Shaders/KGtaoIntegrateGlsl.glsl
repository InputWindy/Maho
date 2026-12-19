#version 450
// GTAO horizon search, Jimenez 2016 inner integral and bent normal.
// UE 5.6.1 PostProcessAmbientOcclusion.usf:697-922. The HZB is the raw
// furthest (minimum reverse-Z) pyramid built from Depth; the first step and a
// 1x1 view read the full-resolution high word so no sky sample is promoted
// into a nearer occluder.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared uint occCounts[4];

float occFullDepth(uvec2 q) {
    uint idx=q.y*occWork.Width+q.x;
    return uintBitsToFloat(occDepth[32u+2u*idx+1u]);
}

uvec2 occClampPixel(ivec2 p) {
    ivec2 size=ivec2(int(occWork.Width)-1,int(occWork.Height)-1);
    return uvec2(clamp(p,ivec2(0),size));
}

float occHzbDepth(uvec2 q,uint mip) {
    uint levels=occWork.PyramidLevels;
    if (levels==0u) return occFullDepth(q);
    if (mip>=levels) mip=levels-1u;
    uvec2 size=uvec2(occWork.Width,occWork.Height);
    uint offset=0u;
    for (uint m=0u;m<=mip;++m) {
        uvec2 next=(size+1u)>>1u;
        if (m==mip) { size=next; break; }
        offset+=next.x*next.y;
        size=next;
    }
    vec2 full=vec2(occWork.Width,occWork.Height);
    uvec2 coord=uvec2(floor((vec2(q)+0.5)*vec2(size)/full));
    coord=min(coord,size-1u);
    return uintBitsToFloat(occPyramid[offset+coord.y*size.x+coord.x]);
}

float occSampleSide(uvec2 q,uint stepIndex) {
    uint levels=occWork.PyramidLevels;
    if (stepIndex==1u || levels==0u || (occWork.Width<=1u && occWork.Height<=1u))
        return occFullDepth(q);
    uint mip=(stepIndex==2u?1u:0u)+(stepIndex>3u?2u:0u);
    return occHzbDepth(q,mip);
}

// PPAO.usf:697-768. Positive and negative sides of one slice, both in pixel
// units. The returned pair is (angle on +screenDir, angle on -screenDir).
vec2 occSearchHorizon(vec2 basePixel,vec2 screenDir,float stepRadius,float initialOffset,
    vec3 viewPos,vec3 viewDir,float attenFactor)
{
    float bestPos=-1.0;
    float bestNeg=-1.0;
    vec2 pixelDir=vec2(screenDir.x,-screenDir.y);
    uint steps=occWork.NumSteps;
    for (uint i=1u;i<=steps;++i) {
        float fi=float(i);
        float distance=max(stepRadius*(fi+initialOffset),fi+1.0);
        vec2 delta=pixelDir*distance;

        uvec2 qp=occClampPixel(ivec2(floor(basePixel+0.5+delta)));
        float dp=occSampleSide(qp,i);
        if (dp!=0.0) {
            vec3 v=occViewLocal(qp,dp)-viewPos;
            float lenSq=dot(v,v);
            float ooLen=inversesqrt(lenSq+0.0001);
            float fallOff=clamp(lenSq*attenFactor,0.0,1.0);
            if (fallOff<1.0) {
                float ang=dot(v,viewDir)*ooLen;
                ang=mix(ang,bestPos,fallOff);
                bestPos=(ang>bestPos)?ang:mix(ang,bestPos,occWork.Thickness);
            }
        }

        uvec2 qn=occClampPixel(ivec2(floor(basePixel+0.5-delta)));
        float dn=occSampleSide(qn,i);
        if (dn!=0.0) {
            vec3 v=occViewLocal(qn,dn)-viewPos;
            float lenSq=dot(v,v);
            float ooLen=inversesqrt(lenSq+0.0001);
            float fallOff=clamp(lenSq*attenFactor,0.0,1.0);
            if (fallOff<1.0) {
                float ang=dot(v,viewDir)*ooLen;
                ang=mix(ang,bestNeg,fallOff);
                bestNeg=(ang>bestNeg)?ang:mix(ang,bestNeg,occWork.Thickness);
            }
        }
    }
    return vec2(acos(clamp(bestPos,-1.0,1.0)),acos(clamp(bestNeg,-1.0,1.0)));
}

// PPAO.usf:771-795 plus the cosine-weighted bent normal integral. The
// tangent of increasing h is -Perp, so t0 is added along that direction.
void occSlice(vec2 angles,vec2 screenDir,vec3 viewDir,vec3 viewNormal,
    out float sliceAO,out vec3 sliceBent)
{
    vec3 planeNormal=normalize(cross(vec3(screenDir,0.0),viewDir));
    vec3 perp=cross(viewDir,planeNormal);
    vec3 projNormal=viewNormal-planeNormal*dot(viewNormal,planeNormal);
    float lenProj=length(projNormal)+0.000001;
    float recip=1.0/lenProj;
    float cosAng=dot(projNormal,perp)*recip;
    float gamma=acos(clamp(cosAng,-1.0,1.0))-OC_PI_HALF;
    float cosGamma=dot(projNormal,viewDir)*recip;
    float sinGamma=cosAng*-2.0;
    float h1=gamma+max(-angles.x-gamma,-OC_PI_HALF);
    float h2=gamma+min(angles.y-gamma,OC_PI_HALF);
    sliceAO=lenProj*0.25*
        ((h1*sinGamma+cosGamma-cos(2.0*h1-gamma))+
         (h2*sinGamma+cosGamma-cos(2.0*h2-gamma)));
    float t0=(6.0*sin(h1-gamma)-sin(3.0*h1-gamma)+
              6.0*sin(h2-gamma)-sin(3.0*h2-gamma)+
              16.0*sin(gamma)-3.0*(sin(h1+gamma)+sin(h2+gamma)))/12.0;
    float t1=(-cos(3.0*h1-gamma)-cos(3.0*h2-gamma)+
              8.0*cos(gamma)-3.0*(cos(h1+gamma)+cos(h2+gamma)))/12.0;
    sliceBent=lenProj*(t0*(-perp)+t1*viewDir);
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    uint pixel=occGroup()*gl_WorkGroupSize.x+lane;
    uint pixels=occSize();
    if (lane<4u) occCounts[lane]=0u;
    uint ready=0u;
    if (lane==0u) {
        bool ok=occDepthReady() && occSurface.length()>=8u*pixels && occAoOut.length()>=4u*pixels;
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
    if (lane==0u && occGroup()==0u) occWriteIdentity(0u,0u);

    if (pixel<pixels) {
        uint a=8u*pixel;
        uint flags=occSurface[a+6u];
        bool covered=(flags&1u)!=0u;
        bool normalValid=(flags&32u)!=0u;
        if (covered) atomicAdd(occCounts[0],1u);
        if (covered && normalValid) atomicAdd(occCounts[1],1u);

        float depthBits=uintBitsToFloat(occDepth[32u+2u*pixel+1u]);

        vec3 worldNormal=vec3(0.0);
        vec3 viewNormal=vec3(0.0);
        vec3 viewPos=vec3(0.0);
        bool valid=covered && normalValid && depthBits!=0.0;
        if (normalValid) {
            worldNormal=uintBitsToFloat(uvec3(occSurface[a+3u],occSurface[a+4u],occSurface[a+5u]));
            if ((flags&2u)==0u) worldNormal=-worldNormal;
            float nlen=length(worldNormal);
            if (!(nlen>0.0) || !occFinite(worldNormal) || isinf(nlen) || isnan(nlen)) {
                normalValid=false;
                valid=false;
            } else {
                worldNormal=worldNormal/nlen;
                viewNormal=transpose(occBasis())*worldNormal;
                float vlen=length(viewNormal);
                if (!(vlen>0.0) || !occFinite(viewNormal) || isinf(vlen) || isnan(vlen)) {
                    normalValid=false;
                    valid=false;
                } else viewNormal=viewNormal/vlen;
            }
        }
        if (valid) {
            uvec2 px=uvec2(pixel%occWork.Width,pixel/occWork.Width);
            viewPos=occViewLocal(px,depthBits);
            if (!occFinite(viewPos) || !(viewPos.z>0.0)) valid=false;
        }

        float finalAO=1.0;
        vec3 bentWorld=vec3(0.0);
        if (valid) {
            vec3 viewDir=normalize(-viewPos);
            float worldRadius=occWork.WorldRadius;
            float fovScale=float(occWork.Height)*abs(occWork.ScaleY);
            float pixelRadius=max(min(worldRadius*fovScale/viewPos.z,occWork.MaxPixelRadius),
                                  float(occWork.NumSteps));
            float stepRadius=pixelRadius/(float(occWork.NumSteps)+1.0);
            float attenFactor=2.0/(worldRadius*worldRadius);

            uint frame=occWork.FrameIndex;
            float rots[6]=float[6](60.0,300.0,180.0,240.0,120.0,0.0);
            float offsets[4]=float[4](0.1,0.6,0.35,0.85);
            float temporalAngle=rots[frame%6u]*(OC_PI/360.0);
            float temporalCos=cos(temporalAngle);
            float temporalSin=sin(temporalAngle);
            float phaseOffset=offsets[(frame/6u)%4u]*0.25;

            uvec2 ip=uvec2(pixel%occWork.Width,pixel/occWork.Width);
            ip.y=16384u-ip.y;
            float gradientNoise=occIGN(vec2(ip));
            vec2 randomTex=vec2(cos(gradientNoise*OC_PI),sin(gradientNoise*OC_PI));
            float scaleOffset=0.25*float((ip.y-ip.x)&3u);
            vec2 screenDir=vec2(dot(randomTex,vec2(temporalCos,-temporalSin)),
                                dot(randomTex,vec2(temporalSin,temporalCos)));
            float offset=fract(scaleOffset+phaseOffset);

            uint numAngles=occWork.NumDirections;
            float sinDelta=sin(OC_PI/float(numAngles));
            float cosDelta=cos(OC_PI/float(numAngles));
            float sumAO=0.0;
            vec3 sumBent=vec3(0.0);
            for (uint angle=0u;angle<numAngles;++angle) {
                vec2 horizon=occSearchHorizon(vec2(uvec2(pixel%occWork.Width,pixel/occWork.Width)),
                    screenDir,stepRadius,offset,viewPos,viewDir,attenFactor);
                float sliceAO=1.0;
                vec3 sliceBent=vec3(0.0);
                occSlice(horizon,screenDir,viewDir,viewNormal,sliceAO,sliceBent);
                sumAO+=sliceAO;
                sumBent+=sliceBent;
                vec2 temp=screenDir;
                screenDir.x=temp.x*cosDelta+temp.y*(-sinDelta);
                screenDir.y=temp.x*sinDelta+temp.y*cosDelta;
                offset=fract(offset+0.617);
            }
            float ao=sumAO/float(numAngles);
            if (!occFinite(ao)) {
                ao=1.0;
                atomicOr(occReport[12],OC_FAULT_NUMERIC);
            }
            ao=clamp(ao,0.0,1.0);

            vec3 bentView=sumBent;
            float bentLen=length(bentView);
            if (!occFinite(bentView) || !(bentLen>1e-20) || isinf(bentLen) || isnan(bentLen))
                bentView=viewNormal;
            else bentView=bentView/bentLen;
            bentWorld=occBasis()*bentView;
            float worldLen=length(bentWorld);
            if (!occFinite(bentWorld) || !(worldLen>1e-20) || isinf(worldLen) || isnan(worldLen)) {
                bentWorld=worldNormal;
                atomicOr(occReport[12],OC_FAULT_NUMERIC);
            } else bentWorld=bentWorld/worldLen;

            bool denoise=(occWork.Flags&1u)!=0u;
            if (!denoise) {
                float fade=clamp(viewPos.z*occWork.InvFadeRadius+occWork.FadeBias,0.0,1.0);
                float faded=mix(ao,1.0,fade);
                finalAO=clamp(1.0-(1.0-pow(clamp(faded,0.0,1.0),occWork.Power))*occWork.Intensity,
                              0.0,1.0);
                if (!occFinite(finalAO)) finalAO=1.0;
                atomicAdd(occCounts[2],1u);
                if (finalAO<1.0) atomicAdd(occCounts[3],1u);
            } else {
                finalAO=ao;
            }
        }

        uint o=4u*pixel;
        occAoOut[o]=floatBitsToUint(bentWorld.x);
        occAoOut[o+1u]=floatBitsToUint(bentWorld.y);
        occAoOut[o+2u]=floatBitsToUint(bentWorld.z);
        occAoOut[o+3u]=floatBitsToUint(finalAO);
    }

    barrier();
    if (lane<4u && occCounts[lane]!=0u)
        atomicAdd(occReport[13u+lane],occCounts[lane]);
}
