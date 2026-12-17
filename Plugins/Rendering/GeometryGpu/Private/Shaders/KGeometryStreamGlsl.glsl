#version 450
// Interleaved task and output in one SSBO. One fixed record per workgroup.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
const uint gsHeader = 16u;
const uint gsStride = 8u + 8u + 256u*31u + 128u*6u + 128u*9u;
uint gsCapacity() {
    uint n = gStream.length();
    if (n < gsHeader) return 0u;
    return min(gScan.Capacity,(n-gsHeader)/gsStride);
}

void gsError(uint code, uint task, uint page, uint id, uint field) {
    if (atomicAdd(gStream[4],1u) != 0u) return;
    gStream[5] = code;
    gStream[6] = task;
    gStream[7] = page;
    gStream[8] = id;
    gStream[9] = field;
}
