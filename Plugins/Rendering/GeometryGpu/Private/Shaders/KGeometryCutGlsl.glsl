#version 450
// Paired with geometry_fetch. Immutable per-resource links and an installation
// snapshot. See docs/ue_distill/GeometryGpuInstall.md. All offsets in words.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
uint gcLink(uint r, uint field) { return gLinks[8u*r+field]; }
uint gcPage(uint r, uint p) { return gcLink(r,0u)+7u*p; }
uint gcGroup(uint r, uint g) { return gcLink(r,1u)+3u*g; }
uint gcReady(uint r, uint p) { return gcLink(r,2u)+p; }
uint gcExpanded(uint r, uint g) { return gcLink(r,3u)+g; }
uint gcLeaf(uint r, uint c) { return gcLink(r,4u)+c; }
uint gcAddress(uint r, uint treeSlot) { return gcLink(r,5u)+4u*treeSlot; }

// Snapshot validity is published once, after mapping/installation. All future
// traversals must check it before using the addresses in this submission.
bool gcValid(GeometryResource r) {
    uint dir, maps;
    return gState[0] == 1u && geoResource(r,dir,maps);
}
bool gcPartLoaded(uint r, uint part, out GeometryPage page) {
    uint d = gcDir(r), p = gDirectory[part+1u], a = gcAddress(r,gDirectory[part+3u]);
    if (gState[a] == ~0u || gState[gcReady(r,p)] == 0u) return false;
    GeometryResource ref = GeometryResource(r,gcGeneration(r),uvec2(gTable[1],gTable[2]));
    return geoResolvePage(ref,d,gcMaps(r),p,page) && page.slot == gState[a] &&
        page.generation == uvec2(gState[a+1u],gState[a+2u]) &&
        gState[a+3u] == (gDirectory[part+2u]&65535u);
}
