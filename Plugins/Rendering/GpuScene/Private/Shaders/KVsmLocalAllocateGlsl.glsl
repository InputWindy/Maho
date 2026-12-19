#version 450
// UE 5.6.1 VirtualShadowMapPhysicalPageManagement.usf:260-477.
// One workgroup keeps admission/free-list/victim selection deterministic:
// cache hits stay mapped, new pages are cleared in both slices, and a page
// that cannot be backed (or evicted) is skipped and counted as overflow.
// Coarse ancestor requests are admitted only when the primary set does not
// fit, matching UE's parent-first fallback.
bool vlClaimPage(uint capacity,uint owner,out uint page,out bool reused) {
    page=0u;
    reused=false;
    for (uint p=0u;p<capacity;++p) {
        uint base=vlPmBase(p);
        if ((vlPageMeta[base]&VL_PM_VALID)==0u) {
            page=p;
            return true;
        }
    }
    for (uint p=0u;p<capacity;++p) {
        uint base=vlPmBase(p);
        uint flags=vlPageMeta[base];
        if ((flags&VL_PM_VALID)==0u) continue;
        uint oldOwner=vlPageMeta[base+1u];
        if (oldOwner>=VL_MAX_FACES*VL_FACE_PAGES) continue;
        uint ownerEntry=vlMeta[VL_TABLE_BASE+oldOwner];
        if ((ownerEntry&(VL_REQUEST|VL_ANCESTOR))!=0u) continue;
        // Evict: drop every mapping (real page and LOD aliases) to this page.
        for (uint i=0u;i<VL_MAX_FACES*VL_FACE_PAGES;++i) {
            uint address=VL_TABLE_BASE+i;
            uint entry=vlMeta[address];
            if ((entry&VL_VALID)!=0u && (entry&VL_INDEX)==p) vlMeta[address]=0u;
        }
        vlPageMeta[base]=0u;
        vlPageMeta[base+1u]=0u;
        vlPageMeta[base+2u]=0u;
        vlPageMeta[base+3u]=0u;
        vlCount(48u,1u);
        page=p;
        reused=true;
        return true;
    }
    return false;
}
void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    if (vlMeta[1]!=0u || vlMeta[4]==0u) return;
    uint capacity=vlMeta[2];
    uint faces=vlMeta[5];
    uint primary=vlMeta[VL_HDR_REQUEST];
    uint hits=vlMeta[VL_HDR_HITS];
    uint mapped=vlMeta[VL_HDR_MAPPED];
    uint needed=primary>hits?primary-hits:0u;
    uint free=capacity>mapped?capacity-mapped:0u;
    bool overload=needed>free;
    for (int mipIndex=int(VL_MIPS)-1;mipIndex>=0;--mipIndex) {
        uint mip=uint(mipIndex);
        uint dim=vlMipDim(mip);
        for (uint face=0u;face<faces;++face) {
            for (uint py=0u;py<dim;++py) {
                for (uint px=0u;px<dim;++px) {
                    uint address=vlAddress(face,mip,uvec2(px,py));
                    uint entry=vlMeta[address];
                    uint wanted=overload?VL_ANCESTOR:VL_REQUEST;
                    if ((entry&wanted)==0u) continue;
                    if ((entry&VL_WRITE)!=0u) continue;
                    uint page;
                    bool reused;
                    if (!vlClaimPage(capacity,address-VL_TABLE_BASE,page,reused)) {
                        if ((entry&VL_VALID)==0u) vlCount(VL_HDR_OVERFLOW,1u);
                        continue;
                    }
                    uint base=vlPmBase(page);
                    vlPageMeta[base]=VL_PM_VALID|VL_PM_DIRTY_DYNAMIC|VL_PM_DIRTY_STATIC;
                    vlPageMeta[base+1u]=address-VL_TABLE_BASE;
                    vlPageMeta[base+2u]=0u;
                    vlPageMeta[base+3u]=0u;
                    vlMeta[address]=(entry&(VL_REQUEST|VL_ANCESTOR))|VL_VALID|VL_WRITE|
                        VL_DIRTY_DYNAMIC|VL_DIRTY_STATIC|page;
                    if (!reused) vlCount(VL_HDR_MAPPED,1u);
                    vlCount(VL_HDR_NEW_PAGES,1u);
                    vlCount(VL_HDR_STATIC_DIRTY,1u);
                    vlCount(VL_HDR_DYNAMIC_DIRTY,1u);
                    vlCount(VL_HDR_STATIC_DIRTY_ALT,1u);
                    vlCount(VL_HDR_DYNAMIC_DIRTY_ALT,1u);
                }
            }
        }
    }
    vlMeta[VL_HDR_NEW_REQUESTS]=vlMeta[VL_HDR_REQUEST];
    uint staticDirty=0u,dynamicDirty=0u;
    for (uint p=0u;p<capacity;++p) {
        uint flags=vlPageMeta[vlPmBase(p)];
        if ((flags&VL_PM_VALID)==0u) continue;
        if ((flags&VL_PM_DIRTY_STATIC)!=0u) ++staticDirty;
        if ((flags&VL_PM_DIRTY_DYNAMIC)!=0u) ++dynamicDirty;
    }
    vlMeta[VL_HDR_STATIC_DIRTY]=staticDirty;
    vlMeta[VL_HDR_DYNAMIC_DIRTY]=dynamicDirty;
    vlMeta[VL_HDR_STATIC_DIRTY_ALT]=staticDirty;
    vlMeta[VL_HDR_DYNAMIC_DIRTY_ALT]=dynamicDirty;
    vlMeta[49u]=vlMeta[VL_HDR_MAPPED];
    vlMeta[10u]=vlMeta[VL_HDR_HITS];
}
