#version 450
// Zero the 32-word reflection report. Trace passes then publish the identity
// header and accumulate their own counters; the reset always precedes them.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

void main() {
    uint index = gl_GlobalInvocationID.x;
    if (index < 32u) ssrResetWords[index] = 0u;
}
