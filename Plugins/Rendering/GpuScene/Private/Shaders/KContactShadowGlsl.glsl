#version 450
// Screen-space contact shadows. UE 5.6.1 ScreenSpaceShadowRayCast.ush:9-65
// and ScreenSpaceShadows.usf:92-152. The Reverse-Z NDC march is linear
// between the projected endpoints; the near plane truncates the end point and
// the start pixel is protected by the normal bias, the own-pixel test and the
// exact start-depth comparison.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared uint occCounts[4];

bool occLightsReady() {
    if (occLightGrid.length()<32u) return false;
    if (occLightGrid[0]!=1u || occLightGrid[1]!=occWork.View ||
        occLightGrid[2]!=occWork.Width || occLightGrid[3]!=occWork.Height ||
        occLightGrid[15]!=0u) return false;
    if (occLightGrid[12]!=occWork.HighWater || occLightGrid[13]!=occWork.Live ||
        occLightGrid[14]!=occWork.TileCapacity) return false;
    uint directional=occLightGrid[16u];
    if (directional>occWork.HighWater) return false;
    if (uint(occLightGrid.length())<32u+4u*directional) return false;
    if (uint(lgTable.length())<occWork.HighWater*36u) return false;
    return true;
}

vec3 occLightVector(uint a) {
    return uintBitsToFloat(uvec3(lgTable[a],lgTable[a+1u],lgTable[a+2u]));
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    uint pixel=occGroup()*gl_WorkGroupSize.x+lane;
    uint pixels=occSize();
    if (lane<4u) occCounts[lane]=0u;
    bool gtaoPresent=(occWork.Reserved&1u)!=0u;
    uint ready=0u;
    if (lane==0u) {
        bool ok=occDepthReady() && occSurface.length()>=8u*pixels &&
            occContactOut.length()>=pixels && occLightsReady();
        if (ok && gtaoPresent && !occIdentityBase()) {
            ok=false;
            if (occGroup()==0u && occReport.length()>=32u) atomicOr(occReport[12],OC_FAULT_REPORT);
        }
        ready=ok?1u:0u;
        if (!ok && occGroup()==0u && occReport.length()>=13u) atomicOr(occReport[12],OC_FAULT_INPUT);
    }
    if (lane==0u) occReady=ready;
    barrier();
    if (occReady==0u) {
        if (pixel<pixels && occContactOut.length()>=pixels)
            occContactOut[pixel]=floatBitsToUint(1.0);
        return;
    }
    if (lane==0u && occGroup()==0u)
        occWriteIdentity(occLightGrid[10],occLightGrid[11]);

    vec2 basisScale=vec2(occWork.ScaleX,occWork.ScaleY);
    mat3 basis=occBasis();
    mat3 toView=transpose(basis);
    vec2 jitterNdc=occJitterNdc();
    uint startWord=0u;

    if (pixel<pixels) {
        uint a=8u*pixel;
        uint flags=occSurface[a+6u];
        bool covered=(flags&1u)!=0u;
        bool normalValid=(flags&32u)!=0u;
        if (covered && !gtaoPresent) atomicAdd(occCounts[0],1u);
        if (covered && normalValid && !gtaoPresent) atomicAdd(occCounts[1],1u);

        uint depthWord=occDepth[32u+2u*pixel+1u];
        float depthBits=uintBitsToFloat(depthWord);
        vec3 worldNormal=vec3(0.0);
        vec3 worldPos=vec3(0.0);
        bool valid=covered && normalValid && depthWord!=0u;
        if (normalValid) {
            worldNormal=uintBitsToFloat(uvec3(occSurface[a+3u],occSurface[a+4u],occSurface[a+5u]));
            if ((flags&2u)==0u) worldNormal=-worldNormal;
            float nlen=length(worldNormal);
            if (!(nlen>0.0) || !occFinite(worldNormal) || isinf(nlen) || isnan(nlen)) {
                normalValid=false;
                valid=false;
            } else worldNormal=worldNormal/nlen;
        }
        worldPos=uintBitsToFloat(uvec3(occSurface[a],occSurface[a+1u],occSurface[a+2u]));
        if (!occFinite(worldPos)) valid=false;
        float visibility=1.0;
        if (valid) {
            float viewDepth=occLinearDepth(depthBits);
            if (!(viewDepth>0.0) || !occFinite(viewDepth) || viewDepth>occWork.FadeDistance)
                valid=false;
        }

        if (valid) {
            startWord=depthWord;
            atomicAdd(occCounts[2],1u);

            vec3 origin=worldPos+worldNormal*occWork.SurfaceBias;
            vec3 pStart=toView*origin;
            if (!(pStart.z>1e-4) || !occFinite(pStart)) {
                visibility=1.0;
            } else {
                uint directional=occLightGrid[16u];
                for (uint i=0u;i<directional;++i) {
                    uint e=32u+i*4u;
                    uint slot=occLightGrid[e];
                    if (slot>=occWork.HighWater) {
                        atomicOr(occReport[12],OC_FAULT_LIGHT);
                        continue;
                    }
                    uint row=slot*36u;
                    uint rowFlags=lgTable[row];
                    uint type=lgTable[row+1u];
                    if ((rowFlags&1u)==0u || type!=0u || lgTable[row+11u]!=slot ||
                        lgTable[row+6u]!=occLightGrid[e+1u] ||
                        lgTable[row+7u]!=occLightGrid[e+2u]) {
                        atomicOr(occReport[12],OC_FAULT_LIGHT);
                        continue;
                    }
                    if ((rowFlags&2u)==0u || (rowFlags&8u)==0u) continue;
                    vec3 lightDir=-occLightVector(row+28u);
                    if (!occFinite(lightDir) || dot(lightDir,lightDir)<=0.0) {
                        atomicOr(occReport[12],OC_FAULT_LIGHT);
                        continue;
                    }
                    vec3 end=origin+lightDir*occWork.RayLength;
                    vec3 pEnd=toView*end;
                    if (!occFinite(pEnd)) {
                        atomicOr(occReport[12],OC_FAULT_LIGHT);
                        continue;
                    }
                    if (pEnd.z<=1e-4) {
                        float target=max(1e-4,pStart.z*0.1);
                        float denom=pEnd.z-pStart.z;
                        if (denom<0.0) {
                            float t=clamp((target-pStart.z)/denom,0.0,1.0);
                            pEnd=mix(pStart,pEnd,t);
                        }
                    }
                    if (!(pEnd.z>1e-4)) continue;

                    vec3 ndcStart=vec3(pStart.xy*basisScale/pStart.z+jitterNdc,occProjectZ(pStart.z));
                    vec3 ndcEnd=vec3(pEnd.xy*basisScale/pEnd.z+jitterNdc,occProjectZ(pEnd.z));
                    float zPlus=pStart.z+occWork.RayLength;
                    float compareTol=abs(occProjectZ(zPlus)-ndcStart.z)/
                        float(occWork.NumSteps)*occWork.CompareToleranceScale;

                    uvec2 center=uvec2(pixel%occWork.Width,pixel/occWork.Width);
                    float dither=occIGNFrame(vec2(center)+0.5,occWork.FrameIndex);
                    float step=1.0/float(occWork.NumSteps);
                    float sampleTime=(dither-0.5)*step+step;
                    bool hit=false;
                    for (uint j=0u;j<occWork.NumSteps;++j) {
                        vec3 sampleNdc=mix(ndcStart,ndcEnd,sampleTime);
                        vec2 texelF=(sampleNdc.xy*0.5+0.5)*vec2(occWork.Width,occWork.Height);
                        ivec2 texel=ivec2(floor(texelF));
                        if (texel.x>=0 && texel.y>=0 && texel.x<int(occWork.Width) &&
                            texel.y<int(occWork.Height)) {
                            uvec2 sp=uvec2(texel);
                            if (sp!=center) {
                                uint sampleWord=occDepth[32u+2u*(sp.y*occWork.Width+sp.x)+1u];
                                if (sampleWord!=0u && sampleWord!=startWord) {
                                    float sampleDepth=uintBitsToFloat(sampleWord);
                                    float diff=sampleNdc.z-sampleDepth;
                                    if (diff>-2.0*compareTol && diff<0.0) hit=true;
                                }
                            }
                        }
                        if (hit) break;
                        sampleTime+=step;
                    }
                    if (hit) {
                        float ndl=clamp(dot(worldNormal,lightDir),0.0,1.0);
                        float fade=occWork.NormalGrazingFade>0.0?
                            smoothstep(0.0,occWork.NormalGrazingFade,ndl):1.0;
                        float lightVisibility=1.0-occWork.Intensity*fade;
                        visibility=min(visibility,lightVisibility);
                    }
                }
            }
        }

        if (!occFinite(visibility)) {
            visibility=1.0;
            atomicOr(occReport[12],OC_FAULT_NUMERIC);
        }
        visibility=clamp(visibility,0.0,1.0);
        if (valid) {
            if (visibility<1.0) atomicAdd(occCounts[3],1u);
        }
        occContactOut[pixel]=floatBitsToUint(visibility);
    }

    barrier();
    if (lane<4u && occCounts[lane]!=0u) {
        uint word=lane<2u?13u+lane:15u+lane;
        atomicAdd(occReport[word],occCounts[lane]);
    }
}
