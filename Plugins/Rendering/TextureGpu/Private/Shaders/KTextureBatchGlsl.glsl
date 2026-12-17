#version 450
//@MAHO_UBO_BLOCK@
vec2 vtFloat2(uint a) { return uintBitsToFloat(uvec2(vtInput[a],vtInput[a+1u])); }
bool vtReadBatch(uint a,uvec2 snapshot,out VtSample result) {
    if (a+14u>uint(vtInput.length()) || vtInput[a+12u]>1u) { vtFault(14u); return false; }
    return vtSample(vtInput[a],uvec2(vtInput[a+2u],vtInput[a+3u]),
        snapshot,vtInput[a+1u],vtFloat2(a+4u),
        vtInput[a+12u]!=0u,vtFloat2(a+8u),vtFloat2(a+10u),
        uintBitsToFloat(vtInput[a+6u]),vtInput[a+13u],result);
}
