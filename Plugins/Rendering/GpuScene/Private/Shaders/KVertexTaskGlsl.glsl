#version 450
// Task decoding is independent of the consumer stage. Caller validates
// the queue header and index before accessing a record.
//@MAHO_UBO_BLOCK@
uvec2 vfPair(uint i) { return uvec2(vfQueue[i],vfQueue[i+1u]); }

VfTask vfTask(uint n) {
    uint q=VF_HEADER+n*VF_TASK;
    return VfTask(vfQueue[q],vfPair(q+1u),vfQueue[q+3u],vfQueue[q+4u],
        vfQueue[q+5u],vfPair(q+6u),vfQueue[q+8u],vfQueue[q+9u],vfQueue[q+10u],
        vfPair(q+11u),vfQueue[q+13u],vfQueue[q+14u],vfQueue[q+15u]);
}
