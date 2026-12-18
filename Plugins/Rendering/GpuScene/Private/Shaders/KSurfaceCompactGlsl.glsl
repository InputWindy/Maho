#version 450
// UE 5.6 NaniteShadeBinning.usf:754-760 and NaniteShading.cpp:1428-1470.
// One full-screen classification pass compacts only covered pixels into a
// single indirect list. Empty pixels write their zero pixel/differential
// sentinels here, so the production path needs no full-screen clear and no
// 65536-pixel serial batches. Group leaders aggregate both the record
// allocation and the indirect arguments.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared uint srCovered;
shared uint srBase;
shared uint srPublished;

void srZeroPixels(uint pixel) {
    const uint o=pixel*2u;
    srPixels4[o]=uvec4(0u);
    srPixels4[o+1u]=uvec4(0u);
}

#ifdef SR_SHADOW
void srZeroDifferentials(uint pixel) {
    const uint o=pixel*2u;
    srDifferentials4[o]=uvec4(0u);
    srDifferentials4[o+1u]=uvec4(0u);
}
#endif

void main() {
    const uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        srCovered=0u;
        srBase=0u;
        srPublished=srPublication()?1u:0u;
    }
    barrier();
    const uint index=srLinearInvocation();
    const bool publication=srPublished!=0u;
    if (index==0u) {
        srReport[0]=SR_VERSION;
        srReport[1]=vfWork.View;
        srReport[2]=drWidth();
        srReport[3]=drHeight();
        uvec2 display=vfDisplay();
        uvec2 installation=vfInstallation();
        srReport[4]=display.x;
        srReport[5]=display.y;
        srReport[6]=installation.x;
        srReport[7]=installation.y;
        srReport[8]=vfWork.TextureLo;
        srReport[9]=vfWork.TextureHi;
        srReport[11]=vfWork.HistoryLo;
        srReport[12]=vfWork.Samples;
        if (!publication) atomicCompSwap(srReport[10],0u,1u);
    }
    if (!publication) return;

    const uint pixels=drWidth()*drHeight();
    const uint groupBase=((gl_WorkGroupID.y*gl_NumWorkGroups.x)+gl_WorkGroupID.x)*64u;
    const uint activeCount=pixels>groupBase?min(64u,pixels-groupBase):0u;
    const bool visible=index<pixels;
    uvec2 words=uvec2(0u);
    if (visible) words=srWinner(index);
    const bool covered=visible && words!=uvec2(0u);
    uint local=0u;
    if (covered) local=atomicAdd(srCovered,1u);
    barrier();
    if (lane==0u && srCovered>0u) srBase=atomicAdd(srHeader[0],srCovered);
    barrier();
    if (covered) {
        const uint slot=srBase+local;
        srRecords[slot].Header.x=index;
    } else if (visible) {
        srZeroPixels(index);
#ifdef SR_SHADOW
        srZeroDifferentials(index);
#endif
    }
    barrier();
    if (lane==0u) {
        const uint background=activeCount-srCovered;
        if (background>0u) atomicAdd(srReport[14],background);
        if (srCovered>0u) {
            const uint maxIndex=srBase+srCovered-1u;
            const uint groups=(maxIndex+64u)>>6u;
            atomicMax(srArgs[0],min(groups,SR_MAX_GROUPS));
            atomicMax(srArgs[1],1u+(groups-1u)/SR_MAX_GROUPS);
        }
    }
}
