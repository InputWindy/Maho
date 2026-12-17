#version 450
// Each workgroup consumes one committed cluster. Overload must not
// dispatch a subset, even if some earlier tasks fit the allocation.
void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    if (vMeta[7]>vMeta[2] || vMeta[7]>vMeta[6] || vMeta[9]>vMeta[3] ||
        (vMeta[5]==0u)!=(vMeta[7]==0u)) vsFault(16u);
    uvec3 command=vfDispatchSize(vMeta[1]==0u?vMeta[9]:0u);
    vArgs[0]=command.x;
    vArgs[1]=command.y;
    vArgs[2]=command.z;
}
