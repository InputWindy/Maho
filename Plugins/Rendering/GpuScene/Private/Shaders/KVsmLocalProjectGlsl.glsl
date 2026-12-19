#version 450
// UE 5.6.1 VirtualShadowMapProjectionCommon.ush:139-145,193-322,452-525.
// Compute one local shadow tap from the page table with LODOffset fallback.
// Empty, missing or out-of-range mappings return unoccluded (UE initializes
// ShadowFactor to 1). Slice 0 is the merged final depth.
float vlSampleTap(uint faceIndex,uint mip,const VlFace f,vec2 receiverUV,vec2 sampleCoord,
                  vec3 normal,vec3 rel,float z,uint capacity) {
    float resolution=float(vlMipRes(mip));
    if (any(lessThan(sampleCoord,vec2(0.0))) || any(greaterThanEqual(sampleCoord,vec2(resolution))))
        return 1.0;
    uvec2 finePage=uvec2(floor(sampleCoord/float(VL_PAGE)));
    uint dim=vlMipDim(mip);
    if (finePage.x>=dim || finePage.y>=dim) return 1.0;
    uint entry=vlMeta[vlAddress(faceIndex,mip,finePage)];
    if ((entry&VL_VALID)==0u) return 1.0;
    uint offset=(entry>>20u)&63u;
    if (offset>=VL_MIPS-mip) return 1.0;
    uint tapLevel=mip+offset;
    uint physical=entry&VL_INDEX;
    if (physical>=capacity) return 1.0;
    uvec2 parentPage=finePage>>offset;
    uint tapResolution=vlMipRes(tapLevel);
    float scale=float(tapResolution)/resolution;
    vec2 receiverTap=receiverUV*scale;
    vec2 sampleTap=sampleCoord*scale;
    uvec2 parentMin=parentPage*uint(VL_PAGE);
    ivec2 texel=ivec2(floor(sampleTap));
    texel=clamp(texel,ivec2(parentMin),ivec2(parentMin+uint(VL_PAGE-1u)));
    uvec2 local=uvec2(texel)-parentMin;
    uint key=vlDepth[physical*VL_PAGE_WORDS+local.y*VL_PAGE+local.x];
    if (key==0u) return 1.0;
    float occluder=vlDecodeDepth(f.NearZ,key);
    if (!(occluder>0.0)) return 1.0;
    vec2 delta=(vec2(texel)+0.5)-receiverTap;
    float bias=vlSlopeBias(f,normal,tapLevel,delta,z)+vlRoundoff(rel);
    return (occluder+bias<z)?0.0:1.0;
}
float vlLocalVisibility(uint faceIndex,uint mip,const VlFace f,vec2 uv,vec3 normal,vec3 rel,
                        float z,uint capacity) {
    uint filterType=vlMeta[VL_HDR_FILTER];
    if (filterType==0u) {
        vec2 tapPosition=vec2(floor(uv))+0.5;
        return vlSampleTap(faceIndex,mip,f,uv,tapPosition,normal,rel,z,capacity);
    }
    // 4-tap 2x2 PCF around the projected point (local SMRT ray tuning is
    // intentionally not part of Part A).
    ivec2 base=ivec2(floor(uv-0.5));
    float visibility=0.0;
    for (int y=0;y<2;++y)
        for (int x=0;x<2;++x) {
            vec2 tapPosition=vec2(base+ivec2(x,y))+0.5;
            visibility+=vlSampleTap(faceIndex,mip,f,uv,tapPosition,normal,rel,z,capacity);
        }
    return visibility*0.25;
}
void main() {
    uint pixel=vlThread(),pixels=lgWork.Width*lgWork.Height;
    if (pixel>=pixels || !shStorage()) return;
    if (pixel==0u && atomicOr(vlMeta[1],0u)!=0u) atomicOr(shBuffer[15],1u);
    vec3 base=vec3(0.0);
    vec3 normal=vec3(0.0);
    bool receiverValid=vlReceiverBase(pixel,base,normal);
    uint request=shRequest(pixel),factor=shFactor(pixel);
    uint lights=vlMeta[4];
    uint capacity=vlMeta[2];
    for (uint word=0u;word<shWords();++word) {
        uint bits=shBuffer[request+word];
        while (bits!=0u) {
            uint bit=uint(findLSB(bits));
            bits&=bits-1u;
            uint slot=32u*word+bit;
            if (slot>=lgWork.HighWater) continue;
            uint lamp=shLight(slot);
            uint type=shBuffer[lamp+1u];
            if (type!=1u && type!=2u) continue;
            float visibility=1.0;
            uint light=0xffffffffu;
            for (uint i=0u;i<lights;++i) {
                if (vlMeta[vlLightBase(i)+2u]==slot) { light=i; break; }
            }
            if (receiverValid && light!=0xffffffffu) {
                uint lb=vlLightBase(light);
                vec3 lightPos=vlVector(lb+5u);
                vec3 relBase=base-lightPos;
                float distance=vlLengthSafe(relBase);
                float radius=uintBitsToFloat(vlMeta[lb+11u]);
                if (distance>0.0 && !isinf(distance) && distance<=radius) {
                    float tanHalf=uintBitsToFloat(vlMeta[lb+13u]);
                    vec3 point=vlApplyNormalBias(base,normal,relBase,tanHalf);
                    vec3 rel=point-lightPos;
                    uint face=vlMeta[lb+3u];
                    if (type==1u) face+=vlCubeFace(rel);
                    VlFace f;
                    if (vlLoadFace(face,f)) {
                        float z=dot(rel,f.W);
                        bool inside=z>=f.NearZ && z<=f.FarZ;
                        if (inside && type==2u) {
                            float lengthSafe=vlLengthSafe(rel);
                            inside=lengthSafe>0.0 && !isinf(lengthSafe) &&
                                dot(rel/lengthSafe,f.W)>=f.CosOuter;
                        }
                        if (inside) {
                            uint mip=vlMipFor(point,rel,z,f.TanHalf);
                            float projectedZ;
                            vec2 uv;
                            if (vlProject(f,rel,mip,projectedZ,uv)) {
                                visibility=vlLocalVisibility(face,mip,f,uv,normal,rel,z,capacity);
                            }
                        }
                    }
                }
            }
            uint occlusion=uint(clamp(round((1.0-visibility)*65535.0),0.0,65535.0));
            uint lane=slot>>1u,shift=16u*(slot&1u);
            shBuffer[factor+lane]=(shBuffer[factor+lane]&~(0xffffu<<shift))|(occlusion<<shift);
            atomicAdd(shBuffer[16],1u);
            if (occlusion==65535u) atomicAdd(shBuffer[17],1u);
        }
    }
    if (vlMeta[44]!=0u) atomicAdd(shBuffer[23],1u);
}
