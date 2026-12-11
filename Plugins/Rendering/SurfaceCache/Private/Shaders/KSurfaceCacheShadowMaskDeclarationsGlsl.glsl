layout(local_size_x = 8, local_size_y = 8) in;

// The two `readonly` SSBOs (Set 0 binding 13 = the card TILE list, 14 = the local LIGHT array) are
// GENERATED: `Private/Shaders/Blocks/SurfaceCacheCardTiles.block` and `.../SurfaceCacheLights.block`
// are their only source of truth, and each marker below sits at the EXACT position its hand-written
// `layout(std430, binding = 13/14) readonly buffer ... { ... };` declaration used to occupy.
// `SubstituteStorageBlockMarkers` (`SurfaceCacheShaders.h`) splices them IN THIS ORDER.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// `uSurfaceCacheShadowMaskTiles` is declared by the GENERATED block: `Private/Shaders/Blocks/
// ShadowMaskTiles.block` is its only source of truth (RW here -- the body composes a word with
// `atomicAnd` / `atomicOr`), and the marker below sits at the EXACT position its hand-written
// `layout(std430, binding = 15) buffer SurfaceCacheShadowMaskTiles { ... };` used to occupy.
//@MAHO_UBO_BLOCK@