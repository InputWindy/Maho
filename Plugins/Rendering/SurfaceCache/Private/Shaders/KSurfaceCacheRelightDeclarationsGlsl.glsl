layout(local_size_x = 8, local_size_y = 8) in;

// The two `readonly` SSBOs (Set 0 binding 13 = the card TILE list, 14 = the local LIGHT array) are
// GENERATED: `Private/Shaders/Blocks/SurfaceCacheCardTiles.block` and `.../SurfaceCacheLights.block`
// are their only source of truth, and each marker below sits at the EXACT position its hand-written
// `layout(std430, binding = 13/14) readonly buffer ... { ... };` declaration used to occupy.
// `SubstituteStorageBlockMarkers` (`SurfaceCacheShaders.h`) splices them IN THIS ORDER.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// `uSurfaceCacheShadowMaskTiles` is declared by the GENERATED block: `Private/Shaders/Blocks/
// ShadowMaskTilesReadOnly.block` is its only source of truth (READ-ONLY here -- this kernel only reads
// the factor the mask kernel composed), and the marker below sits at the EXACT position its hand-written
// `layout(std430, binding = 15) readonly buffer SurfaceCacheShadowMaskTiles { ... };` used to occupy.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 20, rgba16f) uniform image2D uRadianceAtlas;
#if KSC_HISTORY
layout(set = 0, binding = 21, r8)    uniform image2D uAccumulatedFrames;
layout(set = 0, binding = 22, rg16f) uniform image2D uSecondMoment;
#endif