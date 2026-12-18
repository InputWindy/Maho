#version 450
// UE FPhysicalPageMetaData / FVirtualShadowMapArrayCacheManager. The page
// table is rebuilt every frame from this persistent metadata; content,
// ownership, request age and dirty state are distinct flags.
const uint VS_PM_VALID=1u;
const uint VS_PM_DIRTY=2u;
const uint VS_PM_PINNED=4u;
const uint VS_PM_PAGE_WORDS=4u;
// Word 4 is the persistent light-axis depth anchor cacheOriginW in float
// bits. It changes only on a true full cache invalidation, so a normal W
// translation is expressed as depthDeltaW = currentEyeW - cacheOriginW.
const uint VS_PM_CACHE_ORIGIN_W=4u;
const uint VS_PM_ANCHOR_BASE=32u;
const uint VS_PM_ANCHOR_WORDS=4u;
const uint VS_PM_COUNT_BASE=160u;
const uint VS_PM_LIST_CURSOR=224u;
const uint VS_PM_LIST_COUNT=225u;

uint vsPmAt(uint page,uint field) { return vPageMeta[VS_PM_HEADER+VS_PM_PAGE_WORDS*page+field]; }
uint vsPmFlags(uint page) { return vsPmAt(page,0u); }
uint vsPmLevel(uint page) { return vsPmAt(page,1u); }
uint vsPmPage(uint page) { return vsPmAt(page,2u); }
uint vsPmLast(uint page) { return vsPmAt(page,3u); }
uint vsPmListBase(uint capacity) { return VS_PM_HEADER+VS_PM_PAGE_WORDS*capacity; }
uint vsPmListSize(uint capacity) {
    uint power=1u;
    while (power<capacity) power<<=1u;
    return power;
}
