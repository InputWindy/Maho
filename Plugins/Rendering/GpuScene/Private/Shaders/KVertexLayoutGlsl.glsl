#version 450
// One task ABI for the factory, visibility ordering and pixel consumers.
const uint VF_VERSION=1u;
const uint VF_HEADER=16u;
const uint VF_TASK=16u;

struct VfTask {
    uint slot;
    uvec2 generation;
    uint instance;
    uint bindingSet;
    uint geometry;
    uvec2 geometryGeneration;
    uint cluster;
    uint page;
    uint physical;
    uvec2 physicalGeneration;
    uint level;
    uint faces;
    uint flags;
};
