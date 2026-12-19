#version 450
// UE VirtualShadowMap indirection: seal one indirect dispatch over the
// compacted local (instance, face, mip mask) task list.
void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    if (vlMeta[1]!=0u) { vlArgs[0]=0u; vlArgs[1]=1u; vlArgs[2]=1u; return; }
    uint tasks=vlMeta[VL_HDR_TASKS];
    if (tasks>vlMeta[3]) { vlFault(VL_FAULT_TASKS); tasks=0u; }
    uvec3 command=vfDispatchSize(tasks);
    vlArgs[0]=command.x;
    vlArgs[1]=command.y;
    vlArgs[2]=command.z;
}
