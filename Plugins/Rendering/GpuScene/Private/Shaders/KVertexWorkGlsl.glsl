#version 450
uint vfWorkIndex() { return gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x; }

// VK 1.1 guarantees 65535 workgroups per dimension. The last row
// can over-dispatch and every consumer checks the logical count.
uvec3 vfDispatchSize(uint count) {
    return uvec3(min(count,65535u),count>0u?1u+(count-1u)/65535u:1u,1u);
}
