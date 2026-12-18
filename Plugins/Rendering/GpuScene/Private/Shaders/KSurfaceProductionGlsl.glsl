#version 450
// Production surface kernels share one 16-word (64 B) record ABI. The block
// carries a fixed 64 B (16-word) header, so every record starts on a GPU
// cache-line boundary and is itself exactly one cache line:
//   Header        pixel, flags, materialAddress, roleMask | (status << 16)
//   Position      camera-relative xyz, normal.x
//   NormalUv      normal.yz, uv.xy
//   UvDerivatives uvDx.xy, uvDy.xy
// Role presence uses bits 0..7 and status uses bits 16..20; status 0 means
// success. Every record field is a uvec4, so Compact/Geometry/Shade move one
// cache line per covered pixel in four vector accesses.
const uint SR_MAX_GROUPS=65535u;

uint srLinearInvocation() {
    return ((gl_WorkGroupID.y*gl_NumWorkGroups.x)+gl_WorkGroupID.x)*64u+gl_LocalInvocationID.x;
}
