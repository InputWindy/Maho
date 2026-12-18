#version 450
// UE VirtualShadowMapPhysicalPageManagement.usf:154-220.
// Rebuild this frame's virtual mappings from persistent physical page
// metadata. Pages scroll by whole pages at each clipmap level; pages that
// leave the table or whose level changed projection are invalidated and
// become eviction candidates. Request bits were already written by Mark.
void main() {
    const uint p=gl_WorkGroupID.x*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    const uint capacity=vMeta[2u];
    // Transient per-level new-request counters and eviction list counters.
    if (p<64u) vPageMeta[VS_PM_COUNT_BASE+p]=0u;
    if (p<2u) {
        vPageMeta[VS_PM_LIST_CURSOR]=0u;
        vPageMeta[VS_PM_LIST_COUNT]=0u;
    }
    if (p>=capacity) return;
    const uint base=VS_PM_HEADER+VS_PM_PAGE_WORDS*p;
    const bool cacheEnabled=(vMeta[45u]&1u)!=0u;
    // Setup promotes an anchor-guard overflow or a non-finite depth anchor to
    // bit1, so an anchor reset always rebuilds the complete persistent pool.
    const bool fullInvalidate=!cacheEnabled || (vMeta[45u]&2u)!=0u;
    if (fullInvalidate) {
        vPageMeta[base]=0u;
        vPageMeta[base+1u]=0xffffffffu;
        vPageMeta[base+2u]=0u;
        vPageMeta[base+3u]=0u;
        vsCount(48u,1u);
        return;
    }
    uint flags=vPageMeta[base];
    if ((flags&VS_PM_VALID)==0u) {
        vPageMeta[base]=0u;
        vPageMeta[base+1u]=0xffffffffu;
        vPageMeta[base+2u]=0u;
        vPageMeta[base+3u]=0u;
        return;
    }
    // The dirty bits are per frame. Clear them and the previous request pin;
    // the persistent pending invalidation bits survive until the page is
    // requested again or the page is recycled.
    flags&=~(VS_PM_DIRTY_DYNAMIC|VS_PM_DIRTY_STATIC|VS_PM_PINNED);
    const uint level=vPageMeta[base+1u];
    const uint word=vPageMeta[base+2u];
    const uint offsetWord=vMeta[vsLevel(level)+14u];
    if (offsetWord==0x80000000u) {
        vPageMeta[base]=0u;
        vPageMeta[base+1u]=0xffffffffu;
        vPageMeta[base+2u]=0u;
        vPageMeta[base+3u]=0u;
        vsCount(48u,1u);
        return;
    }
    const int nextX=int(word&0xffu)+int(offsetWord);
    const int nextY=int(word>>8u)+int(vMeta[vsLevel(level)+15u]);
    if (nextX<0 || nextY<0 || nextX>=int(VS_DIM) || nextY>=int(VS_DIM)) {
        vPageMeta[base]=0u;
        vPageMeta[base+1u]=0xffffffffu;
        vPageMeta[base+2u]=0u;
        vPageMeta[base+3u]=0u;
        vsCount(48u,1u);
        return;
    }
    const uvec2 page=uvec2(uint(nextX),uint(nextY));
    const uint entry=atomicOr(vMeta[vsAddress(level,page)],VS_RESIDENT|p);
    const bool requested=(entry&VS_REQUEST)!=0u || (vsOverload() && (entry&VS_ANCESTOR)!=0u);
    uint dirtyBits=0u,metaDirty=0u;
    if (requested) {
        // Consume a per-bounds invalidation that was recorded while this
        // physical page was retained. Static invalidation clears and repaints
        // both layers; dynamic invalidation only repaints the dynamic layer
        // and then re-merges the cached static layer.
        const uint inv=flags&(VS_PM_INV_STATIC|VS_PM_INV_DYNAMIC);
        if ((inv&VS_PM_INV_STATIC)!=0u) {
            dirtyBits=VS_DIRTY_STATIC|VS_DIRTY_DYNAMIC;
            metaDirty=VS_PM_DIRTY_STATIC|VS_PM_DIRTY_DYNAMIC;
            vsCount(53u,1u);
            vsCount(57u,1u);
        } else if ((inv&VS_PM_INV_DYNAMIC)!=0u) {
            dirtyBits=VS_DIRTY_DYNAMIC;
            metaDirty=VS_PM_DIRTY_DYNAMIC;
            vsCount(57u,1u);
        }
        flags&=~(VS_PM_INV_STATIC|VS_PM_INV_DYNAMIC);
        if (dirtyBits!=0u) {
            atomicOr(vMeta[vsAddress(level,page)],dirtyBits);
            const uint a=vsLevel(level);
            atomicOr(vMeta[5u],1u<<level);
            atomicMin(vMeta[a+3u],page.x);
            atomicMin(vMeta[a+4u],page.y);
            atomicMax(vMeta[a+5u],page.x);
            atomicMax(vMeta[a+6u],page.y);
        }
    }
    vPageMeta[base]=flags|(requested?VS_PM_PINNED:0u)|metaDirty;
    vPageMeta[base+1u]=level;
    vPageMeta[base+2u]=page.x|(page.y<<8u);
    if (requested) {
        vPageMeta[base+3u]=vMeta[50u];
        vsCount(47u,1u);
    }
    else vsCount(49u,1u);
    vsCount(7u,1u);
}
