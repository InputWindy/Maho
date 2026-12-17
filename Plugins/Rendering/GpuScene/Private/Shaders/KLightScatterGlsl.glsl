#version 450
// UE 5.6 GPUScene.cpp:755-826. One complete change per distinct slot,
// including explicit zero words when ownership ends.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
void main() {
    uint row = gl_GlobalInvocationID.x;
    if (row >= gsWork.Count) return;
    uint words = gsWork.SectionLimit;
    uint src = row * (words + 1u);
    uint dst = gsChanges[src] * words;
    for (uint i=0u; i<words; ++i) gsTable[dst+i] = gsChanges[src+1u+i];
}
