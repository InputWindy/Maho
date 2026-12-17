#version 450
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
// A producer can enqueue a future view's unwrapped UV footprints in an
// arbitrary SSBO. Exact requests and touches share the draw feedback queue.
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=vtPrefetch.Count) return;
    uint n=uint(vtInput.length())/14u;
    if (vtPrefetch.FirstProbe>=n || i>=n-vtPrefetch.FirstProbe) { vtFault(15u); return; }
    VtSample result;
    vtReadBatch((vtPrefetch.FirstProbe+i)*14u,uvec2(vtPrefetch.SnapshotLo,vtPrefetch.SnapshotHi),result);
}
