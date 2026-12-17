#version 450
// GPUScene.cpp:1259-1316,1330-1408. Each lane owns one distinct row.
// The same scatter clears removed slots, including history and validity.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
void main() {
    uint index = gl_GlobalInvocationID.x;
    if (index >= gsWork.Count) return;
    uint start = index * 49u;
    uint slot = gsChanges[start++];
    for (uint column=0u; column<12u; ++column) {
        uint dst = gsColumn(slot,column);
        for (uint i=0u; i<4u; ++i) gsTable[dst+i] = gsChanges[start++];
    }
}
