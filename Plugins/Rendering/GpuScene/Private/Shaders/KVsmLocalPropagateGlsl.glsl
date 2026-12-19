#version 450
// UE 5.6.1 VirtualShadowMapPageManagement.usf:337-383. A missing fine page
// inherits the nearest mapped coarser parent with LODOffset = parentMip-mip.
// Parent page indices are exactly page >> 1 per local mip level.
void main() {
    uint index=vlThread();
    if (index>=VL_MAX_FACES*VL_FACE_PAGES) return;
    uint face=index/VL_FACE_PAGES;
    if (face>=vlMeta[5]) return;
    uint rem=index%VL_FACE_PAGES;
    uint mip;
    uvec2 page;
    if (rem<64u) { mip=0u; page=uvec2(rem%8u,rem/8u); }
    else if (rem<80u) { mip=1u; page=uvec2((rem-64u)%4u,(rem-64u)/4u); }
    else if (rem<84u) { mip=2u; page=uvec2((rem-80u)%2u,(rem-80u)/2u); }
    else { mip=3u; page=uvec2(0u); }
    uint address=VL_TABLE_BASE+index;
    uint entry=vlMeta[address];
    if ((entry&VL_WRITE)!=0u) return;
    uint mapped=0u;
    for (uint level=mip+1u;level<VL_MIPS;++level) {
        page>>=1u;
        uint parent=VL_TABLE_BASE+face*VL_FACE_PAGES+vlMipOffset(level)+
            page.y*vlMipDim(level)+page.x;
        uint source=vlMeta[parent];
        if ((source&VL_WRITE)!=0u) {
            mapped=VL_VALID|((level-mip)<<20u)|(source&VL_INDEX);
            break;
        }
    }
    vlMeta[address]=mapped;
}
