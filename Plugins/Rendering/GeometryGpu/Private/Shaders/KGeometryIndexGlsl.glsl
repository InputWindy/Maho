#version 450
// Immutable GPAG references and directory addresses shared by the
// installation producer and all readers of a completed view cut.
uint gcDir(uint r) { return gTable[10u+8u*r]; }
uint gcMaps(uint r) { return gTable[12u+8u*r]; }
uvec2 gcGeneration(uint r) { return uvec2(gTable[8u+8u*r],gTable[9u+8u*r]); }
uint gcClusters(uint d) { return d+28u+20u*gDirectory[d+17u]; }
uint gcGroups(uint d) { return gcClusters(d)+20u*gDirectory[d+21u]; }
uint gcParts(uint d) { return gcGroups(d)+4u*gDirectory[d+22u]; }
