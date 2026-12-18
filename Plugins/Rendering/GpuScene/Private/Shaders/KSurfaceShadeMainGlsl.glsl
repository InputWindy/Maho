#version 450
// UE 5.6 VirtualTextureCommon.ush:520-558,781-815. Consume the compact
// covered-pixel records into the final 8-word surface pixels. The record
// already carries position, normal, UV gradients and material identity, so
// this pass never re-opens the 128-word witness, never hashes it and never
// re-derives the section/raster metadata. Role presence comes from a mask
// built once per surface; empty roles are never fetched.
// One workgroup validates the published view once in lane 0; the per-pixel
// path no longer re-reads the source header or the winning depth record.
const uint SR_HEADER=32u;
const uint SR_PIXEL=8u;
shared uint srCounts[32];
shared uint srPublished;

bool srLightPublication() {
    const uint pixels=drWidth()*drHeight();
    return drSource[0]==DR_VERSION && drSource[1]==vfWork.View &&
        drSource[2]==drWidth() && drSource[3]==drHeight() && drSource[13]==0u &&
        uvec2(drSource[4],drSource[5])==vfDisplay() &&
        uvec2(drSource[6],drSource[7])==vfInstallation() &&
        uvec2(drSource[8],drSource[9])==vfMapping() &&
        pixels<=uint(srPixels4.length())*4u/SR_PIXEL && gsTable[0]==GS_VERSION;
}

void main() {
    const uint lane=gl_LocalInvocationID.x;
    if (lane<SR_HEADER) srCounts[lane]=0u;
    if (lane==0u) srPublished=srLightPublication()?1u:0u;
    barrier();
    const uint index=srLinearInvocation();
    const uint count=srHeader[0];
    if (index<count) {
        const uvec4 header=srRecords[index].Header;
        const uint pixel=header.x;
        uint error=header.w>>16u;
        uint flags=header.y;
        const uint material=header.z;
        const uint roleMask=header.w&255u;
        uint sampled=0u,requests=0u,misses=0u;
        uvec4 position=uvec4(0u);
        uvec4 normalUv=uvec4(0u);
        uvec4 uvDerivatives=uvec4(0u);
        if (error==0u && srPublished==0u) error=1u;
        if (error==0u) {
            const uint pixels=drWidth()*drHeight();
            if (pixel>=pixels || pixel>=uint(srPixels4.length())*4u/SR_PIXEL) error=5u;
        }
        if (error==0u) {
            position=srRecords[index].Position;
            normalUv=srRecords[index].NormalUv;
            uvDerivatives=srRecords[index].UvDerivatives;
#ifdef VF_WITH_TEXTURES
            const vec2 uv=uintBitsToFloat(normalUv.zw);
            const vec2 dx=uintBitsToFloat(uvDerivatives.xy);
            const vec2 dy=uintBitsToFloat(uvDerivatives.zw);
            if ((flags&16u)!=0u) {
                uint mask=roleMask;
                while (mask!=0u) {
                    const uint role=uint(findLSB(mask));
                    mask&=mask-1u;
                    const uint r=material+20u+role*4u;
                    const uint srResource=gsTable[r];
                    if (srResource==~0u) continue;
                    VtSample tex;
                    if (!vtSample(srResource,uvec2(gsTable[r+2u],gsTable[r+3u]),vfMapping(),
                                  gsTable[r+1u],uv,true,dx,dy,0.0,1u,tex)) {
                        error=19u;
                        break;
                    }
                    flags|=1u<<(8u+role);
                    atomicAdd(srCounts[24u+role],1u);
                    sampled+=1u;
                    requests+=tex.levels;
                    if (tex.fine.requested!=tex.fine.page) misses+=1u;
                    if (tex.levels==2u && tex.coarse.requested!=tex.coarse.page) misses+=1u;
                }
            } else if ((roleMask&1u)!=0u && (flags&4u)!=0u) {
                error=19u;
            }
#else
            if (roleMask!=0u) error=19u;
#endif
        }
        if (error!=0u) {
            atomicCompSwap(srReport[10],0u,error);
        } else {
            const uint outBase=pixel*2u;
            srPixels4[outBase]=position;
            srPixels4[outBase+1u]=uvec4(normalUv.xy,flags,0u);
            atomicAdd(srCounts[13],1u);
            atomicAdd(srCounts[15],(flags>>2u)&1u);
            atomicAdd(srCounts[16],1u-((flags>>1u)&1u));
            atomicAdd(srCounts[17],(flags>>3u)&1u);
            atomicAdd(srCounts[18],(flags>>4u)&1u);
            atomicAdd(srCounts[19],(flags>>5u)&1u);
            atomicAdd(srCounts[20],(flags>>6u)&1u);
            atomicAdd(srCounts[21],sampled);
            atomicAdd(srCounts[22],requests);
            atomicAdd(srCounts[23],misses);
        }
    }
    barrier();
    if (lane>=13u && lane<SR_HEADER && srCounts[lane]!=0u) atomicAdd(srReport[lane],srCounts[lane]);
}
