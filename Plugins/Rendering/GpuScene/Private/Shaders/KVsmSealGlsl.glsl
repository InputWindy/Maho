#version 450
// Each workgroup consumes one committed cluster. Overload must not
// dispatch a subset, even if some earlier tasks fit the allocation.
void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    if (vMeta[7]>vMeta[2] || vMeta[48]>vMeta[2] || vMeta[52]>vMeta[46] ||
        vMeta[46]>vMeta[6]+vMeta[35] || vMeta[47]>vMeta[6]+vMeta[35] ||
        vMeta[54]+vMeta[55]!=vMeta[46] || vMeta[9]>vMeta[3] ||
        vMeta[52]>vMeta[53] || vMeta[53]>vMeta[57] || vMeta[57]>vMeta[7] ||
        vMeta[53]-vMeta[52]>vMeta[47] || vMeta[57]-vMeta[52]>vMeta[47] ||
        (vMeta[5]==0u)!=(vMeta[57]==0u)) vsFault(16u);
    // Cached hit pages whose static layer needs no redraw. Zero-race: every
    // counter above was finished before Seal runs.
    if (vMeta[47]>=(vMeta[53]-vMeta[52])) vMeta[58]=vMeta[47]-(vMeta[53]-vMeta[52]);
    else vMeta[58]=0u;
    uvec3 command=vfDispatchSize(vMeta[1]==0u?vMeta[9]:0u);
    vArgs[0]=command.x;
    vArgs[1]=command.y;
    vArgs[2]=command.z;
}
