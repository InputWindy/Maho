#version 450
// UE SceneData.ush:683-711 and GPUScene.cpp:1210-1215.
// 64 instances per block, 12 columns of four words. Instances in a
// subgroup read consecutive lanes of the same column on the hot path.
//@MAHO_UBO_BLOCK@
uint gsColumn(uint slot, uint column) {
    uint blockIndex = slot / 64u;
    return gsTable[2] + ((blockIndex * 12u + column) * 64u + slot % 64u) * 4u;
}
